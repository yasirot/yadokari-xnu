# ゲストで決まったスクリプトを走らせて、結果を共有フォルダで受け取る起動 (12-12。アプリの窓ではなく、コマンドの仕事の速さを測る)。
# tools/start-macos.ps1 -Fast で起こし (YDK_GUEST_RUN=1、-Share <フォルダ> を /Volumes/ydk に書ける形で見せる)、.env があればログインし、
# Dock の -Settle 秒後に入力の項目 R で「zsh /Volumes/ydk/<-Script の名前>」を頼む (quit-run.ps1 の -Launch agent と同じ口。打つ字は使わない)。
# スクリプトは結果を /Volumes/ydk/out.txt に書き、終わったら /Volumes/ydk/done.txt を作ること。done.txt が出たら (または -Timeout 秒で)
# システム終了 (S) を頼む。-Files のファイルは共有フォルダへ写す (スクリプトが使う入力)。out.txt などは記録のフォルダにも写す。
#   pwsh -File exp\stage3\cmd-run.ps1 -Script exp\stage3\bench-compile.zsh -Files tools\perf\ubench\ubench.c,exp\stage3\bench-t.swift
#     [-BootArgs 'ydk_faround_exec=0'] [-Perf] [-Settle 20] [-Timeout 900]
# -BootArgs はランチャーが Fast mode の同じ名前の値を抜いてから足す (12-12 から。前は後ろに足すだけで、先に出た Fast mode の値が勝っていた)
param([Parameter(Mandatory)][string]$Script, [string[]]$Files = @(), [string]$BootArgs = '', [switch]$Perf, [int]$Settle = 20,
	[int]$Timeout = 900, [int]$MaxWait = 900, [ValidateSet('debug', 'veh', 'hybrid')][string]$Trap = 'debug')
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
$auto = $false
if (Test-Path '.env') {
	foreach ($l in Get-Content '.env') {
		if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
		elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1]; $auto = $true }
	}
}
# 共有フォルダ (回ごとに新しく作る)
$share = Join-Path (Resolve-Path 'build\logs').Path ('cmdshare-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force $share | Out-Null
$sname = Split-Path $Script -Leaf
Copy-Item $Script (Join-Path $share $sname)
# pwsh -File で渡すと「a,b」は 1 つの文字列で届く (guest-cmds.ps1 の -Fetch と同じ)
foreach ($f in @($Files | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })) { Copy-Item $f $share }
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
$sa = @('-NoProfile', '-File', (Resolve-Path 'tools\start-macos.ps1').Path, '-Fast', '-Share', "`"$share`"", '-ShareName', 'ydk', '-ShareWrite', '-Trap', $Trap)
if ($Perf) { $sa += '-Perf' }
if ($BootArgs) { $sa += @('-BootArgs', "`"$BootArgs`"") }
$env:YDK_GUEST_RUN = '1'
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
$ack = Join-Path $log.FullName 'run-ack.txt'
Write-Host "ydkd-xnu $($t0.ToString('HH:mm:ss'))、記録 $($log.FullName)、共有 $share"
function Test-Con([string]$pat) { (Test-Path $con) -and [bool](Select-String -Path $con -Pattern $pat -Quiet) }
function Send-In([string]$line, [double]$wait = 1) { Add-Content -Path $in -Value $line; Start-Sleep -Milliseconds ([int]($wait * 1000)) }
function Wait-Ack([int]$Id, [double]$Wait) {
	$w0 = Get-Date
	while (((Get-Date) - $w0).TotalSeconds -lt $Wait) {
		if (Test-Path $ack) { foreach ($l in (Get-Content $ack -ErrorAction SilentlyContinue)) { if ($l -match "^$Id (\d+)$") { return $true } } }
		Start-Sleep -Milliseconds 100
	}
	$false
}
# ログインと Dock を待つ (quit-run.ps1 と同じ)
$lwAt = $null; $sent = 0; $dock = $null
while (-not $dock) {
	Start-Sleep 2
	if (-not (Get-Process ydkd-xnu -ErrorAction SilentlyContinue)) { break }
	$el = ((Get-Date) - $t0).TotalSeconds
	if ($el -gt $MaxWait) { Write-Host "$MaxWait 秒でデスクトップに来ない"; break }
	if (-not $lwAt -and (Test-Con 'requested by: loginwindow')) { $lwAt = $el }
	if ($auto -and $lwAt -and (($sent -eq 0 -and $el -ge $lwAt + 15) -or ($sent -eq 1 -and $el -ge $lwAt + 60))) {
		foreach ($l in 'm640,716;c', 'P', 'd1c;u1c') { Send-In $l 2 }; $sent++
	}
	if (Test-Con 'ydk_amfi: \d+ Dock ') { $dock = $el }
}
$done = $false; $sec = $null
if ($dock) {
	Write-Host ("Dock {0:N0} 秒。$Settle 秒待ってから $sname を走らせる" -f $dock)
	Start-Sleep $Settle
	try {
		if (-not (Wait-Ack 0 60)) { throw 'ydkclip が 60 秒で聞きに来ない' }
		Send-In 'Mb0' 1
		$s0 = Get-Date
		Add-Content -Path $in -Value "Rzsh /Volumes/ydk/$sname"
		if (-not (Wait-Ack 1 10)) { throw 'ydkclip が 10 秒でコマンドを取らない' }
		while (((Get-Date) - $s0).TotalSeconds -lt $Timeout) {
			if (Test-Path (Join-Path $share 'done.txt')) { $done = $true; break }
			if (-not (Get-Process ydkd-xnu -ErrorAction SilentlyContinue)) { break }
			Start-Sleep 1
		}
		$sec = ((Get-Date) - $s0).TotalSeconds
		Send-In 'Mb1' 1
		Write-Host ("スクリプト: {0} ({1:N1} 秒)" -f $(if ($done) { '終わった' } else { "$Timeout 秒で終わらない" }), $sec)
	} catch {
		Write-Host "途中で転んだ: $_"
	}
	Send-In 'Mend' 2
	Add-Content -Path $in -Value 'S'
}
$proc.WaitForExit(600000) | Out-Null
foreach ($f in 'out.txt', 'out1.txt', 'out2.txt', 'ps.txt', 'log.txt') { $s = Join-Path $share $f; if (Test-Path $s) { Copy-Item $s $log.FullName } }
$sum = Join-Path $log.FullName 'summary.txt'
@("記録: $($log.FullName)  共有: $share  起動の引数の足し: '$BootArgs'  速さの記録: $($Perf.IsPresent)",
	("スクリプト $sname : {0}、{1:N1} 秒" -f $(if ($done) { '終わった' } else { '終わらない' }), $sec)) | Set-Content $sum
if (Test-Path (Join-Path $share 'out.txt')) { Get-Content (Join-Path $share 'out.txt') | Add-Content $sum }
Select-String -Path $con -Pattern 'ydk_fc: (ファイルのコードの実行|実行の先置きの時間)' -ErrorAction SilentlyContinue | Select-Object -Last 2 | ForEach-Object Line | Add-Content $sum
Get-Content $sum
