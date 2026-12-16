# SPDX-License-Identifier: MIT
# Apple の AEA1 (profile 1、IPSW の .dmg.aea) の鍵を取り出す。鍵はファイルの頭の com.apple.wkms.fcs-key-url (Apple の公開サーバー) の P-256 の
# 秘密鍵で、fcs-response の wrapped-key を HPKE (DHKEM P-256 / HKDF-SHA256 / AES-256-GCM、base) で開いたもの。
#   python -I tools/aea/aeakey.py <x.dmg.aea> <鍵を書くファイル (32 バイト)>      鍵は画面に出さない
import sys, struct, json, base64, hashlib, hmac, urllib.request

P = 2**256 - 2**224 + 2**192 + 2**96 - 1
B = 0x5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b
G = (0x6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296, 0x4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5)

def add(a, b):
    if a is None: return b
    if b is None: return a
    if a[0] == b[0]:
        if (a[1] + b[1]) % P == 0: return None
        l = (3 * a[0] * a[0] - 3) * pow(2 * a[1], -1, P) % P
    else:
        l = (b[1] - a[1]) * pow(b[0] - a[0], -1, P) % P
    x = (l * l - a[0] - b[0]) % P
    return x, (l * (a[0] - x) - a[1]) % P

def mul(k, p):
    r = None
    while k:
        if k & 1: r = add(r, p)
        p = add(p, p)
        k >>= 1
    return r

def pt(b):
    assert len(b) == 65 and b[0] == 4
    x, y = int.from_bytes(b[1:33], 'big'), int.from_bytes(b[33:], 'big')
    assert (y * y - x * x * x + 3 * x - B) % P == 0, '曲線の上に無い'
    return x, y

def enc(p): return b'\4' + p[0].to_bytes(32, 'big') + p[1].to_bytes(32, 'big')
def H(k, d): return hmac.new(k, d, hashlib.sha256).digest()

def expand(prk, info, n):
    o, t, i = b'', b'', 1
    while len(o) < n:
        t = H(prk, t + info + bytes([i])); o += t; i += 1
    return o[:n]

# AES-256 の 1 ブロック (小さなデータだけなので表も持たない)
def xt(a): return (a << 1 ^ (0x1b if a & 0x80 else 0)) & 255
def gm(a, b):
    r = 0
    while b:
        if b & 1: r ^= a
        a = xt(a); b >>= 1
    return r
INV = [0] * 256
for i in range(1, 256):
    if not INV[i]:
        for j in range(1, 256):
            if gm(i, j) == 1: INV[i] = j; INV[j] = i; break
S = []
for i in range(256):
    v = INV[i]; S.append(v ^ (v << 1 | v >> 7) & 255 ^ (v << 2 | v >> 6) & 255 ^ (v << 3 | v >> 5) & 255 ^ (v << 4 | v >> 4) & 255 ^ 0x63)

def keys(k):
    w = [list(k[4 * i:4 * i + 4]) for i in range(8)]; rc = 1
    for i in range(8, 60):
        t = list(w[i - 1])
        if i % 8 == 0: t = [S[t[1]] ^ rc, S[t[2]], S[t[3]], S[t[0]]]; rc = xt(rc)
        elif i % 8 == 4: t = [S[x] for x in t]
        w.append([a ^ b for a, b in zip(w[i - 8], t)])
    return [sum(w[4 * r:4 * r + 4], []) for r in range(15)]

def block(rk, b):
    s = [a ^ c for a, c in zip(b, rk[0])]
    for r in range(1, 15):
        s = [S[s[(i + 4 * (i % 4)) % 16]] for i in range(16)]
        if r < 14:
            s = sum(([xt(c[i]) ^ xt(c[(i + 1) % 4]) ^ c[(i + 1) % 4] ^ c[(i + 2) % 4] ^ c[(i + 3) % 4] for i in range(4)] for c in (s[4 * k:4 * k + 4] for k in range(4))), [])
        s = [a ^ c for a, c in zip(s, rk[r])]
    return bytes(s)

def gcm_open(key, nonce, ct, aad=b''):
    rk = keys(key); h = int.from_bytes(block(rk, bytes(16)), 'big'); c, tag = ct[:-16], ct[-16:]
    def gmul(x, y):
        z = 0
        for i in range(127, -1, -1):
            if x >> i & 1: z ^= y
            y = y >> 1 ^ (0xe1 << 120 if y & 1 else 0)
        return z
    pad = lambda b: b + bytes(-len(b) % 16); g = 0; d = pad(aad) + pad(c) + struct.pack('>QQ', 8 * len(aad), 8 * len(c))
    for i in range(0, len(d), 16): g = gmul(g ^ int.from_bytes(d[i:i + 16], 'big'), h)
    j0 = nonce + b'\0\0\0\1'
    if (g ^ int.from_bytes(block(rk, j0), 'big')).to_bytes(16, 'big') != tag: raise SystemExit('HPKE: 印が合わない (鍵か式が違う)')
    o = b''
    for i in range(0, len(c), 16): o += bytes(a ^ b for a, b in zip(c[i:i + 16], block(rk, nonce + struct.pack('>I', 2 + i // 16))))
    return o

def der_key(pem):
    t = pem.strip()
    if b'BEGIN' in t: t = base64.b64decode(b''.join(l for l in t.splitlines() if not l.startswith(b'-')))
    i = t.index(b'\x02\x01\x01\x04\x20')  # ECPrivateKey: version 1、OCTET STRING 32
    return int.from_bytes(t[i + 5:i + 37], 'big')

def fields(path):
    with open(path, 'rb') as f:
        h = f.read(12); assert h[:4] == b'AEA1'; n, = struct.unpack_from('<I', h, 8); a = f.read(n)
    o, d = 0, {}
    while o < n:
        l, = struct.unpack_from('<I', a, o); k, v = a[o + 4:o + l].split(b'\0', 1); d[k.decode()] = v; o += l
    return d

def main():
    assert mul(1, G) == G and block(keys(bytes(range(32))), bytes.fromhex('00112233445566778899aabbccddeeff')).hex() == '8ea2b7ca516745bfeafc49904b496089'  # FIPS-197
    d = fields(sys.argv[1]); u = d['com.apple.wkms.fcs-key-url'].decode(); assert u.startswith('https://wkms-public.apple.com/')
    k = der_key(urllib.request.urlopen(urllib.request.Request(u, headers={'User-Agent': 'curl/8'}), timeout=60).read())
    r = json.loads(d['com.apple.wkms.fcs-response']); e, w = base64.b64decode(r['enc-request']), base64.b64decode(r['wrapped-key'])
    dh = mul(k, pt(e))[0].to_bytes(32, 'big'); pk = enc(mul(k, G))
    ks = b'KEM\0\x10'; hs = b'HPKE\0\x10\0\1\0\2'; V = b'HPKE-v1'
    L = lambda su, prk, lab, info, n: expand(prk, struct.pack('>H', n) + V + su + lab + info, n)
    ss = L(ks, H(b'', V + ks + b'eae_prk' + dh), b'shared_secret', e + pk, 32)
    ctx = b'\0' + H(b'', V + hs + b'psk_id_hash') + H(b'', V + hs + b'info_hash'); sec = H(ss, V + hs + b'secret')
    key = gcm_open(L(hs, sec, b'key', ctx, 32), L(hs, sec, b'base_nonce', ctx, 12), w)
    assert len(key) == 32; open(sys.argv[2], 'wb').write(key); print('鍵を書いた:', sys.argv[2])
main()
