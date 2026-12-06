yadokari-xnu で遊ぶための一式
================================

XNU (macOS のカーネル) を Windows のユーザーモードで動かしています。起動:

    powershell -ExecutionPolicy Bypass -File play.ps1

ログインのシェルは busybox の ash です (/bin のコマンドは busybox)。本物の macOS のコマンドは /apple にあります。
本物の dyld と共有キャッシュ (libSystem など) で動きます:

    /apple/zsh                      (macOS の zsh 5.9。exit で busybox に戻る)
    /apple/bash                     (bash 3.2)
    /apple/sh -c 'echo $0'          (Apple の /bin/sh。/private/var/select/sh の指す bash を起動する)
    /apple/ls -la /apple
    /apple/ps -ax
    /apple/sysctl kern.ostype kern.osrelease hw.ncpu
    /apple/sw_vers
    /apple/plutil -help             (Foundation を使うコマンド)
    /apple/echo hello | /apple/awk '{print toupper($0)}'
    /apple/vm_stat

    /apple/kextls                   (自前の道具。読み込まれている kext を kextstat と同じ形で並べる)

/apple の中で PATH を通すなら: export PATH=/apple:$PATH

終わるには、busybox のシェルで exit (XNU が panic で止まって戻るのが正常)。

launchd で起動する (macOS と同じ起動の仕方):

    powershell -ExecutionPolicy Bypass -File play.ps1 -Launchd

Apple の launchd が pid 1 で動き、起動の作業 (mount、FIPS の自己試験、tzinit など) を済ませてから、LaunchDaemon
(launchd\com.yadokari.console.plist) としてコンソールに Apple の zsh を起こします。ps -ax で launchd と zsh が見えます。
zsh を exit すると launchd が起こし直します。止めるには ydkd-xnu のウィンドウを閉じる (Ctrl-C) か、kill -9 1。
- 読み込まれている kext: /usr/local/bin/kextls (自前の道具。本物の Mac の kextstat と同じ並び)。今は KPI の仮の kext
  (com.apple.kpi.bsd など 9 個。xnu-kexts\System.kext) が並ぶ。本物の kextstat (kmutil) は起動するが、ディスクの
  kernel collection (.kc) が無いので一覧が空になる
macOS 26 の Recovery を GUI で起動する (macOS 復旧の画面):

    powershell -ExecutionPolicy Bypass -File play.ps1 -RecoveryGui

ウィンドウが開き、言語の一覧を選ぶと「macOS 復旧」(復旧アシスタント) の画面が出ます。ディスクユーティリティが動きます。
選んだ言語は NVRAM (download\work\nvram.bin) に残り、次からは一覧を出さずに macOS 復旧へ進みます (本物の Mac と同じ)。
-Lang ja:0 (NVRAM の prev-lang:kbd を上書き) で、初めから言語を決めておくこともできます。
ターミナルも動きます。キーボードとマウスはウィンドウから入ります。ウィンドウを閉じると最小化します (止めるのは
コンソールで Ctrl-C)。
- -VerboseBoot で起動の文字を画面に出す (-v)。-Cpus、-Mem、-Fb 1600x1000 などで変えられる
- ネットワーク: Recovery の起動 (-RecoveryGui、-Recovery、-RecoveryMulti) では en0 (内蔵の Ethernet の形) が出て、
  DHCP で 10.0.2.15 をもらう。外へはホストの Windows の普通の通信として出る (QEMU と同じ libslirp のユーザーモードの
  NAT。管理者の権限もドライバーも要らない)。DNS は 10.0.2.3 がホストの DNS に中継する。ping は通らない (ICMP は
  使わない)。ゲストからホストの 127.0.0.1 には届かない。外から中へ (サーバー) は無い。使わないなら -NoNet
  - 要るもの: このフォルダーの libslirp-0.dll などの DLL (tools/mkplay.sh が写す。ライセンスは licenses\)、
    リポジトリの download\work\kdk26-net (KDK の IONetworkingFamily。tools/mkwork.sh が作る)
  - Recovery 自身が起動の後に Apple のサーバー (time.apple.com など) と話す (本物の Mac と同じ)。play.log に
    DHCP、DNS の問い合わせの名前、TCP の接続の始まりが出る (環境変数 YDK_NET_LOG=0 で出さない、1 ですべて)
- NVRAM: リポジトリの download\work\nvram.bin に残る (本物の Mac と同じく、選んだ言語などが次の起動にも残る)。
  初めての起動では言語の一覧が出るまで 1 分ほど待つ (NVRAM が空の Mac と同じ)。消すと NVRAM を消した Mac と同じになる
- 書き換えの表に無いプログラム (インストールで入るものなど) は、初めて動く時に download\work\rtpatch に写して調べる
- 共有キャッシュのビュー: 共有キャッシュのコード (__TEXT と __LINKEDIT) を、書き換え済みの写し (download\work\shadow、
  約 0.9 GB。初めての起動で 10 秒ほどかけて作る) から各プロセスに大きなビューで置く。「macOS 復旧」の窓まで約 45 秒 →
  約 30 秒。使わないなら PowerShell で $env:YDK_DSCVIEW='0' にしてから起動する
