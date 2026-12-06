# 入れた macOS の Cryptex (OS と App) の中身を、Preboot の実ディレクトリ Cryptexes/OS と Cryptexes/App に写す。Recovery を
# 1 回起こし、ターミナルに打たせる (drive.py と send.py)。internal/todo/plan-install.md の「Cryptex」。
#   pwsh -File tools\cryptex-copy.ps1 -Image <img> -Nvram <nvram.bin> [-WaitGui 60] [-Timeout 7200]
# 訳: 本物の Mac では、起動の時に pid 1 の libignition が Preboot の os.dmg と app.dmg を graftdmg で接ぐ。yadokari は graftdmg を
# 偽る (XNU のパッチ 0022 と ydk_fakegraft=1) ので、接ぎ先のディレクトリに中身を前もって置く。本物の Mac には無い起動。
# 本物の graft が通れば要らなくなる (plan-install.md)。
# - UUID はイメージから読む (apfsr.py の bootinfo の preboot と group)。Preboot の BSD 名は Recovery の中で UUID で探す
#   (diskutil info。並びの番号に頼らない)
# - NVRAM は使い捨ての写しを渡す (Recovery にインストールの起動先を触らせない)。-Nvram のファイルは変えない
# - Recovery の言語とキー配列は ja:0 (キー配列 U.S.)。打たせるコマンドに ; は使えない (send.py の区切り)
# - 印は /dev/console (drive.py の boot.log): YDK-CX-PBDEV、YDK-CX-LS、YDK-CX-DONE-OS / -APP、YDK-CX-FAIL-*、YDK-CX-UNMOUNTED
# 記録は <イメージの横>\cxcopy-<日時>\ (boot.log、画面の写し)。毎日のイメージ (download\macos-image.txt) にも使える
# 12-04 の夜: 本物の graft (start-macos.ps1 -RealGraft) を先に試すことにしたので、この台本は予備。まだ一度も走らせていない
# (前の形 exp/stage3/cryptex-copy.ps1 は決め打ちの UUID で通っていた)
param([Parameter(Mandatory = $true)][string]$Image, [Parameter(Mandatory = $true)][string]$Nvram, [int]$WaitGui = 60,
	[int]$Timeout = 7200)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu が動いている' }
$Image = (Resolve-Path $Image).Path
$info = @{}
foreach ($l in @(python -I exp\stage3\apfsr.py $Image bootinfo 2>&1)) { if ("$l" -match '^(\w+)=(.*)$') { $info[$Matches[1]] = $Matches[2] } }
if (-not $info.preboot -or -not $info.group) { throw "イメージから Preboot とグループの UUID が読めない: $Image" }
$pb = $info.preboot; $grp = $info.group
$o = Join-Path (Split-Path -Parent $Image) ("cxcopy-{0}" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force $o | Out-Null
$nv = Join-Path $o 'nvram-cxcopy.bin'
Copy-Item $Nvram $nv
Write-Host "Preboot $pb、グループ $grp。記録 $o"
$send = 'exp\debug-tools-2026-12-01\send.py'
$play = (Resolve-Path build\play-s3).Path
$pargs = @('exp/debug-tools-2026-12-01/drive.py', '--out', $o, '--play', $play, '--timeout', "$Timeout", '--shot-every', '20',
	'--stop-regex', 'panic\(', '--stop-delay', '5', '--bootargs=-no_panic_dialog',
	'--args', "`"-NoRestart -TargetDisk $Image -NvramFile $nv`"")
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
# 打たせる行。PowerShell の文字列の中の $ を避けるため、シェルの変数は @ で書いて最後に $ に替える
$lines = @(
	'mkdir -p /private/var/tmp/pb && PBDEV=@(ls /dev/disk*s* | xargs -I{} sh -c "diskutil info {} 2>/dev/null | grep -q PBUUID && echo {}" | head -1) && echo YDK-CX-PBDEV @PBDEV > /dev/console',
	'mount_apfs @PBDEV /private/var/tmp/pb > /dev/console 2>&1 && PB=/private/var/tmp/pb && CX=@PB/GRPUUID/cryptex1/current && echo YDK-CX-LS > /dev/console && ls -la @CX > /dev/console 2>&1'
)
foreach ($w in @(@('OS', 'os.dmg'), @('App', 'app.dmg'))) {
	$n = $w[0]; $m = "/private/var/tmp/cx$($n.ToLower())"
	$lines += "mkdir -p $m && hdiutil attach -readonly -nobrowse -mountpoint $m @CX/$($w[1]) > /dev/console 2>&1 && mkdir -p @PB/Cryptexes/$n && ditto $m @PB/Cryptexes/$n && echo YDK-CX-DONE-$($n.ToUpper()) @(du -sk @PB/Cryptexes/$n) > /dev/console && hdiutil detach $m > /dev/console 2>&1 || echo YDK-CX-FAIL-$($n.ToUpper()) > /dev/console"
}
$lines += 'ls -la @PB/Cryptexes/OS/System/Library/dyld > /dev/console 2>&1 && (diskutil unmount @PB || umount @PB) > /dev/console 2>&1 && echo YDK-CX-UNMOUNTED > /dev/console'
python $send $o 'TERM' | Out-Null
Start-Sleep 10
foreach ($l in $lines) {
	$c = ($l -replace 'PBUUID', $pb -replace 'GRPUUID', $grp) -replace '@\(', '$(' -replace '@(PBDEV|PB|CX)\b', '$$$1'
	python $send $o "CMD:$c" | Out-Null
	Start-Sleep 10
}
Write-Host '送った。写しの終わり (YDK-CX-UNMOUNTED か FAIL) を待つ'
$boot = "$o\boot.log"
while (-not $job.HasExited) {
	if ((Test-Path $boot) -and (Select-String -Path $boot -Pattern 'YDK-CX-UNMOUNTED|YDK-CX-FAIL' -Quiet)) { break }
	Start-Sleep 20
}
if (Test-Path $boot) { Select-String -Path $boot -Pattern 'YDK-CX' | ForEach-Object { $_.Line } }
$ok = (Test-Path $boot) -and (Select-String -Path $boot -Pattern 'YDK-CX-UNMOUNTED' -Quiet) -and -not (Select-String -Path $boot -Pattern 'YDK-CX-FAIL' -Quiet)
if (-not $job.HasExited) { python $send $o 'CMD:shutdown -h now' | Out-Null }
$job.WaitForExit(300000) | Out-Null
# ホストの側で確かめる: 共有キャッシュと Safari が Preboot にあるか
$chk = @(python -I exp\stage3\apfsr.py $Image ls Preboot /Cryptexes/OS/System/Library/dyld 1 2>&1) -join "`n"
$saf = @(python -I exp\stage3\apfsr.py $Image ls Preboot /Cryptexes/App/System/Applications 1 2>&1) -join "`n"
$hasDsc = $chk -match 'dyld_shared_cache_x86_64h'; $hasSaf = $saf -match 'Safari\.app'
Write-Host ("Preboot の Cryptexes: 共有キャッシュ {0}、Safari {1}" -f $(if ($hasDsc) { 'ある' } else { '無い' }), $(if ($hasSaf) { 'ある' } else { '無い' }))
if (-not ($ok -and $hasDsc -and $hasSaf)) { throw "Cryptex の写しが通らなかった ($o)" }
Write-Host 'Cryptex を写した'
