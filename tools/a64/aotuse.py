# SPDX-License-Identifier: MIT
# a64.aot (実行中に溜まった AOT) のページが、arm64e の共有キャッシュのどのライブラリのものかを数える。
# 鍵はページの中身なので、共有キャッシュの命令のページを全部読み、中身で引き当てる。
#   python -I tools/a64/aotuse.py <a64.aot> <共有キャッシュのディレクトリ>
# 出すもの: 使ったページの数、使ったライブラリの数、そのライブラリの命令のページの合計 (ライブラリ丸ごと変換するならこの量)
import mmap, os, struct, sys, glob

aot, dsc_dir = sys.argv[1], sys.argv[2]
f = open(aot, 'rb')
m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
SLOTS = 1 << 19
used = {}
seen = set()
for s in range(SLOTS):
    h, off = struct.unpack_from('<QQ', m, 4096 + 16 * s)
    if not h or off in seen:
        continue
    seen.add(off)
    cm, size = struct.unpack_from('<II', m, off)
    if cm != 0x4b4e4843:
        continue
    used[bytes(m[off + 32:off + 32 + 4096])] = size
print('AOT のページ', len(used))

maps = []  # (va, size, mmap, fileoff)
mainf = None
for p in sorted(glob.glob(os.path.join(dsc_dir, 'dyld_shared_cache_arm64e*'))):
    if p.endswith('.map') or p.endswith('.atlas'):
        continue
    fh = open(p, 'rb')
    mm = mmap.mmap(fh.fileno(), 0, access=mmap.ACCESS_READ)
    if mm[:7] != b'dyld_v1':
        continue
    if os.path.basename(p) == 'dyld_shared_cache_arm64e':
        mainf = mm
    mo, mc = struct.unpack_from('<II', mm, 16)
    for k in range(mc):
        va, sz, fo = struct.unpack_from('<QQQ', mm, mo + 32 * k)
        maps.append((va, sz, mm, fo))


def at(va, n):
    for (v, sz, mm, fo) in maps:
        if v <= va and va + n <= v + sz:
            return mm, fo + (va - v)
    return None, None


io, ic = struct.unpack_from('<II', mainf, 0x1c0)
tot_pages = 0
hit_pages = 0
lib_pages = {}
lib_hit = {}
for k in range(ic):
    a, = struct.unpack_from('<Q', mainf, io + 32 * k)
    po, = struct.unpack_from('<I', mainf, io + 32 * k + 24)
    name = mainf[po:mainf.find(b'\0', po)].decode()
    mm, o = at(a, 4096)
    if mm is None:
        continue
    magic, = struct.unpack_from('<I', mm, o)
    if magic != 0xfeedfacf:
        continue
    ncmds, = struct.unpack_from('<I', mm, o + 16)
    lc = o + 32
    pages = set()
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', mm, lc)
        if cmd == 0x19:
            ns, = struct.unpack_from('<I', mm, lc + 64)
            for s in range(ns):
                sec = lc + 72 + 80 * s
                sa, sz2 = struct.unpack_from('<QQ', mm, sec + 32)
                fl, = struct.unpack_from('<I', mm, sec + 64)
                if (fl & 0x80000400) and sz2:
                    for pb in range(sa & ~0xfff, sa + sz2, 4096):
                        pages.add(pb)
        lc += sz
    n = h = 0
    for pb in pages:
        mm2, o2 = at(pb, 4096)
        if mm2 is None:
            continue
        n += 1
        if bytes(mm2[o2:o2 + 4096]) in used:
            h += 1
    tot_pages += n
    hit_pages += h
    lib_pages[name] = n
    lib_hit[name] = h

libs_used = [x for x in lib_hit if lib_hit[x]]
print('共有キャッシュの命令のページ', tot_pages, 'うち AOT にあった', hit_pages)
print('ライブラリ', len(lib_pages), 'うち使った', len(libs_used))
print('使ったライブラリの命令のページの合計', sum(lib_pages[x] for x in libs_used))
top = sorted(libs_used, key=lambda x: -lib_pages[x])[:15]
for x in top:
    print('  %7d / %7d  %s' % (lib_hit[x], lib_pages[x], x))
