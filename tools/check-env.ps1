# この PC で yadokari-xnu を起こす / ビルドするのに足りない物を数える (internal/new-pc.md)。読むだけで、何も変えない。
#   pwsh -File tools\check-env.ps1 [-Wsl]
#   -Wsl: WSL のディストリの中 (/root/yx。XNU のツリーとオブジェクト) も見る。ゲストが動いている時は付けない
# 出力の印: OK / 無い (要る) / 無い (無くてもよい) / 注意。最後に、無い物の取り方をまとめる。
# 終了コード: 起動に要る物が全部あれば 0、無ければ 1
param([switch]$Wsl)
$ErrorActionPreference = 'Continue'
Set-Location (Resolve-Path "$PSScriptRoot\..")
$missingBoot = 0
$todo = [ordered]@{}
function Row([string]$state, [string]$what, [string]$note = '') {
	$c = switch -Wildcard ($state) { 'OK' { 'Green' } '無い (要る)' { 'Red' } '注意' { 'Yellow' } default { 'DarkGray' } }
	Write-Host ('  {0,-14} {1}{2}' -f $state, $what, $(if ($note) { "  ($note)" } else { '' })) -ForegroundColor $c
}
function Need([string]$how, [string]$what) { if (-not $todo.Contains($how)) { $todo[$how] = @() }; $todo[$how] += $what }
# 項目: パス、要るか (boot = 起動に要る、build = ビルドに要る、opt = 無くてもよい)、取り方
function Check([string]$path, [string]$kind, [string]$how, [string]$note = '') {
	if (Test-Path $path) { Row 'OK' $path $note; return $true }
	if ($kind -eq 'opt') { Row '無い (無くてもよい)' $path $note } else {
		Row '無い (要る)' $path $note
		if ($kind -eq 'boot') { $script:missingBoot++ }
	}
	Need $how $path
	return $false
}

Write-Host '== リポジトリ'
$br = (git rev-parse --abbrev-ref HEAD 2>$null)
$head = (git log -1 --format='%h %ad %s' --date=format:'%m-%d %H:%M' 2>$null)
if ($br -eq 'main') { Row 'OK' "ブランチ $br、$head" } else { Row '注意' "ブランチが $br (main のはず)"; Need 'git' 'git fetch origin && git checkout main' }
$attr = (git config --get core.autocrlf 2>$null)
if ($attr -eq 'true') { Row '注意' 'core.autocrlf=true (.gitattributes の * -text で LF のはずだが、clone し直す方が安全)' }
$repoDrive = (Get-Location).Path.Substring(0, 2)
if ($repoDrive -ieq 'C:') { Row '注意' 'リポジトリが C: にある (作業のファイルは C: に置かない決め)' }

Write-Host '== ホスト'
$cs = Get-CimInstance Win32_ComputerSystem
$os = Get-CimInstance Win32_OperatingSystem
$physGB = [math]::Round($cs.TotalPhysicalMemory / 1GB, 1)
$limitGB = [math]::Round(($os.TotalVirtualMemorySize * 1KB) / 1GB, 1)
Row $(if ($physGB -ge 30) { 'OK' } else { '注意' }) "物理メモリ $physGB GB、コミットの上限 約 $limitGB GB" 'ゲスト 6 GB + ydkproc 約 2.5 GB + GPU。32 GB 未満なら -Mem を減らす'
$pf = Get-CimInstance Win32_PageFileUsage -ErrorAction SilentlyContinue
Row 'OK' $(if ($pf) { "ページファイル あり ($(($pf | Measure-Object AllocatedBaseSize -Sum).Sum) MB)" } else { 'ページファイル なし (コミットの上限 = 物理メモリ)' })
$free = (Get-PSDrive $repoDrive.Substring(0, 1)).Free / 1GB
Row $(if ($free -ge 60) { 'OK' } else { '注意' }) ("{0} の空き {1:N0} GB" -f $repoDrive, $free) 'target.img は 20 GB 余りから増える。控えを置くならその分も'
if (Get-Process vmmemWSL -ErrorAction SilentlyContinue) { Row '注意' 'WSL2 が動いている (ゲストを起こす前に wsl --shutdown)' }

