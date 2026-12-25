# 入れた macOS 26 を、ふだん使いの形で起こす。起こし方 (イメージから起動の値を読む、AMFI の鍵の判定、kext の置き場、環境変数) は
# build\ydkmac-cli.exe (src/launcher) の 1 か所にあり、12-08 からはその --print-args で環境変数と ydkd-xnu の行を出させて、この台本が
# ydkd-xnu.exe を直に起こす (再起動で起こし直す、止めるのは自分で起こしたものだけ)。-Launcher で前の形 (ydkmac-cli start に任せる)。
#   pwsh -File tools\start-macos.ps1 [-Image <ディスクのイメージ>] [-Nvram <file>] [-Cpus N] [-Mem 6144] [-NoGpu] [-Fb 1280x800]
#                                    [-Perf] [-NoGuard] [-WithBaseSystem] [-BootArgs '<足す起動の引数>'] [-PrintArgs]
# 引数は前と同じ (下の param)。ydkmac-cli の引数に直して渡す (--defaults なので、ランチャーの GUI の設定 download\launcher.ini は
# 使わない)。-PrintArgs: 起こさずに、ydkmac-cli が組み立てる ydkd-xnu の行と環境変数を出す。
# -Ipsw <版かフォルダ>: IPSW から作ったディスク (tools/aea/ipsw-mkdisk.ps1) をフル ARM64 で起こす。例: -Ipsw 27.3。
#   版だけなら download\macos-image.txt のイメージと同じフォルダの ipsw-<版>。要る設定は meta.json の版で決める (下の Get-IpswPlan)。
#   -PrintArgs と合わせると、起こさずに行を見られる
#   27 以上は、変換した共有キャッシュ (tools\aea\ipsw-aot.ps1) があれば全部のプロセスで 1 つ使う (メモリが減る)。落ち方が残っているので
#   (decisions-2026-12-22 の 5)、おかしければ -NoShareAot で切る
#   -Es: 本物の EndpointSecurity.kext (27 の x86_64) も載せる。無いと xprotectd と endpointsecurityd が終わっては起き直し続ける
#   -Fp: 本物の FairPlayIOKit.kext (27 の arm64e) も載せる。無いと lskdd が終わっては起き直し続ける
# イメージは -Image、無ければ download\macos-image.txt の 1 行目、それも無ければ download\work\target.img。NVRAM は -Nvram、
# 無ければ <イメージ>.nvram (既定のイメージで download\work\nvram-stage3.bin があればそれ。前からの形)。
# 音は既定で鳴る (一式に audio-kexts、download\work に kdk26-audio がある時)。-NoAudio で切る。-Mic: Windows のマイクをゲストに見せる (既定は見せない)
# -NoGuard でなければ、見張り (exp/stage3/hostsample.ps1) がホストのコミットの残りを見て、2 GB を切ったらゲストに
# システム終了を頼み、90 秒たっても止まらなければ STOP を作り、この台本が ydkd-xnu を止める。記録は build\logs\daily\<日時>
# (console-N.log、play-N.log、launcher.txt、host.tsv)。終了コードは ydkd-xnu のもの (11 = ふつうの電源断)
[CmdletBinding()]
param([string]$Image = '', [string]$Nvram = '', [int]$Cpus = 0, [int]$Mem = 0, [switch]$NoGpu, [string]$Fb = '1280x800',
	[switch]$Perf, [switch]$NoGuard, [switch]$WithBaseSystem, [ValidateSet('debug', 'veh', 'hybrid')][string]$Trap = 'debug',
	[string]$BootArgs = '', [switch]$NoRestart, [switch]$NoClipboard, [switch]$RealGraft, [switch]$FakeGraft, [switch]$RealAmfi, [switch]$FakeAmfi,
	[switch]$RealSandbox, [switch]$FakeSandbox, [string]$Share = '', [string]$ShareName = '', [switch]$ShareWrite, [switch]$ShareDrives,
	[string]$ShareDrivesSkip = '', [string]$ShareDrivesWrite = '', [switch]$ShareLocal, [switch]$ShareNetwork, [switch]$PrintArgs,
	[switch]$Launcher, [switch]$Arm64, [switch]$Arm64Full, [string]$Ipsw = '', [switch]$NoShareAot, [switch]$NoShadow, [switch]$Es, [switch]$Fp,
	[switch]$NoAudio, [switch]$Mic)
