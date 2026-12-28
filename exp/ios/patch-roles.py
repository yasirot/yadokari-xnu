# SPDX-License-Identifier: MIT
"""Patch APFS volume roles in an iOS disk image (GPT + APFS) via NXSB/OMAP -> APSB + Fletcher-64.

Usage:
    python -I exp/ios/patch-roles.py <target.img>
"""
import struct, sys

BS = 4096
WANT_ROLES = {
    'Preboot': 0x0010,
    'Data': 0x0040,
    'VM': 0x0008,
    'xART': 0x0100,
    'Baseband-Data': 0x0080,
    'Update': 0x00c0,
    'Hardware': 0x0140,
}


def fletcher64(blk):
    s1 = s2 = 0
    for (v,) in struct.iter_unpack('<I', blk[8:]):
        s1 = (s1 + v) % 0xffffffff
        s2 = (s2 + s1) % 0xffffffff
    c1 = 0xffffffff - ((s1 + s2) % 0xffffffff)
    return (0xffffffff - ((s1 + c1) % 0xffffffff)) << 32 | c1


def main():
    path = sys.argv[1]
    with open(path, 'r+b') as f:
        f.seek(512)
        gh = f.read(92)
        off = 0
        if gh[:8] == b'EFI PART':
            ent_lba, nent, esz = struct.unpack_from('<QII', gh, 72)
            f.seek(ent_lba * 512)
            tab = f.read(nent * esz)
            apfs_type = bytes.fromhex('EF57347C0000AA11AA1100306543ECAC')
            for i in range(nent):
                e = tab[i * esz:(i + 1) * esz]
                if e[:16] == apfs_type:
                    off = struct.unpack_from('<Q', e, 32)[0] * 512
                    break

        def blk(n):
            f.seek(off + n * BS)
            return f.read(BS)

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

        b0 = blk(0)
        assert b0[0x20:0x24] == b'NXSB', 'not APFS container'
        desc_base, desc_blocks = u64(b0, 0x70), u32(b0, 0x68)
        best = None
        for i in range(desc_blocks & 0x7fffffff):
            b = blk(desc_base + i)
            if b[0x20:0x24] == b'NXSB':
                xid = u64(b, 0x10)
                if best is None or xid > best[0]:
                    best = (xid, b)
        nxid, nx = best
        nx_omap = u64(nx, 0xa0)

        def omap_lookup(omap_paddr, oid, maxxid):
            om = blk(omap_paddr)
            n = blk(u64(om, 0x30))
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
                    return u64(cand[1], 8) if u64(cand[0], 0) == oid else None
                n = blk(u64(cand[1], 0))

        for i in range(100):
            oid = u64(nx, 0xb8 + i * 8)
            if oid == 0:
                continue
            paddr = omap_lookup(nx_omap, oid, nxid)
            if paddr is None:
                continue
            b = bytearray(blk(paddr))
            if b[0x20:0x24] != b'APSB':
                continue
            name = b[0x2c0:0x3c0].split(b'\0', 1)[0].decode('utf-8', 'replace')
            cur_role = u16(b, 0x3c4)
            if name in WANT_ROLES and cur_role != WANT_ROLES[name]:
                struct.pack_into('<H', b, 0x3c4, WANT_ROLES[name])
                struct.pack_into('<Q', b, 0, fletcher64(b))
                f.seek(off + paddr * BS)
                f.write(b)
                print(f'patched {name}: role {cur_role:#06x} -> {WANT_ROLES[name]:#06x} (paddr {paddr})')
            else:
                print(f'ok      {name}: role {cur_role:#06x}')


if __name__ == '__main__':
    main()
