# ビルドとインストール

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

## iOS 27

作り方、起動、アプリの入れ方は [TODO/build_ios.md](../TODO/build_ios.md) にあります。このページの macOS 27 の準備が先に要ります。
