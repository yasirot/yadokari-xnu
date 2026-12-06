# viewchurn.py: ydkd-xnu の物理メモリ (ページファイル裏付けの SEC_COMMIT のセクション) を、親で丸ごとビューに置いて
# 触り (ゲストのメモリが埋まった形)、子のプロセスの 4KB の placeholder に 4KB のビューを置いては外す (umap と同じ手順)。
# 1 回の MapViewOfFile3 / UnmapViewOfFile2 の時間が、親が触ったページの量や、置き換えの回数で変わるかを測る。
#   python -I viewchurn.py --mem-mb 4096 --touch-mb 4096 --rounds 20000
import argparse, ctypes, random, subprocess, sys, time
from ctypes import wintypes

ap = argparse.ArgumentParser()
ap.add_argument("--mem-mb", type=int, default=4096)
ap.add_argument("--touch-mb", type=int, default=4096, help="親が触る量 (0 = 触らない)")
ap.add_argument("--rounds", type=int, default=20000)
ap.add_argument("--views", type=int, default=20000, help="子に置いておくビューの数")
ap.add_argument("--exec", action="store_true", help="PAGE_EXECUTE_READ で置く")
a = ap.parse_args()

k = ctypes.WinDLL("kernel32", use_last_error=True)
kb = ctypes.WinDLL("kernelbase", use_last_error=True)
H = wintypes.HANDLE
k.CreateFileMappingW.restype = H
k.CreateFileMappingW.argtypes = [H, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.LPCWSTR]
kb.MapViewOfFile3.restype = ctypes.c_void_p
kb.MapViewOfFile3.argtypes = [H, H, ctypes.c_void_p, ctypes.c_ulonglong, ctypes.c_size_t, wintypes.ULONG, wintypes.ULONG, ctypes.c_void_p, wintypes.ULONG]
kb.UnmapViewOfFile2.restype = wintypes.BOOL
kb.UnmapViewOfFile2.argtypes = [H, ctypes.c_void_p, wintypes.ULONG]
kb.VirtualAlloc2.restype = ctypes.c_void_p
kb.VirtualAlloc2.argtypes = [H, ctypes.c_void_p, ctypes.c_size_t, wintypes.ULONG, wintypes.ULONG, ctypes.c_void_p, wintypes.ULONG]
k.VirtualFreeEx.restype = wintypes.BOOL
k.VirtualFreeEx.argtypes = [H, ctypes.c_void_p, ctypes.c_size_t, wintypes.DWORD]
k.OpenProcess.restype = H
k.GetCurrentProcess.restype = H

MEM_RESERVE = 0x2000; MEM_RESERVE_PLACEHOLDER = 0x40000; MEM_REPLACE_PLACEHOLDER = 0x4000
MEM_RELEASE = 0x8000; MEM_PRESERVE_PLACEHOLDER = 0x2
PAGE_NOACCESS = 1; PAGE_READWRITE = 4; PAGE_EXECUTE_READ = 0x20; PAGE_EXECUTE_READWRITE = 0x40; SEC_COMMIT = 0x8000000
PG = 4096

size = a.mem_mb << 20
sec = k.CreateFileMappingW(H(-1), None, PAGE_EXECUTE_READWRITE | SEC_COMMIT, size >> 32, size & 0xffffffff, None)
assert sec, ctypes.get_last_error()
me = k.GetCurrentProcess()
pm = kb.MapViewOfFile3(sec, me, None, 0, size, 0, PAGE_READWRITE, None, 0)
assert pm, ctypes.get_last_error()
t0 = time.perf_counter()
buf = (ctypes.c_char * 1)
for off in range(0, a.touch_mb << 20, PG):
    ctypes.memset(pm + off, 1, 1)
print(f"親が {a.touch_mb} MB を触った ({time.perf_counter() - t0:.1f} s)", flush=True)

child = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(3600)"])
hp = k.OpenProcess(0x1F0FFF, False, child.pid)
assert hp
# 子に 1 GB の placeholder を作り、4KB ずつに切る
NV = max(a.views, 4096)
region = (NV * PG + 0xffff) & ~0xffff
base = kb.VirtualAlloc2(hp, None, region, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, None, 0)
assert base, ctypes.get_last_error()
for i in range(region // PG - 1):
    if not k.VirtualFreeEx(hp, base + i * PG, PG, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER):
        print("split fail", i, ctypes.get_last_error()); break
prot = PAGE_EXECUTE_READ if a.exec else PAGE_READWRITE
npages = size // PG
slots = [None] * NV
rng = random.Random(1)
t0 = time.perf_counter()
for i in range(a.views):
    v = kb.MapViewOfFile3(sec, hp, base + i * PG, rng.randrange(npages) * PG, PG, MEM_REPLACE_PLACEHOLDER, prot, None, 0)
    assert v == base + i * PG, ctypes.get_last_error()
    slots[i] = v
print(f"子に {a.views} 個のビュー ({(time.perf_counter() - t0) / max(a.views, 1) * 1e6:.1f} µs/個)", flush=True)
# 置いてあるビューを外して別の物理ページで置き直す (umap が既にビューのある所に置くときの手順)
tm = tu = 0.0
worst = 0.0
step = max(a.rounds // 10, 1)
cm = cu = 0.0
for r in range(a.rounds):
    i = rng.randrange(a.views)
    va = base + i * PG
    t1 = time.perf_counter()
    ok = kb.UnmapViewOfFile2(hp, va, MEM_PRESERVE_PLACEHOLDER)
    t2 = time.perf_counter()
    v = kb.MapViewOfFile3(sec, hp, va, rng.randrange(npages) * PG, PG, MEM_REPLACE_PLACEHOLDER, prot, None, 0)
    t3 = time.perf_counter()
    assert ok and v == va, ctypes.get_last_error()
    cu += t2 - t1; cm += t3 - t2
    worst = max(worst, t3 - t2)
    if (r + 1) % step == 0:
        print(f"  {r + 1:6d}: unmap {cu / step * 1e6:7.1f} µs  map {cm / step * 1e6:7.1f} µs  (最悪 map {worst * 1e6:.0f} µs)", flush=True)
        cu = cm = 0.0; worst = 0.0
child.kill()
