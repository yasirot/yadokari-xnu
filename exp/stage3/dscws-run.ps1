# 共有キャッシュの影の触った量を測る起動 (internal/todo/handoff-2026-12-04.md の次の手 1。ydkd-xnu の YDK_DSCWS=1)。
# tools/start-macos.ps1 -Fast で起こし、リポジトリの .env があればログインし (bootbench.ps1 と同じ)、入力の項目 W を
# 送る: Dock が出た時 (dock)、その 20 秒後 (dock20)、ターミナルを開いた後 (terminal)、Safari を開いた後 (safari)。
# ターミナルは Dock のアイコンを押して開き、Safari はそのターミナルで open -a Safari (前の閉じ方で窓が復元されていれば
# ログインの時にもう開いている)。最後に W (end) を送ってシステム終了を頼む。画面は 15 秒ごとに -Out に書く。
#   pwsh -File exp\stage3\dscws-run.ps1 [-Out <ビット表のフォルダ>] [-AppWait 40] [-NoApps] [-TermXY 559,760]
# 出すもの: play-1.log の「影の触った量」の行。-Out (既定 %TEMP% の下) に dscws-<UUID>-<名前>.bin (tools/perf/dscws.py で読む)
#   -NoWs: 数えない (YDK_DSCWS を付けず、W を送らない。ふつうの起動の確かめに使う)
#   -DscFill <ビット表>: 共有キャッシュの中身をゲストに読ませて今の影と比べる (ydkd-xnu の YDK_DSCFILL=check。段 A は影が
#     使えるようになった時に ydkd-xnu が自分で始める)。アプリの後に入力の項目 F で段 B (残り) を始め、その結果の行が出るまで
#     (-FillWait 秒まで) 待ってからシステム終了を頼む
#   -Sim: メモリの影の決まりごとを今の影の上で試す (ydkd-xnu の YDK_DSCFILL=sim)。W を送る所で同じ名前の Q (様子) も送る。
#     この起動で頼んだ粒の順を -Out の order.bin に書く。-Order <order.bin> でその順に先に埋める
#   -Perf: start-macos.ps1 に -Perf (YDK_PERF) を渡す
#   -MouseSweep: Dock の後にマウスを 1 秒おきに 15 回動かす (入力からゲストのカーソルが動くまでの時間を ydkd-xnu が数える)
param([string]$Out = '', [int]$MaxWait = 900, [int]$AppWait = 40, [switch]$NoApps, [string]$TermXY = '559,760', [switch]$NoWs, [string]$DscFill = '', [int]$FillWait = 900,
	[switch]$Sim, [string]$Order = '', [switch]$Perf, [switch]$MouseSweep)
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if (-not $Out) { $Out = Join-Path $env:TEMP ('yadokari-dscws\' + (Get-Date -Format 'yyyyMMdd-HHmmss')) }
New-Item -ItemType Directory -Force $Out | Out-Null
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
$auto = $false
if (Test-Path '.env') {
	foreach ($l in Get-Content '.env') {
		if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
		elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1]; $auto = $true }
	}
}
if (-not $NoWs) {
	$env:YDK_DSCWS = '1'
	$env:YDK_DSCWS_OUT = $Out
}
if ($Sim) {
	$env:YDK_DSCFILL = 'sim'
	$env:YDK_DSCFILL_ORDER_OUT = Join-Path $Out 'order.bin'
	if ($Order) { $env:YDK_DSCFILL_ORDER = (Resolve-Path $Order).Path }
}
if ($DscFill) {
	$env:YDK_DSCFILL = 'check'
	$env:YDK_DSCFILL_LIST = (Resolve-Path $DscFill).Path
}
# アプリが開いたかを後で見るため、画面を 15 秒ごとに -Out に書く (1 枚 4 MB)
$env:YDK_FB_DUMP = Join-Path $Out 'fb.bmp'
$env:YDK_FB_DUMP_EVERY = '15'
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
$sm = (Resolve-Path 'tools\start-macos.ps1').Path
$sa = @('-NoProfile', '-File', $sm, '-Fast')
if ($Perf) { $sa += '-Perf' }
$proc = Start-Process pwsh -ArgumentList $sa -PassThru
$log = $null; $t0 = $null
for ($i = 0; $i -lt 300 -and -not ($log -and $t0); $i++) {
	Start-Sleep 1
	if (-not $log) { $log = Get-ChildItem 'build\logs\daily' -Directory | Where-Object { $old -notcontains $_.Name } | Select-Object -First 1 }
	$p = Get-Process ydkd-xnu -ErrorAction SilentlyContinue | Select-Object -First 1
	if ($p) { $t0 = $p.StartTime }
	if ($proc.HasExited) { throw 'start-macos.ps1 が先に終わった' }
}
if (-not $t0) { throw 'ydkd-xnu が起きない' }
$con = Join-Path $log.FullName 'console-1.log'
$in = Join-Path $log.FullName 'input.txt'
$pl = Join-Path $log.FullName 'play-1.log'
Write-Host "ydkd-xnu $($t0.ToString('HH:mm:ss'))、記録 $($log.FullName)、ビット表 $Out"
function Test-Con([string]$pat) { (Test-Path $con) -and [bool](Select-String -Path $con -Pattern $pat -Quiet) }
function Send-In([string[]]$lines, [int]$gap = 2) {
	foreach ($l in $lines) {
		if ($l -match '^W(.*)$') {
			$name = $Matches[1]
			if (-not $NoWs) { Add-Content -Path $in -Value $l }
			if ($Sim) { Add-Content -Path $in -Value ('Q' + $name) }
		} else {
			Add-Content -Path $in -Value $l
		}
		Start-Sleep $gap
	}
}
function Alive { [bool](Get-Process ydkd-xnu -ErrorAction SilentlyContinue) }
$lwAt = $null; $sent = 0; $dock = $null
while (-not $dock) {
	Start-Sleep 2
	if (-not (Alive)) { break }
	$el = ((Get-Date) - $t0).TotalSeconds
	if ($el -gt $MaxWait) { Write-Host "$MaxWait 秒でデスクトップに来ない"; break }
	if (-not $lwAt -and (Test-Con 'requested by: loginwindow')) { $lwAt = $el }
	if ($auto -and $lwAt -and (($sent -eq 0 -and $el -ge $lwAt + 15) -or ($sent -eq 1 -and $el -ge $lwAt + 60))) {
		Send-In 'm640,716;c', 'P', 'd1c;u1c'; $sent++
	}
	if (Test-Con 'ydk_amfi: \d+ Dock ') { $dock = $el }
}
if ($dock) {
	Write-Host ("Dock {0:N0} 秒" -f $dock)
	if ($MouseSweep) {
		foreach ($k in 0..14) { Send-In ("m{0},{1}" -f (200 + 60 * $k), (150 + 30 * ($k % 5))) 1 }
	}
	Send-In 'Wdock' 20
	Send-In 'Wdock20' 1
	if (-not $NoApps) {
		# ターミナル: Dock のアイコンを押す (-TermXY。1280x800 の今の Dock の並びで 6 つ目)。デスクトップを押して Finder から
		# 開く形は、ログインの時に Safari の窓が復元されて前にいると Safari の窓に当たった (2026-12-04 の 1 回目)
		Send-In "m$TermXY;c" $AppWait
		Send-In 'Wterminal' 1
		# Safari: 前にいるターミナルで open -a Safari
		Send-In 'topen -a Safari\n' $AppWait
		Send-In 'Wsafari' 1
	}
	if ($DscFill) {
		# 段 B を始め、結果の行 (ydkd-xnu の標準エラー。build\play-s3\play.log) を待つ
		$live = 'build\play-s3\play.log'
		Send-In 'F' 5
		for ($w = 0; $w -lt $FillWait -and (Alive); $w += 5) {
			if (Select-String -Path $live -Pattern 'dscfill \[B\]: 粒 \d+ \(読めなかった' -Quiet) { break }
			Start-Sleep 5
		}
	}
	Send-In 'Wend' 5
	Add-Content -Path $in -Value 'S'
}
$proc.WaitForExit(600000) | Out-Null
Select-String -Path $pl -Pattern '影の触った量|dscfill' | ForEach-Object { $_.Line }
