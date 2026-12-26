# SPDX-License-Identifier: MIT
# アプリを ARM で動かす一式 build\play-a64 を作る (ランチャーの「アプリを ARM で動かす」と、ydkmac-cli の --arm64 が使う。internal/design/arm64.md)。
# ふだんの build\play-s3 は読むだけで、変えない。要るもの:
#   build\ub-dev (-From): xnu.dylib、ydkd-xnu.exe、ydkproc.exe、xnu-kexts (tools/wsl.ps1 xnu-arch-build.sh と tools/build.ps1 が作る)
#   download\arm64\dyld-<ビルド番号> (-Cache。無ければいちばん新しいもの): arm64e の共有キャッシュ。入れた macOS と同じ版が良い (tools/aea/iaget.py と ridiff_dsc.py で取る)。同じディスクなら固いリンクで置く (場所は増えない)。違うディスクなら写さずに止まる
#   download\arm64\reims-graphics.bundle: Metal の ARM 版 (無くてもよい。GPU を使うアプリの絵が出ない。tests/a64/gpu-build.sh)
#   download\arm64\reims_vgpu_c.dll: Shared pool を出せる reims のホストの DLL (patches/reims-vgpu の 0001 と 0002。tools/reims/build-host-dll.sh)。無ければプール無しで、WebGL2 のページで GPU が落ちる
#   build\ub-dev\a64aot.exe (無くてもよい。ydkproc.exe と同じ時に作ったもの): 共有キャッシュ全部を direct map 形式 (build-dmap) で変換して
#     build\aot\v<変換器の版>\dsc\<UUID>.dmaot に置き、/usr/lib/dyld も build-bin-dmap で dyld.dmaot に置く
#     (合計 6.8 GB ほど、数分。もうあれば作らない。ほかの版のフォルダは消す: 全部で 15 GB までと決めてある。-LegacyAot で旧 .aot 形式)
#   pwsh -File tools\install-arm.ps1 [-From build\ub-dev] [-NoDsc] [-LegacyAot] [-Dyld build\a64\sys\lib\dyld]
param([string]$From = 'build\ub-dev', [string]$Cache = '', [switch]$NoDsc, [switch]$LegacyAot, [string]$Dyld = 'build\a64\sys\lib\dyld')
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
# 今の $dst の物のほうが新しければ、上書きしない (build-host-dll.sh で作った物を直に置いていることがある)
$dllNew = Get-Item 'download\arm64\reims_vgpu_c.dll' -ErrorAction SilentlyContinue; $dllOld = Get-Item "$dst\reims_vgpu_c.dll" -ErrorAction SilentlyContinue
if ($dllNew -and $dllOld -and $dllOld.LastWriteTime -gt $dllNew.LastWriteTime) { Write-Warning "$dst の reims_vgpu_c.dll のほうが新しいので、そのまま使う" } elseif ($dllNew) { Copy-Item $dllNew $dst -Force } else { Write-Warning 'download\arm64\reims_vgpu_c.dll が無い (Shared pool 無し)' }
# 音の kext は、ydkd-xnu と組なので -From のもの (無ければ音なし)
if (Test-Path "$dst\audio-kexts") { Remove-Item "$dst\audio-kexts" -Recurse -Force }
if (Test-Path "$From\audio-kexts") { Copy-Item "$From\audio-kexts" $dst -Recurse }
if (Test-Path "$dst\xnu-kexts") { Remove-Item "$dst\xnu-kexts" -Recurse -Force }
Copy-Item "$From\xnu-kexts" $dst -Recurse
foreach ($f in 'xnu.dylib', 'xnu.dylib.poison', 'ydkd-xnu.exe', 'ydkproc.exe') { Copy-Item "$From\$f" $dst -Force }
# 中身は前の一式の固いリンクと写しだけ。消しても download\arm64 の元は残る
Get-ChildItem "$dst\arm64" -Force | Remove-Item -Recurse -Force
foreach ($f in $files) { New-Item -ItemType HardLink -Path "$dst\arm64\$($f.Name)" -Target $f.FullName | Out-Null }
$gpu = Test-Path 'download\arm64\reims-graphics.bundle'
if ($gpu) { Copy-Item 'download\arm64\reims-graphics.bundle' "$dst\arm64" -Recurse }
if (Test-Path 'download\arm64\isc.img') { robocopy 'download\arm64' "$dst\arm64" 'isc.img' /SPARSE /NFL /NDL /NJH /NJS | Out-Null; $global:LASTEXITCODE = 0 }
$gpukxArm = if (Test-Path 'download\arm64\kexts-gpu-arm') { 'download\arm64\kexts-gpu-arm' } elseif (Test-Path 'build\a64\kexts-gpu-arm') { 'build\a64\kexts-gpu-arm' } else { '' }
if ($gpukxArm) {
	if (Test-Path "$dst\kexts-gpu-arm") { Remove-Item "$dst\kexts-gpu-arm" -Recurse -Force }
	Copy-Item $gpukxArm "$dst\kexts-gpu-arm" -Recurse
}
# 共有キャッシュの分の変換 (既定は direct map 形式 build-dmap + dyld.dmaot。-LegacyAot で従来の build-dsc)。a64aot.exe は ydkproc.exe と組なので同じ所から写す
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
	$uuid = -join ($hd[0x58..0x67] | ForEach-Object { $_.ToString('x2') })
	$ext = if ($LegacyAot) { '.aot' } else { '.dmaot' }
	$name = $uuid + $ext
	# 時刻の定数の直し (src\a64\tbfix.h) のページは変換から外すので、表が変わったら作り直す。表のハッシュを横に置く
	$tbStamp = "$name.tbfix"
	$tbHash = (Get-FileHash 'src\a64\tbfix.h').Hash
	$keep = @($name, $tbStamp)
	$dyldUuid = $null
	if (-not $LegacyAot -and $Dyld -and (Test-Path $Dyld)) {
		$dfile = $null
		$existingBin = @(Get-ChildItem $vdir -File -Filter '*.dmaot' -ErrorAction SilentlyContinue | Where-Object { $_.Name -ne $name })
		foreach ($eb in $existingBin) { $keep += $eb.Name }
	}
	Get-ChildItem $vdir -File -ErrorAction SilentlyContinue | Where-Object { $keep -notcontains $_.Name } | Remove-Item -Force
	if (-not $env:YDK_A64_LOOP_PROMO) { $env:YDK_A64_LOOP_PROMO = '1' }
	$file = Join-Path $vdir $name
	$tbOld = if (Test-Path "$vdir\$tbStamp") { (Get-Content "$vdir\$tbStamp" -Raw).Trim() } else { '' }
	if (-not (Test-Path $file) -or $tbOld -ne $tbHash) {
		$cmd = if ($LegacyAot) { 'build-dsc' } else { 'build-dmap' }
		Write-Host "共有キャッシュ全部を変換する ($cmd、置き場 $vdir、6.8 GB ほど、数分)"
		& "$dst\a64aot.exe" --root $root $cmd $Cache / | Select-Object -Last 2
		if ($LASTEXITCODE -ne 0 -or -not (Test-Path $file)) { throw "共有キャッシュの分を作れない ($cmd)" }
		Set-Content "$vdir\$tbStamp" $tbHash
	}
	$dyldInfo = ''
	if (-not $LegacyAot -and $Dyld -and (Test-Path $Dyld)) {
		$binDmaps = @(Get-ChildItem $vdir -File -Filter '*.dmaot' -ErrorAction SilentlyContinue | Where-Object { $_.Name -ne $name })
		if ($binDmaps.Count -eq 0) {
			Write-Host "dyld を direct map 変換する ($Dyld)"
			& "$dst\a64aot.exe" --root $root build-bin-dmap $Dyld | Select-Object -Last 2
			$binDmaps = @(Get-ChildItem $vdir -File -Filter '*.dmaot' -ErrorAction SilentlyContinue | Where-Object { $_.Name -ne $name })
		}
		if ($binDmaps.Count -gt 0) {
			$dyldInfo = " + $($binDmaps[0].Name) ($([math]::Round($binDmaps[0].Length / 1MB, 2)) MB)"
		} else {
			Write-Warning 'dyld の direct map を作れない (続行)'
		}
	}
	$dsc = "$file ($([math]::Round((Get-Item $file).Length / 1GB, 2)) GB)$dyldInfo"
}
Write-Host "作った: $dst (共有キャッシュ $(Split-Path $Cache -Leaf) の $($files.Count) 個、Metal の bundle $(if ($gpu) { 'あり' } else { 'なし' })、共有キャッシュの分の変換 $dsc)"
