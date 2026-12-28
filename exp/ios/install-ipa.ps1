# SPDX-License-Identifier: MIT
# .ipa を iOS に入れる。iOS が動いていればその場で、動いていなければ次の起動で入る。
#   pwsh -File exp\ios\install-ipa.ps1 アプリ.ipa
# エクスプローラーでは、同じフォルダの install-ipa.cmd に .ipa を落とせばよい (いくつでも)。
# 受けるのは、暗号化されていない .ipa (自分で作ったもの、オープンソースのもの) だけ。App Store のもの (FairPlay) は断る。
# 結果は起動の記録 (build\logs\ios-<Tag>\console.log) の「ydk_ipa:」の行。-Log にその場所を渡すと、終わるまで待って見せる。
param(
	[Parameter(Mandatory, Position = 0)][string]$Ipa,
	[string]$Dir = '', # 省いた時の決め方は iosdir.ps1
	[string]$Log = '',
	[int]$WaitSec = 600
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
$Ipa = (Resolve-Path -LiteralPath $Ipa).Path
. "$PSScriptRoot\iosdir.ps1"
$share = Join-Path (Get-IosDir $Dir) 'arm64'
if (-not (Test-Path $share)) { throw "$share が無い" }
$home_ = Join-Path $share 'ydk-ipa'
$inbox = Join-Path $home_ 'inbox'
New-Item -ItemType Directory -Force $inbox | Out-Null

# ゲスト側のプログラム。カーネルが起動の時に Data へ写すので、新しくしたら次の起動から効く
$agent = Join-Path $repo 'build\ub-ios\ipa\ydkinstalld'
if (-not (Test-Path $agent)) { throw "$agent が無い (先に tools\ios\build.ps1)" }
$to = Join-Path $home_ 'ydkinstalld'
if (-not (Test-Path $to) -or (Get-FileHash $agent).Hash -ne (Get-FileHash $to).Hash) { Copy-Item $agent $to -Force }

# 置き場に残っている前のものは、ここが作った名前のものだけを片付ける (ゲストは入れる前に Data へ写す)
Get-ChildItem $inbox -Filter '*.ipa' | Where-Object { $_.Name -match '-\d{14}\.ipa$' -and $_.LastWriteTime -lt (Get-Date).AddDays(-1) } | Remove-Item -Force

$tmp = Join-Path $inbox ('new-{0}.part' -f $PID)
try {
	$id = & python -I "$repo\tools\ios\ipa.py" resign $Ipa $tmp
	if ($LASTEXITCODE) {
		Write-Host "$(Split-Path -Leaf $Ipa) は入れられない (理由は上)"
		exit 1
	}
	$name = '{0}-{1}.ipa' -f $id, (Get-Date -Format 'yyyyMMddHHmmss')
	Move-Item -LiteralPath $tmp (Join-Path $inbox $name)
} finally {
	Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
}
Write-Host "置いた: $name"
if (-not $Log) { exit 0 }

$t0 = Get-Date
while (((Get-Date) - $t0).TotalSeconds -lt $WaitSec) {
	$hit = @(Select-String -LiteralPath $Log -Pattern ('ydk_ipa: 結果 \S+ {0}' -f [regex]::Escape($name)) -Encoding utf8 -ErrorAction SilentlyContinue)
	if ($hit.Count) {
		Select-String -LiteralPath $Log -Pattern 'ydk_ipa:' -Encoding utf8 | Select-Object -Last 8 | ForEach-Object { $_.Line }
		exit ($hit[0].Line -match '結果 成功 ' ? 0 : 1)
	}
	Start-Sleep -Seconds 2
}
Write-Host "$WaitSec 秒待っても、iOS から結果が来ない ($Log)"
exit 1
