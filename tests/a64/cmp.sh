# tests/a64/cmp.sh: 同じ Apple のプログラムの arm64e 版 (/apple/X) と x86_64 版 (/apple/x_X) の出力と終了コードを比べる (busybox の sh で)
ok=0; ng=0
t() { # t 名前 引数...
	p=$1; shift
	/apple/$p "$@" </tmp/in >/tmp/a 2>/tmp/ae; ra=$?
	# x86_64 版は別の名前 (x_X) で置いてあるので、argv[0] だけ元の名前にする (cal などは名前で動きが変わる)
	/apple/x_bash -c 'n=$1; shift; exec -a /apple/$n /apple/x_$n "$@"' _ $p "$@" </tmp/in >/tmp/x 2>/tmp/xe; rx=$?
	for f in x xe; do /apple/x_sed "s/x_$p/$p/g" /tmp/$f >/tmp/y; cat /tmp/y >/tmp/$f; done
	if [ $ra = $rx ] && [ "$(/apple/x_md5 -q /tmp/a /tmp/ae)" = "$(/apple/x_md5 -q /tmp/x /tmp/xe)" ]; then ok=$((ok+1)); echo "cmp: OK $p $* (rc $ra, $(wc -c </tmp/a) bytes)"
	else ng=$((ng+1)); echo "cmp: NG $p $* (arm64 rc $ra / x86_64 rc $rx)"; echo "  a: $(head -c 300 /tmp/a /tmp/ae | tr '\n' '|')"; echo "  x: $(head -c 300 /tmp/x /tmp/xe | tr '\n' '|')"; fi
}
i=0; : >/tmp/in; while [ $i -lt 400 ]; do echo "line $((i*7919%1000)) alpha beta $i"; i=$((i+1)); done >/tmp/in
export TZ=UTC PATH=/apple:/bin
t true
t echo hello arm64e
t ls -la /
t ls -laR /usr /bin
t cat
t cat /tmp/in /tmp/nothing
t wc
t sort -n -k2
t sort -R --random-source=/tmp/in
t awk '{s+=$2; n[$2%7]++} END {print s, n[3], sin(1), exp(2.5), log(10)/3}'
t awk 'BEGIN {for(i=0;i<20000;i++) x=(x*31+i)%1000003; printf "%d %.15g\n", x, x/7}'
t awk 'function f(n) {return n ? f(n-1)+1 : 0} BEGIN {print f(3000)}' # 深い呼び出し (JIT が戻り番地を積みすぎて捨てる道を通る)
t grep -nE 'line (1|22|3[0-9]+) .*[05]$'
t sed -n 's/alpha \(beta\)/\1-\1/p;20q'
t find /usr /bin -type f
t bc -l /apple/bc.in
t gzip -c
t md5 /tmp/in
t xxd -l 200
t tr a-z A-Z
t dd bs=1000 count=3 status=none
t cal 12 2026
t date -r 1700000000
t env -i A=1 B=2
t sysctl -n kern.osrelease hw.memsize
t file /tmp/in /apple/ls
t openssl sha256 /tmp/in
t openssl enc -aes-128-ctr -K 00112233445566778899aabbccddeeff -iv 000102030405060708090a0b0c0d0e0f -base64
t jq -nc '[range(50)]|map(.*1.5)|{s:add,m:max}'
t sqlite3 :memory: 'create table t(a,b); with recursive c(x) as (select 1 union all select x+1 from c where x<3000) insert into t select x,x*x%97 from c; select count(*),sum(b),avg(b),max(a) from t group by b%3; select round(sqrt(2),12);'
t plutil -p /apple/t.plist
t plutil -convert json -o - /apple/t.plist
t bash -c 'x=0; for i in $(echo 1 2 3 4 5); do x=$((x+i)); done; echo $x; echo abc | cat | tr a-z A-Z; (exit 7); echo $?'
t bash -c 'trap "echo got" USR1; kill -USR1 $$; sleep 0 2>/dev/null; f() { echo $(( $1 * 2 )); }; f 21; for i in 1 2 3; do (exit $i) & wait $!; echo $?; done'
t zsh -fc 'a=(3 1 2); echo ${(o)a}; printf "%05.2f\n" 3.14159; echo $(( 2**40 )); ls / | wc -l'
t sh -c 'echo sh $((6*7))'
t ps -o pid,comm -p 1
echo "cmp: 合計 OK $ok NG $ng"
