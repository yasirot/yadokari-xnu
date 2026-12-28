# SPDX-License-Identifier: MIT
# boot-ios.ps1 で起動した iOS に入力を順に送る。ホーム画面 (Dock の電話のアイコンの緑) が出るのを待ち、-Steps を 1 行ずつ送る。
#   -LogDir: build\logs\ios-<Tag>。-Steps: 「待つ秒|名前|入力」。送った時刻 (画面の写しの番号に近い) を drive.log に書く。
#   最後に S (電源を切る) を送る
param([Parameter(Mandatory)][string]$LogDir, [int]$HomeTimeout = 360, [int]$Settle = 15, [Parameter(Mandatory)][string[]]$Steps)
$ErrorActionPreference = 'Stop'
$in = Join-Path $LogDir 'input.txt'; $log = Join-Path $LogDir 'drive.log'
function Get-FbSec {
	$n = Get-ChildItem $LogDir -Filter 'fb-*.bmp' -ErrorAction SilentlyContinue | ForEach-Object { if ($_.Name -match 'fb-(\d+)') { [int]$Matches[1] } } | Measure-Object -Maximum
	if ($n.Count) { [int]$n.Maximum } else { 0 }
}
# 1200x2600 の写し (32 bit の BMP) の (105,2462) が電話のアイコンの緑か
function Test-HomeShown {
	$f = Get-ChildItem $LogDir -Filter 'fb-*.bmp' -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -Skip 1 -First 1
	if (-not $f) { return $false }
	$fs = [IO.File]::Open($f.FullName, 'Open', 'Read', 'ReadWrite')
	try {
		$h = New-Object byte[] 54; [void]$fs.Read($h, 0, 54)
		$off = [BitConverter]::ToInt32($h, 10); $w = [BitConverter]::ToInt32($h, 18); $ht = [BitConverter]::ToInt32($h, 22)
		$y = if ($ht -lt 0) { 2462 } else { $ht - 1 - 2462 }
		$p = New-Object byte[] 4; [void]$fs.Seek($off + ([long]$y * $w + 105) * 4, 'Begin'); [void]$fs.Read($p, 0, 4)
	} finally { $fs.Dispose() }
	$p[1] -gt 150 -and $p[0] -lt 140 -and $p[2] -lt 140
}
$limit = (Get-Date).AddSeconds($HomeTimeout)
while (-not (Test-HomeShown)) {
	if ((Get-Date) -gt $limit) { Add-Content $log 'home not reached'; throw "ホーム画面が $HomeTimeout 秒までに出ない ($LogDir)" }
	Start-Sleep -Seconds 1
}
Add-Content $log ("{0} home shown" -f (Get-FbSec))
Start-Sleep -Seconds $Settle
foreach ($s in $Steps) {
	$w, $name, $cmd = $s -split '\|', 3
	Add-Content $in $cmd
	Add-Content $log ("{0} {1} {2}" -f (Get-FbSec), $name, $cmd)
	Start-Sleep -Seconds ([int]$w)
}
Add-Content $in 'S'
Add-Content $log ("{0} shutdown" -f (Get-FbSec))