Write-Host '== 道具'
foreach ($t in @(@('git', 'build'), @('python', 'boot'), @('pwsh', 'boot'), @('powershell', 'boot'), @('tar', 'boot'), @('ssh', 'opt'))) {
	$c = Get-Command $t[0] -ErrorAction SilentlyContinue
	if ($c) { Row 'OK' "$($t[0]) ($($c.Source))" } else {
		Row $(if ($t[1] -eq 'opt') { '無い (無くてもよい)' } else { '無い (要る)' }) $t[0]
		if ($t[1] -eq 'boot') { $missingBoot++ }
		Need 'Windows の道具を入れる (winget など)' $t[0]
	}
}
$py = Get-Command python -ErrorAction SilentlyContinue
if ($py -and $py.Source -match 'msys|cygwin') { Row '注意' 'python が MSYS2 のもの (drive.py などは Windows の python で動かす)' }
$msys = if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else {
	@(foreach ($d in Get-PSDrive -PSProvider FileSystem) { foreach ($n in 'msys64', 'MSYS2') { $p = Join-Path $d.Root $n; if (Test-Path (Join-Path $p 'usr\bin\make.exe')) { $p } } }) |
		Select-Object -First 1
}
if ($msys) {
	Row 'OK' "MSYS2 ($msys)"
	Check (Join-Path $msys 'opt\bin\x86_64-w64-mingw32-gcc.exe') build 'MSYS2 の包み: pacman -S make clang lld python cpio git mingw-w64-cross-mingw64-gcc mingw-w64-ucrt-x86_64-libslirp' 'ydkd-xnu.exe のビルド' | Out-Null
	Check (Join-Path $msys 'ucrt64\bin\libslirp-0.dll') build 'MSYS2 の包み: pacman -S make clang lld python cpio git mingw-w64-cross-mingw64-gcc mingw-w64-ucrt-x86_64-libslirp' 'ネットワーク' | Out-Null
} else {
	Row '無い (要る)' 'MSYS2 ($env:MSYS2_ROOT か、ドライブの直下の msys64 / MSYS2)' 'ホストのビルドと mkwork.sh / mkplay.sh'
	Need 'MSYS2 を D: に入れる (https://www.msys2.org/)、包みは internal/new-pc.md' 'MSYS2'
}
$installed = @(wsl.exe -l -q 2>$null) | ForEach-Object { ($_ -replace "`0", '').Trim() } | Where-Object { $_ }
$distro = if ($env:YDK_WSL_DISTRO) { $env:YDK_WSL_DISTRO } else { @('yadokari-xnu-build', 'yadokari-xnu') | Where-Object { $installed -contains $_ } | Select-Object -First 1 }
if ($distro) { Row 'OK' "WSL のディストリ $distro" 'XNU と arch 層のビルド' } else {
	Row '無い (要る)' 'WSL のディストリ (yadokari-xnu-build か yadokari-xnu)' 'XNU と arch 層のビルド。起動だけなら要らない'
	Need 'WSL: wsl --install Ubuntu-24.04 --name yadokari-xnu-build --location <D: の場所> --no-launch → tools\wsl.ps1 bootstrap.sh' 'WSL のディストリ'
}
if ($Wsl -and $distro) {
	$env:WSL_UTF8 = '1'
	$r = wsl.exe -d $distro -u root -- bash -c 'cd /root/yx 2>/dev/null || { echo NOYX; exit; }; [ -d xnu ] && echo TREE; [ -d build/xnu-obj ] && echo OBJ; [ -f build/xnu-patched-files.txt ] && echo LIST; ls src 2>/dev/null; command -v clang-21 >/dev/null && echo LLVM'
	$repoTag = (Get-Content XNU_TAG -Raw).Trim()
	if ($r -contains 'NOYX') { Row '無い (要る)' 'WSL の /root/yx'; Need 'tools\wsl.ps1 bootstrap.sh (初めの準備。internal/deployment.md の 3.1)' '/root/yx' } else {
		Row $(if ($r -contains 'TREE') { 'OK' } else { '無い (要る)' }) '/root/yx/xnu (パッチを当てたツリー)'
		Row $(if ($r -contains $repoTag) { 'OK' } else { '注意' }) "/root/yx/src/$repoTag (XNU_TAG)"
		Row $(if ($r -contains 'OBJ') { 'OK' } else { '無い (要る)' }) '/root/yx/build/xnu-obj (XNU のオブジェクト)'
		Row $(if ($r -contains 'LLVM') { 'OK' } else { '無い (要る)' }) 'clang-21 (tools/wsl/setup.sh)'
		Need 'パッチが前の環境より増えている時: tools\wsl.ps1 xnu-tree.sh → xnu-make.sh -k → xnu-make.sh installhdrs → xnu-arch-build.sh → wsl --shutdown' '(WSL の XNU を今のパッチで作り直す)'
	}
}

