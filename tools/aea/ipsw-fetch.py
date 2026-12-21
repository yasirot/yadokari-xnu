# SPDX-License-Identifier: MIT
"""Apple Silicon macOS IPSW (.ipsw) から、HTTP Range 読みで起動イメージ構築に必要な要素だけを取得・復号する。

使い方:
    python -I tools/aea/ipsw-fetch.py list [26|27]
    python -I tools/aea/ipsw-fetch.py inspect <IPSW_URL>
    python -I tools/aea/ipsw-fetch.py fetch <IPSW_URL> <出力フォルダ> [--only os,sys,app,meta] [--no-dec]
    python -I tools/aea/ipsw-fetch.py mksparse-gpt <os.dmg> <target.img> [size_gb=80]
    python -I tools/aea/ipsw-fetch.py patch-volgroup <target.img>

取得する要素 (BuildManifest.plist の vma2macosap / Erase Identity から自動解決):
    os   : OS (.dmg.aea → os.dmg) + SystemVolume (.root_hash) + StaticTrustCache (.trustcache)
    sys  : Cryptex1,SystemOS (.dmg.aea → cryptex-os.dmg) + Cryptex1,SystemVolume (.root_hash)
    app  : Cryptex1,AppOS (.dmg → cryptex-app.dmg)
    meta : BuildManifest.plist + meta.json

.dmg.aea の復号には tools/aea/aeakey.py と build/aeadec.exe を使用する。
"""
import concurrent.futures as cf
import ctypes
import json
import os
import plistlib
import struct
import subprocess
import sys
import time
import urllib.request
import uuid
import zlib

UA = 'curl/8.0'
REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))


def http_range(url, start, length, retries=5):
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, headers={
                'Range': f'bytes={start}-{start + length - 1}',
                'User-Agent': UA,
            })
            with urllib.request.urlopen(req, timeout=120) as r:
                data = r.read()
                if r.status != 206 or len(data) != length:
                    raise OSError(f'bad range status={r.status} got={len(data)} want={length}')
                return data
        except Exception:
            if attempt == retries - 1:
                raise
            time.sleep(2 * (attempt + 1))


def http_size(url):
    req = urllib.request.Request(url, method='HEAD', headers={'User-Agent': UA})
    with urllib.request.urlopen(req, timeout=60) as r:
        return int(r.headers['Content-Length'])


def zip_index(url):
    sz = http_size(url)
    tail_len = min(65536, sz)
    tail = http_range(url, sz - tail_len, tail_len)
    eocd = tail.rfind(b'PK\x05\x06')
    if eocd < 0:
        raise RuntimeError('ZIP EOCD not found')
    _, cd_sz, cd_off = struct.unpack_from('<HII', tail, eocd + 10)
    if cd_off == 0xffffffff or cd_sz == 0xffffffff:
        loc = tail.rfind(b'PK\x06\x07')
        if loc < 0:
            raise RuntimeError('ZIP64 locator not found')
        z64_off = struct.unpack_from('<Q', tail, loc + 8)[0]
        z64 = http_range(url, z64_off, 56)
        if z64[:4] != b'PK\x06\x06':
            raise RuntimeError('ZIP64 EOCD bad magic')
        cd_sz, cd_off = struct.unpack_from('<QQ', z64, 40)
    cd = http_range(url, cd_off, cd_sz)
    p = 0
    ents = {}
    while p < len(cd):
        if cd[p:p + 4] != b'PK\x01\x02':
            raise RuntimeError(f'bad CD entry at {p}')
        comp = struct.unpack_from('<H', cd, p + 10)[0]
        csz, usz, nl, xl, cl = struct.unpack_from('<IIHHH', cd, p + 20)
        lhoff = struct.unpack_from('<I', cd, p + 42)[0]
        name = cd[p + 46:p + 46 + nl].decode('utf-8', 'replace')
        extra = cd[p + 46 + nl:p + 46 + nl + xl]
        ep = 0
        while ep + 4 <= len(extra):
            eid, esz = struct.unpack_from('<HH', extra, ep)
            ed = extra[ep + 4:ep + 4 + esz]
            if eid == 1:
                o = 0
                if usz == 0xffffffff:
                    usz = struct.unpack_from('<Q', ed, o)[0]; o += 8
                if csz == 0xffffffff:
                    csz = struct.unpack_from('<Q', ed, o)[0]; o += 8
                if lhoff == 0xffffffff:
                    lhoff = struct.unpack_from('<Q', ed, o)[0]; o += 8
            ep += 4 + esz
        ents[name] = dict(name=name, comp=comp, csz=csz, usz=usz, lhoff=lhoff)
        p += 46 + nl + xl + cl
    return sz, ents


