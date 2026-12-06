# thstate.py <pid> [秒] [間隔ms]: NtQuerySystemInformation(SystemProcessInformation) でプロセスのスレッドの状態と
# 待ちの理由を見本取りし、スレッドごとに (状態, 待ちの理由) の度数を出す。管理者は要らない
import ctypes, sys, time, collections
from ctypes import wintypes
pids = set(int(x) for x in sys.argv[1].split(',')); dur = float(sys.argv[2]) if len(sys.argv) > 2 else 10; iv = float(sys.argv[3]) / 1000 if len(sys.argv) > 3 else 0.005
nt = ctypes.WinDLL("ntdll")
nt.NtQuerySystemInformation.argtypes = [ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong)]
WR = ["Executive", "FreePage", "PageIn", "PoolAllocation", "DelayExecution", "Suspended", "UserRequest", "WrExecutive",
      "WrFreePage", "WrPageIn", "WrPoolAllocation", "WrDelayExecution", "WrSuspended", "WrUserRequest", "WrEventPair",
      "WrQueue", "WrLpcReceive", "WrLpcReply", "WrVirtualMemory", "WrPageOut", "WrRendezvous", "WrKeyedEvent",
      "WrTerminated", "WrProcessInSwap", "WrCpuRateControl", "WrCalloutStack", "WrKernel", "WrResource", "WrPushLock",
      "WrMutex", "WrQuantumEnd", "WrDispatchInt", "WrPreempted", "WrYieldExecution", "WrFastMutex", "WrGuardedMutex",
      "WrRundown", "WrAlertByThreadId", "WrDeferredPreempt", "WrPhysicalFault", "WrIoRing", "WrMdlCache", "WrRcu"]
ST = ["Init", "Ready", "Running", "Standby", "Term", "Wait", "Transition", "DeferredReady", "GateWaitObsolete", "WaitingForProcessInSwap"]
buf = ctypes.create_string_buffer(8 << 20)
hist = collections.defaultdict(collections.Counter)
cs0 = {}; cs1 = {}; start = {}
n = 0
t_end = time.perf_counter() + dur
while time.perf_counter() < t_end:
    rl = ctypes.c_ulong(0)
    if nt.NtQuerySystemInformation(5, buf, len(buf), ctypes.byref(rl)) != 0:
        continue
    off = 0
    while True:
        nxt = ctypes.c_ulong.from_buffer(buf, off).value
        nthreads = ctypes.c_ulong.from_buffer(buf, off + 4).value
        upid = ctypes.c_size_t.from_buffer(buf, off + 0x50).value
        if upid in pids:
            for i in range(nthreads):
                to = off + 0x100 + i * 0x50
                tid = ctypes.c_size_t.from_buffer(buf, to + 0x30).value
                sa = ctypes.c_size_t.from_buffer(buf, to + 0x20).value
                cs = ctypes.c_ulong.from_buffer(buf, to + 0x40).value
                st = ctypes.c_ulong.from_buffer(buf, to + 0x44).value
                wr = ctypes.c_ulong.from_buffer(buf, to + 0x48).value
                key = (upid, ST[st] if st < len(ST) else st, WR[wr] if wr < len(WR) and st == 5 else "-")
                hist[tid][key] += 1
                cs0.setdefault(tid, cs); cs1[tid] = cs; start[tid] = sa
        if not nxt:
            break
        off += nxt
    n += 1
    time.sleep(iv)
print(f"見本 {n} 回")
for tid, c in sorted(hist.items(), key=lambda x: -(cs1[x[0]] - cs0[x[0]])):
    d = cs1[tid] - cs0[tid]
    if d == 0:
        continue
    if "--min-nonwait" in sys.argv:
        nw = sum(v for (p_, a, b), v in c.items() if a != "Wait" or b in ("WrPushLock", "WrResource", "WrGuardedMutex", "WrMutex", "WrFastMutex", "DelayExecution", "WrDelayExecution", "Executive_"))
        if nw * 100 // n < int(sys.argv[sys.argv.index("--min-nonwait") + 1]):
            continue
    top = ", ".join(f"{a}/{b} {v * 100 // n}%" for (p_, a, b), v in c.most_common(5))
    tid_pid = next(iter(c))[0]
    print(f"pid {tid_pid:6d} tid {tid:6d} start {start[tid]:#x} cswitch +{d}: {top}")
