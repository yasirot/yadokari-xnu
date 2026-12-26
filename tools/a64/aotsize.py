# SPDX-License-Identifier: MIT
import mmap, struct, sys
f = open(sys.argv[1], 'rb'); m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
SLOTS = 1 << 19
HOT_OFF = (4096 + SLOTS * 16 + 0xffff) & ~0xffff
# struct hot size: 8+16+12+28 + 4096*16 + 65536*8
hot_sz = 8 + 16 + 12 + 28 + 4096 * 16 + 65536 * 8
DATA_OFF = (HOT_OFF + hot_sz + 0xffff) & ~0xffff
magic, stamp, limit, used = struct.unpack_from('<QQQQ', m, 0)
print('used MB', used / 2**20)
seen = set(); n = tot = code = meta = blocks = 0
for s in range(SLOTS):
    h, off = struct.unpack_from('<QQ', m, 4096 + 16 * s)
    if not h or off in seen: continue
    seen.add(off)
    cm, size, check, nblk, coff, csz, pad = struct.unpack_from('<IIQIIII', m, off)
    if cm != 0x4b4e4843: continue
    n += 1; tot += size; code += csz; blocks += nblk
    meta += coff - (32 + 4096)
print('pages', n, 'avg KB', tot / n / 1024, 'code KB', code / n / 1024, 'meta KB', meta / n / 1024, 'page 4 KB', 'blocks/page', blocks / n)
