# XNU のホストの道具 (SETUP/) を Linux でビルドするための互換ヘッダ

XNU の SETUP/ の道具 (kextsymboltool、setsegname、decomment、installfile) は、macOS のホストのヘッダと関数
(libc.h、copyfile.h、libmacho の mach-o/swap.h と mach-o/arch.h、mach/mach_init.h) を使う。Linux に無いものだけを、
使われている範囲で用意する。関数の中身はヘッダの中の static inline にして、XNU の Makefile は変えない。

tools/wsl/install-tools.sh が、これと tools/wsl/mig-compat と XNU のヘッダ (osfmk/mach、EXTERNAL_HEADERS/mach-o など) を
$YX/host-inc に組み、ホストの道具のコンパイラ ($YX/tools/bin/host-cc) がそれを読む。

- ホストもビルドする XNU も little endian なので、バイト順を入れ替える swap_* は呼ばれない。呼ばれたら止まる
- NXGetLocalArchInfo は x86_64 を返す (この環境のホスト)
