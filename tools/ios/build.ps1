# SPDX-License-Identifier: MIT
# .ipa を入れる仕組みのゲスト側 (ydkinstalld)、確かめ用のアプリ (YdkHello.ipa)、ターミナル (YdkTerm.ipa) を作る。SDK は要らない
# (使う名前だけの .tbd をその場で書く)。YdkTerm の中のシェルは、tools/wsl/userland-build.sh の x86_64 の busybox (GPLv2)。
#   pwsh -File tools\ios\build.ps1          出力: build\ub-ios\ipa\{ydkinstalld, YdkHello.ipa, YdkTerm.ipa, term\ptytest}
param([string]$Out = 'build\ub-ios\ipa')
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
Set-Location $repo
New-Item -ItemType Directory -Force $Out, "$Out\obj" | Out-Null
$obj = "$Out\obj"

function Invoke-Tool {
	param([string]$Exe, [string[]]$Arguments)
	& $Exe @Arguments
	if ($LASTEXITCODE) { throw "$Exe が失敗した ($LASTEXITCODE)" }
}

# 未定義の名前を、どのライブラリのものかで分けて .tbd を書き、結ぶ
function Build-Guest {
	param([string[]]$Source, [string]$Name)
	$o = @()
	foreach ($s in $Source) {
		$one = "$obj\$Name-$([IO.Path]::GetFileNameWithoutExtension($s)).o"
		$o += $one
		Invoke-Tool clang @('-target', 'arm64-apple-ios17.0', '-Os', '-fblocks', '-fno-stack-protector', '-Wall', '-Wextra', '-Werror', '-Wno-incompatible-library-redeclaration', '-c', $s, '-o', $one)
	}
	$own = @(llvm-nm --defined-only -g -j $o | ForEach-Object { $_.Trim() })
	$names = @(llvm-nm -u -j $o | ForEach-Object { $_.Trim() } | Where-Object { $_ -cmatch '^[_d]\S*$' -and $_ -cnotin $own } | Sort-Object -Unique -CaseSensitive)
	$map = [ordered]@{
		'/usr/lib/libobjc.A.dylib' = @($names | Where-Object { $_ -cmatch '^_(_?objc_|class_|sel_|object_|OBJC_(META)?CLASS_\$_NSObject$)' })
		'/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation' = @($names | Where-Object { $_ -cmatch '^_+k?CF' })
		'/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics' = @($names | Where-Object { $_ -cmatch '^_CG' })
		'/System/Library/Frameworks/CoreText.framework/CoreText' = @($names | Where-Object { $_ -cmatch '^_k?CT' })
		'/System/Library/Frameworks/Foundation.framework/Foundation' = @($names | Where-Object { $_ -cmatch '^_(OBJC_(META)?CLASS_\$_)?NS[A-Z](?!bject$)' })
		'/System/Library/Frameworks/Metal.framework/Metal' = @($names | Where-Object { $_ -cmatch '^_(OBJC_(META)?CLASS_\$_)?MTL' })
		'/System/Library/Frameworks/QuartzCore.framework/QuartzCore' = @($names | Where-Object { $_ -cmatch '^_(OBJC_(META)?CLASS_\$_)?CA[A-Z]' })
		'/System/Library/Frameworks/UIKit.framework/UIKit' = @($names | Where-Object { $_ -cmatch '^_(OBJC_(META)?CLASS_\$_)?UI' })
	}
	$known = @($map.Values | ForEach-Object { $_ })
	$map['/usr/lib/libSystem.B.dylib'] = @($names | Where-Object { $_ -cnotin $known }) + 'dyld_stub_binder'
	$libs = @()
	foreach ($path in $map.Keys) {
		if (-not $map[$path].Count) { continue }
		$tbd = "$obj\$Name-$([IO.Path]::GetFileName($path)).tbd"
		$text = "--- !tapi-tbd`ntbd-version: 4`ntargets: [ arm64-ios ]`ninstall-name: '$path'`nexports:`n  - targets: [ arm64-ios ]`n    symbols: [ $($map[$path] -join ', ') ]`n...`n"
		[IO.File]::WriteAllText((Join-Path $repo $tbd), $text)
		$libs += $tbd
	}
	Invoke-Tool ld64.lld (@('-arch', 'arm64', '-platform_version', 'ios', '17.0', '17.0', '-adhoc_codesign') + $o + $libs + @('-o', "$obj\$Name"))
}

