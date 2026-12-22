# yadokari-xnu の遊ぶための一式 (tools/mkplay.sh が作る) を、このコンソールで対話で起動する。
#   .\play.ps1                    デバッガーの口で起動。共有キャッシュは -HostDir の既定の場所から (あれば)
#   .\play.ps1 -HostDir <ディレクトリ>   共有キャッシュ (dyld_shared_cache_x86_64h と .01〜) のあるディレクトリ
#   .\play.ps1 -Veh                 VEH の口 (速いが、Apple のバイナリは動かない。busybox だけ)
# シェルで exit すると init が終わり、XNU が panic で止まって戻る。ydkd-xnu 自身の記録は play.log。
#   .\play.ps1 -Launchd             Apple の launchd を pid 1 で起動し、launchd がコンソールに Apple の zsh を起こす
#                                   (mac_data を丸ごとルートに重ねる)
#   .\play.ps1 -Recovery            macOS 26 の Recovery (BaseSystem) をディスクのイメージから single-user で起動する
#   .\play.ps1 -RecoveryGui         Recovery を通常の起動で、画面のウィンドウ付きで (macOS 復旧の画面、ディスクユーティリティ)
#   .\play.ps1 -RecoveryMulti       通常の起動を画面なしで (コンソールに記録が流れる。調べるため)
#   -RecoveryDir <dir>              basesystem.img と patch\ のある所 (tools/mkrecovery.sh で作る。既定は
#                                   リポジトリの download\work の basesystem26.img と bs26)
#   -Cpus N (既定 4)、-Mem MB (既定 4096)、-Fb 幅x高さ (既定 1280x800)、-VerboseBoot (起動の文字を画面に出す -v)
#   -Watchdog 秒 (既定 0 = 時間切れなし)
#   -NoNet                          Recovery でネットワーク (en0、DHCP、ホストのユーザーモードの NAT) を使わない
#   -Lang 言語:キーボード (例 ja:0。NVRAM の prev-lang:kbd を上書きし、言語の一覧を出さずに macOS 復旧へ進む。既定は空で、
#                                   保存した NVRAM (download\work\nvram.bin) のまま。一度選べば次からは一覧を出さない)
#   -TargetDisk <file>              Recovery の 2 つ目のディスク (読み書き。macOS を入れる先)。既定はリポジトリの
#                                   download\work\target.img。無ければ -TargetSizeGB (既定 80) の疎なファイルで作る
#   -NoTargetDisk                   2 つ目のディスクを付けない
#   -BootArgs '<引数>'               Recovery の起動の引数に足す (調べるため。例 'ydk_strace_name=InstallAssistant ydk_uexc=1')
#   -RootDev <BSD 名>               Recovery のルート (既定 disk0s1。APFS の BaseSystem なら disk2s1 など)
#   -ExtraDisk <file>               3 つ目のディスク (読み書き。生のイメージ。ゲストとホストの受け渡しに使う)
#   -NoRestart                      ゲストが再起動を頼んでも (終了コード 12) 起動し直さない (インストールの段の切れ目で
#                                   止めて、nvram.bin と target.img を写すため)
#   -InstallStage2                  インストールの段 2 (autoinstall-msu。internal/design/install-stage2.md)。-RecoveryGui と
#                                   -NoRestart を含み、起動の引数に -rootdmg-ramdisk lca-boot-mode=autoinstall-msu を足す。
#                                   nvram.bin に msu-product-url が無ければ起動しない
#   -InstallStage3 -RootSnap <com.apple.os.update-...> -BootUuid <Data の UUID> [-RootDev <BSD 名>] [-CryptexDir <dir>]
#                                   入れた macOS を起動する (internal/design/install-stage3.md の 7 章)。封印の確かめを外す
#                                   (ydk_unauth_root=1)。-CryptexDir は os.dmg の中身を取り出したもの (書き換えの表に足す)
#   -NoBaseSystem                   段 3 で Recovery のイメージ (basesystem26.img と bs26) を付けない。-TargetDisk が disk0 に
#                                   なり、ほかのディスクは無い。ルートは ydk_rootuuid= で UUID で指す (tools/start-macos.ps1)。
#                                   -bsdmgroot (BaseSystem を経る起動) には使わない
#   -NvramFile <file>               NVRAM のファイル (既定は -RecoveryDir か download\work の nvram.bin)
#   -EfiDir <dir>                   boot.efi が Preboot から読んで boot_args で渡すファイル (root_hash = OS.dmg.root_hash、
#                                   manifest = OS.dmg.root_hash.x86legacyap.im4m)。arch 層 (boot.c) が ARV の欄に置く
#   -SmcKeyFile <file>              SMC を真似る (ydkd-xnu の --smc-keys)。鍵の値は利用者がこのファイルで渡す (形は
#                                   README.txt)。本物の AppleSMC と DSMOS (download\work\kdk26-smc) と yadokari-xnu の
#                                   SMC の装置の kext (smc-kexts) を起動時の kext に足す。DSMOS は鍵が読めないと panic する
#   -SmbiosFile <file>              機種の情報 (ydkd-xnu の --smbios。利用者の Mac から tools/smbios-extract.py で作る。
#                                   internal/design/smbios.md)。中身は読まずに渡す。無ければ devtree.c の既定 (Macmini8,1、シリアルなし)
#   -RealAmfi                       本物の AMFI の kext を使う (internal/todo/plan-real-amfi.md。起動の引数 ydk_realamfi=1 で代役の
#                                   AMFI を外し、download\work\kdk26-amfi を渡す。tools/mkseckexts.sh で作る)。試しの段
#   -RealSandbox                    本物の Sandbox の kext も使う (-RealAmfi を含む。ydk_realsbx=1、download\work\kdk26-sbx)
#   -Share <フォルダ> [-ShareName <名前>]  Windows のフォルダをゲストの /Volumes/<名前> に見せる (hostFS。段 1 は読むだけ。
#                                   internal/todo/plan-hostfs.md)。名前の既定はフォルダの名前
#   -ShareWrite                     共有に書いてもよい (段 3。ydkd-xnu の --share-write。無ければ読むだけ)
#   -ShareDrives [-ShareDrivesSkip EF] [-ShareDrivesWrite R]  ドライブを全部 /Volumes/C などに見せる (WSL の /mnt/c の形。
#                                   NTFS の固定のディスクと RAM ディスクだけ。既定は読むだけ、-ShareDrivesWrite の文字だけ書ける)
#   -ShareNetwork                   共有をネットワークのボリュームとして付ける (既定はローカル。ディスクの絵柄とサイドバー)
param([string]$HostDir = '', [switch]$Veh, [switch]$Launchd, [switch]$Recovery, [switch]$RecoveryMulti,
	[switch]$RecoveryGui, [string]$RecoveryDir = '', [int]$Cpus = 4, [int]$Mem = 4096, [string]$Fb = '1280x800',
	[switch]$VerboseBoot, [int]$Watchdog = 0, [switch]$NoNet, [string]$Lang = '', [string]$TargetDisk = '',
	[int]$TargetSizeGB = 80, [switch]$NoTargetDisk, [string]$BootArgs = '', [switch]$NoRestart, [switch]$InstallStage2,
	[switch]$InstallStage3, [switch]$NoBaseSystem, [string]$RootSnap = '', [string]$BootUuid = '', [string]$CryptexDir = '', [string]$ExtraDisk = '', [string]$RootDev = '',
	[string]$NvramFile = '', [string]$EfiDir = '', [string]$SmcKeyFile = '', [string]$SmbiosFile = '', [string]$KextDirs = '', [string]$Gpu = '',
	[switch]$RealAmfi, [switch]$RealSandbox, [string]$Share = '', [string]$ShareName = '', [switch]$ShareWrite,
	[switch]$ShareDrives, [string]$ShareDrivesSkip = '', [string]$ShareDrivesWrite = '', [switch]$ShareLocal, [switch]$ShareNetwork)
