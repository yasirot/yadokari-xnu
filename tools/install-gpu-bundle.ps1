# SPDX-License-Identifier: MIT
# Metal の GPU の bundle (reims-graphics.bundle。Mac で作った tgz を tools/mkfatimg.py で FAT のディスクにしたもの) を、
# 入れた macOS の Data ボリュームの /Library/GPUBundles に置く。Recovery を 1 回起こし、ターミナルに打たせる (drive.py と
# send.py)。internal/design/metal-stage1.md。前の形 exp/metal/install-bundle.ps1 を、イメージと UUID を引数と bootinfo から取る形に
# したもの (前は download\work\target.img、Data は disk2s1、ユーザー tomo の有無で探す、と決め打ち)。
#   pwsh -File tools\install-gpu-bundle.ps1 -Image <img> -Nvram <nvram.bin> [-Fat <reims-bundle-fat.img>]
# 本物の Mac には無い起動 (本物は GPU の bundle を OS が持つ)。internal/todo/plan-install.md の「残る外れ」。
# - Data ボリュームは Recovery の中で UUID (bootinfo の group) で探す (diskutil info の Volume UUID)。付いていなければ
#   mount_apfs で付け、付いていればその場所を使う
# - NVRAM は使い捨ての写しを渡す。-Nvram のファイルは変えない。打たせるコマンドに ; は使えない (send.py の区切り)
# - 印は /dev/console (drive.py の boot.log): YDK-RB-DEV、YDK-RB-SRC、YDK-RB-OK、YDK-RB-CS-OK、YDK-RB-DONE
# 記録は <イメージの横>\gpubundle-<日時>\
param([Parameter(Mandatory = $true)][string]$Image, [Parameter(Mandatory = $true)][string]$Nvram, [string]$Fat = '',
	[int]$WaitGui = 90, [int]$Timeout = 3600, [switch]$NvramInPlace)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu が動いている' }
