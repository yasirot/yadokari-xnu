# SPDX-License-Identifier: MIT
# iOS の小さな環境 (RAM ディスク + iOS の共有キャッシュ。target.img は使わない) で sigprobe を走らせる。
#   -Dir: ゲストの /ios に見せるフォルダ (sigprobe と、確かめる .app を入れておく)
#   -IosDir: ios-shell.cpio、ioslib\、arm64\ (共有キャッシュ) のあるフォルダ
param([Parameter(Mandatory)][string]$Dir, [Parameter(Mandatory)][string]$Out, [string]$Cmds = '/ios/sigprobe /ios/Preview.app', [Parameter(Mandatory)][string]$IosDir,
	[string]$BootArgs = '', [int]$Mem = 6144, [int]$Watchdog = 100, [string[]]$Extra = @(), [string]$Kernel = 'xnu.dylib')
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path; Set-Location $repo
New-Item -ItemType Directory -Force $Out, "$Out\patchcache" | Out-Null
[IO.File]::WriteAllText("$Out\in.txt", (($Cmds -split ';;') -join "`n") + "`necho rc-probe-`$?`nexit 3`n")
$env:YDK_TRAP = 'debug'; $env:YDK_PATCH_CACHE = "$Out\patchcache"
$b = "$repo\build\ub-ios"
$a = @('--boot', "--watchdog=$Watchdog", '--cpus=4', "--mem=$Mem",
	"`"--boot-args=rd=md0 ydk_band=0 ydk_a64=1 ydk_ios=1 ydk_a64_ok=* ydk_a64_dsc=/System/Library/Caches/com.apple.dyld $BootArgs`"",
	"--ramdisk=$IosDir\ios-shell.cpio", "--hostdir=/usr/lib=$IosDir\ioslib", "--hostdir=/ios=$Dir",
	"--hostdir=/System/Library/Caches/com.apple.dyld=$IosDir\arm64") + $Extra + @("$b\$Kernel")
$p = Start-Process -FilePath "$b\ydkd-xnu.exe" -ArgumentList $a -NoNewWindow -Wait -PassThru -RedirectStandardInput "$Out\in.txt" -RedirectStandardOutput "$Out\out.txt" -RedirectStandardError "$Out\err.txt"
Remove-Item env:YDK_TRAP, env:YDK_PATCH_CACHE -ErrorAction SilentlyContinue
"終了コード $($p.ExitCode)"