# -RealGraft、-RealAmfi、-RealSandbox、-ShareLocal は前の呼び方のために受けるだけ (今は既定)
$ErrorActionPreference = 'Stop'
# 相対のパスは呼んだ所から見る (下でリポジトリの直下に移る前に解く)
if ($Image) { $Image = (Resolve-Path $Image).Path }
if ($Nvram) { $Nvram = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Nvram) }
if ($Share) { $Share = (Resolve-Path $Share).Path }
Set-Location (Resolve-Path "$PSScriptRoot\..")

# IPSW のフォルダから、起動に足すものを決める
function Get-IpswPlan([string]$where) {
	$dir = $where
	if (-not (Test-Path $dir -PathType Container)) {
		if (-not (Test-Path 'download\macos-image.txt')) { throw "-Ipsw: フォルダが無い: $where" }
		$base = Split-Path -Parent (Get-Content 'download\macos-image.txt' -TotalCount 1).Trim().Trim('"')
		$dir = Join-Path $base "ipsw-$where"
	}
	if (-not (Test-Path $dir -PathType Container)) { throw "-Ipsw: フォルダが無い: $dir" }
	$dir = (Resolve-Path $dir).Path
	foreach ($n in 'meta.json', 'target.img', 'arm64\dyld_shared_cache_arm64e') {
		if (-not (Test-Path (Join-Path $dir $n))) { throw "-Ipsw: $dir に $n が無い (tools\aea\ipsw-mkdisk.ps1 で作る)" }
	}
	$ver = (Get-Content (Join-Path $dir 'meta.json') -Raw | ConvertFrom-Json).version
	$plan = @{ Dir = $dir; Version = $ver; Env = @("YDK_A64_AOT=$dir\jit.aot"); BootArgs = ''; KextDir = ''; Kernel = '' }
	if (([version]$ver).Major -ge 27) {
		# 影 (共有キャッシュのビュー) は 26 と同じくランチャーの既定で入る。-NoShadow で切る (プロセスを起こすのが遅くなる)
		$plan.Env += 'YDK_A64_TBFIX=1'
		if ($NoShadow) { $plan.Env += 'YDK_A64_SHADOW=0', 'YDK_A64_TBFIX_K=0' }
		# 変換した共有キャッシュ (direct map。tools\aea\ipsw-aot.ps1 が作る) があれば、全部のプロセスで 1 つ使う。無いか -NoShareAot なら切る
		# (プロセスごとに写しを持つので、1 プロセス 50 MB ほど多く使う)。play-a64 の ydkproc の版と、キャッシュの UUID が合うものだけ
		# 置き場は、ディスクの隣の aot-<版> (H: の SSD。2026-12-25) を先に、無ければ前からの build\aot\ipsw-<版>
		# (今の版の物がある方。どちらにも無ければ共有なし)
		$b = [byte[]]::new(16); $fs = [IO.File]::OpenRead((Join-Path $dir 'arm64\dyld_shared_cache_arm64e'))
		try { $null = $fs.Seek(0x58, 'Begin'); $null = $fs.Read($b, 0, 16) } finally { $fs.Dispose() }
		$dm = ''
		foreach ($root in (Join-Path (Split-Path -Parent $dir) "aot-$ver"), (Join-Path (Get-Location) "build\aot\ipsw-$ver")) {
			if (-not (Test-Path $root) -or -not (Test-Path 'build\play-a64\a64aot.exe')) { continue }
			$dm = Join-Path (& 'build\play-a64\a64aot.exe' --root $root where | Select-Object -Last 1) ((-join ($b | ForEach-Object { $_.ToString('x2') })) + '.dmaot')
			if (Test-Path $dm) { break }
		}
		if (-not $NoShareAot -and $dm -and (Test-Path $dm)) { $plan.Env += "YDK_A64_AOTROOT=$root" } else { $plan.Env += 'YDK_A64_DSC=0' }
		$plan.BootArgs = "ydk_a64_ok=*$(if ($NoShadow) { ' ydk_a64_shadow=0 ydk_a64_tbfix_k=0' })"
		# TimeSync 系の kext (無いと WindowServer の待つ clocksyncd が進まない)
		$plan.KextDir = Join-Path (Get-Location) 'download\work\kdk26-ts'
		if (-not (Test-Path (Join-Path $plan.KextDir 'IOTimeSyncFamily.kext'))) { throw "-Ipsw: $($plan.KextDir) が無い (tools/mkwork.sh で作る)" }
		# play-a64 のカーネルには 27 の直し (sub-product-type など) がまだ入っていないので、build\ のを使う
		$plan.Kernel = Join-Path (Get-Location) 'build\xnu.dylib'
		foreach ($k in $plan.Kernel, "$($plan.Kernel).poison") { if (-not (Test-Path $k)) { throw "-Ipsw: $k が無い" } }
	}
	$plan
}

