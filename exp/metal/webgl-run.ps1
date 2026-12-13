# Safari の WebGL が GPU (Reims) で動くかを見る起動 (12-13。本物の Sandbox で WebKit の GPU プロセスが Reims の bundle を
# 写せず、WebGL が初期化できなかった件)。
#   pwsh -File exp\metal\webgl-run.ps1 [-FakeSandbox] [-Url <URL>] [-Wait 60] [-BootArgs '...']
# tools/start-macos.ps1 -Fast で起こし (YDK_GUEST_RUN=1)、.env があればログインし、Dock の後に入力の項目 R で
# 「open -a Safari <URL>」を頼む (ゲストの ydkclip が起こす。quit-run.ps1 の -Launch agent と同じ口)。-Wait 秒のあいだ:
#   - コンソールの記録で、WebKit の GPU プロセスが Reims の装置を開いたか (RGFX: newUserClient ... from com.apple.WebKit.GPU)
#     と、GPU の bundle の実行の写しの行 (ydk_sbx: GPU の bundle ...) を拾う
#   - Reims の窓を 15 秒おきに写す (記録のフォルダの webgl-<秒>.png)
# その後、ゲストの log show (WebKit の GPU プロセスと WebContent、直近 3 分) を書ける共有 (build\webgl-share、/Volumes/YdkW)
# に書かせて webgl-log.txt に写し、システム終了 (S) を頼む。まとめは記録のフォルダの webgl-summary.txt と画面。
param([switch]$FakeSandbox, [string]$Url = 'https://webglsamples.org/aquarium/aquarium.html', [int]$Wait = 60,
	[string]$BootArgs = '', [int]$MaxWait = 600)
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
public static class WW {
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
function Save-Reims([string]$name) {
	$script:sh = [IntPtr]::Zero
	[WW]::EnumWindows({ param($w, $l) $sb = New-Object System.Text.StringBuilder 256; [void][WW]::GetWindowText($w, $sb, 256); if ($sb.ToString() -match '^Reims vGPU' -and [WW]::IsWindowVisible($w)) { $script:sh = $w }; $true }, [IntPtr]::Zero) | Out-Null
	if ($script:sh -eq [IntPtr]::Zero) { Write-Host "写せない ($name)"; return }
	$r = New-Object WW+RECT; [void][WW]::GetClientRect($script:sh, [ref]$r)
	if ($r.R -le 0 -or $r.B -le 0) { Write-Host "写せない ($name)"; return }
	$bmp = New-Object System.Drawing.Bitmap $r.R, $r.B
	$g = [System.Drawing.Graphics]::FromImage($bmp); $dc = $g.GetHdc()
	[void][WW]::PrintWindow($script:sh, $dc, 3)
	$g.ReleaseHdc($dc); $g.Dispose()
	$bmp.Save((Join-Path $log.FullName "$name.png"), [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
}

$share = Join-Path (Get-Location) 'build\webgl-share'
New-Item -ItemType Directory -Force $share | Out-Null
Remove-Item (Join-Path $share 'webgl-log.txt') -ErrorAction SilentlyContinue
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
$sa = @('-NoProfile', '-File', (Resolve-Path 'tools\start-macos.ps1').Path, '-Fast', '-Share', "`"$share`"", '-ShareName', 'YdkW', '-ShareWrite')
if ($FakeSandbox) { $sa += '-FakeSandbox' }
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
$ack = Join-Path $log.FullName 'run-ack.txt'
Write-Host "ydkd-xnu $($t0.ToString('HH:mm:ss'))、記録 $($log.FullName)$(if ($FakeSandbox) { '、代役の Sandbox' } else { '、本物の Sandbox' })"
function Test-Con([string]$pat) { (Test-Path $con) -and [bool](Select-String -Path $con -Pattern $pat -Quiet) }
function Send-In([string]$line, [double]$w = 1) { Add-Content -Path $in -Value $line; Start-Sleep -Milliseconds ([int]($w * 1000)) }
function Wait-Ack([int]$Id, [double]$Sec) {
	$w0 = Get-Date
	while (((Get-Date) - $w0).TotalSeconds -lt $Sec) {
		if ((Test-Path $ack) -and (Select-String -Path $ack -Pattern "^$Id \d+$" -Quiet)) { return $true }
		Start-Sleep -Milliseconds 100
	}
	$false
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
$opened = $false; $gotLog = $false
if ($dock) {
	Write-Host ('Dock {0:N0} 秒' -f $dock)
	try {
		if (-not (Wait-Ack 0 90)) { throw 'ydkclip が 90 秒で聞きに来ない' }
		Start-Sleep 10
		Send-In 'Mwebgl' 0.5
		Add-Content -Path $in -Value "Ropen -a Safari '$Url'"
		if (-not (Wait-Ack 1 10)) { throw 'ydkclip が 10 秒で open を取らない' }
		$opened = $true
		Write-Host "Safari で $Url を開かせた。$Wait 秒見る"
		# 写す前に Safari を前に出す (ほかのアプリが前に来ていると写らない。20261213-111033 は Xcode が前だった)
		$rid = 1
		for ($s = 15; $s -le $Wait; $s += 15) {
			Start-Sleep 13
			Add-Content -Path $in -Value 'Ropen -a Safari'; $rid++
			[void](Wait-Ack $rid 5); Start-Sleep 2
			Save-Reims "webgl-$s"
		}
		# ゲストの記録 (ydkclip は利用者で動く。log show は管理者の利用者なら読める)。入力のファイルは ; で項目を区切るので
		# R の中では使えない (hostinput.c)。&& でつなぐ
		$pred = 'process == \"com.apple.WebKit.GPU\" OR process == \"com.apple.WebKit.WebContent\"'
		Add-Content -Path $in -Value "Rlog show --last 3m --info --debug --style compact --predicate `"$pred`" > /Volumes/YdkW/webgl-log.tmp 2>&1 || true && mv /Volumes/YdkW/webgl-log.tmp /Volumes/YdkW/webgl-log.txt"
		$w0 = Get-Date
		while (((Get-Date) - $w0).TotalSeconds -lt 120 -and -not (Test-Path (Join-Path $share 'webgl-log.txt'))) { Start-Sleep 2 }
		$gotLog = Test-Path (Join-Path $share 'webgl-log.txt')
		if ($gotLog) { Copy-Item (Join-Path $share 'webgl-log.txt') (Join-Path $log.FullName 'webgl-log.txt') } else { Write-Host 'log show の結果が 120 秒で来ない' }
	} catch {
		Write-Host "途中で転んだ: $_ ($($_.InvocationInfo.ScriptLineNumber) 行目)"
	}
	Send-In 'Mend' 1
	Add-Content -Path $in -Value 'S'
}
$proc.WaitForExit(600000) | Out-Null

$out = New-Object System.Collections.Generic.List[string]
$out.Add("記録: $($log.FullName) ($(if ($FakeSandbox) { '代役の Sandbox' } else { '本物の Sandbox' })、Dock $(if ($dock) { '{0:N0} 秒' -f $dock } else { '来ない' })、開いた $opened)")
$gpuUc = @(Select-String -Path $con -Pattern 'RGFX: newUserClient .* from com\.apple\.WebKit\.GPU\[')
$out.Add("1. WebKit の GPU プロセスが Reims の装置を開いた: $($gpuUc.Count) 行")
foreach ($m in $gpuUc | Select-Object -First 4) { $out.Add("   $($m.Line)") }
$adm = @(Select-String -Path $con -Pattern 'ydk_sbx: GPU の bundle')
$out.Add("2. GPU の bundle の実行の写しの行 (パッチ 0042): $($adm.Count) 行")
foreach ($m in $adm | Select-Object -First 6) { $out.Add("   $($m.Line)") }
$ex = @(Select-String -Path $con -Pattern 'ydk_exit: pid \d+ com\.apple\.WebKit\.GPU ')
$out.Add("3. GPU プロセスの終わり: $(if ($ex) { ($ex | ForEach-Object { $_.Line -replace '^.*ydk_exit: ', '' }) -join '、' } else { '無い' })")
if ($gotLog) {
	$lg = Join-Path $log.FullName 'webgl-log.txt'
	$hits = @(Select-String -Path $lg -Pattern 'EGL|ANGLE|Invalid display|Metal|MTL|GPUBundles|reims|WebGL|GraphicsContextGL|sandbox|deny' | Select-Object -First 40)
	$out.Add("4. ゲストの log show ($lg、$((Get-Content $lg | Measure-Object -Line).Lines) 行)。目立つ行 $($hits.Count) 行 (最初の 40):")
	foreach ($m in $hits) { $out.Add('   ' + ($m.Line.Substring(0, [Math]::Min(300, $m.Line.Length)))) }
} else { $out.Add('4. ゲストの log show: 取れていない') }
$out | Set-Content (Join-Path $log.FullName 'webgl-summary.txt') -Encoding utf8
$out
