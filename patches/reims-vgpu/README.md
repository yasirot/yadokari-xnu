# reims-vgpu へのパッチ (LGPL-3.0-or-later)

ここに置くものは reims-vgpu (`GPL-2.0-or-later OR LGPL-3.0-or-later` のうち LGPL-3.0-or-later を選ぶ) を
yadokari-xnu で使うためのパッチと、それを作るための見出しで、**LGPL-3.0-or-later** で配る。yadokari-xnu の
ほかのファイル (MIT、XNU のパッチは APSL) とは混ぜない。使い方の決めは internal/research/licenses-and-tools.md の
12-02 と 12-03 の追記、段 0 の結果は internal/design/metal-stage0.md。

| ファイル | 中身 |
|---|---|
| 0001-host-region-memory-budget-cache-dir.patch | ホストのライブラリ: (1) config に region_host_address / region_length を足し、ホストが作ったメモリ (Windows ではセクションのビュー) を region (BAR 2) に使う。yadokari-xnu はそれをゲストの別のプロセス (ydkproc) にも写す。(2) 環境変数 REIMS_VGPU_MEMORY_BUDGET_MB で IOSurface のキャッシュと deferred の予算の元を抑える (ページファイルの無いホスト)。(3) 環境変数 REIMS_VGPU_CACHE_DIR でキャッシュの置き場を変える (C: に置かない)。テストは直していない (リリースの作りだけ) |
| 0002-pool-over-host-memory.patch | ホストのライブラリ (0001 の後に当てる): config に pool_host_address を足し、ゲストの Shared pool のブロックを、ホストが作って物理番地に丸ごと写しておいた 1 つの範囲から切り出して GPU に取り込む (`pool/host_range_blocks.rs`)。元の形はドライバーのメモリを渡すので、ゲストの別のプロセス (ydkproc) に写せない。プールが無いと、小さいバッファーの `gpuAddress` が GPU に無い番地になり、番地をシェーダーに渡す描画 (WebGL2 の uniform block など) で GPU ごと落ちる。欄を渡さなければ前と同じ。試験つき |
| 0003-own-memory-present-holds-no-block.patch | ホストのライブラリ (0002 の後に当てる): 画面に映している絵がホスト自身のメモリ (IOSurface の device cache) にある時は、そのブロックの BLOCK_RELEASE の答えを「まだ映しているから」と待たせない。arm64 のゲストは画面のスリープをホストに伝えず、最後の 1 枚が映ったままになるので、その面の release に答えが来ない。WindowServer は点け直しでその答えを期限なしで待ち、次の絵を出せないので、互いに待って画面が固まる。ゲストのメモリを読む絵は前と同じく待たせる。試験つき (直しを外すと答えが来ずに失敗する) |
| 0004-vsync-rate-arm64-pool.patch | ホストのライブラリ (0003 の後に当てる)。画面のなめらかさの直し。(1) ゲストの vsync の速さ: 装置を作った時の画面の速さをそのまま使っていたので、リモートデスクトップ (32 Hz) の間に起こすと最後まで 32 fps だった。60 Hz を下回らせず (この下限だけを切る変数は無い。`REIMS_VGPU_WINDOW_REFRESH=32` のように決め打ちする)、120 Hz 以上の画面では 100 Hz 以下になる最小の整数で割る (160 → 80、144 → 72)。`REIMS_VGPU_WINDOW_REFRESH=<Hz>` で決め打ち、`REIMS_VGPU_WINDOW_REFRESH_DIV=1` で割らない (ydkd-xnu は `--a64` の時、165 Hz までの画面にこれを渡す。2026-12-25)、`REIMS_VGPU_WINDOW_REFRESH_FOLLOW=1` で動いている間も画面に合わせる (既定は合わせない。ゲストには画面の抜き差しに見える)。(2) `REIMS_VGPU_ARM64_POOL=1` で、Windows のホストでも arm64 のゲストに Shared pool を出す (既定は出さない)。SURFACE_CACHE_EVERY も入る。小さな環境の試し (tests/a64/tmtl.c の surf) では、2 面の 4K の IOSurface を GPU が読むたびの写し (1 回 24.9 MB) が 0 になった。macOS 全体ではまだ見ていない。その代わり Shared のバッファーは全部プールから取り、一杯になると作れない (数は `pool-host-range-refused`)。(3) vsync のスレッドが 2 ms より遅れて起きた回数を数える (`vblank-wakes-late-*`)。(4) 起動の時に、vsync の速さ、プールを出したか、present の形を stderr に 1 行ずつ出す。`REIMS_VGPU_COUNTS_EVERY_S=<2〜60>` で、数と pacing の行をその秒ごとに出す。(5) 写しの予算を越えて捨てた数 (`surface-shapes-trimmed` など) を数える。試験つき |
| 0005-pool-host-commit.patch | ホストのライブラリ (0004 の後に当てる): config に `pool_host_commit` を足し、プールのブロックを GPU に取り込む直前に、ホストへ「この範囲を使えるようにして」と頼む。ホストはプールの番地だけを取っておき (Windows では `SEC_RESERVE`)、使う分だけコミットできる。ホストが断れば、そのブロックは作れない (`pool-host-range-refused`)。欄を渡さなければ前と同じ。頼む版かどうかは、書き出しの `rvg_pool_host_commits` の有無で見る (前の DLL は長い config を黙って読み、コミットしていない所に触るため)。試験つき |
| sdk-compat.h | ゲストの Metal の bundle (guest/bundle) を古い macOS の SDK (Xcode 26.3 の 26.2) で作るための宣言。tools/mac/reims-guest-build.sh が SDK に足りない時だけ読ませる |

reims-vgpu の版: 23111b346937147ef6c577310406e40b679c3b2a (2026-12-02)。ホストの DLL、ゲストの kext、bundle は
同じ版から作る。
