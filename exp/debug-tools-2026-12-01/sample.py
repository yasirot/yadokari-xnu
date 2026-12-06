# sample.py <pid> <n> : sample RIP of the busiest threads of a running ydkd-xnu (brief SuspendThread), map to
# xnu.dylib symbols (loaded at 0xf8000100000) or the exe; prints a histogram per thread.
import ctypes, os, sys, struct, bisect, collections, subprocess, time
from ctypes import wintypes
pid = int(sys.argv[1]); N = int(sys.argv[2])
XNU = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "build", "play", "xnu.dylib")); XBASE = 0xf8000100000
d = open(XNU, 'rb').read()
ncmds = struct.unpack_from('<I', d, 16)[0]; off = 32
for _ in range(ncmds):
    cmd, csz = struct.unpack_from('<II', d, off)
    if cmd == 2:
        symoff, nsyms, stroff, strsize = struct.unpack_from('<IIII', d, off + 8)
    off += csz
syms = []
for i in range(nsyms):
    strx, ntype, nsect, ndesc, nval = struct.unpack_from('<IBBHQ', d, symoff + i * 16)
    if nsect and (ntype & 0xe) == 0xe:
        e = d.index(b'\0', stroff + strx)
        syms.append((nval, d[stroff + strx:e].decode(errors='replace')))
syms.sort(); addrs = [a for a, _ in syms]
def name(rip):
    if XBASE <= rip < XBASE + 0x2000000:
        a = rip - XBASE; i = bisect.bisect_right(addrs, a) - 1
        return syms[i][1] if i >= 0 else hex(rip)
    return "host:%x" % (rip >> 16)
out = subprocess.run(["powershell", "-NoProfile", "-Command",
    f"(Get-Process -Id {pid}).Threads | Sort-Object TotalProcessorTime -Descending | Select-Object -First 6 -ExpandProperty Id"],
    capture_output=True, text=True).stdout.split()
tids = [int(x) for x in out]
k = ctypes.windll.kernel32
k.OpenThread.restype = wintypes.HANDLE
class CTX(ctypes.Structure):
    _fields_ = [("buf", ctypes.c_byte * 1232)]
CONTEXT_CONTROL = 0x100001
k.OpenProcess.restype = wintypes.HANDLE
k.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
hp = k.OpenProcess(0x0010, False, pid)
hs = {t: k.OpenThread(0x0002 | 0x0008 | 0x0010, False, t) for t in tids}  # SUSPEND|GET_CONTEXT|QUERY
hist = {t: collections.Counter() for t in tids}
buf = ctypes.create_string_buffer(1232 + 16)
addr = (ctypes.addressof(buf) + 15) & ~15
for _ in range(N):
    for t, h in hs.items():
        if not h: continue
        ctypes.memset(addr, 0, 1232)
        struct.pack_into('<I', (ctypes.c_char * 1232).from_address(addr), 0x30, CONTEXT_CONTROL)
        if k.SuspendThread(h) == 0xFFFFFFFF: continue
        ok = k.GetThreadContext(h, ctypes.c_void_p(addr))
        k.ResumeThread(h)
        if ok:
            c = (ctypes.c_char * 1232).from_address(addr)
            rip = struct.unpack_from('<Q', c, 0xF8)[0]
            rsp = struct.unpack_from('<Q', c, 0x98)[0]
            nm = name(rip)
            if nm.startswith('host:'):
                st = ctypes.create_string_buffer(0x1000); got = ctypes.c_size_t(0)
                if k.ReadProcessMemory(hp, ctypes.c_void_p(rsp), st, 0x1000, ctypes.byref(got)):
                    vals = struct.unpack_from('<512Q', st.raw)
                    fr = [name(v) for v in vals if XBASE <= v < XBASE + 0x2000000][:3]
                    nm = nm + ' via ' + ' < '.join(fr)
            hist[t][nm] += 1
    time.sleep(0.05)
for t in tids:
    print("thread", t, hist[t].most_common(6))
