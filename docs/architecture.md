# yadokari-xnu のアーキテクチャ

yadokari-xnu は、本物の Intel の Mac で CPU、ファームウェア、装置が受け持つ所を、Windows のプロセス、スレッド、ファイル、
窓で置き換えて、XNU と macOS 26 (x86_64) を動かす。ハイパーバイザーも CPU のエミュレーターも、Windows のカーネルの
ドライバーも使わない。

```
Windows (ふつうのユーザーモード)
 ├─ ydkmac.exe      ランチャー (boot.efi の役。イメージを読み、起動の値を決めて ydkd-xnu を起こす)
 ├─ ydkd-xnu.exe
 │    ├─ XNU (xnu.dylib。arch 層を含む)。XNU の CPU 1 個を Windows のスレッド 1 本が受け持つ
 │    ├─ kext (KDK の Apple の kext と、自前の kext)
 │    ├─ 真似る装置 (ディスク、画面、キーボードとマウス、音、ネットワーク、SMC、NVRAM、GPU、共有のフォルダ、クリップボード)
 │    └─ reims-vgpu の DLL (GPU。ゲストの Metal を Vulkan で描く)
 ├─ ydkproc.exe    macOS のプロセス 1 つ (launchd など)
 ├─ ydkproc.exe    macOS のプロセス 1 つ (WindowServer など)
 └─ ...
```

macOS のユーザーのプロセスは、1 つずつ Windows のプロセス ydkproc.exe の中で、ホストの CPU がそのまま実行する。
syscall とページフォルトは ydkd-xnu に渡り、XNU が本物の x86 と同じコードで処理する。WSL2 は XNU のビルドだけに使い、
動かす時には使わない。

## ランチャー (ydkmac.exe)

- `build\ydkmac.exe` は、引数なしなら GUI、引数ありならコマンド (`start`、`stop`、`status`、`--print-args`) として動く。
  コンソール版の `build\ydkmac-cli.exe` は同じソース (`src/launcher`) から作る
- boot.efi の役をする。ディスクのイメージ (APFS) を自前のコード (`src/launcher/apfs.c`) で読み、封印した System の
  ボリューム、ボリュームのグループ、スナップショットと、Cryptex の root hash と manifest を取り出す。そこから起動の引数、
  kext の置き場、装置の引数を組み立てて、ydkd-xnu.exe を直に起こす
- ydkd-xnu が終了コード 12 (macOS の再起動) で終われば、値を読み直して起こし直す。11 はふつうの電源断

## ydkd-xnu.exe (ホスト側)

- XNU を Mach-O の dylib (`xnu.dylib`) としてビルドし、ydkd-xnu が自前のローダー (`src/ydkd-xnu/kload.c`) で自分の
  プロセスに読み込む。dyld は使わない
- XNU の CPU 1 個を Windows のスレッド 1 本が受け持つ (`--cpus`)
- 物理メモリはページファイル裏付けのセクションとして作る。XNU は決まった番地の窓に置き、x86 の pmap と page table は
  そのまま使う。pmap が変わると、arch 層がその分をホストの view (`MapViewOfFile3`) に写す。ホストの view を TLB の
  代わりにする形である
- XNU のカーネルの中のページフォルトは、ydkd-xnu の例外の処理が受けて XNU の `kernel_trap` に渡す
- ブートローダーの代わりに、デバイスツリー、起動の引数、起動時の kext を用意して XNU に渡す
- 装置を真似る
  - ディスク: Windows のファイルを生のディスクのイメージとして見せる。疎なファイルなら TRIM で場所を返す
  - キーボードとマウス: 窓から受ける
  - ネットワーク: libslirp (ユーザーモードの NAT) につなぐ
  - NVRAM: イメージの横のファイル (`<イメージ>.nvram`) に残す
  - 機種の情報 (SMBIOS) と SMC の鍵: 利用者のファイルから渡す
- GPU: reims-vgpu の PCI の装置 (reims-graphics) を真似て (`src/ydkd-xnu/hostgpu.c`)、ゲストの ReimsGraphics.kext と
  Metal の bundle が送るものを、reims-vgpu のホストの DLL に渡す。DLL が Vulkan で描き、自分の窓に出す。窓の大きさに
  合わせてゲストの解像度が変わる。GPU なしの時は、起動の画面 (framebuffer) を ydkd-xnu の窓に写す
