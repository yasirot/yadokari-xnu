#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""busybox の作業用のツリーに、yadokari-xnu 向けの小さな変更を当てる (WSL の中で動かす。userland-build.sh が呼ぶ)。

   python3 -I port.py <作業用のツリー>

- init として起動されたとき (mockfs のルートでは、この 1 つのバイナリが /sbin/launchd になる): /dev/console を
  標準の入出力にし、新しいセッションで制御端末を取り、環境変数を入れて、ログインの ash ("-sh") として動く
置き換え元はちょうど 1 か所に当たること (busybox の版が変わったときに気づくため)。YDK_XNU を定義してビルドする。
"""
import os
import sys

ROOT = sys.argv[1]

EDITS = {
    "libbb/appletlib.c": [(
        """int main(int argc UNUSED_PARAM, char **argv)
#endif
{
""",
        """int main(int argc UNUSED_PARAM, char **argv)
#endif
{
#ifdef YDK_XNU
	/* yadokari-xnu: init (/sbin/launchd) として起動されたら、コンソールのログインの ash として動く */
	if (strcmp(bb_basename(argv[0]), "launchd") == 0) {
		static char *ydk_argv[] = { (char *)"-sh", NULL };
		if (fcntl(0, F_GETFD) < 0) {
			int fd = open("/dev/console", O_RDWR);
			if (fd >= 0) {
				dup2(fd, 0);
				dup2(fd, 1);
				dup2(fd, 2);
				if (fd > 2)
					close(fd);
			}
		}
		/* 失敗したら理由を出す (ジョブ制御には制御端末が要る) */
		if (setsid() < 0)
			bb_perror_msg("init: setsid (pid %d pgrp %d sid %d)", (int)getpid(), (int)getpgrp(), (int)getsid(0));
		if (ioctl(0, TIOCSCTTY, 0) < 0)
			bb_perror_msg("init: TIOCSCTTY");
		if (tcgetpgrp(0) < 0)
			bb_perror_msg("init: tcgetpgrp");
		setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 1);
		setenv("HOME", "/", 1);
		setenv("TERM", "vt100", 1);
		setenv("PS1", "yadokari# ", 1);
		argv = ydk_argv;
	}
#endif
""")],
}

for rel, reps in EDITS.items():
    p = os.path.join(ROOT, rel)
    s = open(p).read()
    for old, new in reps:
        n = s.count(old)
        if n != 1:
            sys.exit("%s: 置き換え元が %d か所: %r" % (rel, n, old[:60]))
        s = s.replace(old, new)
    open(p, "w").write(s)
print("busybox: yadokari-xnu の変更を当てた")
