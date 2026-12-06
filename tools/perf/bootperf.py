#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Recovery の通常の起動の速さを測る (internal/design/perf-2.md)。

  python tools/perf/bootperf.py run --out <dir> [--variant 名前=ビルドのディレクトリ]... [--watchdog 秒] [--env K=V]...
  python tools/perf/bootperf.py report <dir の下の boot.log か dir>...

run: 変種ごとに ydkd-xnu.exe を同時に起こす (PC の混み具合で絶対値が 1.5 倍ほど揺れるので、比べるものは同時に)。
ビルドのディレクトリには ydkd-xnu.exe、ydkproc.exe、xnu.dylib、xnu-kexts、gfx-kexts、hid-kexts を置く (既定は build)。
標準出力と標準エラーの各行の頭に、起こしてからのホストの秒を付けて <out>/<名前>/boot.log に書く。画面は
YDK_FB_DUMP_EVERY で数秒ごとに保存し、種類 (黒 / 文字 / Apple のロゴ / GUI) を frames.tsv に書いて、種類が変わった
最初の 1 枚だけ残す。起こす前ごとに空きの物理メモリが 20 GB 以上あるかを確かめる (足りないと PC ごと落ちる)。

report: 目印 (launchd の最初の行、WindowServer と RecoveryOS Agent の xpcproxy spawned、Aqua のセッション、
GUI の最初の画面) のホストの秒と、xpcproxy spawned → Successfully spawned の中央値 (ゲストの時計) を並べる。
"""
import argparse
import ctypes
import os
import re
import statistics
import subprocess
import sys
import threading
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def default_work():
	"""download/work は git の外。worktree では主のチェックアウトのものを使う"""
	w = os.path.join(REPO, "download", "work")
	if os.path.isdir(w):
		return w
	try:
		common = subprocess.run(["git", "rev-parse", "--git-common-dir"], cwd=REPO, capture_output=True, text=True).stdout.strip()
		main = os.path.dirname(os.path.abspath(os.path.join(REPO, common)))
		return os.path.join(main, "download", "work")
	except OSError:
		return w


# 起こす前に要る空きの物理メモリ (環境変数 YDK_BOOTPERF_MIN_FREE_GB で変えられる。この PC は 32 GB)
MIN_FREE_GB = float(os.environ.get("YDK_BOOTPERF_MIN_FREE_GB", "20"))
PER_BOOT_GB = 4.0


def free_phys_gb():
	class MS(ctypes.Structure):
		_fields_ = [("len", ctypes.c_ulong), ("load", ctypes.c_ulong), ("total", ctypes.c_ulonglong),
			    ("avail", ctypes.c_ulonglong), ("tpf", ctypes.c_ulonglong), ("apf", ctypes.c_ulonglong),
			    ("tv", ctypes.c_ulonglong), ("av", ctypes.c_ulonglong), ("ave", ctypes.c_ulonglong)]
	m = MS()
	m.len = ctypes.sizeof(MS)
	ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
	return m.avail / 2**30


# --- 画面の種類 ---

def classify_bmp(path):
	"""(種類, 特徴) を返す。32 ビットの上から下への BMP (hostfb.c の dump_to)"""
	with open(path, "rb") as f:
		d = f.read()
	if len(d) < 54 or d[:2] != b"BM":
		return None
	off = int.from_bytes(d[10:14], "little")
	w = int.from_bytes(d[18:22], "little", signed=True)
	h = abs(int.from_bytes(d[22:26], "little", signed=True))
	px = d[off:off + w * h * 4]
	if len(px) < w * h * 4:
		return None
	# 4 画素に 1 つ (B G R x の B と G と R)
	step = 16
	b, g, r = px[0::step], px[1::step], px[2::step]
	n = len(b)
	mean = (sum(b) + sum(g) + sum(r)) / (3 * n)
	lit = sum(1 for x in g if x > 40) / n
	# 黒でない画素 (GUI の地は暗い灰色 (Language Chooser は約 30) でも黒ではない)
	nz = sum(1 for x in g if x > 12) / n
	# 上の帯 (メニューバーの高さ。1280x800 で 24 行)
	band = px[0:w * 4 * max(1, h * 24 // 800)]
	bg = band[1::4]
	top = sum(bg) / max(1, len(bg))
	# 色の数 (G の値の種類。文字の画面は 2〜3 色)
	colors = len(set(g))
	feat = {"mean": round(mean, 1), "lit": round(lit, 4), "nz": round(nz, 4), "top": round(top, 1), "colors": colors}
	if nz < 0.002:
		kind = "black"
	elif nz > 0.3:
		# 起動の画面 (黒地にロゴと進み具合) は 1% ほど。地が塗られたら GUI。地だけ (暗い灰色の机) か、明るい所の
		# ある窓 (Language Chooser の一覧、macOS 復旧のユーティリティ、ディスクユーティリティ) か
		kind = "window" if lit > 0.01 else "desktop"
	elif colors <= 6:
		kind = "text"
	else:
		kind = "logo"
	return kind, feat


def bmp_to_png(src, dst, scale=2):
	"""半分の大きさの PNG (tools/dsc/bmp2png.py と同じ形。残す画面を軽くする)"""
	import struct
	import zlib
	d = open(src, "rb").read()
	off = struct.unpack_from("<I", d, 10)[0]
	w, h = struct.unpack_from("<ii", d, 18)
	hh = abs(h)
	stride = w * 4
	rows = []
	for y in range(0, hh, scale):
		sy = (hh - 1 - y) if h > 0 else y
		line = d[off + sy * stride: off + (sy + 1) * stride]
		row = bytearray([0])
		for x in range(0, w, scale):
			row += bytes((line[4 * x + 2], line[4 * x + 1], line[4 * x]))
		rows.append(bytes(row))

	def chunk(t, c):
		return struct.pack(">I", len(c)) + t + c + struct.pack(">I", zlib.crc32(t + c) & 0xffffffff)
	png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", (w + scale - 1) // scale, len(rows), 8, 2, 0, 0, 0)) +
	       chunk(b"IDAT", zlib.compress(b"".join(rows), 6)) + chunk(b"IEND", b""))
	open(dst, "wb").write(png)


def frame_watcher(vdir, stop, t0_wall):
	"""
	YDK_FB_DUMP_EVERY の画面を見て frames.tsv に書く (秒はファイルの書かれた時刻 - 起こした時刻)。種類が変わった
	最初の 1 枚と最後の 1 枚を PNG にして残し、BMP は消す
	"""
	seen = set()
	last_kind = None
	last_lit = -1.0
	last_bmp = None
	out = open(os.path.join(vdir, "frames.tsv"), "w", encoding="utf-8")
	out.write("t_s\tfb_tick\tkind\tmean\tlit\tnz\ttop\tcolors\tkept\n")
	pat = re.compile(r"^fb-(\d+)\.bmp$")

	def scan(final):
		nonlocal last_kind, last_lit, last_bmp
		names = sorted((int(m.group(1)), n) for n in os.listdir(vdir) if (m := pat.match(n)))
		# 最後のものは書いている途中かもしれない (終わってからは全部)
		todo = names if final else names[:-1]
		for tick, n in todo:
			if n in seen:
				continue
			seen.add(n)
			p = os.path.join(vdir, n)
			try:
				ts = os.path.getmtime(p) - t0_wall
				c = classify_bmp(p)
			except OSError:
				c = None
			if not c:
				continue
			kind, f = c
			# 種類が変わったか、同じ種類でも中身が大きく変わった (別の窓が出た) ら残す
			keep = kind != last_kind or abs(f["lit"] - last_lit) > 0.01
			last_lit = f["lit"]
			out.write(f"{ts:.1f}\t{tick}\t{kind}\t{f['mean']}\t{f['lit']}\t{f['nz']}\t{f['top']}\t{f['colors']}\t"
				  f"{n[:-4] + '.png' if keep else ''}\n")
			out.flush()
			if keep:
				bmp_to_png(p, p[:-4] + ".png")
			if last_bmp:
				later.append(last_bmp)
			last_kind = kind
			last_bmp = p
		# 消せなかったもの (ydkd-xnu やほかの何かが開いている) は次の回に
		for q in list(later):
			try:
				os.remove(q)
				later.remove(q)
			except FileNotFoundError:
				later.remove(q)
			except OSError:
				pass

	later = []
	while not stop.is_set():
		scan(False)
		stop.wait(1.0)
	scan(True)
	if last_bmp and os.path.exists(last_bmp):
		bmp_to_png(last_bmp, last_bmp[:-4] + ".png")
		later.append(last_bmp)
	scan(True)
	out.close()


# --- 起こす ---

def build_cmd(bdir, a, vargs=""):
	exe = os.path.join(bdir, "ydkd-xnu.exe")
	w = a.work
	ba = " ".join(x for x in ("rd=disk0s1 ydk_recovery=1", a.boot_args, vargs) if x)
	cmd = [exe, "--boot", f"--mem={a.mem}", f"--cpus={a.cpus}", f"--watchdog={a.watchdog}", f"--boot-args={ba}",
	       f"--disk={os.path.join(w, 'basesystem26.img')}:ro", f"--patchdir={a.patchdir or os.path.join(w, 'bs26')}"]
	for k in ("xnu-kexts", "gfx-kexts", "hid-kexts"):
		cmd.append(f"--kextdir={os.path.join(bdir, k)}")
	cmd.append(f"--kextdir={os.path.join(w, 'hid26')}")
	cmd.append(f"--kextdir={os.path.join(w, 'kdk26-kc')}")
	if a.fb:
		cmd.append(f"--fb={a.fb}")
	cmd.extend(a.extra or [])
	cmd.append(os.path.join(bdir, "xnu.dylib"))
	return cmd


def pump(stream, tag, logf, lock, t0, marks):
	for raw in iter(stream.readline, b""):
		t = time.monotonic() - t0
		line = raw.rstrip(b"\r\n")
		with lock:
			logf.write(f"[{t:9.3f}] {tag} ".encode() + line + b"\n")
			logf.flush()
		for key, rx in marks:
			if rx.search(line):
				print(f"  {os.path.basename(os.path.dirname(logf.name))}: {t:7.1f}s {key}", flush=True)


LIVE_MARKS = [
	("WindowServer spawn", re.compile(rb"com\.apple\.WindowServer \[\d+\]\) <Notice>: xpcproxy spawned")),
	("Aqua 開始", re.compile(rb"Establishing an Aqua Session")),
	("Aqua 済み", re.compile(rb"Aqua session established")),
	("panic / 止まった", re.compile(rb"panic\(|XNU \xe3\x81\x8c")),
]


def cmd_run(a):
	variants = a.variant or [f"cur={os.path.join(REPO, 'build')}"]
	os.makedirs(a.out, exist_ok=True)
	procs = []
	for i, v in enumerate(variants):
		name, _, rest = v.partition("=")
		bdir, _, vargs = rest.partition("|")
		vargs, _, venv = vargs.partition("|")
		bdir = os.path.abspath(bdir)
		need = MIN_FREE_GB + PER_BOOT_GB * (len(variants) - 1 - i)
		free = free_phys_gb()
		if free < need:
			print(f"空きの物理メモリが {free:.1f} GB で、{need:.0f} GB に足りない。{name} を起こさない", file=sys.stderr)
			break
		vdir = os.path.abspath(os.path.join(a.out, name))
		os.makedirs(vdir, exist_ok=True)
		env = dict(os.environ)
		env["YDK_TRAP"] = "debug"
		for kv in (a.env or []) + [x for x in venv.split(",") if x]:
			k, _, val = kv.partition("=")
			env[k] = val
		if a.fb and a.shot_every:
			env["YDK_FB_DUMP"] = os.path.join(vdir, "fb.bmp")
			env["YDK_FB_DUMP_EVERY"] = str(a.shot_every)
		cmd = build_cmd(bdir, a, vargs)
		with open(os.path.join(vdir, "cmd.txt"), "w", encoding="utf-8") as f:
			f.write(subprocess.list2cmdline(cmd) + "\n")
			for kv in a.env or []:
				f.write(f"env {kv}\n")
		logf = open(os.path.join(vdir, "boot.log"), "wb")
		t0 = time.monotonic()
		t0_wall = time.time()
		p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, cwd=REPO)
		lock = threading.Lock()
		ths = [threading.Thread(target=pump, args=(p.stdout, "O", logf, lock, t0, LIVE_MARKS), daemon=True),
		       threading.Thread(target=pump, args=(p.stderr, "E", logf, lock, t0, LIVE_MARKS), daemon=True)]
		stop = threading.Event()
		if a.fb and a.shot_every:
			ths.append(threading.Thread(target=frame_watcher, args=(vdir, stop, t0_wall), daemon=True))
		for t in ths:
			t.start()
		procs.append((name, p, ths, stop, logf, t0, vdir))
		print(f"{name}: pid {p.pid} (空き {free:.1f} GB)", flush=True)
	# 見張りより長く走ったら止める (見張りが効かないとき)
	limit = (a.watchdog or 600) + 90
	for name, p, ths, stop, logf, t0, vdir in procs:
		try:
			p.wait(timeout=max(1, limit - (time.monotonic() - t0)))
		except subprocess.TimeoutExpired:
			print(f"{name}: {limit} 秒で終わらないので止める", file=sys.stderr)
			p.kill()
			p.wait()
		for t in ths[:2]:
			t.join(timeout=10)
		stop.set()
		if len(ths) > 2:
			ths[2].join(timeout=60)
		logf.close()
		with open(os.path.join(vdir, "exit.txt"), "w") as f:
			f.write(f"{p.returncode}\n{time.monotonic() - t0:.1f}\n")
	report([vdir for _, _, _, _, _, _, vdir in procs])


# --- 読む ---

LINE = re.compile(rb"^\[\s*([\d.]+)\] ([OE]) (.*)$")
LAUNCHD = re.compile(rb"com\.apple\.xpc\.launchd\|(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+) \(([^)]*)\) <\w+>: (.*)")
SPAWNED = re.compile(rb"xpcproxy spawned with pid (\d+)")
SUCCESS = re.compile(rb"Successfully spawned (.+)\[(\d+)\]")


def gtime(b):
	s = b.decode()
	hms = s.split(" ")[1]
	h, m, sec = hms.split(":")
	return int(h) * 3600 + int(m) * 60 + float(sec)


MILESTONES = [
	("launchd の最初の行", rb"com\.apple\.xpc\.launchd\|"),
	("WindowServer spawn", rb"\(system/com\.apple\.WindowServer \[\d+\]\) <Notice>: xpcproxy spawned"),
	("recoveryosd spawn", rb"\(system/com\.apple\.recoveryosd \[\d+\]\) <Notice>: xpcproxy spawned"),
	("Aqua のセッションを作る", rb"Establishing an Aqua Session"),
	("Aqua のセッション済み", rb"Aqua session established"),
	("RecoveryOS Agent spawn", rb"RecoveryOS ?Agent.*xpcproxy spawned|recoveryos[_.]?agent.*xpcproxy spawned"),
	("Language Chooser spawn", rb"(?i)language ?chooser.*xpcproxy spawned"),
]
# 画面の種類の最初 (frames.tsv。秒は画面を書いた時刻)
FRAME_KEYS = {"logo": "画面: Apple のロゴ", "desktop": "画面: GUI の地", "window": "画面: GUI の窓"}


def parse(path):
	if os.path.isdir(path):
		path = os.path.join(path, "boot.log")
	ms = {}
	spawn, success = {}, {}
	extra = []
	last_t = 0.0
	for raw in open(path, "rb"):
		m = LINE.match(raw.rstrip(b"\r\n"))
		if not m:
			continue
		t = float(m.group(1))
		last_t = t
		body = m.group(3)
		for key, rx in MILESTONES:
			if key not in ms and re.search(rx, body):
				ms[key] = t
		lm = LAUNCHD.search(body)
		if lm:
			g = gtime(lm.group(1))
			sm = SPAWNED.search(lm.group(3))
			if sm:
				spawn[int(sm.group(1))] = (g, lm.group(2).decode(errors="replace"))
			su = SUCCESS.search(lm.group(3))
			if su:
				success.setdefault(int(su.group(2)), g)
		if re.search(rb"panic\(|XNU \xe3\x81\x8c panic|\xe5\x85\xa5\xe5\x8f\xa3\xe3\x81\xa7\xe6\xad\xa2\xe3\x81\xbe\xe3\x82\x89\xe3\x81\xaa\xe3\x81\x84|cannot run user thread", body):
			if len(extra) < 5:
				extra.append(f"{t:.1f}s {body[:160].decode(errors='replace')}")
	d = []
	for pid, (g, label) in spawn.items():
		if pid in success and success[pid] >= g:
			d.append(success[pid] - g)
	vdir = os.path.dirname(path)
	fr = os.path.join(vdir, "frames.tsv")
	if os.path.exists(fr):
		for ln in open(fr, encoding="utf-8").read().splitlines()[1:]:
			c = ln.split("\t")
			if len(c) > 2:
				k = FRAME_KEYS.get(c[2])
				if k and k not in ms:
					ms[k] = float(c[0])
	ex = os.path.join(vdir, "exit.txt")
	code = open(ex).read().split()[0] if os.path.exists(ex) else "?"
	return {"ms": ms, "spawn_n": len(spawn), "running_n": len(d), "med": statistics.median(d) if d else None,
		"mean": statistics.mean(d) if d else None, "last": last_t, "extra": extra, "exit": code}


def report(paths):
	rs = [(os.path.basename(os.path.normpath(p if os.path.isdir(p) else os.path.dirname(p))), parse(p)) for p in paths]
	keys = [k for k, _ in MILESTONES] + list(FRAME_KEYS.values())
	w = 30
	print("目印 (ホストの秒)".ljust(w) + "".join(n.rjust(14) for n, _ in rs))
	for k in keys:
		if not any(k in r["ms"] for _, r in rs):
			continue
		print(k.ljust(w) + "".join((f"{r['ms'][k]:.1f}" if k in r["ms"] else "-").rjust(14) for _, r in rs))
	print("spawn→running 中央値 (s)".ljust(w) + "".join((f"{r['med']:.3f}" if r["med"] is not None else "-").rjust(14) for _, r in rs))
	print("spawn→running 平均 (s)".ljust(w) + "".join((f"{r['mean']:.3f}" if r["mean"] is not None else "-").rjust(14) for _, r in rs))
	print("xpcproxy spawned の数".ljust(w) + "".join(str(r["spawn_n"]).rjust(14) for _, r in rs))
	print("最後の行 / 終了コード".ljust(w) + "".join(f"{r['last']:.0f}/{r['exit']}".rjust(14) for _, r in rs))
	for n, r in rs:
		for e in r["extra"]:
			print(f"  {n}: {e}")


def main():
	ap = argparse.ArgumentParser()
	sub = ap.add_subparsers(dest="cmd", required=True)
	r = sub.add_parser("run")
	r.add_argument("--out", required=True)
	r.add_argument("--variant", action="append",
		       help="名前=ビルドのディレクトリ[|足す起動の引数[|K=V,K=V (その変種だけの環境変数)]] (何度でも。同時に起こす)")
	r.add_argument("--watchdog", type=int, default=240)
	r.add_argument("--cpus", type=int, default=4)
	r.add_argument("--mem", type=int, default=4000)
	r.add_argument("--fb", default="1280x800", help="空にすると画面なし")
	r.add_argument("--shot-every", type=int, default=2)
	r.add_argument("--boot-args", default="")
	r.add_argument("--patchdir", default="")
	r.add_argument("--work", default=default_work(),
		       help="basesystem26.img、bs26、hid26、kdk26-kc の在る所")
	r.add_argument("--env", action="append", help="K=V (全部の変種に)")
	r.add_argument("extra", nargs="*", help="ydkd-xnu に足す引数 (-- の後)")
	p = sub.add_parser("report")
	p.add_argument("paths", nargs="+")
	a = ap.parse_args()
	if a.cmd == "run":
		cmd_run(a)
	else:
		report(a.paths)


if __name__ == "__main__":
	main()
