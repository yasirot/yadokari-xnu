#!/usr/bin/env python3
# メモリが埋まった時の遅さを再現するための起動 (Recovery の GUI。build\ の一式。動いているゲストの build\play、
# target.img、nvram.bin、rtpatch には触らない)。
#   python -I repro.py --out <dir> [--build <リポジトリ>\build] [--mem 4096] [--env K=V ...] [--bootargs ...] [--timeout 秒]
# 出力: <dir>/boot.log (ゲストのコンソール、ホストの秒つき)、ydkd.log (ydkd-xnu の標準エラー。YDK_PERF の perf-snap)、
# guard.tsv (ディスクのファイルの使っている大きさ MB)、host.tsv (ホストの空き MB、ydkd-xnu の working set MB、
# ydkd-xnu の CPU 秒)、fb-*.png (画面)。<dir>/input.txt に send.py で入力を足す。<dir>/STOP を作ると止める。
import argparse, ctypes, json, os, struct, subprocess, sys, threading, time, zlib
from ctypes import wintypes

R = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # リポジトリの根
W = os.path.join(R, "download", "work")
ap = argparse.ArgumentParser()
ap.add_argument("--out", required=True)
ap.add_argument("--build", default=os.path.join(R, "build"))
ap.add_argument("--mem", type=int, default=4096)
ap.add_argument("--cpus", type=int, default=4)
ap.add_argument("--target", default=os.path.join(W, "target-repro.img"))
ap.add_argument("--nvram", default=os.path.join(W, "nvram-repro.bin"))
ap.add_argument("--rtpatch", default=os.path.join(W, "rtpatch-repro"))
ap.add_argument("--env", action="append", default=[])
ap.add_argument("--bootargs", default="")
ap.add_argument("--timeout", type=float, default=3600)
ap.add_argument("--shot-every", type=int, default=5)
ap.add_argument("--nonet", action="store_true")
a = ap.parse_args()

B = a.build
out = os.path.abspath(a.out)
os.makedirs(out, exist_ok=True)
inp = os.path.join(out, "input.txt")
open(inp, "w").close()
ba = "rd=disk0s1 ydk_recovery=1 ydk_lang=ja:0" + (" " + a.bootargs if a.bootargs else "")
argv = [os.path.join(B, "ydkd-xnu.exe"), "--boot", "--watchdog=0", f"--mem={a.mem}", f"--cpus={a.cpus}",
        f"--boot-args={ba}", f"--disk={os.path.join(W, 'basesystem26.img')}:ro", f"--patchdir={os.path.join(W, 'bs26')}",
        f"--rtpatch={a.rtpatch}", f"--nvram={a.nvram}", f"--disk={a.target}"]
for k in [os.path.join(B, "xnu-kexts"), os.path.join(B, "gfx-kexts"), os.path.join(B, "hid-kexts"),
          os.path.join(W, "hid26"), os.path.join(W, "kdk26-kc"), os.path.join(W, "kdk26-apfs")]:
    argv.append(f"--kextdir={k}")
if not a.nonet:
    argv += ["--net", f"--kextdir={os.path.join(B, 'net-kexts')}", f"--kextdir={os.path.join(W, 'kdk26-net')}"]
argv += ["--fb=1280x800", os.path.join(B, "xnu.dylib")]
env = dict(os.environ)
env["YDK_TRAP"] = "debug"
env["YDK_FB_MINIMIZED"] = "1"
env["YDK_INPUT_FILE"] = inp
env["YDK_FB_DUMP"] = os.path.join(out, "fb.bmp")
env["YDK_FB_DUMP_EVERY"] = str(a.shot_every)
for kv in a.env:
    k, _, v = kv.partition("=")
    env[k] = v
with open(os.path.join(out, "cmd.txt"), "w", encoding="utf-8") as f:
    f.write(subprocess.list2cmdline(argv) + "\n" + "\n".join(a.env) + "\n")


def conv(src, dst, scale=2):
    b = open(src, 'rb').read()
    off = struct.unpack_from('<I', b, 10)[0]; w, h = struct.unpack_from('<ii', b, 18); bpp = struct.unpack_from('<H', b, 28)[0]
    bypp = bpp // 8; stride = (w * bypp + 3) & ~3
    rows = []
    hh = abs(h)
    for y in range(0, hh, scale):
        sy = (hh - 1 - y) if h > 0 else y
        r = b[off + sy * stride: off + sy * stride + w * bypp]
        row = bytearray([0])
        for x in range(0, w, scale):
            px = r[x*bypp:x*bypp+3]; row += bytes((px[2], px[1], px[0]))
        rows.append(bytes(row))
    ow = (w + scale - 1) // scale; oh = len(rows)
    def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    png = bytes([0x89]) + b"PNG" + bytes([13, 10, 26, 10]) + chunk(b"IHDR", struct.pack('>IIBBBBB', ow, oh, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(b''.join(rows), 6)) + chunk(b'IEND', b'')
    open(dst, 'wb').write(png)


t0 = time.monotonic()
errf = open(os.path.join(out, "ydkd.log"), "wb")
p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=errf, env=env, cwd=B)
stop = threading.Event()
logf = open(os.path.join(out, "boot.log"), "wb")


