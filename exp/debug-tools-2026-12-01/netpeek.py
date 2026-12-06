# netpeek.py <pid> : read hostnet.c statics from a running ydkd-xnu (addresses from nm of build/play/ydkd-xnu.exe)
import ctypes, sys, subprocess, struct
from ctypes import wintypes
pid = int(sys.argv[1])
out = subprocess.run(["powershell", "-NoProfile", "-Command", f"(Get-Process -Id {pid}).MainModule.BaseAddress.ToInt64()"],
                     capture_output=True, text=True).stdout.strip()
base = int(out)
k = ctypes.windll.kernel32
k.OpenProcess.restype = wintypes.HANDLE
k.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
h = k.OpenProcess(0x0010, False, pid)
def rd(sym, n):
    buf = ctypes.create_string_buffer(n); got = ctypes.c_size_t(0)
    a = base + (sym - 0x140000000)
    if not k.ReadProcessMemory(h, ctypes.c_void_p(a), buf, n, ctypes.byref(got)):
        return None
    return buf.raw
S = {"rx_bytes": (0x140b6dd60, 8, "<q"), "n_rx": (0x140b6dd68, 8, "<q"), "n_tx": (0x140b6dd70, 8, "<q"),
     "loop_sleeping": (0x140b6dd78, 4, "<i"), "tx_dropped": (0x140b6dd7c, 4, "<i"), "tx_tail": (0x140b6dda8, 4, "<I"),
     "tx_head": (0x140b6ddac, 4, "<I"), "rx_dropped": (0x140b6ddb8, 4, "<i"), "rx_tail": (0x140b6ddbc, 4, "<I"),
     "rx_head": (0x140b6ddc0, 4, "<I"), "mailbox": (0x140b6ddd0, 4, "<i"), "enabled": (0x140b6ddd4, 4, "<i")}
print("base", hex(base))
for name, (a, n, f) in S.items():
    r = rd(a, n)
    print(name, struct.unpack(f, r)[0] if r else "read-failed")
