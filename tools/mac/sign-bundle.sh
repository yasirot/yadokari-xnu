#!/bin/bash
# 本物の Mac (macmini) で、GPU の bundle にこちらの鍵で CMS 署名する (internal/todo/plan-real-amfi.md。tools/mkamfikey.sh の
# 鍵を本物の AMFI が NVRAM の AMFITrustedKeys で信じる)。作業は与えたディレクトリの中だけ。一時のキーチェーンもそこに作り、
# 終わったら消して、利用者のキーチェーンの探す順を元に戻す。
#   bash sign-bundle.sh <作業のディレクトリ>   (中に sign.p12、p12pass.txt、cert.der、reims-graphics.bundle.tgz を置く)
#   → <作業のディレクトリ>/reims-graphics.bundle.signed.tgz
set -euo pipefail
W=$1
cd "$W"
PW=$(cat p12pass.txt)
KC=$W/yk-sign.keychain-db
SAVED=$(security list-keychains -d user | sed 's/^ *"//; s/" *$//')
restore() {
	security delete-keychain "$KC" 2>/dev/null || true
	# shellcheck disable=SC2086
	eval "security list-keychains -d user -s $(printf '"%s" ' $SAVED)"
}
trap restore EXIT
rm -rf work "$KC"
mkdir work
tar -xzf reims-graphics.bundle.tgz -C work
security create-keychain -p "$PW" "$KC"
security unlock-keychain -p "$PW" "$KC"
security set-keychain-settings "$KC"
security import sign.p12 -k "$KC" -P "$PW" -T /usr/bin/codesign >/dev/null
security set-key-partition-list -S apple-tool:,apple:,codesign: -s -k "$PW" "$KC" >/dev/null
SHA1=$(openssl x509 -inform DER -in cert.der -noout -fingerprint -sha1 | sed 's/.*=//; s/://g')
# codesign は探す順のキーチェーンから署名の相手を探すので、署名の間だけ足す (終わりの restore で元に戻す)
# shellcheck disable=SC2086
eval "security list-keychains -d user -s \"$KC\" $(printf '"%s" ' $SAVED)"
security find-identity -p codesigning "$KC" | head -5
B=work/reims-graphics.bundle
codesign -f -s "$SHA1" --keychain "$KC" --timestamp=none "$B"
codesign -dvvv "$B" 2>&1 | grep -E 'Authority|Signature size|CDHash=|Format|TeamIdentifier|Identifier='
tar -czf reims-graphics.bundle.signed.tgz -C work reims-graphics.bundle
ls -l reims-graphics.bundle.signed.tgz
