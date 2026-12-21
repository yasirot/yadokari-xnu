# SPDX-License-Identifier: MIT
"""IPSW からディスクを作る時の、ホストだけで済む仕事 (tools/aea/ipsw-mkdisk.ps1 と tools/aea/mkisc.ps1 が呼ぶ)。

    python -I tools/aea/ipsw-host.py extract-arm64 <IpswDir>
        cryptex-os.dmg の共有キャッシュ (arm64e) と os.dmg の /usr/lib/dyld を <IpswDir>\\arm64 に取り出す。
        共有キャッシュは APFS の透過圧縮 (型 14、LZBITMAP) なので build/zbmdec.exe で展開する。あって大きさの合うものは飛ばす
    python -I tools/aea/ipsw-host.py mkpayload <出力.img> <フォルダ> [<生のファイル> ...]
        ゲストに渡すディスク。GPT の区画 1 が <フォルダ> の中身の tar (名前は ydk/…、先頭は ydk/go.sh)、区画 2 からが生のファイル。
        ゲストは /dev/rdisk<N>s1 を tar で開き、s2 からを dd で写す (Recovery では hostFS の共有が付かないため)
    python -I tools/aea/ipsw-host.py check-preboot <target.img> <IpswDir>
        Preboot に写した Cryptex の dmg が元と同じかを SHA-256 で確かめる
    python -I tools/aea/ipsw-host.py mkblank <出力.img> <MB>
        空の疎なイメージ
    python -I tools/aea/ipsw-host.py isc-finish <isc.img>
        ゲストが作った APFS の区画の型を Apple_APFS_ISC に、xART のボリュームの役を 0x0100 に直す (diskutil では付けられない)
"""
import concurrent.futures as cf
import ctypes
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import uuid
import zlib

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
APFSR = os.path.join(REPO, 'exp', 'stage3', 'apfsr.py')
ZBMDEC = os.path.join(REPO, 'build', 'zbmdec.exe')
APFS_GUID = uuid.UUID('7C3457EF-0000-11AA-AA11-00306543ECAC').bytes_le
ISC_GUID = uuid.UUID('69646961-6700-11AA-AA11-00306543ECAC').bytes_le
# 中身を macOS に付けさせないための区画の型 (Linux のファイルシステム)
RAW_GUID = uuid.UUID('0FC63DAF-8483-4772-8E79-3D69D8477DE4').bytes_le


