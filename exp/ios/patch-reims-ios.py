#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Patch a copy of reims-graphics.bundle for iOS 27.3.1 (PLATFORM_IOS + iOS dylib paths + CodeDirectory page0 re-hash + shallow bundle layout).

Usage:
    python -I exp/ios/patch-reims-ios.py <source reims-graphics.bundle> <iOS folder>/arm64/reims-graphics.bundle
The destination is replaced.
"""
import os, shutil, struct, sys, hashlib

DYLIB_REWRITES = {
    b'/System/Library/Frameworks/Metal.framework/Versions/A/Metal':
        b'/System/Library/Frameworks/Metal.framework/Metal',
    b'/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation':
        b'/System/Library/Frameworks/Foundation.framework/Foundation',
    b'/System/Library/Frameworks/IOSurface.framework/Versions/A/IOSurface':
        b'/System/Library/Frameworks/IOSurface.framework/IOSurface',
    b'/System/Library/PrivateFrameworks/IOGPU.framework/Versions/A/IOGPU':
        b'/System/Library/PrivateFrameworks/IOGPU.framework/IOGPU',
    b'/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation':
        b'/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation',
}

def patch_macho_slice(buf: bytearray, off: int, sz: int, idx: int):
    ncmds = struct.unpack_from('<I', buf, off + 16)[0]
    o = off + 32
    cs_off = cs_sz = 0
    symoff = nsyms = stroff = 0
    for _ in range(ncmds):
        cmd, csz = struct.unpack_from('<II', buf, o)
        if cmd == 0x02:  # LC_SYMTAB
            symoff, nsyms, stroff, _ = struct.unpack_from('<IIII', buf, o + 8)
        elif cmd == 0x32:  # LC_BUILD_VERSION
            plat, minos, sdk, ntools = struct.unpack_from('<IIII', buf, o + 8)
            # platform=2 (PLATFORM_IOS), minos=17.0.0, sdk=27.0.0
            struct.pack_into('<III', buf, o + 8, 2, 0x00110000, 0x001b0000)
            print(f'  slice {idx}: LC_BUILD_VERSION platform {plat} -> 2 (iOS)')
        elif cmd in (0x0c, 0x0d, 0x18, 0x1f):
            str_off = struct.unpack_from('<I', buf, o + 8)[0]
            s_start = o + str_off
            s_end = o + csz
            cur = bytes(buf[s_start:s_end]).split(b'\x00', 1)[0]
            if cur in DYLIB_REWRITES:
                new = DYLIB_REWRITES[cur]
                assert len(new) <= len(cur), f'{new} longer than {cur}'
                buf[s_start:s_end] = new + b'\x00' * (s_end - s_start - len(new))
                print(f'  slice {idx}: dylib {cur.decode()} -> {new.decode()}')
        elif cmd == 0x1d:  # LC_CODE_SIGNATURE
            cs_off, cs_sz = struct.unpack_from('<II', buf, o + 8)
        o += csz

    # Patch -[RgfxMetalDevice featureProfile] to return 10 (Apple9/M3 profile) instead of macOS x86 10002.
    # iOS Metal.framework's -[_MTLDevice initLimits] has no limits table for 10002 and aborts on maxColorAttachments == 0.
    patched_fp = False
    if nsyms:
        for j in range(nsyms):
            strx, typ, sect, desc, val = struct.unpack_from('<IBBHQ', buf, off + symoff + j * 16)
            end = buf.find(b'\x00', off + stroff + strx)
            if buf[off + stroff + strx:end] == b'-[RgfxMetalDevice featureProfile]':
                # mov x0, #10 (0xd2800140); ret (0xd65f03c0)
                struct.pack_into('<II', buf, off + val, 0xd2800140, 0xd65f03c0)
                print(f'  slice {idx}: patched -[RgfxMetalDevice featureProfile] at {val:#x} -> return 10')
                patched_fp = True
                break
    assert patched_fp, f'slice {idx}: -[RgfxMetalDevice featureProfile] not found!'

    if cs_off:
        sb_base = off + cs_off
        smagic, slen, scnt = struct.unpack_from('>III', buf, sb_base)
        assert smagic == 0xfade0cc0
        for j in range(scnt):
            btype, boff = struct.unpack_from('>II', buf, sb_base + 12 + j * 8)
            bm, bl = struct.unpack_from('>II', buf, sb_base + boff)
            if bm == 0xfade0c02:  # CodeDirectory
                ver, fl, h_off, id_off, nspec, ncode, clen, hsz, htype, plat, psh = struct.unpack_from(
                    '>IIIIIIIBBBB', buf, sb_base + boff + 8)
                pgsz = 1 << psh
                assert hsz == 32 and htype == 2
                h0_pos = sb_base + boff + h_off
                rehashed = 0
                for p in range(ncode):
                    p_start = off + p * pgsz
                    p_end = min(off + clen, p_start + pgsz)
                    calc = hashlib.sha256(buf[p_start:p_end]).digest()
                    pos = h0_pos + p * 32
                    if bytes(buf[pos:pos + 32]) != calc:
                        buf[pos:pos + 32] = calc
                        rehashed += 1
                print(f'  slice {idx}: CodeDirectory re-hashed {rehashed} page(s), all {ncode} pages verified OK')

def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src, dst = map(os.path.abspath, sys.argv[1:])
    if os.path.basename(dst) != 'reims-graphics.bundle' or src == dst or not os.path.isdir(src):
        sys.exit('source or destination is not a separate reims-graphics.bundle')
    if os.path.exists(dst):
        shutil.rmtree(dst)
    shutil.copytree(src, dst)

    bin_path = os.path.join(dst, 'Contents', 'MacOS', 'reims-graphics')
    with open(bin_path, 'rb') as f:
        buf = bytearray(f.read())

    magic, nfat = struct.unpack_from('>II', buf, 0)
    assert magic == 0xcafebabe, f'unexpected magic {magic:#x}'
    for i in range(nfat):
        ct, cs, off, sz, al = struct.unpack_from('>IIIII', buf, 8 + i * 20)
        patch_macho_slice(buf, off, sz, i)

    # Write patched binary to BOTH macOS deep path and iOS shallow path
    with open(bin_path, 'wb') as f:
        f.write(buf)
    shallow_bin = os.path.join(dst, 'reims-graphics')
    with open(shallow_bin, 'wb') as f:
        f.write(buf)

    # Create iOS shallow Info.plist with iPhoneOS in CFBundleSupportedPlatforms
    plist_src = os.path.join(dst, 'Contents', 'Info.plist')
    with open(plist_src, 'r', encoding='utf-8') as f:
        plist = f.read()
    ios_plist = plist.replace(
        '<string>MacOSX</string>',
        '<string>iPhoneOS</string>\n\t\t<string>MacOSX</string>'
    )
    with open(os.path.join(dst, 'Info.plist'), 'w', encoding='utf-8') as f:
        f.write(ios_plist)
    with open(plist_src, 'w', encoding='utf-8') as f:
        f.write(ios_plist)

    print(f'Patched iOS bundle written to {dst}')

if __name__ == '__main__':
    main()
