#!/bin/bash
# SPDX-License-Identifier: MIT
#
# 本物の AMFI に、こちらで作ったコード (GPU の bundle など) を「確かめられた署名」として通させるための鍵を作る
# (internal/todo/plan-real-amfi.md)。AMFI は NVRAM の AMFITrustedKeys に置いた RSA の鍵で CMS 署名を確かめる
# (csr_check(CSR_ALLOW_APPLE_INTERNAL) が許す時。こちらの起動は kBootArgsFlagCSRBoot を立てるので許す)。
#   bash tools/mkamfikey.sh <出力のディレクトリ (download/amfi-key)>
# 出すもの (秘密の鍵を含むので git に入れない。download/ の下に置く):
#   key.pem、cert.pem、cert.der (自己署名、コード署名用)、sign.p12 (Mac の codesign に入れる。合言葉は p12pass.txt)
#   AMFITrustedKeys.xml (NVRAM の値。1 行)、amfikeys.txt (`nvram -f` の形: 名前<TAB>値。値の終わりに %00)
# 項目の形 (AMFI の AMFILoadTrustedKeysFromNVRam と CMSAddTrustedKey を逆アセンブルで読んだ):
#   {trustedKeys: [{name: 文字列, platform: 真偽 (真なら通った物にプラットフォームの印), SIVersion: 1,
#     SID: DER の IssuerAndSerialNumber, KeyType: 1 (RSA), KeyData: PKCS#1 の RSAPublicKey (DER),
#     digestTypes: 許すハッシュのビット (全部), certDigest: 証明書の DER の SHA-1}]}
# certDigest はユーザーの側の Security.framework (コード署名の要件の評価) が読む。無いと kernelmanager_helper が
# SIGSEGV で落ち、3 回目で panic した (12-05)
set -euo pipefail
OUT=$1
mkdir -p "$OUT"
cd "$OUT"
if [ ! -f key.pem ]; then
	openssl req -x509 -newkey rsa:2048 -sha256 -days 3650 -nodes -keyout key.pem -out cert.pem \
		-subj "/CN=yadokari-xnu local code signing/O=yadokari-xnu" \
		-addext "keyUsage=critical,digitalSignature" -addext "extendedKeyUsage=critical,codeSigning" \
		-addext "basicConstraints=critical,CA:false" 2>/dev/null
fi
openssl x509 -in cert.pem -outform DER -out cert.der
[ -f p12pass.txt ] || openssl rand -hex 16 > p12pass.txt
openssl pkcs12 -export -legacy -inkey key.pem -in cert.pem -out sign.p12 -passout "file:p12pass.txt" -name "yadokari-xnu local code signing" 2>/dev/null ||
	openssl pkcs12 -export -inkey key.pem -in cert.pem -out sign.p12 -passout "file:p12pass.txt" -name "yadokari-xnu local code signing"
openssl rsa -in key.pem -RSAPublicKey_out -outform DER -out pub-pkcs1.der 2>/dev/null
python3 - <<'PY'
import base64, hashlib
der = open('cert.der', 'rb').read()
def tl(b, i):
    t = b[i]; l = b[i + 1]; i += 2
    if l & 0x80:
        n = l & 0x7f; l = int.from_bytes(b[i:i + n], 'big'); i += n
    return t, l, i
def elem(b, i):
    """(タグ、全体の始まり、中身の始まり、終わり)"""
    s = i; t, l, c = tl(b, i); return t, s, c, c + l
# Certificate ::= SEQUENCE { tbsCertificate, ... }
_, _, c, _ = elem(der, 0)
_, _, tc, te = elem(der, c)          # tbsCertificate
i = tc
t, s, cc, e = elem(der, i)
if t == 0xa0: i = e                  # [0] version
t, s, cc, e = elem(der, i); serial = der[s:e]; i = e      # serialNumber (INTEGER、タグ込み)
t, s, cc, e = elem(der, i); i = e    # signature AlgorithmIdentifier
t, s, cc, e = elem(der, i); issuer = der[s:e]             # issuer Name (SEQUENCE、タグ込み)
body = issuer + serial
assert len(body) < 0x10000
if len(body) < 0x80: hdr = bytes([0x30, len(body)])
elif len(body) < 0x100: hdr = bytes([0x30, 0x81, len(body)])
else: hdr = bytes([0x30, 0x82, len(body) >> 8, len(body) & 0xff])
sid = hdr + body                     # IssuerAndSerialNumber
open('sid.der', 'wb').write(sid)
pub = open('pub-pkcs1.der', 'rb').read()
b64 = lambda x: base64.b64encode(x).decode()
xml = ('<dict><key>trustedKeys</key><array><dict>'
       '<key>name</key><string>yadokari-xnu</string>'
       '<key>platform</key><true/>'
       '<key>SIVersion</key><integer>1</integer>'
       '<key>SID</key><data>%s</data>'
       '<key>KeyType</key><integer>1</integer>'
       '<key>KeyData</key><data>%s</data>'
       '<key>digestTypes</key><integer>4294967295</integer>'
       '<key>certDigest</key><data>%s</data>'
       '</dict></array></dict>') % (b64(sid), b64(pub), b64(hashlib.sha1(der).digest()))
open('AMFITrustedKeys.xml', 'w').write(xml)
# AMFI は OSUnserializeXML(値, 長さ) で読み、XML は最後のバイトが NUL でないと黙って失敗する (「xml <unknown>」)。`nvram`の
# 値の %00 は NUL のバイトになる
open('amfikeys.txt', 'w').write('AMFITrustedKeys\t' + xml + '%00\n')
print('SID %d バイト、鍵 %d バイト、XML %d 字' % (len(sid), len(pub), len(xml)))
PY
ls -l
