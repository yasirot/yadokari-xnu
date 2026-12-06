# 打つ時の引っかかりを区間ごとに分ける起動 (internal/todo/decisions-2026-12-04.md の「打つ時の引っかかり」)。
# tools/start-macos.ps1 -Fast -Perf で起こし、リポジトリの .env があればログインし (bootbench.ps1 と同じ)、Dock の後に:
#   ターミナル (Spotlight で開く) で 30 字 → Safari (ターミナルの open -a) の検索欄 (⌘L) で 30 字 → 同じ所で -Text2 (候補が出る語、
#   既定 impress。打ち終わりの後で窓を写す) → もう 1 語 (-Text3、既定 apple) → Reims の窓を最大にして
#   Safari でもう 30 字。1 字ずつ -Gap ms 空けて打つ (入力の項目 T)。区間の前後に印 (入力の項目 M) を入れ、ydkd-xnu が
#   perf-snap と Reims の数と pacing の行。打ち終わりにも印 (<区間>T) を入れ、pacing を打っている間だけにする。 (前の印からの 1 秒あたりの present、GPU の時間、CPU の時間) を出す
#   pwsh -File exp\stage3\typing-run.ps1 [-Gap 150] [-Text 'the quick brown fox jumps over'] [-Trap veh]
# 入力のファイル (input.txt) は hostinput に直に入るので、窓のモードにも Win キーのフックにも依らない
param([int]$Gap = 150, [string]$Text = 'the quick brown fox jumps over', [int]$MaxWait = 900,
	[ValidateSet('debug', 'veh')][string]$Trap = 'debug', [string]$Text2 = 'impress', [string]$Text3 = 'apple', [string]$Url = 'watch.impress.co.jp', [string]$BootArgs = '', [switch]$NavMarks, [switch]$NoClipboard)
