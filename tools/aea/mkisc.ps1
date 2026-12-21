# SPDX-License-Identifier: MIT
# iSC の仮想ディスク (isc.img) を作る。フル ARM64 の起動で apfs_boot_util が /System/Volumes/{xarts,iSCPreboot,Hardware} を付けるのに要る
# (internal/todo/decisions-2026-12-20.md)。ydkd-xnu は --a64 のフォルダに isc.img があれば自動で付ける。
#   pwsh -File tools\aea\mkisc.ps1 [-Out download\arm64\isc.img]
# 4 GB の疎なファイル (実際は 10 MB ほど)。小さいと APFS がボリュームを 3 つ受け付けない。あるものには書かない
param([string]$Out = '')
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
if (-not $Out) { $Out = Join-Path $repo 'download\arm64\isc.img' }
$Out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out)
Set-Location $repo
. "$PSScriptRoot\recovery-job.ps1"
if (Test-Path $Out) { throw "もうある: $Out" }
$tmp = "$Out.part"
if (Test-Path $tmp) { Remove-Item $tmp }
& python -I tools\aea\ipsw-host.py mkblank $tmp 4096
if ($LASTEXITCODE) { throw 'mkblank が失敗' }
$go = @'
set -x
DEV=
for d in /dev/disk?; do
  diskutil info $d | grep -q '(4294967296 Bytes)' && DEV=${d#/dev/}
done
[ -n "$DEV" ] || { diskutil list; fail "4 GB disk not found"; }
diskutil partitionDisk /dev/$DEV GPT APFS xART 100% || fail partitionDisk
SYNTH=$(diskutil list | awk -v p="${DEV}s[12]" '/Physical Store/ && $0 ~ p {print prev} {if ($1 ~ /^\/dev\/disk/) prev=$1}' | sed 's|^/dev/||')
[ -n "$SYNTH" ] || { diskutil list; fail "container not found"; }
diskutil apfs addVolume /dev/$SYNTH APFS Hardware -role H || fail "addVolume Hardware"
diskutil apfs addVolume /dev/$SYNTH APFS iSCPreboot -role B || fail "addVolume iSCPreboot"
diskutil list
diskutil unmountDisk force /dev/$SYNTH
done_ok
'@
Invoke-RecoveryJob -Target $tmp -Go $go -Log (Join-Path $repo ("build\logs\mkisc-{0}" -f (Get-Date -Format 'yyyyMMdd-HHmmss')))
& python -I tools\aea\ipsw-host.py isc-finish $tmp
if ($LASTEXITCODE) { throw 'isc-finish が失敗' }
Move-Item $tmp $Out
Write-Host "作った: $Out"
