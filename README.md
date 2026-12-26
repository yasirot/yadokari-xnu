# yadokari-xnu

このプロジェクトは [xnulinux](https://github.com/AFK-surf/xnulinux) から着想を得ました。この場を借りて、xnulinux に敬意を表します。

また、このプロジェクトは Claude Code を使った Vibe コーディングで作っています。

yadokari-xnu は、個人が試しに作っている実験的なプロジェクトです。動作も、データの安全も保証しません。
使って起きたことについて、作者は責任を負いません。大事なデータのある環境では使わないでください。

Apple が公開している XNU のカーネルを、Windows のふつうのユーザーモードのプロセスとして動かし、その上で
**macOS 26 Tahoe (x86_64)** と **macOS 27 (arm64e、試験中)** を起動する研究のプロジェクトです。仮想マシン
(ハイパーバイザー) も、Windows のカーネルのドライバーも使いません。

macOS のプロセスは、1 つずつ Windows のプロセスの中で動きます。x86_64 の macOS 26 は、ホストの CPU がコードをそのまま
実行します。Apple Silicon 専用の macOS 27 は、カーネルは x86_64 の XNU のまま、arm64e のプログラムを x86_64 の命令に
変換しながら実行します。

![Windows の上の macOS の Safari と、タスクマネージャーに並ぶ ydkd-xnu.exe と ydkproc.exe](assets/ss_01.png)

左は Windows の窓の中で動く macOS の Safari、右は Windows のタスクマネージャーです。macOS のプロセス 1 つが
ydkproc.exe 1 つになっています。

| GPU (Safari の WebGL、80 fps) | VS Code |
|---|---|
| ![Safari で WebGL の水族館が動いている](assets/ss_04.png) | ![dmg から入れた VS Code](assets/ss_03.png) |

Apple とは関係がありません。このリポジトリには Apple のバイナリは入っていません。

## できること

2026-12 の時点で、開発に使っている PC で次のことが動いています。

### macOS 26 (x86_64)

- 入れた macOS 26.7.3 の起動、ログイン、Finder、Dock、ターミナル、Spotlight、システム終了と再起動
- GPU (Metal)。ゲストの Metal を Windows の Vulkan で描きます ([reims-vgpu](https://github.com/steelbrain/reims-vgpu))。
  窓の大きさに合わせて解像度が変わります
- Safari、App Store (サインイン、無料のアプリのダウンロードと起動)、ソフトウェアアップデート
- Xcode でアプリを組み、iPad のシミュレーターで動かせます。lldb のブレークポイントも使えます(シュミレータの起動に10分程度かかりますが）
- dmg から入れたアプリ (VS Code など)
- Windows のフォルダやドライブをゲストのボリュームとして見せる (hostFS)、クリップボード (文字) の共有
- 音の出力 (Windows の既定の装置で鳴らします)。マイクは起動の時に選んだ時だけ使えます (実際のマイクではまだ試していません)
- ネットワーク (libslirp のユーザーモードの NAT)
- macOS の Recovery (ディスクユーティリティ、インストーラー)

### macOS 27 (arm64e、試験中)

- ランチャーからの新規インストール。IPSW のダウンロードからディスクの作成まで、ランチャーが自動で進めます
- Apple Account のサインインと、App Store のアプリのダウンロードと起動 (27.3.1 で Safari 拡張などを確かめました)
- Xcode 27.3 でのビルドと、iPhone 17 のシミュレーターでの実行。Xcode の ⌘R とブレークポイント、コマンドの lldb も
  使えます
- Homebrew の公式インストーラーと、`brew install hello` (ほかのパッケージはまだ試していません)
- GPU (Metal)、音の出力、システム終了

詳しくは [macOS 27 と ARM64](#macos-27-と-arm64-試験中) にあります。

### 速さ

速さの目標は、本物の Mac mini 2018 (Intel) の 1.2〜1.5 倍の時間に収めることです。Safari の起動とページのロードは
その目標内です。`tools/perf/ubench` で測る基本の操作 18 項目のうち、1.5 倍以内に収まっているのは x86_64 が 13、ARM64 が
11 です。プロセスを作る操作 (fork、posix_spawn) はまだ未達となっています。

仕組みは [docs/architecture.md](docs/architecture.md) にあります。

## 本物の Mac と違う所

- **AMFI、Sandbox、Quarantine** は、既定で KDK の Apple の kext を読み込みます。読み込まない時 (Recovery とインストールの
  段、ランチャーで外した時、kext か GPU の bundle に署名する鍵が無い時) は代役が動き、署名、Sandbox、隔離の確かめを**何もしません**。本物の Sandbox でも、GPU の
  bundle を実行の形で写すのだけは、Sandbox が断っても通します (Safari の WebGL のため)
- **SIP はすべて許しています**。本物の Mac の `csrutil disable` より広い形です
- 実行のためにコードの一部を書き換えています。ファイルを読み書きする時は元の中身が見えますが、`mmap` で読むと書き換えた後の中身が
  見えます
- 仮想マシンであることを示す CPU の VMM bit を、Apple Account のプロセスにだけ隠しています
- 機種の情報 (シリアル番号など) は、利用者が持っている本物の Intel の Mac の値を使います。Apple のサービスからは同じ
  Mac が 2 台あるように見えます
- カーネルの os_log が logd に届きません

ARM64 で動かす時は、さらに次の所が違います。

- macOS 27 も、カーネルは macOS 26 の XNU です。27 で増えたシステムコールは、`pipe2` と `dup3` だけに答えます
- macOS 27 の Sandbox は 27.3 の KDK の arm64e の kext を変換して使い、AMFI と Quarantine は 26 の x86_64 の kext を使います。
  27 の amfid の返事は、26 の AMFI が読める形に直して渡します
- Apple Silicon の AES の装置 (IOAESAccelerator) は、ソフトウェアで代わりをします。鍵は機種の情報 (シリアル番号など)
  から計算したもので、本物の Mac のハードウェアの鍵は使いません
- Secure Enclave はありません。カーネルの乱数に種を足す `seputil` にだけ、あるように答えます
- iOS シミュレーターが使う push の sandbox サーバーには、つなぎません。Apple のサーバーへつなぎ直し続けるのを防ぐためで、
  開発中のアプリへの push は届きません。ふつうの push のサーバーへも、つなぎ直しが多すぎる時は回数を抑えます
- プログラムの CPU 時間は経過時間から出しているので、ホストが混んでいると多めに出ます
- デバッガーのハードウェアのウォッチポイントは使えません

x86_64 の側の細かいことは [docs/architecture.md の「守りの仕組み」](docs/architecture.md#守りの仕組み-本物の-mac-と違う所) にあります。

## macOS 27 と ARM64 (試験中)

**試験中の機能です。** x86_64 だけで動かす時より不安定で、遅くなります。

arm64e のコードは、ydkproc の中の変換器 (インタプリタと JIT) で動かします。共有キャッシュなどのよく使うコードは、先に変換して
ファイルに取っておけます (ランチャーでは「高速 AOT」と呼んでいます)。

- **macOS 27** は Apple Silicon 専用なので、いつも ARM64 で動きます。Apple Silicon の Mac 用の IPSW からディスクを作ります
- **macOS 26** は既定では x86_64 で動き、選んだ時だけ ARM64 になります。付属のプログラムのほとんどに x86_64 と arm64e の
  両方が入っていて、その arm64e の方を使います。arm64e の共有キャッシュは Intel 用の macOS に無いので、Apple のカタログの
  同じ版の `InstallAssistant.pkg` の中の Apple Silicon 用から、利用者が取り出したものを使います

![Windows の上の macOS 27.3 のターミナルに 27.3 と arm64 が出ていて、横のタスクマネージャーに ydkd-xnu.exe と ydkproc.exe が並ぶ](assets/SS_06.png)

左は Windows の窓の中で動く macOS 27.3 (arm64)、右は Windows のタスクマネージャーです。約 600 個のプロセスで、メモリは
合わせて約 3.7 GB です。

![Silicon Info が Finder を「arm64 • Apple Silicon」と表示している](assets/ss_05.png)

- launchd (pid 1) からデーモン、WindowServer、アプリまでを arm64 で動かせます
- 画面には、arm64e の kext (reims-vgpu の ReimsGraphics と、Apple の IOMobileGraphicsFamily と IOAVFamily) を使います。
  x86_64 の kext に包んで読み込み、中のコードを同じ変換器で動かします
- arm64 のプロセスには、CPU を Apple Silicon と名乗ります (上の Silicon Info の表示)
- 27.3 の KDK の EndpointSecurity と FairPlayIOKit の kext も読み込めます。App Store のアプリのダウンロードには
  FairPlayIOKit が要ります。保護された映像の再生は試していません

### Xcode とシミュレーターの速さ

2026-12-25 に、macOS 27.3 (CPU 8 個、メモリ 24 GB、ディスクは SSD、先に変換したファイルあり) で測った時間です。

| 操作 | 時間 |
|---|---:|
| 起動してログインし、デスクトップが全部出るまで | 36 秒 |
| iPhone 17 のシミュレーターの起動 | 19〜22 秒 |
| SwiftUI の iOS アプリの `xcodebuild` (起動して初めて) | 49〜56 秒 |
| 同じアプリの 2 回目のクリーンビルド | 19〜21 秒 |
| 同じアプリの 1 ファイルを直した後のビルド | 4.3 秒 |

シミュレーターで 300 行の表をスクロールすると、シミュレーターの上限の 60 fps が出ます。

### メモリ

macOS 27.3 に 24 GB を渡した時、Windows のコミット済みのメモリは、デスクトップだけで 28.3 GiB (渡した量の 1.18 倍)、
Xcode とシミュレーターを開いて 29.6 GiB (1.23 倍) 増えました (2026-12-25)。

### 基本の操作の速さ

1 回の時間です (`tools/perf/ubench`)。かっこの中は x86_64 との比で、小さいほど速いことを示します。システムコールやスレッドは
x86_64 とほぼ同じで、差が残るのは主にプロセスを作る操作です。

| 操作 | x86_64 | ARM64 (macOS 26) | ARM64 (macOS 27.3) |
|---|---:|---:|---:|
| `getppid` | 0.54 µs | 0.54 µs (1.0 倍) | 0.54 µs (1.0 倍) |
| ファイルを開いて 4 KB 読み、閉じる | 5.2 µs | 5.2 µs (1.0 倍) | 5.3 µs (1.0 倍) |
| Mach のメッセージの往復 | 6.8 µs | 6.8 µs (1.0 倍) | 7.0 µs (1.0 倍) |
| スレッドを作って終わるのを待つ | 39 µs | 39 µs (1.0 倍) | 41 µs (1.0 倍) |
| `fork` | 0.57 ms | 0.76 ms (1.3 倍) | 1.0 ms (1.8 倍) |
| `fork` + `exec` | 3.5 ms | 4.4 ms (1.3 倍) | 5.8 ms (1.7 倍) |
| `posix_spawn` | 2.5 ms | 3.4 ms (1.4 倍) | 4.8 ms (1.9 倍) |

2026-12-22〜23 に、macOS の画面を出さない小さな環境で 4 回ずつ測った中央値です。x86_64 の列は、macOS 15 の共有キャッシュを
使っています。

計算の重い処理は x86_64 の約 1.5 倍、描画の一部は 4〜10 倍の時間がかかっていました (2026-12-19)。その後、NEON と浮動小数点の命令を
x86 の命令に直に変換するようにしましたが、測り直していません。

### まだ x86_64 のもの、足りないもの

- カーネル、x86_64 しか無いプログラム (displaypolicyd など)
- いくつかのデーモン (sharingd、xprotectd、wifip2pd など) が落ちて起き直し続けます
- ARM のプロセスのログ (os_log) を、ゲストの `log show` で読めません
- ログインしてから 1 分ほど、音が途切れることがあります
- macOS 26 で「アプリのみ ARM64」を選ぶと、arm64 になるのは開くアプリだけです。launchd まで arm64 にするには
  「フル ARM64」(コマンドなら `-Arm64Full`) を選びます

## 未対応

- USB、ホストの日本語入力からゲストへの文字の受け渡し
- macOS 26 (x86_64) のインストールには手作業が残っています
- macOS 27 に要るファイルの準備は、通しで行うスクリプトがまだありません ([ビルド](#ビルド)の 6)
- ゲストのメモリが一杯になると遅くなり、アプリが落ちることがあります
- 一部のデーモンが起き直し続けます。まれに panic します

## 必要環境

開発機の構成をもとにしています。ほかの PC で動くかは、まだ確かめていません。

| 項目 | 内容 |
|---|---|
| OS | Windows 11 (x86_64)。開発機は Hyper-V (VBS) を入れたままです |
| CPU | Intel (開発機は Core Ultra 7) |
| メモリ | ゲストに 8 GB、Xcode を使うなら 16〜24 GB。ホストではその 1.2〜2 倍を使います。割り当てはランチャーがホストに合わせて決めます |
| ディスク | NTFS で数十 GB の空き。SSD をおすすめします。先に変換したファイルを作るなら、共有キャッシュの分で約 7 GB、Xcode とシミュレーターの分まで作ると約 22 GB が別に要ります |
| ビルドのツール | MSYS2 (make、clang、lld、python、mingw-w64 の gcc、mingw-w64-ucrt-x86_64-libslirp)、PowerShell 7、Windows PowerShell 5.1、7-Zip、Windows 版の Python |
| WSL2 | Ubuntu 24.04。XNU のビルドだけに使います (LLVM 21 は `tools/wsl/setup.sh` が入れます) |
| Mac | Xcode のあるもの。DriverKit の .iig の出力と、GPU のゲストの kext と bundle を作るのに一度だけ使います |

### 自分で用意する Apple のファイル

- Kernel Debug Kit (KDK) の .dmg。macOS 27 を本物の Sandbox で動かすには、27.3 の KDK も要ります
- macOS 26 の Recovery (BaseSystem.dmg)
- SMC の鍵と、自分の Intel の Mac の機種の情報

macOS そのものは、26 ならゲストの中のインストーラーが、27 ならランチャーが Apple のサーバーから落とします。

## ビルド

スクリプトはリポジトリの直下で、PowerShell から動かします。`tools\wsl.ps1 <名前>` は WSL の中で、`bash` で始まるものは
MSYS2 の bash で動かします。

1. WSL2 のディストリを作り、準備をします (一度だけ)。XNU のソースの取得とパッチ、mig などのツール、KDK の header、iig の
   出力の取り込みをまとめて行います。

   ```powershell
   wsl --install Ubuntu-24.04 --name yadokari-xnu-build --location <置き場所> --no-launch
   tools\wsl.ps1 bootstrap.sh
   ```

   iig の出力 (`build/iig-out.tar.gz`) が無いと bootstrap.sh は止まります。`tools\wsl.ps1 iig-pack.sh` で作った入力を、
   Mac の `tools/mac/iig-gen.sh` に通して作ります。

2. 起動に使う Apple のファイルを、KDK と BaseSystem.dmg から取り出します (数十分かかります)。

   ```sh
   bash tools/mkwork.sh
   bash tools/mkseckexts.sh <KDK の .dmg> download/work
   ```

3. XNU、arch 層、kext、試験用のユーザーランドをビルドします。`xnu-make.sh -k` の最後のリンクの失敗は構いません
   (xnu-arch-build.sh がリンクし直します)。

   ```powershell
   tools\wsl.ps1 xnu-make.sh -k
   tools\wsl.ps1 xnu-make.sh installhdrs
   tools\wsl.ps1 xnu-arch-build.sh
   tools\wsl.ps1 userland-build.sh all
   tools\wsl.ps1 iographics/kdk-kexts.sh download/work/kdk26b/System/Library/Extensions build/gfx-kexts
   wsl --shutdown
   ```

4. ホスト側とランチャーをビルドし、起動の一式を作ります。

   ```powershell
   tools\build.ps1 build/ydkd-xnu.exe build/ydkproc.exe build/ydkmac.exe build/ydkmac-cli.exe
   bash tools/mkplay.sh build/play-s3
   ```

5. GPU を使うなら、reims-vgpu のホストの DLL (`tools/reims/build-host-dll.sh`。MSYS2 の CLANG64 と Rust の nightly) と、
   Mac で作ったゲストの kext (`tools/mac/reims-guest-build.sh`) を `download/reims` に置きます。

6. macOS 27 か ARM64 を使うなら、次のものも用意します。1 つずつのスクリプトはありますが、通しで作る手順はまだまとまって
   いません。それぞれのスクリプトの頭に、要るものと使い方が書いてあります。`tests/a64/kext` のスクリプトは
   `tools\wsl.ps1` で動かします。

   | 作るもの | 作り方 | 要る場面 |
   |---|---|---|
   | `build/aeadec.exe`、`build/zbmdec.exe`、`build/a64aot.exe` | `tools\build.ps1` に名前を渡す | 27 のインストールと、先に変換したファイルの作成 |
   | arm64e の共有キャッシュ (`download/arm64/dyld-<ビルド番号>`) | `tools/aea/iaget.py` と `tools/aea/ridiff_dsc.py` で取り出す | 次の `build/play-a64` を作る時 |
   | `build/play-a64` (ARM64 の実行の一式) | `tools\install-arm.ps1 -From build` | 27 のインストールと起動、26 の ARM64 |
   | `download/arm64/reims-graphics.bundle` (Metal の arm64e 版) | ゲストの macOS の Xcode で `tests/a64/gpu-build.sh` | 27 のインストール、GPU |
   | arm64e の画面の kext | `tests/a64/kext/build.sh`、`k4.sh`、`reims.sh` の順 | 画面と GPU |
   | `download/arm64/isc.img` | `tools/aea/mkisc.ps1` | 27 のインストール |
   | GPU の bundle に署名する鍵 (`download/amfi-key`) | `bash tools/mkamfikey.sh download/amfi-key` | 本物の AMFI と Sandbox での起動 |
   | `build/a64/kext27` (27.3 の Sandbox) | `tests/a64/kext/build.sh` の後に `sbx27.sh` | 本物の Sandbox で 27 を起動 |
   | `build/a64/kext27fp` (27.3 の FairPlayIOKit) | `tools/kdkextract.py` で取り出し、`tools/a64kext.py` で包む | 27 の App Store。上の 2 つも要る |
   | 27.3 の EndpointSecurity (`download/work/kdk27-es`) | `tools/kdkextract.py` で取り出す | 任意 (無いと、一部のデーモンが起き直し続ける) |

## 起動

ランチャー `build\ydkmac.exe` を引数なしで起こすと GUI が出ます。左の一覧で macOS を選び、「▶ macOS を起動」を押します。
CPU とメモリは「軽め」「標準」「開発・Xcode 向け」から選べ、GPU、音、マイク、クリップボード、共有のフォルダも同じ画面で
切り替えます。

初めて使う時は「環境チェック」のタブを見てください。足りないファイルと、その用意のしかたが出ます。SMC の鍵、機種の情報、
GPU の bundle に署名する鍵は、「セットアップガイド」から取り込めます。

コマンドで起こすなら、次のどれかです。

```powershell
build\ydkmac-cli.exe start          # 引数は --help
pwsh -File tools\start-macos.ps1
pwsh -File tools\start-macos.ps1 -Ipsw <フォルダ>            # IPSW から作ったディスク (ARM64)
pwsh -File tools\start-macos.ps1 -Ipsw <フォルダ> -Es -Fp    # 27.3 の EndpointSecurity と FairPlayIOKit も載せる
```

止めるのは macOS のシステム終了か、窓を閉じます。記録は `build\logs\daily\<日時>\` に出ます。

## macOS のインストール

### macOS 27 (ARM64)

ランチャーの「＋ 新規 macOS をインストール...」から入れます。版と保存先、ディスクの上限を選ぶと、次の順に自動で進みます。

1. IPSW のダウンロード (手元の IPSW も選べます。途中で止めても続きから再開できます)
2. システムのイメージの復号
3. 共有キャッシュなどの取り出しと、ディスクのイメージの作成
4. ボリュームの初期化 (Recovery を 1 回起こします)
5. 起動に使うスナップショットの作成 (Recovery をもう 1 回起こします)
6. 先に変換したファイル (高速 AOT) の作成 (省けます)

この段では Python も PowerShell も使いませんが、[ビルド](#ビルド)の 6 までのファイルは先に要ります。版の一覧は、Apple では
ない第三者のサービス (api.ipsw.me) から取ります。

インストールが済んだら、「不要ファイルを掃除」で、起動に要らないダウンロードしたファイルを消せます。Xcode のプログラムと
iOS シミュレーターも先に変換しておくと、初めの起動が速くなります。macOS を止めて次を動かします。macOS か Xcode を
更新した後にもう一度動かすと、増えた分だけを作ります。

```powershell
pwsh -File tools\a64\disk-aot.ps1 -Image <target.img> -Root <変換したファイルの置き場>
```

### macOS 26 (x86_64)

空のディスクのイメージで Recovery を起こし (`build/play-s3` の `play.ps1 -RecoveryGui`)、
ディスクユーティリティで初期化してから「macOS Tahoe を再インストール」を進めます。インストールの段のつなぎには、まだ
手作業が要ります (`tools/firmware.ps1`、`tools/play/README.txt`)。

## 注意

- **安全**: ydkproc は閉じ込めて (サンドボックス化して) いません。ゲストのコードは Windows のプロセスとして何でもできうる
  ので、信用できないソフトはゲストで動かさないでください。hostFS で見せたフォルダやドライブとクリップボードは、ゲストの
  中のどのプログラムからも読めます
- **秘密のファイル**: SMC の鍵 (`download\smc-keys.txt`)、機種の情報 (`download\smbios.txt`)、GPU の bundle に署名する
  鍵 (`download\amfi-key`) は git に入れず、人に渡さないでください
- **使用許諾**: macOS の使用許諾は、Apple 製のコンピュータで使うことを条件にしています。このプロジェクトで macOS を
  動かすことが使用許諾に合うかは、使う人が自分の責任で確かめてください
- **Apple Account**: テスト用のアカウントを用意することをおすすめいたします。


## ライセンス

自前のコードは [MIT](LICENSE) です。XNU へのパッチ (`patches/xnu`) は APSL 2.0、reims-vgpu へのパッチ
(`patches/reims-vgpu`) は LGPL-3.0-or-later です。ビルドの時に取ってくるものと実行の時に読むものを含めた一覧は
[NOTICE.md](NOTICE.md) にあります。

Apple、Apple Silicon、App Store、FairPlay、iPad、iPhone、Mac、macOS、Metal、Safari、Xcode は Apple Inc. の商標です。
