# XNU の arch 層をビルドし、Windows で読み込んで試験するまでを 1 つの命令で通す。
#   tools\xnu-boot.ps1          arch 層をビルドしてリンク (WSL)、ydkd-xnu をビルドして試験 (MSYS2)
#   tools\xnu-boot.ps1 -Full    その前に、XNU の作業用のツリーを作り直して XNU を全部ビルドする (数分かかる)
# WSL2 のディストリ (tools\wsl.ps1 が選ぶ) と MSYS2 が要る (internal/design/x1-plan.md)。
param([switch]$Full)
$ErrorActionPreference = 'Stop'
$wsl = Join-Path $PSScriptRoot 'wsl.ps1'
function Invoke-Wsl([string[]]$Arguments) {
	& $wsl @Arguments
	if ($LASTEXITCODE -ne 0) { throw "WSL の $($Arguments -join ' ') が失敗した ($LASTEXITCODE)" }
}
if ($Full) {
	Invoke-Wsl 'xnu-tree.sh'
	Invoke-Wsl 'install-tools.sh'
	# -k: 最後の kernel のリンクは ld64.lld が -kernel を知らずに落ちる (使うのは link.filelist なのでよい)
	& $wsl xnu-make.sh -k
	Invoke-Wsl 'xnu-make.sh', 'installhdrs'
}
Invoke-Wsl 'xnu-arch-build.sh'
& (Join-Path $PSScriptRoot 'build.ps1') test-xnu-boot
exit $LASTEXITCODE
