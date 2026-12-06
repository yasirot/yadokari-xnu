# SPDX-License-Identifier: MIT
"""
E12 (internal/design/redzone-veh.md の「次の実験」の B): 共有キャッシュ (x86_64) を関数ごとに読み、フォルトを VEH で受けた時に
red zone を守るトランポリンが要る所を静的に数える。起動しない。

関数の区切りは LC_FUNCTION_STARTS (セクションの端で切る)。命令は capstone の lite (Intel の書き方の文字列) で読み、
operand を文字列から取る (checkops.py が detail と比べる)。jump table は hostfs.c と同じ見つけ方 (lea 表(%rip) と間接の
jmp、表の先頭からの相対の int32) で見つけ、表のバイトを飛ばして読み直し、表の飛び先を間接の jmp の行き先にする。

1 関数の調べ:
  前向き: rsp の関数の入口からのずれ (sp)、rbp の入口からのずれ (bp)、k = rbp - rsp (正確か下限か)。
          and rsp,imm と sub rsp,reg は rsp を下げるだけなので k を下限として残す。rbp が rsp から作られていない所では
          rbp は普通のポインター。
  red zone の使用: base が rsp で変位が負 (index があれば範囲が分からない: rzunk)、base が rbp で k + 変位 が負。
  後ろ向き: red zone の 128 バイトの生存 (1 バイト 1 ビット、命令の前の rsp からの位置)。push / pop / add / sub / lea /
          mov rsp,rbp / leave の rsp のずれで移す。call と関数の出口 (ret、外への jmp、rsp が入口と同じ所の間接の jmp) では
          空。間接の jmp で表が無いものは、red zone を使う関数でだけ「全部生きている」と見る (別の欄に数える)。
  前向き: その位置までに書いたかもしれない red zone のバイト (W)。生存と W の積 (LW) が空でない所を「red zone が生きて
          いる」とする (入口や call の後のごみを読む不正確さを外す)。
  守る所 (site): LW が空でない命令のうち、スタックでないメモリ (base が rsp でも rsp から作った rbp でもない。rip 相対と
          gs: / fs: を含む) を読み書きするもの。lea、nop、prefetch は数えない。

  python rzscan.py <キャッシュの本体> --jobs N --out 結果.jsonl [--sites 一覧.txt]    (全部。--sites で site の番地の一覧も)
  python rzscan.py <キャッシュの本体> --image 名前の末尾 [--func 記号か 0x番地] (1 image か 1 関数。関数なら注釈付きで出す)
"""
import heapq, json, os, re, sys, time

import capstone

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dsc

ALL = (1 << 128) - 1
RSP = {"rsp", "esp", "sp", "spl"}
RBP = {"rbp", "ebp", "bp", "bpl"}
PFX = {"rep", "repe", "repz", "repne", "repnz", "lock", "bnd", "notrack", "xacquire", "xrelease", "data16"}
SIZES = {"byte": 1, "word": 2, "dword": 4, "qword": 8, "xword": 10, "tbyte": 10, "xmmword": 16, "ymmword": 32,
         "zmmword": 64}
MEMRE = re.compile(r"(?:(\w+) ptr )?(?:([cdefgs]s):)?\[([^\]]*)\]")
REG16 = {"ax", "bx", "cx", "dx", "si", "di", "bp", "sp", "r8w", "r9w", "r10w", "r11w", "r12w", "r13w", "r14w", "r15w"}
# メモリが最初の operand でも読むだけ
READ_FIRST = {"cmp", "test", "bt", "push", "call", "jmp", "mul", "imul", "div", "idiv", "ptwrite", "clflush",
              "clflushopt", "clwb", "ldmxcsr", "vldmxcsr", "fldcw", "fldenv", "frstor", "fxrstor", "fxrstor64", "xrstor",
              "xrstor64", "xrstors", "xrstors64", "fld", "fild", "fbld", "fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr",
              "fcom", "fcomp", "fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr", "ficom", "ficomp", "lgdt", "lidt",
              "lldt", "ltr", "lmsw", "verr", "verw", "invlpg"}
# メモリが最初の operand なら、その大きさを丸ごと書くだけ (前の値を読まない)。mov* / vmov* と set* は別に見る
PURE_STORE = {"movbe", "pextrb", "pextrw", "pextrd", "pextrq", "vpextrb", "vpextrw", "vpextrd", "vpextrq", "extractps",
              "vextractps", "vextractf128", "vextracti128", "vextractf32x4", "vextractf64x2", "vextractf32x8",
              "vextractf64x4", "vextracti32x4", "vextracti64x2", "vextracti32x8", "vextracti64x4", "stmxcsr",
              "vstmxcsr", "fnstcw", "fstcw", "fnstsw", "fstsw", "fst", "fstp", "fist", "fistp", "fisttp", "fbstp",
              "fnsave", "fsave", "fnstenv", "fstenv", "fxsave", "fxsave64", "sgdt", "sidt", "sldt", "str", "smsw", "pop",
              "cvtps2ph", "vcvtps2ph"}
NOACC = {"lea", "nop", "prefetch", "prefetchw", "prefetcht0", "prefetcht1", "prefetcht2", "prefetchnta", "prefetchwt1",
         "endbr64", "endbr32"}
TERM = {"ret", "retf", "retfq", "iret", "iretd", "iretq", "sysret", "sysretq", "ud2", "ud1", "ud0", "hlt", "int3", "int",
        "int1", "into"}
