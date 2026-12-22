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

static const struct tb_file tb_files[] = {
	{{0xe3, 0xe9, 0x55, 0x2e, 0x51, 0xad, 0x34, 0x95, 0x91, 0xfb, 0x6e, 0x8b, 0xc4, 0x7a, 0xaf, 0xf2}, 0x13c000, sizeof tb_CoreAudio_26 / sizeof *tb_CoreAudio_26, tb_CoreAudio_26}, /* 26 (25G342) CoreAudio */
	{{0x9d, 0x1b, 0xce, 0x01, 0x80, 0xc9, 0x37, 0x77, 0x9c, 0xd9, 0x33, 0x80, 0x61, 0x6c, 0xc9, 0x5f}, 0x764000, sizeof tb_AudioDSP_26 / sizeof *tb_AudioDSP_26, tb_AudioDSP_26}, /* 26 (25G342) AudioDSP */
	{{0xb2, 0x46, 0x44, 0x3d, 0x74, 0x26, 0x32, 0x8e, 0xae, 0xe5, 0xd4, 0x1a, 0x73, 0x45, 0x18, 0xbd}, 0x148000, sizeof tb_CoreAudio_27 / sizeof *tb_CoreAudio_27, tb_CoreAudio_27}, /* 27.3 (26C62) CoreAudio */
	{{0x78, 0xd9, 0x18, 0xb3, 0x7c, 0x36, 0x32, 0xf5, 0xa1, 0x1c, 0xd7, 0xd6, 0x13, 0x10, 0xf5, 0xcc}, 0x6ac000, sizeof tb_AudioDSP_27 / sizeof *tb_AudioDSP_27, tb_AudioDSP_27}, /* 27.3 (26C62) AudioDSP */
};