$ErrorActionPreference = 'Stop'
# 復旧とインストールの起動は、速い形の値を足さない (src/ydkd-xnu/defaults.c)。ディスクに書いている途中で落ちるとイメージが壊れる
if ($null -eq $env:YDK_PLAIN) { $env:YDK_PLAIN = '1' }
$d = $PSScriptRoot
# 本物の Sandbox.kext は本物の AMFI に依存する (代役の YdkAMFI の bundle では結べない)
if ($RealSandbox) { $RealAmfi = [switch]$true }
if ($InstallStage2 -or $InstallStage3) { $RecoveryGui = [switch]$true; $NoRestart = [switch]$true }
if ($InstallStage3 -and (-not $RootSnap -or -not $BootUuid)) { throw '段 3 には -RootSnap (com.apple.os.update-...) と -BootUuid (システムのボリュームの UUID) が要る' }
if ($NoBaseSystem -and -not $InstallStage3) { throw '-NoBaseSystem は段 3 (-InstallStage3) だけ' }
if ($NoBaseSystem -and $NoTargetDisk) { throw '-NoBaseSystem と -NoTargetDisk を両方付けるとディスクが無い' }

# 疎なファイル (書いた所だけホストのディスクを使う) でディスクを作る。疎にできないドライブ (FAT など) では
# 大きさの分だけ場所を取ってしまうので作らない
function New-SparseDisk([string]$Path, [int]$SizeGB) {
	$dir = Split-Path -Parent $Path
	if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Force $dir | Out-Null }
	New-Item -ItemType File $Path | Out-Null
	fsutil sparse setflag "$Path" | Out-Null
	if ($LASTEXITCODE -ne 0) { Remove-Item $Path; throw "疎なファイルにできない (NTFS でないドライブ?): $Path" }
	fsutil file seteof "$Path" ([int64]$SizeGB * 1GB) | Out-Null
	if ($LASTEXITCODE -ne 0) { Remove-Item $Path; throw "ディスクのファイルの大きさを決められない: $Path" }
}

