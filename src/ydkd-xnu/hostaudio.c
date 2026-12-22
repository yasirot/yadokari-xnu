/*
 * SPDX-License-Identifier: MIT
 *
 * オーディオ (ydkd-xnu の --audio と --audio-in。hostaudio.h)。
 *
 * ゲストの kext の輪 (48 kHz、2 チャンネル、float。カーネルのメモリなので、このプロセスから直に読める) を、WASAPI の共有モードで鳴らす。
 *
 * 時計が 2 つある: 輪はゲストの mach_absolute_time で進み、Windows の装置は自分の水晶で進む。差は 1 秒に数フレームなので、読む速さを
 * わずかに変えて (最大 ±0.3%、4 点の補間)、輪の頭から YDK_AUDIO_OUT_LAG だけ遅れた所を読み続ける。飛んだり離れすぎたりした時だけ、読む所を置き直す。
 * マイクは逆向きで、録れた音を輪の頭の YDK_AUDIO_IN_LAG 手前まで書く。
 *
 * 装置は、ゲストが鳴らして (録って) いる間だけ開く。既定の装置が替わったら開き直し、装置が無い間は時計どおりに読むだけ (ゲストの再生は止まらない)。
 * マイクは --audio-in の時だけゲストに見える
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../xnu-arch/include/ydk_xnu/host.h"
#include "elog.h"
#include "hostaudio.h"

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

#define RATE 48000
#define CH 2
#define CHUNK 2400          /* 1 度に作る最大のフレーム (50 ms) */
#define JUMP 2400.0         /* 目当てからこれより離れたら置き直す */
#define FIFO 8192           /* マイク: 録れた音の溜め (2 のべき) */

static const GUID ydk_CLSID_MMDeviceEnumerator = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
static const GUID ydk_IID_IMMDeviceEnumerator = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
static const GUID ydk_IID_IAudioClient = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const GUID ydk_IID_IAudioRenderClient = {0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}};
static const GUID ydk_IID_IAudioCaptureClient = {0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}};
static const GUID ydk_SUBTYPE_FLOAT = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

struct astream {
	SRWLOCK lock;                 /* 下の全部。輪に触る間は持つ (STOP は、持てた = もう触っていない) */
	struct ydk_audio_ring *ring;  /* NULL なら止まっている */
	HANDLE thread, wake;
	uint32_t gen;                 /* START のたびに増える */
	double at;                    /* anchor の時の、輪の頭のフレーム */
	LONGLONG anchor;              /* QueryPerformanceCounter */
	double pos;                   /* 次に読む (マイクは書く) フレーム */
	double err;                   /* 目当てとの差のならし */
	int seated;                   /* pos を決めた */
	float want, gain;             /* 音量 (倍率): 頼まれたものと、今のもの */
	/* 記録 */
	uint64_t frames, seats, peak_frames;
	float peak;
	/* マイク */
	float fifo[FIFO][CH];
	uint64_t fw;                  /* 溜めに書いた数 */
	double fr;                    /* 溜めから読んだ所 */
};

static struct astream st[YDK_AUDIO_NSTREAMS] = {
	{.lock = SRWLOCK_INIT, .want = 1, .gain = 1},
	{.lock = SRWLOCK_INIT, .want = 1, .gain = 1},
};
static uint32_t present;
static LONGLONG qpf;
static FILE *dump;

static LONGLONG qpc(void)
{
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return t.QuadPart;
}

void hostaudio_enable(uint32_t bits)
{
	present |= bits;
}

uint32_t hostaudio_present(void)
{
	return present;
}

/* 輪の頭 (今、鳴っているはずのフレーム)。ロックを持って呼ぶ */
static double head(const struct astream *s, LONGLONG now)
{
	return s->at + (double)(now - s->anchor) * s->ring->rate / (double)qpf;
}

/* 4 点の補間 (Catmull-Rom)。t は p1 から p2 への 0〜1 */
static inline float cubic(float p0, float p1, float p2, float p3, float t)
{
	return p1 + 0.5f * t * (p2 - p0 + t * (2 * p0 - 5 * p1 + 4 * p2 - p3 + t * (3 * (p1 - p2) + p3 - p0)));
}

/* 目当てとの差 err (フレーム) から、進める速さ。2 秒ほどで追いつく */
static double pace(struct astream *s, double err)
{
	s->err += (err - s->err) * 0.02;
	double r = s->err / (2.0 * RATE);
	return 1 + (r > 0.003 ? 0.003 : r < -0.003 ? -0.003 : r);
}

