# 段 3 の G1 (SU RAM ディスクの patchd の封印) の後: backup-stage3a を作り、G2 の調べの起動 (何も偽らない) をする。
#   pwsh -File exp\stage3\after-g1.ps1 [-SkipBackup] [-Out <記録の名前>] [-ExtraBootArgs '...'] [-RootDev diskNsM]
#   -Cpus N (既定 8)、-Mem MB (既定 8192): 設定アシスタントのセッションは CPU 4 個、4 GB では足りなかった (g4d。仮想 CPU が
#   ずっと満杯で、メモリの圧縮の戻しが始まった。internal/design/install-stage3.md の 7.5)
#   -SmcKeyFile <file>: SMC を真似る (play.ps1 の -SmcKeyFile。鍵の値は利用者のファイル。internal/design/install-stage3.md の 7.3)
#   -Strace <名前> (既定 launchd。'' で付けない): ydk_strace_name。-Perf: YDK_PERF=1 (内訳は終わる時に play.log へ)。
#   -Watchdog 秒: その秒で ydkd-xnu が自分で止まり、スレッドの一覧と YDK_PERF の内訳を出す (drive.py の時間切れの kill
#   では出ない)。-ShotEvery 秒 (画面の書き出しの間隔、既定 20)、-Uexc N (ydk_uexc の段、既定 1。3 で例外の時の
#   命令のバイトと rbp の鎖)。リポジトリの .env (user=、pass=。git の外) があれば、input.txt の U / P でテスト用の
#   アカウントの名前 / パスワードを打てる。-Veh: トラップを VEH の口で受ける (play.ps1 の -Veh。既定はデバッガーの口)。
#   -SmbiosFile <file>: 機種の情報 (play.ps1 の -SmbiosFile。利用者の Mac の値。internal/design/smbios.md)
#   -CryptexDir <dir>: os.dmg を取り出した所 (play.ps1 の -CryptexDir。既定は使わない)。ホストの混み具合は hostsample.ps1 が <Out>.host.tsv に書き、コミットの残りが 2 GB を切ったら止める
# internal/design/install-stage3.md の 7 章。スナップショット名は suram7 の記録から取る
param([switch]$SkipBackup, [switch]$KeepNvram, [string]$Out = 'g2a', [string]$ExtraBootArgs = '', [string]$RootDev = '',
	[string]$SuramLog = 'build/logs/2026-12-01-stage3b/suram7/boot.log', [int]$Timeout = 1500,
	[string]$StopRegex = 'panic\(|Boot task failed|MACH Reboot|cryptex failed to graft|ignition failed', [string]$SmcKeyFile = '', [int]$Cpus = 8, [int]$Mem = 8192,
	[string]$Strace = 'launchd', [switch]$Perf, [int]$Watchdog = 0, [int]$ShotEvery = 20, [int]$Uexc = 1,
	[switch]$NoDcShadow, [string]$CryptexDir = '', [switch]$Veh, [string]$SmbiosFile = '', [string]$KextDirs = '', [string]$Gpu = '')
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
# このマシンでは WSL2 と同時に走らせるとメモリ (コミット) が足りなくなる (g4e の err=1455)
if (Get-Process vmmemWSL -ErrorAction SilentlyContinue) { throw 'WSL2 が動いている。wsl --shutdown してから起こす' }
# テスト用のアカウント: リポジトリの .env (git の外。user=、pass=) があれば、入力の口の U / P で打てるようにする
# (hostinput.c。値は input.txt にも記録にも書かない)
if (Test-Path '.env') {
	foreach ($l in Get-Content '.env') {
		if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
		elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1] }
	}
}
$w = (Resolve-Path 'download\work').Path
$d = 'build/logs/2026-12-02-stage3'
New-Item -ItemType Directory -Force $d | Out-Null
$snap = (Select-String -Path $SuramLog -Pattern 'obtained name of new snapshot\((com\.apple\.os\.update-[0-9A-F]+)\)' |
	Select-Object -Last 1).Matches[0].Groups[1].Value
