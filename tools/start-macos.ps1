# 入れた macOS 26 (段 3) を、ふだん使いの形で起こす。12-05 から、中身は build\ydkmac-cli.exe (src/launcher。ydkd-xnu.exe を直に
# 起こすランチャーのコンソール版) を呼ぶだけの包み。起こし方 (イメージから起動の値を読む、AMFI の鍵の判定、kext の置き場、
# 再起動で起こし直す) は C の 1 か所にある。前の形 (この台本と play.ps1 が組み立てる) は tools\start-macos-legacy.ps1 に残してある。
#   pwsh -File tools\start-macos.ps1 [-Image <ディスクのイメージ>] [-Nvram <file>] [-Cpus N] [-Mem 6144] [-NoGpu] [-Fb 1280x800]
#                                    [-Perf] [-NoGuard] [-WithBaseSystem] [-BootArgs '<足す起動の引数>'] [-Fast] [-PrintArgs]
# 引数は前と同じ (下の param)。ydkmac-cli の引数に直して渡す (--defaults なので、ランチャーの GUI の設定 download\launcher.ini は
# 使わない)。-PrintArgs: 起こさずに、ydkmac-cli が組み立てる ydkd-xnu の行と環境変数を出す。
# イメージは -Image、無ければ download\macos-image.txt の 1 行目、それも無ければ download\work\target.img。NVRAM は -Nvram、
# 無ければ <イメージ>.nvram (既定のイメージで download\work\nvram-stage3.bin があればそれ。前からの形)。
# -NoGuard でなければ、見張り (exp/stage3/hostsample.ps1) がホストのコミットの残りを見て、2 GB を切ったらゲストに
# システム終了を頼み、90 秒たっても止まらなければ STOP を作り、この台本が ydkd-xnu を止める。記録は build\logs\daily\<日時>
# (console-N.log、play-N.log、launcher.txt、host.tsv)。終了コードは ydkd-xnu のもの (11 = ふつうの電源断)
[CmdletBinding()]
param([string]$Image = '', [string]$Nvram = '', [int]$Cpus = 0, [int]$Mem = 0, [switch]$NoGpu, [string]$Fb = '1280x800',
	[switch]$Perf, [switch]$NoGuard, [switch]$WithBaseSystem, [ValidateSet('debug', 'veh')][string]$Trap = 'debug',
	[string]$BootArgs = '', [switch]$Fast, [switch]$NoRestart, [switch]$NoClipboard, [switch]$RealGraft, [switch]$FakeGraft, [switch]$RealAmfi, [switch]$FakeAmfi,
	[switch]$RealSandbox, [switch]$FakeSandbox, [string]$Share = '', [string]$ShareName = '', [switch]$ShareWrite, [switch]$ShareDrives,
	[string]$ShareDrivesSkip = '', [string]$ShareDrivesWrite = '', [switch]$ShareLocal, [switch]$ShareNetwork, [switch]$PrintArgs)