/* 出力: 装置に渡す n フレームを作る。止まっていれば無音 */
static void render(struct astream *s, float *out, uint32_t n)
{
	AcquireSRWLockExclusive(&s->lock);
	struct ydk_audio_ring *r = s->ring;
	if (!r) {
		ReleaseSRWLockExclusive(&s->lock);
		memset(out, 0, n * CH * sizeof *out);
		return;
	}
	const float *buf = (const float *)(uintptr_t)r->buf;
	const uint64_t mask = r->frames - 1;
	const double target = head(s, qpc()) - YDK_AUDIO_OUT_LAG; /* この n フレームの終わりが読んでいてほしい所 */
	double err = target - (s->pos + n);
	if (!s->seated || err > JUMP || err < -JUMP) {
		s->pos = target - n;
		s->err = err = 0;
		s->seated = 1;
		s->seats++;
	}
	const double step = pace(s, err);
	const float g0 = s->gain, dg = (s->want - s->gain) / (float)n;
	for (uint32_t i = 0; i < n; i++, s->pos += step) {
		float *o = out + i * CH;
		if (s->pos < 1) { /* 始める前 */
			o[0] = o[1] = 0;
			continue;
		}
		const uint64_t k = (uint64_t)s->pos;
		const float t = (float)(s->pos - (double)k), g = g0 + dg * (float)i;
		const float *p0 = buf + ((k - 1) & mask) * CH, *p1 = buf + (k & mask) * CH;
		const float *p2 = buf + ((k + 1) & mask) * CH, *p3 = buf + ((k + 2) & mask) * CH;
		for (int c = 0; c < CH; c++) {
			const float v = cubic(p0[c], p1[c], p2[c], p3[c], t) * g;
			o[c] = v;
			if (v > s->peak)
				s->peak = v;
			else if (-v > s->peak)
				s->peak = -v;
		}
	}
	s->gain = s->want;
	s->frames += n;
	/* 次に読むのは pos - 1 から。そこより前は、IOAudioFamily が消してよい */
	if (s->pos > 2) {
		const uint64_t done = (uint64_t)s->pos - 2;
		if (done > r->done)
			__atomic_store_n(&r->done, done, __ATOMIC_RELEASE);
	}
	ReleaseSRWLockExclusive(&s->lock);
	if (dump)
		fwrite(out, sizeof *out * CH, n, dump);
}

/* マイク: 録れた n フレーム (NULL なら無音) を溜めに足し、輪の書ける所まで書く */
static void capture(struct astream *s, const float *in, uint32_t n)
{
	AcquireSRWLockExclusive(&s->lock);
	struct ydk_audio_ring *r = s->ring;
	if (!r) {
		ReleaseSRWLockExclusive(&s->lock);
		return;
	}
	for (uint32_t i = 0; i < n; i++, s->fw++)
		for (int c = 0; c < CH; c++)
			s->fifo[s->fw & (FIFO - 1)][c] = in ? in[i * CH + c] : 0;
	if ((double)s->fw - s->fr > FIFO - 8)
		s->fr = (double)s->fw - n;
	if (s->fr < 1)
		s->fr = 1;
	float *buf = (float *)(uintptr_t)r->buf;
	const uint64_t mask = r->frames - 1;
	const double target = head(s, qpc()) - YDK_AUDIO_IN_LAG;
	const double avail = (double)s->fw - 3 - s->fr;
	double err = target - (s->pos + (avail > 0 ? avail : 0)); /* 正なら、輪に書くのが遅れている */
	if (!s->seated || err > JUMP || err < -JUMP) {
		double to = floor(target - (avail > 0 ? avail : 0));
		if (to < 0)
			to = 0;
		if (s->seated && to > s->pos) /* 飛ばした所に前の周の音を残さない */
			for (double p = to - s->pos > r->frames ? to - r->frames : s->pos; p < to; p++)
				memset(buf + ((uint64_t)p & mask) * CH, 0, CH * sizeof *buf);
		s->pos = to;
		s->err = err = 0;
		s->seated = 1;
		s->seats++;
	}
	const double step = 2 - pace(s, err); /* 遅れていれば、同じ音から多めに作る */
	const float g0 = s->gain, dg = (s->want - s->gain) / (float)(n ? n : 1);
	for (uint32_t i = 0; s->fr + 2 < (double)s->fw; i++, s->fr += step, s->pos += 1) {
		const uint64_t k = (uint64_t)s->fr;
		const float t = (float)(s->fr - (double)k), g = i < n ? g0 + dg * (float)i : s->want;
		float *o = buf + ((uint64_t)s->pos & mask) * CH;
		for (int c = 0; c < CH; c++) {
			o[c] = cubic(s->fifo[(k - 1) & (FIFO - 1)][c], s->fifo[k & (FIFO - 1)][c], s->fifo[(k + 1) & (FIFO - 1)][c],
				s->fifo[(k + 2) & (FIFO - 1)][c], t) * g;
			if (fabsf(o[c]) > s->peak)
				s->peak = fabsf(o[c]);
		}
		s->frames++;
	}
	s->gain = s->want;
	__atomic_store_n(&r->done, (uint64_t)s->pos, __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&s->lock);
}

