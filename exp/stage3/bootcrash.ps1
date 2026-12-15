param([string]$BootArgs = '', [int]$Wait = 90, [ValidateSet('debug', 'veh', 'hybrid')][string]$Trap = 'debug')
# フル起動で落ちたプロセスを数える (GUI の操作なし): ログイン (quit-run と同じ入力) して Dock が出てから $Wait 秒待ち、電源を切る
# -Trap: トラップの受け方 (start-macos.ps1 の -Trap。12-15 に足した。todo の hybrid-promote)
Set-Location G:\yadokari-xnu
foreach ($l in Get-Content '.env') {
	if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
	elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1] }
}
$t0 = Get-Date
$a = @('-NoProfile', '-File', 'tools\start-macos.ps1', '-Fast', '-NoRestart', '-Trap', $Trap)
if ($BootArgs) { $a += @('-BootArgs', "`"$BootArgs`"") }
$p = Start-Process pwsh -ArgumentList $a -PassThru -WindowStyle Minimized
Start-Sleep 5
$d = (Get-ChildItem build\logs\daily | Sort-Object Name -Descending | Select-Object -First 1).FullName
$in = Join-Path $d 'input.txt'
function Test-Con([string]$pat) { Select-String -Path "$d\console-1.log" -Pattern $pat -Quiet }
$lw = $null; $sent = 0; $dock = $null
while (-not $p.HasExited) {
	Start-Sleep 2
	$el = ((Get-Date) - $t0).TotalSeconds
	if ($el -gt 500) { break }
	if (-not $lw -and (Test-Con 'requested by: loginwindow')) { $lw = $el }
	if (-not $dock -and $lw -and (($sent -eq 0 -and $el -ge $lw + 15) -or ($sent -eq 1 -and $el -ge $lw + 60))) {
		foreach ($l in 'm640,716;c', 'P', 'd1c;u1c') { Add-Content $in $l; Start-Sleep 2 }; $sent++
	}
	if (-not $dock -and (Test-Con 'ydk_amfi: \d+ Dock ')) { $dock = $el }
	if ($dock -and $el -ge $dock + $Wait) { Add-Content $in 'S'; break }
}
$p.WaitForExit(240000) | Out-Null
if (-not $p.HasExited) { Get-Process ydkd-xnu -ErrorAction SilentlyContinue | Where-Object Path -like '*yadokari-xnu\build\play-s3*' | Stop-Process -Force }
$c = @(Select-String -Path "$d\console-1.log" -Pattern 'ydk_exit: .*signal (4|5|6|10|11)\b')
"記録 $d、Dock $(if ($dock) { [int]$dock } else { '-' }) 秒、落ちたプロセス $($c.Count)"
$c | ForEach-Object { $_.Line } | Select-Object -First 15
Select-String -Path "$d\console-1.log" -Pattern 'ydk_fc: 無名' | Select-Object -Last 1 | ForEach-Object { $_.Line }
Select-String -Path "$d\launcher.txt" -Pattern '終了コード' | ForEach-Object { $_.Line }
