# CoreFoundation / Foundation を使う重さ (plutil): arm64e 版だけ。worka.sh と同じ形で wk: の行を出す
now() { t=$(/apple/date +%s%N); echo $((t/1000)); }
m() {
	nm=$1; shift
	b=999999999; for k in 1 2 3; do s=$(now); /apple/"$@" </dev/null >/tmp/out 2>&1; e=$(now); d=$((e-s)); [ $d -lt $b ] && b=$d; done
	echo "wk: $nm arm64 $((b/1000)) ms md5 $(/apple/md5 -q /tmp/out)"
}
/apple/awk 'BEGIN{printf "{\"items\":["; for(i=0;i<20000;i++){if(i)printf ","; printf "{\"id\":%d,\"name\":\"item %d alpha\",\"v\":[%d,%d,%.3f],\"ok\":%s,\"m\":{\"k%d\":\"x%d\"}}", i, i, i*7, i%13, i/7.0, (i%2?"true":"false"), i%50, i} printf "]}\n"}' >/tmp/big.json
/apple/plutil -convert xml1 -o /tmp/big.plist /tmp/big.json
/apple/plutil -convert binary1 -o /tmp/big.bplist /tmp/big.json
m true true
m pl-xml2json plutil -convert json -o - /tmp/big.plist
m pl-bin2xml plutil -convert xml1 -o - /tmp/big.bplist
m pl-json2bin plutil -convert binary1 -o - /tmp/big.json
m pl-lint plutil -lint /tmp/big.plist
m pl-p plutil -p /tmp/big.bplist
