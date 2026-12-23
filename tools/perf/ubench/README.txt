ubench: 基本の操作の 1 回の時間を、本物の Mac とゲストで比べる (internal/design/perf-2.md の「基本の操作の比べ」)

作る (x86_64 の Mac で。Xcode の clang と macOS の SDK を使う):

    clang -O2 -Wall -Wextra -arch x86_64 -mmacosx-version-min=11.0 -o ubench ubench.c

(arm64 の Mac でも同じ行で x86_64 のものができる。2026-12-04 は ssh mini で作った)

Mac で走らせる:

    ./ubench            全部
    ./ubench fork spawn 名前の前方一致で選ぶ

ゲストで走らせる (Windows。test-xnu-boot が作る build/xnu-boot/dyld.cpio と dyld-lib、リポジトリの直下の mac_data
(Mac から写した macOS 15 の共有キャッシュ) を使う。Mac で作った ubench を置いたディレクトリを -Bin で渡す):

    tools\perf\ubench\run-guest.ps1 -Bin <ubench のあるディレクトリ> -Out <結果のファイル> [-Cpus 4] [-Mem 2048] [-Only 'fork spawn']

結果の行は「ubench: 名前 回数 1 回の µs」。fork、exec、spawn の相手は ubench 自身 (--child ですぐ終わる)。
dlopen_first_libz は 1 回だけの時間なので揺れる。

shtest.c: 共有キャッシュのビュー (影。internal/design/shared-cache-view.md) の口を通す小さな確かめ。libz の __TEXT の
1 ページを mprotect(PROT_NONE) して読み、戻して関数を呼び、mach_vm_protect(VM_PROT_COPY) で 1 バイト書き換えて fork し、
子が書き換えを読むかを出す。ubench と同じく Mac で作り、run-guest.ps1 と同じ形の起動で /apple/shtest を 2 回走らせる
(1 回目のプロセスは影を開く前)。YDK_DSCVIEW=1 YDK_PERF=1 で、終わりの perf の「protect の口 (穴にした)」と
「置く時に穴にした粒」が 0 でなくなる。結果は影あり・影なし・本物の Mac で同じになるはず

run-guest.ps1 の起動は --hostdir だけなので、共有キャッシュのビューを使うには環境変数 YDK_DSCVIEW=1 を付ける (影は -PatchCache
の所に作る。macOS 15 の x86_64h のキャッシュで 4.3 GB、初回は 40 秒ほど)。影の置き場所を決めるなら YDK_SHADOW_DIR=<ディレクトリ>。
省電力の絞りを比べるなら YDK_THROTTLE=1

-BuildDir で別のディレクトリの一式を使う時は、xnu.dylib の横に xnu-kexts (xnu-arch-build.sh が build/xnu-kexts に作る。
pthread.kext を含む) も置く。無いと XNU の中の _pth_proc_hashinit で落ちる (pthread は起動時の kext)

exec の後のファイルのページの先置き (src/xnu-arch/replay_ydk.c) を試すなら -BootArgs 'ydk_srreplay_file=1'
(internal/design/perf-3.md の 19)

bvtest.c: 64KB のビュー (YDK_BIGVIEW=1 と ydk_contig=1。perf-3.md の 21) の割る道と外す道の中身の確かめ。ubench と同じく
Mac で作り、ubench の名前で置いたディレクトリを -Bin に渡す。「bvtest: OK」なら、塊の一部の munmap、ビューの中の保護の変更、
fork の後の書き込み、2 本のスレッド、外した跡への置き直しで、どのページも自分の模様のまま。YDK_PERF の「割った」と
「保護だけ変えた」が 0 でないことも見る

bvtest.c は 64KB の倍数のビュー (YDK_BIGVIEW=2 と ydk_bigrun=1。perf-3.md の 30) の、途中の 64KB、途中から外へ、1 ページを
外す道も見る。YDK_PERF の「64KB の倍数のビュー: 置いた」と「64KB に戻した」が 0 でないことも見る

mmbench.c: mmap_anon の中身 (perf-3.md の 31)。触らない 4MB の mmap + munmap を回数 (-Only に数。既定 20 万) だけ回した
落ち着いた時の 1 回と、ubench と同じ並び (mmap、全ページに書く、munmap) の mmap を 1 回ずつ。ubench の名前で置いて -Bin に渡す

jointest.c: スレッドが終わってから pthread_join が戻るまでの遅れと、YDK_PT_ANCHOR=1 の錨の下で中身が壊れないかの確かめ。
fedist.c: fork + exec を 300 回、1 回ずつ測った分布 (中央値、p99、遅い回の番号)。ubench の平均は初めの 1 回 (約 100 ms) に引かれる。
fedist は -Only exit で fork + _exit だけを測る。
keeptest.c: 使い回した ydkproc に残したビュー (ydk_keepro=1) から、古い中身や別のプロセスの中身が見えないかの確かめ。
a64bench.ps1: ARM64 (macOS 26 と 27.3) の ubench と fedist を、小さな環境で本物の起動と同じ設定で回す。tests\a64\dyn.ps1 は --a64= を
渡さないので、そのままでは YDK_IDLE_SHORT_US などの既定が入らず、27.3 の fork が 0.9 ms と 3〜6 ms に割れて見える (2026-12-23)。
3 つとも SDK なしで作れる (MSYS2 の bash で build-jointest.sh)。できた build/jointest、build/fedist、build/keeptest を -Bin に渡す
