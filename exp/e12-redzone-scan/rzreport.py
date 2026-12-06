# SPDX-License-Identifier: MIT
"""
E12: rzscan.py の結果 (1 行 1 image の JSON) を表にする。
  python rzreport.py 結果.jsonl > report.txt
"""
import json, sys

from rzscan import PADBINS

CORE = {"/usr/lib/dyld", "/usr/lib/libobjc.A.dylib", "/usr/lib/libc++.1.dylib", "/usr/lib/libc++abi.dylib",
        "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation",
        "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation"}


def pct(a, b):
    return "%.1f%%" % (100.0 * a / b) if b else "-"


def main():
    imgs = []
    errs = 0
    gaps = {}
    for line in open(sys.argv[1], encoding="utf-8"):
        o = json.loads(line)
        if o.get("kind") == "gaps":
            gaps = o["gaps"]
        elif "error" in o:
            print("誤り:", o["name"], o["error"].splitlines()[-1])
            errs += 1
        else:
            imgs.append(o)
    T = {}
    for o in imgs:
        for k, v in o.items():
            if isinstance(v, (int, float)) and not isinstance(v, bool):
                T[k] = T.get(k, 0) + v
    ph = [0] * len(PADBINS)
    for o in imgs:
        for i, v in enumerate(o["pad_hist"]):
            ph[i] += v
    S = T["sites"]
    print("E12 の結果: macOS 26 Recovery の共有キャッシュ (x86_64)、image %d 個 (誤り %d)" % (len(imgs), errs))
    print()
    print("## 全体")
    print("命令のセクション %d バイト、関数 %d、命令 %d、読めないバイト %d" % (T["text"], T["nfunc"], T["nins"], T["undec"]))
    dimg = [o for o in imgs if o["dice_tab"]]
    print("jump table %d 個 (%d バイト)。LC_DATA_IN_CODE のある image %d 個で確かめ: 見つけた表 %d 個のうち DATA_IN_CODE の中 %d、"
          "DATA_IN_CODE の表 %d 個のうち見つけたもの %d" % (
              T["ntab"], T["tabbytes"], len(dimg), sum(o["my_tab"] for o in dimg), sum(o["tab_in_dice"] for o in dimg),
              sum(o["dice_tab"] for o in dimg), sum(o["dice_found"] for o in dimg)))
    print("スタックでないメモリを読み書きする命令 (入口から来る所): %d" % T["nonstack"])
    print("rsp の変化が分からない命令を持つ関数 %d、間接の jmp が解けない関数 %d" % (T["f_rspunk"], T["f_unres"]))
    print()
    print("## red zone を使う関数")
    print("合計 %d (関数の %s)" % (T["f_rz"], pct(T["f_rz"], T["nfunc"])))
    print("  rsp の負の変位 %d、rsp から作った rbp だけ %d、index 付きだけ (範囲が分からない) %d、rbp の下限だけ (生存に入れない) %d" % (
        T["f_rz_sp"], T["f_rz_bp_only"], T["f_rz_idx_only"], T["f_rz_lb_only"]))
    print("  うち site のある関数 %d、間接の jmp が解けない関数 %d、入口で生きている (W で外した不正確さ) 関数 %d" % (
        T["f_sites"], T["f_unres_rz"], T["f_entry_live"]))
    print("  rsp-128 より下への読み書き %d、rbp の下限で red zone かもしれない読み書き %d" % (T["rz_below"], T["rz_lb"]))
    print()
    print("## 守る所 (red zone が生きている所の、スタックでないメモリの読み書き)")
    print("site %d (スタックでないメモリの命令の %s)" % (S, pct(S, T["nonstack"])))
    print("  base の種類: ほかのレジスター %d、rip 相対 %d、gs: %d、fs: %d、syscall %d" % (
        T["s_o"], T["s_rip"], T["s_gs"], T["s_fs"], T["s_sys"]))
    print("  解けない間接の jmp を「全部生きている」と見ると増える分 %d (上限ではない。jmp の先だけで来るコードは W が空。"
          "上限はその %d 関数のスタックでないメモリの命令 %d)" % (T["sites_cons_only"], T["f_unres_rz"], T["unres_rz_nonstack"]))
    print("  5 バイト未満 %d (%s)。後ろの命令を足して 5 バイトにできる %d、前か後ろで %d、どちらもだめ %d" % (
        T["s_short"], pct(T["s_short"], S), T["s_short_fwd"], T["s_short_any"], T["s_short"] - T["s_short_any"]))
    print("  YMM が汚れているかもしれない所 (関数の中だけの粗い近似) %d (%s)。VEX.128 も含めると %d (%s)" % (
        T["s_ymm"], pct(T["s_ymm"], S), T["s_vex"], pct(T["s_vex"], S)))
    print("  red zone が生きたまま 4 KB の境をまたぐ関数 %d (またぐ所 %d)。その関数の site %d、site 自身がまたぐ所 %d" % (
        T["f_fetch"], T["fetch"], T["s_pagefunc"], T["s_fetchpt"]))
    print("  生きている間の red zone への書きと push %d、フレーム (rsp より上) の読み書き %d (スタックのページが遅れて置かれる時だけ)" % (
        T["live_rzw"], T["live_frame"]))
    print()
    print("## トランポリンの大きさと置き場所")
    print("site ごと (18 + 命令の長さ。5 バイト未満は 5 と数える): %d バイト (1 か所平均 %.1f)" % (T["tramp"], T["tramp"] / S if S else 0))
    print("生きている並びごとに 1 つ (分岐の行き先と制御の移しで切る): %d 個、%d バイト。5 バイト未満の並び %d" % (
        T["groups"], T["g_tramp"], T["g_short"]))
    print("関数の後ろの詰め物 (終わりの命令か表の後の nop / int3 / 0): %d バイト" % T["pad"])
    print("  塊の長さの分布: " + "、".join("%s %d" % (
        ("%d〜%d" % (PADBINS[i], PADBINS[i + 1] - 1)) if PADBINS[i + 1] < 1 << 29 else ("%d〜" % PADBINS[i]), ph[i])
        for i in range(len(PADBINS) - 1)))
    print("  23 バイト以上の塊の合計 %d バイト。site を置けた数 %d / %d、並びを置けた数 %d / %d" % (
        T["pad_fit"], T["fit_sites"], S, T["fit_groups"], T["groups"]))
    G = sum(gaps.values())
    print("hostfs の置き場所 (実行できる mapping の、セクションの間の 32 バイト以上の 0 の塊): %d バイト (image %d 個)。今の %%gs / syscall / sidt "
          "のトランポリンが一部を使っている" % (G, len(gaps)))
    ok = [o for o in imgs if o["sites"] and o["tramp"] <= o["pad_fit"] + gaps.get(o["name"], 0)]
    ng = [o for o in imgs if o["sites"] and o["tramp"] > o["pad_fit"] + gaps.get(o["name"], 0)]
    print("image ごとに site の分 (site ごと) が (詰め物の 23 バイト以上の塊 + 0 の塊) に収まる image %d、収まらない image %d (その site %d)" % (
        len(ok), len(ng), sum(o["sites"] for o in ng)))
    okg = [o for o in imgs if o["groups"] and o["g_tramp"] <= o["pad_fit"] + gaps.get(o["name"], 0)]
    print("並びごとなら収まる image %d / %d" % (len(okg), sum(1 for o in imgs if o["groups"])))
    print()
    core = [o for o in imgs if o["name"].startswith("/usr/lib/system/") or o["name"] in CORE]
    cs = sum(o["sites"] for o in core)
    cfit = [o for o in core if o["sites"] and o["tramp"] <= o["pad_fit"] + gaps.get(o["name"], 0)]
    print("## 基本の組 (/usr/lib/system/ の下、dyld、libobjc、libc++、libc++abi、CoreFoundation、Foundation): image %d 個" % len(core))
    print("site %d (5 バイト未満 %d、どちらもだめ %d、YMM %d、VEX %d)、site のある image %d、そのうち自分の置き場所 (詰め物 + 0 の塊) に収まる %d" % (
        cs, sum(o["s_short"] for o in core), sum(o["s_short"] - o["s_short_any"] for o in core),
        sum(o["s_ymm"] for o in core), sum(o["s_vex"] for o in core), sum(1 for o in core if o["sites"]), len(cfit)))
    for o in sorted(core, key=lambda x: -x["sites"]):
        if o["sites"]:
            print("  %-6d %-60s 要 %d バイト、置き場所 %d" % (o["sites"], o["name"], o["tramp"], o["pad_fit"] + gaps.get(o["name"], 0)))
    print()
    print("## site の多い image (上位 20)")
    print("%-6s %-6s %-6s %-6s %-6s %-6s %-6s %-8s %-8s %-8s  %s" % (
        "site", "短い", "短残", "YMM", "頁関数", "rz関数", "並び", "要バイト", "詰め物", "0の塊", "image (site の多い関数)"))
    for o in sorted(imgs, key=lambda x: -x["sites"])[:20]:
        top = ", ".join("%s %d" % (n if len(n) < 60 else n[:57] + "...", c) for c, n in o["top"][:2])
        print("%-6d %-6d %-6d %-6d %-6d %-6d %-6d %-8d %-8d %-8d  %s (%s)" % (
            o["sites"], o["s_short"], o["s_short"] - o["s_short_any"], o["s_ymm"], o["s_pagefunc"], o["f_rz"],
            o["groups"], o["tramp"], o["pad_fit"], gaps.get(o["name"], 0), o["name"], top))
    print()
    print("image ごとの時間の合計 %.0f 秒" % T.get("secs", 0))
    if len(sys.argv) > 2:  # image ごとの表 (TSV)
        cols = ["text", "nfunc", "nins", "undec", "ntab", "f_rz", "f_rz_sp", "f_rz_bp_only", "f_rz_idx_only", "f_sites",
                "f_unres_rz", "f_fetch", "nonstack", "sites", "sites_cons_only", "s_short", "s_short_any", "s_ymm", "s_vex",
                "s_pagefunc", "s_rip", "s_gs", "s_sys", "tramp", "groups", "g_tramp", "pad", "pad_fit", "fit_sites"]
        with open(sys.argv[2], "w", encoding="utf-8", newline="\n") as f:
            f.write("image\t" + "\t".join(cols) + "\tgap\n")
            for o in sorted(imgs, key=lambda x: (-x["sites"], x["name"])):
                f.write(o["name"] + "\t" + "\t".join(str(o[c]) for c in cols) + "\t%d\n" % gaps.get(o["name"], 0))


if __name__ == "__main__":
    main()
