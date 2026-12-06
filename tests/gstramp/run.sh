#!/bin/bash
# %gs のトランポリン (src/ydkd-xnu/gstramp.c) の差分試験。tools/build.sh test-gstramp から動かす
# (PATH に x86_64-w64-mingw32-gcc と python3 が要る)。
# 共有キャッシュと dyld の形 (build/gstramp/cache-forms.txt) は mac_data から mkforms.sh で作る。mac_data は
# $YDK_MAC_DATA、このチェックアウトの mac_data、主のチェックアウト (git worktree の元) の mac_data の順に探し、
# 無ければその部分を SKIP する (手書きと sweep は走らせる)。
#   GSTRAMP_SEED=0x... で乱数の種を変える。GSTRAMP_REGEN=1 で cache-forms.txt を作り直す
set -u
cd "$(dirname "$0")/../.."
B=build/gstramp
mkdir -p "$B"
x86_64-w64-mingw32-gcc -D__USE_MINGW_ANSI_STDIO=1 -O2 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
	-o "$B/gstramp-test.exe" tests/gstramp/gstramp-test.c tests/gstramp/exec.S src/ydkd-xnu/gstramp.c || exit 1
forms=$B/cache-forms.txt
if [ ! -s "$forms" ] || [ -n "${GSTRAMP_REGEN:-}" ]; then
	M=
	main=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir 2>/dev/null || echo .)")
	for m in ${YDK_MAC_DATA:-} mac_data "$main/mac_data"; do
		if [ -f "$m/System/Library/dyld/dyld_shared_cache_x86_64h" ] && [ -f "$m/usr/lib/dyld" ]; then
			M=$m
			break
		fi
	done
	if [ -n "$M" ]; then
		echo "cache-forms.txt を $M から作る"
		bash tests/gstramp/mkforms.sh "$M" > /dev/null || exit 1
	else
		rm -f "$forms"
	fi
fi
"$B/gstramp-test.exe" "$forms" ${GSTRAMP_SEED:-}
