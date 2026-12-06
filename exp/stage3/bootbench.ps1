# 起動の速さを同じ手順で測る: tools/start-macos.ps1 -Perf で起こし、ログイン画面でログインし (リポジトリの .env の
# user= と pass= があれば入力の P で打つ。無ければ人が打つのを待つ)、デスクトップ (Dock) から 60 秒後にシステム終了 (S)。
# 終わったら次を出す: 起動 → ログイン画面、ログイン → デスクトップ (統合ログの loginwindow の印。markers.ps1 と同じ)、
# ゲストのディスクの I/O の待ちの合計 (YDK_PERF の度数)、イメージのあるドライブに書いたバイト数 (Windows の累計の数)。
#   pwsh -File exp\stage3\bootbench.ps1 -Label ssd-warm [-Image <イメージ>] [-Settle 60] [-BootArgs '<足す起動の引数>']
# 結果は記録のフォルダの bench.txt と、build\logs\bench.tsv に 1 行。統合ログは R: (scratch) ではなく -UlogDir に写す
param([Parameter(Mandatory)][string]$Label, [string]$Image = '', [int]$Settle = 60, [int]$MaxWait = 900,
	[string]$UlogDir = '', [ValidateSet('debug', 'veh')][string]$Trap = 'debug', [string]$BootArgs = '', [switch]$Fast)
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if (-not $Image) {
	$Image = if (Test-Path 'download\macos-image.txt') { (Get-Content 'download\macos-image.txt' -TotalCount 1).Trim().Trim('"') } else { 'download\work\target.img' }
}
$Image = (Resolve-Path $Image).Path
if (-not $UlogDir) { $UlogDir = Join-Path $env:TEMP 'yadokari-bootbench-ulog' }
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
# テスト用のアカウント (値は環境変数だけに入れ、どこにも書かない。hostinput.c の U / P)
$auto = $false
if (Test-Path '.env') {
	foreach ($l in Get-Content '.env') {
		if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
		elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1]; $auto = $true }
	}
}
$drv = (Split-Path -Qualifier $Image).ToUpper()
function Get-Raw { Get-CimInstance Win32_PerfRawData_PerfDisk_LogicalDisk -Filter "Name='$drv'" }
$raw0 = Get-Raw
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
$sm = (Resolve-Path 'tools\start-macos.ps1').Path
$sa = @('-NoProfile', '-File', $sm, '-Perf', '-Image', "`"$Image`"", '-Trap', $Trap)
if ($BootArgs) { $sa += @('-BootArgs', "`"$BootArgs`"") }
if ($Fast) { $sa += '-Fast' }
$proc = Start-Process pwsh -ArgumentList $sa -PassThru
# 記録のフォルダと ydkd-xnu を待つ
$log = $null; $t0 = $null
for ($i = 0; $i -lt 300 -and -not ($log -and $t0); $i++) {
	Start-Sleep 1
	if (-not $log) { $log = Get-ChildItem 'build\logs\daily' -Directory | Where-Object { $old -notcontains $_.Name } | Select-Object -First 1 }
	$p = Get-Process ydkd-xnu -ErrorAction SilentlyContinue | Select-Object -First 1
	if ($p) { $t0 = $p.StartTime }
	if ($proc.HasExited) { throw 'start-macos.ps1 が先に終わった' }
}
if (-not $t0) { throw 'ydkd-xnu が起きない' }
$con = Join-Path $log.FullName 'console-1.log'
$in = Join-Path $log.FullName 'input.txt'
Write-Host "[$Label] ydkd-xnu $($t0.ToString('HH:mm:ss'))、記録 $($log.FullName)、ログイン $(if ($auto) { '自動 (.env)' } else { '手で (窓に打つ)' })"
function Test-Con([string]$pat) { (Test-Path $con) -and [bool](Select-String -Path $con -Pattern $pat -Quiet) }
function Send-Login { foreach ($l in 'm640,716;c', 'P', 'd1c;u1c') { Add-Content -Path $in -Value $l; Start-Sleep 2 } }
$lwAt = $null; $sent = 0; $dock = $null
while (-not $dock) {
	Start-Sleep 2
	if (-not (Get-Process ydkd-xnu -ErrorAction SilentlyContinue)) { break }
	$el = ((Get-Date) - $t0).TotalSeconds
	if ($el -gt $MaxWait) { Write-Host "[$Label] $MaxWait 秒でデスクトップに来ない"; break }
	if (-not $lwAt -and (Test-Con 'requested by: loginwindow')) { $lwAt = $el }
	# ログイン画面の窓は loginwindow が起きた少し後に出る: 15 秒後に打ち、Dock が出なければ 45 秒後にもう 1 回
	if ($auto -and $lwAt -and (($sent -eq 0 -and $el -ge $lwAt + 15) -or ($sent -eq 1 -and $el -ge $lwAt + 60))) { Send-Login; $sent++ }
	if (Test-Con 'ydk_amfi: \d+ Dock ') { $dock = $el }
}
if ($dock) {
	Write-Host ("[$Label] Dock {0:N0} 秒。{1} 秒待ってシステム終了を頼む" -f $dock, $Settle)
	Start-Sleep $Settle
	Add-Content -Path $in -Value 'S'
}
$proc.WaitForExit(600000) | Out-Null
$raw1 = Get-Raw
$wMB = ($raw1.DiskWriteBytesPersec - $raw0.DiskWriteBytesPersec) / 1MB
$rMB = ($raw1.DiskReadBytesPersec - $raw0.DiskReadBytesPersec) / 1MB
# ゲストのディスクの I/O の待ち (YDK_PERF の度数の「回数/合計ms」を、読む・書くごとに足す)
$pl = Join-Path $log.FullName 'play-1.log'
$io = @{ '読む' = @(0, 0.0); '書く' = @(0, 0.0) }
foreach ($m in (Select-String -Path $pl -Pattern '^ydkd-xnu: perf:\s+(読む|書く) (ひとり|ほかあり):(.*)$')) {
	$k = $m.Matches[0].Groups[1].Value
	foreach ($b in [regex]::Matches($m.Matches[0].Groups[3].Value, '(\d+)/(\d+)')) {
		$io[$k] = @(($io[$k][0] + [long]$b.Groups[1].Value), ($io[$k][1] + [double]$b.Groups[2].Value))
	}
}
# 統合ログの loginwindow の印 (ゲストの時計はホストと同じ、ulog.py は UTC-8 で出す)
New-Item -ItemType Directory -Force $UlogDir | Out-Null
$env:PYTHONIOENCODING = 'utf-8'
python -I exp\stage3\apfsr.py $Image getdir 'Target - Data - Data' /private/var/db/diagnostics $UlogDir | Out-Null
if (-not (Test-Path (Join-Path $UlogDir 'uuidtext'))) { python -I exp\stage3\apfsr.py $Image getdir 'Target - Data - Data' /private/var/db/uuidtext $UlogDir | Out-Null }
$pst = [TimeSpan]::FromHours(-8)
$t0o = [DateTimeOffset]::new($t0)
$from = $t0o.ToOffset($pst)
$mk = Join-Path $log.FullName 'markers.txt'
python -I exp\stage3\ulog.py $UlogDir --from $from.ToString('yyyy-MM-dd HH:mm:ss') --to $from.AddMinutes(20).ToString('yyyy-MM-dd HH:mm:ss') `
	--proc loginwindow --grep 'SACStartProgressIndicator|DeskTopReady notification|starting session agent server' --quiet -o $mk | Out-Null
$ev = foreach ($l in (Get-Content $mk -Encoding utf8 -ErrorAction SilentlyContinue)) {
	$k = if ($l -match 'SACStart') { 'login' } elseif ($l -match 'DeskTopReady') { 'desktop' } else { 'lw' }
	$q = $l -split ' '
	[pscustomobject]@{ k = $k; t = [DateTimeOffset]::new([DateTime]::ParseExact($q[0] + ' ' + $q[1].Substring(0, 15), 'yyyy-MM-dd HH:mm:ss.ffffff', $null), $pst) }
}
$lw = ($ev | Where-Object { $_.k -eq 'lw' -and $_.t -ge $t0o } | Sort-Object t | Select-Object -First 1).t
$li = ($ev | Where-Object { $_.k -eq 'login' -and $_.t -ge $t0o } | Sort-Object t | Select-Object -First 1).t
$dt = if ($li) { ($ev | Where-Object { $_.k -eq 'desktop' -and $_.t -ge $li } | Sort-Object t | Select-Object -First 1).t }
$f = { param($a, $b) if ($a -and $b) { '{0:N1}' -f ($b - $a).TotalSeconds } else { '-' } }
$pre = (Select-String -Path $pl -Pattern 'の先読み: (.*)$' | Select-Object -First 1).Matches.Groups[1].Value
$row = [ordered]@{
	label = $Label; start = $t0.ToString('yyyy-MM-dd HH:mm:ss'); image = $Image
	# login_to_desktop_s: DeskTopReady はシステム終了を頼んだ時に出ることがある (2026-12-03 の 3 回とも S の直後)。目安にしない
	boot_to_loginscreen_s = (& $f $t0o $lw); login_input_s = (& $f $t0o $li); dock_s = $(if ($dock) { '{0:N0}' -f $dock } else { '-' })
	login_to_desktop_s = (& $f $li $dt)
	guest_disk_reads = $io['読む'][0]; guest_disk_read_wait_s = '{0:N1}' -f ($io['読む'][1] / 1000)
	guest_disk_writes = $io['書く'][0]; guest_disk_write_wait_s = '{0:N1}' -f ($io['書く'][1] / 1000)
	drive_written_MB = '{0:N0}' -f $wMB; drive_read_MB = '{0:N0}' -f $rMB; prefetch = $pre
}
$txt = ($row.GetEnumerator() | ForEach-Object { "$($_.Key)`t$($_.Value)" }) -join "`n"
Set-Content -Path (Join-Path $log.FullName 'bench.txt') -Value $txt -Encoding utf8
$tsv = 'build\logs\bench.tsv'
if (-not (Test-Path $tsv)) { Set-Content -Path $tsv -Value ($row.Keys -join "`t") -Encoding utf8 }
Add-Content -Path $tsv -Value (($row.Values | ForEach-Object { "$_" }) -join "`t") -Encoding utf8
$txt
