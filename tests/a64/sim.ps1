# iOS シミュレーターのプログラム (arm64、platform 7) を小さな環境で走らせる。本物の macOS と同じ順 (Mac の dyld → dyld_sim → 共有領域を外す → iOS のキャッシュを置く) を通る。
# 要るもの (どれも 27.3 のゲストのイメージから取り出す。読むだけ):
#   build\a64\sim27: ランタイムの usr/lib/dyld_sim、usr/bin/notifyutil、sbin/launchd_sim、System/Library/Caches/com.apple.dyld/dyld_sim_shared_cache_arm64 と .01 (exp\stage3\simfs.py。計 3.7 GB)
#   build\a64\lib27sim: Mac の /usr/lib/dyld と /usr/lib/system/libsystem_{kernel,platform,pthread}.dylib (exp\stage3\decmpfs8.py)
#   pwsh -File tests\a64\sim.ps1 -Cache <27.3 の arm64 フォルダ> [-BuildDir build\ub-sim] [-Dmap <build\aot\ipsw-27.3>]
# 合格: notifyutil が exit 0、launchd_sim は自分で「cannot be run directly」と言って signal 5 (rc 133)、前後の Mac のプログラムが exit 0
param([Parameter(Mandatory)][string]$Cache, [string]$BuildDir = 'build\ub-sim', [string]$Dmap = '', [string]$Tag = 'sim')
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; Set-Location $repo
$keep = @{}; $set = @{ YDK_A64_DSC = '0' }
if ($Dmap) { $set = @{ YDK_A64_AOTROOT = (Resolve-Path $Dmap).Path; YDK_A64_AOT = "$repo\build\a64\run-$Tag\jit.aot"; YDK_A64_TBFIX = '1'; YDK_A64_DMAP = '1'; YDK_A64_JC_KEEP = '1' } }
foreach ($k in $set.Keys) { $keep[$k] = [Environment]::GetEnvironmentVariable($k); [Environment]::SetEnvironmentVariable($k, $set[$k]) }
$sim = 'DYLD_ROOT_PATH=/sim /sim'
$cmds = '/apple/true; echo rc-true-$?', "$sim/usr/bin/notifyutil; echo rc-notify-`$?", "$sim/usr/bin/notifyutil -g com.example.x; echo rc-notify2-`$?", '/apple/true; echo rc-true2-$?',
	"$sim/sbin/launchd_sim; echo rc-lsim-`$?", '/apple/ls /; echo rc-ls-$?'
# 共有領域を外した後にスレッドを次々に起こす (tests/a64/tsimthr.c。A64_DYN_SIM=1 A64_DYN=tsimthr の build-dyn.sh)
$thr = Test-Path "$repo\build\a64\sys\bin\tsimthr"
if ($thr) { $cmds += 'DYLD_ROOT_PATH=/sim /apple/tsimthr; echo rc-simthr-$?' } else { Write-Warning 'build\a64\sys\bin\tsimthr が無いので、スレッドの試験を飛ばす' }
try {
	& "$PSScriptRoot\dyn.ps1" -BuildDir $BuildDir -Tag $Tag -Ok '*' -Mem 4096 -Watchdog 240 -Ramdisk 'build\a64\kext27\signed.cpio' -Cache $Cache -Lib 'build\a64\lib27sim' `
		-BootArgs 'ydk_recovery=1 amfi_get_out_of_my_way=1 ydk_dyld_env=1' -Extra @('--hostdir=/sim=build\a64\sim27') -Cmds ($cmds -join ';;')
} finally { foreach ($k in $keep.Keys) { [Environment]::SetEnvironmentVariable($k, $keep[$k]) } }
$out = [IO.File]::ReadAllLines("$repo\build\a64\run-$Tag\out.txt")
$rc = $out | Where-Object { $_ -match '^rc-' }; $rc
$bad = 0
foreach ($w in 'rc-true-0', 'rc-notify-0', 'rc-notify2-0', 'rc-true2-0', 'rc-lsim-133', 'rc-ls-0') { if ($rc -notcontains $w) { "NG $w が無い"; $bad++ } }
if ($thr -and $rc -notcontains 'rc-simthr-0') { 'NG rc-simthr-0 が無い'; $bad++ }
if (-not ($out -match 'launchd_sim cannot be run directly')) { 'NG launchd_sim の断りの文が無い'; $bad++ }
"外れ $bad"
exit ([int]($bad -ne 0))