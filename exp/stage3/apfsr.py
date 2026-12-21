#!/usr/bin/env python3
# Minimal read-only APFS container reader (no encryption). Untrusted input: only parses bytes.
# usage:
#   apfsr.py IMG vols
#   apfsr.py IMG ls VOLNAME PATH [depth]
#   apfsr.py IMG get VOLNAME PATH OUTFILE [maxbytes]
#   apfsr.py IMG head VOLNAME PATH NBYTES        (hex of first bytes + last 512 bytes magic check)
#   apfsr.py IMG xattrs VOLNAME PATH
#   apfsr.py IMG bootinfo [SYSTEM_VOLNAME]          (入れた macOS を起こすのに要る値。tools/start-macos.ps1 が読む)
import sys, struct, zlib

BS = 4096
f = open(sys.argv[1], 'rb')
# 円盤のイメージ (GPT) なら、コンテナの始まりのバイトの位置を APFSR_OFF で渡す (target.img は 409640*512)。
# APFSR_OFF が無ければ GPT の区画の表から APFS の区画 (型 7C3457EF-0000-11AA-AA11-00306543ECAC) を探し、
# GPT でなければ 0 (コンテナだけのイメージ)。区画の表の 1 区画は 512 バイトとする
import os
OFF = int(os.environ.get('APFSR_OFF', '0'))
if 'APFSR_OFF' not in os.environ:
    f.seek(512)
    gh = f.read(92)
    if gh[:8] == b'EFI PART':
        ent_lba, nent, esz = struct.unpack_from('<QII', gh, 72)
        if 128 <= esz <= 4096 and 0 < nent <= 1024:
            f.seek(ent_lba * 512)
            tab = f.read(nent * esz)
            apfs_type = bytes.fromhex('EF57347C0000AA11AA1100306543ECAC')
            for i in range(nent):
                e = tab[i * esz:(i + 1) * esz]
                if e[:16] == apfs_type:
                    OFF = struct.unpack_from('<Q', e, 32)[0] * 512
                    break

def blk(n, cnt=1):
    f.seek(OFF + n * BS)
    return f.read(BS * cnt)

def u16(b, o): return struct.unpack_from('<H', b, o)[0]
def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def u64(b, o): return struct.unpack_from('<Q', b, o)[0]

def node_entries(b):
    flags, level, nkeys = u16(b, 0x20), u16(b, 0x22), u32(b, 0x24)
    toff, tlen = u16(b, 0x28), u16(b, 0x2a)
    kstart = 0x38 + toff + tlen
    vend = BS - (40 if flags & 1 else 0)
    out = []
    for i in range(nkeys):
        if flags & 4:
            ko, vo = struct.unpack_from('<HH', b, 0x38 + toff + i * 4)
            kl, vl = 16, 16
        else:
            ko, kl, vo, vl = struct.unpack_from('<HHHH', b, 0x38 + toff + i * 8)
        k = b[kstart + ko: kstart + ko + kl]
        v = b[vend - vo: vend - vo + vl] if vo != 0xffff else b''
        out.append((k, v))
    return flags, level, out

# ---- container superblock: latest checkpoint ----
b0 = blk(0)
assert b0[0x20:0x24] == b'NXSB'
desc_base, desc_blocks = u64(b0, 0x70), u32(b0, 0x68)
best = None
for i in range(desc_blocks & 0x7fffffff):
    b = blk(desc_base + i)
    if b[0x20:0x24] == b'NXSB':
        xid = u64(b, 0x10)
        if best is None or xid > best[0]:
            best = (xid, b)
nx = best[1]
NXID = best[0]

def omap_lookup(omap_paddr, oid, maxxid):
    om = blk(omap_paddr)
    tree = u64(om, 0x30)
    n = blk(tree)
    while True:
        flags, level, ents = node_entries(n)
        cand = None
        for k, v in ents:
            ko, kx = u64(k, 0), u64(k, 8)
            if (ko, kx) <= (oid, maxxid):
                cand = (k, v)
            else:
                break
        if cand is None:
            return None
        if level == 0:
            k, v = cand
            if u64(k, 0) != oid:
                return None
            return u64(v, 8)
        n = blk(u64(cand[1], 0))

