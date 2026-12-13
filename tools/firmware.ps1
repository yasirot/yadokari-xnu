# ファームウェア (boot.efi) の役: イメージと NVRAM のファイルだけを読んで、次に何を起こすかを決めて起こす。インストールの
# 段のつなぎ (Recovery → MSU の RAM ディスク → SU RAM ディスクの封印 → …) を、本物の Mac と同じく NVRAM と Boot.plist で決める。
# internal/todo/plan-install.md。
#   pwsh -File tools\firmware.ps1 -Image <img> -Nvram <nvram.bin> [-DryRun] [-Cpus 8] [-Mem 6144] [-SmbiosFile <file>]
# 決め方:
#   1. NVRAM の efi-boot-device (efi-boot-next があればそちら) から、ボリュームの UUID と boot.efi の道を取る
#   2. そのボリューム (UUID で引く。名前は段ごとに変わる) の、boot.efi の横の com.apple.Boot.plist を読む
#   3. Kernel Flags に auth-root-dmg=file:///<道> があれば: Root UUID のボリュームから dmg を取り出し、dmg の SHA-256 で引く
#      作り置きの一式 (<イメージの横>\fw-cache\<ハッシュの頭>\basesystem.img と patch\) を使い、残りの Kernel Flags で
#      play.ps1 を起こす。Kernel Flags に -restore がある時 (seal のフェーズ) だけ ydk_bootuuid=<Root UUID> も足す (本物の
#      boot.efi は Root UUID を /chosen の boot-uuid に置く。OS の書き込みのフェーズに足すとインストールが失敗する。下の注釈)。
#      UDIF の dmg は tools/mkbaseimg.sh (mkrecovery.sh の中)、生の APFS は tools/mkgptimg.py で GPT に包む
#   4. auth-root-dmg が無く Kernel Flags がある (12-04 に見たのは -bsdmgroot だけ。入れた macOS の初めての起動で、XNU が
#      同じイメージの Recovery の BaseSystem.dmg にルートを移して Data を作る): tools/start-macos.ps1 -WithBaseSystem
#      -NoRestart -BootArgs '<Kernel Flags>' で入れた macOS を起こす
#   5. Boot.plist が無い: ふつうの起動。tools/start-macos.ps1 で起こし、台本はそこで終わる (以後の再起動は start-macos が
#      起こし直す。毎日の起動と同じ)
#   6. 終了コード 12 (ゲストが再起動を頼んだ) なら 1 から読み直す。ほかは止まる
# 入れた macOS の起動は、本物の Mac と同じく Cryptex を graft する (start-macos.ps1 の既定。パッチ 0028 が要る)。
# -FakeGraft で前の形 (graftdmg を偽り、Preboot に写した中身を使う)。-NoGpu は start-macos.ps1 に渡す。
# -DryRun: 読んだものと、起こすコマンドを出すだけ (作り置きも作らない)。
# 毎日のイメージ (download\macos-image.txt) は断る (稽古のイメージだけに使う)。時間切れは付けない (段 3a の封印を切ると
# イメージが壊れる)。記録は <イメージの横>\fw-<日時>-console.log と fw.log。
# 12-13: 5 の前に GPU の bundle と本物の AMFI の鍵を入れる (-NoGpu でない時。Data の /Library/GPUBundles に bundle が無いか、NVRAM に
# AMFITrustedKeys が無ければ tools/install-gpu-bundle.ps1 -NvramInPlace -Fat <-GpuFat>。Recovery を 1 回起こす。本物の Mac には無い起動)。
# GPU なしでは設定アシスタントが終わらない (todo の nogpusetup)。-Backup で、bundle を入れる前のイメージと NVRAM を
# <イメージの横>\backup-before-gpu に控える。-Fast は start-macos.ps1 に渡す (毎日と同じ書き換えの切り替えにして、共有キャッシュの
# 見出し .ydkdsch を上書きしない。todo の dsctag)
param([Parameter(Mandatory = $true)][string]$Image, [Parameter(Mandatory = $true)][string]$Nvram, [switch]$DryRun,
	[int]$Cpus = 8, [int]$Mem = 6144, [string]$SmbiosFile = '', [int]$MaxBoots = 10, [switch]$FakeGraft, [switch]$NoGpu, [switch]$FakeAmfi, [switch]$FakeSandbox,
	[switch]$Fast, [string]$GpuFat = '', [switch]$Backup)
