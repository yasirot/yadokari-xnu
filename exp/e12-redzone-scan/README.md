# E12: red zone を守るトランポリンの要る所を静的に数える (2026-12-01)

internal/design/redzone-veh.md の「次の実験」の B。フォルトを VEH で受けると Windows が例外の記録を rsp のすぐ下に積み、
red zone (rsp の下 128 バイト) を壊す。macOS 26 の Recovery の共有キャッシュ (x86_64、本体と .01) を関数ごとに読み、
「red zone に生きた値がある間に、fault しうるメモリの読み書きをする命令」(守る所、site) を数えた。起動しない。

ライセンス: shadPS4 (GPL-2.0-or-later) のコードは読んでいない。redzone-veh.md の自前の説明、System V ABI、Intel SDM
だけから書いた。

## 道具

- `dsc.py`: 共有キャッシュを mmap で開き、番地からバイトを引く。image、セクション、LC_FUNCTION_STARTS、
  LC_DATA_IN_CODE、書き出しの記号
- `rzscan.py`: 本体。全部を調べるか、1 image か 1 関数 (注釈付きの逆アセンブル) を出す
- `checkops.py`: rzscan の operand の取り方 (capstone の lite の文字列から) を capstone の detail と比べる
- `rzreport.py`: 結果を表にする
- `report.txt`: 結果の表。`images.tsv`: image ごとの数

```
C="download/work/bs26/macOS Base System/System/Library/dyld/dyld_shared_cache_x86_64"
python exp/e12-redzone-scan/rzscan.py "$C" --jobs 6 --out 結果.jsonl     # 6 プロセスで約 2.5 分
python exp/e12-redzone-scan/rzscan.py "$C" --jobs 6 --out 結果.jsonl --sites site.txt   # site の番地の一覧も (数十 MB)。red zone を使う関数の範囲も site.txt.funcs に (E13)
python exp/e12-redzone-scan/rzreport.py 結果.jsonl > exp/e12-redzone-scan/report.txt
python exp/e12-redzone-scan/rzscan.py "$C" --image CoreFoundation --func ___CFBinaryPlistGetTopLevelInfo
python exp/e12-redzone-scan/checkops.py "$C" libsqlite3.dylib
```

Python 3 と capstone 5.0.7。-I を付けずに、標準のモジュールの名前を隠すファイルの無いディレクトリから動かす。

## やり方

関数: LC_FUNCTION_STARTS の先頭から次の先頭まで (セクションの端で切る)。__text のほかの命令のセクション (__stubs
など) も同じ。

命令: capstone の lite (Intel の書き方の文字列) で線形に読む (読めないバイトは 1 バイトずつ飛ばす)。jump table は
hostfs.c と同じ見つけ方 (関数に間接の jmp があり、lea 表(%rip) の行き先が lea より後ろの 4 バイト境界で、表の先頭からの
相対の int32 が関数の中を指す間) で見つけ、表のバイトを飛ばして読み直す。間接の jmp の行き先は、直前 12 命令以内の
lea 表(%rip) の表の飛び先 (見つからなければ、その関数のすべての表の飛び先)。

前向き (入口から CFG に沿って): rsp の入口からのずれ (sp)、rbp の入口からのずれ、k = rbp − rsp。
- push / pop / sub / add の即値 / lea rsp,[rsp+d] / lea rsp,[rbp+d] / mov rsp,rbp / leave で動かす
- `and rsp,imm` と `sub rsp,reg` は rsp を下げるだけなので、k を下限として残す
- `mov eax,N; call ___chkstk_darwin; sub rsp,rax` (大きなフレーム) は sub rsp,N と見る
- rbp が rsp から作られていない所では rbp は普通のポインター。rsp から作ったが差が分からない所 (alloca の後で
  `mov rsp,r15` で戻した所など) の rbp 相対はスタック (site にしない)

red zone の使用: base が rsp で変位が負、または base が rbp で k + 変位 が負 (rsp からの位置に直す)。index 付きは
index ≥ 0 と見て [位置, 0) のどこか。k が下限の時の負は「red zone かもしれない」として数えるだけ。

後ろ向きの生存 (red zone を使う関数だけ): 128 バイトを 1 バイト 1 ビット、命令の前の rsp からの位置で持つ。
- 読みで生かし、大きさの分かる丸ごとの書き (mov* / vmov* / set* / fst* / stmxcsr など。マスク付きは除く) でだけ殺す。
  読み書き (add [m],r など) は生かすだけ
