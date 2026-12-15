# 小さな環境の ubench で、いくつもの組を 1 回ずつ流し、既定 (base) との比を 1 枚の表にする (12-13)。1 回 約 10 秒。
# 組は「名前|足す起動の引数|環境変数=値;環境変数=値」の文字列 (足す引数は同じ名前の既定の値を置き換える)。base は間に挟む。
#   pwsh -File exp\stage3\ubsweep.ps1 -Variants 'destroy||YDK_DESTROY_ASYNC=1','upid|ydk_upid_unlock=1|' [-Only 'fork posix dlopen'] [-BaseEvery 4]
#   [-BuildDir <xnu.dylib と ydkd-xnu.exe のあるフォルダ>] [-Trap debug|veh|hybrid] [-Out <フォルダ>]
# 既定 (base) は Fast mode のうち小さな環境で意味のあるもの (sweep-fast.ps1 と同じ)。結果は <Out>/table.txt と各回の .txt
param([string[]]$Variants = @(), [string]$Only = '', [int]$BaseEvery = 4, [string]$BuildDir = '', [string]$Trap = 'debug', [string]$Out = '',
	[string]$BaseBootArgs = '', [string]$BaseEnv = '')
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if (-not $Out) { $Out = "build/logs/ubsweep-$(Get-Date -Format 'yyyyMMdd-HHmmss')" }
New-Item -ItemType Directory -Force $Out | Out-Null
$Variants = @($Variants | ForEach-Object { $_ -split ',(?=[^|,]*\|)' } | Where-Object { $_ })
$fastEnv = [ordered]@{ YDK_UNMAP_KNOWN = '1'; YDK_PH_KNOWN = '1'; YDK_UPROT = '1'; YDK_BIGVIEW = '2'; YDK_BIGPH = '1'; YDK_SPARE_THREAD = '1'
	YDK_RAM_TOUCH = '2'; YDK_SPARE = '32'; YDK_SPARE_WORKERS = '6'; YDK_SPARE_LOWPRIO = '1'; YDK_PROC_REUSE = '2'; YDK_GS_MOVE = '1'
	YDK_THREAD_POOL = '4'; YDK_GS_ABS = '1'; YDK_IDLE_CLAIM = '1'; YDK_IDLE_SPINNERS = '2'; YDK_VAD_TRACK = '1' }
