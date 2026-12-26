#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""疎なファイル (ディスクのイメージ) を、割り当てのある所だけ写す。先は必ず新しいファイル (あれば断る)。
  python tools/sparsecp.py <元> <先> [--verify]
--verify: 写した後に、割り当てのある所を元と先の両方から読み直して比べる。
macOS を止めてから使う (元は、書く人のいない形で開く。動いていれば開けずに終わる)。"""
import ctypes, ctypes.wintypes as w, hashlib, msvcrt, os, struct, sys, time

k = ctypes.WinDLL('kernel32', use_last_error=True)
k.CreateFileW.restype = w.HANDLE
k.CreateFileW.argtypes = [w.LPCWSTR, w.DWORD, w.DWORD, w.LPVOID, w.DWORD, w.DWORD, w.HANDLE]
k.DeviceIoControl.argtypes = [w.HANDLE, w.DWORD, w.LPVOID, w.DWORD, w.LPVOID, w.DWORD, ctypes.POINTER(w.DWORD), w.LPVOID]
FSCTL_SET_SPARSE, FSCTL_QUERY_ALLOCATED_RANGES = 0x900C4, 0x940CF
STEP = 8 << 20


def ioctl(h, code, inp, outlen):
    out = ctypes.create_string_buffer(outlen) if outlen else None
    n = w.DWORD(0)
    ok = k.DeviceIoControl(h, code, inp, len(inp) if inp else 0, out, outlen, ctypes.byref(n), None)
    e = 0 if ok else ctypes.get_last_error()
    if e not in (0, 234):  # 234 = ERROR_MORE_DATA
        raise ctypes.WinError(e)
    return (out.raw[:n.value] if out else b''), e == 234


def ranges(h, size):
    r, at = [], 0
    while at < size:
        raw, more = ioctl(h, FSCTL_QUERY_ALLOCATED_RANGES, struct.pack('<qq', at, size - at), 16 * 4096)
        got = [struct.unpack_from('<qq', raw, i) for i in range(0, len(raw), 16)]
        r += [(o, min(n, size - o)) for o, n in got]
        if not more or not got:
            break
        at = got[-1][0] + got[-1][1]
    return r


def digest(f, rs):
    m = hashlib.blake2b()
    for o, n in rs:
        f.seek(o)
        while n:
            b = f.read(min(n, STEP))
            if not b:
                raise OSError('短い読み')
            m.update(b)
            n -= len(b)
    return m.hexdigest()


def main():
    src, dst = sys.argv[1:3]
    if os.path.exists(dst):
        sys.exit(f'{dst} がもうある')
    # GENERIC_READ、FILE_SHARE_READ だけ: 書いている人がいれば開けない
    h = k.CreateFileW(src, 0x80000000, 1, None, 3, 0x08000000, None)
    if h in (None, w.HANDLE(-1).value):
        raise ctypes.WinError(ctypes.get_last_error())
    s = os.fdopen(msvcrt.open_osfhandle(h, os.O_RDONLY | os.O_BINARY), 'rb', buffering=0)
    size = os.fstat(s.fileno()).st_size
    rs = ranges(h, size)
    total = sum(n for _, n in rs)
    print(f'{size >> 30} GB のうち {total / 2**30:.1f} GB、{len(rs)} か所', flush=True)
    t0, done, last = time.time(), 0, 0
    with open(dst, 'xb', buffering=0) as d:
        ioctl(msvcrt.get_osfhandle(d.fileno()), FSCTL_SET_SPARSE, None, 0)
        # d.truncate は使わない (Windows の _chsize_s は、伸ばす分に 0 を書いて回る)
        dh = msvcrt.get_osfhandle(d.fileno())
        if not k.SetFilePointerEx(w.HANDLE(dh), ctypes.c_longlong(size), None, 0) or not k.SetEndOfFile(w.HANDLE(dh)):
            raise ctypes.WinError(ctypes.get_last_error())
        m =hashlib.blake2b()
        for o, n in rs:
            s.seek(o)
            d.seek(o)
            while n:
                b = s.read(min(n, STEP))
                if not b:
                    raise OSError('短い読み')
                m.update(b)
                if d.write(b) != len(b):
                    raise OSError('短い書き')
                n -= len(b)
                done += len(b)
                if time.time() - last > 20:
                    last = time.time()
                    print(f'{done / 2**30:.1f} GB {done / 2**20 / (last - t0 + .001):.0f} MB/s', flush=True)
        os.fsync(d.fileno())
    print(f'写した {time.time() - t0:.0f} 秒 {m.hexdigest()[:16]}', flush=True)
    if '--verify' in sys.argv[3:]:
        with open(dst, 'rb', buffering=0) as d:
            if digest(d, rs) != m.hexdigest():
                sys.exit('先の中身が違う')
        print('確かめた', flush=True)


main()
