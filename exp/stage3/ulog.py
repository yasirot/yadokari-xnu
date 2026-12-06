#!/usr/bin/env python3
# ulog.py - macOS の統合ログ (tracev3) を Windows の上で読む道具。
#
# ゲストの Data ボリュームから取り出したログ一式 (logarchive と同じ並び:
# Persist/ Special/ Signpost/ HighVolume/ timesync/、uuidtext の 00..FF、dsc/) を読み、
# 時刻・pid・プロセス名・文で絞って、log show に近い行を出す。
# Python 3 の標準ライブラリだけで動く。
#
# 使い方:
#   python -I exp\stage3\ulog.py ARCHIVE [--from "2026-12-02 00:46:50"] [--to "2026-12-02 00:48:30"]
#          [--proc loginwindow,"Setup Assistant"] [--pid 941,951] [--grep 正規表現]
#          [--files Persist/0000000000000020.tracev3,...] [--type Error,Fault]
#          [--activity] [--no-skip] [-o 出力ファイル] [--quiet]
#   時刻は --from/--to も出力も UTC-8 の地方時 (ゲストの US/Pacific、冬時間)。
#   --no-skip: 時間外の chunkset を飛ばさずに全部展開する (飛ばしが漏れないかの確かめ用)。
#   終わりに数え (展開した chunkset、引けなかった書式、知らない型など) を stderr に出す。
#   環境変数 ULOG_DEBUG=1: firehose の public 領域の終わりに読み残しがあれば、その中身を stderr に出す。
#
# 形式は Mandiant の macos-UnifiedLogs (Rust、Apache-2.0) のソースを読んで参考にした。
# コードは写さず、形式 (chunk の並び、catalog、firehose、uuidtext、dsc、timesync) だけを参考にした。
#
# 読むもの: firehose の nonactivity (ふつうの os_log)、loss、oversize、simpledump。
#   activity は --activity の時だけ出す。signpost、trace、statedump は数えるだけで読み飛ばす。
# 圧縮: bv41 (LZ4 ブロック) と bv4- (無圧縮)。lzbitmap はこの archive に無いので読まない (数える)。

import argparse
import base64
import bisect
import datetime
import mmap
import os
import re
import struct
import sys
from collections import Counter

TZ = datetime.timezone(datetime.timedelta(hours=-8))
NS = 1_000_000_000

# chunk の tag
TAG_HEADER = 0x1000
TAG_CATALOG = 0x600B
TAG_CHUNKSET = 0x600D
TAG_FIREHOSE = 0x6001
TAG_OVERSIZE = 0x6002
TAG_STATEDUMP = 0x6003
TAG_SIMPLEDUMP = 0x6004

STATS = Counter()
MISS_UUIDS = Counter()   # 引けなかった UUID (種類:uuid)


def stat(key, n=1):
    STATS[key] += n


def pad8(n):
    return (8 - (n & 7)) & 7


def cstr(buf, off):
    end = buf.find(b'\0', off)
    if end < 0:
        end = len(buf)
    return bytes(buf[off:end]).decode('utf-8', 'replace')


# ---------------------------------------------------------------- LZ4