if (Get-Process vmmemWSL -ErrorAction SilentlyContinue) { throw 'WSL2 が動いている。wsl --shutdown してから起こす' }
$Image = (Resolve-Path $Image).Path
if (-not $Fat) {
	$Fat = Get-ChildItem 'download\reims' -Directory | ForEach-Object { Join-Path $_.FullName 'reims-bundle-fat.img' } |
		Where-Object { Test-Path $_ } | Select-Object -First 1
	if (-not $Fat) { throw 'reims-bundle-fat.img が無い (download\reims\<commit>\。tools/mkfatimg.py で作る)' }
}
$fatPath = (Resolve-Path $Fat).Path
$info = @{}
foreach ($l in @(python -I exp\stage3\apfsr.py $Image bootinfo 2>&1)) { if ("$l" -match '^(\w+)=(.*)$') { $info[$Matches[1]] = $Matches[2] } }
if (-not $info.group) { throw "イメージから Data (グループ) の UUID が読めない: $Image" }
$grp = $info.group
$o = Join-Path (Split-Path -Parent $Image) ("gpubundle-{0}" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force $o | Out-Null
# -NvramInPlace: -Nvram のファイルにそのまま書かせる (AMFIKEYS.TXT の NVRAM の変数を残すため。internal/todo/plan-real-amfi.md)
if ($NvramInPlace) { $nv = (Resolve-Path $Nvram).Path } else { $nv = Join-Path $o 'nvram-bundle.bin'; Copy-Item $Nvram $nv }
Write-Host "Data $grp、bundle $fatPath。記録 $o"
$send = 'exp\debug-tools-2026-12-01\send.py'
$play = (Resolve-Path build\play-s3).Path
$pargs = @('exp/debug-tools-2026-12-01/drive.py', '--out', $o, '--play', $play, '--timeout', "$Timeout", '--shot-every', '20',
	'--stop-regex', 'panic\(', '--stop-delay', '5', '--bootargs=-no_panic_dialog',
	'--args', "`"-NoRestart -TargetDisk $Image -NvramFile $nv -ExtraDisk $fatPath`"")
$job = Start-Process -FilePath python -ArgumentList $pargs -NoNewWindow -PassThru -RedirectStandardOutput "$o\drive.out" -RedirectStandardError "$o\drive.err"
Write-Host "GUI を待つ (画面の写しの明るさが 15 を超えてから $WaitGui 秒)"
$t0 = Get-Date
while (-not $job.HasExited -and ((Get-Date) - $t0).TotalSeconds -lt 1800) {
	$tsv = "$o\frames.tsv"
	if ((Test-Path $tsv) -and (Get-Content $tsv | Where-Object { [double](($_ -split "`t")[2]) -ge 15 })) { break }
	Start-Sleep 10
}
if ($job.HasExited) { throw "Recovery が先に終わった ($o)" }
Start-Sleep $WaitGui
# シェルの $ は @ で書いて最後に替える (PowerShell の文字列の $ を避ける)
$lines = @(
	'DDEV=@(ls /dev/disk*s* | xargs -I{} sh -c "diskutil info {} 2>/dev/null | grep -q ''Volume UUID: *GRPUUID'' && echo {}" | head -1) && echo YDK-RB-DEV @DDEV > /dev/console',
	'D=/private/var/tmp/dv && mkdir -p @D && mount_apfs @DDEV @D > /dev/console 2>&1 || D=@(diskutil info @DDEV | sed -n "s/.*Mount Point: *//p")',
	'echo YDK-RB-D "@D" > /dev/console',
	'F=/Volumes/REIMS && mkdir -p /private/var/tmp/rf',
	'[ -f @F/REIMS.TGZ ] || F=/private/var/tmp/rf',
	'[ -f @F/REIMS.TGZ ] || mount_msdos -o rdonly /dev/disk3 @F || mount_msdos -o rdonly /dev/disk4 @F || mount_msdos -o rdonly /dev/disk1 @F || mount_msdos -o rdonly /dev/disk5 @F || true',
	'echo YDK-RB-SRC "@D" "@F" @(ls -l @F) > /dev/console',
	'mkdir -p "@D/Library/GPUBundles" && tar -xzf @F/REIMS.TGZ -C "@D/Library/GPUBundles" && chown -R 0:0 "@D/Library/GPUBundles/reims-graphics.bundle" && echo YDK-RB-OK > /dev/console',
	'codesign -v "@D/Library/GPUBundles/reims-graphics.bundle" > /dev/console 2>&1 && echo YDK-RB-CS-OK > /dev/console',
	# FAT に AMFIKEYS.TXT (tools/mkamfikey.sh の amfikeys.txt) があれば、本物の AMFI が信じる鍵を NVRAM に置く
	'[ -f @F/AMFIKEYS.TXT ] && nvram -f @F/AMFIKEYS.TXT > /dev/console 2>&1 && echo YDK-RB-NV-OK @(nvram -p | grep -c AMFITrustedKeys) > /dev/console || true',
	'sync && echo YDK-RB-DONE > /dev/console'
)
python $send $o 'TERM' | Out-Null
Start-Sleep 10
foreach ($l in $lines) {
	$c = ($l -replace 'GRPUUID', $grp) -replace '@\(', '$(' -replace '@(DDEV|D|F)\b', '$$$1'
	python $send $o "CMD:$c" | Out-Null
	Start-Sleep 10
}
Write-Host '送った。YDK-RB-DONE を待つ'
$boot = "$o\boot.log"
while (-not $job.HasExited) {
	if ((Test-Path $boot) -and (Select-String -Path $boot -Pattern 'YDK-RB-DONE' -Quiet)) { break }
	Start-Sleep 10
}
if (Test-Path $boot) { Select-String -Path $boot -Pattern 'YDK-RB' | ForEach-Object { $_.Line } }
if (-not $job.HasExited) { python $send $o 'CMD:shutdown -h now' | Out-Null }
$job.WaitForExit(300000) | Out-Null
$chk = @(python -I exp\stage3\apfsr.py $Image ls "$($info.name) - Data" /Library/GPUBundles 1 2>&1) -join "`n"
if ($chk -notmatch 'reims-graphics\.bundle') { throw "GPU の bundle が Data に無い ($o)" }
Write-Host 'GPU の bundle を置いた'
