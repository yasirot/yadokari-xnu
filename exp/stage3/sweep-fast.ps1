# Fast mode のつまみを 1 つずつ外して、どれが得でどれが損かを 1 回の流れで測る (12-13)。
#   段 A: 小さな環境 (tools/perf/ubench/run-guest.ps1) の ubench。XNU の起動の引数と ydkd-xnu の環境変数を 1 つずつ外す
#   段 B: macOS 全体 (exp/stage3/cmd-run.ps1 + bench-compile.zsh)。コンパイルの秒と、ゲストの中の ubench。全体でしか出ないつまみ
# 既定の回 (base) を間に挟み、揺れの幅を見る。結果は build/logs/sweep-<日時>/ に A.tsv、B.tsv と、まとめの summary.txt
#   pwsh -File exp\stage3\sweep-fast.ps1 [-SkipA] [-SkipB]
param([switch]$SkipA, [switch]$SkipB)
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
$o = "build/logs/sweep-$(Get-Date -Format 'yyyyMMdd-HHmmss')"; New-Item -ItemType Directory -Force $o | Out-Null
$fastEnv = [ordered]@{ YDK_UNMAP_KNOWN = '1'; YDK_PH_KNOWN = '1'; YDK_UPROT = '1'; YDK_BIGVIEW = '2'; YDK_BIGPH = '1'; YDK_SPARE_THREAD = '1'
	YDK_RAM_TOUCH = '2'; YDK_SPARE = '32'; YDK_SPARE_WORKERS = '6'; YDK_SPARE_LOWPRIO = '1'; YDK_PROC_REUSE = '2'; YDK_GS_MOVE = '1'
	YDK_THREAD_POOL = '4'; YDK_GS_ABS = '1'; YDK_IDLE_CLAIM = '1'; YDK_IDLE_SPINNERS = '2'; YDK_VAD_TRACK = '1' }
# 小さな環境の既定 (Fast mode の起動の引数のうち、小さな環境で意味のあるもの。12-15 に src/launcher/ydkmac.c の v41 の Fast mode に合わせた。
# 共有キャッシュのビューは run-guest.ps1 が既定で入れる)
$baseBa = 'ydk_srreplay_file=1 ydk_faround_file=1 ydk_srreplay_fork=1 ydk_contig=1 ydk_famax=256 ydk_resfast=1 ydk_protfault=1 ydk_mmapfault=1 ydk_stackfault=3 ydk_srreplay_probe=32 ydk_bigrun=1 ydk_facow=1 ydk_forkcow=1 ydk_kslot=1 ydk_kspin_adapt=1 ydk_pollclaim=1 ydk_shadow_byname=1 ydk_dckeep=1'
function Get-Ba([string]$off) {
	if (-not $off) { return $baseBa }
	$n = ($off -split '=')[0]
	((($baseBa -split ' ') | Where-Object { ($_ -split '=')[0] -ne $n }) + $off) -join ' '
}
# 段 A の組: 名前 → @{ ba = 外す起動の引数 (name=0)、env = 変える環境変数 }
$A = [ordered]@{}
foreach ($b in 'ydk_faround=0', 'ydk_contig=0', 'ydk_bigrun=0', 'ydk_facow=0', 'ydk_faround_file=0', 'ydk_srreplay_file=0', 'ydk_srreplay_fork=0',
	'ydk_protfault=0', 'ydk_mmapfault=0', 'ydk_stackfault=0', 'ydk_resfast=0') { $A[$b] = @{ ba = $b; env = @{} } }
foreach ($e in 'YDK_UNMAP_KNOWN', 'YDK_PH_KNOWN', 'YDK_UPROT', 'YDK_BIGVIEW', 'YDK_BIGPH', 'YDK_SPARE_THREAD', 'YDK_RAM_TOUCH', 'YDK_SPARE', 'YDK_THREAD_POOL') {
	$A["$e=0"] = @{ ba = ''; env = @{ $e = '0' } }
}
$names = 'getppid', 'stat', 'open_read4k_close', 'mmap_anon_4MB', 'fault_anon_write/page', 'munmap_4MB_touched', 'fault_file_read/page',
	'pthread_create_join', 'fork_exit_wait', 'fork_exec_wait', 'posix_spawn_wait'
