# 試験のプログラム (Mach-O 1 つだけ) に、権利 (entitlements) の付いた ad-hoc の署名を付け直す。小さな環境で、JavaScriptCore の JIT のように権利を見る道を通すため。
#   python tests/a64/entsign.py 入力 出力 権利の名前...
import hashlib, struct, sys

src, dst, keys = sys.argv[1], sys.argv[2], sys.argv[3:]
m = bytearray(open(src, "rb").read())
ncmds = struct.unpack_from("<I", m, 16)[0]
p, sig, link, text = 32, None, None, None
for _ in range(ncmds):
    cmd, size = struct.unpack_from("<II", m, p)
    if cmd == 0x1D:
        sig = p
    if cmd == 0x19:
        name = bytes(m[p + 8 : p + 24]).rstrip(b"\0")
        link = p if name == b"__LINKEDIT" else link
        text = p if name == b"__TEXT" else text
    p += size
off = struct.unpack_from("<I", m, sig + 8)[0]


def blob(magic, body):
    return struct.pack(">II", magic, 8 + len(body)) + body


def tlv(t, b):
    n = len(b)
    return bytes([t]) + (bytes([n]) if n < 128 else bytes([0x82, n >> 8, n & 255])) + b


xml = '<?xml version="1.0" encoding="UTF-8"?>\n<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n<plist version="1.0"><dict>'
xml += "".join(f"<key>{k}</key><true/>" for k in sorted(keys)) + "</dict></plist>\n"
der = tlv(0x70, b"\x02\x01\x01" + tlv(0xB0, b"".join(tlv(0x30, tlv(0x0C, k.encode()) + b"\x01\x01\xff") for k in sorted(keys))))
req, ent, dere = blob(0xFADE0C01, struct.pack(">I", 0)), blob(0xFADE7171, xml.encode()), blob(0xFADE7172, der)
ident = b"ydk.test\0"
nsp, ncode = 7, (off + 4095) // 4096
hoff = 88 + len(ident) + 32 * nsp
cdlen = hoff + 32 * ncode
total = 12 + 8 * 4 + cdlen + len(req) + len(ent) + len(dere)
total = (total + 15) & ~15
struct.pack_into("<I", m, sig + 12, total)
lf = struct.unpack_from("<Q", m, link + 40)[0]  # fileoff
struct.pack_into("<Q", m, link + 48, off + total - lf)
struct.pack_into("<Q", m, link + 32, (off + total - lf + 0x3FFF) & ~0x3FFF)
h = lambda b: hashlib.sha256(b).digest()
sp = {2: h(req), 5: h(ent), 7: h(dere)}
cd = struct.pack(">IIIIIIIIIBBBBIIIIQQQQ", 0xFADE0C02, cdlen, 0x20400, 2, hoff, 88, nsp, ncode, off, 32, 2, 0, 12, 0, 0, 0, 0, 0, 0, struct.unpack_from("<Q", m, text + 48)[0], 1)
assert len(cd) == 88
cd += ident + b"".join(sp.get(k, bytes(32)) for k in range(nsp, 0, -1))
cd += b"".join(h(bytes(m[k * 4096 : min(off, (k + 1) * 4096)])) for k in range(ncode))
parts, at, idx, body = [(0, cd), (2, req), (5, ent), (7, dere)], 12 + 32, b"", b""
for t, b in parts:
    idx += struct.pack(">II", t, at)
    body += b
    at += len(b)
sb = struct.pack(">III", 0xFADE0CC0, at, len(parts)) + idx + body
open(dst, "wb").write(bytes(m[:off]) + sb.ljust(total, b"\0"))
