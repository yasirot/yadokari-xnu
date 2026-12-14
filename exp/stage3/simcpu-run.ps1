# iPad のシミュレーターの起動で PC の CPU をどれだけ使うかを測る起動 (todo の simcpu、12-13)。
# tools/start-macos.ps1 -Fast で起こし (YDK_GUEST_RUN=1)、.env でログインし、Dock の -Settle 秒後に、ゲストの ydkclip に
#   xcrun simctl bootstatus <-Udid> -b && exit 77 || exit 78
# を頼む (入力の項目 R。Spotlight もターミナルも使わない)。iPad が起動し終わると bootstatus が返り、記録に
# 「ydk_exit: pid N bash exit 77」が出る (/bin/sh は bash を exec し直すので名前は bash。12-13 の 191641)。その後 -After 秒そのまま測ってからシステム終了 (S)。
# 1 秒おきに取るもの (cpu.tsv): PC 全体の % Processor Time、ydkproc 全部と ydkd-xnu の CPU 時間の合計 (秒)、ydkproc の数。
#   ydkproc は途中で終わったものの CPU 時間が抜けるので、PC 全体のコア秒 (% × コア数 × 秒) を主に見る。
# まとめ (summary.txt): 起動の秒 (頼んでから exit 77 まで)、その区間と後の区間の PC のコア秒と平均 %、ydkproc の CPU の増え。
#   比べは環境変数で (例 $env:YDK_USPIN_US = '1' = ydkproc の空回りをほぼ無くす)。この pwsh から ydkd-xnu まで引き継がれる。
#   pwsh -File exp\stage3\simcpu-run.ps1 [-Udid <ID>] [-Settle 30] [-After 60] [-SimWait 300] [-Tag 名前]
param([string]$Udid = 'B32F44F2-0BFF-4295-AA2E-64FA4BF27D03', [int]$Settle = 30, [int]$After = 60, [int]$SimWait = 300,
	[int]$MaxWait = 900, [string]$Tag = '', [switch]$Perf, [string]$BootArgs = '', [string]$AfterCmd = '', [int]$AfterCmdAt = 20,
	[string]$Fetch = '', [int]$Cpus = 0)
