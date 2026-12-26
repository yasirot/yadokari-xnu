# SPDX-License-Identifier: MIT
# 共有キャッシュの外のプログラム (Mach-O、arm64) を先に変換して、直接マップのファイル (<根>\v…\dsc\<UUID>.dmaot、kind 3) と一覧 (images.idx) を作る (2026-12-25)。
#   pwsh -File tools\a64\img-aot.ps1 -Root <AOT の根> -Path <ファイルかフォルダ>... [-Jobs 10] [-MinKB 64]
# フォルダは下まで見る。Mach-O でないものと x86_64 だけのものは飛ばす。もう同じ物があれば作らない。
# ゲストが動いている間は images.idx を替えられないことがある (その時は次の起動の前にもう一度)
param([Parameter(Mandatory)][string]$Root, [Parameter(Mandatory)][string[]]$Path, [int]$Jobs = 10, [int]$MinKB = 64, [string]$Tool = 'build\a64aot.exe', [switch]$Quiet)
$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
New-Item -ItemType Directory -Force $Root | Out-Null
$Tool = (Resolve-Path $Tool).Path; $Root = (Resolve-Path $Root).Path
if (-not $env:YDK_A64_LOOP_PROMO) { $env:YDK_A64_LOOP_PROMO = '1' }
$t0 = Get-Date
$files = $Path | ForEach-Object { $_ -split ',' } | ForEach-Object { if (Test-Path -LiteralPath $_ -PathType Container) { Get-ChildItem -LiteralPath $_ -Recurse -File } else { Get-Item -LiteralPath $_ } } |
	Where-Object Length -ge ($MinKB * 1KB) | Where-Object {
		$b = [byte[]]::new(16); $f = [IO.File]::OpenRead($_.FullName); try { $null = $f.Read($b, 0, 16) } finally { $f.Dispose() }
		$m = [BitConverter]::ToUInt32($b, 0)
		($m -eq 4277009103 -and [BitConverter]::ToUInt32($b, 4) -eq 0x0100000c -and [BitConverter]::ToUInt32($b, 12) -in 2, 6, 7, 8) -or $m -eq 3199925962 # 0xfeedfacf と 0xbebafeca (16 進で書くと負の数になる)
	} | Sort-Object Length -Descending
# 同じ物が何度も出てくる (フォルダの重なり、同梱の写し): 大きさと頭 4 KB (UUID を含む) で 1 つにする。並んで作ると、書き終えた名前の付け替えがぶつかる
$seen = [Collections.Generic.HashSet[string]]::new(); $md5 = [Security.Cryptography.MD5]::Create()
$files = @($files | Where-Object {
	$b = [byte[]]::new(4096); $f = [IO.File]::OpenRead($_.FullName); try { $null = $f.Read($b, 0, 4096) } finally { $f.Dispose() }
	$seen.Add("$($_.Length)-$([Convert]::ToHexString($md5.ComputeHash($b)))")
})
$res = $files | ForEach-Object -ThrottleLimit $Jobs -Parallel {
	$t = Get-Date; $o = & $using:Tool --root $using:Root build-img-dmap $_.FullName 2>&1; $c = $LASTEXITCODE
	[pscustomobject]@{ File = $_.FullName; MB = $_.Length / 1MB; Sec = ((Get-Date) - $t).TotalSeconds; Code = $c; Had = "$o" -match 'もうある'; Msg = "$($o | Select-Object -Last 2)" }
}
$bad = @($res | Where-Object Code)
if (-not $Quiet) { $res | Sort-Object Sec -Descending | Select-Object -First 12 | ForEach-Object { '{0,7:n1} MB {1,6:n1} 秒 {2}{3}' -f $_.MB, $_.Sec, (Split-Path -Leaf $_.File), $(if ($_.Code) { " だめ: $($_.Msg)" } elseif ($_.Had) { ' (もうある)' }) } }
$bad | Select-Object -First 10 | ForEach-Object { "作れなかった: $($_.File): $($_.Msg)" }
& $Tool --root $Root index
"{0} 個 (だめ {1}、もうあった {2})、{3:n0} 秒" -f @($res).Count, $bad.Count, @($res | Where-Object Had).Count, ((Get-Date) - $t0).TotalSeconds
exit $LASTEXITCODE
