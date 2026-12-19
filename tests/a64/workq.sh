# 変換したコードの速さを比べる組 (worka.sh から計算の重いものと、plutil): arm64e 版だけ。wk: の行は「true を引いた ms」も出す
now() { t=$(/apple/date +%s%N); echo $((t/1000)); }
m() {
	nm=$1; in=$2; shift 2
	b=999999999; for k in 1 2 3 4 5; do s=$(now); /apple/"$@" <$in >/tmp/out 2>&1; e=$(now); d=$((e-s)); [ $d -lt $b ] && b=$d; done
	[ "$nm" = true ] && t0=$b
	echo "wk: $nm $((b/1000)) ms net $(((b-t0)/1000)) md5 $(/apple/md5 -q /tmp/out)"
}
/apple/awk 'BEGIN{x=7;for(i=0;i<120000;i++){x=(x*1103515245+12345)%2147483648; printf "%d line %d alpha beta gamma %d\n", x%100000, i, x%977}}' >/tmp/big
/apple/awk 'BEGIN{printf "{\"items\":["; for(i=0;i<20000;i++){if(i)printf ","; printf "{\"id\":%d,\"name\":\"item %d alpha\",\"v\":[%d,%d,%.3f],\"ok\":%s,\"m\":{\"k%d\":\"x%d\"}}", i, i, i*7, i%13, i/7.0, (i%2?"true":"false"), i%50, i} printf "]}\n"}' >/tmp/big.json
/apple/plutil -convert xml1 -o /tmp/big.plist /tmp/big.json
/apple/plutil -convert binary1 -o /tmp/big.bplist /tmp/big.json
m true /dev/null true
m awk-int /dev/null awk 'BEGIN {for(i=0;i<1500000;i++) x=(x*31+i)%1000003; print x}'
m awk-text /tmp/big awk '{n[$6]+=$1; l+=length($0)} END {for(k in n) t+=n[k]*k; print t, l}'
m sort /tmp/big sort -k6n -k1n
m grep /tmp/big grep -cE '9[0-9]+ line .*(7|gamma 1)[0-9]$'
m sed /tmp/big sed -e 's/alpha \(beta\)/\1-\1/' -e 's/[0-9]*$/X/'
m tr /tmp/big tr a-z A-Z
m gzip /tmp/big gzip -c
m bc /dev/null bc -l /apple/bc2.in
m jq /dev/null jq -n '[range(60000)|{a:.,b:(.*1.5|tostring)}]|map(select(.a%3==0))|length'
m sqlite /dev/null sqlite3 :memory: 'create table t(a integer primary key,b,c); with recursive c(x) as (select 1 union all select x+1 from c where x<150000) insert into t select x,(x*7919)%10007,hex(x) from c; create index i on t(b); select count(*),sum(a) from t where b between 100 and 900; select substr(c,1,2) k,count(*) from t group by k order by 2 desc limit 5;'
m zsh /dev/null zsh -fc 'for ((i=0;i<200000;i++)); do ((x=(x*31+i)%1000003)); done; echo $x'
m xxd /tmp/big xxd
m pl-xml2json /dev/null plutil -convert json -o - /tmp/big.plist
m pl-bin2xml /dev/null plutil -convert xml1 -o - /tmp/big.bplist
m pl-json2bin /dev/null plutil -convert binary1 -o - /tmp/big.json
