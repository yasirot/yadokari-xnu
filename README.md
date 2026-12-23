# yadokari-xnu

このプロジェクトは [xnulinux](https://github.com/AFK-surf/xnulinux) から着想を得ました。この場を借りて、xnulinux に敬意を表します。

また、このプロジェクトは Claude Code を使った Vibe コーディングで作っています。

yadokari-xnu は、個人が試しに作っている実験的なプロジェクトです。動作も、データの安全も保証しません。
使って起きたことについて、作者は責任を負いません。大事なデータのある環境では使わないでください。

Apple が公開している XNU のカーネルを、Windows のふつうのユーザーモードのプロセスとして動かし、その上で
**macOS 26 Tahoe (x86_64)** を起動する研究のプロジェクトです。仮想マシン (ハイパーバイザー) も CPU のエミュレーターも、
Windows のカーネルのドライバーも使いません。macOS のプロセスは 1 つずつ Windows のプロセスの中で、ホストの CPU が
そのまま実行します。

![Windows の上の macOS の Safari と、タスクマネージャーに並ぶ ydkd-xnu.exe と ydkproc.exe](assets/ss_01.png)

左は Windows の窓の中で動く macOS の Safari、右は Windows のタスクマネージャーです。macOS のプロセス 1 つが
ydkproc.exe 1 つになっています。

| GPU (Safari の WebGL、80 fps) | VS Code |
|---|---|
| ![Safari で WebGL の水族館が動いている](assets/ss_04.png) | ![dmg から入れた VS Code](assets/ss_03.png) |

Apple とは関係がありません。このリポジトリには Apple のバイナリは入っていません。

## できること

2026-12 の時点で、開発に使っている PC で次のことが動いています。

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

速さの目標は、本物の Mac mini 2018 (Intel) の 1.2〜1.5 倍の時間に収めることです。Safari の起動とページのロードは
その目標内です。プロセスを作る操作 (fork、posix_spawn) はまだ未達となっています。

仕組みは [docs/architecture.md](docs/architecture.md) にあります。

## 本物の Mac と違う所

- **AMFI、Sandbox、Quarantine** は、既定で KDK の Apple の kext を読み込みます。読み込まない時 (Recovery とインストールの
  段、ランチャーで外した時) は代役が動き、署名、Sandbox、隔離の確かめを**何もしません**。本物の Sandbox でも、GPU の
  bundle を実行の形で写すのだけは、Sandbox が断っても通します (Safari の WebGL のため)
- **SIP はすべて許しています**。本物の Mac の `csrutil disable` より広い形です
- 実行のためにコードの一部を書き換えています。ファイルを読み書きする時は元の中身が見えますが、`mmap` で読むと書き換えた後の中身が
  見えます
- 仮想マシンであることを示す CPU の VMM bit を、Apple Account のプロセスにだけ隠しています
- 機種の情報 (シリアル番号など) は、利用者が持っている本物の Intel の Mac の値を使います。Apple のサービスからは同じ
  Mac が 2 台あるように見えます
- カーネルの os_log が logd に届きません

細かいことは [docs/architecture.md の「守りの仕組み」](docs/architecture.md#守りの仕組み-本物の-mac-と違う所) にあります。

## ARM64 (試験中)

**試験中の機能です。** 既定では使いません。x86_64 だけで動かす時より不安定で、遅くなります。

カーネルは x86_64 の XNU のまま、macOS のユーザーランドを arm64e で動かす試みです。macOS 26 の付属のプログラムの
ほとんどは x86_64 と arm64e の両方が入っていて、その arm64e の方を ydkproc の中の変換器 (インタプリタと JIT) で
動かします。arm64e の共有キャッシュは Intel 用の macOS に無いので、Apple のカタログの同じ版の `InstallAssistant.pkg`
の中の Apple Silicon 用から、利用者が取り出したものを使います。

![Windows の上の macOS 27.3 のターミナルに 27.3 と arm64 が出ていて、横のタスクマネージャーに ydkd-xnu.exe と ydkproc.exe が並ぶ](assets/SS_06.png)

左は Windows の窓の中で動く macOS 27.3 (arm64)、右は Windows のタスクマネージャーです。約 600 個のプロセスで、メモリは
合わせて約 3.7 GB です。

![Silicon Info が Finder を「arm64 • Apple Silicon」と表示している](assets/ss_05.png)

2026-12 の時点で、次のことが動いています。

- launchd (pid 1) から WindowServer、loginwindow、Finder、Dock、デーモン、アプリまでを arm64 で起こし、デスクトップまで
  起動して、システム終了もできます (起動から終了までに arm64 で起きたプロセスは 800 個ほど)
- 画面は、arm64e の kext (reims-vgpu の ReimsGraphics と、Apple の IOMobileGraphicsFamily と IOAVFamily) を x86_64 の
  カーネルの上で読み込んで出します。arm64e の kext を x86_64 の kext に包み、中のコードを同じ変換器で動かします
- arm64 のプロセスには、CPU を Apple Silicon と名乗ります (上の Silicon Info の表示)

速さは、計算の重い処理で x86_64 の約 1.5 倍の時間、描画の一部で 4〜10 倍です。

基本の操作の 1 回の時間は次のとおりです (`tools/perf/ubench`)。かっこの中は x86_64 との比で、小さいほど速いことを示します。
システムコールやスレッドは x86_64 とほぼ同じで、差が残るのは主にプロセスを作る操作です。

| 操作 | x86_64 | ARM64 (macOS 26) | ARM64 (macOS 27.3) |
|---|---:|---:|---:|
| `getppid` | 0.54 µs | 0.54 µs (1.0 倍) | 0.54 µs (1.0 倍) |
| ファイルを開いて 4 KB 読み、閉じる | 5.2 µs | 5.2 µs (1.0 倍) | 5.3 µs (1.0 倍) |
| Mach のメッセージの往復 | 6.8 µs | 6.8 µs (1.0 倍) | 7.0 µs (1.0 倍) |
| スレッドを作って終わるのを待つ | 39 µs | 39 µs (1.0 倍) | 41 µs (1.0 倍) |
| `fork` | 0.57 ms | 0.76 ms (1.3 倍) | 1.0 ms (1.8 倍) |
| `fork` + `exec` | 3.5 ms | 4.4 ms (1.3 倍) | 5.8 ms (1.7 倍) |
| `posix_spawn` | 2.5 ms | 3.4 ms (1.4 倍) | 4.8 ms (1.9 倍) |

2026-12-22 に、macOS の画面を出さない小さな環境で、3 つを交互に 4 回測った中央値です。プロセスを作る 3 行の ARM64 の 2 列は、
2026-12-23 に macOS を起動する時と同じ設定 (`tools/perf/ubench/a64bench.ps1`) で、26 と 27.3 を交互に 4 回測り直しました。
x86_64 の列は、macOS 15 の共有キャッシュを使っています。

プロセスを作る操作は、速くする作業を続けています。macOS 26 では、2026-12-19 に同じ環境で測った時から、`fork` は 2.8 → 0.76 ms、
`fork` + `exec` は 12.9 → 4.4 ms、`posix_spawn` は 9.9 → 3.4 ms に縮みました (x86_64 の 3.4〜4.2 倍から 1.3〜1.4 倍に)。
macOS 27.3 は x86_64 の 1.7〜1.9 倍です。

まだ x86_64 のもの、足りないもの:

- カーネル、x86_64 しか無いプログラム (displaypolicyd など)
- いくつかのデーモン (sharingd、xprotectd、wifip2pd など) が落ちて起き直し続けます
- ARM のプロセスのログ (os_log) を、ゲストの `log show` で読めません
- ランチャーの「アプリを ARM で動かす」が arm64 にするのは、開くアプリだけです。launchd まで arm64 にするには
  「フル ARM64 で動かす」(コマンドなら `-Arm64Full`) を選びます

## 未対応

- USB、ホストの日本語入力からゲストへの文字の受け渡し
- インストールには手作業が残っています
- ゲストのメモリが一杯になると遅くなり、アプリが落ちることがあります
- 一部のデーモンが起き直し続けます。まれに panic します
- ほかの人の PC で再現できるかは、まだ確かめていません

## 必要環境

開発に使っている環境です。ほかの組み合わせは確かめていません。

- Windows 11 (x86_64)、Intel の CPU (Core Ultra 7 で開発)。Hyper-V (VBS) を入れたまま
- メモリ。ふだんの使い方なら、ゲストに 8 GB あれば足りるはずです。ただ今は、ゲストのメモリが足りなくなった時の処理
  (メモリの圧縮とスワップ) に不具合があり、足りなくなるとアプリが落ちることがあります。そのため、ランチャーは
  ホストのメモリに合わせて多めに渡します (ホストが 90 GB 以上なら 16 GB、64 GB 以上なら 12 GB、32 GB 以上なら 8 GB、
  それより少なければ 6 GB)。Xcode と iPad のシミュレーターを使うなら 16 GB あると楽です。ホストの側では、ゲストに
  渡した量のおよそ 2 倍のメモリを使います
- NTFS のドライブに数十 GB の空き
- MSYS2 (make、clang、lld、python、mingw-w64 の gcc。ネットワークには mingw-w64-ucrt-x86_64-libslirp)
- WSL2 の Ubuntu 24.04 (XNU のビルドだけに使います。LLVM 21 は `tools/wsl/setup.sh` が入れます)
- PowerShell 7、Windows PowerShell 5.1、7-Zip、Windows 版の Python
- Xcode のある Mac (DriverKit の .iig の出力と、GPU のゲストの kext と bundle を作るのに一度だけ使います)
- 利用者が自分で用意する Apple のファイル: Kernel Debug Kit (KDK) の .dmg、macOS 26 の Recovery (BaseSystem.dmg)、
  SMC の鍵、自分の Intel の Mac の機種の情報。macOS そのものは、ゲストの中のインストーラーが Apple のサーバーから落とします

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

## 起動

ランチャー `build\ydkmac.exe` を引数なしで起こすと GUI が出ます。GPU、CPU とメモリ、共有のフォルダ、
ドライブ、クリップボードを選んで起動します。コマンドなら次のどちらかです。

```powershell
build\ydkmac-cli.exe start          # 引数は --help
pwsh -File tools\start-macos.ps1
pwsh -File tools\start-macos.ps1 -Ipsw 27.3   # tools\aea\ipsw-mkdisk.ps1 で作ったディスク (ARM64)
```

止めるのは macOS のシステム終了か、窓を閉じます。記録は `build\logs\daily\<日時>\` に出ます。

macOS を入れるには、空のディスクのイメージで Recovery を起こし (`build/play-s3` の `play.ps1 -RecoveryGui`)、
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

Apple、Mac、macOS、Metal、Xcode、iPad は Apple Inc. の商標です。