$ErrorActionPreference = 'Stop'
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
public static class TW {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
}
"@
function Set-ReimsMax {
	$script:rh = [IntPtr]::Zero
	[TW]::EnumWindows({ param($h, $l) $sb = New-Object System.Text.StringBuilder 256; [void][TW]::GetWindowText($h, $sb, 256); if ($sb.ToString() -match '^Reims vGPU' -and [TW]::IsWindowVisible($h)) { $script:rh = $h }; $true }, [IntPtr]::Zero) | Out-Null
	if ($script:rh -ne [IntPtr]::Zero) { [void][TW]::ShowWindow($script:rh, 3); 'Reims の窓を最大にした' } else { 'Reims の窓が無い' }
}
# Reims の窓を画像に写す (候補が出ているかを後で見る。PrintWindow の PW_RENDERFULLCONTENT)
Add-Type -AssemblyName System.Drawing
function Save-Reims([string]$name) {
	$h = [IntPtr]::Zero
	[TW]::EnumWindows({ param($w, $l) $sb = New-Object System.Text.StringBuilder 256; [void][TW]::GetWindowText($w, $sb, 256); if ($sb.ToString() -match '^Reims vGPU' -and [TW]::IsWindowVisible($w)) { $script:sh = $w }; $true }, [IntPtr]::Zero) | Out-Null
	$h = $script:sh
	if (-not $h -or $h -eq [IntPtr]::Zero) { Write-Host "写せない ($name): Reims の窓が無い"; return }
	$r = New-Object TW+RECT; [void][TW]::GetClientRect($h, [ref]$r)
	if ($r.R -le 0 -or $r.B -le 0) { Write-Host "写せない ($name): 窓の大きさが $($r.R) x $($r.B)"; return }
	$bmp = New-Object System.Drawing.Bitmap $r.R, $r.B
	$g = [System.Drawing.Graphics]::FromImage($bmp); $dc = $g.GetHdc()
	$ok = [TW]::PrintWindow($h, $dc, 3)
	$g.ReleaseHdc($dc); $g.Dispose()
	$f = Join-Path $log.FullName "$name.png"; $bmp.Save($f, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
	Write-Host "写した ($name, PrintWindow $ok): $f"
}
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
# -BootArgs: XNU の起動の引数に足すもの (例 'ydk_pfkind=com.apple.WebKit' = その名前のプロセスのフォルトの種類と並びを数える)
$sa = @('-NoProfile', '-File', (Resolve-Path 'tools\start-macos.ps1').Path, '-Fast', '-Perf', '-Trap', $Trap)
if ($BootArgs) { $sa += @('-BootArgs', "`"$BootArgs`"") }
if ($NoClipboard) { $sa += '-NoClipboard' } # 古い ydkd-xnu (--clipboard を知らない) で測る時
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
# ディスクの読み (H: = 影、G: = リポジトリ) とページの読み込み (ハードフォルト) を 1 秒ごとに disk.tsv へ。秒は ydkd-xnu の起動から
# (perf-mark の「起動から」と同じ物差し)。遅い回が影のファイルの初めての読みかを見る
$diskJob = Start-Job -ArgumentList (Join-Path $log.FullName 'disk.tsv'), $t0.ToUniversalTime().Ticks -ScriptBlock {
	param($f, $t0t)
	"sec`th_read_KB`tg_read_KB`tpages_input`tekrn_pct" | Set-Content $f
	$ctr = @('\PhysicalDisk(* h:)\Disk Read Bytes/sec', '\PhysicalDisk(* g:)\Disk Read Bytes/sec', '\Memory\Pages Input/sec', '\Process(ekrn)\% Processor Time')
	while ($true) {
		$c = Get-Counter $ctr -SampleInterval 1 -MaxSamples 1 -ErrorAction SilentlyContinue
		if (-not $c) { continue }
		$v = $c.CounterSamples | ForEach-Object { $_.CookedValue }
		$sec = ([DateTime]::UtcNow.Ticks - $t0t) / 1e7
		"{0:N1}`t{1:N0}`t{2:N0}`t{3:N0}`t{4:N0}" -f $sec, ($v[0] / 1024), ($v[1] / 1024), $v[2], $v[3] | Add-Content $f
	}
}
function Test-Con([string]$pat) { (Test-Path $con) -and [bool](Select-String -Path $con -Pattern $pat -Quiet) }
function Send-In([string]$line, [double]$wait = 1) { Add-Content -Path $in -Value $line; Start-Sleep -Milliseconds ([int]($wait * 1000)) }
$typeSec = ($Text.Length * $Gap) / 1000.0 + 2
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
if ($dock) {
	Write-Host ("Dock {0:N0} 秒。30 秒待ってから打つ" -f $dock)
	Start-Sleep 30
	Send-In 'Mstart' 2
	# ターミナル: Spotlight (⌘Space) で名前を打って Return
	Send-In 'de05b;d39;u39;ue05b' 2
	Send-In 'tTerminal' 1.5
	Send-In 'd1c;u1c' 10
	Send-In 'Mterm0' 0.5
	Send-In ("T$Gap," + $Text) 0
	Send-In 'MtermT' $typeSec
	Send-In 'Mterm1' 1
	Send-In 'd1c;u1c' 1
	# ネットワークか WebKit かを分ける: ゲストの curl (ターミナルの time) とホストの curl.exe で同じページを取る。ゲストの結果は窓を写して読む
	# 記号 (' % { } ;) は打つ道具で崩れるので使わない。/usr/bin/time は行の左に real の秒を出す
	Send-In ('t/usr/bin/time curl -so /dev/null https://' + $Url + '/\n') 15
	Save-Reims 'curl'
	$hc = Measure-Command { curl.exe -so NUL ('https://' + $Url + '/') }
	Write-Host ("ホストの curl: {0:N2} 秒" -f $hc.TotalSeconds)
	# Safari: ターミナルで open -a Safari、⌘L で検索欄
	Send-In 'topen -a Safari\n' 12
	Send-In 'de05b;d26;u26;ue05b' 2
	Send-In 'Msaf0' 0.5
	Send-In ("T$Gap," + $Text) 0
	Send-In 'MsafT' $typeSec
	Send-In 'Msaf1' 1
	Send-In 'd01;u01' 2
	# 候補が出る打ち方 (利用者「impress とかでやってみ？要は、候補が出てくるやつ」。前に開いたサイトの履歴が候補に出る)
	Send-In 'de05b;d26;u26;ue05b' 2
	Send-In 'Mimp0' 0.5
	Send-In ("T$Gap," + $Text2) 0
	Send-In 'MimpT' (($Text2.Length * $Gap) / 1000.0 + 1.5)
	Save-Reims 'imp'
	Send-In 'Mimp1' 1
	Send-In 'd01;u01' 2
	# 2 つ目の候補の語 (同じ起動で。軽ければ初めの区間の重さは「初めて候補を出す時」のもの)
	Send-In 'de05b;d26;u26;ue05b' 2
	Send-In 'Mapl0' 0.5
	Send-In ("T$Gap," + $Text3) 0
	Send-In 'MaplT' (($Text3.Length * $Gap) / 1000.0 + 1.5)
	Save-Reims 'apl'
	Send-In 'Mapl1' 1
	Send-In 'd01;u01' 2
	# ページを開く区間 (利用者「impress->enter で実際に遷移するのが遅い。ページ表示も遅い」): ⌘L で -Url を打って Enter。
	# 打ち終わり (navT) から 12 秒待って窓を写す。スレッドとプロセスを作る数と時間 (perf-snap の thr / create) を区間で見る
	Send-In 'de05b;d26;u26;ue05b' 2
	Send-In 'Mnav0' 0.5
	Send-In ("T$Gap," + $Url + '\n') 0
	Send-In 'MnavT' ((($Url.Length + 1) * $Gap) / 1000.0)
	# Enter から 12 秒: 0.5 秒ごとに WebContent、Networking、Safari、logd のスレッドの居場所 (K)、1 秒ごとに窓を写す (nav01〜nav12)
	$e0 = Get-Date; $kn = 0; $sn = 1
	while (($el = ((Get-Date) - $e0).TotalSeconds) -lt 12) {
		# -NavMarks の時だけ、0.5 秒おきの印 n00、n01、… も入れる (WebContent の CPU を 0.5 秒ごとに出して、Mac の pagecpu と同じ決めで
		# 「働き終わる」を出す。exp/stage3/cpustep.py)。印は区間を重くしうるので既定は入れない (印の無い回と数を混ぜない)
		if ($el -ge $kn * 0.5) { Add-Content -Path $in -Value ($(if ($NavMarks) { 'Mn{0:D2};' -f $kn } else { '' }) + 'Kcom.apple.WebKit.WebContent;Kcom.apple.WebKit.Networking;KSafari;Klogd'); $kn++ }
		if ($el -ge $sn) { Save-Reims ('nav{0:D2}' -f $sn); $sn++ }
		Start-Sleep -Milliseconds 50
	}
	Send-In 'Mnav1' 1
	# Reims の窓を最大にして、Safari でもう一度
	Write-Host (Set-ReimsMax)
	Start-Sleep 6
	Send-In 'de05b;d26;u26;ue05b' 2
	Send-In 'Mbig0' 0.5
	Send-In ("T$Gap," + $Text) 0
	Send-In 'MbigT' $typeSec
	Send-In 'Mbig1' 1
	Send-In 'd01;u01' 3
	# アプリを閉じる区間 (利用者「アプリを閉じるときに虹色くるくるなんのは何ナノ？」): ⌘Q から ydk_exit までの時間と内訳。
	# Safari の次に、前に来るターミナルも閉じる
	foreach ($app in 'Safari', 'Terminal') {
		$n0 = @(Select-String -Path $con -Pattern "ydk_exit: pid \d+ $app " -ErrorAction SilentlyContinue).Count
		Send-In "Mq$($app)0" 0.5
		# ⌘Q からの間にゲストのカーネルの記録 (console) に出た行を、25 ms ごとに時刻つきで quit-<名前>.txt へ (何を待っているかを見る)。
		# 記録は ⌘Q を送る前に開く (送って 0.2 秒待ってから開いていた時は、0.3 秒で終わる回の ydk_exit を読み飛ばして「30 秒で
		# 終わらない」と出た。20261204-134424)。読みかけの行 (改行の前で切れた分) は次の読みに回す (quit-run.ps1 と同じ)
		$gone = $false; $k1 = $false; $k2 = $false; $buf = ''; $qs = 30.0
		$fs = [System.IO.File]::Open($con, 'Open', 'Read', 'ReadWrite'); [void]$fs.Seek(0, 'End')
		$rd = New-Object System.IO.StreamReader($fs, [System.Text.Encoding]::UTF8); $tl = New-Object System.Collections.Generic.List[string]
		$q0 = Get-Date
		Add-Content -Path $in -Value 'de05b;d10;u10;ue05b'
		while (((Get-Date) - $q0).TotalSeconds -lt 30) {
			$buf += $rd.ReadToEnd()
			$el = ((Get-Date) - $q0).TotalSeconds
			while (($nl = $buf.IndexOf("`n")) -ge 0) {
				$ln = $buf.Substring(0, $nl).TrimEnd("`r"); $buf = $buf.Substring($nl + 1)
				$tl.Add(('{0,6:N2} {1}' -f $el, $ln))
				if (-not $gone -and $ln -match "ydk_exit: pid \d+ $app ") { $gone = $true; $qs = $el }
			}
			if ($gone) { break }
			# 待っている間のスレッドの居場所 (入力の項目 K: 枠ごとのユーザーの呼び出しの鎖) を 1.5 秒と 2.5 秒で 2 回。窓も 1.5 秒で写す
			if ($el -ge 1.5 -and -not $k1) { $k1 = $true; Add-Content -Path $in -Value "K$app"; Save-Reims "q$app" }
			if ($el -ge 2.5 -and -not $k2) { $k2 = $true; Add-Content -Path $in -Value "K$app" }
			Start-Sleep -Milliseconds 25
		}
		$rd.Dispose(); $fs.Dispose()
		$tl | Set-Content (Join-Path $log.FullName "quit-$app.txt")
		Send-In "Mq$($app)1" 1
		Write-Host ("{0} を閉じる: ⌘Q から終わるまで {1:N2} 秒{2}" -f $app, $qs, $(if ($gone) { '' } else { ' (30 秒で終わらない)' }))
		Start-Sleep 3
	}
	Send-In 'Mend' 2
	Add-Content -Path $in -Value 'S'
}
$proc.WaitForExit(600000) | Out-Null
Stop-Job $diskJob -ErrorAction SilentlyContinue; Remove-Job $diskJob -Force -ErrorAction SilentlyContinue
$pl = Join-Path $log.FullName 'play-1.log'
Select-String -Path $pl -Pattern 'perf-mark|reims-vgpu: pacing|入力: |入力からゲストのカーソル' | ForEach-Object { $_.Line }
# 全体が止まったか (quit-run.ps1 の 4b と同じ): 終了コード 11 = ゲストが電源を切った。ydkproc が消えて止めた行があれば不合格
$lastLine = Get-Content $con -Tail 1 -Encoding oem -ErrorAction SilentlyContinue
$exitCode = if ("$lastLine" -match '終了コード (\d+)') { [int]$Matches[1] } else { -1 }
# ランチャーを通る起動 (12-05 から) では、終了コードの行は launcher.txt の「ydkd-xnu が終わった: 終了コード 11」
if ($exitCode -lt 0) { $lt = Select-String -Path (Join-Path $log.FullName 'launcher.txt') -Pattern '終わった: 終了コード (-?\d+)' -ErrorAction SilentlyContinue | Select-Object -Last 1; if ($lt) { $exitCode = [int]$lt.Matches[0].Groups[1].Value } }
$stopped = @(Select-String -Path $pl -Pattern 'ので止める|カーネルの頼みなしに終わった').Count
"全体が止まったか: 終了コード $exitCode、ydkproc が消えて止めた行 $stopped → $(if ($exitCode -eq 11 -and $stopped -eq 0) { '合格' } else { '不合格 (全体が止まった)' })。途中だったフォルトの知らせを飲んだ $(@(Select-String -Path $pl -Pattern '知らせを飲んだ').Count) 行、例外を Windows に返した $(@(Select-String -Path $pl -Pattern '例外を Windows に返す').Count) 行"
# 環境変数 YDK_SLOWTRAP=<名前> で起こした時: その名前の ydkproc の遅い取り決め (ydkd-xnu が印の時にまとめて出す行) を、
# 印の前の区間ごとに数える (回数 / 合計 ms)。印の名前は「その印の前の区間」
$slow = [ordered]@{}
foreach ($m in (Select-String -Path $pl -Pattern '^ydkd-xnu: 遅い (\S+) \((\w+) の前 .*?: (?:カーネル )?(\d+) µs')) {
	$g = $m.Matches[0].Groups; $k = $g[2].Value
	if (-not $slow.Contains($k)) { $slow[$k] = @{} }
	if (-not $slow[$k].ContainsKey($g[1].Value)) { $slow[$k][$g[1].Value] = @(0, 0) }
	$slow[$k][$g[1].Value][0]++; $slow[$k][$g[1].Value][1] += [int]$g[3].Value
}
if ($slow.Count) {
	"遅い取り決め ($($env:YDK_SLOWTRAP)。印の前の区間ごと、回数 / 合計 ms):"
	foreach ($k in $slow.Keys) { "  〜$k : " + (($slow[$k].GetEnumerator() | Sort-Object Name | ForEach-Object { "$($_.Key) $($_.Value[0])/$([int]($_.Value[1] / 1000))" }) -join '、') }
}