VNOT = {"vzeroupper", "vzeroall", "verr", "verw", "vmcall", "vmlaunch", "vmresume", "vmxoff", "vmxon", "vmread",
        "vmwrite", "vmptrld", "vmptrst", "vmclear", "vmfunc"}
IMPLICIT_MEM = {"xlatb", "maskmovdqu", "vmaskmovdqu", "maskmovq"}  # 文字列に出ないメモリ ([rbx+al]、[rdi])


def parse_int(s):
    try:
        return int(s, 0)
    except ValueError:
        return None


def parse_mem(sz, seg, inner):
    """(base, index があるか, disp)。base は 'sp' 'bp' 'rip' 'o' (ほか)"""
    base = None
    idx = False
    disp = 0
    for t in inner.replace(" - ", " + -").split(" + "):
        t = t.strip()
        if not t:
            continue
        if t[0] in "-0123456789":
            v = parse_int(t)
            if v is not None:
                disp += v
            continue
        if "*" in t:
            idx = True
        elif base is None:
            base = t
        else:
            idx = True
    if base in RSP:
        b = "sp"
    elif base in RBP:
        b = "bp"
    elif base in ("rip", "eip"):
        b = "rip"
    else:
        b = "o"
    return b, idx, disp


class Ins:
    __slots__ = ("a", "n", "mn", "op", "cls", "tgt", "spe", "bpe", "mems", "ymm", "vz", "sys")


_cache = {}


def classify(a, n, mnem, ops):
    """1 命令を分ける。cls: 0 ふつう、1 jmp (直接)、2 jcc / loop、3 call、4 終わり (ret ud2 hlt int3)、5 間接の jmp、
    6 jmp [rip+x] (GOT を通した末尾の呼び)、7 syscall、8 読めないバイト"""
    key = (mnem, ops)
    r = _cache.get(key)
    if r is None:
        r = _classify(mnem, ops)
        if len(_cache) > 400000:
            _cache.clear()
        _cache[key] = r
    i = Ins()
    i.a, i.n, i.mn, i.op = a, n, mnem, ops
    i.cls, i.tgt, i.spe, i.bpe, i.mems, i.ymm, i.vz, i.sys = r
    return i


def _classify(mnem, ops):
    words = mnem.split()
    base = words[-1]
    for w in words[:-1]:
        if w not in PFX:
            base = mnem
    cls, tgt, spe, bpe, ymm, vz, sy = 0, None, None, None, 0, False, False
    if mnem == ".byte":
        return (8, None, None, None, (), 0, False, False)
    opl = ops.split(", ") if ops else []
    first = opl[0] if opl else ""
    # 分岐
    if base == "jmp":
        v = parse_int(ops)
        if v is not None:
            cls, tgt = 1, v
        elif ops.startswith("qword ptr [rip"):
            cls = 6
        else:
            cls = 5
    elif base[0] == "j" or base.startswith("loop"):
        v = parse_int(ops)
        cls, tgt = 2, v
    elif base == "call":
        cls = 3
        tgt = parse_int(ops)
    elif base in TERM:
        cls = 4
    elif base == "syscall":
        cls, sy = 7, True
    # 1: ymm / zmm を使う (VEX.256 / EVEX)、2: VEX / EVEX の命令 (VEX.128 も上半分を 0 にするので XINUSE を立てうる)
    ymm = 0
    if "ymm" in ops or "zmm" in ops:
        ymm |= 1
    if base[0] == "v" and base not in VNOT:
        ymm |= 2
    if base in ("vzeroupper", "vzeroall"):
        vz = True
    # メモリの operand
    mems = []
    if base not in NOACC and not base.startswith("prefetch"):
        for k, o in enumerate(opl):
            if "[" not in o:
                continue
            m = MEMRE.search(o)
            if not m:
                continue
            sz = SIZES.get(m.group(1), 0) if m.group(1) else 0
            b, idx, disp = parse_mem(sz, m.group(2), m.group(3))
            if k == 0 and len(opl) >= 1 and base not in READ_FIRST and not (cls in (1, 2, 3, 5, 6)):
                masked = "{k" in ops
                if (base.startswith("mov") or base.startswith("vmov") or base.startswith("set") or base in PURE_STORE
                        or base.startswith("stos")) and not masked and not base.startswith("vmovmsk"):
                    rw = 2
                else:
                    rw = 3
            else:
                rw = 1
            mems.append((b, idx, disp, sz, rw, m.group(2) or ""))
        if base in IMPLICIT_MEM:
            mems.append(("o", True, 0, 0, 3, ""))
    # rsp と rbp の変化
    ro = base in ("cmp", "test", "bt", "push")
    if base.startswith("push"):
        spe = ("d", -2 if (first in REG16 or first.startswith("word ptr")) else -8)
    elif base.startswith("pop"):
        spe = ("u",) if first in RSP else ("d", 2 if (first in REG16 or first.startswith("word ptr")) else 8)
        if first in RBP:
            bpe = ("u",)
    elif base == "leave":
        spe = ("leave",)
    elif base == "enter":
        spe = ("u",)
    elif cls == 0 and first in RSP and not ro:
        src = opl[1] if len(opl) > 1 else ""
        if base == "sub":
            v = parse_int(src)
            spe = ("d", -v) if v is not None else ("lb",)
        elif base == "add":
            v = parse_int(src)
            spe = ("d", v) if v is not None else ("u",)
        elif base == "lea":
            m = MEMRE.search(src)
            b, idx, disp = parse_mem(0, None, m.group(3)) if m else ("o", True, 0)
            if b == "sp" and not idx:
                spe = ("d", disp)
            elif b == "bp" and not idx:
                spe = ("rbp", disp)
            else:
                spe = ("u",)
        elif base == "mov" and src == "rbp":
            spe = ("rbp", 0)
        elif base == "and":
            spe = ("lb",)
        else:
            spe = ("u",)
    elif base in ("xchg", "xadd", "cmpxchg") and any(o in RSP for o in opl):
        spe = ("u",)
    if bpe is None and cls == 0 and first in RBP and not ro and not base.startswith("pop"):
        src = opl[1] if len(opl) > 1 else ""
        if base == "mov" and src == "rsp":
            bpe = ("rsp", 0)
        elif base == "lea":
            m = MEMRE.search(src)
            b, idx, disp = parse_mem(0, None, m.group(3)) if m else ("o", True, 0)
            bpe = ("rsp", disp) if b == "sp" and not idx else ("u",)
        else:
            bpe = ("u",)
    elif bpe is None and base in ("xchg", "xadd", "cmpxchg") and any(o in RBP for o in opl[1:]):
        bpe = ("u",)
    return (cls, tgt, spe, bpe, tuple(mems), ymm, vz, sy)


