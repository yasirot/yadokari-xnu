import sys, subprocess, re
# partcopy.py <src sparse img> <dst> <offset> <size>
# copies only allocated (per fsutil queryrange) non-zero blocks of [offset, offset+size) into a sparse dst
src, dst, off, size = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
out = subprocess.run(['fsutil', 'sparse', 'queryrange', src], capture_output=True, text=True).stdout
ranges = [(int(a, 16), int(b, 16)) for a, b in re.findall(r'Offset:\s*(0x[0-9a-fA-F]+)\s+Length:\s*(0x[0-9a-fA-F]+)', out)]
open(dst, 'wb').close()
subprocess.run(['fsutil', 'sparse', 'setflag', dst], check=True, capture_output=True)
subprocess.run(['fsutil', 'file', 'seteof', dst, str(size)], check=True, capture_output=True)
B = 8 << 20
z = bytes(B)
w = 0
with open(src, 'rb') as f, open(dst, 'r+b') as g:
    for a, l in ranges:
        s, e = max(a, off), min(a + l, off + size)
        p = s
        while p < e:
            n = min(B, e - p)
            f.seek(p)
            b = f.read(n)
            if b != z[:len(b)]:
                g.seek(p - off)
                g.write(b)
                w += len(b)
            p += n
print('ranges', len(ranges), 'wrote', w >> 20, 'MiB')
