# SPDX-License-Identifier: MIT
# 公開用のリポジトリへの書き出し。非公開のリポジトリの 1 つのコミット (既定は HEAD) から internal/ (内部の文書) と
# tools/transfer.ps1 を除いた中身を、別のフォルダの git リポジトリ (既定はこのリポジトリの隣の yadokari-xnu-public) に写し、
# 1 つのコミットにする。push はしない。
#
#   pwsh -File tools\export-public.ps1 -List                まだ公開に出していない非公開のコミットの一覧 (書き出さない)
#   pwsh -File tools\export-public.ps1 -Rev <コミット> -Message "<件名>`n`n<本文>"
#                                                           そのコミットの時点の中身を 1 つの公開のコミットにする
#   pwsh -File tools\export-public.ps1 -DryRun              写して確かめるだけ (コミットしない)
#
# コミットの粒度 (12-14 に決めた): 公開のコミット 1 つ = 非公開の連続した範囲 1 つ (テーマごと)。
#   -List で範囲を見て、テーマの切れ目のコミットを古い順に -Rev で 1 つずつ書き出す。メッセージは公開向けに書く
#   (非公開の件名は internal/ の文書を指すので、そのまま写さない)。日付は -Rev のコミットの日時にそろえる。
# どこまで書き出したかは記録しない。公開側の HEAD とファイルの中身 (blob) が同じ非公開のコミットを、-Rev から遡って探す。
# 公開側で直接ファイルを直した時は見つからないので、その直しを非公開に取り込んでから書き出す
# (取り込まずに進めるなら -AllowUnmatched)。
#
# 公開用は新しい履歴で始めた (非公開の履歴には内部の文書と細かい記録が入っているので、履歴ごとは出さない)。
# 書き出しの前に、秘密の値 (download\smbios.txt の識別子、.env のパスワード、SMC の鍵、秘密の鍵の形)、
# download\export-deny.txt に書いた語 (本名、メールアドレスなど。git の外) が入っていないかを、中身とメッセージの両方で調べ、
# 見つかれば止める。見つけた値は画面に出さない。
param(
	[string]$Out = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'yadokari-xnu-public'),
	[string]$Remote = 'git@github.com:yasirot/yadokari-xnu.git',
	[string]$Rev = 'HEAD',
	[string]$Message = '',
	[string]$AuthorName = 'yasirot',
	[string]$AuthorEmail = '54184397+yasirot@users.noreply.github.com',
	[switch]$List,
	[switch]$AllowUnmatched,
	[switch]$DryRun
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
# 公開しないもの:
#   internal/              内部の文書 (todo、設計の記録、調べ)
#   tools/transfer.ps1     PC から PC へ入れた macOS のイメージや Apple のバイナリ (KDK の kext、Recovery、共有キャッシュ) を
#                          丸ごと写すツール。macOS を複製して配る道具と読まれうるので出さない
$exclude = @('internal', 'tools/transfer.ps1')
function Test-Excluded([string]$path) { foreach ($e in $exclude) { if ($path -eq $e -or $path.StartsWith("$e/")) { return $true } }; return $false }
# コミットの中の公開に出るファイルの「blob パス」の一覧 (並べ済み)。モードは比べない (Windows で写すと実行の印が落ちる)
function Get-PublicListing([string[]]$gitArgs, [string]$commit) {
	$lines = & git @gitArgs -c core.quotepath=false ls-tree -r $commit
	if ($LASTEXITCODE) { throw "git ls-tree $commit に失敗" }
	@($lines | ForEach-Object {
		$tab = $_.IndexOf("`t"); $path = $_.Substring($tab + 1)
		if (-not (Test-Excluded $path)) { "$(($_.Substring(0, $tab) -split ' ')[2]) $path" }
	} | Sort-Object -CaseSensitive)
}
Push-Location $repo
try {
	# 1. 書き出す非公開のコミット。HEAD の時だけ、コミットしていない変更が無いことを確かめる (手元の変更は入らないので)
	$revFull = (git rev-parse --verify "$Rev^{commit}").Trim()
	if ($LASTEXITCODE) { throw "-Rev $Rev がコミットでない" }
	$head = (git rev-parse --short $revFull).Trim()
	if ($revFull -eq (git rev-parse HEAD).Trim() -and -not $List) {
		$dirty = @(git status --porcelain --untracked-files=no)
		if ($dirty.Count) { throw "コミットしていない変更がある (書き出すのは HEAD):`n$($dirty -join "`n")" }
	}

	# 2. 書き出し先。無ければ公開のリポジトリを clone する (git init で始めると公開の履歴とつながらない)。
	#    origin より遅れていたら止める (公開側で直接直したコミットを消さないように)
	if (-not (Test-Path (Join-Path $Out '.git'))) {
		if ((Test-Path $Out) -and @(Get-ChildItem -LiteralPath $Out -Force).Count) { throw "$Out が git のリポジトリでなく、空でもない" }
		"書き出し先が無いので clone する: $Remote → $Out"
		git clone -q $Remote $Out
		if ($LASTEXITCODE) { throw 'git clone に失敗' }
	}
	$pubHead = (git -C $Out rev-parse --verify -q HEAD)
	if (git -C $Out remote) {
		git -C $Out fetch -q origin
		if ($LASTEXITCODE) { throw '公開側の git fetch に失敗' }
		$ob = (git -C $Out rev-parse --verify -q origin/main)
		if ($ob -and $pubHead) {
			git -C $Out merge-base --is-ancestor $ob $pubHead
			if ($LASTEXITCODE) { throw "公開側が origin/main より遅れている: git -C $Out pull --ff-only (公開側で直した所は非公開にも取り込む)" }
		}
	}

	# 3. 公開側の HEAD と同じ中身の非公開のコミット (前に書き出した所) を -Rev から遡って探す
	$since = $null
	if ($pubHead) {
		$pubListing = Get-PublicListing @('-C', $Out) $pubHead
		foreach ($c in (git rev-list --first-parent -n 400 $revFull)) {
			if (-not (Compare-Object $pubListing (Get-PublicListing @() $c) -CaseSensitive -SyncWindow 0)) { $since = $c; break }
		}
		if ($since) { "前に書き出した所: 非公開の $((git log -1 --format='%h %cd %s' --date=format:'%m-%d %H:%M' $since).Trim()) = 公開の $((git -C $Out log -1 --format=%h).Trim())" }
		elseif ($AllowUnmatched) { '注意: 公開側の HEAD と同じ中身の非公開のコミットが見つからない (-AllowUnmatched で進める)' }
		else { throw "公開側の HEAD と同じ中身の非公開のコミットが $Rev から遡って見つからない。公開側で直接直したなら非公開に取り込んでから書き出す (そのまま進めるなら -AllowUnmatched)" }
	}
	if ($List) {
		if (-not $since) { '一覧は前に書き出した所が分かる時だけ出す'; return }
		$rows = @(git rev-list --first-parent --reverse "$since..$revFull")
		if (-not $rows.Count) { "$head まで書き出し済み"; return }
		"まだ公開に出していないコミット ($head まで、古い順。files は公開に出るファイルの数):"
		foreach ($c in $rows) {
			$n = @(git diff-tree --no-commit-id --name-only -r $c | Where-Object { -not (Test-Excluded $_) }).Count
			$s = (git log -1 --format=%s $c).Trim(); if ($s.Length -gt 70) { $s = $s.Substring(0, 70) + '…' }
			'{0} {1} files={2,-3} {3}{4}' -f (git rev-parse --short $c).Trim(), (git log -1 --format=%cd --date=format:'%m-%d %H:%M' $c).Trim(), $n, $s, $(if ($n) { '' } else { ' (公開に出ない)' })
		}
		return
	}

	# 4. .git 以外を全部消してから写す (非公開の側で消したファイルを残さない)
	Get-ChildItem -LiteralPath $Out -Force | Where-Object { $_.Name -ne '.git' } | Remove-Item -Recurse -Force
	$tar = Join-Path $Out '.git\export.tar'
	git archive --format=tar -o $tar $revFull -- . @($exclude | ForEach-Object { ":(exclude)$_" })
	if ($LASTEXITCODE) { throw 'git archive に失敗' }
	tar -xf $tar -C $Out
	if ($LASTEXITCODE) { throw 'tar の展開に失敗' }
	Remove-Item $tar
	foreach ($e in $exclude) { if (Test-Path (Join-Path $Out $e)) { throw "$e が書き出し先に残った" } }

	# 3. 秘密の値と個人の名前を調べる
	$needles = [System.Collections.Generic.List[object]]::new()
	function Add-Needle($kind, $value) { if ($value -and $value.Trim().Length -ge 8) { $needles.Add([pscustomobject]@{ Kind = $kind; Value = $value.Trim() }) } }
	if (Test-Path 'download\smbios.txt') {
		foreach ($l in Get-Content 'download\smbios.txt') {
			# 2 つ目の -match が $Matches を上書きするので、名前と値を先に取り出す (前は値が空になり、1 つも調べていなかった)
			if ($l -notmatch '^\s*([^=#\s]+)\s*=\s*(.+)$') { continue }
			$k = $Matches[1]; $v = $Matches[2]
			if ($k -match 'serial|uuid|^mlb$|^rom$') { Add-Needle "smbios.txt の $k" $v }
		}
	}
	if (Test-Path '.env') {
		foreach ($l in Get-Content '.env') { if ($l -match '^\s*pass\s*=\s*(.+)$') { Add-Needle '.env の pass' $Matches[1] } }
	}
	if (Test-Path 'download\smc-keys.txt') {
		foreach ($l in Get-Content 'download\smc-keys.txt') {
			if ($l -match '^\s*#' -or -not $l.Trim()) { continue }
			Add-Needle 'smc-keys.txt の鍵' (($l -split '[=:\s]', 2)[-1])
		}
	}
	# 公開に出したくない語 (本名、メールアドレスなど) は、git の外の download\export-deny.txt に 1 行 1 つで書く
	# (このスクリプトには書かない。書くと公開のスクリプトに載る)
	$deny = @()
	if (Test-Path 'download\export-deny.txt') { $deny += Get-Content 'download\export-deny.txt' | Where-Object { $_.Trim() -and $_ -notmatch '^\s*#' } }
	else { '注意: download\export-deny.txt が無いので、本名などは調べない' }
	foreach ($d in $deny) { if ($d.Trim().Length -ge 4) { $needles.Add([pscustomobject]@{ Kind = '出したくない語 (export-deny.txt)'; Value = $d.Trim() }) } }
	$patterns = @(
		@{ Kind = '秘密の鍵'; Re = '-----BEGIN [A-Z ]*PRIVATE KEY-----' },
		@{ Kind = 'トークン'; Re = 'ghp_[A-Za-z0-9]{30,}|github_pat_[A-Za-z0-9_]{30,}|AKIA[0-9A-Z]{16}' },
		# Claude Code のセッションの ID は公開に出さない (このファイル自身に当たらないよう、文字を分けて組む)
		@{ Kind = 'Claude のセッションの ID'; Re = ('Claude' + '-Session:|claude\.ai/code/' + 'session_') }
	)
	foreach ($p in $patterns) { if ($Message -match $p.Re) { throw "コミットのメッセージに $($p.Kind) が入っている" } }
	foreach ($n in $needles) { if ($Message.IndexOf($n.Value, [StringComparison]::OrdinalIgnoreCase) -ge 0) { throw "コミットのメッセージに $($n.Kind) が入っている (値は出さない)" } }
	$hits = @()
	$files = Get-ChildItem -LiteralPath $Out -Recurse -File -Force | Where-Object { $_.FullName -notlike "*\.git\*" -and $_.Extension -notin '.png', '.jpg', '.icns' }
	foreach ($f in $files) {
		$text = [IO.File]::ReadAllText($f.FullName)
		$rel = $f.FullName.Substring($Out.Length + 1)
		foreach ($n in $needles) { if ($text.IndexOf($n.Value, [StringComparison]::OrdinalIgnoreCase) -ge 0) { $hits += "$rel : $($n.Kind)" } }
		foreach ($p in $patterns) { if ($text -match $p.Re) { $hits += "$rel : $($p.Kind)" } }
	}
	"調べた: ファイル $($files.Count) 個、秘密の値 $($needles.Count) 個、形 $($patterns.Count) 種"
	if ($hits.Count) { throw "秘密の値か個人の名前が入っている (値は出さない):`n$($hits -join "`n")" }

	# 4. コミット
	git -C $Out add -A
	$changed = @(git -C $Out status --porcelain)
	"変わったファイル: $($changed.Count) 個 (非公開の $head から)"
	if ($DryRun) { '-DryRun: コミットしない'; return }
	if (-not $changed.Count) { '変わったものが無いので、コミットしない'; return }
	if (-not $Message) { $Message = "yadokari-xnu $(Get-Date -Format 'yyyy-MM-dd')" }
	# 日付は書き出した非公開のコミットの日時にそろえる (範囲ごとに続けて書き出しても、公開の履歴が実際の順と時刻になる)
	$date = (git log -1 --format=%cI $revFull).Trim()
	$env:GIT_AUTHOR_DATE = $date; $env:GIT_COMMITTER_DATE = $date
	# Claude Code と一緒に作っているので Co-Authored-By を付ける (Claude-Session の行は付けない)
	try {
		git -C $Out -c "user.name=$AuthorName" -c "user.email=$AuthorEmail" commit -q -m $Message -m 'Co-Authored-By: Claude Opus 5.6 <noreply@anthropic.com>'
		if ($LASTEXITCODE) { throw 'コミットに失敗' }
	} finally { Remove-Item Env:GIT_AUTHOR_DATE, Env:GIT_COMMITTER_DATE -ErrorAction SilentlyContinue }
	"コミットした: $((git -C $Out log --oneline -1).Trim()) (非公開の $head、$date)"
	"push はしていない: git -C $Out push"
} finally {
	Pop-Location
}
