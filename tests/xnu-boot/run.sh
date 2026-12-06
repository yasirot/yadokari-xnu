#!/bin/bash
# X1c の最初の段階の試験: ydkd-xnu が XNU の dylib (build/xnu.dylib) を読み込み、arch 層の入口を呼ぶ。
#   bash tools/build.sh test-xnu-boot
# build/xnu.dylib は WSL で作る (tools/wsl/xnu-arch-build.sh。tools/xnu-boot.ps1 がビルドから試験までを通す)。
# 入口の無い dylib の試験に、tests/kload の toy.dylib を使う (無ければ作る)。
set -u
cd "$(dirname "$0")/../.."
X=build/ydkd-xnu.exe
D=${XNU_DYLIB:-build/xnu.dylib} # 案 A の版は XNU_DYLIB=build/plan-a/xnu.dylib
B=build/xnu-boot
mkdir -p "$B"
[ -f "$D" ] || { echo "FAIL $D が無い (先に tools/wsl/xnu-arch-build.sh)"; exit 1; }
[ -f build/kload/toy.dylib ] || bash tests/kload/run.sh >/dev/null
pass=0
fail=0
# ユーザーのプロセスの試験のバイナリ (tests/xnu-boot/user/*.s)。X0 と同じく clang と ld64.lld で作り、mkstatic.py で
# 静的な Mach-O にする
build_user() {
	clang -target x86_64-apple-macos11 -c "tests/xnu-boot/user/$1.s" -o "$B/$1.o" &&
		ld64.lld -arch x86_64 -platform_version macos 11.0 11.0 -e _start -headerpad 0x400 			"$B/$1.o" -o "$B/$1.lld" 2>"$B/$1.ldlog" &&
		python -I tools/mkstatic.py "$B/$1.lld" "$B/$1"
}
for t in console fork gsprobe superpage gsstorm sysstorm; do
	build_user $t || { echo "FAIL 試験のバイナリ $t を作れない"; exit 1; }
done
mkdir -p "$B/gsbin" && cp "$B/gsprobe" "$B/superpage" "$B/gsstorm" "$B/sysstorm" "$B/gsbin/"
# check 名前 期待する終了コード 標準出力に含まれる文字列 標準エラーに含まれる文字列 -- コマンド...
check() {
	local name=$1 want_rc=$2 want_out=$3 want_err=$4
	shift 5
	timeout 30 "$@" >"$B/$name.out" 2>"$B/$name.err"
	local rc=$?
	if [ "$rc" = "$want_rc" ] && { [ -z "$want_out" ] || grep -qF -- "$want_out" "$B/$name.out"; } &&
		{ [ -z "$want_err" ] || grep -qF -- "$want_err" "$B/$name.err"; }; then
		pass=$((pass + 1))
		echo "PASS $name"
	else
		fail=$((fail + 1))
		echo "FAIL $name: 終了コード $rc (期待 $want_rc)"
		sed 's/^/    out: /' "$B/$name.out" | head -5
		sed 's/^/    err: /' "$B/$name.err" | head -5
	fi
}
# 終了コードを問わず、標準出力と標準エラーを合わせた中に文字列があるか (起動が先へ進むと止まる所が変わる段の試験)
check_reach() {
	local name=$1 want=$2
	shift 3
	timeout 60 "$@" >"$B/$name.out" 2>&1
	if grep -qF -- "$want" "$B/$name.out"; then
		pass=$((pass + 1))
		echo "PASS $name"
	else
		fail=$((fail + 1))
		echo "FAIL $name: 「$want」が無い"
		tail -5 "$B/$name.out" | sed 's/^/    /'
	fi
}
check version 0 "xnu: Darwin Kernel Version 25.0.0" "" -- $X $D
check format-and-cpu 0 "xnu: 42 0x1234abcd cpu0" "" -- $X $D
# ホストが XNU をカーネルの窓の中の決まった番地 (0x0F8000100000) に置いたこと
check image-in-window 0 "version 0xf80" "" -- $X $D
# XNU 自身の範囲の定数が窓になっているか (patches/xnu/0003 を当てたときだけ)
if ls patches/xnu/0003-*.patch >/dev/null 2>&1; then
	check kernel-window 0 "xnu: window 0xf7f80000000-0xfffffffefff" "" -- $X $D
	check in-window 0 "in-window" "" -- $X $D
	# 窓の番地がポインタの詰め込みを往復する (patches/xnu/0004 のマスク。src/xnu-arch/selftest.c)
	check selftest-pack 0 "xnu: selftest pack ok 62 ng 0" "" -- $X $D