nx_omap = u64(nx, 0xa0)
vols = []
for i in range(100):
    oid = u64(nx, 0xb8 + i * 8)
    if oid == 0:
        continue
    pa = omap_lookup(nx_omap, oid, NXID)
    if pa is None:
        continue
    vb = blk(pa)
    if vb[0x20:0x24] != b'APSB':
        continue
    name = vb[0x2c0:0x3c0].split(b'\0')[0].decode('utf-8', 'replace')
    vols.append(dict(name=name, sb=vb, xid=u64(vb, 0x10), incompat=u64(vb, 0x38), role=u16(vb, 0x3c4),
                     omap=u64(vb, 0x80), root=u64(vb, 0x88), uuid=vb[0xf0:0x100], fext=u64(vb, 0x408),
                     fs_flags=u64(vb, 0x108), crypt=u64(vb, 0x108) & 1, group=vb[0x3f0:0x400]))

def fmt_uuid(b):
    h = b.hex().upper()
    return '%s-%s-%s-%s-%s' % (h[0:8], h[8:12], h[12:16], h[16:20], h[20:32])

class Vol:
    def __init__(self, v):
        self.v = v
        self.hashed = bool(v['incompat'] & 9)
        self.sealed = bool(v['incompat'] & 0x20)
    def vnode(self, oid):
        # 封印したボリューム: fs の木は物理 (apfs_root_tree_type に OBJ_PHYSICAL)。omap を通さない
        if u32(self.v['sb'], 0x74) & 0x40000000:
            return blk(oid)
        pa = omap_lookup(self.v['omap'], oid, self.v['xid'])
        return blk(pa)
    def records(self, oid, typ):
        """all (key, val) with obj id == oid and type == typ"""
        out = []
        def walk(n, phys):
            flags, level, ents = node_entries(n)
            keys = [(u64(k, 0) & 0x0fffffffffffffff, u64(k, 0) >> 60) for k, v in ents]
            for i, (k, v) in enumerate(ents):
                kk = keys[i]
                if level == 0:
                    if kk == (oid, typ):
                        out.append((k, v))
                else:
                    nxt = keys[i + 1] if i + 1 < len(keys) else None
                    if kk > (oid, typ):
                        break
                    if nxt is not None and nxt < (oid, typ):
                        continue
                    walk(self.vnode(u64(v, 0) + rel), False)
        # 封印した木を omap で引く形 (Cryptex のイメージ) では、ハッシュ付きの節 (0x8) の子の番号が根の番号からの差で入っている
        root = self.vnode(self.v['root'])
        rel = self.v['root'] if u16(root, 0x20) & 8 and not u32(self.v['sb'], 0x74) & 0x40000000 else 0
        walk(root, False)
        return out
    def children(self, ino):
        res = []
        for k, v in self.records(ino, 9):
            if self.hashed:
                nl = u32(k, 8) & 0x3ff
                name = k[12:12 + nl - 1]
            else:
                nl = u16(k, 8)
                name = k[10:10 + nl - 1]
            res.append((name.decode('utf-8', 'replace'), u64(v, 0), u16(v, 16) & 0xf))
        return res
    def inode(self, ino):
        r = self.records(ino, 3)
        return r[0][1] if r else None
    def lookup(self, path):
        ino = 2
        for comp in [c for c in path.split('/') if c]:
            m = [c for c in self.children(ino) if c[0].lower() == comp.lower()] if True else []
            ex = [c for c in m if c[0] == comp]
            m = ex or m
            if not m:
                return None
            ino = m[0][1]
        return ino
    def xattrs(self, ino):
        res = {}
        for k, v in self.records(ino, 4):
            nl = u16(k, 8)
            name = k[10:10 + nl - 1].decode('utf-8', 'replace')
            fl, dl = u16(v, 0), u16(v, 2)
            if fl & 2:
                res[name] = ('embedded', v[4:4 + dl])
            else:
                res[name] = ('stream', u64(v, 4), u64(v, 12))
        return res
    def inode_info(self, ino):
        iv = self.inode(ino)
        if iv is None:
            return None
        priv = u64(iv, 8)
        mode = u16(iv, 80)
        bsdflags = u32(iv, 68)
        size = None
        # xfields
        x = iv[92:]
        if len(x) >= 4:
            n, used = u16(x, 0), u16(x, 2)
            hdrs = [(x[4 + i * 4], x[5 + i * 4], u16(x, 6 + i * 4)) for i in range(n)]
            off = 4 + n * 4
            for t, fl, sz in hdrs:
                if t == 8:
                    size = u64(x, off)
                off += (sz + 7) & ~7
        # 時刻は 1970 からの ns (create 16、mod 24、change 32)
        return dict(priv=priv, mode=mode, size=size, bsdflags=bsdflags, iflags=u64(iv, 48), mtime=u64(iv, 24),
                    uid=u32(iv, 72))
    def extents(self, priv):
        ex = []
        if self.sealed and self.v['fext']:
            def walk(n):
                flags, level, ents = node_entries(n)
                for i, (k, v) in enumerate(ents):
                    kp = u64(k, 0)
                    if level == 0:
                        if kp == priv:
                            ex.append((u64(k, 8), u64(v, 0) & 0x00ffffffffffffff, u64(v, 8)))
                    else:
                        nxt = u64(ents[i + 1][0], 0) if i + 1 < len(ents) else None
                        if kp > priv:
                            break
                        if nxt is not None and nxt < priv:
                            continue
                        walk(blk(u64(v, 0)))
            walk(blk(self.v['fext']))
        else:
            for k, v in self.records(priv, 8):
                ex.append((u64(k, 8), u64(v, 0) & 0x00ffffffffffffff, u64(v, 8)))
        ex.sort()
        return ex
    def read_stream(self, priv, size, out=None, maxbytes=None):
        data = bytearray() if out is None else None
        done = 0
        lim = size if maxbytes is None else min(size, maxbytes)
        for la, ln, pb in self.extents(priv):
            if la >= lim:
                break
            n = min(ln, lim - la)
            pos = 0
            while pos < n:
                c = min(n - pos, 64 << 20)
                if pb == 0:
                    chunk = bytes(c)
                else:
                    f.seek(OFF + pb * BS + pos)
                    chunk = f.read(c)
                if out is not None:
                    out.seek(la + pos)
                    out.write(chunk)
                else:
                    data += chunk
                pos += c
            done += n
        return data