# -RealGraft、-RealAmfi、-RealSandbox、-ShareLocal は前の呼び方のために受けるだけ (今は既定)
$ErrorActionPreference = 'Stop'
# 相対のパスは呼んだ所から見る (下でリポジトリの直下に移る前に解く)
if ($Image) { $Image = (Resolve-Path $Image).Path }
if ($Nvram) { $Nvram = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Nvram) }
if ($Share) { $Share = (Resolve-Path $Share).Path }
Set-Location (Resolve-Path "$PSScriptRoot\..")
$cli = (Join-Path (Get-Location) 'build\ydkmac-cli.exe')
if (-not (Test-Path $cli)) { throw "$cli が無い (pwsh -File tools\build.ps1 build/ydkmac-cli.exe で組む)" }
# 既定のイメージ: download\macos-image.txt が無い時だけ、前からの download\work\target.img (と nvram-stage3.bin)
if (-not $Image -and -not (Test-Path 'download\macos-image.txt')) {
	$Image = (Resolve-Path 'download\work\target.img').Path
	if (-not $Nvram -and (Test-Path 'download\work\nvram-stage3.bin')) { $Nvram = (Resolve-Path 'download\work\nvram-stage3.bin').Path }
}
$a = @('--defaults', '--cpus', $Cpus, '--fb', $Fb, '--trap', $Trap)
if ($Mem -gt 0) { $a += '--mem', $Mem } # 0 はランチャーの既定 (ホストのメモリから。90 GB 以上で 16 GB、64 GB 以上で 12 GB)
if ($Image) { $a += @('--image', $Image) }
if ($Nvram) { $a += @('--nvram', $Nvram) }
$a += if ($Fast) { '--fast' } else { '--no-fast' }
if ($NoGpu) { $a += '--no-gpu' }
if ($Perf) { $a += '--perf' }
if ($NoRestart) { $a += '--no-restart' }
if ($NoClipboard) { $a += '--no-clipboard' }
if ($FakeAmfi) { $a += '--no-real-amfi' }
if ($FakeSandbox) { $a += '--no-real-sandbox' }
if ($FakeGraft) { $a += @('--boot-args', 'ydk_fakegraft=1') }
if ($BootArgs) { $a += @('--boot-args', $BootArgs) }
if ($Share) {
	$a += @('--share', $Share)
	if ($ShareName) { $a += @('--share-name', $ShareName) }
	if ($ShareWrite) { $a += '--share-write' }
}
# -ShareDrives は前と同じく、-ShareDrivesSkip の文字の外は全部見せる (ランチャーの既定の「プロファイルのドライブを見せない」は使わない)
if ($ShareDrives) {
	$a += @('--drives', '--drives-hide', ($ShareDrivesSkip -replace '[^A-Za-z]', ''))
	if ($ShareDrivesWrite) { $a += @('--drives-write', ($ShareDrivesWrite -replace '[^A-Za-z]', '')) }
}
if ($ShareNetwork) { $a += '--share-network' }
if ($WithBaseSystem) { $a += '--with-basesystem' }
if ($PrintArgs) {
	& $cli --print-args @a
	exit $LASTEXITCODE
}
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
$log = Join-Path 'build\logs\daily' (Get-Date -Format 'yyyyMMdd-HHmmss')
New-Item -ItemType Directory -Force $log | Out-Null
$log = (Resolve-Path $log).Path
$a += @('--logdir', $log)
$guard = $null
if (-not $NoGuard) {
	$guard = Start-Process pwsh -WindowStyle Hidden -PassThru -ArgumentList @('-NoProfile', '-File',
		(Resolve-Path 'exp\stage3\hostsample.ps1').Path, '-Out', (Join-Path $log 'host.tsv'), '-StopFile', (Join-Path $log 'STOP'))
	# 見張りが STOP を作ったら (システム終了を頼んでも止まらなかった) ydkd-xnu を止める
	$null = Start-Job -ArgumentList (Join-Path $log 'STOP') -ScriptBlock {
		param($sf)
		while ($true) {
			Start-Sleep 5
			if (Test-Path $sf) { Get-Process ydkd-xnu -ErrorAction SilentlyContinue | Stop-Process -Force; break }
			if (-not (Get-Process ydkmac-cli -ErrorAction SilentlyContinue)) { break }
		}
	}
}
Write-Host "macOS を起こす (ydkmac-cli)。記録: $log"
Write-Host '止める: macOS のシステム終了、または窓を閉じて「はい」'
& $cli start @a
$code = $LASTEXITCODE
Get-Job | Stop-Job -PassThru | Remove-Job -Force
if ($guard -and -not $guard.HasExited) { $guard | Stop-Process -Force -ErrorAction SilentlyContinue }
$why = switch ($code) { 11 { 'macOS が電源を切った' } 6 { 'XNU の panic' } default { '' } }
Write-Host "終わった (終了コード $code$(if ($why) { "。$why" }))。記録: $log"
# 呼んだ側 (tools/firmware.ps1、スクリプト) が電源断 (11) と再起動 (12) を見分けられるように、ydkd-xnu の終了コードで終わる
exit $code