# iOS 27 (実験中)

iPhone 16 Pro (`iPhone17,1`) 用の iOS 27.3.1 (24C101) を、yadokari-xnu で起動するための手引きと、残っている仕事です。

![iOS で動く Metal の 3D (YdkSpin)](../assets/ss_07.png)

![ホーム画面、アプリライブラリ、ターミナル (YdkTerm)](../assets/ss_08.png)

## 動くもの

| 項目 | 様子 |
|---|---|
| 起動 | SSD で、ホーム画面まで 20〜30 秒 |
| 付属のアプリ | 52 個のうち 46 個が入る。設定、Safari、写真、メモ、マップ、メッセージなどの起動を確かめた |
| 操作 | マウスをタッチとして使う。キーボード、Spotlight |
| GPU | Metal。自作の 3D のアプリが 1170x2532、60 FPS |
| ネットワーク | 外への通信 |
| 音 | 出力だけ |
| 自作のアプリ | 暗号化されていない `.ipa` を入れられる |

### Metal の 3D の速さ

自作の YdkSpin (`tools/ios/spin`) で、2026-12-28 に測った値です。ホストの GPU は Radeon RX 9070 XT で、60 FPS は画面の上限です。GPU の
時間は、iOS のアプリから見えた値です。

| 立方体 | 三角形 | FPS | GPU の時間 |
|---:|---:|---:|---:|
| 2,000 個 | 101,760 | 60.0 | 0.32 ms |
| 30,000 個 | 773,760 | 60.0 | 1.19 ms |

## 仕組み

- カーネルは macOS 26 の XNU (x86_64) のままで、iOS のカーネルは使いません。iOS のプログラム (arm64e) は、macOS 27 と同じ
  変換器 (インタプリタと JIT) で動かします
- iOS 向けの変更は、起動引数 `ydk_ios=1` の時だけ働きます。カーネルの中では `ydk_ios_on()` で見分けます
- iOS 用にビルドしたものは `build\ub-ios` に置き、macOS 用と混ぜません

| 場所 | 中身 |
|---|---|
| `src/xnu-arch/devtree.c` | iPhone としてのデバイスツリー |
| `src/xnu-arch/macf_ydk.c` | AMFI と Sandbox の代役 |
| `src/xnu-arch/hostfs_ydk.c` | 起動の時に Data に置く初めの設定と、止めておくデーモンの一覧 |
| `src/kexts/ydkhid` | マルチタッチとキーボード |
| `src/kexts/ydkaudio2` | 音の出力 |
| `src/a64/tbfix.h` | 共有キャッシュに決め打ちされた時計の周波数などの直し |
| `tools/ios`、`tools/guest/ydkinstall` | 自作のアプリと、`.ipa` を入れる仕組み |
| `exp/ios` | ディスクの作成、起動、調べもののスクリプト |

### 本物の iPhone と違う所

- 署名と Sandbox の確かめの多くは、代役が「よい」と答えます
- アクティベーションと初めの設定は、済んだことにして始めます。Apple のサーバーでのアクティベーションはしていません
- `installd` にだけ、ad-hoc の署名を許す開発用の設定を見せています。自作の `.ipa` を入れるためです
- ECID と端末の ID は、決まった作り物の値です。シリアル番号は、`download\smbios.txt` があればその値を使います
- `bluetoothd`、`locationd`、`cameracaptured` など、装置が無くて落ち続けるデーモンを止めています
- Secure Enclave が無いので、Apple Account のサインインと App Store のダウンロードはできません

## 用意するもの

