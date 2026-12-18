# ふだんの macOS (download\macos-image.txt のイメージ) をそのまま起こし、名指ししたアプリだけを arm64e で動かす (internal/design/arm64.md の段 4)。
# イメージの写しは作らない (利用者「普段のイメージになら好き勝手書き込んでいいよ」、2026-12-17)。SSD の H: に書くのは、このイメージと横の小さいもの
# (.nvram、.ydkread) だけ: 影のファイルも H: にあるので、YDK_DSCVIEW=0 で使わない。build\play-s3 には書かない。要るもの:
#   build\a64-full: build\play-s3 の kext の一式に、build\ub-dev の新しい xnu.dylib / ydkd-xnu.exe / ydkproc.exe を入れたもの (この台本が作る)
#   download\arm64\dyld-<ビルド番号> (いちばん新しいもの): arm64e の共有キャッシュ。共有フォルダの dyld に固いリンクで置き、起動の引数 ydk_a64_dsc で教える
# 終わったら build\logs\a64full-<日時> に、コンソール、画面の写し (shot-*.png)、ゲストから受け取ったもの (share) が残る
#   pwsh -File tests\a64\full.ps1 [-App Calculator] [-X86] [-BootArgs ...] [-Real] [-Input 項目;項目] [-Stay 秒]
#   -Ok: ARM で動かしてよいもの (起動の引数 ydk_a64_ok。既定は -App の名前だけ)。'@apps' なら利用者の開くアプリ全部
#   -Tour 'TextEdit,System Settings,...': デスクトップの後、1 つずつ開いて画面を写し、閉じる (最後の 1 つは開いたまま)。結果は share\tour.txt
#   -Put <フォルダ>: 共有フォルダの中に写しておく。-Limit 秒: ゲストの台本が終わるのを、-Stay のほかにどれだけ待つか (既定 120)
#   download\arm64\reims-graphics.bundle があれば、ARM のアプリに見せる (Metal。tests/a64/gpu-build.sh で作る)
#   -X86: 比べるため、同じ版で、アプリを今までどおり x86_64 で動かす。-Real: 本物の AMFI と Sandbox (既定は代役)
#   -Daily: ランチャーの「アプリを ARM で動かす」と同じ形で起こす (build\play-a64 の一式、--a64 の共有、影と band もふだんのまま)
#   -ArmGpu: reims の画面の kext を arm64e の一式にする (build\a64\kexts-gpu-arm: YdkPCI と IOAcceleratorFamily2 は x86_64 のまま、
#     IOMobileGraphicsFamily、IOAVFamily、ReimsGraphics は a64k の外枠。tests/a64/kext/k4.sh と reims.sh が作る)。ARM の WindowServer 向け。
#     装置も arm64 のゲストとして答える (YDK_GPU_GUEST_ARCH=arm64)
param([string]$App = 'Calculator', [switch]$X86, [switch]$Real, [string]$BootArgs = '', [string[]]$Keys = @(),
	[int]$Stay = 60, [int]$MaxWait = 600, [string]$After = '', [string[]]$EnvVars = @(), [string]$Ok = '', [string]$Tour = '', [int]$TourWait = 12, [string]$Put = '', [int]$Limit = 120, [switch]$Daily, [switch]$ArmGpu)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; Set-Location $repo
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
$img = (Get-Content 'download\macos-image.txt' -TotalCount 1).Trim().Trim('"')
if (-not (Test-Path $img)) { throw "$img が無い" }
# 走らせる一式
$run = if ($Daily) { "$repo\build\play-a64" } else { "$repo\build\a64-full" }; New-Item -ItemType Directory -Force $run | Out-Null
if (-not $Daily) {
foreach ($d in 'gfx-kexts', 'hid-kexts', 'net-kexts', 'smc-kexts', 'aks-kexts', 'aks-kexts-realamfi') { if (-not (Test-Path "$run\$d")) { Copy-Item "build\play-s3\$d" "$run\$d" -Recurse } }
Copy-Item build\play-s3\*.dll $run -Force
foreach ($f in 'xnu.dylib', 'xnu.dylib.poison', 'ydkd-xnu.exe', 'ydkproc.exe') { Copy-Item "build\ub-dev\$f" $run -Force }
Copy-Item build\ub-dev\xnu-kexts $run -Recurse -Force
}
# 記録と共有フォルダ
$log = "$repo\build\logs\a64full-$(Get-Date -Format 'yyyyMMdd-HHmmss')"; $share = "$log\share"
New-Item -ItemType Directory -Force "$share\dyld", "$log\efi" | Out-Null
if (-not $Daily) { Get-ChildItem (Get-ChildItem 'download\arm64' -Directory -Filter 'dyld-*' | Sort-Object Name -Descending | Select-Object -First 1) -File | ForEach-Object { New-Item -ItemType HardLink -Path "$share\dyld\$($_.Name)" -Target $_.FullName | Out-Null }
if (Test-Path download\arm64\reims-graphics.bundle) { Copy-Item download\arm64\reims-graphics.bundle "$share\dyld" -Recurse } }
if ($Put) { Copy-Item $Put $share -Recurse }
$in = "$log\input.txt"; New-Item -ItemType File $in | Out-Null
foreach ($l in Get-Content '.env' -ErrorAction SilentlyContinue) {
	if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
	elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1] }
}
# 起こす行は ydkmac-cli に作らせ、置き場所だけを写しに替える
$ba = if ($X86 -or $Daily) { "$BootArgs" } else { "ydk_a64=1 ydk_a64_ok=$(if ($Ok) { $Ok } else { $App }) ydk_a64_dsc=/Volumes/ydk/dyld $BootArgs" }
$a = @('--defaults', '--cpus', '0', '--fb', '1280x800', '--trap', 'debug', '--image', $img, '--no-restart', '--no-drives',
	'--share', $share, '--share-name', 'ydk', '--share-write', '--logdir', $log)
