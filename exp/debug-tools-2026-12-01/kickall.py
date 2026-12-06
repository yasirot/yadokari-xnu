# kickall.py <pid> [ipi] : wake every guest CPU of a running ydkd-xnu from outside, the same way host_cpu_wake does
# (kick = 1, SetEvent if idle). With "ipi", also set ydk_ipi_pending[cpu] = 1 so each CPU runs cpu_signal_handler (an IPI)
# and re-checks its run queue. Used to test whether runnable threads are stranded on idle CPUs.
import ctypes, sys, struct, subprocess
from ctypes import wintypes
pid = int(sys.argv[1]); ipi = len(sys.argv) > 2 and sys.argv[2] == "ipi"
NCPU = 4
base = int(subprocess.run(["powershell", "-NoProfile", "-Command", f"(Get-Process -Id {pid}).MainModule.BaseAddress.ToInt64()"],
                          capture_output=True, text=True).stdout.strip())
HCPU = base + (0x14007b6a0 - 0x140000000); HSZ = 80
IPI = 0xf8000100000 + 0x1498e10
k = ctypes.windll.kernel32
k.OpenProcess.restype = wintypes.HANDLE
k.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
k.WriteProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
k.DuplicateHandle.argtypes = [wintypes.HANDLE, wintypes.HANDLE, wintypes.HANDLE, ctypes.POINTER(wintypes.HANDLE), wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
h = k.OpenProcess(0x0010 | 0x0020 | 0x0008 | 0x0040, False, pid)  # VM_READ|VM_WRITE|VM_OPERATION|DUP_HANDLE
n = ctypes.c_size_t(0)
def rd(a, sz):
    b = ctypes.create_string_buffer(sz); k.ReadProcessMemory(h, ctypes.c_void_p(a), b, sz, ctypes.byref(n)); return b.raw
def wr32(a, v):
    x = ctypes.c_int32(v); return k.WriteProcessMemory(h, ctypes.c_void_p(a), ctypes.byref(x), 4, ctypes.byref(n))
me = k.GetCurrentProcess()
for c in range(NCPU):
    raw = rd(HCPU + c * HSZ, HSZ)
    thread, tid, wake, kick, idle = struct.unpack_from('<QI4xQii', raw, 0)
    pend = struct.unpack_from('<i', rd(IPI + 4 * c, 4))[0]
    print(f"cpu {c}: tid {tid} kick {kick} idle {idle} ipi_pending {pend}")
    if ipi:
        wr32(IPI + 4 * c, 1)
    wr32(HCPU + c * HSZ + 24, 1)
    if idle:
        dup = wintypes.HANDLE()
        if k.DuplicateHandle(h, wintypes.HANDLE(wake), me, ctypes.byref(dup), 0, False, 2):  # DUPLICATE_SAME_ACCESS
            k.SetEvent(dup); k.CloseHandle(dup); print("  woke")