macOS 27 の ARM64 が動く環境 ([docs/build.md のビルド](../docs/build.md#ビルド)の 6 まで) に、次のものを足します。`<iOS>` は、iOS のイメージを
置くフォルダです。SSD に置いてください。HDD では、起動が時間切れになることがあります。

| 置くもの | 中身 |
|---|---|
| `<iOS>\os.dmg`、`cryptex-os.dmg`、`cryptex-app.dmg` | iPhone の IPSW から取り出して復号したディスクのイメージ |
| `<iOS>\*.root_hash`、`*.trustcache`、`BuildManifest.plist` | 同じ IPSW の中の付属のファイル。名前は `mkdisk.ps1` にある |
| `<iOS>\arm64\` | `cryptex-os.dmg` の中の共有キャッシュ (`dyld_shared_cache_arm64e*`) と `dyld` |

IPSW は配りません。自分で Apple から手に入れてください。

## 作り方

通しで作るスクリプトはまだありません。リポジトリの直下で、次の順に動かします。

```powershell
# 1. カーネルと kext (WSL)。ydkd-xnu.exe、ydkproc.exe、a64aot.exe は tools\build.ps1 で作り、build\ub-ios に写す
wsl -d yadokari-xnu-build -u root -- bash exp/ios/build-ios-xnu.sh

# 2. Metal の bundle を iOS 向けに直して置く
python -I exp\ios\patch-reims-ios.py build\play-a64\arm64\reims-graphics.bundle <iOS>\arm64\reims-graphics.bundle

# 3. ディスク (target.img) を作る。Recovery を起こして作業する
pwsh -File exp\ios\mkdisk.ps1 -IpswDir <iOS>
pwsh -File exp\ios\sync-cryptex.ps1 -IpswDir <iOS>

# 4. 付属のアプリを入れる (初めの 1 回だけ)
pwsh -File exp\ios\restage-apps.ps1 -IpswDir <iOS>
pwsh -File exp\ios\boot-ios.ps1 -Dir <iOS> -ExtraBootArgs ydk_ios_migrate=1

# 5. 共有キャッシュを先に変換する (省ける。約 10 GB)
$env:YDK_A64_LOOP_PROMO = '1'
build\ub-ios\a64aot.exe --root <iOS>\aot build-dmap <iOS>\arm64 /
build\ub-ios\a64aot.exe --root <iOS>\aot build-bin-dmap <iOS>\arm64\dyld
```

**4 は、アプリを入れた後のディスクで繰り返さないでください。** 入っているアプリが消えます。`ydkproc.exe` の変換器を変えたら、
5 をやり直します。

## 起動と操作

```powershell
pwsh -File exp\ios\boot-ios.ps1 -Dir <iOS> -WithAudio
```

`-Dir` を省くと、環境変数 `YDK_IOS_DIR`、`download\ios-dir.txt` (フォルダを 1 行で書く) の順に見ます。`-NoNet` で外との通信を
切ります。時間が来ると自動で終わるので、長く使う時は `-Watchdog <秒>` を付けます。

| 操作 | 窓での操作 | `input.txt` に書く形 |
|---|---|---|
| ホーム | F1 | `d3b;u3b` |
| 電源 | F2 | `d3c;u3c` |
| Spotlight | Cmd+Space | `de05b;d39;u39;ue05b` |
| タップ | クリック | `m<x>,<y>;c` |
| スワイプ | ドラッグ | `D<x1>,<y1>,<x2>,<y2>,<ミリ秒>` |
| 文字 | キーボード | `t<文字列>` |
| システム終了 | 窓を閉じて「はい」 | `S` |

システム終了には、先に `tools\ios\build.ps1` で作っておくゲスト側のプログラム (`ydkinstalld`) が要ります。`boot-ios.ps1` が
`<iOS>\arm64\ydk-ipa` に写します。終わらない時は、もう一度窓を閉じると強制終了を選べます。

記録は `build\logs\ios-<日時>\` に出ます。同じフォルダの `input.txt` に上の形で書き足すと、スクリプトからも操作できます。

## アプリを入れる

```powershell
pwsh -File tools\ios\build.ps1                               # 自作のアプリを build\ub-ios\ipa に作る
pwsh -File exp\ios\install-ipa.ps1 <アプリ.ipa> -Dir <iOS>
```

エクスプローラーで `exp\ios\install-ipa.cmd` に `.ipa` を落としても入ります。iOS が動いていなければ、次の起動で入ります。

| アプリ | 中身 |
|---|---|
| YdkSpin | Metal の 3D。なぞると回り、タップで立方体の数が変わる |
| YdkTerm | ターミナル。x86_64 の BusyBox を動かす。`su` で root になれる |
| YdkHello | ボタンだけの確かめ用 |

- 受けるのは、暗号化されていない arm64 の `.ipa` だけです。FairPlay で暗号化されたものは断ります (`SC_Info` は再署名の時に外します)
- ad-hoc の署名を付け直して入れます。権限は、ふつうのアプリに要るものだけを残します
- 開いているアプリを入れ直す時は、ホームに戻すまで待たされます

## 残っている仕事

### 作りやすくする

- [ ] IPSW の取り出しからディスクの作成までを通しで行うスクリプトと、ランチャーへの組み込み
- [ ] `hostfs_ydk.c` に決め打ちした Data のコンテナの UUID を、起動の時に探す形にする。今は、作り直したディスクで合うか分からない
- [ ] 27.3.1 と `iPhone17,1` のほかでの確かめ
- [ ] 調べもの用の起動引数 (`ydk_hidtap=2`) と記録を、既定から外す

### 不具合

- [ ] メッセージをタップすると、設定が開くことがある
- [ ] 起動のアニメーションの途中で、画面の一部が黒いまま止まって見えることがある
- [ ] SpringBoard と `logd` が、まれに signal 11 で落ちる (SpringBoard は直しを入れたが、効いた所をまだ見ていない)
- [ ] 付属のアプリのうち 6 個 (Apple TV、Apple Vision Pro、ヘルスケア、Image Playground、リマインダー、Siri) が入らない
- [ ] `AppleKeyStore` の同じ記録が、1 回の起動で数千行出る

### まだ確かめていないこと

- [ ] 起動中の窓に落とした `.ipa` が、最後まで入ること
- [ ] 途中の画面の保存で窓が止まる不具合の直し (`hostfb.c`) が、iOS の起動でも効くこと
- [ ] 長い音の再生と、音量の操作

### 未対応

- [ ] マイク
- [ ] Bluetooth、カメラ、位置情報