$ErrorActionPreference = 'Stop'
# コンソールの簡易編集 (QuickEdit) を切る: 最小化した窓をクリックすると選択の状態になり、台本もゲストの記録の書き出しも止まる (12-13)。
# コンソールでない時 (入力を繋ぎ替えた時) は何もしない
try {
	$k = Add-Type -Name 'YdkCon' -Namespace 'Ydk' -PassThru -MemberDefinition '[DllImport("kernel32.dll")] public static extern IntPtr GetStdHandle(int n); [DllImport("kernel32.dll")] public static extern bool GetConsoleMode(IntPtr h, out uint m); [DllImport("kernel32.dll")] public static extern bool SetConsoleMode(IntPtr h, uint m);'
	$qh = $k::GetStdHandle(-10); $qm = [uint32]0
	if ($k::GetConsoleMode($qh, [ref]$qm)) { [void]$k::SetConsoleMode($qh, [uint32](($qm -band 0xFFFFFFBF) -bor 0x80)) }
} catch { }
$repo = Split-Path -Parent $PSScriptRoot
$Image = (Resolve-Path $Image).Path
$Nvram = (Resolve-Path $Nvram).Path
$imgDir = Split-Path -Parent $Image
$daily = Join-Path $repo 'download\macos-image.txt'
if (Test-Path $daily) {
	$d = (Get-Content $daily -TotalCount 1).Trim().Trim('"')
	if ($d -and (Test-Path $d) -and ((Resolve-Path $d).Path -eq $Image)) { throw "毎日のイメージ ($Image) には使わない" }
}
$fwlog = Join-Path $imgDir 'fw.log'
function Note([string]$s) { $l = "[{0}] {1}" -f (Get-Date -Format 'MM-dd HH:mm:ss'), $s; Write-Host $l; if (-not $DryRun) { Add-Content -Path $fwlog -Value $l } }
function Apfsr { $o = @(python -I (Join-Path $repo 'exp\stage3\apfsr.py') @args 2>&1); if ($LASTEXITCODE) { throw "apfsr.py $($args -join ' '): $($o -join ' ')" }; $o }

