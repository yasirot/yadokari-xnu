# MSYS2 の MSYS の bash で動かす (tools/build.sh が PATH を整える)。
#   make            build/ydkxrun.exe
#   make test       X0 の試験 (tests/x0/run.sh)
CC := x86_64-w64-mingw32-gcc
CFLAGS := -D__USE_MINGW_ANSI_STDIO=1 -O2 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
LDFLAGS := -Wl,--dynamicbase,--high-entropy-va

CORE := src/core/x86dec.c src/core/ucopy.c src/core/rewrite.c src/core/trap.c src/core/log.c src/core/reserve.c
DARWIN := src/darwin/macho.c src/darwin/abi.c src/darwin/fakek.c src/darwin/start.c src/darwin/main.c
HDRS := src/core/core.h src/core/x86dec.h src/darwin/darwin.h

all: build/ydkxrun.exe

build/ydkxrun.exe: $(CORE) $(DARWIN) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(CORE) $(DARWIN) $(LDFLAGS)

test: build/ydkxrun.exe
	bash tests/x0/run.sh

clean:
	rm -rf build

.PHONY: all test clean

test-kload:
	bash tests/kload/run.sh

.PHONY: test-kload

build/kprobe.exe: src/ydkd-xnu/kprobe.c src/ydkd-xnu/kload.c src/ydkd-xnu/kload.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ src/ydkd-xnu/kprobe.c src/ydkd-xnu/kload.c

YDKD_XNU_SRC := src/ydkd-xnu/main.c src/ydkd-xnu/kload.c src/ydkd-xnu/physmem.c src/ydkd-xnu/uproc.c src/ydkd-xnu/hostfs.c src/ydkd-xnu/bootkext.c src/ydkd-xnu/hostdisk.c src/ydkd-xnu/hostfb.c src/ydkd-xnu/hostinput.c src/ydkd-xnu/gstramp.c \
	src/ydkd-xnu/rdrewrite.c src/core/rewrite.c src/core/x86dec.c src/core/log.c src/ydkd-xnu/hostnet.c src/ydkd-xnu/hostaudio.c src/ydkd-xnu/hostsmc.c src/ydkd-xnu/hostshare.c src/ydkd-xnu/hostclip.c src/ydkd-xnu/hostgpu.c src/ydkd-xnu/shadow.c src/ydkd-xnu/dscfill.c \
	src/ydkd-xnu/elog.c src/ydkd-xnu/defaults.c src/launcher/apfs.c src/a64/aottidy.c
YDKD_XNU_HDR := src/launcher/apfs.h src/ydkd-xnu/hostfs.h src/ydkd-xnu/bootkext.h src/ydkd-xnu/hostdisk.h src/ydkd-xnu/hostfb.h src/ydkd-xnu/hostinput.h src/ydkd-xnu/gstramp.h src/ydkd-xnu/kload.h src/ydkd-xnu/physmem.h src/ydkd-xnu/uproc.h src/ydkd-xnu/perf.h src/ydkd-xnu/ushared.h 	src/xnu-arch/include/ydk_xnu/host.h src/xnu-arch/include/ydk_xnu/window.h \
	src/ydkd-xnu/hostnet.h src/ydkd-xnu/hostaudio.h src/ydkd-xnu/hostsmc.h src/ydkd-xnu/hostshare.h src/ydkd-xnu/hostgpu.h src/ydkd-xnu/shadow.h src/ydkd-xnu/rzcount.h src/ydkd-xnu/elog.h src/ydkd-xnu/defaults.h src/a64/aottidy.h src/a64/aot_file.h

# ネットワーク (--net、src/ydkd-xnu/hostnet.c): libslirp は MSYS2 の mingw-w64-ucrt-x86_64-libslirp (BSD-3-Clause。
# glib などの LGPL に依存)。取り込まず実行時に DLL を読むので、見出し (slirp/ だけ) を読み、DLL を build/ に写す。
# 無ければネットワーク無しの ydkd-xnu を作る (internal/design/network.md)
SLIRP_PREFIX ?= /ucrt64
SLIRP_DLLS := libslirp-0.dll libglib-2.0-0.dll libintl-8.dll libiconv-2.dll libpcre2-8-0.dll
ifneq ($(wildcard $(SLIRP_PREFIX)/include/slirp/libslirp.h),)
NET_CFLAGS := -DYDK_HAVE_SLIRP -I$(SLIRP_PREFIX)/include/slirp
NET_DLLS := $(addprefix build/,$(SLIRP_DLLS))
endif

