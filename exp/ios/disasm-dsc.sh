#!/bin/bash
# SPDX-License-Identifier: MIT
# Usage: disasm-dsc.sh <arm64 folder> <address>
set -euo pipefail
python3 - "$1" "$2" <<'PY'
import sys, glob, os, struct, subprocess
va = int(sys.argv[2], 16)
for path in sorted(glob.glob(os.path.join(glob.escape(sys.argv[1]), 'dyld_shared_cache_arm64e*'))):
    if path.endswith('.symbols') or path.endswith('.map'): continue
    with open(path, 'rb') as f:
        hdr = f.read(512)
        if not hdr.startswith(b'dyld_v1'): continue
        mo, mc = struct.unpack_from('<II', hdr, 16)
        f.seek(mo)
        for _ in range(mc):
            addr, sz, fo, _, _ = struct.unpack('<QQQII', f.read(32))
            if addr <= va < addr + sz:
                print('Found in', path, hex(addr))
                s_va = va - 0x80
                f.seek(fo + (s_va - addr))
                raw = f.read(0x200)
                inp = '\n'.join(f'0x{raw[i]:02x} 0x{raw[i+1]:02x} 0x{raw[i+2]:02x} 0x{raw[i+3]:02x}' for i in range(0, len(raw), 4))
                p = subprocess.run(['/usr/lib/llvm-21/bin/llvm-mc', '-disassemble', '-triple=arm64e-apple-darwin'], input=inp, text=True, capture_output=True)
                for idx, l in enumerate([x for x in p.stdout.splitlines() if x.strip()]):
                    mark = ' <<<' if s_va + idx*4 == va else ''
                    print(f'{s_va + idx*4:09x}: {l}{mark}')
                sys.exit(0)
print('VA not found')
PY
