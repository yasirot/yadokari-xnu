#!/usr/bin/env python3
# patches/xnu の番号付きのパッチを、手を入れていないタグのツリー ($YX/src/<タグ>) から diff -u で作る共通の処理。
# 各パッチのスクリプト (00NN.py) が HEADER と EDITS を渡す。WSL の中で動かす。
#
# EDITS: {"ツリーの中のパス": [(置き換え元, 置き換え先[, 当たる数]), ...]}。置き換え元はちょうど 1 か所 (か書いた数) に当たること
# (当たらなければ止める。XNU の版が変わったときに気づくため)。同じファイルの置き換えは順に当てる。
import os, subprocess, sys, tempfile

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
TAG = open(os.path.join(REPO, "XNU_TAG")).read().strip()
SRC = os.path.join(os.environ.get("YX", "/root/yx"), "src", TAG)


def make_patch(name, header, edits):
    out = os.path.join(REPO, "patches/xnu", name)
    tmp = tempfile.mkdtemp()
    diffs = []
    for rel, reps in edits.items():
        orig = open(os.path.join(SRC, rel), encoding="utf-8").read()
        s = orig
        for rep in reps:
            # (置き換え元, 置き換え先) か (置き換え元, 置き換え先, 当たる数)。数を書くのは、同じ形が複数ある所
            # (32 ビット版と 64 ビット版の関数など) をまとめて変えるときだけ
            old, new = rep[0], rep[1]
            want = rep[2] if len(rep) > 2 else 1
            n = s.count(old)
            if n != want:
                sys.exit(f"{rel}: 置き換え元が {n} か所 (期待 {want}): {old[:70]!r}")
            s = s.replace(old, new)
        a = os.path.join(tmp, "a", rel)
        b = os.path.join(tmp, "b", rel)
        for p, t in ((a, orig), (b, s)):
            os.makedirs(os.path.dirname(p), exist_ok=True)
            open(p, "w", encoding="utf-8", newline="").write(t)
        r = subprocess.run(["diff", "-u", "--label", "a/" + rel, "--label", "b/" + rel, a, b],
                           capture_output=True, text=True)
        diffs.append(r.stdout)
    # APSL 2.0 のライセンス表示 (tools/patch-notice.py): 前の表示を引き継ぎ、diff が変わったら終わりの日を今日にする
    sys.path.insert(0, os.path.join(REPO, "tools"))
    import importlib
    pn = importlib.import_module("patch-notice")
    old = open(out, encoding="utf-8").read() if os.path.exists(out) else None
    body = "".join(diffs)
    if not header.endswith("\n\n"):
        header = header.rstrip("\n") + "\n\n"
    open(out, "w", encoding="utf-8", newline="\n").write(header + pn.notice_for(TAG, old, body) + body)
    print(f"書いた: {out} (ファイル {len(diffs)} 個)")