if (-not $snap) { throw "スナップショット名が $SuramLog に無い" }
"スナップショット: $snap"
if (-not $SkipBackup) {
	$bk = "$w\backup-stage3a"
	if (Test-Path "$bk\target.img") { throw "$bk\target.img が既にある (上書きしない)" }
	New-Item -ItemType Directory -Force $bk | Out-Null
	New-Item -ItemType File "$bk\target.img" | Out-Null
	fsutil sparse setflag "$bk\target.img" | Out-Null
	fsutil file seteof "$bk\target.img" (Get-Item "$w\target.img").Length | Out-Null
	python -I exp\debug-tools-2026-12-01\sparsecopy.py "$w\target.img" "$bk\target.img"
	if ($LASTEXITCODE) { throw "sparsecopy が失敗 ($LASTEXITCODE)" }
	Copy-Item "$w\rec-suram\nvram.bin" "$bk\nvram.bin"
	Set-Content "$bk\snapshot.txt" $snap
	"backup-stage3a を作った"
}
# 段 3 の NVRAM は写しを使う (backup-stage3a は触らない)
# -KeepNvram: 前の起動の NVRAM (template migration の後など) をそのまま使う
if (-not $KeepNvram) { Copy-Item "$w\backup-stage3a\nvram.bin" "$w\nvram-stage3.bin" -Force }
# boot.efi の役: Preboot の root hash (IM4P) と x86legacy の manifest (IM4M) を取り出し、-EfiDir で ARV の欄に渡す
$efi = "$w\efi-stage3"
New-Item -ItemType Directory -Force $efi | Out-Null
$env:APFSR_OFF = 409640 * 512   # target.img の APFS のパーティションの始まり
$sa = '/2DC3ABD8-18F9-43B6-AE94-BE3759E82FE4/usr/standalone'
python -I exp\stage3\apfsr.py "$w\target.img" get Preboot "$sa/OS.dmg.root_hash" "$efi\root_hash"
python -I exp\stage3\apfsr.py "$w\target.img" get Preboot "$sa/OS.dmg.root_hash.x86legacyap.im4m" "$efi\manifest"
Remove-Item Env:APFSR_OFF
$cx = if ($CryptexDir -and (Test-Path "$CryptexDir\System\Library\dyld")) { "-CryptexDir $((Resolve-Path $CryptexDir).Path)" } else { '' }
$rd = if ($RootDev) { "-RootDev $RootDev" } else { '' }
$smc = if ($SmcKeyFile) { "-SmcKeyFile $((Resolve-Path $SmcKeyFile).Path)" } else { '' }
# 機種の情報 (利用者の Mac の値。internal/design/smbios.md)
$smb = if ($SmbiosFile) { " -SmbiosFile $((Resolve-Path $SmbiosFile).Path)" } else { '' }
# GPU (play.ps1 の -Gpu。reims-vgpu のホストの DLL。Metal の段 1)
if ($Gpu) { $smb += " -Gpu " + (Resolve-Path $Gpu).Path }
# 試しの kext の置き場 (play.ps1 の -KextDirs。「;」区切り、空白の無いパス)
if ($KextDirs) { $smb += " -KextDirs " + (($KextDirs -split ';' | Where-Object { $_ } | ForEach-Object { (Resolve-Path $_).Path }) -join ';') }
$o = "$d/$Out"
$st = if ($Strace) { "ydk_strace_name=$Strace ydk_strace_err=1" } else { '' }
$ba = "-no_panic_dialog ydk_uexc=$Uexc $st $ExtraBootArgs".Trim() -replace '\s+', ' '
$wd = if ($Watchdog) { @('--watchdog', $Watchdog) } else { @() }
$de = if ($Perf) { @('--env', 'YDK_PERF=1') } else { @() }
New-Item -ItemType Directory -Force $o | Out-Null
Remove-Item "$o\STOP" -ErrorAction SilentlyContinue
# 走っている間に <Out>\DUMP に名前 (1 行、「,」区切り) を書くと、その名前のスレッドの一覧を play.log に出す (止めない)
$env:YDK_DUMP_FILE = Join-Path (Resolve-Path $o).Path 'DUMP'
# スライドを当てた __DATA_CONST の影 (ydkd-xnu の既定は切。ここでは入れる。-NoDcShadow で切る。install-stage3.md の 7.5)
$env:YDK_DSCVIEW_DC = if ($NoDcShadow) { '0' } else { '1' }
$hs = Start-Process pwsh -WindowStyle Hidden -PassThru -ArgumentList @('-NoProfile', '-File', "$PSScriptRoot\hostsample.ps1",
	'-Out', (Join-Path (Resolve-Path $d).Path "$Out.host.tsv"), '-StopFile', (Join-Path (Resolve-Path $o).Path 'STOP'))
python exp/debug-tools-2026-12-01/drive.py --out $o --play (Resolve-Path build\play-s3).Path --timeout $Timeout --shot-every $ShotEvery `
	--stop-regex $StopRegex --stop-delay 8 --bootargs $ba @wd @de `
	--args "-Cpus $Cpus -Mem $Mem -InstallStage3 -RootSnap $snap -BootUuid 2DC3ABD8-18F9-43B6-AE94-BE3759E82FE4 -NvramFile $w\nvram-stage3.bin -TargetDisk $w\target.img -EfiDir $efi $rd $cx $smc$smb$(if ($Veh) { ' -Veh' })" > "$o.out" 2> "$o.err"
Get-Content "$o.out" -Tail 1
# ydkd-xnu 自身の記録 (umap の失敗、YDK_PERF の内訳) は play.log にしか出ないので写しておく
Copy-Item build\play-s3\play.log "$o\play.log" -ErrorAction SilentlyContinue
$hs | Wait-Process -Timeout 180 -ErrorAction SilentlyContinue