def getvol(name):
    for v in vols:
        if v['name'] == name or fmt_uuid(v['uuid']) == name:
            return Vol(v)
    raise SystemExit('no volume ' + name)

T = {4: 'd', 8: '-', 10: 'l'}
cmd = sys.argv[2]
if cmd == 'scan':
    # brute-force: walk whole fs tree, print dir records whose name contains the given substring
    V = getvol(sys.argv[3]); pat = sys.argv[4].lower().encode()
    iv = V.inode(2)
    print('root nchildren', struct.unpack_from('<i', iv, 56)[0])
    seen = 0
    def walk(n):
        global seen
        flags, level, ents = node_entries(n)
        for k, v in ents:
            if level == 0:
                seen += 1
                t = u64(k, 0) >> 60
                if t == 9:
                    nm = k[12:] if V.hashed else k[10:]
                    if pat in nm.lower():
                        print('drec parent', u64(k, 0) & 0x0fffffffffffffff, nm.rstrip(b'\0').decode('utf-8', 'replace'), 'child', u64(v, 0))
            else:
                walk(V.vnode(u64(v, 0) + rel))
    root = V.vnode(V.v['root'])
    rel = V.v['root'] if u16(root, 0x20) & 8 and not u32(V.v['sb'], 0x74) & 0x40000000 else 0
    walk(root)
    print('records', seen)
    raise SystemExit
