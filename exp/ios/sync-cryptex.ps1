# SPDX-License-Identifier: MIT
# target.img の Preboot/Cryptexes/{OS,App} に cryptex-os.dmg (dyld_shared_cache 除く) と cryptex-app.dmg の中身を配置する。
param(
	[Parameter(Mandatory)][string]$IpswDir,
	[int]$SizeGB = 48,
	[string]$OutImage = '',
	[int]$Cpus = 6,
	[int]$Mem = 6144,
	[int]$TimeoutSec = 420
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
Set-Location $repo

$IpswDir = (Resolve-Path $IpswDir).Path
if (-not $OutImage) { $OutImage = Join-Path $IpswDir 'target.img' }
$cosDmg = Join-Path $IpswDir 'cryptex-os.dmg'
$cappDmg = Join-Path $IpswDir 'cryptex-app.dmg'
foreach ($p in $OutImage, $cosDmg, $cappDmg) {
	if (-not (Test-Path $p)) { throw "$p not found" }
}

$targetBytes = [int64]$SizeGB * 1GB
$head = @'
#!/bin/sh
mkdir /private/var/tmp/ydk/lock 2>/dev/null || exit 0
exec >/dev/console 2>&1
echo YDK-JOB-START
fail() { echo "YDK-JOB-FAIL $*"; sync; shutdown -h now; exit 1; }
done_ok() { sync; echo YDK-JOB-OK; shutdown -h now; exit 0; }

'@
$go = @'
set -x
COS=/Volumes/RaveC24C101.D93SystemCryptex
CAPP=/Volumes/AppCryptex
SYS=/Volumes/RaveC24C101.D93OS
[ -d "$SYS" ] || { ls -la /Volumes; fail "System not mounted"; }
[ -d "$COS" ] || { ls -la /Volumes; fail "SystemCryptex not mounted"; }
[ -d "$CAPP" ] || { ls -la /Volumes; fail "AppCryptex not mounted"; }

SYSDEV=$(df "$SYS" | awk 'NR==2 {print $1}')
PBDEV=${SYSDEV%1}2
PB=/private/var/tmp/ios_pb
mkdir -p "$PB"
diskutil unmount force "$PBDEV" 2>/dev/null
mount_apfs "$PBDEV" "$PB" || fail "mount Preboot $PBDEV"

OSDST=$PB/Cryptexes/OS
APPDST=$PB/Cryptexes/App
mkdir -p "$OSDST/System/Library" "$APPDST"

[ -d "$COS/usr" ] && { ditto "$COS/usr" "$OSDST/usr" || fail "ditto cos/usr"; }
[ -d "$COS/System/DriverKit" ] && { ditto "$COS/System/DriverKit" "$OSDST/System/DriverKit" || fail "ditto cos/DriverKit"; }
for sub in "$COS"/System/Library/*; do
  base=$(basename "$sub")
  [ "$base" = "Caches" ] && continue
  ditto "$sub" "$OSDST/System/Library/$base" || fail "ditto cos/System/Library/$base"
done
mkdir -p "$OSDST/System/Library/Caches/com.apple.dyld"

ditto "$CAPP" "$APPDST" || fail "ditto AppCryptex"

ls -la "$OSDST/usr/lib/libobjc-trampolines.dylib" "$OSDST/System/Library/PrivateFrameworks/PlugInKitDaemon.framework" "$APPDST/usr/libexec"
umount "$PB" || fail "umount Preboot"
done_ok
'@
$go = ($head + $go.Replace('__TARGET_BYTES__', "$targetBytes")) -replace "`r`n", "`n"

$log = Join-Path $repo ("build\logs\ios-cryptex-{0}" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
$stage = Join-Path $log 'stage'
New-Item -ItemType Directory -Force $stage | Out-Null
[IO.File]::WriteAllText("$stage\go.sh", $go, (New-Object Text.UTF8Encoding $false))

$pay = Join-Path $IpswDir '_payload_cryptex.img'
Write-Host "[sync-cryptex] Building tiny payload $pay..."
python -I "$repo\tools\aea\ipsw-host.py" mkpayload $pay $stage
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
	'"--boot-args=rd=disk0s1 ydk_recovery=1 ydk_unauth_root=1 ydk_lang=ja:0 -no_panic_dialog"',
	"--disk=$work\basesystem26.img:ro",
	"--patchdir=$work\bs26",
	"--rtpatch=$work\rtpatch",
	"--nvram=$nvr",
	"--disk=$OutImage",
	"--disk=${cosDmg}:ro",
	"--disk=${cappDmg}:ro",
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
	'do tar -xf $d -C /private/var/tmp ydk/go.sh 2>/dev/null',
	'done',
	'sh /private/var/tmp/ydk/go.sh'
)

Write-Host "[sync-cryptex] Launching Recovery (log: $log)..."
$proc = Start-Process -FilePath "$play\ydkd-xnu.exe" -ArgumentList $argv -WorkingDirectory $play -WindowStyle Hidden -PassThru `
	-RedirectStandardOutput $boot -RedirectStandardError $errf
$t0 = Get-Date
$started = $false; $litAt = $null; $next = $null; $tries = 0
try {
	while (-not $proc.HasExited) {
		Start-Sleep -Seconds 2
		$el = ((Get-Date) - $t0).TotalSeconds
		if ($el -gt $TimeoutSec) { Write-Host '[sync-cryptex] Timeout!'; break }
		if (-not $started) {
			if ((Test-Path $boot) -and (Select-String -Path $boot -Pattern 'YDK-JOB-START' -Quiet -ErrorAction SilentlyContinue)) {
				$started = $true
				Write-Host ("  [Recovery] go.sh started ({0}s)" -f [int]$el)
				continue
			}
			if ($null -eq $litAt) {
				$bmp = Get-ChildItem $log -Filter 'fb-*.bmp' -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
				if ($bmp) {
					$bytes = [IO.File]::ReadAllBytes($bmp.FullName)
					$sum = 0L; $cnt = 0
					for ($i = 54; $i -lt $bytes.Length; $i += 256) { $sum += $bytes[$i]; $cnt++ }
					$avg = if ($cnt -gt 0) { $sum / [double]$cnt } else { 0.0 }
					if ($avg -ge 15) {
						$litAt = $el
						$next = $el + 85
						Write-Host ("  [Recovery] screen lit avg={0:F1} ({1}s)" -f $avg, [int]$el)
					}
				}
			} elseif ($el -ge $next) {
				if (++$tries -gt 12) { throw "Failed to start go.sh in Recovery terminal ($log)" }
				Write-Host ("  [Recovery] sending TERM + commands (try {0}, {1}s)" -f $tries, [int]$el)
				python $sendpy $log 'TERM' | Out-Null
				Start-Sleep 4
				foreach ($l in $lines) { python $sendpy $log "CMD:$l" | Out-Null; Start-Sleep -Milliseconds 600 }
				$next = ((Get-Date) - $t0).TotalSeconds + 25
			}
		}
	}
} finally {
	if (-not $proc.HasExited) {
		Add-Content $inp 'S'
		if (-not $proc.WaitForExit(15000)) { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue }
	}
	Remove-Item $pay, "$pay.ydkread", "$OutImage.ydkread", "$cosDmg.ydkread", "$cappDmg.ydkread" -Force -ErrorAction SilentlyContinue
	Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
}

$marks = if (Test-Path $boot) { @(Select-String -Path $boot -Pattern 'YDK-JOB-(OK|FAIL.*)' | Where-Object { $_.Line -notmatch 'echo' } | ForEach-Object { $_.Matches[0].Value }) } else { @() }
Write-Host ("  [Recovery] exited rc={0} ({1}s): {2}" -f $proc.ExitCode, [int]((Get-Date) - $t0).TotalSeconds, ($marks -join ' '))
if ($marks -notcontains 'YDK-JOB-OK') {
	if (Test-Path $boot) { Get-Content $boot -Tail 40 | Write-Host }
	throw "Recovery job did not complete OK ($boot)"
}
Write-Host "Done syncing Cryptexes/OS and Cryptexes/App into $OutImage!"
