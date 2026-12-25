# 画面の道 A の試し (internal/design/arm64.md): 小さな環境に reims の装置 (--gpu) を出し、x86_64 の ReimsGraphics の代わりに reims-vgpu の
# arm64e の ReimsGraphics (tests/a64/kext/reims.sh が包む) を ARM の kextload で読み込み、ARM の tmfb が IOMobileFramebuffer.framework で
# 色の模様を swap する。動いている間、reims の窓を写す (shot-*.png)。macOS は起こさない
#   pwsh -File tests\a64\kextgpu.ps1 [-Cmds 'a;;b'] [-Watchdog 秒]
# x86_64 の kext は起動時の kext で: IOPCIFamily、IOGraphicsFamily (IOAccelerator)、IOSurface (build\play-a64\gfx-kexts)、YdkPCI
# (download\reims\kexts-gpu。reims の装置を IOPCIDevice にする)、IOHIDFamily (download\work\hid26)。x86_64 の ReimsGraphics は入れない
# DLL と Shared pool の試し: -Pool <MB> (YDK_GPU_POOL_MB。この時は $BuildDir の横の reims_vgpu_c.dll を読む)、-Set 'NAME=値','NAME=値' (その間だけの
#   環境変数)、-Bundle <reims-graphics.bundle のあるフォルダ> (/Library/GPUBundles に見せる。Metal を使う tests/a64/tmtl.c に要る)
#   -Extra '--a64=<共有キャッシュのフォルダ>' で、main.c の --a64 の既定 (Shared pool と、その使う分だけのコミットなど) を入れて走らせる
#   例: -Pool 4096 -Set 'REIMS_VGPU_ARM64_POOL=1','YDK_GPU_WINDOW=1' -Bundle <フォルダ> -Cmds '(既定の kextload 3 つ);;/apple/tmtl surf 100'
param([string]$BuildDir = 'build\ub-dev', [string]$Tag = 'gpu', [string]$Cmds = '', [int]$Watchdog = 240, [string]$BootArgs = '', [int]$Pool = 0, [string[]]$Set = @(), [string]$Bundle = '', [string[]]$Extra = @())
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; Set-Location $repo
$Cache = "download\arm64\$((Get-ChildItem 'download\arm64' -Directory -Filter 'dyld-*' | Sort-Object Name -Descending | Select-Object -First 1).Name)"
$dll = (Get-ChildItem download\reims -Recurse -Filter reims_vgpu_c.dll | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName
# 起動時の x86_64 の kext (写しは小さいもの。G: は HDD)
$kd = 'build\a64\kextdir-gpu'
if (-not (Test-Path $kd)) {
	New-Item -ItemType Directory -Force $kd | Out-Null
	foreach ($k in 'IOPCIFamily', 'IOGraphicsFamily', 'IOSurface') { Copy-Item "build\play-a64\gfx-kexts\$k.kext" $kd -Recurse }
	Copy-Item 'download\reims\kexts-gpu\YdkPCI.kext' $kd -Recurse
}
if (-not $Cmds) {
	$Cmds = '/apple/kextload /Library/Extensions/IOMobileGraphicsFamily.kext; echo rc-fam-$?;;/apple/kextload /Library/Extensions/IOAVFamily.kext; echo rc-av-$?;;/apple/kextload /Library/Extensions/ReimsGraphics.kext; echo rc-reims-$?;;sleep 8;;/apple/tmfb; echo rc-tmfb-$?;;sleep 15'
}
$o = "build\a64\run-$Tag"; New-Item -ItemType Directory -Force $o, "$o\patchcache" | Out-Null
Get-ChildItem $o -Filter 'shot-*.png' -ErrorAction SilentlyContinue | Remove-Item
[IO.File]::WriteAllText("$repo\$o\in.txt", (($Cmds -split ';;') -join "`n") + "`nexit 3`n")
$env:YDK_TRAP = 'debug'; $env:YDK_PATCH_CACHE = "$repo\$o\patchcache"; $env:YDK_GPU_GUEST_ARCH = 'arm64'
if ($Pool) { $Set += "YDK_GPU_POOL_MB=$Pool" }
foreach ($e in $Set) { $n, $v = $e -split '=', 2; Set-Item "env:$n" $v }
$a = @('--boot', "--watchdog=$Watchdog", '--cpus=4', '--mem=4096', "`"--boot-args=rd=md0 ydk_band=0 ydk_gpu=1 ydk_a64=1 ydk_a64_ok=kextload,tmfb,tmtl $BootArgs`"",
	'--ramdisk=build\xnu-boot\dyld.cpio', "--gpu=$dll", "--kextdir=$BuildDir\xnu-kexts", "--kextdir=$kd", '--kextdir=download\work\hid26',
	'--hostdir=/usr/lib=build\a64\sys\lib', '--hostdir=/apple=build\a64\sys\bin', '--hostdir=/Library/Extensions=build\a64\kexts',
	"--hostdir=/System/Library/dyld=$Cache", "$BuildDir\xnu.dylib")
if ($Bundle) { $a = $a[0..($a.Count - 2)] + "--hostdir=/Library/GPUBundles=$Bundle" + $a[-1] }
if ($Extra) { $a = $a[0..($a.Count - 2)] + $Extra + $a[-1] }
$p = Start-Process -FilePath "$BuildDir\ydkd-xnu.exe" -ArgumentList $a -NoNewWindow -PassThru -RedirectStandardInput "$o\in.txt" -RedirectStandardOutput "$o\out.txt" -RedirectStandardError "$o\err.txt"
$null = $p.Handle
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Text; using System.Runtime.InteropServices;
public static class GW {
  public delegate bool P(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(P f, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  [DllImport("user32.dll")] public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr c);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out R r);
  [StructLayout(LayoutKind.Sequential)] public struct R { public int L, T, Ri, B; }
}
"@
$n = 0; $titles = @{}
while (-not $p.HasExited) {
	Start-Sleep 5
	$script:hw = [IntPtr]::Zero; $script:title = ''
	[GW]::EnumWindows({ param($w, $l) $q = 0; [void][GW]::GetWindowThreadProcessId($w, [ref]$q); $sb = New-Object System.Text.StringBuilder 256; [void][GW]::GetWindowText($w, $sb, 256)
			if ($q -eq $p.Id -and [GW]::IsWindowVisible($w) -and $sb.ToString() -match '^Reims vGPU') { $script:hw = $w; $script:title = $sb.ToString() }; $true }, [IntPtr]::Zero) | Out-Null
	if ($script:hw -eq [IntPtr]::Zero) { continue }
	# 窓は DPI に合わせて描く (150% なら 1280x800 の窓が 1920x1200 の画素)。DPI を知らないままだと左上だけを写す
	[void][GW]::SetThreadDpiAwarenessContext([IntPtr]-4)
	$r = New-Object GW+R; [void][GW]::GetClientRect($script:hw, [ref]$r); if ($r.Ri -le 0) { continue }
	$b = New-Object System.Drawing.Bitmap $r.Ri, $r.B; $g = [System.Drawing.Graphics]::FromImage($b); $dc = $g.GetHdc(); [void][GW]::PrintWindow($script:hw, $dc, 3); $g.ReleaseHdc($dc); $g.Dispose()
	$titles[$script:title] = 1; $n++; $b.Save("$repo\$o\shot-$('{0:d2}' -f $n).png"); $b.Dispose()
}
Remove-Item env:YDK_TRAP, env:YDK_PATCH_CACHE, env:YDK_GPU_GUEST_ARCH -ErrorAction SilentlyContinue
foreach ($e in $Set) { Remove-Item "env:$(($e -split '=', 2)[0])" -ErrorAction SilentlyContinue }
"窓: $($titles.Keys -join ' / ')、写し $n 枚"
foreach ($f in "$o\out.txt", "$o\err.txt") {
	$t = [IO.File]::ReadAllText("$repo\$f")
	[regex]::Matches($t, '(?m)^.*(ydk_a64k[^_]|ReimsGraphics:|RgfxAccelerator:|reims-vgpu: (display|pool|the window|a display|no window)|GPU: |tmfb:|tmtl:|kextload:|rc-|panic\(|止まった|解けなかった).*$') | Select-Object -First 80 | ForEach-Object { $_.Value.TrimEnd() }
}
"終了コード $($p.ExitCode)"
