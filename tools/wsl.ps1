# WSL2 のディストリの中で、リポジトリのスクリプトを root で動かす (リポジトリの直下を作業のディレクトリにする)。
#   tools\wsl.ps1 xnu-make.sh -k                  tools/wsl/ の下の名前はそのまま
#   tools\wsl.ps1 tests/kexts/build.sh <出力>     ほかはリポジトリの直下からのパス
# 引数のパスはリポジトリの直下からの相対 (download/... など) か WSL のパスで渡す。
# ディストリは $env:YDK_WSL_DISTRO (無ければ yadokari-xnu-build、yadokari-xnu のうち入っている方)。
param(
	[Parameter(Mandatory = $true, Position = 0)][string]$Script,
	[Parameter(ValueFromRemainingArguments = $true)][string[]]$Rest = @()
)
$ErrorActionPreference = 'Stop'
$env:WSL_UTF8 = '1'
$repo = Split-Path -Parent $PSScriptRoot
$distro = $env:YDK_WSL_DISTRO
if (-not $distro) {
	$installed = @(wsl.exe -l -q) | ForEach-Object { $_.Trim() }
	$distro = @('yadokari-xnu-build', 'yadokari-xnu') | Where-Object { $installed -contains $_ } | Select-Object -First 1
	if (-not $distro) { throw 'WSL のディストリが見つからない ($env:YDK_WSL_DISTRO で指定。作り方は tools/wsl/setup.sh の頭)' }
}
$rel = if (Test-Path (Join-Path $repo $Script)) { $Script } else { "tools/wsl/$Script" }
if (-not (Test-Path (Join-Path $repo $rel))) { throw "スクリプトが無い: $Script" }
Push-Location $repo
try {
	# wsl.exe は Windows の作業のディレクトリを WSL のパスにして引き継ぐ
	& wsl.exe -d $distro -u root -- bash ($rel -replace '\\', '/') @Rest
	exit $LASTEXITCODE
} finally {
	Pop-Location
}
