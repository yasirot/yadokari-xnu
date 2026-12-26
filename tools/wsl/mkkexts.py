#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# 起動時の kext の置き場 (ydkd-xnu が xnu.dylib の横の xnu-kexts を --kextdir の既定にする) を作る。
#   python3 -I tools/wsl/mkkexts.py <XNU のソース> <XNU の作業場所の config> <xnu.dylib> <kextsymboltool> <出力>
#
# いまは System.kext (com.apple.kernel と、com.apple.kpi.* などの KPI の仮の kext) だけ。XNU のビルドが作る
# config/System.kext/PlugIns/*.kext/Info.plist に、本物の Mac と同じく symbol set (カーネルの書き出しの記号の表。
# config/*.exports から XNU の kextsymboltool が作る Mach-O) を実行ファイルとして付ける。
# - symbol set を持つ KPI の kext (com.apple.kpi.bsd など 9 個) は、本物と同じく読み込まれた kext として並ぶ
#   (kextstat の 1〜9 番、番地 0)。実行ファイルの無い kext は OSKext が「読み込まれた kext」に入れない
# - kxld は、依存先の interface の symbol set に載っている記号だけをカーネルから解決する
# - symbol set を作らない kext (IONVRAMFamily、AppleNMI など。本物の Mac でも kextstat に出ない) は
#   CFBundleExecutable を消す (残すと OSKext が「実行ファイルが無い」で読み込まない)
import glob
import os
import plistlib
import shutil
import subprocess
import sys

# config/Makefile の SYMBOL_COMPONENT_LIST と、KASAN / KCOV の無い構成の書き出し
COMPONENTS = ["BSDKernel", "IOKit", "Libkern", "Mach", "MACFramework", "Unsupported", "Private"]
DISABLED = {"Kasan": "Kasan_disabled.exports", "Kcov": "Kcov_disabled.exports"}
NM = "/usr/lib/llvm-21/bin/llvm-nm"


def exports_for(srcconf, comp):
    files = [os.path.join(srcconf, f"{comp}.exports"), os.path.join(srcconf, f"{comp}.x86_64.exports"),
             os.path.join(srcconf, f"{comp}.x86_64.MacOSX.exports")]
    return [f for f in files if os.path.exists(f)]


