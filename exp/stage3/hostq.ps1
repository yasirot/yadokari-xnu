# 回の host の静かさ (host.tsv の t=60〜220 の pages/s と readMB/s の平均)。ほかの仕事 (ESET の走査など) がディスクを読んでいた回は
# 比べに使わない (12-11 の 224644 は pages/s 1.7 万、readMB/s 65。静かな回は 2〜4 千、8〜16)。
#   pwsh -File exp\stage3\hostq.ps1 20261211-224644
param([string]$Run)
$r = Import-Csv "$PSScriptRoot\..\..\build\logs\daily\$Run\host.tsv" -Delimiter "`t" | Where-Object { [int]$_.time -ge 60 -and [int]$_.time -le 220 }
"{0} host pages/s {1:N0}、readMB/s {2:N1}" -f $Run, ($r | Measure-Object 'pages/s' -Average).Average, ($r | Measure-Object 'readMB/s' -Average).Average
