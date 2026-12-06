# ゲストを走らせている間、ホストの混み具合を 10 秒ごとに TSV に書く (段 3 G4 の遅さの切り分け。install-stage3.md の 7.5)。
#   pwsh -File exp\stage3\hostsample.ps1 -Out <ファイル.tsv> -StopFile <drive.py の out>\STOP [-MinFreeCommitMB 2048]
# コミットの残り (CommitLimit - Committed) が MinFreeCommitMB を切ったら、まず StopFile と同じ所の input.txt に S を書いて
# ゲストにシステム終了を頼み、90 秒たっても動いていれば StopFile を作って drive.py に止めさせる。
# このマシンにはページファイルが無く、コミットの上限 = 物理メモリ。尽きるとゲストの panic だけでなく、ホストのほかの
# アプリの確保も失敗する (g4e の err=1455)
param([Parameter(Mandatory)][string]$Out, [Parameter(Mandatory)][string]$StopFile, [int]$MinFreeCommitMB = 2048,
	[int]$Every = 10)
$ErrorActionPreference = 'Continue'
$ctr = @('\Memory\Committed Bytes', '\Memory\Commit Limit', '\Memory\Available MBytes', '\Memory\Pages/sec',
	'\PhysicalDisk(_Total)\% Idle Time', '\PhysicalDisk(_Total)\Avg. Disk Queue Length',
	'\PhysicalDisk(_Total)\Disk Read Bytes/sec', '\PhysicalDisk(_Total)\Disk Write Bytes/sec',
	'\Processor(_Total)\% Processor Time')
# 末尾の 3 つは GPU のメモリ (Metal の段 1 / 2)。内蔵 GPU では GPU の確保がシステムのメモリから取られ、コミットに数えられるが
# プロセスの private には出ない (g11h: マップで 12 秒にコミットが 1.2 GB 増え、private は 60 MB)。
#   gpuSharedMB: 全アダプタの Shared Usage の和、xnuGpuMB / xnuGpuSharedMB: ydkd-xnu (reims-vgpu の Vulkan) の Total Committed / Shared Usage
"time`tcommitMB`tlimitMB`tavailMB`tpages/s`tdiskIdle%`tdiskQ`treadMB/s`twriteMB/s`tcpu%`tnproc`tprocPrivMB`tprocWSMB`txnuPrivMB`txnuWSMB`txnuCpuS`tnthreads`tgpuSharedMB`txnuGpuMB`txnuGpuSharedMB" |
	Set-Content -Encoding utf8 $Out
function Get-GpuSum([string[]]$paths) {
	$r = @{}
	foreach ($c in (Get-Counter $paths -ErrorAction SilentlyContinue).CounterSamples) {
		$k = ($c.Path -split '\\')[-1]; $r[$k] = [double]$r[$k] + $c.CookedValue
	}
	$r
}
$t0 = Get-Date
$stopped = $false
$asked = $null
while ($true) {
	$x = Get-Process ydkd-xnu -ErrorAction SilentlyContinue | Select-Object -First 1
	$s = (Get-Counter $ctr -ErrorAction SilentlyContinue).CounterSamples
	if (-not $s) { Start-Sleep $Every; continue }
	$v = @{}; foreach ($c in $s) { $v[($c.Path -split '\\')[-1]] = $c.CookedValue }
	$p = @(Get-Process ydkproc -ErrorAction SilentlyContinue)
	$commit = $v['committed bytes'] / 1MB; $limit = $v['commit limit'] / 1MB
	$nth = ($p | ForEach-Object { $_.Threads.Count } | Measure-Object -Sum).Sum
	$ga = Get-GpuSum @('\GPU Adapter Memory(*)\Shared Usage')
	$gx = if ($x) { Get-GpuSum @("\GPU Process Memory(pid_$($x.Id)_*)\Total Committed", "\GPU Process Memory(pid_$($x.Id)_*)\Shared Usage") } else { @{} }
	$row = @(
		[int]((Get-Date) - $t0).TotalSeconds, [int]$commit, [int]$limit, [int]$v['available mbytes'], [int]$v['pages/sec'],
		[int]$v['% idle time'], [math]::Round($v['avg. disk queue length'], 2), [math]::Round($v['disk read bytes/sec'] / 1MB, 1),
		[math]::Round($v['disk write bytes/sec'] / 1MB, 1), [int]$v['% processor time'], $p.Count,
		[int](($p | Measure-Object PrivateMemorySize64 -Sum).Sum / 1MB), [int](($p | Measure-Object WorkingSet64 -Sum).Sum / 1MB),
		$(if ($x) { [int]($x.PrivateMemorySize64 / 1MB) } else { 0 }), $(if ($x) { [int]($x.WorkingSet64 / 1MB) } else { 0 }),
		$(if ($x) { [int]$x.CPU } else { 0 }), $nth,
		[int]([double]$ga['shared usage'] / 1MB), [int]([double]$gx['total committed'] / 1MB), [int]([double]$gx['shared usage'] / 1MB))
	$row -join "`t" | Add-Content -Encoding utf8 $Out
	if (-not $stopped -and -not $asked -and $x -and ($limit - $commit) -lt $MinFreeCommitMB) {
		# まずゲストにシステム終了を頼む (入力のファイルに S。ファイルシステムを書き出して電源を切る)。90 秒たっても
		# 動いていれば STOP (いきなり止める)。入力のファイルが無ければすぐ STOP
		$in = Join-Path (Split-Path $StopFile) 'input.txt'
		if (Test-Path $in) {
			"# コミットの残り $([int]($limit - $commit)) MB < $MinFreeCommitMB MB: ゲストにシステム終了を頼む" | Add-Content -Encoding utf8 $Out
			Add-Content -Path $in -Value 'S'
			$asked = Get-Date
		} else {
			"# コミットの残り $([int]($limit - $commit)) MB < $MinFreeCommitMB MB: 止める" | Add-Content -Encoding utf8 $Out
			New-Item -ItemType File -Force $StopFile | Out-Null
			$stopped = $true
		}
	}
	if (-not $stopped -and $asked -and $x -and ((Get-Date) - $asked).TotalSeconds -gt 90) {
		"# システム終了を頼んで 90 秒たっても止まらない: 止める" | Add-Content -Encoding utf8 $Out
		New-Item -ItemType File -Force $StopFile | Out-Null
		$stopped = $true
	}
	if (($stopped -or $asked) -and -not $x) { break }
	if (-not $x -and ((Get-Date) - $t0).TotalSeconds -gt 120) { break }
	Start-Sleep $Every
}
