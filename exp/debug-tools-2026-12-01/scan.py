import sys, collections, json
sys.path.insert(0, 'tools'); sys.path.insert(0, '.')
from kmacho import Kext, ripref, annot2
from kexts import KEXTS
from capstone import x86 as cx

ARGS = ['rdi', 'rsi', 'rdx', 'rcx', 'r8', 'r9']
CALLER_SAVED = {'rax', 'rcx', 'rdx', 'rsi', 'rdi', 'r8', 'r9', 'r10', 'r11'}
R64 = {}
for r64, subs in {'rax': ['eax', 'ax', 'al', 'ah'], 'rbx': ['ebx', 'bx', 'bl', 'bh'], 'rcx': ['ecx', 'cx', 'cl', 'ch'],
                  'rdx': ['edx', 'dx', 'dl', 'dh'], 'rsi': ['esi', 'si', 'sil'], 'rdi': ['edi', 'di', 'dil'],
                  'rbp': ['ebp', 'bp', 'bpl'], 'rsp': ['esp', 'sp', 'spl']}.items():
    R64[r64] = r64
    for s in subs:
        R64[s] = r64
for i in range(8, 16):
    for s in ['r%d' % i, 'r%dd' % i, 'r%dw' % i, 'r%db' % i]:
        R64[s] = 'r%d' % i

SRC_IMPORT_RET = {'_buf_dataptr': 'buf_dataptr', '__ZN11IOMemoryMap10getAddressEv': 'IOMemoryMap::getAddress',
                  '__ZN11IOMemoryMap17getVirtualAddressEv': 'IOMemoryMap::getVirtualAddress(direct)'}
SRC_IMPORT_OUT = {'_ubc_upl_map': 1, '_vm_allocate': 1, '_vm_map_copyout': 1, '_buf_map_range': 1}


def rn(md, r):
    return R64.get(md.reg_name(r), md.reg_name(r))