static int running(struct astream *s)
{
	AcquireSRWLockShared(&s->lock);
	int r = s->ring != NULL;
	ReleaseSRWLockShared(&s->lock);
	return r;
}

struct dev {
	IMMDevice *mm;
	IAudioClient *ac;
	IAudioRenderClient *rc;
	IAudioCaptureClient *cc;
	HANDLE ev;
	LPWSTR id;
	UINT32 size;
};

static void dev_close(struct dev *d)
{
	if (d->ac)
		IAudioClient_Stop(d->ac);
	if (d->rc)
		IAudioRenderClient_Release(d->rc);
	if (d->cc)
		IAudioCaptureClient_Release(d->cc);
	if (d->ac)
		IAudioClient_Release(d->ac);
	if (d->mm)
		IMMDevice_Release(d->mm);
	if (d->id)
		CoTaskMemFree(d->id);
	if (d->ev)
		CloseHandle(d->ev);
	memset(d, 0, sizeof *d);
}

/* 既定の装置を、48 kHz / 2 チャンネル / float で開く (Windows が装置の形に換える) */
static HRESULT dev_open(IMMDeviceEnumerator *en, int in, struct dev *d, const char **what)
{
	HRESULT hr;
	memset(d, 0, sizeof *d);
	*what = "既定の装置";
	if (FAILED(hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, in ? eCapture : eRender, eConsole, &d->mm)))
		return hr;
	IMMDevice_GetId(d->mm, &d->id);
	*what = "Activate";
	if (FAILED(hr = IMMDevice_Activate(d->mm, &ydk_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&d->ac)))
		return hr;
	WAVEFORMATEXTENSIBLE f;
	memset(&f, 0, sizeof f);
	f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
	f.Format.nChannels = CH;
	f.Format.nSamplesPerSec = RATE;
	f.Format.wBitsPerSample = 32;
	f.Format.nBlockAlign = CH * 4;
	f.Format.nAvgBytesPerSec = RATE * CH * 4;
	f.Format.cbSize = sizeof f - sizeof f.Format;
	f.Samples.wValidBitsPerSample = 32;
	f.dwChannelMask = 3; /* 左、右 */
	f.SubFormat = ydk_SUBTYPE_FLOAT;
	*what = "Initialize";
	/* 置き場は 30 ms (装置の周期は 10 ms) */
	if (FAILED(hr = IAudioClient_Initialize(d->ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
	                AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 300000, 0, &f.Format, NULL)))
		return hr;
	d->ev = CreateEventW(NULL, FALSE, FALSE, NULL);
	*what = "SetEventHandle";
	if (FAILED(hr = IAudioClient_SetEventHandle(d->ac, d->ev)))
		return hr;
	*what = "GetBufferSize";
	if (FAILED(hr = IAudioClient_GetBufferSize(d->ac, &d->size)))
		return hr;
	*what = "GetService";
	hr = in ? IAudioClient_GetService(d->ac, &ydk_IID_IAudioCaptureClient, (void **)&d->cc) :
		IAudioClient_GetService(d->ac, &ydk_IID_IAudioRenderClient, (void **)&d->rc);
	if (FAILED(hr))
		return hr;
	if (!in) { /* 初めは無音で満たす */
		BYTE *p;
		if (SUCCEEDED(IAudioRenderClient_GetBuffer(d->rc, d->size, &p)))
			IAudioRenderClient_ReleaseBuffer(d->rc, d->size, AUDCLNT_BUFFERFLAGS_SILENT);
	}
	*what = "Start";
	return IAudioClient_Start(d->ac);
}

