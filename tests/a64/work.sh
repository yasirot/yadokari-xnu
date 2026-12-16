# 計算の主なものを、arm64e 版 (/apple/X) と x86_64 版 (/apple/x_X) で測る: 起動の分 (true) を引いた比も出す
now() { t=$(/apple/x_date +%s%N); echo $((t/1000)); }
m() {
	nm=$1; shift
	for v in "" x_; do b=999999999; for k in 1 2 3; do s=$(now); /apple/$v"$@" </tmp/big >/tmp/out$v 2>&1; e=$(now); d=$((e-s)); [ $d -lt $b ] && b=$d; done; [ -z "$v" ] && a=$b || x=$b; done
	[ "$nm" = true ] && { ta=$a; tx=$x; }
	same=同じ; [ "$(/apple/x_md5 -q /tmp/out)" = "$(/apple/x_md5 -q /tmp/outx_)" ] || same=違う
	echo "wk: $nm arm64 $((a/1000)) ms x86_64 $((x/1000)) ms 比 $(( (a-ta)*100/(x-tx+1) ))% 答え $same"
}
/apple/x_awk 'BEGIN{x=7;for(i=0;i<120000;i++){x=(x*1103515245+12345)%2147483648; printf "%d line %d alpha beta gamma %d\n", x%100000, i, x%977}}' >/tmp/big
m true true
m awk-int awk 'BEGIN {for(i=0;i<1500000;i++) x=(x*31+i)%1000003; print x}'
m awk-float awk 'BEGIN {for(i=1;i<600000;i++) {s+=sin(i)*sqrt(i)/exp(i%7)}; printf "%.10g\n", s}'
m awk-text awk '{n[$6]+=$1; l+=length($0)} END {for(k in n) t+=n[k]*k; print t, l}'
m sort sort -k6n -k1n
m sort-text sort
m grep grep -cE '9[0-9]+ line .*(7|gamma 1)[0-9]$'
m sed sed -e 's/alpha \(beta\)/\1-\1/' -e 's/[0-9]*$/X/'
m wc wc
m tr tr a-z A-Z
m gzip gzip -c
m md5 md5
m sha1 openssl dgst -sha1
m sha512 openssl dgst -sha512
m aes openssl enc -aes-256-cbc -K 00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff -iv 000102030405060708090a0b0c0d0e0f
m chacha openssl enc -chacha -K 00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff -iv 000102030405060708090a0b0c0d0e0f
m rsa openssl prime -generate -bits 256 -hex
m bc bc -l /apple/bc2.in
m jq jq -n '[range(60000)|{a:.,b:(.*1.5|tostring)}]|map(select(.a%3==0))|length'
m sqlite sqlite3 :memory: 'create table t(a integer primary key,b,c); with recursive c(x) as (select 1 union all select x+1 from c where x<150000) insert into t select x,(x*7919)%10007,hex(x) from c; create index i on t(b); select count(*),sum(a) from t where b between 100 and 900; select substr(c,1,2) k,count(*) from t group by k order by 2 desc limit 5;'
m zsh zsh -fc 'for ((i=0;i<200000;i++)); do ((x=(x*31+i)%1000003)); done; echo $x'
m bash bash -c 'for ((i=0;i<150000;i++)); do ((x=(x*31+i)%1000003)); done; echo $x'
m xxd xxd