build/ydkd-xnu.exe: $(YDKD_XNU_SRC) $(YDKD_XNU_HDR) build/ydkproc.exe | $(NET_DLLS)
	@mkdir -p build
	$(CC) $(CFLAGS) $(NET_CFLAGS) -o $@ $(YDKD_XNU_SRC) build/a64-interp.o build/a64-simd.o -lgdi32 -luser32 -lws2_32 -lpsapi -lnormaliz -lntdll -lole32 -lavrt

$(NET_DLLS): build/%: $(SLIRP_PREFIX)/bin/%
	@mkdir -p build
	cp $< $@

# ユーザーのプロセス (ydkd-xnu が起動する)。Windows のヒープとスタックを 4GB より下 (Mach-O の __PAGEZERO の中) に
# 置かせるため high-entropy-va を外し、image も高い所に固定する
# 変換したものの取り置き (a64.aot、共有キャッシュの分のファイル) は、jit.c の JIT_ABI と共通の部分の位置で見分ける (jit_stamp)。jit.o を作り直しただけでは、取り置きは消えない。
# コードの約束を変えた時は、手で JIT_ABI を上げる
build/a64-jit.o: src/a64/jit.c src/a64/jit.h src/a64/jit_int.h src/a64/jit_asm.h src/a64/jit_simd.h src/a64/a64.h
	@mkdir -p build
	$(CC) $(CFLAGS) -c src/a64/jit.c -o $@

build/ydkproc.exe: build/a64-jit.o src/ydkproc/main.c src/ydkproc/a64run.c src/ydkproc/a64run.h src/a64/tbfix.h src/a64/a64.h src/a64/fp.h src/a64/interp.c src/a64/simd.c src/a64/jit.c src/a64/jit.h src/a64/jit_int.h src/a64/jit_asm.h src/a64/jit_simd.h src/a64/aot.c src/a64/aot_file.h src/ydkd-xnu/ushared.h src/ydkd-xnu/rzcount.h src/xnu-arch/include/ydk_xnu/host.h \
		src/ydkd-xnu/gstramp.c src/ydkd-xnu/gstramp.h src/core/x86dec.c src/core/x86dec.h
	@mkdir -p build
	$(CC) $(CFLAGS) -mcx16 -c src/a64/interp.c -o build/a64-interp.o
	$(CC) $(CFLAGS) -mfma -msse4.1 -frounding-math -Wno-unused-function -c src/a64/simd.c -o build/a64-simd.o
	$(CC) $(CFLAGS) -Wno-unused-function -c src/a64/aot.c -o build/a64-aot.o
	$(CC) $(CFLAGS) -o $@ src/ydkproc/main.c src/ydkproc/a64run.c build/a64-interp.o build/a64-simd.o build/a64-jit.o build/a64-aot.o src/ydkd-xnu/gstramp.c src/core/x86dec.c -Wl,--disable-dynamicbase,--disable-high-entropy-va,--image-base=0x7f0000000000

# arm64 のプログラムを前もって変換する道具 (src/a64/aottool.c)。build/ydkproc.exe と同じ jit.o を使う (違えば AOT のファイルが空に戻る)
build/a64aot.exe: build/ydkproc.exe src/a64/aottool.c src/a64/tbfix.h
	$(CC) $(CFLAGS) -Wno-unused-function -o $@ src/a64/aottool.c build/a64-interp.o build/a64-simd.o build/a64-jit.o build/a64-aot.o

# Apple Silicon IPSW の AEA1 (.dmg.aea) 復号・展開ツール (tools/aea/aeadec.c)
build/aeadec.exe: tools/aea/aeadec.c
	@mkdir -p build
	$(CC) $(CFLAGS) -maes -msse4.1 -o $@ tools/aea/aeadec.c