- hostFS: `--share` などで指した Windows のフォルダを、共有の根の外に出られない形で読み書きする (`src/ydkd-xnu/hostshare.c`)。
  ゲストの側は arch 層のファイルシステム ydkhost で、拡張属性は NTFS の名前付きストリームに置く
- クリップボード: `--clipboard` で Windows のクリップボードの文字を見張り、arch 層の sysctl を通して、ゲストの
  LaunchAgent (`tools/guest/ydkclip`) と渡し合う

## XNU の arch 層と patches/xnu

- `src/xnu-arch` は、XNU の x86_64 の機種依存の部分のうち、ユーザーモードでは動かない所 (コンテキストの切り替え、時計、
  copyio、マルチプロセッサの処理など) を置き換える。XNU と同じ flag でコンパイルし、元のオブジェクトと差し替えてリンク
  する (`tools/wsl/xnu-arch-build.sh`)
- arch 層の中で済まない変更は、番号を付けたパッチにして `patches/xnu` に置いている (今 31 個)。`tools/wsl/xnu-tree.sh` が
  `XNU_TAG` の版に番号の順で当てる。どのパッチも、なぜ arch 層の中で済ませられないかを頭に書いている。パッチは
  APSL 2.0 (`patches/xnu/README.md`)
- XNU には、カーネルの番地の上位のビットを読んで判断するコードがある。ユーザーモードのプロセスには本物のカーネルの番地
  (0xFFFFFE80... の帯) を置けないので、すべてのコンパイルに自前の LLVM のパス (`tools/wsl/winpass`) を入れる。ポインタは
  ホストに置いた窓の番地、整数は本物の形の番地として扱い、キャストの所で変換する
- XNU は WSL2 の Ubuntu の上で、LLVM 21 の clang と ld64.lld でビルドする

## ydkproc.exe とコードの書き換え

XNU のアドレス空間 (pmap) 1 つにつき、ydkd-xnu が ydkproc を 1 つ起動する。ydkproc は自分では何も読み込まない。メモリは
ydkd-xnu が XNU の page table に合わせて物理メモリのセクションを直接置き、スレッドは ydkd-xnu が作るか、ydkproc に作り置き
させたものを使う。

ゲストのコードはホストの CPU がそのまま実行する。ただし Windows の上ではそのまま動かない命令があるので、コードのページの
中のその命令を書き換える。

- syscall 命令は、int3 かトランポリンへの jmp にする
- %gs を使う命令は、トランポリンへの jmp にする。macOS はスレッドの TSD を %gs で読むが、Windows のユーザーモードでは
  %gs の基点を変えられない。トランポリンは TEB の欄に置いた TSD の基点から番地を作り、元の命令を実行する
- トランポリンを近くに置く場所が足りない 7 バイト以上の %gs の命令は、`jmp *[低い番地の欄]` にする (`YDK_GS_ABS=1`)。
  欄とトランポリンは、ydkd-xnu の区画を各 ydkproc の同じ低い番地に写したもの
- 共有キャッシュの中の、5 バイトより短い %gs の mov は、隣の命令ごとトランポリンへ移す (`YDK_GS_MOVE=1`)
- sidt もトランポリンにする (libdispatch が結果の下位のビットを CPU の番号として使う)
- それでも書き換えられない命令は int3 にし、ホストか arch 層がその 1 命令だけを真似る
- 自分のコードを読んで確かめる CoreFP (FairPlay) は書き換えない。CoreFP の %gs の命令は debug register (Dr0〜Dr3) で止めて
  ydkd-xnu が真似る (書き換えないファイルは環境変数 `YDK_RT_DR` で決める)

書き換える時期は、ファイルの置き場所で変わる。

- ホストのファイルとして見せるものは、ydkd-xnu が読む時に書き換える
- ディスクのイメージの中のものは、書き換えの表 (`.ydktab`) を引き、XNU がコードのページをユーザーの番地に置く時に arch 層が
  書き換える (パッチ 0009)。書き換えは、コード署名の確かめが元の中身で済んだ後にする (パッチ 0029)
- 表に無いファイル (インストールや更新で入ったものなど) は、初めて実行される時にホストに取り込んで調べて表を作り、次の
  起動からも使う
