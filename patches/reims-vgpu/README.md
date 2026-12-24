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
| sdk-compat.h | ゲストの Metal の bundle (guest/bundle) を古い macOS の SDK (Xcode 26.3 の 26.2) で作るための宣言。tools/mac/reims-guest-build.sh が SDK に足りない時だけ読ませる |

reims-vgpu の版: 23111b346937147ef6c577310406e40b679c3b2a (2026-12-02)。ホストの DLL、ゲストの kext、bundle は
同じ版から作る。
