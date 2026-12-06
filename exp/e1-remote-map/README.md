# 実験 E1: ほかのプロセスに、セクションの一部を 16KB / 4KB 単位で置く

2026-11-28、この PC（Windows 11 Pro 10.0.26300）で行った。

## 何を確かめたか

yadokari-xnu の pmap は、「物理メモリ」を 1 つのページファイル裏付けのセクションとして ydkd-xnu が持ち、pmap_enter を
`MapViewOfFile3(セクション, ydkproc, 番地, ページの位置, 大きさ, MEM_REPLACE_PLACEHOLDER, 保護)` で行う案になっている
（internal/design/common-base.md）。この案が成り立つかを確かめた。

- offset が 64KB 境界でなくても置けるか（16KB と 4KB）
- 置いた中身が、ydkd 側に置いた同じセクションの中身と同じか
- 同じ物理ページを 2 か所に置くと共有になるか
- `VirtualProtectEx` で、置いたビューを読み取り専用や NOACCESS にできるか（COW の書き込みを例外で知るため）。ビューの一部（4KB）だけを変えられるか
- 外して placeholder に戻し、置き直せるか
- 速さ

## 結果

すべて通った。

| 項目 | 結果 |
|---|---|
| offset 0x4000（64KB 境界でない）の 16KB を置く | 置けた。中身も一致 |
| offset 0x3000 の 4KB を 4KB の placeholder に置く | 置けた。中身も一致 |
| 同じ物理ページを 2 か所に置く | 片方への書き込みが、もう片方と ydkd 側から見えた |
| 16KB のビューを PAGE_READONLY にする | できた |
| 16KB のビューの中の 4KB だけを PAGE_NOACCESS にする | できた。残りは PAGE_READONLY のまま |
| `UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER)` で外して置き直す | できた |
| ほかのプロセスへ 16KB を置いて外す（2 万回の平均） | 1 回 2.99µs |
| 自分のプロセスで同じこと | 1 回 2.00µs |
| 16KB のビューを 1000 個並べる（切り分け + 置く） | 1 個 3.15µs |
| PAGE_EXECUTE_READWRITE のセクションの一部を、子に PAGE_EXECUTE_READ で置き、CreateRemoteThread で実行する | 実行できた（42 を返した） |
| ydkd 側の physmap で命令を書き換え、FlushInstructionCache をしてからもう 1 度実行する | 書き換えた結果が表れた（7 を返した） |

実行できるビューを置くには、セクションを `PAGE_EXECUTE_READWRITE` で作っておく必要がある。

placeholder を置き換える形（`MEM_REPLACE_PLACEHOLDER`）なら、offset も番地もページ（4KB）単位でよい。
ふつうの `MapViewOfFile` は offset を 64KB 境界にしなければならないが、その制約はここでは効かなかった。

## まだ確かめていないこと

- ビューの数が 10 万を超えるような大きなプロセスで、置く・外す・`VirtualQuery` の速さがどう変わるか（VAD の数が増える）
- 連続した物理ページをまとめて 1 つのビューにしたときの速さ（pmap が隣り合うページをまとめられる場合）
- セクションを `SEC_COMMIT` で作ると全体がコミットに数えられる。`SEC_RESERVE` で作り、使う分だけコミットする形で同じことができるか
- ydkproc が閉じ込められている（制限トークン、AppContainer）ときに、ydkd-xnu が `PROCESS_VM_OPERATION` を持つハンドルで同じことができるか

## 動かし方

MSYS2 の MSYS の bash で:

```sh
PATH=/opt/bin:$PATH x86_64-w64-mingw32-gcc -O2 -Wall -o e1.exe e1.c
./e1.exe
```

子のプロセスは e1.exe 自身を `child` で起動したもの（眠るだけ）で、終わりに止める。
