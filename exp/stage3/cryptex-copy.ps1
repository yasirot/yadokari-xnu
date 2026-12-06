# 段 3 の G3 の支度: Recovery の GUI のターミナルで、target.img の Preboot の OS Cryptex (os.dmg) の中身を
# Preboot の実ディレクトリ Cryptexes/OS に写す (pid 1 の libignition は graft point のディレクトリそのものを Cryptex の根にする。
# graftdmg は XNU のパッチ 0022 と ydk_fakegraft=1 で偽る)。internal/design/install-stage3.md の 7.0
#   pwsh -File exp\stage3\cryptex-copy.ps1 [-Out cxcopy] [-WaitGui 180] [-Which OS|App]
# -Which App: App の Cryptex (app.dmg、Safari) を Cryptexes/App に写す (/Applications/Safari.app はそこへのリンク。2026-12-03)
# 印は /dev/console (= boot.log) に出す: YDK-CX-LS、YDK-CX-ATTACHED、YDK-CX-DONE / YDK-CX-FAIL、YDK-CX-UNMOUNTED
param([string]$Out = 'cxcopy', [int]$WaitGui = 60, [int]$Timeout = 7200, [ValidateSet('OS', 'App')][string]$Which = 'OS')
$dmg = if ($Which -eq 'OS') { 'os.dmg' } else { 'app.dmg' }
$mnt = "/private/var/tmp/cx$($Which.ToLower())"
$check = if ($Which -eq 'OS') { 'System/Library/dyld' } else { 'System/Applications' }
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
$w = (Resolve-Path 'download\work').Path
$d = 'build/logs/2026-12-02-stage3'
New-Item -ItemType Directory -Force $d | Out-Null
$o = "$d/$Out"
$send = 'exp\debug-tools-2026-12-01\send.py'
$pb = '8FFEB0AB-4C72-4D6D-8031-1A0CC0C12EAA'   # Preboot の Volume UUID
$grp = '2DC3ABD8-18F9-43B6-AE94-BE3759E82FE4'  # ボリュームグループ (Data) の UUID
Copy-Item "$w\backup-stage3a\nvram.bin" "$w\nvram-cxcopy.bin" -Force
$play = (Resolve-Path build\play-s3).Path
$pargs = @('exp/debug-tools-2026-12-01/drive.py', '--out', $o, '--play', $play, '--timeout', "$Timeout", '--shot-every', '20',
	'--stop-regex', 'panic\(', '--stop-delay', '5', '--bootargs=-no_panic_dialog',
	'--args', "`"-NoRestart -TargetDisk $w\target.img -NvramFile $w\nvram-cxcopy.bin`"")
$job = Start-Process -FilePath python -ArgumentList $pargs -NoNewWindow -PassThru -RedirectStandardOutput "$o.out" -RedirectStandardError "$o.err"
"GUI を待つ (画面の写しの明るさが 15 を超えてから $WaitGui 秒)"
# 初めての起動は書き換えの表を作るので遅い (270 秒ほど黒いまま)。黒いうちに打った鍵は捨てられるか、別の窓に行く
$t0 = Get-Date
while (-not $job.HasExited -and ((Get-Date) - $t0).TotalSeconds -lt 1800) {
	$tsv = "$o/frames.tsv"
	if ((Test-Path $tsv) -and (Get-Content $tsv | Where-Object { [double](($_ -split "`t")[2]) -ge 15 })) { break }
	Start-Sleep 10
}
Start-Sleep $WaitGui
$cmds = @(
	'TERM',
	# diskutil mount <UUID> は黙って失敗した (diskarbitrationd が起動の 42 秒で Preboot を外していた)。mount_apfs で直に付ける。
	# Recovery の中の並びは disk2s2 = target の Preboot (2026-12-02 に diskutil list で確かめた)
	"CMD:mkdir -p /private/var/tmp/pb && mount_apfs /dev/disk2s2 /private/var/tmp/pb > /dev/console 2>&1 && PB=/private/var/tmp/pb && CX=`$PB/$grp/cryptex1/current && echo YDK-CX-LS PB=`$PB CX=`$CX > /dev/console && ls -la `$CX > /dev/console 2>&1",
	"CMD:mkdir -p $mnt && hdiutil attach -readonly -nobrowse -mountpoint $mnt `"`$CX/$dmg`" > /dev/console 2>&1 && echo YDK-CX-ATTACHED > /dev/console",
	"CMD:mkdir -p `"`$PB/Cryptexes/$Which`" && ditto $mnt `"`$PB/Cryptexes/$Which`" && echo YDK-CX-DONE `$(du -sk `"`$PB/Cryptexes/$Which`") `$(ls -la `"`$PB/Cryptexes/$Which/$check`" | wc -l) > /dev/console || echo YDK-CX-FAIL > /dev/console",
	"CMD:ls -la `"`$PB/Cryptexes/$Which/$check`" > /dev/console 2>&1 && hdiutil detach $mnt > /dev/console 2>&1 && diskutil unmount `"`$PB`" > /dev/console 2>&1 && echo YDK-CX-UNMOUNTED > /dev/console"
)
foreach ($c in $cmds) {
	python $send $o $c | Out-Null
	Start-Sleep 10
}
"送った。ditto の終わり (YDK-CX-DONE か FAIL) を待つ"
while (-not $job.HasExited) {
	if ((Test-Path "$o/boot.log") -and (Select-String -Path "$o/boot.log" -Pattern 'YDK-CX-UNMOUNTED|YDK-CX-FAIL' -Quiet)) { break }
	Start-Sleep 20
}
Select-String -Path "$o/boot.log" -Pattern 'YDK-CX' | ForEach-Object Line
if (Select-String -Path "$o/boot.log" -Pattern 'YDK-CX-UNMOUNTED' -Quiet) {
	python $send $o 'CMD:shutdown -h now' | Out-Null
}
$job.WaitForExit(300000) | Out-Null
Get-Content "$o.out" -Tail 1