def zip_data_offset(url, ent):
    lh = http_range(url, ent['lhoff'], 30)
    if lh[:4] != b'PK\x03\x04':
        raise RuntimeError(f"bad local header for {ent['name']}")
    nl, xl = struct.unpack_from('<HH', lh, 26)
    return ent['lhoff'] + 30 + nl + xl


def zip_read_mem(url, ent):
    doff = zip_data_offset(url, ent)
    raw = http_range(url, doff, ent['csz'])
    if ent['comp'] == 0:
        return raw
    if ent['comp'] == 8:
        return zlib.decompress(raw, -15)
    raise RuntimeError(f"unsupported ZIP compression {ent['comp']} for {ent['name']}")


def zip_download(url, ent, out_path, chunk_mb=16, workers=8):
    if os.path.exists(out_path) and os.path.getsize(out_path) == ent['usz']:
        print(f'  [skip] {os.path.basename(out_path)} ({ent["usz"] / 1e6:.2f} MB) already exists')
        return
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    if ent['comp'] == 8:
        print(f'  [get-deflate] {ent["name"]} ({ent["csz"] / 1e6:.2f} -> {ent["usz"] / 1e6:.2f} MB)')
        data = zip_read_mem(url, ent)
        assert len(data) == ent['usz']
        tmp = out_path + '.part'
        with open(tmp, 'wb') as f:
            f.write(data)
        os.replace(tmp, out_path)
        return
    if ent['comp'] != 0:
        raise RuntimeError(f"unsupported compression {ent['comp']}")
    doff = zip_data_offset(url, ent)
    total = ent['usz']
    chunk = chunk_mb << 20
    tmp = out_path + '.part'
    # Resume support: simple sequential chunk bitmap via .done file
    done_file = out_path + '.done'
    done = set()
    if os.path.exists(tmp) and os.path.getsize(tmp) == total and os.path.exists(done_file):
        done = set(int(x) for x in open(done_file).read().split() if x.isdigit())
    else:
        with open(tmp, 'wb') as f:
            f.truncate(total)
        if os.path.exists(done_file):
            os.remove(done_file)

    nchunks = (total + chunk - 1) // chunk
    todo = [i for i in range(nchunks) if i not in done]
    print(f'  [get-stored] {ent["name"]} ({total / 1e9:.2f} GB, {len(todo)}/{nchunks} chunks remaining)')
    t0 = time.time()
    got_bytes = len(done) * chunk

    def fetch_one(idx):
        off = idx * chunk
        ln = min(chunk, total - off)
        data = http_range(url, doff + off, ln)
        return idx, off, data

    with open(tmp, 'r+b') as f, cf.ThreadPoolExecutor(max_workers=workers) as ex:
        futs = [ex.submit(fetch_one, i) for i in todo]
        last_log = time.time()
        with open(done_file, 'a') as df:
            for fut in cf.as_completed(futs):
                idx, off, data = fut.result()
                f.seek(off)
                f.write(data)
                df.write(f'{idx}\n')
                df.flush()
                got_bytes += len(data)
                now = time.time()
                if now - last_log >= 5.0:
                    el = max(0.1, now - t0)
                    pct = min(100.0, got_bytes * 100.0 / total)
                    mbps = (got_bytes - len(done) * chunk) / 1e6 / el
                    print(f'    {os.path.basename(out_path)}: {pct:5.1f}% ({got_bytes / 1e9:.2f}/{total / 1e9:.2f} GB, {mbps:.1f} MB/s)', flush=True)
                    last_log = now
    os.replace(tmp, out_path)
    if os.path.exists(done_file):
        os.remove(done_file)
    print(f'  [done] {os.path.basename(out_path)} in {time.time() - t0:.1f}s')


