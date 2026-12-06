# 速さの記録 (ランチャーの「速さの記録」、YDK_PERF=1) の起動の記録から、トラップの時間を食っているプロセスの名前と、
# フォルトの種類を多い順に並べる。ふだん使った後に、重いと感じた所と突き合わせるため (12-06)
#   python -I exp/stage3/perfname-top.py [play-1.log (省くと build/logs/daily の最後)] [行数 (既定 25)]
import os, sys, glob

def last_log():
    ds = sorted(glob.glob(os.path.join(os.path.dirname(__file__), '..', '..', 'build', 'logs', 'daily', '*')))
    for d in reversed(ds):
        p = os.path.join(d, 'play-1.log')
        if os.path.exists(p):
            return p
    return None

path = sys.argv[1] if len(sys.argv) > 1 else last_log()
top = int(sys.argv[2]) if len(sys.argv) > 2 else 25
rows = {}
last_label = None
for line in open(path, encoding='utf-8', errors='replace'):
    if 'perf-name\t' not in line:
        continue
    v = line.rstrip('\n').split('perf-name\t', 1)[1].split('\t')
    if len(v) < 13:
        continue
    label, name = v[0], v[1]
    if label != last_label:
        rows = {}  # 印ごとに全部の名前が出る。最後の印 (システム終了の end) の組を使う
        last_label = label
    rows[name] = v
print('記録: %s (印 %s)' % (path, last_label))
print('%-34s %5s %9s %9s %9s %7s %10s %9s %9s' % ('名前', 'proc', '読み', '書き', '実行', 'int3', 'トラップms', 'user ms', 'kern ms'))
tot = [0, 0, 0, 0, 0.0]
for name, v in sorted(rows.items(), key=lambda kv: -float(kv[1][6]))[:top]:
    r, w, x, i3, t = int(v[2]), int(v[3]), int(v[4]), int(v[5]), float(v[6])
    print('%-34s %5s %9d %9d %9d %7d %10.0f %9s %9s' % (name[:34], v[11], r, w, x, i3, t, v[9], v[10]))
for v in rows.values():
    tot[0] += int(v[2]); tot[1] += int(v[3]); tot[2] += int(v[4]); tot[3] += int(v[5]); tot[4] += float(v[6])
print('全部 (%d 個の名前): 読み %d、書き %d、実行 %d、int3 %d、トラップ %.0f ms' % (len(rows), tot[0], tot[1], tot[2], tot[3], tot[4]))

# フォルトの種類 (ydk_pfkind=*、ランチャーの「速さの記録」): console-1.log の ydk_pfkind_all の行
con = os.path.join(os.path.dirname(path), 'console-1.log')
kinds = []
if os.path.exists(con):
    for line in open(con, encoding='utf-8', errors='replace'):
        if 'ydk_pfkind_all: ' in line:
            v = line.rstrip('\n').split('ydk_pfkind_all: ', 1)[1].split('\t')
            if len(v) == 5:
                kinds.append((v[0], [tuple(int(x) for x in c.split('/')) for c in v[1:]]))
if kinds:
    print()
    print('フォルトの種類 (読み/書き/実行。XNU に渡したもの。影で済んだものは数えない)')
    print('%-18s %22s %22s %22s %22s' % ('名前 (16 字)', '共有キャッシュ', '共有領域のほか', 'ファイル', '無名'))
    for name, c in kinds[:top]:
        print('%-18s %22s %22s %22s %22s' % (name, *['%d/%d/%d' % x for x in c]))
