/*
 * SPDX-License-Identifier: MIT
 *
 * arm64e の shared cache の timebase の直し (TBFIX) の表。ydkproc (src/ydkproc/a64run.c の tb_fix: プロセスの写しの上で直す) と、arch 層
 * (src/xnu-arch/shadow_ydk.c の place: arm64e の影 (ydk_a64_shadow=1) で、直しのある粒を初めから穴にする) と、試験 (tests/a64/ttbfix.c) が使う
 */
#ifndef YDK_A64_TBFIX_H
#define YDK_A64_TBFIX_H
#ifndef YDK_TBFIX_NO_STDINT /* tests/a64/ttbfix.c (SDK の無い arm64 の試験) は自分で型を決める */
#include <stdint.h>
#endif
/*
 * arm64 の共有キャッシュの中で、mach の時刻の単位を Apple Silicon の 24 MHz (timebase 125/3) と決めて書いてある所を、このプロセスの
 * 写しの上で直す。この移植の arm64 のプロセスは timebase 1/1 (mach_absolute_time はナノ秒で、x86_64 のデーモンと同じ値。abs_time) なので、
 * timebase を読まずに決め打ちした所だけが 41.7 分の 1 にずれる。
 * - libswift_Concurrency の swift_dispatchEnqueueWithDeadline: 期限のナノ秒を ×3÷125 して dispatch_after / dispatch_source に渡す。
 *   期限がいつも過ぎた時刻になり、Task.sleep もタイムアウトの競争もすぐ戻る (Raycast 2.0 のアプリ探しが「120 秒の期限が 1 ms で切れた」と
 *   空回りして、アプリの一覧が来ず、CPU を食っていた)。大きい値の道の頭 (mov x9, #0x5555…; cmp x8, x9) を「x21 = x8 のまま、続きへ飛ぶ」に替える。
 *   小さい値の道 (×3 してから ÷125) はその後ろの b.lo の先なので、ここで飛べば通らない
 * - オーディオの一式 (CoreAudio、AudioToolbox、AudioToolboxCore、caulk、AVFAudio、CoreHaptics、GameController、PHASE、AudioDSPGraph、VoiceProcessor、
 *   SampleAnalysis): ホストの時刻と秒を、__TEXT,__const の double の 24e6 と 1/24e6 で換える (AVAudioTime の hostTime と秒、AudioQueue、MIDI のクロック、
 *   eventlink の期限など。読む所は image ごとに数十)。読む命令ではなく定数そのものを 1e9 と 1e-9 に替える
 * - CoreAudio の AudioConvertHostTimeToNanos (×125÷3) と AudioConvertNanosToHostTime (×3÷125): 頭を ret にして素通し (x0 のまま返す)。
 *   AudioGetHostClockFrequency は上の 24e6 を読むだけなので、定数を替えれば 1e9 を返す
 * - AudioToolbox の AQMEDevice::IO_DefaultDeviceChanged と AudioToolboxCore の CAShouldEmitRateLimitedRTErrorLog: 今 + 24,000,000 (1 秒のつもり) を 1e9 に
 * - CoreMIDI の SysexSender::RunTask: 送る間隔のナノ秒を ×3÷125 して今に足す所を、そのまま足して後ろへ飛ぶ
 * - 調べ方と、直していない候補 (サーバー側の CoreAudio など) は internal/todo/decisions-2026-12-17.md の 10 章。道具は tools/dsc/tbscan.py、tbscan2.py、dscxref.py
 * 番地は 25G342 の arm64e のキャッシュの中のもの (slide を足す)。元の中身が old と合う時だけ書く (別の版のキャッシュでは何もしない)。
 * 写しは mach_vm_protect の VM_PROT_COPY で、ページごとに 1 回作り、書いた後は読みだけにする (変換するので実行の権限は要らない。書きと実行を
 * 同時に求めないので、署名の厳しいプロセスでも断られない)。fork の子は写しを受け継ぐ。環境変数 YDK_A64_TBFIX=0 で切る
 */