def bits(lo, hi):
    """rsp からの位置 [lo, hi) のうち red zone [-128, 0) に入る分のビット"""
    lo = max(lo, -128)
    hi = min(hi, 0)
    if lo >= hi:
        return 0
    return ((1 << (hi - lo)) - 1) << (lo + 128)


def shift_back(L, d):
    """命令の後の rsp からの集合 L を、命令の前の rsp からに直す (rsp_after = rsp_before + d)"""
    if d > 0:
        return (L << d) & ALL
    if d < 0:
        return L >> (-d)
    return L


def shift_fwd(W, d):
    """命令の前の rsp からの集合を後の rsp からに直す"""
    if d > 0:
        return W >> d
    if d < 0:
        return (W << (-d)) & ALL
    return W


def mask_str(m):
    if not m:
        return "-"
    lo = (m & -m).bit_length() - 1 - 128
    hi = m.bit_length() - 128
    return "[%d,%d)%s" % (lo, hi, "" if m == bits(lo, hi) else "*")


# --- 1 関数 ---

def find_tables(code, base, lo, hi, insns):
    """jump table: [(先頭, 終わり, [飛び先...])]。位置はキャッシュの番地"""
    if not any(i.cls == 5 for i in insns):
        return []
    cands = []
    for i in insns:
        if i.mn == "lea" and "[rip + " in i.op or (i.mn == "lea" and "[rip - " in i.op):
            m = MEMRE.search(i.op)
            if not m:
                continue
            _, _, disp = parse_mem(0, None, m.group(3))
            t = i.a + i.n + disp
            if i.a < t < hi and t % 4 == 0:
                cands.append(t)
    out = []
    for t in sorted(set(cands)):
        m = 0
        tg = []
        while t + 4 * (m + 1) <= hi:
            o = t + 4 * m - base
            e = int.from_bytes(code[o:o + 4], "little", signed=True)
            dst = t + e
            if dst < lo or dst >= hi or t <= dst < t + 4 * (m + 1):
                break
            tg.append(dst)
            m += 1
        if m >= 2:
            out.append((t, t + 4 * m, tg))
    return out


def decode(md, code, base, lo, hi, skip):
    """[lo, hi) を読む。skip (表) の範囲は飛ばす"""
    out = []
    spans = []
    cur = lo
    for s, e, _ in sorted(skip):
        if s > cur:
            spans.append((cur, min(s, hi)))
        cur = max(cur, e)
    if cur < hi:
        spans.append((cur, hi))
    for s, e in spans:
        if e <= s:
            continue
        for a, n, mn, op in md.disasm_lite(code[s - base:e - base], s):
            out.append(classify(a, n, mn, op))
    return out


class FRes:
    """1 関数の結果"""
    fetch = live_rzw = live_frame = 0
    groups = ()