def parse_manifest(bm):
    ver = bm.get('ProductVersion', '')
    bld = bm.get('ProductBuildVersion', '')
    chosen = None
    for bi in bm.get('BuildIdentities', []):
        info = bi.get('Info', {})
        if info.get('DeviceClass', '').startswith('vma2') and info.get('RestoreBehavior') == 'Erase':
            chosen = bi
            break
    if chosen is None:
        for bi in bm.get('BuildIdentities', []):
            info = bi.get('Info', {})
            if 'macOS' in info.get('Variant', '') and info.get('RestoreBehavior') == 'Erase':
                chosen = bi
                break
    if chosen is None:
        raise RuntimeError('No suitable macOS Erase BuildIdentity found in BuildManifest.plist')
    man = chosen.get('Manifest', {})
    def path_of(k):
        return man.get(k, {}).get('Info', {}).get('Path')
    return {
        'version': ver,
        'build': bld,
        'device_class': chosen['Info'].get('DeviceClass', ''),
        'variant': chosen['Info'].get('Variant', ''),
        'os': path_of('OS'),
        'os_root_hash': path_of('SystemVolume'),
        'os_trustcache': path_of('StaticTrustCache'),
        'cryptex_os': path_of('Cryptex1,SystemOS'),
        'cryptex_os_root_hash': path_of('Cryptex1,SystemVolume'),
        'cryptex_os_trustcache': path_of('Cryptex1,SystemTrustCache'),
        'cryptex_app': path_of('Cryptex1,AppOS'),
        'cryptex_app_root_hash': path_of('Cryptex1,AppVolume'),
        'cryptex_app_trustcache': path_of('Cryptex1,AppTrustCache'),
    }


def decrypt_aea(aea_path, out_dmg):
    if os.path.exists(out_dmg) and os.path.getsize(out_dmg) > 0:
        print(f'  [skip-dec] {os.path.basename(out_dmg)} already exists')
        return
    aeadec = os.path.join(REPO, 'build', 'aeadec.exe')
    aeakey = os.path.join(REPO, 'tools', 'aea', 'aeakey.py')
    if not os.path.exists(aeadec):
        raise RuntimeError(f'{aeadec} not found (build with: pwsh -File tools\\build.ps1 build/aeadec.exe)')
    key_path = aea_path + '.key'
    print(f'  [key] {os.path.basename(aea_path)}')
    subprocess.run([sys.executable, '-I', aeakey, aea_path, key_path], check=True)
    tmp_dmg = out_dmg + '.tmp'
    print(f'  [aeadec] {os.path.basename(aea_path)} -> {os.path.basename(out_dmg)}')
    subprocess.run([aeadec, aea_path, key_path, tmp_dmg], check=True)
    os.replace(tmp_dmg, out_dmg)
    try:
        os.remove(key_path)
    except OSError:
        pass


def cmd_list(prefix=''):
    req = urllib.request.Request('https://api.ipsw.me/v4/device/Mac15,12?type=ipsw', headers={'User-Agent': UA})
    d = json.loads(urllib.request.urlopen(req, timeout=30).read())
    for fw in d.get('firmwares', []):
        v = fw.get('version', '')
        if prefix and not v.startswith(prefix):
            continue
        print(f"{v:8s} {fw.get('buildid',''):7s} {fw.get('filesize',0)/1e9:5.2f}GB signed={str(fw.get('signed')):5s} {fw.get('url')}")


def cmd_inspect(url):
    sz, ents = zip_index(url)
    bm = plistlib.loads(zip_read_mem(url, ents['BuildManifest.plist']))
    meta = parse_manifest(bm)
    print(f"IPSW total: {sz / 1e9:.2f} GB | macOS {meta['version']} ({meta['build']}) | {meta['device_class']} / {meta['variant']}")
    for k in ['os', 'os_root_hash', 'os_trustcache', 'cryptex_os', 'cryptex_os_root_hash', 'cryptex_os_trustcache',
              'cryptex_app', 'cryptex_app_root_hash', 'cryptex_app_trustcache']:
        p = meta[k]
        if p and p in ents:
            e = ents[p]
            print(f"  {k:22s}: {p:48s} comp={e['comp']} size={e['usz']/1e6:9.2f} MB")
        else:
            print(f"  {k:22s}: {p} (missing)")