Build-Guest 'tools\guest\ydkinstall\ydkinstalld.c', 'tools\ios\term\suserv.c', 'tools\ios\term\shell.c' 'ydkinstalld'
Invoke-Tool python @('-I', 'tools\ios\ipa.py', 'macho', "$obj\ydkinstalld", "$Out\ydkinstalld", 'org.yadokari.ydkinstalld', 'tools\guest\ydkinstall\entitlements.plist')

Build-Guest 'tools\ios\hello\hello.c' 'YdkHello'
Invoke-Tool python @('-I', 'tools\ios\bundle.py', "$obj\YdkHello", "$obj\YdkHello.app", 'org.yadokari.hello', 'shell')
Invoke-Tool python @('-I', 'tools\ios\ipa.py', 'pack', "$obj\YdkHello.app", "$Out\YdkHello.ipa")

# Metal の 3D の試し。シェーダーは文字のまま入れ、端末で訳す
Build-Guest 'tools\ios\spin\spin.m' 'YdkSpin'
Copy-Item 'tools\ios\spin\scene.metal' "$obj\scene.txt" -Force
Invoke-Tool python @('-I', 'tools\ios\bundle.py', "$obj\YdkSpin", "$obj\YdkSpin.app", 'org.yadokari.spin', 'cube', "$obj\scene.txt")
Invoke-Tool python @('-I', 'tools\ios\ipa.py', 'pack', "$obj\YdkSpin.app", "$Out\YdkSpin.ipa")

# ターミナル。busybox と、そのコマンドの名前の一覧を WSL の作業用のツリーから取る
New-Item -ItemType Directory -Force "$Out\term" | Out-Null
$there = (wsl -d yadokari-xnu-build -u root -- wslpath -a ("$((Resolve-Path "$Out\term").Path)" -replace '\\', '/')).Trim()
Invoke-Tool wsl @('-d', 'yadokari-xnu-build', '-u', 'root', '--', 'bash', '-c', "cp /root/yx/userland/busybox-bin '$there/busybox.orig' && sed 's,.*/,,' /root/yx/userland/busybox/busybox.links | sort -u > '$there/applets.txt'")
Invoke-Tool python @('-I', 'tools\ios\term\presys.py', "$Out\term\busybox.orig", "$Out\term\busybox")
Build-Guest 'tools\ios\term\ptytest.c', 'tools\ios\term\shell.c', 'tools\ios\term\term.c' 'ptytest'
Copy-Item "$obj\ptytest" "$Out\term\ptytest" -Force
Build-Guest 'tools\ios\term\su.c', 'tools\ios\term\shell.c' 'su' # root のシェルを ydkinstalld の窓口に頼む
Build-Guest 'tools\ios\term\app.m', 'tools\ios\term\shell.c', 'tools\ios\term\term.c' 'YdkTerm'
Invoke-Tool python @('-I', 'tools\ios\bundle.py', "$obj\YdkTerm", "$obj\YdkTerm.app", 'org.yadokari.term', 'term', "$Out\term\busybox", "$Out\term\applets.txt", "$obj\su")
Invoke-Tool python @('-I', 'tools\ios\ipa.py', 'pack', "$obj\YdkTerm.app", "$Out\YdkTerm.ipa")
Get-Item "$Out\ydkinstalld", "$Out\YdkHello.ipa", "$Out\YdkSpin.ipa", "$Out\YdkTerm.ipa" | ForEach-Object { '{0} {1} バイト' -f $_.Name, $_.Length }
