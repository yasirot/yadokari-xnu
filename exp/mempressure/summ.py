# summ.py <ゲストの出力ディレクトリ> [行数]: perf-snap の 10 秒ごとの差 (umap 1 回の ms、uunmap、PF-write 1 回の ms、
# disk の回数) と、guard.tsv のディスクの増え (MB/s) を並べる
import re, sys, os
d = sys.argv[1]; n = int(sys.argv[2]) if len(sys.argv) > 2 else 12
rows = []
for line in open(os.path.join(d, "ydkd.log"), encoding="utf-8", errors="replace"):
    if "perf-snap" not in line or "ydkproc_cpu" not in line:
        continue
    f = dict(re.findall(r"(\S+?)=(\S+)", line))
    def pair(k):
        a = f.get(k, "0/0ms").split("/")
        return int(a[0]), float(a[-1].rstrip("ms"))
    rows.append((int(f["t"]), pair("umap"), pair("uunmap"), pair("PF-write"), pair("PF-read"), pair("disk")))
g = []
if os.path.exists(os.path.join(d, "guard.tsv")):
    for line in open(os.path.join(d, "guard.tsv")):
        p = line.split()
        if len(p) == 2:
            g.append((float(p[0]), float(p[1])))


def gmb(t):
    best = None
    for tt, mb in g:
        if tt <= t:
            best = mb
    return best or 0.0


print(" t     umap回  umap ms  uunmap ms  PFw回 PFw ms  PFr回 disk回  disk MB/s")
for a, b in zip(rows[-n - 1:], rows[-n:]):
    dt = b[0] - a[0] or 1
    def per(i):
        dn = b[i][0] - a[i][0]; dtm = b[i][1] - a[i][1]
        return dn, (dtm / dn if dn else 0.0)
    um, umc = per(1); uu, uuc = per(2); pw, pwc = per(3); pr, _ = per(4); dk, _ = per(5)
    mbs = (gmb(b[0]) - gmb(a[0])) / dt
    print(f"{b[0]:5d} {um:7d} {umc:8.3f} {uuc:9.2f} {pw:6d} {pwc:6.2f} {pr:5d} {dk:6d} {mbs:9.1f}")
