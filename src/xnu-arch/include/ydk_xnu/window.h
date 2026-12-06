/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu: カーネルの窓。ydkd-xnu (予約する側) と XNU の arch 層 (定数を使う側) が両方読む。
 *
 * x86_64 の XNU はカーネルを番地の上半分 (0xFFFFFF8000000000 から) に置く前提で書かれていて、Windows のユーザーモード
 * では置けない。同じ形のまま、ユーザーモードの番地の中の窓へずらす (internal/design/x1-plan.md の確かめた結果 1)。
 *
 *   YDK_KERNEL_WINDOW_BASE                     VM_MIN_KERNEL_AND_KEXT_ADDRESS (kext と詰め込みの基準)
 *   YDK_KERNEL_WINDOW_BASE + 2GB               VM_MIN_KERNEL_ADDRESS (カーネルの先頭、0x0F8000000000)
 *   YDK_KERNEL_WINDOW_BASE + 2GB + 1MB         XNU の dylib を置く所 (x86 の KERNEL_BASE_OFFSET と同じ)
 *   YDK_KERNEL_WINDOW_BASE + 2GB + 512GB       窓の終わり (0x100000000000)
 *
 * 窓の番地は本物の Mac のカーネルの番地と下 44 ビットが一致する (実験 E7、exp/e7-window)。
 *   本物 = 窓 | YDK_KADDR_HIGH_BITS、窓 = 本物 & ~YDK_KADDR_HIGH_BITS
 * そのため XNU がポインタを詰めた値 (VMN、knote、zone の pva など) は本物と同じになり、符号で見分ける所もそのまま効く。
 * 上位のビットを符号拡張で作り直して戻す所にだけ、YDK_KADDR_FROM_SIGNEXT を挟む (patches/xnu)。挟み忘れると上半分の
 * 番地になり、触れた所で落ちる。
 */
#ifndef YDK_XNU_WINDOW_H
#define YDK_XNU_WINDOW_H

#define YDK_KERNEL_WINDOW_BASE 0x00000F7F80000000ULL
#define YDK_KEXT_SPAN 0x80000000ULL         /* 2GB (x86 の KEXT_ALLOC_MAX_OFFSET) */
#define YDK_KERNEL_SPAN 0x8000000000ULL     /* 512GB */
#define YDK_KERNEL_WINDOW_SIZE (YDK_KEXT_SPAN + YDK_KERNEL_SPAN)
#define YDK_KERNEL_MIN (YDK_KERNEL_WINDOW_BASE + YDK_KEXT_SPAN)
#define YDK_KERNEL_IMAGE_BASE (YDK_KERNEL_MIN + 0x100000ULL)

/*
 * physmap (物理メモリ全体の写し。XNU の phystokv)。本物の x86 では窓より下の PML4 (509 番前後、0xFFFFFE80...) にあり、
 * VM_KERNEL_ADDRESS() では「カーネルの番地ではない」と判定される。同じく下 44 ビットをそろえた帯に置く
 */
#define YDK_PHYSMAP_BASE 0x00000E8000000000ULL

/*
 * ホストの中でカーネルのものとして使う範囲 (physmap の帯から窓の終わりまで)。本物ではすべて上半分で、
 * VM_MAX_USER_PAGE_ADDRESS より大きい。ここではユーザーの番地の数の範囲に入るので、「ユーザーの番地か」を数で
 * 決める所 (kernel_trap など) はこれで除く
 */
#define YDK_KADDR_IN_HOST_KERNEL(a) \
	((uint64_t)(a) >= YDK_PHYSMAP_BASE && (uint64_t)(a) < YDK_KERNEL_WINDOW_BASE + YDK_KERNEL_WINDOW_SIZE)

/* 窓と本物で違うビット (ビット 44〜63) */
#define YDK_KADDR_HIGH_BITS 0xFFFFF00000000000ULL
/* 符号拡張で上半分に戻した番地を窓の番地にする (0 と窓の中の番地はそのまま) */
#define YDK_KADDR_FROM_SIGNEXT(a) ((a) & ~YDK_KADDR_HIGH_BITS)

/*
 * 案 A (tools/wsl/winpass、internal/design/x1-plan.md の「案 A」): XNU と arch 層はパスを通して作り、ポインタは窓の形 (ホストで
 * 本当に置いた番地)、整数は本物の形 (上位 20 ビットが 1) になる。パスが見ない所 (ホストとの取り決め、アセンブリ、ホストが
 * 書いた値) との境では、ここの 2 つで明示して変える (grep できるように、ほかの書き方をしない)
 *   ydk_host_addr: XNU の整数の番地 → ホストの番地 (本物の形なら窓の形に)
 *   ydk_xnu_addr:  ホストの番地 → XNU の整数の番地 (窓の中なら本物の形に)
 * ユーザーの番地、ホストの番地、0 はどちらも変えない。
 */
#define YDK_PHYSMAP_BASE_XNU (YDK_PHYSMAP_BASE | YDK_KADDR_HIGH_BITS)
#define YDK_KADDR_REAL_LO YDK_PHYSMAP_BASE_XNU
static inline unsigned long long
ydk_host_addr(unsigned long long a)
{
	return a >= YDK_KADDR_REAL_LO ? (a & ~YDK_KADDR_HIGH_BITS) : a;
}
static inline unsigned long long
ydk_xnu_addr(unsigned long long a)
{
	return YDK_KADDR_IN_HOST_KERNEL(a) ? (a | YDK_KADDR_HIGH_BITS) : a;
}

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(((YDK_KERNEL_WINDOW_BASE + YDK_KERNEL_WINDOW_SIZE) & ~YDK_KADDR_HIGH_BITS) == 0,
    "the window must end at the 2^44 boundary");
_Static_assert((YDK_KERNEL_MIN | YDK_KADDR_HIGH_BITS) == 0xFFFFFF8000000000ULL,
    "the window must match the real kernel range in the low 44 bits");
#endif

#endif