# APFS の透過圧縮 (LZBITMAP) の展開 (tools/aea/zbmdec.c。tools/aea/ipsw-host.py が使う)
build/zbmdec.exe: tools/aea/zbmdec.c
	$(CC) $(CFLAGS) -o $@ tools/aea/zbmdec.c

# ランチャー (src/launcher)。引数なしは GUI、引数ありはコマンド (--print-args、start、stop、status)。ydkd-xnu.exe を直に
# 起こす (start-macos.ps1 と play.ps1 の -InstallStage3 の道を C に移した。APFS の読みは apfs.c、exp/stage3/apfsr.py と同じ)
WINDRES := x86_64-w64-mingw32-windres
build/ydkmac.exe: src/launcher/ydkmac.c src/launcher/apfs.c src/launcher/apfs.h src/launcher/ydkmac.rc src/launcher/resource.h src/launcher/ydkmac.manifest src/launcher/ydkmac_core.h
	@mkdir -p build
	cd src/launcher && $(WINDRES) -O coff ydkmac.rc -o ../../build/ydkmac-res.o
	$(CC) $(CFLAGS) -municode -mwindows -o $@ src/launcher/ydkmac.c src/launcher/apfs.c build/ydkmac-res.o -lcomdlg32 -lshell32 -lole32

# 同じソースのコンソール版 (スクリプトと手で打つ時。GUI は持たず、start は終わるまで待って ydkd-xnu の終了コードで終わる)
build/ydkmac-cli.exe: src/launcher/ydkmac.c src/launcher/apfs.c src/launcher/apfs.h src/launcher/resource.h src/launcher/ydkmac_core.h
	@mkdir -p build
	$(CC) $(CFLAGS) -municode -DYDKMAC_CLI -o $@ src/launcher/ydkmac.c src/launcher/apfs.c -lshell32

# ランチャーの新しい画面 (src/launcher/ui。見た目は src/launcher/mock のモック)。設定と起こし方は ydkmac.c を -DYDKMAC_CORE で
# 組んだもの (ydkmac.exe と同じ関数)。C++ の標準ライブラリの DLL を要らなくするため静的にリンクする
CXX := x86_64-w64-mingw32-g++
CXXFLAGS := -O2 -g -std=c++17 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00
build/ydkmac2.exe: src/launcher/ui/ydkmac2.cpp src/launcher/ui/ydkmac2.rc src/launcher/ydkmac.c src/launcher/apfs.c src/launcher/apfs.h \
		src/launcher/ydkmac_core.h src/launcher/design/tokens.h src/launcher/ydkmac.manifest
	@mkdir -p build
	cd src/launcher/ui && $(WINDRES) -O coff ydkmac2.rc -o ../../../build/ydkmac2-res.o
	$(CC) $(CFLAGS) -DYDKMAC_CORE -c -o build/ydkmac2-core.o src/launcher/ydkmac.c
	$(CC) $(CFLAGS) -c -o build/ydkmac2-apfs.o src/launcher/apfs.c
	$(CXX) $(CXXFLAGS) -DYDKMAC_CORE -c -o build/ydkmac2-ui.o src/launcher/ui/ydkmac2.cpp
	$(CXX) -municode -mwindows -static -o $@ build/ydkmac2-ui.o build/ydkmac2-core.o build/ydkmac2-apfs.o build/ydkmac2-res.o \
		-ld2d1 -ldwrite -ldwmapi -lcomdlg32 -lshell32 -lole32 -loleacc -luuid -lgdi32
test-xnu-boot: build/ydkd-xnu.exe
	bash tests/xnu-boot/run.sh

.PHONY: test-xnu-boot

# %gs のトランポリンの差分試験 (実の CPU で元の命令とトランポリンを比べる)
test-gstramp:
	bash tests/gstramp/run.sh

.PHONY: test-gstramp

# arm64 のインタプリタの答え合わせ (internal/design/arm64.md の段 0)
test-a64:
	bash tests/a64/run.sh

.PHONY: test-a64
