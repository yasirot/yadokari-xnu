# 本物の Sandbox.kext の働きの試験 (tests/a64/tsbx.c) を小さな環境で走らせる。既定は 27.3 の Sandbox (arm64e を a64k で) と 27.3 のユーザーランド
#   pwsh -File tests\a64\sbx27.ps1 [-BuildDir build\ub-sb27] [-Sbx download\work\kdk26-sbx] [-Mac26] [-BootArgs ...]
#   -Sbx: Sandbox.kext と AppleMatch.kext の置き場 (比べる時は 26 の kdk26-sbx)、-Mac26: 26 のユーザーランドで
# 要るもの: tests/a64/kext/sbx27.sh の出力、A64_DYN='tsbx tqtn' の build-dyn.sh。AMFI と Quarantine は 26 の本物 (x86_64)。
# 小さな環境には amfid も trust cache も無いので、Recovery と同じ CSR (ydk_recovery=1) と amfi_get_out_of_my_way=1 で署名の強制を外す
param([string]$BuildDir = 'build\ub-sb27', [string]$Sbx = 'build\a64\kext27', [switch]$Mac26, [string]$BootArgs = '', [string]$Tag = 'sbx27',
	[string]$Cmds = '/apple/tqtn; echo rc-tqtn-$?;;/apple/tsbx; echo rc-tsbx-$?', [string]$Cache27 = 'H:\yadokari-xnu-data\ipsw-27.3\arm64')
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; Set-Location $repo
$p = @{ BuildDir = $BuildDir; Tag = $Tag; Ok = '*'; Mem = 4096; Ramdisk = 'build\a64\kext27\signed.cpio'; Cmds = $Cmds
	BootArgs = "ydk_realamfi=1 ydk_realsbx=1 ydk_recovery=1 amfi_get_out_of_my_way=1 $BootArgs"
	Extra = @('build\xnu-kexts', 'download\work\kdk26-apfs', 'download\work\kdk26-amfi', $Sbx, 'download\work\kdk26-qtn' | ForEach-Object { "--kextdir=$((Resolve-Path $_).Path)" }) }
if (-not $Mac26) { $p.Cache = $Cache27; $p.Lib = 'build\a64\lib27' }
& (Join-Path $PSScriptRoot 'dyn.ps1') @p
foreach ($f in 'out', 'err') {
	[IO.File]::ReadAllLines("$repo\build\a64\run-$Tag\$f.txt") | Where-Object { $_ -match 'tsbx: |tqtn: |tresp: |rc-\w+-\d|無い記号|解けなかった|を arm64 で読み込んだ|例外 0x|ydk_a64k: .*panic' }
}
# 4 つの方針が全部入ったか (Quarantine が Sandbox の記号を結べずに黙って抜けていたことがある)
$pol = @([IO.File]::ReadAllLines("$repo\build\a64\run-$Tag\out.txt") | ForEach-Object { if ($_ -match 'calling mpo_policy_init for (\S+)') { $Matches[1] } })
foreach ($n in 'AMFI', 'Sandbox', 'Quarantine') { if ($pol -notcontains $n) { "NG: 本物の $n が入っていない" } }