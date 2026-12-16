# ubench (tools/perf/ubench/ubench.c) を yadokari-xnu のゲストで走らせる。busybox の RAM ディスク (build/xnu-boot/dyld.cpio、
# test-xnu-boot が作る) の上で、Mac から写した macOS 15 の dyld と共有キャッシュ (mac_data) を --hostdir で見せる
# (test-xnu-boot の dyld-child と同じ形)。ubench は Mac で作ったものを -Bin で渡す (README.txt)。
#   tools\perf\ubench\run-guest.ps1 -Bin <ubench のあるディレクトリ> -Out <結果のファイル> [-Cpus 4] [-Mem 2048] [-Only 'pthread fork']
#   -BuildDir: ydkd-xnu.exe、ydkproc.exe、xnu.dylib のあるディレクトリ (既定はリポジトリの build。前のビルドと比べるとき)
#   -PatchCache: hostfs の書き換えの表の置き場所 (既定は結果の横の patchcache)
#   -MinFreeGB: 起こす前に要る空きの物理メモリ (既定 20)
#   -Trap: トラップの受け方 (既定 debug。veh で VEH の口。internal/design/redzone-veh.md の「実験 E13」)
#   -BootArgs: rd=md0 に足す起動の引数 (例 'ydk_kspin=0 ydk_exit_delay=2000'。internal/design/stalls.md の確かめ)
#   -NoDscView: 共有キャッシュのビューを使わない (12-15 より前の既定。フォルトが全部デバッガーの道を通る)
# 12-15 から共有キャッシュのビューを既定で使う (macOS 全体の起動と同じ)。--hostdir だけの起動では ydkd-xnu はビューを
#   自分で入れないので、前は付け忘れると fork_exit 2,100 µs / fork_exec 17,000 µs (付けると 950〜1,100 / 5,000〜5,500) と
#   別物の数になっていた。影は build\ubench-shadow に置いて回をまたいで使い回す (疎なファイル。見かけ 4.5 GB)。
#   環境変数 YDK_DSCVIEW、YDK_SHADOW_DIR、YDK_DSCFILL が先に置いてあればそちらを使う
param([Parameter(Mandatory = $true)][string]$Bin, [Parameter(Mandatory = $true)][string]$Out, [int]$Cpus = 4,
	[int]$Mem = 2048, [string]$Only = '', [int]$Watchdog = 600, [string]$MacData = '', [string]$BuildDir = '',
	[string]$PatchCache = '', [double]$MinFreeGB = 20, [string]$Trap = 'debug', [string]$BootArgs = '', [switch]$NoDscView)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
if (-not $MacData) { $MacData = Join-Path $repo 'mac_data' }
if (-not $BuildDir) { $BuildDir = Join-Path $repo 'build' }
$b = Join-Path $repo 'build\xnu-boot'
foreach ($f in @("$b\dyld.cpio", "$b\dyld-lib\dyld", "$MacData\System\Library\dyld\dyld_shared_cache_x86_64h", "$Bin\ubench",
		"$BuildDir\ydkd-xnu.exe", "$BuildDir\xnu.dylib")) {
	if (-not (Test-Path $f)) { throw "$f が無い (test-xnu-boot と README.txt)" }
}
# 起こす前に空きの物理メモリを確かめる (足りないと PC ごと落ちる)
$free = (Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory / 1MB
if ($free -lt $MinFreeGB) { throw ("空きの物理メモリが {0:N1} GB で {1} GB に足りない" -f $free, $MinFreeGB) }
$tmp = Join-Path (Split-Path $Out -Parent) 'ubench-in.txt'
[IO.File]::WriteAllText($tmp, "/apple/ubench $Only`nexit 3`n")
# hostfs の書き換えの表は mac_data の横ではなく、結果の横に置く
$env:YDK_TRAP = $Trap
# band (共有キャッシュを起動の後に読み込む形) は、数秒で終わるこの環境では読み込みの途中を測ってしまうので切る
if ($BootArgs -notmatch '(^| )ydk_band=') { $BootArgs = "ydk_band=0 $BootArgs".Trim(); if (-not $env:YDK_DSCBAND) { $env:YDK_DSCBAND = '0' } }
$env:YDK_PATCH_CACHE = if ($PatchCache) { $PatchCache } else { Join-Path (Split-Path $Out -Parent) 'patchcache' }
New-Item -ItemType Directory -Force $env:YDK_PATCH_CACHE | Out-Null
if ($NoDscView) { $env:YDK_DSCVIEW = '0' }
elseif (-not $env:YDK_DSCVIEW) { $env:YDK_DSCVIEW = '1' }
if ($env:YDK_DSCVIEW -eq '1') {
	if (-not $env:YDK_SHADOW_DIR) { $env:YDK_SHADOW_DIR = Join-Path $repo 'build\ubench-shadow' }
	if (-not $env:YDK_DSCFILL) { $env:YDK_DSCFILL = 'sparse' }
	New-Item -ItemType Directory -Force $env:YDK_SHADOW_DIR | Out-Null
}
$argv = @('--boot', "--watchdog=$Watchdog", "--cpus=$Cpus", "--mem=$Mem", ("`"--boot-args=rd=md0 $BootArgs`""), "`"--ramdisk=$b\dyld.cpio`"",
	"`"--hostdir=/usr/lib=$b\dyld-lib`"", "`"--hostdir=/apple=$Bin`"",
	"`"--hostdir=/System/Library/dyld=$MacData\System\Library\dyld`"", "`"$BuildDir\xnu.dylib`"")
$p = Start-Process -FilePath "$BuildDir\ydkd-xnu.exe" -ArgumentList $argv -NoNewWindow -Wait -PassThru `
	-RedirectStandardInput $tmp -RedirectStandardOutput $Out -RedirectStandardError "$Out.err"
Select-String -Path $Out -Pattern '^ubench:' | ForEach-Object { $_.Line }
"終了コード $($p.ExitCode)"
