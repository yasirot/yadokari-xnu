# 印の間の process の名前ごとの差 (ydkd-xnu の perf-name の行。-Perf の回)。主スレッドの user / kernel と trap、速い syscall も。
#   pwsh -File exp\stage3\namediff.ps1 20261211-214156 o2 w2 [上位の数]
param([string]$Run, [string]$From, [string]$To, [int]$Top = 15)
$p = "$PSScriptRoot\..\..\build\logs\daily\$Run\play-1.log"
$cols = 'R', 'W', 'X', 'I3', 'K', 'FN', 'FK', 'U', 'KC', 'NP', 'MU', 'MK', 'MTN', 'MTM', 'MFN', 'MFM'
function Read-Mark([string]$m) {
	$h = @{}
	foreach ($l in (Select-String -Path $p -Pattern "^ydkd-xnu: perf-name\t$m\t").Line) {
		$f = $l -split "`t"
		$o = @{}
		for ($i = 0; $i -lt $cols.Count; $i++) { $o[$cols[$i]] = [double]$f[3 + $i] }
		$h[$f[2]] = $o
	}
	$h
}
$a = Read-Mark $From; $b = Read-Mark $To
$out = foreach ($n in $b.Keys) {
	$o = $a[$n]; $x = $b[$n]
	$d = @{}; foreach ($c in $cols) { $d[$c] = $x[$c] - ($(if ($o) { $o[$c] } else { 0 })) }
	if ($d.K -le 0 -and $d.U -le 0) { continue }
	[pscustomobject]@{Name = $n; NP = $d.NP; PFr = $d.R; PFw = $d.W; PFx = $d.X; trapK = [Math]::Round($d.K); cpuU = [Math]::Round($d.U); cpuK = [Math]::Round($d.KC);
		mainU = [Math]::Round($d.MU); mainK = [Math]::Round($d.MK); mTrap = $d.MTN; mTrapMs = [Math]::Round($d.MTM); mFast = $d.MFN; mFastMs = [Math]::Round($d.MFM) }
}
$out | Sort-Object { $_.trapK + $_.cpuU } -Descending | Select-Object -First $Top | Format-Table -AutoSize | Out-String -Width 400