foreach ($kv in ($BaseEnv -split ';' | Where-Object { $_ })) { $k, $v = $kv -split '=', 2; $fastEnv[$k] = $v }
# 12-15: base を src/launcher/ydkmac.c の Fast mode (v41) に合わせた (前は 12-12 の形のまま)。共有キャッシュのビューは run-guest.ps1 が既定で入れる
$baseBa = 'ydk_srreplay_file=1 ydk_faround_file=1 ydk_srreplay_fork=1 ydk_contig=1 ydk_famax=256 ydk_resfast=1 ydk_protfault=1 ydk_mmapfault=1 ydk_stackfault=3 ydk_srreplay_probe=32 ydk_bigrun=1 ydk_facow=1 ydk_forkcow=1 ydk_kslot=1 ydk_kspin_adapt=1 ydk_pollclaim=1 ydk_shadow_byname=1 ydk_dckeep=1'
if ($BaseBootArgs) { $baseBa = "$baseBa $BaseBootArgs" }
function Join-Ba([string]$a, [string]$b) {
	$names = @($b -split ' ' | Where-Object { $_ } | ForEach-Object { ($_ -split '=')[0] })
	((@($a -split ' ' | Where-Object { $_ -and ($names -notcontains ($_ -split '=')[0]) })) + @($b -split ' ' | Where-Object { $_ })) -join ' '
}
$baseBa = Join-Ba '' $baseBa
$runs = New-Object System.Collections.Generic.List[string]
for ($i = 0; $i -lt $Variants.Count; $i++) { if ($i % $BaseEvery -eq 0) { $runs.Add('base') }; $runs.Add($Variants[$i]) }
$runs.Add('base')
$res = [ordered]@{}; $bn = 0
foreach ($r in $runs) {
	foreach ($k in @(Get-ChildItem env: | Where-Object { $_.Name -like 'YDK_*' } | ForEach-Object Name)) { Remove-Item "env:$k" }
	foreach ($kv in $fastEnv.GetEnumerator()) { Set-Item "env:$($kv.Key)" $kv.Value }
	if ($r -eq 'base') { $bn++; $tag = "base$bn"; $ba = $baseBa } else {
		$name, $add, $envs = $r -split '\|', 3
		$tag = $name; $ba = Join-Ba $baseBa $add
		foreach ($kv in ($envs -split ';' | Where-Object { $_ })) { $k, $v = $kv -split '=', 2; if ($v -eq '') { Remove-Item "env:$k" -ErrorAction SilentlyContinue } else { Set-Item "env:$k" $v } }
	}
	$f = Join-Path $Out (($tag -replace '[^\w.-]', '_') + '.txt')
	$ga = @('-NoProfile', '-File', 'tools\perf\ubench\run-guest.ps1', '-Bin', 'build\ubench', '-Out', $f, '-BootArgs', $ba, '-Watchdog', '150', '-Trap', $Trap)
	if ($Only) { $ga += @('-Only', $Only) }
	if ($BuildDir) { $ga += @('-BuildDir', $BuildDir) }
	pwsh @ga 2>&1 | Out-Null
	$h = [ordered]@{}
	if (Test-Path $f) { foreach ($l in (Select-String -Path $f -Pattern '^ubench: (\S+)\s+\d+\s+([\d.]+)')) { $h[$l.Matches[0].Groups[1].Value] = [double]$l.Matches[0].Groups[2].Value } }
	$res[$tag] = $h
	Write-Host ("{0}: {1}" -f $tag, (($h.GetEnumerator() | Where-Object { $_.Key -match 'fork|spawn|dlopen_first|pthread|munmap|mmap_anon|fault_anon' } | ForEach-Object { '{0}={1:N0}' -f ($_.Key -replace '_wait|_touched|_join|/page', ''), $_.Value }) -join ' '))
}
foreach ($k in @(Get-ChildItem env: | Where-Object { $_.Name -like 'YDK_*' } | ForEach-Object Name)) { Remove-Item "env:$k" }
# 表: 既定の各回の中央値と幅、各組の値と中央値との比
$ops = @($res.Values | ForEach-Object { $_.Keys } | Select-Object -Unique)
$lines = New-Object System.Collections.Generic.List[string]
$bases = @($res.Keys | Where-Object { $_ -like 'base*' })
$lines.Add(('{0,-24}' -f 'op') + ('{0,22}' -f 'base med [min-max]') + (($res.Keys | Where-Object { $_ -notlike 'base*' } | ForEach-Object { '{0,16}' -f ($_.Substring(0, [Math]::Min(16, $_.Length))) }) -join ''))
foreach ($op in $ops) {
	$bv = @($bases | ForEach-Object { $res[$_][$op] } | Where-Object { $null -ne $_ } | Sort-Object)
	if (-not $bv.Count) { continue }
	$med = $bv[[int][Math]::Floor(($bv.Count - 1) / 2)]
	$s = ('{0,-24}' -f $op) + ('{0,22}' -f ('{0:N1} [{1:N1}-{2:N1}]' -f $med, $bv[0], $bv[-1]))
	foreach ($k in ($res.Keys | Where-Object { $_ -notlike 'base*' })) {
		$v = $res[$k][$op]
		$mark = if ($null -eq $v) { '' } elseif ($v -lt $bv[0] * 0.95) { '-' } elseif ($v -gt $bv[-1] * 1.05) { '+' } else { ' ' }
		$s += '{0,16}' -f $(if ($null -eq $v) { '-' } else { '{0:N1} ({1:N2}){2}' -f $v, ($v / $med), $mark })
	}
	$lines.Add($s)
}
$lines.Add("(比は既定の中央値に対して。- は既定の幅より 5% 以上速い、+ は 5% 以上遅い。結果: $Out)")
$lines | Set-Content (Join-Path $Out 'table.txt')
$lines | ForEach-Object { Write-Host $_ }
