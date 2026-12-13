# ログアウトの後に loginwindow が起き直すかを見る起動 (todo の lwexec、パッチ 0044)。
# tools/start-macos.ps1 -Fast で起こし、リポジトリの .env でログインし (quit-run.ps1 と同じ)、Dock の -Settle 秒後に:
#   ⌥⇧⌘Q (確かめなしのログアウト) → 新しい loginwindow を待つ → もう一度ログイン → これを -Rounds 回 → システム終了 (S)。
# 印 (12-13 の 181937 で手で回して確かめた形):
#   - 「ydk_amfi: <pid> <名前> exec」はファイルごとに初めての exec でしか出ない。初めのログインの Dock にだけ使う
#   - 新しい loginwindow: 「requested by: loginwindow (<pid>)」と「from loginwindow[<pid>]」に前に無い pid が出た時
#   - もう一度ログインできたか: YDK_GUEST_RUN=1 で起こし、新しい loginwindow が出た後に入力の項目 R (true) を頼み、ゲストの
#     ydkclip (ログインで起きる LaunchAgent。quit-run.ps1 と同じ 12-12 の版) が取った印 (run-ack.txt の番号) が出た時。
#     R は ydkclip が取るまで ydkd-xnu の列で待つ。ログアウトの前に頼むと前のセッションの ydkclip が取るので、頼むのは後
#   - S は起動の途中 (ログインの画面が出る前) に送ると捨てられる (181937)。送るのはデスクトップに来た後か、ログインの画面で
# 見るもの (summary.txt と画面):
#   - 「load_machfile of loginwindow failed」(パッチ 0043 の行。直す前は毎回出た) の数
#   - 「invalid initial page」(cs_debug=1 の行。照らしの合わない頭のページ) の名前ごとの数
#   - 「matches a validated resident page」(パッチ 0044 が受け入れた行。cs_debug の時は全部、無ければ最初の 16 回) の名前ごとの数
#   - ログアウトのたびに、新しい loginwindow が立ったか、もう一度ログインできたか
#   pwsh -File exp\stage3\logout-run.ps1 [-Rounds 2] [-Settle 20] [-BootArgs 'cs_debug=1']
param([int]$Rounds = 2, [int]$Settle = 20, [int]$MaxWait = 900, [string]$BootArgs = 'cs_debug=1')
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
if (-not (Test-Path '.env')) { throw '.env (user= と pass=) が無いとログインできない' }
foreach ($l in Get-Content '.env') {
	if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
	elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1] }
}
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
$sa = @('-NoProfile', '-File', (Resolve-Path 'tools\start-macos.ps1').Path, '-Fast')
if ($BootArgs) { $sa += @('-BootArgs', "`"$BootArgs`"") }
$env:YDK_GUEST_RUN = '1'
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
Write-Host "ydkd-xnu $($t0.ToString('HH:mm:ss'))、記録 $($log.FullName)"
function Send-In([string]$line, [double]$wait = 1) { Add-Content -Path $in -Value $line; Start-Sleep -Milliseconds ([int]($wait * 1000)) }
function Count-Con([string]$pat) { if (Test-Path $con) { @(Select-String -Path $con -Pattern $pat).Count } else { 0 } }
$el = { ((Get-Date) - $t0).TotalSeconds }
# 記録に出た loginwindow の pid (重なりなし)
function Get-LwPids {
	if (-not (Test-Path $con)) { return @() }
	@(Select-String -Path $con -Pattern 'loginwindow \((\d+)\)|from loginwindow\[(\d+)\]' | ForEach-Object {
		$g = $_.Matches[0].Groups; if ($g[1].Success) { $g[1].Value } else { $g[2].Value } } | Sort-Object -Unique)
}
# ydkclip が番号 $Id のコマンドを取ったか (run-ack.txt の「番号 FILETIME」)
$ack = Join-Path $log.FullName 'run-ack.txt'
function Test-Ack([int]$Id) { (Test-Path $ack) -and [bool](Select-String -Path $ack -Pattern "^$Id \d+$" -Quiet) }
$runN = 0

function Send-Login { foreach ($l in 'm640,716;c', 'P', 'd1c;u1c') { Send-In $l 2 } }
# 初めのログイン: ログインの画面 (初めの「requested by: loginwindow」) から 15 秒後にクリックとパスワード、60 秒後にもう 1 回。
# Dock の初めての exec の印が出たら来た。来なければ $null
function Wait-FirstDesktop([double]$limit) {
	$lwAt = $null; $sent = 0
	while ((& $el) -lt $limit) {
		Start-Sleep 2
		if (-not (Get-Process ydkd-xnu -ErrorAction SilentlyContinue)) { return $null }
		$now = & $el
		if (-not $lwAt -and (Count-Con 'requested by: loginwindow') -gt 0) { $lwAt = $now }
		if ($lwAt -and (($sent -eq 0 -and $now -ge $lwAt + 15) -or ($sent -eq 1 -and $now -ge $lwAt + 60))) { Send-Login; $sent++ }
		if ((Count-Con 'ydk_amfi: \d+ Dock ') -gt 0) { return $now }
	}
	$null
}

$res = New-Object System.Collections.Generic.List[object]
$dock = Wait-FirstDesktop $MaxWait
if ($dock) {
	Write-Host ("Dock {0:N0} 秒" -f $dock)
	try {
		for ($n = 1; $n -le $Rounds; $n++) {
			$r = [ordered]@{ n = $n; lw = $null; lwpid = $null; fail = $null; dock = $null }
			Start-Sleep $Settle
			$pids0 = Get-LwPids
			$fail0 = Count-Con 'load_machfile of loginwindow failed'
			Send-In "Mlo$n" 0.5
			$l0 = & $el
			# ⌥⇧⌘Q: 確かめの窓を出さずにログアウト
			Send-In 'de05b;d2a;d38;d10;u10;u38;u2a;ue05b' 1
			# 新しい loginwindow (前に無い pid) か、exec の失敗の繰り返しを待つ (90 秒)
			while ((& $el) - $l0 -lt 90) {
				Start-Sleep 1
				$newp = @(Get-LwPids | Where-Object { $pids0 -notcontains $_ })
				if ($newp) { $r.lw = (& $el) - $l0; $r.lwpid = $newp -join ','; break }
				if ((Count-Con 'load_machfile of loginwindow failed') -gt $fail0 + 2) { break }
			}
			$r.fail = (Count-Con 'load_machfile of loginwindow failed') - $fail0
			Write-Host ("ログアウト {0} 回目: 新しい loginwindow {1}、exec の失敗 {2} 回" -f $n, $(if ($r.lw) { '{0:N1} 秒後 (pid {1})' -f $r.lw, $r.lwpid } else { '無し' }), $r.fail)
			if (-not $r.lw) { $res.Add($r); break }
			# ログインの画面が描かれるまで待ってからログインし、ydkclip に R を頼む (取られたらログインできた)。60 秒で取られなければもう 1 回
			Start-Sleep 15
			Send-In "Mli$n" 0.5
			Send-Login
			$runN++
			Send-In 'Rtrue' 0.5
			$i0 = & $el; $again = $false
			while ((& $el) - $i0 -lt 180) {
				Start-Sleep 1
				if (Test-Ack $runN) { $r.dock = (& $el) - $l0; break }
				if (-not $again -and (& $el) - $i0 -ge 60) { Send-Login; $again = $true }
			}
			Write-Host ("  もう一度ログイン: {0}" -f $(if ($r.dock) { 'ログアウトから {0:N1} 秒で ydkclip が R を取った' -f $r.dock } else { '180 秒で ydkclip が R を取らない' }))
			$res.Add($r)
			if (-not $r.dock) { break }
		}
	} catch {
		Write-Host "途中で転んだ: $_ ($($_.InvocationInfo.ScriptLineNumber) 行目)"
	}
	Send-In 'Mend' 2
	Add-Content -Path $in -Value 'S'
} else {
	Write-Host "$MaxWait 秒でデスクトップに来ない"
}
$proc.WaitForExit(600000) | Out-Null
if (-not $proc.HasExited) { Write-Host 'システム終了を頼んで 10 分たっても start-macos.ps1 が終わらない (止めずに残す)' }

$out = New-Object System.Collections.Generic.List[string]
$out.Add("記録: $($log.FullName) (起動の引数に足したもの: $BootArgs)")
$out.Add(("1. 初めのデスクトップ: {0}" -f $(if ($dock) { 'Dock {0:N0} 秒' -f $dock } else { '来ない' })))
foreach ($r in $res) {
	$out.Add(("2. ログアウト {0} 回目: 新しい loginwindow {1}、exec の失敗 {2} 回、もう一度ログインして ydkclip が R を取った {3}" -f $r.n,
		$(if ($r.lw) { '{0:N1} 秒後 (pid {1})' -f $r.lw, $r.lwpid } else { '無し' }), $r.fail, $(if ($r.dock) { '{0:N1} 秒後' -f $r.dock } else { '無し' })))
}
$ok = $res.Count -eq $Rounds -and -not @($res | Where-Object { -not $_.dock -or $_.fail -gt 0 })
$out.Add("   → $(if ($ok) { '合格 (どのログアウトでも loginwindow が起き直し、もう一度ログインできた)' } else { '不合格か、途中まで' })")
$out.Add("3. load_machfile の失敗 (パッチ 0043 の行): $(Count-Con 'exec: pid \d+: load_machfile of') 行")
foreach ($g in @(Select-String -Path $con -Pattern 'load_machfile of (\S+) failed: load_return (\d+)' | ForEach-Object { "$($_.Matches[0].Groups[1].Value) load_return $($_.Matches[0].Groups[2].Value)" } | Group-Object | Sort-Object Count -Descending)) { $out.Add("   $($g.Count) 回 $($g.Name)") }
$out.Add("4. 照らしの合わない頭のページ (cs_debug の invalid initial page): $(Count-Con 'invalid initial page') 行")
foreach ($g in @(Select-String -Path $con -Pattern 'CODE SIGNING: (\S+?)\[\d+\]: invalid initial page at offset (\d+)' | ForEach-Object { "$($_.Matches[0].Groups[1].Value) +$($_.Matches[0].Groups[2].Value)" } | Group-Object | Sort-Object Count -Descending)) { $out.Add("   $($g.Count) 回 $($g.Name)") }
$out.Add("5. パッチ 0044 が受け入れた頭のページ (cs_debug の時は全部、無ければ最初の 16 回): $(Count-Con 'matches a validated resident page') 行")
foreach ($g in @(Select-String -Path $con -Pattern 'ydk: (\S+?)\[\d+\]: initial page at offset (\d+) matches' | ForEach-Object { "$($_.Matches[0].Groups[1].Value) +$($_.Matches[0].Groups[2].Value)" } | Group-Object | Sort-Object Count -Descending)) { $out.Add("   $($g.Count) 回 $($g.Name)") }
$crash = @(Select-String -Path $con -Pattern 'ydk_exit: pid \d+ (.+?) (signal (4|5|6|10|11))\s*$' | ForEach-Object { "$($_.Matches[0].Groups[1].Value) $($_.Matches[0].Groups[2].Value)" } | Group-Object | Sort-Object Count -Descending)
$out.Add("6. signal 4 / 5 / 6 / 10 / 11 で落ちたプロセス: $(($crash | Measure-Object Count -Sum).Sum) 回")
foreach ($g in $crash) { $out.Add("   $($g.Count) 回 $($g.Name)") }
$npanic = Count-Con 'panic\('
$out.Add("7. panic の行: $npanic")
$out | Set-Content (Join-Path $log.FullName 'summary.txt') -Encoding utf8
$out