def run(*a):
    env = dict(os.environ, PYTHONIOENCODING='utf-8')
    p = subprocess.run(a, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    out = p.stdout.decode('utf-8', 'replace')
    if p.returncode:
        raise SystemExit(f'失敗 ({p.returncode}): {" ".join(a)}\n{out}')
    return out


def apfsr(*a):
    return run(sys.executable, '-I', APFSR, *a)


def vol_names(img):
    return re.findall(r'^(.*?)\s+role=0x', apfsr(img, 'vols'), re.M)


def extract_one(img, vol, src, dst):
    """1 つのファイルを取り出す。透過圧縮なら展開する。書き終わってから名前を付ける"""
    tmp = dst + '.part'
    if 'com.apple.decmpfs' in apfsr(img, 'xattrs', vol, src):
        fork = dst + '.fork'
        m = re.search(r'type (\d+) size (\d+)', apfsr(img, 'fork', vol, src, fork))
        if not m or m.group(1) != '14':
            raise SystemExit(f'{src}: 知らない圧縮の型 ({m.group(1) if m else "?"})')
        size = int(m.group(2))
        run(ZBMDEC, fork, tmp, str(size))
        os.remove(fork)
        if os.path.getsize(tmp) != size:
            raise SystemExit(f'{src}: 展開した大きさが違う')
    else:
        apfsr(img, 'get', vol, src, tmp)
    os.replace(tmp, dst)
    return os.path.getsize(dst)


def cmd_extract_arm64(d):
    out = os.path.join(d, 'arm64')
    os.makedirs(out, exist_ok=True)
    img = os.path.join(d, 'cryptex-os.dmg')
    vol = vol_names(img)[0]
    base = '/System/Library/dyld'
    names = re.findall(re.escape(base) + r'/(dyld_shared_cache_arm64e\S*)', apfsr(img, 'ls', vol, base, '1'))
    if 'dyld_shared_cache_arm64e' not in names:
        raise SystemExit(f'{img} に arm64e の共有キャッシュが無い')
    if not os.path.exists(ZBMDEC):
        raise SystemExit(f'{ZBMDEC} が無い (pwsh -File tools\\build.ps1 build/zbmdec.exe)')
    todo = [n for n in names if not os.path.exists(os.path.join(out, n))]
    print(f'共有キャッシュ: {len(names)} 個のうち {len(todo)} 個を取り出す', flush=True)
    total = 0
    with cf.ThreadPoolExecutor(max_workers=4) as ex:
        for n in ex.map(lambda n: extract_one(img, vol, f'{base}/{n}', os.path.join(out, n)), todo):
            total += n
    print(f'  {total / 1e9:.2f} GB')
    dyld = os.path.join(out, 'dyld')
    if not os.path.exists(dyld) or not os.path.getsize(dyld):
        z = os.environ.get('SEVENZ') or shutil.which('7z') or r'C:\Program Files\7-Zip\7z.exe'
        with tempfile.TemporaryDirectory(dir=d) as t:
            run(z, 'x', os.path.join(d, 'os.dmg'), '-o' + t, '-r', '*usr/lib/dyld', '-y')
            hits = [os.path.join(r, f) for r, _, fs in os.walk(t) for f in fs if f == 'dyld']
            hits = [h for h in hits if open(h, 'rb').read(4) in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe')]
            if len(hits) != 1:
                raise SystemExit(f'os.dmg の /usr/lib/dyld が {len(hits)} 個')
            shutil.copyfile(hits[0], dyld)
        print('dyld を取り出した')


def set_sparse(f):
    import msvcrt
    ret = ctypes.c_ulong(0)
    if not ctypes.windll.kernel32.DeviceIoControl(ctypes.c_void_p(msvcrt.get_osfhandle(f.fileno())), 0x000900C4,
                                                  None, 0, None, 0, ctypes.byref(ret), None):
        raise SystemExit('疎なファイルにできない (NTFS でないドライブ?)')


def gpt_header(cur, backup, last_usable, disk_guid, table_lba, tcrc):
    h = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0, cur, backup, 34, last_usable, disk_guid,
                    table_lba, 128, 128, tcrc)
    return (h[:16] + struct.pack('<I', zlib.crc32(h)) + h[20:]).ljust(512, b'\0')


def cmd_mkpayload(out, folder, raws):
    tar = out + '.tar'

    def clean(ti):
        ti.uid = ti.gid = 0
        ti.uname, ti.gname = 'root', 'wheel'
        ti.mode = 0o755
        return ti

    with tarfile.open(tar, 'w', format=tarfile.USTAR_FORMAT) as t:
        t.add(os.path.join(folder, 'go.sh'), 'ydk/go.sh', filter=clean)
        for n in sorted(os.listdir(folder)):
            if n != 'go.sh':
                t.add(os.path.join(folder, n), 'ydk/' + n, filter=clean)
    parts = [tar] + raws
    lba, spans = 40, []
    for i, p in enumerate(parts):
        size = os.path.getsize(p)
        if i and size % 4096:
            raise SystemExit(f'{p}: 大きさが 4096 の倍数でない (dd で終わりが分からなくなる)')
        n = (size + 4095) // 4096 * 8
        spans.append((lba, lba + n - 1))
        lba += n
    total = lba + 40
    table = b''.join(struct.pack('<16s16sQQQ72s', RAW_GUID, uuid.uuid4().bytes_le, a, b, 0,
                                 f'ydk{i + 1}'.encode('utf-16-le').ljust(72, b'\0')) for i, (a, b) in enumerate(spans))
    table = table.ljust(128 * 128, b'\0')
    tcrc, dg = zlib.crc32(table), uuid.uuid4().bytes_le
    mbr = bytearray(512)
    struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\0\2\0', 0xEE, b'\xff\xff\xff', 1, total - 1)
    mbr[510:] = b'\x55\xaa'
    with open(out, 'wb') as f:
        f.write(mbr + gpt_header(1, total - 1, total - 34, dg, 2, tcrc) + table)
        for p, (a, _) in zip(parts, spans):
            f.seek(a * 512)
            with open(p, 'rb') as s:
                shutil.copyfileobj(s, f, 8 << 20)
        f.seek((total - 33) * 512)
        f.write(table + gpt_header(total - 1, 1, total - 34, dg, total - 33, tcrc))
    os.remove(tar)
    print(f'{out}: {total * 512} バイト、区画 {len(parts)} 個')


def sha(p):
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        for b in iter(lambda: f.read(8 << 20), b''):
            h.update(b)
    return h.hexdigest()


def cmd_check_preboot(img, d):
    grp = re.search(r'^group=(\S+)', apfsr(img, 'bootinfo'), re.M).group(1)
    for src, dst in (('cryptex-os.dmg', 'os.dmg'), ('cryptex-app.dmg', 'app.dmg')):
        tmp = os.path.join(d, '_check.tmp')
        try:
            apfsr(img, 'get', 'Preboot', f'/{grp}/cryptex1/current/{dst}', tmp)
            if sha(tmp) != sha(os.path.join(d, src)):
                raise SystemExit(f'Preboot の {dst} が {src} と違う')
        finally:
            if os.path.exists(tmp):
                os.remove(tmp)
        print(f'Preboot の {dst}: {src} と同じ')


def cmd_mkblank(out, mb):
    if os.path.exists(out):
        raise SystemExit(f'もうある: {out}')
    with open(out, 'wb') as f:
        set_sparse(f)
        f.truncate(mb << 20)


def fletcher64(blk):
    s1 = s2 = 0
    for (v,) in struct.iter_unpack('<I', blk[8:]):
        s1 = (s1 + v) % 0xffffffff
        s2 = (s2 + s1) % 0xffffffff
    c1 = 0xffffffff - ((s1 + s2) % 0xffffffff)
    return (0xffffffff - ((s1 + c1) % 0xffffffff)) << 32 | c1


def cmd_isc_finish(path):
    with open(path, 'r+b') as f:
        def fix_gpt(lba):
            f.seek(lba * 512)
            hdr = bytearray(f.read(92))
            if hdr[:8] != b'EFI PART':
                raise SystemExit(f'LBA {lba} に GPT の見出しが無い')
            alt, = struct.unpack_from('<Q', hdr, 32)
            ent, n, esz = struct.unpack_from('<QII', hdr, 72)
            f.seek(ent * 512)
            tab = bytearray(f.read(n * esz))
            hit = [i * esz for i in range(n) if tab[i * esz:i * esz + 16] in (APFS_GUID, ISC_GUID)]
            if len(hit) != 1:
                raise SystemExit(f'APFS の区画が {len(hit)} 個')
            tab[hit[0]:hit[0] + 16] = ISC_GUID
            f.seek(ent * 512)
            f.write(tab)
            struct.pack_into('<I', hdr, 88, zlib.crc32(tab))
            struct.pack_into('<I', hdr, 16, 0)
            struct.pack_into('<I', hdr, 16, zlib.crc32(hdr))
            f.seek(lba * 512)
            f.write(hdr)
            return alt, struct.unpack_from('<Q', tab, hit[0] + 32)[0] * 512

        alt, off = fix_gpt(1)
        fix_gpt(alt)
        # xART の APSB: いちばん新しい写し (xid の大きいもの) の役を直す。区画の頭の方しか使っていない小さなコンテナなので、
        # コンテナの大きさの分を 4 KB ごとに見る (疎な所は 0 で速い)
        f.seek(0, 2)
        end = f.tell()
        best = None
        roles = {}
        for pos in range(off, min(end, off + (256 << 20)), 4 << 20):
            f.seek(pos)
            chunk = f.read(4 << 20)
            i = chunk.find(b'APSB')
            while i >= 0:
                b = chunk[i - 32:i - 32 + 4096] if i >= 32 and (i - 32) % 4096 == 0 else b''
                if len(b) == 4096 and struct.unpack_from('<Q', b, 0)[0] == fletcher64(b):
                    name = b[0x2c0:0x3c0].split(b'\0')[0].decode('utf-8', 'replace')
                    xid, = struct.unpack_from('<Q', b, 16)
                    if name not in roles or xid > roles[name][0]:
                        roles[name] = (xid, struct.unpack_from('<H', b, 0x3c4)[0])
                    if name == 'xART' and (best is None or xid > best[0]):
                        best = (xid, pos + i - 32, bytearray(b))
                i = chunk.find(b'APSB', i + 4)
        if best is None:
            raise SystemExit('xART のボリュームが無い')
        _, pos, b = best
        struct.pack_into('<H', b, 0x3c4, 0x0100)
        struct.pack_into('<Q', b, 0, fletcher64(b))
        f.seek(pos)
        f.write(b)
        roles['xART'] = (best[0], 0x0100)
    want = {'xART': 0x0100, 'Hardware': 0x0140, 'iSCPreboot': 0x0010}
    got = {k: v[1] for k, v in roles.items()}
    for k, v in want.items():
        if got.get(k) != v:
            raise SystemExit(f'ボリュームの役が違う: {got}')
    print('isc: ' + '、'.join(f'{k} {v:#06x}' for k, v in want.items()))


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    sys.stderr.reconfigure(encoding='utf-8')
    a = sys.argv[1:]
    if a[:1] == ['extract-arm64'] and len(a) == 2:
        cmd_extract_arm64(a[1])
    elif a[:1] == ['mkpayload'] and len(a) >= 3:
        cmd_mkpayload(a[1], a[2], a[3:])
    elif a[:1] == ['check-preboot'] and len(a) == 3:
        cmd_check_preboot(a[1], a[2])
    elif a[:1] == ['mkblank'] and len(a) == 3:
        cmd_mkblank(a[1], int(a[2]))
    elif a[:1] == ['isc-finish'] and len(a) == 2:
        cmd_isc_finish(a[1])
    else:
        sys.exit(__doc__)
