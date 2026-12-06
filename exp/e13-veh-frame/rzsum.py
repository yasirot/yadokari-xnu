# SPDX-License-Identifier: MIT
"""
E13: YDK_RZ_COUNT=1 の表 (src/ydkd-xnu/rzcount.h の rz-<pid>.bin) をまとめ、red zone に重なった rip を E12 の site の
一覧 (exp/e12-redzone-scan/rzscan.py --sites) と突き合わせて分ける。

  python rzsum.py <rz-*.bin のディレクトリ> [--sites site.txt] [--cache 共有キャッシュの本体] [--top N]

分け方 (重なった rip ごと。共有キャッシュの中かは、見出しのスライドを引いた番地が共有キャッシュの mapping に入るか):
  (i)   共有キャッシュの中で、E12 の site (red zone が生きている所のスタックでないメモリの命令)
  (ii)  共有キャッシュの中で、site ではない。さらに、E12 で red zone を使う関数の中か (--funcs) で分ける
  (iii) 共有キャッシュの外 (本体、rtpatch で取り込んだコード、JIT や無名のメモリ)。E12 は調べていない
"""
import argparse, collections, glob, os, struct, sys

HDR = struct.Struct("<QIIIi64sQQqqqq8q8q17qqqi")
ENT = struct.Struct("<qiiiiq")
CAP = 1 << 14
KINDS = ["PF 読み", "PF 書き", "PF 実行", "syscall int3", "int3", "ud", "ほか"]
SR_LO, SR_HI = 0x7FF800000000, 0x7FFFFE000000


def load(path):
    d = open(path, "rb").read()
    if len(d) < 4096 + 32 * CAP:
        return None
    h = HDR.unpack_from(d, 0)
    if h[0] != 0x31435A524B4459:
        return None
    r = {"path": path, "mode": h[2], "winpid": h[3], "upid": h[4],
         "name": h[5].split(b"\0")[0].decode("utf-8", "replace") or "?", "slide": h[6], "enabled": h[7],
         "n_exc": h[8], "n_ovl": h[9], "n_noxs": h[10], "n_dropped": h[11], "kind_n": h[12:20], "kind_ovl": h[20:28],
         "hist": h[28:45], "n_ymm": h[45], "n_top_other": h[46], "n_used": h[47], "ents": []}
    for i in range(CAP):
        rip, n, novl, kinds, maxovl, mask = ENT.unpack_from(d, 4096 + 32 * i)
        if rip:
            r["ents"].append((rip & 0xFFFFFFFFFFFFFFFF, n, novl, kinds, maxovl, mask & 0xFFFFFFFFFFFFFFFF))
    return r


