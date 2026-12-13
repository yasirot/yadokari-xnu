# e20: page fault をどこで受けると何 µs か (Windows だけ)

shared library のページを XNU を通さずに解く案 (internal/todo/decisions-2026-12-04.md の「guestram」の続き) の床を測る。
ゲストは使わない。中身は pagefile 裏の SEC_COMMIT の section (64MB、全ページ resident にしてから測る)。

    $env:PATH = "G:\MSYS2\clang64\bin;" + $env:PATH
    clang -O2 -o build\faultbench.exe exp\e20-fault-path\faultbench.c
    build\faultbench.exe debug|veh|premap|bulk

## 結果 (2026-12-11、この PC、ほかの負荷なし、2 回ずつ)

| 形 | 1 回あたり |
|---|---|
| debug: 別の process (debugger) が debug event を受けて 4KB を split + map して DBG_CONTINUE | 10.9〜13.0 µs (debugger の中の split + map は 3.0 µs) |
| veh: その process の中の VEH が受けて自分で 4KB を split + map | 3.6 µs |
| premap: 1 本の view (32MB) を先に map、中のページに初めて触る (Windows の soft fault) | 0.70 µs / page (map は 1 本 15 µs。2 回目の触りは 0.005 µs) |
| bulk: 止めた別の process に view を split + map | 1 本 4.6〜5.1 µs (4KB、64KB、2MB で同じ) |

比べる相手 (今のゲスト): 読みの page fault は quit-run で 1 回 17〜35 µs、iPad の起動の最中 (混んでいる時) は平均約 70 µs、
130 µs の時もある。

## 読み方

- XNU を通さない debugger の fast path は、空いている時で今の約半分、混んでいる時は 5〜10 分の 1 の見込み。混んでいる時の差は、
  ゲストの vCPU の取り合いと XNU の lock が無くなる分 (この試しには入っていない)
- VEH は 3.6 µs と速いが、Windows は例外の記録を faulting thread の stack (rsp の下) に積むので、macOS の ABI の red zone
  (rsp の下 128 バイト) を壊す (internal/design の redzone-veh.md、perf-3.md の 10)。page fault を VEH で受けるには、この問題を
  解く必要がある
- 一番速いのは「page fault を起こさせない」形: view を先に map しておけば、中のページは Windows の soft fault (0.7 µs) で済む。
  view 1 本の map は大きさに依らず約 5 µs
