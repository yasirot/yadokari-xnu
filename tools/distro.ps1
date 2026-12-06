# yadokari-xnu の小さなディストリ (busybox) を、このコンソールで対話で起動する。
#   tools\distro.ps1                     build の一式で、build\xnu-boot\rootfs.cpio をルートにして起動する
#   tools\distro.ps1 -Dir build\stable   別の一式 (ydkd-xnu.exe、ydkproc.exe、xnu.dylib、xnu-boot\rootfs.cpio) で起動する
#   tools\distro.ps1 -Rootfs 別.cpio      別の RAM ディスク (cpio か、1 つの実行ファイル)
# 先に作っておくもの: build\xnu.dylib (tools\xnu-boot.ps1)、build\ydkd-xnu.exe と build\ydkproc.exe (tools\build.ps1)、
# build\xnu-boot\rootfs.cpio (WSL の tools/wsl/userland-build.sh busybox)。
# XNU の起動のメッセージはこのコンソールに出る。ydkd-xnu 自身の記録 (模倣した命令など) は <Dir>\xnu-boot\distro.log。
# シェルで exit すると init が終わり、XNU が panic で止まって戻る。
# 同じことを直接: build\ydkd-xnu.exe --boot --watchdog=0 --boot-args=rd=md0 --ramdisk=build\xnu-boot\rootfs.cpio build\xnu.dylib
param([string]$Dir = 'build', [string]$Rootfs = '')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$d = if ([System.IO.Path]::IsPathRooted($Dir)) { $Dir } else { Join-Path $root $Dir }
if (-not $Rootfs) { $Rootfs = Join-Path $d 'xnu-boot\rootfs.cpio' }
foreach ($f in @('ydkd-xnu.exe', 'ydkproc.exe', 'xnu.dylib')) {
	if (-not (Test-Path (Join-Path $d $f))) { throw "$d\$f が無い (tools\xnu-boot.ps1 と tools\build.ps1 で作る)" }
}
if (-not (Test-Path $Rootfs)) { throw "$Rootfs が無い (WSL で tools/wsl/userland-build.sh busybox)" }
$Rootfs = (Resolve-Path $Rootfs).Path
$log = Join-Path $d 'xnu-boot\distro.log'
New-Item -ItemType Directory -Force (Split-Path $log) | Out-Null
# 標準の入出力はこのコンソールのまま、標準エラーだけを記録へ (PowerShell 5.1 の 2> はエラーとして扱われるので使わない)。
# --watchdog=0: 見張りを外す (既定の 60 秒では、入力を待つ間に止まる)
$argv = @('--boot', '--watchdog=0', '--boot-args=rd=md0', "`"--ramdisk=$Rootfs`"", "`"$(Join-Path $d 'xnu.dylib')`"")
$p = Start-Process -FilePath (Join-Path $d 'ydkd-xnu.exe') -ArgumentList $argv -NoNewWindow -Wait -PassThru `
	-RedirectStandardError $log
Write-Host ""
Write-Host "ydkd-xnu が終わった (終了コード $($p.ExitCode)。6 は init が終わったあとの panic)。記録: $log"
