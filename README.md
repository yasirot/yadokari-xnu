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
- コードの書き換えのため、ゲストでファイルを読むと書き換えた後の中身が返ります。`codesign -v` などは、dyld や共有
  キャッシュを「署名が合わない」と見ます
- 仮想マシンであることを示す CPU の VMM bit を、Apple Account のプロセスにだけ隠しています
- 機種の情報 (シリアル番号など) は、利用者が持っている本物の Intel の Mac の値を使います。Apple のサービスからは同じ
  Mac が 2 台あるように見えます
- カーネルの os_log が logd に届きません

細かいことは [docs/architecture.md の「守りの仕組み」](docs/architecture.md#守りの仕組み-本物の-mac-と違う所) にあります。

## 未対応

- 音、USB、ホストの日本語入力からゲストへの文字の受け渡し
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

ランチャー `build\ydkmac.exe` を引数なしで起こすと GUI が出ます。Fast mode、GPU、CPU とメモリ、共有のフォルダ、
ドライブ、クリップボードを選んで起動します。コマンドなら次のどちらかです。

```powershell
build\ydkmac-cli.exe start          # 引数は --help
pwsh -File tools\start-macos.ps1 -Fast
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
