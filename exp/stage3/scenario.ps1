# 測りの起動を決まった手順で回す: 起動 → ログイン画面で P (.env のパスワード) → 決まった時間待つ → アップルメニューの
# システム終了。時刻は ydkd-xnu が起きてからの秒。ログインは 2 回送る (まだ画面が出ていなかった時のため。2 回目が
# デスクトップに当たっても害の無い所をクリックする)。終わるとき YDK_PERF の内訳が play.log に出る (stackshot の int3 で
# 終了コード 4)。
#   pwsh -File exp\stage3\scenario.ps1 -Out g9i [-Env 'YDK_DISK_SYNC=1'] [-Login 250] [-Login2 320] [-Off 420]
param([Parameter(Mandatory)][string]$Out, [string[]]$Env = @(), [int]$Login = 250, [int]$Login2 = 320, [int]$Off = 420,
	[int]$Timeout = 900, [switch]$Veh, [switch]$NoSmbios, [int]$ShotEvery = 10,
	[string]$Steps = '', [string]$KextDirs = '', [string]$BootArgs = '', [string]$Gpu = '', [int]$Cpus = 8)
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
foreach ($kv in $Env) { $k, $v = $kv -split '=', 2; Set-Item "env:$k" $v }
$o = "build/logs/2026-12-02-stage3/$Out"
# 機種の情報: download\smbios.txt (利用者の Mac の値。internal/design/smbios.md) があれば渡す。-NoSmbios で渡さない
$smbios = if (-not $NoSmbios -and (Test-Path 'download\smbios.txt')) { (Resolve-Path 'download\smbios.txt').Path } else { '' }
$job = Start-Job -ArgumentList (Get-Location).Path, $Out, $Timeout, $Veh.IsPresent, $smbios, $ShotEvery, $KextDirs, $BootArgs, $Gpu, $Cpus -ScriptBlock {
	param($root, $out, $to, $veh, $smbios, $shot, $kd, $ba, $gpu, $cpus)
	Set-Location $root
	$a = @('-SkipBackup', '-KeepNvram', '-Out', $out, '-Timeout', $to, '-Perf', '-Strace', '', '-ShotEvery', $shot, '-Uexc', 1,
		'-Mem', 6144, '-Cpus', $cpus, '-SmcKeyFile', 'download\smc-keys.txt', '-ExtraBootArgs',
		"ydk_rootuuid=600114F0-0459-4F98-B8FC-9C2143EEEF24 ydk_fakegraft=1 $ba".Trim())
	if ($veh) { $a += '-Veh' }
	if ($smbios) { $a += @('-SmbiosFile', $smbios) }
	if ($kd) { $a += @('-KextDirs', $kd) }
	if ($gpu) { $a += @('-Gpu', $gpu) }
	pwsh -File exp\stage3\after-g1.ps1 @a
}
# ydkd-xnu が起きるのを待つ
$t0 = $null
for ($i = 0; $i -lt 300 -and -not $t0; $i++) {
	Start-Sleep 1
	$p = Get-Process ydkd-xnu -ErrorAction SilentlyContinue | Select-Object -First 1
	if ($p) { $t0 = $p.StartTime }
}
if (-not $t0) { throw 'ydkd-xnu が起きない' }
# 起きた時刻 (統合ログの loginwindow の印と比べる: ログイン画面 = startSAServer、ログイン = SACStartProgressIndicator、
# デスクトップ = DeskTopReady。ゲストの時計はホストと同じ。perf-3.md の 10)
$t0.ToString('yyyy-MM-dd HH:mm:ss.fff zzz') | Set-Content (Join-Path $o 'start.txt')
$in = Join-Path $o 'input.txt'
function Send-At([int]$sec, [string[]]$lines) {
	while (((Get-Date) - $t0).TotalSeconds -lt $sec) {
		if (-not (Get-Process ydkd-xnu -ErrorAction SilentlyContinue)) { return $false }
		Start-Sleep 1
	}
	foreach ($l in $lines) { Add-Content -Path $in -Value $l; Start-Sleep 2 }
	return $true
}
# (下の手順の並びは $plan。$steps と書くと、大文字と小文字を区別しない PowerShell では文字列の -Steps と同じ変数になる)
# -Steps '秒:項目|項目#秒:項目' (例 '160:m480,764;c#200:d e05b'): ログインとシステム終了の間に送る入力 (input.txt の
# 1 行ずつ。手順の区切りは #。pwsh -File には配列を渡せないので 1 つの文字列)
$extra = @(foreach ($s in ($Steps -split '#' | Where-Object { $_ })) { $k, $v = $s -split ':', 2; , @([int]$k, @($v -split '\|')) })
$plan = @(
	@($Login, @('m640,716;c', 'P', 'd1c;u1c')),
	@($Login2, @('m640,716;c', 'P', 'd1c;u1c'))
) + $extra + @(
	@($Off, @('m28,12', 'c')),
	@(($Off + 10), @('m80,260', 'c')),
	@(($Off + 25), @('d1c;u1c')),
	@(($Off + 60), @('d1c;u1c'))
)
foreach ($s in $plan) { if (-not (Send-At $s[0] $s[1])) { break } }
Receive-Job $job -Wait | Select-Object -Last 2
Get-Content (Join-Path $o 'result.json') -ErrorAction SilentlyContinue
