# ARM のデグレの見張り (小さな環境。macOS は起こさない)。変換器、ydkproc、arch 層を変えるたびに通す。
# 試しのプログラム (tests/a64/*.c、Swift の tsleep) を 1 回の起動で続けて走らせ、答えの行が期待どおりかを見る。どれかが外れたら終了コード 1
#   pwsh -File tests\a64\regress-small.ps1 [-BuildDir build\ub-dev]
# 要るもの: build\a64\sys\bin の tstate、ttime、tfsenum、taudio、twi (A64_DYN='tstate ttime tfsenum taudio twi' bash tests/a64/build-dyn.sh)、
#   tsleep (Swift。ゲストの Xcode で作ったもの。作り方は build\a64\rcprobe\probe3.sh)
param([string]$BuildDir = 'build\ub-dev')
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; Set-Location $repo
foreach ($p in 'tstate', 'ttime', 'tfsenum', 'taudio', 'twi', 'tsleep') { if (-not (Test-Path "build\a64\sys\bin\$p")) { throw "build\a64\sys\bin\$p が無い" } }
$cmds = '/apple/tstate; echo rc-tstate-$?;;/apple/ttime; echo rc-ttime-$?;;/apple/tfsenum / /usr/lib; echo rc-tfsenum-$?;;/apple/taudio; echo rc-taudio-$?;;/apple/twi; echo rc-twi-$?;;/apple/tsleep; echo rc-tsleep-$?'
pwsh -File tests\a64\dyn.ps1 -BuildDir $BuildDir -Tag regress -Ok 'tstate,ttime,tfsenum,taudio,twi,tsleep' -Cmds $cmds | Out-Null
$out = Get-Content 'build\a64\run-regress\out.txt' -Raw -Encoding utf8
function Get-Ms([string]$pat) { $m = [regex]::Match($out, $pat); if ($m.Success) { [double]$m.Groups[1].Value } else { -1 } }
# 期待: 名前、合うかの式。時間の幅は小さな環境の揺れを見て広めに取る
$checks = [ordered]@{
	'tstate の終わり' = { $out -match 'rc-tstate-0' }
	'nanosleep 200 ms' = { $v = Get-Ms 'nanosleep 200 ms: gettimeofday で (\d+) ms'; $v -ge 195 -and $v -le 400 }
	'dispatch_after (協調)' = { $v = Get-Ms 'after coop-now +500 ms を頼んで (\d+) ms'; $v -ge 490 -and $v -le 900 }
	'セマフォの期限' = { $v = Get-Ms 'sem +now +500 ms を頼んで (\d+) ms'; $v -ge 490 -and $v -le 900 }
	'getattrlistbulk と CFURLEnumerator' = { $out -match 'bulk /: (\d+) 件' -and $out -match ('cfenum / 鍵あり: ' + [regex]::Match($out, 'bulk /: (\d+) 件').Groups[1].Value + ' 件') }
	'AudioGetHostClockFrequency' = { $out -match 'AudioGetHostClockFrequency 1000000000 ' }
	'AudioConvertHostTimeToNanos' = { $out -match 'AudioConvertHostTimeToNanos\(3000000000\) 3000000000 ' }
	'AVAudioTime secondsForHostTime' = { $out -match 'secondsForHostTime:\(3e9\) 3\.0' }
	'Swift Task.sleep(for:)' = { $v = Get-Ms 'Task\.sleep\(for: 500 ms\) → (\d+) ms'; $v -ge 490 -and $v -le 900 }
	'Swift Task.sleep(nanoseconds:)' = { $v = Get-Ms 'Task\.sleep\(nanoseconds: 500 ms\) → (\d+) ms'; $v -ge 490 -and $v -le 900 }
	'Swift の期限の競争' = { $out -match '先に来たのは 期限 \(300 ms\)' }
}
$bad = 0
foreach ($k in $checks.Keys) {
	$ok = & $checks[$k]
	if (-not $ok) { $bad++ }
	'{0} {1}' -f $(if ($ok) { 'ok  ' } else { 'だめ' }), $k
}
foreach ($n in 'tstate', 'ttime', 'tfsenum', 'taudio', 'twi', 'tsleep') { if ($out -notmatch "rc-$n-0") { $bad++; "だめ $n の終了コード" } }
"記録 build\a64\run-regress\out.txt。外れ $bad 個"
exit [int]($bad -gt 0)
