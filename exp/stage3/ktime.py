import collections, os, re, sys
sys.path.insert(0, os.path.join(os.getcwd(), 'tools', 'perf'))
from chainsym import Cache
LINE = re.compile(r'ydkd-xnu: 鎖 ydkproc (\d+) \((.*?)\) 枠 (\d+) (\S+) kind (\d+) ok (\d) rax (\S+) rsp (\S+) 呼び出しの鎖: (.*)$')
log, cache = sys.argv[1], sys.argv[2]
c = Cache(cache); memo = {}
def sym(a):
    if a not in memo: memo[a] = (c.name(a) or '%#x' % a)
    return memo[a]
def short(frames):
    # os_log / mach_msg / psynch などを 1 語に
    s = ' '.join(sym(a) for a in frames[:8])
    if '_os_log_impl_flatten_and_send' in s or 'voucher_activity_trace' in s: return 'OSLOG'
    if 'workq_kernreturn' in s: return 'wq'
    if 'mach_msg' in s: return 'msg'
    if 'psynch_cvwait' in s: return 'cv'
    if 'semaphore_wait' in s: return 'sem'
    if 'kevent' in s: return 'kev'
    if 'ulock_wait' in s: return 'ulock'
    return 'other'
# 印: K の 1 回分は 4 つの名前の続き。upid と枠ごとに、K の回ごとの状態の列
seq = collections.OrderedDict(); ndump = collections.Counter()
osl_callers = collections.Counter()
for ln in open(log, encoding='utf-8', errors='replace'):
    m = LINE.search(ln)
    if not m: continue
    upid, name, t, st, kind, ok = m.group(1), m.group(2), int(m.group(3)), m.group(4), m.group(5), m.group(6)
    if name not in ('com.apple.WebKit.WebContent', 'com.apple.WebKit.Networking', 'Safari'): continue
    frames = [int(x, 16) for x in m.group(9).split()]
    if ok == '1':
        tag = short(frames)
        if tag == 'OSLOG':
            osl_callers[' <- '.join(sym(a) for a in frames[3:7])] += 1
    else:
        tag = {'1': 'u', '2': 'F', '3': 'X'}.get(kind, '?') if st in ('user', 'pending', 'kernel') else st[:2]
    seq.setdefault((name, upid, t), []).append(tag)
for (name, upid, t), tags in seq.items():
    if 'OSLOG' in tags or t == 1:
        print('%-28s %4s 枠%3d %s' % (name, upid, t, ' '.join(x if x != 'OSLOG' else '#LOG' for x in tags[-26:])))
print('--- os_log を呼んだ側 (鎖の 4〜7 番目)')
for k, n in osl_callers.most_common(12):
    print('%4d %s' % (n, k[:240]))