else
	# 案 A (tools/wsl/winpass): XNU の整数の番地は本物の形 (VM_MIN_KERNEL_AND_KEXT_ADDRESS など)、image のポインタは窓
	check kernel-real-form 0 "xnu: window 0xffffff7f80000000-0xffffffffffffefff version 0xf80" "" -- $X $D
	check selftest-pack 0 "ng 0" "" -- $X $D
fi
check missing-call 3 "" "arch 層にまだ無い記号 _ydk_test_missing_fn を呼んだ" -- $X --test=missing-call $D
check missing-read 3 "" "arch 層にまだ無い記号 _ydk_test_missing_data を読んだ" -- $X --test=missing-read $D
# XNU の panic() の文がホストに出て、ydkd-xnu が終了コード 6 で止まる (src/xnu-arch/machine_routines.c)
check panic 6 "panic(cpu 0 caller 0x" "XNU が panic で止まった" -- $X --test=panic $D
check panic-text 6 "): ydk test panic 42" "" -- $X --test=panic $D
# XNU の assert (ud1 のトラップ) の文が panic の道でホストに出る (src/xnu-arch/fatal_trap.c)
check assert 6 "Assertion failed: ops->test != YDK_TEST_ASSERT" "XNU が panic で止まった" -- $X --test=assert $D
# ユーザーモードで誤動作する命令を含む関数は、ホストが塞いで名前を出す (tools/wsl/xnu-insnscan.sh、xnu.dylib.poison)
check poison 3 "" "を含む関数 _hw_lock_byte_lock を呼んだ (_ydk_xnu_start+" -- $X --test=poison $D
# 固まったら、見張りが rip と呼んだ所を記号で出す (終了コード 8)
check hang 8 "" "呼んだ所 0: _ydk_xnu_start+" -- $X --watchdog=2 --test=hang $D
check hang-rip 8 "" "rip _ydk_test_hang" -- $X --watchdog=2 --test=hang $D
# 起動の表を書き出せる (実行はしない)。LOCKS 段の x86 の関数 (osfmk/i386/locks_i386.c) が並ぶ
check dump-startup 0 "xnu: startup 3 " "" -- $X --dump-startup $D
check dump-startup-x86 0 " _lck_init_pv " "" -- $X --dump-startup $D
# カーネルの窓への 4KB の写し (ホストの kmap / kunmap / kprotect、src/ydkd-xnu/physmem.c)。最後は読み出しだけのページへの書き込み (カーネルのページフォルトとして kernel_trap に届き、panic で止まる)
check kmap 6 "xnu: kmap ok (0 NG)" "XNU が panic で止まった" -- $X --test=kmap $D
# 起動 (src/xnu-arch/boot.c)。段ごとに 1 行を確かめる (internal/design/x1-plan.md の「段の刻み方」)
# 前の試験の出力 ($B/<前の名前>.out) に want があり、bad が無いか (同じ起動を何度も走らせないため)
check_out() {
	local name=$1 prev=$2 want=$3 bad=$4
	if grep -qF -- "$want" "$B/$prev.out" && ! grep -qF -- "$bad" "$B/$prev.out"; then
		pass=$((pass + 1))
		echo "PASS $name"
	else
		fail=$((fail + 1))
		echo "FAIL $name: 「$want」が無いか「$bad」がある ($prev の出力)"
		grep -F -- "commpage" "$B/$prev.out" | head -3 | sed 's/^/    /'
	fi
}
# 段 2: kernel_bootstrap の終わり (最初のカーネルのスレッドを作る) まで
check_reach boot-stage2 "kernel_bootstrap: kernel_thread_create" -- $X --watchdog=30 --boot --boot-args=startup_debug=1 $D
# 段 3: 最初のスレッドの切り替え (Load_context) の後、kernel_bootstrap_thread が走る
check_reach boot-stage3 "kernel_bootstrap_thread: sched_startup" -- $X --watchdog=30 --boot --boot-args=startup_debug=1 $D
# 段 5 (X1d の目標) の先: bsd_init がネットワーク (AES、乱数) を越え、ルートの装置を待つ (IOFindBSDRoot が IOMedia を
# 待つ)。見張りがスレッドの一覧を書き出させ (ydk_dump_request)、その中に bsd_init と IOFindBSDRoot が出る
check_reach boot-root-wait "from _IOFindBSDRoot+" -- $X --watchdog=25 --boot $D
# X2 の最初の一歩: RAM ディスクの静的な Mach-O (X0 の exit42) を mockfs のルートの /sbin/launchd として exec し、
# ydkproc の中で走らせる。syscall の exit(42) が XNU に届くと、init が終わったことで panic する
check_reach first-process "exit status 42" -- $X --watchdog=30 --boot --boot-args=rd=md0 --ramdisk=build/x0/exit42 $D
# init が /dev/console を開いて書く (km の tty からシリアルのコンソール、serial_ydk.c からホストへ)。exit(7)
check_reach console-write "hello from darwin on xnu" -- $X --watchdog=30 --boot --boot-args=rd=md0 --ramdisk=$B/console $D
check_out console-exit console-write "exit status 7" "NOT writable"
# fork: 子 (新しい ydkproc。COW の pmap) が書いて exit(3)、親が wait4 で待って exit(3 + 10)
check_reach fork "exit status 13" -- $X --watchdog=30 --boot --boot-args=rd=md0 --ramdisk=$B/fork $D
check_out fork-child fork "child: hello" "NOT writable"
# musl (Darwin の x86_64 向け。tools/userland/musl) で作った C のプログラム。WSL の tools/wsl/userland-build.sh tests が
# build/xnu-boot/musl_hello を作る (無ければ飛ばす)
if [ -f "$B/musl_hello" ]; then
	check_reach musl-hello "hello from musl on xnu: argc=1 argv0=/sbin/launchd Darwin malloc ok pid=1" -- 		$X --watchdog=30 --boot --boot-args=rd=md0 --ramdisk=$B/musl_hello $D
