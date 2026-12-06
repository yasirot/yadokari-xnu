# chainsym.py <uproc dump txt> <ydkproc id> [slide-hex]
# Resolves the call chains of one ydkproc (uproc_dump output) to shared-cache image+symbol using the .map and dscsym.py.
import sys, re, bisect, subprocess, os
R = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # リポジトリの根
D = os.path.join(R, "download", "work", "bs26", "macOS Base System", "System", "Library", "dyld")
cache = os.path.join(D, "dyld_shared_cache_x86_64")
slide = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0x3c70000
# .map: lines "__TEXT 0x7FF8... -> 0x7FF8..." under an image path line
imgs = []
cur = None
for ln in open(cache + ".map", encoding="utf-8", errors="replace"):
    ln = ln.rstrip()
    if ln.startswith("/"):
        cur = ln
    m = re.match(r"\s*__TEXT\s+0x([0-9A-Fa-f]+)\s+->\s+0x([0-9A-Fa-f]+)", ln)
    if m and cur:
        imgs.append((int(m.group(1), 16), int(m.group(2), 16), cur))
imgs.sort()
starts = [a for a, _, _ in imgs]
def img_of(a):
    i = bisect.bisect_right(starts, a) - 1
    if i >= 0 and imgs[i][0] <= a < imgs[i][1]:
        return imgs[i]
    return None
txt = open(sys.argv[1], encoding="utf-8", errors="replace").read().splitlines()
want = int(sys.argv[2])
on = False
cache_sym = {}
for ln in txt:
    m = re.search(r"ydkproc (\d+):", ln)
    if m:
        on = int(m.group(1)) == want
        if on: print(ln)
        continue
    if not on:
        continue
    if "スレッド" in ln:
        print(ln.replace("ydkd-xnu: ", ""))
    m = re.search(r"呼び出しの鎖: (.*)", ln)
    if m:
        out = []
        for h in m.group(1).split():
            a = int(h, 16) - slide
            im = img_of(a)
            if not im:
                out.append(h); continue
            key = (im[0], a)
            if key not in cache_sym:
                r = subprocess.run([sys.executable, "-I", os.path.join(R, "tools", "dsc", "dscsym.py"), cache, hex(im[0]), hex(a)],
                                   capture_output=True, text=True).stdout.strip().split("\n")[-1]
                cache_sym[key] = os.path.basename(im[2]) + ":" + (" ".join(r.split()[1:]) if r else "?")
            out.append(cache_sym[key])
        print("     ", " <- ".join(out[:10]))
