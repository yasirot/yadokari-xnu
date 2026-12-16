# SPDX-License-Identifier: MIT
# 正規の Recovery から macOS を入れる通し (internal/todo/plan-install.md)。人の手は Recovery の画面と設定アシスタントだけ。
#   pwsh -File tools\install-macos.ps1 -Dir <置き場> [-Cpus 8] [-Mem 6144] [-SmbiosFile <file>] [-Backup] [-NoGpu]
# 1. <置き場>\nvram.bin に起動先 (efi-boot-device) が無ければ、<置き場>\target.img (無ければ 80 GB の疎なファイル) で正規の
#    Recovery (download\downloadrecovery-26 から作った build\play-s3 の一式) を起こす。利用者が画面でディスクユーティリティの
#    初期化と「macOS Tahoe を再インストール」を進める。インストーラーが再起動を頼む (終了コード 12) まで待つ。時間切れは付けない
# 2. tools/firmware.ps1: OS の書き込み → seal → 初回起動の準備 (template migration) → GPU の bundle と本物の AMFI の鍵
#    (Recovery を 1 回) → 入れた macOS。以後の再起動は start-macos.ps1 が起こし直す
# 入れ終わるまでは速い形の値を足さずに起こす (YDK_PLAIN=1。12-13 の稽古で、速い形の初めての起動は設定アシスタントの途中で数百の
# プロセスが落ちて再起動を繰り返した。その後の直しで消えたかは未確認)。設定アシスタントを終えて電源を切った後は start-macos.ps1 で
# ふつうに起こせばよい
# 起動先が NVRAM にあれば 1 を飛ばす (途中から続けられる)。-Backup: 1 の後に <置き場>\backup-phase1、GPU の bundle の前に
# backup-before-gpu を控える (疎なまま)。毎日のイメージ (download\macos-image.txt) の置き場には使わない。
# Claude などから起こす時は別のコンソールの窓で (同じコンソールの Ctrl+C がゲストに届く。plan-install.md)。
param([Parameter(Mandatory = $true)][string]$Dir, [int]$Cpus = 8, [int]$Mem = 6144, [string]$SmbiosFile = '', [switch]$Backup,
	[switch]$NoGpu, [string]$Lang = 'ja:0')
$ErrorActionPreference = 'Stop'
if ($null -eq $env:YDK_PLAIN) { $env:YDK_PLAIN = '1' }
# コンソールの簡易編集 (QuickEdit) を切る: 最小化した窓をクリックすると選択の状態になり、台本もゲストの記録の書き出しも止まる (12-13)。
# コンソールでない時 (入力を繋ぎ替えた時) は何もしない
try {
	$k = Add-Type -Name 'YdkCon' -Namespace 'Ydk' -PassThru -MemberDefinition '[DllImport("kernel32.dll")] public static extern IntPtr GetStdHandle(int n); [DllImport("kernel32.dll")] public static extern bool GetConsoleMode(IntPtr h, out uint m); [DllImport("kernel32.dll")] public static extern bool SetConsoleMode(IntPtr h, uint m);'
	$qh = $k::GetStdHandle(-10); $qm = [uint32]0
	if ($k::GetConsoleMode($qh, [ref]$qm)) { [void]$k::SetConsoleMode($qh, [uint32](($qm -band 0xFFFFFFBF) -bor 0x80)) }
} catch { }
$repo = Split-Path -Parent $PSScriptRoot
New-Item -ItemType Directory -Force $Dir | Out-Null
$Dir = (Resolve-Path $Dir).Path
$img = Join-Path $Dir 'target.img'
$nv = Join-Path $Dir 'nvram.bin'
$daily = Join-Path $repo 'download\macos-image.txt'
if (Test-Path $daily) {
	$d = (Get-Content $daily -TotalCount 1).Trim().Trim('"')
	if ($d -and ((Split-Path -Parent $d) -eq $Dir)) { throw "毎日のイメージの置き場 ($Dir) には使わない" }
}
if (-not $SmbiosFile -and (Test-Path (Join-Path $repo 'download\smbios.txt'))) { $SmbiosFile = Join-Path $repo 'download\smbios.txt' }
$log = Join-Path $Dir 'fw.log'
function Note([string]$s) { $l = "[{0}] {1}" -f (Get-Date -Format 'MM-dd HH:mm:ss'), $s; Write-Host $l; Add-Content -Path $log -Value $l }

$hasBoot = (Test-Path $nv) -and ([Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($nv)) -match '(^|\x00)efi-boot-(device|next)=')
if (-not $hasBoot) {
	$a = @('-RecoveryGui', '-NoRestart', '-Lang', $Lang, '-Cpus', $Cpus, '-Mem', $Mem, '-TargetDisk', $img, '-NvramFile', $nv)
	if ($SmbiosFile) { $a += @('-SmbiosFile', (Resolve-Path $SmbiosFile).Path) }
	$con = Join-Path $Dir ("phase1-{0}-console.log" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
	Note ("フェーズ 1: Recovery を起こす。画面でディスクユーティリティの初期化と「macOS Tahoe を再インストール」を進める。play.ps1 " + ($a -join ' ') + "。記録 $con")
	& powershell -ExecutionPolicy Bypass -File (Join-Path $repo 'build\play-s3\play.ps1') @a *> $con
	$code = $LASTEXITCODE
	Note "フェーズ 1 の ydkd-xnu の終了コード $code"
	if ($code -ne 12) { throw "フェーズ 1 がインストーラーの再起動で終わらなかった (終了コード $code)" }
	if ($Backup) {
		$bk = Join-Path $Dir 'backup-phase1'
		Note "控え: $bk (robocopy /SPARSE:Y)"
		robocopy $Dir $bk target.img nvram.bin /SPARSE:Y /NFL /NDL /NJH /NJS | Out-Null
		if ($LASTEXITCODE -ge 8) { throw "控えに失敗 (robocopy $LASTEXITCODE)" }
	}
} else { Note 'NVRAM に起動先があるので、フェーズ 1 (Recovery の画面) を飛ばす' }

$f = @('-NoProfile', '-File', (Join-Path $repo 'tools\firmware.ps1'), '-Image', $img, '-Nvram', $nv, '-Cpus', $Cpus, '-Mem', $Mem)
if ($SmbiosFile) { $f += @('-SmbiosFile', (Resolve-Path $SmbiosFile).Path) }
if ($Backup) { $f += '-Backup' }
if ($NoGpu) { $f += '-NoGpu' }
Note ('firmware.ps1 で続ける: ' + (($f | Select-Object -Skip 2) -join ' '))
& pwsh @f
exit $LASTEXITCODE
