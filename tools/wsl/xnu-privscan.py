#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""XNU のオブジェクトを逆アセンブルし、ユーザーモードで使えない命令と %gs の読み書きを数える。

arch 層の仕分け (機種依存のファイルを、そのまま使うか置き換えるか) の材料にする。
- 特権命令: ユーザーモードで実行すると例外になるもの (MSR、CR / DR レジスタ、cli / sti、in / out、hlt、
  lgdt などの記述子表、invlpg、swapgs、sysret / iretq、wbinvd、xsetbv、VMX の命令など)
- %gs: XNU の x86 のカーネルは CPU ごとのデータを %gs で指す。Windows のユーザーモードでは %gs は TEB を指すので、
  そのままでは別の所を読み書きする

使い方: xnu-privscan.py <.md.txt (オブジェクト\tソース)> <.mi.filelist> <出力の .md>
"""
import collections
import os
import re
import subprocess
import sys
import tempfile

OBJDUMP = "/usr/lib/llvm-21/bin/llvm-objdump"
PRIV = re.compile(
    r"\b(rdmsr|wrmsr|mov\w*\s+%?[cd]r\d|mov\w*\s+[^,]*,\s*%?[cd]r\d|cli|sti|hlt|in[bwl]?|out[bwl]?|ins[bwl]|outs[bwl]|"
    r"lgdt|lidt|lldt|ltr|sgdt|sidt|sldt|str|invlpg|invpcid|swapgs|sysret\w*|iret\w*|wbinvd|invd|xsetbv|clts|lmsw|"
    r"vmxon|vmxoff|vmclear|vmptrld|vmlaunch|vmresume|vmread|vmwrite|vmcall|rdpmc|monitor|mwait|stac|clac|wrfsbase|wrgsbase)\b")
GS = re.compile(r"%gs:")


CLANG = "/usr/lib/llvm-21/bin/clang"


def native(obj):
    """XNU の C のオブジェクトは LTO 用の LLVM のビットコード。逆アセンブルできるよう機械語に直した一時ファイルを返す"""
    with open(obj, "rb") as f:
        head = f.read(4)
    if head not in (b"\xde\xc0\x17\x0b", b"BC\xc0\xde"):
        return obj, None
    tmp = tempfile.NamedTemporaryFile(suffix=".o", delete=False)
    tmp.close()
    r = subprocess.run([CLANG, "-target", "x86_64-apple-darwin", "-Wno-override-module", "-O2", "-c", "-x", "ir",
                        obj, "-o", tmp.name], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"機械語に直せない: {obj}: {r.stderr[:300]}")
    return tmp.name, tmp.name


def scan(obj):
    path, tmp = native(obj)
    r = subprocess.run([OBJDUMP, "-d", "--no-show-raw-insn", path], capture_output=True, text=True)
    if tmp and os.path.exists(tmp):
        os.unlink(tmp)
    priv = collections.Counter()
    gs = 0
    for line in r.stdout.splitlines():
        if "\t" not in line:
            continue
        insn = line.split("\t", 1)[1].strip()
        m = PRIV.match(insn)
        if m:
            priv[m.group(1).split()[0]] += 1
        if GS.search(insn):
            gs += 1
    return priv, gs


def main():
    md_txt, mi_list, out = sys.argv[1:4]
    rows = []
    for line in open(md_txt):
        if "\t" not in line:
            continue
        obj, src = line.rstrip("\n").split("\t", 1)
        priv, gs = scan(obj)
        rows.append((src, sum(priv.values()), gs, priv))
    mi_gs = collections.Counter()
    mi_priv = collections.Counter()
    for obj in (l.strip() for l in open(mi_list) if l.strip()):
        priv, gs = scan(obj)
        if gs:
            mi_gs[obj.rsplit("/", 1)[-1]] = gs
        if priv:
            mi_priv[obj.rsplit("/", 1)[-1]] = sum(priv.values())
    with open(out, "w") as f:
        clean = [r for r in rows if r[1] == 0 and r[2] == 0]
        f.write(f"機種依存のオブジェクト {len(rows)} 個のうち、特権命令も %gs も無いもの {len(clean)} 個、"
                f"特権命令があるもの {sum(1 for r in rows if r[1])} 個、%gs だけがあるもの {sum(1 for r in rows if not r[1] and r[2])} 個。\n\n")
        f.write("| ソース | 特権命令 | %gs | 特権命令の内訳 |\n|---|---|---|---|\n")
        for src, np_, gs, priv in sorted(rows, key=lambda r: (-r[1], -r[2], r[0])):
            detail = ", ".join(f"{k} {v}" for k, v in priv.most_common(6))
            f.write(f"| {src} | {np_} | {gs} | {detail} |\n")
        f.write(f"\n機種に依らないオブジェクトで %gs を使うもの: {len(mi_gs)} 個、合わせて {sum(mi_gs.values())} か所。"
                f"特権命令を含むもの: {len(mi_priv)} 個。\n\n")
        f.write("%gs の多いもの (上位 20): " + ", ".join(f"{k} {v}" for k, v in mi_gs.most_common(20)) + "\n\n")
        if mi_priv:
            f.write("特権命令を含む機種に依らないオブジェクト: " + ", ".join(f"{k} {v}" for k, v in mi_priv.most_common()) + "\n")
    print(f"書いた: {out}")


if __name__ == "__main__":
    main()
