#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""musl を Darwin の x86_64 (yadokari-xnu のユーザーのプロセス) 向けの作業用のツリーにする (WSL の中で動かす)。

   python3 -I port.py <元の musl のツリー> <作業用のツリー> <XNU のツリー>

- 元のツリーを作業用のツリーに写す (元には手を入れない。XNU と同じく、版を追えるように)
- arch/x86_64_xnu (このディレクトリの arch/) と、arch ごとの差し替えのソース (src/ の下の x86_64_xnu/) を足す
- 見出しの小さな変更を当てる (EDITS。置き換え元はちょうど 1 か所に当たること)
- syscall の番号の表 (arch/x86_64_xnu/bits/syscall.h.in) を XNU の bsd/kern/syscalls.master から作る

方針 (internal/design/x1-plan.md の「busybox までの道筋」): カーネルに渡す形 (番号、O_ のフラグ、ioctl、termios、stat、
シグナルの番号) は arch の見出しで Darwin に合わせる。musl の中だけで閉じる値 (errno、MAP_ のフラグ、SIG_BLOCK、
RLIMIT) は関数の入口で直す。
"""
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC, DST, XNU = sys.argv[1:4]

EDITS = {
    # Mach-O は alias 属性を持たず、アセンブラーの .set で作った別名は弱い定義にならない (強い定義とぶつかる)。
    # - 関数の別名: 弱い定義の飛び先 (jmp _old)。old が static で C から参照されないと消えるので、used の参照を置く
    # - 変数の別名: 下の DATA_ALIASES で書き換える (weak_data_alias か strong_data_alias)
    "src/include/features.h": [(
        """#define weak_alias(old, new) \\
	extern __typeof(old) new __attribute__((__weak__, __alias__(#old)))
""",
        """#define __ydk_cat(a, b) a##b
#define __ydk_cat2(a, b) __ydk_cat(a, b)
#define weak_alias(old, new) \\
	extern __typeof(old) new; \\
	static void *const __ydk_cat2(__ydk_alias_ref_, __LINE__) __attribute__((__used__)) = (void *)&old; \\
	__asm__(".text\\n.globl _" #new "\\n.weak_definition _" #new "\\n.p2align 4\\n_" #new ":\\n\\tjmp _" #old "\\n")
/* 本当の別名 (environ と __environ など。同じ記憶)。ほかに強い定義が無いので、弱くない .set の別名でよい */
#define strong_data_alias(old, new) \\
	extern __typeof(old) new; \\
	__asm__(".globl _" #new "\\n.set _" #new ", _" #old "\\n")
/* 読むだけのダミーの既定値 (0) の別名: 同じ値の弱い変数を別に置く */
#define weak_data_alias(old, new) \\
	extern __typeof(old) new; \\
	__attribute__((__weak__)) __typeof(old) new = { 0 }
""")],
    # Darwin の termios の c_cc は 20 個
    "include/termios.h": [("#define NCCS 32\n", "#define NCCS 20\n")],
    # Darwin の値 (bsd/sys/fcntl.h): *at、F_DUPFD_CLOEXEC (Linux の 1030 は Darwin では VNOP_IOCTL に回って ENOTTY に
    # なり、ash のリダイレクトとジョブ制御が失敗した)、錠の種類、struct flock の並び
    "include/fcntl.h": [
        ("struct flock {\n\tshort l_type;\n\tshort l_whence;\n\toff_t l_start;\n\toff_t l_len;\n\tpid_t l_pid;\n};\n",
         "struct flock {\n\toff_t l_start;\n\toff_t l_len;\n\tpid_t l_pid;\n\tshort l_type;\n\tshort l_whence;\n};\n"),
        ("#define F_DUPFD_CLOEXEC 1030\n", "#define F_DUPFD_CLOEXEC 67\n"),
        ("#define F_RDLCK 0\n#define F_WRLCK 1\n#define F_UNLCK 2\n",
         "#define F_RDLCK 1\n#define F_WRLCK 3\n#define F_UNLCK 2\n"),
        ("#define AT_FDCWD (-100)\n#define AT_SYMLINK_NOFOLLOW 0x100\n#define AT_REMOVEDIR 0x200\n"
         "#define AT_SYMLINK_FOLLOW 0x400\n#define AT_EACCESS 0x200\n",
         "#define AT_FDCWD (-2)\n#define AT_SYMLINK_NOFOLLOW 0x0020\n#define AT_REMOVEDIR 0x0080\n"
         "#define AT_SYMLINK_FOLLOW 0x0040\n#define AT_EACCESS 0x0010\n"),
    ],
}


# 変数の weak_alias。dummy: 読むだけの 0 の既定値 (weak_data_alias にする)。link: 本当の別名 (同じ記憶。
# strong_data_alias にする。ld64.lld の -alias はアーカイブの中の記号に使えない)
DATA_ALIASES = {
    "dummy": ["dummy_lockptr", "dummy_file", "dummy", "dummy_tsd"],
    "link": ["__progname", "__progname_full", "__timezone", "__daylight", "__tzname", "__environ", "__optreset",
             "__signgam"],
}


def rewrite_data_aliases(root):
    links = []
    pat = re.compile(r"weak_alias\(\s*([A-Za-z_0-9]+)\s*,\s*([A-Za-z_0-9]+)\s*\)\s*;")
    for dirpath, _, files in os.walk(os.path.join(root, "src")):
        for f in files:
            if not f.endswith(".c"):
                continue
            p = os.path.join(dirpath, f)
            s = open(p).read()
            if "weak_alias(" not in s:
                continue

            def sub(m):
                old, new = m.group(1), m.group(2)
                if old in DATA_ALIASES["dummy"] and not re.search(r"[ *]%s\s*\(" % re.escape(old), s):
                    return "weak_data_alias(%s, %s);" % (old, new)
                if old in DATA_ALIASES["link"]:
                    links.append((old, new))
                    return "strong_data_alias(%s, %s);" % (old, new)
                return m.group(0)

            t = pat.sub(sub, s)
            if t != s:
                open(p, "w").write(t)
    return links


def copytree(src, dst):
    for root, dirs, files in os.walk(src):
        rel = os.path.relpath(root, src)
        os.makedirs(os.path.join(dst, rel), exist_ok=True)
        for f in files:
            shutil.copy2(os.path.join(root, f), os.path.join(dst, rel, f))


def gen_syscalls():
    """syscalls.master の行 (番号 監査 クラス { 型 名前(引数) ... }) から __NR_名前 = 0x2000000 + 番号"""
    out = ["/* yadokari-xnu: XNU の bsd/kern/syscalls.master から port.py が作る。BSD の syscall のクラス (2) */"]
    seen = set()
    for line in open(os.path.join(XNU, "bsd/kern/syscalls.master")):
        m = re.match(r"^(\d+)\s+\S+\s+\S+\s+\{\s*[^}]*?\b([a-z_0-9]+)\s*\(", line)
        if not m:
            continue
        num, name = int(m.group(1)), m.group(2)
        if name.startswith("sys_"):
            name = name[4:]  # sys_close、sys_fcntl など (XNU の中の関数の名前)
        if name in ("nosys", "enosys") or name in seen:
            continue
        seen.add(name)
        out.append("#define __NR_%s 0x%x" % (name, 0x2000000 + num))
    # Linux の名前で、意味の同じ Darwin の syscall があるもの (struct stat は Darwin の stat64 の形にしてある)
    alias = {
        "stat": "stat64", "lstat": "lstat64", "fstat": "fstat64", "newfstatat": "fstatat64",
        "exit_group": "exit",
    }
    for linux, darwin in alias.items():
        if linux not in seen and darwin in seen:
            out.append("#define __NR_%s __NR_%s" % (linux, darwin))
    # 1 本のスレッドでは futex で待つことも起こすことも無い。呼ばれても害の無い getpid に向ける
    out.append("#define __NR_futex __NR_getpid")
    # brk は Darwin に無い。17 (古い break) は ENOSYS を返すだけ (musl の malloc は mmap に切り替える)
    out.append("#define __NR_brk 0x2000011")
    # CPU の割り当ても Darwin に無い (sysconf の CPU の数は 1 になる)
    out.append("#define __NR_sched_getaffinity 0x2000011")
    out.append("#define __NR_sched_setaffinity 0x2000011")
    return "\n".join(out) + "\n"


if os.path.exists(DST):
    shutil.rmtree(DST)
copytree(SRC, DST)
copytree(os.path.join(HERE, "arch"), os.path.join(DST, "arch"))
copytree(os.path.join(HERE, "src"), os.path.join(DST, "src"))
for rel, reps in EDITS.items():
    p = os.path.join(DST, rel)
    s = open(p).read()
    for old, new in reps:
        n = s.count(old)
        if n != 1:
            sys.exit("%s: 置き換え元が %d か所: %r" % (rel, n, old[:60]))
        s = s.replace(old, new)
    open(p, "w").write(s)
open(os.path.join(DST, "arch/x86_64_xnu/bits/syscall.h.in"), "w").write(gen_syscalls())
links = rewrite_data_aliases(DST)
print("作業用のツリー: %s (変数の別名 %d)" % (DST, len(set(links))))
