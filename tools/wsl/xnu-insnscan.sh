#!/bin/bash
# XNU のリンクに入るオブジェクトを逆アセンブルし、ユーザーモードで例外にならずに誤動作する命令を探す。
#   tools\wsl.ps1 xnu-insnscan.sh [一覧]
# 一覧の既定は xnu-arch-build.sh が作る $YX/build/xnu-arch.filelist (arch 層で置き換えた分を抜いたもの)。
#
# 探すもの (x1-plan.md の X1d の下準備):
# - %gs: / %fs: を使う読み書き。ユーザーモードでは TEB (gs) を読み書きしてしまう。パッチ 0002 の CPU_DATA() は
#   TLS の配列 (%gs:0x1480(,%reg,8)) を読むので、その形は gs-tls として別に数える
# - pushf / popf: IF をユーザーモードでは常に 1 と読み、popf の IF は黙って捨てられる
# - sgdt / sidt / sldt / str / smsw: 例外にならず (UMIP が無ければ) 偽の値を読む
# - rdgsbase / wrgsbase / rdfsbase / wrfsbase / swapgs (swapgs は例外になる)
# - syscall / sysenter: Windows のカーネルを呼んでしまう
#
# 出力:
# - $YX/build/xnu-insnscan.txt: 「種類 TAB オブジェクト TAB 関数 TAB 命令」の行
# - $POISON (既定 $YX/build/xnu.dylib.poison): gs-tls 以外を含む関数の一覧 (「関数 TAB 種類,種類」)。ydkd-xnu が
#   読み込み時にこれらの関数の先頭を int3 で塞ぎ、呼ばれたら名前を出して止まる
# fifo_queues.o の fifo_queue_dummy_symbol (sysenter / syscall) は呼ばれない飾りの記号なので除く。
set -euo pipefail
YX=${YX:-/root/yx}
LIST=${1:-$YX/build/xnu-arch.filelist}
OBJDUMP=/usr/lib/llvm-21/bin/llvm-objdump
OUT=$YX/build/xnu-insnscan.txt
POISON=${POISON:-$YX/build/xnu.dylib.poison}
# オブジェクトごとの結果を貯める (オブジェクトのほうが新しいときだけ読み直す。全部では 1 分ほどかかるため)
CACHE=$YX/build/insnscan-cache
[ -s "$LIST" ] || { echo "一覧が無い: $LIST (先に xnu-arch-build.sh)" >&2; exit 1; }

scan_one() {
	# --macho: Mach-O のコードの中のデータ (data-in-code、飛び先の表など) を命令として読まない
	# --no-symbolic-operands: 変位 (0x1480 など) を、たまたま同じ値の記号の名前で表示させない
	"$OBJDUMP" --macho -d --no-show-raw-insn --no-symbolic-operands "$1" 2>/dev/null | awk -v obj="${1#"$YX"/build/}" '
		/^[^ \t].*:$/ { fn = $0; sub(/:$/, "", fn); delete tlsreg; next }
		/^[ \t]+[0-9a-f]+:/ {
			l = $0
			kind = ""
			# コンパイラは TLS のスロットの番地を leaq 0x1480(,%reg,8), %X で作り、%gs:(%X) で読むことがある
			if (match(l, /leaq[ \t]+0x1480\(,%r[a-z0-9]+,8\), %r[a-z0-9]+/)) {
				r = substr(l, RSTART, RLENGTH); sub(/.*, /, "", r); tlsreg[r] = 1
			}
			if (l ~ /%gs:|%fs:/) {
				kind = (l ~ /%gs:0x1480\(,%r[a-z0-9]+,8\)/) ? "gs-tls" : "gs-fs"
				if (kind == "gs-fs" && match(l, /%gs:\(%r[a-z0-9]+\)/)) {
					r = substr(l, RSTART + 5, RLENGTH - 6)
					if (r in tlsreg) kind = "gs-tls"
				}
			}
			else if (l ~ /\t(pushf|popf)[qlw]?( |$)/) kind = "pushf-popf"
			else if (l ~ /\t(sgdt|sidt|sldt|str|smsw)[qlw]?( |$)/) kind = "desc-read"
			else if (l ~ /\t(rdgsbase|wrgsbase|rdfsbase|wrfsbase|swapgs)/) kind = "segbase"
			else if (l ~ /\t(syscall|sysenter)( |$)/) kind = "syscall"
			if (kind != "") {
				sub(/^[ \t]*[0-9a-f]+:[ \t]*/, "", l)
				gsub(/\t/, " ", l)
				print kind "\t" obj "\t" fn "\t" l
			}
		}'
}

: >"$OUT"
while read -r o; do
	[ -f "$o" ] || continue
	c=$CACHE/${o#/}.txt
	if [ ! -f "$c" ] || [ "$o" -nt "$c" ]; then
		mkdir -p "$(dirname "$c")"
		scan_one "$o" >"$c.tmp"
		mv "$c.tmp" "$c"
	fi
	cat "$c" >>"$OUT"
done <"$LIST"

# arch 層 (xnu-arch-obj) は塞がない: TEB のスタックの範囲を書くなど、%gs をわざと使う (cswitch_ydk.s)
awk -F'\t' '$1 != "gs-tls" && $3 != "fifo_queue_dummy_symbol" && $2 !~ /^xnu-arch-obj\// && !seen[$3 SUBSEP $1]++ {
	k[$3] = ($3 in k) ? k[$3] "," $1 : $1
} END { for (f in k) print f "\t" k[f] }' "$OUT" | sort >"$POISON"

echo "== 種類ごとの数"
cut -f1 "$OUT" | sort | uniq -c
echo "== gs-tls 以外: オブジェクトごとの数"
awk -F'\t' '$1 != "gs-tls" { print $1 "\t" $2 }' "$OUT" | sort | uniq -c | sort -rn
echo "全部: $OUT、塞ぐ関数 $(wc -l <"$POISON") 個: $POISON"
