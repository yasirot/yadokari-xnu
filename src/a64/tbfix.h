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
 * - 24 MHz の刻みで決め打ちした時間の長さ (tools/dsc/tbticks.py で探した): CoreAudio のスレッドをリアルタイムにする時の下限 50 µs (1,200) と上限 50 ms、
 *   始まりを待つ時間 (20 ms、15 秒)、CAClock と CoreMIDI のスレッドの計算の量など。下限の 1,200 は、カーネルの下限 (50 µs) に足りずに断られ、coreaudiod の
 *   I/O のスレッドが起きない (27.3 の afplay が AudioQueueStart failed (35)。12-22)。命令 1 つ分しか無い所は近い値にする (250 µs → 262 µs など)
 * - 128 ビットの割り算 (__udivti3) で ×125÷3 と ×3÷125 をする所 (tools/dsc/tbdiv.py で探した): CoreAudio の I/O のスレッドの「起きる時刻まで眠る」など。
 *   どれも #125 を掛けるか割るかの命令 1 つを #3 に替えて、×3÷3 (そのまま) にする
 * - CAClock::SetInternalTimebase: 24e6 を定数の置き場からではなく、命令 (movz、movk、fmov) で作る (tools/dsc/tbfmov.py で探した)
 * - 共有キャッシュの外の CoreAudio.component (AUHAL) と AudioDSP.component は tbfile.h
 * - CoreMIDI の SysexSender::RunTask: 送る間隔のナノ秒を ×3÷125 して今に足す所を、そのまま足して後ろへ飛ぶ
 * - サーバー側 (coreaudiod) の CoreAudio の整数の 24e6: フル ARM では coreaudiod も arm64 なので、26 でも直す。遅れから立て直す所 (IOWorkLoop_HandleOverload) を
 *   直さないと、混んだ時に再生の位置が 41.7 倍先へ飛び、10 秒の音が 2 秒で終わる
 * - 調べ方と、直していない候補は internal/todo/decisions-2026-12-17.md の 10 章と 12-22 の 7。道具は tools/dsc/tbscan.py、tbscan2.py、tbticks.py、tbdiv.py、dscxref.py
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
	{0x1832d36f4ull, 1, {0x52800fa9}, {0x52800069}, "AudioToolboxCore ×125÷3"},
	{0x183394c60ull, 2, TB_24E6, TB_1E9, "AudioToolboxCore 24e6"},
	{0x1833950f0ull, 2, TB_R24E6, TB_R1E9, "AudioToolboxCore 1/24e6"},
	{0x18367093cull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1837f2f0cull, 2, {0x5293e01a, 0x72a0049a}, {0x529c201a, 0x72a0beba}, "BlockStartOnTapStart 100 ms"},
	{0x1837f304cull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x1837f6e8cull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1837fa440ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "IOWorkLoop_HandleOverload (1)"},
	{0x1837fa4c0ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "IOWorkLoop_HandleOverload (2)"},
	{0x1837fbec4ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1837fc080ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1837fcf08ull, 2, {0x5286c017, 0x72a02dd7}, {0x52994017, 0x72a77357}, "IOWorkLoopInit"},
	{0x1837fe9e8ull, 2, {0x5293e017, 0x72a00497}, {0x529c2017, 0x72a0beb7}, "StartTapOutput 100 ms"},
	{0x1837ffcc4ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1837ffd58ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183800280ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x18380532cull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1838067c0ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "HALS_IOContext_Legacy_Impl (1)"},
	{0x183806808ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "HALS_IOContext_Legacy_Impl (2)"},
	{0x183806874ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "HALS_IOContext_Legacy_Impl (3)"},
	{0x1838068bcull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "HALS_IOContext_Legacy_Impl (4)"},
	{0x183808a88ull, 2, {0x52809609, 0x7112c11f}, {0x52986a09, 0x6b09011f}, "IO_Receiver 50 us"},
	{0x183808a94ull, 2, {0x5289f009, 0x72a00249}, {0x529e1009, 0x72a05f49}, "IO_Receiver 50 ms"},
	{0x18380f0d8ull, 2, {0x5286c017, 0x72a02dd7}, {0x52994017, 0x72a77357}, "translate_to_driver_IO_cycle_info"},
	{0x18383392cull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183844a20ull, 1, {0x528bb808}, {0x52a00208}, "HALS_IOClock::Reset 1 ms"},
	{0x1838f2f54ull, 1, {0x528bb808}, {0x52a00208}, "IO_Clock::update_time 1 ms"},
	{0x18392342cull, 2, {0x52809608, 0x7112c29f}, {0x52986a08, 0x6b08029f}, "configure_thread_for_realtime 50 us"},
	{0x183923438ull, 2, {0x5289f009, 0x72a00249}, {0x529e1009, 0x72a05f49}, "configure_thread_for_realtime 50 ms"},
	{0x183965468ull, 2, {0x528a6014, 0x72a000f4}, {0x5285a014, 0x72a02634}, "wait_for_time_to_start 20 ms"},
	{0x1839708c4ull, 2, {0x52854008, 0x72a2aea8}, {0xd2c00068, 0xf2afc228}, "IO_Thread_Realtime::run 15 s"},
	{0x1839d71d8ull, 2, {0x5286c009, 0x72a02dc9}, {0x52994009, 0x72a77349}, "AMCP::Null::Engine"},
	{0x183a09f28ull, 2, TB_RET, {0xd65f03c0, 0xa9bf7bfd}, "AudioConvertHostTimeToNanos"},
	{0x183a09f58ull, 2, TB_RET, {0xd65f03c0, 0xa9bf7bfd}, "AudioConvertNanosToHostTime"},
	{0x183aeb29cull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x183aeb328ull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x183aeb3c0ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183aeb474ull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x183aeb500ull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x183aeb598ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183b45f10ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "HALS_IOContext_MCP_Impl (1)"},
	{0x183b45f78ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "HALS_IOContext_MCP_Impl (2)"},
	{0x183b51120ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183b74a00ull, 2, {0x52854008, 0x72a2aea8}, {0xd2c00068, 0xf2afc228}, "IO_Thread::wait_for_start 15 s"},
	{0x183ba2e34ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183bd1158ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio ×3÷125"},
	{0x183bd127cull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183bd12d0ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183bd13b4ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183bd1438ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183bd1714ull, 1, {0x52800fb9}, {0x52800079}, "CoreAudio ×125÷3"},
	{0x183bd1f38ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183c5be30ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x183c7e200ull, 2, TB_24E6, TB_1E9, "CoreAudio 24e6"},
	{0x183c7e240ull, 2, TB_R24E6, TB_R1E9, "CoreAudio 1/24e6"},
	{0x18ce80670ull, 2, TB_24E6, TB_1E9, "caulk 24e6"},
	{0x192b2d7fcull, 1, {0x52800fb7}, {0x52800077}, "libAudioToolboxUtility.dylib ×125÷3"},
	{0x192b49e14ull, 1, {0x52800fa9}, {0x52800069}, "libAudioToolboxUtility.dylib ×125÷3"},
	{0x19437667cull, 1, {0x52800fb6}, {0x52800076}, "AudioToolbox ×125÷3"},
	{0x194378178ull, 1, {0x52800fa9}, {0x52800069}, "AudioToolbox ×125÷3"},
	{0x194378318ull, 1, {0x52800fa2}, {0x52800062}, "AudioToolbox ×3÷125"},
	{0x1943783f8ull, 1, {0x52800fa8}, {0x52800068}, "AudioToolbox ×125÷3"},
	{0x1943ba184ull, 1, {0x52800fb6}, {0x52800076}, "AudioToolbox ×125÷3"},
	{0x19442759cull, 1, {0x52800fa9}, {0x52800069}, "AudioToolbox ×125÷3"},
	{0x194449068ull, 2, {0xd2dc6c08, 0xf2e82ec8}, {0xd2d9aca8, 0xf2e839a8}, "CAClock::SetInternalTimebase"},
	{0x1944498f0ull, 1, {0x52825808}, {0x52a00068}, "CAClock 200 us"},
	{0x194449954ull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "CAClock 250/500 us"},
	{0x194458904ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "AQMEDevice::IO_DefaultDeviceChanged"}, /* mov w8, #1e9 */
	{0x194464864ull, 1, {0x52800fa9}, {0x52800069}, "AudioToolbox ×125÷3"},
	{0x194479a30ull, 1, {0x52800fb7}, {0x52800077}, "AudioToolbox ×125÷3"},
	{0x194479c0cull, 1, {0x52800fa8}, {0x52800068}, "AudioToolbox ×125÷3"},
	{0x19447b564ull, 2, {0x528d8009, 0x72a05b89}, {0x52928009, 0x72aee6a9}, "HALListener_InternalDeviceState 2 s"},
	{0x194497b38ull, 2, TB_24E6, TB_1E9, "AudioToolbox 24e6"},
	{0x194497bb0ull, 2, TB_R24E6, TB_R1E9, "AudioToolbox 1/24e6"},
	{0x194528088ull, 1, {0x52800fa9}, {0x52800069}, "AudioSession ×125÷3"},
	{0x194528120ull, 1, {0x52800fa9}, {0x52800069}, "AudioSession ×125÷3"},
	{0x19ae85e20ull, 2, TB_R24E6, TB_R1E9, "CoreHaptics 1/24e6"},
	{0x19d1b4828ull, 2, TB_R24E6, TB_R1E9, "GameController 1/24e6"},
	/* add x8, x8, x8, lsl #1; mov x9, #0xbe77 → add x1, x0, x8; b 0x19fc2d5d8 (add x1, x0, x8, lsr #6 の次) */
	{0x19fc2d5b4ull, 2, {0x8b080508, 0xd297cee9}, {0x8b080001, 0x14000008}, "SysexSender::RunTask"},
	{0x19fc39a44ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x19fc3ad88ull, 1, {0x52800fa8}, {0x52800068}, "CoreMIDI ×125÷3"},
	{0x19fc3aea4ull, 1, {0x52800fa8}, {0x52800068}, "CoreMIDI ×125÷3"},
	{0x19fc46e78ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x19fc47024ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x19fc4f7e4ull, 1, {0x5282ee08}, {0x52a00088}, "CoreMIDI FullInit 250 us"},
	{0x19fc4f940ull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "CoreMIDI FullInit 250/500 us"},
	{0x19fc50c24ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x19fc50e64ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x19fc520ccull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "MIDIIOThread 250/500 us"},
	{0x19fc55308ull, 1, {0x52800fb7}, {0x52800077}, "CoreMIDI ×125÷3"},
	{0x19fc55528ull, 1, {0x52800fa8}, {0x52800068}, "CoreMIDI ×125÷3"},
	{0x19fc64770ull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "DriverIOThread 250/500 us"},
	{0x19fc64da8ull, 1, {0x52825808}, {0x52a00068}, "CreateMIDITimerThread 200 us"},
	{0x19fc656a0ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x19fc71198ull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "MIDIInPortThread 250/500 us"},
	{0x19fc72e5cull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "MIDIProcess::createInThread 250/500 us"},
	{0x19fc7a430ull, 1, {0x52800fb6}, {0x52800076}, "CoreMIDI ×125÷3"},
	{0x19fc8b4acull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x19fc8b5a0ull, 1, {0x52800fba}, {0x5280007a}, "CoreMIDI ×125÷3"},
	{0x19fc8c104ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x1c24230f0ull, 2, TB_24E6, TB_1E9, "SampleAnalysis 24e6"},
	{0x2268111c4ull, 1, {0x52800fb8}, {0x52800078}, "AVFAudio ×125÷3"},
	{0x22681150cull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x22681f6fcull, 1, {0x52800fb8}, {0x52800078}, "AVFAudio ×125÷3"},
	{0x22681f8d0ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x2268384e0ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x22685df88ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x22686afacull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x22686b348ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x22687e7fcull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x22688c870ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x22688c948ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x22688ca24ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x22688caf4ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x2268bb62cull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x2268d47f8ull, 2, TB_R24E6, TB_R1E9, "AVFAudio 1/24e6"},
	{0x2268d4800ull, 2, TB_24E6, TB_1E9, "AVFAudio 24e6"},
	{0x227ae793cull, 1, {0x52800fa9}, {0x52800069}, "CoreAudioKit ×125÷3"},
	{0x227ae95c4ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudioKit ×125÷3"},
	{0x22c042944ull, 1, {0x52800fa9}, {0x52800069}, "PHASE ×125÷3"},
	{0x22c047558ull, 1, {0x52800fa9}, {0x52800069}, "PHASE ×125÷3"},
	{0x22c157e64ull, 1, {0x52800fa9}, {0x52800069}, "PHASE ×125÷3"},
	{0x22c1bcdfcull, 1, {0x52800fa9}, {0x52800069}, "PHASE ×125÷3"},
	{0x22c275528ull, 2, TB_R24E6, TB_R1E9, "PHASE 1/24e6"},
	{0x22c2755a0ull, 2, TB_24E6, TB_1E9, "PHASE 24e6"},
	{0x235dc5de8ull, 2, TB_24E6, TB_1E9, "AudioDSPGraph 24e6"},
	{0x235ed4360ull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x235ed4434ull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x235ed453cull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x235ed4654ull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x235ed4704ull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x235ed47b0ull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x235f19bb4ull, 1, {0x52800fa9}, {0x52800069}, "AudioSessionServer ×125÷3"},
	{0x235f19c38ull, 1, {0x52800fa9}, {0x52800069}, "AudioSessionServer ×125÷3"},
	{0x27b882d30ull, 2, TB_R24E6, TB_R1E9, "VoiceProcessor 1/24e6"},
	{0x27b882ed0ull, 2, TB_24E6, TB_1E9, "VoiceProcessor 24e6"},
	/* 0x2859709a0: b.hi; mov x9, #0x5555555555555555; cmp x8, x9; b.lo → b.hi; mov x21, x8; b 0x2859708b0 (cmp w5, #3。÷125 の後の合流) */
	{0x2859709a0ull, 4, {0x54fff928, 0xb200f3e9, 0xeb09011f, 0x540006a3}, {0x54fff928, 0xaa0803f5, 0x17ffffc2, 0x540006a3}, "swift_dispatchEnqueueWithDeadline"},
	{0x288cbac08ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudioKit ×125÷3"},
	{0x288cbc690ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudioKit ×125÷3"},
	{0x289245d98ull, 2, TB_R24E6, TB_R1E9, "GameController 1/24e6 (2)"},
};

/*
 * macOS 27.3 (26C62、IPSW) の arm64e のキャッシュの表。UUID で選ぶ (tb_fixes とは混ぜない: 26 の側は「表の全部が当たったか」で見ているので)。
 * ydkproc の tb_fix、aottool の direct map、arch 層 (ydk_a64_tbfix_k) と ydkd-xnu の影が、下の tb_table で選ぶ。命令を直すページは .dmaot から外して作る (aottool) ので、命令の所を増やしたら build-dmap をやり直す
 */
static const uint8_t tb_uuid_26C62[16] __attribute__((unused)) = {0xe5, 0xc0, 0x38, 0xad, 0x82, 0x0a, 0x3c, 0xd0, 0xb4, 0xac, 0x96, 0x28, 0x03, 0xb1, 0xed, 0xb0};
/* macOS 27.3.1 (26C91、IPSW): tb_fixes_26C62 の全 141 か所が同一 VA・同一バイト列で一致することを確認済み */
static const uint8_t tb_uuid_26C91[16] __attribute__((unused)) = {0xb2, 0x4f, 0x50, 0xe5, 0xa1, 0x50, 0x3a, 0xf6, 0x84, 0xdf, 0xd7, 0x6c, 0x8a, 0xe3, 0xbe, 0x44};
static const struct tb_fix tb_fixes_26C62[] __attribute__((unused)) = {
	/* 命令の並びは 25G342 と同じで、番地だけ違う。b の先は 0x1846aeb4c (cmp w5, #3) */
	{0x1846aec3cull, 4, {0x54fff928, 0xb200f3e9, 0xeb09011f, 0x540006a3}, {0x54fff928, 0xaa0803f5, 0x17ffffc2, 0x540006a3}, "swift_dispatchEnqueueWithDeadline"},
	/*
	 * オーディオの一式。coreaudiod も arm64 なので、サーバー側の CoreAudio の整数の 24e6 も直す: 時計の換算の要る相手 (x86_64 のアプリとドライバー) との
	 * 比 (24e6·numer/denom ÷ 上の double の 24e6) を取る所で、この移植では両方ともナノ秒なので、1e9 に揃えて 1 にする。kdebug に渡すだけの 24e6 はそのまま
	 */
	{0x19ee8d9b0ull, 1, {0x52800fa9}, {0x52800069}, "AudioToolboxCore ×125÷3"},
	{0x19ef46a24ull, 2, {0x5286c00a, 0x72a02dca}, {0x5299400a, 0x72a7734a}, "CAShouldEmitRateLimitedRTErrorLog"},
	{0x19ef79c00ull, 2, TB_24E6, TB_1E9, "AudioToolboxCore 24e6"},
	{0x19ef7a070ull, 2, TB_R24E6, TB_R1E9, "AudioToolboxCore 1/24e6"},
	{0x19ff60c58ull, 2, TB_24E6, TB_1E9, "caulk 24e6"},
	{0x1a42ec5fcull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a4457d70ull, 2, {0x5293e018, 0x72a00498}, {0x529c2018, 0x72a0beb8}, "StartTapOutput 100 ms"},
	{0x1a445b1bcull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a445b458ull, 2, {0x5286c016, 0x72a02dd6}, {0x52994016, 0x72a77356}, "HALS_IOContext_Legacy_Impl (1)"},
	{0x1a445dbbcull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "HALS_IOContext_Legacy_Impl (2)"},
	{0x1a445dbf8ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "HALS_IOContext_Legacy_Impl (3)"},
	{0x1a445dc68ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "HALS_IOContext_Legacy_Impl (4)"},
	{0x1a445dca4ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "HALS_IOContext_Legacy_Impl (5)"},
	{0x1a4464710ull, 2, {0x5293e01a, 0x72a0049a}, {0x529c201a, 0x72a0beba}, "BlockStartOnTapStart 100 ms"},
	{0x1a446fe08ull, 2, {0x52809609, 0x7112c11f}, {0x52986a09, 0x6b09011f}, "IO_Receiver 50 us"},
	{0x1a446fe14ull, 2, {0x5289f009, 0x72a00249}, {0x529e1009, 0x72a05f49}, "IO_Receiver 50 ms"},
	{0x1a4499a68ull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x1a44ab62cull, 1, {0x528bb808}, {0x52a00208}, "HALS_IOClock::Reset 1 ms"},
	{0x1a4549930ull, 1, {0x528bb808}, {0x52a00208}, "IO_Clock::update_time 1 ms"},
	{0x1a45794ecull, 2, {0x52809608, 0x7112c29f}, {0x52986a08, 0x6b08029f}, "configure_thread_for_realtime 50 us"},
	{0x1a45794f8ull, 2, {0x5289f009, 0x72a00249}, {0x529e1009, 0x72a05f49}, "configure_thread_for_realtime 50 ms"},
	{0x1a45bf420ull, 2, {0x528a6014, 0x72a000f4}, {0x5285a014, 0x72a02634}, "wait_for_time_to_start 20 ms"},
	{0x1a45c707cull, 2, {0x52854008, 0x72a2aea8}, {0xd2c00068, 0xf2afc228}, "IO_Thread_Realtime::run 15 s"},
	{0x1a463c804ull, 2, {0x5286c009, 0x72a02dc9}, {0x52994009, 0x72a77349}, "AMCP::Null::Engine"},
	{0x1a4756258ull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x1a475631cull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x1a47563ecull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a47564d8ull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x1a4756594ull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x1a4756664ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a47a3078ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a47c3028ull, 2, {0x52854008, 0x72a2aea8}, {0xd2c00068, 0xf2afc228}, "IO_Thread::wait_for_start 15 s"},
	{0x1a47f3128ull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x1a48227fcull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio ×3÷125"},
	{0x1a4822924ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a482298cull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a4822a34ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a4822ae0ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a4822b88ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a4822decull, 1, {0x52800fb9}, {0x52800079}, "CoreAudio ×125÷3"},
	{0x1a4823610ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a48b8a20ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a48df730ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a48e0918ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "IOWorkLoop_HandleOverload (1)"},
	{0x1a48e09a8ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "IOWorkLoop_HandleOverload (2)"},
	{0x1a48e0d28ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a48e0f18ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a48e16ecull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio ×125÷3"},
	{0x1a48e2460ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a48e258cull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a48e2b44ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a48e61d0ull, 2, {0x5286c017, 0x72a02dd7}, {0x52994017, 0x72a77357}, "translate_to_driver_IO_cycle_info"},
	{0x1a48f59fcull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio ×125÷3"},
	{0x1a48f6304ull, 2, TB_RET, {0xd65f03c0, 0xa9bf7bfd}, "AudioConvertHostTimeToNanos"},
	{0x1a48f6334ull, 2, TB_RET, {0xd65f03c0, 0xa9bf7bfd}, "AudioConvertNanosToHostTime"},
	{0x1a4960510ull, 2, TB_24E6, TB_1E9, "CoreAudio 24e6"},
	{0x1a4960558ull, 2, TB_R24E6, TB_R1E9, "CoreAudio 1/24e6"},
	{0x1ae2d8b84ull, 1, {0x52800fb6}, {0x52800076}, "AudioToolbox ×125÷3"},
	{0x1ae2da43cull, 1, {0x52800fa8}, {0x52800068}, "AudioToolbox ×125÷3"},
	{0x1ae31f550ull, 1, {0x52800fb6}, {0x52800076}, "AudioToolbox ×125÷3"},
	{0x1ae3ad640ull, 2, {0xd2dc6c08, 0xf2e82ec8}, {0xd2d9aca8, 0xf2e839a8}, "CAClock::SetInternalTimebase"},
	{0x1ae3ae9b0ull, 1, {0x52825808}, {0x52a00068}, "CAClock 200 us"},
	{0x1ae3aea1cull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "CAClock 250/500 us"},
	{0x1ae3b8c34ull, 2, {0x5286c008, 0x72a02dc8}, {0x52994008, 0x72a77348}, "AQMEDevice::IO_DefaultDeviceChanged"},
	{0x1ae3c7ba0ull, 1, {0x52800fa9}, {0x52800069}, "AudioToolbox ×125÷3"},
	{0x1ae3c9964ull, 1, {0x52800fa9}, {0x52800069}, "AudioToolbox ×125÷3"},
	{0x1ae3d86e8ull, 1, {0x52800fa8}, {0x52800068}, "AudioToolbox ×125÷3"},
	{0x1ae3d87bcull, 1, {0x52800fb7}, {0x52800077}, "AudioToolbox ×125÷3"},
	{0x1ae3e225cull, 2, {0x528d8009, 0x72a05b89}, {0x52928009, 0x72aee6a9}, "HALListener_InternalDeviceState 2 s"},
	{0x1ae3ff7a0ull, 1, {0x52800fa9}, {0x52800069}, "AudioToolbox ×125÷3"},
	{0x1ae3ff940ull, 1, {0x52800fa2}, {0x52800062}, "AudioToolbox ×3÷125"},
	{0x1ae40937cull, 1, {0x52800fa9}, {0x52800069}, "AudioToolbox ×125÷3"},
	{0x1ae415940ull, 2, TB_24E6, TB_1E9, "AudioToolbox 24e6"},
	{0x1ae4159c0ull, 2, TB_R24E6, TB_R1E9, "AudioToolbox 1/24e6"},
	{0x1b4bebe58ull, 1, {0x52800fb8}, {0x52800078}, "AVFAudio ×125÷3"},
	{0x1b4bec1a0ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4c056c0ull, 1, {0x52800fb8}, {0x52800078}, "AVFAudio ×125÷3"},
	{0x1b4c0588cull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4c14748ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4c3d2b0ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4c4af3cull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4c4b2bcull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4c56978ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4c650d8ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4c651b0ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4c6528cull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4c6535cull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4c92b98ull, 1, {0x52800fa9}, {0x52800069}, "AVFAudio ×125÷3"},
	{0x1b4cb0698ull, 2, TB_R24E6, TB_R1E9, "AVFAudio 1/24e6"},
	{0x1b4cb06a0ull, 2, TB_24E6, TB_1E9, "AVFAudio 24e6"},
	{0x1bf19926cull, 1, {0x52800fa9}, {0x52800069}, "AudioSession ×125÷3"},
	{0x1bf199304ull, 1, {0x52800fa9}, {0x52800069}, "AudioSession ×125÷3"},
	{0x1ce08ff84ull, 2, {0x8b080508, 0xd297cee9}, {0x8b080001, 0x14000008}, "SysexSender::RunTask"}, /* b の先は 0x1ce08ffa8 */
	{0x1ce09c510ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x1ce09d974ull, 1, {0x52800fa8}, {0x52800068}, "CoreMIDI ×125÷3"},
	{0x1ce09da0cull, 1, {0x52800fa8}, {0x52800068}, "CoreMIDI ×125÷3"},
	{0x1ce0a9188ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x1ce0a932cull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x1ce0b0248ull, 1, {0x5282ee08}, {0x52a00088}, "CoreMIDI FullInit 250 us"},
	{0x1ce0b0398ull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "CoreMIDI FullInit 250/500 us"},
	{0x1ce0b1580ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x1ce0b17b4ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x1ce0b3c70ull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "MIDIIOThread 250/500 us"},
	{0x1ce0b656cull, 1, {0x52800fa8}, {0x52800068}, "CoreMIDI ×125÷3"},
	{0x1ce0b6640ull, 1, {0x52800fb7}, {0x52800077}, "CoreMIDI ×125÷3"},
	{0x1ce0c5becull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "DriverIOThread 250/500 us"},
	{0x1ce0c5e30ull, 1, {0x52825808}, {0x52a00068}, "CreateMIDITimerThread 200 us"},
	{0x1ce0c9138ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x1ce0d2d84ull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "MIDIInPortThread 250/500 us"},
	{0x1ce0d3a54ull, 2, {0x5282ee02, 0x5285dc03}, {0x52a00082, 0x52a00103}, "MIDIProcess::createInThread 250/500 us"},
	{0x1ce0db68cull, 1, {0x52800fb6}, {0x52800076}, "CoreMIDI ×125÷3"},
	{0x1ce0eb208ull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x1ce0eb2fcull, 1, {0x52800fba}, {0x5280007a}, "CoreMIDI ×125÷3"},
	{0x1ce0ec05cull, 1, {0x52800fa9}, {0x52800069}, "CoreMIDI ×125÷3"},
	{0x205a96610ull, 2, TB_24E6, TB_1E9, "SampleAnalysis 24e6"},
	{0x2120cda50ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudioKit ×125÷3"},
	{0x2120cf650ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudioKit ×125÷3"},
	{0x2178c6750ull, 1, {0x52800fa9}, {0x52800069}, "AudioDSPGraph ×125÷3"},
	{0x2178c67a0ull, 1, {0x52800fa9}, {0x52800069}, "AudioDSPGraph ×125÷3"},
	{0x2178cfe38ull, 2, TB_24E6, TB_1E9, "AudioDSPGraph 24e6"},
	{0x239a67ea0ull, 1, {0x52800fa9}, {0x52800069}, "AudioSessionServer ×125÷3"},
	{0x239a67f24ull, 1, {0x52800fa9}, {0x52800069}, "AudioSessionServer ×125÷3"},
	{0x23a0dcbc8ull, 2, TB_R24E6, TB_R1E9, "VoiceProcessor 1/24e6"},
	{0x23a0dcd60ull, 2, TB_24E6, TB_1E9, "VoiceProcessor 24e6"},
	{0x23ba5e1bcull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x23ba5e290ull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x23ba5e398ull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x23ba5e4b0ull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x23ba5e560ull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x23ba5e60cull, 1, {0x52800fa2}, {0x52800062}, "AudioServerDriverTransports_IOA2 ×3÷125"},
	{0x257a90460ull, 2, TB_R24E6, TB_R1E9, "CoreHaptics 1/24e6"},
	{0x25c8c9b38ull, 1, {0x52800fa9}, {0x52800069}, "PHASE ×125÷3"},
	{0x25c8ce110ull, 1, {0x52800fa9}, {0x52800069}, "PHASE ×125÷3"},
	{0x25c9ea148ull, 1, {0x52800fa9}, {0x52800069}, "PHASE ×125÷3"},
	{0x25ca4af08ull, 1, {0x52800fa9}, {0x52800069}, "PHASE ×125÷3"},
	{0x25cb46700ull, 2, TB_R24E6, TB_R1E9, "PHASE 1/24e6"},
	{0x25cb46758ull, 2, TB_24E6, TB_1E9, "PHASE 24e6"},
	{0x28fd880c0ull, 2, TB_R24E6, TB_R1E9, "GameControllerServer 1/24e6"},
	{0x2bfac5c90ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudioKit ×125÷3"},
	{0x2bfac76acull, 1, {0x52800fa9}, {0x52800069}, "CoreAudioKit ×125÷3"},
};

/*
 * iOS 27 のシミュレーターのキャッシュ (dyld_sim_shared_cache_arm64。Xcode 27.3 のランタイム) の表。dyld_sim がファイルから mmap で置く (共有領域ではない) ので、
 * ydkproc が置いた後に、__TEXT の mapping の長さと UUID で選んで直す (a64run.c の tb_mapped)。直さないと Task.sleep がすぐ戻り、homed (「30 分後」の予約を
 * 毎秒 1,000 回)、axassetsd、suggestd、parsecd が空回りして、シミュレーターを起こしている間ずっと CPU が 100% だった (2026-12-24)。
 * まだ: オーディオの一式 (24e6 と ×125÷3 が AudioToolboxCore などにある)
 */
#define TB_SIM_VA 0x1c0000000ull
#define TB_SIM_TEXT 0x614b0000ull /* 1 つ目の mapping の長さ */
static const uint8_t tb_uuid_sim27[16] __attribute__((unused)) = {0x28, 0x14, 0x46, 0x8a, 0xfb, 0xe5, 0x36, 0x8d, 0xb4, 0xe9, 0x3e, 0xd0, 0xf3, 0x91, 0x18, 0x8b};
static const struct tb_fix tb_fixes_sim27[] __attribute__((unused)) = {
	/* b の先は 0x1c157d3b4 (cmp w5, #3) */
	{0x1c157d49cull, 4, {0x54fff968, 0xb200f3e9, 0xeb09011f, 0x54000663}, {0x54fff968, 0xaa0803f5, 0x17ffffc4, 0x54000663}, "iOS swift_dispatchEnqueueWithDeadline"},
};

/* 共有キャッシュの UUID (本体のファイルの 0x58) から表を選ぶ */
__attribute__((unused)) static const struct tb_fix *tb_table(const uint8_t *uuid, unsigned *n)
{
	int k0 = 0;
	while (k0 < 16 && uuid[k0] == tb_uuid_sim27[k0])
		k0++;
	if (k0 == 16) {
		*n = sizeof(tb_fixes_sim27) / sizeof(tb_fixes_sim27[0]);
		return tb_fixes_sim27;
	}
	int k1 = 0;
	while (k1 < 16 && uuid[k1] == tb_uuid_26C62[k1])
		k1++;
	int k2 = 0;
	while (k2 < 16 && uuid[k2] == tb_uuid_26C91[k2])
		k2++;
	if (k1 == 16 || k2 == 16) {
		*n = sizeof(tb_fixes_26C62) / sizeof(tb_fixes_26C62[0]);
		return tb_fixes_26C62;
	}
	*n = sizeof(tb_fixes) / sizeof(tb_fixes[0]);
	return tb_fixes;
}

#endif