else
	echo "SKIP musl-hello (build/xnu-boot/musl_hello が無い。tools/wsl/userland-build.sh tests)"
fi
# red zone (tests/xnu-boot/user/redzone.c。internal/design/x1-plan.md の「実験 E8」): rsp の下に印を置き、YMM を使った状態で
# ページフォルトを起こす。VEH (既定) では Windows の例外の記録で壊れ (終了コード 1)、デバッガーの口 (YDK_TRAP=debug)
# では壊れない (終了コード 0)
if [ -f "$B/redzone" ]; then
	check_reach redzone-veh "exit status 1 )" -- env YDK_TRAP=veh $X --watchdog=30 --boot --boot-args=rd=md0 --ramdisk=$B/redzone $D
	check_reach redzone-debug "exit status 0 )" -- env YDK_TRAP=debug $X --watchdog=30 --boot --boot-args=rd=md0 --ramdisk=$B/redzone $D
fi
# YMM の上半分がページフォルトの往復で保たれる (tests/xnu-boot/user/ymmfault.c。Apple のコードは AVX を使う)
if [ -f "$B/ymmfault" ]; then
	check_reach ymmfault-veh "exit status 0 )" -- env YDK_TRAP=veh $X --watchdog=30 --boot --boot-args=rd=md0 --ramdisk=$B/ymmfault $D
	check_reach ymmfault-debug "exit status 0 )" -- env YDK_TRAP=debug $X --watchdog=30 --boot --boot-args=rd=md0 --ramdisk=$B/ymmfault $D
fi
# busybox (tools/wsl/userland-build.sh busybox が build/xnu-boot/busybox を作る。無ければ飛ばす)。init として
# ログインの ash になり、標準入力 (コンソール) のコマンドを実行する。子のプロセス (ls) の後の SIGCHLD の配達と
# sigreturn も通る。exit 3 で init が終わり、XNU が panic で止まる
# check_console 名前 RAM ディスク 入力 -- 出力に含まれる文字列...
# 入力をコンソール (標準入力) から与えて起動する。コンソールは入力を写し返すので、期待する文字列は入力に
# 現れない形 (算術の結果など) にする
check_console() {
	local name=$1 rd=$2 input=$3
	shift 4
	printf '%b' "$input" >"$B/$name.in"
	timeout 60 $X --watchdog=40 --boot --boot-args=rd=md0 --ramdisk=$rd $D <"$B/$name.in" >"$B/$name.out" 2>&1
	for want in "$@"; do
		if grep -qF -- "$want" "$B/$name.out"; then
			pass=$((pass + 1))
			echo "PASS $name: $want"
		else
			fail=$((fail + 1))
			echo "FAIL $name: 「$want」が無い"
			tail -5 "$B/$name.out" | sed 's/^/    /'
		fi
	done
}
if [ -f "$B/busybox" ]; then
	check_console busybox "$B/busybox" 'X=bb; echo $X-$((6*7))\nls -l /dev/console\necho after-child\nexit 3\n' -- \
		"built-in shell (ash)" "bb-42" "/dev/console" "after-child" "exit status 3"