def analyze(md, code, base, lo, hi, want_detail=False):
    insns = decode(md, code, base, lo, hi, [])
    tabs = find_tables(code, base, lo, hi, insns)
    if tabs:
        insns = decode(md, code, base, lo, hi, tabs)
    # 大きなフレーム: mov eax, N; call ___chkstk_darwin; sub rsp, rax (___chkstk_darwin は rax を変えない)
    for k in range(2, len(insns)):
        i = insns[k]
        if i.mn == "sub" and i.op == "rsp, rax" and insns[k - 1].cls == 3 and insns[k - 2].mn == "mov" and \
                insns[k - 2].op.startswith(("eax, ", "rax, ")):
            v = parse_int(insns[k - 2].op[5:])
            if v is not None:
                i.spe = ("d", -v)
    r = FRes()
    r.nins = len(insns)
    r.undec = sum(i.n for i in insns if i.cls == 8)
    r.ntab = len(tabs)
    r.tabspans = [(s0, e0) for s0, e0, _ in tabs]
    r.tabbytes = sum(e - s for s, e, _ in tabs)
    r.rz_sp = r.rz_bp = r.rz_unk = r.rz_below = r.rz_idx = 0
    r.unres_rz = r.unres = r.entry_live = 0
    r.sites = []
    r.sites_cons = []
    r.detail = None
    r.nonstack = 0
    r.rspunk = 0
    N = len(insns)
    # 詰め物: 関数の終わりの nop / int3 / 00 00 の並び (その前が終わりの命令か表のとき)
    j = N
    while j > 0 and (insns[j - 1].mn in ("nop", "int3") or (insns[j - 1].mn == "add" and insns[j - 1].op == "byte ptr [rax], al")):
        j -= 1
    pad = sum(i.n for i in insns[j:])
    prev_ok = j == 0 or insns[j - 1].cls in (1, 4, 5, 6) or (tabs and insns[j - 1].a < max(e for _, e, _ in tabs) <= insns[j].a if j < N else False)
    if j < N and tabs:
        tend = max(e for _, e, _ in tabs)
        if insns[j].a >= tend and (j == 0 or insns[j - 1].a < tend):
            prev_ok = True
    r.pad = (pad if prev_ok else 0, insns[j].a if j < N else hi)
    r.pad_after = (pad if (not prev_ok and j > 0 and insns[j - 1].cls == 3) else 0)
    if N == 0:
        return r, insns
    idx = {i.a: k for k, i in enumerate(insns)}
    tabtg = sorted({t for _, _, tg in tabs for t in tg if t in idx})
    tmap = {s0: sorted({t for t in tg if t in idx}) for s0, _, tg in tabs}
    # 後続
    succ = [None] * N
    for k, i in enumerate(insns):
        c = i.cls
        s = []
        ex = False  # 出口 (生存は空)
        un = False  # 分からない間接の jmp
        if c in (0, 3, 7, 8):
            if k + 1 < N and insns[k + 1].a == i.a + i.n:
                s.append(k + 1)
            else:
                ex = True
        elif c == 2:
            if k + 1 < N and insns[k + 1].a == i.a + i.n:
                s.append(k + 1)
            if i.tgt is not None and i.tgt in idx:
                s.append(idx[i.tgt])
            else:
                ex = True
        elif c == 1:
            if i.tgt in idx:
                s.append(idx[i.tgt])
            else:
                ex = True
        elif c in (4, 6):
            ex = True
        elif c == 5:
            if tabtg:
                # 直前 (12 命令以内) の lea 表(%rip) の表の飛び先。見つからなければ関数のすべての表の飛び先
                own = None
                for j in range(k - 1, max(k - 13, -1), -1):
                    p = insns[j]
                    if p.mn == "lea" and ("[rip + " in p.op or "[rip - " in p.op):
                        m = MEMRE.search(p.op)
                        t = p.a + p.n + parse_mem(0, None, m.group(3))[2] if m else None
                        if t in tmap:
                            own = tmap[t]
                            break
                s.extend(idx[t] for t in (own if own is not None else tabtg))
            else:
                un = True  # rsp が入口と同じなら末尾の呼びとして後で外す
        succ[k] = (s, ex, un)
    # 前向き: sp、bp、k
    UNV = object()
    st = [UNV] * N
    st[0] = (0, None, None, True, False)
    visits = [0] * N
    work = [0]

    # 入口 (k=0) から流す。表の飛び先と関数の中への直接の分岐のほかに入り方は無いと見る
    def step(s, i):
        sp, bp, kk, kx, bpd = s
        e = i.spe
        if e is not None:
            t = e[0]
            if t == "d":
                d = e[1]
                sp = sp + d if sp is not None else None
                kk = kk - d if kk is not None else None
            elif t == "lb":
                sp = None
                kx = False
            elif t == "rbp":
                sp = bp + e[1] if bp is not None else None
                kk, kx = -e[1], True
            elif t == "leave":
                sp = bp + 8 if bp is not None else None
                bp, kk, bpd = None, None, False
            else:
                sp, kk = None, None
        b = i.bpe
        if b is not None:
            if b[0] == "rsp":
                bp = sp + b[1] if sp is not None else None
                kk, kx, bpd = b[1], True, True
            else:
                bp, kk, bpd = None, None, False
        return (sp, bp, kk, kx, bpd)

    def merge(a, b):
        if a is UNV:
            return b
        sp = a[0] if a[0] == b[0] else None
        bp = a[1] if a[1] == b[1] else None
        if a[2] is None or b[2] is None:
            kk, kx = None, True
        elif a[2] == b[2] and a[3] == b[3]:
            kk, kx = a[2], a[3]
        else:
            kk, kx = min(a[2], b[2]), False
        return (sp, bp, kk, kx, a[4] and b[4])

    while work:
        k = work.pop()
        visits[k] += 1
        s = st[k]
        if visits[k] > 40:
            s = (None, None, None, True, False)
            st[k] = s
        out = step(s, insns[k])
        ss, ex, un = succ[k]
        for q in ss:
            m = merge(st[q], out)
            if m != st[q]:
                st[q] = m
                work.append(q)
    # 来ない命令 (詰め物、読み違い、表で入るが表が見つからない所): 何も分からない
    reach = [s is not UNV for s in st]
    for k in range(N):
        if st[k] is UNV:
            st[k] = (None, None, None, True, False)
    # 間接の jmp: rsp が入口と同じなら末尾の呼び (出口)
    for k in range(N):
        s, ex, un = succ[k]
        if un:
            if st[k][0] == 0 or step(st[k], insns[k])[0] == 0:
                succ[k] = (s, True, False)
            else:
                r.unres += 1
    # メモリの分け: rz (red zone)、below (rsp-128 より下)、frame (rsp より上)、rzunk、o (スタックでない)
    gen = [0] * N
    kill = [0] * N
    wr = [0] * N
    acc = [None] * N  # 命令ごと: 'o' があるか、red zone への書き、フレーム、rzunk
    any_rz = False
    for k, i in enumerate(insns):
        if not i.mems:
            continue
        sp, bp, kk, kx, bpd = st[k]
        cl = []
        for (b, ix, disp, sz, rw, seg) in i.mems:
            size = sz or 8
            if seg in ("gs", "fs"):
                cl.append(seg)
                continue
            if b == "sp" or (b == "bp" and kk is not None):
                off = disp if b == "sp" else kk + disp
                exact = b == "sp" or kx
                if ix or not exact:
                    # index 付き (index >= 0 と見て [off, 0) のどこか)、rsp を下げた量が分からない rbp (下限)
                    if off >= 0:
                        cl.append("frame")
                    elif ix and exact:
                        m = bits(off, 0)
                        cl.append("rzidx")
                        r.rz_idx += 1
                        any_rz = True
                        if rw != 2:
                            gen[k] |= m
                        if rw != 1:
                            wr[k] |= m
                    else:
                        cl.append("rzlb")  # 生存には入れない (数えるだけ)
                        r.rz_unk += 1
                    continue
            elif b == "bp" and bpd:
                cl.append("stk")  # rsp から作った rbp だが rsp との差が分からない (alloca の後で rsp を戻した所など)
                continue
            else:
                cl.append("rip" if b == "rip" else "o")
                continue
            if off + size <= -128:
                cl.append("below")
                r.rz_below += 1
                continue
            if off >= 0:
                cl.append("frame")
                continue
            m = bits(off, off + size)
            cl.append("rz")
            any_rz = True
            if b == "sp":
                r.rz_sp += 1
            else:
                r.rz_bp += 1
            if rw != 2:
                gen[k] |= m
            if rw != 1:
                wr[k] |= m
            if rw == 2 and sz:
                kill[k] |= m
        acc[k] = cl
    for k, i in enumerate(insns):
        if reach[k] and acc[k] and any(c in ("o", "rip", "gs", "fs") for c in acc[k]):
            r.nonstack += 1
        if i.spe is not None and i.spe[0] in ("u", "lb"):
            r.rspunk += 1
    if not any_rz and not want_detail:
        return r, insns
    # 正確な rsp のずれ (分からなければ None)
    delta = [0] * N
    for k, i in enumerate(insns):
        e = i.spe
        if e is None:
            d = 0
        elif e[0] == "d":
            d = e[1]
        elif e[0] == "rbp":
            kk = st[k][2]
            d = kk + e[1] if kk is not None and st[k][3] else None
        elif e[0] == "leave":
            kk = st[k][2]
            d = kk + 8 if kk is not None and st[k][3] else None
        else:
            d = None
        if i.cls == 3:
            d = None  # call: callee が red zone を使う
        if i.mn.startswith("push"):
            kill[k] |= bits(e[1], 0)
            wr[k] |= bits(e[1], 0)
        delta[k] = d
    # 前向き W (書いたかもしれないバイト) と YMM
    W = [None] * N
    Y = [None] * N
    W[0], Y[0] = 0, 0
    work = [0]
    while work:
        k = work.pop()
        i = insns[k]
        d = delta[k]
        w = W[k] | wr[k]
        if d is None:
            w = 0
        else:
            w = shift_fwd(w, d)
            if d > 0:
                w |= bits(-d, 0)
        y = Y[k] | i.ymm
        if i.vz or i.cls == 3:
            y = 0
        for q in succ[k][0]:
            nw = w if W[q] is None else (W[q] | w)
            ny = y if Y[q] is None else (Y[q] | y)
            if nw != W[q] or ny != Y[q]:
                W[q], Y[q] = nw, ny
                work.append(q)
    for k in range(N):
        if W[k] is None:
            W[k], Y[k] = 0, 0
    unres_here = any(succ[k][2] for k in range(N))
    if unres_here:
        r.unres_rz = 1

    def live(cons):
        Lin = [0] * N
        changed = True
        while changed:
            changed = False
            for k in range(N - 1, -1, -1):
                s, ex, un = succ[k]
                lo_ = 0
                for q in s:
                    lo_ |= Lin[q]
                if un and cons:
                    lo_ = ALL
                d = delta[k]
                if d is None:
                    v = gen[k]
                else:
                    v = gen[k] | (shift_back(lo_, d) & ~kill[k])
                if v != Lin[k]:
                    Lin[k] = v
                    changed = True
        return Lin

    Lin = live(True)
    Lin0 = live(False) if unres_here else Lin
    r.entry_live = 1 if Lin[0] else 0
    pages = 0
    branch_tg = set(tabtg)
    for i in insns:
        if i.cls in (1, 2) and i.tgt in idx:
            branch_tg.add(i.tgt)
    preds = [[] for _ in range(N)]
    for k in range(N):
        for q in succ[k][0]:
            preds[q].append(k)
    fetch = []
    for k, i in enumerate(insns):
        lw = Lin[k] & W[k]
        if not lw:
            continue
        pg = i.a >> 12
        if (i.a + i.n - 1) >> 12 != pg or any(insns[p].a >> 12 != pg for p in preds[k]):
            fetch.append(k)
    fetchset = set(fetch)
    for k, i in enumerate(insns):
        lw = Lin[k] & W[k]
        if not lw or (not acc[k] and i.cls != 7):
            continue
        cl = acc[k] or []
        kinds = [c for c in cl if c in ("o", "rip", "gs", "fs")]
        if not kinds and i.cls != 7:
            continue
        # 5 バイトに足りなければ後ろ (と前) の命令を足せるか
        fwd = back = i.n >= 5
        if not fwd:
            tot, q = i.n, k + 1
            while q < N and tot < 5:
                nq = insns[q]
                if nq.a in branch_tg or nq.a != insns[q - 1].a + insns[q - 1].n or nq.cls in (3, 7, 8) or nq.mn == "int3":
                    break
                tot += nq.n
                if nq.cls in (1, 2, 4, 5, 6):
                    break
                q += 1
            fwd = tot >= 5
            tot, q, ok = i.n, k, True
            while tot < 5 and ok:
                if insns[q].a in branch_tg or q == 0:
                    ok = False
                    break
                p = insns[q - 1]
                if p.a + p.n != insns[q].a or p.cls in (1, 3, 4, 5, 6, 7, 8):
                    ok = False
                    break
                tot += p.n
                q -= 1
            back = fwd or tot >= 5
        site = (i.a, i.n, kinds[0] if kinds else "sys", Y[k], fwd, back, k in fetchset,
                bool(Lin0[k] & W[k]))
        r.sites.append(site)
    r.fetch = len(fetch)
    # 生きている間の、スタックの読み書き (stack のページが遅れて置かれる時だけ fault しうる)
    r.live_rzw = sum(1 for k in range(N) if (Lin[k] & W[k]) and (wr[k] or insns[k].mn.startswith("push")))
    r.live_frame = sum(1 for k in range(N) if (Lin[k] & W[k]) and acc[k] and ("frame" in acc[k] or "stk" in acc[k]))
    # まとめ: red zone が生きている命令の並び (分岐の行き先と制御の移しで切る) のうち site を含むもの
    groups = []
    cur = None
    for k, i in enumerate(insns):
        lw = Lin[k] & W[k]
        brk = (not lw) or i.a in branch_tg or (cur is not None and (insns[k - 1].cls not in (0, 8) or insns[k - 1].a + insns[k - 1].n != i.a)) or i.cls in (3, 7)
        if brk:
            if cur:
                groups.append(cur)
            cur = None
        if lw and i.cls not in (3, 7):
            if cur is None:
                cur = [i.a, 0, 0]
            cur[1] += i.n
            if acc[k] and any(c in ("o", "rip", "gs", "fs") for c in acc[k]):
                cur[2] += 1
    if cur:
        groups.append(cur)
    r.groups = [g for g in groups if g[2]]
    if want_detail:
        r.detail = (st, Lin, W, Y, acc, succ, fetch)
    return r, insns