if cmd == 'dbg':
    V = getvol(sys.argv[3])
    r = V.v['root']
    print('root oid', hex(r), 'omap', hex(V.v['omap']), 'xid', V.v['xid'])
    pa = omap_lookup(V.v['omap'], r, V.v['xid'])
    print('omap->', pa)
    for cand in ([pa] if pa else []) + [r]:
        b = blk(cand)
        print(hex(cand), 'type', hex(u32(b, 0x18)), 'sub', hex(u32(b, 0x1c)), 'flags', hex(u16(b, 0x20)), 'level', u16(b, 0x22), 'nkeys', u32(b, 0x24))
        if u16(b, 0x20) & 1:
            bi = b[BS - 40:]
            print('  btree_info flags', hex(u32(bi, 0)), 'node', u32(bi, 4), 'ksz', u32(bi, 8), 'vsz', u32(bi, 12))
    n = blk(pa)
    for depth in range(5):
        flags, level, ents = node_entries(n)
        print('level', level, 'flags', hex(flags), 'n', len(ents))
        for k, v in ents[:6]:
            print('   key', hex(u64(k, 0) & 0x0fffffffffffffff), u64(k, 0) >> 60, k[8:24].hex(), 'vlen', len(v), v[:8].hex())
        if level == 0:
            break
        c = u64(ents[0][1], 0)
        pb = blk(c)
        print('  child', hex(c), 'as phys: flags', hex(u16(pb, 0x20)), 'level', u16(pb, 0x22), 'nkeys', u32(pb, 0x24), ' omap->', omap_lookup(V.v['omap'], c, V.v['xid']))
        n = pb
    om = blk(V.v['omap'])
    print('omap flags', hex(u32(om, 0x20)), 'tree_type', hex(u32(om, 0x28)), 'tree', hex(u64(om, 0x30)))
    t = blk(u64(om, 0x30))
    fl, lv, ents = node_entries(t)
    print('omap root flags', hex(fl), 'level', lv, 'n', len(ents))
    def dumpo(n, d):
        fl, lv, ents = node_entries(n)
        for k, v in ents:
            ko = u64(k, 0)
            if lv == 0:
                if 0xe80 <= ko <= 0xe95 or ko == 0x75d:
                    print('   leaf', hex(ko), u64(k, 8), 'flags', hex(u32(v, 0)), 'size', u32(v, 4), 'pa', hex(u64(v, 8)))
            else:
                dumpo(blk(u64(v, 0)), d + 1)
    dumpo(t, 0)
    raise SystemExit
if cmd == 'bootinfo':
    # 本物では boot.efi が決める値: 封印した System (役 0x0001) の UUID (ydk_rootuuid=)、そのボリュームグループの UUID
    # (= Data の UUID。boot-uuid、Preboot のフォルダの名前)、ルートにするスナップショット (com.apple.os.update-...)、
    # Preboot の UUID。System が 2 つ以上あれば名前か UUID で選ぶ
    sysv = [v for v in vols if v['role'] == 0x0001]
    if len(sys.argv) > 3:
        sysv = [v for v in sysv if v['name'] == sys.argv[3] or fmt_uuid(v['uuid']) == sys.argv[3].upper()]
    if len(sysv) != 1:
        raise SystemExit('System のボリューム (役 0x0001) が %d 個: %s' % (len(sysv), ', '.join(
            '%s (%s)' % (v['name'], fmt_uuid(v['uuid'])) for v in vols if v['role'] == 0x0001) or 'なし'))
    sv = sysv[0]
    if not any(sv['group']):
        raise SystemExit('System のボリューム %s にボリュームグループが無い' % sv['name'])
    pre = [v for v in vols if v['role'] == 0x0010]
    if len(pre) != 1:
        raise SystemExit('Preboot のボリューム (役 0x0010) が %d 個' % len(pre))
    # スナップショットの名前: snap_meta の木 (apfs_snap_meta_tree_oid 0x98、型 0x7c) の APFS_TYPE_SNAP_NAME (11) の記録。
    # 鍵 = j_key (8) + name_len (2) + 名前、値 = スナップショットの xid
    sb = sv['sb']
    st_oid, st_type = u64(sb, 0x98), u32(sb, 0x7c)
    def snode(o):
        return blk(o) if st_type & 0x40000000 else blk(omap_lookup(sv['omap'], o, sv['xid']))
    snaps = []
    def swalk(n):
        flags, level, ents = node_entries(n)
        for k, v in ents:
            if level:
                swalk(snode(u64(v, 0)))
            elif u64(k, 0) >> 60 == 11:
                ln = u16(k, 8)
                snaps.append((u64(v, 0), k[10:10 + ln].split(b'\0')[0].decode('utf-8', 'replace')))
    if st_oid:
        swalk(snode(st_oid))
    upd = sorted(s for s in snaps if s[1].startswith('com.apple.os.update-'))
    if not upd:
        upd = sorted(s for s in snaps if s[1].startswith('com.apple.bless.'))
    if not upd:
        raise SystemExit('System のボリューム %s に com.apple.os.update- のスナップショットが無い (%s)' % (
            sv['name'], ', '.join(s[1] for s in snaps) or 'スナップショットなし'))
    print('off=%d' % OFF)
    print('system=%s' % fmt_uuid(sv['uuid']))
    print('group=%s' % fmt_uuid(sv['group']))
    print('preboot=%s' % fmt_uuid(pre[0]['uuid']))
    print('snap=%s' % upd[-1][1])   # 2 つ以上あれば新しい (xid の大きい) 方
    print('nsnap=%d' % len(upd))
    print('name=%s' % sv['name'])
    raise SystemExit