# NVRAM のファイル (ydkd-xnu の --nvram) の「名前=値\0」の並びから、最後に現れた値を取る
function Get-NvramVar([string]$name) {
	$s = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($Nvram))
	$v = $null
	foreach ($e in ($s -split "`0")) { if ($e.StartsWith("$name=")) { $v = $e.Substring($name.Length + 1) } }
	$v
}
# efi-boot-device の XML: <array><dict>IOMatch … UUID …</dict><dict>… Path …</dict></array>
function Get-BootTarget {
	$x = Get-NvramVar 'efi-boot-next'
	$src = 'efi-boot-next'
	if (-not $x) { $x = Get-NvramVar 'efi-boot-device'; $src = 'efi-boot-device' }
	if (-not $x) { return $null }
	$u = [regex]::Match($x, '<key>UUID</key>\s*<string>([0-9A-Fa-f-]{36})</string>')
	$p = [regex]::Match($x, '<key>Path</key>\s*<string>([^<]*)</string>')
	if (-not $u.Success -or -not $p.Success) { throw "$src の形が違う: $x" }
	[pscustomobject]@{ From = $src; Uuid = $u.Groups[1].Value.ToUpper(); Path = $p.Groups[1].Value }
}
# apfsr.py vols の行から UUID → 名前
function Get-VolumeName([string]$uuid) {
	foreach ($l in (Apfsr $Image vols)) {
		if ("$l" -match '^(.*?)\s+role=\S+\s+uuid=([0-9A-F-]{36})' -and $Matches[2] -eq $uuid) { return $Matches[1].Trim() }
	}
	throw "UUID $uuid のボリュームが無い"
}
function Find-MsysBash {
	# $env:YDK_MSYS_BASH、$env:MSYS2_ROOT、各ドライブの直下の msys64 と MSYS2 の順 (tools/build.ps1 と同じ探し方)
	$roots = @($env:MSYS2_ROOT) + @(foreach ($d in Get-PSDrive -PSProvider FileSystem) { foreach ($n in 'msys64', 'MSYS2') { Join-Path $d.Root $n } })
	foreach ($b in @($env:YDK_MSYS_BASH) + @($roots | Where-Object { $_ } | ForEach-Object { Join-Path $_ 'usr\bin\bash.exe' })) { if ($b -and (Test-Path $b)) { return $b } }
	throw 'MSYS2 の bash が無い ($env:YDK_MSYS_BASH で指す)'
}
# GPU の bundle が Data にあり、NVRAM に AMFITrustedKeys があるか
function Get-GpuState {
	$info = @{}
	foreach ($l in (Apfsr $Image bootinfo)) { if ("$l" -match '^(\w+)=(.*)$') { $info[$Matches[1]] = $Matches[2] } }
	$b = $false
	try { $b = ((Apfsr $Image ls "$($info.name) - Data" /Library/GPUBundles 1) -join "`n") -match 'reims-graphics\.bundle' } catch { }
	$k = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($Nvram)).Contains('AMFITrustedKeys=')
	[pscustomobject]@{ Bundle = $b; Key = $k; Data = "$($info.name) - Data" }
}
# 入れた macOS をふつうに起こす前に、GPU の bundle と本物の AMFI の鍵を入れる (両方あれば何もしない。2 回目に走らせても同じ)
function Install-GpuBundle {
	$s = Get-GpuState
	Note "GPU の bundle ($($s.Data) の /Library/GPUBundles): $($s.Bundle)、NVRAM の AMFITrustedKeys: $($s.Key)"
	if ($s.Bundle -and $s.Key) { return }
	$fat = if ($GpuFat) { $GpuFat } else { Join-Path $repo 'download\amfi-key\reims-signed-fat.img' }
	if (-not (Test-Path $fat)) { throw "署名した GPU の bundle の FAT が無い: $fat (plan-real-amfi.md の mkfatimg.py。-GpuFat で指す)" }
	Note "GPU の bundle と鍵を入れる (Recovery を 1 回): install-gpu-bundle.ps1 -NvramInPlace -Fat $fat"
	if ($DryRun) { return }
	if ($Backup) {
		$bk = Join-Path $imgDir 'backup-before-gpu'
		Note "控え: $bk (robocopy /SPARSE:Y)"
		robocopy $imgDir $bk ([IO.Path]::GetFileName($Image)) /SPARSE:Y /NFL /NDL /NJH /NJS | Out-Null
		if ($LASTEXITCODE -ge 8) { throw "控えに失敗 (robocopy $LASTEXITCODE)" }
		Copy-Item $Nvram $bk -Force
	}
	& pwsh -NoProfile -File (Join-Path $repo 'tools\install-gpu-bundle.ps1') -Image $Image -Nvram $Nvram -NvramInPlace -Fat (Resolve-Path $fat).Path *>> $fwlog
	if ($LASTEXITCODE) { throw "install-gpu-bundle.ps1 が失敗 (終了コード $LASTEXITCODE。$fwlog)" }
	$s = Get-GpuState
	Note "入れた後: bundle $($s.Bundle)、AMFITrustedKeys $($s.Key)"
	# 鍵が無いまま起こすと start-macos.ps1 が黙って代役の AMFI に落ちる (通っても本物でない回になる) ので止まる
	if (-not ($s.Bundle -and $s.Key)) { throw 'GPU の bundle か AMFITrustedKeys が入っていない。止まる' }
}
function ConvertTo-MsysPath([string]$p) { $p = (Resolve-Path $p).Path; '/' + $p.Substring(0, 1).ToLower() + ($p.Substring(2) -replace '\\', '/') }