# --- 1 image ---

PADBINS = (1, 5, 16, 24, 32, 64, 128, 1 << 30)


def scan_image(c, md, name, addr, want_sites=False):
    im = dsc.Image(c, name, addr)
    fs = im.func_starts()
    syms = im.symbols()
    out = {"name": name, "text": 0, "nfunc": 0, "nins": 0, "undec": 0, "ntab": 0, "tabbytes": 0,
           "f_rz": 0, "f_rz_sp": 0, "f_rz_bp_only": 0, "f_rz_idx_only": 0, "f_rz_lb_only": 0, "rz_lb": 0,
           "f_sites": 0, "f_unres_rz": 0, "unres_rz_nonstack": 0, "f_unres": 0, "f_entry_live": 0, "f_fetch": 0, "fetch": 0, "f_rspunk": 0,
           "rz_below": 0, "nonstack": 0, "sites": 0, "sites_cons_only": 0, "s_short": 0, "s_short_fwd": 0,
           "s_short_any": 0, "s_ymm": 0, "s_vex": 0, "s_pagefunc": 0, "s_fetchpt": 0, "s_o": 0, "s_rip": 0, "s_gs": 0, "s_fs": 0,
           "s_sys": 0, "tramp": 0, "groups": 0, "g_bytes": 0, "g_short": 0, "g_tramp": 0, "live_rzw": 0,
           "live_frame": 0, "pad": 0, "pad_hist": [0] * len(PADBINS), "pad_fit": 0, "fit_sites": 0, "fit_groups": 0,
           "top": [], "dice_tab": 0, "my_tab": 0, "tab_in_dice": 0, "dice_found": 0}
    dic = im.data_in_code() if im.dic else []
    dtabs = sorted((o, l) for o, l, kind in dic if kind in (2, 3, 4, 5))
    padruns = []
    site_need = []
    group_need = []
    ftop = []
    my_tabs = []
    for seg, sect, sa, ss, fl in im.text_sects():
        code = c.rd(sa, ss)
        if code is None:
            continue
        out["text"] += ss
        starts = [a for a in fs if sa <= a < sa + ss]
        if not starts or starts[0] != sa:
            lead = code[:(starts[0] - sa) if starts else ss]
            if any(lead):
                starts = [sa] + starts
        bounds = starts + [sa + ss]
        for fi in range(len(starts)):
            lo, hi = bounds[fi], bounds[fi + 1]
            r, insns = analyze(md, code, sa, lo, hi)
            out["nfunc"] += 1
            out["nins"] += r.nins
            out["undec"] += r.undec
            out["ntab"] += r.ntab
            out["tabbytes"] += r.tabbytes
            out["nonstack"] += r.nonstack
            out["rz_below"] += r.rz_below
            out["rz_lb"] += r.rz_unk
            if r.rspunk:
                out["f_rspunk"] += 1
            if r.unres:
                out["f_unres"] += 1
            if r.ntab and dtabs:
                for s0, e0 in r.tabspans:
                    my_tabs.append((s0 - addr, e0 - s0))
            if r.pad[0]:
                padruns.append(r.pad[0])
                out["pad"] += r.pad[0]
                for b in range(len(PADBINS) - 1):
                    if PADBINS[b] <= r.pad[0] < PADBINS[b + 1]:
                        out["pad_hist"][b] += 1
            if not (r.rz_sp or r.rz_bp or r.rz_idx or r.rz_unk):
                continue
            out["f_rz"] += 1
            if want_sites:
                out.setdefault("rzfunc_list", []).append((lo, hi, syms.get(lo, "0x%x" % lo)))
            if r.rz_sp:
                out["f_rz_sp"] += 1
            elif r.rz_bp:
                out["f_rz_bp_only"] += 1
            elif r.rz_idx:
                out["f_rz_idx_only"] += 1
            else:
                out["f_rz_lb_only"] += 1
            if r.unres_rz:
                out["f_unres_rz"] += 1
                out["unres_rz_nonstack"] += r.nonstack  # 解けない jmp の先だけで来るコードは W が空なので、上限はこちら
            if r.entry_live:
                out["f_entry_live"] += 1
            if r.fetch:
                out["f_fetch"] += 1
                out["fetch"] += r.fetch
            out["live_rzw"] += r.live_rzw
            out["live_frame"] += r.live_frame
            real = [s for s in r.sites if s[7]]
            out["sites_cons_only"] += len(r.sites) - len(real)
            if real:
                out["f_sites"] += 1
                ftop.append((len(real), syms.get(lo, "0x%x" % lo)))
            for s in real:
                a, n, kind, ymm, fwd, back, fpt, _ = s
                if want_sites:
                    out.setdefault("site_list", []).append((a, n, kind, ymm, int(fwd or back), int(fpt)))
                out["sites"] += 1
                if n < 5:
                    out["s_short"] += 1
                    out["s_short_fwd"] += fwd
                    out["s_short_any"] += back
                out["s_ymm"] += ymm & 1
                out["s_vex"] += ymm != 0
                out["s_pagefunc"] += bool(r.fetch)
                out["s_fetchpt"] += fpt
                out["s_" + kind] += 1
                out["tramp"] += 18 + max(n, 5)
                site_need.append(18 + max(n, 5))
            for g in r.groups:
                out["groups"] += 1
                out["g_bytes"] += g[1]
                out["g_short"] += g[1] < 5
                out["g_tramp"] += 18 + max(g[1], 5)
                group_need.append(18 + max(g[1], 5))
    if dtabs:
        out["dice_tab"] = len(dtabs)
        out["my_tab"] = len(my_tabs)
        out["tab_in_dice"] = sum(1 for o, l in my_tabs if any(do <= o and o + l <= do + dl for do, dl in dtabs))
        out["dice_found"] = sum(1 for do, dl in dtabs if any(o < do + dl and do < o + l for o, l in my_tabs))
    # 関数の後ろの詰め物に置けるか (大きい順の詰め物に first fit)
    for need, key in ((site_need, "fit_sites"), (group_need, "fit_groups")):
        free = [-x for x in padruns]  # 一番大きい詰め物から取る
        heapq.heapify(free)
        for x in need:
            if free and -free[0] >= x:
                f = -heapq.heappop(free) - x
                heapq.heappush(free, -f)
                out[key] += 1
    out["pad_fit"] = sum(x for x in padruns if x >= 23)
    ftop.sort(reverse=True)
    out["top"] = ftop[:3]
    return out


