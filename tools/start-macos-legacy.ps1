# 入れた macOS 26 (段 3) を、ふだん使いの形で起こす。
#   pwsh -File tools\start-macos.ps1 [-Image <ディスクのイメージ>] [-Nvram <file>] [-Cpus N] [-Mem 6144] [-NoGpu] [-Fb 1280x800]
#                                    [-Perf] [-NoGuard] [-WithBaseSystem] [-BootArgs '<足す起動の引数>'] [-Fast]
# イメージは -Image、無ければ download\macos-image.txt の 1 行目に書いたパス、それも無ければ download\work\target.img。
# イメージに固有の値 (封印した System とボリュームグループの UUID、スナップショットの名前、Preboot の root hash と manifest)
# は、起こすたびにイメージから読む (exp/stage3/apfsr.py の bootinfo。本物の boot.efi の役)。Recovery のイメージ
# (basesystem26.img と bs26) は付けない (-WithBaseSystem で前の形: disk0 に Recovery、disk1 に入れた macOS)。
# NVRAM は -Nvram、無ければ <イメージ>.nvram (無ければ空の NVRAM で起こし、ydkd-xnu が初めて書く時に作る)。ただし
# 既定のイメージで download\work\nvram-stage3.bin があればそれ (前からの形)。
# 試しの起動 (exp/stage3/after-g1.ps1、scenario.ps1) との違い: 画面の書き出し、strace、例外の記録 (ydk_uexc) を付けず、窓は
# 前に出す。止めるのは macOS のシステム終了か、窓を閉じて「はい」(ゲストにシステム終了を頼む。ログイン画面では効かない
# ので、右上の ⏻ から)。macOS の再起動
# (ydkd-xnu の終了コード 12) なら起こし直す。
# 要るもの: build\play-s3 (tools/mkplay.sh)、イメージ、download\work の Apple の kext の取り出し (tools/mkwork.sh の
# hid26、kdk26-*)。書き換えの表と影は download\work の rtpatch と shadow (無ければ作る)。
# あれば使うもの: download\smc-keys.txt (SMC の鍵)、download\smbios.txt (利用者の Mac の機種の情報)、
# download\reims\*\reims_vgpu_c.dll と download\reims\kexts-gpu (Metal の GPU。-NoGpu で使わない)。
# -NoGuard でなければ、見張り (exp/stage3/hostsample.ps1) がホストのコミットの残りを見て、2 GB を切ったらゲストに
# システム終了を頼み、90 秒たっても止まらなければ ydkd-xnu を止める。記録は build\logs\daily\<日時>
[CmdletBinding()]
param([string]$Image = '', [string]$Nvram = '', [int]$Cpus = 0, [int]$Mem = 6144, [switch]$NoGpu, [string]$Fb = '1280x800',
	[switch]$Perf, [switch]$NoGuard, [switch]$WithBaseSystem, [ValidateSet('debug', 'veh')][string]$Trap = 'debug',
	[string]$BootArgs = '', [switch]$Fast, [switch]$NoRestart, [switch]$RealGraft, [switch]$FakeGraft, [switch]$RealAmfi, [switch]$FakeAmfi, [switch]$RealSandbox, [switch]$FakeSandbox, [string]$Share = '', [string]$ShareName = '', [switch]$ShareWrite, [switch]$ShareDrives, [string]$ShareDrivesSkip = '', [string]$ShareDrivesWrite = '', [switch]$ShareLocal, [switch]$ShareNetwork)
