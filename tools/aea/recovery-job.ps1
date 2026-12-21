# SPDX-License-Identifier: MIT
# macOS 26 の Recovery (build\play-s3 と download\work\basesystem26.img) を 1 回起こし、ターミナルで台本を root で走らせて電源を切る。
# tools/aea/ipsw-mkdisk.ps1 と tools/aea/mkisc.ps1 が読み込んで使う (それだけでは何もしない)。
#   . tools\aea\recovery-job.ps1
#   Invoke-RecoveryJob -Target <書くディスク> -Go <sh の台本> [-Files <フォルダ>] [-Raw <生のファイル>, ...] -Log <記録のフォルダ>
# - 入れた macOS もパスワードも要らない (Recovery のターミナルは初めから root)
# - ゲストへは 3 つ目のディスク (tools/aea/ipsw-host.py mkpayload) で渡す。区画 1 が tar (ydk/go.sh と -Files の中身)、区画 2 からが -Raw。
#   Recovery では hostFS の共有は付かない (付けるのは loginwindow が起きた時)
# - 台本からは $PAY (tar の区画の /dev/rdisk…s1) と $RAW (その頭。${RAW}2 が 1 つ目の -Raw) が見える。
#   終わりに done_ok か fail を呼ぶ。どちらも電源を切る
# - NVRAM は使い捨て。言語は日本語で起こす (選ぶ画面を出さない)

function Invoke-RecoveryJob {
	param([Parameter(Mandatory = $true)][string]$Target, [Parameter(Mandatory = $true)][string]$Go, [string]$Files = '', [string[]]$Raw = @(),
		[Parameter(Mandatory = $true)][string]$Log, [int]$TimeoutSec = 1200, [int]$Cpus = 6, [int]$Mem = 6144)
	$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
	if (Get-Process ydkd-xnu -ErrorAction SilentlyContinue) { throw 'ydkd-xnu がもう動いている' }
	if (Get-Process vmmemWSL -ErrorAction SilentlyContinue) { throw 'WSL2 が動いている。wsl --shutdown してから起こす' }
	New-Item -ItemType Directory -Force $Log | Out-Null
	$Log = (Resolve-Path $Log).Path
	$Target = (Resolve-Path $Target).Path
	$stage = Join-Path $Log 'payload'
	$pay = Join-Path (Split-Path -Parent $Target) '_payload.img'
	foreach ($x in $Log, $Target, $pay) { if ($x -match '\s') { throw "空白のあるパスは渡せない: $x" } }
	New-Item -ItemType Directory -Force $stage | Out-Null
	if ($Files) { Copy-Item (Join-Path $Files '*') $stage -Recurse -Force }
	$head = @'
#!/bin/sh
mkdir /private/var/tmp/ydk/lock 2>/dev/null || exit 0
exec >/dev/console 2>&1
echo YDK-JOB-START
PAY=$(cat /private/var/tmp/ydk/dev)
RAW=${PAY%1}
fail() { echo "YDK-JOB-FAIL $*"; sync; shutdown -h now; exit 1; }
done_ok() { sync; echo YDK-JOB-OK; shutdown -h now; exit 0; }

'@
	[IO.File]::WriteAllText("$stage\go.sh", (($head + $Go) -replace "`r`n", "`n"), (New-Object Text.UTF8Encoding $false))
	$o = @(& python -I "$repo\tools\aea\ipsw-host.py" mkpayload $pay $stage @Raw 2>&1)
	if ($LASTEXITCODE) { throw "mkpayload が失敗: $($o -join ' ')" }
	$tool = "$repo\exp\debug-tools-2026-12-01"
	$job = $null
	try {
		$pargs = @("$tool\drive.py", '--out', $Log, '--play', "$repo\build\play-s3", '--timeout', "$TimeoutSec", '--shot-every', '5',
			'--stop-regex', 'panic\(', '--stop-delay', '5', '--bootargs=-no_panic_dialog',
			'--args', "`"-NoRestart -NoNet -Cpus $Cpus -Mem $Mem -TargetDisk $Target -NvramFile $Log\nvram.bin -ExtraDisk $pay`"")
		$job = Start-Process -FilePath python -ArgumentList $pargs -WindowStyle Hidden -PassThru -RedirectStandardOutput "$Log\drive.out" -RedirectStandardError "$Log\drive.err"
		$null = $job.Handle
		$t0 = Get-Date
		$boot = "$Log\boot.log"
		# 画面が出たら (写しの明るさが 15 を超えたら)、ターミナルを開いて台本を起こす。早すぎて受け取られなければ打ち直す (台本は 1 回しか走らない)
		$lines = @(
			'mkdir -p /private/var/tmp/ydk',
			'for d in /dev/rdisk*s1',
			'do [ "$(dd if=$d bs=4096 count=1 2>/dev/null | head -c 9)" = ydk/go.sh ] && dd if=$d bs=1m 2>/dev/null | tar -xqf - -C /private/var/tmp ydk/go.sh && echo $d > /private/var/tmp/ydk/dev',
			'done',
			'sh /private/var/tmp/ydk/go.sh'
		)
		$started = $false; $tries = 0; $next = $null
		while (-not $job.WaitForExit(2000)) {
			$el = ((Get-Date) - $t0).TotalSeconds
			if (-not $started) {
				if ((Test-Path $boot) -and (Select-String -Path $boot -Pattern 'YDK-JOB-START' -Quiet)) {
					$started = $true
					Write-Host "  [Recovery] 台本が走り始めた ($([int]$el) 秒)"
					continue
				}
				if ($null -eq $next) {
					$lit = (Test-Path "$Log\frames.tsv") -and (Get-Content "$Log\frames.tsv" | Where-Object { $c = $_ -split "`t"; $c.Count -ge 3 -and [double]$c[2] -ge 15 })
					if ($lit) { Write-Host "  [Recovery] 画面が出た ($([int]$el) 秒)"; $next = $el + 10 }
				} elseif ($el -ge $next) {
					if (++$tries -gt 10) { New-Item -ItemType File "$Log\STOP" -Force | Out-Null; throw "Recovery のターミナルで台本を起こせなかった ($Log の fb-*.png)" }
					& python "$tool\send.py" $Log 'TERM' | Out-Null
					Start-Sleep 5
					foreach ($l in $lines) { & python "$tool\send.py" $Log "CMD:$l" | Out-Null; Start-Sleep -Milliseconds 700 }
					$next = ((Get-Date) - $t0).TotalSeconds + 20
				}
			}
		}
		$marks = if (Test-Path $boot) { @(Select-String -Path $boot -Pattern 'YDK-JOB-(OK|FAIL.*)' | Where-Object { $_.Line -notmatch 'echo' } | ForEach-Object { $_.Matches[0].Value }) } else { @() }
		Write-Host "  [Recovery] 終わった ($([int]((Get-Date) - $t0).TotalSeconds) 秒): $($marks -join ' ')"
		if ($marks -notcontains 'YDK-JOB-OK') {
			if (Test-Path $boot) { Get-Content $boot -Tail 40 | Write-Host }
			throw "Recovery の仕事が終わらなかった ($Log\boot.log)"
		}
	} finally {
		if ($job -and -not $job.HasExited) { New-Item -ItemType File "$Log\STOP" -Force | Out-Null; $null = $job.WaitForExit(30000) }
		Remove-Item $pay, "$pay.ydkread", "$Target.ydkread" -Force -ErrorAction SilentlyContinue
		Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
	}
}
