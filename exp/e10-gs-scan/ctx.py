#!/usr/bin/env python3
# E10 段取り 3: hostfs の記録 (YDK_HOSTFS_DUMP) の関数の先頭の区切りを使い、ある番地を含む関数を先頭から逆アセンブルする
# (GNU objdump)。gsaudit の項目を目で確かめるため。
#   python3 -I ctx.py <記録> <起点のディレクトリ> <ファイルの番号> <ファイルの中の位置> [前に見る行数]
import bisect, os, struct, subprocess, sys, tempfile

dump, root, fidx, foff = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
back = int(sys.argv[5]) if len(sys.argv) > 5 else 30
files = {}
rng = open(dump + ".rng", "rb")
hit = None
for line in open(dump + ".txt", encoding="utf-8", errors="replace"):
    line = line.rstrip("\r\n")
    if line.startswith("F "):
        _, i, size, w = line.split(" ", 3)
        if len(w) > 1 and w[1] == ":":
            w = "/mnt/" + w[0].lower() + w[2:]
        else:
            w = os.path.join(root, w)
        files[int(i)] = w.replace("\\", "/")
    elif line.startswith("S "):
        _, f, off, size, va, n = line.split()
        f, off, size, va, n = int(f), int(off), int(size), int(va), int(n)
        cuts = struct.unpack("<%dI" % n, rng.read(4 * n))
        if f == fidx and off <= foff < off + size:
            hit = (off, size, va, cuts)
            break
if not hit:
    sys.exit("セクションが無い")
off, size, va, cuts = hit
o = foff - off
k = bisect.bisect_right(cuts, o) - 1
a = cuts[k]
b = cuts[k + 1] if k + 1 < len(cuts) else size
with open(files[fidx], "rb") as fh:
    fh.seek(off + a)
    data = fh.read(b - a)
print("関数 %#x..%#x (%d バイト)、見る番地 %#x" % (va + a, va + b, b - a, va + o))
with tempfile.NamedTemporaryFile(suffix=".bin") as t:
    t.write(data)
    t.flush()
    out = subprocess.run(["objdump", "-D", "-b", "binary", "-m", "i386:x86-64", "--adjust-vma=%#x" % (va + a), t.name],
                         capture_output=True, text=True).stdout.splitlines()
lines = [l for l in out if l[:1] == " " and ":" in l]
tgt = va + o
idx = 0
for i, l in enumerate(lines):
    try:
        ad = int(l.split(":")[0], 16)
    except ValueError:
        continue
    if ad <= tgt:
        idx = i
for l in lines[max(0, idx - back):idx + 8]:
    print(l)
