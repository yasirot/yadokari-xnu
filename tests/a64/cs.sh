# tests/a64/cs.sh: 署名の照合 (パッチ 0049) の試験。tamper.py が壊した写しを走らせて、終了コードを見る (busybox の sh で)
#   python -I tests/a64/tamper.py build/a64/sys/bin/awk build/a64/sys/bin cawk     (sort は csort)
#   pwsh -File tests\a64\dyn.ps1 -Ok cawk_ok,cawk_entry,cawk_near,cawk_head,cawk_data,cawk_soft,csort_... -Cmds 'sh /apple/cs.sh' -Cache <両方のキャッシュ>
# _x の付くもの (x86_64) は比べるため: x86_64 のプロセスは、ホストが命令を書き換えるので今も殺さない (パッチ 0005)。先頭のページだけ exec が見る
ok=0; ng=0
t() { # t 期待 名前 (期待: 終了コード)
	want=$1; n=$2; shift 2
	"$n" "$@" </tmp/in >/tmp/o 2>&1; rc=$?
	if [ $rc = $want ]; then ok=$((ok+1)); r=OK; else ng=$((ng+1)); r=NG; fi
	echo "cs: $r $n rc $rc (期待 $want) $(head -c 60 /tmp/o | tr '\n' '|')"
}
echo "b a" >/tmp/in
for x in '' _x; do
	for b in awk sort; do
		if [ $b = awk ]; then set -- '{print $2}'; else set --; fi
		k=137; [ "$x" = _x ] && k=0
		t 0 /apple/c${b}_ok$x "$@"
		# 殺さない時は、壊した命令を本当に実行する。awk の変えた所は踏まないが、sort は踏むので飛ばす
		[ $b$x = sort_x ] || t $k /apple/c${b}_entry$x "$@"
		t $k /apple/c${b}_near$x "$@"
		t 137 /apple/c${b}_head$x "$@"
		t $k /apple/c${b}_data$x "$@"
		[ $b = sort ] || t 0 /apple/c${b}_soft$x "$@"
	done
done
# 何度か走らせて照合が済んだ後に、ファイルへ 1 バイト書く (0x9c40 は入口と同じ 16 KB の、別のページ)
cp /apple/cawk_ok /tmp/cawk_ok; chmod 755 /tmp/cawk_ok
for i in 1 2 3; do t 0 /tmp/cawk_ok '{print $1}'; done
printf X | /apple/x_dd of=/tmp/cawk_ok bs=1 seek=40000 conv=notrunc 2>/dev/null # busybox の dd は conv を知らない
t 137 /tmp/cawk_ok '{print $1}'
t 0 /apple/cawk_ok '{print $1}'
# 並べて何度も (同じ 16 KB の別々のページを、同時に初めて踏む)
i=0; bad=0
while [ $i -lt 20 ]; do
	cp /apple/csort_ok /tmp/csort_ok; chmod 755 /tmp/csort_ok
	for j in 1 2 3 4 5 6; do /tmp/csort_ok </tmp/in >/tmp/o$j 2>&1 & done; wait
	for j in 1 2 3 4 5 6; do [ "$(cat /tmp/o$j)" = "b a" ] || bad=$((bad+1)); done
	rm -f /tmp/csort_ok; i=$((i+1))
done
if [ $bad = 0 ]; then ok=$((ok+1)); else ng=$((ng+1)); fi
echo "cs: 並べて 120 回、失敗 $bad"
echo "cs: 合計 OK $ok NG $ng"