else
	echo "SKIP busybox (build/xnu-boot/busybox が無い。tools/wsl/userland-build.sh busybox)"
fi
# 小さなディストリ (tools/userland/mkrootfs.py が build/xnu-boot/rootfs.cpio を作る)。arch 層の ramfs が cpio を
# ルートに広げ、/sbin/launchd (busybox へのシンボリックリンク) が /etc/profile を読むログインの ash になる。
# ディレクトリ、読み書き、作る・動かす・消す、シンボリックリンク、ファイルシステムからの exec、getcwd (F_GETPATH)
if [ -f "$B/rootfs.cpio" ]; then
	check_console rootfs "$B/rootfs.cpio" 'ls /\ncat /etc/passwd\ncd /etc\necho cwd=$(pwd)\necho $((40+2))-fs > /tmp/x; cat /tmp/x\nmkdir /tmp/d && mv /tmp/x /tmp/d/moved$((1+1)) && ls /tmp/d\nrm /tmp/d/* && rmdir /tmp/d && echo rm-$((5*5))\nln -s /etc/passwd /tmp/pw && ls -l /tmp/pw\n/bin/busybox echo exec-$((3*3))\n[ $(date +%Y) -gt 2000 ] && echo year-ok\nprintf "\\346\\227\\245\\n"\necho tty=$(tty)\nsleep 1 & i=0; while [ $i -lt 1000000 ]; do i=$((i+1)); done; echo loop-$i\nexit 3\n' -- \
		"ramfs: RAM ディスクの cpio から" "yadokari-xnu: XNU (Darwin)" "sbin" "root:x:0:0:root:/root:/bin/sh" \
		"cwd=/etc" "yadokari:/etc#" "42-fs" "moved2" "rm-25" "-> /etc/passwd" "exec-9" "year-ok" "日" "tty=/dev/console" "loop-1000000" "exit status 3"
else
	echo "SKIP rootfs (build/xnu-boot/rootfs.cpio が無い。tools/wsl/userland-build.sh busybox)"
