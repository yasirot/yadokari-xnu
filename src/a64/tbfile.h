/*
 * SPDX-License-Identifier: MIT
 *
 * 共有キャッシュに入っていない Mach-O (ディスクの上のファイル) の中の、24 MHz の決め打ちの直し (tbfix.h の続き)。
 * AudioQueue と AVAudioEngine が使う出力のユニット (AUHAL) は CoreAudio.component にあり、装置の周が抜けた時に、抜けた時間を ×125÷3 して読み飛ばす長さを決める。
 * 直さないと 41.7 倍飛ぶ (100 ms 止まると 4 秒。tests/a64/tskip.c)。
 *
 * ydkproc は、arm64 のプロセスが __TEXT を mmap した後に、長さと LC_UUID で選んで、tbfix.h と同じ手順 (VM_PROT_COPY の写し) で直す。番地は Mach-O の頭から。
 * 選ぶのは arm64e (cpusubtype 2) の分だけ。表は、命令の並びを確かめて作った (探し方は 24e6 と 1/24e6 の定数、128 ビットの ×125÷3 と ×3÷125)
 */
#pragma once
/* tbfix.h の struct tb_fix と TB_… を使うので、先に tbfix.h を読んでおく */

struct tb_file {
	uint8_t uuid[16];
	uint32_t text; /* __TEXT の長さ (mmap の長さ) */
	uint32_t n;
	const struct tb_fix *fx;
};

