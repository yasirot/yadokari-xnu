# viewmany.py: 1 つのセクション (ページファイル裏付け、SEC_COMMIT) を多くの子のプロセスに 4KB のビューで置き (ゲストの
# ydkproc と同じ形)、ビューの合計が増えるにつれ、別の子への 1 回の置く / 外すが 10 ms を超える割合が変わるかを測る。
#   python -I viewmany.py [--mem-mb 1024] [--children 50] [--views 40000] [--kill]
import argparse, ctypes, random, subprocess, sys, time
from ctypes import wintypes

ap = argparse.ArgumentParser()
ap.add_argument("--mem-mb", type=int, default=1024)
ap.add_argument("--children", type=int, default=50)
ap.add_argument("--views", type=int, default=40000)
ap.add_argument("--kill", action="store_true", help="終わりに子を 1 つずつ殺しながら測る")
ap.add_argument("--sections", type=int, default=1, help="物理メモリを何個のセクションに分けるか")
ap.add_argument("--unmap-first", action="store_true", help="殺す前に子のビューを全部外す")
ap.add_argument("--touch", action="store_true", help="子が自分のビューを読む (ワーキングセットに入れる)")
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
PG = 4096
size = a.mem_mb << 20
per = size // a.sections
secs = []
me = k.GetCurrentProcess()
for i in range(a.sections):
    s = k.CreateFileMappingW(H(-1), None, 0x40 | 0x8000000, 0, per, None)
    assert s, ctypes.get_last_error()
    v = kb.MapViewOfFile3(s, me, None, 0, per, 0, 0x04, None, 0)
    assert v
    for off in range(0, per, PG):
        ctypes.memset(v + off, 1, 1)
    secs.append(s)
npages = size // PG


def sec_off(pg):
    return secs[pg // (per // PG)], (pg % (per // PG)) * PG


TOUCH = r'''
import ctypes, sys, time
base, n = int(sys.argv[1]), int(sys.argv[2])
while True:
    for i in range(n):
        ctypes.c_char.from_address(base + i * 4096).value
    time.sleep(1)
'''
probe_child = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(7200)"])
hprobe = k.OpenProcess(0x1F0FFF, False, probe_child.pid)
pb = kb.VirtualAlloc2(hprobe, None, 0x10000, 0x2000 | 0x40000, 1, None, 0)
assert k.VirtualFreeEx(hprobe, pb, PG, 0x8000 | 0x2)
rng = random.Random(1)


def probe(label, secs_=4):
    n = st = 0; worst = 0.0; T = time.perf_counter()
    while time.perf_counter() - T < secs_:
        s, o = sec_off(rng.randrange(npages))
        t0 = time.perf_counter()
        assert kb.MapViewOfFile3(s, hprobe, pb, o, PG, 0x4000, 0x02, None, 0) == pb
        assert kb.UnmapViewOfFile2(hprobe, pb, 2)
        d = time.perf_counter() - t0
        n += 1; st += d > 0.010; worst = max(worst, d)
        time.sleep(0.002)
    print(f"{label}: {n} 回、10 ms を超えた {st} 回、最悪 {worst * 1e3:.1f} ms", flush=True)


probe("子なし")
kids = []
total = 0
for c in range(a.children):
    ch = subprocess.Popen([sys.executable, "-I", "-c", "import time; time.sleep(7200)"]) if not a.touch else None
    region = (a.views * PG + 0xffff) & ~0xffff
    if a.touch:
        # 子に先に場所を決めさせられないので、親が子の中に置いてから、その番地を読む子を別に起こすことはできない。
        # 代わりに、読む子を起こしてから、そのプロセスに置く (置く前に読むと例外になるので、子は少し待つ)
        ch = subprocess.Popen([sys.executable, "-I", "-c", "import time,sys; time.sleep(2); exec(sys.stdin.read())"],
                              stdin=subprocess.PIPE)
    hp = k.OpenProcess(0x1F0FFF, False, ch.pid)
    base = kb.VirtualAlloc2(hp, None, region, 0x2000 | 0x40000, 1, None, 0)
    assert base, ctypes.get_last_error()
    for i in range(region // PG - 1):
        k.VirtualFreeEx(hp, base + i * PG, PG, 0x8000 | 0x2)
    for i in range(region // PG):
        s, o = sec_off(rng.randrange(npages))
        assert kb.MapViewOfFile3(s, hp, base + i * PG, o, PG, 0x4000, 0x04, None, 0) == base + i * PG, ctypes.get_last_error()
    if a.touch:
        ch.stdin.write((TOUCH.replace("sys.argv[1]", str(base)).replace("sys.argv[2]", str(region // PG))).encode())
        ch.stdin.close()
    kids.append((ch, hp, base, region // PG))
    total += region // PG
    if (c + 1) % max(a.children // 5, 1) == 0:
        probe(f"子 {c + 1} 個、ビュー {total}")
if a.kill:
    for i, (ch, hp, base, nv) in enumerate(kids):
        if a.unmap_first:
            t0 = time.perf_counter()
            for j in range(nv):
                kb.UnmapViewOfFile2(hp, base + j * PG, 0)
            print(f"  子 {i + 1} のビュー {nv} 個を外した ({time.perf_counter() - t0:.1f} s)", flush=True)
        ch.kill()
        if i % 10 == 0:
            probe(f"子を {i + 1} 個殺した", 2)
for ch, hp, base, nv in kids:
    ch.kill()
probe_child.kill()
