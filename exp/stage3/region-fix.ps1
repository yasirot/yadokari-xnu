# 地域を日本に直す (2026-12-03): 設定アシスタントで国がアイスランド (Country IS、AppleLocale ja_IS、AppleLanguages の頭
# ja-IS) になり、入力ソースの既定がアイスランド語の配列になっていた (日本語の並びでアイスランドが国の一覧の先頭 [推測])。
# Recovery の GUI のターミナル (root) で、target.img の Data ボリュームの設定を直す:
# - /Library/Preferences/.GlobalPreferences と ~tomo の .GlobalPreferences: Country JP、AppleLocale ja_JP、AppleLanguages (ja-JP en)
# - 入力ソースの設定 com.apple.HIToolbox.plist (システムと tomo) は .ydkbak に退けて、地域の既定から作り直させる
#   pwsh -File exp\stage3\region-fix.ps1 [-Out regionfix] [-WaitGui 120]
# 印は /dev/console (= boot.log): YDK-RG-D、YDK-RG-SYS、YDK-RG-USER、YDK-RG-HIT、YDK-RG-DONE
param([string]$Out = 'regionfix', [int]$WaitGui = 120, [int]$Timeout = 3600)
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
$w = (Resolve-Path 'download\work').Path
$d = 'build/logs/2026-12-02-stage3'
$o = "$d/$Out"
$send = 'exp\debug-tools-2026-12-01\send.py'
Copy-Item "$w\backup-stage3a\nvram.bin" "$w\nvram-regionfix.bin" -Force
$play = (Resolve-Path build\play-s3).Path
$pargs = @('exp/debug-tools-2026-12-01/drive.py', '--out', $o, '--play', $play, '--timeout', "$Timeout", '--shot-every', '20',
	'--stop-regex', 'panic\(', '--stop-delay', '5', '--bootargs=-no_panic_dialog',
	'--args', "`"-NoRestart -TargetDisk $w\target.img -NvramFile $w\nvram-regionfix.bin`"")
$job = Start-Process -FilePath python -ArgumentList $pargs -NoNewWindow -PassThru -RedirectStandardOutput "$o.out" -RedirectStandardError "$o.err"
"GUI を待つ (画面の写しの明るさが 15 を超えてから $WaitGui 秒)"
$t0 = Get-Date
while (-not $job.HasExited -and ((Get-Date) - $t0).TotalSeconds -lt 1800) {
	$tsv = "$o/frames.tsv"
	if ((Test-Path $tsv) -and (Get-Content $tsv | Where-Object { [double](($_ -split "`t")[2]) -ge 15 })) { break }
	Start-Sleep 10
}
Start-Sleep $WaitGui
# Data ボリューム (Target - Data - Data) は Recovery の中で disk2s1 (vols の並び。disk2s2 が Preboot)。Recovery がもう
# /Volumes に付けていれば、そちらを使う。send.py は項目を ; でつなぐので、命令の中に ; は書けない (&& と行で分ける)
$cmds = @(
	'TERM',
	'CMD:D=/private/var/tmp/dv && mkdir -p $D',
	'CMD:mount_apfs /dev/disk2s1 $D > /dev/console 2>&1 || true',
	'CMD:[ -d $D/Users/tomo ] || D="/Volumes/Target - Data - Data"',
	'CMD:echo YDK-RG-D "$D" $(ls "$D/Users") > /dev/console',
	'CMD:G="$D/Library/Preferences/.GlobalPreferences" && defaults write "$G" Country JP && defaults write "$G" AppleLocale ja_JP && defaults write "$G" AppleLanguages -array ja-JP en && chmod 644 "$G.plist" && echo YDK-RG-SYS $(defaults read "$G" Country) $(defaults read "$G" AppleLocale) $(ls -l "$G.plist") > /dev/console',
	'CMD:U="$D/Users/tomo/Library/Preferences/.GlobalPreferences" && defaults write "$U" AppleLocale ja_JP && defaults write "$U" AppleLanguages -array ja-JP en && chown 501:20 "$U.plist" && chmod 600 "$U.plist" && echo YDK-RG-USER $(defaults read "$U" AppleLocale) $(ls -l "$U.plist") > /dev/console',
	'CMD:H="$D/Library/Preferences/com.apple.HIToolbox.plist" && mv "$H" "$H.ydkbak"',
	'CMD:H="$D/Users/tomo/Library/Preferences/com.apple.HIToolbox.plist" && mv "$H" "$H.ydkbak"',
	'CMD:echo YDK-RG-HIT $(ls "$D/Library/Preferences" "$D/Users/tomo/Library/Preferences" | grep HIToolbox) > /dev/console',
	'CMD:sync && diskutil unmount "$D" > /dev/console 2>&1',
	'CMD:echo YDK-RG-DONE > /dev/console'
)
foreach ($c in $cmds) {
	python $send $o $c | Out-Null
	Start-Sleep 10
}
"送った。YDK-RG-DONE を待つ"
while (-not $job.HasExited) {
	if ((Test-Path "$o/boot.log") -and (Select-String -Path "$o/boot.log" -Pattern 'YDK-RG-DONE' -Quiet)) { break }
	Start-Sleep 10
}
Select-String -Path "$o/boot.log" -Pattern 'YDK-RG' | ForEach-Object Line
if (Select-String -Path "$o/boot.log" -Pattern 'YDK-RG-DONE' -Quiet) {
	python $send $o 'CMD:shutdown -h now' | Out-Null
}
$job.WaitForExit(300000) | Out-Null
Get-Content "$o.out" -Tail 1
