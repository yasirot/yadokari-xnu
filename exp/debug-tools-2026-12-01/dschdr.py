import struct, sys
def rd(f, off, n):
    f.seek(off); return f.read(n)
for path in sys.argv[1:]:
    with open(path, 'rb') as f:
        h = rd(f, 0, 0x200)
        magic = h[:16].rstrip(b'\0')
        mo, mc = struct.unpack_from('<II', h, 0x10)
        so, sc = struct.unpack_from('<II', h, 0x138)
        print(path.split('/')[-1], magic, 'maps', mc, 'slidemaps', sc)
        uuid = h[0x58:0x68].hex()
        print(' uuid', uuid)
        for k in range(sc):
            a, sz, fo, sio, sis, fl, mp, ip = struct.unpack_from('<QQQQQQII', rd(f, so + 56*k, 56))
            ver = None; extra = ''
            if sis:
                si = rd(f, sio, 64)
                ver = struct.unpack_from('<I', si, 0)[0]
                if ver == 2:
                    ps, pso, psc, peo, pec, dm, va = struct.unpack_from('<IIIIIQQ', si, 4)
                    # count pages with no rebase
                    starts = struct.unpack_from('<%dH' % psc, rd(f, sio + pso, 2*psc))
                    none = sum(1 for s in starts if s == 0x4000)
                    extra = 'v2 pagesz %#x starts %d (no-rebase %d) extras %d delta_mask %#x value_add %#x' % (ps, psc, none, pec, dm, va)
                elif ver == 3:
                    ps, psc = struct.unpack_from('<II', si, 4)
                    extra = 'v3 pagesz %#x starts %d' % (ps, psc)
                else:
                    extra = 'v%d' % ver
            print('  %#014x size %8.2f MB foff %#010x flags %#x max %x init %x slideinfo %d %s' % (a, sz/1048576, fo, fl, mp, ip, sis, extra))
