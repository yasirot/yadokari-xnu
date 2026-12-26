# SPDX-License-Identifier: MIT
# ホスト (Windows) からゲスト macOS 内の ydkdbg (root LaunchDaemon) へコマンドを送って結果を受け取る。
# 使い方: pwsh -File tools\guest-exec.ps1 "id; uname -a"
param(
	[Parameter(Mandatory = $true, Position = 0)][string]$Command,
	[int]$TimeoutSec = 60
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$dir = Join-Path $repo '.ydk-dbg'
if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }

$job = Join-Path $dir 'job.sh'
$tmp = Join-Path $dir 'job.sh.tmp'
$out = Join-Path $dir 'job.out'
$rcFile = Join-Path $dir 'job.rc'

Remove-Item $job, $tmp, $out, $rcFile -Force -ErrorAction SilentlyContinue

# LF 改行の UTF-8 (BOM なし) で書き出して原子的リネーム
$lf = ($Command -replace "`r`n", "`n") + "`n"
[IO.File]::WriteAllText($tmp, $lf, [Text.UTF8Encoding]::new($false))
Move-Item -Path $tmp -Destination $job -Force

$sw = [Diagnostics.Stopwatch]::StartNew()
while (-not (Test-Path $rcFile)) {
	if ($sw.Elapsed.TotalSeconds -ge $TimeoutSec) {
		throw "ydkdbg からの応答がタイムアウトしました (${TimeoutSec}s)。ゲストで tools/guest/ydkdbg/install.sh が有効か確認してください。"
	}
	Start-Sleep -Milliseconds 150
}

$outText = ''
for ($i = 0; $i -lt 10; $i++) {
	try {
		if (Test-Path $out) { $outText = Get-Content -Path $out -Raw -Encoding UTF8 }
		$rc = [int]((Get-Content -Path $rcFile -Raw).Trim())
		break
	} catch {
		Start-Sleep -Milliseconds 60
	}
}
if ($outText) { Write-Host -NoNewline $outText }
Remove-Item $out, $rcFile -Force -ErrorAction SilentlyContinue
exit $rc
