# SPDX-License-Identifier: MIT
# Metal の段 1 (internal/design/metal-stage1.md): reims の Metal の bundle を、target.img の Data ボリュームの
# /Library/GPUBundles/reims-graphics.bundle に置く。Recovery の GUI のターミナル (root) で、tools/mkfatimg.py で作った
# FAT のディスク (REIMS.TGZ 1 つ。Mac で作った reims-graphics.bundle.tgz) を 3 つ目のディスクとして付けて展開する
# (exp/stage3/region-fix.ps1 と同じ形)。
#   pwsh -File exp\metal\install-bundle.ps1 -Fat download\reims\23111b3\reims-bundle-fat.img [-Out bundle1]
# 印は /dev/console (= boot.log): YDK-RB-SRC、YDK-RB-OK、YDK-RB-CS-OK、YDK-RB-DONE
param([Parameter(Mandatory)][string]$Fat, [string]$Out = 'bundle1', [int]$WaitGui = 120, [int]$Timeout = 3600)
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if (Get-Process vmmemWSL -ErrorAction SilentlyContinue) { throw 'WSL2 が動いている。wsl --shutdown してから起こす' }
$w = (Resolve-Path 'download\work').Path
$fatPath = (Resolve-Path $Fat).Path
$d = 'build/logs/2026-12-02-stage3'
$o = "$d/$Out"
$send = 'exp\debug-tools-2026-12-01\send.py'
Copy-Item "$w\backup-stage3a\nvram.bin" "$w\nvram-bundle.bin" -Force
$play = (Resolve-Path build\play-s3).Path
$pargs = @('exp/debug-tools-2026-12-01/drive.py', '--out', $o, '--play', $play, '--timeout', "$Timeout", '--shot-every', '20',
	'--stop-regex', 'panic\(', '--stop-delay', '5', '--bootargs=-no_panic_dialog',
	'--args', "`"-NoRestart -TargetDisk $w\target.img -NvramFile $w\nvram-bundle.bin -ExtraDisk $fatPath`"")
$job = Start-Process -FilePath python -ArgumentList $pargs -NoNewWindow -PassThru -RedirectStandardOutput "$o.out" -RedirectStandardError "$o.err"
"GUI を待つ (画面の写しの明るさが 15 を超えてから $WaitGui 秒)"
$t0 = Get-Date
while (-not $job.HasExited -and ((Get-Date) - $t0).TotalSeconds -lt 1800) {
	$tsv = "$o/frames.tsv"
	if ((Test-Path $tsv) -and (Get-Content $tsv | Where-Object { [double](($_ -split "`t")[2]) -ge 15 })) { break }
	Start-Sleep 10
}
Start-Sleep $WaitGui
# Data ボリュームは Recovery の中で disk2s1 (region-fix.ps1 と同じ)。FAT のディスクは自動で /Volumes/REIMS に付けば
# それを、付かなければ番号を順に試して付ける。send.py は項目を ; でつなぐので、命令の中に ; は書けない
$cmds = @(
	'TERM',
	'CMD:D=/private/var/tmp/dv && mkdir -p $D',
	'CMD:mount_apfs /dev/disk2s1 $D > /dev/console 2>&1 || true',
	'CMD:[ -d $D/Users/tomo ] || D="/Volumes/Target - Data - Data"',
	'CMD:F=/Volumes/REIMS && [ -f $F/REIMS.TGZ ] || F=/private/var/tmp/rf',
	'CMD:mkdir -p /private/var/tmp/rf && [ -f $F/REIMS.TGZ ] || mount_msdos -o rdonly /dev/disk3 $F || mount_msdos -o rdonly /dev/disk4 $F || mount_msdos -o rdonly /dev/disk1 $F || mount_msdos -o rdonly /dev/disk5 $F || true',
	'CMD:echo YDK-RB-SRC "$D" "$F" $(ls -l $F) > /dev/console',
	'CMD:mkdir -p "$D/Library/GPUBundles" && tar -xzf $F/REIMS.TGZ -C "$D/Library/GPUBundles" && chown -R 0:0 "$D/Library/GPUBundles/reims-graphics.bundle" && echo YDK-RB-OK > /dev/console',
	'CMD:ls -lR "$D/Library/GPUBundles" > /dev/console 2>&1',
	'CMD:codesign -v "$D/Library/GPUBundles/reims-graphics.bundle" > /dev/console 2>&1 && echo YDK-RB-CS-OK > /dev/console',
	'CMD:csrutil status > /dev/console 2>&1',
	'CMD:sync && diskutil unmount "$D" > /dev/console 2>&1',
	'CMD:echo YDK-RB-DONE > /dev/console'
)
foreach ($c in $cmds) {
	python $send $o $c | Out-Null
	Start-Sleep 10
}
"送った。YDK-RB-DONE を待つ"
while (-not $job.HasExited) {
	if ((Test-Path "$o/boot.log") -and (Select-String -Path "$o/boot.log" -Pattern 'YDK-RB-DONE' -Quiet)) { break }
	Start-Sleep 10
}
Select-String -Path "$o/boot.log" -Pattern 'YDK-RB|GPUBundles|reims-graphics|System Integrity|codesign' | ForEach-Object Line
if (Select-String -Path "$o/boot.log" -Pattern 'YDK-RB-DONE' -Quiet) {
	python $send $o 'CMD:shutdown -h now' | Out-Null
}
$job.WaitForExit(300000) | Out-Null
Get-Content "$o.out" -Tail 1
