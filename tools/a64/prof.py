# SPDX-License-Identifier: MIT
# arm64 の変換したコードの見本取り (ydkproc の YDK_A64_PROF=<フォルダ> が書く p<pid>-<回>.txt) をまとめる。
#   python -I tools/a64/prof.py <フォルダ> [--top 40] [--ydkproc build/ydkproc.exe] [--skip <番地-番地>]... [--cache download/arm64/dyld-<版>]
# 命令の語が読めなかった所 (終わりかけのプロセスで外されたページ。0 と書いてある) は、共有キャッシュの番地なら --cache のファイルから引く
# 見本は止めた時のスレッドの居場所なので、待っている間 (ntdll の中) も数に入る。下では、それを除いた「動いていた」見本を分母にする
# (ydkproc の ydk_slot_wait は、XNU にシステムコールを渡して答えを待つ所なので、分けて出す)。
# 出すもの: 行き先ごとの割合、変換したコードの命令の種類ごとの割合、x86_64 のコードの中のスレッドの状態への読み書き (どの欄か)、
# ゲストのレジスタの使われ方、見本の多い命令 (arm64 と x86_64 を並べる)。逆アセンブルは MSYS2 の clang64 の llvm-mc
import collections, glob, os, re, subprocess, sys

def find_tool(name):
    for d in os.environ.get('PATH', '').split(os.pathsep) + [r'G:\MSYS2\clang64\bin', r'G:\MSYS2\mingw64\bin', r'C:\msys64\clang64\bin', r'C:\msys64\mingw64\bin']:
        p = os.path.join(d, name)
        if os.path.exists(p):
            return p
    return None

def disasm(mc, triple, groups):
    """groups: バイト列の並び。それぞれを逆アセンブルした命令の並びの並びを返す (区切りに印の命令を挟む)"""
    if not groups:
        return []
    a64 = triple.startswith('aarch64')
    mark = bytes.fromhex('e0dd37d4') if a64 else bytes.fromhex('0f0b')  # brk #0xbeef / ud2
    text = '\n'.join(' '.join('0x%02x' % b for b in g + mark) for g in groups)
    r = subprocess.run([mc, '--disassemble', '-triple=' + triple, '-mcpu=apple-m1' if a64 else '-output-asm-variant=1'], input=text + '\n', capture_output=True, text=True)
    out, cur = [], []
    for l in r.stdout.splitlines():
        l = l.strip()
        if not l or l.startswith('.'):
            continue
        l = re.sub(r'\s+', ' ', l.split('//')[0] if a64 else l.split('#', 1)[0]).strip()
        if ('brk' in l and '0xbeef' in l) or l == 'ud2':
            out.append(cur)
            cur = []
        else:
            cur.append(l)
    while len(out) < len(groups):
        out.append(['?'])
    return out

def nm_map(exe):
    nm = find_tool('nm.exe') or 'nm'
    try:
        r = subprocess.run([nm, '--defined-only', exe], capture_output=True, text=True)
    except OSError:
        return []
    return sorted((int(p[0], 16), p[2]) for p in (l.split(None, 2) for l in r.stdout.splitlines()) if len(p) == 3 and p[1] in 'tT')

def sym_of(syms, a):
    lo, hi = 0, len(syms)
    while lo < hi:
        m = (lo + hi) // 2
        if syms[m][0] <= a:
            lo = m + 1
        else:
            hi = m
    return syms[lo - 1][1] if lo else '?'

# スレッドの状態 (jit.h の a64_jthr) の rbp からのずれ: jf -128、stop -120、bbase -112/-104、x0 は -96 から 8 ずつ
def slot_kind(disp):
    if disp == -128: return 'jf (フラグ)'
    if disp == -120: return 'stop (止める印の番地)'
    if disp in (-112, -104): return 'bbase (基点)'
    if -96 <= disp < -96 + 8 * 31 and (disp + 96) % 8 == 0: return 'x'
    return 'ほか'

