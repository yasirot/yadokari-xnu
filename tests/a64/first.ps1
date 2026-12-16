# arm64 のプロセスを小さな環境で走らせる (internal/design/arm64.md の段 1)。バイナリは tests/a64/build-first.sh が作る
#   pwsh -File tests\a64\first.ps1 [-BuildDir build\ub-dev] [-Off]      -Off: ydk_a64 を付けない (全部が断られるはず)
param([string]$BuildDir = 'build\ub-dev', [switch]$Off, [string]$Tag = 'first', [string]$BootArgs = '', [string[]]$Cmds = @())
# -Cmds は pwsh -File から渡すと 1 つの文字列になるので「;;」で区切る
$Cmds = @($Cmds | ForEach-Object { $_ -split ';;' } | Where-Object { $_ })
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path; Set-Location $repo
$o = "build\a64\run-$Tag"; New-Item -ItemType Directory -Force $o | Out-Null
if (-not $Cmds) {
	$Cmds = '/apple/a64first abc; echo rc-first-$?', '/apple/a64other; echo rc-other-$?', '/apple/a64first sigill; echo rc-sigill-$?', '/apple/a64first segv; echo rc-segv-$?',
		'/apple/a64first brk; echo rc-brk-$?', '/apple/a64first loop; echo rc-loop-$?', 'for i in 1 2 3 4 5 6 7 8; do /apple/a64first x >/dev/null; echo -n $?; done; echo " rc-many"',
		'/apple/a64first p | grep -c OK', '/apple/a64second; echo rc-second-$?', '/apple/a64second spin; echo rc-spin-$?', '/bin/busybox echo x86-still-ok'
}
[IO.File]::WriteAllText("$repo\$o\in.txt", ($Cmds -join "`n") + "`nexit 3`n")
$ba = if ($Off) { '' } else { 'ydk_a64=1 ydk_a64_ok=a64first,a64second' }
$ba = "$ba $BootArgs".Trim()
$env:YDK_TRAP = 'debug'
$a = @('--boot', '--watchdog=90', '--cpus=4', '--mem=2048', "`"--boot-args=rd=md0 $ba`"", '--ramdisk=build\xnu-boot\dyld.cpio', '--hostdir=/apple=build\a64\bin', "$BuildDir\xnu.dylib")
$p = Start-Process -FilePath "$BuildDir\ydkd-xnu.exe" -ArgumentList $a -NoNewWindow -Wait -PassThru -RedirectStandardInput "$o\in.txt" -RedirectStandardOutput "$o\out.txt" -RedirectStandardError "$o\err.txt"
Select-String "$o\out.txt" -Pattern 'a64|rc-|x86-still|not executable|cannot exec|exec: |^\d+\s*$|panic\(' | ForEach-Object Line
Select-String "$o\err.txt" -Pattern 'arm64|ydkproc' | Select-Object -First 12 | ForEach-Object Line
"終了コード $($p.ExitCode)"
Remove-Item env:YDK_TRAP -ErrorAction SilentlyContinue