fi
# %gs の書き換え (internal/design/x1-plan.md の「2: %gs のトランポリン」。tests/xnu-boot/user/gsprobe.s): --hostdir で置いた
# プログラムの %gs の命令を hostfs が書き換え (既定。YDK_GS_TRAMP=0 で切る)、int3 の真似 (カーネル)、速い形と汎用の形の
# トランポリン (TEB の TlsSlots[63] から TSD の基点を読む) で、thread_fast_set_cthread_self で決めた TSD を読み書きする。
# 両方の口で。終了コード 0 なら gs-50
if [ -f "$B/rootfs.cpio" ]; then
	printf '/gst/gsprobe; echo gs-$((50+$?))\nexit 3\n' >"$B/gsprobe.in"
	for m in veh debug; do
		MSYS_NO_PATHCONV=1 YDK_TRAP=$m timeout 120 $X --watchdog=90 --boot --boot-args=rd=md0 \
			--ramdisk=$B/rootfs.cpio --hostdir=/gst=$B/gsbin $D <"$B/gsprobe.in" >"$B/gsprobe-$m.out" 2>&1
		for want in "%gs 4 個 (トランポリン 1 + 2、int3 1" "gs-50"; do
			if grep -qaF -- "$want" "$B/gsprobe-$m.out"; then
				pass=$((pass + 1))
				echo "PASS gsprobe-$m: $want"
			else
				fail=$((fail + 1))
				echo "FAIL gsprobe-$m: 「$want」が無い"
				tail -5 "$B/gsprobe-$m.out" | sed 's/^/    /'
			fi
		done
	done
	# superpage (2MB) を外したら、どの 4KB にも触れなくなる (段 7 の T6。tests/xnu-boot/user/superpage.s)。
	# 外した後の書き込みが SIGSEGV になる ($? が 139)。ビューが残ると 1
	printf '/gst/superpage; echo sp-$?\nexit 3\n' >"$B/superpage.in"
	for m in veh debug; do
		MSYS_NO_PATHCONV=1 YDK_TRAP=$m timeout 120 $X --watchdog=90 --boot --boot-args=rd=md0 			--ramdisk=$B/rootfs.cpio --hostdir=/gst=$B/gsbin $D <"$B/superpage.in" >"$B/superpage-$m.out" 2>&1
		if grep -qaF -- "sp-139" "$B/superpage-$m.out"; then
			pass=$((pass + 1))
			echo "PASS superpage-$m"
		else
			fail=$((fail + 1))
			echo "FAIL superpage-$m: 「sp-139」が無い"
			grep -a "sp-" "$B/superpage-$m.out" | head -2 | sed 's/^/    /'
		fi
	done
	# syscall の速い経路 (tests/xnu-boot/user/sysstorm.s。internal/design/x1-plan.md の「syscall の速い経路」): hostfs が
	# syscall をトランポリンにし、ydkproc が例外を使わずに渡す。getpid の速さ (sys-cyc)、1 ms の SIGALRM を浴びせながら
	# 戻り値、CF、レジスタ、red zone、xmm を確かめ、SA_RESTART の wait4 (引数 4 つ) のやり直しも通る。終了コード 0 なら rc-50
	printf '/gst/sysstorm; echo rc-$((50+$?))\nexit 3\n' >"$B/sysstorm.in"
	for m in veh debug; do
		MSYS_NO_PATHCONV=1 YDK_TRAP=$m timeout 200 $X --watchdog=150 --boot --boot-args=rd=md0 \
			--ramdisk=$B/rootfs.cpio --hostdir=/gst=$B/gsbin $D <"$B/sysstorm.in" >"$B/sysstorm-$m.out" 2>&1
		for want in "syscall のトランポリン 12 個、int3 0 個" "sysok-42" "rc-50"; do
			if grep -qaF -- "$want" "$B/sysstorm-$m.out"; then
				pass=$((pass + 1))
				echo "PASS sysstorm-$m: $want"
			else
				fail=$((fail + 1))
				echo "FAIL sysstorm-$m: 「$want」が無い"
				grep -a "sys-cyc\|rc-\|^6" "$B/sysstorm-$m.out" | head -3 | sed 's/^/    /'
			fi
		done
		grep -a "sys-cyc" "$B/sysstorm-$m.out" | sed "s/^/    $m: /"
	done
	# %gs のトランポリンの途中でシグナル (tests/xnu-boot/user/gsstorm.s): 1 ms ごとの SIGALRM を浴びせながら %gs の命令を
	# 3 億回繰り返し、値とフラグが毎回合い、シグナルを 10 回以上受ける。終了コード 0 なら st-50
	printf '/gst/gsstorm; echo st-$((50+$?))\nexit 3\n' >"$B/gsstorm.in"
	for m in veh debug; do
		MSYS_NO_PATHCONV=1 YDK_TRAP=$m timeout 300 $X --watchdog=240 --boot --boot-args=rd=md0 \
			--ramdisk=$B/rootfs.cpio --hostdir=/gst=$B/gsbin $D <"$B/gsstorm.in" >"$B/gsstorm-$m.out" 2>&1
		if grep -qaF -- "st-50" "$B/gsstorm-$m.out"; then
			pass=$((pass + 1))
			echo "PASS gsstorm-$m"
		else
			fail=$((fail + 1))
			echo "FAIL gsstorm-$m: 「st-50」が無い"
			grep -a "st-" "$B/gsstorm-$m.out" | head -2 | sed 's/^/    /'
		fi
	done
else
	echo "SKIP gsprobe (build/xnu-boot/rootfs.cpio が無い)"
