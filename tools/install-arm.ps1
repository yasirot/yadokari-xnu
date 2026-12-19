# アプリを ARM で動かす一式 build\play-a64 を作る (ランチャーの「アプリを ARM で動かす」と、ydkmac-cli の --arm64 が使う。internal/design/arm64.md)。
# ふだんの build\play-s3 は読むだけで、変えない。要るもの:
#   build\ub-dev (-From): xnu.dylib、ydkd-xnu.exe、ydkproc.exe、xnu-kexts (tools/wsl.ps1 xnu-arch-build.sh と tools/build.ps1 が作る)
#   download\arm64\dyld-<ビルド番号> (-Cache。無ければいちばん新しいもの): arm64e の共有キャッシュ。入れた macOS と同じ版が良い (tools/aea/iaget.py と ridiff_dsc.py で取る)。同じディスクなら固いリンクで置く (場所は増えない)。違うディスクなら写さずに止まる
#   download\arm64\reims-graphics.bundle: Metal の ARM 版 (無くてもよい。GPU を使うアプリの絵が出ない。tests/a64/gpu-build.sh)
#   download\arm64\reims_vgpu_c.dll: Shared pool を出せる reims のホストの DLL (patches/reims-vgpu の 0001 と 0002。tools/reims/build-host-dll.sh)。無ければプール無しで、WebGL2 のページで GPU が落ちる
#   build\ub-dev\a64aot.exe (無くてもよい。ydkproc.exe と同じ時に作ったもの): 共有キャッシュ全部を先に変換して build\aot\v<変換器の版>\dsc\<UUID>.aot に置く
#     (7 GB ほど、数分。もうあれば作らない。ほかの版のフォルダは消す: 全部で 15 GB までと決めてある。ydkd-xnu は --a64 の時に build\aot を根として ydkproc に渡す)
#   pwsh -File tools\install-arm.ps1 [-From build\ub-dev] [-NoDsc]
param([string]$From = 'build\ub-dev', [string]$Cache = '', [switch]$NoDsc)
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..")
$dst = Join-Path (Get-Location) 'build\play-a64'
if (Get-Process ydkd-xnu, ydkproc -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$dst\*" }) { throw "$dst の macOS が動いている。終了してから作る" }
foreach ($f in 'xnu.dylib', 'xnu.dylib.poison', 'ydkd-xnu.exe', 'ydkproc.exe', 'xnu-kexts') { if (-not (Test-Path "$From\$f")) { throw "$From\$f が無い" } }
if (-not $Cache) { $Cache = (@(Get-ChildItem 'download\arm64' -Directory -Filter 'dyld-*' -ErrorAction SilentlyContinue | Sort-Object Name -Descending | ForEach-Object FullName) | Where-Object { Test-Path "$_\dyld_shared_cache_arm64e" } | Select-Object -First 1) }
$files = @(Get-ChildItem $Cache -File -ErrorAction SilentlyContinue)
if (-not ($files.Name -contains 'dyld_shared_cache_arm64e')) { throw 'download\arm64 に arm64e の共有キャッシュが無い' }
New-Item -ItemType Directory -Force "$dst\arm64" | Out-Null
foreach ($d in 'gfx-kexts', 'hid-kexts', 'net-kexts', 'smc-kexts', 'aks-kexts') {
	if (Test-Path "$dst\$d") { Remove-Item "$dst\$d" -Recurse -Force }
	if (Test-Path "build\play-s3\$d") { Copy-Item "build\play-s3\$d" "$dst\$d" -Recurse }
}
Copy-Item build\play-s3\*.dll $dst -Force
if (Test-Path 'download\arm64\reims_vgpu_c.dll') { Copy-Item 'download\arm64\reims_vgpu_c.dll' $dst -Force } else { Write-Warning 'download\arm64\reims_vgpu_c.dll が無い (Shared pool 無し)' }
if (Test-Path "$dst\xnu-kexts") { Remove-Item "$dst\xnu-kexts" -Recurse -Force }
Copy-Item "$From\xnu-kexts" $dst -Recurse
foreach ($f in 'xnu.dylib', 'xnu.dylib.poison', 'ydkd-xnu.exe', 'ydkproc.exe') { Copy-Item "$From\$f" $dst -Force }
# 中身は前の一式の固いリンクと写しだけ。消しても download\arm64 の元は残る
Get-ChildItem "$dst\arm64" -Force | Remove-Item -Recurse -Force
foreach ($f in $files) { New-Item -ItemType HardLink -Path "$dst\arm64\$($f.Name)" -Target $f.FullName | Out-Null }
$gpu = Test-Path 'download\arm64\reims-graphics.bundle'
if ($gpu) { Copy-Item 'download\arm64\reims-graphics.bundle' "$dst\arm64" -Recurse }
# 共有キャッシュの分の変換 (src/a64/aottool.c の build-dsc --root)。a64aot.exe は ydkproc.exe と組なので、同じ所から写す
$dsc = 'なし'
if (Test-Path "$From\a64aot.exe") { Copy-Item "$From\a64aot.exe" $dst -Force } elseif (Test-Path "$dst\a64aot.exe") { Remove-Item "$dst\a64aot.exe" -Force }
if (-not $NoDsc -and (Test-Path "$dst\a64aot.exe")) {
	$root = Join-Path (Get-Location) 'build\aot'
	New-Item -ItemType Directory -Force $root | Out-Null
	# 使えるのは今の ydkproc の版のフォルダだけなので、先にほかの版を消す (前の版と合わせて 15 GB を超えないように)
	$vdir = (& "$dst\a64aot.exe" --root $root where | Select-Object -Last 1)
	if ($LASTEXITCODE -ne 0 -or -not $vdir) { throw '共有キャッシュの分の置き場の名前が分からない' }
	$ver = Split-Path (Split-Path $vdir -Parent) -Leaf
	Get-ChildItem $root -Directory -Filter 'v*' | Where-Object Name -ne $ver | Remove-Item -Recurse -Force
	# ファイルの名前は共有キャッシュの UUID (本体のファイルの 0x58 から 16 バイト)。ほかの UUID のもの (前の macOS の分) は消す
	$fs = [IO.File]::OpenRead((Join-Path $Cache 'dyld_shared_cache_arm64e')); $hd = [byte[]]::new(0x68); [void]$fs.Read($hd, 0, 0x68); $fs.Dispose()
	$name = (-join ($hd[0x58..0x67] | ForEach-Object { $_.ToString('x2') })) + '.aot'
	Get-ChildItem $vdir -File -ErrorAction SilentlyContinue | Where-Object Name -ne $name | Remove-Item -Force
	$file = Join-Path $vdir $name
	if (-not (Test-Path $file)) {
		Write-Host "共有キャッシュ全部を変換する (置き場 $vdir、7 GB ほど、数分)"
		& "$dst\a64aot.exe" --root $root build-dsc $Cache / | Select-Object -Last 2
		if ($LASTEXITCODE -ne 0 -or -not (Test-Path $file)) { throw '共有キャッシュの分を作れない' }
	}
	$dsc = "$file ($([math]::Round((Get-Item $file).Length / 1GB, 1)) GB)"
}
Write-Host "作った: $dst (共有キャッシュ $(Split-Path $Cache -Leaf) の $($files.Count) 個、Metal の bundle $(if ($gpu) { 'あり' } else { 'なし' })、共有キャッシュの分の変換 $dsc)"
