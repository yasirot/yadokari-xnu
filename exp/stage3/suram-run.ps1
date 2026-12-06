$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path "$PSScriptRoot\..\..")
$d = 'build/logs/2026-12-01-stage3b'
$L = "$d/build5.log"
function Step($name, [scriptblock]$blk) { "== $name $(Get-Date -Format HH:mm:ss)" | Tee-Object -Append $L; & $blk; if ($LASTEXITCODE) { throw "$name failed ($LASTEXITCODE)" } }
$env:MSYSTEM = 'MSYS'; $env:CHERE_INVOKING = '1'
$w = (Resolve-Path 'download\work').Path; $b = "$w\backup-stage2"
Step 'restore' {
	Copy-Item "$b\nvram.bin" "$w\rec-suram\nvram.bin"
	Remove-Item "$w\target.img" -Confirm:$false
	New-Item -ItemType File "$w\target.img" | Out-Null
	fsutil sparse setflag "$w\target.img" | Out-Null
	fsutil file seteof "$w\target.img" (Get-Item "$b\target.img").Length | Out-Null
	python -I exp\debug-tools-2026-12-01\sparsecopy.py "$b\target.img" "$w\target.img" *>> $L
}
$o = "$d/suram7"
Step 'run' {
	python exp/debug-tools-2026-12-01/drive.py --out $o --play (Resolve-Path build\play-cp2).Path --timeout 14400 --shot-every 30 `
		--bootargs "-restore -rootdmg-ramdisk -no_panic_dialog -logOnCrash ydk_uexc=1 ydk_bootuuid=2DC3ABD8-18F9-43B6-AE94-BE3759E82FE4" `
		--args "-NoRestart -RecoveryDir $w\rec-suram -TargetDisk $w\target.img -RootDev disk2s1" > "$o.out" 2> "$o.err"
}
"== done $(Get-Date -Format HH:mm:ss)" | Tee-Object -Append $L
