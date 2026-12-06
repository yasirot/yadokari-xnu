import sys
src, dst = sys.argv[1], sys.argv[2]
B = 1 << 20
z = bytes(B)
n = w = 0
with open(src, 'rb') as f, open(dst, 'r+b') as g:
    while True:
        b = f.read(B)
        if not b:
            break
        if b != z[:len(b)]:
            g.seek(n); g.write(b); w += len(b)
        n += len(b)
print('read', n >> 20, 'MiB, wrote', w >> 20, 'MiB')