# -Cpus: vCPU の数 (start-macos.ps1 -Cpus。0 は既定)
# -AfterCmd: iPad が上がってから -AfterCmdAt 秒後に、ydkclip に頼むもう 1 つのコマンド (; は書けない。&& でつなぐ)。
#   -Fetch: 止めた後にゲストの ~/ydk から取り出すファイル (カンマ区切り。記録のフォルダに guest-<名前>)
# -BootArgs: start-macos.ps1 -BootArgs に渡す (例 'ydk_scstat=1 ydk_scstat_name=diagnosticd'。表はシステム終了の時に console-1.log へ)
# -Perf: start-macos.ps1 -Perf (YDK_PERF と ydk_pfkind=*) で起こす。印 sim (頼んだ) と boot (返った) の間の内訳を
#   python -I -X utf8 exp\stage3\markunit.py <記録>\play-1.log と exp\stage3\markdelta.py で読む。測りの上乗せがあるので、秒とコア秒は -Perf なしの回と比べない
$ErrorActionPreference = 'Stop'
# -AfterCmd @<ファイル>: コマンドをファイルの 1 行目から読む (pwsh -File で引用符を渡さずに済む)
if ($AfterCmd.StartsWith('@')) { $AfterCmd = (Get-Content $AfterCmd.Substring(1) -TotalCount 1).Trim() }
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
if (-not (Test-Path '.env')) { throw '.env (user= と pass=) が無いとログインできない' }
foreach ($l in Get-Content '.env') {
	if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
	elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1] }
}
$env:YDK_GUEST_RUN = '1'
$ncpu = [Environment]::ProcessorCount
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
$sa = @('-NoProfile', '-File', (Resolve-Path 'tools\start-macos.ps1').Path, '-Fast')
if ($Perf) { $sa += '-Perf' }
if ($BootArgs) { $sa += @('-BootArgs', "`"$BootArgs`"") }
if ($Cpus) { $sa += @('-Cpus', "$Cpus") }
$proc = Start-Process pwsh -ArgumentList $sa -PassThru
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
$ack = Join-Path $log.FullName 'run-ack.txt'
Write-Host "ydkd-xnu $($t0.ToString('HH:mm:ss'))、記録 $($log.FullName)、YDK_USPIN_US=$env:YDK_USPIN_US"
function Send-In([string]$line, [double]$wait = 1) { Add-Content -Path $in -Value $line; Start-Sleep -Milliseconds ([int]($wait * 1000)) }
function Test-Con([string]$pat) { (Test-Path $con) -and [bool](Select-String -Path $con -Pattern $pat -Quiet) }
function Test-Ack([int]$Id) { (Test-Path $ack) -and [bool](Select-String -Path $ack -Pattern "^$Id \d+$" -Quiet) }
$el = { ((Get-Date) - $t0).TotalSeconds }

# 1 秒おきの測り。行: 起動からの秒、区間 (pre / boot / after)、PC の %、ydkproc の CPU 秒の合計、ydkd-xnu の CPU 秒、ydkproc の数
$pc = New-Object System.Diagnostics.PerformanceCounter('Processor', '% Processor Time', '_Total')
[void]$pc.NextValue()
# CPU を待っているスレッドの数 (走れるのにコアが空かないもの。12-13: vCPU の数でコアの取り合いが変わるかを見る)
$pq = New-Object System.Diagnostics.PerformanceCounter('System', 'Processor Queue Length')
$samples = New-Object System.Collections.Generic.List[object]
function Take-Sample([string]$phase) {
	$ps = @(Get-Process ydkproc -ErrorAction SilentlyContinue)
	$up = 0.0; foreach ($x in $ps) { try { $up += $x.TotalProcessorTime.TotalSeconds } catch {} }
	$xp = Get-Process ydkd-xnu -ErrorAction SilentlyContinue | Select-Object -First 1
	$samples.Add([pscustomobject]@{ t = [math]::Round((& $el), 1); phase = $phase; pc = [math]::Round($pc.NextValue(), 1); uproc = [math]::Round($up, 1);
		xnu = $(if ($xp) { [math]::Round($xp.TotalProcessorTime.TotalSeconds, 1) } else { 0 }); n = $ps.Count; q = [int]$pq.NextValue() })
}

$lwAt = $null; $sent = 0; $dock = $null
while (-not $dock) {
	Start-Sleep 2
	if (-not (Get-Process ydkd-xnu -ErrorAction SilentlyContinue)) { break }
	$now = & $el
	if ($now -gt $MaxWait) { Write-Host "$MaxWait 秒でデスクトップに来ない"; break }
	if (-not $lwAt -and (Test-Con 'requested by: loginwindow')) { $lwAt = $now }
	if ($lwAt -and (($sent -eq 0 -and $now -ge $lwAt + 15) -or ($sent -eq 1 -and $now -ge $lwAt + 60))) {
		foreach ($l in 'm640,716;c', 'P', 'd1c;u1c') { Send-In $l 2 }; $sent++
	}
	if (Test-Con 'ydk_amfi: \d+ Dock ') { $dock = $now }
}
$bootS = $null; $why = ''
if ($dock) {
	Write-Host ("Dock {0:N0} 秒。$Settle 秒待ってから iPad を起動する" -f $dock)
	try {
		$w0 = Get-Date
		while (((Get-Date) - $w0).TotalSeconds -lt $Settle -or -not (Test-Ack 0)) {
			if (((Get-Date) - $w0).TotalSeconds -gt $Settle + 60) { throw 'ydkclip が聞きに来ない (12-12 の版の ydkclip が入っていない?)' }
			Take-Sample 'pre'; Start-Sleep 1
		}
		Send-In 'Msim' 0.2
		$s0 = & $el
		# 入力のファイルは ; で項目を区切るので、R のコマンドに ; を書かない (12-13 の 185400 で「; exit 77」が切れた)
		Add-Content -Path $in -Value "Rxcrun simctl bootstatus $Udid -b && exit 77 || exit 78"
		while ($true) {
			Take-Sample 'boot'; Start-Sleep 1
			if (Test-Con 'ydk_exit: pid \d+ (sh|bash|zsh|dash) exit 77') { $bootS = (& $el) - $s0; $why = 'bootstatus が返った'; break }
			if (Test-Con 'ydk_exit: pid \d+ (sh|bash|zsh|dash) exit 78') { $why = 'bootstatus が失敗した (exit 78)'; break }
			if ((& $el) - $s0 -ge $SimWait) { $why = "$SimWait 秒たっても bootstatus が返らない"; break }
			if (-not (Get-Process ydkd-xnu -ErrorAction SilentlyContinue)) { $why = 'ydkd-xnu が終わった'; break }
		}
		Send-In 'Mboot' 0.2
		Write-Host ("iPad: {0} ({1:N1} 秒)" -f $why, ((& $el) - $s0))
		$a0 = & $el
		# 後の区間は -After 秒以上、かつ頼んでから -SimWait 秒まで (回ごとに起動の秒が違っても、頼んでからの区間の長さをそろえる)
		$cmdSent = -not $AfterCmd
		while ((& $el) - $a0 -lt $After -or (& $el) - $s0 -lt $SimWait -or -not $cmdSent) {
			if (-not $cmdSent -and (& $el) - $a0 -ge $AfterCmdAt) { Add-Content -Path $in -Value "R$AfterCmd"; $cmdSent = $true; Write-Host "頼んだ: $AfterCmd" }
			Take-Sample 'after'; Start-Sleep 1
		}
	} catch {
		Write-Host "測っている途中で転んだ: $_ ($($_.InvocationInfo.ScriptLineNumber) 行目)"
	}
	Send-In 'Mend' 2
	Add-Content -Path $in -Value 'S'
	for ($k = 0; $k -lt 2 -and -not $proc.WaitForExit(120000); $k++) {
		Write-Host "システム終了がまだ終わらない ($($k + 1) 回目)。Return を送って S をやり直す"
		Send-In 'd1c;u1c' 3
		Add-Content -Path $in -Value 'S'
	}
}
$proc.WaitForExit(600000) | Out-Null
# 止めた後: ゲストのホームの ~/ydk からファイルを取り出す (guest-cmds.ps1 と同じ形)
$FetchList = @($Fetch -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ })
if ($FetchList.Count) {
	$img = (Get-Content 'download\macos-image.txt' -TotalCount 1).Trim().Trim('"')
	$info = @{}
	foreach ($l in @(python -I exp\stage3\apfsr.py $img bootinfo 2>&1)) { if ("$l" -match '^(\w+)=(.*)$') { $info[$Matches[1]] = $Matches[2] } }
	if ($info.off) { $env:APFSR_OFF = $info.off }
	foreach ($f in $FetchList) {
		$out = Join-Path $log.FullName "guest-$f"
		$r = @(python -I exp\stage3\apfsr.py $img get "$($info.name) - Data" "/Users/$env:YDK_INPUT_USER/ydk/$f" $out 2>&1)
		if (Test-Path $out) { Write-Host ("取り出した: {0} ({1:N0} バイト)" -f $out, (Get-Item $out).Length) } else { Write-Host "取り出せない: $f ($($r -join ' '))" }
	}
}

$samples | ForEach-Object { "$($_.t)`t$($_.phase)`t$($_.pc)`t$($_.uproc)`t$($_.xnu)`t$($_.n)" } | Set-Content (Join-Path $log.FullName 'cpu.tsv') -Encoding utf8
$out = New-Object System.Collections.Generic.List[string]
$out.Add("記録 $($log.Name) $Tag (YDK_USPIN_US=$env:YDK_USPIN_US、PC の論理 CPU $ncpu)")
$out.Add(("iPad の起動: {0}{1}" -f $why, $(if ($bootS) { ' {0:N1} 秒' -f $bootS } else { '' })))
foreach ($ph in 'pre', 'boot', 'after', 'boot+after') {
	$s = @($samples | Where-Object { $_.phase -eq $ph -or ($ph -eq 'boot+after' -and $_.phase -ne 'pre') })
	if ($s.Count -lt 2) { continue }
	$dur = $s[-1].t - $s[0].t
	# 1 秒おきの % を時間で積む (コア秒)
	$core = 0.0; for ($i = 1; $i -lt $s.Count; $i++) { $core += ($s[$i].t - $s[$i - 1].t) * $s[$i].pc / 100 * $ncpu }
	$avg = ($s | Measure-Object pc -Average).Average
	$hi = @($s | Where-Object { $_.pc -ge 90 }).Count
	$qa = ($s | Measure-Object q -Average).Average; $qm = ($s | Measure-Object q -Maximum).Maximum
	$out.Add(("{0}: {1:N0} 秒、PC の平均 {2:N0}%、90% 以上 {3} 回 / {4}、PC のコア秒 {5:N0}、ydkd-xnu の CPU +{6:N1} 秒、ydkproc (生きているもの) の CPU +{7:N1} 秒、ydkproc の数 {8}〜{9}、CPU 待ちのスレッド 平均 {10:N1} 最大 {11}" -f
		$ph, $dur, $avg, $hi, $s.Count, $core, ($s[-1].xnu - $s[0].xnu), ($s[-1].uproc - $s[0].uproc), ($s | Measure-Object n -Minimum).Minimum, ($s | Measure-Object n -Maximum).Maximum, $qa, $qm))
}
$out | Set-Content (Join-Path $log.FullName 'summary.txt') -Encoding utf8
$out
