# SPDX-License-Identifier: MIT
# Apple Silicon の macOS の IPSW を展開したフォルダ (tools/aea/ipsw-fetch.py の出力) から、yadokari-xnu でそのまま起こせる
# APFS のディスク (target.img) と arm64e の共有キャッシュの一式 (arm64\) を作る。人の手は要らない。
#
#   pwsh -File tools\aea\ipsw-mkdisk.ps1 -IpswDir H:\yadokari-xnu-data\ipsw-27.3 [-SizeGB 80] [-OutImage <path>] [-BuildAot]
#   起こす: pwsh -File tools\start-macos.ps1 -Ipsw <IpswDir>
#
# 手順:
#   1. ホスト: 共有キャッシュと /usr/lib/dyld を arm64\ に取り出す (tools/aea/ipsw-host.py)
#   2. ホスト: os.dmg (生の APFS のコンテナ) を EFI 200 MiB + Apple_APFS の疎な GPT のイメージに包む
#   3. Recovery 1 回目: コンテナを広げ、Data / Preboot / VM / Recovery / Update を作り、Data のひな形、GPU の bundle、
#      launchd の disabled.plist、Preboot の Cryptex を置く
#   4. ホスト: System と Data を 1 つのボリュームグループに結ぶ (patch-volgroup。diskutil の -groupWith では結ばれない)
#   5. Recovery 2 回目: 起動に使うスナップショットを作る。bless はグループの結ばれたボリュームにしか作らないので、4 の後に別の起動でする。
#      macOS 27 には boot.efi が無く、bless は失敗で終わるが、スナップショットはその前にできている。だから終了コードでなく一覧で見る
#   6. ホスト: できたディスクを確かめる (スナップショット 1 個、Cryptex の写しが元と同じ、disabled.plist、GPU の bundle)
# 12-22 まで: 入れた macOS 26 を作業用に起こし、.env のパスワードで sudo していた。Recovery は初めから root なので、どちらも要らない
param(
	[Parameter(Mandatory = $true)][string]$IpswDir,
	[int]$SizeGB = 80,
	[string]$OutImage = '',
	[int]$Cpus = 6,
	[int]$TimeoutSec = 1200,
	# 途中まで作った target.img を使う (3 はできている物を飛ばす)
	[switch]$ReuseTarget,
	[switch]$BuildAot,
	# launchd の system ドメインで止めるラベル (Data の /private/var/db/com.apple.xpc.launchd/disabled.plist に true で足す)。
	# ospredictiond: 27.3 では com.apple.OSIntelligence.charging を誰も受けず、dasd が起動直後から返事を待ち続けて
	# BG タスクの登録が全部止まる (アカウント作成の後の UserAccountUpdater も終わらない)。止めれば dasd にすぐエラーが返る
	[string[]]$DisableDaemons = @('com.apple.ospredictiond')
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
Set-Location $repo
. "$PSScriptRoot\recovery-job.ps1"
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
$hostpy = 'tools\aea\ipsw-host.py'
$sw = [Diagnostics.Stopwatch]::StartNew()
function Step([string]$s) { Write-Host ("[{0,4} 秒] {1}" -f [int]$sw.Elapsed.TotalSeconds, $s) }

$IpswDir = (Resolve-Path $IpswDir).Path
if (-not $OutImage) { $OutImage = Join-Path $IpswDir 'target.img' }
$need = 'os.dmg', 'os.root_hash', 'cryptex-os.dmg', 'cryptex-os.root_hash', 'cryptex-os.trustcache', 'cryptex-app.dmg', 'cryptex-app.root_hash', 'cryptex-app.trustcache', 'BuildManifest.plist', 'meta.json'
foreach ($f in $need) { if (-not (Test-Path (Join-Path $IpswDir $f))) { throw "必要なファイルが無い: $f (先に tools/aea/ipsw-fetch.py fetch)" } }
foreach ($l in $DisableDaemons) { if ($l -notmatch '^[A-Za-z0-9._-]+$') { throw "DisableDaemons のラベルが変: $l" } }
$bundle = 'download\arm64\reims-graphics.bundle'
if (-not (Test-Path $bundle)) { throw "$bundle が無い" }
if (-not (Test-Path 'download\arm64\isc.img')) { throw 'download\arm64\isc.img が無い (pwsh -File tools\aea\mkisc.ps1)' }
if ((Test-Path $OutImage) -and -not $ReuseTarget) { throw "もうある: $OutImage (作り直すなら名前を変えるか消す。途中から続けるなら -ReuseTarget)" }

Step '1. 共有キャッシュと dyld を取り出す'
& python -I $hostpy extract-arm64 $IpswDir
if ($LASTEXITCODE) { throw 'extract-arm64 が失敗' }
$arm = Join-Path $IpswDir 'arm64'
if (-not (Test-Path "$arm\reims-graphics.bundle")) { Copy-Item $bundle "$arm\reims-graphics.bundle" -Recurse }
if (-not (Test-Path "$arm\isc.img")) {
	robocopy 'download\arm64' $arm 'isc.img' /SPARSE:Y /NFL /NDL /NJH /NJS | Out-Null
	if ($LASTEXITCODE -ge 8) { throw "isc.img を写せない (robocopy $LASTEXITCODE)" }
}

if (-not (Test-Path $OutImage)) {
	Step "2. ディスクのイメージを作る: $OutImage ($SizeGB GB の疎なファイル)"
	& python -I tools\aea\ipsw-fetch.py mksparse-gpt (Join-Path $IpswDir 'os.dmg') $OutImage $SizeGB
	if ($LASTEXITCODE) { throw 'mksparse-gpt が失敗' }
} else { Step "2. 前の $OutImage を使う" }

# 2 回の起動で同じもの: ディスクとボリュームを探す
$find = @'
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
SYSVOL=$(diskutil list /dev/$SYNTH | awk '/APFS Volume/ && /Macintosh HD/ && !/Data/ {print $NF; exit}')
[ -n "$SYSVOL" ] || { diskutil list; fail "System volume not found"; }
T=/private/var/tmp
SYS=$T/ipsw_sys
mkdir -p $SYS

'@
$pass1 = $find + @'
# コンテナを区画の後ろの空きまで広げる
PART=$(diskutil info /dev/${TDEV}s2 | sed -n 's/.*Disk Size:.*(\([0-9]*\) Bytes).*/\1/p')
if [ "$PART" -lt $((TARGET_BYTES - 1073741824)) ]; then
  diskutil apfs resizeContainer /dev/${TDEV}s2 0 || fail resizeContainer
fi
diskutil unmount force /dev/$SYSVOL
[ -n "$(vol 'Macintosh HD - Data')" ] || diskutil apfs addVolume /dev/$SYNTH APFS 'Macintosh HD - Data' -role D -nomount || fail "addVolume Data"
[ -n "$(vol Preboot)" ] || diskutil apfs addVolume /dev/$SYNTH APFS Preboot -role B -nomount || fail "addVolume Preboot"
[ -n "$(vol VM)" ] || diskutil apfs addVolume /dev/$SYNTH APFS VM -role V -nomount || fail "addVolume VM"
[ -n "$(vol Recovery)" ] || diskutil apfs addVolume /dev/$SYNTH APFS Recovery -role R -nomount || fail "addVolume Recovery"
[ -n "$(vol Update)" ] || diskutil apfs addVolume /dev/$SYNTH APFS Update -nomount || fail "addVolume Update"
diskutil list /dev/$SYNTH
DATAVOL=$(vol 'Macintosh HD - Data')
PBVOL=$(vol Preboot)
[ -n "$DATAVOL" ] && [ -n "$PBVOL" ] || fail "Data or Preboot missing"
GRP=$(diskutil info /dev/$DATAVOL | awk '/Volume UUID:/ {print $NF}')
[ ${#GRP} = 36 ] || fail "Data UUID"
DATA=$T/ipsw_data
PB=$T/ipsw_pb
mkdir -p $DATA $PB
diskutil unmount force /dev/$DATAVOL
diskutil unmount force /dev/$PBVOL
mount_apfs -o rdonly /dev/$SYSVOL $SYS || fail "mount System"
mount_apfs /dev/$DATAVOL $DATA || fail "mount Data"
mount_apfs /dev/$PBVOL $PB || fail "mount Preboot"

# Data のひな形 (所有者と印ごと)。途中で切れた時にやり直せるように、終わった印を別に置く
if [ ! -f $PB/.ydk-data-done ]; then
  ditto $SYS/System/Library/Templates/Data $DATA || fail "ditto Data template"
  touch $PB/.ydk-data-done
fi
mkdir -p $DATA/Library/GPUBundles $DATA/private/var/db $DATA/private/tmp $DATA/Users/Shared
chmod 1777 $DATA/private/tmp $DATA/Users/Shared

# ホストから渡したもの (Recovery の書ける所は小さなメモリなので、Preboot に広げる)
ST=$PB/.ydk-stage
rm -rf $ST
mkdir -p $ST
dd if=$PAY bs=1m 2>/dev/null | tar -xf - -C $ST
ST=$ST/ydk
[ -f $ST/BuildManifest.plist ] || fail "payload"
rm -rf $DATA/Library/GPUBundles/reims-graphics.bundle
cp -R $ST/reims-graphics.bundle $DATA/Library/GPUBundles/ || fail "copy GPU bundle"
chown -R 0:0 $DATA/Library/GPUBundles

# launchd の disabled.plist (前からある鍵は残し、足すだけ)
LD=$DATA/private/var/db/com.apple.xpc.launchd
mkdir -p $LD
[ -f $LD/disabled.plist ] || plutil -create xml1 $LD/disabled.plist || fail "create disabled.plist"
for L in __DISABLE_DAEMONS__; do
  /usr/libexec/PlistBuddy -c "Delete :$L" $LD/disabled.plist >/dev/null 2>&1
  /usr/libexec/PlistBuddy -c "Add :$L bool true" $LD/disabled.plist || fail "disable $L"
done
chown 0:0 $LD/disabled.plist
chmod 644 $LD/disabled.plist

# Preboot: root hash、版、Cryptex (cryptex1/current)、空の付け場所
G=$PB/$GRP
C=$G/cryptex1/current
CS=System/Library/CoreServices
mkdir -p $G/usr/standalone $G/$CS $C $PB/Cryptexes/OS $PB/Cryptexes/App $PB/Cryptexes/ExclaveOS $PB/Cryptexes/Incoming/OS $PB/Cryptexes/Incoming/App
cp $ST/os.root_hash $G/usr/standalone/OS.dmg.root_hash || fail "copy root_hash"
cp $SYS/$CS/SystemVersion.plist $G/$CS/SystemVersion.plist || fail "copy SystemVersion"
cp $SYS/$CS/SystemVersion.plist $C/SystemVersion.plist
cp $ST/BuildManifest.plist $C/BuildManifest.plist
for k in os app; do
  cp $ST/cryptex-$k.root_hash $C/$k.dmg.root_hash || fail "copy $k root_hash"
  cp $ST/cryptex-$k.trustcache $C/$k.dmg.trustcache || fail "copy $k trustcache"
done
# libignition は apticket.x86legacyap.0.im4m (user_ydk.c で .im4m へ) を開いて graftdmg に渡す。ydk_unauth_root=1 の apfs_graft は
# Image4 の確かめを飛ばすので、いちばん小さい DER で足りる
printf '\x30\x09\x16\x04IM4M\x02\x01\x00' > $C/apticket.x86legacyap.im4m
dd if=${RAW}2 of=$C/os.dmg bs=1m || fail "copy os.dmg"
dd if=${RAW}3 of=$C/app.dmg bs=1m || fail "copy app.dmg"
rm -f $C/os.clone.dmg
cp -c $C/os.dmg $C/os.clone.dmg || fail "clone os.dmg"
rm -rf $PB/.ydk-stage
ls -l $C
umount $SYS
umount $DATA || fail "umount Data"
umount $PB || fail "umount Preboot"
diskutil unmountDisk force /dev/$SYNTH
done_ok
'@
$pass2 = $find + @'
# listSnapshots は付けてあるボリュームにしか答えないので、付けたまま数える
snaps() { diskutil apfs listSnapshots /dev/$SYSVOL | grep -c 'Name: *com\.apple\.\(os\.update-\|bless\.\)'; }
diskutil unmount force /dev/$SYSVOL
mount_apfs /dev/$SYSVOL $SYS || fail "mount System"
[ "$(snaps)" = 0 ] && bless --folder $SYS/System/Library/CoreServices --bootefi --create-snapshot
[ "$(snaps)" = 0 ] && bless --mount $SYS --bootefi --create-snapshot
diskutil apfs listSnapshots /dev/$SYSVOL
N=$(snaps)
umount $SYS
[ "$N" = 1 ] || fail "snapshots: $N"
diskutil unmountDisk force /dev/$SYNTH
done_ok
'@
$fill = { param($s) $s.Replace('__TARGET_BYTES__', "$([int64]$SizeGB * 1GB)").Replace('__DISABLE_DAEMONS__', ($DisableDaemons -join ' ')) }

$log = Join-Path $repo ("build\logs\ipsw-mkdisk-{0}" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
$files = Join-Path $log 'files'
New-Item -ItemType Directory -Force $files | Out-Null
foreach ($f in 'BuildManifest.plist', 'os.root_hash', 'cryptex-os.root_hash', 'cryptex-os.trustcache', 'cryptex-app.root_hash', 'cryptex-app.trustcache') { Copy-Item (Join-Path $IpswDir $f) $files }
Copy-Item $bundle "$files\reims-graphics.bundle" -Recurse

Step "3. Recovery 1 回目: ボリュームと中身 (記録 $log)"
Invoke-RecoveryJob -Target $OutImage -Go (& $fill $pass1) -Files $files -Raw (Join-Path $IpswDir 'cryptex-os.dmg'), (Join-Path $IpswDir 'cryptex-app.dmg') -Log "$log\1" -TimeoutSec $TimeoutSec -Cpus $Cpus
Remove-Item $files -Recurse -Force

Step '4. System と Data を 1 つのボリュームグループに結ぶ'
& python -I tools\aea\ipsw-fetch.py patch-volgroup $OutImage
if ($LASTEXITCODE) { throw 'patch-volgroup が失敗' }

Step '5. Recovery 2 回目: 起動に使うスナップショット'
Invoke-RecoveryJob -Target $OutImage -Go (& $fill $pass2) -Log "$log\2" -TimeoutSec $TimeoutSec -Cpus $Cpus

Step '6. できたディスクを確かめる'
$info = @(& python -I exp\stage3\apfsr.py $OutImage bootinfo)
if ($LASTEXITCODE) { throw 'bootinfo が読めない' }
$info
if ($info -notcontains 'nsnap=1') { throw 'スナップショットが 1 個でない' }
& python -I $hostpy check-preboot $OutImage $IpswDir
if ($LASTEXITCODE) { throw 'Preboot の Cryptex が元と違う' }
$dp = "$log\disabled.plist"
& python -I exp\stage3\apfsr.py $OutImage get 'Macintosh HD - Data' /private/var/db/com.apple.xpc.launchd/disabled.plist $dp | Out-Null
$dt = if (Test-Path $dp) { [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($dp)) } else { '' }
foreach ($l in $DisableDaemons) { if (-not $dt.Contains($l)) { throw "disabled.plist に $l が無い" } }
if ((@(& python -I exp\stage3\apfsr.py $OutImage ls 'Macintosh HD - Data' /Library/GPUBundles 1) -join "`n") -notmatch 'reims-graphics\.bundle') { throw 'GPU の bundle が無い' }

if ($BuildAot) {
	Step '7. AOT を作る'
	$a64aot = Join-Path $repo 'build\play-a64\a64aot.exe'
	$aotRoot = Join-Path $IpswDir 'aot'
	New-Item -ItemType Directory -Force $aotRoot | Out-Null
	if (-not $env:YDK_A64_LOOP_PROMO) { $env:YDK_A64_LOOP_PROMO = '1' }
	& $a64aot --root $aotRoot build-dmap $arm /
	if ($LASTEXITCODE) { throw 'a64aot build-dmap が失敗' }
	& $a64aot --root $aotRoot build-bin-dmap "$arm\dyld"
}
Step "完了: $OutImage。起こす: pwsh -File tools\start-macos.ps1 -Ipsw $IpswDir"