# auth-root-dmg の dmg から、起こせる一式 (basesystem.img と patch\) を作る。dmg の SHA-256 の頭で作り置く
function Get-RootSet([string]$dmg) {
	$h = (Get-FileHash $dmg -Algorithm SHA256).Hash.Substring(0, 16)
	$dir = Join-Path $imgDir "fw-cache\$h"
	if ((Test-Path "$dir\basesystem.img") -and (Test-Path "$dir\patch")) { Note "作り置きを使う: $dir"; return $dir }
	New-Item -ItemType Directory -Force $dir | Out-Null
	$fs = [IO.File]::OpenRead($dmg); $head = New-Object byte[] 64; [void]$fs.Read($head, 0, 64)
	[void]$fs.Seek(-512, 'End'); $tail = New-Object byte[] 4; [void]$fs.Read($tail, 0, 4); $fs.Close()
	if ([Text.Encoding]::ASCII.GetString($head, 32, 4) -eq 'NXSB') {
		Note "生の APFS なので GPT に包む: $dmg"
		# 出力は Note に回す (そのまま出すと関数の戻り値に混ざり、-RecoveryDir が System.Object[] になった。12-08)
		$o = @(python -I (Join-Path $repo 'tools\mkgptimg.py') $dmg "$dir\basesystem.img" 2>&1)
		if ($LASTEXITCODE) { throw "mkgptimg.py が失敗: $($o -join ' ')" }
		foreach ($l in $o) { Note "  mkgptimg: $l" }
	} elseif ([Text.Encoding]::ASCII.GetString($tail) -ne 'koly') { throw "dmg の形が分からない: $dmg" }
	$bash = Find-MsysBash
	$z = (Get-Command 7z -ErrorAction SilentlyContinue).Source
	$sz = if ($env:SEVENZ) { $env:SEVENZ } elseif ($z) { ConvertTo-MsysPath $z } else { '/d/local/data/scoop/shims/7z.exe' }
	Note "一式を作る (mkrecovery.sh。数分〜十数分): $dir"
	$env:MSYSTEM = 'MSYS'; $env:CHERE_INVOKING = '1'
	& $bash -lc "cd '$(ConvertTo-MsysPath $repo)' && SEVENZ='$sz' bash tools/mkrecovery.sh '$(ConvertTo-MsysPath $dmg)' '$(ConvertTo-MsysPath $dir)'" *> "$dir\mkrecovery.log"
	if ($LASTEXITCODE) { throw "mkrecovery.sh が失敗 ($dir\mkrecovery.log)" }
	$dir
}

