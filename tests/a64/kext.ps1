# arm64e の kext の試験 (internal/design/arm64.md の「arm64 だけの kext」、段 K1〜K3) を小さな環境で走らせる。
# 要るもの: tests/a64/kext/build.sh が作る build\a64\kexts (外枠に包んだ kext)、build\a64\sys\bin\kextload (arm64。
#   tools/userland/kextload/build.sh build/a64/sys/bin/kextload arm64)。ARM の kextload が kext_request で読み込み、外す
#   pwsh -File tests\a64\kext.ps1 [-BuildDir build\ub-dev] [-Off] [-Cmds 'a;;b']    -Off: ydk_a64 を付けない (断られるはず)
param([string]$BuildDir = 'build\ub-dev', [switch]$Off, [string]$Tag = 'kext', [string]$BootArgs = '', [string]$Cmds = '', [int]$Watchdog = 120)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; Set-Location $repo
$Cache = "download\arm64\$((Get-ChildItem 'download\arm64' -Directory -Filter 'dyld-*' | Sort-Object Name -Descending | Select-Object -First 1).Name)"
if (-not $Cmds) {
	$k = '/Library/Extensions/YdkA64K1.kext'; $id = 'com.yadokari.a64.k1'
	$Cmds = "/apple/kextload $k; echo rc-load1-`$?;;/apple/kextload -u $id; echo rc-unload1-`$?;;/apple/kextload $k; echo rc-load2-`$?;;/apple/kextload -u $id; echo rc-unload2-`$?"
}
$o = "build\a64\run-$Tag"; New-Item -ItemType Directory -Force $o, "$o\patchcache" | Out-Null
[IO.File]::WriteAllText("$repo\$o\in.txt", (($Cmds -split ';;') -join "`n") + "`nexit 3`n")
$env:YDK_TRAP = 'debug'; $env:YDK_PATCH_CACHE = "$repo\$o\patchcache"
$ba = if ($Off) { '' } else { 'ydk_a64=1 ydk_a64_ok=kextload' }
# -Off: ARM のプロセスは動かないので、x86_64 の kextload (build\a64\x86bin) と x86_64 の共有キャッシュ (mac_data) で試す
$bin = if ($Off) { 'build\a64\x86bin' } else { 'build\a64\sys\bin' }
if ($Off) { $Cache = 'mac_data\System\Library\dyld' }
$a = @('--boot', "--watchdog=$Watchdog", '--cpus=4', '--mem=2048', "`"--boot-args=rd=md0 ydk_band=0 $ba $BootArgs`"", '--ramdisk=build\xnu-boot\dyld.cpio',
	'--hostdir=/usr/lib=build\a64\sys\lib', "--hostdir=/apple=$bin", '--hostdir=/Library/Extensions=build\a64\kexts', "--hostdir=/System/Library/dyld=$Cache", "$BuildDir\xnu.dylib")
$p = Start-Process -FilePath "$BuildDir\ydkd-xnu.exe" -ArgumentList $a -NoNewWindow -Wait -PassThru -RedirectStandardInput "$o\in.txt" -RedirectStandardOutput "$o\out.txt" -RedirectStandardError "$o\err.txt"
Remove-Item env:YDK_TRAP, env:YDK_PATCH_CACHE -ErrorAction SilentlyContinue
foreach ($f in "$o\out.txt", "$o\err.txt") {
	$t = [IO.File]::ReadAllText("$repo\$f")
	[regex]::Matches($t, '(?m)^.*(ydk_a64k|kextload:|rc-|panic|Kext|kxld).*$') | ForEach-Object { $_.Value.TrimEnd() }
}
"終了コード $($p.ExitCode)"