# -Trap: トラップの受け方。debug (既定) = ydkd-xnu がデバッガーとして受ける、veh = ydkproc の VEH が受ける (試し。速いが
# red zone を壊しうる。internal/design/redzone-veh.md)。play.ps1 の -Veh
# -BootArgs: XNU の起動の引数に足すもの (試しの形を入れる時。例 'ydk_srreplay_file=1')
# -Fast: 速さの試しのモードを全部入れる (internal/todo/decisions-2026-12-04.md の「勧める入れ方」。どれも既定は切ってある)
# -NoRestart: macOS が再起動を頼んでも (終了コード 12) 起こし直さない。インストールの稽古で、段の切れ目で止めて控えと
#   Boot.plist を見るため (再起動の後の起動の引数は tools/firmware.ps1 が読み直して決める。internal/todo/plan-install.md)
# Cryptex: 本物の Mac と同じく、pid 1 の libignition が Preboot の os.dmg と app.dmg を graftdmg で apfs に接ぐ (12-05 から既定。
#   パッチ 0028 が要る。Preboot の Cryptexes に中身を写さなくてよい)。-FakeGraft: 前の形 (ydk_fakegraft=1 で graftdmg を偽り、
#   Preboot の Cryptexes に前もって写した中身を使う)。-RealGraft は前の呼び方のために残してある (今は既定と同じ)
# AMFI: 12-05 から本物の AMFI の kext が既定 (internal/todo/plan-real-amfi.md。play.ps1 の -RealAmfi)。GPU を使うのに NVRAM の
#   AMFITrustedKeys が無ければ代役で起こす。-FakeAmfi: 前の形 (代役)。-RealAmfi は前の呼び方のために残してある
# Sandbox と Quarantine: 12-05 から本物の kext が既定 (本物の AMFI の時だけ)。-FakeSandbox: 代役
# -Share <フォルダ> [-ShareName <名前>] [-ShareWrite]: hostFS (Windows のフォルダを /Volumes/<名前> に。既定は読むだけ、
#   -ShareWrite で書ける。plan-hostfs.md)
# -ShareDrives [-ShareDrivesSkip EF] [-ShareDrivesWrite R]: ドライブを全部 /Volumes/C などに (WSL の /mnt/c の形。既定は読むだけ)
# 共有は既定でローカルのボリューム (Finder でディスクの絵柄、サイドバーに出る)。-ShareNetwork でネットワークの扱い
$ErrorActionPreference = 'Stop'
# 相対のパスは呼んだ所から見る (下でリポジトリの直下に移る前に解く)
if ($Image) { $Image = (Resolve-Path $Image).Path }
# -Image が無ければ download\macos-image.txt の 1 行目 (この PC のイメージの置き場所。git の外)
$imgTxt = Join-Path $PSScriptRoot '..\download\macos-image.txt'
if (-not $Image -and (Test-Path $imgTxt)) {
	$Image = (Get-Content $imgTxt -TotalCount 1).Trim().Trim('"')
	if ($Image) { Write-Host "イメージの置き場所: $Image (download\macos-image.txt)" }
}
if ($Nvram) { $Nvram = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Nvram) }
Set-Location (Resolve-Path "$PSScriptRoot\..")
# CPU の数: 指定が無ければ、論理コアの数 - 8 を 4〜12 に収める (ゲストのアプリの ydkproc にもホストの CPU が要る)。
# 22 論理コアの PC で 8 → 12 にすると、ログイン → デスクトップ 約 15 → 11 秒、フォルトの待ち 584 → 189 秒 (perf-3.md の 14)
if ($Cpus -le 0) { $Cpus = [Math]::Max(4, [Math]::Min(12, [Environment]::ProcessorCount - 8)) }
# WSL2 と同時に走らせると、前の PC (コミットの上限 32 GB) ではメモリ (コミット) が足りなくなった。今は WSL2 の有無ではなく
# コミットの残りで見る (この PC は 96 GB。ゲスト 6 GB、ydkproc 約 6 GB、GPU の region 1 GB に余裕を見て 24 GB)
if (Get-Process vmmemWSL -ErrorAction SilentlyContinue) {
	$freeGB = [int]((Get-CimInstance Win32_OperatingSystem).FreeVirtualMemory / 1MB)
	if ($freeGB -lt 24) { throw "WSL2 が動いていて、コミットの残りが $freeGB GB しかない。wsl --shutdown してから起こす" }
	Write-Host "WSL2 が動いている (コミットの残り $freeGB GB。足りるのでそのまま起こす)"
}
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
$play = (Resolve-Path 'build\play-s3').Path
$w = (Resolve-Path 'download\work').Path
$defImage = -not $Image
if ($defImage) { $Image = "$w\target.img" }
if (-not (Test-Path $Image)) { throw "$Image が無い" }
if (-not $Nvram) {
	$Nvram = if ($defImage -and (Test-Path "$w\nvram-stage3.bin")) { "$w\nvram-stage3.bin" } else { "$Image.nvram" }
}
# boot.efi の役 (1): イメージから、ルートの System、ボリュームグループ、スナップショットを読む。APFS の区画は GPT から
$apfsr = (Resolve-Path 'exp\stage3\apfsr.py').Path
Remove-Item Env:APFSR_OFF -ErrorAction SilentlyContinue
$info = @{}
$out = @(python -I $apfsr $Image bootinfo 2>&1)
if ($LASTEXITCODE -ne 0) { throw "イメージから起動の値を読めない ($Image): $($out -join ' ')" }
foreach ($l in $out) { if ("$l" -match '^(\w+)=(.*)$') { $info[$Matches[1]] = $Matches[2] } }
foreach ($k in 'system', 'group', 'preboot', 'snap') { if (-not $info[$k]) { throw "イメージの $k が読めない: $($out -join ' ')" } }
$bootUuid = $info.group
$snap = $info.snap
if ([int]$info.nsnap -gt 1) { Write-Host "注意: System に com.apple.os.update- のスナップショットが $($info.nsnap) 個。新しい方 ($snap) で起こす" }
$log = Join-Path 'build\logs\daily' (Get-Date -Format 'yyyyMMdd-HHmmss')
New-Item -ItemType Directory -Force $log | Out-Null
$log = (Resolve-Path $log).Path
# boot.efi の役 (2): Preboot の root hash と manifest を、起こすたびに取り出す (macOS を更新すると変わる)。記録のフォルダに置く
$efi = Join-Path $log 'efi'
New-Item -ItemType Directory -Force $efi | Out-Null
$sa = "/$bootUuid/usr/standalone"
foreach ($p in @(@("$sa/OS.dmg.root_hash", 'root_hash'), @("$sa/OS.dmg.root_hash.x86legacyap.im4m", 'manifest'))) {
	$o = @(python -I $apfsr $Image get $info.preboot $p[0] (Join-Path $efi $p[1]) 2>&1)
	if ($LASTEXITCODE -ne 0 -or -not (Test-Path (Join-Path $efi $p[1]))) { throw "Preboot の $($p[0]) を取り出せない: $($o -join ' ')" }
}
Write-Host "イメージ: $Image (System「$($info.name)」$($info.system)、グループ $bootUuid)"
Write-Host "スナップショット: $snap"
Write-Host "NVRAM: $Nvram$(if (-not (Test-Path $Nvram)) { ' (まだ無い。空の NVRAM で起こす)' })"
# 入力のファイル (見張りが S = システム終了を頼むのに使う)
$in = Join-Path $log 'input.txt'
New-Item -ItemType File -Force $in | Out-Null
$env:YDK_INPUT_FILE = $in
$env:YDK_DSCVIEW_DC = '1'
if ($Perf) { $env:YDK_PERF = '1' }
$ba = "-no_panic_dialog ydk_rootuuid=$($info.system)$(if ($FakeGraft) { ' ydk_fakegraft=1' })"
$a = @('-RecoveryGui', '-Lang', 'ja:0', '-Cpus', $Cpus, '-Mem', $Mem, '-Fb', $Fb, '-InstallStage3', '-RootSnap', $snap,
	'-BootUuid', $bootUuid, '-NvramFile', $Nvram, '-TargetDisk', $Image, '-EfiDir', $efi)
