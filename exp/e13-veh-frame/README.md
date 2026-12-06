# E13: VEH の例外の記録と red zone の重なりを数える (2026-12-01)

internal/design/redzone-veh.md の「次の実験」の A と、E8 の測り直し。直さずに数える。shadPS4 (GPL) のソースは読んでいない。
使ったのは自前の文書 (redzone-veh.md、exp/e12-redzone-scan/README.md)、Microsoft の公開の文書の関数
(GetEnabledXStateFeatures、GetXStateFeaturesMask、LocateXStateFeature、InitializeContext、SetXStateFeaturesMask)、
Intel SDM (XSAVE、XGETBV(1) = XINUSE) だけ。

## 道具

- `xframe.c`、`probe.s`: E8 の測り直し。rsp の下 512 qword に印を置き、AVX の状態を 5 通り (きれい / YMM を汚す /
  汚して vzeroupper / VEX.128 だけ / SSE だけ) にして、int3 とページフォルトを VEH で受ける。rsp mod 64 を 8 通りに
  ずらす。VEH の中で CONTEXT、EXCEPTION_RECORD、XSTATE の機能の番地 (LocateXStateFeature) とマスクを取り、「書いた
  ものの一番上の端」から残る深さを見込み、印の数え (実) と比べる。`xframe.exe bench N` は VEH の 1 回の時間
- `rzsum.py`: 下の数え (rz-<pid>.bin) をまとめ、E12 の site の一覧と突き合わせて (i) (ii) (iii) に分ける
- 数えの本体: src/ydkd-xnu/rzcount.h。環境変数 `YDK_RZ_COUNT=1` (既定は使わない)、置き場所 `YDK_RZ_DIR`
  - VEH の口 (YDK_TRAP=veh): ydkproc の VEH が、本当の記録の番地で [Rsp-128, Rsp) に入ったバイトを数える
  - デバッガーの口 (YDK_TRAP=debug): 記録を積まないので、ydkd-xnu が止めたスレッドの XSTATE のマスクを
    GetThreadContext (CONTEXT_XSTATE) で読み、xframe で確かめた式で「VEH なら入ったバイト」を見込む
  - rip ごとの表をプロセスごとのファイル (区画) に置く。ydkproc は TerminateProcess で終わるので書き出す所が無いが、
    区画のページはシステムがファイルに書く。プロセスの名前と共有キャッシュのスライドは ydkd-xnu が見出しに書く

```
cd exp/e13-veh-frame
x86_64-w64-mingw32-gcc -O2 -Wall -o xframe.exe xframe.c probe.s     # D:\MSYS2\opt\bin
./xframe.exe > result.txt; ./xframe.exe bench 50000
# 数え: E12 の site の一覧 (と red zone を使う関数の範囲 site.txt.funcs) を作ってから
python exp/e12-redzone-scan/rzscan.py <キャッシュ> --jobs 6 --out e12.jsonl --sites site.txt
YDK_RZ_COUNT=1 YDK_RZ_DIR=<dir> で起動 (bootperf.py の --env か変種の 3 つ目の欄)
python exp/e13-veh-frame/rzsum.py <dir> --sites site.txt --funcs site.txt.funcs --cache <キャッシュ>
```

## 結果 1: この PC の例外の記録の形 (result.txt)

Core Ultra 7 155H、Windows 11 build 26300。

- XCR0 = 0x7 (x87、SSE、AVX)。AVX-512、AMX、APX、MPX、PKRU は無い。XSAVES で使えるのは CET_U と CET_S (XSS 0x1800)
- GetEnabledXStateFeatures = 0x807 (x87、SSE、AVX、CET_U)。xframe のプロセスの CET の影のスタックは無効で、
  LocateXStateFeature は CET_U の領域を返さない (例外の記録に CET_U は無い)
- 80 通り (状態 5 × int3 とページフォルト × rsp mod 64 の 8 通り) で、見込みと印の数えが全部合った (食い違い 0)
- 形: XSTATE の領域の上端は Rsp を 64 に切り下げた所。AVX の成分 (256 バイト) はそのすぐ下で、一番上の成分。
  XSAVE の見出しはその下、EXCEPTION_RECORD は Rsp − 528〜584、CONTEXT は Rsp − 1,792〜1,848
  - YMM が使われている (XINUSE と記録のマスクの bit 2): AVX の成分を書き、red zone に 128 − (Rsp mod 64) バイト
    (72〜128) 入る。残るのは 0〜56 バイト。E8 (8〜40 バイト) と同じ
  - 使われていない: AVX の成分の場所は取るが書かない。一番上の書いたものは見出しの終わり (Rsp − (Rsp mod 64) − 256)
    で、残るのは 256〜312 バイト。E8 の 312 バイトと同じ
- 汚してから vzeroupper: きれいと同じ (XINUSE の bit 2 が落ちる)。VEX.128 だけ: この CPU では bit 2 は立たず、
  きれいと同じ。SSE だけ: きれいと同じ
- よって、この PC では「YMM が汚れていなければ壊れない」が成り立つ。一番上は YMM か見出しで、ほかの成分は無い。
  ただし AVX-512 や AMX のある CPU、CET の影のスタックを有効にしたプロセス (CET_U の成分は番号が 11 で、詰めた形では
  AVX より上に来るはず。確かめていない) では、この式は使えない
- 速さ: VEH で受けて戻る 1 回 (プロセスの中だけ) は int3 0.9〜1.0 µs、ページフォルト 2.6〜2.9 µs (VirtualProtect 2 回を含む)

## 結果 2: 起動で数えた重なり

数は internal/todo/overnight-2026-12-01.md の「段 3 red zone と VEH の数え」と internal/design/redzone-veh.md の「実験 E13」。

## 限界

- デバッガーの口の数は見込み (式) で、本当の VEH の記録ではない。式は xframe の 80 通り、tests/xnu-boot の redzone
  (VEH の本当の記録で 8 回、見込みで 8 回、同じ rip)、ubench の mmap / spawn / fork (本物 904 / 199,424 回、見込み
  904 / 204,325 回。バイトの分布と命令も同じ) で確かめた。VEH の口ではトラップの間にホストのコード
  (host_wait、RtlRestoreContext) が走るので、YMM が汚れている割合は少し違いうる (ydkproc は AVX を使わないので、
  大きくは違わない見込み)
- デバッガーの口の GetThreadContext のマスクには CET_U (bit 11) が立つことがあった (重なった rip のマスクの OR が
  0x804)。同じ ubench を VEH の口で流した本当の記録では立たない (0x7。904 回)。GetThreadContext の側の見え方で、
  VEH の記録に CET_U の成分は出ない。式は bit 2 だけを見る
- (i) は E12 の site (red zone が生きているかもしれない所のスタックでないメモリの命令) との一致で、本当に生きた値が
  あったかは見ていない。逆に、site でない所 (ii) でも、スタックのページに初めて触る push や red zone への書き
  (E12 の live_rzw、live_frame) は生きた値を壊しうる。(ii) は red zone を使う関数の中か (--funcs) でさらに分けた
- int3 (書き換えた syscall、%gs、sidt の逃げ道) はこの起動ではほとんど出ない (速い経路とトランポリン)
