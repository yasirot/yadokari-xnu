import re, sys
marks = []
cur = None
for line in open(sys.argv[1], encoding='utf-8', errors='replace'):
    m = re.match(r'ydkd-xnu: perf-mark (\w+):', line)
    if m:
        cur = {'name': m.group(1)}; marks.append(cur); continue
    m = re.match(r'ydkd-xnu: perf-snap2? t=\d+ (.*)', line)
    if m and cur is not None and len(cur) < 3:
        cur.setdefault('n', 0); cur['n'] += 1
        for k, v in re.findall(r'(\S+?)=(\S+)', m.group(1)):
            nums = re.findall(r'-?[\d.]+', v)
            if nums: cur[k] = [float(x) for x in nums]
        if cur['n'] >= 2: cur['done'] = 1
keys = sys.argv[2].split(',')
for a, b in zip(marks, marks[1:]):
    out = []
    for k in keys:
        if k in a and k in b:
            d = [y - x for x, y in zip(a[k], b[k])]
            out.append(k + ' ' + '/'.join('%g' % v for v in d))
    print('%s-%s: %s' % (a['name'], b['name'], ' | '.join(out)))