fi
# X3: 本物の macOS のバイナリ (mac_data。利用者が自分の Mac から写したもの。リポジトリには入れない) が busybox の子の
# プロセスとして走る。dyld と Apple のコマンドと共有キャッシュ (4.7 GB) は --hostdir でホストのファイルとして見せ、
# hostfs が syscall と %gs の命令を書き換える。XNU が dyld を読み込み、dyld が共有キャッシュを共有領域に写し、libSystem を
# 初期化して、Apple の true、echo、ls が動く。デバッガーの口で、TEB の最初の 4 KB に毒を置き (YDK_TSD_POISON)、
# %gs の書き換え漏れが無いことも見る。共有キャッシュが無ければ、dyld が libSystem を探して「Library not loaded」を
# 出すところまで
DSC=mac_data/System/Library/dyld
if [ -f "$B/busybox" ] && [ -f mac_data/usr/lib/dyld ] && [ -f mac_data/usr/bin/true ] && [ -f mac_data/bin/echo ]; then
	rm -rf "$B/dyld-tree" "$B/apple-bin" "$B/dyld-lib" && mkdir -p "$B/dyld-tree" "$B/apple-bin" "$B/dyld-lib" &&
		cp mac_data/usr/lib/dyld "$B/dyld-lib/" && cp mac_data/usr/bin/true mac_data/bin/echo "$B/apple-bin/" &&
		{ [ ! -f mac_data/bin/ls ] || cp mac_data/bin/ls "$B/apple-bin/"; } &&
		cp -r tools/userland/rootfs/etc tools/userland/rootfs/.links "$B/dyld-tree/" &&
		python -I tools/userland/mkrootfs.py "$B/dyld.cpio" "$B/busybox" "$B/busybox.links" "$B/dyld-tree" >/dev/null
	HD="--hostdir=/usr/lib=$B/dyld-lib --hostdir=/apple=$B/apple-bin"
	if [ -f "$DSC/dyld_shared_cache_x86_64h" ]; then
		printf '/apple/true; echo rc-$((40+$?))\n/apple/echo apple-echo $((6*7))\necho ls-$(/apple/ls /apple | wc -l)\n' >"$B/dyld-child.in"
		set -- "ホストのファイルを" "shared cache slide" "rc-40" "apple-echo 42" "exit status 3"
		# あれば (mac_data に写したもの): zsh、bash、Apple の /bin/sh (/private/var/select/sh → /bin/bash)、sysctl、
		# Foundation の plutil、sw_vers (SystemVersion.plist)
		for c in zsh bash sh; do [ -f mac_data/bin/$c ] && cp mac_data/bin/$c "$B/apple-bin/"; done
		for c in sysctl plutil sw_vers; do
			for d in usr/bin usr/sbin; do [ -f mac_data/$d/$c ] && cp mac_data/$d/$c "$B/apple-bin/"; done
		done
		if [ -f "$B/apple-bin/zsh" ] && [ -f "$B/apple-bin/bash" ] && [ -f "$B/apple-bin/sh" ]; then
			{
				echo "/apple/zsh -c 'echo zsh-\$((6*7))'"
				echo "/apple/bash -c 'echo bash-\$((7*7))'"
				echo "/apple/sh -c 'echo sh-\$((8*8))'"
			} >>"$B/dyld-child.in"
			set -- "$@" "zsh-42" "bash-49" "sh-64"
		fi
		if [ -f "$B/apple-bin/sysctl" ]; then
			echo '/apple/sysctl kern.ostype' >>"$B/dyld-child.in"
			set -- "$@" "kern.ostype: Darwin"
		fi
		if [ -f "$B/apple-bin/plutil" ]; then
			echo '/apple/plutil -help | head -1' >>"$B/dyld-child.in"
			set -- "$@" "plutil: [command_option]"
		fi
		if [ -f "$B/apple-bin/sw_vers" ] && [ -f mac_data/System/Library/CoreServices/SystemVersion.plist ]; then
			echo '/apple/sw_vers' >>"$B/dyld-child.in"
			HD="$HD --hostdir=/System/Library/CoreServices=mac_data/System/Library/CoreServices"
			set -- "$@" "ProductName:"
		fi
		# 起動時の kext (xnu.dylib の横の xnu-kexts。System.kext の KPI の仮の kext) が読み込まれた kext として並ぶ
		# (自前の kextls。共有キャッシュの IOKit の OSKextCopyLoadedKextInfo を使う)
		if [ -f build/xnu-boot/kextls ] && [ -d "$(dirname "$D")/xnu-kexts" ]; then
			cp build/xnu-boot/kextls "$B/apple-bin/"
			echo '/apple/kextls | grep -c com.apple.kpi | sed s/^/kpi-/' >>"$B/dyld-child.in"
			echo '/apple/kextls com.apple.kpi.bsd' >>"$B/dyld-child.in"
			set -- "$@" "kpi-9" "com.apple.kpi.bsd (25.0.0)"
			# pthread は本物の kext (libpthread の kern/ から作り、kxld でリンクする。xnu-kexts/pthread.kext)
			if [ -d "$(dirname "$D")/xnu-kexts/pthread.kext" ]; then
				echo '/apple/kextls com.apple.kec.pthread' >>"$B/dyld-child.in"
				set -- "$@" "com.apple.kec.pthread (1)"
			fi
			# kextload (自前の道具。mkext を kext_request で渡し、kxld がリンクする): C++ の kext A と、A の子クラスを
			# 持つ kext B (tests/kexts)。B の start が A の仮想関数の上書きを呼べば 42
			if [ -f build/xnu-boot/kextload ] && [ -d "$(dirname "$D")/test-kexts/YdkTestB.kext" ]; then
				cp build/xnu-boot/kextload "$B/apple-bin/"
				HD="$HD --hostdir=/Library/Extensions=$(dirname "$D")/test-kexts"
				echo '/apple/kextload /Library/Extensions/YdkTestA.kext' >>"$B/dyld-child.in"
				echo '/apple/kextload /Library/Extensions/YdkTestB.kext' >>"$B/dyld-child.in"
				echo '/apple/kextls com.yadokari.test.B' >>"$B/dyld-child.in"
				set -- "$@" "ydktest: YdkTestB start value=42" "com.yadokari.test.B (1.0.0)"
			fi
		fi
		# /apple の ls (コマンドの数)
		set -- "$@" "ls-$(ls "$B/apple-bin" | wc -l | tr -d ' ')"
		printf 'exit 3\n' >>"$B/dyld-child.in"
		MSYS_NO_PATHCONV=1 YDK_TRAP=debug YDK_TSD_POISON=1 timeout 300 $X --watchdog=240 --boot --boot-args=rd=md0 \
			--ramdisk=$B/dyld.cpio $HD --hostdir=/System/Library/dyld=$DSC $D <"$B/dyld-child.in" >"$B/dyld-child.out" 2>&1
	else
		printf '/apple/true; echo rc-$?\nexit 3\n' >"$B/dyld-child.in"
		MSYS_NO_PATHCONV=1 YDK_TRAP=debug timeout 90 $X --watchdog=60 --boot --boot-args=rd=md0 --ramdisk=$B/dyld.cpio $HD $D \
			<"$B/dyld-child.in" >"$B/dyld-child.out" 2>&1
		set -- "dyld[" "Library not loaded: /usr/lib/libSystem.B.dylib" "exit status 3"
	fi
	for want in "$@"; do
		if grep -qaF -- "$want" "$B/dyld-child.out"; then
			pass=$((pass + 1))
			echo "PASS dyld-child: $want"
		else
			fail=$((fail + 1))
			echo "FAIL dyld-child: 「$want」が無い"
			tail -5 "$B/dyld-child.out" | sed 's/^/    /'
		fi
	done
	set --
	if grep -qaF "%gs の書き換え漏れ" "$B/dyld-child.out"; then
		fail=$((fail + 1))
		echo "FAIL dyld-child: %gs の書き換え漏れ"
		grep -a "%gs の書き換え漏れ" "$B/dyld-child.out" | head -5 | sed 's/^/    /'
	else
		pass=$((pass + 1))
		echo "PASS dyld-child: %gs の書き換え漏れが無い"
	fi
