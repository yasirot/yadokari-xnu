# XNU へのパッチ

XNU 本体（arch 層の外）を変えるものだけを、番号を付けてここに置く（yadokari の patches/lkl と同じ扱い）。
tools/wsl/xnu-tree.sh が、XNU_TAG のタグに番号の順で当てる。

どのパッチも、なぜ arch 層の中で済ませられないかを冒頭に書く。

## ライセンス (APSL 2.0)

ここのパッチは Apple の XNU の Modifications なので、Apple Public Source License 2.0 (リポジトリの直下の
LICENSES/APSL-2.0.txt) で配る。MIT ではない。

APSL 2.0 の 2.2 (b) は、変えたファイルに Exhibit A の文と、変えたこと、変えた日をはっきり書くことを求める。そのため
各パッチの説明の後 (最初の diff の前) に、`SPDX-License-Identifier: APSL-2.0`、`Date of change:`、Exhibit A の文を置く。
`patch -p1` は最初の diff より前を読み飛ばすので、当たり方は変わらない。

- 新しいパッチを足したら `python3 tools/patch-notice.py` でライセンス表示を入れる (今日の日付)
- 手でパッチを直したら `python3 tools/patch-notice.py --touch NNNN` で「変えた日」の終わりを今日にする
- tools/wsl/patchgen で作り直すパッチは、patchgen が前のライセンス表示を引き継ぎ、中身が変われば終わりの日を今日にする
- xnu-tree.sh は、ライセンス表示の無いパッチがあれば最後に知らせる (`tools/patch-notice.py --check`)

注意: tools/wsl/patchgen/0013.py は今のパッチ 0013 より古い (0013 は後から手で直した)。0013.py で作り直すと
直す前の中身に戻る。
