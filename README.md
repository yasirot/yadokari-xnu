**謝辞: このプロジェクトは [xnulinux](https://github.com/AFK-surf/xnulinux) から着想を得ました。作者の皆さんに、心から感謝と敬意を表します。**

# yadokari-xnu

Apple が公開している XNU のカーネルを、Windows のふつうのプロセスとして動かし、その上で macOS と iOS を起動する研究の
プロジェクトです。仮想マシン (ハイパーバイザー) も、Windows のカーネルのドライバーも使いません。

![Windows の上の macOS の Safari と、タスクマネージャーに並ぶ ydkd-xnu.exe と ydkproc.exe](assets/ss_01.png)

左は Windows の窓の中で動く macOS の Safari、右はタスクマネージャーです。macOS のプロセス 1 つが、Windows の
ydkproc.exe 1 つになっています。

> **個人が試しに作っている、実験的なプロジェクトです。** 動作も、データの安全も保証しません。使って起きたことについて、
> 作者は責任を負いません。大事なデータのある環境では使わないでください。

## できること

| | macOS 26 (x86_64) | macOS 27 (arm64e) | iOS 27 (arm64e) |
|---|---|---|---|
| 段階 | 一番安定している | 試験中 | 実験中 |
| GPU (Metal)、ネットワーク、音の出力 | 動く | 動く | 動く |
| App Store | サインインとアプリの起動 | サインインとアプリの起動 | サインインできない |
| Xcode | ビルド、iPad のシミュレーター | ビルド、iPhone のシミュレーター | - |
| インストール | 一部が手作業 | ランチャーが自動で進める | 手作業 |

速さや、動かないものは [docs/status.md](docs/status.md) にまとめています。

### macOS

| Safari の WebGL (80 fps) | VS Code |
|---|---|
| ![Safari で WebGL の水族館が動いている](assets/ss_04.png) | ![dmg から入れた VS Code](assets/ss_03.png) |

macOS 27 は Apple Silicon 専用ですが、arm64e のプログラムを x86_64 の命令に変換しながら動かします。

![Windows の上の macOS 27.3 のターミナルに 27.3 と arm64 が出ていて、横のタスクマネージャーに ydkd-xnu.exe と ydkproc.exe が並ぶ](assets/SS_06.png)

### iOS

iPhone の IPSW から作ったディスクを起動しています。Xcode のシミュレーターではありません。ホーム画面と付属のアプリの多くが動き、
自分で組んだ `.ipa` も入れられます。下は自作の Metal のアプリで、ホストの GPU が 60 FPS で描いています。

![Windows の上の iOS で動く Metal の 3D。左は回る結び目と床の映り込み、右は 3 万個の立方体で、どちらも 60 FPS と AMD Radeon RX 9070 XT の表示がある](assets/ss_07.png)

![iOS のホーム画面、アプリライブラリ、ターミナル](assets/ss_08.png)

## 仕組み

![yadokari-xnu の構成。ユーザーモードに、macOS と iOS のプロセス (ydkproc.exe) と、XNU カーネル、kext、装置の代役の入った ydkd-xnu.exe がある。カーネルモードは Windows 11 の標準のまま](assets/architecture.svg)

- カーネルは、XNU を Windows のプロセス (ydkd-xnu.exe) の中で動かします
- macOS と iOS のプロセスは、1 つずつ別の Windows のプロセス (ydkproc.exe) になります
- x86_64 のプログラムは、ホストの CPU がそのまま実行します。arm64e のプログラムは、変換器 (インタプリタと JIT) が動かします
- GPU は、ゲストの Metal を Windows の Vulkan で描きます ([reims-vgpu](https://github.com/steelbrain/reims-vgpu))

詳しくは [docs/architecture.md](docs/architecture.md) にあります。

## 始め方

Windows 11、Intel の CPU、WSL2、MSYS2 と、一度だけ使う Mac が要ります。配布用のバイナリは無いので、自分でビルドします。
Apple のファイル (KDK、Recovery、SMC の鍵など) も自分で用意します。

1. [docs/build.md](docs/build.md) の手順でビルドします
2. ランチャー `build\ydkmac.exe` を起こし、「環境チェック」で足りないファイルを確かめます
3. 「＋ 新規 macOS をインストール...」で macOS 27 を入れ、「▶ macOS を起動」を押します

iOS はランチャーからは使えません。[TODO/build_ios.md](TODO/build_ios.md) を見てください。

## 注意

- **安全**: ゲストのプログラムは閉じ込められていません。Windows のプロセスとして何でもできうるので、信用できないソフトは
  動かさないでください。共有したフォルダとクリップボードは、ゲストのどのプログラムからも読めます
- **守りの仕組み**: SIP はすべて許しています。設定によっては、署名、Sandbox、隔離の確かめも働きません。iOS では多くが
  代役で、アクティベーションも済んだことにしています ([本物の Mac と違う所](docs/status.md#本物の-mac-と違う所))
- **秘密のファイル**: SMC の鍵 (`download\smc-keys.txt`)、機種の情報 (`download\smbios.txt`)、GPU の bundle に署名する
  鍵 (`download\amfi-key`) は git に入れず、人に渡さないでください
- **使用許諾**: macOS と iOS の使用許諾は、Apple の機器で使うことを前提にしています。合うかどうかは、使う人が自分の責任で
  確かめてください
- **Apple Account**: テスト用のアカウントを用意することをおすすめします

## 文書

| 文書 | 中身 |
|---|---|
| [docs/build.md](docs/build.md) | 必要環境、ビルド、起動、macOS のインストール |
| [docs/status.md](docs/status.md) | 動くもの、速さ、本物の Mac との違い、未対応 |
| [docs/architecture.md](docs/architecture.md) | 仕組みの詳しい説明 |
| [TODO/build_ios.md](TODO/build_ios.md) | iOS の作り方、操作、残っている仕事 |
| [NOTICE.md](NOTICE.md) | ライセンスと第三者のソフトウェア |

## 開発について

このプロジェクトは、Claude Code を使った Vibe コーディングで作っています。

## ライセンス

自前のコードは [MIT](LICENSE) です。XNU へのパッチ (`patches/xnu`) は APSL 2.0、reims-vgpu へのパッチ
(`patches/reims-vgpu`) は LGPL-3.0-or-later です。全部の一覧は [NOTICE.md](NOTICE.md) にあります。

このプロジェクトは Apple とは関係がなく、このリポジトリに Apple のバイナリは入っていません。

Apple、Apple Silicon、App Store、FairPlay、iPad、iPhone、Mac、macOS、Metal、Safari、Xcode は Apple Inc. の商標です。
iOS は、Cisco の商標または登録商標で、Apple がライセンスを受けて使っています。AMD と Radeon は Advanced Micro Devices, Inc.
の商標です。
