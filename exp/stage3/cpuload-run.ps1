# cpuload (tools/perf/ubench/cpuload.c) を busybox の RAM ディスクのゲストで続けて走らせ、ゲストの 1 操作あたりにホストの CPU を
# どれだけ使うかを測る (todo の simcpu、12-13)。macOS を起こさない (tools/perf/ubench/run-guest.ps1 と同じ起こし方)。
# 1 回の起動で -Cmds を順に走らせ、cpuload の始めの印 (cpuload-start) から終わりの行 (cpuload:) までの間の、PC 全体のコア秒
# (% Processor Time を 50 ms おきに積む)、ydkd-xnu の CPU、この一式の ydkproc の CPU (生きているもの) を出す。
#   pwsh -File exp\stage3\cpuload-run.ps1 -Out <結果のディレクトリ> [-Cmds 'sys 8 200000','file 8 200'] [-Cpus 12] [-Env 'YDK_USPIN_US=1']
#     [-BootArgs 'ydk_kspin=0'] [-Tag 名前]
#   cpuload の作り方は tools/perf/ubench/build-cpuload.sh (既定の -Bin は build\cpuload)
# 出す行: 種類 プロセス 操作 | 壁 ms | PC のコア秒 | 1 操作の PC の CPU µs | ydkd-xnu の CPU 秒 | ydkproc の CPU 秒 | ゲストの user / sys ms
param([Parameter(Mandatory = $true)][string]$Out, [string[]]$Cmds = @('sys 8 200000', 'file 8 300', 'anon 8 300', 'cow 8 300', 'pingpong 4 100000'),
	[int]$Cpus = 12, [int]$Mem = 4096, [string[]]$Env = @(), [string]$BootArgs = '', [string]$Tag = '', [string]$Bin = '', [string]$Trap = 'debug',
	[int]$Watchdog = 600)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if (-not $Bin) { $Bin = Join-Path $repo 'build\cpuload' }