foreach ($f in @('ydkd-xnu.exe', 'ydkproc.exe', 'xnu.dylib', 'rootfs.cpio')) {
	if (-not (Test-Path (Join-Path $d $f))) { throw "$d\$f が無い (tools/mkplay.sh で作る)" }
}
if (-not $HostDir) {
	# 既定: この一式の横の mac_data、無ければリポジトリ (build\play の 2 つ上) の mac_data
	foreach ($c in @((Join-Path $d 'mac_data\System\Library\dyld'),
			(Join-Path $d '..\..\mac_data\System\Library\dyld'))) {
		if (Test-Path (Join-Path $c 'dyld_shared_cache_x86_64h')) { $HostDir = (Resolve-Path $c).Path; break }
	}
}
$argv = @('--boot', '--watchdog=0', '--boot-args=rd=md0', "`"--ramdisk=$(Join-Path $d 'rootfs.cpio')`"")
# 本物の dyld (/usr/lib) と Apple のコマンド (/apple) はホストのファイルとして見せる (hostfs が syscall と %gs を書き換える)
if (Test-Path (Join-Path $d 'dyld-lib')) { $argv += "`"--hostdir=/usr/lib=$(Join-Path $d 'dyld-lib')`"" }
if (Test-Path (Join-Path $d 'apple-bin')) { $argv += "`"--hostdir=/apple=$(Join-Path $d 'apple-bin')`"" }
if (Test-Path (Join-Path $d 'terminfo')) { $argv += "`"--hostdir=/usr/share/terminfo=$(Join-Path $d 'terminfo')`"" }
if (Test-Path (Join-Path $d 'coreservices')) { $argv += "`"--hostdir=/System/Library/CoreServices=$(Join-Path $d 'coreservices')`"" }
if ($HostDir) {
	$argv += "`"--hostdir=/System/Library/dyld=$HostDir`""
	Write-Host "共有キャッシュ: $HostDir (初めての起動では、syscall を調べるのに十数秒かかる)"
} else {
	Write-Host "共有キャッシュが見つからない (-HostDir で指す)。Apple のバイナリは libSystem が無くて止まる"
}
if ($Launchd) {
	if (-not $HostDir) { throw "共有キャッシュ (mac_data) が見つからない" }
	# mac_data の根 (HostDir は mac_data\System\Library\dyld)
	$macroot = (Resolve-Path (Join-Path $HostDir '..\..\..')).Path
	$argv = @('--boot', '--watchdog=0', '--boot-args=rd=md0', "`"--ramdisk=$(Join-Path $d 'macroot.cpio')`"",
		"`"--hostdir=/=$macroot`"", "`"--hostdir=/System/Library/LaunchDaemons=$(Join-Path $d 'launchd')`"")
	if (Test-Path (Join-Path $d 'local-bin')) { $argv += "`"--hostdir=/usr/local/bin=$(Join-Path $d 'local-bin')`"" }
	Write-Host "launchd で起動する (ルートに $macroot を重ねる)"
}
if ($Recovery -or $RecoveryMulti -or $RecoveryGui) {
	# ディスクのイメージ (Recovery の BaseSystem) と、書き換えの表を作るための取り出し
	# (-NoBaseSystem の段 3 では付けない)
	$img = $null; $patch = $null
	$w = Join-Path $d '..\..\download\work'
	if (-not $NoBaseSystem) {
		if ($RecoveryDir) {
			$img = Join-Path $RecoveryDir 'basesystem.img'; $patch = Join-Path $RecoveryDir 'patch'
		} else {
			$img = Join-Path $w 'basesystem26.img'; $patch = Join-Path $w 'bs26'
		}
		if (-not (Test-Path $img) -or -not (Test-Path $patch)) {
			throw "Recovery のイメージが無い: $img と $patch (tools/mkrecovery.sh BaseSystem.dmg <dir> で作り、-RecoveryDir で指す)"
		}
		$img = (Resolve-Path $img).Path; $patch = (Resolve-Path $patch).Path
	}
	$ba = if ($Recovery) { 'rd=disk0s1 -s ydk_recovery=1' } else { 'rd=disk0s1 ydk_recovery=1' }
	if ($RootDev) { $ba = $ba -replace '^rd=disk0s1', "rd=$RootDev" }
	if ($VerboseBoot) { $ba += ' -v' }
	if ($Lang) { $ba += " ydk_lang=$Lang" }
	if ($InstallStage2) { $ba += ' -rootdmg-ramdisk lca-boot-mode=autoinstall-msu' }
	# 段 3: 入れた macOS を、ルートのボリュームの UUID (/chosen の boot-uuid) とスナップショットの名前で起動し、封印の確かめを外す
	# boot-uuid は Data (ボリュームグループ) の UUID: pid 1 の libignition が kern.bootuuid を Preboot のグループの名前に使う。
	# -RootDev があれば rd= も付け、ルートはそちら (devtree.c が /chosen の root-matching を置く)
	if ($InstallStage3) {
		$ba = "ydk_unauth_root=1 ydk_rootsnap=$RootSnap ydk_bootuuid=$BootUuid"
		if ($RootDev) { $ba = "rd=$RootDev $ba" }
		if ($VerboseBoot) { $ba += ' -v' }
	}
	if ($BootArgs) { $ba += " $BootArgs" }
	if ($RealAmfi) { $ba += ' ydk_realamfi=1' }
	if ($RealSandbox) { $ba += ' ydk_realsbx=1' }
	# 書き換えの表に無いコードのファイル (インストールで入るものなど) を受け取って置く所。次の起動からも使う
	$rtpatch = if ($RecoveryDir) { Join-Path $RecoveryDir 'rtpatch' } else { Join-Path $w 'rtpatch' }
	# NVRAM (選んだ言語など) を次の起動に残すファイル。消せば NVRAM を消した Mac と同じになる
	$nvram = if ($NvramFile) { $NvramFile } elseif ($RecoveryDir) { Join-Path $RecoveryDir 'nvram.bin' } else { Join-Path $w 'nvram.bin' }
	if ($InstallStage2) {
		# 段 1 が書いた製品の場所 (msu-product-url://<ボリュームの UUID>/macOS%20Install%20Data)。無ければ段 2 は fail back
		# して NVRAM を消すので起動しない
		$nv = if (Test-Path $nvram) { [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($nvram)) } else { '' }
		$m = [regex]::Match($nv, 'msu-product-url=([^\x00]*)')
		if (-not $m.Success) { throw "段 2: $nvram に msu-product-url が無い (段 1 が終わっていない)" }
		Write-Host "段 2: msu-product-url=$($m.Groups[1].Value)"
	}
	$argv = @('--boot', "--watchdog=$Watchdog", "--mem=$Mem", "--cpus=$Cpus", "--boot-args=`"$ba`"")
	if ($img) { $argv += @("`"--disk=${img}:ro`"", "`"--patchdir=$patch`"") }
	$argv += @("`"--rtpatch=$rtpatch`"", "`"--nvram=$nvram`"")
	# 共有キャッシュの影の置き場所: ydkd-xnu は --patchdir の親の shadow を使うので、--patchdir が無い時は同じ所を指す
	if (-not $img) {
		$shadow = if ($RecoveryDir) { Join-Path $RecoveryDir 'shadow' } else { Join-Path $w 'shadow' }
		$argv += "`"--shadowdir=$shadow`""
	}
	# 2 つ目のディスク (/dev/disk1): macOS を入れる先。既定は BaseSystem のイメージの横。-NoBaseSystem なら disk0 で、作らない
	if (-not $NoTargetDisk) {
		$t = if ($TargetDisk) { $TargetDisk } elseif ($RecoveryDir) { Join-Path $RecoveryDir 'target.img' } else { Join-Path $w 'target.img' }
		if (-not (Test-Path $t)) {
			if ($NoBaseSystem) { throw "入れた macOS のディスクが無い: $t" }
			New-SparseDisk $t $TargetSizeGB
			Write-Host "ディスクを作った: $t ($TargetSizeGB GB の疎なファイル。書いた分だけ場所を取る)"
		}
		$t = (Resolve-Path $t).Path
		$argv += "`"--disk=$t`""
		if ($NoBaseSystem) { Write-Host "ディスク: $t (入れた macOS。Recovery のイメージは付けない)" }
		else { Write-Host "2 つ目のディスク: $t (ディスクユーティリティで APFS に消去して使う)" }
	}
	if ($ExtraDisk) {
		$argv += "`"--disk=$((Resolve-Path $ExtraDisk).Path)`""
		Write-Host "3 つ目のディスク: $ExtraDisk"
	}
	# 起動時の kext: この一式の (自前の) もの、リポジトリの download\work の Apple の kext の取り出し (tools/mkwork.sh。
	# kdk26-apfs は 2 つ目のディスクの APFS に要る。kdk26-di はディスクイメージ (AppleDiskImages2、IOHDIXController。
	# インストーラーが落とした InstallAssistant.pkg を付けるのに要る)。kdk26-fsc は APFS の透過圧縮 (製品の BaseSystem)
	foreach ($k in @((Join-Path $d 'xnu-kexts'), (Join-Path $d 'gfx-kexts'), (Join-Path $d 'hid-kexts'),
			(Join-Path $w 'hid26'), (Join-Path $w 'kdk26-kc'), (Join-Path $w 'kdk26-apfs'), (Join-Path $w 'kdk26-di'), (Join-Path $w 'kdk26-fsc'))) {
		if (Test-Path $k) { $argv += "`"--kextdir=$((Resolve-Path $k).Path)`"" }
	}
	# -KextDirs: 試しの kext の置き場 (「;」区切り。例 Metal の段 0 の reims の kext。internal/design/metal-stage0.md)。既定は無し
	foreach ($k in ($KextDirs -split ';' | Where-Object { $_ })) {
		$argv += "`"--kextdir=$((Resolve-Path $k).Path)`""
		Write-Host "試しの kext の置き場: $k"
	}
	# -Gpu: reims-vgpu のホストの DLL (Metal の段 1。internal/design/metal-stage1.md)。ydkd-xnu の --gpu。起動の引数 ydk_gpu=1 は呼ぶ側が足す
	if ($Gpu) {
		$argv += "`"--gpu=$((Resolve-Path $Gpu).Path)`""
		Write-Host "GPU: $Gpu"
	}
	# 段 3: OS の Cryptex (os.dmg) をホストで取り出したものを、コードのページの書き換えの表 (--patchdir) に足す。
	# ゲストに見せるのではない (ゲストは Preboot の Cryptexes/OS に写した中身を使う。internal/design/install-stage3.md の 7.0)
	if ($InstallStage3 -and $CryptexDir) {
		$argv += "`"--patchdir=$((Resolve-Path $CryptexDir).Path)`""
	}
	# 段 3: AppleKeyStore を読み込めるようにする (internal/design/install-stage3.md の 7.4)。KDK の AppleSEPManager と
	# IOSlaveProcessor (download\work\kdk26-aks) と、AMFI と AppleUSBTDM の bundle の代わり (aks-kexts)。無いと
	# 設定アシスタントが「手動で再フォーマットされたディスク」(NO_OWNERS) を出す
	if ($InstallStage3) {
		$aks = Join-Path $d 'aks-kexts'
		# 本物の AMFI のモードでは、AMFI の bundle の代わり (YdkAMFI。本物と同じ bundle id) を渡さない。AppleUSBTDM の
		# 代わりだけを別の置き場に写して渡す (--kextdir は置き場の下の kext を全部渡すため)
		if ($RealAmfi -and (Test-Path (Join-Path $aks 'YdkUSBTDM.kext'))) {
			$aksr = Join-Path $d 'aks-kexts-realamfi'
			if (Test-Path $aksr) { Remove-Item -Recurse -Force $aksr }
			New-Item -ItemType Directory -Force $aksr | Out-Null
			Copy-Item -Recurse (Join-Path $aks 'YdkUSBTDM.kext') $aksr
			$aks = $aksr
		}
		foreach ($k in @($aks, (Join-Path $w 'kdk26-aks'))) {
			if (Test-Path $k) { $argv += "`"--kextdir=$((Resolve-Path $k).Path)`"" } else { Write-Host "注意: $k が無い (AppleKeyStore が読み込めない)" }
		}
	}
	# 本物の AMFI のモード (internal/todo/plan-real-amfi.md): KDK の本物の kext (tools/mkseckexts.sh で download\work\kdk26-amfi
	# に作る)。依存の corecrypto、CoreTrust、AppleImage4、CoreAnalyticsFamily は kdk26-apfs で渡している
	if ($RealAmfi) {
		$ak = Join-Path $w 'kdk26-amfi'
		if (-not (Test-Path (Join-Path $ak 'AppleMobileFileIntegrity.kext'))) { throw "$ak に本物の AMFI が無い (tools/mkseckexts.sh で作る)" }
		$argv += "`"--kextdir=$((Resolve-Path $ak).Path)`""
		Write-Host "本物の AMFI のモード: $ak"
	}
	# hostFS (internal/todo/plan-hostfs.md): Windows のフォルダをゲストの /Volumes/<名前> に見せる (段 1: 読むだけ)。既定は無し
	if ($Share) {
		$argv += "`"--share=$((Resolve-Path $Share).Path)`""
		if ($ShareName) { $argv += "`"--share-name=$ShareName`"" }
		if ($ShareWrite) { $argv += '--share-write' }
		Write-Host "共有: $Share$(if ($ShareName) { " (/Volumes/$ShareName)" })$(if ($ShareWrite) { '、読み書き' } else { '、読むだけ' })"
	}
	# ドライブを全部 (WSL の /mnt/c の形で /Volumes/C)。既定は読むだけ、-ShareDrivesWrite の文字だけ書ける
	if ($ShareDrives) {
		$argv += '--share-drives'
		if ($ShareDrivesSkip) { $argv += "--share-drives-skip=$($ShareDrivesSkip -replace '[^A-Za-z]', '')" }
		if ($ShareDrivesWrite) { $argv += "--share-drives-write=$($ShareDrivesWrite -replace '[^A-Za-z]', '')" }
		Write-Host "共有: ドライブを全部$(if ($ShareDrivesSkip) { " ($ShareDrivesSkip を除く)" })、書けるのは $(if ($ShareDrivesWrite) { $ShareDrivesWrite } else { 'なし' })"
	}
	# 共有はローカルのボリュームとして付ける (12-05 から既定。Finder でディスクの絵柄、サイドバーの「場所」とデスクトップに出る。
	# Spotlight の索引は作られない。書ける共有では Finder の削除が .Trashes に入る。plan-hostfs.md)。-ShareNetwork で前の
	# ネットワークのボリュームの扱い (サイドバーに出ない)。-ShareLocal は前の名残 (何もしない)
	if (($Share -or $ShareDrives) -and -not $ShareNetwork) { $argv += '--share-local' }
	# 本物の Sandbox のモード: Sandbox.kext と AppleMatch.kext (download\work\kdk26-sbx)、Quarantine.kext (kdk26-qtn)。
	# 本物の Sandbox は本物の Quarantine が渡す「責任の関数」の表を使うので、2 つは一緒に入れる (tools/mkseckexts.sh で作る)
	if ($RealSandbox) {
		$sk = Join-Path $w 'kdk26-sbx'
		$qk = Join-Path $w 'kdk26-qtn'
		if (-not (Test-Path (Join-Path $sk 'Sandbox.kext'))) { throw "$sk に本物の Sandbox が無い (tools/mkseckexts.sh で作る)" }
		if (-not (Test-Path (Join-Path $qk 'Quarantine.kext'))) { throw "$qk に本物の Quarantine が無い (tools/mkseckexts.sh で作る)" }
		$argv += "`"--kextdir=$((Resolve-Path $sk).Path)`""
		$argv += "`"--kextdir=$((Resolve-Path $qk).Path)`""
		Write-Host "本物の Sandbox と Quarantine のモード: $sk、$qk"
	}
	# SMC (internal/design/install-stage3.md の 7.3): 鍵のファイルの中身は読まずに ydkd-xnu に渡す
	if ($SmcKeyFile) {
		$smck = @((Join-Path $d 'smc-kexts'), (Join-Path $w 'kdk26-smc'))
		foreach ($k in $smck) { if (-not (Test-Path $k)) { throw "SMC: $k が無い (tools/mkplay.sh、tools/mkwork.sh で作る)" } }
		$argv += "`"--smc-keys=$((Resolve-Path $SmcKeyFile).Path)`""
		foreach ($k in $smck) { $argv += "`"--kextdir=$((Resolve-Path $k).Path)`"" }
		Write-Host "SMC: 鍵のファイル $SmcKeyFile"
	}
	if ($EfiDir) {
		$argv += "`"--hostdir=/.ydk-efi=$((Resolve-Path $EfiDir).Path)`""
	}
	# 機種の情報 (internal/design/smbios.md): 利用者の Mac の値のファイルの中身は読まずに ydkd-xnu に渡す
	if ($SmbiosFile) {
		$argv += "`"--smbios=$((Resolve-Path $SmbiosFile).Path)`""
		Write-Host "SMBIOS: 機種の情報のファイル $SmbiosFile"
		# AppleSMBIOS (KDK の出来合いのもの。tools/mkwork.sh の kdk26-smbios): arch 層が置いた SMBIOS の表を読む
		$smbk = Join-Path $w 'kdk26-smbios'
		if (Test-Path $smbk) { $argv += "`"--kextdir=$((Resolve-Path $smbk).Path)`"" } else { Write-Host "注意: $smbk が無い (tools/mkwork.sh で作る。表は置くが読む kext が無い)" }
	}
	# ネットワーク: en0 の kext (net-kexts)、KDK の IONetworkingFamily (download\work\kdk26-net)、libslirp の DLL が揃えば --net
	$netk = @((Join-Path $d 'net-kexts'), (Join-Path $w 'kdk26-net'))
	if ($NoNet) {
		Write-Host "ネットワークを使わない (-NoNet)"
	} elseif (-not (Test-Path (Join-Path $d 'libslirp-0.dll'))) {
		Write-Host "ネットワーク無し: libslirp-0.dll が無い (tools/mkplay.sh で写す)"
	} elseif (-not ((Test-Path $netk[0]) -and (Test-Path $netk[1]))) {
		Write-Host "ネットワーク無し: $($netk -join ' か ') が無い (tools/mkwork.sh で kdk26-net を作る)"
	} else {
		$argv += '--net'
		foreach ($k in $netk) { $argv += "`"--kextdir=$((Resolve-Path $k).Path)`"" }
		Write-Host "ネットワーク: en0 (DHCP 10.0.2.15)、ホストのユーザーモードの NAT (libslirp)"
	}
	# 音: YdkAudio.kext (audio-kexts) と KDK の IOAudioFamily (download\work\kdk26-audio) が揃えば --audio
	$audk = @((Join-Path $d 'audio-kexts'), (Join-Path $w 'kdk26-audio'))
	if ((Test-Path $audk[0]) -and (Test-Path $audk[1])) {
		$argv += '--audio'
		foreach ($k in $audk) { $argv += "`"--kextdir=$((Resolve-Path $k).Path)`"" }
	}
	if ($RecoveryGui -or $Recovery) { $argv += "--fb=$Fb" }
	$what = if ($img) { "Recovery を起動する ($img" } else { '入れた macOS を起動する (Recovery のイメージなし' }
	Write-Host "$what、CPU $Cpus 個、メモリ $Mem MB)。初めての起動では、書き換えの表を作るのに数分かかる"
	if ($RecoveryGui) {
		Write-Host "言語の選択の画面まで 1 分半ほど (選んだ言語が NVRAM に残っていれば、macOS 復旧の画面まで 40 秒ほど)"
		Write-Host "ウィンドウを閉じると最小化する (止めるのはこのコンソールで Ctrl-C)"
	}
}
$argv += "`"$(Join-Path $d 'xnu.dylib')`""
$env:YDK_TRAP = if ($Veh) { 'veh' } else { 'debug' }
$log = Join-Path $d 'play.log'
# 終了コード 12 (ゲストが再起動を頼んだ。shutdown -r など) なら起動し直す (本物の Mac の再起動に当たる)。前の記録は
# play.prev.log に残す。起動してすぐ再起動を繰り返す時 (30 秒未満が 3 回続いた) と、10 回を超えた時は止める
$restarts = 0; $quick = 0
while ($true) {
	$t0 = Get-Date
	$p = Start-Process -FilePath (Join-Path $d 'ydkd-xnu.exe') -ArgumentList $argv -NoNewWindow -Wait -PassThru `
		-RedirectStandardError $log
	if ($p.ExitCode -ne 12 -or $NoRestart) { break }
	$quick = if (((Get-Date) - $t0).TotalSeconds -lt 30) { $quick + 1 } else { 0 }
	$restarts++
	if ($quick -ge 3 -or $restarts -gt 10) {
		Write-Host ""
		Write-Host "再起動が続くので止める ($restarts 回)"
		break
	}
	Copy-Item -Force $log (Join-Path $d 'play.prev.log')
	Write-Host ""
	Write-Host "ゲストが再起動した。起動し直す ($restarts 回目)"
}
Write-Host ""
$why = switch ($p.ExitCode) {
	6 { 'XNU の panic (busybox などで init が終わった時も)' }
	8 { '見張り (-Watchdog) の時間切れ' }
	11 { 'ゲストが電源を切った (shutdown -h など)' }
	12 { 'ゲストが再起動を頼んだ' }
	default { '' }
}
Write-Host "ydkd-xnu が終わった (終了コード $($p.ExitCode)$(if ($why) { "。$why" }))。記録: $log"
# 呼び手 (tools/start-macos.ps1) が電源断 (11) と再起動 (12) を見分けられるように、ydkd-xnu の終了コードを返す
exit $p.ExitCode