for ($boot = 1; $boot -le $MaxBoots; $boot++) {
	$t = Get-BootTarget
	if (-not $t) { Note 'NVRAM に起動先 (efi-boot-device) が無い。止まる'; break }
	$vol = Get-VolumeName $t.Uuid
	$folder = (Split-Path -Parent ($t.Path -replace '\\', '/')) -replace '\\', '/'
	Note "起動先 ($($t.From)): $vol ($($t.Uuid)) の $($t.Path)"
	$work = Join-Path $imgDir 'fw-work'
	New-Item -ItemType Directory -Force $work | Out-Null
	$plist = Join-Path $work 'com.apple.Boot.plist'
	Remove-Item $plist -ErrorAction SilentlyContinue
	try { [void](Apfsr $Image get $vol "$folder/com.apple.Boot.plist" $plist) } catch { Remove-Item $plist -ErrorAction SilentlyContinue }
	# 入れた macOS を起こす start-macos.ps1 の引数 (4 と 5)
	$sa = @('-NoProfile', '-File', (Join-Path $repo 'tools\start-macos.ps1'), '-Image', $Image, '-Nvram', (Resolve-Path $Nvram).Path)
	if ($FakeGraft) { $sa += '-FakeGraft' }
if ($FakeAmfi) { $sa += '-FakeAmfi' }
if ($FakeSandbox) { $sa += '-FakeSandbox' }
	if ($NoGpu) { $sa += '-NoGpu' }
	if ($Fast) { $sa += '-Fast' }
	if (-not (Test-Path $plist)) {
		Note "Boot.plist が無い ($vol $folder): ふつうの起動"
		Note ("起こすコマンド: start-macos.ps1 " + (($sa | Select-Object -Skip 3) -join ' '))
		if (-not $NoGpu) { Install-GpuBundle }
		if ($DryRun) { break }
		Note '入れた macOS を起こす。以後の再起動は start-macos.ps1 が起こし直す (台本はここで終わる)'
		& pwsh @sa
		break
	}
	$px = [xml](Get-Content $plist -Raw)
	$kv = @{}; $keys = $px.plist.dict.ChildNodes
	for ($i = 0; $i -lt $keys.Count - 1; $i++) { if ($keys[$i].Name -eq 'key') { $kv[$keys[$i].InnerText] = $keys[$i + 1].InnerText } }
	$flags = "$($kv['Kernel Flags'])"; $rootUuid = "$($kv['Root UUID'])".ToUpper()
	Note "Boot.plist: Kernel Flags = $flags、Root UUID = $rootUuid、Kernel Cache = $($kv['Kernel Cache']) (自前のカーネルなので使わない)"
	$m = [regex]::Match($flags, 'auth-root-dmg=file://(\S+)')
	if (-not $m.Success) {
		if (-not $flags.Trim()) { Note 'Kernel Flags も auth-root-dmg も無い。この形はまだ台本に無いので止まる'; break }
		$sa += @('-WithBaseSystem', '-NoRestart', '-BootArgs', $flags.Trim())
		Note ("入れた macOS を Kernel Flags つきで起こす: start-macos.ps1 " + (($sa | Select-Object -Skip 3 | ForEach-Object { if ("$_" -match '\s') { "'$_'" } else { "$_" } }) -join ' '))
		if ($DryRun) { break }
		& pwsh @sa
		$code = $LASTEXITCODE
		Note "start-macos.ps1 の終了コード $code"
		if ($code -ne 12) { Note '再起動ではないので止まる'; break }
		continue
	}
	$dmgPath = [Uri]::UnescapeDataString($m.Groups[1].Value)
	$rest = (($flags -replace 'auth-root-dmg=\S+', '') -replace '\s+', ' ').Trim()
	$rootVol = Get-VolumeName $rootUuid
	# ydk_bootuuid (/chosen の boot-uuid) は seal のフェーズ (-restore。SU の RAM disk) だけに渡す。OS の書き込みのフェーズ
	# (autoinstall-msu) に渡すと、apfs_boot_util が入れる先を起動のコンテナと見て VM と Preboot を付け、VM は「system mount」で
	# 外せない。インストーラーが VM ボリュームを消せずに「Install Failed」になった (12-08、plan-install.md の「稽古 (12-08)」)。
	# 12-04 に手で通した OS の書き込みのフェーズも渡していなかった
	$bootArgs = if ($flags -match '(^|\s)-restore(\s|$)') { "$rest ydk_bootuuid=$rootUuid" } else { $rest }
	$a = @('-RecoveryGui', '-NoRestart', '-RecoveryDir', '<一式>', '-TargetDisk', $Image, '-NvramFile', (Resolve-Path $Nvram).Path,
		'-RootDev', 'disk2s1', '-Cpus', $Cpus, '-Mem', $Mem)
	if ($SmbiosFile) { $a += @('-SmbiosFile', (Resolve-Path $SmbiosFile).Path) }
	$a += @('-BootArgs', $bootArgs)
	Note "ルートの dmg: $rootVol ($rootUuid) の $dmgPath"
	if ($DryRun) {
		Note ("起こすコマンド: play.ps1 " + (($a | ForEach-Object { if ("$_" -match '\s') { "'$_'" } else { "$_" } }) -join ' '))
		break
	}
	$dmg = Join-Path $work ([IO.Path]::GetFileName($dmgPath))
	Remove-Item $dmg -ErrorAction SilentlyContinue
	[void](Apfsr $Image get $rootVol $dmgPath $dmg)
	$set = Get-RootSet $dmg
	$a[3] = $set
	$con = Join-Path $imgDir ("fw-{0}-console.log" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
	Note ("起こす ($boot 回目): play.ps1 " + ($a -join ' ') + "。記録 $con")
	& powershell -ExecutionPolicy Bypass -File (Join-Path $repo 'build\play-s3\play.ps1') @a *> $con
	$code = $LASTEXITCODE
	Note "ydkd-xnu の終了コード $code"
	if ($code -ne 12) { Note '再起動ではないので止まる'; break }
}