else
	echo "SKIP dyld-child (mac_data/usr/lib/dyld か build/xnu-boot/busybox が無い)"
fi
# launchd の起動 (Apple の launchd が pid 1、LaunchDaemon の com.yadokari.console がコンソールに Apple の zsh を起こす。
# play.ps1 -Launchd と同じ)。mac_data を丸ごとルートに重ねる。launchd は止められない (kill -9 1 も EPERM) ので
# 見張り (--watchdog) で終わる。launchd が落ちていない (pid 1 exited が無い) ことも見る
if [ -f "$B/macroot.cpio" ] && [ -f mac_data/sbin/launchd ] && [ -f "$DSC/dyld_shared_cache_x86_64h" ]; then
	{
		sleep 40
		echo 'echo launchd-$((6*7))'
		sleep 8
	} | MSYS_NO_PATHCONV=1 YDK_TRAP=debug timeout 90 $X --watchdog=60 --boot --boot-args=rd=md0 --ramdisk=$B/macroot.cpio \
		--hostdir=/=mac_data --hostdir=/System/Library/LaunchDaemons=tools/userland/launchd $D >"$B/launchd.out" 2>&1
	if grep -qaF "pid 1 exited" "$B/launchd.out"; then
		fail=$((fail + 1))
		echo "FAIL launchd: launchd が落ちた (記録: $B/launchd.out)"
		grep -a "pid 1 exited" "$B/launchd.out" | head -2 | sed 's/^/    /'
	else
		pass=$((pass + 1))
		echo "PASS launchd: launchd が落ちていない"
	fi
	for want in "Early boot complete" "launchd-42"; do
		if grep -qaF -- "$want" "$B/launchd.out"; then
			pass=$((pass + 1))
			echo "PASS launchd: $want"
		else
			fail=$((fail + 1))
			echo "FAIL launchd: 「$want」が無い (記録: $B/launchd.out)"
			grep -a "pid 1 exited\|panic(" "$B/launchd.out" | head -3 | sed 's/^/    /'
		fi
	done
