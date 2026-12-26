#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""止めてある macOS のディスクのイメージ (APFS) から、フォルダかファイルを Windows のフォルダへ取り出す。読むだけ。
exp/stage3/apfsr.py の読み手に、節の取り置きと、圧縮したファイル (decmpfs 3、4、7、8、9、11、12) の展開を足したもの。
  python -I tools/a64/apfsx.py IMG VOL PATH OUT [--links] [--macho DIR] [--dmg PATH]
OUT/ の下に PATH の中身を置く。シンボリックリンクは、既定では <OUT>/.links に「場所<TAB>先」と書くだけ。--links なら、先の中身を
ハードリンクで置く (小さな環境の --hostdir にはシンボリックリンクが無いため)。
--macho: ふつうのファイルは書かず、arm64 の実行コードを持つ Mach-O だけを <DIR>/<番号> に置き、一覧 (<DIR>/list.tsv: 番号、場所、大きさ) を作る。
展開の DLL: gcc -O2 -maes -msha -shared -static -o build/a64/simfs-lz.dll exp/stage3/simfs-lz.c (simfs.py と同じもの)"""
import collections, ctypes, functools, os, runpy, struct, sys, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..', '..')
argv = sys.argv[1:]
incache, croot = set(), ''  # --cache FILE ROOT: この共有キャッシュ (dyld_sim_shared_cache_arm64) に入っているライブラリは出さない。ROOT はキャッシュの中のパスの根
if '--cache' in argv:
    i = argv.index('--cache')
    with open(argv[i + 1], 'rb') as cf:
        ch = cf.read(0x200)
        io, ic = struct.unpack_from('<II', ch, 0x1c0)
        cf.seek(0)
        cb = cf.read(io + 32 * ic + (4 << 20))
    for j in range(ic):
        po = struct.unpack_from('<I', cb, io + 32 * j + 24)[0]
        if po >= len(cb):
            sys.exit('キャッシュの一覧が読めない')
        incache.add(cb[po:cb.index(b'\0', po)].decode())
    croot = argv[i + 2]
    del argv[i:i + 3]
dmg = None  # --dmg PATH: IMG の中の 'Macintosh HD - Data' にある dmg (iOS シミュレーターのランタイム。LZFSE) の中を読む
if '--dmg' in argv:
    i = argv.index('--dmg')
    dmg = argv[i + 1]
    del argv[i:i + 2]
links = '--links' in argv
if links:
    argv.remove('--links')
macho = None
if '--macho' in argv:
    i = argv.index('--macho')
    macho = argv[i + 1]
    del argv[i:i + 2]
img, vol, path, out = argv
if dmg:
    sys.argv = ['simfs.py', img, dmg, 'LIB']
    runpy.run_path(os.path.join(ROOT, 'exp', 'stage3', 'simfs.py'), run_name='lib')
    img = 'SIM'
sys.argv = ['apfsr.py', img, 'none']
G = runpy.run_path(os.path.join(ROOT, 'exp', 'stage3', 'apfsr.py'), run_name='lib')
g = G['getvol'].__globals__
raw_blk, raw_entries = g['blk'], g['node_entries']


@functools.lru_cache(60000)
def entries_at(n):
    return raw_entries(raw_blk(n))


class Node(bytes):
    __slots__ = ()


@functools.lru_cache(60000)
def blk1(n):
    return raw_blk(n)


ent_cache = collections.OrderedDict()


def entries(b):
    k = id(b)
    e = ent_cache.get(k)
    if e is not None and e[0] is b:
        return e[1]
    r = raw_entries(b)
    ent_cache[k] = (b, r)
    if len(ent_cache) > 60000:
        ent_cache.popitem(last=False)
    return r


g['blk'] = lambda n, cnt=1: blk1(n) if cnt == 1 else raw_blk(n, cnt)
g['node_entries'] = entries
g['omap_lookup'] = functools.lru_cache(400000)(g['omap_lookup'])
V = G['getvol'](vol)
u16, u32, u64 = G['u16'], G['u32'], G['u64']

L = ctypes.CDLL(os.path.abspath(os.path.join(ROOT, 'build', 'a64', 'simfs-lz.dll')))
L.lz.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]


def lz(src, n):
    buf = ctypes.create_string_buffer(n + 64)
    r = L.lz(src, len(src), buf, n)
    if r:
        raise ValueError('LZFSE の展開に失敗 %d' % r)
    return buf.raw[:n]


def lzvn(src, n):  # 生の LZVN に、LZFSE の入れ物 (bvxn の塊と終わりの印) を着せて渡す
    return lz(b'bvxn' + struct.pack('<II', n, len(src)) + src + b'bvx$', n)


def content(ino):
    """ファイルの中身 (圧縮は展開して)"""
    info = V.inode_info(ino)
    if not info['bsdflags'] & 0x20:  # UF_COMPRESSED
        return bytes(V.read_stream(info['priv'], info['size'] or 0))[:info['size'] or 0]
    xa = V.xattrs(ino)
    h = xa['com.apple.decmpfs']
    h = h[1] if h[0] == 'embedded' else bytes(V.read_stream(h[1], h[2]))[:h[2]]
    _, ty, n = struct.unpack_from('<4sIQ', h, 0)
    body = h[16:]
    if ty in (3, 7, 9, 11):
        if ty == 9:
            return body[1:1 + n] if body[:1] == b'\xcc' else body[:n]
        if ty == 3:
            return body[1:1 + n] if body[:1] and body[0] & 0xf == 0xf else zlib.decompress(body)
        if ty == 7:
            return body[1:1 + n] if body[:1] == b'\x06' else lzvn(body, n)
        return body[1:1 + n] if body[:1] == b'\xff' else lz(body, n)
    rf = xa['com.apple.ResourceFork']
    rs = rf[1] if rf[0] == 'embedded' else bytes(V.read_stream(rf[1], rf[2]))[:rf[2]]
    nc = (n + 0xffff) >> 16
    res = []
    if ty == 4:
        base = struct.unpack_from('>I', rs, 0)[0] + 4
        for c in range(nc):
            o, l = struct.unpack_from('<II', rs, base + 4 + 8 * c)
            b = rs[base + o:base + o + l]
            res.append(b[1:] if b[0] & 0xf == 0xf else zlib.decompress(b))
    elif ty in (8, 12, 10):
        offs = struct.unpack_from('<%dI' % (nc + 1), rs, 0)
        for c in range(nc):
            b = rs[offs[c]:offs[c + 1]]
            want = min(0x10000, n - (c << 16))
            if ty == 10:
                res.append(b[1:1 + want])
            elif ty == 8:
                res.append(b[1:1 + want] if b[0] == 6 else lzvn(b, want))
            else:
                res.append(b[1:1 + want] if b[0] == 0xff else lz(b, want))
    else:
        raise ValueError('decmpfs の型 %d は知らない' % ty)
    r = b''.join(res)
    if len(r) != n:
        raise ValueError('展開した大きさが違う %d / %d' % (len(r), n))
    return r


def peek(ino, info):
    """頭の 4 バイトだけ (圧縮していないファイルを全部読まずに Mach-O かを見る)"""
    if info['bsdflags'] & 0x20:
        return None
    return bytes(V.read_stream(info['priv'], info['size'] or 0, maxbytes=4096))[:4]


def arm_code(b):
    """arm64 (e) の切り身 (Mach-O の本体)。無ければ None"""
    if b[:4] == b'\xca\xfe\xba\xbe' and len(b) > 8 and struct.unpack_from('>I', b, 4)[0] < 20:
        for i in range(struct.unpack_from('>I', b, 4)[0]):
            ct, _, o, s, _ = struct.unpack_from('>5I', b, 8 + 20 * i)
            if ct == 0x100000c:
                return b[o:o + s]
        return None
    if b[:4] == b'\xcf\xfa\xed\xfe' and struct.unpack_from('<I', b, 4)[0] == 0x100000c and struct.unpack_from('<I', b, 12)[0] in (2, 6, 7, 8):
        return b
    return None


def symlink_of(ino):
    x = V.xattrs(ino).get('com.apple.fs.symlink')
    return x[1].rstrip(b'\0').decode('utf-8', 'replace') if x and x[0] == 'embedded' else None


st = dict(files=0, bytes=0, bad=0)
sym, found = [], []


def put(ino, dst, name):
    info = V.inode_info(ino)
    try:
        if macho:
            if incache and (path + '/' + name)[len(croot):] in incache:
                return
            if not ((info['size'] or 0) >= 4096 or info['bsdflags'] & 0x20):
                return
            m = peek(ino, info)
            if m is not None and m not in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe'):
                return
            b = content(ino)
            a = arm_code(b)
            if a is None:
                return
            found.append((name, len(a)))
            with open(os.path.join(macho, '%05d' % (len(found) - 1)), 'wb') as f:
                f.write(a)
            b = a
        else:
            b = content(ino)
            with open(dst, 'wb') as f:
                f.write(b)
        st['files'] += 1
        st['bytes'] += len(b)
    except Exception as e:
        st['bad'] += 1
        print('NG', name, repr(e)[:160], flush=True)


SKIP = tuple('<>:"|?*')


def walk(ino, rel):
    d = os.path.join(out, *rel.split('/')) if rel else out
    if not macho:
        os.makedirs(d, exist_ok=True)
    for name, cid, t in V.children(ino):
        r = rel + '/' + name if rel else name
        if not macho and any(c in name for c in SKIP):
            print('NG Windows に置けない名前', r)
            continue
        if t == 4:
            walk(cid, r)
        elif t == 8:
            put(cid, os.path.join(d, name), r)
        elif t == 10:
            sym.append((r, symlink_of(cid)))


def link_tree(src, dst):
    if os.path.isdir(src):
        os.makedirs(dst, exist_ok=True)
        for n in os.listdir(src):
            link_tree(os.path.join(src, n), os.path.join(dst, n))
    elif not os.path.exists(dst):
        try:
            os.link(src, dst)
        except OSError:  # ハードリンクは 1 ファイル 1023 個まで
            import shutil
            shutil.copyfile(src, dst)


t0 = time.time()
ino = V.lookup(path)
if ino is None:
    sys.exit('無い: ' + path)
if macho:
    os.makedirs(macho, exist_ok=True)
mode = V.inode_info(ino)['mode'] & 0o170000
if mode == 0o040000:
    walk(ino, '')
else:
    os.makedirs(out, exist_ok=True)
    put(ino, os.path.join(out, path.rsplit('/', 1)[1]), path)
if macho:
    with open(os.path.join(macho, 'list.tsv'), 'w', encoding='utf-8') as f:
        for i, (n, s) in enumerate(found):
            f.write('%05d\t%s\t%d\n' % (i, n, s))
elif links:
    left = sym
    for _ in range(8):  # リンクの先がリンクのことがあるので、減らなくなるまで
        rest = []
        for r, to in left:
            if not to or to.startswith('/'):
                continue
            src = os.path.normpath(os.path.join(out, os.path.dirname(r), to))
            if os.path.exists(src) and os.path.normcase(src) not in os.path.normcase(os.path.join(out, r)):
                link_tree(src, os.path.join(out, *r.split('/')))
            else:
                rest.append((r, to))
        if len(rest) == len(left) or not rest:
            left = rest
            break
        left = rest
    if left:
        print('先の無いリンク %d 個 (例 %s)' % (len(left), left[0]))
elif sym:
    with open(os.path.join(out, '.links'), 'w', encoding='utf-8') as f:
        for r, to in sym:
            f.write('%s\t%s\n' % (r, to))
print('%d 個、%.1f MB、リンク %d 個、失敗 %d 個、%.0f 秒' % (st['files'], st['bytes'] / 2**20, len(sym), st['bad'], time.time() - t0))
