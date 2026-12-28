# SPDX-License-Identifier: MIT
# iOS 27.3.1 IPSW を展開したフォルダ (-IpswDir) から bootable な APFS ディスク (target.img) を構築する。
# WSL には一切触れず、build\play-a64\ydkd-xnu.exe で Recovery (basesystem26.img:ro) を直接駆動する。
param(
	[Parameter(Mandatory)][string]$IpswDir,
	[int]$SizeGB = 48,
	[string]$OutImage = '',
	[int]$Cpus = 6,
	[int]$Mem = 6144,
	[int]$TimeoutSec = 900
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
Set-Location $repo

$IpswDir = (Resolve-Path $IpswDir).Path
if (-not $OutImage) { $OutImage = Join-Path $IpswDir 'target.img' }
if (-not (Test-Path $OutImage)) {
	python -I tools\aea\ipsw-fetch.py mksparse-gpt (Join-Path $IpswDir 'os.dmg') $OutImage $SizeGB
	if ($LASTEXITCODE) { throw 'mksparse-gpt failed' }
}

$targetBytes = [int64]$SizeGB * 1GB
$head = @'
#!/bin/sh
mkdir /private/var/tmp/ydk/lock 2>/dev/null || exit 0
exec >/dev/console 2>&1
echo YDK-JOB-START
PAY=$(cat /private/var/tmp/ydk/dev)
RAW=${PAY%1}
fail() { echo "YDK-JOB-FAIL $*"; sync; shutdown -h now; exit 1; }
done_ok() { sync; echo YDK-JOB-OK; shutdown -h now; exit 0; }

'@
$go = @'
set -x
TARGET_BYTES=__TARGET_BYTES__
TDEV=
for d in /dev/disk?; do
  diskutil info $d | grep -q "($TARGET_BYTES Bytes)" && TDEV=${d#/dev/}
done
[ -n "$TDEV" ] || { diskutil list; fail "target disk not found"; }
synth() { diskutil list | awk -v p="${TDEV}s2" '/Physical Store/ && $0 ~ p {print prev} {if ($1 ~ /^\/dev\/disk/) prev=$1}' | sed 's|^/dev/||'; }
SYNTH=$(synth)
[ -n "$SYNTH" ] || { diskutil list; fail "container not found"; }
vol() { diskutil list /dev/$SYNTH | awk -v n="$1" '/APFS Volume/ && index($0, "APFS Volume " n " ") {print $NF; exit}'; }
SYSVOL=$(diskutil list /dev/$SYNTH | awk '/APFS Volume/ {print $NF; exit}')
[ -n "$SYSVOL" ] || { diskutil list; fail "System volume not found"; }
T=/private/var/tmp
SYS=$T/ios_sys
DATA=$T/ios_data
PB=$T/ios_pb
mkdir -p $SYS $DATA $PB

PART=$(diskutil info /dev/${TDEV}s2 | sed -n 's/.*Disk Size:.*(\([0-9]*\) Bytes).*/\1/p')
if [ "$PART" -lt $((TARGET_BYTES - 1073741824)) ]; then
  diskutil apfs resizeContainer /dev/${TDEV}s2 0 || fail resizeContainer
fi
diskutil unmount force /dev/$SYSVOL

[ -n "$(vol Preboot)" ] || diskutil apfs addVolume /dev/$SYNTH APFS Preboot -role B -nomount || fail "addVolume Preboot"
[ -n "$(vol Data)" ] || diskutil apfs addVolume /dev/$SYNTH APFS Data -role D -nomount || fail "addVolume Data"
[ -n "$(vol VM)" ] || diskutil apfs addVolume /dev/$SYNTH APFS VM -role V -nomount || fail "addVolume VM"
[ -n "$(vol xART)" ] || diskutil apfs addVolume /dev/$SYNTH APFS xART -nomount || fail "addVolume xART"
[ -n "$(vol Baseband-Data)" ] || diskutil apfs addVolume /dev/$SYNTH APFS Baseband-Data -nomount || fail "addVolume Baseband-Data"
[ -n "$(vol Update)" ] || diskutil apfs addVolume /dev/$SYNTH APFS Update -nomount || fail "addVolume Update"
[ -n "$(vol Hardware)" ] || diskutil apfs addVolume /dev/$SYNTH APFS Hardware -nomount || fail "addVolume Hardware"
diskutil list /dev/$SYNTH

DATAVOL=$(vol Data)
PBVOL=$(vol Preboot)
[ -n "$DATAVOL" ] && [ -n "$PBVOL" ] || fail "Data or Preboot missing"
SYSUUID=$(diskutil info /dev/$SYSVOL | awk '/Volume UUID:/ {print $NF}')
[ ${#SYSUUID} = 36 ] || fail "SYSUUID"

diskutil unmount force /dev/$DATAVOL
diskutil unmount force /dev/$PBVOL
mount_apfs -o rdonly /dev/$SYSVOL $SYS || fail "mount System"
mount_apfs /dev/$DATAVOL $DATA || fail "mount Data"
mount_apfs /dev/$PBVOL $PB || fail "mount Preboot"

if [ ! -f $PB/.ydk-ios-data-done ]; then
  ditto $SYS/private/var $DATA || fail "ditto /private/var"
  mkdir -p $DATA/wireless/baseband_data $DATA/MobileSoftwareUpdate $DATA/hardware $DATA/tmp $DATA/run $DATA/boot $DATA/mobile/tmp
  chmod 1777 $DATA/tmp $DATA/mobile/tmp
  mkdir -p $DATA/db/com.apple.xpc.launchd
  touch $PB/.ydk-ios-data-done
fi

ST=$PB/.ydk-stage
rm -rf $ST
mkdir -p $ST
dd if=$PAY bs=1m 2>/dev/null | tar -xf - -C $ST
ST=$ST/ydk

G=$PB/$SYSUUID
C=$G/cryptex1/current
CS=System/Library/CoreServices
mkdir -p $G/usr/standalone $G/$CS $C $PB/Cryptexes/OS $PB/Cryptexes/App $PB/Cryptexes/ExclaveOS $PB/Cryptexes/Supplemental $PB/Cryptexes/Incoming/OS $PB/Cryptexes/Incoming/App
cp $ST/os.root_hash $G/usr/standalone/OS.dmg.root_hash || fail "os.root_hash"
cp $SYS/$CS/SystemVersion.plist $G/$CS/SystemVersion.plist || fail "SystemVersion"
cp $SYS/$CS/SystemVersion.plist $C/SystemVersion.plist
cp $ST/BuildManifest.plist $C/BuildManifest.plist
for k in os app; do
  cp $ST/cryptex-$k.root_hash $C/$k.dmg.root_hash || fail "$k root_hash"
  cp $ST/cryptex-$k.trustcache $C/$k.dmg.trustcache || fail "$k trustcache"
done
printf '\x30\x09\x16\x04IM4M\x02\x01\x00' > $C/apticket.d93ap.im4m
printf '\x30\x09\x16\x04IM4M\x02\x01\x00' > $C/apticket.x86legacyap.im4m
dd if=${RAW}2 of=$C/os.dmg bs=1m || fail "copy os.dmg"
dd if=${RAW}3 of=$C/app.dmg bs=1m || fail "copy app.dmg"
rm -f $C/os.clone.dmg
cp -c $C/os.dmg $C/os.clone.dmg || fail "clone os.dmg"
rm -rf $PB/.ydk-stage
ls -la $C $DATA
umount $SYS
umount $DATA || fail "umount Data"
umount $PB || fail "umount Preboot"
diskutil unmountDisk force /dev/$SYNTH
done_ok
'@
$go = ($head + $go.Replace('__TARGET_BYTES__', "$targetBytes")) -replace "`r`n", "`n"

$log = Join-Path $repo ("build\logs\ios-mkdisk-{0}" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
$stage = Join-Path $log 'stage'
New-Item -ItemType Directory -Force $stage | Out-Null
foreach ($f in 'BuildManifest.plist', 'os.root_hash', 'cryptex-os.root_hash', 'cryptex-os.trustcache', 'cryptex-app.root_hash', 'cryptex-app.trustcache') {
	Copy-Item (Join-Path $IpswDir $f) $stage
}
[IO.File]::WriteAllText("$stage\go.sh", $go, (New-Object Text.UTF8Encoding $false))

$pay = Join-Path $IpswDir '_payload.img'
Write-Host "[mkdisk] Building payload $pay..."
python -I "$repo\tools\aea\ipsw-host.py" mkpayload $pay $stage (Join-Path $IpswDir 'cryptex-os.dmg') (Join-Path $IpswDir 'cryptex-app.dmg')
if ($LASTEXITCODE) { throw 'mkpayload failed' }

$play = Join-Path $repo 'build\play-a64'
$work = Join-Path $repo 'download\work'
$inp = Join-Path $log 'input.txt'
$fbd = Join-Path $log 'fb.bmp'
$nvr = Join-Path $log 'nvram.bin'
$boot = Join-Path $log 'boot.log'
$errf = Join-Path $log 'play.log'
New-Item -ItemType File $inp -Force | Out-Null

$argv = @(
	'--boot', "--watchdog=$TimeoutSec", "--mem=$Mem", "--cpus=$Cpus",
	'"--boot-args=rd=disk0s1 ydk_recovery=1 ydk_lang=ja:0 -no_panic_dialog"',
	"--disk=$work\basesystem26.img:ro",
	"--patchdir=$work\bs26",
	"--rtpatch=$work\rtpatch",
	"--nvram=$nvr",
	"--disk=$OutImage",
	"--disk=$pay",
	"--kextdir=$play\xnu-kexts",
	"--kextdir=$play\gfx-kexts",
	"--kextdir=$play\hid-kexts",
	"--kextdir=$work\hid26",
	"--kextdir=$work\kdk26-kc",
	"--kextdir=$work\kdk26-apfs",
	"--kextdir=$work\kdk26-di",
	"--kextdir=$work\kdk26-fsc",
	'--fb=1280x800',
	"$play\xnu.dylib"
)

$env:YDK_PLAIN = '1'
$env:YDK_TRAP = 'debug'
$env:YDK_FB_MINIMIZED = '1'
$env:YDK_INPUT_FILE = $inp
$env:YDK_FB_DUMP = $fbd
$env:YDK_FB_DUMP_EVERY = '4'

$sendpy = Join-Path $repo 'exp\debug-tools-2026-12-01\send.py'
$lines = @(
	'mkdir -p /private/var/tmp/ydk',
	'for d in /dev/rdisk*s1',
	'do [ "$(dd if=$d bs=4096 count=1 2>/dev/null | head -c 9)" = ydk/go.sh ] && dd if=$d bs=1m 2>/dev/null | tar -xqf - -C /private/var/tmp ydk/go.sh && echo $d > /private/var/tmp/ydk/dev',
	'done',
	'sh /private/var/tmp/ydk/go.sh'
)

Write-Host "[mkdisk] Launching Recovery (log: $log)..."
$proc = Start-Process -FilePath "$play\ydkd-xnu.exe" -ArgumentList $argv -WorkingDirectory $play -WindowStyle Hidden -PassThru `
	-RedirectStandardOutput $boot -RedirectStandardError $errf
$t0 = Get-Date
$started = $false; $litAt = $null; $next = $null; $tries = 0
try {
	while (-not $proc.WaitForExit(2000)) {
		$el = ((Get-Date) - $t0).TotalSeconds
		if ($el -gt $TimeoutSec) {
			Write-Host "[mkdisk] Timeout!"
			break
		}
		if (-not $started) {
			if ((Test-Path $boot) -and (Select-String -Path $boot -Pattern 'YDK-JOB-START' -Quiet -ErrorAction SilentlyContinue)) {
				$started = $true
				Write-Host ("  [Recovery] go.sh started ({0}s)" -f [int]$el)
				continue
			}
			if ($null -eq $litAt) {
				$bmp = Get-ChildItem $log -Filter 'fb-*.bmp' -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
				if ($bmp) {
					$avg = [double](python -I -c "b=open(r'$($bmp.FullName)','rb').read(); s=b[54::256]; print(sum(s)/max(len(s),1))")
					if ($avg -ge 15) {
						$litAt = $el
						$next = $el + 8
						Write-Host ("  [Recovery] screen lit avg={0:F1} ({1}s)" -f $avg, [int]$el)
					}
				}
			} elseif ($el -ge $next) {
				if (++$tries -gt 12) { throw "Failed to start go.sh in Recovery terminal ($log)" }
				Write-Host ("  [Recovery] sending TERM + commands (try {0}, {1}s)" -f $tries, [int]$el)
				python $sendpy $log 'TERM' | Out-Null
				Start-Sleep 4
				foreach ($l in $lines) { python $sendpy $log "CMD:$l" | Out-Null; Start-Sleep -Milliseconds 600 }
				$next = ((Get-Date) - $t0).TotalSeconds + 20
			}
		}
	}
} finally {
	if (-not $proc.HasExited) {
		Add-Content $inp 'S'
		if (-not $proc.WaitForExit(15000)) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue }
	}
	Remove-Item $pay, "$pay.ydkread", "$OutImage.ydkread" -Force -ErrorAction SilentlyContinue
	Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
}

$marks = if (Test-Path $boot) { @(Select-String -Path $boot -Pattern 'YDK-JOB-(OK|FAIL.*)' | Where-Object { $_.Line -notmatch 'echo' } | ForEach-Object { $_.Matches[0].Value }) } else { @() }
Write-Host ("  [Recovery] exited rc={0} ({1}s): {2}" -f $proc.ExitCode, [int]((Get-Date) - $t0).TotalSeconds, ($marks -join ' '))
if ($marks -notcontains 'YDK-JOB-OK') {
	if (Test-Path $boot) { Get-Content $boot -Tail 40 | Write-Host }
	throw "Recovery job did not complete OK ($boot)"
}

Write-Host '[mkdisk] Patching iOS APFS volume roles...'
python -I exp\ios\patch-roles.py $OutImage
if ($LASTEXITCODE) { throw 'patch-roles.py failed' }
python -I exp\stage3\apfsr.py $OutImage vols
Write-Host "Done: $OutImage"
