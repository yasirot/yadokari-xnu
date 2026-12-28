# SPDX-License-Identifier: MIT
# iOS 27.3.1 (-Dir の target.img) を build\ub-ios のカーネルで起動する。-Dir を省いた時の決め方は iosdir.ps1。
param(
	[string]$Dir = '',
	[string]$BuildDir = 'build\ub-ios',
	[int]$Cpus = 12,
	[int]$Mem = 12288,
	[string]$Fb = '1200x2600',
	[int]$Watchdog = 480,
	[int]$DumpEvery = 5, # 画面の写しの間隔 (秒)
	[switch]$NoGpu,
	[switch]$WithAudio,
	[switch]$NoNet, # 外とつながない (既定はつなぐ)
	[string]$ExtraBootArgs = '',
	[string]$Tag = ''
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
Set-Location $repo

. "$PSScriptRoot\iosdir.ps1"
$Dir = Get-IosDir $Dir
$BuildDir = (Resolve-Path $BuildDir).Path
$img = Join-Path $Dir 'target.img'
$arm = Join-Path $Dir 'arm64'
$nvram = Join-Path $Dir 'target.img.nvram'
if (-not (Test-Path $img)) { throw "$img not found" }

# Read System volume UUID from target.img
$vols = @(& python -I exp\stage3\apfsr.py $img vols)
$sysLine = $vols | Where-Object { $_ -match 'role=0x0001' } | Select-Object -First 1
if ($sysLine -notmatch 'uuid=([0-9A-Fa-f-]+)') { throw "System volume UUID not found in $img" }
$sysUuid = $Matches[1]

# ゲスト側のプログラム (.ipa を入れる、su、窓を閉じた時のシステム終了)。カーネルが起動の時に Data へ写す
$agent = Join-Path $BuildDir 'ipa\ydkinstalld'
$agentTo = Join-Path $arm 'ydk-ipa\ydkinstalld'
if (-not (Test-Path $agent)) {
	Write-Warning "$agent が無い (tools\ios\build.ps1 で作る)。窓を閉じても iOS を終わらせられない"
} elseif (-not (Test-Path $agentTo) -or (Get-FileHash $agent).Hash -ne (Get-FileHash $agentTo).Hash) {
	New-Item -ItemType Directory -Force (Split-Path $agentTo) | Out-Null
	Copy-Item $agent $agentTo -Force
}

$ts = if ($Tag) { $Tag } else { Get-Date -Format 'yyyyMMdd-HHmmss' }
$logDir = Join-Path $repo "build\logs\ios-$ts"
New-Item -ItemType Directory -Force $logDir | Out-Null
New-Item -ItemType File "$logDir\input.txt" -Force | Out-Null

$ba = @(
	'ydk_unauth_root=1',
	"ydk_rootuuid=$sysUuid",
	"ydk_bootuuid=$sysUuid",
	'-v', '-no_panic_dialog',
	'ydk_a64=1', 'ydk_ios=1', 'ydk_a64_ok=*',
	'-apfs_shared_datavolume', 'launchd_unsecure_cache=1',
	'ydk_a64_dsc=/cores',
	'ydk_a64_shadow=1', 'ydk_a64_tbfix_k=1', 'ydk_a64_fast=1', 'ydk_hidtap=2'
)
if (-not $NoGpu) { $ba += 'ydk_gpu=1' }
if ($ExtraBootArgs) { $ba += $ExtraBootArgs }
$bootArgs = $ba -join ' '

$argv = @(
	'--boot',
	"--watchdog=$Watchdog",
	"--mem=$Mem",
	"--cpus=$Cpus",
	"`"--boot-args=$bootArgs`"",
	"--nvram=$nvram",
	"--disk=$img",
	"--kextdir=$BuildDir\xnu-kexts",
	"--kextdir=$repo\build\play-a64\gfx-kexts",
	"--kextdir=$BuildDir\hid-kexts",
	"--kextdir=$repo\download\work\hid26",
	"--kextdir=$repo\download\work\kdk26-kc",
	"--kextdir=$repo\download\work\kdk26-apfs",
	"--kextdir=$repo\download\work\kdk26-di",
	"--kextdir=$repo\download\work\kdk26-fsc",
	"--kextdir=$BuildDir\aks-kexts",
	"--kextdir=$repo\download\work\kdk26-aks",
	"--kextdir=$repo\download\work\kdk26-ts",
	"--kextdir=$BuildDir\smc-kexts",
	"--kextdir=$repo\download\work\kdk26-smc",
	"--smc-keys=$repo\download\smc-keys.txt",
	"--a64=$arm",
	"--fb=$Fb"
)
if (-not $NoGpu) {
	$argv += "--kextdir=$repo\build\play-a64\kexts-gpu-arm"
	$argv += "--gpu=$BuildDir\reims_vgpu_c.dll"
}
# IONetworkingFamily は通信しない時も要る: configd の InterfaceNamer は IONetworkStack が無いと *QUIET* を書き出さず、Settings の主スレッドが
# SCNetworkInterfaceCopyAll で止まったまま、ホームに戻した 10 秒後に 0x8badf00d で終わらされる。--net を付けなければ (-NoNet) 外へは出られない
$argv += "--kextdir=$repo\download\work\kdk26-net"
if (-not $NoNet) {
	$argv += '--net'
	$argv += "--kextdir=$BuildDir\net-kexts"
}
if ($WithAudio) {
	$argv += '--audio'
	$argv += "--kextdir=$BuildDir\audio2-kexts" # iOS の CoreAudio は IOAudioFamily の装置を見ないので、IOAudio2 の形の YdkAudio2 だけ (tools/wsl/audio/build-kext2.sh)
}
$argv += "$BuildDir\xnu.dylib"

$env:YDK_INPUT_FILE = "$logDir\input.txt"
$env:YDK_FB_DUMP = "$logDir\fb.bmp"
$env:YDK_FB_DUMP_EVERY = "$DumpEvery"
$env:YDK_TRAP = 'debug'
# 画面の窓に .ipa を落とすと入る (src/ydkd-xnu/hostdrop.c)
$env:YDK_DROP_SCRIPT = "$repo\exp\ios\install-ipa.ps1"
$env:YDK_DROP_LOG = "$logDir\console.log"
$env:YDK_IOS_DIR = $Dir
$env:YDK_DSCVIEW_DC = '1'
$env:YDK_GPU_GUEST_ARCH = 'arm64'
$env:YDK_GPU_WINDOW = '0'
# 先に変換した shared cache (a64aot build-dmap。変換器の版が ydkproc と違えば使われず、ふつうの JIT になる)。無ければ切る
$aot = Join-Path $Dir 'aot'
if (Get-ChildItem $aot -Recurse -Filter '*.dmaot' -ErrorAction SilentlyContinue) { Remove-Item Env:YDK_A64_DSC -ErrorAction SilentlyContinue; $env:YDK_A64_AOTROOT = $aot } else { $env:YDK_A64_DSC = '0' }
# 時刻の直し (tbfix.h の iOS の表、118 ページ) は、カーネルが共有領域に 1 度だけ当てる (ydk_a64_tbfix_k=1)。ホスト側の影には当てない: ydkd-xnu.exe が
# 古い表のままだと、カーネルは 1 ページ目だけを比べて「同じ」と見て、直っていない影を使ってしまう。表を変えたら aot も作り直す (直す前の命令の訳が残る)
$env:YDK_A64_TBFIX_K = '0'
Remove-Item Env:YDK_A64_TBFIX -ErrorAction SilentlyContinue # Swift の Task.sleep の直し (src/a64/tbfix.h)。切ると sleep がすぐ戻り、CPU が 100% になる
$env:YDK_A64_AOT = "$Dir\jit.aot"

Write-Host "Booting iOS 27.3.1 (UUID $sysUuid) -> $logDir"
$p = Start-Process -FilePath "$BuildDir\ydkd-xnu.exe" -ArgumentList $argv -WorkingDirectory $BuildDir -NoNewWindow -Wait -PassThru `
	-RedirectStandardOutput "$logDir\console.log" -RedirectStandardError "$logDir\play.log"
Write-Host "Exited RC=$($p.ExitCode) | Logs: $logDir"
