# アプリを開く時と閉じる時の待ちを短く測る起動 (internal/todo/decisions-2026-12-04.md の「閉じる時の待ちの正体」「siriactionsd が
# 落ちる訳」「アプリを開く時間」)。
# tools/start-macos.ps1 -Fast -Perf で起こし、リポジトリの .env があればログインし (typing-run.ps1 と同じ)、Dock の 30 秒後に:
#   Spotlight (⌘Space) でターミナル → open -a <-App、既定 Safari> を打つ → Return から窓が出て出そろうまでを測る → ⌘Q から
#   ydk_exit までを測る → これを -Launches 回 (既定 2。1 回目は起動して初めて = 冷たい回、2 回目は温かい回) → システム終了 (S)。
#   Spotlight に直に Safari と打つと「システム設定」が一番上に出た回があったので (20261204-133833)、開くのはターミナルから。
# 開く時間の測り方: Reims の窓を 0.2 秒おきに写し、48 x 30 の格子の点で Return の直前の 1 枚と比べる。変わった点が 25% を
#   超えた時を「窓が出た」(印 w<回>)、その後 5 枚続けて前の 1 枚と変わらなくなった初めを「出そろった」(印 d<回>。印を入れる
#   のは 1 秒後) とする。ターミナルの打った行やカーソルの点滅は数点なので拾わない。前後の画像は o<回>-ref / prewin / win /
#   done.png。途中の区切りはコンソールの記録の行 (プロセスがサンドボックスに入った、GPU の口を開いた) に時刻を付けて
#   open-<回>.txt へ。待ちの中身は入力の項目 K を 0.5 秒おきに (exp/stage3/kchain.py、ktime.py で読む)。
# 終わったら記録のフォルダの summary.txt と画面に出す:
#   開く時間と閉じる時間 (閉じる方の合格の線は -Line 秒未満。コンソールの書き出しの遅れが最大 0.13 秒あるので、線の ±0.2 秒は
#   判定しない)、区間ごとの 1 回あたり (markunit.py)、siriactionsd と BackgroundShortcutRunner の終わり方、Sandbox の代役が
#   ショートカットのデータボールトの一覧を断った相手、比べる回 (-Base。直す前の 20261204-124803 と 123003。いくつでも) の
#   どれにも無い落ち方 (signal 4 / 5 / 6 / 10 / 11 と 0 でない exit。回の長さが違うので回数ではなく「名前 + 終わり方」の種類で
#   比べる。システム終了の時の終わり方は回ごとに揺れる: AirPlayXPCHelper はふだん signal 15 で、123003 と 103633 では exit 1)、
#   入力の数 (台本の外からの入力が混ざっていないかを見る)。
#   pwsh -File exp\stage3\quit-run.ps1 [-App Safari] [-Launches 2] [-Settle 30] [-Open 30] [-Line 1.0] [-Base 20261204-124803,...] [-Trap veh]
#   -BootArgs: XNU の起動の引数に足すもの (例 'ydk_pfkind=Safari' = その名前のプロセスのフォルトを種類ごとに数える)
#   -Settle: Dock が出てから開き始めるまでの秒 (0 ならログインの直後の重い時に開く)。-Open: 窓が出そろうのを待つ上限の秒
# 全部入りの typing-run.ps1 は 5 分かかる。こちらは 3 分ほど
param([string]$App = 'Safari', [int]$Launches = 2, [double]$Open = 30, [double]$Line = 1.0, [int]$Settle = 30,
	[string[]]$Base = @('20261204-124803', '20261204-123003'), [int]$MaxWait = 900, [ValidateSet('debug', 'veh', 'hybrid')][string]$Trap = 'debug',
	[string]$BootArgs = '', [switch]$NoPerf, [ValidateSet('agent', 'keys')][string]$Launch = 'agent')
