#!/usr/bin/env python3
# patches/xnu/0006 (案 A のための pun の直し) を作る。
#   python3 -I tools/wsl/patchgen/0006.py
# 案 A (tools/wsl/winpass、internal/design/x1-plan.md の「案 A の実装」) では、ポインタは窓の形、整数は本物の形になる。
# パスは型の分かる所の pun (ポインタの欄を整数で読み書きする所など) を自分でそろえるが、ファイルをまたいで同じ
# メモリを違う型で宣言している所は見えない。そういう所を 1 か所ずつここに足す (ydkd-xnu の安全網「本物の形の
# ポインタを窓の形に直して続けた」が場所を名指しする)。
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
from common import make_patch

HEADER = """From: yasirot <none@none.com>
Subject: [PATCH 0006] mi: declare punned addresses with one type for a user-mode XNU

A user-mode XNU on Windows keeps kernel pointers at their host addresses
(a window in the lower half) and kernel integers in their real form (upper
half). A compiler pass converts at every pointer/integer cast and repairs
type puns it can see. A pun across files, where one file declares a field
as an integer and another declares the same field as a pointer, is
invisible to it: the pointer side reads the integer form and faults. When
YDK_XNU_USER is defined, declare such fields with the integer type on both
sides and cast where the pointer is used. Builds without YDK_XNU_USER are
unchanged.

- cpu_in_cksum_gen.c: struct _mbuf mirrors struct mbuf, whose m_data is a
  uintptr_t (mbuf.h), but declares _m_data as a pointer.

"""

EDITS = {
    "bsd/netinet/cpu_in_cksum_gen.c": [
        ("""struct _mbuf {
	struct _mbuf    *_m_next;
	void            *_m_pad;
	uint8_t         *__sized_by(_m_len) _m_data;
	int32_t         _m_len;
};
""", """struct _mbuf {
	struct _mbuf    *_m_next;
	void            *_m_pad;
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: the same type as mbuf's m_data (uintptr_t), see patch 0006 */
	uintptr_t       _m_data;
#define YDK_MDATA(m) ((uint8_t *)(m)->_m_data)
#else
	uint8_t         *__sized_by(_m_len) _m_data;
#define YDK_MDATA(m) ((m)->_m_data)
#endif
	int32_t         _m_len;
};
"""),
        ("""		._m_data = __DECONST(uint8_t *, data),
""", """#if defined(YDK_XNU_USER)
		._m_data = (uintptr_t)data,
#else
		._m_data = __DECONST(uint8_t *, data),
#endif
"""),
        ("""			data = m->_m_data + off;
""", """			data = YDK_MDATA(m) + off;
""", 2),
        ("""		data = m->_m_data;
post_initial_offset:""", """		data = YDK_MDATA(m);
post_initial_offset:""", 2),
    ],
}

make_patch("0006-mi-declare-punned-addresses-with-one-type.patch", HEADER, EDITS)
