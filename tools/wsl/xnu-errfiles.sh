#!/bin/bash
# エラーの出たファイルを、ディレクトリと「最初のエラー」で分ける。
#   bash xnu-errfiles.sh ログ
L=${1:?ログ}
grep -o -E '^/root/yx/xnu/[^:]+:[0-9]+:[0-9]+: (fatal )?error: .*' "$L" | sed 's|^/root/yx/xnu/||' >/tmp/errs.txt
echo "== ディレクトリごとの、エラーの出たファイルの数"
cut -d: -f1 /tmp/errs.txt | sort -u | awk -F/ '{print $1"/"$2}' | sort | uniq -c | sort -rn | head -15
echo "== ファイルごとの最初のエラー (種類で数える)"
awk -F': ' '!seen[$1]++ {sub(/^[^:]+:[0-9]+:[0-9]+: /,""); print}' /tmp/errs.txt | sed -E "s/'[^']*'/'X'/g" | sort | uniq -c | sort -rn | head -15