# -NoPerf: -Perf (YDK_PERF と ydk_pfkind=*) を付けない。窓の秒だけを測る (12-12: 測りの上乗せを見るため。区間の内訳は出ない)
# -Launch agent (12-12 から既定): ホストから開く。YDK_GUEST_RUN=1 で起こし、入力のファイルの項目 R で「open -a <-App>」を頼み、
#   ゲストの ydkclip (tools/guest/ydkclip。12-12 の版を入れておく) が /bin/sh -c で起こす。Spotlight もターミナルも打つ字も使わない。
#   開く時間は ydkclip がコマンドを取った時刻 (記録の run-ack.txt) から測る。-Launch keys は前の形 (⌘Space → Terminal → 打つ → Return
#   から測る。12-12 より前の回と比べる時)。2 つの形の秒はそのままは比べない (起こし方が違う)
$ErrorActionPreference = 'Stop'
# pwsh -File で -Base a,b と渡すとカンマの並びが 1 つの文字列になり、比べが空振りした (20261213-113143)。ここで割る
$Base = @($Base | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
$auto = $false
if (Test-Path '.env') {
	foreach ($l in Get-Content '.env') {
		if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
		elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1]; $auto = $true }
	}
}
Add-Type @"
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class QW {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
}
"@
Add-Type -AssemblyName System.Drawing
# Reims の窓を写す (PrintWindow の PW_RENDERFULLCONTENT)。返した Bitmap は呼んだ側が捨てる。写せなければ $null
function Get-Shot {
	$script:sh = [IntPtr]::Zero
	[QW]::EnumWindows({ param($w, $l) $sb = New-Object System.Text.StringBuilder 256; [void][QW]::GetWindowText($w, $sb, 256); if ($sb.ToString() -match '^Reims vGPU' -and [QW]::IsWindowVisible($w)) { $script:sh = $w }; $true }, [IntPtr]::Zero) | Out-Null
	$h = $script:sh
	if ($h -eq [IntPtr]::Zero) { return $null }
	$r = New-Object QW+RECT; [void][QW]::GetClientRect($h, [ref]$r)
	if ($r.R -le 0 -or $r.B -le 0) { return $null }
	$bmp = New-Object System.Drawing.Bitmap $r.R, $r.B
	$g = [System.Drawing.Graphics]::FromImage($bmp); $dc = $g.GetHdc()
	[void][QW]::PrintWindow($h, $dc, 3)
	$g.ReleaseHdc($dc); $g.Dispose()
	$bmp
}
function Save-Shot($bmp, [string]$name) {
	if (-not $bmp) { Write-Host "写せない ($name)"; return }
	$bmp.Save((Join-Path $log.FullName "$name.png"), [System.Drawing.Imaging.ImageFormat]::Png)
}
function Save-Reims([string]$name) { $b = Get-Shot; Save-Shot $b $name; if ($b) { $b.Dispose() } }
# 画像を 48 x 30 の格子の点 (B、G、R の 3 バイトずつ) にする
$GX = 48; $GY = 30
function Get-Grid($bmp) {
	$rect = New-Object System.Drawing.Rectangle 0, 0, $bmp.Width, $bmp.Height
	$bd = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
	$n = $bd.Stride * $bd.Height
	if (-not $script:px -or $script:px.Length -ne $n) { $script:px = New-Object byte[] $n }
	[System.Runtime.InteropServices.Marshal]::Copy($bd.Scan0, $script:px, 0, $n)
	$st = $bd.Stride; $w = $bmp.Width; $h = $bmp.Height
	$bmp.UnlockBits($bd)
	$px = $script:px; $g = New-Object byte[] ($GX * $GY * 3); $i = 0
	for ($y = 0; $y -lt $GY; $y++) {
		$row = [int][Math]::Floor(($y + 0.5) * $h / $GY) * $st
		for ($x = 0; $x -lt $GX; $x++) {
			$o = $row + [int][Math]::Floor(($x + 0.5) * $w / $GX) * 4
			$g[$i] = $px[$o]; $g[$i + 1] = $px[$o + 1]; $g[$i + 2] = $px[$o + 2]; $i += 3
		}
	}
	, $g
}
# 2 つの格子で変わった点の割合 (3 色の差の合計が 24 を超えた点)。-Row0 と -Col0 からの箱だけを見ることもできる (画面の右下だけ)
function Get-Diff($a, $b, [int]$Row0 = 0, [int]$Col0 = 0) {
	$n = 0; $all = 0
	for ($y = $Row0; $y -lt $GY; $y++) {
		for ($x = $Col0; $x -lt $GX; $x++) {
			$i = ($y * $GX + $x) * 3; $all++
			if (([Math]::Abs($a[$i] - $b[$i]) + [Math]::Abs($a[$i + 1] - $b[$i + 1]) + [Math]::Abs($a[$i + 2] - $b[$i + 2])) -gt 24) { $n++ }
		}
	}
	$n / $all
}
function Get-GridNow { $b = Get-Shot; if (-not $b) { return $null }; $g = Get-Grid $b; $b.Dispose(); , $g }
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
$sa = @('-NoProfile', '-File', (Resolve-Path 'tools\start-macos.ps1').Path, '-Fast', '-Trap', $Trap)
if (-not $NoPerf) { $sa += '-Perf' }
if ($BootArgs) { $sa += @('-BootArgs', "`"$BootArgs`"") }
if ($Launch -eq 'agent') { $env:YDK_GUEST_RUN = '1' } else { Remove-Item Env:YDK_GUEST_RUN -ErrorAction SilentlyContinue }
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
function Test-Con([string]$pat) { (Test-Path $con) -and [bool](Select-String -Path $con -Pattern $pat -Quiet) }
function Send-In([string]$line, [double]$wait = 1) { Add-Content -Path $in -Value $line; Start-Sleep -Milliseconds ([int]($wait * 1000)) }
# コンソールの記録を今の終わりから読む口。読みかけの行 (改行の前で切れた分) は次の読みに回す
function Open-Con {
	$fs = [System.IO.File]::Open($con, 'Open', 'Read', 'ReadWrite'); [void]$fs.Seek(0, 'End')
	@{ fs = $fs; rd = (New-Object System.IO.StreamReader($fs, [System.Text.Encoding]::UTF8)); buf = '' }
}
function Read-Con($c) {
	$c.buf += $c.rd.ReadToEnd()
	$out = New-Object System.Collections.Generic.List[string]
	while (($nl = $c.buf.IndexOf("`n")) -ge 0) { $out.Add($c.buf.Substring(0, $nl).TrimEnd("`r")); $c.buf = $c.buf.Substring($nl + 1) }
	, $out
}
function Close-Con($c) { $c.rd.Dispose(); $c.fs.Dispose() }
# ydkclip がコマンドを取った時刻 (ydkd-xnu が run-ack.txt に書く「番号 FILETIME」)。番号 $Id の行が $Wait 秒のうちに出なければ $null
$ack = Join-Path $log.FullName 'run-ack.txt'
function Wait-Ack([int]$Id, [double]$Wait) {
	$w0 = Get-Date
	while (((Get-Date) - $w0).TotalSeconds -lt $Wait) {
		if (Test-Path $ack) {
			foreach ($l in (Get-Content $ack -ErrorAction SilentlyContinue)) {
				if ($l -match "^$Id (\d+)$") { return [DateTime]::FromFileTimeUtc([long]$Matches[1]).ToLocalTime() }
			}
		}
		Start-Sleep -Milliseconds 10
	}
	$null
}

# 開く: open -a を打ち、Return から「窓が出た」「出そろった」までの秒。Return の直前に印 o<回>
function Measure-Open([int]$n) {
	$r = @{ n = $n; win = $null; done = $null; proc = $null; gpu = $null; why = '' }
	if ($Launch -eq 'keys') { Send-In ('topen -a ' + $App) 1.0 }
	$refB = Get-Shot
	if (-not $refB) { $r.why = 'Reims の窓が写せない'; return $r }
	$ref = Get-Grid $refB; Save-Shot $refB "o$n-ref"; $refB.Dispose()
	$c = Open-Con; $tl = New-Object System.Collections.Generic.List[string]
	Send-In "Mo$n" 0.3
	if ($Launch -eq 'keys') {
		$e0 = Get-Date
		Add-Content -Path $in -Value 'd1c;u1c'
	} else {
		# 頼んだのは $n 番目のコマンド (R はこの台本だけが送る)。ydkclip は 0.1 秒おきに聞きに来る
		Add-Content -Path $in -Value ('Ropen -a ' + $App)
		$e0 = Wait-Ack $n 5
		if (-not $e0) { Close-Con $c; $r.why = 'ydkclip が 5 秒でコマンドを取らない'; return $r }
	}
	$prev = $ref; $prevB = $null; $still = 0; $stillAt = 0.0; $next = 0.0
	$winB = $null; $prewinB = $null; $doneB = $null
	$pApp = [regex]::Escape($App)
	# コンソールは 20 ms おきに読み (行の時刻の粗さ)、0.2 秒おきに K を頼んで窓を写す。PNG に書くのは測り終わってから
	# (書く間に回りが 0.8 秒延びた。20261204-145054)
	while ((($el = ((Get-Date) - $e0).TotalSeconds)) -lt $Open) {
		foreach ($ln in (Read-Con $c)) {
			$tl.Add(('{0,6:N2} {1}' -f $el, $ln))
			if (-not $r.proc -and $ln -match "container set \(apply\): by \d+ $pApp,") { $r.proc = $el; Add-Content -Path $in -Value "Mp$n" }
			if (-not $r.gpu -and $ln -match "RGFX: newUserClient .* from $pApp\[") { $r.gpu = $el }
		}
		if ($el -lt $next) { Start-Sleep -Milliseconds 20; continue }
		$next = [Math]::Max($next + 0.2, $el)
		Add-Content -Path $in -Value "K$App"
		$b = Get-Shot
		if ($b) {
			$ts = ((Get-Date) - $e0).TotalSeconds
			$g = Get-Grid $b
			$keep = $false
			if (-not $r.win -and (Get-Diff $g $ref) -ge 0.25) {
				$r.win = $ts; Add-Content -Path $in -Value "Mw$n"
				$winB = $b; $prewinB = $prevB; $prevB = $null; $keep = $true
			} elseif ($r.win) {
				if ((Get-Diff $g $prev) -lt 0.003) {
					if ($still -eq 0) { $stillAt = $ts }
					if (++$still -ge 5) { $r.done = $stillAt; Add-Content -Path $in -Value "Md$n"; $doneB = $b; $keep = $true }
				} else { $still = 0 }
			}
			$prev = $g
			if ($prevB) { $prevB.Dispose() }
			$prevB = if ($keep) { $null } else { $b }
		}
		if ($r.done) { break }
	}
	foreach ($s in @(@($winB, 'win'), @($prewinB, 'prewin'), @($doneB, 'done'), @($(if (-not $r.done) { $prevB }), 'last'))) {
		if ($s[0]) { Save-Shot $s[0] "o$n-$($s[1])" }
	}
	foreach ($x in $winB, $prewinB, $doneB, $prevB) { if ($x) { $x.Dispose() } }
	Start-Sleep -Milliseconds 300
	foreach ($ln in (Read-Con $c)) { $tl.Add(('{0,6:N2} {1}' -f ((Get-Date) - $e0).TotalSeconds, $ln)) }
	Close-Con $c
	$tl | Set-Content (Join-Path $log.FullName "open-$n.txt")
	if (-not $r.win) { $r.why = "$Open 秒で窓が出ない" } elseif (-not $r.done) { $r.why = "$Open 秒で出そろわない" }
	$f = { param($v) if ($null -ne $v) { '{0:N2}' -f $v } else { '-' } }
	Write-Host ("{0} を開く ({1} 回目): プロセス {2} 秒、GPU の口 {3} 秒、窓 {4} 秒、出そろう {5} 秒 {6}" -f $App, $n, (& $f $r.proc), (& $f $r.gpu), (& $f $r.win), (& $f $r.done), $r.why)
	$r
}
# 閉じる: ⌘Q から ydk_exit までの秒。その間のコンソールの行を時刻つきで quit-<回>.txt へ。待ちが続く時だけ 1.5 秒と 2.5 秒で
# スレッドの居場所 (K) を取り、窓を写す。印は q<回>a 〜 q<回>b
function Measure-Quit([int]$n) {
	$r = @{ n = $n; gone = $false; qs = $null }
	Send-In "Mq$($n)a" 0.5
	$c = Open-Con; $tl = New-Object System.Collections.Generic.List[string]
	$k1 = $false; $k2 = $false
	$q0 = Get-Date
	Add-Content -Path $in -Value 'de05b;d10;u10;ue05b'
	while (((Get-Date) - $q0).TotalSeconds -lt 30) {
		$lines = Read-Con $c
		$el = ((Get-Date) - $q0).TotalSeconds
		foreach ($ln in $lines) {
			$tl.Add(('{0,6:N2} {1}' -f $el, $ln))
			if (-not $r.gone -and $ln -match "ydk_exit: pid \d+ $([regex]::Escape($App)) ") { $r.gone = $true; $r.qs = $el }
		}
		if ($r.gone) { break }
		if ($el -ge 1.5 -and -not $k1) { $k1 = $true; Add-Content -Path $in -Value "K$App"; Save-Reims "quit-$n" }
		if ($el -ge 2.5 -and -not $k2) { $k2 = $true; Add-Content -Path $in -Value "K$App" }
		Start-Sleep -Milliseconds 25
	}
	Close-Con $c
	$tl | Set-Content (Join-Path $log.FullName "quit-$n.txt")
	Send-In "Mq$($n)b" 1
	Write-Host ("{0} を閉じる ({1} 回目): {2}" -f $App, $n, $(if ($r.gone) { '⌘Q から終わるまで {0:N2} 秒' -f $r.qs } else { '30 秒で ydk_exit が出ない' }))
	$r
}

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
$opens = @(); $quits = @()
if ($dock) {
	Write-Host ("Dock {0:N0} 秒。$Settle 秒待ってから $App を開く" -f $dock)
	Start-Sleep $Settle
	Send-In 'Mstart' 2
	# 測っている途中で台本が転んでも、システム終了は頼む (macOS を動かしたままにしない)
	try {
		# Spotlight (⌘Space) でターミナル。Dock の印 (Dock のプロセスが起きた) の直後はデスクトップがまだ描かれておらず、⌘Space
		# も打った字も捨てられる (20261204-150143、150425: -Settle 0 でターミナルが開かなかった)。ログイン直後は画面が自分で
		# 変わるので画面の差では見ず、Return の後 15 秒のうちにコンソールにターミナルの GPU の口の行が出なければ、Escape を
		# 押してやり直す (6 回まで)。ターミナルの窓は 1280x800 では右下に出るので、右下の箱の点の半分が変わった時を「出た」とする
		$try = 0; $termGpu = $null; $term = $null; $s0 = Get-Date; $spot = $null
		$row0 = [int]($GY * 0.82); $col0 = [int]($GX * 0.82)
		if ($Launch -eq 'agent') {
			# ydkclip が初めて聞きに来た印 (番号 0)。ログインで起きる LaunchAgent なので、Dock の後はふつう来ている
			$ready = Wait-Ack 0 60
			if (-not $ready) { throw 'ydkclip が 60 秒で聞きに来ない (12-12 の版の ydkclip が入っていない?)' }
			Write-Host "ydkclip が聞きに来た ($($ready.ToString('HH:mm:ss.fff')))"
		}
		while ($Launch -eq 'keys' -and -not $termGpu -and $try -lt 6) {
			$try++
			if ($try -gt 1) { Send-In 'd01;u01' 0.5 }
			$spot = ((Get-Date) - $s0).TotalSeconds
			Send-In 'de05b;d39;u39;ue05b' 1.5
			Send-In 'tTerminal' 1.5
			$tref = Get-GridNow
			$c = Open-Con
			Send-In "Mt$try" 0.2
			$t1 = Get-Date
			Add-Content -Path $in -Value 'd1c;u1c'
			while ((($el = ((Get-Date) - $t1).TotalSeconds)) -lt 15) {
				foreach ($ln in (Read-Con $c)) { if (-not $termGpu -and $ln -match 'RGFX: newUserClient .* from Terminal\[') { $termGpu = $el } }
				# 窓は GPU の口の後だけ見る (その前の変わりは Spotlight の結果の一覧。150704 で 0.18 秒と出た)
				if ($tref -and $termGpu -and -not $term) { $g = Get-GridNow; if ($g -and (Get-Diff $g $tref $row0 $col0) -ge 0.5) { $term = ((Get-Date) - $t1).TotalSeconds } }
				if ($termGpu -and ($term -or $el -gt $termGpu + 5)) { break }
				Start-Sleep -Milliseconds 50
			}
			Close-Con $c
		}
		if ($Launch -eq 'keys') {
			Send-In 'Mtw' 0.2
			$f2 = { param($v) if ($null -ne $v) { '{0:N2} 秒' -f $v } else { '出ない' } }
			Write-Host ("ターミナル: {0} 回目の ⌘Space (初めの ⌘Space から {1:N1} 秒後) で開いた。Return から GPU の口 {2}、窓 {3}" -f $try, $spot, (& $f2 $termGpu), (& $f2 $term))
			Save-Reims 'term'
			if (-not $termGpu) { throw 'ターミナルが開かない' }
			# シェルの入力待ちまで (打った字は端末が貯めるので短くてよい)
			Start-Sleep ([Math]::Min(10, [Math]::Max(3, $Settle)))
		}
		for ($n = 1; $n -le $Launches; $n++) {
			$o = Measure-Open $n; $opens += $o
			if (-not $o.win) { break }
			Start-Sleep 2
			$q = Measure-Quit $n; $quits += $q
			if (-not $q.gone) { break }
			Start-Sleep 5
		}
		Save-Reims 'after'
	} catch {
		Write-Host "測っている途中で転んだ: $_ ($($_.InvocationInfo.ScriptLineNumber) 行目)"
	}
	Send-In 'Mend' 2
	Add-Content -Path $in -Value 'S'
}
$proc.WaitForExit(600000) | Out-Null

# まとめ
function Get-Ends([string]$f) {
	# 「名前 終わり方」ごとの回数。0 でない exit と signal
	$h = @{}
	foreach ($m in (Select-String -Path $f -Pattern 'ydk_exit: pid \d+ (.+?) (signal \d+|exit \d+)\s*$')) {
		$e = $m.Matches[0].Groups[2].Value
		if ($e -eq 'exit 0') { continue }
		$k = $m.Matches[0].Groups[1].Value + ' ' + $e
		$h[$k] = 1 + [int]$h[$k]
	}
	$h
}
$pl = Join-Path $log.FullName 'play-1.log'
$fmt = { param($v) if ($null -ne $v) { '{0:N2} 秒' -f $v } else { '-' } }
$out = New-Object System.Collections.Generic.List[string]
$out.Add("記録: $($log.FullName) (アプリ $App、閉じる方の合格の線 $Line 秒、比べる回 $($Base -join '、'))")
$out.Add($(if ($Launch -eq 'agent') { '0. 開く (ホストから。ydkclip がコマンドを取った時から。1 回目は起動して初めて):' } else { '0. 開く (Return から。1 回目は起動して初めて):' }))
if ($dock -and $Launch -eq 'keys') {
	$out.Add(("   Dock の印から {0} 秒 + 2 秒後に初めの ⌘Space。ターミナルは {1} 回目の ⌘Space ({2:N1} 秒後) で開いた。Return から GPU の口 {3}、窓 {4}" -f $Settle, $try,
		$spot, (& $fmt $termGpu), (& $fmt $term)))
}
if (-not $opens) { $out.Add('   測っていない') }
foreach ($o in $opens) {
	$out.Add(("   {0} 回目: プロセス {1}、GPU の口 {2}、窓が出る {3}、出そろう {4}{5}" -f $o.n, (& $fmt $o.proc), (& $fmt $o.gpu), (& $fmt $o.win), (& $fmt $o.done), $(if ($o.why) { " ($($o.why))" })))
}
$q1 = $quits | Select-Object -First 1
$gone = [bool]($q1 -and $q1.gone); $qs = if ($gone) { $q1.qs } else { $null }
$verdict = if (-not $dock) { '無効な回 (デスクトップに来ない)' }
	elseif (-not $q1) { "無効な回 ($App の窓が出ない。o1-ref.png と o1-last.png を見る)" }
	elseif (-not $gone) { "無効な回 ($App の ydk_exit が 30 秒で出ない)" }
	elseif ($qs -lt $Line - 0.2) { '合格' } elseif ($qs -gt $Line + 0.2) { '不合格' } else { '線の近く (判定しない。もう 1 回)' }
$out.Add(('1. ⌘Q から終わるまで: {0} → {1}{2}' -f (& $fmt $qs), $verdict, $(if ($quits.Count -gt 1) { '。2 回目から: ' + (($quits | Select-Object -Skip 1 | ForEach-Object { & $fmt $_.qs }) -join '、') })))
$ends = Get-Ends $con
$sc = @($ends.Keys | Where-Object { $_ -match '^(siriactionsd|BackgroundShortcutRunner) ' } | Sort-Object | ForEach-Object { "$($ends[$_]) 回 $_" })
$scAll = @(Select-String -Path $con -Pattern 'ydk_exit: pid \d+ (siriactionsd|BackgroundShortcutRunner) ').Count
$out.Add("2. siriactionsd と BackgroundShortcutRunner の終わり方 (全部で $scAll 回、うち exit 0 でないもの): $(if ($sc) { $sc -join '、' } else { '無い' })")
$out.Add("   siriactionsd の exit 1: $([int]$ends['siriactionsd exit 1']) 回 (合格は 0 回。直す前は 17 回)")
$dv = @(Select-String -Path $con -Pattern 'ydk_sbx: ショートカットのデータボールトの一覧を断った: \d+ (\S+) (\S+)' | ForEach-Object { $_.Matches[0].Groups[1].Value + ' ' + $_.Matches[0].Groups[2].Value })
$dvg = @($dv | Group-Object | Sort-Object Name)
$dvBad = @($dvg | Where-Object { $_.Name -notmatch '^(siriactionsd|BackgroundShortcutRunner) ' })
$dvSiri = @($dvg | Where-Object { $_.Name -match '^siriactionsd ' })
$out.Add("3. ショートカットのデータボールトの一覧を断った: $($dv.Count) 行 → $(if ($dv.Count -eq 0) { '0 行 (直しの道を通っていない。確かめにならない)' } elseif ($dvBad) { '不合格 (ほかの相手を断った)' } elseif (-not $dvSiri) { 'siriactionsd の行が無い (確かめにならない)' } else { '合格 (siriactionsd と BackgroundShortcutRunner だけ)' })")
foreach ($g in $dvg) { $out.Add("   $($g.Count) 回 $($g.Name)") }
$wide = @(Select-String -Path $con -Pattern 'ydk_sbx: データボールトの一覧を断った').Count
if ($wide) { $out.Add("   注意: 広い形の行 (データボールトの一覧を断った) が $wide 行ある。xnu.dylib が古い") }
$bcon = @($Base | ForEach-Object { Join-Path 'build\logs\daily' (Join-Path $_ 'console-1.log') } | Where-Object { Test-Path $_ })
$crash = { param($k) $k -match ' signal (4|5|6|10|11)$' -or $k -match ' exit \d+$' }
if ($bcon) {
	# 回数は 1 つ目の比べる回のもの。2 つ目からは「種類があるか」だけに使う (回数 0 で足す)
	$bends = Get-Ends $bcon[0]
	foreach ($f in @($bcon | Select-Object -Skip 1)) { foreach ($k in (Get-Ends $f).Keys) { if (-not $bends.ContainsKey($k)) { $bends[$k] = 0 } } }
	# ⌘Q の時に WebKit の子が親の口が切れて exit(1) するのは前からある形 (GPU は比べる回にある。WebContent は開いてすぐ閉じる
	# と出る。同じ呼び出しの鎖。20261204-145054)
	foreach ($k in @('com.apple.WebKit.WebContent exit 1')) { if (-not $bends.ContainsKey($k)) { $bends[$k] = 0 } }
	$new = @($ends.Keys | Where-Object { (& $crash $_) -and -not $bends.ContainsKey($_) } | Sort-Object)
	$out.Add("4. 比べる回に無い落ち方 (signal 4 / 5 / 6 / 10 / 11 と 0 でない exit): $(if ($new) { '' } else { '無い → 合格' })")
	foreach ($k in $new) { $out.Add("   $($ends[$k]) 回 $k") }
	$out.Add('   前からある落ち方の回数 (この回 / 比べる回。回の長さが違う):')
	foreach ($k in @($ends.Keys | Where-Object { (& $crash $_) -and $bends.ContainsKey($_) } | Sort-Object { - $ends[$_] })) { $out.Add("   $($ends[$k]) / $($bends[$k]) $k") }
} else {
	$out.Add("4. 比べる回 ($($Base -join '、')) の記録が無い。この回の落ち方:")
	foreach ($k in @($ends.Keys | Where-Object { & $crash $_ } | Sort-Object { - $ends[$_] })) { $out.Add("   $($ends[$k]) 回 $k") }
}
# 全体が止まったか: ydkd-xnu の終了コード (11 = ゲストが電源を切った) と、ydkproc が消えて止めた行。あわせて、止めた /
# 終わらせたスレッドの途中だったフォルトの知らせを飲んだ行と、例外を Windows に返した行の数 (decisions-2026-12-04.md の
# 「全体が止まる落ち方」。返した行があって止まっていなければ、そのプロセスは消す途中だった)
$lastLine = Get-Content $con -Tail 1 -Encoding oem -ErrorAction SilentlyContinue
$exitCode = if ("$lastLine" -match '終了コード (\d+)') { [int]$Matches[1] } else { -1 }
# ランチャーを通る起動 (12-05 から) では、終了コードの行は launcher.txt の「ydkd-xnu が終わった: 終了コード 11」
if ($exitCode -lt 0) { $lt = Select-String -Path (Join-Path $log.FullName 'launcher.txt') -Pattern '終わった: 終了コード (-?\d+)' -ErrorAction SilentlyContinue | Select-Object -Last 1; if ($lt) { $exitCode = [int]$lt.Matches[0].Groups[1].Value } }
$stopped = if (Test-Path $pl) { @(Select-String -Path $pl -Pattern 'ので止める|カーネルの頼みなしに終わった').Count } else { 0 }
$ate = if (Test-Path $pl) { @(Select-String -Path $pl -Pattern '知らせを飲んだ').Count } else { 0 }
$ret = if (Test-Path $pl) { @(Select-String -Path $pl -Pattern '例外を Windows に返す').Count } else { 0 }
$out.Add("4b. 全体が止まったか: 終了コード $exitCode、ydkproc が消えて止めた行 $stopped → $(if ($exitCode -eq 11 -and $stopped -eq 0) { '合格 (ゲストが電源を切って終わった)' } else { '不合格 (全体が止まった)' })。途中だったフォルトの知らせを飲んだ $ate 行、例外を Windows に返した $ret 行")
$out.Add('5. 入力の数 (台本: ログインのクリック 1 回、キーはログイン + ⌘Space + 名前 + Return + open の行 + ⌘Q) と印:')
if (Test-Path $pl) { foreach ($m in (Select-String -Path $pl -Pattern 'perf-mark \S+: 起動から|入力: (キー|ポインタ) ')) { $out.Add('   ' + ($m.Line -replace '、度数.*$', '')) } }
$out.Add('6. 区間ごとの 1 回あたり (exp/stage3/markunit.py。o = Return、p = プロセスがサンドボックスに入った、w = 窓が出た、d = 出そろった印 (出そろって 1 秒後)、q = ⌘Q、t<回> = ターミナルの Return、tw = ターミナルが開いた):')
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
if (Test-Path $pl) { foreach ($l in @(python -I -X utf8 exp\stage3\markunit.py $pl 2>&1)) { $out.Add("   $l") } }
$out | Set-Content (Join-Path $log.FullName 'summary.txt') -Encoding utf8
$out
