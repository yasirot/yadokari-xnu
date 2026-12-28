/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: クリップボード (ydkd-xnu の --clipboard。host ops 版 33 の clip_call。src/ydkd-xnu/hostclip.c)。
 * ゲストのログインしたユーザーの agent (tools/guest/ydkclip。LaunchAgent) が sysctl で読み書きする:
 * - kern.ydk_clip_seq (読むだけ): ホストのクリップボードの中身が Windows の側で変わるたびに増える番号
 * - kern.ydk_clip_text: 読むとホストの今の文字 (UTF-8、改行は LF)、書くとホストのクリップボードに置く (ホストは待たない)
 * 文字だけ、YDK_CLIP_MAX まで。どの process からも読み書きできる (Windows でコピーした物はゲストの中のどのプログラムからも
 * 読める。internal/todo/README.md の「本物の Mac と違う所」)。中身は記録に出さない
 */
#include <sys/param.h>
#include <sys/types.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/kalloc.h>
#include <kern/startup.h>
#include <ydk_xnu/host.h>

extern const struct ydk_host_ops *ydk_host;

#define YDK_CLIP_MAX (1024 * 1024)

static int
sysctl_ydk_clip_seq SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint64_t need = 0;
	int64_t seq = ydk_host->clip_call(0, NULL, 0, &need);
	if (seq < 0) {
		return EIO;
	}
	return SYSCTL_OUT(req, &seq, sizeof(seq));
}

static int
sysctl_ydk_clip_text SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int error = 0;
	if (req->newptr != USER_ADDR_NULL) {
		size_t len = req->newlen;
		if (len > YDK_CLIP_MAX) {
			return E2BIG;
		}
		char *buf = kalloc_data(len + 1, Z_WAITOK | Z_ZERO);
		if (buf == NULL) {
			return ENOMEM;
		}
		error = SYSCTL_IN(req, buf, len);
		if (error == 0 && ydk_host->clip_call(1, buf, len, NULL) < 0) {
			error = EIO;
		}
		kfree_data(buf, len + 1);
		return error;
	}
	/* 読む: 大きさを聞いてから写す (間に変わって伸びたら切れたまま返す。agent は番号が変われば読み直す) */
	uint64_t need = 0;
	if (ydk_host->clip_call(0, NULL, 0, &need) < 0) {
		return EIO;
	}
	if (need == 0 || need > YDK_CLIP_MAX + 1) {
		need = 1;
	}
	char *buf = kalloc_data((vm_size_t)need, Z_WAITOK | Z_ZERO);
	if (buf == NULL) {
		return ENOMEM;
	}
	uint64_t need2 = 0;
	ydk_host->clip_call(0, buf, need, &need2);
	error = SYSCTL_OUT(req, buf, strnlen(buf, (size_t)need) + 1);
	kfree_data(buf, (vm_size_t)need);
	return error;
}

/*
 * kern.ydk_run (読むだけ。12-12): ホストが外から起こすように頼んだコマンド (入力のファイルの項目 R) を 1 つ取る。取ったら消える。
 * 無ければ空の文字列。ホストの口が閉じている (YDK_GUEST_RUN=1 でない、古い ydkd-xnu) 時は EIO で、ydkclip は聞きに来なくなる。
 * ゲストの中から頼みを足す口は無い。取ってから入らないと消えるので、受ける大きさが足りなければ取る前に ENOMEM
 */
#define YDK_RUN_MAX 1024

static int
sysctl_ydk_run SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, YDK_RUN_MAX + 1); /* 大きさだけ (取らない) */
	}
	if (req->oldlen < YDK_RUN_MAX + 1) {
		return ENOMEM;
	}
	char *buf = kalloc_data(YDK_RUN_MAX + 1, Z_WAITOK | Z_ZERO);
	if (buf == NULL) {
		return ENOMEM;
	}
	uint64_t need = 0;
	int64_t id = ydk_host->clip_call(2, buf, YDK_RUN_MAX + 1, &need);
	int error;
	if (id < 0) {
		error = EIO;
	} else {
		buf[YDK_RUN_MAX] = 0;
		if (id > 0) {
			kprintf("ydk_run: %lld を渡した\n", (long long)id);
		}
		error = SYSCTL_OUT(req, buf, strnlen(buf, YDK_RUN_MAX) + 1);
	}
	kfree_data(buf, YDK_RUN_MAX + 1);
	return error;
}