# ydkmac-cli が出した行に、ランチャーが知らないもの (足す kext のフォルダ、カーネルの差し替え) を入れる
function Edit-GuestLine([string]$line) {
	if (-not $ipswPlan) { return $line }
	if ($ipswPlan.KextDir) {
		if ($line -notmatch ' --fb=') { throw "ydkd-xnu の行に --fb が無い: $line" }
		$line = $line.Replace(' --fb=', " --kextdir=$($ipswPlan.KextDir) --fb=")
	}
	# 本物の Sandbox で起こす時、27 の決まりは 26 の Sandbox.kext が断るので、27.3 のもの (arm64e を a64k で。tests/a64/kext/sbx27.sh) に替える
	$sb = Join-Path (Get-Location) 'download\work\kdk26-sbx'
	if ($ipswPlan.Kernel -and $line.Contains("--kextdir=$sb ")) {
		$sb27 = Join-Path (Get-Location) 'build\a64\kext27'
		foreach ($k in 'Sandbox.kext', 'AppleMatch.kext') { if (-not (Test-Path (Join-Path $sb27 $k))) { throw "-Ipsw: $sb27 に $k が無い (tests/a64/kext/sbx27.sh で作る)" } }
		$line = $line.Replace("--kextdir=$sb ", "--kextdir=$sb27 ")
		if ($Fp) {
			# 27 の本物の FairPlayIOKit.kext (arm64e。a64k で包んだもの)。27 の lskdd が起きてすぐに探し、無いと exit 92 で終わる
			$fpd = Join-Path (Get-Location) 'build\a64\kext27fp'
			if (-not (Test-Path (Join-Path $fpd 'FairPlayIOKit.kext'))) { throw "-Fp: $fpd に FairPlayIOKit.kext が無い (KDK 26C5047e から取り出して tools/a64kext.py で包む)" }
			$line = $line.Replace(' --fb=', " --kextdir=$fpd --fb=")
		}
		if ($Es) {
			# AMFI と Quarantine の関数を使うので、本物の Sandbox の一式がある時だけ
			$esd = Join-Path (Get-Location) 'download\work\kdk27-es\System\Library\Extensions'
			if (-not (Test-Path (Join-Path $esd 'EndpointSecurity.kext'))) { throw "-Es: $esd に EndpointSecurity.kext が無い (KDK 26C5047e から tools/kdkextract.py で取り出す)" }
			$line = $line.Replace(' --fb=', " --kextdir=$esd --fb=")
			# 27 の kext の使う関数 (csblob_get_cdhash_with_length など) は、play-a64 の公開の一覧にまだ無い。build\xnu.dylib と対の build\xnu-kexts を使う
			$xk = Join-Path (Get-Location) 'build\play-a64\xnu-kexts'; $xkn = Join-Path (Get-Location) 'build\xnu-kexts'
			if (-not $line.Contains("--kextdir=$xk ")) { throw "ydkd-xnu の行に --kextdir=$xk が無い: $line" }
			if (-not (Select-String -Path "$xkn\System.kext\PlugIns\*\*" -Pattern '_csblob_get_cdhash_with_length' -List)) { throw "-Es: $xkn の公開の一覧が古い (パッチ 0067 の版のカーネルと一緒に入れ替える)" }
			$line = $line.Replace("--kextdir=$xk ", "--kextdir=$xkn ")
		}
	} elseif ($Es -or $Fp) {
		throw '-Es と -Fp は、27 を本物の Sandbox で起こす時だけ (NVRAM に AMFITrustedKeys が要る)'
	}
	if ($ipswPlan.Kernel) {
		$old = Join-Path (Get-Location) 'build\play-a64\xnu.dylib'
		if (-not $line.EndsWith($old)) { throw "ydkd-xnu の行の終わりが $old でない: $line" }
		$line = $line.Substring(0, $line.Length - $old.Length) + $ipswPlan.Kernel
	}
	$line
}

