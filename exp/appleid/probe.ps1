# Apple Account の下調べ (todo の appleid)。ゲストを起こし (tools\start-macos.ps1 -Fast、書ける共有 AP)、ログインし、
# ターミナルで共有の probe.sh (NVRAM の MLB と ROM があるか、en0 の内蔵の印、Apple のサーバーにつながるか、システム設定の
# Apple Account の画面を開く) を動かして画面を写す。-Email を打って Return し (存在しないアドレスで、サーバーの返事を見るだけ)、
# また写す。akd などの記録 (out\akd.txt) が書かれたらシステム終了する。
#   pwsh -File exp\appleid\probe.ps1 -Share <書ける空のフォルダ (R: の下など)> [-Email probe@example.com] [-NoEmail]
# 同じ場所の probe.sh と logs.sh を共有に写してから起こす
# -Extra: start-macos.ps1 に足す引数 (例 '-Trap','veh')。結果: 共有の out\probe.txt、out\akd.txt と、記録のフォルダの s1-pane.png、s2-typed.png、s3-after.png、s4-later.png
# - ゲストの入力ソースは JIS と見て、@ は JIS の @ のキー (US の [ の走査コード 0x1A) で打つ (exp/stage3/guest-cmds.ps1 の注意)
# - スクリプトの間はゲストの窓に触らない。メールの欄をクリックしてから打つ (-Field。入力のファイルの座標は起動の画面 (--fb 1280x800)
#   が基準で、ゲストの今の画面 (1920 x 1200) の 2/3。画像はゲストの画素のまま写す (この process を DPI を意識する形にする)
# - -Steps を渡すとメールの代わりにそれを送る (入力のファイルの行、「shot:名前」、「sleep:秒」、「clipset:文字」で Windows の
#   クリップボードに置く、「clipget:名前」で Windows のクリップボードを共有の out\名前.txt に書く)
# - akd などの記録は probe.sh が後ろで 150 秒後に書く (logs.sh 150)。Terminal に戻らない
param([Parameter(Mandatory = $true)][string]$Share, [string]$Email = 'probe@example.com', [switch]$NoEmail, [int]$Settle = 20, [string[]]$Extra = @(), [string]$Field = '667,367', [string[]]$Steps = @())
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
Set-Location $repo
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
$Share = (Resolve-Path $Share).Path
New-Item -ItemType Directory -Force (Join-Path $Share 'out') | Out-Null
foreach ($n in 'probe.sh', 'logs.sh', 'focus-logs.sh') { Copy-Item (Join-Path $PSScriptRoot $n) $Share -Force }
Remove-Item (Join-Path $Share 'out\*') -Force -ErrorAction SilentlyContinue
foreach ($l in Get-Content (Join-Path $repo '.env') -ErrorAction SilentlyContinue) {
	if ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1] }
}
Add-Type -AssemblyName System.Drawing
Add-Type @'
using System; using System.Text; using System.Runtime.InteropServices;
public static class AW {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
}
'@
[void][AW]::SetProcessDpiAwarenessContext([IntPtr](-4)) # PER_MONITOR_AWARE_V2: 窓の画素のまま写す
# Reims の窓を写す (quit-run.ps1 と同じ。PrintWindow の PW_CLIENTONLY | PW_RENDERFULLCONTENT)
function Save-Reims([string]$name) {
	$script:rw = [IntPtr]::Zero
	[AW]::EnumWindows({ param($w, $l) $sb = New-Object Text.StringBuilder 256; [void][AW]::GetWindowText($w, $sb, 256); if ($sb.ToString() -match '^Reims vGPU' -and [AW]::IsWindowVisible($w)) { $script:rw = $w }; $true }, [IntPtr]::Zero) | Out-Null
	if ($script:rw -eq [IntPtr]::Zero) { Write-Host "写せない ($name)"; return }
	$r = New-Object AW+RECT; [void][AW]::GetClientRect($script:rw, [ref]$r)
	$bmp = New-Object Drawing.Bitmap $r.R, $r.B
	$g = [Drawing.Graphics]::FromImage($bmp); $dc = $g.GetHdc(); [void][AW]::PrintWindow($script:rw, $dc, 3); $g.ReleaseHdc($dc); $g.Dispose()
	$bmp.Save((Join-Path $log.FullName "$name.png"), [Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
	Write-Host "写した: $name.png"
}
$t0 = Get-Date
$al = (@('-NoProfile', '-File', (Join-Path $repo 'tools\start-macos.ps1'), '-Fast', '-Share', $Share, '-ShareName', 'AP', '-ShareWrite') + $Extra) | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }
$proc = Start-Process pwsh -ArgumentList ($al -join ' ') -PassThru # 空白のある引数 (-BootArgs など) は引用符で囲む
$log = $null
for ($i = 0; $i -lt 60 -and -not $log; $i++) {
	Start-Sleep 1
	if ($proc.HasExited) { throw 'start-macos.ps1 が先に終わった' }
	$log = Get-ChildItem 'build\logs\daily' -Directory | Where-Object { $_.CreationTime -gt $t0.AddSeconds(-2) } | Sort-Object Name | Select-Object -Last 1
}
if (-not $log) { throw '記録のフォルダが出ない' }
$con = Join-Path $log.FullName 'console-1.log'
$in = Join-Path $log.FullName 'input.txt'
Write-Host "記録 $($log.FullName)"
function Test-Con([string]$pat) { (Test-Path $con) -and [bool](Select-String -Path $con -Pattern $pat -Quiet) }
function Send-In([string]$line, [double]$sec = 1) { Add-Content -Path $in -Value $line; Start-Sleep -Milliseconds ([int]($sec * 1000)) }
# ログイン (guest-cmds.ps1 と同じ: ログイン画面が出て 15 秒後にクリック、パスワード、Return)
$lwAt = $null; $sent = 0; $dock = $null
while (-not $dock) {
	Start-Sleep 2
	if (-not (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) -and ((Get-Date) - $t0).TotalSeconds -gt 60) { throw 'ゲストが終わった' }
	$el = ((Get-Date) - $t0).TotalSeconds
	if ($el -gt 900) { throw '900 秒でデスクトップに来ない' }
	if (-not $lwAt -and (Test-Con 'requested by: loginwindow')) { $lwAt = $el }
	if ($lwAt -and (($sent -eq 0 -and $el -ge $lwAt + 15) -or ($sent -eq 1 -and $el -ge $lwAt + 60))) {
		foreach ($l in 'm640,716;c', 'P', 'd1c;u1c') { Send-In $l 2 }; $sent++
	}
	if (Test-Con 'ydk_amfi: \d+ Dock ') { $dock = $el }
}
Write-Host ("Dock {0:N0} 秒。{1} 秒待つ" -f $dock, $Settle)
Start-Sleep $Settle
$cmdSpace = 'de05b;d39;u39;ue05b'
Send-In $cmdSpace 4; Send-In 'tTerminal' 2; Send-In 'd1c;u1c' 10
Send-In 'tsh /Volumes/AP/probe.sh\n' 45
Save-Reims 's1-pane'
if ($Steps.Count) {
	# -Steps: 入力のファイルの行をそのまま。「shot:名前」で写す、「sleep:秒」で待つ
	foreach ($st in $Steps) {
		if ($st -like 'shot:*') { Save-Reims $st.Substring(5) } elseif ($st -like 'sleep:*') { Start-Sleep ([double]$st.Substring(6)) } elseif ($st -like 'clipset:*') { Set-Clipboard -Value $st.Substring(8) } elseif ($st -like 'clipget:*') { [IO.File]::WriteAllText((Join-Path $Share ('out\' + $st.Substring(8) + '.txt')), [string](Get-Clipboard -Raw)) } else { Send-In $st 1.5 }
	}
} elseif (-not $NoEmail) {
	# 欄は AppleIDSettings の extension の中 (別の process)。1 回目のクリックで窓に、2 回目で欄に。打つのは 1 字ずつ (T)
	Send-In "m$Field;c" 2; Send-In 'c' 2
	Save-Reims 's1b-clicked'
	# @ は JIS の @ のキー (US の [ の走査コード)
	$at = $Email.IndexOf('@')
	if ($at -gt 0) {
		Send-In ('T120,' + $Email.Substring(0, $at)) 2; Send-In 'd1a;u1a' 1; Send-In ('T120,' + $Email.Substring($at + 1)) 3
	} else {
		Send-In ('T120,' + $Email) 3
	}
	Save-Reims 's2-typed'
	Send-In 'd1c;u1c' 25
	Save-Reims 's3-after'
	Start-Sleep 30
	Save-Reims 's4-later'
}
$akd = Join-Path $Share 'out\akd.txt'
for ($i = 0; $i -lt 60 -and -not ((Test-Path $akd) -and (Get-Content (Join-Path $Share 'out\probe.txt') -Raw -ErrorAction SilentlyContinue) -match 'lines:'); $i++) { Start-Sleep 5 }
Add-Content -Path $in -Value 'S'
$proc.WaitForExit(600000) | Out-Null
Write-Host "終わった (start-macos.ps1 の終了コード $(if ($proc.HasExited) { $proc.ExitCode } else { 'まだ動いている' }))"
Get-Content (Join-Path $Share 'out\probe.txt') -Encoding utf8 -ErrorAction SilentlyContinue