/*
 * シームレスモード用 (clip_call op 3 / op 4):
 * - kern.ydk_seamless_wins (書くだけ): ゲストの ydkclip が CGWindowList のスナップショット (struct ydk_seamless_snap) を送る
 * - kern.ydk_seamless_cmd (読むだけ): ホストからの操作要求 (ACTIVATE/CLOSE/OPEN 等) を 1 件取る。シームレス無効時は EIO
 */
#define YDK_SEAMLESS_SNAP_MAX 16384
#define YDK_SEAMLESS_CMD_MAX  256

static int
sysctl_ydk_seamless_wins SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (req->newptr == USER_ADDR_NULL) {
		return EPERM;
	}
	size_t len = req->newlen;
	if (len == 0 || len > YDK_SEAMLESS_SNAP_MAX) {
		return EINVAL;
	}
	char *buf = kalloc_data(len, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	int error = SYSCTL_IN(req, buf, len);
	if (error == 0 && ydk_host->clip_call(3, buf, len, NULL) < 0) {
		error = EIO;
	}
	kfree_data(buf, len);
	return error;
}

static int
sysctl_ydk_seamless_cmd SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, YDK_SEAMLESS_CMD_MAX + 1);
	}
	if (req->oldlen < YDK_SEAMLESS_CMD_MAX + 1) {
		return ENOMEM;
	}
	char *buf = kalloc_data(YDK_SEAMLESS_CMD_MAX + 1, Z_WAITOK | Z_ZERO);
	if (buf == NULL) {
		return ENOMEM;
	}
	uint64_t need = 0;
	int64_t r = ydk_host->clip_call(4, buf, YDK_SEAMLESS_CMD_MAX + 1, &need);
	int error;
	if (r < 0) {
		error = EIO;
	} else {
		buf[YDK_SEAMLESS_CMD_MAX] = 0;
		error = SYSCTL_OUT(req, buf, strnlen(buf, YDK_SEAMLESS_CMD_MAX) + 1);
	}
	kfree_data(buf, YDK_SEAMLESS_CMD_MAX + 1);
	return error;
}

SYSCTL_PROC(_kern, OID_AUTO, ydk_clip_seq, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_NOAUTO, 0, 0,
    sysctl_ydk_clip_seq, "Q", "yadokari-xnu: host clipboard sequence");
SYSCTL_PROC(_kern, OID_AUTO, ydk_clip_text,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_NOAUTO, 0, 0,
    sysctl_ydk_clip_text, "A", "yadokari-xnu: host clipboard text");
SYSCTL_PROC(_kern, OID_AUTO, ydk_run, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_NOAUTO, 0, 0,
    sysctl_ydk_run, "A", "yadokari-xnu: command the host asked to start");
SYSCTL_PROC(_kern, OID_AUTO, ydk_seamless_wins,
    CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_NOAUTO, 0, 0,
    sysctl_ydk_seamless_wins, "S", "yadokari-xnu: guest seamless window list");
SYSCTL_PROC(_kern, OID_AUTO, ydk_seamless_cmd,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_NOAUTO, 0, 0,
    sysctl_ydk_seamless_cmd, "A", "yadokari-xnu: host seamless command");

static void
ydk_clip_sysctl_init(void)
{
	if (ydk_host->version < 33 || ydk_host->clip_call == NULL) {
		return; /* --clipboard が無い */
	}
	sysctl_register_oid_early(&sysctl__kern_ydk_clip_seq);
	sysctl_register_oid_early(&sysctl__kern_ydk_clip_text);
	sysctl_register_oid_early(&sysctl__kern_ydk_run);
	sysctl_register_oid_early(&sysctl__kern_ydk_seamless_wins);
	sysctl_register_oid_early(&sysctl__kern_ydk_seamless_cmd);
	kprintf("ydk: クリップボード: kern.ydk_clip_seq、kern.ydk_clip_text、kern.ydk_run、kern.ydk_seamless_* を置いた\n");
}
/* NOAUTO の sysctl は SYSCTL の段の MIDDLE で登録する決まり (macf_ydk.c と同じ) */
STARTUP(SYSCTL, STARTUP_RANK_MIDDLE, ydk_clip_sysctl_init);