- push / pop / add / sub / lea などの rsp のずれで位置を移す。rsp が上がると、上の方のバイトは red zone の外 (確保した
  所) に出て落ちる
- call と関数の出口 (ret、関数の外への jmp / jcc、jmp [rip+x]、rsp が入口と同じ所の間接の jmp = 末尾の呼び) では空
  (ABI で red zone は call をまたがない)
- rsp のずれが分からない所 (and rsp、sub rsp,reg、mov rsp,reg) では、その命令の読みだけ
- 表の無い間接の jmp で rsp が入口と違うもの: 「全部生きている」と見た数を別の欄に出す (本数には入れない)

前向きの W: その位置までに書いたかもしれない red zone のバイト (rsp が上がって red zone に入ったバイトも書いたと見る)。
call の後は空。生存と W の積 (LW) が空でない所を「red zone が生きている」とする。これが無いと、
`lock or dword ptr [rsp-0x40],0` (clang の seq_cst の fence。値を使わない読み書き) で入口まで生きてしまう。

守る所 (site): LW が空でない命令のうち、スタックでないメモリを読み書きするもの (base が rsp でも rsp から作った rbp
でもない。rip 相対、gs: / fs:、rep movs などの暗の [rdi] [rsi] を含む)。lea、nop、prefetch は数えない。syscall も
別に数える。

site ごとに:
- 5 バイト未満か。未満なら、後ろの命令を足して 5 バイトにできるか (間に分岐の行き先、call、syscall、int3、読めない
  バイトが無い。jmp / jcc / ret は最後に足せる)、前の命令を足して (site が分岐の行き先でなく、前が制御の移しでない)
- YMM が汚れているかもしれないか (粗い近似): 前向きに、ymm / zmm を使う命令の後で、vzeroupper / vzeroall / call より
  前。入口はきれいと見る。別に、VEX / EVEX の命令 (VEX.128 を含む) の後も数える
- 4 KB の境: LW が空でない命令が、前の命令 (落ちてくるか分岐で来る) と違うページにあるか、自分がページをまたぐ所を
  「命令の読み込みで fault しうる所」とし、それがある関数の site を数える

トランポリン: site ごとに `lea rsp,[rsp-0x80]` (5) + 命令 + `lea rsp,[rsp+0x80]` (8) + `jmp 戻り` (5) = 18 + 命令の長さ
(5 バイト未満は後ろか前を足すので 5 と数える)。別に、LW が空でない命令の並び (分岐の行き先と制御の移しで切る) ごとに
1 つのトランポリンにまとめた数も出す (rsp 相対の operand は変位を直して写す前提)。

置き場所:
- 関数の後ろの詰め物: 関数の最後の nop / int3 / 00 00 の並びで、その前が終わりの命令 (jmp ret ud2 など) か表のもの。
  image ごとに、大きい塊から順に site のトランポリンを置いて、置けた数を出す
- hostfs の置き場所: 実行できる mapping の、セクションの間の 32 バイト以上の 0 の塊 (両端 8 バイトずつ残す。hostfs.c の
  dsc_scan と同じ)。直前のセクションの image に付ける。今の %gs / syscall / sidt のトランポリンがすでに一部を使っている
- rel32 は ±2 GB なので image ごとに比べる (EX の mapping 2 つは 4 GB 離れている)

## 確かめ

checkops.py (lite の文字列 対 detail): libsqlite3 (466,469 命令)、CoreFoundation (523,440)、libsystem_platform (9,235)
で、メモリの operand の数、base、index、disp、大きさ、rsp と rbp を書く命令の見落としの食い違いは 0。食い違いは
「丸ごとの書きと見たが detail は読みも」だけ (movups / movupd / movq / movnti / vmovups / fstp / setcc / stmxcsr の
store の形など。Intel SDM ではすべて書くだけで、capstone の access の表の癖)。逆 (読み書きと見たが detail は読みか
書きだけ) は安全な向き。

jump table: LC_DATA_IN_CODE のある 467 image で、DATA_IN_CODE の表 26,447 個のうち 26,440 個を見つけた (DATA_IN_CODE は
隣の表を 1 つにまとめていることがあり、数は合わない)。見つけた表 42,793 個のうち DATA_IN_CODE の外は 474 個で、453 個は
CoreAUC (難読化されたコードで、DATA_IN_CODE が 1 つしか無い。表の先頭の lea がループの外に出ている)、19 個は
libcldcpuengine、残りは memmove$VARIANT$Base (手書きのアセンブリ) などの 2 個。見た限りすべて本物の表。