def pump():
    for raw in iter(p.stdout.readline, b""):
        logf.write(f"[{time.monotonic() - t0:9.2f}] ".encode() + raw.rstrip(b"\r\n") + b"\n")
        logf.flush()


def frames():
    seen = set()
    while True:
        done = stop.is_set()
        for n in sorted(os.listdir(out)):
            if n.startswith("fb-") and n.endswith(".bmp") and n not in seen:
                path = os.path.join(out, n)
                try:
                    if time.time() - os.path.getmtime(path) < 0.7 and not done:
                        continue
                    conv(path, path[:-4] + ".png")
                    os.remove(path)
                    seen.add(n)
                except Exception:
                    pass
        if done:
            break
        time.sleep(1)


threading.Thread(target=pump, daemon=True).start()
fth = threading.Thread(target=frames, daemon=True); fth.start()

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi")
k32.GetCompressedFileSizeW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
k32.GetCompressedFileSizeW.restype = wintypes.DWORD


class MEMSTAT(ctypes.Structure):
    _fields_ = [("dwLength", wintypes.DWORD), ("dwMemoryLoad", wintypes.DWORD), ("ullTotalPhys", ctypes.c_ulonglong),
                ("ullAvailPhys", ctypes.c_ulonglong), ("ullTotalPageFile", ctypes.c_ulonglong),
                ("ullAvailPageFile", ctypes.c_ulonglong), ("ullTotalVirtual", ctypes.c_ulonglong),
                ("ullAvailVirtual", ctypes.c_ulonglong), ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]


class PMC(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD), ("PeakWorkingSetSize", ctypes.c_size_t),
                ("WorkingSetSize", ctypes.c_size_t), ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPagedPoolUsage", ctypes.c_size_t), ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                ("QuotaNonPagedPoolUsage", ctypes.c_size_t), ("PagefileUsage", ctypes.c_size_t),
                ("PeakPagefileUsage", ctypes.c_size_t)]


k32.OpenProcess.restype = wintypes.HANDLE
hp = k32.OpenProcess(0x1000 | 0x0400 | 0x0010, False, p.pid)  # QUERY_LIMITED | QUERY | VM_READ (自分が起こしたゲストだけ)


def alloc_mb(path):
    hi = wintypes.DWORD(0); lo = k32.GetCompressedFileSizeW(path, ctypes.byref(hi))
    return ((hi.value << 32) | lo) / 2**20


glog = open(os.path.join(out, "guard.tsv"), "w")
hlog = open(os.path.join(out, "host.tsv"), "w")
hlog.write("t\tavail_mb\tws_mb\tpf\tcpu_user_s\tcpu_kern_s\n")
reason = "exit"
last = 0
while p.poll() is None:
    el = time.monotonic() - t0
    if el > a.timeout:
        reason = "timeout"; break
    if os.path.exists(os.path.join(out, "STOP")):
        reason = "stop-file"; break
    if el - last >= 5:
        last = el
        try:
            glog.write("%.1f %.1f\n" % (el, alloc_mb(a.target))); glog.flush()
        except Exception:
            pass
        ms = MEMSTAT(); ms.dwLength = ctypes.sizeof(ms); k32.GlobalMemoryStatusEx(ctypes.byref(ms))
        pmc = PMC(); pmc.cb = ctypes.sizeof(pmc); psapi.GetProcessMemoryInfo(hp, ctypes.byref(pmc), pmc.cb)
        ft = [wintypes.FILETIME() for _ in range(4)]
        k32.GetProcessTimes(hp, *[ctypes.byref(x) for x in ft])
        cu = ((ft[3].dwHighDateTime << 32) | ft[3].dwLowDateTime) / 1e7
        ck = ((ft[2].dwHighDateTime << 32) | ft[2].dwLowDateTime) / 1e7
        hlog.write(f"{el:.1f}\t{ms.ullAvailPhys >> 20}\t{pmc.WorkingSetSize >> 20}\t{pmc.PageFaultCount}\t{cu:.1f}\t{ck:.1f}\n")
        hlog.flush()
    time.sleep(0.5)
if p.poll() is None:
    subprocess.run(["taskkill", "/T", "/F", "/PID", str(p.pid)], capture_output=True)
    p.wait()
stop.set(); fth.join(timeout=120)
res = {"reason": reason, "exit": p.returncode, "elapsed": round(time.monotonic() - t0, 1)}
json.dump(res, open(os.path.join(out, "result.json"), "w"))
print(json.dumps(res))
