import sys; sys.path.insert(0, 'tools')
from kmacho import Kext
k = Kext(sys.argv[1])
print('filetype', k.filetype, 'chained', k.chained)
for s in k.segs: print(' seg', s[0], hex(s[1]), hex(s[2]))
for s in k.sects[:12]: print(' sect', s[0], s[1], hex(s[2]), hex(s[3]), 'nrel', s[6])
print('nsyms', k.nsyms, 'extrel', k.nextrel, 'locrel', k.nlocrel, 'relocs', len(k.relocs))
import collections
c = collections.Counter((v[1], v[2], v[3], v[0] is not None) for v in k.relocs.values()); print(c.most_common(10))
items = sorted(k.relocs.items())[:5]
for va, v in items: print(hex(va), v, k.read(va-1, 6).hex())
