import ctypes, sys, time
k = ctypes.windll.kernel32
k.VirtualAlloc.restype = ctypes.c_void_p
k.VirtualAlloc.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong, ctypes.c_ulong]
k.VirtualFree.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong]
n = int(sys.argv[1]) << 30
p = k.VirtualAlloc(None, n, 0x3000, 4)
t = time.time()
for o in range(0, n, 4096):
    ctypes.memset(p + o, 1, 1)
print("touched", n >> 30, "GB in", round(time.time() - t, 1), "s", flush=True)
time.sleep(float(sys.argv[2]) if len(sys.argv) > 2 else 5)
k.VirtualFree(p, 0, 0x8000)
print("freed", flush=True)