def main():
    src, objconf, dylib, tool, out = sys.argv[1:6]
    srcconf = os.path.join(src, "config")
    sysk = os.path.join(objconf, "System.kext")
    dst = os.path.join(out, "System.kext")
    if os.path.isdir(dst):
        shutil.rmtree(dst)
    work = os.path.join(objconf, "ydk-symbolsets")
    os.makedirs(work, exist_ok=True)
    # allsymbols: config/Makefile と同じく、カーネルの外に見える記号の名前 (nm -gj | sort -u)
    names = subprocess.run([NM, "-gj", "--defined-only", dylib], check=True, capture_output=True,
                           text=True).stdout.split()
    # __mh_execute_header: dylib では __mh_dylib_header の別名 (xnu-link.sh) で、外に見えない記号になる
    names.append("__mh_execute_header")
    allsyms = os.path.join(work, "allsymbols")
    with open(allsyms, "w") as f:
        f.write("\n".join(sorted(set(names))) + "\n")
    # yadokari-xnu の kext (WinPass でコンパイルしたもの) が呼ぶカーネルの記号。漏れの検査 (YDKWIN_CHECK) の口を
    # com.apple.kpi.libkern に載せる (どの kext もまず依存するもの)
    ydkexp = os.path.join(work, "YDK.exports")
    with open(ydkexp, "w") as f:
        f.write("_ydk_win_leak\n")
        # ディスク (--disk。src/xnu-arch/disk_ydk.c) の口: yadokari-xnu のディスクの kext が呼ぶ
        f.write("_ydk_disk_count\n_ydk_disk_size\n_ydk_disk_readonly\n_ydk_disk_io\n_ydk_disk_can_unmap\n_ydk_disk_unmap\n_ydk_disk_orig\n")
        # 入力 (--fb のウィンドウのキーボードとマウス。src/xnu-arch/input_ydk.c) の口: yadokari-xnu の入力の kext が呼ぶ
        f.write("_ydk_input_present\n_ydk_input_next\n_ydk_input_wait\n")
        # ネットワーク (--net。src/xnu-arch/net_ydk.c) の口: yadokari-xnu の Ethernet の kext が呼ぶ
        f.write("_ydk_net_present\n_ydk_net_mac\n_ydk_net_send\n_ydk_net_recv\n_ydk_net_wait\n")
        # オーディオ (--audio。src/xnu-arch/audio_ydk.c) の口: yadokari-xnu のオーディオの kext が呼ぶ
        f.write("_ydk_audio_present\n_ydk_audio_start\n_ydk_audio_stop\n_ydk_audio_sync\n_ydk_audio_gain\n_ydk_audio_done\n")
        # SMC (--smc-keys。src/xnu-arch/smc_ydk.c) の口: yadokari-xnu の SMC の kext が呼ぶ
        f.write("_ydk_smc_present\n_ydk_smc_io\n")
        # AMFI の bundle の代わりの kext (src/kexts/ydkaksdeps) が権限を問うのに使う。本物は Private の KPI だが、XNU は
        # Apple の著作権表示の無い kext に com.apple.kpi.private への依存を許さないので、ここに載せる
        f.write("_IOCurrentTaskHasEntitlement\n")
        # reims-vgpu の ReimsGraphics.kext (Metal の段 0。internal/design/metal-stage0.md) が呼ぶ Private の KPI。reims は
        # Graft がカーネルの記号を名前で直に解くので KPI を選ばない。ふつうの kext として結ぶこちらでは、ここに載せる
        f.write("_thread_call_cancel_wait\n")
        # GPU (--gpu。src/xnu-arch/gpu_ydk.c) の口: yadokari-xnu の PCI の kext (src/kexts/ydkpci) が呼ぶ
        f.write("_ydk_gpu_present\n_ydk_gpu_bars\n_ydk_gpu_cfg_read\n_ydk_gpu_cfg_write\n_ydk_gpu_set_handler\n")
        # arm64 の kext の外枠 (tools/a64kext.py) の入口が飛ぶ先 (src/xnu-arch/a64k_ydk.c)
        f.write("_ydk_a64k_init\n_ydk_a64k_start\n_ydk_a64k_stop\n_ydk_a64k_fini\n")
    # Apple の出来合いの kext (KDK) が com.apple.kpi.unsupported から引くのに、公開の config/*.exports に無い記号。
    # 本物の Mac のカーネルは書き出している (AppleEFINVRAM.kext が使う。apfs.kext が x86_64 で依存する)
    ydkunsup = os.path.join(work, "YDK-Unsupported.exports")
    with open(ydkunsup, "w") as f:
        f.write("__ZN9IODTNVRAM10getVarDictER11OSSharedPtrI12OSDictionaryE\n__ZN9IODTNVRAM6reloadEv\n")
        # macOS 27 の EndpointSecurity.kext (x86_64) が引き、26 の config/*.exports に無いもの (初めの 1 つは src/xnu-arch/macf_ydk.c)
        f.write("_csblob_get_cdhash_with_length\n_proc_coalitionids\n_task_coalition_role_for_type\n_ml_stack_remaining\n")
    # com.apple.kpi.dsep: 公開の XNU に無い KPI (本物の Mac の System.kext には Dsep.kext がある)。KDK の
    # AppleFSCompressionTypeZlib / Dataless (APFS の透過圧縮を開く。製品の BaseSystem は圧縮されている) が依存し、
    # ほかの依存 (bsd、iokit、libkern、private、unsupported) に無い記号はこの 2 つだけ。Unsupported.kext の形で作る
    ydkdsep = os.path.join(work, "YDK-Dsep.exports")
    macf = set()
    for e in exports_for(srcconf, "MACFramework"):
        with open(e) as f:
            macf.update(ln.split(":")[0].split()[0] for ln in f if ln.strip() and not ln.startswith("#"))
    with open(ydkdsep, "w") as f:
        f.write("".join(s + "\n" for s in ("_VNOP_GETXATTR", "_mac_vnop_removexattr") if s not in macf))
    symsets = {}
    for comp in COMPONENTS + list(DISABLED) + ["Dsep"]:
        if comp == "Dsep":
            # AppleImage4 も dsep に依存し、mac_policy_register などの MAC の口をここから引く (Dsep が無かった間は、
            # 無い KPI の依存が飛ばされてカーネルの全部から解決されていた)。MACFramework の表も載せる
            exp = exports_for(srcconf, "MACFramework") + [ydkdsep]
        else:
            exp = [os.path.join(srcconf, DISABLED[comp])] if comp in DISABLED else exports_for(srcconf, comp)
        if comp == "Libkern":
            exp.append(ydkexp)
        if comp == "Unsupported":
            # macOS 27 amfid と AMFI 26 の verify_code_directory MIG 応答サイズ差を吸収するため、
            # kext からの _mach_msg_rpc_from_kernel_proper を _ydk_mach_msg_rpc_from_kernel_proper へ繋ぐ
            patched_exp = []
            for e in exp:
                if os.path.basename(e) == "Unsupported.exports":
                    pe = os.path.join(work, "Unsupported-patched.exports")
                    with open(e) as fi, open(pe, "w") as fo:
                        for ln in fi:
                            if ln.strip() == "_mach_msg_rpc_from_kernel_proper":
                                fo.write("_mach_msg_rpc_from_kernel_proper:_ydk_mach_msg_rpc_from_kernel_proper\n")
                            else:
                                fo.write(ln)
                    patched_exp.append(pe)
                else:
                    patched_exp.append(e)
            exp = patched_exp + [ydkunsup]
        o = os.path.join(work, f"{comp}.symbolset")
        args = [tool, "-arch", "x86_64", "-import", allsyms]
        for e in exp:
            args += ["-export", e]
        r = subprocess.run(args + ["-output", o], capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit(f"kextsymboltool が {comp} で失敗: {r.stdout}{r.stderr}")
        symsets[comp] = o
    n = nexec = 0
    for root, _dirs, files in os.walk(sysk):
        if "Info.plist" not in files:
            continue
        rel = os.path.relpath(root, sysk)
        with open(os.path.join(root, "Info.plist"), "rb") as f:
            pl = plistlib.load(f)
        d = os.path.join(dst, rel)
        os.makedirs(d, exist_ok=True)
        exe = pl.get("CFBundleExecutable")
        if exe in symsets:
            shutil.copyfile(symsets[exe], os.path.join(d, exe))
            nexec += 1
        else:
            pl.pop("CFBundleExecutable", None)
        with open(os.path.join(d, "Info.plist"), "wb") as f:
            plistlib.dump(pl, f)
        n += 1
        if exe == "Unsupported":
            # Dsep.kext を Unsupported.kext の隣に、同じ版で作る
            dd = os.path.join(os.path.dirname(d), "Dsep.kext")
            os.makedirs(dd, exist_ok=True)
            dp = dict(pl)
            dp["CFBundleExecutable"] = "Dsep"
            dp["CFBundleIdentifier"] = "com.apple.kpi.dsep"
            dp["CFBundleName"] = "Data Separation Pseudoextension"
            shutil.copyfile(symsets["Dsep"], os.path.join(dd, "Dsep"))
            with open(os.path.join(dd, "Info.plist"), "wb") as f:
                plistlib.dump(dp, f)
            n += 1
            nexec += 1
    print(f"起動時の kext: {dst} ({n} 個、symbol set {nexec} 個)")


if __name__ == "__main__":
    main()