- ウィンドウを最小化しても遅くならない (Windows の省電力の絞り (EcoQoS) を外している。前は最小化すると 2 倍ほど遅かった)
- Safari (Web ブラウザ、macOS 復旧の「Web ブラウザ」): 利用者の報告では動く (2026-11-30。どこまで動くかの詳しいことは未確認)
- Apple の kext の取り出し (download\work の hid26、kdk26-kc、kdk26-apfs) とディスクのイメージはリポジトリのものを使う
  (tools/mkwork.sh で作る)

2 つ目のディスク (macOS を入れる先):

Recovery の起動 (-RecoveryGui、-Recovery、-RecoveryMulti) には、読み書きできる 2 つ目のディスクを付けます。既定は
リポジトリの download\work\target.img で、無ければ 80 GB の疎なファイル (書いた分だけホストのディスクを使う) で
作ります。ゲストでは /dev/disk1 (「yadokari Virtual Disk Media」、内蔵の SSD) に見えます。
- 初めは空なので消去する。ターミナル (メニューの「ユーティリティ」→「ターミナル」、または Shift-Command-T) で:

      diskutil eraseDisk APFS Target GPT disk1

  ディスクユーティリティ (「表示」→「すべてのデバイスを表示」で「yadokari Virtual Disk Media」を選び「消去」) でもよい。
  (以前は fskitd が disk1 を開いたまま放さず、先に killall fskitd が要った。今は要らない)
- 次の起動からは自動でマウントされる (/Volumes/<名前>)
- 別のファイルにする: -TargetDisk <ファイル>、大きさ: -TargetSizeGB <GB> (作る時だけ)、付けない: -NoTargetDisk
- 消して作り直すには、ydkd-xnu を止めてから target.img を消す
- 書いている途中で ydkd-xnu を止める (Ctrl-C) と、本物の Mac の電源を抜いたのと同じ。APFS は直前の区切りまで
  戻るが、止める前にターミナルで sync するか diskutil unmountDisk disk1 (ディスクユーティリティなら取り出し) が安全
- 終わるにはターミナルで shutdown -h now (またはメニューの「システム終了」)。ファイルシステムを書き出してから
  ydkd-xnu が終了コード 11 で終わる。shutdown -r now (「再起動」) は終了コード 12 で終わり、play.ps1 が起動し直す
  (前の記録は play.prev.log。起動してすぐの再起動が 3 回続くか、10 回を超えたら止める)

macOS 26 の Recovery (BaseSystem) をディスクのイメージから起動する (single-user のシェル):

    powershell -ExecutionPolicy Bypass -File play.ps1 -Recovery

Recovery 自身の launchd、dyld、共有キャッシュ (ディスクのイメージの HFS+ の上) で動き、-sh-3.2# が出ます。
sw_vers、ls / などが使えます。イメージはリポジトリの download\work (basesystem26.img と bs26) を使います
(別の所なら tools/mkrecovery.sh で作って -RecoveryDir で指す)。-RecoveryMulti は通常の起動を画面なしで (調べるため)。
初めての起動では書き換えの表を作るのに数分かかり、起動そのものも 1 分ほどかかります。

- mac_data (Mac から写したもの) を丸ごとルートに重ねます。リポジトリの mac_data が要ります
- 「denied lookup … Sandbox restriction」は、まだ動いていないサービス (notification_center など) を探して出るもので、
  今は気にしなくてよいです

- 共有キャッシュ (4.7 GB) はこのフォルダーに入れていません。play.ps1 は、このフォルダーの横かリポジトリの mac_data を
  探します。別の場所にあれば: play.ps1 -HostDir <dyld_shared_cache_x86_64h のあるディレクトリ>
- 初めての起動では、共有キャッシュの syscall と %gs の命令を調べるのに十数秒かかります (結果をキャッシュの横に置き、
  次から速い)
- 既定はデバッガーの口 (YDK_TRAP=debug)。ページフォルトなどの例外が数十 µs と遅めです。-Veh は速いが Apple の
  コマンドは動きません (スタックの下の例外を Windows が渡せない)
- まだの所: whoami の名前、Apple のコマンドの細かいエラー、vi の画面、df / free
- 記録: play.log (ydkd-xnu 自身の記録)

SMC (入れた macOS の起動、-SmcKeyFile <ファイル>):

Intel の Mac の SMC (System Management Controller) を真似ます (QEMU の isa-applesmc、FakeSMC と同じ考え方)。
本物の AppleSMC.kext と DSMOS (Dont Steal Mac OS X.kext。どちらも KDK のもの、download\work\kdk26-smc) がそのまま
動き、loginwindow などの暗号化されたプログラムが開けるようになります。鍵の値はこの一式には入っていません。使う人が
自分で用意したファイルを -SmcKeyFile で渡します。ydkd-xnu はファイルを読むだけで、記録には鍵の名前しか出しません
(DSMOS は値が違うと、読んだ値を自分の記録に出します)。
- ファイルの形 (UTF-8 の文、1 行に 1 つ): <鍵>[/<型>] <値>
  鍵と型は 4 文字まで (足りない分は後ろを空白で埋める)。値は 16 進の数字 (空白を挟んでよい) か "..." で囲んだ文字。
  1〜32 バイト。"# " で始まる行は注釈。DSMOS が読むのは OSK0 と OSK1 (どちらも 32 バイト、型 ch8*)
- 鍵が読めないと DSMOS は起動の途中で panic します (「DSMOS: SMC read error K0」)