/* 既定の装置が、開いているものから替わったか */
static int dev_changed(IMMDeviceEnumerator *en, int in, const struct dev *d)
{
	IMMDevice *mm = NULL;
	LPWSTR id = NULL;
	int r = 0;
	if (FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, in ? eCapture : eRender, eConsole, &mm)))
		return 1;
	if (SUCCEEDED(IMMDevice_GetId(mm, &id)))
		r = !d->id || wcscmp(id, d->id) != 0;
	CoTaskMemFree(id);
	IMMDevice_Release(mm);
	return r;
}

/* 開いている間。装置が使えなくなったら失敗の HRESULT、ゲストが止めたら S_OK、装置が替わったら S_FALSE */
static HRESULT dev_run(IMMDeviceEnumerator *en, struct astream *s, int in, struct dev *d)
{
	HRESULT hr = S_OK;
	ULONGLONG look = GetTickCount64() + 1000;
	while (running(s)) {
		if (WaitForSingleObject(d->ev, 200) == WAIT_TIMEOUT && in) {
			capture(s, NULL, 0);
		}
		if (in) {
			UINT32 n;
			while (SUCCEEDED(hr = IAudioCaptureClient_GetNextPacketSize(d->cc, &n)) && n) {
				BYTE *p;
				DWORD fl;
				if (FAILED(hr = IAudioCaptureClient_GetBuffer(d->cc, &p, &n, &fl, NULL, NULL)))
					return hr;
				for (UINT32 at = 0; at < n; at += CHUNK) {
					UINT32 m = n - at < CHUNK ? n - at : CHUNK;
					capture(s, fl & AUDCLNT_BUFFERFLAGS_SILENT ? NULL : (const float *)p + at * CH, m);
				}
				IAudioCaptureClient_ReleaseBuffer(d->cc, n);
			}
			if (FAILED(hr))
				return hr;
		} else {
			UINT32 pad;
			if (FAILED(hr = IAudioClient_GetCurrentPadding(d->ac, &pad)))
				return hr;
			UINT32 n = d->size > pad ? d->size - pad : 0;
			if (n > CHUNK)
				n = CHUNK;
			if (n) {
				BYTE *p;
				if (FAILED(hr = IAudioRenderClient_GetBuffer(d->rc, n, &p)))
					return hr;
				render(s, (float *)p, n);
				IAudioRenderClient_ReleaseBuffer(d->rc, n, 0);
			}
		}
		if (GetTickCount64() >= look) {
			look = GetTickCount64() + 1000;
			if (dev_changed(en, in, d))
				return S_FALSE;
		}
	}
	return S_OK;
}

/* 装置が無い間 (ms ミリ秒): 時計どおりに読んで捨てる (マイクは無音を書く。ms が INFINITE = YDK_AUDIO_DEVICE=null の試しでは 1 kHz の音) */
static void null_run(struct astream *s, int in, DWORD ms)
{
	static __thread float scrap[CHUNK * CH];
	LONGLONG t0 = qpc();
	uint64_t did = 0;
	while (running(s)) {
		Sleep(10);
		double el = (double)(qpc() - t0) / (double)qpf;
		uint64_t want = (uint64_t)(el * RATE);
		while (did < want) {
			uint32_t n = want - did < CHUNK ? (uint32_t)(want - did) : CHUNK;
			if (!in) {
				render(s, scrap, n);
			} else if (ms != INFINITE) {
				capture(s, NULL, n);
			} else {
				for (uint32_t i = 0; i < n; i++)
					scrap[i * CH] = scrap[i * CH + 1] = 0.25f * (float)sin(6.283185307179586 * (double)((did + i) % 48) / 48);
				capture(s, scrap, n);
			}
			did += n;
		}
		if (ms != INFINITE && el * 1000 >= ms)
			return;
	}
}