/* macOS 26 (25G342) の CoreAudio.component */
static const struct tb_fix tb_CoreAudio_26[] = {
	{0xd454ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0xd484ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0xd4a8ull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio.component ×125÷3"},
	{0x14e38ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0x14e88ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0x47b28ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0x51a84ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio.component ×125÷3"},
	{0x60b44ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0x60e40ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0x61798ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0xe5a38ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0x1125e8ull, 2, TB_24E6, TB_1E9, "CoreAudio.component 24e6"},
	{0x112fa8ull, 2, TB_R24E6, TB_R1E9, "CoreAudio.component 1/24e6"},
};

/* macOS 26 (25G342) の AudioDSP.component */
static const struct tb_fix tb_AudioDSP_26[] = {
	{0xa03b0ull, 1, {0x52800fa9}, {0x52800069}, "AudioDSP.component ×125÷3"},
	{0x5973b4ull, 1, {0x52800fa9}, {0x52800069}, "AudioDSP.component ×125÷3"},
	{0x6b4d98ull, 2, TB_R24E6, TB_R1E9, "AudioDSP.component 1/24e6"},
	{0x6b5308ull, 2, TB_24E6, TB_1E9, "AudioDSP.component 24e6"},
};

/* macOS 27.3 (26C62) の CoreAudio.component */
static const struct tb_fix tb_CoreAudio_27[] = {
	{0xa26cull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0xa29cull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0xa2c0ull, 1, {0x52800fa8}, {0x52800068}, "CoreAudio.component ×125÷3"},
	{0xbb54cull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0xcacd4ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio.component ×125÷3"},
	{0xdaeccull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0xdaf1cull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0xe7d64ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0xea7b4ull, 1, {0x52800fa9}, {0x52800069}, "CoreAudio.component ×125÷3"},
	{0xf26f0ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0xf29f4ull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0xf333cull, 1, {0x52800fa2}, {0x52800062}, "CoreAudio.component ×3÷125"},
	{0x123538ull, 2, TB_24E6, TB_1E9, "CoreAudio.component 24e6"},
	{0x123f30ull, 2, TB_R24E6, TB_R1E9, "CoreAudio.component 1/24e6"},
};

/* macOS 27.3 (26C62) の AudioDSP.component */
static const struct tb_fix tb_AudioDSP_27[] = {
	{0x305538ull, 1, {0x52800fa9}, {0x52800069}, "AudioDSP.component ×125÷3"},
	{0x40e860ull, 1, {0x52800fa9}, {0x52800069}, "AudioDSP.component ×125÷3"},
	{0x5d4798ull, 2, TB_R24E6, TB_R1E9, "AudioDSP.component 1/24e6"},
	{0x5d5a78ull, 2, TB_24E6, TB_1E9, "AudioDSP.component 24e6"},
};

/*
 * iOS 27.3.1 (24C101) の VirtualAudio.plugin (audiomxd の HAL の plug-in。どこへ鳴らすかを決める)。
 * 「なし」の 2 つは時刻の直しではない。kern.hv_vmm_present が 1 で、/product に product-id が無いので、VirtualAudio は機種を仮想の iPhone (196) と見て、
 * マイクの設定を作らない (Input processing disabled)。ところが webcam (AVGestalt) と cinematic (iPhone で AcousticID が 8016 以上) の録音はできると答えるので、
 * 無い設定を求めて "Need valid DSPConfig for webcam recording" の例外になり、初期化が丸ごと失敗して装置が 1 つも使われない (音が出ない)。
 * マイクは無いので、どちらも「できない」にする (できない機種では設定は NULL のままで、それが通る道)
 */
static const struct tb_fix tb_VirtualAudio_ios27[] = {
	{0x959f0ull, 1, {0x52800fa9}, {0x52800069}, "VirtualAudio ×125÷3"},
	{0x12fc64ull, 1, {0x52800fa8}, {0x52800068}, "VirtualAudio ×125÷3"},
	{0x16e87cull, 1, {0xaa0003f7}, {0x52800017}, "VirtualAudio webcam recording なし"}, /* mov w23, #0 */
	{0x210ad0ull, 1, {0x52800fa9}, {0x52800069}, "VirtualAudio ×125÷3"},
	{0x2b98a0ull, 1, {0x52800fb8}, {0x52800078}, "VirtualAudio ×125÷3"},
	{0x2e51b4ull, 1, {0x52800fa9}, {0x52800069}, "VirtualAudio ×125÷3"},
	{0x334008ull, 1, {0x1a9f97e8}, {0x52800008}, "VirtualAudio cinematic recording なし"}, /* mov w8, #0。答えを作る所 (聞く所は 3 つある) */
	{0x3ca364ull, 1, {0x52800fa9}, {0x52800069}, "VirtualAudio ×125÷3"},
	{0x3ca4c8ull, 1, {0x52800fbb}, {0x5280007b}, "VirtualAudio ×125÷3"},
	{0x403f9cull, 1, {0x52800fa8}, {0x52800068}, "VirtualAudio ×125÷3"},
	{0x4ee55cull, 1, {0x52800fa9}, {0x52800069}, "VirtualAudio ×125÷3"},
	{0x632a48ull, 2, TB_24E6, TB_1E9, "VirtualAudio 24e6"},
};

static const struct tb_file tb_files[] = {
	{{0xe3, 0xe9, 0x55, 0x2e, 0x51, 0xad, 0x34, 0x95, 0x91, 0xfb, 0x6e, 0x8b, 0xc4, 0x7a, 0xaf, 0xf2}, 0x13c000, sizeof tb_CoreAudio_26 / sizeof *tb_CoreAudio_26, tb_CoreAudio_26}, /* 26 (25G342) CoreAudio */
	{{0x9d, 0x1b, 0xce, 0x01, 0x80, 0xc9, 0x37, 0x77, 0x9c, 0xd9, 0x33, 0x80, 0x61, 0x6c, 0xc9, 0x5f}, 0x764000, sizeof tb_AudioDSP_26 / sizeof *tb_AudioDSP_26, tb_AudioDSP_26}, /* 26 (25G342) AudioDSP */
	{{0xb2, 0x46, 0x44, 0x3d, 0x74, 0x26, 0x32, 0x8e, 0xae, 0xe5, 0xd4, 0x1a, 0x73, 0x45, 0x18, 0xbd}, 0x148000, sizeof tb_CoreAudio_27 / sizeof *tb_CoreAudio_27, tb_CoreAudio_27}, /* 27.3 (26C62) CoreAudio */
	{{0x78, 0xd9, 0x18, 0xb3, 0x7c, 0x36, 0x32, 0xf5, 0xa1, 0x1c, 0xd7, 0xd6, 0x13, 0x10, 0xf5, 0xcc}, 0x6ac000, sizeof tb_AudioDSP_27 / sizeof *tb_AudioDSP_27, tb_AudioDSP_27}, /* 27.3 (26C62) AudioDSP */
	{{0x69, 0xd5, 0xc6, 0x3b, 0x10, 0xda, 0x32, 0x5c, 0x82, 0x00, 0x99, 0xa6, 0xec, 0x8c, 0xd4, 0x52}, 0x744000, sizeof tb_VirtualAudio_ios27 / sizeof *tb_VirtualAudio_ios27, tb_VirtualAudio_ios27}, /* iOS 27.3.1 (24C101) VirtualAudio */
};