def cmd_fetch(url, out_dir, only, do_dec):
    os.makedirs(out_dir, exist_ok=True)
    sz, ents = zip_index(url)
    bm_raw = zip_read_mem(url, ents['BuildManifest.plist'])
    bm = plistlib.loads(bm_raw)
    meta = parse_manifest(bm)
    meta['url'] = url
    print(f"Target: macOS {meta['version']} ({meta['build']}) -> {out_dir}")
    if 'meta' in only:
        open(os.path.join(out_dir, 'BuildManifest.plist'), 'wb').write(bm_raw)
        open(os.path.join(out_dir, 'meta.json'), 'w', encoding='utf-8').write(json.dumps(meta, indent=2) + '\n')
    if 'os' in only:
        if meta['os_root_hash'] in ents:
            zip_download(url, ents[meta['os_root_hash']], os.path.join(out_dir, 'os.root_hash'))
        if meta['os_trustcache'] in ents:
            zip_download(url, ents[meta['os_trustcache']], os.path.join(out_dir, 'os.trustcache'))
        aea = os.path.join(out_dir, 'os.dmg.aea')
        zip_download(url, ents[meta['os']], aea)
        if do_dec:
            decrypt_aea(aea, os.path.join(out_dir, 'os.dmg'))
    if 'sys' in only:
        if meta['cryptex_os_root_hash'] in ents:
            zip_download(url, ents[meta['cryptex_os_root_hash']], os.path.join(out_dir, 'cryptex-os.root_hash'))
        if meta['cryptex_os_trustcache'] in ents:
            zip_download(url, ents[meta['cryptex_os_trustcache']], os.path.join(out_dir, 'cryptex-os.trustcache'))
        aea = os.path.join(out_dir, 'cryptex-os.dmg.aea')
        zip_download(url, ents[meta['cryptex_os']], aea)
        if do_dec:
            decrypt_aea(aea, os.path.join(out_dir, 'cryptex-os.dmg'))
    if 'app' in only:
        if meta['cryptex_app_root_hash'] in ents:
            zip_download(url, ents[meta['cryptex_app_root_hash']], os.path.join(out_dir, 'cryptex-app.root_hash'))
        if meta['cryptex_app_trustcache'] in ents:
            zip_download(url, ents[meta['cryptex_app_trustcache']], os.path.join(out_dir, 'cryptex-app.trustcache'))
        if meta['cryptex_app'] in ents:
            zip_download(url, ents[meta['cryptex_app']], os.path.join(out_dir, 'cryptex-app.dmg'))
    print('FETCH COMPLETE')


def _gpt_header(cur, backup, first_usable, last_usable, disk_guid, table_lba, table_crc):
    h = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x00010000, 92, 0, 0, cur, backup,
                    first_usable, last_usable, disk_guid.bytes_le, table_lba, 128, 128, table_crc)
    crc = zlib.crc32(h) & 0xffffffff
    return (h[:16] + struct.pack('<I', crc) + h[20:]).ljust(512, b'\0')


def _set_ntfs_sparse(f):
    if os.name != 'nt':
        return
    import msvcrt
    handle = msvcrt.get_osfhandle(f.fileno())
    ret = ctypes.c_ulong(0)
    ok = ctypes.windll.kernel32.DeviceIoControl(
        ctypes.c_void_p(handle), 0x000900C4, None, 0, None, 0, ctypes.byref(ret), None)
    if not ok:
        print('  [warn] FSCTL_SET_SPARSE failed (continuing non-sparse)')


