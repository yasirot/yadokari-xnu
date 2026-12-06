# todo の smphang: 起動の早い所で CPU が 1 つ mp_rendezvous に応えず、320 秒後に panic する (12-04 の 085312、12-05 の 082937、
# 104951)。起動を繰り返して再現させ、panic の時の書き出し (ゲストの CPU の表と、ホストのほかの CPU の rip と鎖) を取る。
#
#   pwsh -File exp\e19-smp-hang\loop.ps1 -N 100 [-Parallel 2] [-NoGpu]
#
# - 起こすのは build\ydkmac-cli.exe (ランチャーのコンソール版。start-macos.ps1 -Fast と同じ組み立て)。違いは引数で渡す:
#   毎日のイメージ (download\macos-image.txt) を読むだけ (--disk-ro) で付ける (イメージには書けもしない)、NVRAM は写し、
#   窓を最小化して前に出さない (YDK_FB_MINIMIZED=1、Reims の窓 YDK_GPU_WINDOW は消す)、共有キャッシュのビューを使わない
#   (YDK_DSCVIEW=0)、入力のファイルは空、再起動で起こし直さない
# - ビューが無いので、ルートを付けた後に launchd が libSystem を読めずに panic して終わる (起動から 4 秒ほど)。そこまで
#   進めば、調べたい区間 (CPU を起こしてからルートを付けるまで) を通ったので「ok」と数える。進まなければ、CPU を全部
#   起こしてから -After 秒で止める
# - 出力が -StallSec 秒止まったら「止まった疑い」として、終わる (panic は約 320 秒後) まで待つ。ok でない回の
#   記録 (console-1.log、play-1.log、launcher.txt) を残す。まとめは summary.tsv
param([int]$N = 30, [int]$Parallel = 1, [int]$After = 30, [int]$StallSec = 25, [int]$Cpus = 12, [switch]$NoGpu,
	[string]$Out = '')
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
Set-Location $repo
if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
$cli = Join-Path $repo 'build\ydkmac-cli.exe'
if (-not (Test-Path $cli)) { throw "$cli が無い (pwsh -File tools\build.ps1 build/ydkmac-cli.exe で組む)" }
$img = (Get-Content 'download\macos-image.txt' -TotalCount 1).Trim().Trim('"')
if (-not (Test-Path $img)) { throw "$img が無い" }
if (-not $Out) { $Out = Join-Path 'build\logs\smp-hang' (Get-Date -Format 'yyyyMMdd-HHmmss') }
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$nvSrc = "$img.nvram"

function Start-Run([string]$dir) {
	$a = @('start', '--defaults', '--fast', '--image', $img, '--nvram', "$dir\nvram.bin", '--disk-ro', '--logdir', $dir,
		'--cpus', $Cpus, '--no-restart', '--env', 'YDK_FB_MINIMIZED=1', '--env', 'YDK_DSCVIEW=0', '--env', 'YDK_GPU_WINDOW=',
		'--env', 'YDK_PERF=')
	if ($NoGpu) { $a += '--no-gpu' }
	if ($Parallel -gt 1) { $a += '--allow-parallel' }
	Start-Process -FilePath $cli -ArgumentList $a -NoNewWindow -PassThru -RedirectStandardOutput "$dir\cli.txt"
}

