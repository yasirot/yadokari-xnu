# 実験 E6: 自分で確保した小さなスタックの上で、例外と Windows の API が動くか

2026-11-28、この PC（Windows 11 Pro 10.0.26300）で行った。

## 何を確かめたか

XNU は continuation でブロックしたスレッドのスタックを、次のスレッドにそのまま渡す（osfmk/kern/sched_prim.c の
thread_invoke の stack_handoff）。そのため「XNU の CPU 1 つ = Windows のスレッド 1 本」にして、XNU のスタックの切り替えを
同じ Windows のスレッドの中で行う形になる。そのとき Windows の TEB のスタックの範囲（NtTib.StackBase / StackLimit）が、
実際のスタックと食い違う。

VirtualAlloc した 16KB のスタック（下に 64KB の触れない領域）に切り替え、その上で次を試した。

- アクセス違反（VEH が受けて次の命令へ進める）
- int3（同じ）
- WriteFile
- IsBadReadPtr（kernelbase の中で SEH を使う）
- 例外の処理が新しいスタックをどこまで使ったか（0xa5 で埋めておき、変わった深さを測る）

TEB の範囲を書き換えない形（raw）と、新しいスタックに合わせて書き換える形（teb。Windows のファイバーと同じこと）を比べた。

## 結果

| 形 | アクセス違反 | int3 | WriteFile | SEH を使う API | 使ったスタック |
|---|---|---|---|---|---|
| teb | OK | OK | OK | OK | 6456 バイト |
| raw | OK | OK | OK | プロセスごと落ちる | - |

- VEH は、TEB の範囲が食い違っていても届く
- SEH（Windows の API の中で使われる）は TEB の範囲を確かめていて、食い違うとプロセスを落とす。XNU のスタックに切り替える
  ときは、TEB の StackBase / StackLimit も一緒に書き換える
- SEH を使う API を新しいスタックの上で呼ぶと 6.5KB ほど使った。XNU の x86_64 のカーネルのスタックは小さいので、ホストの
  処理（Windows の API）は、Windows のスレッドの元のスタックに戻ってから呼ぶ

## 動かし方

```sh
PATH=/opt/bin:$PATH x86_64-w64-mingw32-gcc -O1 -Wall -o e6.exe e6.c
./e6.exe teb
./e6.exe raw     # プロセスごと落ちる
```
