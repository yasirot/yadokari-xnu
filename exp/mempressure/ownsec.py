# ownsec.py: 裏の System のスレッドが走っている間に、(a) 親が触った自前のセクション (1 MB) の 4KB を子に置いて外す、
# (b) 触らない自前のセクション、(c) 自分の private のページを確保して触って放す、の 10 ms を超えた回数を比べる
import ctypes, subprocess, sys, time, random
from ctypes import wintypes
k = ctypes.WinDLL("kernel32", use_last_error=True); kb = ctypes.WinDLL("kernelbase", use_last_error=True)
H = wintypes.HANDLE
k.CreateFileMappingW.restype = H
k.CreateFileMappingW.argtypes = [H, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.LPCWSTR]
kb.MapViewOfFile3.restype = ctypes.c_void_p
kb.MapViewOfFile3.argtypes = [H, H, ctypes.c_void_p, ctypes.c_ulonglong, ctypes.c_size_t, wintypes.ULONG, wintypes.ULONG, ctypes.c_void_p, wintypes.ULONG]
kb.UnmapViewOfFile2.argtypes = [H, ctypes.c_void_p, wintypes.ULONG]
kb.VirtualAlloc2.restype = ctypes.c_void_p
kb.VirtualAlloc2.argtypes = [H, ctypes.c_void_p, ctypes.c_size_t, wintypes.ULONG, wintypes.ULONG, ctypes.c_void_p, wintypes.ULONG]
k.VirtualFreeEx.argtypes = [H, ctypes.c_void_p, ctypes.c_size_t, wintypes.DWORD]
k.VirtualAlloc.restype = ctypes.c_void_p; k.VirtualAlloc.argtypes = [ctypes.c_void_p, ctypes.c_size_t, wintypes.DWORD, wintypes.DWORD]
k.VirtualFree.argtypes = [ctypes.c_void_p, ctypes.c_size_t, wintypes.DWORD]
k.OpenProcess.restype = H; k.GetCurrentProcess.restype = H
me = k.GetCurrentProcess()
sz = 1 << 20
touched = k.CreateFileMappingW(H(-1), None, 0x40 | 0x8000000, 0, sz, None)
v = kb.MapViewOfFile3(touched, me, None, 0, sz, 0, 0x04, None, 0)
for o in range(0, sz, 4096):
    ctypes.memset(v + o, 1, 1)
untouched = k.CreateFileMappingW(H(-1), None, 0x40 | 0x8000000, 0, sz, None)
ch = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(600)"])
hp = k.OpenProcess(0x1F0FFF, False, ch.pid)
pb = kb.VirtualAlloc2(hp, None, 0x10000, 0x2000 | 0x40000, 1, None, 0)
k.VirtualFreeEx(hp, pb, 4096, 0x8000 | 0x2)
def run(label, fn, secs=6):
    n = st = 0; worst = 0; T = time.perf_counter()
    while time.perf_counter() - T < secs:
        t0 = time.perf_counter(); fn(); d = time.perf_counter() - t0
        n += 1; st += d > 0.01; worst = max(worst, d)
        time.sleep(0.002)
    print(f"{label}: {n} 回、10 ms 超 {st} 回、最悪 {worst*1e3:.1f} ms", flush=True)
r = random.Random(1)
def m(s):
    def f():
        assert kb.MapViewOfFile3(s, hp, pb, r.randrange(256) * 4096, 4096, 0x4000, 0x02, None, 0) == pb
        kb.UnmapViewOfFile2(hp, pb, 2)
    return f
def priv():
    p = k.VirtualAlloc(None, 65536, 0x3000, 4)
    for o in range(0, 65536, 4096):
        ctypes.memset(p + o, 1, 1)
    k.VirtualFree(p, 0, 0x8000)
run("触った自前のセクション", m(touched))
run("触らない自前のセクション", m(untouched))
run("private の確保と触り (16 ページ)", priv)
ch.kill()
