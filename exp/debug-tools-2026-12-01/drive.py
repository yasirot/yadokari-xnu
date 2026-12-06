#!/usr/bin/env python3
# GUI boot driver: runs play.ps1 -RecoveryGui with env, timestamps stdout into out/boot.log,
# converts periodic frame dumps to PNG (half size), kills after --timeout or on --stop-regex.
import argparse, os, re, subprocess, sys, threading, time, json
import struct, zlib
def conv(src, dst, scale=2):
    b = open(src, 'rb').read()
    off = struct.unpack_from('<I', b, 10)[0]; w, h = struct.unpack_from('<ii', b, 18); bpp = struct.unpack_from('<H', b, 28)[0]
    bypp = bpp // 8; stride = (w * bypp + 3) & ~3
    rows = []; tot = 0; cnt = 0
    hh = abs(h)
    for y in range(0, hh, scale):
        sy = (hh - 1 - y) if h > 0 else y
        r = b[off + sy * stride: off + sy * stride + w * bypp]
        # 1 画素ずつの Python の輪は GIL を長く持ち、標準出力を読むスレッド (pump) を止めていた。切り出しで BGR → RGB
        st = bypp * scale
        nb = len(r[0::st])
        row = bytearray(1 + 3 * nb)
        row[1::3] = r[2::st]; row[2::3] = r[1::st]; row[3::3] = r[0::st]
        tot += sum(r[0:w*bypp:16*bypp]) ; cnt += len(r[0:w*bypp:16*bypp])
        rows.append(bytes(row))
    ow = (w + scale - 1) // scale; oh = len(rows)
    def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    png = bytes([0x89]) + b"PNG" + bytes([13, 10, 26, 10]) + chunk(b"IHDR", struct.pack('>IIBBBBB', ow, oh, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(b''.join(rows), 6)) + chunk(b'IEND', b'')
    open(dst, 'wb').write(png)
    return tot / max(cnt, 1)

ap = argparse.ArgumentParser()
ap.add_argument("--out", required=True)
ap.add_argument("--play", default=os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "build", "play")))
ap.add_argument("--args", default="", help="extra play.ps1 args (string)")
ap.add_argument("--env", action="append", default=[])
ap.add_argument("--timeout", type=float, default=300)
ap.add_argument("--watchdog", type=int, default=0)
ap.add_argument("--shot-every", type=int, default=3)
ap.add_argument("--stop-regex", default="")
ap.add_argument("--stop-delay", type=float, default=0)
ap.add_argument("--nofb", action="store_true")
ap.add_argument("--lang", default="ja:0")
ap.add_argument("--bootargs", default="")
ap.add_argument("--guard-file", default="")
ap.add_argument("--guard-mb", type=float, default=0)
a = ap.parse_args()

out = os.path.abspath(a.out)
os.makedirs(out, exist_ok=True)
inp = os.path.join(out, "input.txt")
open(inp, "w").close()
env = dict(os.environ)
env["YDK_FB_MINIMIZED"] = "1"
env["YDK_INPUT_FILE"] = inp
if not a.nofb:
    env["YDK_FB_DUMP"] = os.path.join(out, "fb.bmp")
    env["YDK_FB_DUMP_EVERY"] = str(a.shot_every)
for kv in a.env:
    k, _, v = kv.partition("=")
    env[k] = v
cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", os.path.join(a.play, "play.ps1"),
       "-RecoveryGui", "-Watchdog", str(a.watchdog)]
if a.lang:
    cmd += ["-Lang", a.lang]
if a.bootargs:
    cmd += ["-BootArgs", a.bootargs]
if a.args:
    cmd += a.args.split()
with open(os.path.join(out, "cmd.txt"), "w", encoding="utf-8") as f:
    f.write(subprocess.list2cmdline(cmd) + "\n" + "\n".join(a.env) + "\n")

t0 = time.monotonic()
p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, cwd=a.play)
stop = threading.Event()
logf = open(os.path.join(out, "boot.log"), "wb")
rx = re.compile(a.stop_regex.encode()) if a.stop_regex else None
hit = [None]

def pump():
    for raw in iter(p.stdout.readline, b""):
        t = time.monotonic() - t0
        logf.write(f"[{t:9.2f}] ".encode() + raw.rstrip(b"\r\n") + b"\n")
        logf.flush()
        if rx and hit[0] is None and rx.search(raw):
            hit[0] = t

def frames():
    seen = set()
    tsv = open(os.path.join(out, "frames.tsv"), "w")
    while True:
        done = stop.is_set()
        for n in sorted(os.listdir(out)):
            if n.startswith("fb-") and n.endswith(".bmp") and n not in seen:
                path = os.path.join(out, n)
                try:
                    if time.time() - os.path.getmtime(path) < 0.7 and not done:
                        continue
                    mean = conv(path, path[:-4] + ".png")
                    tsv.write(f"{time.monotonic()-t0:.1f}\t{n}\t{mean:.1f}\n"); tsv.flush()
                    os.remove(path)
                    seen.add(n)
                except Exception as e:
                    pass
        if done:
            break
        time.sleep(1)

th = threading.Thread(target=pump, daemon=True); th.start()
fth = threading.Thread(target=frames, daemon=True); fth.start()
reason = "exit"
import ctypes
from ctypes import wintypes
_gcfs = ctypes.windll.kernel32.GetCompressedFileSizeW
_gcfs.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
_gcfs.restype = wintypes.DWORD
def alloc_mb(path):
    hi = wintypes.DWORD(0); lo = _gcfs(path, ctypes.byref(hi))
    return ((hi.value << 32) | lo) / 2**20
g0 = alloc_mb(a.guard_file) if a.guard_file else 0
glog = open(os.path.join(out, "guard.tsv"), "w")
last_g = 0
while p.poll() is None:
    el = time.monotonic() - t0
    if el > a.timeout:
        reason = "timeout"; break
    if hit[0] is not None and el > hit[0] + a.stop_delay:
        reason = "stop-regex"; break
    if os.path.exists(os.path.join(out, "STOP")):
        reason = "stop-file"; break
    if a.guard_file and el - last_g > 5:
        last_g = el
        g = alloc_mb(a.guard_file)
        glog.write("%.1f %.1f" % (el, g) + chr(10)); glog.flush()
        if a.guard_mb and g - g0 > a.guard_mb:
            reason = f"guard {g0:.1f}->{g:.1f} MiB"; break
    time.sleep(0.5)
if p.poll() is None:
    subprocess.run(["taskkill", "/T", "/F", "/PID", str(p.pid)], capture_output=True)
    subprocess.run(["taskkill", "/F", "/IM", "ydkd-xnu.exe", "/FI", f"PID ne 0"], capture_output=True) if False else None
    p.wait()
th.join(timeout=10)
stop.set(); fth.join(timeout=120)
res = {"reason": reason, "exit": p.returncode, "elapsed": round(time.monotonic() - t0, 1), "hit": hit[0]}
json.dump(res, open(os.path.join(out, "result.json"), "w"))
print(json.dumps(res))
