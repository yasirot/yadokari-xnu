#!/usr/bin/env python3
# E10 段取り 3: gsaudit の出力をまとめる。
#   python3 -I gsreport.py <出力>... <キャッシュの .map>
# 数えの表 (出力ごとの列。最初が「前」、最後が「後」)、後の出力について: 書き換えるサイトのアドレスの形と「届く」の内訳、
# 書き換えない %gs の命令の分け方と本物の形、XED だけが見る %gs、jump table の中の TSD の形、syscall のデータと見たもの、
# デコーダーの長さの食い違い。
import bisect, collections, os, sys

PFX = {0x66, 0x67, 0xF0, 0xF2, 0xF3, 0x2E, 0x36, 0x3E, 0x26, 0x64, 0x65}
TSD_MIN, TSD_MAX = -0x100, 0x1800  # gstramp.h の GS_TSD_DISP_MIN / MAX


def counts(path):
    c = collections.Counter()
    for l in open(path):
        if l.startswith("C "):
            _, g, k, v = l.split()
            c[(g, k)] += int(v)
    return c


def items(path, tag):
    for l in open(path):
        if l.startswith(tag + " "):
            yield l.split()


args = sys.argv[1:]
mapfile = args.pop() if args and args[-1].endswith(".map") else None
names = []
if mapfile:
    cur = None
    for l in open(mapfile, errors="replace"):
        if l.startswith("/"):
            cur = l.strip()
        elif cur and "__TEXT 0x" in l:
            a, b = l.split()[1], l.split()[3]
            names.append((int(a, 16), int(b, 16), cur))
    names.sort()


def image(va):
    i = bisect.bisect_right(names, (va, 1 << 64, "")) - 1
    if i >= 0 and names[i][0] <= va < names[i][1]:
        return names[i][2].rsplit("/", 1)[-1]
    return "dyld?" if va < 0x7FF000000000 else "?"


def shape(h):
    """命令のバイト列 (16 進) から、接頭辞と opcode の鍵、アドレスの形、絶対番地の変位"""
    b = bytes.fromhex(h)
    i = 0
    pf = []
    while i < len(b) and b[i] in PFX:
        pf.append(b[i])
        i += 1
    rex = 0
    if i < len(b) and b[i] & 0xF0 == 0x40:
        rex = b[i]
        i += 1
    if i >= len(b):
        return "?", "?", None
    op = [b[i]]
    i += 1
    if op[0] == 0x0F and i < len(b):
        op.append(b[i])
        i += 1
        if op[1] in (0x38, 0x3A) and i < len(b):
            op.append(b[i])
            i += 1
    if i >= len(b) or (op[0] < 0x40 and op[0] & 7 >= 4 and op[0] != 0x0F) or 0x50 <= op[0] < 0x60 or 0x90 <= op[0] < 0xC0 and op[0] not in (0x8C,):
        return "".join("%02x" % x for x in pf if x != 0x65) + "".join("%02x" % x for x in op), "nomodrm", None
    m = b[i]
    i += 1
    mod, reg, rm = m >> 6, (m >> 3) & 7, m & 7
    disp = None
    if mod == 3:
        form = "reg"
    elif rm == 4:
        if i >= len(b):
            return "?", "?", None
        s = b[i]
        i += 1
        idx = ((s >> 3) & 7) | (8 if rex & 2 else 0)
        base = s & 7
        if base == 5 and mod == 0:
            disp = int.from_bytes(b[i:i + 4], "little", signed=True) if i + 4 <= len(b) else None
            form = "abs" if idx == 4 else "abs+idx*%d" % (1 << (s >> 6))
        else:
            form = ("base" if idx == 4 else "base+idx") + ["", "+d8", "+d32"][mod]
            if base == 5 and not rex & 1:
                form = "rbp" + form[4:]
            if base == 4 and not rex & 1:
                form = "rsp" + form[4:]
    elif rm == 5 and mod == 0:
        form = "rip"
    else:
        form = "base" + ["", "+d8", "+d32"][mod]
        if rm == 5 and not rex & 1:
            form = "rbp" + ["", "+d8", "+d32"][mod]
    key = "".join("%02x" % x for x in pf if x != 0x65) + ("REX%x " % rex if rex else "") + "".join("%02x" % x for x in op)
    if op[0] in (0x80, 0x81, 0x83, 0xC6, 0xC7, 0xF6, 0xF7, 0xFE, 0xFF):
        key += "/%d" % reg
    return key, form, disp