static DWORD WINAPI audio_thread(void *arg)
{
	struct astream *s = arg;
	const int in = s == &st[YDK_AUDIO_IN];
	const char *name = in ? "マイク" : "出力";
	const char *dv = getenv("YDK_AUDIO_DEVICE");
	const int test = dv && !strcmp(dv, "null"); /* 試し: 装置を使わない */
	IMMDeviceEnumerator *en = NULL;
	DWORD task = 0;
	HRESULT last = S_OK;
	SetThreadDescription(GetCurrentThread(), in ? L"ydk audio in" : L"ydk audio out");
	AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	for (;;) {
		if (!running(s)) {
			WaitForSingleObject(s->wake, INFINITE);
			continue;
		}
		if (test) {
			null_run(s, in, INFINITE);
			continue;
		}
		struct dev d = {0};
		const char *what = "CoCreateInstance";
		HRESULT hr = en ? S_OK : CoCreateInstance(&ydk_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &ydk_IID_IMMDeviceEnumerator, (void **)&en);
		if (SUCCEEDED(hr))
			hr = dev_open(en, in, &d, &what);
		if (SUCCEEDED(hr)) {
			if (last != S_OK)
				eprintf("ydkd-xnu: オーディオ: %s の装置が使えるようになった\n", name);
			last = S_OK;
			what = "使っている間";
			hr = dev_run(en, s, in, &d);
		}
		dev_close(&d);
		if (FAILED(hr)) {
			if (hr != last)
				eprintf("ydkd-xnu: オーディオ: %s の装置が使えない (%s: 0x%08lx)。無い間は時計どおりに進める\n", name, what, (unsigned long)hr);
			last = hr;
			null_run(s, in, 1000);
		}
	}
	return 0;
}

static int64_t start(struct astream *s, struct ydk_audio_ring *r)
{
	if (!r || !r->buf || r->rate != RATE || r->channels != CH || r->frames < 4096 || (r->frames & (r->frames - 1)))
		return -1;
	if (!qpf) {
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		qpf = f.QuadPart;
	}
	const char *dp = getenv("YDK_AUDIO_DUMP");
	if (dp && *dp && !dump && s == &st[YDK_AUDIO_OUT])
		dump = fopen(dp, "wb");
	AcquireSRWLockExclusive(&s->lock);
	s->ring = r;
	s->gen++;
	s->at = 0;
	s->anchor = qpc();
	s->pos = s->err = 0;
	s->seated = 0;
	s->frames = s->seats = 0;
	s->peak = 0;
	s->fw = 0;
	s->fr = 0;
	s->gain = s->want;
	r->done = 0;
	if (!s->wake)
		s->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
	if (!s->thread)
		s->thread = CreateThread(NULL, 0, audio_thread, s, 0, NULL);
	int ok = s->wake && s->thread;
	if (!ok)
		s->ring = NULL;
	ReleaseSRWLockExclusive(&s->lock);
	if (!ok)
		return -1;
	SetEvent(s->wake);
	return 0;
}

int64_t hostaudio_call(uint32_t op, uint32_t stream, uint64_t a, uint64_t b)
{
	if (stream >= YDK_AUDIO_NSTREAMS || !(present & (1u << stream)))
		return -1;
	struct astream *s = &st[stream];
	switch (op) {
	case YDK_AUDIO_START:
		return start(s, (struct ydk_audio_ring *)(uintptr_t)a);
	case YDK_AUDIO_STOP: {
		AcquireSRWLockExclusive(&s->lock);
		int was = s->ring != NULL;
		s->ring = NULL;
		uint64_t n = s->frames, seats = s->seats;
		float peak = s->peak;
		uint32_t gen = s->gen;
		ReleaseSRWLockExclusive(&s->lock);
		if (stream == YDK_AUDIO_OUT && dump)
			fflush(dump);
		if (was)
			eprintf("ydkd-xnu: オーディオ: %s %u 回目 %.1f 秒、山 %.3f、読む所の置き直し %llu 回\n", stream == YDK_AUDIO_IN ? "マイク" : "出力", gen,
				(double)n / RATE, (double)peak, (unsigned long long)(seats ? seats - 1 : 0));
		return 0;
	}
	case YDK_AUDIO_SYNC: {
		AcquireSRWLockExclusive(&s->lock);
		if (s->ring) {
			const LONGLONG now = qpc();
			const double f = (double)a * RATE / 1e9, h = head(s, now), e = f - h;
			/* 呼ぶ途中で待たされた分が揺れになるので、少しずつ寄せる。初めと、離れすぎた時は、そのまま */
			s->at = s->seated && fabs(e) < 480 ? h + e * 0.25 : f;
			s->anchor = now;
		}
		ReleaseSRWLockExclusive(&s->lock);
		return 0;
	}
	case YDK_AUDIO_GAIN: {
		const float g = b ? 0 : (float)pow(10.0, (double)(int32_t)(uint32_t)a / 65536.0 / 20.0);
		AcquireSRWLockExclusive(&s->lock);
		s->want = g;
		ReleaseSRWLockExclusive(&s->lock);
		return 0;
	}
	}
	return -1;
}
