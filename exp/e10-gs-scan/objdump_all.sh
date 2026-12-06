#!/bin/bash
# E10: 共有キャッシュのすべての命令のセクションを GNU objdump で逆アセンブルし、%gs を使う命令の番地を集める
# (x86dec の結果 build/e10-sites.txt と突き合わせる)。WSL で:
#   bash exp/e10-gs-scan/objdump_all.sh
set -eu
cd "$(dirname "$0")/../.."
O=/root/yx/build/e10all
rm -rf $O && mkdir -p $O
# index の各行をセクションのファイルに切り出し、並列に逆アセンブルする
python3 - "$O" <<'P'
import sys
O = sys.argv[1]
lines = open("build/e10-index.txt").read().split("\n")
files = lines[0].split()
fh = [open(f, "rb") for f in files]
for n, l in enumerate(lines[1:]):
    if not l.strip():
        continue
    fi, off, size, va, img = map(int, l.split())
    fh[fi].seek(off)
    open("%s/%05d_%d_%x_%x.bin" % (O, n, fi, off, va), "wb").write(fh[fi].read(size))
P
ls $O/*.bin | xargs -P 16 -I{} sh -c '
  b=$(basename {} .bin); va=0x${b##*_}
  objdump -D -b binary -m i386:x86-64 --adjust-vma=$va {} | grep "%gs:" | awk -v t="$b" "{print t, \$1}" > {}.gs
'
cat $O/*.gs > build/e10-objdump-gs.txt
wc -l build/e10-objdump-gs.txt
