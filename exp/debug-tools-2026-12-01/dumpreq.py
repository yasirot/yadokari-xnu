# dumpreq.py <pid> <addr-hex> [set]
# Reads (and with "set", writes 1 to) ydk_dump_request in a running ydkd-xnu, so the arch layer writes the thread
# list at the next halt without stopping the guest (idle_ydk.c ydk_dump_if_requested).
import ctypes, sys
from ctypes import wintypes
k = ctypes.windll.kernel32
k.OpenProcess.restype = wintypes.HANDLE
k.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
k.WriteProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
pid = int(sys.argv[1]); addr = int(sys.argv[2], 16)
h = k.OpenProcess(0x0010 | 0x0020 | 0x0008, False, pid)  # VM_READ | VM_WRITE | VM_OPERATION
if not h:
    sys.exit("OpenProcess failed %d" % k.GetLastError())
v = ctypes.c_int32(0); n = ctypes.c_size_t(0)
if not k.ReadProcessMemory(h, ctypes.c_void_p(addr), ctypes.byref(v), 4, ctypes.byref(n)):
    sys.exit("read failed %d" % k.GetLastError())
print("current", v.value)
if len(sys.argv) > 3 and sys.argv[3] == "set":
    if v.value != 0:
        sys.exit("not 0, not touching")
    one = ctypes.c_int32(1)
    if not k.WriteProcessMemory(h, ctypes.c_void_p(addr), ctypes.byref(one), 4, ctypes.byref(n)):
        sys.exit("write failed %d" % k.GetLastError())
    print("set 1")
