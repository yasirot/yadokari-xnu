# SPDX-License-Identifier: MIT
"""Read strings from the iOS shared cache.

Usage:
    python -I exp/ios/check-ios.py <arm64 folder> <address>...
    python -I exp/ios/check-ios.py <arm64 folder> --scan <low> <high> <regex>
"""
import sys, glob, os, struct, re

DSC_DIR = sys.argv[1] if len(sys.argv) > 2 else sys.exit(__doc__)

def iter_dsc_segments():
    for p in sorted(glob.glob(os.path.join(glob.escape(DSC_DIR), 'dyld_shared_cache_arm64e*'))):
        if p.endswith('.symbols') or p.endswith('.map'): continue
        with open(p, 'rb') as f:
            hdr = f.read(512)
            if not hdr.startswith(b'dyld_v1'): continue
            mo, mc = struct.unpack_from('<II', hdr, 16)
            f.seek(mo)
            segs = [struct.unpack('<QQQII', f.read(32)) for _ in range(mc)]
        yield p, segs

def read_dsc_str(va):
    for p, segs in iter_dsc_segments():
        for addr, sz, fo, _, _ in segs:
            if addr <= va < addr + sz:
                with open(p, 'rb') as f:
                    f.seek(fo + (va - addr))
                    raw = f.read(160)
                print(f'{hex(va)} ({p.split(chr(92))[-1]}): {raw.split(b"\\x00", 1)[0]!r}')
                return
    print(f'{hex(va)}: NOT FOUND')

def scan_range(lo, hi, pat):
    rx = re.compile(pat.encode())
    for p, segs in iter_dsc_segments():
        for addr, sz, fo, _, _ in segs:
            ov_lo = max(lo, addr)
            ov_hi = min(hi, addr + sz)
            if ov_lo < ov_hi:
                with open(p, 'rb') as f:
                    f.seek(fo + (ov_lo - addr))
                    blob = f.read(ov_hi - ov_lo)
                for m in re.finditer(rb'[ -~]{6,140}', blob):
                    if rx.search(m.group(0)):
                        print(f'  {hex(ov_lo + m.start())}: {m.group(0).decode("ascii")}')

if __name__ == '__main__':
    if sys.argv[2] == '--scan':
        scan_range(int(sys.argv[3], 16), int(sys.argv[4], 16), sys.argv[5])
    else:
        for a in sys.argv[2:]:
            read_dsc_str(int(a, 16))
