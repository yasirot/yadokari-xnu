# 長時間の試験 (12-15、利用者「1,2 だね」)。macOS を -Fast で起こし (iPad は起こさない)、Dock の後にまず -IdleFirst 秒そのまま置き
# (印 i0 → i1。静かな時の ydkd-xnu の内訳を見る区間)、それから soak.zsh を -Hours 時間まわす (印 w0、以後 -MarkEvery 秒ごとに w1, w2 ...)。
# 終わったら (done.txt か時間切れ) 印 end を置いてシステム終了。
#   pwsh -File exp\stage3\soak-run.ps1 [-Hours 2] [-Idle 60] [-IdleFirst 300] [-Perf] [-MarkEvery 600] [-Tag 名前]
# 10 秒おきにホストで取るもの (host-soak.tsv): 起動からの秒、PC の %、ydkd-xnu の CPU 秒 / private MB / working set MB / handle 数、
#   ydkproc の数 / CPU 秒の合計 (生きているもの) / private MB の合計、PC の空きメモリ MB、それまでの異常な終わり (signal 9 / 15 / 1 以外)
#   と panic の行の数 (console-1.log を足された分だけ読む)
# 記録のフォルダに out.txt (soak.zsh の 1 周ごとの行)、ps-*.txt、host-soak.tsv、bad.txt (異常な終わりと panic の行)、summary.txt
param([double]$Hours = 2, [int]$Idle = 60, [int]$IdleFirst = 300, [switch]$Perf, [int]$MarkEvery = 600, [string]$Tag = '',
	[int]$Settle = 30, [int]$MaxWait = 900, [string]$BootArgs = '')
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
if (-not (Test-Path '.env')) { throw '.env (user= と pass=) が無いとログインできない' }
$free = (Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory / 1MB
if ($free -lt 20) { throw ("空きの物理メモリが {0:N1} GB で 20 GB に足りない" -f $free) }
foreach ($l in Get-Content '.env') {
	if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
	elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1] }
}
$Dur = [int]($Hours * 3600)
$share = Join-Path (Resolve-Path 'build\logs').Path ('soakshare-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force $share | Out-Null
Copy-Item 'exp\stage3\soak.zsh', 'tools\perf\ubench\ubench.c', 'exp\stage3\bench-t.swift' $share
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
$sa = @('-NoProfile', '-File', (Resolve-Path 'tools\start-macos.ps1').Path, '-Fast', '-Share', "`"$share`"", '-ShareName', 'ydk', '-ShareWrite')
if ($Perf) { $sa += '-Perf' }
if ($BootArgs) { $sa += @('-BootArgs', "`"$BootArgs`"") }
$env:YDK_GUEST_RUN = '1'
$ncpu = [Environment]::ProcessorCount
$proc = Start-Process pwsh -ArgumentList $sa -PassThru
$log = $null; $t0 = $null
for ($i = 0; $i -lt 300 -and -not ($log -and $t0); $i++) {
	Start-Sleep 1
	if (-not $log) { $log = Get-ChildItem 'build\logs\daily' -Directory | Where-Object { $old -notcontains $_.Name } | Select-Object -First 1 }
	$p = Get-Process ydkd-xnu -ErrorAction SilentlyContinue | Select-Object -First 1
	if ($p) { $t0 = $p.StartTime; $xpid = $p.Id }
	if ($proc.HasExited) { throw 'start-macos.ps1 が先に終わった' }
}
if (-not $t0) { throw 'ydkd-xnu が起きない' }
$con = Join-Path $log.FullName 'console-1.log'
$in = Join-Path $log.FullName 'input.txt'
$ack = Join-Path $log.FullName 'run-ack.txt'
Write-Host "ydkd-xnu $($t0.ToString('HH:mm:ss')) (pid $xpid)、記録 $($log.FullName)、共有 $share"
function Send-In([string]$line, [double]$wait = 1) { Add-Content -Path $in -Value $line; Start-Sleep -Milliseconds ([int]($wait * 1000)) }
function Test-Con([string]$pat) { (Test-Path $con) -and [bool](Select-String -Path $con -Pattern $pat -Quiet) }
function Test-Ack([int]$Id) { (Test-Path $ack) -and [bool](Select-String -Path $ack -Pattern "^$Id \d+$" -Quiet) }
$el = { ((Get-Date) - $t0).TotalSeconds }

# console-1.log を足された分だけ読み、異常な終わりと panic を数える
$script:cpos = 0L; $script:nbad = 0; $script:npanic = 0
$badf = Join-Path $log.FullName 'bad.txt'
function Scan-Con {
	if (-not (Test-Path $con)) { return }
	$fs = [IO.File]::Open($con, 'Open', 'Read', 'ReadWrite')
	try {
		if ($fs.Length -le $script:cpos) { return }
		[void]$fs.Seek($script:cpos, 'Begin')
		$sr = New-Object IO.StreamReader($fs, [Text.Encoding]::UTF8)
		$txt = $sr.ReadToEnd()
		# 途中の行は次に回す
		$cut = $txt.LastIndexOf("`n")
		if ($cut -lt 0) { return }
		$script:cpos += [Text.Encoding]::UTF8.GetByteCount($txt.Substring(0, $cut + 1))
		$t = [math]::Round((& $el))
		foreach ($l in $txt.Substring(0, $cut).Split("`n")) {
			if ($l -match 'ydk_exit: pid \d+ .+ signal (\d+)' -and $Matches[1] -notin '9', '15', '1') { $script:nbad++; Add-Content $badf "$t`t$($l.Trim())" }
			elseif ($l -match 'panic\(|Kernel panic|ydk_panic') { $script:npanic++; Add-Content $badf "$t`tPANIC`t$($l.Trim())" }
		}
	} finally { $fs.Dispose() }
}
$pc = New-Object System.Diagnostics.PerformanceCounter('Processor', '% Processor Time', '_Total')
[void]$pc.NextValue()
$tsv = Join-Path $log.FullName 'host-soak.tsv'
"t`tphase`tpc`txnu_cpu`txnu_priv_mb`txnu_ws_mb`txnu_handles`tnproc`tproc_cpu`tproc_priv_mb`tfree_mb`tbad`tpanic" | Set-Content $tsv -Encoding utf8
function Take-Sample([string]$phase) {
	Scan-Con
	$ps = @(Get-Process ydkproc -ErrorAction SilentlyContinue | Where-Object { try { $_.Parent.Id -eq $xpid } catch { $false } })
	$up = 0.0; $upm = 0.0; foreach ($x in $ps) { try { $up += $x.TotalProcessorTime.TotalSeconds; $upm += $x.PrivateMemorySize64 } catch {} }
	$xp = Get-Process -Id $xpid -ErrorAction SilentlyContinue
	$fm = (Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory / 1KB
	$row = @([math]::Round((& $el)), $phase, [math]::Round($pc.NextValue(), 1),
		$(if ($xp) { [math]::Round($xp.TotalProcessorTime.TotalSeconds, 1) } else { 0 }),
		$(if ($xp) { [math]::Round($xp.PrivateMemorySize64 / 1MB) } else { 0 }),
		$(if ($xp) { [math]::Round($xp.WorkingSet64 / 1MB) } else { 0 }),
		$(if ($xp) { $xp.HandleCount } else { 0 }),
		$ps.Count, [math]::Round($up, 1), [math]::Round($upm / 1MB), [math]::Round($fm), $script:nbad, $script:npanic)
	Add-Content $tsv ($row -join "`t")
}

$lwAt = $null; $sent = 0; $dock = $null
while (-not $dock) {
	Start-Sleep 2
	if (-not (Get-Process -Id $xpid -ErrorAction SilentlyContinue)) { break }
	$now = & $el
	if ($now -gt $MaxWait) { Write-Host "$MaxWait 秒でデスクトップに来ない"; break }
	if (-not $lwAt -and (Test-Con 'requested by: loginwindow')) { $lwAt = $now }
	if ($lwAt -and (($sent -eq 0 -and $now -ge $lwAt + 15) -or ($sent -eq 1 -and $now -ge $lwAt + 60))) {
		foreach ($l in 'm640,716;c', 'P', 'd1c;u1c') { Send-In $l 2 }; $sent++
	}
	if (Test-Con 'ydk_amfi: \d+ Dock ') { $dock = $now }
}
$why = ''; $w0 = $null
# settle と idle の間も ydkd-xnu の終わりを見る (12-15 の試しでは窓を閉じて止まった後も idle を 300 秒空回りした)
function Assert-Alive([string]$phase) {
	if (-not (Get-Process -Id $xpid -ErrorAction SilentlyContinue)) { throw "ydkd-xnu が終わった ($phase の間)" }
}
if ($dock) {
	Write-Host ("Dock {0:N0} 秒" -f $dock)
	try {
		$s = Get-Date
		while (((Get-Date) - $s).TotalSeconds -lt $Settle -or -not (Test-Ack 0)) {
			if (((Get-Date) - $s).TotalSeconds -gt $Settle + 60) { throw 'ydkclip が聞きに来ない' }
			Take-Sample 'settle'; Assert-Alive 'settle'; Start-Sleep 10
		}
		Send-In 'Mi0' 0.2
		$s = Get-Date
		while (((Get-Date) - $s).TotalSeconds -lt $IdleFirst) { Take-Sample 'idle'; Assert-Alive 'idle'; Start-Sleep 10 }
		Send-In 'Mi1' 0.2
		Send-In 'Mw0' 0.2
		Add-Content -Path $in -Value "Rzsh /Volumes/ydk/soak.zsh $Dur $Idle"
		$w0 = Get-Date; $nm = 1
		Write-Host ("{0:HH:mm:ss} soak.zsh を {1} 秒の約束で始めた" -f $w0, $Dur)
		while ($true) {
			Take-Sample 'work'; Start-Sleep 10
			$ws = ((Get-Date) - $w0).TotalSeconds
			if (Test-Path (Join-Path $share 'done.txt')) { $why = 'soak.zsh が終わった'; break }
			if (-not (Get-Process -Id $xpid -ErrorAction SilentlyContinue)) { $why = 'ydkd-xnu が終わった'; break }
			if ($ws -gt $Dur + 900) { $why = '時間切れ (soak.zsh が done.txt を書かない)'; break }
			if ($ws -ge $nm * $MarkEvery) { Send-In "Mw$nm" 0.2; $nm++ }
		}
	} catch {
		$why = "途中で転んだ: $_ ($($_.InvocationInfo.ScriptLineNumber) 行目)"
	}
	Write-Host $why
	# 止まった後の ydkd-xnu には送らない (送っても読まれず、input.txt に残って紛らわしい)
	if (Get-Process -Id $xpid -ErrorAction SilentlyContinue) {
		Send-In 'Mend' 2
		Add-Content -Path $in -Value 'S'
		for ($k = 0; $k -lt 2 -and -not $proc.WaitForExit(180000); $k++) {
			Write-Host "システム終了がまだ終わらない ($($k + 1) 回目)。Return を送って S をやり直す"
			Send-In 'd1c;u1c' 3
			Add-Content -Path $in -Value 'S'
		}
	}
}
$proc.WaitForExit(600000) | Out-Null
Scan-Con
foreach ($f in Get-ChildItem $share -File | Where-Object { $_.Name -match '^(out|log|ps-.*)\.txt$' }) { Copy-Item $f.FullName $log.FullName }

# まとめ: 30 分ごとの区切りで、周の数と各段の秒の中央値、ホストの値
$out = New-Object System.Collections.Generic.List[string]
$out.Add("記録 $($log.Name) $Tag  -Hours $Hours -Idle $Idle -Perf $($Perf.IsPresent)  共有 $share")
$out.Add("終わり方: $why  異常な終わり $script:nbad 件、panic の行 $script:npanic 件 (bad.txt)")
$rows = @(Import-Csv $tsv -Delimiter "`t")
$cyc = @()
$of = Join-Path $share 'out.txt'
if (Test-Path $of) {
	foreach ($l in Get-Content $of) {
		if ($l -match '^c (\d+) t=(\d+) build=([\d.]+)/(\d+) shell=([\d.]+)/(\d+) apps=([\d.]+)/(\d+) procs=(\d+) free=(\d+) swap=(\S+)') {
			$cyc += [pscustomobject]@{ n = [int]$Matches[1]; t = [int]$Matches[2]; b = [double]$Matches[3]; brc = [int]$Matches[4]; s = [double]$Matches[5]
				src = [int]$Matches[6]; a = [double]$Matches[7]; arc = [int]$Matches[8]; procs = [int]$Matches[9]; free = [int]$Matches[10]; swap = $Matches[11] }
		}
	}
}
function Med($xs) { $v = @($xs | Sort-Object); if ($v.Count) { $v[[int][math]::Floor(($v.Count - 1) / 2)] } else { '-' } }
$out.Add("区切り | 周 | ビルド 秒 | シェル 秒 | アプリ 秒 | rc≠0 | ゲストの process | ゲストの空きページ | swap | ydkd-xnu private MB | ydkproc の数 | ydkproc private MB | PC の平均 % | ydkd-xnu CPU 秒 | ydkproc CPU 秒")
$step = 1800
for ($b0 = 0; $b0 -lt $Dur + 900; $b0 += $step) {
	$c = @($cyc | Where-Object { $_.t -ge $b0 -and $_.t -lt $b0 + $step })
	if (-not $w0) { break }
	$base = ($t0 - $t0).TotalSeconds
	$ws0 = ($w0 - $t0).TotalSeconds + $b0
	$r = @($rows | Where-Object { $_.phase -eq 'work' -and [double]$_.t -ge $ws0 -and [double]$_.t -lt $ws0 + $step })
	if (-not $c.Count -and -not $r.Count) { continue }
	$bad = @($c | Where-Object { $_.brc -or $_.src -or $_.arc }).Count
	$lc = if ($c.Count) { $c[-1] } else { $null }
	$out.Add(("{0}〜{1} 分 | {2} | {3} | {4} | {5} | {6} | {7} | {8} | {9} | {10} | {11} | {12} | {13:N0} | {14:N0} | {15:N0}" -f ($b0 / 60), (($b0 + $step) / 60), $c.Count,
		(Med ($c | ForEach-Object b)), (Med ($c | ForEach-Object s)), (Med ($c | ForEach-Object a)), $bad,
		$(if ($lc) { $lc.procs } else { '-' }), $(if ($lc) { $lc.free } else { '-' }), $(if ($lc) { $lc.swap } else { '-' }),
		$(if ($r.Count) { $r[-1].xnu_priv_mb } else { '-' }), $(if ($r.Count) { $r[-1].nproc } else { '-' }), $(if ($r.Count) { $r[-1].proc_priv_mb } else { '-' }),
		$(if ($r.Count) { ($r | Measure-Object { [double]$_.pc } -Average).Average } else { 0 }),
		$(if ($r.Count -gt 1) { [double]$r[-1].xnu_cpu - [double]$r[0].xnu_cpu } else { 0 }),
		$(if ($r.Count -gt 1) { [double]$r[-1].proc_cpu - [double]$r[0].proc_cpu } else { 0 })))
}
$ir = @($rows | Where-Object { $_.phase -eq 'idle' })
if ($ir.Count -gt 1) {
	$d = [double]$ir[-1].t - [double]$ir[0].t
	$out.Add(("静かな区間 (i0〜i1) {0:N0} 秒: PC の平均 {1:N1}%、ydkd-xnu CPU +{2:N1} 秒、ydkproc CPU +{3:N1} 秒" -f $d,
		($ir | Measure-Object { [double]$_.pc } -Average).Average, ([double]$ir[-1].xnu_cpu - [double]$ir[0].xnu_cpu), ([double]$ir[-1].proc_cpu - [double]$ir[0].proc_cpu)))
}
$out | Set-Content (Join-Path $log.FullName 'summary.txt') -Encoding utf8
$out
