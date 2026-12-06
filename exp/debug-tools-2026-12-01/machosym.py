import struct, sys
p = sys.argv[1]
want = set(sys.argv[2:])
d = open(p, 'rb').read()
magic, cpu, sub, ft, ncmds, sz, flags, res = struct.unpack_from('<IiiIIIII', d, 0)
off = 32
segs = []
for _ in range(ncmds):
    cmd, csz = struct.unpack_from('<II', d, off)
    if cmd == 0x19:
        name = d[off+8:off+24].rstrip(b'\0').decode()
        vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', d, off+24)
        segs.append((name, vmaddr, vmsize, fileoff))
    if cmd == 0x2:
        symoff, nsyms, stroff, strsize = struct.unpack_from('<IIII', d, off+8)
    off += csz
for s in segs[:4]:
    print('seg', s[0], hex(s[1]), hex(s[2]), hex(s[3]))
for i in range(nsyms):
    strx, ntype, nsect, ndesc, nval = struct.unpack_from('<IBBHQ', d, symoff + i*16)
    e = d.index(b'\0', stroff+strx)
    nm = d[stroff+strx:e].decode(errors='replace')
    if nm in want:
        print(nm, hex(nval), hex(ntype))
