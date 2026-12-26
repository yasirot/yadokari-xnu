# SPDX-License-Identifier: MIT
# 止めてある macOS (arm64) のディスクから、共有キャッシュの外のプログラムとライブラリを取り出し、先に変換して直接マップのファイルを作る (2026-12-25)。
#   pwsh -File tools\a64\disk-aot.ps1 -Image <target.img> -Root <AOT の根> [-Sets system,xcode,sim] [-Work <一時フォルダ>] [-Keep]
# system: macOS のプログラム (/usr、/System)。xcode: Xcode.app (場所は -Xcode。無ければ /Applications/Xcode.app と ~/Downloads/Xcode.app を順に探す)
# もうある物は作らないので、アップデートの後にもう一度走らせれば増えた分だけになる。取り出した写しは、終わったら消す (-Keep で残す)
param([Parameter(Mandatory)][string]$Image, [Parameter(Mandatory)][string]$Root, [string[]]$Sets = @('system', 'xcode', 'sim'), [string]$Work = '', [string]$Xcode = '', [int]$Jobs = 12, [switch]$Keep, [switch]$ExtractOnly)
$ErrorActionPreference = 'Stop'
$Image = (Resolve-Path $Image).Path
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
if (-not $Work) { $Work = Join-Path (Split-Path -Parent $Image) 'aot-work' }
New-Item -ItemType Directory -Force $Work, $Root | Out-Null
$env:PYTHONIOENCODING = 'utf-8'
$data = 'Macintosh HD - Data'; $sys = 'Macintosh HD'
$list = @(); $simc = @()
foreach ($set in ($Sets -split ',')) {
	if ($set -eq 'system') {
		foreach ($d in '/usr/libexec', '/usr/bin', '/usr/sbin', '/usr/lib', '/bin', '/sbin', '/System/Applications', '/System/Library/CoreServices', '/System/Library/PrivateFrameworks', '/System/Library/Frameworks', '/System/Library/ExtensionKit',
			'/System/Library/Extensions', '/System/Library/Audio', '/System/Library/VideoDecoders', '/System/Library/Input Methods', '/System/Library/PreferencePanes') { $list += , @("s$($list.Count)", $sys, $d) }
	} elseif ($set -eq 'xcode') {
		$cand = if ($Xcode) { @($Xcode) } else {
			@('/Applications/Xcode.app') + @(python -I exp\stage3\apfsr.py $Image ls $data /Users 1 | ForEach-Object { if ($_ -match '^d\s+(/Users/(?!Shared).+)$') { "$($Matches[1])/Downloads/Xcode.app" } })
		}
		$x = $cand | Where-Object { "$(python -I exp\stage3\apfsr.py $Image ls $data "$_/Contents" 1 2>&1)" -match 'Info\.plist' } | Select-Object -First 1
		if (-not $x) { Write-Warning "Xcode.app が無い ($($cand -join '、'))"; continue }
		foreach ($d in 'MacOS', 'Frameworks', 'SharedFrameworks', 'OtherFrameworks', 'SystemFrameworks', 'PlugIns', 'Applications', 'Library', 'Developer/usr', 'Developer/Library', 'Developer/Toolchains/XcodeDefault.xctoolchain/usr',
			'Developer/Platforms/MacOSX.platform/Developer', 'Developer/Platforms/iPhoneSimulator.platform/Developer/Library', 'Developer/Platforms/iPhoneOS.platform/Developer/Library', 'Developer/Platforms/iPhoneSimulator.platform/usr', 'Developer/Platforms/iPhoneOS.platform/usr') {
			$list += , @("x$($list.Count)", $data, "$x/Contents/$d") }
	} elseif ($set -eq 'sim') { # iOS シミュレーターのランタイム (dmg の中) のプログラム
		$rt = '/System/Library/AssetsV2/com_apple_MobileAsset_iOSSimulatorRuntime'
		$dmgs = python -I exp\stage3\apfsr.py $Image ls $data $rt 4 2>&1 | ForEach-Object { if ("$_" -match '^-\s+(\d+) (/.+/Restore/[^/]+\.dmg)$' -and [int64]$Matches[1] -gt 1GB) { $Matches[2] } }
		foreach ($g in $dmgs) {
			$vol = python -I exp\stage3\simfs.py $Image $g vols 2>&1 | ForEach-Object { if ("$_" -match '^(iOS .+?)\s+role=') { $Matches[1] } } | Select-Object -First 1
			if (-not $vol) { Write-Warning "ランタイムのボリュームが分からない: $g"; continue }
			$r = '/Library/Developer/CoreSimulator/Profiles/Runtimes'
			$b = python -I exp\stage3\simfs.py $Image $g ls $vol $r 1 2>&1 | ForEach-Object { if ("$_" -match '^d\s+(/.+\.simruntime)$') { $Matches[1] } } | Select-Object -First 1
			$root2 = if ($b) { "$b/Contents/Resources/RuntimeRoot" } else { '' }
			# ランタイムの共有キャッシュ (いつも同じ番地に置かれる。kind 4)。中に入っているライブラリは、ファイルからは読まれないので、下で省く
			$cd = Join-Path $Work "simcache$($list.Count)"; New-Item -ItemType Directory -Force $cd | Out-Null
			foreach ($cf in 'dyld_sim_shared_cache_arm64', 'dyld_sim_shared_cache_arm64.01') {
				if (-not (Test-Path "$cd\$cf")) { python -I exp\stage3\simfs.py $Image $g get $vol "$root2/System/Library/Caches/com.apple.dyld/$cf" "$cd\$cf" | Out-Null }
			}
			$simc += $cd
			foreach ($d in 'usr', 'bin', 'sbin', 'Applications', 'System/Library/CoreServices', 'System/Library/PrivateFrameworks', 'System/Library/Frameworks', 'System/Library/ExtensionKit', 'System/Library') { $list += , @("r$($list.Count)", $vol, "$root2/$d", $g, "$cd\dyld_sim_shared_cache_arm64", $root2) }
		}
	}
}
$t0 = Get-Date
$out = $list | ForEach-Object -ThrottleLimit $Jobs -Parallel {
	$n, $vol, $dir, $g, $cf, $cr = $_; $d = Join-Path $using:Work $n; $more = if ($g) { @('--dmg', $g, '--cache', $cf, $cr) } else { @() }
	$o = python -I tools\a64\apfsx.py $using:Image $vol $dir (Join-Path $using:Work '_') --macho $d @more 2>&1
	"$dir`: $($o | Select-Object -Last 1)"
}
$out
"取り出し {0:n0} 秒、{1:n0} MB" -f ((Get-Date) - $t0).TotalSeconds, ((Get-ChildItem $Work -Recurse -File | Measure-Object Length -Sum).Sum / 1MB)
if ($ExtractOnly) { exit 0 }
pwsh -NoProfile -File tools\a64\img-aot.ps1 -Root $Root -Path $Work -Jobs $Jobs -MinKB 16
$rc = $LASTEXITCODE
$tool = 'build\a64aot.exe'; if (-not $env:YDK_A64_LOOP_PROMO) { $env:YDK_A64_LOOP_PROMO = '1' }
foreach ($cd in $simc) {
	$b = [byte[]]::new(16); $f = [IO.File]::OpenRead("$cd\dyld_sim_shared_cache_arm64"); try { $null = $f.Seek(0x58, 'Begin'); $null = $f.Read($b, 0, 16) } finally { $f.Dispose() }
	$dm = Join-Path (& $tool --root $Root where | Select-Object -Last 1) ((-join ($b | ForEach-Object { $_.ToString('x2') })) + '.dmaot')
	if (Test-Path $dm) { "シミュレーターの共有キャッシュ: もうある ($dm)" } else { & $tool --root $Root build-dmap $cd / | Select-Object -Last 2 }
}
if (-not $Keep) { foreach ($e in $list) { Remove-Item -Recurse -Force (Join-Path $Work $e[0]) -ErrorAction SilentlyContinue }; foreach ($cd in $simc) { Remove-Item -Recurse -Force $cd -ErrorAction SilentlyContinue } }
exit $rc