class Scan:
    def __init__(self, name, path):
        self.name = name
        self.k = Kext(path)
        self.md = self.k.md()
        a0, t = self.k.text()
        self.ins = self.k.disasm(a0, a0 + len(t))
        self.idx = {x.address: i for i, x in enumerate(self.ins)}

    def callee(self, x):
        r = self.k.reloc_in(x.address, x.size)
        if r and r[1][0]:
            return r[1][0]
        if x.operands and x.operands[0].type == cx.X86_OP_IMM:
            n, o = self.k.sym_at(x.operands[0].imm)
            return 'internal:%s' % n if o == 0 else 'internal:%#x' % x.operands[0].imm
        if x.operands and x.operands[0].type == cx.X86_OP_MEM:
            m = x.operands[0].mem
            t = ripref(self.k, x)
            if t is not None:
                rr = self.k.relocs.get(t)
                return 'got:%s' % (rr[0] if rr else hex(t))
            return 'virtual:+%#x' % m.disp
        return 'indirect'

    def slot(self, op):
        m = op.mem
        if m.base in (cx.X86_REG_RBP, cx.X86_REG_RSP) and m.index == 0:
            return '%s%+#x' % (self.md.reg_name(m.base), m.disp)
        return None

    def track(self, i0, regs, slots=(), limit=45):
        T = set(regs); S = set(slots); uses = []; i = i0; steps = 0; seen = set()
        md = self.md
        while i < len(self.ins) and steps < limit and (T or S):
            x = self.ins[i]; steps += 1
            if x.address in seen:
                break
            seen.add(x.address)
            mn = x.mnemonic; ops = x.operands

            def treg(op):
                return op.type == cx.X86_OP_REG and rn(md, op.reg) in T

            def memt(op):
                return op.type == cx.X86_OP_MEM and ((op.mem.base and rn(md, op.mem.base) in T) or
                                                     (op.mem.index and rn(md, op.mem.index) in T))

            def slott(op):
                return op.type == cx.X86_OP_MEM and self.slot(op) in S

            def rec(kind, note=''):
                uses.append((kind, x.address, '%s %s' % (mn, x.op_str), note))

            if mn == 'ret':
                break
            if mn == 'call':
                c = self.callee(x)
                if any(memt(o) for o in ops):
                    rec('a-deref', 'call via tainted')
                targs = [r for r in ARGS if r in T]
                if targs:
                    rec('arg', c + ' ' + ','.join(targs))
                T -= CALLER_SAVED
                i += 1
                continue
            if mn == 'jmp':
                if ops[0].type == cx.X86_OP_IMM and ops[0].imm in self.idx:
                    i = self.idx[ops[0].imm]
                    continue
                c = self.callee(x)
                targs = [r for r in ARGS if r in T]
                if targs:
                    rec('arg', 'tail:' + c + ' ' + ','.join(targs))
                break
            if mn != 'lea' and mn != 'nop' and any(memt(o) for o in ops):
                rec('a-deref')
            if len(ops) == 0:
                i += 1
                continue
            d = ops[0]
            if mn in ('mov', 'movq') and len(ops) == 2:
                s = ops[1]
                st = treg(s) or slott(s)
                if d.type == cx.X86_OP_REG:
                    r = rn(md, d.reg)
                    if st and md.reg_name(d.reg) == r:
                        T.add(r)
                    elif st:
                        rec('trunc', '32-bit copy'); T.discard(r)
                    else:
                        T.discard(r)
                elif d.type == cx.X86_OP_MEM:
                    sl = self.slot(d)
                    if st and sl:
                        S.add(sl); rec('spill', sl)
                    elif st:
                        rec('d-store')
                    elif sl in S:
                        S.discard(sl)
                i += 1
                continue
            if mn == 'lea' and d.type == cx.X86_OP_REG:
                r = rn(md, d.reg)
                if memt(ops[1]):
                    T.add(r)
                else:
                    T.discard(r)
                i += 1
                continue
            if mn in ('cmp', 'test') and len(ops) == 2:
                a, b = ops
                ta = treg(a) or slott(a); tb = treg(b) or slott(b)
                if ta or tb:
                    if mn == 'test' and a.type == b.type == cx.X86_OP_REG and a.reg == b.reg:
                        rec('null')
                    elif b.type == cx.X86_OP_IMM:
                        if b.imm == 0:
                            rec('null')
                        else:
                            rec('b-cmp-imm', hex(b.imm & 0xffffffffffffffff))
                    elif ta and tb:
                        rec('cmp-same')
                    else:
                        rec('b-cmp-mixed')
                i += 1
                continue
            if mn in ('add', 'sub', 'adc', 'sbb') and len(ops) == 2:
                a, b = ops
                if treg(a) or slott(a):
                    if b.type == cx.X86_OP_IMM:
                        pass
                    elif treg(b) or slott(b):
                        if mn == 'sub':
                            rec('sub-same')
                    elif mn == 'sub':
                        rec('b-ptrdiff-mixed')
                elif treg(b):
                    if a.type == cx.X86_OP_REG:
                        if mn == 'sub':
                            rec('b-ptrdiff-mixed', 'other - tainted')
                        else:
                            T.add(rn(md, a.reg))
                    elif a.type == cx.X86_OP_MEM:
                        rec('d-store', 'add to mem')
                i += 1
                continue
            if mn in ('shr', 'sar', 'shl', 'xor', 'and', 'or', 'imul', 'ror', 'rol', 'div', 'idiv', 'mul', 'not', 'neg',
                      'bt', 'btr', 'bts', 'crc32', 'popcnt', 'bswap', 'shrx', 'shlx'):
                a = ops[0]; b = ops[1] if len(ops) > 1 else None
                if treg(a) or (b is not None and treg(b)) or slott(a):
                    note = hex(b.imm & 0xffffffffffffffff) if (b is not None and b.type == cx.X86_OP_IMM) else ''
                    if mn == 'xor' and b is not None and b.type == cx.X86_OP_REG and a.reg == b.reg:
                        T.discard(rn(md, a.reg))
                    elif mn == 'and' and b is not None and b.type == cx.X86_OP_IMM and 0 <= b.imm < (1 << 44):
                        rec('lowbits', note)
                    elif mn == 'and' and b is not None and b.type == cx.X86_OP_IMM and -(1 << 20) < b.imm < 0:
                        rec('align', note)
                    else:
                        rec('c-bitop', note)
                i += 1
                continue
            if mn.startswith('cmov'):
                if treg(ops[1]):
                    T.add(rn(md, d.reg)); rec('cmov')
                i += 1
                continue
            if mn == 'push':
                if treg(d):
                    rec('spill', 'push')
                i += 1
                continue
            if mn.startswith('j') or mn.startswith('set') or mn in ('nop',):
                i += 1
                continue
            if any(treg(o) or slott(o) for o in ops[1:]):
                rec('other')
            if d.type == cx.X86_OP_REG and mn not in ('inc', 'dec'):
                T.discard(rn(md, d.reg))
            i += 1
        return uses

    def sources(self):
        ins = self.ins; md = self.md
        for i, x in enumerate(ins):
            if x.mnemonic != 'call':
                continue
            c = self.callee(x)
            if c in SRC_IMPORT_RET:
                yield (SRC_IMPORT_RET[c], i + 1, {'rax'}, set(), '')
            elif c in SRC_IMPORT_OUT:
                areg = ARGS[SRC_IMPORT_OUT[c]]; sl = None
                for y in reversed(ins[max(0, i - 12):i]):
                    if y.mnemonic == 'lea' and y.operands[0].type == cx.X86_OP_REG and rn(md, y.operands[0].reg) == areg:
                        sl = self.slot(y.operands[1]); break
                yield (c.lstrip('_') + '(out)', i + 1, set(), {sl} if sl else set(), '' if sl else 'out-param not on stack')
            elif c == 'virtual:+0x118':
                setargs = False
                for y in reversed(ins[max(0, i - 10):i]):
                    if y.mnemonic == 'call':
                        break
                    if y.operands and y.operands[0].type == cx.X86_OP_REG and rn(md, y.operands[0].reg) in ('rsi', 'rdx', 'rcx') \
                            and y.mnemonic not in ('cmp', 'test', 'push'):
                        setargs = True; break
                if setargs:
                    continue
                yield ('IOMemoryMap::getVirtualAddress?', i + 1, {'rax'}, set(), '')
        for i, x in enumerate(ins):
            t = ripref(self.k, x)
            if t is None:
                continue
            n, o = self.k.sym_at(t)
            if n == '_kmod_info' and o == 0x9c and x.mnemonic == 'mov' and x.operands[0].type == cx.X86_OP_REG:
                yield ('kmod_info.address', i + 1, {rn(md, x.operands[0].reg)}, set(), '')


if __name__ == '__main__':
    names = sys.argv[1:] or list(KEXTS)
    out = {}
    for n in names:
        s = Scan(n, KEXTS[n])
        res = []
        for (kind, i, regs, slots, note) in s.sources():
            x = s.ins[i - 1]
            u = s.track(i, regs, slots)
            fn = s.k.sym_at(x.address)
            res.append(dict(kext=n, src=kind, at=x.address, fn='%s+%#x' % fn, note=note, uses=u))
        out[n] = res
        c = collections.Counter(r['src'] for r in res)
        print(n, len(s.ins), dict(c), flush=True)
    json.dump(out, open('scan_out.json', 'w'), indent=0, default=str)
