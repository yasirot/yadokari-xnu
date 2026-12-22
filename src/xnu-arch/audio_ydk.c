/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: オーディオ (ydkd-xnu の --audio。host.h の YDK_INGEST_AUDIO)。
 *
 * yadokari-xnu のオーディオの kext (src/kexts/ydkaudio、IOAudioEngine の子クラス) が呼ぶ。音は、kext の輪 (カーネルのメモリ) をホストの
 * スレッドが直に読み書きするので、ここを通るのは、始める、止める、時計を合わせる、音量だけ。
 * kext からはカーネルの記号として見えるように、KPI の symbol set (com.apple.kpi.libkern。tools/wsl/mkkexts.py) に載せる
 */
#include <stdint.h>
#include <string.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;

uint32_t ydk_audio_present(void);
int ydk_audio_start(uint32_t stream, void *buf, uint32_t frames, uint32_t rate, uint32_t channels);
void ydk_audio_stop(uint32_t stream);
void ydk_audio_sync(uint32_t stream, uint64_t ns);
void ydk_audio_gain(uint32_t stream, int32_t db_fixed, int muted);
uint64_t ydk_audio_done(uint32_t stream);

static struct ydk_audio_ring rings[YDK_AUDIO_NSTREAMS];

/* YDK_AUDIO_HAS_* のビット。無ければ 0 (前のホストは詰め物の 0) */
uint32_t
ydk_audio_present(void)
{
	return ydk_host->code_ingest ? ydk_host->audio_present : 0;
}

static int64_t
audio_call(uint32_t op, uint32_t stream, uint64_t a, uint64_t b)
{
	if (stream >= YDK_AUDIO_NSTREAMS || !(ydk_audio_present() & (1u << stream))) {
		return -1;
	}
	return ydk_host->code_ingest(YDK_INGEST_AUDIO, op, stream, a, b);
}

int
ydk_audio_start(uint32_t stream, void *buf, uint32_t frames, uint32_t rate, uint32_t channels)
{
	if (stream >= YDK_AUDIO_NSTREAMS) {
		return -1;
	}
	struct ydk_audio_ring *r = &rings[stream];
	memset(r, 0, sizeof(*r));
	r->buf = ydk_host_addr((unsigned long long)(uintptr_t)buf);
	r->frames = frames;
	r->rate = rate;
	r->channels = channels;
	return audio_call(YDK_AUDIO_START, stream, ydk_host_addr((unsigned long long)(uintptr_t)r), 0) == 0 ? 0 : -1;
}

/* 戻った後、ホストは輪に触らない */
void
ydk_audio_stop(uint32_t stream)
{
	(void)audio_call(YDK_AUDIO_STOP, stream, 0, 0);
}

/* 今は、始めてから ns ナノ秒 */
void
ydk_audio_sync(uint32_t stream, uint64_t ns)
{
	(void)audio_call(YDK_AUDIO_SYNC, stream, ns, 0);
}

void
ydk_audio_gain(uint32_t stream, int32_t db_fixed, int muted)
{
	(void)audio_call(YDK_AUDIO_GAIN, stream, (uint64_t)(uint32_t)db_fixed, muted ? 1 : 0);
}

/* ホストが読み終わった (入力なら書き終わった) フレームの数 */
uint64_t
ydk_audio_done(uint32_t stream)
{
	return stream < YDK_AUDIO_NSTREAMS ? __atomic_load_n(&rings[stream].done, __ATOMIC_ACQUIRE) : 0;
}