def mk_md():
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.skipdata = True
    return md


_W = {}


def _winit(path, sites):
    _W["sites"] = sites
    _W["c"] = dsc.Cache(path)
    _W["md"] = mk_md()


def _wrun(arg):
    name, addr = arg
    t = time.time()
    try:
        o = scan_image(_W["c"], _W["md"], name, addr, _W["sites"])
    except Exception as e:  # noqa
        import traceback
        o = {"name": name, "error": traceback.format_exc()}
    o["secs"] = round(time.time() - t, 2)
    return o


def dump_func(c, md, name, addr, what):
    im = dsc.Image(c, name, addr)
    syms = im.symbols()
    fs = im.func_starts()
    if what.startswith("0x"):
        a = int(what, 16)
    else:
        cand = [v for v, s in syms.items() if s == what]
        if not cand:
            for v, s in sorted(syms.items()):
                if what in s:
                    print("  候補 %x %s" % (v, s))
            return
        a = cand[0]
    sect = [s for s in im.text_sects() if s[2] <= a < s[2] + s[3]][0]
    hi = min([x for x in fs if x > a] + [sect[2] + sect[3]])
    code = c.rd(sect[2], sect[3])
    r, insns = analyze(md, code, sect[2], a, hi, want_detail=True)
    st, Lin, W, Y, acc, succ, fetch = r.detail
    site_at = {s[0]: s for s in r.sites}
    print("関数 %s %x-%x 命令 %d 表 %d sp-rz %d bp-rz %d rzunk %d 間接 jmp 未解決 %d site %d" % (
        syms.get(a, what), a, hi, r.nins, r.ntab, r.rz_sp, r.rz_bp, r.rz_unk, r.unres, len(r.sites)))
    for k, i in enumerate(insns):
        sp, bp, kk, kx, bpd = st[k]
        lw = Lin[k] & W[k]
        s = site_at.get(i.a)
        tag = ""
        if s:
            tag = "SITE(%s%s%s)" % (s[2], ",short" if i.n < 5 else "", ",ymm" if s[3] & 1 else ",vex" if s[3] else "")
        print("%x %2d  sp=%-5s k=%-6s L=%-12s W=%-12s LW=%-12s %s %-10s %-40s %s %s" % (
            i.a, i.n, sp, ("%s%s" % (kk, "" if kx else "+")) if kk is not None else "-", mask_str(Lin[k]),
            mask_str(W[k]), mask_str(lw), ".YVY"[Y[k]], i.mn, i.op, ",".join(acc[k] or []), tag))


