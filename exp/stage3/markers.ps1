# 測りの起動 (scenario.ps1) の目に見える時間を統合ログから取る: 起動 → ログイン画面 (loginwindow の startSAServer)、
# ログイン (SACStartProgressIndicator。P でパスワードを打った後) → デスクトップ (DeskTopReady)。起動の時刻は scenario.ps1 が
# 書く <記録>\start.txt。ゲストの時計はホストと同じ (ulog.py は UTC-8 で数える)。
# 終わりの stackshot の int3 で止まるので、DeskTopReady が書き出される前に消えて出ないことがある。
#   pwsh -File exp\stage3\markers.ps1 g9v g9w [-Extract] [-Archive <ulog の archive のフォルダ>]
# -Extract: target.img から /private/var/db/diagnostics を写し直す (ゲストは止めて。uuidtext は無い時だけ写す)
param([Parameter(Mandatory, Position = 0, ValueFromRemainingArguments)][string[]]$Runs,
	[string]$Archive = (Join-Path $env:TEMP 'ulog-latest\archive'), [switch]$Extract)
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if ($Extract) {
	$env:APFSR_OFF = 409640 * 512
	New-Item -ItemType Directory -Force $Archive | Out-Null
	python -I exp\stage3\apfsr.py download\work\target.img getdir 'Target - Data - Data' /private/var/db/diagnostics $Archive | Select-Object -Last 1
	if (-not (Test-Path (Join-Path $Archive 'uuidtext'))) {
		python -I exp\stage3\apfsr.py download\work\target.img getdir 'Target - Data - Data' /private/var/db/uuidtext $Archive | Select-Object -Last 1
	}
}
$pst = [TimeSpan]::FromHours(-8)
foreach ($r in $Runs) {
	$sf = "build/logs/2026-12-02-stage3/$r/start.txt"
	if (-not (Test-Path $sf)) { Write-Output "$r : start.txt が無い"; continue }
	$t0 = [DateTimeOffset]::Parse((Get-Content $sf -TotalCount 1))
	$from = $t0.ToOffset($pst)
	$tmp = Join-Path ([IO.Path]::GetTempPath()) "markers-$r.txt"
	python -I exp\stage3\ulog.py $Archive --from $from.ToString('yyyy-MM-dd HH:mm:ss') --to $from.AddMinutes(15).ToString('yyyy-MM-dd HH:mm:ss') `
		--proc loginwindow --grep 'SACStartProgressIndicator|DeskTopReady notification|starting session agent server' --quiet -o $tmp | Out-Null
	# ulog.py の出力はファイルの順で、時刻の順とは限らない: 種類ごとに並べ、ログイン画面とログインは起動の後の最初、
	# デスクトップはログインの後の最初を取る
	$all = foreach ($l in Get-Content $tmp) {
		$k = if ($l -match 'SACStart') { 'login' } elseif ($l -match 'DeskTopReady') { 'desktop' } else { 'lw' }
		$p = $l -split ' '
		[pscustomobject]@{ k = $k; t = [DateTimeOffset]::new([DateTime]::ParseExact($p[0] + ' ' + $p[1].Substring(0, 15),
			'yyyy-MM-dd HH:mm:ss.ffffff', $null), $pst) }
	}
	$ev = @{}
	foreach ($k in 'lw', 'login') {
		$ev[$k] = ($all | Where-Object { $_.k -eq $k -and $_.t -ge $t0 } | Sort-Object t | Select-Object -First 1).t
	}
	if ($ev.login) {
		$ev.desktop = ($all | Where-Object { $_.k -eq 'desktop' -and $_.t -ge $ev.login } | Sort-Object t | Select-Object -First 1).t
		# 次の起動の印を拾わない (ログインから 5 分より後は無いものとする)
		if ($ev.desktop -and ($ev.desktop - $ev.login).TotalSeconds -gt 300) { $ev.desktop = $null }
	}
	Remove-Item $tmp -ErrorAction SilentlyContinue
	$lw = if ($ev.lw) { '{0:N1}' -f ($ev.lw - $t0).TotalSeconds } else { '-' }
	$li = if ($ev.login) { '{0:N1}' -f ($ev.login - $t0).TotalSeconds } else { '-' }
	$dt = if ($ev.login -and $ev.desktop) { '{0:N1}' -f ($ev.desktop - $ev.login).TotalSeconds } else { '-' }
	Write-Output ("{0}: 起動→ログイン画面 {1} 秒、ログインの入力 {2} 秒目、ログイン→デスクトップ {3} 秒" -f $r, $lw, $li, $dt)
}