def lz4_block(src, usize):
    # LZ4 のブロック形式を展開する
    dst = bytearray()
    i = 0
    n = len(src)
    while i < n:
        tok = src[i]
        i += 1
        lit = tok >> 4
        if lit == 15:
            while True:
                b = src[i]
                i += 1
                lit += b
                if b != 255:
                    break
        if lit:
            dst += src[i:i + lit]
            i += lit
        if i >= n:
            break
        off = src[i] | (src[i + 1] << 8)
        i += 2
        ml = tok & 15
        if ml == 15:
            while True:
                b = src[i]
                i += 1
                ml += b
                if b != 255:
                    break
        ml += 4
        start = len(dst) - off
        if off <= 0 or start < 0:
            raise ValueError('lz4: 不正な offset')
        if off >= ml:
            dst += dst[start:start + ml]
        else:
            # 重なる写しは周期 off の繰り返し
            seg = bytes(dst[start:])
            dst += (seg * (ml // off + 1))[:ml]
    if len(dst) != usize:
        raise ValueError('lz4: 長さが合わない %d != %d' % (len(dst), usize))
    return dst


def decompress_chunkset(data):
    # chunkset の中身を展開する (bv41 / bv4- のブロックの並び、bv4$ で終わり)
    out = bytearray()
    p = 0
    n = len(data)
    while p + 4 <= n:
        magic = bytes(data[p:p + 4])
        if magic == b'bv41':
            usize, csize = struct.unpack_from('<II', data, p + 4)
            out += lz4_block(data[p + 12:p + 12 + csize], usize)
            p += 12 + csize
            stat('chunkset.block.bv41')
        elif magic == b'bv4-':
            usize = struct.unpack_from('<I', data, p + 4)[0]
            out += data[p + 8:p + 8 + usize]
            p += 8 + usize
            stat('chunkset.block.bv4-')
        elif magic == b'bv4$':
            break
        else:
            if not out:
                stat('chunkset.unknown_sig(%s)' % magic.hex())
                raise ValueError('chunkset: 知らない印 %r (lzbitmap?)' % magic)
            break
    return bytes(out)


# ---------------------------------------------------------------- timesync

class Timesync:
    # boot UUID ごとに (連続時間, 壁時計 ns) の組を持つ
    def __init__(self, root):
        self.boots = {}
        d = os.path.join(root, 'timesync')
        if not os.path.isdir(d):
            return
        for name in sorted(os.listdir(d)):
            if name.endswith('.timesync'):
                self._load(open(os.path.join(d, name), 'rb').read())
        for b in self.boots.values():
            b['recs'].sort()
            b['kts'] = [r[0] for r in b['recs']]

    def _load(self, ts):
        o = 0
        cur = None
        while o + 4 <= len(ts):
            if struct.unpack_from('<I', ts, o)[0] == 0x207354:
                if o + 32 > len(ts):
                    break
                _, _, kt, wt, _, _ = struct.unpack_from('<IIQqII', ts, o)
                if cur is not None:
                    cur['recs'].append((kt, wt))
                o += 32
            else:
                if o + 48 > len(ts):
                    break
                sig, hs = struct.unpack_from('<HH', ts, o)
                if sig != 0xBBB0:
                    stat('timesync.bad')
                    break
                uu = ts[o + 8:o + 24].hex().upper()
                num, den, bt, _, _ = struct.unpack_from('<IIqII', ts, o + 24)
                cur = self.boots.setdefault(uu, {'num': num or 1, 'den': den or 1, 'bt': bt, 'recs': []})
                o += hs or 48

    def add_fallback(self, boot, ct, unix_s):
        # timesync に無い boot は tracev3 の header の時刻で代える
        if boot not in self.boots:
            self.boots[boot] = {'num': 1, 'den': 1, 'bt': unix_s * NS, 'recs': [(ct, unix_s * NS)], 'kts': [ct]}
            stat('timesync.fallback_boot')

    def wall(self, boot, ct):
        b = self.boots.get(boot)
        if b is None:
            stat('timesync.unknown_boot')
            return ct
        kts = b['kts']
        if not kts:
            return b['bt'] + ct * b['num'] // b['den']
        i = bisect.bisect_right(kts, ct) - 1
        if i < 0:
            i = 0
        kt, wt = b['recs'][i]
        return wt + (ct - kt) * b['num'] // b['den']


def fmt_time(ns):
    s, frac = divmod(int(ns), NS)
    return datetime.datetime.fromtimestamp(s, TZ).strftime('%Y-%m-%d %H:%M:%S') + '.%06d-0800' % (frac // 1000)


def parse_time(s):
    s = s.strip()
    for f in ('%Y-%m-%d %H:%M:%S.%f', '%Y-%m-%d %H:%M:%S', '%Y-%m-%d %H:%M'):
        try:
            dt = datetime.datetime.strptime(s, f).replace(tzinfo=TZ)
            return int(dt.timestamp()) * NS + dt.microsecond * 1000
        except ValueError:
            pass
    raise SystemExit('時刻が読めない: %r' % s)


# ---------------------------------------------------------------- uuidtext / dsc

class UUIDText:
    def __init__(self, data):
        sig, _maj, _min, n = struct.unpack_from('<IIII', data, 0)
        if sig != 0x66778899:
            raise ValueError('uuidtext: 印が違う')
        self.entries = []   # (range_start, size, footer での位置)
        p = 16
        pos = 0
        for _ in range(n):
            rs, sz = struct.unpack_from('<II', data, p)
            self.entries.append((rs, sz, pos))
            pos += sz
            p += 8
        self.footer = data[p:]
        self.path = cstr(self.footer, pos) if pos < len(self.footer) else ''

    def fmt(self, off):
        for rs, sz, pos in self.entries:
            if rs <= off < rs + sz:
                return cstr(self.footer, pos + off - rs)
        return None


class DSC:
    def __init__(self, path):
        self.f = open(path, 'rb')
        self.m = mmap.mmap(self.f.fileno(), 0, access=mmap.ACCESS_READ)
        m = self.m
        sig, maj, _mn, nr, nu = struct.unpack_from('<IHHII', m, 0)
        if sig != 0x64736368:
            raise ValueError('dsc: 印が違う')
        p = 16
        rng = []
        for _ in range(nr):
            if maj >= 2:
                ro, do, rsz, ui = struct.unpack_from('<QIIQ', m, p)
                p += 24
            else:
                ui, ro, do, rsz = struct.unpack_from('<IIII', m, p)
                p += 16
            rng.append((ro, rsz, do, ui))
        rng.sort()
        self.ranges = rng
        self.starts = [r[0] for r in rng]
        self.uuids = []
        for _ in range(nu):
            if maj >= 2:
                to, ts = struct.unpack_from('<QI', m, p)
                p += 12
            else:
                to, ts = struct.unpack_from('<II', m, p)
                p += 8
            uu = m[p:p + 16].hex().upper()
            po = struct.unpack_from('<I', m, p + 16)[0]
            p += 20
            self.uuids.append((uu, po))
        self._paths = {}

    def path_of(self, ui):
        if ui >= len(self.uuids):
            return '?'
        uu, po = self.uuids[ui]
        if ui not in self._paths:
            self._paths[ui] = cstr(self.m, po)
        return self._paths[ui]

    def fmt(self, off):
        i = bisect.bisect_right(self.starts, off) - 1
        for k in (i, i - 1, i - 2):
            if k < 0:
                break
            ro, rsz, do, ui = self.ranges[k]
            if ro <= off < ro + rsz:
                return cstr(self.m, do + off - ro), self.path_of(ui)
        return None, None


class Strings:
    # uuidtext と dsc を引く (一度開いたら覚える)
    def __init__(self, root):
        self.root = root
        self.ut = {}
        self.dsc = {}

    def uuidtext(self, uu):
        if uu in self.ut:
            return self.ut[uu]
        r = None
        p = os.path.join(self.root, uu[:2], uu[2:])
        if os.path.isfile(p):
            try:
                r = UUIDText(open(p, 'rb').read())
            except (ValueError, struct.error):
                stat('uuidtext.bad')
        self.ut[uu] = r
        return r

    def get_dsc(self, uu):
        if uu in self.dsc:
            return self.dsc[uu]
        r = None
        p = os.path.join(self.root, 'dsc', uu)
        if os.path.isfile(p):
            try:
                r = DSC(p)
            except (ValueError, struct.error):
                stat('dsc.bad')
        self.dsc[uu] = r
        return r

    def image_path(self, uu):
        u = self.uuidtext(uu)
        return u.path if u else None


# ---------------------------------------------------------------- catalog

class Proc:
    __slots__ = ('pid', 'euid', 'main', 'dsc', 'images', 'subs')


def parse_catalog(d):
    # catalog の中身: UUID の表、subsystem の文字列、プロセスの表、chunkset の時間の表
    so, po, npe, cso, nsc, _pof, _pc, _ = struct.unpack_from('<8H', d, 0)
    base = 24
    uuids = [d[base + 16 * i:base + 16 * i + 16].hex().upper() for i in range(so // 16)]
    sstr = d[base + so:base + po]
    p = base + po
    procs = {}
    for _ in range(npe):
        _idx, _unk, mi, di = struct.unpack_from('<4H', d, p)
        fpid, spid = struct.unpack_from('<QI', d, p + 8)
        pid, euid, _persona, nuu, _u3 = struct.unpack_from('<5I', d, p + 20)
        p += 40
        pr = Proc()
        pr.pid = pid
        pr.euid = euid
        pr.main = uuids[mi] if mi < len(uuids) else None
        pr.dsc = uuids[di] if di < len(uuids) else None
        imgs = []
        for _ in range(nuu):
            sz, _u, ci = struct.unpack_from('<IIH', d, p)
            load = int.from_bytes(d[p + 10:p + 16], 'little')
            imgs.append((load, sz, uuids[ci] if ci < len(uuids) else None))
            p += 16
        pr.images = imgs
        nsub, _u4 = struct.unpack_from('<II', d, p)
        p += 8
        subs = {}
        for _ in range(nsub):
            ident, soff, coff = struct.unpack_from('<3H', d, p)
            subs[ident] = (cstr(sstr, soff), cstr(sstr, coff))
            p += 6
        p += pad8(nsub * 6)
        pr.subs = subs
        procs[(fpid, spid)] = pr
    return procs


def catalog_subchunks(d):
    # chunkset ごとの (start, end) 連続時間
    so, po, npe, cso, nsc = struct.unpack_from('<5H', d, 0)
    p = 24 + cso
    out = []
    for _ in range(nsc):
        start, end, _usz, alg, nidx = struct.unpack_from('<QQIII', d, p)
        p += 28 + 2 * nidx
        nso = struct.unpack_from('<I', d, p)[0]
        p += 4 + 2 * nso
        p += pad8(2 * (nidx + nso))
        out.append((start, end, alg))
    return out


# ---------------------------------------------------------------- 索引

class Chunkset:
    __slots__ = ('file', 'off', 'size', 'boot', 'cat', 'ct0', 'ct1', 'w0', 'w1', 'data', 'harvested')


class CatalogRef:
    __slots__ = ('file', 'off', 'size', '_procs')

    def procs(self):
        if self._procs is None:
            with open(self.file, 'rb') as f:
                f.seek(self.off)
                self._procs = parse_catalog(f.read(self.size))
        return self._procs


def index_file(path, ts):
    # top の chunk を歩く (chunkset は読まずに位置だけ覚える)
    out = []
    boot = None
    cat = None
    subs = []
    group = []   # 今の catalog に続く chunkset

    def close_group():
        # catalog の表の数と chunkset の数が合わなければ、その組は時間で飛ばさない
        if group and len(group) != len(subs):
            stat('index.catalog_count_mismatch')
            for g in group:
                g.ct0 = g.ct1 = g.w0 = g.w1 = None

    with open(path, 'rb') as f:
        size = os.fstat(f.fileno()).st_size
        off = 0
        while off + 16 <= size:
            f.seek(off)
            tag, _sub, dsz = struct.unpack('<IIQ', f.read(16))
            body = off + 16
            if body + dsz > size:
                stat('index.truncated')
                break
            if tag == TAG_HEADER:
                h = f.read(dsz)
                ct, unix_s = struct.unpack_from('<QQ', h, 8)
                boot = h[128:144].hex().upper()
                ts.add_fallback(boot, ct, unix_s)
            elif tag == TAG_CATALOG:
                d = f.read(dsz)
                close_group()
                group = []
                cat = CatalogRef()
                cat.file, cat.off, cat.size, cat._procs = path, body, dsz, None
                try:
                    subs = catalog_subchunks(d)
                except struct.error:
                    subs = []
                    stat('index.catalog_bad')
            elif tag == TAG_CHUNKSET:
                c = Chunkset()
                c.file, c.off, c.size, c.boot, c.cat = path, body, dsz, boot, cat
                c.data = None
                c.harvested = False
                si = len(group)
                group.append(c)
                if si < len(subs):
                    c.ct0, c.ct1 = subs[si][0], subs[si][1]
                    if subs[si][2] != 0x100:
                        stat('catalog.alg(%#x)' % subs[si][2])
                else:
                    c.ct0 = c.ct1 = None   # 時間が分からない: 飛ばさない
                    stat('index.chunkset_without_range')
                if c.ct0 is not None and boot is not None:
                    c.w0 = ts.wall(boot, c.ct0)
                    c.w1 = ts.wall(boot, c.ct1)
                else:
                    c.w0 = c.w1 = None
                out.append(c)
            else:
                stat('index.unknown_top_tag(%#x)' % tag)
            off = body + dsz
            off += pad8(off)
    close_group()
    return out


def load_chunkset(c):
    if c.data is None:
        with open(c.file, 'rb') as f:
            f.seek(c.off)
            raw = f.read(c.size)
        c.data = decompress_chunkset(raw)
        stat('chunkset.decompressed')
    return c.data


def inner_chunks(data):
    # chunkset の中の chunk を歩く (間の 0 は読み飛ばす)
    p = 0
    n = len(data)
    while p < n:
        while p < n and data[p] == 0:
            p += 1
        if p + 16 > n:
            break
        tag, _sub, dsz = struct.unpack_from('<IIQ', data, p)
        body = p + 16
        if body + dsz > n:
            stat('inner.truncated')
            break
        yield tag, body, dsz
        p = body + dsz


# ---------------------------------------------------------------- items

# 値の種類: num prec priv str obj bytes null unk
def item_kind(t):
    if t in (0x00, 0x02):
        return 'num'
    if t == 0x01:
        return 'privnum'
    if t in (0x05, 0x45, 0x85, 0x21, 0x25, 0x35, 0x81, 0xF1, 0x31, 0x41):
        return 'priv'
    if t in (0x10, 0x12):
        return 'prec'
    if t in (0x20, 0x22):
        return 'str'
    if t in (0x40, 0x42):
        return 'obj'
    if t in (0x30, 0x32, 0xF2):
        return 'bytes'
    return 'unk'


def num_le(b):
    if len(b) in (1, 2, 4, 8):
        return int.from_bytes(b, 'little', signed=True)
    return int.from_bytes(b, 'little')


def parse_items(d, flags):
    # items: [kind, size, value, raw_type]
    if len(d) < 2:
        return []
    cnt = d[1]
    p = 2
    items = []
    deferred = []
    for _ in range(cnt):
        if p + 2 > len(d):
            stat('items.truncated')
            break
        t, sz = d[p], d[p + 1]
        p += 2
        k = item_kind(t)
        if k in ('num', 'prec'):
            items.append([k, sz, num_le(d[p:p + sz]), t])
            p += sz
        elif k == 'unk':
            stat('items.unknown_type(%#x)' % t)
            items.append(['unk', sz, bytes(d[p:p + sz]), t])
            p += sz
        else:
            off, ssz = struct.unpack_from('<HH', d, p)
            p += 4
            if k in ('priv', 'privnum'):
                items.append(['priv', ssz, None, t])
            elif k == 'obj' and ssz == 0:
                items.append(['null', 0, None, t])
            else:
                items.append([k, ssz, None, t])
                deferred.append(len(items) - 1)
    rest = d[p:]
    # backtrace があれば飛ばす
    if (flags & 0x1000) or (len(rest) > 3 and rest[0] == 1 and rest[1] == 0 and rest[2] == 18):
        try:
            nu = rest[3]
            no = struct.unpack_from('<H', rest, 4)[0]
            q = 6 + 16 * nu + 4 * no + no
            q += (4 - (no & 3)) & 3
            rest = rest[q:]
        except (IndexError, struct.error):
            stat('items.backtrace_bad')
    q = 0
    for i in deferred:
        it = items[i]
        sz = it[1]
        if q >= len(rest):
            break
        raw = bytes(rest[q:q + sz])
        q += sz
        if it[0] in ('str', 'obj'):
            it[2] = raw.rstrip(b'\0').decode('utf-8', 'replace')
        else:
            it[2] = raw
    return items


def fill_private(items, priv, poff, voff):
    # private の値が残っている時だけ埋める
    o = (poff - voff) & 0xFFFF
    if priv is None or o > len(priv):
        return
    cur = priv[o:]
    for it in items:
        if it[0] != 'priv':
            continue
        t = it[3]
        sz = it[1]
        if t in (0x21, 0x25, 0x41, 0x35, 0x31, 0x81, 0xF1):
            if sz == 0:
                continue
            if sz & 0x8000:
                sz &= 0x7FFF
            raw = bytes(cur[:sz])
            cur = cur[sz:]
            if t in (0x35, 0x31):
                it[0], it[2] = 'bytes', raw
            else:
                it[0], it[2] = 'str', raw.rstrip(b'\0').decode('utf-8', 'replace')
            stat('items.private_filled')
        elif t in (0x01, 0x05):
            if sz in (0, 0x8000):
                continue
            it[0], it[2] = 'num', num_le(bytes(cur[:sz]))
            cur = cur[sz:]
            stat('items.private_filled')


# ---------------------------------------------------------------- printf

ERRNO = dict((int(a), b) for a, b in (x.split(':', 1) for x in (
    '1:Operation not permitted|2:No such file or directory|3:No such process|4:Interrupted system call|'
    '5:Input/output error|6:Device not configured|7:Argument list too long|8:Exec format error|'
    '9:Bad file descriptor|10:No child processes|11:Resource deadlock avoided|12:Cannot allocate memory|'
    '13:Permission denied|14:Bad address|15:Block device required|16:Resource busy|17:File exists|'
    '18:Cross-device link|19:Operation not supported by device|20:Not a directory|21:Is a directory|'
    '22:Invalid argument|23:Too many open files in system|24:Too many open files|'
    '25:Inappropriate ioctl for device|26:Text file busy|27:File too large|28:No space left on device|'
    '29:Illegal seek|30:Read-only file system|31:Too many links|32:Broken pipe|'
    '33:Numerical argument out of domain|34:Result too large|35:Resource temporarily unavailable|'
    '36:Operation now in progress|37:Operation already in progress|38:Socket operation on non-socket|'
    '39:Destination address required|40:Message too long|41:Protocol wrong type for socket|'
    '42:Protocol not available|43:Protocol not supported|44:Socket type not supported|'
    '45:Operation not supported|46:Protocol family not supported|47:Address family not supported by protocol family|'
    '48:Address already in use|49:Can\'t assign requested address|50:Network is down|51:Network is unreachable|'
    '52:Network dropped connection on reset|53:Software caused connection abort|54:Connection reset by peer|'
    '55:No buffer space available|56:Socket is already connected|57:Socket is not connected|'
    '58:Can\'t send after socket shutdown|59:Too many references|60:Operation timed out|61:Connection refused|'
    '62:Too many levels of symbolic links|63:File name too long|64:Host is down|65:No route to host|'
    '66:Directory not empty|67:Too many processes|68:Too many users|69:Disc quota exceeded|'
    '70:Stale NFS file handle|78:Function not implemented|79:Inappropriate file type or format|'
    '80:Authentication error|81:Need authenticator|82:Device power is off|83:Device error|'
    '84:Value too large to be stored in data type|85:Bad executable (or shared library)|'
    '86:Bad CPU type in executable|87:Shared library version mismatch|88:Malformed Mach-o file|'
    '89:Operation canceled|90:Identifier removed|91:No message of desired type|92:Illegal byte sequence|'
    '93:Attribute not found|94:Bad message|96:No message available on STREAM|100:Protocol error|'
    '102:Operation not supported on socket|105:State not recoverable|106:Previous owner died'
).split('|')))

SIGNALS = ('0 SIGHUP SIGINT SIGQUIT SIGILL SIGTRAP SIGABRT SIGEMT SIGFPE SIGKILL SIGBUS SIGSEGV SIGSYS '
           'SIGPIPE SIGALRM SIGTERM SIGURG SIGSTOP SIGTSTP SIGCONT SIGCHLD SIGTTIN SIGTTOU SIGIO SIGXCPU '
           'SIGXFSZ SIGVTALRM SIGPROF SIGWINCH SIGINFO SIGUSR1 SIGUSR2').split()

SPEC_RE = re.compile(r"%(?:\{([^}]*)\})?([-+ #0']*)(\*|\d+)?(?:\.(\*|\d*))?(hh|h|ll|l|q|z|t|j|L|w)?([diouxXDOUeEfFgGaAcCsSpPm@n])")


def as_unsigned(v, sz):
    if isinstance(v, int) and sz in (1, 2, 4, 8):
        return v & ((1 << (8 * sz)) - 1)
    return v if isinstance(v, int) else 0


def as_float(v, sz):
    if not isinstance(v, int):
        return 0.0
    if sz == 4:
        return struct.unpack('<f', struct.pack('<I', v & 0xFFFFFFFF))[0]
    return struct.unpack('<d', struct.pack('<Q', v & 0xFFFFFFFFFFFFFFFF))[0]


def bytes_text(b):
    try:
        s = b.rstrip(b'\0').decode('utf-8')
        if s.isprintable():
            return s
    except UnicodeDecodeError:
        pass
    return '<%s>' % b.hex()


def decode_annot(types, it, conv):
    # Apple の %{型} を読む。読めなければ None
    k, sz, v = it[0], it[1], it[2]
    if k == 'bytes' and v is None:
        v = b''
    for t in types:
        tl = t.lower()
        if tl == 'mask.hash' and k == 'bytes':
            return "<mask.hash: '%s'>" % base64.b64encode(v).decode()
        if t == 'BOOL' and k == 'num':
            return 'YES' if v else 'NO'
        if tl == 'bool' and k == 'num':
            return 'true' if v else 'false'
        if tl in ('errno', 'darwin.errno') and k == 'num':
            return '[%d: %s]' % (v, ERRNO.get(v, 'Unknown error: %d' % v))
        if tl == 'darwin.signal' and k == 'num':
            return '[%s]' % (SIGNALS[v] if 0 < v < len(SIGNALS) else str(v))
        if tl == 'darwin.mode' and k == 'num':
            return '%o' % as_unsigned(v, sz)
        if tl == 'time_t' and k == 'num':
            try:
                return datetime.datetime.fromtimestamp(v, TZ).strftime('%Y-%m-%d %H:%M:%S-0800')
            except (OverflowError, OSError, ValueError):
                return str(v)
        if tl == 'uuid_t' and k == 'bytes' and len(v) == 16:
            h = v.hex().upper()
            return '%s-%s-%s-%s-%s' % (h[:8], h[8:12], h[12:16], h[16:20], h[20:])
        if tl == 'network:in_addr' and k == 'num':
            b = as_unsigned(v, 4).to_bytes(4, 'little')
            return '.'.join(str(x) for x in b)
        if tl == 'network:sockaddr' and k == 'bytes' and len(v) >= 8:
            fam = v[1]
            if fam == 2:
                return '%s:%d' % ('.'.join(str(x) for x in v[4:8]), int.from_bytes(v[2:4], 'big'))
            return '<sockaddr fam=%d %s>' % (fam, v.hex())
    return None


def fmt_one(it, flags, width, prec, conv):
    k, sz, v = it[0], it[1], it[2]
    if k == 'priv':
        return '<private>'
    if k == 'null':
        return '(null)'
    if k == 'unk':
        return '<type %#x %s>' % (it[3], v.hex() if isinstance(v, bytes) else v)
    w = '' if width is None else str(width)
    p = '' if prec is None else '.' + str(prec)
    fl = flags.replace("'", '')
    if conv in 'sS@':
        if k in ('str', 'obj'):
            s = '(null)' if v is None else v
        elif k == 'bytes':
            s = bytes_text(v or b'')
        else:
            s = str(v)
        if prec == 0:
            p = ''
        return ('%' + fl + w + p + 's') % s
    if conv == 'P':
        if k == 'bytes':
            return '<%s>' % (v or b'').hex()
        return str(v)
    if not isinstance(v, int):
        # 数のはずが文字やバイト
        if isinstance(v, bytes):
            return '<%s>' % v.hex()
        return '(null)' if v is None else str(v)
    if conv in 'diD':
        return ('%' + fl + w + p + 'd') % v
    if conv in 'uU':
        return ('%' + fl + w + p + 'd') % as_unsigned(v, sz)
    if conv in 'xXoO':
        c = conv.lower() if conv in 'oO' else conv
        return ('%' + fl + w + p + c) % as_unsigned(v, sz)
    if conv == 'p':
        return '0x%x' % as_unsigned(v, sz)
    if conv in 'eEfFgG':
        return ('%' + fl + w + p + conv) % as_float(v, sz)
    if conv in 'aA':
        return as_float(v, sz).hex()
    if conv in 'cC':
        return chr(as_unsigned(v, sz) & 0x10FFFF)
    if conv == 'm':
        return ERRNO.get(v, 'Unknown error: %d' % v)
    return str(v)


def format_message(fmt, items):
    out = []
    idx = 0
    i = 0
    n = len(fmt)
    while i < n:
        j = fmt.find('%', i)
        if j < 0:
            out.append(fmt[i:])
            break
        out.append(fmt[i:j])
        if fmt.startswith('%%', j):
            out.append('%')
            i = j + 2
            continue
        m = SPEC_RE.match(fmt, j)
        if not m:
            out.append('%')
            i = j + 1
            continue
        i = m.end()
        ann, flags, width, prec, _lm, conv = m.groups()
        if conv == 'n':
            continue
        if width == '*':
            width = None
            if idx < len(items) and isinstance(items[idx][2], int):
                width = items[idx][2]
            idx += 1
        elif width:
            width = int(width)
        if prec == '*':
            prec = None
            if idx < len(items) and items[idx][0] in ('prec', 'num'):
                prec = items[idx][2]
                idx += 1
        elif prec is not None:
            prec = int(prec) if prec else 0
        while idx < len(items) and items[idx][0] == 'prec':
            idx += 1
        if idx >= len(items):
            out.append('<Missing message data>')
            continue
        it = items[idx]
        idx += 1
        if ann:
            types = [t.strip() for t in ann.split(',') if t.strip()]
            if it[0] == 'priv':
                out.append('<private>')
                continue
            d = decode_annot(types, it, conv)
            if d is not None:
                out.append(d)
                continue
        try:
            out.append(fmt_one(it, flags or '', width, prec, conv))
        except (TypeError, ValueError, OverflowError):
            out.append('<%s %r>' % (it[0], it[2]))
            stat('format.value_error')
    return ''.join(out)


def items_text(items):
    # 書式が引けない時に生の値を並べる
    parts = []
    for it in items:
        k, sz, v = it[0], it[1], it[2]
        if k == 'bytes' or isinstance(v, bytes):
            parts.append('%s:%s' % (k, (v or b'').hex()))
        else:
            parts.append('%s:%r' % (k, v))
    return ' '.join(parts)


# ---------------------------------------------------------------- firehose

LOGTYPE = {0x01: 'Info', 0x02: 'Debug', 0x10: 'Error', 0x11: 'Fault'}


class Ctx:
    # 一つの tracev3 の読みの文脈
    def __init__(self, strings, ts, oversize, harvest):
        self.strings = strings
        self.ts = ts
        self.oversize = oversize
        self.harvest = harvest


def resolve_format(ctx, fmt_loc, pc_id, ftype, fdata, proc):
    # 書式文字列を引く: (書式, ライブラリ path, 種類)
    S = ctx.strings
    dyn = bool(fmt_loc & 0x80000000)
    if ftype in (0x4, 0xC):
        kind = 'shared_cache'
        has_large, large_sc = fdata
        off = fmt_loc
        if has_large:
            if has_large in (1, 2) and has_large > large_sc:
                off = 0x80000000 * has_large + fmt_loc
            elif large_sc:
                off = 0x100000000 * (large_sc // 2) + fmt_loc
            else:
                off = 0x100000000 * has_large + fmt_loc
        dsc = S.get_dsc(proc.dsc) if (proc and proc.dsc) else None
        if dsc is None:
            MISS_UUIDS['dsc:%s' % (proc.dsc if proc else None)] += 1
            return None, None, kind
        if dyn:
            return '%s', None, kind
        f, lib = dsc.fmt(off)
        return f, lib, kind
    if ftype == 0x8:
        kind = 'absolute'
        absoff = (fdata << 32) | pc_id
        uu = None
        if proc:
            for load, sz, u in proc.images:
                if load <= absoff <= load + sz:
                    uu = u
                    break
        ut = S.uuidtext(uu) if uu else None
        if ut is None:
            MISS_UUIDS['absolute:%s' % uu] += 1
            return None, None, kind
        if dyn or fmt_loc == absoff:
            return '%s', ut.path, kind
        return ut.fmt(fmt_loc), ut.path, kind
    if ftype == 0xA:
        kind = 'uuid_relative'
        uu = fdata
    else:
        kind = 'main_exe'
        uu = proc.main if proc else None
    ut = S.uuidtext(uu) if uu else None
    if ut is None:
        MISS_UUIDS['%s:%s' % (kind, uu)] += 1
        return None, None, kind
    if dyn:
        return '%s', ut.path, kind
    return ut.fmt(fmt_loc), ut.path, kind


def parse_formatter(d, p, flags):
    ftype = flags & 0xE
    if ftype == 0x2:
        return p, ftype, None
    if ftype == 0x4:
        hl = 0
        if flags & 0x20:
            hl = struct.unpack_from('<H', d, p)[0]
            p += 2
        return p, ftype, (hl, 0)
    if ftype == 0xC:
        hl = 0
        if flags & 0x20:
            hl = struct.unpack_from('<H', d, p)[0]
            p += 2
        lsc = struct.unpack_from('<H', d, p)[0]
        return p + 2, ftype, (hl, lsc)
    if ftype == 0x8:
        return p + 2, ftype, struct.unpack_from('<H', d, p)[0]
    if ftype == 0xA:
        return p + 16, ftype, bytes(d[p:p + 16]).hex().upper()
    raise ValueError('formatter %#x' % ftype)


def proc_name(ctx, proc):
    if proc is None:
        return '?'
    if proc.pid == 0:
        return 'kernel'
    path = ctx.strings.image_path(proc.main) if proc.main else None
    if path:
        return os.path.basename(path)
    return '?' + (proc.main or '')[:8]


def private_region(data, fh_off, fh_size, pub_size, voff, collapsed):
    # firehose の private の場所 (無ければ None)
    if voff == 0x1000:
        return None
    data_start = fh_off + 16
    fh_end = fh_off + fh_size
    if collapsed == 1 or voff > fh_end - data_start:
        pub_end = fh_off + 32 + max(pub_size - 16, 0)
        return data[pub_end:min(pub_end + 0x1000 - voff, fh_end)]
    return data[data_start + voff:fh_end]


def read_firehose(ctx, c, data, off, size, procs, emit, want_activity):
    fpid, spid, _ttl, collapsed = struct.unpack_from('<QIBB', data, off)
    pub_size, voff = struct.unpack_from('<HH', data, off + 16)
    base_ct = struct.unpack_from('<Q', data, off + 24)[0]
    proc = procs.get((fpid, spid))
    if proc is None:
        stat('firehose.proc_not_in_catalog')
    if not emit.proc_ok(proc, ctx):
        stat('firehose.proc_filtered')
        return
    p = off + 32
    end = off + 32 + min(max(pub_size - 16, 0), size - 32)
    priv = None
    while p + 24 <= end:
        atype = data[p]
        if atype == 0:
            break
        ltype, flags, fmt_loc, tid, dlo, dhi, dsz = struct.unpack_from('<BHIQIHH', data, p + 1)
        body = p + 24
        if body + dsz > end:
            stat('firehose.entry_overrun')
            break
        nxt = body + dsz
        pad = pad8(dsz)
        z = 0
        while z < pad and nxt + z < end and data[nxt + z] == 0:
            z += 1
        p = nxt + z
        ct = base_ct + (dhi << 32 | dlo)
        if atype == 0x4:
            stat('entry.nonactivity')
        elif atype == 0x2:
            stat('entry.activity')
            if not want_activity:
                continue
        elif atype == 0x7:
            stat('entry.loss')
            ls, le, cnt = struct.unpack_from('<QQQ', data, body)
            w = ctx.ts.wall(c.boot, ct)
            emit(w, proc, ctx, 'Loss', '', '', '', '(loss) %d 件の記録が落ちた (%s 〜 %s)' % (
                cnt, fmt_time(ctx.ts.wall(c.boot, ls))[11:23], fmt_time(ctx.ts.wall(c.boot, le))[11:23]), tid)
            continue
        elif atype == 0x6:
            stat('entry.signpost')
            continue
        elif atype == 0x3:
            stat('entry.trace')
            continue
        else:
            stat('entry.unknown(%#x)' % atype)
            continue
        w = ctx.ts.wall(c.boot, ct)
        if not emit.time_ok(w):
            continue
        d = data
        q = body
        try:
            subsystem = None
            data_ref = None
            pstr = None
            if atype == 0x2:
                if ltype != 0x03:
                    q += 8
                if flags & 0x10:
                    q += 8
                if flags & 0x1:
                    q += 8
                if flags & 0x40:
                    q += 4
                if flags & 0x200:
                    q += 8
                pc_id = struct.unpack_from('<I', d, q)[0]
                q, ftype, fdata = parse_formatter(d, q + 4, flags)
                tname = 'Activity'
            else:
                if flags & 0x1:
                    q += 8
                if flags & 0x40:
                    q += 4
                if flags & 0x100:
                    pstr = struct.unpack_from('<HH', d, q)
                    q += 4
                pc_id = struct.unpack_from('<I', d, q)[0]
                q, ftype, fdata = parse_formatter(d, q + 4, flags)
                if flags & 0x200:
                    subsystem = struct.unpack_from('<H', d, q)[0]
                    q += 2
                if flags & 0x400:
                    q += 1
                if flags & 0x800:
                    data_ref = struct.unpack_from('<I', d, q)[0]
                    q += 4
                tname = LOGTYPE.get(ltype, 'Default')
        except (struct.error, ValueError):
            stat('entry.body_error')
            continue
        if data_ref is not None:
            ov = ctx.harvest(c, data_ref, fpid, spid, ct)
            if ov is None:
                stat('oversize.miss')
                items = None
            else:
                stat('oversize.hit')
                items = parse_items(ov, flags)
        else:
            items = parse_items(d[q:nxt], flags)
        if items and pstr and pstr[1]:
            if priv is None:
                priv = private_region(d, off, size, pub_size, voff, collapsed)
            fill_private(items, priv, pstr[0], voff)
        fmt, lib, kind = resolve_format(ctx, fmt_loc, pc_id, ftype, fdata, proc)
        stat('format.%s' % kind)
        if items is None:
            msg = '<oversize の中身が見つからない data_ref=%d>' % data_ref
            if fmt is not None:
                msg = fmt + ' ' + msg
        elif fmt is None:
            stat('format.miss.%s' % kind)
            msg = '<書式が引けない %s loc=%#x> %s' % (kind, fmt_loc, items_text(items))
        else:
            msg = format_message(fmt, items)
        ss, cat = ('', '')
        if subsystem is not None and proc is not None:
            ss, cat = proc.subs.get(subsystem, ('?%d' % subsystem, ''))
        libn = os.path.basename(lib) if lib else ''
        emit(w, proc, ctx, tname, libn, ss, cat, msg, tid)
    if p < end and any(data[p:end]):
        # 8 バイト未満は最後の entry の詰め物のごみ。24 バイト以上なら読めなかった entry がある
        n = end - p
        stat('firehose.leftover_nonzero(%s)' % ('<8' if n < 8 else '<24' if n < 24 else '>=24'))
        if os.environ.get('ULOG_DEBUG'):
            sys.stderr.write('leftover %s pid=%s %d bytes: %s\n' % (
                os.path.basename(c.file), proc.pid if proc else '?', end - p, bytes(data[p:min(end, p + 64)]).hex()))


def read_simpledump(ctx, c, data, off, size, procs, emit):
    fpid, spid, ct, tid = struct.unpack_from('<QQQQ', data, off)
    _n, ssz, msz = struct.unpack_from('<III', data, off + 72)
    p = off + 84
    ss = bytes(data[p:p + ssz]).rstrip(b'\0').decode('utf-8', 'replace')
    msg = bytes(data[p + ssz:p + ssz + msz]).rstrip(b'\0').decode('utf-8', 'replace')
    w = ctx.ts.wall(c.boot, ct)
    if not emit.time_ok(w):
        return
    proc = procs.get((fpid, spid & 0xFFFFFFFF))
    emit(w, proc, ctx, 'Simpledump', '', ss, '', msg, tid)


# ---------------------------------------------------------------- 本体

class Emitter:
    def __init__(self, args):
        self.t0 = args.t_from
        self.t1 = args.t_to
        self.procs = set(x.lower() for x in args.proc) if args.proc else None
        self.pids = set(args.pid) if args.pid else None
        self.grep = re.compile(args.grep) if args.grep else None
        self.types = set(x.lower() for x in args.type) if args.type else None
        self.rows = []

    def time_ok(self, w):
        return (self.t0 is None or w >= self.t0) and (self.t1 is None or w <= self.t1)

    def proc_ok(self, proc, ctx):
        # firehose の chunk ごとに先に見る (合わなければ中を読まない)
        if self.pids is not None and (proc.pid if proc else -1) not in self.pids:
            return False
        if self.procs is not None and proc_name(ctx, proc).lower() not in self.procs:
            return False
        return True

    def __call__(self, w, proc, ctx, tname, lib, ss, cat, msg, tid):
        if not self.time_ok(w):
            return
        pid = proc.pid if proc else -1
        if self.pids is not None and pid not in self.pids:
            return
        name = proc_name(ctx, proc)
        if self.procs is not None and name.lower() not in self.procs:
            return
        if self.types is not None and tname.lower() not in self.types:
            return
        sc = ('[%s:%s] ' % (ss, cat) if cat else '[%s] ' % ss) if ss else ''
        lb = '(%s) ' % lib if lib and lib != name else ''
        line = '%s %-10s %5d %s: %s%s%s' % (fmt_time(w), tname, pid, name, lb, sc, msg)
        if self.grep is not None and not self.grep.search(line):
            return
        self.rows.append((w, line))


def split_list(vals):
    out = []
    for v in vals or []:
        out += [x.strip() for x in v.split(',') if x.strip()]
    return out


def split_names(vals):
    # PowerShell は loginwindow,"Setup Assistant" を 'loginwindow,"Setup' 'Assistant"' に割って渡す。
    # 引数ごとに割ったものと、空白でつないでから割ったものの両方を名前に入れる
    vals = [v.replace('"', '').replace("'", '') for v in vals or []]
    return split_list(vals) + split_list([' '.join(vals)])


def main():
    ap = argparse.ArgumentParser(description='macOS の統合ログ (tracev3) を読む')
    ap.add_argument('archive')
    ap.add_argument('--from', dest='t_from')
    ap.add_argument('--to', dest='t_to')
    ap.add_argument('--proc', nargs='+')
    ap.add_argument('--pid', nargs='+')
    ap.add_argument('--grep')
    ap.add_argument('--files', nargs='+')
    ap.add_argument('--type', nargs='+')
    ap.add_argument('--activity', action='store_true', help='activity の作成も出す')
    ap.add_argument('--no-skip', action='store_true', help='時間外の chunkset も展開する')
    ap.add_argument('-o', '--out')
    ap.add_argument('--quiet', action='store_true', help='終わりの数えを出さない')
    args = ap.parse_args()
    args.proc = split_names(args.proc)
    args.pid = [int(x) for x in split_list(args.pid)]
    args.type = split_list(args.type)
    args.files = split_list(args.files)
    args.t_from = parse_time(args.t_from) if args.t_from else None
    args.t_to = parse_time(args.t_to) if args.t_to else None

    root = args.archive
    ts = Timesync(root)
    strings = Strings(root)

    files = []
    if args.files:
        files = [os.path.join(root, f.replace('/', os.sep)) for f in args.files]
    else:
        for sub in ('Persist', 'Special', 'Signpost', 'HighVolume'):
            d = os.path.join(root, sub)
            if os.path.isdir(d):
                files += [os.path.join(d, x) for x in sorted(os.listdir(d)) if x.endswith('.tracev3')]

    # 索引 (oversize を探すため、--files の時も同じ boot の全ファイルを見る)
    all_files = []
    for sub in ('Persist', 'Special', 'Signpost', 'HighVolume'):
        d = os.path.join(root, sub)
        if os.path.isdir(d):
            all_files += [os.path.join(d, x) for x in sorted(os.listdir(d)) if x.endswith('.tracev3')]
    for f in files:
        if f not in all_files:
            all_files.append(f)
    index = {}
    for f in all_files:
        if os.path.getsize(f) == 0:
            continue
        index[f] = index_file(f, ts)
    by_boot = {}
    for f, cs in index.items():
        for c in cs:
            by_boot.setdefault(c.boot, []).append(c)

    margin = 2 * NS

    def in_range(c):
        if args.no_skip or c.w0 is None:
            return True
        lo = min(c.w0, c.w1) - margin
        hi = max(c.w0, c.w1) + margin
        if args.t_from is not None and hi < args.t_from:
            return False
        if args.t_to is not None and lo > args.t_to:
            return False
        return True

    targets = []
    for f in files:
        for c in index.get(f, []):
            stat('chunkset.seen')
            if in_range(c):
                targets.append(c)
            else:
                stat('chunkset.skipped')

    oversize = {}

    def harvest_one(c, keep=False):
        # chunkset の oversize を集める (keep でなければ展開した中身は捨てる)
        if c.harvested and (c.data is not None or not keep):
            return
        try:
            data = load_chunkset(c)
        except ValueError:
            stat('chunkset.decompress_error')
            c.harvested = True
            return
        if not c.harvested:
            c.harvested = True
            for tag, b, sz in inner_chunks(data):
                if tag == TAG_OVERSIZE:
                    fpid, spid = struct.unpack_from('<QI', data, b)
                    ref, pub, prv = struct.unpack_from('<IHH', data, b + 24)
                    oversize.setdefault((c.boot, ref, fpid, spid), bytes(data[b + 32:b + 32 + min(pub + prv, sz - 32)]))
        if not keep:
            c.data = None

    def harvest(c, ref, fpid, spid, ct):
        key = (c.boot, ref, fpid, spid)
        if key in oversize:
            return oversize[key]
        # 近い時間の chunkset から順に探す (同じ boot だけ)
        cands = [x for x in by_boot.get(c.boot, []) if not x.harvested]
        cands.sort(key=lambda x: abs(((x.ct0 + x.ct1) // 2 if x.ct0 is not None else 0) - ct))
        for x in cands[:300]:
            harvest_one(x)
            stat('oversize.search_chunkset')
            if key in oversize:
                return oversize[key]
        return None

    ctx = Ctx(strings, ts, oversize, harvest)
    emit = Emitter(args)

    for c in targets:
        harvest_one(c, keep=True)
        if c.data is None:
            continue
        procs = c.cat.procs() if c.cat else {}
        data = c.data
        for tag, b, sz in inner_chunks(data):
            if tag == TAG_FIREHOSE:
                stat('inner.firehose')
                try:
                    read_firehose(ctx, c, data, b, sz, procs, emit, args.activity)
                except (struct.error, IndexError):
                    stat('firehose.error')
            elif tag == TAG_OVERSIZE:
                stat('inner.oversize')
            elif tag == TAG_SIMPLEDUMP:
                stat('inner.simpledump')
                try:
                    read_simpledump(ctx, c, data, b, sz, procs, emit)
                except (struct.error, IndexError):
                    stat('simpledump.error')
            elif tag == TAG_STATEDUMP:
                stat('inner.statedump')
            else:
                stat('inner.unknown(%#x)' % tag)
        # 読み終えた chunkset の展開結果は持ち続けない
        c.data = None

    emit.rows.sort(key=lambda r: r[0])
    if args.out:
        fo = open(args.out, 'w', encoding='utf-8', newline='\n')
    else:
        sys.stdout.reconfigure(encoding='utf-8', errors='replace')
        fo = sys.stdout
    for _, line in emit.rows:
        fo.write(line + '\n')
    if args.out:
        fo.close()

    if not args.quiet:
        sys.stderr.reconfigure(encoding='utf-8', errors='replace')
        e = sys.stderr
        e.write('--- 数え ---\n')
        e.write('出した行: %d\n' % len(emit.rows))
        for k in sorted(STATS):
            e.write('%s: %d\n' % (k, STATS[k]))
        if MISS_UUIDS:
            e.write('引けなかった UUID (種類:uuid 回数): %d 種\n' % len(MISS_UUIDS))
            for k, v in MISS_UUIDS.most_common(15):
                e.write('  %s %d\n' % (k, v))


if __name__ == '__main__':
    main()
