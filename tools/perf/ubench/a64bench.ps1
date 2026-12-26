# SPDX-License-Identifier: MIT
# ARM64 のプロセスを起こす速さを、小さな環境 (tests\a64\dyn.ps1) で本物の起動と同じ設定で測る (2026-12-23)。
#   pwsh -File tools\perf\ubench\a64bench.ps1 [-Os 26|27.3] [-Rounds 4] [-Cmds '/apple/ubench'] [-BuildDir build\ub-dev] [-Set 'K=V;K2=-']
# dyn.ps1 は ydkd-xnu に --a64= を渡さないので、main.c の --a64 の既定 (影、YDK_IDLE_SHORT_US=250 など) が入らない。ここで同じものを置く。
# 測る時に気を付けること:
# - YDK_IDLE_SHORT_US が無いと 0 と同じ。27.3 の fork は p50 0.9 ms と 3〜6 ms の回に割れる (26 はほぼ割れない)
# - YDK_A64_AOT=0 だと fork の子が親のコードを毎回変換し直し、fork が 2 ms ほど重くなる。ここでは build\a64\a64bench-<Os>-<BuildDir の名前>.aot (64 MB) を置き場にして回の間で残し、
#   初めに空回しを -Warm 回する (本物の起動は温まった jit.aot を使う。空の置き場では fork+exec が 1 ms ほど重い)
# - P コアと E コアが混ざった CPU では、fork の親と子が別の種類に乗った回だけ、写すページが 1 枚 1 → 4 µs になる (fork 1 回に 0.1 ms ほど)。版を比べる時は -Cores P
#   (この台本と、ここから起こすものだけを P コアに限る。ふだんの速さは -Cores all で見る)
# 結果は「[タグ] 行 | 行」。-Set の値に - を書くとその環境変数を消す
param([string]$Os = '27.3', [int]$Rounds = 4, [string]$Cmds = '/apple/ubench', [string]$BuildDir = 'build\ub-dev', [string]$Pfx = 'a64b', [string]$Set = '', [int]$Warm = 1, [string]$BootArgs = '', [ValidateSet('all', 'P', 'E')][string]$Cores = 'all')
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path; Set-Location $repo
if ($Os -eq '26') {
	$cache = (Resolve-Path "download\arm64\$((Get-ChildItem 'download\arm64' -Directory -Filter 'dyld-*' | Sort-Object Name -Descending | Select-Object -First 1).Name)").Path
	$lib = 'build\a64\sys\lib'; $root = "$repo\build\aot"
} else {
	$base = Split-Path -Parent (Get-Content 'download\macos-image.txt' -TotalCount 1).Trim().Trim('"')
	$cache = Join-Path $base "ipsw-$Os\arm64"; $lib = 'build\a64\lib27'; $root = "$repo\build\aot\ipsw-$Os"
}
foreach ($p in $cache, $lib, $root, "$BuildDir\ydkd-xnu.exe") { if (-not (Test-Path $p)) { throw "無い: $p" } }
# main.c の --a64= の既定と同じ (YDK_A64_AOT と YDK_A64_AOTROOT は置き場所だけ違う)
$envs = [ordered]@{ YDK_A64_CACHE = $cache; YDK_A64_AOTROOT = $root; YDK_A64_SHADOW = '1'; YDK_A64_SHADOW_DC = '1'; YDK_A64_TBFIX_K = '1'; YDK_A64_DMAP = '1';
	YDK_A64_LOOP_PROMO = '1'; YDK_A64_JC_KEEP = '1'; YDK_UPROC_BELOW_NORMAL = '1'; YDK_IDLE_SHORT_US = '250'; YDK_A64_TBFIX = '1' }
foreach ($kv in ($Set -split ';' | Where-Object { $_ })) { $k, $v = $kv -split '=', 2; $envs[$k] = $v }
if ($Cores -ne 'all') {
	Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices;
public static class YdkCores {
	[DllImport("kernel32.dll")] static extern bool GetLogicalProcessorInformationEx(int r, IntPtr b, ref int l);
	/* EfficiencyClass が cls のコアのマスク (RelationProcessorCore。先頭のグループだけ) */
	public static long Mask(int cls) {
		int l = 0; GetLogicalProcessorInformationEx(0, IntPtr.Zero, ref l);
		IntPtr b = Marshal.AllocHGlobal(l); GetLogicalProcessorInformationEx(0, b, ref l);
		long o = 0;
		for (int p = 0; p < l; p += Marshal.ReadInt32(b, p + 4)) if (Marshal.ReadByte(b, p + 9) == cls) o |= Marshal.ReadInt64(b, p + 32);
		Marshal.FreeHGlobal(b); return o;
	}
}
"@
	$p1 = [YdkCores]::Mask(1)
	if ($p1 -eq 0) { throw 'P コアと E コアの区別が無い CPU (-Cores all で)' }
	$oldAff = (Get-Process -Id $PID).ProcessorAffinity
	(Get-Process -Id $PID).ProcessorAffinity = [IntPtr]$(if ($Cores -eq 'P') { $p1 } else { [YdkCores]::Mask(0) })
}
$saved = @{}
foreach ($k in @($envs.Keys) + 'YDK_A64_AOT') { $saved[$k] = [Environment]::GetEnvironmentVariable($k) }
try {
	foreach ($k in $envs.Keys) { [Environment]::SetEnvironmentVariable($k, $(if ($envs[$k] -eq '-') { $null } else { $envs[$k] })) }
	if (-not $envs.Contains('YDK_A64_AOT')) { $env:YDK_A64_AOT = "$repo\build\a64\a64bench-$Os-$(Split-Path -Leaf $BuildDir).aot" }
	for ($r = -$Warm; $r -lt $Rounds; $r++) {
		$tag = if ($r -lt 0) { "$Pfx-$Os-warm" } else { "$Pfx-$Os-$r" }
		pwsh -NoProfile -File tests\a64\dyn.ps1 -BuildDir $BuildDir -Tag $tag -Cache $cache -Lib $lib -Ok '*' -Mem 4096 -Watchdog 300 `
			-BootArgs "ydk_a64_shadow=1 ydk_a64_tbfix_k=1 ydk_a64_fast=1 $BootArgs" -Cmds $Cmds | Out-Null
		$l = Select-String -Path "build\a64\run-$tag\out.txt" -Pattern 'fedist: fork_|ubench: (fork|posix)' | ForEach-Object { $_.Line.Trim() -replace '\s+', ' ' }
		if ($r -ge 0) { "[$tag] " + ($l -join ' | ') }
	}
} finally {
	foreach ($k in $saved.Keys) { [Environment]::SetEnvironmentVariable($k, $saved[$k]) }
}
