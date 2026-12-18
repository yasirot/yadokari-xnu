#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# reims の画面の本体 (ydkfb.cpp) のための、IOMobileFramebuffer の仮の宣言を作る (非公開の見出しの代わり)。
#   python3 -I tests/a64/kext/fbgen.py <IOMobileGraphicsFamily の実行ファイル> <IOMobileGraphicsFamily-DCP の実行ファイル> <出力のディレクトリ>
# family の __ZTV19IOMobileFramebuffer の枠の数に合わせて仮の仮想関数を並べ、純粋仮想の枠は ydk_p<番号> にする (ydkfb.cpp が全部
# 実装する)。各枠の意味は DCP の IOMobileFramebufferAP の同じ枠の名前で、ydk_fb_names.h に出す (記録に使う)。大きさは 0x90 (MetaClass)。
# 上書きしない枠は tools/a64kext.py が親の本物の関数に付け替える
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(here, "..", "..", "..", "tools"))
import a64kext  # noqa: E402


def vtable(path, sym):
    b = open(path, "rb").read()
    img = a64kext.from_kext_bundle(b)
    fixat = {f[0]: f for f in img.fix}
    symat = {}
    for o, n in img.syms:
        if o not in symat or (n.startswith("__Z") and not symat[o].startswith("__Z")):
            symat[o] = n
    offs = sorted(symat)
    off = [o for o, n in img.syms if n == sym][0]
    end = offs[offs.index(off) + 1]
    out, p = [], off + 16
    while p < end and p in fixat:
        f = fixat[p]
        out.append(symat.get(f[3], "?") if f[1] == 0 else img.imports[f[2]])
        p += 8
    return out


fam, dcp, outdir = sys.argv[1:4]
fb = vtable(fam, "__ZTV19IOMobileFramebuffer")
ap = vtable(dcp, "__ZTV21IOMobileFramebufferAP")
nios = 272  # arm64 の IOService の枠の数
pure = [k for k, n in enumerate(fb) if n == "___cxa_pure_virtual"]
dem = subprocess.run(["/usr/lib/llvm-21/bin/llvm-cxxfilt", "-_"], input="\n".join(ap[k] if k < len(ap) else "?" for k in pure),
                     capture_output=True, text=True).stdout.split("\n")
h = ["/* tests/a64/kext/fbgen.py が作る。IOMobileFramebuffer の仮の宣言 (枠の数 %d、純粋仮想 %d)。上書きしない枠は a64kext.py が"
     " 親の本物の関数に付け替える */" % (len(fb), len(pure)),
     "#pragma once", "#include <IOKit/IOService.h>", "",
     "class IOMobileFramebuffer : public IOService {", "\tOSDeclareAbstractStructors(IOMobileFramebuffer);", "", "public:"]
for k in range(nios, len(fb)):
    if k in pure:
        h.append("\tvirtual uint64_t ydk_p%d(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) = 0;" % k)
    else:
        h.append("\tvirtual void ydk_v%d();" % k)
h += ["", "protected:", "\tuint8_t ydk_mfb_fields[0x90 - 0x88];", "};", ""]
open(os.path.join(outdir, "mfb_base.h"), "w").write("\n".join(h))
n = ["/* tests/a64/kext/fbgen.py が作る。純粋仮想の枠の番号と、DCP の IOMobileFramebufferAP での名前 */", "#pragma once",
     "#define YDK_FB_PURE(X) \\"]
n += ["\tX(%d) \\" % k for k in pure]
n += ["", "static const struct { int slot; const char *name; } ydk_fb_names[] = {"]
n += ['\t{%d, "%s"},' % (k, d.replace('"', "'")) for k, d in zip(pure, dem)]
n += ["};", ""]
open(os.path.join(outdir, "ydk_fb_names.h"), "w").write("\n".join(n))
print("fbgen: IOMobileFramebuffer %d 枠、純粋仮想 %d" % (len(fb), len(pure)))
