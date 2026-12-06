#!/usr/bin/env python3
# UpperScan の出力 (<出力>/ups/**/*.txt) を箇所 (ファイル:行) ごとにまとめ、既に見つけた箇所を拾えたかを確かめる。
#   python3 -I summary.py <出力のディレクトリ> <調べたツリー>
# 書くもの: <出力>/sites.tsv (箇所ごと)、<出力>/puns.tsv、標準出力に集計
import collections, os, re, sys

out, tree = sys.argv[1], sys.argv[2]
STAGE = os.environ.get("STAGE", "src")
PREFIXES = [os.path.join(out, "xnu") + "/", os.path.join(out, "EXPORT_HDRS") + "/", "/root/yx/xnu/",
            "/root/yx/build/xnu-obj/EXPORT_HDRS/", "/root/yx/xnu-arch-include/"]

# 既に見つけた箇所 (internal/design/x1-plan.md の「上位ビットの直し」)。(名前, 種類, ファイル, 行の中身のどれか)
# 種類: fix = 0004 で直した、ok = 上位ビットに効くが直さなくてよい、neg = 上半分の話ではなかった
KNOWN = [
    ("vm_unpack_pointer の符号拡張 (VMN、knote)", "fix", "osfmk/mach/vm_param.h",
     ["addr <<= __WORDSIZE - params.vmpp_bits;", "addr >>= __WORDSIZE - params.vmpp_bits - params.vmpp_shift;"]),
    ("zone_pva_to_addr", "fix", "osfmk/kern/zalloc.c", ["return (vm_offset_t)(int32_t)page.packed_address << PAGE_SHIFT;"]),
    ("zone_meta_to_addr", "fix", "osfmk/kern/zalloc.c", ["return ptoa((int32_t)(meta - zone_info.zi_meta_base));"]),
    ("smr_hash_array_decode の OR", "fix", "osfmk/kern/smr_hash.h", ["ptr |= SMRH_ARRAY_ORDER_MASK;"]),
    ("kalloc の配列のビット 47 (読む側)", "fix", "osfmk/kern/kalloc.c", ["if (ptr & (1ull << KALLOC_ARRAY_TYPE_BIT)) {"]),
    ("kalloc の配列のビット 47 (作る側)", "fix", "osfmk/kern/kalloc.c", ["addr &= (2ull << KALLOC_ARRAY_TYPE_BIT) - 1; /* keep bit */"]),
    ("OSCollectionIterator の種類 (上の 2 ビット)", "fix", "libkern/c++/OSCollectionIterator.cpp",
     ["return (OSCollectionIteratorStorageType)((uintptr_t)(collIterator) >> 62);",
      "return (OSCollectionIteratorStorageType)(v >> 62);"]),
    ("zone_pva_from_addr (詰める側)", "ok", "osfmk/kern/zalloc.c", ["return (zone_pva_t){ (uint32_t)((intptr_t)addr >> PAGE_SHIFT) };"]),
    ("lock_ptr (46 ビットの符号つきの欄)", "ok", "osfmk/kern/lock_ptr.h", ["vm_offset_t ptr = val.lck_ptr_bits;"]),
    ("waitq の event の上のビット", "ok", "osfmk/kern/waitq.h",
     ["return (event & ~mask) | (CAST_EVENT64_T((long long)event >> 63) & mask);"]),
    ("priority_queue (48 ビットの符号つきの欄)", "ok", "libkern/c++/priority_queue.cpp", ["*"]),
    ("kalloc の配列の番地の部分 (符号拡張)", "ok", "osfmk/kern/kalloc.c", ["kr.addr = (void *)((long)(ptr << shift) >> shift);"]),
    ("vm_map の guard の chunk", "ok", "osfmk/vm/vm_map_store_internal.h",
     ["return (vm_map_address_t)(signed)chunk->vgoc_start << VMGO_START_SHIFT;"]),
    ("zalloc の移す量の差 (符号拡張)", "neg", "osfmk/kern/zalloc.c", ["uint32_t pva_delta = (uint32_t)((intptr_t)reloc_delta >> PAGE_SHIFT);"]),
    ("vm_fault のページのマスク", "neg", "osfmk/vm/vm_fault.c", ["hdelta = ldelta = (vm_map_offset_t)0xFFFFFFFFFFFFF000ULL;"]),
    ("vm_map の上限", "neg", "osfmk/vm/vm_map.c", ["effective_max_offset = 0xFFFFFFFFFFFFF000ULL;"]),
]


def norm(f):
    f = os.path.normpath(f)
    for p in PREFIXES:
        p = os.path.normpath(p) + "/"
        if f.startswith(p):
            return f[len(p):]
    return f


def area(f):
    if f.startswith("osfmk/i386/") or f.startswith("osfmk/x86_64/") or "/i386/" in f or f.startswith("pexpert/"):
        return "機種依存"
    if f.startswith("/"):
        return "その他"
    return f.split("/")[0] + ("/" + f.split("/")[1] if f.startswith("osfmk/") else "")


