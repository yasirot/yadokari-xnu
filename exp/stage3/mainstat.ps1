# quit-run の開く区間 (o<k>-w<k>) ごとに、名前の process の主スレッドの trap と速い syscall の回数と時間、user と kernel (Windows) の時間を出す。
# 窓の秒 (0.2 秒おきの写しで決まる) より細かく比べるため (perf-name の行。-Perf の回)。
#   pwsh -File exp\stage3\mainstat.ps1 20261212-072828 [Safari]
# 12-12 の夜からの記録 (perf-name が 23 欄) では、2 行目に往復の内訳を出す: 受け取り待ち (ydkproc が渡してから XNU が取るまで)、
# XNU の中、戻り (残り。ydkproc に返して user に戻るまで)。あわせてその process の全スレッドの実行の fault (PF-exec) の回数
param([string]$Run, [string]$Name = 'Safari')
$p = "$PSScriptRoot\..\..\build\logs\daily\$Run\play-1.log"
function Get-Row([string]$m) {
	$l = (Select-String -Path $p -Pattern "^ydkd-xnu: perf-name\t$m\t$([regex]::Escape($Name))\t").Line | Select-Object -First 1
	if ($l) { , ($l -split "`t") }
}
for ($k = 1; $k -le 9; $k++) {
	$a = Get-Row "o$k"; $b = Get-Row "w$k"
	if (-not $b) { break }
	if (-not $a) { $a = @(0) * $b.Count }
	$d = { param($i) [double]$b[$i] - [double]$a[$i] }
	"{0} o{1}-w{1}: trap {2,6} ({3,4:N0} ms、{4,4:N1} µs)  syscall {5,6} ({6,4:N0} ms)  主 user {7,5:N0} ms  主 kernel {8,4:N0} ms  合計 {9,5:N0} ms" -f $Run, $k,
		(& $d 15), (& $d 16), (1000 * (& $d 16) / [Math]::Max(1, (& $d 15))), (& $d 17), (& $d 18), (& $d 13), (& $d 14), ((& $d 16) + (& $d 18) + (& $d 13) + (& $d 14))
	if ($b.Count -ge 23) {
		$tn = [Math]::Max(1, (& $d 15)); $sn = [Math]::Max(1, (& $d 17))
		$tw = & $d 19; $tk = & $d 20; $tr = (& $d 16) - $tw - $tk
		$sw = & $d 21; $sk = & $d 22; $sr = (& $d 18) - $sw - $sk
		"    内訳 (1 回 µs): trap 待ち {0,4:N1} XNU {1,5:N1} 戻り {2,4:N1}  syscall 待ち {3,4:N1} XNU {4,5:N1} 戻り {5,4:N1}  (ms: trap {6:N0}/{7:N0}/{8:N0}、syscall {9:N0}/{10:N0}/{11:N0})  PF-exec {12}" -f
			(1000 * $tw / $tn), (1000 * $tk / $tn), (1000 * $tr / $tn), (1000 * $sw / $sn), (1000 * $sk / $sn), (1000 * $sr / $sn), $tw, $tk, $tr, $sw, $sk, $sr, (& $d 5)
	}
}
