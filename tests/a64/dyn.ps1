# arm64e の動的なプログラムを小さな環境で走らせる (internal/design/arm64.md の段 3)。
# 要るもの: download\arm64\dyld-<ビルド番号> (arm64e の共有キャッシュ。tools/aea/iaget.py と ridiff_dsc.py で取り出す。いちばん新しいもの)、
#   build\a64\sys\lib\dyld と build\a64\sys\bin\* (今の macOS のイメージから exp\stage3\decmpfs8.py で取り出した、x86_64 と arm64e の入ったもの)
#   pwsh -File tests\a64\dyn.ps1 [-Cmds 'a;;b'] [-BootArgs ...] [-Mem MB]
param([string]$BuildDir = 'build\ub-dev', [string]$Tag = 'dyn', [string]$BootArgs = '', [string]$Ok = 'ls,echo,true,cat,uname,sh,bash,zsh,ps,date,a64first,a64second',
	[string]$Cmds = '/apple/true; echo rc-true-$?;;/apple/echo hello arm64e; echo rc-echo-$?;;/apple/ls -la /; echo rc-ls-$?', [int]$Watchdog = 120, [string]$Cache = '', [int]$Mem = 2048, [string]$Ramdisk = 'build\xnu-boot\dyld.cpio', [string]$Lib = 'build\a64\sys\lib', [string[]]$Extra = @())
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; Set-Location $repo
if (-not $Cache) { $Cache = "download\arm64\$((Get-ChildItem 'download\arm64' -Directory -Filter 'dyld-*' | Sort-Object Name -Descending | Select-Object -First 1).Name)" }
$o = "build\a64\run-$Tag"; New-Item -ItemType Directory -Force $o, "$o\patchcache" | Out-Null
[IO.File]::WriteAllText("$repo\$o\in.txt", (($Cmds -split ';;') -join "`n") + "`nexit 3`n")
$env:YDK_TRAP = 'debug'; $env:YDK_PATCH_CACHE = "$repo\$o\patchcache"
$a = @('--boot', "--watchdog=$Watchdog", '--cpus=4', "--mem=$Mem", "`"--boot-args=rd=md0 ydk_band=0 ydk_a64=1 ydk_a64_ok=$Ok $BootArgs`"", "--ramdisk=$Ramdisk",
	"--hostdir=/usr/lib=$Lib", '--hostdir=/apple=build\a64\sys\bin', "--hostdir=/System/Library/dyld=$Cache") + $Extra + @("$BuildDir\xnu.dylib")
$p = Start-Process -FilePath "$BuildDir\ydkd-xnu.exe" -ArgumentList $a -NoNewWindow -Wait -PassThru -RedirectStandardInput "$o\in.txt" -RedirectStandardOutput "$o\out.txt" -RedirectStandardError "$o\err.txt"
Remove-Item env:YDK_TRAP, env:YDK_PATCH_CACHE -ErrorAction SilentlyContinue
"終了コード $($p.ExitCode)"
