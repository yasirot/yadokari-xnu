# SPDX-License-Identifier: MIT
# Xcode の clang、swift-frontend、ld の速さを、macOS を起こさずに小さな環境 (tests\a64\dyn.ps1) で測る (2026-12-25)。
#   pwsh -File tools\perf\xcbench.ps1 [-BuildDir build\ub-sim] [-Tag xc] [-Only clang,swift,ld,par] [-Rounds 5] [-Stat] [-Prof <フォルダ>] [-Set 'K=V;K2=-']
# 要るもの (どれも 27.3 のゲストのイメージから取り出した物。取り出し方は internal\todo\decisions-2026-12-25.md):
#   H:\yadokari-xnu-data\xc (Xcode.app/Contents の要る所)、xs (MacOSX.sdk)、xc.cpio (小さな環境の RAM ディスクに、そのシンボリックリンクを足したもの)
# 出るもの: 「名前: 1 回目 | 残りの中央値 (最小〜最大)」。秒はゲストの壁時計。1 回目は変換がまだ無い時の分を含む (置き場 -Aot を消してから走らせた時)
# -Stat: 1 プロセスごとの内訳 (YDK_A64_STAT=1) を err.txt に出す。時間は遅くなるので、数だけを見る
param([string]$BuildDir = 'build\ub-sim', [string]$Tag = 'xc', [string[]]$Only = @('clang', 'swift', 'ld', 'par'), [int]$Rounds = 5, [switch]$Stat, [string]$Prof = '',
	[string]$Set = '', [string]$BootArgs = '', [string]$Aot = '', [string]$AotRoot = '', [string]$Data = 'H:\yadokari-xnu-data', [int]$Mem = 8192, [int]$Watchdog = 120)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; Set-Location $repo
$cache = "$Data\ipsw-27.3\arm64"
$src = "$repo\build\a64\xcsrc"; New-Item -ItemType Directory -Force $src | Out-Null
Copy-Item tools\perf\ubench\ubench.c, exp\stage3\bench-t.swift $src
'#include <stdio.h>
int main(void) { puts("hello"); return 0; }' | Set-Content "$src\hello.c"
'print("hello")' | Set-Content "$src\hello.swift"
# 並列: 同じ物を別々のプロセスで N 個ずつ
'n=$1; shift; i=0; while [ $i -lt $n ]; do "$@" -o /tmp/par.$i.o & i=$((i+1)); done; wait' | Set-Content -NoNewline "$src\par.sh"
$T = '/xc/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin'; $S = '/xs/MacOSX.sdk'
$cc = "$T/clang -target arm64-apple-macos27 -isysroot $S"
$sf = "$T/swift-frontend -frontend -c -target arm64-apple-macos27 -sdk $S -module-cache-path /tmp/mc"
$bench = [ordered]@{
	clang = @("clang--version|$T/clang --version", "clang-hello-O0|$cc -c /src/hello.c -o /tmp/h.o", "clang-ubench-O2|$cc -O2 -c /src/ubench.c -o /tmp/u.o")
	swift = @("swiftc-hello|$sf -primary-file /src/hello.swift -module-name hello -o /tmp/s.o", "swiftc-bench-O|$sf -O -primary-file /src/bench-t.swift -module-name bench -o /tmp/s2.o")
	ld = @("link-hello|$cc /src/hello.c -o /tmp/hello")
	par = @("par8-ubench-O2|/apple/bash /src/par.sh 8 $cc -O2 -c /src/ubench.c")
}
# コンソールの 1 行は 1,024 文字までなので、台本にして渡す
$sh = @('export TMPDIR=/tmp HOME=/root')
foreach ($k in ($Only -split ',')) { foreach ($b in $bench[$k]) { $n, $c = $b -split '\|', 2
	$sh += "TIMEFORMAT='XB:$n`:%R'", "for i in $((1..$Rounds) -join ' '); do time $c >/dev/null; done; echo XR:$n`:`$?" } }
[IO.File]::WriteAllText("$src\bench-$Tag.sh", ($sh -join "`n") + "`n")
$cmds = @("/apple/bash /src/bench-$Tag.sh")
$envs = [ordered]@{ YDK_A64_CACHE = $cache; YDK_A64_AOTROOT = $(if ($AotRoot) { $AotRoot } else { "$repo\build\aot\ipsw-27.3" }); YDK_A64_SHADOW = '1'; YDK_A64_SHADOW_DC = '1'; YDK_A64_TBFIX_K = '1'; YDK_A64_DMAP = '1'
	YDK_A64_LOOP_PROMO = '1'; YDK_A64_JC_KEEP = '1'; YDK_UPROC_BELOW_NORMAL = '1'; YDK_IDLE_SHORT_US = '250'; YDK_A64_TBFIX = '1'; YDK_A64_AOT = $(if ($Aot) { $Aot } else { "$repo\build\a64\xc-$(Split-Path -Leaf $BuildDir).aot" }) }
if ($Stat) { $envs.YDK_A64_STAT = '1' }
if ($Prof) { New-Item -ItemType Directory -Force $Prof | Out-Null; $envs.YDK_A64_PROF = (Resolve-Path $Prof).Path }
foreach ($kv in ($Set -split ';' | Where-Object { $_ })) { $k, $v = $kv -split '=', 2; $envs[$k] = $v }
$saved = @{}; foreach ($k in $envs.Keys) { $saved[$k] = [Environment]::GetEnvironmentVariable($k) }
$t0 = Get-Date
try {
	foreach ($k in $envs.Keys) { [Environment]::SetEnvironmentVariable($k, $(if ($envs[$k] -eq '-') { $null } else { $envs[$k] })) }
	$r = & tests\a64\dyn.ps1 -BuildDir $BuildDir -Tag $Tag -Ok '*' -Mem $Mem -Watchdog $Watchdog -Ramdisk "$Data\xc.cpio" -Lib build\a64\lib27 -Cache $cache `
		-BootArgs "ydk_a64_shadow=1 ydk_a64_tbfix_k=1 ydk_a64_fast=1 $BootArgs" -Cmds ($cmds -join ';;') -Extra "--hostdir=/xc=$Data\xc", "--hostdir=/xs=$Data\xs", "--hostdir=/src=$src"
} finally { foreach ($k in $saved.Keys) { [Environment]::SetEnvironmentVariable($k, $saved[$k]) } }
"$r、全部で $([int]((Get-Date) - $t0).TotalSeconds) 秒"
$out = Get-Content "build\a64\run-$Tag\out.txt", "build\a64\run-$Tag\err.txt" -Encoding utf8
$res = [ordered]@{}
foreach ($l in $out) { if ($l -match 'XB:([^:]+):([0-9.]+)') { if (-not $res.Contains($Matches[1])) { $res[$Matches[1]] = @() }; $res[$Matches[1]] += [double]$Matches[2] } }
foreach ($k in $res.Keys) {
	$v = $res[$k]; $w = @($v | Select-Object -Skip 1 | Sort-Object)
	$rc = ($out | Select-String -Pattern "XR:$([regex]::Escape($k)):(\d+)" | Select-Object -First 1).Matches.Groups[1].Value
	'{0,-18} {1,7:n3} | {2}  rc {3}' -f $k, $v[0], $(if ($w.Count) { '{0,7:n3} ({1:n3}〜{2:n3})' -f $w[[int][math]::Floor($w.Count / 2)], $w[0], $w[-1] } else { '-' }), $rc
}
if (-not $res.Count) { '測れていない。終わりの行:'; Get-Content "build\a64\run-$Tag\out.txt" -Tail 15; Get-Content "build\a64\run-$Tag\err.txt" -Tail 8 }
