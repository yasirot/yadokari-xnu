# ライセンスと第三者のソフトウェア

yadokari-xnu のファイルは、下の表に挙げたものを除いて MIT (ルートの [LICENSE](LICENSE)) で配る。
ライセンスの全文は [LICENSES/](LICENSES) にある。

このリポジトリは**ソースだけ**を置く。Apple のバイナリ、macOS、iOS、KDK の kext、SMC の鍵は含まない。
GPL のコードも含まない。

## このリポジトリの中で MIT でないもの

| 場所 | ライセンス | 中身 |
|---|---|---|
| `patches/xnu/` | APSL-2.0 ([LICENSES/APSL-2.0.txt](LICENSES/APSL-2.0.txt)) | Apple の XNU (`XNU_TAG` の xnu-12377.121.6) へのパッチ。APSL 2.0 の Modifications にあたる。各パッチの頭に、変えたこと、変えた日、Exhibit A の文がある (APSL 2.0 の 2.2 (b))。新しいパッチには `python3 tools/patch-notice.py` で同じライセンス表示を入れる |
| `tools/wsl/patchgen/00NN.py` | APSL-2.0 | `patches/xnu` の一部を作るスクリプト。XNU の原文と置き換え先を文字列で持つので、中身はパッチと同じ。`common.py` は MIT |
| `src/xnu-arch/copyio_ydk.c`、`src/xnu-arch/machine_routines.c`、`src/xnu-arch/mp_ydk.c` | APSL-2.0 | XNU の `osfmk/x86_64/copyio.c`、`osfmk/i386/machine_routines.c`、`osfmk/i386/mp_native.c` の代わりで、関数の一部を元のファイルから写している。各ファイルの頭に Exhibit A と変えた日がある |
| `tools/wsl/mig-compat/apple-cdefs.h` | APSL-2.0 | XNU の `bsd/sys/cdefs.h` から抜き出したマクロ |
| `patches/reims-vgpu/` | LGPL-3.0-or-later ([LICENSES/LGPL-3.0.txt](LICENSES/LGPL-3.0.txt)、[LICENSES/GPL-3.0.txt](LICENSES/GPL-3.0.txt)) | reims-vgpu へのパッチと、そのゲストの bundle を作るための見出し |
| `tools/userland/musl/` | MIT (musl の [LICENSES/musl-COPYRIGHT.txt](LICENSES/musl-COPYRIGHT.txt)、Copyright © 2005-2020 Rich Felker, et al.) | musl 1.2.5 の x86_64 の arch を Darwin 向けに直したもの。`SPDX-License-Identifier: MIT` と yadokari-xnu の説明の付いたファイルは yadokari-xnu のもの、付いていないファイルは musl から写して直したもの。`setjmp.s` と `longjmp.s` は Nicholas J. Kain の著作 (MIT) |
| `assets/` | (このリポジトリのライセンスの外) | macOS と iOS の画面のスクリーンショット。Apple の UI、アイコン、壁紙のほか、Wikipedia、WebGL Samples (webglsamples.org の aquarium)、VS Code、Windows のタスクマネージャーの画面が写っている |

`src/core/` の `ucopy.c` と `x86dec.c`、`x86dec.h` は、同じ作者の別のプロジェクト yadokari から写したもので、MIT。

APSL のファイルは、XNU と一緒に `xnu.dylib` に入る (XNU 自身が APSL なので、同じバイナリに入れて差し支えない)。
2026-12-06 に、`src`、`tools`、`tests`、`exp` の各ファイルを Apple の公開ソース (ビルドで取ってくる版) と行ごとに
比べ、写した行のあるファイルを上の表に挙げた。API の決まった書き方 (`VATTR_SET_SUPPORTED` など) と、Mach-O の形式の
定数 (`src/ydkd-xnu/kload.c`) だけが同じものは MIT のままにした。

## ビルドの時に取ってくるもの (リポジトリには入れない)

| もの | 取り先 | ライセンス | 使い方 |
|---|---|---|---|
| XNU (xnu-12377.121.6) | github.com/apple-oss-distributions/xnu | APSL-2.0 | `patches/xnu` を当てて、ydkd-xnu が読む `xnu.dylib` を作る。arch 層 (`src/xnu-arch`、MIT) と同じバイナリに入る |
| hfs、IOGraphics、IOPCIFamily、IOStorageFamily、IONetworkingFamily、IOHIDFamily、IOACPIFamily、libpthread、bootstrap_cmds (mig)、DiskArbitration | github.com/apple-oss-distributions | APSL-2.0 | kext とツールを作る。版はリポジトリの直下の `*_TAG`。`tools/wsl/iopci/build-kext.sh` は作る時に `IOPCIBridge.cpp` の 1 か所 (`return NULL;` → `return false;`) を変える。この変更も APSL-2.0 |
| IOAudioFamily (740.1) | github.com/apple-oss-distributions | APSL-2.0 | 見出しだけを、オーディオの kext (`src/kexts/ydkaudio`、MIT) を作る時に読む。版は `tools/wsl/audio/build-kext.sh` に書いてある |
| musl 1.2.5 | musl.libc.org | MIT | 試験用の小さなユーザーランド (`tools/userland`) |
| busybox 1.37.0 | busybox.net | GPL-2.0 | 試験用のユーザーランドの中のプログラム。iOS のターミナル (`YdkTerm.ipa`) にも、別の実行ファイルとして入れる。ほかの yadokari-xnu のバイナリには入らない。作ったものを配る時は GPL-2.0 に従う |
| reims-vgpu | github.com/steelbrain/reims-vgpu | `GPL-2.0-or-later OR LGPL-3.0-or-later` のうち LGPL-3.0-or-later を選ぶ | GPU。ホストの側は別の DLL として `LoadLibrary` で読み、こちらで書いた C の口だけで呼ぶ。ゲストの kext と Metal の bundle は別のプログラムとしてゲストに入れる |

