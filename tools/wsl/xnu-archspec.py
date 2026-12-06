#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""機種依存のオブジェクトを抜いてリンクしたときの未定義の記号を、arch 層の仕様の候補として分類する。

使い方: xnu-archspec.py <機種に依らない側の undefined.txt> <全体の undefined.txt> <機種依存の .md.txt> <出力の .md>
- 全体のリンクでも未定義だった記号 (libfirehose_kernel などの外の部品) は除く
- 記号の前置きで分け、どの機種依存のソースが定義していたかを nm で引く (どのファイルを置き換えることになるか)
"""
import collections
import re
import subprocess
import sys

GROUPS = [
    ("pmap", r"^_pmap_|^_PMAP_|^_kernel_pmap|^_pv_|^_phys_|^_vm_page_(?:pv|lookup_phys)"),
    ("ml_ (machine layer)", r"^_ml_"),
    ("machine_", r"^_machine_|^_Machine"),
    ("cpu / プロセッサ", r"^_cpu_|^_cpus?_|^_processor_|^_master_cpu|^_real_ncpus|^_cpuid|^_cpu_number"),
    ("スレッドの状態 / コンテキスト", r"^_act_|^_thread_|^_save_|^_get_user_regs|^_find_user_regs|^_fpu|^_fp_"),
    ("割り込み / タイマー / 時刻", r"^_rtc|^_timer_|^_clock_|^_absolutetime|^_nanotime|^_mach_absolute|^_tsc|^_lapic|^_interrupt|^_etimer|^_rtclock"),
    ("copyin / copyout", r"^_copy|^_copyin|^_copyout|^_bcopy_phys|^_bzero_phys|^_copypv"),
    ("pexpert (PE_)", r"^_PE_|^_pe_"),
    ("commpage", r"^_commpage|^__commpage|^_COMM"),
    ("BSD の機種依存 (シグナル、syscall の入口など)", r"^_sendsig|^_sigreturn|^_unix_syscall|^_mach_call|^_machdep|^_set_user|^_ptrace|^_cpu_subtype|^_grade_binary|^_md_"),
    ("ロック / アトミック", r"^_hw_lock|^_lck_|^_lock_|^_simple_lock|^_atomic|^_OSCompareAndSwap|^_OSAdd"),
    ("kdp / デバッグ / パニック", r"^_kdp|^_Debugger|^_panic|^_print_|^_kdb|^_stack|^_backtrace"),
]


def main():
    mi_undef, all_undef, md_txt, out = sys.argv[1:5]
    base = {l.split(None, 1)[1].strip() for l in open(all_undef) if l.strip()}
    syms = []
    for l in open(mi_undef):
        if not l.strip():
            continue
        n, s = l.split(None, 1)
        s = s.strip()
        if s not in base:
            syms.append((int(n), s))
    # どの機種依存のオブジェクトが定義しているか
    defined_in = {}
    for line in open(md_txt):
        if "\t" not in line:
            continue
        obj, src = line.rstrip("\n").split("\t", 1)
        r = subprocess.run(["/usr/lib/llvm-21/bin/llvm-nm", "--defined-only", "-g", obj], capture_output=True, text=True)
        for l in r.stdout.splitlines():
            parts = l.split()
            if len(parts) >= 3:
                defined_in.setdefault(parts[2], src)
    grouped = collections.OrderedDict((g, []) for g, _ in GROUPS)
    grouped["その他"] = []
    for n, s in syms:
        for g, pat in GROUPS:
            if re.search(pat, s):
                grouped[g].append((n, s))
                break
        else:
            grouped["その他"].append((n, s))
    by_src = collections.Counter(defined_in.get(s, "(機種依存のオブジェクトに無い)") for _, s in syms)
    with open(out, "w") as f:
        f.write(f"未定義の記号: {len(syms)} 個 (全体のリンクでも未定義だった {len(base)} 個を除く)\n\n")
        f.write("## 分類\n\n| 分類 | 数 | 例 |\n|---|---|---|\n")
        for g, items in grouped.items():
            ex = ", ".join(f"`{s[1:]}`" for _, s in sorted(items, key=lambda x: -x[0])[:6])
            f.write(f"| {g} | {len(items)} | {ex} |\n")
        f.write("\n## 定義していた機種依存のソース (多い順)\n\n| ソース | 記号の数 |\n|---|---|\n")
        for src, c in by_src.most_common():
            f.write(f"| {src} | {c} |\n")
        f.write("\n## 全部 (参照しているオブジェクトの数、記号、定義していたソース)\n\n```\n")
        for n, s in sorted(syms, key=lambda x: (-x[0], x[1])):
            f.write(f"{n:4d} {s[1:]:50s} {defined_in.get(s, '-')}\n")
        f.write("```\n")
    print(f"{len(syms)} 個を {out} に書いた")
    for g, items in grouped.items():
        print(f"  {g}: {len(items)}")


if __name__ == "__main__":
    main()
