# susp.py <pid> <suspend|resume>: 再現のゲストの ydkd-xnu を丸ごと止める / 戻す (NtSuspendProcess)。自分のゲストだけに使う
import ctypes, sys
nt = ctypes.WinDLL("ntdll"); k = ctypes.WinDLL("kernel32")
k.OpenProcess.restype = ctypes.c_void_p
h = k.OpenProcess(0x0800, False, int(sys.argv[1]))
f = nt.NtSuspendProcess if sys.argv[2] == "suspend" else nt.NtResumeProcess
f.argtypes = [ctypes.c_void_p]
print(sys.argv[2], hex(f(h) & 0xffffffff))
