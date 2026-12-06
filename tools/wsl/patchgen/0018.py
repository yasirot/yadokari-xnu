#!/usr/bin/env python3
# patches/xnu/0018 (IOKit のデーモン (kernelmanagerd) を待たない) を作る。
#   python3 -I tools/wsl/patchgen/0018.py
# 本物の macOS では、IOKit は起動の時に根の装置 (IOPlatformExpertDevice) の busy を 1 つ足し、kernelmanagerd が
# カーネルのコレクション (KC) と codeless kext の personality を送ってきた時 (OSKext の LoadFileSetKC の要求) に
# IOService::iokitDaemonLaunched で外す。yadokari-xnu のカーネルは KC から起動しない (起動時の kext は booter の形で
# 渡す) ので、Recovery の kernelmanagerd は起動の途中で Swift の実行時エラーで落ち、busy が外れない。WindowServer は
# 起動の初めに IOKitWaitQuiet (io_service_wait_quiet) で根が静まるのを待つので、永久に待ち、画面を開かなかった。
# OSKext::iokitDaemonAvailable は「デーモンが居る環境か」を決める口で、false なら busy を足さず、照合も後回しに
# しない (XR / Bridge の -restore と同じ扱い)。YDK_XNU_USER では、起動の引数 ydk_kextd=1 の時だけ true にする
# (本物の kernelmanagerd を動かせるようになったら使う)。デーモンが居ない扱いのまま kernelmanagerd が知らせを
# 送ってきても panic せず、遅らせた照合を始めるだけにする。
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
from common import make_patch

HEADER = """From: yasirot <none@none.com>
Subject: [PATCH 0018] libkern: do not wait for the IOKit daemon in user mode

IOKit holds a busy count on the service root from the start of matching
until the IOKit daemon (kernelmanagerd) has sent the kernel collections
and codeless personalities. The user-mode XNU on Windows does not boot
from kernel collections, so Recovery's kernelmanagerd dies early and the
busy count is never dropped; WindowServer waits forever in
IOKitWaitQuiet and never opens the framebuffer.

When YDK_XNU_USER is defined, report the IOKit daemon as unavailable
unless the boot-arg ydk_kextd=1 is given, as XR and Bridge do for
-restore: no busy count is taken and matching is not deferred. If the
daemon reports in anyway, start the deferred matches instead of
panicking, and answer its daemon-only kext requests with
kOSKextReturnUnsupported instead of panicking. Builds without YDK_XNU_USER are unchanged.

"""

EDITS = {
    "libkern/c++/OSKext.cpp": [
        ("""OSKext::iokitDaemonAvailable(void)
{
#if XNU_TARGET_OS_XR || XNU_TARGET_OS_BRIDGE""", """OSKext::iokitDaemonAvailable(void)
{
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: no kernel collections, kernelmanagerd cannot finish (patch 0018) */
	{
		static int ydk_kextd = -1;
		if (ydk_kextd < 0) {
			int ydk_v = 0;
			ydk_kextd = PE_parse_boot_argn("ydk_kextd", &ydk_v, sizeof(ydk_v)) && ydk_v;
		}
		if (!ydk_kextd) {
			return false;
		}
	}
#endif
#if XNU_TARGET_OS_XR || XNU_TARGET_OS_BRIDGE"""),
        # kernelmanagerd がデーモンとしての要求 (KC の読み込み、DaemonReady など) を送ってきても panic せず、対応していないと返す
        ("""		if (!iokitDaemonAvailable()) {
			panic("Received unexpected request in environment where " kIOKitDaemonName " is unavailable");
		}""", """		if (!iokitDaemonAvailable()) {
#if defined(YDK_XNU_USER)
			/* yadokari-xnu: the daemon is treated as absent (patch 0018); refuse instead of panicking */
			result = kOSKextReturnUnsupported;
			goto finish;
#else
			panic("Received unexpected request in environment where " kIOKitDaemonName " is unavailable");
#endif
		}"""),
    ],
    "iokit/Kernel/IOService.cpp": [
        ("""	if (!OSKext::iokitDaemonAvailable()) {
		panic(kIOKitDaemonName " is unavailable in this environment, but it was launched");
	}""", """	if (!OSKext::iokitDaemonAvailable()) {
#if defined(YDK_XNU_USER)
		/* yadokari-xnu: the daemon is treated as absent (patch 0018); nothing was deferred for it */
		startDeferredMatches();
		return;
#else
		panic(kIOKitDaemonName " is unavailable in this environment, but it was launched");
#endif
	}"""),
    ],
}

make_patch("0018-libkern-do-not-wait-for-the-IOKit-daemon-in-user-mode.patch", HEADER, EDITS)