手で確かめた関数 (`--func` で出して読んだ):
- CoreFoundation `___CFBinaryPlistGetTopLevelInfo`: フレームポインターの無い葉。push 5 個の後、
  `mov [rsp-0x20],rax` などで red zone に 4 つの値を置き、ループで読む。site 12 (表で飛ぶ先の `movzx eax,byte ptr [rcx]`
  などの 2〜4 バイトの読み) はすべて正しい。表 2 つの飛び先も正しくつながる
- libc++ `std::__d2d`: フレームポインターのある葉。push rbp; mov rbp,rsp; push 5 個の後 `mov [rbp-0x38],r13`
  (= rsp−16、red zone)。redzone-veh.md の推測 (葉が rbp 相対で red zone を使う) は当たっていた
- CoreFoundation `___CFFileDescriptorInvalidate_block_invoke`: `lock or [rsp-0x40],0` の fence。W で外れて site 0
- libsystem_platform の memmove / memset / bzero / strlen の各 variant (Haswell、Ivybridge、Rosetta、Base): red zone を
  使わない (site 0)。memmove$VARIANT$Haswell の YMM の印は ymm の命令から vzeroupper まで付き、ret では消えている

## 結果

全部の数は report.txt、image ごとは images.tsv。全部で 6 プロセス 145 秒 (image ごとの時間の合計は約 880 秒)。

全体: image 719、命令のセクション 540 MB、関数 1,799,655、命令 1 億 3,377 万、読めないバイト 57,545 (0.01%)、
jump table 45,426 個。スタックでないメモリを読み書きする命令 (入口から来る所) 2,387 万。

red zone を使う関数:

| 項目 | 数 |
|---|---|
| red zone を使う関数 | 12,198 (関数の 0.7%) |
| うち rsp の負の変位 | 249 |
| rsp から作った rbp だけ (push rbp; mov rbp,rsp の葉) | 11,615 |
| index 付きだけ / rbp の下限だけ | 299 / 35 |
| site のある関数 | 8,205 |
| 間接の jmp が解けない関数 (red zone を使うもの) | 39 (「全部生きている」と見ると site は 4 増える。jmp の先だけで来るコードは W が空なので、これは上限ではない。上限はその 39 関数のスタックでないメモリの命令 1,923) |
| 入口で生きている (W で外した) 関数 | 253 |

守る所 (site):

| 項目 | 数 |
|---|---|
| site | 363,438 (スタックでないメモリの命令の 1.5%) |
| base がほかのレジスター / rip 相対 / gs: fs: / syscall | 326,904 / 36,534 / 0 / 0 |
| 5 バイト未満 | 135,305 (37.2%) |
| うち後ろを足して 5 バイト / 前か後ろで / どちらもだめ | 133,162 / 135,114 / 191 |
| YMM が汚れているかもしれない (ymm / zmm の後、vzeroupper より前) | 47,508 (13.1%) |
| 同じく VEX.128 も含める | 64,141 (17.6%) |
| red zone が生きたまま 4 KB の境をまたぐ関数 (またぐ所) | 2,288 (14,299) |
| その関数の site / site 自身がまたぐ所 | 194,679 (53.6%) / 2,033 |
| 生きている間の red zone への書きと push / フレームの読み書き | 82,681 / 161,653 |

site は少数の image に集まる。上位 7 image (vImage 112,514、VideoToolbox 76,522、CoreGraphics 28,630、libBNNS
22,884、libBLAS 18,888、WebCore 17,432、libvDSP 16,546) で 293,416 (81%)。WebCore の 1 関数
`WebCore::FormatConverter::convert` (命令 12 万の葉) だけで 15,227。site のある image は 195。

基本の組 (/usr/lib/system/ の下、dyld、libobjc、libc++、libc++abi、CoreFoundation、Foundation の 50 image): site 5,448
(libcorecrypto の 3 つの版が 1,552 ずつ、残り 792: Foundation 271、libc++ 167、libkxld 142、libsystem_kernel 72、
libdispatch 41、CoreFoundation 25、libobjc 24、libsystem_sanitizers 22、libsystem_m 14、dyld 8、libsystem_c 6)。
5 バイト未満で隣を足せないもの 0、YMM / VEX の後のもの 0。

トランポリンの大きさと置き場所:

| 項目 | バイト |
|---|---|
| site ごと (18 + 命令の長さ) | 8,685,822 (1 か所平均 23.9) |
| 生きている並びごとに 1 つ (85,568 個。生きている命令を全部写す) | 9,573,877 |
| 関数の後ろの詰め物の合計 | 5,216,864 |
| うち 23 バイト以上の塊 (site が入る大きさ) | 127,607 (site 2,082 個分) |
| hostfs の置き場所 (セクションの間の 0 の塊。今のトランポリンが一部を使う) | 1,710,766 |

詰め物の塊の長さ: 1〜4 バイトが 262,000、5〜15 バイトが 486,457 で、ほとんどが 16 バイトの整列の残り。24 バイト以上の塊は
941 個しかない。image ごとに比べると、site のある 195 image のうち、site の分が自分の (詰め物 + 0 の塊) に収まるのは
118 で、収まらない 77 image に site の 98.5% (358,102) がある。基本の組では site のある 14 image のうち 6 が収まる
(libcorecrypto 3 つ、Foundation、libc++、libkxld、libdispatch、libsystem_sanitizers が収まらない)。

## 見立て

- red zone を使う関数は 0.7% と少なく、ほとんどがフレームポインターのある葉 (rbp 相対)。rsp だけ見ると 2% しか
  見つからない
- site の数 (36 万、命令の 1.5%) と 5 バイト未満の扱い (隣を足せないのは 191) からは、選んで守ることはできる。
  ただし置き場所は詰め物と今の 0 の塊 (合わせて 1.8 MB、しかも細切れ) に収まらず、約 9 MB の新しい置き場所が要る。
  共有キャッシュの配置では、EX の mapping の後ろに次の mapping まで空きがある (0x7FF8206FC000〜0x7FF840000000 の約
  500 MB、0x7FF907880000〜0x7FF940000000 の約 900 MB。どちらも同じ EX の mapping から rel32 で届く)。ゲストの番地として
  空いているかは確かめていない
- site の半分は red zone が生きたまま 4 KB をまたぐ関数の中。テキストとトランポリンを先に置く (段 2 の共有キャッシュの
  ビュー) ことが前提なのは変わらない
- site の 8 割は画像・音声・数値の 7 image で、基本の組は 5,448 (libcorecrypto を除くと 792) と小さく、関数の中で
  YMM / VEX の後にあるものは 0。E8 では YMM が使われていない時の VEH は red zone を壊さなかったので、基本の組は
  壊れにくいかもしれない。ただしこれは入口と call の後をきれいと見た仮定に頼り、E8 は「汚してから vzeroupper した」
  場合を測っていない。x1-plan.md には、VEH の口で boot task のプロセスが 1,089 回目の例外の後で消え、red zone が
  壊れたと見ている記録がある (確かめていない。場所は分かっていない)。これは実験 A で site の一覧と突き合わせて確かめる
  仮説で、見立ての根拠にはしない

## 限界

- 関数の中だけ。call で red zone は死ぬ (ABI どおり) と見る。関数の先頭の分からないコード、JIT は覆えない
- 線形の読みで、jump table のほかのデータ (定数の表など) があるとずれうる (読めないバイトの数を出す)。表の見つけ方は
  clang の形だけ
- 入口は関数の先頭と関数の中への直接の分岐、表の飛び先だけ。例外の着地点 (landing pad) などに来る道は見ない (call の
  後なので red zone は死んでいるはず)
- site は「fault しうるもの」を広く取った数。スタックを指すポインター (rdi = rsp+16 など) からの読み書きや、テキストを
  先に置いた後の rip 相対の定数の読みは fault しないが、見分けられないので入る。逆に、int3 にした書き換え (%gs や sidt の
  int3 の逃げ道)、ud2、0 の割り算など、メモリでない例外は入れていない
- red zone の中への読み書き自身と push も、スタックのページが遅れて置かれる (初めて触る) と fault し、その時に上の方の
  生きたバイトが壊れる。数だけ出す (live_rzw)。rsp より上のフレームも同じ (live_frame)。そもそも rsp の下が置かれて
  いないページなら、Windows は例外の記録を積めない
- YMM の近似は関数の中だけで、入口と call の後はきれいと見る (呼んだ側と呼ばれた側が vzeroupper する前提)。安全な
  集合ではない (redzone-veh.md の注意どおり)。VEX.128 の命令が XINUSE の YMM のビットを立てるかは CPU 次第なので、
  VEX の命令の後も別に数えた
- 5 バイトへの足し方は、隣の命令が写せる (rip 相対は直す) と見るだけで、hostfs の細かい条件 (表との重なりなど) は見ない
