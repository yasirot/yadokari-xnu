# remotecall.py <pid> <sym-hex (link address in ydkd-xnu.exe)> : run a void(void) function of a running ydkd-xnu on a
# new thread (CreateRemoteThread) and wait for it. Used to call uproc_dump (read-only listing of ydkproc threads) without
# the watchdog path that ends the process.
import ctypes, sys, subprocess
from ctypes import wintypes
pid = int(sys.argv[1]); sym = int(sys.argv[2], 16)
base = int(subprocess.run(["powershell", "-NoProfile", "-Command", f"(Get-Process -Id {pid}).MainModule.BaseAddress.ToInt64()"],
                          capture_output=True, text=True).stdout.strip())
k = ctypes.windll.kernel32
k.OpenProcess.restype = wintypes.HANDLE
k.CreateRemoteThread.restype = wintypes.HANDLE
k.CreateRemoteThread.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_void_p,
                                 wintypes.DWORD, ctypes.c_void_p]
h = k.OpenProcess(0x1F0FFF, False, pid)
if not h:
    sys.exit("OpenProcess failed %d" % k.GetLastError())
addr = base + (sym - 0x140000000)
t = k.CreateRemoteThread(h, None, 0, ctypes.c_void_p(addr), None, 0, None)
if not t:
    sys.exit("CreateRemoteThread failed %d" % k.GetLastError())
r = k.WaitForSingleObject(t, 60000)
print("called", hex(addr), "wait", r)
