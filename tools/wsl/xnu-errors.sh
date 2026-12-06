#!/bin/bash
# XNU のビルドのログから、コンパイルの結果とエラーの種類をまとめる。
#   bash xnu-errors.sh ログ
L=${1:?ログ}
echo "コンパイルしたファイル (CC/C++ の行): $(grep -c -E '^ +(CC|C\+\+) ' "$L")"
echo "エラーの出たファイル: $(grep -o -E '^/root/yx/xnu/[^:]+:[0-9]+:[0-9]+: (fatal )?error' "$L" | cut -d: -f1 | sort -u | wc -l)"
echo "== エラーの種類 (上位)"
grep -o -E '(fatal )?error: .*' "$L" | sed -E "s/'[^']*'/'X'/g; s/[0-9]+/N/g" | sort | uniq -c | sort -rn | head -15
echo "== 見つからないヘッダ"
grep -o -E "fatal error: '[^']+' file not found" "$L" | sort | uniq -c | sort -rn | head -15