- dyld の共有キャッシュは、各プロセスに大きな view で map する。macOS のキャッシュ (Cryptex の中で圧縮されている) は、ホストに
  写しを作らない。XNU が読み込んだページを物理メモリの決まった所 (band) に置き、そのゲストの RAM を view にする (パッチ 0040)。
  前の起動で使った所は、起動の初めに先に読み込む。書き換えの要るページを含む所 (全体の約 2%) だけは、ホストが RAM の上の
  写しに書き換えを当てて view にする。`__DATA_CONST` (スライドを当てた中身) と iOS シミュレーターのキャッシュは、今も書き換えた
  写し (影) をホストのディスクに作る

書き換えはページキャッシュの上でするが、ファイルとして読み書きするものには元の中身を見せる。ydkd-xnu が書き換えた所の元のバイトを
物理ページごとに覚え、`read` / `write` の写し (パッチ 0046) と、ディスクへの書き出し (ydkdisk の kext の中継のバッファ) で元に戻す。
ページが解放されると控えは無効になる。ファイルを `mmap` で読むものには、今も書き換えた後の中身が見える。
## トラップの受け方

ydkproc のスレッドで syscall (書き換えた命令)、ページフォルト、そのほかの例外が起きると、そのスレッドのレジスタを
ydkd-xnu と共有するメモリの枠に書いて知らせる。XNU の CPU のスレッドがそれを受け取り、本物の x86 と同じく syscall なら
`unix_syscall64` などへ、フォルトと例外なら `user_trap` へ渡す。終わったら、書き戻したレジスタでそのスレッドを続ける。

例外を受ける口は 2 つある。

- VEH: ydkproc の中のハンドラーが受ける。往復は速い (約 3.5 µs) が、Windows が例外の記録をゲストのスタックのすぐ下に
  積むので、red zone を使うコードの値が壊れる。今は GUI の起動で使えない
- デバッガー: ydkd-xnu がデバッガーとして ydkproc の例外の知らせ (`WaitForDebugEvent`) を受ける。ゲストのスタックには
  何も積まないが、VEH より遅い

ランチャーはデバッガーの口を使う (`YDK_TRAP=debug`)。ゲストのデバッガーのブレークポイントの扱いと、CoreFP の
debug register は、デバッガーの口にしか無い。ゲストのデバッガー (debugserver) が立てた trap flag の #DB は、T_DEBUG として
XNU に渡す。

## kext

起動時の kext は、本物の Intel の Mac でブートローダーが渡すのと同じ形で XNU に渡す。

- Kernel Debug Kit (KDK) の出来合いの kext (apfs、AppleSMC、Dont Steal Mac OS X (DSMOS)、IOGraphicsFamily、
  IONetworkingFamily、IOAudioFamily など) は書き換えずに使う。AMFI、Sandbox、AppleMatch、Quarantine も KDK のものをそのまま渡す
  (`tools/mkseckexts.sh` で取り出す)
- hfs、IOPCIFamily、IOStorageFamily、libpthread の kext は、Apple の公開ソース (`*_TAG` の版) から作る
- GPU の ReimsGraphics.kext は、reims-vgpu から Mac で作る
- 装置を真似る自前の kext を `src/kexts` に置いている

| kext | 役目 |
|---|---|
| ydkdisk | ydkd-xnu の `--disk` のファイルを IOBlockStorageDevice として見せる。上に IOStorageFamily が載り、/dev/disk0 などになる |
| ydkdisplay | 起動の画面 (framebuffer) を IOGraphicsFamily の IOBootFramebuffer で見せる。GPU のある起動では出さない |
| ydkhid | 窓のキーボードとマウスを、USB の HID の機器と同じく IOHIDFamily の IOHIDDevice として見せる |
| ydkethernet | libslirp とフレームを交換する内蔵の Ethernet。configd が en0 と名付ける |
| ydkaudio | IOAudioFamily の装置 (48 kHz、2 チャンネル) として音の出力とマイクを見せる。実際に鳴らすのは ydkd-xnu (WASAPI) |
| ydksmc | Intel の Mac の SMC の装置 (ACPI) を出す。本物の AppleSMC.kext がこれに合わせて起動し、鍵の読み書きには ydkd-xnu が答える |
| ydkpci | GPU の装置 (reims-graphics、PCI 1234:5247) を、IOPCIFamily の上の偽の bridge と nub として見せる。ReimsGraphics.kext がここに付く |
| ydkaksdeps | KDK の AppleKeyStore.kext などが依存する AMFI と AppleUSBTDM と同じ bundle id の library kext (署名の確かめはしない)。KDK の AMFI をロードする時は AppleUSBTDM の分だけを渡す |

## 守りの仕組み (本物の Mac と違う所)