def tsd_shaped(form, disp):
    """gstramp.c の gs_tsd_shaped と同じ: 絶対番地 (添字つきも) で変位が範囲の中、または base [+idx] で変位なし"""
    if form.startswith("abs"):
        return disp is not None and TSD_MIN <= disp < TSD_MAX
    return form in ("base", "base+idx")


outs = args
cs = [counts(p) for p in outs]
after = outs[-1]
print("== 数え (列: " + "、".join(os.path.basename(p) for p in outs) + ")")
print("   0x65 のバイト: g_a 書き換える命令の接頭辞、g_b 別の命令の中、g_cgs x86dec は %gs の命令と読むが書き換えない (命令ごと)、")
print("   g_none どの命令にも入らない。_tab は jump table の中、_xedok は XED も同じ命令で %gs のメモリを使う")
keys = sorted({k for c in cs for _, k in c})
for g in ("dsc", "dyld"):
    print("-- %s" % g)
    for k in keys:
        if any(c[(g, k)] for c in cs):
            print("  %-18s" % k + "".join("%14d" % c[(g, k)] for c in cs))

print("\n== 書き換えるサイト (後): アドレスの形 × 制御の流れで届くか")
t = collections.Counter()
odd = []
for f in items(after, "A"):
    _, fi, off, va, ln, how, src, tab, xok, reach, ic, h = f
    key, form, disp = shape(h)
    ts = tsd_shaped(form, disp)
    t[(form, ts, reach)] += 1
    if reach == "0" and not ts or tab == "1" or xok == "0":
        odd.append((image(int(va)), "%#x" % int(va), "file%s+%#x" % (fi, int(off)), how + src, ic, h,
                    "tab" if tab == "1" else "", "xed-disagree" if xok == "0" else "", "reach" if reach == "1" else "unreached"))
for (form, ts, reach), n in sorted(t.items(), key=lambda x: -x[1]):
    print("  %7d  %-14s %-10s %s" % (n, form, "TSD-shaped" if ts else "other", "届く" if reach == "1" else "届かない"))
print("-- 怪しいサイト (届かず TSD の形でない、jump table の中、XED と合わない): %d 個" % len(odd))
for o in sorted(odd):
    print("  " + " ".join(o))
print("-- 届かない書き換えるサイト (例外の landing pad など。形ごと)")
ur = collections.Counter()
for f in items(after, "A"):
    if f[9] == "0":
        ur[(f[10], f[11][:12], image(int(f[3])))] += 1
for k, n in ur.most_common(12):
    print("  %4d %s" % (n, " ".join(k)))

print("\n== x86dec が %gs の命令と読むが書き換えない (後、命令ごと)")
u = collections.Counter()
nomem = collections.Counter()
real = collections.defaultdict(list)
tabgs = collections.defaultdict(list)
for f in items(after, "U"):
    _, fi, off, va, ln, how, cls, reach, xl, xlen, gsmem, ic, h, ctx = f
    u[(cls, how)] += 1
    if cls == "nomem":
        nomem[(ic, reach)] += 1
    key, form, disp = shape(h)
    if cls == "real":
        real[(ic, key, form, int(ln), tsd_shaped(form, disp), how)].append((reach, image(int(va)), "%#x" % int(va), h))
    if cls == "tab" and gsmem == "1" and tsd_shaped(form, disp):
        tabgs[(ic, form, h)].append(image(int(va)))
print("  分け方 (hostfs の判断: U 書き換えない形、T jump table の中、S TSD の形でない、O 重なり、- 候補にしない)")
for (cls, how), n in sorted(u.items(), key=lambda x: (x[0][0], -x[1])):
    print("  %-8s %s %6d" % (cls, how, n))
print("-- 「nomem」(XED も同じ命令を見るが %%gs のメモリを使わない。接頭辞は意味が無い) の命令: 届く %d 個" %
      sum(n for (ic, r), n in nomem.items() if r == "1"))
