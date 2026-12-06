# 調べの道具 (2026-12-01 の夜通しの作業の残り)

夜通しの作業で、担当たちが R: の作業用のフォルダーに作った道具を写したもの。R: は消えることがあるので、ここに残す。
どれも書き捨ての試しの道具で、引数や置き場所の決め打ちが残っている。使う前に頭を読むこと。

| ファイル | 中身 |
|---|---|
| drive.py | play.ps1 -RecoveryGui を起こし、YDK_INPUT_FILE で入力を送り、画面の写しと target.img の大きさ (guard.tsv) を記録する (段 4 の CP2 で使った) |
| dloop.py | 短い起動を何回も回して、止まり (「!BSD」など) を数える (止まり D の確かめ) |
| dumpreq.py | 動いているゲストの ydk_dump_request を外から 1 にして、止めずにカーネルのスレッドの一覧を出させる |
| remotecall.py | 動いている ydkd-xnu に CreateRemoteThread で uproc_dump / uproc_perf_dump を呼ばせる (読むだけ) |
| kickall.py | 各 CPU の kick を 1 にして、寝ている CPU を起こす |
| sample.py | CPU のスレッドを一瞬ずつ止めて rip を見本取りする |
| chainsym.py | 呼び出しの鎖の番地を共有キャッシュの記号に引く |
| netpeek.py | play.log のネットの記録を読む |
| kexts.py、kmacho.py、machosym.py | kext の Mach-O を読む (記号、import、番地) |
| dschdr.py、objcopt.py | 共有キャッシュの見出しと objc の最適化の印を読む |
| scan.py、rev.py、probe.py、alloc.py | ポインタの形の棚卸しなどで使った試し |
| send.py | 入力のファイルに `t文字列\n` (Enter つき) を書き足す |
| sparsecopy.py | 疎なファイル (target.img) を、0 の所を飛ばして疎なファイルに写す (写す先は先に fsutil sparse setflag と seteof で作る) |
