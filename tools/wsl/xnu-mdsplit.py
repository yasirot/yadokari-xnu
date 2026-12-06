#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""XNU のリンクの一覧を、機種依存 (x86) のソースから来たオブジェクトと、それ以外に分ける。

compile_commands.json (XNU の make が各コンポーネントに書き出す) で、オブジェクトとソースを突き合わせる。
機種依存とみなすディレクトリは MD_DIRS。一覧に載っているのにソースの分からないオブジェクトは「不明」として出す。

使い方: xnu-mdsplit.py OBJ のディレクトリ (RELEASE_X86_64) リンクの一覧 出力の前置き
  → <前置き>.mi.filelist、<前置き>.md.filelist、<前置き>.md.txt (機種依存のオブジェクトとソース)
"""
import json
import re
import os
import sys

MD_DIRS = ("osfmk/i386/", "osfmk/x86_64/", "pexpert/i386/", "bsd/dev/i386/", "bsd/dev/x86_64/",
           "libkern/x86_64/", "libsa/i386/", "san/memory/kasan-x86_64", "iokit/Kernel/i386/",
           "osfmk/kperf/x86_64/", "osfmk/kdp/ml/i386/", "osfmk/kdp/ml/x86_64/", "osfmk/corpses/x86_64/")


def main():
    objdir, filelist, prefix = sys.argv[1:4]
    src_of = {}
    for root, _dirs, files in os.walk(objdir):
        for f in files:
            if f.endswith((".o.json", ".cpo.json")):
                # 各 .o.json は compile_commands.json に連結するための断片で、末尾にカンマが付く
                try:
                    with open(os.path.join(root, f)) as fh:
                        text = fh.read()
                except OSError:
                    continue
                try:
                    e = json.loads(text.strip().rstrip(","))
                except ValueError:
                    # C++ の断片は -D の値の引用符で JSON として読めないことがある。ソースのパスだけを拾う
                    m = re.search(r'"file":\s*"([^"]+)"', text)
                    if not m:
                        continue
                    e = {"file": m.group(1)}
                if isinstance(e, list):
                    e = e[0] if e else {}
                obj = os.path.join(root, f[:-5])
                src = e.get("file", "")
                src_of[os.path.normpath(obj)] = src
    objs = [l.strip() for l in open(filelist) if l.strip()]
    mi, md, unknown = [], [], []
    for o in objs:
        src = src_of.get(os.path.normpath(o))
        if src is None:
            unknown.append(o)
            mi.append(o)
            continue
        rel = src.split("/xnu/", 1)[-1]
        (md if rel.startswith(MD_DIRS) else mi).append(o)
        if rel.startswith(MD_DIRS):
            md[-1] = o
            md_src.append(f"{o}\t{rel}")
    with open(prefix + ".mi.filelist", "w") as f:
        f.write("\n".join(mi) + "\n")
    with open(prefix + ".md.filelist", "w") as f:
        f.write("\n".join(md) + "\n")
    with open(prefix + ".md.txt", "w") as f:
        f.write("\n".join(md_src) + "\n")
    print(f"オブジェクト {len(objs)}: 機種依存 {len(md)}、それ以外 {len(mi)} (うちソース不明 {len(unknown)})")
    for u in unknown[:10]:
        print("  ソース不明:", u)


md_src = []
if __name__ == "__main__":
    main()