def cmd_mksparse_gpt(src_os_dmg, out_img, size_gb=80):
    """生の APFS コンテナ (os.dmg) を 200 MiB EFI + 残り Apple_APFS の疎 GPT ディスクイメージに包む。"""
    src_sz = os.path.getsize(src_os_dmg)
    with open(src_os_dmg, 'rb') as sf:
        head = sf.read(4096)
    if head[0x20:0x24] != b'NXSB':
        raise RuntimeError(f'{src_os_dmg} is not a raw APFS container (missing NXSB)')
    total_bytes = int(size_gb) * (1 << 30)
    total_lba = total_bytes // 512
    efi_first, efi_last = 40, 409639            # 200 MiB EFI System Partition (macOS 標準位置)
    apfs_first = 409640                         # 209,735,680 B (4 KiB 境界)
    last_usable = total_lba - 34
    # 初期の APFS パーティション長を os.dmg (NXSB) に一致させ、残りを空き領域として残すことで
    # ゲスト側の `diskutil apfs resizeContainer <dev> 0` がパーティション＋コンテナを一括拡張できる
    os_aligned = ((src_sz + 4095) // 4096) * 4096
    apfs_last = apfs_first + (os_aligned // 512) - 1
    if apfs_last > last_usable:
        raise RuntimeError(f'size_gb={size_gb} too small for os.dmg ({src_sz} bytes)')

    efi_type = uuid.UUID('C12A7328-F81F-11D2-BA4B-00A0C93EC93B')
    apfs_type = uuid.UUID('7C3457EF-0000-11AA-AA11-00306543ECAC')
    disk_guid, efi_guid, apfs_guid = uuid.uuid4(), uuid.uuid4(), uuid.uuid4()
    e1 = struct.pack('<16s16sQQQ72s', efi_type.bytes_le, efi_guid.bytes_le, efi_first, efi_last, 0,
                     'EFI System Partition'.encode('utf-16-le').ljust(72, b'\0'))
    e2 = struct.pack('<16s16sQQQ72s', apfs_type.bytes_le, apfs_guid.bytes_le, apfs_first, apfs_last, 0,
                     'Apple_APFS'.encode('utf-16-le').ljust(72, b'\0'))
    table = (e1 + e2).ljust(128 * 128, b'\0')
    tcrc = zlib.crc32(table) & 0xffffffff

    mbr = bytearray(512)
    struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\x00\x02\x00', 0xEE, b'\xff\xff\xff', 1, min(total_lba - 1, 0xffffffff))
    mbr[510:512] = b'\x55\xaa'

    os.makedirs(os.path.dirname(os.path.abspath(out_img)), exist_ok=True)
    t0 = time.time()
    written = 0
    zero_buf = bytes(4 << 20)
    with open(out_img, 'wb') as out:
        _set_ntfs_sparse(out)
        out.write(mbr)
        out.write(_gpt_header(1, total_lba - 1, 34, last_usable, disk_guid, 2, tcrc))
        out.write(table)
        apfs_off = apfs_first * 512
        with open(src_os_dmg, 'rb') as sf:
            pos = 0
            while True:
                buf = sf.read(4 << 20)
                if not buf:
                    break
                if len(buf) == len(zero_buf) and buf == zero_buf:
                    pos += len(buf)
                    continue
                if any(buf):
                    out.seek(apfs_off + pos)
                    out.write(buf)
                    written += len(buf)
                pos += len(buf)
        out.seek((total_lba - 33) * 512)
        out.write(table)
        out.write(_gpt_header(total_lba - 1, 1, 34, last_usable, disk_guid, total_lba - 33, tcrc))
    print(f'[mksparse-gpt] {out_img}: logical={total_bytes} B ({size_gb} GB), wrote={written / 1e9:.2f} GB in {time.time() - t0:.1f}s')


def _apfs_fletcher64(blk):
    """APFS ブロック (4096 B) の先頭 8 B を除く Fletcher-64 チェックサムを計算する。"""
    s1 = s2 = 0
    for (v,) in struct.iter_unpack('<I', blk[8:]):
        s1 = (s1 + v) % 0xffffffff
        s2 = (s2 + s1) % 0xffffffff
    c1 = 0xffffffff - ((s1 + s2) % 0xffffffff)
    c2 = 0xffffffff - ((s1 + c1) % 0xffffffff)
    return (c2 << 32) | c1


def cmd_patch_volgroup(img_path):
    """System (role 0x0001) と Data (role 0x0040) の Volume Group UUID が未結合なら Data UUID で結合し、
    APSB の Fletcher-64 チェックサムを再計算して書き戻す。"""
    BS = 4096
    with open(img_path, 'r+b') as f:
        # GPT から Apple_APFS パーティションの開始オフセットを取得
        f.seek(512)
        hdr = f.read(92)
        off = 0
        if hdr[:8] == b'EFI PART':
            ent_lba, nent, esz = struct.unpack_from('<QII', hdr, 72)
            apfs_type = uuid.UUID('7C3457EF-0000-11AA-AA11-00306543ECAC').bytes_le
            f.seek(ent_lba * 512)
            tab = f.read(nent * esz)
            for i in range(nent):
                e = tab[i * esz:(i + 1) * esz]
                if e[:16] == apfs_type:
                    off = struct.unpack_from('<Q', e, 32)[0] * 512
                    break

        def rd(bnum):
            f.seek(off + bnum * BS)
            return f.read(BS)

        def u16(b, o): return struct.unpack_from('<H', b, o)[0]
        def u32(b, o): return struct.unpack_from('<I', b, o)[0]
        def u64(b, o): return struct.unpack_from('<Q', b, o)[0]

        b0 = rd(0)
        if b0[0x20:0x24] != b'NXSB':
            raise RuntimeError('APFS NXSB not found')
        db, dc = u64(b0, 0x70), u32(b0, 0x68) & 0x7fffffff
        nx = max(((u64(c, 0x10), c) for c in (rd(db + i) for i in range(dc)) if c[0x20:0x24] == b'NXSB'),
                 key=lambda x: x[0])[1]
        nx_xid = u64(nx, 0x10)
        nx_omap = u64(nx, 0xa0)

        def node_entries(b):
            fl, lv, nk = u16(b, 0x20), u16(b, 0x22), u32(b, 0x24)
            toff, tlen = u16(b, 0x28), u16(b, 0x2a)
            ks = 0x38 + toff + tlen
            ve = BS - (40 if fl & 1 else 0)
            res = []
            for i in range(nk):
                if fl & 4:
                    ko, vo = struct.unpack_from('<HH', b, 0x38 + toff + i * 4)
                    kl, vl = 16, (8 if lv else 16)
                else:
                    ko, kl, vo, vl = struct.unpack_from('<HHHH', b, 0x38 + toff + i * 8)
                res.append((b[ks + ko:ks + ko + kl], b'' if vo == 0xffff else b[ve - vo:ve - vo + vl]))
            return fl, lv, res

        def omap_lookup(omap_pa, oid, maxxid):
            om = rd(omap_pa)
            n = rd(u64(om, 0x30))
            while True:
                _, lv, ents = node_entries(n)
                cand = None
                for k, v in ents:
                    ko, kx = u64(k, 0), u64(k, 8)
                    if ko < oid or (ko == oid and kx <= maxxid):
                        cand = (k, v)
                    else:
                        break
                if cand is None:
                    return 0
                if lv == 0:
                    return u64(cand[1], 8) if u64(cand[0], 0) == oid else 0
                n = rd(u64(cand[1], 0))

        vols = []
        for i in range(100):
            oid = u64(nx, 0xb8 + i * 8)
            if not oid:
                continue
            pa = omap_lookup(nx_omap, oid, nx_xid)
            if not pa:
                continue
            sb = rd(pa)
            if sb[0x20:0x24] == b'APSB':
                vols.append((pa, u16(sb, 0x3c4), sb[0xf0:0x100], sb[0x3f0:0x400], bytearray(sb)))

        sysv = [v for v in vols if v[1] == 0x0001]
        datav = [v for v in vols if v[1] == 0x0040]
        if len(sysv) != 1 or len(datav) != 1:
            raise RuntimeError(f'expected 1 System & 1 Data volume, got sys={len(sysv)} data={len(datav)}')
        grp_uuid = datav[0][2]  # Data volume UUID = Volume Group UUID
        patched = 0
        for label, (pa, role, vu, vg, sb) in [('System', sysv[0]), ('Data', datav[0])]:
            if vg != grp_uuid:
                sb[0x3f0:0x400] = grp_uuid
                struct.pack_into('<Q', sb, 0, _apfs_fletcher64(sb))
                f.seek(off + pa * BS)
                f.write(sb)
                patched += 1
                print(f'[patch-volgroup] {label} (blk {pa:#x}) group -> {uuid.UUID(bytes=grp_uuid)}')
        if not patched:
            print(f'[patch-volgroup] already paired ({uuid.UUID(bytes=grp_uuid)})')


if __name__ == '__main__':
    a = sys.argv[1:]
    if not a:
        print(__doc__)
        sys.exit(2)
    cmd = a[0]
    if cmd == 'list':
        cmd_list(a[1] if len(a) > 1 else '')
    elif cmd == 'inspect':
        cmd_inspect(a[1])
    elif cmd == 'fetch':
        url, out_dir = a[1], a[2]
        only = {'meta', 'os', 'sys', 'app'}
        do_dec = True
        i = 3
        while i < len(a):
            if a[i] == '--only' and i + 1 < len(a):
                only = set(a[i + 1].split(',')) | {'meta'}
                i += 2
            elif a[i] == '--no-dec':
                do_dec = False
                i += 1
            else:
                sys.exit(f'unknown arg: {a[i]}')
        cmd_fetch(url, out_dir, only, do_dec)
    elif cmd == 'mksparse-gpt':
        cmd_mksparse_gpt(a[1], a[2], int(a[3]) if len(a) > 3 else 80)
    elif cmd == 'patch-volgroup':
        cmd_patch_volgroup(a[1])
    else:
        sys.exit(f'unknown command: {cmd}')
