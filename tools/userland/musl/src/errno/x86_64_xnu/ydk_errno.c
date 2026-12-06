/*
 * SPDX-License-Identifier: MIT
 * yadokari-xnu: Darwin の errno (bsd/sys/errno.h) を musl の値 (Linux の番号) に直す。syscall_arch.h が失敗の
 * ときに呼ぶ。1 から 34 は同じ番号。対応の無いものは EINVAL
 */
#include <errno.h>
#include <features.h>

static const unsigned char darwin_to_musl[] = {
	[35] = EAGAIN, [36] = EINPROGRESS, [37] = EALREADY, [38] = ENOTSOCK, [39] = EDESTADDRREQ,
	[40] = EMSGSIZE, [41] = EPROTOTYPE, [42] = ENOPROTOOPT, [43] = EPROTONOSUPPORT, [44] = ESOCKTNOSUPPORT,
	[45] = EOPNOTSUPP, [46] = EPFNOSUPPORT, [47] = EAFNOSUPPORT, [48] = EADDRINUSE, [49] = EADDRNOTAVAIL,
	[50] = ENETDOWN, [51] = ENETUNREACH, [52] = ENETRESET, [53] = ECONNABORTED, [54] = ECONNRESET,
	[55] = ENOBUFS, [56] = EISCONN, [57] = ENOTCONN, [58] = ESHUTDOWN, [59] = ETOOMANYREFS,
	[60] = ETIMEDOUT, [61] = ECONNREFUSED, [62] = ELOOP, [63] = ENAMETOOLONG, [64] = EHOSTDOWN,
	[65] = EHOSTUNREACH, [66] = ENOTEMPTY, [67] = EAGAIN, [68] = EUSERS, [69] = EDQUOT,
	[70] = ESTALE, [71] = EREMOTE, [77] = ENOLCK, [78] = ENOSYS, [79] = EINVAL,
	[83] = EIO, [84] = EOVERFLOW, [85] = ENOEXEC, [86] = ENOEXEC, [88] = ENOEXEC,
	[89] = ECANCELED, [90] = EIDRM, [91] = ENOMSG, [92] = EILSEQ, [93] = ENODATA,
	[94] = EBADMSG, [95] = EMULTIHOP, [96] = ENODATA, [97] = ENOLINK, [98] = ENOSR,
	[99] = ENOSTR, [100] = EPROTO, [101] = ETIME, [102] = EOPNOTSUPP, [104] = ENOTRECOVERABLE,
	[105] = EOWNERDEAD, [106] = ENOBUFS,
};

hidden long __ydk_errno_from_darwin(long e)
{
	if (e >= 1 && e <= 34)
		return e;
	if (e > 0 && e < (long)sizeof darwin_to_musl && darwin_to_musl[e])
		return darwin_to_musl[e];
	return EINVAL;
}