if cmd == 'vols':
    print('nx xid', NXID)
    for v in vols:
        print('%-28s role=%#06x uuid=%s group=%s incompat=%#x fs_flags=%#x sealed=%d fext=%#x' % (
            v['name'], v['role'], fmt_uuid(v['uuid']), fmt_uuid(v['group']), v['incompat'], v['fs_flags'],
            bool(v['incompat'] & 0x20), v['fext']))
elif cmd == 'ls':
    V = getvol(sys.argv[3])
    path = sys.argv[4]
    depth = int(sys.argv[5]) if len(sys.argv) > 5 else 1
    ino = V.lookup(path)
    if ino is None:
        raise SystemExit('not found: ' + path)
    def ls(ino, pfx, d):
        for name, cid, t in sorted(V.children(ino)):
            info = V.inode_info(cid)
            sz = info['size'] if info and info['size'] is not None else ''
            extra = ''
            if t == 10:
                xa = V.xattrs(cid)
                if 'com.apple.fs.symlink' in xa and xa['com.apple.fs.symlink'][0] == 'embedded':
                    extra = ' -> ' + xa['com.apple.fs.symlink'][1].rstrip(b'\0').decode('utf-8', 'replace')
            mt = ''
            if os.environ.get('APFSR_TIME') and info:
                import datetime
                mt = datetime.datetime.fromtimestamp(info['mtime'] / 1e9).strftime('%m-%d %H:%M:%S') + ' uid %-4d ' % info['uid']
            print('%s %12s %s%s%s%s' % (T.get(t, '?'), sz, mt, pfx, name, extra))
            if t == 4 and d > 1:
                ls(cid, pfx + name + '/', d - 1)
    ls(ino, path.rstrip('/') + '/', depth)
elif cmd == 'xattrs':
    V = getvol(sys.argv[3])
    ino = V.lookup(sys.argv[4])
    info = V.inode_info(ino)
    print('ino', ino, info)
    for k, v in V.xattrs(ino).items():
        if v[0] == 'embedded':
            print(k, 'embedded', len(v[1]), v[1][:200])
        else:
            print(k, 'stream', v[1:])
elif cmd == 'mtime':
    # apfsr.py IMG mtime VOLNAME 'YYYY-mm-dd HH:MM:SS' 'YYYY-mm-dd HH:MM:SS': 変更時刻 (ホストの地方時) がその間の
    # ものを、木を全部歩いてパスにして出す (Data で 1〜2 分)
    import datetime
    V = getvol(sys.argv[3])
    lo = datetime.datetime.strptime(sys.argv[4], '%Y-%m-%d %H:%M:%S').timestamp() * 1e9
    hi = datetime.datetime.strptime(sys.argv[5], '%Y-%m-%d %H:%M:%S').timestamp() * 1e9
    hits, parent = {}, {}
    def walk(n):
        flags, level, ents = node_entries(n)
        for k, v in ents:
            if level:
                walk(V.vnode(u64(v, 0)))
                continue
            oid, t = u64(k, 0) & 0x0fffffffffffffff, u64(k, 0) >> 60
            if t == 3 and len(v) >= 32 and lo <= u64(v, 24) <= hi:
                hits[oid] = u64(v, 24)
            elif t == 9:
                if V.hashed:
                    nm = k[12:12 + (u32(k, 8) & 0x3ff) - 1]
                else:
                    nm = k[10:10 + u16(k, 8) - 1]
                parent[u64(v, 0)] = (oid, nm.decode('utf-8', 'replace'))
    walk(V.vnode(V.v['root']))
    def path(i):
        parts = []
        while i in parent and len(parts) < 64:
            i, nm = parent[i]
            parts.append(nm)
        return '/' + '/'.join(reversed(parts))
    for oid, mt in sorted(hits.items(), key=lambda x: x[1]):
        print(datetime.datetime.fromtimestamp(mt / 1e9).strftime('%H:%M:%S.%f')[:-3], path(oid))
