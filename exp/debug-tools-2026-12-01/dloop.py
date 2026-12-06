#!/usr/bin/env python3
# Stall-D loop: boots the Recovery GUI config repeatedly, kills each boot once "BSD root:" shows without "!BSD".
# On "!BSD" (D), lets the watchdog fire (thread dump, exit 8) and keeps the log.
#   dloop.py --name A --out DIR --n 40 [--target IMG] [--nvram BIN] [--play DIR] [--watchdog 75] [--bootargs ...]
import argparse, os, re, subprocess, sys, threading, time, json
R = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # リポジトリの根
ap = argparse.ArgumentParser()
ap.add_argument("--name", required=True)
ap.add_argument("--out", required=True)
ap.add_argument("--n", type=int, default=40)
ap.add_argument("--minutes", type=float, default=0)
ap.add_argument("--target", default="")
ap.add_argument("--nvram", required=True)
ap.add_argument("--play", default=os.path.join(R, "build", "play-cp"))
ap.add_argument("--watchdog", type=int, default=75)
ap.add_argument("--mem", type=int, default=3072)
ap.add_argument("--cpus", type=int, default=4)
ap.add_argument("--bootargs", default="")
ap.add_argument("--nonet", action="store_true")
ap.add_argument("--keep-all", action="store_true")
a = ap.parse_args()
W =os.path.join(R, "download", "work")
P = a.play
ba = "rd=disk0s1 ydk_recovery=1 ydk_lang=ja:0" + (" " + a.bootargs if a.bootargs else "")
argv = [os.path.join(P, "ydkd-xnu.exe"), "--boot", f"--watchdog={a.watchdog}", f"--mem={a.mem}", f"--cpus={a.cpus}",
        f"--boot-args={ba}", f"--disk={os.path.join(W, 'basesystem26.img')}:ro", f"--patchdir={os.path.join(W, 'bs26')}",
        f"--rtpatch={os.path.join(W, 'rtpatch')}", f"--nvram={a.nvram}"]
if a.target:
    argv.append(f"--disk={a.target}")
for k in [os.path.join(P, "xnu-kexts"), os.path.join(P, "gfx-kexts"), os.path.join(P, "hid-kexts"),
          os.path.join(W, "hid26"), os.path.join(W, "kdk26-kc"), os.path.join(W, "kdk26-apfs")]:
    argv.append(f"--kextdir={k}")
if not a.nonet:
    argv += ["--net", f"--kextdir={os.path.join(P, 'net-kexts')}", f"--kextdir={os.path.join(W, 'kdk26-net')}"]
argv += ["--fb=1280x800", os.path.join(P, "xnu.dylib")]
env = dict(os.environ)
env["YDK_TRAP"] = "debug"
env["YDK_FB_MINIMIZED"] = "1"
os.makedirs(a.out, exist_ok=True)
summ = open(os.path.join(a.out, f"summary-{a.name}.txt"), "a")
summ.write("argv " + subprocess.list2cmdline(argv) + "\n"); summ.flush()
t_start = time.time()
for i in range(1, a.n + 1):
    if a.minutes and time.time() - t_start > a.minutes * 60:
        break
    if os.path.exists(os.path.join(a.out, "STOP")):
        break
    log = os.path.join(a.out, f"{a.name}-{i:03d}.log")
    lf = open(log, "wb")
    t0 = time.monotonic()
    p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, cwd=P)
    st = {"bsd": None, "root": None, "launchd": None, "sysctl": None, "nx": None}
    for raw in iter(p.stdout.readline, b""):
        t = time.monotonic() - t0
        lf.write(f"[{t:8.2f}] ".encode() + raw.rstrip(b"\r\n") + b"\n")
        if b"!BSD" in raw and st["bsd"] is None:
            st["bsd"] = round(t, 2)
        if b"apfs_sysctl_register" in raw and st["sysctl"] is None:
            st["sysctl"] = round(t, 2)
        if b"nx_mount:" in raw and st["nx"] is None:
            st["nx"] = round(t, 2)
        if b"BSD root:" in raw and st["root"] is None:
            st["root"] = round(t, 2)
            if st["bsd"] is None:
                break
        if t > a.watchdog + 60:
            break
    if p.poll() is None:
        subprocess.run(["taskkill", "/T", "/F", "/PID", str(p.pid)], capture_output=True)
        p.wait()
    else:
        # D: drain
        rest = p.stdout.read()
        if rest:
            lf.write(rest)
    lf.close()
    d = st["bsd"] is not None
    rec = {"i": i, "D": d, "exit": p.returncode, "el": round(time.monotonic() - t0, 1), **st}
    summ.write(json.dumps(rec) + "\n"); summ.flush()
    print(json.dumps(rec), flush=True)
    if not d and not a.keep_all and p.returncode == 1:
        os.remove(log)
    time.sleep(1)