$b = Join-Path $repo 'build\xnu-boot'
$MacData = Join-Path $repo 'mac_data'
$BuildDir = Join-Path $repo 'build'
New-Item -ItemType Directory -Force $Out | Out-Null
$free = (Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory / 1MB
if ($free -lt 20) { throw ("空きの物理メモリが {0:N1} GB で 20 GB に足りない" -f $free) }
$name = 'run-' + (Get-Date -Format 'HHmmss')
$stdin = Join-Path $Out "$name-in.txt"
# 頭に慣らしを 1 つ (起動の直後はコンソールの出力が数秒遅れて届き、印の窓がずれる。12-13 の run-211331 の sys と file)
# -Cmds も pwsh -File では「a,b」の 1 つの文字列で来るのでカンマで割る
$Cmds = @($Cmds | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
$lines = @('/apple/ubench sys 1 1000', 'sleep 5') + @(foreach ($c in $Cmds) { "/apple/ubench $c"; 'sleep 2' })
[IO.File]::WriteAllText($stdin, (($lines + 'exit 3') -join "`n") + "`n")
$outf = Join-Path $Out "$name.txt"
$env:YDK_TRAP = $Trap
$env:YDK_PATCH_CACHE = Join-Path $Out 'patchcache'
New-Item -ItemType Directory -Force $env:YDK_PATCH_CACHE | Out-Null
# pwsh -File で渡すと配列が「a=1,b=2」の 1 つの文字列になるのでカンマでも割る
foreach ($e in @($Env | ForEach-Object { $_ -split ',' } | Where-Object { $_ })) { $k, $v = $e -split '=', 2; Set-Item "env:$k" $v }
# 共有キャッシュのビュー (run-guest.ps1 と同じ既定。12-15。-Env 'YDK_DSCVIEW=0' で前の形)
if (-not $env:YDK_DSCVIEW) { $env:YDK_DSCVIEW = '1' }
if ($env:YDK_DSCVIEW -eq '1') {
	if (-not $env:YDK_SHADOW_DIR) { $env:YDK_SHADOW_DIR = Join-Path $repo 'build\ubench-shadow' }
	if (-not $env:YDK_DSCFILL) { $env:YDK_DSCFILL = 'sparse' }
	New-Item -ItemType Directory -Force $env:YDK_SHADOW_DIR | Out-Null
}
$argv = @('--boot', "--watchdog=$Watchdog", "--cpus=$Cpus", "--mem=$Mem", ("`"--boot-args=rd=md0 $BootArgs`""), "`"--ramdisk=$b\dyld.cpio`"",
	"`"--hostdir=/usr/lib=$b\dyld-lib`"", "`"--hostdir=/apple=$Bin`"",
	"`"--hostdir=/System/Library/dyld=$MacData\System\Library\dyld`"", "`"$BuildDir\xnu.dylib`"")
$ncpu = [Environment]::ProcessorCount
$pc = New-Object System.Diagnostics.PerformanceCounter('Processor', '% Processor Time', '_Total')
[void]$pc.NextValue()
# 窓の中の内訳: Windows のカーネルの DPC と割り込み (どのプロセスにも付かない) の %、ほかのプロセスの CPU (多い順)
$pcDpc = New-Object System.Diagnostics.PerformanceCounter('Processor', '% DPC Time', '_Total'); [void]$pcDpc.NextValue()
$pcInt = New-Object System.Diagnostics.PerformanceCounter('Processor', '% Interrupt Time', '_Total'); [void]$pcInt.NextValue()
$pcPriv = New-Object System.Diagnostics.PerformanceCounter('Processor', '% Privileged Time', '_Total'); [void]$pcPriv.NextValue()
function Get-AllCpu { $h = @{}; foreach ($x in Get-Process) { try { $h[$x.Id] = @($x.ProcessName, $x.TotalProcessorTime.TotalSeconds) } catch {} }; $h }
$uprocPath = Join-Path $BuildDir 'ydkproc.exe'
function Get-UprocCpu { $s = 0.0; foreach ($x in @(Get-Process ydkproc -ErrorAction SilentlyContinue)) { try { if ($x.Path -eq $uprocPath) { $s += $x.TotalProcessorTime.TotalSeconds } } catch {} }; $s }
$p = Start-Process -FilePath "$BuildDir\ydkd-xnu.exe" -ArgumentList $argv -NoNewWindow -PassThru -RedirectStandardInput $stdin `
	-RedirectStandardOutput $outf -RedirectStandardError "$outf.err"
$h = $p.Handle # 終わった後も CPU の時間を読めるように持つ
$res = New-Object System.Collections.Generic.List[object]
$pos = 0L; $cur = $null; $last = Get-Date; $buf = ''
# 輪は出力の読みだけにして軽くする (前は 50 ms ごとに ydkproc を全部数えていて、利用者のもう 1 つの yadokari の ydkproc まで見て
# 1 周が印の間より長くなり、始めと終わりの印を同じ周で読んでいた)。PC の % は印の時だけ読む (NextValue は前に読んだ時からの平均)。
# ydkproc の CPU は 200 ms ごとに読む (終わった子の分は抜ける。目安)
$lastUp = Get-Date
while ($true) {
	Start-Sleep -Milliseconds 20
	$now = Get-Date
	if ($cur -and ($now - $lastUp).TotalMilliseconds -ge 200) { $cur.up = [math]::Max($cur.up, (Get-UprocCpu) - $cur.up0); $lastUp = $now }
	if (Test-Path $outf) {
		$fs = [IO.File]::Open($outf, 'Open', 'Read', 'ReadWrite')
		try { if ($fs.Length -gt $pos) { $fs.Seek($pos, 'Begin') | Out-Null; $n = $fs.Length - $pos; $bytes = New-Object byte[] $n; $r = $fs.Read($bytes, 0, $n); $pos += $r; $buf += [Text.Encoding]::UTF8.GetString($bytes, 0, $r) } } finally { $fs.Close() }
		while (($i = $buf.IndexOf("`n")) -ge 0) {
			$line = $buf.Substring(0, $i).TrimEnd("`r"); $buf = $buf.Substring($i + 1)
			if ($line -match '^cpuload-start: (.*)$') {
				$m1 = $Matches[1]; $all0 = Get-AllCpu
				[void]$pc.NextValue(); [void]$pcDpc.NextValue(); [void]$pcInt.NextValue(); [void]$pcPriv.NextValue(); $p.Refresh()
				$cur = [pscustomobject]@{ cmd = $m1; t0 = Get-Date; core = 0.0; x0 = $p.TotalProcessorTime.TotalSeconds; up0 = 0.0; up = 0.0; all0 = $all0 }
				$cur.up0 = Get-UprocCpu
			} elseif ($line -match '^cpuload: (\S+) (\d+) (\S+) (\S+) (\S+) (\S+) (\S+) (\S+)' -and $cur) {
				$mm = $Matches.Clone()
				$pcv = $pc.NextValue(); $dpc = $pcDpc.NextValue(); $int = $pcInt.NextValue(); $priv = $pcPriv.NextValue(); $p.Refresh()
				$win = ((Get-Date) - $cur.t0).TotalSeconds
				$cur.core = $win * $pcv / 100 * $ncpu
				# ほかのプロセス (ydkd-xnu と ydkproc 以外) の CPU の増え、多い順に 4 つ
				$all1 = Get-AllCpu
				$oth = foreach ($k in $all1.Keys) { $n = $all1[$k][0]; if ($n -in 'ydkd-xnu', 'ydkproc') { continue }; $d = $all1[$k][1] - $(if ($cur.all0.ContainsKey($k)) { $cur.all0[$k][1] } else { 0 }); if ($d -gt 0.05) { [pscustomobject]@{ n = $n; d = $d } } }
				$othS = ($oth | Measure-Object d -Sum).Sum
				$othTop = ($oth | Sort-Object d -Descending | Select-Object -First 4 | ForEach-Object { '{0} {1:N1}' -f $_.n, $_.d }) -join '、'
				$Matches = $mm
				$ops = [double]$Matches[3]
				# arr_ms: 2 つの印がホストに届いた間 (wall_ms とほぼ同じなら測りの窓が合っている)
				$res.Add([pscustomobject]@{ cmd = $cur.cmd; ops = $ops; wall_ms = [double]$Matches[4]; arr_ms = [math]::Round(((Get-Date) - $cur.t0).TotalMilliseconds)
					core_s = [math]::Round($cur.core, 2)
					pc_us_per_op = [math]::Round($cur.core * 1e6 / $ops, 2); xnu_s = [math]::Round($p.TotalProcessorTime.TotalSeconds - $cur.x0, 2)
					uproc_s = [math]::Round($cur.up, 2); g_user_ms = [double]$Matches[5]; g_sys_ms = [double]$Matches[6]; g_cpu_us_per_op = [double]$Matches[8] })
				# 印の間と壁時計が 10% より違えば、測りの窓がずれている (使わない)
				$res[-1] | Add-Member -NotePropertyName ok -NotePropertyValue ([math]::Abs($res[-1].arr_ms - $res[-1].wall_ms) -le 0.1 * $res[-1].wall_ms + 30)
				# dpc_s / int_s: DPC と割り込みのコア秒 (プロセスに付かない)。priv_s: 全体のカーネルのコア秒。other_s: ほかのプロセスの合計
				$res[-1] | Add-Member -NotePropertyName dpc_s -NotePropertyValue ([math]::Round($win * $dpc / 100 * $ncpu, 2))
				$res[-1] | Add-Member -NotePropertyName int_s -NotePropertyValue ([math]::Round($win * $int / 100 * $ncpu, 2))
				$res[-1] | Add-Member -NotePropertyName priv_s -NotePropertyValue ([math]::Round($win * $priv / 100 * $ncpu, 2))
				$res[-1] | Add-Member -NotePropertyName other_s -NotePropertyValue ([math]::Round([double]$othS, 2))
				$res[-1] | Add-Member -NotePropertyName other_top -NotePropertyValue $othTop
				$cur = $null
			}
		}
	}
	if ($p.HasExited) { break }
}
$hdr = "記録 $name $Tag (Cpus $Cpus、Env $($Env -join ' ')、BootArgs '$BootArgs'、Trap $Trap、PC の論理 CPU $ncpu、終了コード $($p.ExitCode))"
$tab = $res | Format-Table ok, cmd, ops, wall_ms, arr_ms, core_s, pc_us_per_op, xnu_s, uproc_s, priv_s, dpc_s, int_s, other_s, g_sys_ms, g_cpu_us_per_op -AutoSize | Out-String -Width 240
$tab += ($res | ForEach-Object { "  $($_.cmd): ほかのプロセス $($_.other_top)" }) -join "`n"
($hdr, $tab) | Set-Content (Join-Path $Out "$name-summary.txt") -Encoding utf8
$res | ForEach-Object { $_ | Add-Member -NotePropertyName tag -NotePropertyValue $Tag -PassThru } | Export-Csv (Join-Path $Out 'all.csv') -Append -Encoding utf8
$hdr; $tab