# ydkmac-cli と、その子の ydkd-xnu を止める
function Stop-Run($r) {
	Get-CimInstance Win32_Process -Filter "ParentProcessId=$($r.p.Id)" -ErrorAction SilentlyContinue |
		ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
	Stop-Process -Id $r.p.Id -Force -ErrorAction SilentlyContinue
}
function Read-Shared([string]$path) {
	try {
		$fs = [IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
		try { $b = New-Object byte[] $fs.Length; $null = $fs.Read($b, 0, $b.Length); return [Text.Encoding]::UTF8.GetString($b) }
		finally { $fs.Close() }
	} catch { return '' }
}

$lastCpu = "Started cpu $($Cpus - 1) "
$sum = Join-Path $Out 'summary.tsv'
"回`t結果`t終了コード`tCPU全部まで秒`t全体秒`t記録" | Set-Content -Encoding utf8 $sum
Write-Host "記録: $Out (イメージ $img を読むだけで付ける。$N 回、$Parallel 本ずつ、CPU を全部起こしてから $After 秒で止める)"
$bad = 0
for ($i = 1; $i -le $N; $i += $Parallel) {
	$runs = @()
	for ($j = 0; $j -lt $Parallel -and $i + $j -le $N; $j++) {
		$num = $i + $j
		$dir = Join-Path $Out ('run{0:d3}' -f $num)
		New-Item -ItemType Directory -Force $dir | Out-Null
		if (Test-Path $nvSrc) { Copy-Item $nvSrc "$dir\nvram.bin" }
		$p = Start-Run $dir
		$runs += [pscustomobject]@{ n = $num; dir = $dir; p = $p; t0 = Get-Date; all = $null; len = 0; changed = Get-Date
			stall = $null; result = ''; code = '' }
	}
	while ($runs | Where-Object { -not $_.result }) {
		Start-Sleep -Milliseconds 500
		foreach ($r in $runs | Where-Object { -not $_.result }) {
			$now = Get-Date
			if ($r.p.HasExited) {
				$r.code = $r.p.ExitCode
				# 共有キャッシュのビューを外しているので、ルートを付けた後に launchd が libSystem を読めずに panic する
				# (起動から 4 秒ほど)。そこまで進めば調べたい区間 (CPU を起こしてからルートまで) は通ったので「ok」
				$con = Read-Shared "$($r.dir)\console-1.log"
				$r.result = if ($r.code -eq 6 -and $con.Contains('initproc failed to start') -and $con.Contains($lastCpu)) { 'ok' }
					elseif ($r.code -eq 6) { 'panic' } else { '終わった' }
				continue
			}
			$len = if (Test-Path "$($r.dir)\console-1.log") { (Get-Item "$($r.dir)\console-1.log").Length } else { 0 }
			if ($len -ne $r.len) { $r.len = $len; $r.changed = $now; if ($r.stall) { Write-Host "  $($r.n): 出力が戻った"; $r.stall = $null } }
			if (-not $r.all -and (Read-Shared "$($r.dir)\console-1.log").Contains($lastCpu)) { $r.all = $now }
			if ($r.all -and ($now - $r.all).TotalSeconds -ge $After -and -not $r.stall) {
				Stop-Run $r
				$r.result = 'ok'
				continue
			}
			if (-not $r.stall -and ($now - $r.changed).TotalSeconds -ge $StallSec) {
				$r.stall = $now
				Write-Host "  $($r.n): 出力が $StallSec 秒止まった ($(if ($r.all) { 'CPU は全部起きた後' } else { 'CPU を起こしている途中' }))。終わるまで待つ"
			}
			if ($r.stall -and ($now - $r.stall).TotalSeconds -ge 420) {
				Stop-Run $r
				$r.result = '止まったまま'
			}
			if (($now - $r.t0).TotalSeconds -ge 900) {
				Stop-Run $r
				$r.result = '時間切れ'
			}
		}
	}
	foreach ($r in $runs) {
		$allSec = if ($r.all) { '{0:f1}' -f ($r.all - $r.t0).TotalSeconds } else { '' }
		$tot = '{0:f1}' -f ((Get-Date) - $r.t0).TotalSeconds
		$keep = $r.result -ne 'ok'
		if ($keep) { $bad++ }
		"$($r.n)`t$($r.result)`t$($r.code)`t$allSec`t$tot`t$(if ($keep) { $r.dir })" | Add-Content -Encoding utf8 $sum
		Write-Host ("{0,3}: {1} (CPU 全部まで {2} 秒)" -f $r.n, $r.result, $allSec)
		if (-not $keep) { Remove-Item -Recurse -Force $r.dir -ErrorAction SilentlyContinue }
	}
	# 前の回の ydkproc (作り置き) が残っていれば止める
	Start-Sleep -Milliseconds 300
	Get-Process ydkproc -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
}
Write-Host "終わった: $N 回のうち止めたのでない回 $bad。まとめ: $sum"