sites = collections.defaultdict(lambda: {"rules": set(), "dirs": set(), "n": 0, "funcs": set()})
puns = collections.defaultdict(lambda: {"kinds": set(), "n": 0, "funcs": set()})
allsites = collections.defaultdict(lambda: {"rules": set(), "dirs": set(), "n": 0, "funcs": set()})
stat = collections.Counter()
asm = collections.Counter()
for root, _, files in os.walk(os.path.join(out, "ups-" + STAGE)):
    for fn in files:
        for line in open(os.path.join(root, fn)):
            p = line.rstrip("\n").split("\t")
            if p[0] == "UPS":
                _, rule, d, loc, func = p
                f, ln, _col = loc.rsplit(":", 2)
                # 向き all (UPSCAN_ALL=1。番地らしい値でない所) は別に数える: 起点の漏れの候補
                s = (allsites if d == "all" else sites)[(norm(f), int(ln))]
                s["rules"].add(rule)
                s["dirs"].add(d)
                s["n"] += 1
                s["funcs"].add(func)
            elif p[0] == "UPPUN":
                _, kind, loc, func = p
                f, ln, _col = loc.rsplit(":", 2)
                s = puns[(norm(f), int(ln))]
                s["kinds"].add(kind)
                s["n"] += 1
                s["funcs"].add(func)
            elif p[0] == "UPASM":
                asm[p[1]] += 1
            elif p[0] == "UPSTAT":
                for kv in p[2:]:
                    k, v = kv.split("=")
                    stat[k] += int(v)

with open(os.path.join(out, f"sites-{STAGE}.tsv"), "w") as w:
    for (f, ln), s in sorted(sites.items()):
        w.write(f"{f}:{ln}\t{','.join(sorted(s['rules']))}\t{','.join(sorted(s['dirs']))}\t{s['n']}\t"
                f"{' '.join(sorted(s['funcs'])[:3])}\n")
with open(os.path.join(out, f"puns-{STAGE}.tsv"), "w") as w:
    for (f, ln), s in sorted(puns.items()):
        w.write(f"{f}:{ln}\t{','.join(sorted(s['kinds']))}\t{s['n']}\t{' '.join(sorted(s['funcs'])[:3])}\n")

allonly = {k: v for k, v in allsites.items() if k not in sites}
with open(os.path.join(out, f"allonly-{STAGE}.tsv"), "w") as w:
    for (f, ln), s in sorted(allonly.items()):
        w.write(f"{f}:{ln}\t{','.join(sorted(s['rules']))}\t{s['n']}\t{' '.join(sorted(s['funcs'])[:3])}\n")

print(f"\n== 上位ビットに効く演算: 箇所 {len(sites)} (命令 {sum(s['n'] for s in sites.values())})")
if allonly:
    print(f"  (UPSCAN_ALL: 番地らしい値でない所だけの、定数の形の規則の箇所 {len(allonly)}。allonly-{STAGE}.tsv)")
silent = [k for k, s in sites.items() if s["rules"] & {"scmp", "andmix", "lshrhi", "cmphi"}]
print(f"  静かに壊れうる規則 (scmp、andmix、lshrhi、cmphi) の箇所 {len(silent)}、"
      f"うち機種依存でないもの {sum(1 for f, _ in silent if area(f) not in ('機種依存', 'その他'))}")
by_rule = collections.Counter()
for s in sites.values():
    for r in s["rules"]:
        by_rule[r] += 1
print("  規則ごと (箇所): " + ", ".join(f"{r} {n}" for r, n in by_rule.most_common()))
by_area = collections.Counter(area(f) for f, _ in sites)
print("  場所ごと (箇所): " + ", ".join(f"{a} {n}" for a, n in by_area.most_common(14)))
nonpack = [k for k, s in sites.items() if s["rules"] != {"pack"}]
print(f"  pack だけの箇所を除くと {len(nonpack)}、うち機種依存でないもの "
      f"{sum(1 for f, _ in nonpack if area(f) not in ('機種依存', 'その他'))}")

print("\n== 既に見つけた箇所を拾えたか")
hit_fix = 0
for name, kind, f, needles in KNOWN:
    path = os.path.join(tree, f)
    lines = []
    try:
        src = open(path, encoding="utf-8", errors="replace").read().split("\n")
    except OSError:
        print(f"  [{kind}] {name}: ファイルが無い {f}")
        continue
    if needles == ["*"]:
        found = [(ln, s) for (ff, ln), s in sites.items() if ff == f]
        lines = sorted(ln for ln, _ in found)
    else:
        for i, l in enumerate(src, 1):
            if any(n in l for n in needles):
                lines.append(i)
        found = [(ln, sites[(f, ln)]) for ln in lines if (f, ln) in sites]
    mark = "拾えた" if found else "拾えない"
    if kind == "fix" and found:
        hit_fix += 1
    detail = "; ".join(f"{ln}:{','.join(sorted(s['rules']))}({','.join(sorted(s['dirs']))})" for ln, s in found[:4])
    print(f"  [{kind}] {name}: {mark} (行 {lines[:4]}) {detail}")
nfix = sum(1 for k in KNOWN if k[1] == "fix")
print(f"  直した箇所 {nfix} のうち {hit_fix} を拾えた")

print(f"\n== 案 A の見積もり: ptrtoint {stat['ptrtoint']}、inttoptr {stat['inttoptr']}、定数式の ptrtoint {stat['cptrtoint']}、"
      f"整数を返すインラインアセンブリ {stat['asm']}")
pa = collections.Counter(area(f) for f, _ in puns)
print(f"  ポインタの欄を整数で読み書きする所 (pun): 箇所 {len(puns)} (命令 {sum(s['n'] for s in puns.values())}); "
      + ", ".join(f"{a} {n}" for a, n in pa.most_common(10)))
print("  整数を返すインラインアセンブリ (多い順): " + "; ".join(f"{a!r} {n}" for a, n in asm.most_common(12)))
