# tests/a64/press.sh: メモリを押し出しながら (大きなファイルを読み続ける)、arm64e のプログラムを 4 つ並べて走らせる (busybox の sh で)。
# 署名の 16 KB 単位のページが一部だけ追い出された時の、読み直しとやり直し (パッチ 0049) の試験
#   pwsh -File tests\a64\dyn.ps1 -Mem 1024 -Ok sqlite3,awk,bash,plutil -Cmds 'sh /apple/press.sh' -Watchdog 400 -BootArgs ydk_csv=1
( while [ ! -f /tmp/stop ]; do for f in /System/Library/dyld/dyld_shared_cache_arm64e /System/Library/dyld/dyld_shared_cache_arm64e.0*; do [ -f /tmp/stop ] || cat $f >/dev/null 2>&1; done; done ) &
bg=$!
i=0; while [ $i -lt 400 ]; do echo "line $((i*7919%1000)) alpha beta $i"; i=$((i+1)); done >/tmp/in
w() { k=0; while [ $k -lt $2 ]; do
 a=$(/apple/sqlite3 :memory: 'select 6*7' 2>&1); [ "$a" = 42 ] || { echo "pr: NG sqlite $1 $k [$a]"; echo x >>/tmp/ng; }
 a=$(/apple/awk '{s+=$2} END {print s}' /tmp/in 2>&1); [ "$a" = 200200 ] || { echo "pr: NG awk $1 $k [$a]"; echo x >>/tmp/ng; }
 a=$(/apple/bash -c 'echo $((1+2))' 2>&1); [ "$a" = 3 ] || { echo "pr: NG bash $1 $k [$a]"; echo x >>/tmp/ng; }
 a=$(/apple/plutil -convert json -o - /apple/t.plist 2>&1 | wc -c); [ "$a" -gt 20 ] || { echo "pr: NG plutil $1 $k [$a]"; echo x >>/tmp/ng; }
 k=$((k+1)); done; }
rm -f /tmp/ng /tmp/stop; touch /tmp/ng
for p in 1 2 3 4; do w $p 60 & ps="$ps $!"; done; wait $ps
touch /tmp/stop; wait $bg
echo "pr: 960 回、失敗 $(wc -l </tmp/ng)"