Write-Host '== 起動に要る物 (tools/start-macos.ps1)'
$bundle = '前の PC から tools/transfer.ps1 で写す。作り直すなら internal/deployment.md の 3 章'
foreach ($f in 'ydkd-xnu.exe', 'ydkproc.exe', 'xnu.dylib', 'xnu.dylib.poison', 'rootfs.cpio', 'play.ps1', 'xnu-kexts', 'gfx-kexts',
	'hid-kexts', 'aks-kexts', 'smc-kexts', 'net-kexts', 'libslirp-0.dll') {
	Check "build\play-s3\$f" boot $bundle | Out-Null
}
if (Test-Path 'build\play-s3\play.ps1') {
	$b = [IO.File]::ReadAllBytes((Resolve-Path 'build\play-s3\play.ps1'))
	if (-not ($b[0] -eq 0xEF -and $b[1] -eq 0xBB -and $b[2] -eq 0xBF)) { Row '注意' 'build\play-s3\play.ps1 に BOM が無い (Windows PowerShell 5.1 が読めない。tools\play\play.ps1 を写す)' }
	if ((Test-Path 'tools\play\play.ps1') -and (Get-FileHash 'tools\play\play.ps1').Hash -ne (Get-FileHash 'build\play-s3\play.ps1').Hash) {
		Row '注意' 'build\play-s3\play.ps1 が tools\play\play.ps1 と違う (写す: Copy-Item tools\play\play.ps1 build\play-s3\)'
	}
}
$mk = 'MSYS2 の bash で bash tools/mkwork.sh (KDK 25G342 と recovery-26 から取り出す)。または前の PC から tools/transfer.ps1'
foreach ($f in 'hid26', 'kdk26-kc', 'kdk26-apfs', 'kdk26-di', 'kdk26-fsc', 'kdk26-aks', 'kdk26-smc', 'kdk26-net') {
	Check "download\work\$f" boot $mk | Out-Null
}
Check 'build\play-s3\audio-kexts' opt $bundle '音 (YdkAudio.kext。無ければ音が出ないだけ)' | Out-Null
Check 'download\work\kdk26-audio' opt $mk '音 (KDK の IOAudioFamily)' | Out-Null
Check 'download\work\kdk26-smbios' opt $mk 'SMBIOS の表を読む AppleSMBIOS' | Out-Null
foreach ($f in 'basesystem26.img', 'bs26') {
	Check "download\work\$f" opt $mk 'Recovery のイメージ。入れた macOS の起動には使わない (Recovery、インストール、start-macos.ps1 -WithBaseSystem)' | Out-Null
}
# 入れた macOS のイメージ: start-macos.ps1 と同じ順 (download\macos-image.txt の 1 行目、無ければ download\work\target.img)
$img = 'download\work\target.img'
if (Test-Path 'download\macos-image.txt') {
	$l = (Get-Content 'download\macos-image.txt' -TotalCount 1).Trim().Trim('"')
	if ($l) { $img = $l; Row 'OK' "download\macos-image.txt → $img" }
}
if (Check $img boot '前の PC から tools/transfer.ps1 で写す (疎なまま)' '入れた macOS 26') {
	$fi = Get-Item $img
	if (-not ($fi.Attributes -band [IO.FileAttributes]::SparseFile)) { Row '注意' "$img が疎なファイルでない (80 GB を全部使っている。tools/sparsepack.py で戻すと疎になる)" }
	$bi = @(python -I exp\stage3\apfsr.py $fi.FullName bootinfo 2>&1)
	if ($LASTEXITCODE -eq 0) { Row 'OK' "起動の値をイメージから読める ($(($bi | Where-Object { "$_" -match '^(name|snap)=' }) -join '、'))" } else {
		Row '無い (要る)' "イメージから起動の値を読めない: $($bi -join ' ')"; $missingBoot++
	}
	$nv = if ($img -eq 'download\work\target.img' -and (Test-Path 'download\work\nvram-stage3.bin')) { 'download\work\nvram-stage3.bin' } else { "$img.nvram" }
	Check $nv opt $bundle 'NVRAM。無ければ空の NVRAM で起こす' | Out-Null
}
$secret = '利用者が前の PC から自分で運ぶ (中身は秘密。リポジトリにも記録にも入れない)'
Check 'download\smc-keys.txt' boot $secret 'SMC の鍵。無いと DSMOS で止まる' | Out-Null
Check 'download\smbios.txt' opt $secret '利用者の Mac の機種の情報' | Out-Null
$gpu = Get-ChildItem 'download\reims' -Recurse -Filter 'reims_vgpu_c.dll' -ErrorAction SilentlyContinue | Select-Object -First 1
if ($gpu) { Row 'OK' "GPU のライブラリ ($($gpu.FullName))" } else { Row '無い (無くてもよい)' 'download\reims\*\reims_vgpu_c.dll' 'Metal。無ければ GPU なしで起こす'; Need $bundle 'download\reims' }
Check 'download\reims\kexts-gpu' opt $bundle 'GPU の kext' | Out-Null
Check 'download\work\rtpatch' opt $bundle '書き換えの表。無ければ初めの起動で作る (遅い)' | Out-Null
Check 'download\work\shadow' opt $bundle '共有キャッシュの影。無ければ初めの起動で作る' | Out-Null
Check "$img.ydkread" opt $bundle 'ディスクの先読みの記録。無ければ 1 回目の起動で作る' | Out-Null