def gaps(c, imgs):
    """hostfs.c の dsc_scan と同じ置き場所: 実行できる mapping の、最初のセクションより後で、どのセクションにも入らない
    32 バイト以上の 0 の塊 (両端 8 バイトずつ残す)。直前のセクションの image に付ける。{image: バイト}"""
    secs = []
    for n, ad in imgs:
        for seg, sect, sa, ss, fl in dsc.Image(c, n, ad).sects:
            if ss:
                secs.append((sa, ss, n))
    secs.sort()
    out = {}
    for ma, msz, fo, fi, mx, ini in c.maps:
        if not ini & 4:
            continue
        cur = None
        for sa, ss, n in secs:
            if sa < ma or sa >= ma + msz:
                continue
            if cur is not None and sa > cur[0]:
                buf = c.rd(cur[0], sa - cur[0])
                i = 0
                while True:
                    j = buf.find(bytes(1), i)
                    if j < 0:
                        break
                    e = j
                    while e < len(buf) and buf[e] == 0:
                        e += 1
                    if e - j >= 32:
                        out[cur[1]] = out.get(cur[1], 0) + (e - j - 16)
                    i = e + 1
            if cur is None or sa + ss > cur[0]:
                cur = (sa + ss, n)
        if cur is not None and cur[0] < ma + msz:
            pass  # mapping の最後の後ろは hostfs も使わない (次のセクションが無い)
    return out


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("cache")
    ap.add_argument("--image")
    ap.add_argument("--func")
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--out")
    ap.add_argument("--limit", type=int, default=0)
    # 1 行に: 番地 長さ 種類 (o rip gs fs sys) YMM (1: ymm の後、2: VEX の後) 5 バイトにできるか 4KB をまたぐか image
    ap.add_argument("--sites", help="site の一覧を書くファイル")
    a = ap.parse_args()
    c = dsc.Cache(a.cache)
    imgs = c.images()
    md = mk_md()
    if a.image:
        hit = [(n, ad) for n, ad in imgs if n.endswith(a.image)]
        n, ad = hit[0]
        if a.func:
            dump_func(c, md, n, ad, a.func)
            return
        t = time.time()
        o = scan_image(c, md, n, ad)
        o["secs"] = round(time.time() - t, 2)
        print(json.dumps(o, ensure_ascii=False))
        return
    # 大きい image から
    sized = []
    for n, ad in imgs:
        im = dsc.Image(c, n, ad)
        sized.append((sum(s[3] for s in im.text_sects()), n, ad))
    sized.sort(reverse=True)
    if a.limit:
        sized = sized[:a.limit]
    import multiprocessing as mp
    t0 = time.time()
    gp = gaps(c, imgs)
    sf = open(a.sites, "w", encoding="utf-8", newline="\n") if a.sites else None
    ff = open(a.sites + ".funcs", "w", encoding="utf-8", newline="\n") if a.sites else None
    with mp.Pool(a.jobs, initializer=_winit, initargs=(a.cache, sf is not None)) as pool, \
            open(a.out, "w", encoding="utf-8") as f:
        f.write(json.dumps({"kind": "gaps", "gaps": gp}, ensure_ascii=False) + "\n")
        for k, o in enumerate(pool.imap_unordered(_wrun, [(n, ad) for _, n, ad in sized])):
            for x in o.pop("site_list", []):
                sf.write("%x %d %s %d %d %d %s\n" % (tuple(x) + (o["name"],)))
            for lo, hi, nm in o.pop("rzfunc_list", []):
                # red zone を使う関数の範囲 (E13 の rzsum.py --funcs が使う)
                ff.write("%x %x %s %s\n" % (lo, hi, nm.replace(" ", "_"), o["name"]))
            f.write(json.dumps(o, ensure_ascii=False) + "\n")
            f.flush()
            if k % 25 == 0:
                print("%d/%d %.0fs %s" % (k, len(sized), time.time() - t0, o["name"]), file=sys.stderr, flush=True)
    print("done %.0fs" % (time.time() - t0), file=sys.stderr)


if __name__ == "__main__":
    main()
