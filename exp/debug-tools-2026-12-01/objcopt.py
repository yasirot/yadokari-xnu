import struct, sys
p = sys.argv[1]
with open(p, 'rb') as f:
    h = f.read(0x220)
    oo, os_ = struct.unpack_from('<QQ', h, 0x1d0)
    print('objcOptsOffset %#x size %#x' % (oo, os_))
    print('platform', struct.unpack_from('<I', h, 0xd8)[0], 'fmt', hex(struct.unpack_from('<I', h, 0xdc)[0]), 'osVersion %#x' % struct.unpack_from('<I', h, 0x16c)[0])
    # objcOptsOffset is VM offset from cache header; cache base 0x7ff800000000, __TEXT foff 0 => file offset same if in __TEXT
    f.seek(oo)
    d = f.read(64)
    ver, fl = struct.unpack_from('<II', d, 0)
    print('objc opt version', ver, 'flags %#x' % fl, '(IsProduction=1 NoMissingWeakSuperclasses=2 Large=4)')
    print('offsets', [hex(x) for x in struct.unpack_from('<6Q', d, 8)])
