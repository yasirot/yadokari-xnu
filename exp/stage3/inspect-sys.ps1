# 段 3: Recovery の GUI のターミナルで、target.img の封印した System (disk2s4) を読みだけでマウントし、
# 決めたコマンドの出力を /dev/console (= boot.log) に出す。apfsr.py は封印したボリュームの木を辿れないため。
#   pwsh -File exp\stage3\inspect-sys.ps1 [-Out inspect1] [-Cmds @('...')]
# 印: YDK-IS-MOUNTED、YDK-IS-END。コマンドの中では $S が System の根
param([string]$Out = 'inspect1', [int]$WaitGui = 60, [int]$Timeout = 3600, [string[]]$Cmds = @())
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
$w = (Resolve-Path 'download\work').Path
$d = 'build/logs/2026-12-02-stage3'
New-Item -ItemType Directory -Force $d | Out-Null
$o = "$d/$Out"
$send = 'exp\debug-tools-2026-12-01\send.py'
Copy-Item "$w\backup-stage3a\nvram.bin" "$w\nvram-inspect.bin" -Force
$play = (Resolve-Path build\play-s3).Path
$pargs = @('exp/debug-tools-2026-12-01/drive.py', '--out', $o, '--play', $play, '--timeout', "$Timeout", '--shot-every', '20',
	'--stop-regex', 'panic\(|YDK-IS-END', '--stop-delay', '5', '--bootargs=-no_panic_dialog',
	'--args', "`"-NoRestart -TargetDisk $w\target.img -NvramFile $w\nvram-inspect.bin`"")
$job = Start-Process -FilePath python -ArgumentList $pargs -NoNewWindow -PassThru -RedirectStandardOutput "$o.out" -RedirectStandardError "$o.err"
"GUI を待つ (画面の明るさが 15 を超えてから $WaitGui 秒)"
$t0 = Get-Date
while (-not $job.HasExited -and ((Get-Date) - $t0).TotalSeconds -lt 1800) {
	$tsv = "$o/frames.tsv"
	if ((Test-Path $tsv) -and (Get-Content $tsv | Where-Object { [double](($_ -split "`t")[2]) -ge 15 })) { break }
	Start-Sleep 10
}
Start-Sleep $WaitGui
# Recovery の中の並び: disk2s4 = 封印した System (cryptex-copy.ps1 と同じ日に diskutil list で確かめた)
python $send $o 'TERM' | Out-Null
Start-Sleep 30
# 1 つ目の行は捨てられることがあるので、空の行を先に送る
# send.py は ; を通さない。コマンドは && と || と ( ) でつなぐ
# Recovery は disk2s4 を先に付けているので、スナップショット (backup-stage3a の snapshot.txt) として別の所に付ける
$snap = (Get-Content "$w\backup-stage3a\snapshot.txt").Trim()
$all = @('CMD:true', 'CMD:true', "CMD:export SNAP=$snap S=/private/var/tmp/sys && mkdir -p `$S && ( mount_apfs -o rdonly -s `$SNAP /dev/disk2s4 `$S || true ) > /dev/console 2>&1 && echo YDK-IS-MOUNTED > /dev/console")
foreach ($c in $Cmds) { $all += "CMD:( $c ) > /dev/console 2>&1" }
$all += 'CMD:echo YDK-IS-END > /dev/console'
foreach ($c in $all) {
	python $send $o $c | Out-Null
	Start-Sleep 10
}
$job.WaitForExit(600000) | Out-Null
Get-Content "$o.out" -Tail 1