def cache_maps(path):
    """共有キャッシュの本体と .01 などの mapping (スライド前の番地の範囲)"""
    out = []
    for p in [path] + sorted(glob.glob(path + ".*")):
        if p.endswith(".map") or p.endswith(".atlas"):
            continue
        with open(p, "rb") as f:
            h = f.read(0x200)
        if not h.startswith(b"dyld_v1"):
            continue
        moff, mcnt = struct.unpack_from("<II", h, 0x10)
        with open(p, "rb") as f:
            f.seek(moff)
            m = f.read(32 * mcnt)
        for i in range(mcnt):
            a, s, fo, mx, ip = struct.unpack_from("<QQQII", m, 32 * i)
            out.append((a, a + s, ip, os.path.basename(p)))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--sites")
    ap.add_argument("--cache")
    ap.add_argument("--funcs", help="E12 の red zone を使う関数の範囲 (lo hi 名前、16 進)")
    ap.add_argument("--top", type=int, default=25)
    a = ap.parse_args()
    procs = [r for r in (load(p) for p in sorted(glob.glob(os.path.join(a.dir, "rz-*.bin")))) if r]
    sites = {}
    if a.sites:
        for line in open(a.sites, encoding="utf-8"):
            f = line.split()
            sites[int(f[0], 16)] = (int(f[1]), f[2], int(f[3]), f[6] if len(f) > 6 else "")
    maps = cache_maps(a.cache) if a.cache else []
    funcs = []
    if a.funcs:
        for line in open(a.funcs, encoding="utf-8"):
            f = line.split()
            funcs.append((int(f[0], 16), int(f[1], 16), f[2] if len(f) > 2 else ""))
        funcs.sort()
    import bisect
    flo = [f[0] for f in funcs]

    def in_rzfunc(a0):
        i = bisect.bisect_right(flo, a0) - 1
        return i >= 0 and funcs[i][0] <= a0 < funcs[i][1]

    def in_cache(a0):
        for lo, hi, ip, fn in maps:
            if lo <= a0 < hi:
                return ip & 4  # 実行できる mapping
        return None

    used = [p for p in procs if p["n_exc"]]
    modes = collections.Counter(p["mode"] for p in used)
    print("表 %d 個 (例外のあったもの %d、モード %s)" % (len(procs), len(used), dict(modes)))
    slides = collections.Counter(p["slide"] for p in used)
    print("スライド: %s" % {hex(k): v for k, v in slides.items()})
    tot = collections.Counter()
    for p in used:
        for k in ("n_exc", "n_ovl", "n_noxs", "n_dropped", "n_ymm", "n_top_other"):
            tot[k] += p[k]
    print("例外 %d、うち red zone に重なった %d (%.2f%%)、YMM のマスク %d、XSTATE なし %d、表から溢れた %d、一番上が YMM でも見出しでもない %d" % (
        tot["n_exc"], tot["n_ovl"], 100.0 * tot["n_ovl"] / max(1, tot["n_exc"]), tot["n_ymm"], tot["n_noxs"],
        tot["n_dropped"], tot["n_top_other"]))
    kn = [sum(p["kind_n"][i] for p in used) for i in range(7)]
    ko = [sum(p["kind_ovl"][i] for p in used) for i in range(7)]
    print("種類ごと (例外 / 重なり): " + "、".join("%s %d / %d" % (KINDS[i], kn[i], ko[i]) for i in range(7) if kn[i]))
    hist = [sum(p["hist"][i] for p in used) for i in range(17)]
    print("重なったバイト: " + "、".join("%d〜%d: %d" % (max(1, 8 * i - 7), 8 * i, hist[i]) for i in range(1, 17) if hist[i]))
    # スライドを書く前に終わったプロセス (影を置く前) は、ほかのプロセスのスライド (起動ごとに 1 つのはず) を使う
    nz = [k for k, _ in slides.most_common() if k]
    for p in used:
        if not p["slide"] and nz:
            p["slide"] = nz[0]
            p["slide_guess"] = True
    cls_ev = collections.Counter()
    cls_rip = collections.Counter()
    proc_cls = collections.defaultdict(set)
    name_cls = collections.defaultdict(collections.Counter)
    rows = []
    for p in used:
        for rip, n, novl, kinds, maxovl, mask in p["ents"]:
            if not novl:
                continue
            un = rip - p["slide"] if p["slide"] else None
            c = None
            if SR_LO <= rip < SR_HI and maps and un is not None and in_cache(un):
                if un in sites:
                    c = "i"
                elif funcs and in_rzfunc(un):
                    c = "ii-rzfunc"
                else:
                    c = "ii"
            elif SR_LO <= rip < SR_HI:
                c = "ii?" if not maps else "iii-sr"  # 共有領域の中だがキャッシュの外 (または mapping が無い)
            else:
                c = "iii"
            cls_ev[c] += novl
            cls_rip[c] += 1
            proc_cls[c].add((p["winpid"], p["name"]))
            name_cls[p["name"]][c] += novl
            ks = ",".join(KINDS[i] for i in range(7) if kinds >> i & 1)
            info = sites.get(un, ("", "", "", "")) if un is not None else ("", "", "", "")
            rows.append((novl, c, p["name"], rip, un, n, ks, maxovl, mask, info))
    print("\n重なりの分類 (重なった回数 / rip の数 / プロセスの数):")
    for c in sorted(cls_ev):
        print("  %-10s %8d / %6d / %4d" % (c, cls_ev[c], cls_rip[c], len(proc_cls[c])))
    print("\nプロセス (名前) ごとの重なり:")
    for nm, cc in sorted(name_cls.items(), key=lambda x: -sum(x[1].values()))[:40]:
        print("  %-36s %s" % (nm, "、".join("%s %d" % kv for kv in sorted(cc.items()))))
    print("\n重なりの多い rip (回数、分類、プロセス、rip、スライド前、例外の数、種類、最大のバイト、マスク、site の情報):")
    rows.sort(key=lambda x: -x[0])
    for r in rows[:a.top]:
        print("  %6d %-9s %-24s %#x %s %d %s %d %#x %s" % (r[0], r[1], r[2][:24], r[3], hex(r[4]) if r[4] else "-", r[5],
                                                      r[6], r[7], r[8], " ".join(str(x) for x in r[9] if x != "")))
    print("\nプロセスごと (pid、upid、名前、例外、重なり、YMM):")
    for p in sorted(used, key=lambda p: -p["n_ovl"])[:a.top]:
        print("  %6d %4d %-32s %8d %7d %7d" % (p["winpid"], p["upid"], p["name"][:32], p["n_exc"], p["n_ovl"], p["n_ymm"]))


if __name__ == "__main__":
    main()
