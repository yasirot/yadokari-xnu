import ctypes, sys
from ctypes import wintypes
f = ctypes.windll.kernel32.GetCompressedFileSizeW
f.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
f.restype = wintypes.DWORD
for p in sys.argv[1:]:
    hi = wintypes.DWORD(0)
    lo = f(p, ctypes.byref(hi))
    print(p, round(((hi.value << 32) | lo) / 2**20, 1), "MiB")
