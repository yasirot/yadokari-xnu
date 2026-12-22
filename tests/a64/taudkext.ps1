# オーディオの kext とホスト (--audio) を小さな環境で試す (macOS は起こさない)。ゲストで正弦波を流し、Windows に渡る音をファイルに取って、とぎれが無いかを見る
#   pwsh -File tests\a64\taudkext.ps1 [-BuildDir build\ub-audio] [-Device real] [-Secs 8] [-Amp 5000]
# -Race <回数>: 止めた直後に始め直して、装置が止まったままにならないかだけを見る
# 既定は Windows の装置を開かない (-Device real で既定の装置から鳴る。-Amp は大きさの 1/10000)
param([string]$BuildDir = 'build\ub-dev', [string]$Device = 'null', [int]$Secs = 8, [int]$Hz = 1000, [int]$Amp = 5000, [string]$Cache = '', [string]$Lib = 'build\a64\sys\lib', [switch]$In, [int]$Race = 0)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; Set-Location $repo
$out = "$repo\build\a64\run-taudkext"; New-Item -ItemType Directory -Force $out | Out-Null
$dump = "$out\tone.f32"
if (Test-Path $dump) { Remove-Item $dump }
# IOAudioEngineUserClient の口は、この権限が要る (何度付け直しても同じ)
python -I tests\a64\entsign.py build\a64\sys\bin\taudkext build\a64\sys\bin\taudkext com.apple.private.audio.driver-host
if ($LASTEXITCODE) { throw '署名に失敗' }
$env:YDK_AUDIO_DUMP = $dump
if ($Device -eq 'null') { $env:YDK_AUDIO_DEVICE = 'null' }
try {
	$x = @('--audio', "--kextdir=$BuildDir\xnu-kexts", "--kextdir=$BuildDir\audio-kexts", '--kextdir=download\work\kdk26-audio')
	$cmds = "/apple/taudkext out $Secs $Hz $Amp; echo rc-out-`$?"
	if ($In) { $x += '--audio-in'; $cmds += ";;/apple/taudkext in 3; echo rc-in-`$?" }
	if ($Race) { $cmds = "/apple/taudkext race $Race; echo rc-race-`$?" }
	& .\tests\a64\dyn.ps1 -BuildDir $BuildDir -Tag taudkext -Ok 'taudkext' -Cmds $cmds -Cache $Cache -Lib $Lib -Extra $x
} finally { Remove-Item env:YDK_AUDIO_DUMP, env:YDK_AUDIO_DEVICE -ErrorAction SilentlyContinue }
$t = @(Get-Content "$out\out.txt" -Encoding utf8) + @(Get-Content "$out\err.txt" -Encoding utf8)
$t | Select-String 'taudkext: |^rc-|rc-(out|in|race)-\d|YdkAudio|オーディオ|IOAudio|panic' | ForEach-Object { $_.Line } | Select-Object -First 30
if ($Race) { exit [int](-not ($t -match 'rc-race-0')) }
python -I -X utf8 tests\a64\tonecheck.py $dump $Hz
exit $LASTEXITCODE