struct tb_fix {
	uint64_t va;     /* old[0] の番地 (slide の前) */
	uint32_t n;      /* 語の数 (4 バイト) */
	uint32_t old[4]; /* va からの元の中身 */
	uint32_t put[4]; /* va から書く中身 (変えない語は old と同じ) */
	const char *what;
};
#define TB_24E6 {0x00000000, 0x4176e360}  /* double 24e6 → 1e9 */
#define TB_1E9 {0x00000000, 0x41cdcd65}
#define TB_R24E6 {0x80f29212, 0x3e665e9f} /* double 1/24e6 → 1e-9 */
#define TB_R1E9 {0xe826d695, 0x3e112e0b}
#define TB_RET {0xd503237f, 0xa9bf7bfd}   /* pacibsp; stp x29, x30, [sp, #-16]! → ret */
static const struct tb_fix tb_fixes[] = { /* 番地の順 (同じページのものを続けて書く) */
	{0x1831b9c58ull, 2, {0x5286c00a, 0x72a02dca}, {0x5299400a, 0x72a7734a}, "CAShouldEmitRateLimitedRTErrorLog"}, /* mov w10, #1e9 */
	{0x183394c60ull, 2, TB_24E6, TB_1E9, "AudioToolboxCore 24e6"},
	{0x1833950f0ull, 2, TB_R24E6, TB_R1E9, "AudioToolboxCore 1/24e6"},
	{0x183a09f28ull, 2, TB_RET, {0xd65f03c0, 0xa9bf7bfd}, "AudioConvertHostTimeToNanos"},
	{0x183a09f58ull, 2, TB_RET, {0xd65f03c0, 0xa9bf7bfd}, "AudioConvertNanosToHostTime"},
	{0x183c7e200ull, 2, TB_24E6, TB_1E9, "CoreAudio 24e6"},
	{0x183c7e240ull, 2, TB_R24E6, TB_R1E9, "CoreAudio 1/24e6"},
	{0x18ce80670ull, 2, TB_24E6, TB_1E9, "caulk 24e6"},
	{0x194458904ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "AQMEDevice::IO_DefaultDeviceChanged"}, /* mov w8, #1e9 */
	{0x194497b38ull, 2, TB_24E6, TB_1E9, "AudioToolbox 24e6"},
	{0x194497bb0ull, 2, TB_R24E6, TB_R1E9, "AudioToolbox 1/24e6"},
	{0x19ae85e20ull, 2, TB_R24E6, TB_R1E9, "CoreHaptics 1/24e6"},
	{0x19d1b4828ull, 2, TB_R24E6, TB_R1E9, "GameController 1/24e6"},
	/* add x8, x8, x8, lsl #1; mov x9, #0xbe77 → add x1, x0, x8; b 0x19fc2d5d8 (add x1, x0, x8, lsr #6 の次) */
	{0x19fc2d5b4ull, 2, {0x8b080508, 0xd297cee9}, {0x8b080001, 0x14000008}, "SysexSender::RunTask"},
	{0x1c24230f0ull, 2, TB_24E6, TB_1E9, "SampleAnalysis 24e6"},
	{0x2268d47f8ull, 2, TB_R24E6, TB_R1E9, "AVFAudio 1/24e6"},
	{0x2268d4800ull, 2, TB_24E6, TB_1E9, "AVFAudio 24e6"},
	{0x22c275528ull, 2, TB_R24E6, TB_R1E9, "PHASE 1/24e6"},
	{0x22c2755a0ull, 2, TB_24E6, TB_1E9, "PHASE 24e6"},
	{0x235dc5de8ull, 2, TB_24E6, TB_1E9, "AudioDSPGraph 24e6"},
	{0x27b882d30ull, 2, TB_R24E6, TB_R1E9, "VoiceProcessor 1/24e6"},
	{0x27b882ed0ull, 2, TB_24E6, TB_1E9, "VoiceProcessor 24e6"},
	/* 0x2859709a0: b.hi; mov x9, #0x5555555555555555; cmp x8, x9; b.lo → b.hi; mov x21, x8; b 0x2859708b0 (cmp w5, #3。÷125 の後の合流) */
	{0x2859709a0ull, 4, {0x54fff928, 0xb200f3e9, 0xeb09011f, 0x540006a3}, {0x54fff928, 0xaa0803f5, 0x17ffffc2, 0x540006a3}, "swift_dispatchEnqueueWithDeadline"},
	{0x289245d98ull, 2, TB_R24E6, TB_R1E9, "GameController 1/24e6 (2)"},
};

/*
 * macOS 27.3 (26C62、IPSW) の arm64e のキャッシュの表。UUID で選ぶ (tb_fixes とは混ぜない: 26 の側は「表の全部が当たったか」で見ているので)。
 * 使うのは ydkproc の tb_fix と aottool の direct map (下の tb_table)。arch 層 (ydk_a64_tbfix_k) と ydkd-xnu の影はまだ 26 の表しか知らないので、
 * 27.3 は影も tbfix_k も切って動かす。オーディオの定数は 27.3 の番地を調べただけで、まだ入れていない (internal/todo/todo.md)
 */
static const uint8_t tb_uuid_26C62[16] __attribute__((unused)) = {0xe5, 0xc0, 0x38, 0xad, 0x82, 0x0a, 0x3c, 0xd0, 0xb4, 0xac, 0x96, 0x28, 0x03, 0xb1, 0xed, 0xb0};
static const struct tb_fix tb_fixes_26C62[] __attribute__((unused)) = {
	/* 命令の並びは 25G342 と同じで、番地だけ違う。b の先は 0x1846aeb4c (cmp w5, #3) */
	{0x1846aec3cull, 4, {0x54fff928, 0xb200f3e9, 0xeb09011f, 0x540006a3}, {0x54fff928, 0xaa0803f5, 0x17ffffc2, 0x540006a3}, "swift_dispatchEnqueueWithDeadline"},
};

/* 共有キャッシュの UUID (本体のファイルの 0x58) から表を選ぶ */
__attribute__((unused)) static const struct tb_fix *tb_table(const uint8_t *uuid, unsigned *n)
{
	for (int k = 0; k < 16; k++)
		if (uuid[k] != tb_uuid_26C62[k]) {
			*n = sizeof(tb_fixes) / sizeof(tb_fixes[0]);
			return tb_fixes;
		}
	*n = sizeof(tb_fixes_26C62) / sizeof(tb_fixes_26C62[0]);
	return tb_fixes_26C62;
}

#endif
