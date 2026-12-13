# iOS シミュレーターの起動で、初めて動くファイルの取り込みの時間を測る起動 (todo の firstfast、12-06)。
# tools/start-macos.ps1 -Fast -Perf で起こし、リポジトリの .env があればログインし (quit-run.ps1 と同じ)、Dock の -Settle 秒後に
# Spotlight でターミナルを開いて `xcrun simctl bootstatus <-Udid> -b` を打つ (iPad を起動して、起動し終わるまで待つ)。
# iOS 側 (simruntime / CoreSimulator) のファイルの取り込みが -Quiet 秒続けて無くなるか、-SimWait 秒たったらシステム終了 (S) を頼む。
# 終わったら、その回の iOS 側の取り込みの数と時間の内訳 (送る、順番を待つ、調べる、それぞれの中身) を summary.txt と画面に出す。
#   pwsh -File exp\stage3\sim-run.ps1 [-Udid <ID>] [-Settle 30] [-Quiet 90] [-SimWait 900] [-BootArgs '...']
#   pwsh -File exp\stage3\sim-run.ps1 -Summary <記録のフォルダ>   (起動せず、その記録のまとめだけを出す)
# 環境変数 (YDK_INGEST_TMP など) は、この pwsh から ydkd-xnu まで引き継がれる。
# 「初めて」を作り直すには、走らせる前に iOS 側の表 (rtpatch の *.ydktab) を脇へ移しておく (このスクリプトは表を触らない)。
param([string]$Udid = 'B32F44F2-0BFF-4295-AA2E-64FA4BF27D03', [int]$Settle = 30, [int]$Quiet = 90, [int]$SimWait = 900,
	[int]$MaxWait = 900, [string]$BootArgs = '', [string]$Summary = '', [switch]$NoPerf)
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if ($Summary) { $log = Get-Item $Summary; $why = '(まとめだけ)' }
if (-not $Summary -and (Get-Process ydkd-xnu -ErrorAction SilentlyContinue)) { throw 'ydkd-xnu がもう動いている' }
if (-not $Summary) {
$auto = $false
if (Test-Path '.env') {
	foreach ($l in Get-Content '.env') {
		if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
		elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1]; $auto = $true }
	}
}
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
$sa = @('-NoProfile', '-File', (Resolve-Path 'tools\start-macos.ps1').Path, '-Fast')
if (-not $NoPerf) { $sa += '-Perf' } # -NoPerf: ydk_pfkind=* を付けない (-BootArgs で名前を絞って数える時)
if ($BootArgs) { $sa += @('-BootArgs', "`"$BootArgs`"") }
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
$pl = Join-Path $log.FullName 'play-1.log'
$in = Join-Path $log.FullName 'input.txt'
Write-Host "ydkd-xnu $($t0.ToString('HH:mm:ss'))、記録 $($log.FullName)"
function Test-Con([string]$pat) { (Test-Path $con) -and [bool](Select-String -Path $con -Pattern $pat -Quiet) }
function Send-In([string]$line, [double]$wait = 1) { Add-Content -Path $in -Value $line; Start-Sleep -Milliseconds ([int]($wait * 1000)) }
function Read-Shared([string]$p) {
	if (-not (Test-Path $p)) { return @() }
	$fs = [IO.File]::Open($p, 'Open', 'Read', 'ReadWrite'); $sr = New-Object IO.StreamReader($fs, [Text.Encoding]::UTF8)
	$t = $sr.ReadToEnd(); $sr.Close(); $t -split "`r?`n"
}
$simPat = 'simruntime|/Library/Developer/CoreSimulator/'
function Get-SimIngest { @(Read-Shared $pl | Where-Object { $_ -match '取り込んだ: ' -and $_ -match $simPat }).Count }

$lwAt = $null; $sent = 0; $dock = $null
while (-not $dock) {
	Start-Sleep 2
	if (-not (Get-Process ydkd-xnu -ErrorAction SilentlyContinue)) { break }
	$el = ((Get-Date) - $t0).TotalSeconds
	if ($el -gt $MaxWait) { Write-Host "$MaxWait 秒でデスクトップに来ない"; break }
	if (-not $lwAt -and (Test-Con 'requested by: loginwindow')) { $lwAt = $el }
	if ($auto -and $lwAt -and (($sent -eq 0 -and $el -ge $lwAt + 15) -or ($sent -eq 1 -and $el -ge $lwAt + 60))) {
		foreach ($l in 'm640,716;c', 'P', 'd1c;u1c') { Send-In $l 2 }; $sent++
	}
	if (Test-Con 'ydk_amfi: \d+ Dock ') { $dock = $el }
}
$simStart = $null; $simEnd = $null; $why = ''
if ($dock) {
	Write-Host ("Dock {0:N0} 秒。$Settle 秒待ってからターミナルで iPad を起動する" -f $dock)
	Start-Sleep $Settle
	Send-In 'Mstart' 2
	try {
		# Spotlight でターミナル (quit-run.ps1 と同じ。15 秒のうちにターミナルの GPU の口の行が出なければ Escape してやり直す)
		$try = 0; $termGpu = $false
		# ログインの時にターミナルが前回から復元されて開いていると、⌘Space で前に出るだけで GPU の口の行は出ない (12-11 の 085018)。
		# その時は 1 回の ⌘Space で前に出したとみなす
		$termOpen = [bool](@(Read-Shared $con) -match 'RGFX: newUserClient .* from Terminal\[')
		if ($termOpen) {
			Send-In 'de05b;d39;u39;ue05b' 1.5
			Send-In 'tTerminal' 1.5
			Send-In 'd1c;u1c' 3
			$try = 1; $termGpu = $true
			Write-Host 'ターミナルはログインの時から開いていた (⌘Space で前に出した)'
		}
		while (-not $termGpu -and $try -lt 6) {
			$try++
			if ($try -gt 1) { Send-In 'd01;u01' 0.5 }
			Send-In 'de05b;d39;u39;ue05b' 1.5
			Send-In 'tTerminal' 1.5
			$n0 = @(Read-Shared $con).Count
			Add-Content -Path $in -Value 'd1c;u1c'
			$t1 = Get-Date
			while (((Get-Date) - $t1).TotalSeconds -lt 15 -and -not $termGpu) {
				Start-Sleep -Milliseconds 500
				$c = Read-Shared $con
				if ($c.Count -gt $n0 -and ($c[$n0..($c.Count - 1)] -match 'RGFX: newUserClient .* from Terminal\[')) { $termGpu = $true }
			}
		}
		if (-not $termGpu) { throw 'ターミナルが開かない' }
		Write-Host "ターミナル: $try 回目の ⌘Space で開いた"
		Start-Sleep ([Math]::Min(10, [Math]::Max(3, $Settle)))
		$base = Get-SimIngest
		# caffeinate -di: 待つ間に画面が眠ってロックされると、終わりのシステム終了が効かない (12-09 の 010741)
		Send-In "tcaffeinate -di xcrun simctl bootstatus $Udid -b" 1
		Send-In 'Msim' 0.2
		Add-Content -Path $in -Value 'd1c;u1c'
		$simStart = Get-Date
		$lastN = $base; $lastAt = Get-Date
		while ($true) {
			Start-Sleep 5
			if (-not (Get-Process ydkd-xnu -ErrorAction SilentlyContinue)) { $why = 'ydkd-xnu が終わった'; break }
			$n = Get-SimIngest
			if ($n -ne $lastN) { $lastN = $n; $lastAt = Get-Date }
			$el = ((Get-Date) - $simStart).TotalSeconds
			if ($lastN -gt $base -and ((Get-Date) - $lastAt).TotalSeconds -ge $Quiet) { $why = "取り込みが $Quiet 秒無い"; break }
			if ($el -ge $SimWait) { $why = "$SimWait 秒たった"; break }
		}
		$simEnd = $lastAt
		Write-Host ("iPad: {0}。iOS 側の取り込み {1} 個、最後の取り込みは打ってから {2:N0} 秒" -f $why, ($lastN - $base), ($lastAt - $simStart).TotalSeconds)
	} catch {
		Write-Host "測っている途中で転んだ: $_ ($($_.InvocationInfo.ScriptLineNumber) 行目)"
	}
	Send-In 'Mend' 2
	# ターミナルで bootstatus が動いたままだと「"ターミナル"を終了できなかったため、システム終了できませんでした」で止まる (12-09 の
	# 003429)。先に Ctrl+C で止め、90 秒たっても終わらなければ Return (確かめの窓の既定のボタン) を送ってやり直す
	Send-In 'd1d;d2e;u2e;u1d' 2
	Add-Content -Path $in -Value 'S'
	for ($k = 0; $k -lt 3 -and -not $proc.WaitForExit(90000); $k++) {
		Write-Host "システム終了がまだ終わらない ($($k + 1) 回目)。Return を送って S をやり直す"
		Send-In 'd1c;u1c' 3
		Add-Content -Path $in -Value 'S'
	}
}
$proc.WaitForExit(600000) | Out-Null
}
$con = Join-Path $log.FullName 'console-1.log'
$pl = Join-Path $log.FullName 'play-1.log'
function Read-Shared([string]$p) {
	if (-not (Test-Path $p)) { return @() }
	$fs = [IO.File]::Open($p, 'Open', 'Read', 'ReadWrite'); $sr = New-Object IO.StreamReader($fs, [Text.Encoding]::UTF8)
	$t = $sr.ReadToEnd(); $sr.Close(); $t -split "`r?`n"
}
$simPat = 'simruntime|/Library/Developer/CoreSimulator/'

# まとめ: iOS 側の取り込みの行 (細かい内訳の形。前の形の行も数だけは数える)
$rx = '取り込んだ: (.+?) \((\d+) バイト.*?送る (\d+) ms \(([\d.]+) MB、うちホストの書き ([\d.]+) ms(?:、作る ([\d.]+) ms、ゲストの読み ([\d.]+) ms / (\d+) 回)?\)、順番を待つ (\d+) ms、調べる (\d+) ms(?: \(足す ([\d.]+)、解く ([\d.]+)、索引 ([\d.]+)、表を書く ([\d.]+)、読み戻す ([\d.]+)、消す ([\d.]+)、混ぜる ([\d.]+)\))?'
$rows = foreach ($l in (Read-Shared $pl)) {
	if ($l -notmatch $simPat) { continue }
	$m = [regex]::Match($l, $rx)
	if (-not $m.Success) { continue }
	$g = $m.Groups
	$v = { param($i) if ($g[$i].Success) { [double]$g[$i].Value } else { [double]::NaN } }
	[pscustomobject]@{ f = $g[1].Value; b = [int64]$g[2].Value; send = (& $v 3); hw = (& $v 5); mk = (& $v 6); gr = (& $v 7); gn = (& $v 8);
		wait = (& $v 9); scan = (& $v 10); pAdd = (& $v 11); pDec = (& $v 12); pIdx = (& $v 13); pTab = (& $v 14); pBack = (& $v 15); pDel = (& $v 16); pMrg = (& $v 17) }
}
function Get-Med($rs, [string]$k, [double]$div = 1) { $a = @($rs | ForEach-Object { [double]$_.$k / $div } | Where-Object { -not [double]::IsNaN($_) } | Sort-Object); if ($a.Count -eq 0) { return '-' }; '{0:N1}' -f $a[[int]($a.Count / 2)] }
function Get-Sum($rs, [string]$k, [double]$div = 1) { '{0:N1}' -f (@($rs | ForEach-Object { [double]$_.$k / $div } | Where-Object { -not [double]::IsNaN($_) }) | Measure-Object -Sum).Sum }
$small = @($rows | Where-Object { $_.b -lt 1MB })
$out = New-Object System.Collections.Generic.List[string]
$out.Add("記録 $($log.Name)、YDK_INGEST_TMP=$env:YDK_INGEST_TMP、YDK_INGEST_THREADS=$env:YDK_INGEST_THREADS")
$out.Add("置き場の行: " + ((Read-Shared $pl | Where-Object { $_ -match '取り込みの途中のファイルの置き場' } | Select-Object -First 1) -replace '^ydkd-xnu: ', ''))
$out.Add("iPad: $why。iOS 側の取り込み $($rows.Count) 個 (1 MB 未満 $($small.Count) 個)、合計 $([int](($rows | Measure-Object b -Sum).Sum / 1MB)) MB")
$out.Add("合計 (秒): 送る $(Get-Sum $rows send 1000)、順番を待つ $(Get-Sum $rows wait 1000)、調べる $(Get-Sum $rows scan 1000)。ゲストの読み $(Get-Sum $rows gr 1000)、表を書く $(Get-Sum $rows pTab 1000)、読み戻す $(Get-Sum $rows pBack 1000)")
$out.Add("1 MB 未満の中央 (ms): 送る $(Get-Med $small send) (作る $(Get-Med $small mk)、ゲストの読み $(Get-Med $small gr)、ホストの書き $(Get-Med $small hw))、順番を待つ $(Get-Med $small wait)、調べる $(Get-Med $small scan) (足す $(Get-Med $small pAdd)、解く $(Get-Med $small pDec)、索引 $(Get-Med $small pIdx)、表を書く $(Get-Med $small pTab)、読み戻す $(Get-Med $small pBack)、消す $(Get-Med $small pDel)、混ぜる $(Get-Med $small pMrg))")
$out.Add("全部の中央 (ms): 送る $(Get-Med $rows send)、順番を待つ $(Get-Med $rows wait)、調べる $(Get-Med $rows scan)")
$fails = @(Read-Shared $pl | Where-Object { $_ -match '取り込めない|表だけの形にできない|書いた表を読めない|取り込みを終えられない' })
$out.Add("取り込みの失敗の行: $($fails.Count)")
foreach ($f in ($fails | Select-Object -First 5)) { $out.Add('  ' + $f) }
$ends = @(Read-Shared $con | Where-Object { $_ -match '^ydk_exit: .*(signal (4|5|6|10|11)\b|exit [1-9])' -and $_ -notmatch 'xprotectd|endpointsecurityd|mdworker|mlhostd' } | ForEach-Object { $_ -replace '^ydk_exit: pid \d+ ', '' } | Group-Object | ForEach-Object { "$($_.Count)x $($_.Name)" })
$out.Add("落ち方 (xprotectd、endpointsecurityd、mdworker、mlhostd を除く): " + ($ends -join '、'))
$out | Set-Content -Path (Join-Path $log.FullName 'summary.txt') -Encoding utf8
$out | ForEach-Object { Write-Host $_ }
