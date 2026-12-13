# prof-<名前>.txt (ydkd-xnu の見本取り、入力の項目 X<名前>) と prof-<名前>.syms (ゲストの `atos -p <pid> -f prof-<名前>.addrs`) をまとめる。
#   python -I exp/stage3/profsum.py R:/ydkshare/prof-Safari [上位の数]
import collections
import re
import sys

base = sys.argv[1]
top = int(sys.argv[2]) if len(sys.argv) > 2 else 30
addrs = [int(l, 16) for l in open(base + '.addrs') if l.strip()]
syms = [l.rstrip('\n') for l in open(base + '.syms', encoding='utf-8', errors='replace')]
sym = {}
for a, s in zip(addrs, syms):
	s = re.sub(r' \(in ([^)]*)\)', r' [\1]', s)
	s = re.sub(r' \+ \d+$', '', s)
	s = re.sub(r' \([^()]*:\d+\)$', '', s)
	sym[a] = s


def name(a):
	if 0x50000000 <= a < 0x58000000:
		return '(gs の trampoline / 低い番地の置き場)'
	s = sym.get(a, hex(a))
	return s if not s.startswith('0x') else '(記号なし ' + s + ')'


n = nu = nk = 0
self_u = collections.Counter()
incl_u = collections.Counter()
kinds = collections.Counter()
self_k = collections.Counter()
kn = {'1': 'syscall', '2': 'fault', '3': '例外'}
for line in open(base + '.txt'):
	f = line.split()
	if not f:
		continue
	n += 1
	if f[0] == 'U':
		nu += 1
		chain = [int(x, 16) for x in f[1:]]
		self_u[name(chain[0])] += 1
		for x in set(name(c) for c in chain):
			incl_u[x] += 1
	else:
		nk += 1
		kinds['%s (state %s)' % (kn.get(f[1], f[1]), f[2])] += 1
		chain = [int(x, 16) for x in f[3:]]
		if chain:
			self_k[name(chain[0])] += 1
sys.stdout.reconfigure(encoding='utf-8')
print('見本 %d (user %d = %.0f%%、trap か syscall の待ち %d = %.0f%%)' % (n, nu, 100.0 * nu / max(n, 1), nk, 100.0 * nk / max(n, 1)))
print('\n-- 待ちの種類')
for k, c in kinds.most_common(10):
	print('%6d  %s' % (c, k))
print('\n-- user の一番上 (self)')
for k, c in self_u.most_common(top):
	print('%6d  %5.1f%%  %s' % (c, 100.0 * c / max(nu, 1), k[:150]))
print('\n-- user の鎖に入っている (inclusive)')
for k, c in incl_u.most_common(top):
	print('%6d  %5.1f%%  %s' % (c, 100.0 * c / max(nu, 1), k[:150]))
print('\n-- 待ちの時の rip (syscall の口や fault した所)')
for k, c in self_k.most_common(12):
	print('%6d  %s' % (c, k[:150]))
