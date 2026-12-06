# 実験 E15: デバッガーを付けたプロセスを RtlCloneUserProcess で複製できるか

2026-12-04 の夜中、この PC (Core Ultra 7 265K、Windows 11 Pro 10.0.26300、Defender のリアルタイム保護あり) で。
fork_exit を Mac の 1.5 倍 (614 µs) に入れるには、子を 1 回の呼び出しでページが置かれた形で生む複製が要るかもしれない
(internal/todo/yadokari-priv.md の fork、internal/design/perf-3.md の 27)。その関門を、XNU 抜きで確かめた。

    gcc -O2 -Wall -o e15.exe e15.c && e15.exe

親 (デバッガー) が子を DEBUG_ONLY_THIS_PROCESS で起こし、ゲストの RAM と同じ形の区画の 4KB のビュー 300 枚と 64KB の
ビュー 4 枚を子の placeholder に置く。子が RtlCloneUserProcess (RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES) で自分を複製し、
複製 (孫) はビューの中身を読んで確かめて終わる。

## 結果

| 回 | 複製の呼び出し | 孫が終わるまで | 孫が読めたビュー |
|---|---|---|---|
| 0〜9 | 1,654〜8,271 µs | 5 秒で打ち切り (終わらない) | 報告なし |

- 呼び出しは子に戻るが、1 回 1.6〜8.3 ms。今の fork_exit の 1 回全体 (約 2.9 ms) より遅い回もある。Defender の分と見る
  (yadokari-priv.md の「リアルタイム保護があると 1 回 3〜5 ms 増える」と合う)
- 孫は 5 秒待っても終わらず、報告も書かない。試しの後も 10 個とも生きたまま残っていた (手で止めた)。デバッガーに孫の
  知らせ (プロセス作成) は来ない (来たのは子の 1 回だけ)。孫が走り出したかどうか (ビューを読んだか) は見分けていない
- 結論: この PC (Defender あり、デバッガーの口) では、複製で fork を速くする道は使えない。fork_exit の床は今の作りで
  約 2〜2.5 ms (子の先置き、初めの走り、子の syscall とフォルト)。614 µs に入るには、トラップの受け方 (口) を変える必要がある
