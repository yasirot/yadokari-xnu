#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
見張りの一覧の「呼び出しの鎖」を共有キャッシュの関数に引く (tools/dsc/dscimg.py と dscsym.py をまとめて、全部の鎖に)。

  python tools/perf/chainsym.py <boot.log> <dyld_shared_cache_x86_64> [名前の前方一致]...

slide は記録の「ydk: shared cache slide」の最後のものを使う (共有領域はどのプロセスも同じ)。共有キャッシュの外の番地
(実行ファイルそのもの) はそのまま出す。記号は image の外に見えるもの (nlist) だけなので、中の関数は手前の記号 + 差になる。
"""
import bisect
import glob
import re
import struct
import sys


class Cache:
	def __init__(self, path):
		self.files = [path] + sorted(glob.glob(path + ".[0-9][0-9]"))
		self.maps = []
		for p in self.files:
			with open(p, "rb") as f:
				h = f.read(0x200)
				moff, mcnt = struct.unpack_from("<II", h, 0x10)
				f.seek(moff)
				for _ in range(mcnt):
					a, sz, fo, mx, ini = struct.unpack_from("<QQQII", f.read(32))
					self.maps.append((a, sz, fo, p))
		with open(path, "rb") as f:
			h = f.read(0x200)
			off, cnt = struct.unpack_from("<II", h, 0x1c0)
			if cnt == 0:
				off, cnt = struct.unpack_from("<II", h, 0x18)
			f.seek(off)
			data = f.read(cnt * 32)
			imgs = []
			for i in range(cnt):
				addr, mt, ino, po, pad = struct.unpack_from("<QQQII", data, i * 32)
				f.seek(po)
				imgs.append((addr, f.read(256).split(b"\0")[0].decode()))
		imgs.sort()
		self.img_addr = [a for a, _ in imgs]
		self.img_name = [n for _, n in imgs]
		self.lo = min(a for a, _, _, _ in self.maps)
		self.hi = max(a + s for a, s, _, _ in self.maps)
		self.syms = {}

	def rd(self, addr, n):
		for a, sz, fo, p in self.maps:
			if a <= addr < a + sz:
				with open(p, "rb") as f:
					f.seek(fo + addr - a)
					return f.read(n)
		return None

	def symtab(self, img):
		if img in self.syms:
			return self.syms[img]
		lst = []
		try:
			hdr = self.rd(img, 0x8000)
			ncmds = struct.unpack_from("<I", hdr, 16)[0]
			off = 32
			segs, st = {}, None
			for _ in range(ncmds):
				cmd, sz = struct.unpack_from("<II", hdr, off)
				if cmd == 0x19:
					name = hdr[off + 8:off + 24].split(b"\0")[0]
					vm, vs, fo, fs = struct.unpack_from("<QQQQ", hdr, off + 24)
					segs[name] = (vm, fo)
				if cmd == 0x2:
					st = struct.unpack_from("<IIII", hdr, off + 8)
				off += sz
			if st and b"__LINKEDIT" in segs:
				le_vm, le_fo = segs[b"__LINKEDIT"]
				symoff, nsyms, stroff, strsize = st
				syms = self.rd(le_vm + symoff - le_fo, nsyms * 16)
				strs = self.rd(le_vm + stroff - le_fo, strsize)
				for i in range(nsyms):
					sx, ty, sect, desc, val = struct.unpack_from("<IBBHQ", syms, i * 16)
					if ty & 0x0e == 0x0e and val:
						lst.append((val, strs[sx:strs.index(b"\0", sx)].decode(errors="replace")))
		except Exception:
			pass
		lst.sort()
		self.syms[img] = ([v for v, _ in lst], [n for _, n in lst])
		return self.syms[img]

	def name(self, a):
		if not (self.lo <= a < self.hi):
			return None
		k = bisect.bisect_right(self.img_addr, a) - 1
		if k < 0:
			return None
		img = self.img_addr[k]
		short = self.img_name[k].rsplit("/", 1)[-1]
		vals, names = self.symtab(img)
		j = bisect.bisect_right(vals, a) - 1
		if j >= 0:
			return f"{short}:{names[j]}+{a - vals[j]:#x}"
		return f"{short}+{a - img:#x}"


def main():
	log, cache_path = sys.argv[1], sys.argv[2]
	want = sys.argv[3:]
	text = open(log, "rb").read().decode("utf-8", errors="replace").splitlines()
	slide = 0
	for ln in text:
		m = re.search(r"shared cache slide (0x[0-9a-f]+)", ln)
		if m:
			slide = int(m.group(1), 16)
	c = Cache(cache_path)
	print(f"slide {slide:#x}")
	cur = None
	for ln in text:
		m = re.search(r"ydkproc (\d+): (\S+) .*名前 (.*)$", ln)
		if m:
			cur = m.group(3).strip()
			if not want or any(cur.startswith(w) for w in want):
				print(f"== ydkproc {m.group(1)} {cur} ({m.group(2)})")
			continue
		m = re.search(r"呼び出しの鎖: (.*)$", ln)
		if m and cur is not None and (not want or any(cur.startswith(w) for w in want)):
			out = []
			for tok in m.group(1).split():
				a = int(tok, 16)
				n = c.name(a - slide) if a >= slide else None
				out.append(n or tok)
			print("   " + " <- ".join(out))


if __name__ == "__main__":
	main()
