# 機種の情報 (--smbios) を入れてハードウェアの UUID が利用者の Mac のものに変わった後: tomo の ByHost の設定 (前の UUID の
# 名前。MiniBuddy を出さない com.apple.loginwindow の MiniBuddyLaunch など) を新しい UUID の名前に写す。写さないと、
# ログインの後にユーザーの設定アシスタント (MiniBuddy) がまた出る (g10a、2026-12-03)。
# Recovery の GUI のターミナル (root) で、Recovery も同じ機種の情報で起こし、新しい UUID は Recovery の中の ioreg から取る
# (値は入力にも記録にも出さない。出すのは長さと数だけ)。internal/design/smbios.md
#   pwsh -File exp\stage3\byhost-fix.ps1 [-Out byhostfix] [-SmbiosFile download\smbios.txt] [-OldUuid 2F8B3C11-...]
# 印は /dev/console (= boot.log): YDK-BH-D、YDK-BH-NEW、YDK-BH-DONE
param([string]$Out = 'byhostfix', [int]$WaitGui = 120, [int]$Timeout = 3600, [string]$SmbiosFile = 'download\smbios.txt',
	[string]$OldUuid = '2F8B3C11-0C6E-5B43-9372-1222C89ABA20')
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
$w = (Resolve-Path 'download\work').Path
$d = 'build/logs/2026-12-02-stage3'
$o = "$d/$Out"
$send = 'exp\debug-tools-2026-12-01\send.py'
$sm = (Resolve-Path $SmbiosFile).Path
Copy-Item "$w\backup-stage3a\nvram.bin" "$w\nvram-byhostfix.bin" -Force
$play = (Resolve-Path build\play-s3).Path
$pargs = @('exp/debug-tools-2026-12-01/drive.py', '--out', $o, '--play', $play, '--timeout', "$Timeout", '--shot-every', '20',
	'--stop-regex', 'panic\(', '--stop-delay', '5', '--bootargs=-no_panic_dialog',
	'--args', "`"-NoRestart -TargetDisk $w\target.img -NvramFile $w\nvram-byhostfix.bin -SmbiosFile $sm`"")
$job = Start-Process -FilePath python -ArgumentList $pargs -NoNewWindow -PassThru -RedirectStandardOutput "$o.out" -RedirectStandardError "$o.err"
"GUI を待つ (画面の写しの明るさが 15 を超えてから $WaitGui 秒)"
$t0 = Get-Date
while (-not $job.HasExited -and ((Get-Date) - $t0).TotalSeconds -lt 1800) {
	$tsv = "$o/frames.tsv"
	if ((Test-Path $tsv) -and (Get-Content $tsv | Where-Object { [double](($_ -split "`t")[2]) -ge 15 })) { break }
	Start-Sleep 10
}
Start-Sleep $WaitGui
# send.py は項目を ; でつなぐので、命令の中に ; は書けない (&& と行で分ける)。写すのは「古い名前 新しい名前」の組を
# sed で作って xargs -n2 cp -p に渡す (for の ; を避ける)。新しい名前のファイルが既にあれば (g10a のログインで作られた)、
# 古い方で上書きする
$cmds = @(
	'TERM',
	'CMD:D=/private/var/tmp/dv && mkdir -p $D',
	'CMD:mount_apfs /dev/disk2s1 $D > /dev/console 2>&1 || true',
	'CMD:[ -d $D/Users/tomo ] || D="/Volumes/Target - Data - Data"',
	'CMD:echo YDK-BH-D "$D" $(ls "$D/Users") > /dev/console',
	'CMD:NEW=$(ioreg -rd1 -c IOPlatformExpertDevice | awk -F''"'' ''/IOPlatformUUID/ {print $4}'') && echo YDK-BH-NEW ${#NEW} > /dev/console',
	"CMD:B=`"`$D/Users/tomo/Library/Preferences/ByHost`" && echo YDK-BH-OLD `$(ls `"`$B`" | grep -c $OldUuid) > /dev/console",
	"CMD:[ `${#NEW} = 36 ] && ls `"`$B`" | grep $OldUuid | sed -e p -e `"s/$OldUuid/`$NEW/`" | (cd `"`$B`" && xargs -n2 cp -p) && echo YDK-BH-COPIED > /dev/console",
	"CMD:echo YDK-BH-DONE `$(ls `"`$B`" | grep -c `"`$NEW`") > /dev/console",
	'CMD:sync && diskutil unmount "$D" > /dev/console 2>&1'
)
foreach ($c in $cmds) {
	python $send $o $c | Out-Null
	Start-Sleep 10
}
"送った。YDK-BH-DONE を待つ"
while (-not $job.HasExited) {
	if ((Test-Path "$o/boot.log") -and (Select-String -Path "$o/boot.log" -Pattern 'YDK-BH-DONE' -Quiet)) { break }
	Start-Sleep 10
}
Start-Sleep 15
Select-String -Path "$o/boot.log" -Pattern 'YDK-BH' | ForEach-Object Line
if (Select-String -Path "$o/boot.log" -Pattern 'YDK-BH-DONE' -Quiet) {
	python $send $o 'CMD:shutdown -h now' | Out-Null
}
$job.WaitForExit(300000) | Out-Null
Get-Content "$o.out" -Tail 1
