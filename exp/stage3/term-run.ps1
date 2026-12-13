# ターミナルで 1 行のコマンドを打って結果をファイルに残させ、システム終了の後に target.img から読む起動 (12-11、user mode の速さの比べ)。
# tools/start-macos.ps1 -Fast で起こし、リポジトリの .env があればログインし (sim-run.ps1 と同じ)、Dock の -Settle 秒後に Spotlight で
# ターミナルを開いて -Cmd を打つ。-Wait 秒待ってシステム終了 (S) を頼む。-Out (ゲストのファイル。Data のボリュームの中の道) を終わった後に
# exp/stage3/apfsr.py で読んで画面に出す。-Cmd は自分で結果を -Out に書き、最後に sync すること。
#   pwsh -File exp\stage3\term-run.ps1 -Cmd '(time perl -e ...) > ~/ydkbench.txt 2>&1; sync' [-Out /Users/tomo/ydkbench.txt] [-Wait 30] [-Perf]
# -Share <Windows のフォルダ>: ゲストの /Volumes/ydk に書ける形で見せる (打つ文字を英字と / と . だけにするため、スクリプトを置いて
#   `sh /Volumes/ydk/run.sh` を打つ。ターミナルへの入力は US 配列の走査コードなので、ゲストのキー配列によって記号がずれる)
param([Parameter(Mandatory)][string]$Cmd, [string]$Out = '/Users/tomo/ydkbench.txt', [int]$Settle = 20, [int]$Wait = 30,
	[int]$MaxWait = 600, [string]$BootArgs = '', [switch]$Perf, [string]$Share = '', [string]$PreInput = '')
# -PreInput: コマンドを打つ直前に送る入力の項目 (例 'XSafari' = Safari が新しくできたら主スレッドを見本取り。YDK_PROF_OUT に書く)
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
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
$sa = @('-NoProfile', '-File', (Resolve-Path 'tools\start-macos.ps1').Path, '-Fast')
if ($Perf) { $sa += '-Perf' }
if ($BootArgs) { $sa += @('-BootArgs', "`"$BootArgs`"") }
if ($Share) { $sa += @('-Share', "`"$Share`"", '-ShareName', 'ydk', '-ShareWrite') }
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
function Read-Shared([string]$p) {
	if (-not (Test-Path $p)) { return @() }
	$fs = [IO.File]::Open($p, 'Open', 'Read', 'ReadWrite'); $sr = New-Object IO.StreamReader($fs, [Text.Encoding]::UTF8)
	$t = $sr.ReadToEnd(); $sr.Close(); $t -split "`r?`n"
}
Add-Type @"
using System; using System.Runtime.InteropServices; using System.Text;
public static class TW {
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
# Reims の窓を記録のフォルダの <名前>.png に写す (quit-run.ps1 の Get-Shot と同じ)
function Save-Reims([string]$name) {
	$script:sh = [IntPtr]::Zero
	[TW]::EnumWindows({ param($w, $l) $sb = New-Object System.Text.StringBuilder 256; [void][TW]::GetWindowText($w, $sb, 256); if ($sb.ToString() -match '^Reims vGPU' -and [TW]::IsWindowVisible($w)) { $script:sh = $w }; $true }, [IntPtr]::Zero) | Out-Null
	if ($script:sh -eq [IntPtr]::Zero) { Write-Host "写せない ($name)"; return }
	$r = New-Object TW+RECT; [void][TW]::GetClientRect($script:sh, [ref]$r)
	if ($r.R -le 0 -or $r.B -le 0) { return }
	$bmp = New-Object System.Drawing.Bitmap $r.R, $r.B
	$g = [System.Drawing.Graphics]::FromImage($bmp); $dc = $g.GetHdc(); [void][TW]::PrintWindow($script:sh, $dc, 3); $g.ReleaseHdc($dc); $g.Dispose()
	$bmp.Save((Join-Path $log.FullName "$name.png"), [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
}
function Test-Con([string]$pat) { (Test-Path $con) -and [bool](@(Read-Shared $con) -match $pat) }
function Send-In([string]$line, [double]$wait = 1) { Add-Content -Path $in -Value $line; Start-Sleep -Milliseconds ([int]($wait * 1000)) }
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
	Write-Host ("Dock {0:N0} 秒。$Settle 秒待ってからターミナルで打つ" -f $dock)
	Start-Sleep $Settle
	$termGpu = [bool](@(Read-Shared $con) -match 'RGFX: newUserClient .* from Terminal\[')
	$try = 0
	if ($termGpu) {
		Send-In 'de05b;d39;u39;ue05b' 1.5; Send-In 'tTerminal' 1.5; Send-In 'd1c;u1c' 3; $try = 1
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
	if ($termGpu) {
		Start-Sleep 3
		if ($PreInput) { Send-In $PreInput 0.2 }
		Send-In "t$Cmd" 1
		Send-In 'Mcmd' 0.2
		Add-Content -Path $in -Value 'd1c;u1c'
		Write-Host "打った。$Wait 秒待つ"
		Start-Sleep 10
		Save-Reims 'cmd-10s'
		Start-Sleep ([Math]::Max(0, $Wait - 10))
		Save-Reims 'cmd-end'
	} else { Write-Host 'ターミナルが開かない' }
	Send-In 'Mend' 2
	Send-In 'd1d;d2e;u2e;u1d' 2
	Add-Content -Path $in -Value 'S'
	for ($k = 0; $k -lt 3 -and -not $proc.WaitForExit(90000); $k++) {
		Write-Host "システム終了がまだ終わらない ($($k + 1) 回目)。Return を送って S をやり直す"
		Send-In 'd1c;u1c' 3
		Add-Content -Path $in -Value 'S'
	}
}
$proc.WaitForExit(600000) | Out-Null
if ($Share) { return }
$tmp = Join-Path $env:TEMP "term-run-$($log.Name).txt"
$env:APFSR_OFF = '209735680'
python -I exp\stage3\apfsr.py H:\yadokari-xnu-data\target.img get "Target - Data - Data" $Out $tmp 2>&1 | Out-Null
if (Test-Path $tmp) { Write-Host "---- $Out"; Get-Content $tmp } else { Write-Host "$Out を読めない" }
