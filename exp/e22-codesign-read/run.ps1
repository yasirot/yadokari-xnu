# e22 を小さな環境で走らせる。イメージは毎回新しく作る
#   pwsh -File exp\e22-codesign-read\run.ps1 [-BuildDir build\ub-dev] [-Table patchdir|rtpatch] [-Tag x]
#   -Table: 書き換えの表の作り方。patchdir は前もって調べる道、rtpatch は初めての実行で取り込む道 (macOS 全体の起動と同じ)
param([string]$BuildDir = 'build\ub-dev', [ValidateSet('patchdir', 'rtpatch')][string]$Table = 'patchdir', [string]$Tag = 'x', [string]$BootArgs = '')
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; Set-Location $repo
$o = "build\e22\run-$Tag"; New-Item -ItemType Directory -Force $o | Out-Null
python -I exp\e22-codesign-read\mkhfs.py "$o\hfs.img" 64 | Out-Null
$rt = "$o\rt"; if (Test-Path $rt) { Remove-Item -Recurse -Force -Confirm:$false $rt }; New-Item -ItemType Directory $rt | Out-Null
[IO.File]::WriteAllText("$repo\$o\in.txt", "/apple/e22`nexit 3`n")
$env:YDK_TRAP = 'debug'; $env:YDK_DSCBAND = '0'; $env:YDK_DSCVIEW = '1'; $env:YDK_SHADOW_DIR = "$repo\build\ubench-shadow"; $env:YDK_DSCFILL = 'sparse'
$env:YDK_PATCH_CACHE = "$repo\$o\patchcache"; New-Item -ItemType Directory -Force $env:YDK_PATCH_CACHE | Out-Null
$t = if ($Table -eq 'patchdir') { '--patchdir=build\e22\patch' } else { "--rtpatch=$rt" }
$a = @('--boot', '--watchdog=120', '--cpus=4', '--mem=2048', "`"--boot-args=rd=md0 ydk_band=0 $BootArgs`"", '--ramdisk=build\xnu-boot\dyld.cpio',
	'--hostdir=/usr/lib=build\xnu-boot\dyld-lib', '--hostdir=/apple=build\e22\bin', '--hostdir=/System/Library/dyld=mac_data\System\Library\dyld',
	$t, "--disk=$o\hfs.img", "$BuildDir\xnu.dylib")
$p = Start-Process -FilePath "$BuildDir\ydkd-xnu.exe" -ArgumentList $a -NoNewWindow -Wait -PassThru -RedirectStandardInput "$o\in.txt" -RedirectStandardOutput "$o\out.txt" -RedirectStandardError "$o\err.txt"
Select-String "$o\out.txt" -Pattern '^e22:|書き換えの表に無い|panic' | ForEach-Object Line
"終了コード $($p.ExitCode)"
foreach ($n in 'YDK_TRAP', 'YDK_DSCBAND', 'YDK_DSCVIEW', 'YDK_SHADOW_DIR', 'YDK_DSCFILL', 'YDK_PATCH_CACHE') { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