class Cache:
    """共有キャッシュのファイルの割り当て (番地 -> 中身)。頭の番地は本体のファイルの最初の割り当て"""
    def __init__(self, d):
        import mmap, struct
        self.maps, self.base = [], None
        for fn in sorted(os.listdir(d)):
            if not fn.startswith('dyld_shared_cache_arm64e') or fn.endswith(('.map', '.atlas')):
                continue
            f = open(os.path.join(d, fn), 'rb')
            m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            if m[:7] != b'dyld_v1':
                continue
            mo, mc = struct.unpack_from('<II', m, 16)
            for k in range(mc):
                va, sz, fo = struct.unpack_from('<QQQ', m, mo + 32 * k)
                self.maps.append((va, sz, fo, m))
                if fn == 'dyld_shared_cache_arm64e' and k == 0:
                    self.base = va
    def word(self, va):
        import struct
        for a, sz, fo, m in self.maps:
            if a <= va < a + sz:
                return struct.unpack_from('<I', m, fo + va - a)[0]
        return None

def main():
    args = sys.argv[1:]
    top, exe, skips, cache = 40, 'build/ydkproc.exe', [], None
    while '--top' in args:
        i = args.index('--top'); top = int(args[i + 1]); del args[i:i + 2]
    while '--ydkproc' in args:
        i = args.index('--ydkproc'); exe = args[i + 1]; del args[i:i + 2]
    while '--cache' in args:
        i = args.index('--cache'); cache = Cache(args[i + 1]); del args[i:i + 2]
    while '--skip' in args:
        i = args.index('--skip'); lo, hi = args[i + 1].split('-'); skips.append((int(lo, 16), int(hi, 16))); del args[i:i + 2]
    files = glob.glob(os.path.join(args[0], 'p*.txt'))
    total = 0
    cat = collections.Counter()
    xs = collections.Counter()
    ins = {}  # (pc, word) -> [samples, host bytes, dsc]
    stubs = ('enter', 'interp', 'interpf', 'link', 'miss', 'retmiss', 'retmiss30', 'stop', 'stopk', 'svc', 'tbi', 'linkcall', 'pool')
    for fn in files:
        dsc = 0
        dbase = 0
        with open(fn, encoding='utf-8', errors='replace') as f:
            for l in f:
                p = l.split()
                if not p:
                    continue
                if p[0] == 'P':
                    d = dict(zip(p[1::2], p[2::2]))
                    total += int(d['n'])
                    dbase = int(d.get('dsc_base', '0'), 16)
                    cat['jit (共有キャッシュ)'] += int(d['jit_dsc'])
                    cat['jit (ほか)'] += int(d['jit_other'])
                    cat['(不明)'] += int(d['other'])
                elif p[0] == 'C':
                    cat[('stub:' if p[1] in stubs else 'mod:') + p[1]] += int(p[2])
                elif p[0] == 'X':
                    xs[int(p[1], 16)] += int(p[2])
                elif p[0] == 'B':
                    dsc = int(p[6])
                elif p[0] == 'I' and len(p) >= 6:
                    pc = int(p[1], 16)
                    if any(lo <= pc < hi for lo, hi in skips):
                        continue
                    h = p[6] if len(p) > 6 and re.fullmatch(r'([0-9a-f]{2})*', p[6]) else ''
                    if not re.fullmatch(r'[0-9a-f]{8}', p[2]):
                        continue
                    if p[2] == '00000000' and cache and cache.base and dbase and pc >= dbase:
                        w = cache.word(pc - dbase + cache.base)
                        if w is not None:
                            p[2] = '%08x' % w
                    e = ins.setdefault((pc, p[2]), [0, h, dsc])
                    e[0] += int(p[5])
    syms = nm_map(exe)
    fx = collections.Counter()
    for a, c in xs.items():
        fx[sym_of(syms, a) if syms else '?'] += c
    wait = cat.pop('mod:ntdll.dll', 0)
    sysw = fx.get('ydk_slot_wait', 0)
    cat['mod:ydkproc'] -= sysw
    cat['XNU の答え待ち (ydk_slot_wait)'] = sysw
    run = total - wait
    print('見本 %d (%d プロセス)。待ち (ntdll) %d を除いた %d を分母に' % (total, len(files), wait, run))
    for k, v in cat.most_common():
        if v:
            print('  %-32s %6.2f%%' % (k, 100.0 * v / max(run, 1)))
    if fx:
        print('ydkproc の中 (3 つ以上の見本の番地だけ):')
        for k, v in fx.most_common(12):
            print('  %-40s %6.2f%%' % (k, 100.0 * v / max(run, 1)))
    mc = find_tool('llvm-mc.exe')
    if not mc:
        print('llvm-mc が無い: 逆アセンブルしない')
        return
    keys = sorted((k for k, e in ins.items() if e[0] > 0), key=lambda k: -ins[k][0])
    arm = disasm(mc, 'aarch64', [bytes.fromhex(k[1])[::-1] for k in keys])
    x86 = disasm(mc, 'x86_64', [bytes.fromhex(ins[k][1]) for k in keys])
    jit_total = cat['jit (共有キャッシュ)'] + cat['jit (ほか)']
    seen = sum(ins[k][0] for k in keys)
    print('変換したコードの見本 %d のうち、命令まで分かった %d (多いブロックだけを書いているので)' % (jit_total, seen))
    kind = collections.Counter()
    for k, a in zip(keys, arm):
        kind[a[0].split(' ')[0] if a else '?'] += ins[k][0]
    print('arm64 の命令の種類ごと:')
    for k, v in kind.most_common(25):
        print('  %-12s %6.2f%%' % (k, 100.0 * v / max(seen, 1)))
    # x86_64 の命令ごとに見本を等分に配った時の、スレッドの状態への読み書き (重さの目安。遅い命令の分はずれる)
    mem = collections.Counter()
    for k, xi in zip(keys, x86):
        if not xi:
            continue
        share = ins[k][0] / len(xi)
        for x in xi:
            if re.match(r'(lock|div |idiv )', x):
                mem[('(lock / div)', '')] += share
                continue
            m = re.search(r'\[rbp ([+-]) (\d+)\]', x)
            if m:
                d = int(m.group(2)) * (1 if m.group(1) == '+' else -1)
                ops = x.split(' ', 1)[1] if ' ' in x else ''
                io = 'store' if ops.startswith(('qword ptr [rbp', 'dword ptr [rbp', 'word ptr [rbp', 'byte ptr [rbp')) else 'load'
                mem[(slot_kind(d), io)] += share
            else:
                mem[('(ほかの命令)', '')] += share
    print('x86_64 の命令ごとに見本を等分に配った時の割合 (分母は命令まで分かった見本):')
    for (w, io), v in mem.most_common():
        print('  %-24s %-6s %6.2f%%' % (w, io, 100.0 * v / max(seen, 1)))
    # ゲストのレジスタを使う arm64 の命令の見本 (lock、div のある命令は除く)
    reg = collections.Counter()
    for k, a, xi in zip(keys, arm, x86):
        if any(re.match(r'(lock|div |idiv )', x) for x in xi):
            continue
        for s in set(re.findall(r'\b[xw]([0-9]{1,2})\b', a[0] if a else '')):
            reg['x' + s] += ins[k][0]
    res = {'x0', 'x1', 'x8', 'x9', 'x16', 'x17', 'x19', 'x20', 'x29', 'x30'}
    print('ゲストのレジスタを使う命令の見本 (lock と div を除く。* は常駐):')
    print('  ' + '  '.join('%s%s %.1f%%' % (r, '*' if r in res else '', 100.0 * v / max(seen, 1)) for r, v in reg.most_common(31)))
    print('見本の多い命令:')
    for k, a, x in list(zip(keys, arm, x86))[:top]:
        e = ins[k]
        print('%6.2f%% %s %x  %-34s | %d B: %s' % (100.0 * e[0] / max(seen, 1), 'D' if e[2] else ' ', k[0], '; '.join(a), len(e[1]) // 2, '; '.join(x)))

main()
