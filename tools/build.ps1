# MSYS2 の bash で tools/build.sh を動かす (WSL の bash は使わない)。
#   tools\build.ps1          ビルド (build\ydkxrun.exe)
#   tools\build.ps1 test     X0 の試験 (tests/x0/run.sh)
# MSYS2 の場所は $env:MSYS2_ROOT (無ければ、各ドライブの直下の msys64 か MSYS2 を探す)。
param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Rest = @())
$ErrorActionPreference = 'Stop'
$msys = if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else {
	$candidates = foreach ($d in Get-PSDrive -PSProvider FileSystem) { foreach ($n in 'msys64', 'MSYS2') { Join-Path $d.Root $n } }
	$candidates | Where-Object { Test-Path (Join-Path $_ 'usr\bin\make.exe') } | Select-Object -First 1
}
if (-not $msys) { throw 'MSYS2 が見つかりません ($env:MSYS2_ROOT で場所を指定)' }
$env:MSYS2_ROOT = $msys
$bash = Join-Path $msys 'usr\bin\bash.exe'
if (-not (Test-Path $bash)) { throw "MSYS2 の bash が見つかりません: $bash" }
$script = (Join-Path $PSScriptRoot 'build.sh') -replace '\\', '/'
$env:MSYSTEM = 'MSYS'
$env:CHERE_INVOKING = '1'
& $bash -lc 'exec bash "$(cygpath -u "$0")" "$@"' $script @Rest
exit $LASTEXITCODE
