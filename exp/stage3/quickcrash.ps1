param([string]$BootArgs = '', [int]$Secs = 110)
# 起こして $Secs 秒で WindowServer などの落ち方だけ見る (ログインも入れる)。見終わったら止める
Set-Location G:\yadokari-xnu
foreach ($l in Get-Content '.env') {
	if ($l -match '^\s*user\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_USER = $Matches[1] }
	elseif ($l -match '^\s*pass\s*=\s*(.*?)\s*$') { $env:YDK_INPUT_PASS = $Matches[1] }
}
$t0 = Get-Date
$a = @('-NoProfile', '-File', 'tools\start-macos.ps1', '-Fast', '-NoRestart')
if ($BootArgs) { $a += @('-BootArgs', "`"$BootArgs`"") }
$p = Start-Process pwsh -ArgumentList $a -PassThru -WindowStyle Minimized
Start-Sleep 5
$d = (Get-ChildItem build\logs\daily | Sort-Object Name -Descending | Select-Object -First 1).FullName
$in = Join-Path $d 'input.txt'
$lw = $null; $sent = 0; $dock = $null
while (((Get-Date) - $t0).TotalSeconds -lt $Secs) {
	Start-Sleep 2
	$el = ((Get-Date) - $t0).TotalSeconds
	if (-not $lw -and (Select-String -Path "$d\console-1.log" -Pattern 'requested by: loginwindow' -Quiet)) { $lw = $el }
	if (-not $dock -and $lw -and (($sent -eq 0 -and $el -ge $lw + 15) -or ($sent -eq 1 -and $el -ge $lw + 60))) {
		foreach ($l in 'm640,716;c', 'P', 'd1c;u1c') { Add-Content $in $l; Start-Sleep 2 }; $sent++
	}
	if (-not $dock -and (Select-String -Path "$d\console-1.log" -Pattern 'ydk_amfi: \d+ Dock ' -Quiet)) { $dock = $el }
}
Get-Process ydkd-xnu -ErrorAction SilentlyContinue | Where-Object Path -like '*yadokari-xnu\build\play-s3*' | Stop-Process -Force
Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
$c = @(Select-String -Path "$d\console-1.log" -Pattern 'ydk_exit: .*signal (4|5|6|10|11)\b')
"記録 $(Split-Path $d -Leaf)、Dock $(if ($dock) { [int]$dock } else { '-' }) 秒、落ちたプロセス $($c.Count): " + (($c | ForEach-Object { ($_.Line -split ' ')[3] } | Group-Object | ForEach-Object { "$($_.Name)x$($_.Count)" }) -join ' ')
