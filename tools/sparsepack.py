#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 疎なディスクのイメージ (target.img など。見かけ 80 GB、実際 20 GB 余り) を、0 でない所だけ詰めたファイルにする / 戻す。
# SCP や HTTP は疎なファイルを知らず、穴の 0 も全部送って受け手で全部書くので、送る前に詰め、受け手で疎なファイルに戻す。
#   python -I tools/sparsepack.py pack   <イメージ> <詰めたファイル>     (- なら標準出力)
#   python -I tools/sparsepack.py unpack <詰めたファイル> <イメージ> [--replace]
#                                       (- なら標準入力。イメージは新しく作る。NTFS なら疎に。--replace で既にあるものを .old に)
# SSH の上に流す時 (tools/transfer.ps1): pack <イメージ> - | ssh <相手> "python -I <リポジトリ>/tools/sparsepack.py unpack - <イメージ>"
#   python -I tools/sparsepack.py verify <詰めたファイル>                (中身の検査の値だけ確かめる)
# 形: 頭 'YDKSP1\0\0' + 見かけの大きさ (u64) + 単位 (u32)、続けて (位置 u64、長さ u32、中身) の並び、終わりの印
# (位置 0xffff...、長さ 0)、最後に位置と中身の BLAKE2b-128。圧縮はしない (読みの遅い HDD が詰まり所で、0 を飛ばすだけで足りる)
import hashlib, os, struct, sys

MAGIC = b'YDKSP1\0\0'
UNIT = 1 << 16       # 0 を飛ばす単位 (NTFS の疎なファイルの割り当ての単位と同じ 64KB)
BIG = 1 << 22        # 読む単位
END = 0xffffffffffffffff


def out_stream(path):
    return sys.stdout.buffer if path == '-' else open(path, 'wb')


def in_stream(path):
    return sys.stdin.buffer if path == '-' else open(path, 'rb')


def pack(src, dst):
    size = os.path.getsize(src)
    h = hashlib.blake2b(digest_size=16)
    zero_big, zero_unit = bytes(BIG), bytes(UNIT)
    data = 0
    with open(src, 'rb', buffering=0) as f, out_stream(dst) as g:
        g.write(MAGIC + struct.pack('<QI', size, UNIT))
        off = 0
        while off < size:
            b = f.read(BIG)
            if not b:
                break
            if b != zero_big[:len(b)]:
                # 0 でない単位の並びごとに 1 つの記録にする
                i, n = 0, len(b)
                while i < n:
                    j = i
                    while j < n and b[j:j + UNIT] != zero_unit[:min(UNIT, n - j)]:
                        j += UNIT
                    if j > i:
                        j = min(j, n)
                        rec = struct.pack('<QI', off + i, j - i)
                        g.write(rec)
                        g.write(b[i:j])
                        h.update(rec)
                        h.update(b[i:j])
                        data += j - i
                    i = j + UNIT if j < n else n
            off += len(b)
            if off % (1 << 32) < BIG:
                print(f'pack: {off >> 30} / {size >> 30} GiB、中身 {data >> 20} MiB', file=sys.stderr, flush=True)
        g.write(struct.pack('<QI', END, 0))
        g.write(h.digest())
    print(f'pack: 見かけ {size >> 20} MiB、中身 {data >> 20} MiB', file=sys.stderr)


def set_sparse(f):
    """Windows の NTFS: 疎なファイルの印を付ける (付けないと、飛ばした所も 0 で割り当てられる)"""
    if os.name != 'nt':
        return True
    import ctypes, msvcrt
    from ctypes import wintypes
    FSCTL_SET_SPARSE = 0x000900C4
    k = ctypes.WinDLL('kernel32', use_last_error=True)
    k.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD, wintypes.LPVOID,
                                  wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
    got = wintypes.DWORD(0)
    return bool(k.DeviceIoControl(msvcrt.get_osfhandle(f.fileno()), FSCTL_SET_SPARSE, None, 0, None, 0,
                                  ctypes.byref(got), None))


def read_exact(f, n):
    b = f.read(n)
    while len(b) < n:
        more = f.read(n - len(b))
        if not more:
            raise SystemExit('詰めたファイルが途中で切れている')
        b += more
    return b


def unpack(src, dst, verify_only=False, replace=False):
    h = hashlib.blake2b(digest_size=16)
    with in_stream(src) as f:
        head = read_exact(f, 20)
        if head[:8] != MAGIC:
            raise SystemExit('詰めたファイルではない')
        size, unit = struct.unpack('<QI', head[8:])
        g = None
        if not verify_only:
            if os.path.exists(dst):
                if not replace:
                    raise SystemExit(f'{dst} が既にある (上書きしない。--replace で {dst}.old にずらす)')
                os.replace(dst, dst + '.old')
                print(f'{dst} を {dst}.old にずらした', file=sys.stderr)
            os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
            g = open(dst, 'wb')
            if not set_sparse(g):
                print('注意: 疎なファイルにできない (NTFS でない?)。見かけの大きさ全部を使う', file=sys.stderr)
            g.truncate(size)
        data = 0
        while True:
            rec = read_exact(f, 12)
            off, n = struct.unpack('<QI', rec)
            if off == END:
                break
            b = read_exact(f, n)
            h.update(rec)
            h.update(b)
            if g:
                g.seek(off)
                g.write(b)
            data += n
        want = read_exact(f, 16)
        if g:
            g.close()
    if h.digest() != want:
        if not verify_only:
            os.replace(dst, dst + '.bad')
        raise SystemExit('検査の値が合わない (送る途中で壊れた)。' + ('' if verify_only else f'{dst}.bad に置いた'))
    print(f'{"verify" if verify_only else "unpack"}: 見かけ {size >> 20} MiB、中身 {data >> 20} MiB、検査の値は合った',
          file=sys.stderr)


def main():
    a = sys.argv[1:]
    if len(a) == 3 and a[0] == 'pack':
        pack(a[1], a[2])
    elif len(a) in (3, 4) and a[0] == 'unpack' and (len(a) == 3 or a[3] == '--replace'):
        unpack(a[1], a[2], replace=len(a) == 4)
    elif len(a) == 2 and a[0] == 'verify':
        unpack(a[1], None, verify_only=True)
    else:
        raise SystemExit(__doc__ or 'pack|unpack|verify')


if __name__ == '__main__':
    main()