print("  " + "、".join("%s %d%s" % (ic, n, "(届く)" if r == "1" else "") for (ic, r), n in nomem.most_common(16)))
print("-- 「real」(表の外、XED も同じ所に同じ長さの命令を見て %%gs のメモリを使う) の形: %d 種類" % len(real))
for (ic, key, form, ln, ts, how), v in sorted(real.items(), key=lambda x: -len(x[1])):
    nr = sum(1 for r in v if r[0] == "1")
    ex = "; ".join("%s %s %s%s" % (r[1], r[2], r[3], "" if r[0] == "1" else "(届かない)") for r in v[:2])
    print("  %4d (届く %d) %s %-9s %-12s %-12s len %2d %-10s 例: %s" % (len(v), nr, how, ic, key, form, ln,
                                                                     "TSD-shaped" if ts else "", ex))
print("-- jump table の中で XED が %%gs のメモリの命令と見て TSD の形のもの (隠れた本物の疑い): %d 種類" % len(tabgs))
for (ic, form, h), v in sorted(tabgs.items(), key=lambda x: -len(x[1]))[:20]:
    print("  %4d %-8s %-10s %s %s" % (len(v), ic, form, h, ",".join(sorted(set(v))[:4])))

print("\n== XED だけが %gs のメモリの命令と見る所 (後、表の外、書き換えたサイトの先頭でない)")
xg = collections.Counter()
for f in items(after, "XG"):
    _, fi, off, va, ln, ic, reach, rel, dl, h = f
    key, form, disp = shape(h)
    xg[(ic, form, tsd_shaped(form, disp), reach, rel == "0")] += 1
for (ic, form, ts, reach, same), n in xg.most_common():
    print("  %5d %-9s %-14s %-10s %-8s %s" % (n, ic, form, "TSD-shaped" if ts else "", "届く" if reach == "1" else "届かない",
                                             "x86dec も同じ所に命令" if same else "x86dec では別の命令の中か無い"))
xgt = collections.Counter()
for f in items(after, "XGT"):
    _, fi, off, va, ln, ic, h = f
    key, form, disp = shape(h)
    xgt[(ic, form, tsd_shaped(form, disp))] += 1
print("-- 表の中 (XGT): %d 個" % sum(xgt.values()))
for (ic, form, ts), n in xgt.most_common(10):
    print("  %5d %-9s %-14s %s" % (n, ic, form, "TSD-shaped" if ts else ""))

print("\n== x86dec では別の命令の中だが XED はそこから %gs のメモリの命令を見る 0x65 (BX)")
for f in items(after, "BX"):
    _, fi, off, va, tab, reach, rel, h86, hx = f
    print("  %s %#x tab=%s %s x86dec の命令 %s (0x65 は +%s) XED %s" % (image(int(va)), int(va), tab,
                                                                      "届く" if reach == "1" else "届かない", h86, rel, hx))

print("\n== どの命令にも入らない 0x65 (表の外、N)")
nn = collections.Counter()
for f in items(after, "N"):
    _, fi, off, va, reach, xl, gsmem, ctx = f
    nn[(image(int(va)), reach, gsmem)] += 1
for (im, reach, gsmem), n in nn.most_common():
    print("  %4d %s %s XED の %%gs のメモリ=%s" % (n, im, "届く" if reach == "1" else "届かない", gsmem))

print("\n== 0F 05 で書き換えないが x86dec が命令の境に見たもの / 怪しいもの (後)")
for f in items(after, "Y"):
    _, fi, off, va, cls, tab, xsys, reach, h = f
    print("  %s %s %#x file%s+%#x tab=%s xed-syscall=%s %s 前の 16 バイト+: %s" % (
        cls, image(int(va)), int(va), fi, int(off), tab, xsys, "届く" if reach == "1" else "届かない", h))

print("\n== x86dec と XED の長さの食い違い (後、表の外)")
for f in items(after, "XL"):
    _, fi, off, va, l1, l2, h = f
    print("  %s %#x x86dec %s XED %s %s" % (image(int(va)), int(va), l1, l2, h))