## 実行の時に読むもの

ydkd-xnu.exe はネットワークのために、MSYS2 (UCRT64) の次の DLL を実行の時に読む。取り込まないので、同じ名前の別の版に
差し替えられる。

| DLL | ライセンス |
|---|---|
| libslirp-0.dll | BSD-3-Clause |
| libglib-2.0-0.dll | LGPL-2.1-or-later |
| libintl-8.dll | LGPL-2.1-or-later |
| libiconv-2.dll | LGPL-2.1-or-later |
| libpcre2-8-0.dll | BSD-3-Clause |

## 利用者が自分で用意するもの

- macOS の Recovery のイメージ、SMC の鍵、機種の情報
- KDK (Kernel Debug Kit) の kext。macOS 26 の KDK の AMFI、Sandbox、Quarantine、IOAudioFamily などと、macOS 27.3 の KDK の Sandbox、
  EndpointSecurity、FairPlayIOKit
- ARM64 で使う Apple Silicon 用の共有キャッシュと、macOS 27 の IPSW
- iOS 27 を試す時の、iPhone 用の IPSW (その中の共有キャッシュとディスクのイメージも)

どれも Apple のもので、このリポジトリには入れず、配らない。これらから作る、arm64e の kext を包んだもの (`tools/a64kext.py`) と、
先に変換したファイル (`.dmaot`、`.aot`) も、このリポジトリには入れていない。

macOS 26 は、ゲストの中で動かした Recovery のインストーラーが Apple のサーバーから落として入れる。macOS 27 は、ランチャーか
`tools/aea` のツールが、IPSW の要る部分を Apple のサーバーから落とす。IPSW の版の一覧だけは、Apple のものではない
api.ipsw.me に問い合わせる。

macOS や iOS を Apple 以外の機械で動かすことは、それぞれの使用許諾の外にあたる場合がある。使う人が自分で確かめること。

iOS に入れる `.ipa` も利用者が用意する。`tools/ios/ipa.py` は、FairPlay で暗号化されたものを断り、暗号化を
解く機能は持たない。`SC_Info` は再署名の時に外す。入れてよいものかどうかは、使う人が自分で確かめること。

## バイナリを配る時に守ること

今はバイナリを配っていない。配る時は次を満たす。

- **XNU (APSL 2.0 の 2.3)**: `xnu.dylib` と、それを含む配布物の文書に、「Covered Code のソースは APSL 2.0 の下で手に入る」
  ことと、その手に入れ方 (このリポジトリと `XNU_TAG`) をはっきり書く。APSL の全文を付ける。Apple の OSS の kext も同じ
- **XNU の中の corecrypto**: XNU の `osfmk/corecrypto` のファイルには、APSL のほかに corecrypto の「社内の使用だけ」の
  許諾も書かれている。`xnu.dylib` を配る前に、そのファイルがバイナリに入るか、入るなら配ってよいかを確かめる
- **reims-vgpu (LGPL-3.0)**: LGPL-3.0 と GPL-3.0 の全文、使った版の完全なソース (当てたパッチ、作り方、DLL に静的に入る
  Rust のクレートのソース) を一緒に付ける。利用者が DLL を作り直して差し替えられること
- **MSYS2 の DLL (LGPL-2.1)**: 各ライセンスの文を付ける (`tools/mkplay.sh` が `licenses/` に写す)。差し替えられる形のまま配る
- **busybox (GPL-2.0)**: 試験用のユーザーランドか、iOS の `YdkTerm.ipa` を配るなら、GPL-2.0 に従ってソースを付ける
- **MIT と musl**: 著作権の表示とライセンスの文を付ける

この文書は技術的な整理であり、法的な助言ではない。

## 商標

Apple、Apple Silicon、App Store、FairPlay、iPad、iPhone、Mac、macOS、Metal、Safari、Xcode は Apple Inc. の商標である。
iOS は、Cisco の商標または登録商標で、Apple がライセンスを受けて使っている。AMD と Radeon は Advanced Micro Devices, Inc. の
商標である。
yadokari-xnu は個人が独自に作っているプロジェクトで、Apple とは関係が無く、Apple が認めたり支えたりしているものではない。