elif cmd == 'getdir':
    # apfsr.py IMG getdir VOLNAME PATH OUTDIR: ふつうのファイルとディレクトリを下まで写す (decmpfs は扱わない)
    V = getvol(sys.argv[3])
    ino = V.lookup(sys.argv[4])
    if ino is None:
        raise SystemExit('not found: ' + sys.argv[4])
    nfile = nbyte = 0
    def cp(ino, out):
        global nfile, nbyte
        os.makedirs(out, exist_ok=True)
        for name, cid, t in V.children(ino):
            dst = os.path.join(out, name)
            if t == 4:
                cp(cid, dst)
            elif t == 8:
                info = V.inode_info(cid)
                if 'com.apple.decmpfs' in V.xattrs(cid):
                    print('skip (decmpfs):', dst)
                    continue
                with open(dst, 'wb') as o:
                    V.read_stream(info['priv'], info['size'] or 0, out=o)
                    o.truncate(info['size'] or 0)
                nfile += 1
                nbyte += info['size'] or 0
    cp(ino, sys.argv[5])
    print('wrote', nfile, 'files', nbyte, 'bytes under', sys.argv[5])
elif cmd == 'fork':
    # 圧縮したファイル (decmpfs) のリソースフォークをそのまま写し、型と元の大きさを出す (型 14 は tools/aea/zbmdec.c で展開する)
    V = getvol(sys.argv[3])
    ino = V.lookup(sys.argv[4])
    if ino is None:
        raise SystemExit('not found')
    xa = V.xattrs(ino)
    if 'com.apple.decmpfs' not in xa or xa.get('com.apple.ResourceFork', ('',))[0] != 'stream':
        raise SystemExit('リソースフォークで圧縮したファイルではない')
    _, ty, sz = struct.unpack_from('<4sIQ', xa['com.apple.decmpfs'][1])
    _, priv, ln = xa['com.apple.ResourceFork']
    with open(sys.argv[5], 'wb') as o:
        V.read_stream(priv, ln, out=o)
        o.truncate(ln)
    print('type', ty, 'size', sz, 'fork', ln)
elif cmd in ('get', 'head'):
    V = getvol(sys.argv[3])
    ino = V.lookup(sys.argv[4])
    if ino is None:
        raise SystemExit('not found')
    info = V.inode_info(ino)
    xa = V.xattrs(ino)
    if 'com.apple.decmpfs' in xa:
        print('compressed (decmpfs):', xa['com.apple.decmpfs'][1][:16].hex() if xa['com.apple.decmpfs'][0] == 'embedded' else xa['com.apple.decmpfs'])
    if cmd == 'head':
        n = int(sys.argv[5])
        d = V.read_stream(info['priv'], info['size'] or 0, maxbytes=n)
        print('size', info['size'], 'head', d[:n].hex())
        if info['size'] and info['size'] >= 512:
            # read tail
            ex = V.extents(info['priv'])
            sz = info['size']
            tail = None
            for la, ln, pb in ex:
                if la <= sz - 512 < la + ln:
                    f.seek(pb * BS + (sz - 512 - la))
                    tail = f.read(512)
            print('tail512', tail[:8].hex() if tail else None, tail[:4] if tail else None)
    else:
        mx = int(sys.argv[6]) if len(sys.argv) > 6 else None
        with open(sys.argv[5], 'wb') as o:
            V.read_stream(info['priv'], info['size'] or 0, out=o, maxbytes=mx)
            o.truncate(info['size'] if mx is None else min(mx, info['size']))
        print('wrote', sys.argv[5], info['size'])
