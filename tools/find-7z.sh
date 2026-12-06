#!/bin/bash
# 7-Zip の実行ファイルのパスを 1 行で出す (MSYS2 か Git Bash の bash で。見つからなければ 1 で終わる)。
#   SEVENZ=$(bash tools/find-7z.sh)
# 順: $SEVENZ、PATH の 7z / 7zz / 7za、scoop ($SCOOP か ~/scoop) の shims、Program Files の 7-Zip
if [ -n "${SEVENZ:-}" ]; then
	echo "$SEVENZ"
	exit 0
fi
for n in 7z 7zz 7za; do
	command -v "$n" && exit 0
done
to_unix() { cygpath -u "$1" 2>/dev/null || echo "$1"; }
for c in "${SCOOP:+$(to_unix "$SCOOP")/shims/7z}" "${USERPROFILE:+$(to_unix "$USERPROFILE")/scoop/shims/7z}" \
	"${PROGRAMFILES:+$(to_unix "$PROGRAMFILES")/7-Zip/7z}"; do
	[ -n "$c" ] && { [ -x "$c" ] || [ -x "$c.exe" ]; } && { echo "$c"; exit 0; }
done
echo "7-Zip が見つからない (SEVENZ で指定する)" >&2
exit 1
