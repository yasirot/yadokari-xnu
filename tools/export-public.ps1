# SPDX-License-Identifier: MIT
# 公開用のリポジトリへの書き出し。非公開のリポジトリの HEAD から internal/ (内部の文書) と tools/transfer.ps1 を除いた中身を、別のフォルダの
# git リポジトリ (既定はこのリポジトリの隣の yadokari-xnu-public) に写し、1 つのコミットにする。push はしない。
#
#   pwsh -File tools\export-public.ps1                      書き出してコミット (メッセージは日付)
#   pwsh -File tools\export-public.ps1 -Message '0.1'       メッセージを指す
#   pwsh -File tools\export-public.ps1 -DryRun              写して確かめるだけ (コミットしない)
#
# 公開用は新しい履歴で始める (非公開の履歴には内部の文書と細かい記録が入っているので、履歴ごとは出さない)。
# 書き出しの前に、秘密の値 (download\smbios.txt の識別子、.env のパスワード、SMC の鍵、秘密の鍵の形)、
# download\export-deny.txt に書いた語 (本名、メールアドレスなど。git の外) が入っていないかを調べ、見つかれば止める。
# 見つけた値は画面に出さない。
param(
	[string]$Out = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'yadokari-xnu-public'),
	[string]$Message = '',
	[string]$AuthorName = 'yasirot',
	[string]$AuthorEmail = '54184397+yasirot@users.noreply.github.com',
	[switch]$DryRun
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
Push-Location $repo
try {
	# 1. 非公開の側に、コミットしていない変更が無いこと (書き出すのは HEAD なので、手元の変更は入らない)
	$dirty = @(git status --porcelain --untracked-files=no)
	if ($dirty.Count) { throw "コミットしていない変更がある (書き出すのは HEAD):`n$($dirty -join "`n")" }
	$head = (git rev-parse --short HEAD).Trim()

	# 2. 書き出し先 (無ければ git init)。.git 以外を全部消してから写す (非公開の側で消したファイルを残さない)
	if (-not (Test-Path $Out)) { New-Item -ItemType Directory $Out | Out-Null }
	if (-not (Test-Path (Join-Path $Out '.git'))) { git -C $Out init -q -b main; if ($LASTEXITCODE) { throw 'git init に失敗' } }
	Get-ChildItem -LiteralPath $Out -Force | Where-Object { $_.Name -ne '.git' } | Remove-Item -Recurse -Force
	$tar = Join-Path $Out '.git\export.tar'
	# 公開しないもの:
	#   internal/              内部の文書 (todo、設計の記録、調べ)
	#   tools/transfer.ps1     PC から PC へ入れた macOS のイメージや Apple のバイナリ (KDK の kext、Recovery、共有キャッシュ) を
	#                          丸ごと写すツール。macOS を複製して配る道具と読まれうるので出さない
	$exclude = @('internal', 'tools/transfer.ps1')
	git archive --format=tar -o $tar HEAD -- . @($exclude | ForEach-Object { ":(exclude)$_" })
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
			if ($l -match '^\s*([^=#\s]+)\s*=\s*(.+)$' -and $Matches[1] -match 'serial|uuid|^mlb$|^rom$') { Add-Needle "smbios.txt の $($Matches[1])" $Matches[2] }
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
	# Claude Code と一緒に作っているので Co-Authored-By を付ける (Claude-Session の行は付けない)
	git -C $Out -c "user.name=$AuthorName" -c "user.email=$AuthorEmail" commit -q -m $Message -m 'Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>'
	if ($LASTEXITCODE) { throw 'コミットに失敗' }
	"コミットした: $((git -C $Out log --oneline -1).Trim())"
	"push はしていない。初めての時は: git -C $Out remote add origin <公開のリポジトリ> の後に git -C $Out push -u origin main"
} finally {
	Pop-Location
}