$ipswPlan = $null
if ($Ipsw) {
	if ($Launcher) { throw '-Ipsw は -Launcher と一緒に使えない (行を直せない)' }
	$ipswPlan = Get-IpswPlan $Ipsw
	if (-not $Image) { $Image = Join-Path $ipswPlan.Dir 'target.img' }
	$Arm64Full = $true
	$env:YDK_A64_DIR = Join-Path $ipswPlan.Dir 'arm64'
	$BootArgs = "$($ipswPlan.BootArgs) $BootArgs".Trim()
	# 8 個: カーネルの中を並んで走れる数と、ゲストが並べる仕事の数 (hw.ncpu。Xcode の既定の並列の数) になる。前は 6 (2026-12-22 に確かめた数)
	if ($Cpus -eq 0 -and $ipswPlan.Kernel) { $Cpus = [Math]::Max(6, [Math]::Min(8, [Environment]::ProcessorCount - 8)) }
	# メモリ: 使えるコミットが 70 GB 以上あれば 24 GB (Xcode とシミュレーターとビルドで、16 GB では足りなくなりうる。足りなくなった時の圧縮は危ない)
	if ($Mem -eq 0 -and $ipswPlan.Kernel) {
		$os = Get-CimInstance Win32_OperatingSystem
		if ($os.FreeVirtualMemory / 1MB -ge 70 -and $os.FreePhysicalMemory / 1MB -ge 50) { $Mem = 24576 }
	}
	Write-Host "macOS $($ipswPlan.Version) (IPSW): $($ipswPlan.Dir)、変換したコードの共有 $(if ($ipswPlan.Env -match 'AOTROOT') { 'あり' } else { 'なし' })"
}
$cli = (Join-Path (Get-Location) 'build\ydkmac-cli.exe')
if (-not (Test-Path $cli)) { throw "$cli が無い (pwsh -File tools\build.ps1 build/ydkmac-cli.exe で組む)" }
# 既定のイメージ: download\macos-image.txt が無い時だけ、前からの download\work\target.img (と nvram-stage3.bin)
if (-not $Image -and -not (Test-Path 'download\macos-image.txt')) {
	$Image = (Resolve-Path 'download\work\target.img').Path
	if (-not $Nvram -and (Test-Path 'download\work\nvram-stage3.bin')) { $Nvram = (Resolve-Path 'download\work\nvram-stage3.bin').Path }
}
$a = @('--defaults', '--cpus', $Cpus, '--fb', $Fb, '--trap', $Trap)
if ($Mem -gt 0) { $a += '--mem', $Mem } # 0 はランチャーの既定 (ホストのメモリから。90 GB 以上で 16 GB、64 GB 以上で 12 GB)
if ($Image) { $a += @('--image', $Image) }
if ($Nvram) { $a += @('--nvram', $Nvram) }
if ($NoGpu) { $a += '--no-gpu' }
if ($Arm64Full) { $a += '--arm64-full' } # ユーザーランド全体をフル ARM64 で (launchd / WindowServer / デーモン含む)
elseif ($Arm64) { $a += '--arm64' } # 開くアプリを ARM で (build\play-a64 の版。tools/install-arm.ps1 で作る)
if ($Perf) { $a += '--perf' }
if ($NoRestart) { $a += '--no-restart' }
if ($NoClipboard) { $a += '--no-clipboard' }
if ($NoAudio) { $a += '--no-audio' }
if ($Mic) { $a += '--mic' }
if ($FakeAmfi) { $a += '--no-real-amfi' }
if ($FakeSandbox) { $a += '--no-real-sandbox' }
if ($FakeGraft) { $a += @('--boot-args', 'ydk_fakegraft=1') }
if ($BootArgs) { $a += @('--boot-args', $BootArgs) }
if ($Share) {
	$a += @('--share', $Share)
	if ($ShareName) { $a += @('--share-name', $ShareName) }
	if ($ShareWrite) { $a += '--share-write' }
}
# -ShareDrives は前と同じく、-ShareDrivesSkip の文字の外は全部見せる (ランチャーの既定の「プロファイルのドライブを見せない」は使わない)
if ($ShareDrives) {
	$a += @('--drives', '--drives-hide', ($ShareDrivesSkip -replace '[^A-Za-z]', ''))
	if ($ShareDrivesWrite) { $a += @('--drives-write', ($ShareDrivesWrite -replace '[^A-Za-z]', '')) }
}
if ($ShareNetwork) { $a += '--share-network' }
if ($WithBaseSystem) { $a += '--with-basesystem' }
if ($ipswPlan) { foreach ($e in $ipswPlan.Env) { $a += '--env', $e } }
if ($PrintArgs) {
	if (-not $ipswPlan) {
		& $cli --print-args @a
		exit $LASTEXITCODE
	}
	$oe = [Console]::OutputEncoding
	[Console]::OutputEncoding = [Text.Encoding]::UTF8
	try { $o = @(& $cli --print-args @a 2>&1); $code = $LASTEXITCODE } finally { [Console]::OutputEncoding = $oe }
	foreach ($l in $o) { if ("$l" -match '^\S+\\ydkd-xnu\.exe ') { Edit-GuestLine "$l" } else { "$l" } }
	exit $code
}
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
$log = Join-Path 'build\logs\daily' (Get-Date -Format 'yyyyMMdd-HHmmss')
New-Item -ItemType Directory -Force $log | Out-Null
$log = (Resolve-Path $log).Path
$a += @('--logdir', $log)
$guard = $null
if (-not $NoGuard) {
	$guard = Start-Process pwsh -WindowStyle Hidden -PassThru -ArgumentList @('-NoProfile', '-File',
		(Resolve-Path 'exp\stage3\hostsample.ps1').Path, '-Out', (Join-Path $log 'host.tsv'), '-StopFile', (Join-Path $log 'STOP'))
}
$stop = Join-Path $log 'STOP'
if ($Launcher) {
	# 前の形: ydkmac-cli が起こして見る。見張りが STOP を作ったら (システム終了を頼んでも止まらなかった) ydkd-xnu を止める
	if ($guard) {
		$null = Start-Job -ArgumentList $stop -ScriptBlock {
			param($sf)
			while ($true) {
				Start-Sleep 5
				if (Test-Path $sf) { Get-Process ydkd-xnu -ErrorAction SilentlyContinue | Stop-Process -Force; break }
				if (-not (Get-Process ydkmac-cli -ErrorAction SilentlyContinue)) { break }
			}
		}
	}
	Write-Host "macOS を起こす (ydkmac-cli)。記録: $log"
	Write-Host '止める: macOS のシステム終了、または窓を閉じて「はい」'
	& $cli start @a
	$code = $LASTEXITCODE
	Get-Job | Stop-Job -PassThru | Remove-Job -Force
} else {
	# 既定 (12-08、利用者「普通に動かしてください。ランチャーではなく」): ydkmac-cli には prepare で、起こす前に要るファイル (記録の efi の
	# root_hash と manifest など) を作らせ、環境変数と ydkd-xnu の行を出させるだけで、起こす、待つ、止めるはこの台本が自分で行う (止めるのは自分で起こしたプロセスだけ。ランチャーは名前で ydkproc.exe を
	# 止めて、利用者のもう 1 つの yadokari のプロセスまで止めていた)。記録はランチャーと同じ console-N.log、play-N.log と launcher.txt (台本が終了コードの行を読む)
	# 誤りは記録のフォルダに残す (スクリプトは別の窓でこの台本を起こすので、画面の文は消える)
	trap { "$_
$($_.ScriptStackTrace)" | Out-File (Join-Path $log 'start-macos-error.txt'); break }
	New-Item -ItemType Directory -Force (Join-Path $log 'efi') | Out-Null
	$inFile = Join-Path $log 'input.txt'
	if (-not (Test-Path $inFile)) { New-Item -ItemType File $inFile | Out-Null }
	$n = 0
	$quick = 0
	while ($true) {
		$n++
		# ydkmac-cli はパイプには UTF-8 で書く。新しい窓の pwsh は既定でコンソールのコードページで読むので、日本語の行が化ける (12-08)。
		# 読み方も日本語の見出しに頼らない: 字下げした「名前=値」は環境変数、ydkd-xnu.exe で始まる行が起こす行、作業のフォルダはその場所
		$oe = [Console]::OutputEncoding
		[Console]::OutputEncoding = [Text.Encoding]::UTF8
		try { $o = @(& $cli prepare @a 2>&1) } finally { [Console]::OutputEncoding = $oe }
		if ($LASTEXITCODE) { throw "ydkmac-cli prepare が失敗: $($o -join ' ')" }
		$work = $null; $exe = $null; $argLine = $null
		foreach ($l in $o) {
			$s = "$l"
			if (-not $exe -and $s -match '^\s+([A-Z][A-Z0-9_]*)=(.*)$') { Set-Item -Path "Env:$($Matches[1])" -Value $Matches[2]; continue }
			if ($s -match '^(\S+\\ydkd-xnu\.exe) (.*)$') { $exe = $Matches[1]; $argLine = $Matches[2]; $work = Split-Path -Parent $exe }
		}
		if (-not $exe -or -not $work) { throw "ydkmac-cli --print-args の出力が読めない: $($o -join ' / ')" }
		$argLine = Edit-GuestLine $argLine
		$o | Where-Object { "$_" -notmatch '^\s+YDK_|^環境変数|ydkd-xnu\.exe ' } | Add-Content (Join-Path $log 'launcher.txt')
		$con = Join-Path $log "console-$n.log"
		$ply = Join-Path $log "play-$n.log"
		Write-Host "macOS を起こす ($n 回目、ydkd-xnu.exe を直に)。記録: $log"
		Write-Host '止める: macOS のシステム終了'
		$t0 = Get-Date
		$p = Start-Process -FilePath $exe -ArgumentList $argLine -WorkingDirectory $work -NoNewWindow -PassThru `
			-RedirectStandardOutput $con -RedirectStandardError $ply
		$h = $p.Handle # 終了コードを読めるように開いておく
		while (-not $p.WaitForExit(2000)) {
			if (Test-Path $stop) { Write-Host '見張りが STOP を作った: ydkd-xnu を止める'; $p.Kill(); $p.WaitForExit(); break }
		}
		$code = $p.ExitCode
		Add-Content (Join-Path $log 'launcher.txt') "ydkd-xnu が終わった: 終了コード $code ($n 回目、ydkd-xnu.exe を直に起こした)"
		if ($code -ne 12 -or $NoRestart -or (Test-Path $stop)) { break }
		$quick = if (((Get-Date) - $t0).TotalSeconds -lt 30) { $quick + 1 } else { 0 }
		if ($quick -ge 3 -or $n -ge 10) { Write-Host "再起動がすぐ終わるのが続くので止める ($n 回)"; break }
		Write-Host 'macOS が再起動した。起こし直す'
	}
}
if ($guard -and -not $guard.HasExited) { $guard | Stop-Process -Force -ErrorAction SilentlyContinue }
$why = switch ($code) { 11 { 'macOS が電源を切った' } 6 { 'XNU の panic' } default { '' } }
Write-Host "終わった (終了コード $code$(if ($why) { "。$why" }))。記録: $log"
# 呼んだ側 (tools/firmware.ps1、スクリプト) が電源断 (11) と再起動 (12) を見分けられるように、ydkd-xnu の終了コードで終わる
exit $code