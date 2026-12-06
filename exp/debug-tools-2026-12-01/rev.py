import sys, collections
sys.path.insert(0, 'tools'); sys.path.insert(0, '.')
from kmacho import Kext, annot2
from kexts import KEXTS
from capstone import x86 as cx

# reverse direction: constants / shifts that assume the real (upper-half) form
INTEREST = {}
def classify_imm(v):
    v &= 0xffffffffffffffff
    if 0xffffff7f00000000 <= v <= 0xffffffffffffffff and v >= 0xffff800000000000 and (v & 0xfff) == 0 and v != 0xfffffffffffff000:
        return 'kaddr-const'
    if v in (0xffff000000000000, 0xff00000000000000, 0x00ff000000000000, 0xffff800000000000, 0xfffff00000000000,
             0x0000ffffffffffff, 0x00007fffffffffff, 0x00ffffffffffffff, 0x0000800000000000, 0x7fffffffffffffff >> 16,
             0xffffff8000000000, 0xffffff0000000000, 0x000000ffffffffff, 0x0000007fffffffff, 0xfff0000000000000,
             0x000fffffffffffff, 0x0fffffffffffffff, 0xf000000000000000):
        return 'mask'
    return None

out = collections.defaultdict(list)
for name, path in KEXTS.items():
    k = Kext(path); md = k.md()
    a0, t = k.text(); ins = k.disasm(a0, a0 + len(t))
    for i, x in enumerate(ins):
        mn = x.mnemonic
        for op in x.operands:
            if op.type == cx.X86_OP_IMM:
                c = classify_imm(op.imm)
                if c and (mn == 'movabs' or (op.imm < 0 and x.operands[0].size == 8)):
                    out[name].append((c, x.address, '%s %s' % (mn, x.op_str), k.sym_at(x.address)))
        if mn in ('shr', 'sar', 'shl', 'rol', 'ror') and len(x.operands) == 2 and x.operands[1].type == cx.X86_OP_IMM \
                and x.operands[0].type == cx.X86_OP_REG and x.operands[0].size == 8 and x.operands[1].imm in (39, 40, 44, 47, 48, 56):
            out[name].append(('shift%d' % x.operands[1].imm, x.address, '%s %s' % (mn, x.op_str), k.sym_at(x.address)))
        if mn == 'bt' and len(x.operands) == 2 and x.operands[1].type == cx.X86_OP_IMM and x.operands[1].imm in (39, 47, 55, 63):
            out[name].append(('bt%d' % x.operands[1].imm, x.address, '%s %s' % (mn, x.op_str), k.sym_at(x.address)))
for name, lst in out.items():
    c = collections.Counter(z[0] for z in lst)
    print('==', name, dict(c))
    for z in lst:
        print('   %-12s %6x %-40s %s+%#x' % (z[0], z[1], z[2], z[3][0][:70], z[3][1]))
