# ゲストのターミナルでコマンドを打たせ、結果をゲストのホームの ~/ydk に書かせて、止めた後にイメージ (データのボリューム) から
# 記録のフォルダへ取り出す (調べるため。ネットワークでホストへ送らない: slirp はホストのループバックに届かない作り)。
#   pwsh -File exp\stage3\guest-cmds.ps1 -Cmds <1 行 1 コマンドのファイル> [-Wait 60] [-Fetch 名前,名前 (1 つの文字列)]
#     [-Extra '-RealAmfi','-NoGpu' (start-macos.ps1 に足す引数)] [-Settle 秒 (デスクトップの後に待つ。既定 20)]
# コマンドは台本の項目の区切り (;) と、打つ道具が持たない文字を使わない。各行の後に Enter を打ち、-Wait 秒待つ (行の頭に
# 「#秒 」と書けばその行だけ待つ秒を変える)。-Fetch は ~/ydk の中のファイルの名前 (取り出して記録のフォルダに置く)。
# 「!」で始まる行は入力のファイルの項目をそのまま送る (⌘S は !de05b;d1f;u1f;ue05b、パスワードは !P、Return は !d1c;u1c)
# -Finder (12-12): ターミナルを Spotlight でなく Finder の ⌘⇧G (/System/Applications/Utilities/Terminal.app → Return → ⌘O) で開く
# (12-12 の夕方から ⌘Space で Terminal が起動しない。181028)。デスクトップをクリックして Finder を前に出してから打つ
param([Parameter(Mandatory = $true)][string]$Cmds, [int]$Wait = 20, [string]$Fetch = '', [int]$MaxWait = 900, [string[]]$Extra = @(), [int]$Settle = 20,
	[switch]$Finder)
$FetchList = @($Fetch -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ }) # [string] の引数に配列を入れると 1 つの文字列に戻るので別の名前
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
$lines = Get-Content $Cmds | Where-Object { $_.Trim() -ne '' }
foreach ($l in $lines) { if ($l.Contains(';') -and -not (($l -replace '^#\d+\s+', '').StartsWith('!'))) { throw "コマンドに ; は使えない: $l" } }
$auto = $false
if (Test-Path '.env') {
	foreach ($l in Get-Content '.env') {
		if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
		elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1]; $auto = $true }
	}
}
$old = @(Get-ChildItem 'build\logs\daily' -Directory -ErrorAction SilentlyContinue | ForEach-Object Name)
$proc = Start-Process pwsh -ArgumentList (@('-NoProfile', '-File', (Resolve-Path 'tools\start-macos.ps1').Path, '-Fast') + $Extra) -PassThru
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
function Send-In([string]$line, [double]$sec = 1) { Add-Content -Path $in -Value $line; Start-Sleep -Milliseconds ([int]($sec * 1000)) }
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
	# -Settle: デスクトップの後に待つ秒 (共有のドライブをローカルで付けると、Spotlight の欄が出るのが遅れて、打つ文字が Finder に
	# 行くことがある。12-05)
	Write-Host ("Dock {0:N0} 秒。{1} 秒待ってからターミナルで打つ" -f $dock, $Settle)
	Start-Sleep $Settle
	if ($Finder) {
		Send-In 'm300,600;c' 2                   # デスクトップの左下の空いた所 (Finder を前に。右上は共有のボリュームの絵柄)
		Send-In 'de05b;d2a;d22;u22;u2a;ue05b' 3  # ⌘⇧G (フォルダへ移動)
		Send-In 't/System/Applications/Utilities/Terminal.app' 1
		Send-In 'd1c;u1c' 3                      # Terminal.app を選んだ Utilities の窓
		Send-In 'de05b;d18;u18;ue05b' 10         # ⌘O
	} else {
		Send-In 'de05b;d39;u39;ue05b' 4
		Send-In 'tTerminal' 2
		Send-In 'd1c;u1c' 10
	}
	foreach ($l in $lines) {
		$w = $Wait
		if ($l -match '^#(\d+)\s+(.*)$') { $w = [int]$Matches[1]; $l = $Matches[2] }
		if ($l.StartsWith('!')) {
			# 「!」で始まる行は入力のファイルの項目をそのまま送る (Enter を足さない)。例 !de05b;d1f;u1f;ue05b = ⌘S、
			# !tabc = abc を打つ、!P = パスワードを打つ、!d1c;u1c = Return
			$raw = $l.Substring(1)
			Write-Host "送る ($w 秒): $(if ($raw -eq 'P') { 'P (パスワード)' } else { $raw })"
			Send-In $raw $w
			continue
		}
		Write-Host "打つ ($w 秒): $l"
		Send-In ('t' + $l + '\n') $w
	}
	Add-Content -Path $in -Value 'S'
}
$proc.WaitForExit(600000) | Out-Null
# 止めた後: ゲストのホームの ~/ydk からファイルを取り出す (データのボリュームは封印されていないので apfsr.py で読める)
if ($FetchList.Count) {
	$img = (Get-Content 'download\macos-image.txt' -TotalCount 1).Trim().Trim('"')
	$info = @{}
	foreach ($l in @(python -I exp\stage3\apfsr.py $img bootinfo 2>&1)) { if ("$l" -match '^(\w+)=(.*)$') { $info[$Matches[1]] = $Matches[2] } }
	if ($info.off) { $env:APFSR_OFF = $info.off }
	$user = if ($env:YDK_INPUT_USER) { $env:YDK_INPUT_USER } else { 'tomo' }
	foreach ($f in $FetchList) {
		$out = Join-Path $log.FullName "guest-$f"
		$r = @(python -I exp\stage3\apfsr.py $img get "$($info.name) - Data" "/Users/$user/ydk/$f" $out 2>&1)
		if (Test-Path $out) { Write-Host ("取り出した: {0} ({1:N0} バイト)" -f $out, (Get-Item $out).Length) } else { Write-Host "取り出せない: $f ($($r -join ' '))" }
	}
}