if (-not $WithBaseSystem) { $a += '-NoBaseSystem' }
# AMFI: 12-05 から本物の kext が既定 (internal/todo/plan-real-amfi.md)。GPU を使う時は、こちらの GPU の bundle を本物の AMFI が
# 通すのに NVRAM の AMFITrustedKeys (tools/mkamfikey.sh の鍵) が要る。無いと WindowServer が起き直し続けるので、その時は
# 代役で起こす (入れたばかりのイメージ、NVRAM を消したイメージ)。-FakeAmfi で前の形 (代役)
$useRealAmfi = -not $FakeAmfi
if ($useRealAmfi -and -not $NoGpu) {
	$hasKey = (Test-Path $Nvram) -and ([Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($Nvram)).Contains('AMFITrustedKeys='))
	if (-not $hasKey) {
		$useRealAmfi = $false
		Write-Host 'AMFI: NVRAM に AMFITrustedKeys が無いので代役で起こす (GPU の bundle を本物の AMFI が通せない。tools/install-gpu-bundle.ps1 -NvramInPlace で入れる)'
	}
}
if ($Share) { $a += @('-Share', (Resolve-Path $Share).Path); if ($ShareName) { $a += @('-ShareName', $ShareName) }; if ($ShareWrite) { $a += '-ShareWrite' } }
if ($ShareDrives) { $a += '-ShareDrives'; if ($ShareDrivesSkip) { $a += @('-ShareDrivesSkip', $ShareDrivesSkip) }; if ($ShareDrivesWrite) { $a += @('-ShareDrivesWrite', $ShareDrivesWrite) } }
if ($ShareNetwork) { $a += '-ShareNetwork' }
if ($useRealAmfi) { $a += '-RealAmfi'; Write-Host 'AMFI: 本物の kext (-FakeAmfi で代役)' } else { Write-Host 'AMFI: 代役' }
# Sandbox と Quarantine: 12-05 から本物の kext が既定 (plan-real-amfi.md の段 6)。本物の Sandbox は本物の AMFI に依存し、本物の
# Quarantine が渡す表を使うので、本物の AMFI の時だけ 2 つ一緒に入れる。-FakeSandbox で代役 (-RealSandbox は前の呼び方)
if ($useRealAmfi -and -not $FakeSandbox) { $a += '-RealSandbox'; Write-Host 'Sandbox と Quarantine: 本物の kext (-FakeSandbox で代役)' }
else { Write-Host "Sandbox と Quarantine: 代役$(if (-not $useRealAmfi) { ' (本物の AMFI でないため)' })" }
if ($Trap -eq 'veh') { $a += '-Veh'; Write-Host 'トラップは VEH の口で受ける (試し)' }
if (Test-Path 'download\smc-keys.txt') { $a += @('-SmcKeyFile', (Resolve-Path 'download\smc-keys.txt').Path) }
if (Test-Path 'download\smbios.txt') { $a += @('-SmbiosFile', (Resolve-Path 'download\smbios.txt').Path) }
if (-not $NoGpu) {
	$dll = Get-ChildItem 'download\reims' -Recurse -Filter 'reims_vgpu_c.dll' -ErrorAction SilentlyContinue |
		Sort-Object LastWriteTime -Descending | Select-Object -First 1
	if ($dll -and (Test-Path 'download\reims\kexts-gpu')) {
		$a += @('-Gpu', $dll.FullName, '-KextDirs', (Resolve-Path 'download\reims\kexts-gpu').Path)
		$ba += ' ydk_gpu=1'
	} else {
		Write-Host 'GPU のライブラリか kext が無いので、GPU なしで起こす'
	}
}
if ($Fast) {
	# 速さの試しのモード (環境変数は ydkd-xnu が受け継ぐ。起動の引数は XNU が読む)
	# 前もって決めてある環境変数はそのまま (試しの形を足す時。例 YDK_BIGVIEW=2)
	$fe = [ordered]@{ YDK_UNMAP_KNOWN = '1'; YDK_PH_KNOWN = '1'; YDK_UPROT = '1'; YDK_BIGVIEW = '2'; YDK_BIGPH = '1'
		YDK_SPARE_THREAD = '1'; YDK_RAM_TOUCH = '2'; YDK_SPARE = '4'; YDK_SPARE_WORKERS = '3'
		YDK_HOST_CURSOR = '1'; YDK_GPU_HIRES = '1'; YDK_GPU_WINDOW = '1'; YDK_GPU_WINDOW_CAPTURE = '0'
		YDK_GS_MOVE = '1'; YDK_THREAD_POOL = '4' }
	foreach ($k in $fe.Keys) {
		$cur = [Environment]::GetEnvironmentVariable($k)
		if ($null -eq $cur) { Set-Item "Env:$k" $fe[$k] }
		elseif ($cur -ne $fe[$k]) { Write-Host "-Fast: 前もって決めてある $k=$cur をそのまま使う (-Fast の値は $($fe[$k]))" }
	}
	$ba += ' ydk_srreplay_file=1 ydk_faround_file=1 ydk_srreplay_fork=1 ydk_contig=1 ydk_famax=256 ydk_resfast=1' +
		' ydk_protfault=1 ydk_mmapfault=1 ydk_stackfault=1 ydk_srreplay_probe=32 ydk_bigrun=1'
	Write-Host '速さの試しのモードを全部入れる (-Fast)'
}
if ($BootArgs) { $ba += " $BootArgs"; Write-Host "起動の引数に足す: $BootArgs" }
$a += @('-BootArgs', $ba)
$guard = $null
if (-not $NoGuard) {
	$guard = Start-Process pwsh -WindowStyle Hidden -PassThru -ArgumentList @('-NoProfile', '-File',
		(Resolve-Path 'exp\stage3\hostsample.ps1').Path, '-Out', (Join-Path $log 'host.tsv'), '-StopFile', (Join-Path $log 'STOP'))
	# 見張りが STOP を作ったら (システム終了を頼んでも止まらなかった) ydkd-xnu を止める
	$stopFile = Join-Path $log 'STOP'
	$null = Start-Job -ArgumentList $stopFile -ScriptBlock {
		param($sf)
		while ($true) {
			Start-Sleep 5
			if (Test-Path $sf) { Get-Process ydkd-xnu -ErrorAction SilentlyContinue | Stop-Process -Force; break }
			if (-not (Get-Process pwsh -ErrorAction SilentlyContinue)) { break }
		}
	}
}
Write-Host "macOS を起こす (CPU $Cpus 個、メモリ $Mem MB$(if ($ba -match 'ydk_gpu') { '、GPU あり' }))。記録: $log"
Write-Host '止める: macOS のシステム終了、または窓を閉じて「はい」'
# 再起動 (終了コード 12) なら起こし直す。30 秒未満で終わるのが 3 回続いたら止める
# play.ps1 は drive.py と同じく Windows PowerShell で呼ぶ。ydkd-xnu の標準出力 (カーネルの記録) はファイルへ (コンソールに
# 流すと読む側の遅れで書き手の CPU が止まる。perf-3.md の 1)
$argStr = (@('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $play 'play.ps1')) + $a | ForEach-Object {
		$s = [string]$_; if ($s -match '[\s"]') { '"' + ($s -replace '"', '\"') + '"' } else { $s } }) -join ' '
