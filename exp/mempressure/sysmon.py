# sysmon.py <出力 tsv> [間隔秒]: System (pid 4) のスレッドのうち、間隔の間に CPU を 20% より多く使ったものを書く。
# 列: 時刻 (秒)、System 全体の CPU (%)、忙しいスレッド (tid:CPU%:優先度/基本) の並び
import ctypes, sys, time
out = open(sys.argv[1], "a"); iv = float(sys.argv[2]) if len(sys.argv) > 2 else 2
nt = ctypes.WinDLL("ntdll")
buf = ctypes.create_string_buffer(8 << 20)


def snap():
    rl = ctypes.c_ulong()
    nt.NtQuerySystemInformation(5, buf, len(buf), ctypes.byref(rl))
    off = 0; th = {}
    while True:
        nxt = ctypes.c_ulong.from_buffer(buf, off).value; n = ctypes.c_ulong.from_buffer(buf, off + 4).value
        if ctypes.c_size_t.from_buffer(buf, off + 0x50).value == 4:
            for i in range(n):
                to = off + 0x100 + i * 0x50
                tid = ctypes.c_size_t.from_buffer(buf, to + 0x30).value
                th[tid] = (ctypes.c_longlong.from_buffer(buf, to).value, ctypes.c_long.from_buffer(buf, to + 0x38).value,
                           ctypes.c_long.from_buffer(buf, to + 0x3c).value)
            return th
        if not nxt:
            return th
        off += nxt


t0 = time.time(); prev = snap(); pt = time.perf_counter()
while True:
    time.sleep(iv)
    cur = snap(); ct = time.perf_counter(); dt = ct - pt
    tot = sum(cur[t][0] - prev.get(t, (cur[t][0],))[0] for t in cur) / 1e7 / dt * 100
    busy = [f"{t}:{(cur[t][0] - prev[t][0]) / 1e7 / dt * 100:.0f}:{cur[t][1]}/{cur[t][2]}" for t in cur
            if t in prev and (cur[t][0] - prev[t][0]) / 1e7 / dt > 0.2]
    out.write(f"{time.strftime('%H:%M:%S')}\t{tot:.0f}\t{' '.join(busy)}\n"); out.flush()
    prev, pt = cur, ct
