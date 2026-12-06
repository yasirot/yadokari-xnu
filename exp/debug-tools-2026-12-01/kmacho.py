"""Minimal Mach-O (x86_64 kext) loader: segments, sections, symbols, relocations, disassembly helpers."""
import struct, bisect, capstone
from capstone import x86 as cx

LC_SEGMENT_64 = 0x19; LC_SYMTAB = 0x2; LC_DYSYMTAB = 0xb; LC_CHAINED = 0x80000034

class Kext:
    def __init__(self, path):
        self.path = path
        data = open(path, 'rb').read()
        off = 0
        if data[:4] == b'\xca\xfe\xba\xbe':
            n = struct.unpack('>I', data[4:8])[0]
            for i in range(n):
                ct, cs, o, sz, al = struct.unpack('>iiIII', data[8+20*i:28+20*i])
                if ct == 0x01000007:
                    data = data[o:o+sz]; break
            else:
                raise ValueError('no x86_64 slice')
        self.d = data
        magic, ct, cst, ft, ncmds, sizeofcmds, flags, _ = struct.unpack('<IiiIIIII', data[:32])
        assert magic == 0xfeedfacf, hex(magic)
        self.filetype = ft
        self.segs = []; self.sects = []
        p = 32
        self.symoff = self.nsyms = self.stroff = 0
        self.extreloff = self.nextrel = self.locreloff = self.nlocrel = 0
        self.chained = None
        for _ in range(ncmds):
            cmd, sz = struct.unpack('<II', data[p:p+8])
            if cmd == LC_SEGMENT_64:
                name = data[p+8:p+24].rstrip(b'\0').decode()
                vmaddr, vmsize, fileoff, filesize, maxp, initp, nsect, fl = struct.unpack('<QQQQiiII', data[p+24:p+72])
                self.segs.append((name, vmaddr, vmsize, fileoff, filesize))
                q = p + 72
                for _ in range(nsect):
                    sn = data[q:q+16].rstrip(b'\0').decode(); gn = data[q+16:q+32].rstrip(b'\0').decode()
                    a, s, o, al, ro, nr, f = struct.unpack('<QQIIIII', data[q+32:q+68])
                    self.sects.append((gn, sn, a, s, o, ro, nr, f))
                    q += 80
            elif cmd == LC_SYMTAB:
                self.symoff, self.nsyms, self.stroff, self.strsize = struct.unpack('<IIII', data[p+8:p+24])
            elif cmd == LC_DYSYMTAB:
                v = struct.unpack('<18I', data[p+8:p+80])
                self.extreloff, self.nextrel, self.locreloff, self.nlocrel = v[14], v[15], v[16], v[17]
            elif cmd == LC_CHAINED:
                self.chained = struct.unpack('<II', data[p+8:p+16])
            p += sz
        # symbols
        self.syms = []
        for i in range(self.nsyms):
            o = self.symoff + 16*i
            strx, typ, sect, desc, val = struct.unpack('<IBBHQ', data[o:o+16])
            e = data.index(b'\0', self.stroff+strx)
            name = data[self.stroff+strx:e].decode('latin1')
            self.syms.append((name, typ, sect, desc, val))
        defined = sorted((v, n) for (n, t, s, d, v) in self.syms if (t & 0x0e) == 0x0e and not (t & 0xe0) and s)
        self.def_addrs = [a for a, _ in defined]; self.def_names = [n for _, n in defined]
        # relocation base: first writable segment? determine empirically
        self.relocs = {}  # vmaddr of fixup -> (symname or None, type, pcrel, length)
        self._read_relocs()

    def seg_for(self, addr):
        for (n, a, s, o, fs) in self.segs:
            if a <= addr < a + s:
                return (n, a, s, o, fs)
        return None

    def read(self, addr, n):
        sg = self.seg_for(addr)
        if not sg: return None
        name, a, s, o, fs = sg
        off = addr - a
        if off >= fs: return b'\0'*n
        return self.d[o+off:o+off+n]

    def _reloc_table(self, off, n, base):
        out = []
        for i in range(n):
            ra, info = struct.unpack('<iI', self.d[off+8*i:off+8*i+8])
            sym = info & 0xffffff; pcrel = (info >> 24) & 1; length = (info >> 25) & 3; ext = (info >> 27) & 1; typ = info >> 28
            out.append((base + ra, self.syms[sym][0] if ext else None, typ, pcrel, length, ext))
        return out

    def _read_relocs(self):
        # MH_KEXT_BUNDLE x86_64: relocation addresses are relative to the first segment's vmaddr (usually 0)
        base = self.segs[0][1] if self.segs else 0
        for (va, name, typ, pcrel, length, ext) in self._reloc_table(self.extreloff, self.nextrel, base):
            self.relocs[va] = (name, typ, pcrel, length)
        for (va, name, typ, pcrel, length, ext) in self._reloc_table(self.locreloff, self.nlocrel, base):
            self.relocs.setdefault(va, (name, typ, pcrel, length))
        # section relocations (MH_OBJECT style)
        for (gn, sn, a, s, o, ro, nr, f) in self.sects:
            if nr:
                for (va, name, typ, pcrel, length, ext) in self._reloc_table(ro, nr, a):
                    self.relocs[va] = (name, typ, pcrel, length)

    def sym_at(self, addr):
        i = bisect.bisect_right(self.def_addrs, addr) - 1
        if i < 0: return ('?', addr)
        return (self.def_names[i], addr - self.def_addrs[i])

    def text(self):
        for (gn, sn, a, s, o, ro, nr, f) in self.sects:
            if gn == '__TEXT' and sn == '__text':
                return a, self.d[o:o+s]
        raise ValueError('no text')

    def func_start(self, addr):
        i = bisect.bisect_right(self.def_addrs, addr) - 1
        a0, t = self.text()
        best = self.def_addrs[i] if i >= 0 and self.def_addrs[i] >= a0 else None
        # prologue scan (stripped kexts): nearest 55 48 89 e5 at or before addr
        j = t.rfind(bytes([0x55,0x48,0x89,0xe5]), 0, addr - a0 + 1)
        if j >= 0 and (best is None or a0 + j > best):
            best = a0 + j
        return best if best is not None else a0

    def reloc_in(self, addr, size):
        for x in range(addr, addr+size):
            if x in self.relocs:
                return x, self.relocs[x]
        return None

    def md(self):
        m = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        m.detail = True
        return m

    def disasm(self, start, end):
        a0, t = self.text()
        m = self.md()
        out = []
        pos = start
        while pos < end:
            got = False
            for x in m.disasm(t[pos-a0:end-a0], pos):
                out.append(x); pos = x.address + x.size; got = True
            if pos < end:
                pos += 1  # undecodable byte: skip
        return out

    def annot(self, ins):
        r = self.reloc_in(ins.address, ins.size)
        s = ''
        if r and r[1][0]:
            s = '  ; -> ' + r[1][0]
        elif r:
            s = '  ; (local reloc)'
        if ins.mnemonic in ('call', 'jmp') and not r:
            try:
                tgt = int(ins.op_str, 16)
                n, o = self.sym_at(tgt)
                s = '  ; ' + n + ('+%#x' % o if o else '')
            except ValueError:
                pass
        return s

def ripref(k, ins):
    """Return target address of a rip-relative memory operand, or None."""
    for op in ins.operands:
        if op.type == cx.X86_OP_MEM and op.mem.base == cx.X86_REG_RIP:
            return ins.address + ins.size + op.mem.disp
    return None

def annot2(k, ins):
    s = k.annot(ins)
    t = ripref(k, ins)
    if t is not None:
        r = k.relocs.get(t)
        if r and r[0]:
            s += '  ; [%s]' % r[0]
        else:
            n, o = k.sym_at(t)
            s += '  ; %s+%#x' % (n, o)
    return s

def dump_around(k, addr, before=60, after=8):
    fs = k.func_start(addr)
    ins = k.disasm(fs, addr + 0x60)
    idx = max(i for i, x in enumerate(ins) if x.address <= addr)
    out = []
    for x in ins[max(0, idx-before): idx+after]:
        mark = '>>' if x.address == addr or (x.address < addr < x.address + x.size) else '  '
        out.append('%s %6x: %-8s %s%s' % (mark, x.address, x.mnemonic, x.op_str, annot2(k, x)))
    return out