Write-Host '== ビルドに要る物 (変えたコードを組む時)'
$apple = 'Apple から落とす (developer.apple.com の More Downloads。Apple の ID が要る) か、前の PC から tools/transfer.ps1 -WithBuildInputs'
Check 'download\Kernel_Debug_Kit_26.7.3_build_26C5047e.dmg' build $apple 'XNU のビルドの見出し' | Out-Null
# mkwork.sh の材料。取り出した物 (download\work の下) が揃っていれば、mkwork.sh を回し直さない限り要らない
$extracted = -not (@('basesystem26.img', 'bs26', 'hid26', 'kdk26b', 'kdk26-kc') | Where-Object { -not (Test-Path "download\work\$_") })
$mkIn = if ($extracted) { 'opt' } else { 'build' }
$mkNote = if ($extracted) { '。取り出した物があるので、mkwork.sh を回し直す時だけ' } else { '' }
Check 'download\Kernel_Debug_Kit_26.7.3_build_25G342.dmg' $mkIn $apple "mkwork.sh の kext の取り出し$mkNote" | Out-Null
Check 'download\recovery-26\BaseSystem.dmg' $mkIn $apple "mkwork.sh の Recovery のイメージ$mkNote" | Out-Null
Check 'build\iig-out.tar.gz' build 'Mac で tools/mac/iig-gen.sh。または前の PC から tools/transfer.ps1' 'bootstrap.sh' | Out-Null
Check 'download\work\kdk26b' build $mk 'gfx-kexts のビルド' | Out-Null
Check 'mac_data\System\Library\dyld' opt 'Mac から写す (mkplay.sh の dyld-lib と apple-bin、test-xnu-boot。一式を前の PC から写したなら要らない)' | Out-Null

Write-Host ''
if ($todo.Count) {
	Write-Host '== 足りない物の取り方'
	foreach ($k in $todo.Keys) {
		Write-Host "- $k"
		foreach ($v in $todo[$k]) { Write-Host "    $v" }
	}
}
if ($missingBoot) { Write-Host "起動に要る物が $missingBoot 個無い" -ForegroundColor Red; exit 1 }
Write-Host '起動に要る物は揃っている: pwsh -File tools\start-macos.ps1' -ForegroundColor Green
exit 0