$quick = 0
$n = 0
while ($true) {
	$t0 = Get-Date
	$n++
	$p = Start-Process powershell -ArgumentList $argStr -WorkingDirectory $play -NoNewWindow -Wait -PassThru `
		-RedirectStandardOutput (Join-Path $log "console-$n.log") -RedirectStandardError (Join-Path $log "console-$n.err")
	$code = $p.ExitCode
	Copy-Item (Join-Path $play 'play.log') (Join-Path $log "play-$n.log") -Force -ErrorAction SilentlyContinue
	if ($code -ne 12) { break }
	if ($NoRestart) { Write-Host 'macOS が再起動を頼んだ (-NoRestart なので起こし直さない)'; break }
	$quick = if (((Get-Date) - $t0).TotalSeconds -lt 30) { $quick + 1 } else { 0 }
	if ($quick -ge 3) { Write-Host '再起動がすぐ終わるのが続くので止める'; break }
	Write-Host 'macOS が再起動した。起こし直す'
}
Get-Job | Stop-Job -PassThru | Remove-Job -Force
if ($guard -and -not $guard.HasExited) { $guard | Stop-Process -Force -ErrorAction SilentlyContinue }
$why = switch ($code) { 11 { 'macOS が電源を切った' } 6 { 'XNU の panic' } default { '' } }
Write-Host "終わった (終了コード $code$(if ($why) { "。$why" }))。記録: $log"
# 呼んだ側 (tools/firmware.ps1) が再起動 (12) かどうかで次を決めるので、ydkd-xnu の終了コードで終わる
exit $code
