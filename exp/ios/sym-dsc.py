#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fast symbolicator for iOS dyld_shared_cache_arm64e (maps + nlist from .symbols).

Usage:
    python -I exp/ios/sym-dsc.py <arm64 folder> <address>...
"""
import sys, os, struct, glob

DSC_DIR = sys.argv[1] if len(sys.argv) > 2 else sys.exit(__doc__)
BASE = os.path.join(DSC_DIR, 'dyld_shared_cache_arm64e')

def load_images():
    with open(BASE, 'rb') as f:
        hdr = f.read(0x200)
        # dyld_cache_header: imagesOffsetOld(0x18), imagesCountOld(0x1c), imagesOffset(0x1c0), imagesCount(0x1c4)
        img_off, img_cnt = struct.unpack_from('<II', hdr, 0x18)
        if img_cnt == 0:
            img_off, img_cnt = struct.unpack_from('<II', hdr, 0x1c0)
        f.seek(img_off)
        raw = f.read(img_cnt * 32)
        imgs = []
        for i in range(img_cnt):
            addr, _, _, poff, _ = struct.unpack_from('<QQQII', raw, i*32)
            f.seek(poff)
            path = f.read(256).split(b'\x00', 1)[0].decode('utf-8', 'replace')
            imgs.append((addr, 0, path))
        imgs.sort()
        return [(imgs[i][0], imgs[i+1][0] if i+1 < len(imgs) else imgs[i][0]+0x100000, imgs[i][2]) for i in range(len(imgs))]

def find_sym_in_symbols(target_va, img_base):
    sym_path = BASE + '.symbols'
    if not os.path.exists(sym_path):
        return None
    with open(sym_path, 'rb') as f:
        hdr = f.read(0x200)
        ls_off, ls_sz = struct.unpack_from('<QQ', hdr, 0x38)
        if ls_off == 0:
            return None
        f.seek(ls_off)
        nlist_off, nlist_cnt, str_off, str_sz, ent_off, ent_cnt = struct.unpack('<IIIIII', f.read(24))
        # Find entry for img_base (dylibOffset is offset from sharedRegionStart)
        # Get sharedRegionStart from main header
        with open(BASE, 'rb') as mf:
            mhdr = mf.read(0x200)
            moff, mcnt = struct.unpack_from('<II', mhdr, 0x10)
            mf.seek(moff)
            sr_start = struct.unpack('<Q', mf.read(8))[0]
        want_off = img_base - sr_start
        # Entries in newer DSC are 16 bytes (dylibOffset u64, nlistStartIndex u32, nlistCount u32)
        f.seek(ls_off + ent_off)
        ents = f.read(ent_cnt * 16)
        found = None
        for i in range(ent_cnt):
            doff, nstart, ncnt = struct.unpack_from('<QII', ents, i*16)
            if doff == want_off:
                found = (nstart, ncnt)
                break
        if not found:
            return None
        nstart, ncnt = found
        f.seek(ls_off + nlist_off + nstart * 16)
        nl = f.read(ncnt * 16)
        best = None
        for i in range(ncnt):
            strx, ntype, nsect, ndesc, nval = struct.unpack_from('<IBBHQ', nl, i*16)
            if nval != 0 and nval <= target_va:
                if best is None or nval > best[0]:
                    best = (nval, strx)
        if best:
            f.seek(ls_off + str_off + best[1])
            sname = f.read(256).split(b'\x00', 1)[0].decode('utf-8', 'replace')
            return f'{sname} + 0x{target_va - best[0]:x}'
    return None

def main():
    imgs = load_images()
    print(f'Loaded {len(imgs)} images from DSC')
    for arg in sys.argv[2:]:
        va = int(arg, 16)
        hit = None
        for lo, hi, path in imgs:
            if lo <= va < hi:
                hit = (lo, path)
                break
        if not hit:
            # Find nearest lower
            for lo, hi, path in reversed(imgs):
                if lo <= va:
                    hit = (lo, path)
                    break
        if hit:
            lo, path = hit
            sym = find_sym_in_symbols(va, lo)
            short = path.split('/')[-1]
            print(f'  0x{va:x} -> {short} (+0x{va-lo:x})  {sym or ""}')
        else:
            print(f'  0x{va:x} -> ???')

if __name__ == '__main__':
    main()