- AMFI (コード署名の確かめ)、Sandbox、Quarantine は、既定で KDK の Apple の kext をロードする。ロードしない形
  (Recovery とインストールの段、ランチャーで外した時) では、arch 層の代役 (`src/xnu-arch/macf_ydk.c`) が、どのコードにも
  署名済みの flag を付けるだけで何も止めない
- こちらで作った GPU の bundle は、こちらの鍵 (`tools/mkamfikey.sh`) で署名し、その鍵を NVRAM の AMFITrustedKeys に置いて
  本物の AMFI に通してもらう
- 本物の Sandbox が断る所を 1 つだけ通す。WebKit の GPU プロセスの Sandbox は GPU の bundle を実行の形で写すのを許さないので、
  Sandbox だけが断った、その bundle の実行ファイル (パスと、カーネルが受け取った署名で見分ける) の写しを通す。AMFI の答えは
  そのまま効く (パッチ 0042。reims-vgpu の RgfxGate が本物の Mac でしていることの代わり)。起動の引数 `ydk_gpusbx=0` で通さない
- SIP (csr) はすべての flag を許す。起動の時に boot.efi と同じ「特別な起動」の flag (kBootArgsFlagCSRBoot) を立てる。
  ユーザー空間には CSR_ALLOW_APPLE_INTERNAL を許さないと答える (パッチ 0038)
- 封印したシステムボリュームの root hash は本物どおり確かめる。外れているのは boot.efi が渡す形の ARV (Authenticated Root Volume) の確かめと、OS の Cryptex の
  graft の root hash の確かめ
- ホストが Hyper-V の上で動くと CPU の VMM の bit が立ち、ゲストは自分を仮想マシンと見る。インストールと更新はこれに頼る。
  Apple Account の process にだけ VMM の flag を隠す (パッチ 0035)
- カーネルの os_log は logd に届かない (Sandbox の違反の報告は `sudo dmesg` で読める)

## リポジトリの中身

| 場所 | 中身 |
|---|---|
| src/ydkd-xnu | ydkd-xnu.exe (XNU を読み込むホスト側。真似る装置、GPU、hostFS、クリップボード) |
| src/ydkproc | ydkproc.exe (macOS のユーザーのプロセスの入れ物) |
| src/launcher | ランチャー ydkmac.exe と ydkmac-cli.exe (イメージの読み、起動の値の組み立て) |
| src/xnu-arch | XNU の arch 層 (ファイルシステム ydkhost、KDK の kext をロードしない時の MAC の方針 macf_ydk.c なども) |
| src/kexts | 自前の kext |
| src/core、src/darwin | 共通の部品 (x86 の命令のデコーダー、syscall の書き換え) と、初期の実験 (偽のカーネルで静的な Mach-O を動かす ydkxrun.exe) |
| src/a64 | arm64 の命令のインタプリタと JIT (試験中。ydkproc.exe に入る) と、共有キャッシュを先に変換するツール a64aot |
| patches/xnu | XNU へのパッチ (APSL 2.0) |
| patches/reims-vgpu | reims-vgpu へのパッチ (LGPL-3.0-or-later) |
| tools/wsl | WSL2 の中のビルドのスクリプト (XNU、arch 層、kext、ユーザーランド、LLVM のパス) |
| tools/mac | Mac で動かすスクリプト (iig の出力、reims-vgpu のゲストの kext と bundle、GPU の bundle の署名、機種の情報の集め) |
| tools/reims | reims-vgpu のホストの DLL を作るスクリプト |
| tools/guest | ゲストに入れるもの (クリップボードの agent の ydkclip) |
| tools/aea | Apple Silicon 用の共有キャッシュと macOS 27 の IPSW を取り出し、起動するディスクを作るツール (試験中の ARM64 で使う) |
| tools/dsc、tools/a64 | 共有キャッシュと、変換したコードを調べるツール |
| tools/play | 起動のスクリプト play.ps1 (Recovery とインストールの段) と、起動の一式の説明 |
| tools/perf | 速さを測るツール (本物の Mac でも動かして比べる) |
| tools/userland | busybox と musl を XNU 向けに作るための差分と設定 (試験用) |
| tests | 試験 |
| exp | 実験と確かめのスクリプト (exp/stage3 は入れた macOS を起こして確かめるスクリプト) |
| XNU_TAG、HFS_TAG など | ビルドの時に取ってくる Apple の公開ソースの版 |
