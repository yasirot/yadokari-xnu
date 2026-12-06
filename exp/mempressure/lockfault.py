# lockfault.py: 子のプロセスのスレッドがファイルのビュー (D: の大きいファイル) を読んでハードフォルトを起こしている間に、
# 親が子へ 4KB のビュー (ページファイル裏付けのセクション) を置いては外すと、MapViewOfFile3 が遅くなるかを測る。
#   python -I lockfault.py <大きいファイル> [--rounds N] [--idle]
import argparse, ctypes, random, subprocess, sys, time
from ctypes import wintypes

ap = argparse.ArgumentParser()
ap.add_argument("file")
ap.add_argument("--rounds", type=int, default=3000)
ap.add_argument("--idle", action="store_true", help="子はファイルを読まない (比べ)")
ap.add_argument("--threads", type=int, default=1)
a = ap.parse_args()

CHILD = r'''
import mmap, sys, threading, random, time
f = open(sys.argv[1], "rb"); mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
n = len(mm)
def run(seed):
    r = random.Random(seed)
    while True:
        o = r.randrange(n // 4096) * 4096
        mm[o]
for i in range(int(sys.argv[2])):
    threading.Thread(target=run, args=(i,), daemon=True).start()
time.sleep(3600)
'''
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
k.VirtualQueryEx.restype = ctypes.c_size_t
k.VirtualQueryEx.argtypes = [H, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t]
k.OpenProcess.restype = H
MEM_RESERVE = 0x2000; MEM_RESERVE_PLACEHOLDER = 0x40000; MEM_REPLACE_PLACEHOLDER = 0x4000
MEM_RELEASE = 0x8000; MEM_PRESERVE_PLACEHOLDER = 0x2
PAGE_NOACCESS = 1; PAGE_READWRITE = 4; PAGE_EXECUTE_READWRITE = 0x40; SEC_COMMIT = 0x8000000
PG = 4096
size = 256 << 20
sec = k.CreateFileMappingW(H(-1), None, PAGE_EXECUTE_READWRITE | SEC_COMMIT, 0, size, None)
assert sec
if a.idle:
    child = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(3600)"])
else:
    child = subprocess.Popen([sys.executable, "-I", "-c", CHILD, a.file, str(a.threads)])
time.sleep(2)
hp = k.OpenProcess(0x1F0FFF, False, child.pid)
NV = 1024
base = kb.VirtualAlloc2(hp, None, NV * PG, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, None, 0)
assert base
for i in range(NV - 1):
    assert k.VirtualFreeEx(hp, base + i * PG, PG, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)
for i in range(NV):
    assert kb.MapViewOfFile3(sec, hp, base + i * PG, i * PG, PG, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, None, 0) == base + i * PG
rng = random.Random(1)
mbi = (ctypes.c_byte * 48)()
tq = tm = tu = 0.0
step = a.rounds // 6
worst = 0.0
for r in range(a.rounds):
    va = base + rng.randrange(NV) * PG
    t0 = time.perf_counter()
    k.VirtualQueryEx(hp, va, mbi, 48)
    t1 = time.perf_counter()
    assert kb.UnmapViewOfFile2(hp, va, MEM_PRESERVE_PLACEHOLDER)
    t2 = time.perf_counter()
    assert kb.MapViewOfFile3(sec, hp, va, rng.randrange(size // PG) * PG, PG, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, None, 0) == va
    t3 = time.perf_counter()
    tq += t1 - t0; tu += t2 - t1; tm += t3 - t2; worst = max(worst, t3 - t1)
    if (r + 1) % step == 0:
        print(f"  {r + 1:5d}: query {tq / step * 1e6:7.1f} µs  unmap {tu / step * 1e6:8.1f} µs  map {tm / step * 1e6:8.1f} µs  (最悪 unmap+map {worst * 1e3:.1f} ms)", flush=True)
        tq = tm = tu = 0.0; worst = 0.0
child.kill()
