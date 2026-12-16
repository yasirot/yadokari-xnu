# ハッシュと暗号を arm64e 版 (/apple/X) と x86_64 版 (/apple/x_X) で比べる。CPU の名乗り (a64_sysctl) で選ばれる専用命令の道を通す
/apple/x_dd if=/dev/urandom of=/tmp/r bs=1000 count=777 2>/dev/null; bad=0; n=0
t() { n=$((n+1)); [ -n "$2" ] && [ "$2" = "$3" ] || { bad=$((bad+1)); echo "ssl: NG $1 [$2] [$3]"; }; }
for a in md5 sha1 sha224 sha256 sha384 sha512; do t $a "$(/apple/openssl dgst -$a </tmp/r)" "$(/apple/x_openssl dgst -$a </tmp/r)"; done
K=00112233445566778899aabbccddeeff
for a in aes-128-cbc aes-128-ctr aes-128-ecb aes-256-cbc aes-256-ctr chacha; do
	k=$K; [ "${a#aes-128}" = "$a" ] && k=$K$K
	t $a "$(/apple/openssl enc -$a -K $k -iv $K </tmp/r 2>/dev/null | /apple/x_md5)" "$(/apple/x_openssl enc -$a -K $k -iv $K </tmp/r 2>/dev/null | /apple/x_md5)"
	/apple/x_openssl enc -$a -K $k -iv $K </tmp/r >/tmp/e 2>/dev/null; t "$a-d" "$(/apple/openssl enc -d -$a -K $k -iv $K </tmp/e 2>/dev/null | /apple/x_md5)" "$(/apple/x_md5 </tmp/r)"
done
/apple/x_openssl genrsa -out /tmp/k.pem 2048 2>/dev/null; /apple/x_openssl rsa -in /tmp/k.pem -pubout -out /tmp/p.pem 2>/dev/null
/apple/openssl dgst -sha256 -sign /tmp/k.pem -out /tmp/sa /tmp/r; t rsa "$(/apple/x_openssl dgst -sha256 -verify /tmp/p.pem -signature /tmp/sa /tmp/r)" "Verified OK"
echo "ssl: $n 項目、違い $bad"
