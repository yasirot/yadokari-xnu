# SPDX-License-Identifier: MIT
# target.img の Data:/staged_system_apps を RaveC24C101.D93OS:/private/var/staged_system_apps から復元し、
# 失敗済みの placeholder 群と installd/datamigrator の状態ファイルを消去する。
# 注意: 入っているアプリ (containers/Bundle/Application) も消える。作り立てのディスクにだけ使う。
param(
	[Parameter(Mandatory)][string]$IpswDir,
	[string]$OutImage = '',
	[int]$Cpus = 6,
	[int]$Mem = 6144,
	[int]$TimeoutSec = 660
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
Set-Location $repo

$IpswDir = (Resolve-Path $IpswDir).Path
if (-not $OutImage) { $OutImage = Join-Path $IpswDir 'target.img' }
if (-not (Test-Path $OutImage)) { throw "$OutImage not found" }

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
SYS=/Volumes/RaveC24C101.D93OS
[ -d "$SYS/private/var/staged_system_apps" ] || { ls -la /Volumes; fail "System staged_system_apps not found"; }

SYSDEV=$(df "$SYS" | awk 'NR==2 {print $1}')
SYNTH=${SYSDEV%s*}
DATADEV=$(diskutil list "$SYNTH" | awk '/APFS Volume Data / {print "/dev/" $NF; exit}')
[ -n "$DATADEV" ] || { diskutil list "$SYNTH"; fail "Data volume not found"; }

DATA=/private/var/tmp/ios_data
mkdir -p "$DATA"
diskutil unmount force "$DATADEV" 2>/dev/null
mount_apfs "$DATADEV" "$DATA" || fail "mount Data $DATADEV"

rm -rf "$DATA/staged_system_apps"
mkdir -p "$DATA/staged_system_apps"
ditto "$SYS/private/var/staged_system_apps" "$DATA/staged_system_apps" || fail "ditto staged_system_apps"
chown -R 501:501 "$DATA/staged_system_apps"
chmod 0775 "$DATA/staged_system_apps"
rm -rf "$DATA/containers/Bundle/Application"/*
rm -rf "$DATA/containers/Shared/SystemGroup/systemgroup.com.apple.installcoordinationd/Library/InstallCoordination"/*
rm -rf "$DATA/installd/Library/Caches/com.apple.mobile.installd.staging"/*
rm -rf "$DATA/installd/Library/MobileInstallation"/*
rm -f "$DATA/mobile/Library/Preferences/com.apple.DataMigration.plist"
rm -f "$DATA/mobile/Library/Preferences/com.apple.migration.plist"
rm -f "$DATA/mobile/Library/FrontBoard/applicationState.db"*
ls -la "$DATA/staged_system_apps" | head -n 20
echo "STAGED_COUNT=$(ls -1 "$DATA/staged_system_apps" | wc -l)"
umount "$DATA" || fail "umount Data"
done_ok
'@
$go = ($head + $go) -replace "`r`n", "`n"

$log = Join-Path $repo ("build\logs\ios-restage-{0}" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
$stage = Join-Path $log 'stage'
New-Item -ItemType Directory -Force $stage | Out-Null
[IO.File]::WriteAllText("$stage\go.sh", $go, (New-Object Text.UTF8Encoding $false))

$pay = Join-Path $IpswDir '_payload_restage.img'
Write-Host "[restage-apps] Building tiny payload $pay..."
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

Write-Host "[restage-apps] Launching Recovery (log: $log)..."
$proc = Start-Process -FilePath "$play\ydkd-xnu.exe" -ArgumentList $argv -WorkingDirectory $play -WindowStyle Hidden -PassThru `
	-RedirectStandardOutput $boot -RedirectStandardError $errf
$t0 = Get-Date
$started = $false; $litAt = $null; $next = $null; $tries = 0
try {
	while (-not $proc.HasExited) {
		Start-Sleep -Seconds 2
		$el = ((Get-Date) - $t0).TotalSeconds
		if ($el -gt $TimeoutSec) { Write-Host '[restage-apps] Timeout!'; break }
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
						$next = $el + 40
						Write-Host ("  [Recovery] screen lit avg={0:F1} ({1}s)" -f $avg, [int]$el)
					}
				}
			} elseif ($el -ge $next) {
				if (++$tries -gt 12) { throw "Failed to start go.sh in Recovery terminal ($log)" }
				Write-Host ("  [Recovery] sending TERM + commands (try {0}, {1}s)" -f $tries, [int]$el)
				Add-Content $inp 'd e05b;d 2a;d 14;u 14;u 2a;u e05b'
				Start-Sleep 5
				foreach ($l in $lines) { Add-Content $inp ("t" + $l + '\n'); Start-Sleep -Milliseconds 600 }
				$next = ((Get-Date) - $t0).TotalSeconds + 25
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
Write-Host "Done restaging 52 system apps into $OutImage!"
