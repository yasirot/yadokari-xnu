# thinfo.py <pid> <tid>: スレッドの作られた時刻、カーネルとユーザーの CPU 時間、優先度
import ctypes, sys, datetime
pid, tid = int(sys.argv[1]), int(sys.argv[2])
nt = ctypes.WinDLL("ntdll")
buf = ctypes.create_string_buffer(8 << 20); rl = ctypes.c_ulong()
nt.NtQuerySystemInformation(5, buf, len(buf), ctypes.byref(rl))
off = 0
while True:
    nxt = ctypes.c_ulong.from_buffer(buf, off).value; n = ctypes.c_ulong.from_buffer(buf, off + 4).value
    if ctypes.c_size_t.from_buffer(buf, off + 0x50).value == pid:
        for i in range(n):
            to = off + 0x100 + i * 0x50
            if ctypes.c_size_t.from_buffer(buf, to + 0x30).value == tid:
                kt = ctypes.c_longlong.from_buffer(buf, to).value / 1e7; ut = ctypes.c_longlong.from_buffer(buf, to + 8).value / 1e7
                ct = ctypes.c_longlong.from_buffer(buf, to + 0x10).value
                when = datetime.datetime(1601, 1, 1) + datetime.timedelta(microseconds=ct / 10)
                pr = ctypes.c_long.from_buffer(buf, to + 0x38).value; bp = ctypes.c_long.from_buffer(buf, to + 0x3c).value
                print(f"tid {tid}: created {when} UTC, kernel {kt:.0f} s, user {ut:.0f} s, prio {pr}/{bp}")
    if not nxt: break
    off += nxt
