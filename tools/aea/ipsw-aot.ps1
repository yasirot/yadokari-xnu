# SPDX-License-Identifier: MIT
# macOS 27 の共有キャッシュの変換 (direct map) を作る。start-macos.ps1 -Ipsw は、これがあれば全部のプロセスで 1 つを使う
# (無いとプロセスごとに変換したコードの写しを持ち、メモリを多く使う)。
#   pwsh -File tools\aea\ipsw-aot.ps1 -IpswDir <フォルダ> [-All]
# start-macos.ps1 の -NoShareAot で使わない。置き場は、start-macos.ps1 が見る所と同じ: <フォルダ> の隣に aot-<版> があればそこ、無ければ
# build\aot\ipsw-<版> (install-arm.ps1 が消すのは build\aot\v* だけ)。変換器の版が変わると、前の版の物はプログラムの分 (tools\a64\disk-aot.ps1) も
# 消すので、そちらも作り直す。
# iPad のアプリの分 (/System/iOSSupport) は外す。27.3 は 7.6 GB で、26 の分 (6.9 GB) と合わせて 14.5 GB。作るのに約 9 分。-All で入れる
param([Parameter(Mandatory = $true)][string]$IpswDir, [switch]$All)
$ErrorActionPreference = 'Stop'
$IpswDir = (Resolve-Path $IpswDir).Path
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
$ver = (Get-Content (Join-Path $IpswDir 'meta.json') -Raw | ConvertFrom-Json).version
$root = Join-Path (Split-Path -Parent $IpswDir) "aot-$ver"
if (-not (Test-Path $root)) { $root = Join-Path (Get-Location) "build\aot\ipsw-$ver" }
$arm = Join-Path $IpswDir 'arm64'
$tool = 'build\a64aot.exe'
# 使うのは play-a64 の ydkproc なので、変換器の版が同じことを見る
$v = & $tool --root $root where | Select-Object -Last 1
if ($v -ne (& 'build\play-a64\a64aot.exe' --root $root where | Select-Object -Last 1)) { throw "$tool と build\play-a64 の変換器の版が違う" }
New-Item -ItemType Directory -Force $root | Out-Null
# 前の版の変換器で作ったものは使えない
Get-ChildItem $root -Directory -Filter 'v*' | Where-Object Name -ne (Split-Path (Split-Path $v -Parent) -Leaf) | Remove-Item -Recurse -Force
if (-not $env:YDK_A64_LOOP_PROMO) { $env:YDK_A64_LOOP_PROMO = '1' }
$pat = @('/'); if (-not $All) { $pat += '!/System/iOSSupport/' }
& $tool --root $root build-dmap $arm @pat | Select-Object -First 1 -Last 2
if ($LASTEXITCODE) { throw 'build-dmap が失敗' }
& $tool --root $root build-bin-dmap "$arm\dyld" | Select-Object -Last 1
if ($LASTEXITCODE) { throw 'build-bin-dmap が失敗' }
$top = if ($root -like "$(Get-Location)\*") { 'build\aot' } else { $root }
$sum = (Get-ChildItem $top -Recurse -File | Measure-Object Length -Sum).Sum / 1GB
Write-Host ('作った: {0} ({1} は全部で {2:n1} GB)' -f $v, $top, $sum)
if ($top -eq 'build\aot' -and $sum -gt 15) { Write-Warning 'build\aot が 15 GB を超えた' }