function Read-Ub([string]$f) {
	$h = @{}
	if (Test-Path $f) { foreach ($l in (Select-String -Path $f -Pattern '^ubench: (\S+)\s+\d+\s+([\d.]+)')) { $h[$l.Matches[0].Groups[1].Value] = [double]$l.Matches[0].Groups[2].Value } }
	$h
}
if (-not $SkipA) {
	$order = New-Object System.Collections.Generic.List[string]
	$i = 0
	foreach ($k in $A.Keys) { if ($i % 5 -eq 0) { $order.Add('base') }; $order.Add($k); $i++ }
	$order.Add('base')
	$rows = New-Object System.Collections.Generic.List[object]
	$bn = 0
	foreach ($k in $order) {
		$env0 = @{}
		foreach ($kv in $fastEnv.GetEnumerator()) { Set-Item "env:$($kv.Key)" $kv.Value }
		$ba = $baseBa
		$tag = $k
		if ($k -eq 'base') { $bn++; $tag = "base$bn" } else {
			$ba = if ($A[$k].ba) { Get-Ba $A[$k].ba } else { $baseBa }
			foreach ($kv in $A[$k].env.GetEnumerator()) { Set-Item "env:$($kv.Key)" $kv.Value }
		}
		$f = Join-Path $o ("A-" + ($tag -replace '[=/]', '_') + '.txt')
		pwsh -NoProfile -File tools\perf\ubench\run-guest.ps1 -Bin build\ubench -Out $f -BootArgs $ba -Watchdog 150 2>&1 | Out-Null
		$h = Read-Ub $f
		$r = [ordered]@{ run = $tag }; foreach ($n in $names) { $r[$n] = $h[$n] }
		$rows.Add([pscustomobject]$r)
		Write-Host ("A {0}: spawn {1} fork_exec {2} anon {3} munmap {4}" -f $tag, $h['posix_spawn_wait'], $h['fork_exec_wait'], $h['fault_anon_write/page'], $h['munmap_4MB_touched'])
	}
	$rows | Export-Csv -Delimiter "`t" -NoTypeInformation (Join-Path $o 'A.tsv')
}
foreach ($kv in $fastEnv.GetEnumerator()) { Remove-Item "env:$($kv.Key)" -ErrorAction SilentlyContinue }
if (-not $SkipB) {
	# 段 B: Fast mode のまま (ランチャーが Fast mode の値を持つ)。-BootArgs は同じ名前の Fast mode の値を抜いてから足す (12-12 のランチャーの直し)
	$B = 'base', 'ydk_faround_file=0', 'ydk_shadow_byname=0', 'ydk_klcache=0', 'base', 'ydk_ingest_deps=0', 'ydk_srreplay_file=0', 'ydk_facow=0', 'base',
		'ydk_mmapfault=0', 'ydk_protfault=0', 'ydk_srreplay_fork=0', 'base'
	$rows = New-Object System.Collections.Generic.List[object]
	$bn = 0
	foreach ($k in $B) {
		$tag = if ($k -eq 'base') { $bn++; "base$bn" } else { $k }
		$a = @('-NoProfile', '-File', 'exp\stage3\cmd-run.ps1', '-Script', 'exp\stage3\bench-compile.zsh', '-Files', 'tools\perf\ubench\ubench.c,exp\stage3\bench-t.swift,build\ubench\ubench', '-Settle', '10', '-Timeout', '600')
		if ($k -ne 'base') { $a += @('-BootArgs', $k) }
		$out = pwsh @a 2>&1
		$rec = ($out | Select-String -Pattern '^記録: (\S+)' | Select-Object -First 1)
		$dir = if ($rec) { $rec.Matches[0].Groups[1].Value } else { '' }
		$r = [ordered]@{ run = $tag; dir = $dir }
		$lines = if ($dir -and (Test-Path "$dir\out.txt")) { Get-Content "$dir\out.txt" } else { @() }
		foreach ($t in 'clang_version', 'clang_O2', 'swiftc_O') {
			$v = @($lines | Where-Object { $_ -match "^$t ([\d.]+)" } | ForEach-Object { [double]($_ -split ' ')[1] })
			$r["${t}_1st"] = if ($v.Count) { $v[0] } else { $null }
			$w = @($v | Select-Object -Skip 1 | Sort-Object)
			$r["${t}_med"] = if ($w.Count) { $w[[int][Math]::Floor(($w.Count - 1) / 2)] } else { $null }
		}
		foreach ($n in $names) { $r["ub_$n"] = $null } # 列をそろえる (Export-Csv は 1 行目の列だけを書く)
		foreach ($l in $lines) { if ($l -match '^ub (\S+) ([\d.]+)' -and $r.Contains("ub_$($Matches[1])")) { $r["ub_" + $Matches[1]] = [double]$Matches[2] } }
		$con = if ($dir) { Join-Path $dir 'console-1.log' } else { '' }
		$r['crash'] = if ($con -and (Test-Path $con)) { @(Select-String -Path $con -Pattern 'ydk_exit: pid \d+ .+ signal (4|5|6|10|11)\s*$').Count } else { $null }
		$r['done'] = [bool]($out | Select-String -Pattern 'スクリプト: 終わった')
		$rows.Add([pscustomobject]$r)
		Write-Host ("B {0}: clang_version {1} clang_O2 {2} swiftc {3} spawn {4} crash {5} done {6}" -f $tag, $r['clang_version_med'], $r['clang_O2_med'], $r['swiftc_O_med'], $r['ub_posix_spawn_wait'], $r['crash'], $r['done'])
	}
	$rows | Export-Csv -Delimiter "`t" -NoTypeInformation (Join-Path $o 'B.tsv')
}
Write-Host "結果: $o"
