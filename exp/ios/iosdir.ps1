# SPDX-License-Identifier: MIT
# iOS のイメージ (target.img、arm64\ など) のあるフォルダを決める。引数、環境変数 YDK_IOS_DIR、download\ios-dir.txt (1 行。git の外) の順に見る
function Get-IosDir([string]$Dir) {
	$file = Join-Path $PSScriptRoot '..\..\download\ios-dir.txt'
	if (-not $Dir) { $Dir = $env:YDK_IOS_DIR }
	if (-not $Dir -and (Test-Path $file)) { $Dir = "$(Get-Content $file -TotalCount 1)".Trim() }
	if (-not $Dir) { throw 'iOS image folder is not set: use -Dir, $env:YDK_IOS_DIR or download\ios-dir.txt' }
	(Resolve-Path -LiteralPath $Dir).Path
}
