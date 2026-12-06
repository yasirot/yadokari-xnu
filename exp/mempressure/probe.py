# probe.py <pid> [rounds]: 動いている ydkproc (自分の再現のゲストのもの) の VAD の数を数え、そのプロセスへ自前の小さい
# セクションの 4KB のビューを置いては外す時間を測る (ydkd-xnu の umap と同じ呼び方。置く所は MEM_TOP_DOWN の placeholder)
import ctypes, sys, time
from ctypes import wintypes
pid = int(sys.argv[1]); rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 300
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


class MBI(ctypes.Structure):
    _fields_ = [("BaseAddress", ctypes.c_void_p), ("AllocationBase", ctypes.c_void_p), ("AllocationProtect", wintypes.DWORD),
                ("PartitionId", wintypes.WORD), ("RegionSize", ctypes.c_size_t), ("State", wintypes.DWORD),
                ("Protect", wintypes.DWORD), ("Type", wintypes.DWORD)]


k.VirtualQueryEx.restype = ctypes.c_size_t
k.VirtualQueryEx.argtypes = [H, ctypes.c_void_p, ctypes.POINTER(MBI), ctypes.c_size_t]
hp = k.OpenProcess(0x1F0FFF, False, pid)
assert hp, ctypes.get_last_error()
if "--count" in sys.argv:
    a = 0x10000; n = {}; m = MBI()
    t0 = time.perf_counter()
    while a < 0x7FFFFFFF0000 and k.VirtualQueryEx(hp, a, ctypes.byref(m), ctypes.sizeof(m)):
        key = (m.State, m.Type, m.RegionSize == 4096)
        n[key] = n.get(key, 0) + 1
        a = (m.BaseAddress or 0) + m.RegionSize
    print("regions:", sum(n.values()), f"({time.perf_counter() - t0:.2f} s)")
    for key, v in sorted(n.items(), key=lambda x: -x[1])[:8]:
        print("  state %#x type %#x 4KB=%s: %d" % (key[0], key[1], key[2], v))
sec = k.CreateFileMappingW(H(-1), None, 0x40 | 0x8000000, 0, 1 << 20, None)
base = kb.VirtualAlloc2(hp, None, 0x10000, 0x2000 | 0x40000 | 0x100000, 1, None, 0)
assert base, ctypes.get_last_error()
assert k.VirtualFreeEx(hp, base, 0x1000, 0x8000 | 0x2)
ts = []
for r in range(rounds):
    t0 = time.perf_counter()
    v = kb.MapViewOfFile3(sec, hp, base, (r % 256) * 4096, 4096, 0x4000, 0x04, None, 0)
    t1 = time.perf_counter()
    assert v == base, ctypes.get_last_error()
    assert kb.UnmapViewOfFile2(hp, base, 2)
    t2 = time.perf_counter()
    ts.append((t1 - t0, t2 - t1))
ts.sort()
mm = sorted(x[0] for x in ts); uu = sorted(x[1] for x in ts)
print(f"pid {pid}: map 中央 {mm[len(mm)//2]*1e6:.0f} µs 平均 {sum(mm)/len(mm)*1e6:.0f} µs 最悪 {mm[-1]*1e3:.1f} ms | "
      f"unmap 中央 {uu[len(uu)//2]*1e6:.0f} µs 平均 {sum(uu)/len(uu)*1e6:.0f} µs 最悪 {uu[-1]*1e3:.1f} ms")
k.VirtualFreeEx(hp, base, 0, 0x8000)
