# dupsec.py <ydkd-xnu の pid> <置く先の pid> [rounds] [--off-random] [--touch]
# 再現のゲストの ydkd-xnu から物理メモリのセクション (いちばん大きい Section) の handle を写し、置く先のプロセスへ
# 4KB のビューを置いては外す時間を測る。自前の小さいセクションとの違いで、遅さがセクション側にあるかを見る
import ctypes, random, sys, time
from ctypes import wintypes
src = int(sys.argv[1]); dst = int(sys.argv[2]); rounds = int(sys.argv[3]) if len(sys.argv) > 3 and sys.argv[3].isdigit() else 300
PROT = int(sys.argv[4], 16) if len(sys.argv) > 4 and sys.argv[4].startswith("0x") else 0x02
k = ctypes.WinDLL("kernel32", use_last_error=True)
kb = ctypes.WinDLL("kernelbase", use_last_error=True)
nt = ctypes.WinDLL("ntdll")
H = wintypes.HANDLE
k.OpenProcess.restype = H
k.GetCurrentProcess.restype = H
k.DuplicateHandle.argtypes = [H, H, H, ctypes.POINTER(H), wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
nt.NtQueryInformationProcess.argtypes = [H, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong)]
nt.NtQueryObject.argtypes = [H, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong)]
nt.NtQuerySection.argtypes = [H, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
kb.MapViewOfFile3.restype = ctypes.c_void_p
kb.MapViewOfFile3.argtypes = [H, H, ctypes.c_void_p, ctypes.c_ulonglong, ctypes.c_size_t, wintypes.ULONG, wintypes.ULONG, ctypes.c_void_p, wintypes.ULONG]
kb.UnmapViewOfFile2.restype = wintypes.BOOL
kb.UnmapViewOfFile2.argtypes = [H, ctypes.c_void_p, wintypes.ULONG]
kb.VirtualAlloc2.restype = ctypes.c_void_p
kb.VirtualAlloc2.argtypes = [H, ctypes.c_void_p, ctypes.c_size_t, wintypes.ULONG, wintypes.ULONG, ctypes.c_void_p, wintypes.ULONG]
k.VirtualFreeEx.restype = wintypes.BOOL
k.VirtualFreeEx.argtypes = [H, ctypes.c_void_p, ctypes.c_size_t, wintypes.DWORD]
k.CreateFileMappingW.restype = H
k.CreateFileMappingW.argtypes = [H, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.LPCWSTR]

hs = k.OpenProcess(0x0040 | 0x0400, False, src)  # DUP_HANDLE | QUERY_INFORMATION
assert hs, ctypes.get_last_error()
buf = ctypes.create_string_buffer(1 << 20); rl = ctypes.c_ulong(0)
st = nt.NtQueryInformationProcess(hs, 51, buf, len(buf), ctypes.byref(rl))
assert st == 0, hex(st & 0xffffffff)
n = ctypes.c_size_t.from_buffer(buf, 0).value
best = None
me = k.GetCurrentProcess()
for i in range(n):
    off = 16 + i * 40  # PROCESS_HANDLE_TABLE_ENTRY_INFO: HandleValue, HandleCount, PointerCount, GrantedAccess, ObjectTypeIndex, HandleAttributes, Reserved
    hv = ctypes.c_void_p.from_buffer(buf, off).value
    d = H()
    if not k.DuplicateHandle(hs, H(hv), me, ctypes.byref(d), 0, False, 2):
        continue
    tb = ctypes.create_string_buffer(1024)
    if nt.NtQueryObject(d, 2, tb, 1024, None) != 0:
        continue
    ln = ctypes.c_ushort.from_buffer(tb, 0).value
    name = ctypes.wstring_at(ctypes.c_void_p.from_buffer(tb, 8).value, ln // 2)
    if name != "Section":
        k.CloseHandle(d); continue
    sb = (ctypes.c_byte * 24)()
    if nt.NtQuerySection(d, 0, sb, 24, None) != 0:
        continue
    size = ctypes.c_longlong.from_buffer(sb, 16).value
    if best is None or size > best[1]:
        best = (d, size)
sec, size = best
print(f"section {size >> 20} MB")
hp = k.OpenProcess(0x1F0FFF, False, dst)
assert hp
base = kb.VirtualAlloc2(hp, None, 0x10000, 0x2000 | 0x40000 | 0x100000, 1, None, 0)
assert base, ctypes.get_last_error()
assert k.VirtualFreeEx(hp, base, 0x1000, 0x8000 | 0x2)
own = k.CreateFileMappingW(H(-1), None, 0x40 | 0x8000000, 0, 1 << 20, None)
rng = random.Random(1)
if "--loop" in sys.argv:
    # 長く低い頻度で: 50 ms ごとに 1 回置いて外し、1 秒ごとに「回数、10 ms を超えた回数、最悪 ms」を書く
    outp = sys.argv[sys.argv.index("--loop") + 1]
    lf = open(outp, "a")
    while True:
        T = time.time(); n = 0; st = 0; worst = 0.0
        while time.time() - T < 1.0:
            o = rng.randrange(size // 4096) * 4096
            t0 = time.perf_counter(); v = kb.MapViewOfFile3(sec, hp, base, o, 4096, 0x4000, PROT, None, 0)
            if v != base:
                lf.write("map failed\n"); lf.flush(); sys.exit(1)
            kb.UnmapViewOfFile2(hp, base, 2); d = time.perf_counter() - t0
            n += 1; st += d > 0.010; worst = max(worst, d)
            time.sleep(0.05)
        lf.write(f"{time.strftime('%H:%M:%S')}\t{n}\t{st}\t{worst * 1e3:.1f}\n"); lf.flush()
if "--timeline" in sys.argv:
    T0 = time.perf_counter(); slow = []; n = 0
    while time.perf_counter() - T0 < 15:
        o = rng.randrange(size // 4096) * 4096
        t0 = time.perf_counter(); v = kb.MapViewOfFile3(sec, hp, base, o, 4096, 0x4000, PROT, None, 0); t1 = time.perf_counter()
        kb.UnmapViewOfFile2(hp, base, 2); t2 = time.perf_counter(); n += 1
        if t2 - t0 > 0.001:
            slow.append((t0 - T0, (t1 - t0) * 1e3, (t2 - t1) * 1e3))
    print(f"{n} 回、1 ms を超えた {len(slow)} 回")
    for x in slow:
        print("  t=%.3f map %.1f ms unmap %.1f ms" % x)
    sys.exit(0)
for label, s, span in (("ゲストの物理メモリ", sec, size), ("自前の 1MB", own, 1 << 20), ("ゲストの物理メモリ", sec, size)):
    mm = []; uu = []
    for r in range(rounds):
        o = rng.randrange(span // 4096) * 4096
        t0 = time.perf_counter()
        v = kb.MapViewOfFile3(s, hp, base, o, 4096, 0x4000, PROT, None, 0)
        t1 = time.perf_counter()
        assert v == base, ctypes.get_last_error()
        if "--touch" in sys.argv:
            ctypes.windll.kernel32.ReadProcessMemory(hp, ctypes.c_void_p(base), ctypes.create_string_buffer(8), 8, None)
        t2 = time.perf_counter()
        assert kb.UnmapViewOfFile2(hp, base, 2)
        t3 = time.perf_counter()
        mm.append(t1 - t0); uu.append(t3 - t2)
    mm.sort(); uu.sort()
    print(f"{label}: map 中央 {mm[len(mm)//2]*1e6:.0f} µs 平均 {sum(mm)/len(mm)*1e6:.0f} µs 最悪 {mm[-1]*1e3:.1f} ms | "
          f"unmap 中央 {uu[len(uu)//2]*1e6:.0f} µs 平均 {sum(uu)/len(uu)*1e6:.0f} µs", flush=True)
k.VirtualFreeEx(hp, base, 0, 0x8000)