if ($Daily) { $a += '--arm64' }
if (-not $Real -and -not $Daily) { $a += '--no-real-amfi', '--no-real-sandbox' }
if ($ba.Trim()) { $a += '--boot-args', $ba.Trim() }
$oe = [Console]::OutputEncoding; [Console]::OutputEncoding = [Text.Encoding]::UTF8
try { $o = @(& build\ydkmac-cli.exe prepare @a 2>&1) } finally { [Console]::OutputEncoding = $oe }
if ($LASTEXITCODE) { throw "ydkmac-cli prepare が失敗: $($o -join ' ')" }
$line = $null
foreach ($l in $o) {
	if ("$l" -match '^\s+([A-Z][A-Z0-9_]*)=(.*)$') { Set-Item -Path "Env:$($Matches[1])" -Value $Matches[2] }
	elseif ("$l" -match '^\S+\\ydkd-xnu\.exe (.*)$') { $line = $Matches[1] }
}
if (-not $line) { throw "起こす行が読めない: $($o -join ' / ')" }
if ($ArmGpu) {
	$kg = "--kextdir=$repo\download\reims\kexts-gpu"
	if ($line -notmatch [regex]::Escape($kg)) { throw "起こす行に $kg が無い" }
	$line = $line.Replace($kg, "--kextdir=$repo\build\a64\kexts-gpu-arm")
	# 装置に arm64 のゲストとして答えさせる (arm64 の CoreAnimation は framebuffer fetch を使う。hostgpu.c)
	$env:YDK_GPU_GUEST_ARCH = 'arm64'
}
if (-not $Daily) { $line = $line.Replace("$repo\build\play-s3", $run)
$line = [regex]::Replace($line, ' --shadowdir=\S+', ''); $env:YDK_DSCVIEW = '0' }
if ($line -match [regex]::Escape("$repo\build\play-s3") -or $line -notmatch [regex]::Escape("--disk=$img")) { throw "起こす行がおかしい: $line" }
$env:YDK_INPUT_FILE = $in; $env:YDK_GUEST_RUN = '1'
foreach ($kv in $EnvVars) { $k, $v = $kv -split '=', 2; Set-Item "Env:$k" $v }
Set-Content "$log\cmd.txt" $line
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Text; using System.Runtime.InteropServices;
public static class FW {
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
function Save-Shot([string]$name) {
	$script:hw = [IntPtr]::Zero
	[FW]::EnumWindows({ param($w, $l) $q = 0; [void][FW]::GetWindowThreadProcessId($w, [ref]$q); $sb = New-Object System.Text.StringBuilder 256; [void][FW]::GetWindowText($w, $sb, 256)
			if ($q -eq $p.Id -and [FW]::IsWindowVisible($w) -and $sb.ToString() -match '^Reims vGPU') { $script:hw = $w }; $true }, [IntPtr]::Zero) | Out-Null
	if ($script:hw -eq [IntPtr]::Zero) { return }
	# 窓は DPI に合わせて描く (150% なら 1280x800 の窓が 1920x1200 の画素)。DPI を知らないままだと左上だけを写す
	[void][FW]::SetThreadDpiAwarenessContext([IntPtr]-4)
	$r = New-Object FW+R; [void][FW]::GetClientRect($script:hw, [ref]$r); if ($r.Ri -le 0) { return }
	$b = New-Object System.Drawing.Bitmap $r.Ri, $r.B; $g = [System.Drawing.Graphics]::FromImage($b); $dc = $g.GetHdc(); [void][FW]::PrintWindow($script:hw, $dc, 3); $g.ReleaseHdc($dc); $g.Dispose()
	$b.Save("$log\shot-$name.png"); $b.Dispose()
}
$con = "$log\console.log"
$p = Start-Process "$run\ydkd-xnu.exe" -ArgumentList $line -WorkingDirectory $run -NoNewWindow -PassThru -RedirectStandardOutput $con -RedirectStandardError "$log\play.log"
$null = $p.Handle; $t0 = Get-Date
Write-Host "起こした (pid $($p.Id))。記録 $log"
function Test-Con([string]$pat) { [bool](Select-String -Path $con -Pattern $pat -Quiet) }
function Send-In([string]$l, [double]$w = 1) { Add-Content $in $l; Start-Sleep -Milliseconds ([int]($w * 1000)) }
# システム終了を頼む。開いたままのアプリが「終了を中断しました」と止めることがあるので先に閉じ、終わらなければ閉じてもう一度頼む (強制終了はイメージに良くない)
function Stop-Guest {
	for ($i = 0; $i -lt 3 -and -not $p.HasExited; $i++) {
		Add-Content $in "Rpkill $(if ($i) { '-KILL' } else { '-TERM' }) -f '^(/System/Volumes/Preboot/Cryptexes/App)?(/System)?/Applications/'"; Start-Sleep 3
		Add-Content $in 'Rpkill -x UserNotificationCenter'; Start-Sleep 1; Add-Content $in 'S'; [void]$p.WaitForExit(70000)
	}
}
function Get-El { [int]((Get-Date) - $t0).TotalSeconds }
$lw = $null; $sent = 0; $dock = $null
while (-not $p.HasExited -and -not $dock -and (Get-El) -lt $MaxWait) {
	Start-Sleep 2
	if (-not $lw -and (Test-Con 'requested by: loginwindow')) { $lw = Get-El }
	if ($lw -and $env:YDK_INPUT_PASS -and (($sent -eq 0 -and (Get-El) -ge $lw + 15) -or ($sent -eq 1 -and (Get-El) -ge $lw + 60))) { foreach ($l in 'm640,716;c', 'P', 'd1c;u1c') { Send-In $l 2 }; $sent++ }
	if (Test-Con 'ydk_amfi: \d+ Dock ') { $dock = Get-El }
}
if ($dock) {
	Write-Host "Dock $dock 秒"; Start-Sleep 20; Save-Shot 'desktop'
	# 起動の前の様子、アプリの起動、その後のプロセスの一覧を共有フォルダへ。$After はアプリが出た後に走らせる追加の行
	$sh = @('cd /Volumes/ydk; exec >out.txt 2>&1', 'sw_vers; ls -la /Volumes/ydk/dyld | head -4', 'date; echo open', $(if ($App) { "open -a $App; echo rc-open-`$?; sleep 20; date" }),
		"ps -axo pid,ppid,stat,time,rss,command | grep -i '$App' | grep -v grep", 'echo done1 >done1.txt', "$After", "sleep $Stay", "ps -axo pid,ppid,stat,time,rss,command | grep -i '$App' | grep -v grep",
		'mkdir crash; find ~/Library/Logs/DiagnosticReports /Library/Logs/DiagnosticReports -name "*.ips" -mmin -8 -exec cp {} crash/ \;', 'echo done >done.txt')
	if ($Tour) {
		# 開いたアプリの pid は、包みの中の実行ファイルの道で探す。写すのはホスト: ゲストが shot-req に名前を書き、ホストが写して消す
		$sh = @('cd /Volumes/ydk; exec >out.txt 2>&1', 'sw_vers; date', 'wins() { osascript -l JavaScript /Volumes/ydk/wins.js "$1"; }', 'tour() {',
			'n="$1"; last="$2"; b=`ls -d "/System/Applications/$n.app" "/System/Applications/Utilities/$n.app" "/Applications/$n.app" "/System/Volumes/Preboot/Cryptexes/App/System/Applications/$n.app" 2>/dev/null | head -1`',
			'if [ -z "$b" ]; then echo "$n|無い" >>tour.txt; return; fi', 'x=`defaults read "$b/Contents/Info" CFBundleExecutable`; had=`pgrep -f "$b/Contents/MacOS/$x" | head -1`',
			'open "$b"; rc=$?', "sleep $TourWait", 'p=`pgrep -f "$b/Contents/MacOS/$x" | head -1`; a=`lsappinfo info -only arch "$p" 2>/dev/null | tr -d "\n"`',
			'echo "$n|open $rc|pid ${p:-なし}|前から ${had:-なし}|$a|`ps -o time=,rss= -p ${p:-0}`|窓 `wins ${p:-0}`" >>tour.txt', 'echo "$n" >shot-req; i=0; while [ -f shot-req ] && [ $i -lt 20 ]; do sleep 1; i=$((i+1)); done',
			'if [ -z "$last" ] && [ -n "$p" ] && [ -z "$had" ]; then kill -TERM $p; sleep 1; fi', '}')
		$names = @($Tour -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ })
		for ($i = 0; $i -lt $names.Count; $i++) { $sh += "tour '$($names[$i])' $(if ($i -eq $names.Count - 1) { 'last' })" }
		$sh += 'echo done1 >done1.txt', "$After", "sleep $Stay", 'mkdir crash; find ~/Library/Logs/DiagnosticReports /Library/Logs/DiagnosticReports -name "*.ips" -mmin -${CRASHMIN:-8} -exec cp {} crash/ \;', 'echo done >done.txt'
		$Stay += $names.Count * ($TourWait + 25)
	}
	# その pid の窓 (大きさと位置)。名前と違い、窓の一覧を見るのに許可は要らない
	[IO.File]::WriteAllText("$share\wins.js", @"
ObjC.import('CoreGraphics'); ObjC.import('Foundation');
function run(a) {
	var l = ObjC.deepUnwrap(ObjC.castRefToObject(`$.CGWindowListCopyWindowInfo(0, 0))), r = [];
	l.forEach(function (w) { var b = w.kCGWindowBounds; if (w.kCGWindowOwnerPID == a[0] && w.kCGWindowLayer == 0 && b.Width > 60 && b.Height > 60) r.push((w.kCGWindowIsOnscreen ? '' : '(隠れ)') + b.Width + 'x' + b.Height + '@' + b.X + ',' + b.Y); });
	return r.length ? r.join(' ') : 'なし';
}
"@.Replace("`r", ''))
	[IO.File]::WriteAllText("$share\go.sh", ($sh -join "`n") + "`n")
	Add-Content $in 'Rsh /Volumes/ydk/go.sh'; $s0 = Get-Date
	foreach ($t in $(if ($Tour) { @() } else { 5, 10, 20, 30 })) { while (((Get-Date) - $s0).TotalSeconds -lt $t) { Start-Sleep -Milliseconds 200 }; if ($p.HasExited) { break }; Save-Shot ('{0:d3}' -f $t) }
	$i = 0; foreach ($k in $Keys) { $i++; Send-In $k 2; Save-Shot "key$i" }
	while (-not $p.HasExited -and -not (Test-Path "$share\done.txt") -and ((Get-Date) - $s0).TotalSeconds -lt $Stay + $Limit) {
		Start-Sleep -Milliseconds 500
		if (Test-Path "$share\shot-req") { $n = "$(Get-Content "$share\shot-req" -TotalCount 1)".Trim(); if ($n) { Save-Shot "app-$n"; Remove-Item "$share\shot-req" -Force } }
		# ゲストが key-req に入力の行 (YDK_INPUT_FILE の書き方。例 de05b;d33;u33;ue05b で ⌘,) を書けば、送って消す
		if (Test-Path "$share\key-req") { $k = "$(Get-Content "$share\key-req" -TotalCount 1)".Trim(); if ($k) { Send-In $k 1; Remove-Item "$share\key-req" -Force } }
	}
	if (-not $p.HasExited) { Save-Shot 'end'; Stop-Guest }
} else { Write-Host 'デスクトップに来ない'; if (-not $p.HasExited) { Save-Shot 'nodesk'; Send-In 'S' 1 } }
if (-not $p.WaitForExit(240000)) { Write-Host '止まらないので、この台本が起こしたものだけを止める'; $p.Kill(); $p.WaitForExit() }
Write-Host "終了コード $($p.ExitCode) ($(Get-El) 秒)。記録 $log"
Get-ChildItem "$share\dyld" | Remove-Item -Recurse -Force # 固いリンクだけを消す (元は download\arm64 に残る)
if (Test-Path "$share\out.txt") { Get-Content "$share\out.txt" }