else
	echo "SKIP launchd (build/xnu-boot/macroot.cpio か mac_data の launchd と共有キャッシュが無い)"
fi
# 案 A の見張り (上の rootfs の起動の記録から): 本物の形のポインタ (pun の漏れ) が無く、ydkd-xnu の安全網も働かない
if [ -f "$B/rootfs.out" ] && ! ls patches/xnu/0003-*.patch >/dev/null 2>&1; then
	if grep -qF "Kernel virtual space from 0xffffff8000000000" "$B/rootfs.out" &&
		! grep -qaF "real-form pointer" "$B/rootfs.out" && ! grep -qaF "案 A: 本物の形のポインタ" "$B/rootfs.out"; then
		pass=$((pass + 1))
		echo "PASS plan-a-no-leak"
	else
		fail=$((fail + 1))
		echo "FAIL plan-a-no-leak"
		grep -a -e "real-form pointer" -e "案 A: 本物の形" "$B/rootfs.out" | head -5 | sed 's/^/    /'
	fi
fi
# 上の rootfs の loop-1000000: シェルがユーザーのモードで計算している間に SIGCHLD が届く (ホストのスレッドを
# その場で止めて今のレジスタからシグナルのフレームを作る。host ops 版 10 の ustop)。
# 時間差の入力 (キーボードの代わり): Ctrl-C (0x03) が前景の sleep を SIGINT で止める ($? が 130)、待った後の入力、↑の履歴
if [ -f "$B/rootfs.cpio" ]; then
	{ printf 'sleep 30\n'; sleep 10; printf '\003'; sleep 2; printf 'echo int-$?\n'; sleep 5
	  printf 'echo late-$((3+3))\n\033[A\nexit 3\n'; } |
		timeout 90 $X --watchdog=0 --boot --boot-args=rd=md0 --ramdisk=$B/rootfs.cpio $D >"$B/console-keys.out" 2>&1
	for want in "^C" "int-130" "exit status 3"; do
		if grep -qF -- "$want" "$B/console-keys.out"; then
			pass=$((pass + 1))
			echo "PASS console-keys: $want"
		else
			fail=$((fail + 1))
			echo "FAIL console-keys: 「$want」が無い"
		fi
	done
	if [ "$(grep -c '^late-6' "$B/console-keys.out")" = 2 ]; then
		pass=$((pass + 1))
		echo "PASS console-keys: 履歴 (late-6 が 2 回)"
	else
		fail=$((fail + 1))
		echo "FAIL console-keys: 履歴 (late-6 が 2 回ではない)"
	fi
fi
# 同じ出力: commpage のカーネル側のページが書き込み可 (タイマーの割り込みの中で書いてもフォルトしない)
check_out commpage-writable boot-root-wait "xnu: commpage64 kernel pte" "NOT writable"
check boot-stage1 0 "xnu: boot: stopped after stage 1" "" -- $X --watchdog=20 --boot --boot-args=ydk_stop=1 $D
# 16KB の別のスタック (TEB の範囲もそこ) から panic、assert、まだ無い記号。スレッドの切り替えの前の確かめ
check small-panic 6 "ydk small stack panic 7" "XNU が panic で止まった" -- $X --test=small-panic $D
check small-assert 6 "Assertion failed: ydk_small_test != YDK_TEST_SMALL_ASSERT" "" -- $X --test=small-assert $D
check small-missing 3 "" "_ydk_test_missing_fn を呼んだ" -- $X --test=small-missing $D
# カーネルのページフォルトの受け渡し (ydkd-xnu → trap_ydk.c)。置いていないページと読み出しだけのページ
check fault 0 "xnu: fault ok (0 NG)" "" -- $X --test=fault $D
check bad-ops 5 "" "取り決めの大きさか版が違う" -- $X --bad-ops $D
check no-entry 2 "" "_ydk_xnu_start が無い" -- $X build/kload/toy.dylib
check no-file 2 "" "読めない" -- $X build/no-such.dylib
check usage 2 "" "" -- $X
echo "PASS $pass、FAIL $fail"
[ "$fail" = 0 ]
