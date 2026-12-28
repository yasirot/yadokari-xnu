/*
 * SPDX-License-Identifier: MIT
 *
 * iOS 用のオーディオの kext (com.yadokari.driver.YdkAudio2)。ydk_ios=1 で、ydkd-xnu が --audio の時だけ、出力の装置を 1 つ見せる。
 *
 * iOS の CoreAudio は IOAudioFamily の装置 (src/kexts/ydkaudio) を見つける部品 (HALS_IOA1Device) を持たないので、もう 1 つの形、IOAudio2 で見せる。
 * IOAudio2Family は公開されておらず KDK にも無い。約束事は、使う側 (iOS 27.3.1 の CoreAudio の HALS_IOA2Manager / HALS_IOA2UCDevice /
 * HALS_IOA2Device / HALS_IOA2Stream / HALS_IOA2Engine2) を読んで合わせた:
 * - 装置はクラスの名前 "IOAudio2Device" で探される。性質は registry の欄 (下の publish)。速さ (Hz) は 32.32 の固定小数点の 64 ビットの数
 * - IOServiceOpen の後、共有メモリを 2 つ写す: 種類 0 が時計 (struct engine_status)、種類 0x10000000 + stream ID が輪
 * - 呼び出し: 0 / 1 = 始める / 止める、10 / 11 = 同じ (旗つき)、5 = 形を決める、6 = stream を使う・使わない。音量の部品 (2、4) は出さない:
 *   VirtualAudio が自分で音量を掛ける
 * - coreaudiod に当たる audiomxd は、時計から今の位置を割り出し、輪の少し先に 32 ビットの float を直に書く
 * VirtualAudio は、知らない UID の装置を transport type で見分ける。'usb ' は受け付ける種類の 1 つで、内蔵スピーカーの保護の回路を求められない。
 * その代わり、USB の装置として次の 2 つを求める (どちらも、欠けると例外になって装置ごと捨てられる):
 * - 'lcID' (差した場所の番号)。CoreAudio の知らない property なので、"custom property info" で registry のどの欄かを教える
 * - 装置の独占 (hog mode)。CoreAudio が registry の "exclusive access owner" に自分の pid を書きに来る (setProperties)
 *
 * 輪、時計、ホストとのやり取りの決まりは src/kexts/ydkaudio と同じ (ホストは src/ydkd-xnu/hostaudio.c)。違うのは、読み終わった所を消すのも
 * ここでする所 (IOAudioFamily に当たるものが無い)
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <ydk_xnu/host.h>

extern "C" {
uint32_t ydk_audio_present(void);
int ydk_audio_start(uint32_t stream, void *buf, uint32_t frames, uint32_t rate, uint32_t channels);
void ydk_audio_stop(uint32_t stream);
void ydk_audio_sync(uint32_t stream, uint64_t ns);
void ydk_audio_gain(uint32_t stream, int32_t db_fixed, int muted);
uint64_t ydk_audio_done(uint32_t stream);
}

#define A2_RATE 48000u
#define A2_CH 2u
#define A2_FRAMES 16384u /* 341 ms */
#define A2_FRAME_BYTES (A2_CH * 4u)
#define A2_RING_BYTES (A2_FRAMES * A2_FRAME_BYTES)
#define A2_STATUS_BYTES 16384u /* arm64 の 1 ページ */
#define A2_STREAM_ID 1u
#define A2_SAFETY 480u /* 10 ms。audiomxd がこれだけ先を書く */
#define A2_TICK_MS 10u
#define A2_LOCATION 0x14100000u /* 'lcID'。VirtualAudio は 16 進の文字列にして UID の中から探すので、UID に無い並びにする */
#define A2_OWNER "exclusive access owner"

/* 種類 0 の共有メモリ。host を読む側は、3 つを 2 度読んで同じなら使う */
struct engine_status {
	volatile uint64_t sample; /* 輪の頭に戻った時の、始めてからのフレームの数 */
	volatile uint64_t host;   /* その時刻 (mach_absolute_time) */
	volatile uint64_t seed;   /* 時計を始め直すたびに変わる */
	volatile uint64_t in_head, out_head; /* audiomxd が書く (読み書きした先頭) */
};

/* 選ぶ番号 5 の中身 */
struct stream_format {
	uint32_t rate_frac, rate; /* 32.32 */
	uint32_t id, flags, bytes_per_packet, frames_per_packet, bytes_per_frame, channels, bits, pad;
};
static_assert(sizeof(struct stream_format) == 40, "stream_format");

#define FMT_LPCM 0x6c70636du /* 'lpcm' */
#define FMT_FLAGS 9u         /* float、すきま無し */

/* 始めてから loops 周目の頭のナノ秒 */
static inline uint64_t
loop_ns(uint64_t loops)
{
	static_assert(A2_FRAMES == 16384 && A2_RATE == 48000, "loop_ns"); /* 16384 / 48000 秒 = 1,024,000,000 / 3 ナノ秒 */
	return loops * 1024000000ull / 3;
}

class IOAudio2Device : public IOService {
	OSDeclareDefaultStructors(IOAudio2Device);
	IOWorkLoop *_wl;
	IOCommandGate *_gate;
	IOTimerEventSource *_timer;
	IOBufferMemoryDescriptor *_status, *_ring;
	uint64_t _t0, _loops, _erased;
	uint64_t _heard; /* 始めてからホストが読んだ、無音でないフレームの数 */
	uint32_t _peak;  /* その大きさの最大 (float のビット。符号は無し) */
	uint32_t _users; /* 始めている客の数 */
	bool publish(void);
	void stamp(void);
	uint64_t elapsed(void);
	static void tick(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn ioGate(OSObject *owner, void *on, void *, void *, void *);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOWorkLoop *getWorkLoop(void) const APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task_t task, void *sec, UInt32 type, OSDictionary *props, IOUserClient **out) APPLE_KEXT_OVERRIDE;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	IOReturn setIO(bool on);
	IOMemoryDescriptor *memory(uint32_t type);
};

OSDefineMetaClassAndStructors(IOAudio2Device, IOService);

class IOAudio2DeviceUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOAudio2DeviceUserClient);
	IOAudio2Device *_dev;
	IOLock *_lock;
	mach_port_t _port;
	bool _io;
	IOReturn io(bool on);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOAudio2DeviceUserClient, IOUserClient);

/* ---- 装置 ---- */

static bool
put_num(OSDictionary *d, const char *key, uint64_t v, unsigned bits)
{
	OSNumber *n = OSNumber::withNumber(v, bits);
	bool ok = n && d->setObject(key, n);
	OSSafeReleaseNULL(n);
	return ok;
}

static OSDictionary *
make_format(bool range)
{
	const uint64_t rate = (uint64_t)A2_RATE << 32;
	OSDictionary *d = OSDictionary::withCapacity(12);
	if (!d) {
		return NULL;
	}
	bool ok = put_num(d, "sample rate", rate, 64) && put_num(d, "format ID", FMT_LPCM, 32) && put_num(d, "format flags", FMT_FLAGS, 32) &&
	    put_num(d, "bytes per packet", A2_FRAME_BYTES, 32) && put_num(d, "frames per packet", 1, 32) &&
	    put_num(d, "bytes per frame", A2_FRAME_BYTES, 32) && put_num(d, "channels per frame", A2_CH, 32) &&
	    put_num(d, "bits per channel", 32, 32);
	if (ok && range) {
		ok = put_num(d, "min sample rate", rate, 64) && put_num(d, "max sample rate", rate, 64);
	}
	if (!ok) {
		OSSafeReleaseNULL(d);
	}
	return d;
}

/* CoreAudio の知らない property 'lcID' が、registry の "location ID" にあると教える */
static OSArray *
make_custom(void)
{
	OSDictionary *d = OSDictionary::withCapacity(6);
	OSArray *a = OSArray::withCapacity(1);
	OSString *key = OSString::withCString("location ID");
	bool ok = d && a && key && put_num(d, "property selector", 0x6c634944 /* 'lcID' */, 32) &&
	    put_num(d, "property scope", 0x676c6f62 /* 'glob' */, 32) && put_num(d, "property element", 0, 32) &&
	    put_num(d, "property data type", 0x706c7374 /* 'plst' */, 32) && put_num(d, "property qualifier data type", 0, 32) &&
	    d->setObject("registry key", key) && a->setObject(d);
	OSSafeReleaseNULL(d);
	OSSafeReleaseNULL(key);
	if (!ok) {
		OSSafeReleaseNULL(a);
	}
	return a;
}

bool
IOAudio2Device::publish(void)
{
	OSDictionary *cur = make_format(false), *av = make_format(true), *s = OSDictionary::withCapacity(8);
	OSArray *avs = OSArray::withCapacity(1), *outs = OSArray::withCapacity(1), *none = OSArray::withCapacity(1), *custom = make_custom();
	bool ok = cur && av && s && avs && outs && none && custom && avs->setObject(av) && s->setObject("current format", cur) &&
	    s->setObject("available formats", avs) && put_num(s, "stream ID", A2_STREAM_ID, 32) && put_num(s, "starting channel", 1, 32) &&
	    put_num(s, "terminal type", 0x73706b72 /* 'spkr' */, 32) && put_num(s, "buffer mapping options", kIOMapAnywhere, 32) &&
	    outs->setObject(s);
	if (ok) {
		setProperty("device UID", "YdkAudio2");
		setProperty("device name", "Windows Speakers");
		setProperty("device manufacturer", "yadokari");
		setProperty("model UID", "YdkAudio2");
		setProperty("transport type", 0x75736220ull /* 'usb ' */, 32);
		setProperty("clock domain", 0x79646b61ull, 32);
		setProperty("is private", kOSBooleanFalse);
		setProperty("supports prewarming", kOSBooleanFalse);
		setProperty("wants input trap", kOSBooleanFalse);
		setProperty("wants output trap", kOSBooleanFalse);
		setProperty("allows auto route", kOSBooleanTrue);
		setProperty("input latency", 0ull, 32);
		setProperty("output latency", (unsigned long long)YDK_AUDIO_OUT_LATENCY, 32);
		setProperty("input safety offset", 0ull, 32);
		setProperty("output safety offset", (unsigned long long)A2_SAFETY, 32);
		setProperty("io buffer frame size", (unsigned long long)A2_FRAMES, 32);
		setProperty("sample rate", (unsigned long long)A2_RATE << 32, 64);
		setProperty("input streams", none);
		setProperty("output streams", outs);
		setProperty("controls", none);
		setProperty("location ID", (unsigned long long)A2_LOCATION, 32);
		setProperty("custom property info", custom);
	}
	OSSafeReleaseNULL(cur);
	OSSafeReleaseNULL(av);
	OSSafeReleaseNULL(s);
	OSSafeReleaseNULL(avs);
	OSSafeReleaseNULL(outs);
	OSSafeReleaseNULL(none);
	OSSafeReleaseNULL(custom);
	return ok;
}

bool
IOAudio2Device::start(IOService *provider)
{
	int ios = 0;
	if (!PE_parse_boot_argn("ydk_ios", &ios, sizeof(ios)) || ios == 0) {
		return false; /* macOS は YdkAudio.kext */
	}
	if (!(ydk_audio_present() & YDK_AUDIO_HAS_OUT)) {
		IOLog("YdkAudio2: ホストにオーディオが無い (--audio の無い起動)\n");
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	const IOOptionBits opt = kIODirectionInOut | kIOMemoryKernelUserShared;
	_wl = IOWorkLoop::workLoop();
	_gate = IOCommandGate::commandGate(this);
	_timer = IOTimerEventSource::timerEventSource(this, &IOAudio2Device::tick);
	_status = IOBufferMemoryDescriptor::withOptions(opt, A2_STATUS_BYTES, A2_STATUS_BYTES);
	_ring = IOBufferMemoryDescriptor::withOptions(opt, A2_RING_BYTES, A2_STATUS_BYTES);
	if (!_wl || !_gate || !_timer || !_status || !_ring || _wl->addEventSource(_gate) != kIOReturnSuccess ||
	    _wl->addEventSource(_timer) != kIOReturnSuccess || !publish()) {
		IOLog("YdkAudio2: 始められない\n");
		stop(provider);
		return false;
	}
	bzero(_status->getBytesNoCopy(), A2_STATUS_BYTES);
	bzero(_ring->getBytesNoCopy(), A2_RING_BYTES);
	registerService();
	IOLog("YdkAudio2: 出力あり (IOAudio2)\n");
	return true;
}

void
IOAudio2Device::stop(IOService *provider)
{
	if (_wl && _gate && _users) {
		_users = 1;
		setIO(false);
	}
	if (_wl && _timer) {
		_timer->cancelTimeout();
		_wl->removeEventSource(_timer);
	}
	if (_wl && _gate) {
		_wl->removeEventSource(_gate);
	}
	IOService::stop(provider);
}

void
IOAudio2Device::free(void)
{
	OSSafeReleaseNULL(_timer);
	OSSafeReleaseNULL(_gate);
	OSSafeReleaseNULL(_status);
	OSSafeReleaseNULL(_ring);
	OSSafeReleaseNULL(_wl);
	IOService::free();
}

IOWorkLoop *
IOAudio2Device::getWorkLoop(void) const
{
	return _wl;
}

uint64_t
IOAudio2Device::elapsed(void)
{
	uint64_t now = mach_absolute_time(), ns = 0;
	absolutetime_to_nanoseconds(now > _t0 ? now - _t0 : 0, &ns);
	return ns;
}

/* 輪の頭に戻った、ちょうどの時刻を時計に書く (遅れて起きても、時刻はずれない) */
void
IOAudio2Device::stamp(void)
{
	struct engine_status *st = (struct engine_status *)_status->getBytesNoCopy();
	uint64_t d = 0;
	nanoseconds_to_absolutetime(loop_ns(_loops), &d);
	st->host = _t0 + d;
	st->sample = _loops * A2_FRAMES;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void
IOAudio2Device::tick(OSObject *owner, IOTimerEventSource *sender)
{
	IOAudio2Device *self = OSDynamicCast(IOAudio2Device, owner);
	if (!self || !self->_users) {
		return;
	}
	const uint64_t ns = self->elapsed();
	bool wrapped = false;
	while (ns >= loop_ns(self->_loops + 1)) {
		self->_loops++;
		wrapped = true;
	}
	if (wrapped) {
		self->stamp();
		ydk_audio_sync(YDK_AUDIO_OUT, ns);
	}
	/* ホストが読み終わった所を消す。audiomxd の書くのが遅れた時に、1 周前の音をもう一度鳴らさないように */
	uint8_t *ring = (uint8_t *)self->_ring->getBytesNoCopy();
	const uint64_t done = ydk_audio_done(YDK_AUDIO_OUT);
	if (done > self->_erased + A2_FRAMES) {
		self->_erased = done - A2_FRAMES;
	}
	while (self->_erased < done) {
		const uint64_t at = self->_erased % A2_FRAMES;
		uint64_t n = done - self->_erased;
		n = n > A2_FRAMES - at ? A2_FRAMES - at : n;
		/* 音が輪まで届いたかの記録。カーネルなので float の計算はせず、ビットのまま比べる (符号を除けば、大きさの順と同じ) */
		const uint32_t *f = (const uint32_t *)(const void *)(ring + at * A2_FRAME_BYTES);
		for (uint64_t i = 0; i < n; i++) {
			const uint32_t l = f[2 * i] & 0x7fffffffu, r = f[2 * i + 1] & 0x7fffffffu, m = l > r ? l : r;
			if (m) {
				if (!self->_heard++) {
					IOLog("YdkAudio2: 音が来た (フレーム %llu)\n", self->_erased + i);
				}
				if (m > self->_peak) {
					self->_peak = m;
				}
			}
		}
		bzero(ring + at * A2_FRAME_BYTES, (size_t)(n * A2_FRAME_BYTES));
		self->_erased += n;
	}
	sender->setTimeoutMS(A2_TICK_MS);
}

IOReturn
IOAudio2Device::ioGate(OSObject *owner, void *on, void *, void *, void *)
{
	IOAudio2Device *self = OSDynamicCast(IOAudio2Device, owner);
	if (!self) {
		return kIOReturnBadArgument;
	}
	if (!on) {
		if (self->_users && --self->_users == 0) {
			self->_timer->cancelTimeout();
			ydk_audio_stop(YDK_AUDIO_OUT); /* 戻った後、ホストは輪に触らない */
			IOLog("YdkAudio2: 止めた (読んだ %llu フレーム、うち音 %llu、最大 float %#x)\n", self->_erased, self->_heard, self->_peak);
		}
		return kIOReturnSuccess;
	}
	if (self->_users) {
		self->_users++;
		return kIOReturnSuccess;
	}
	struct engine_status *st = (struct engine_status *)self->_status->getBytesNoCopy();
	bzero(self->_ring->getBytesNoCopy(), A2_RING_BYTES);
	self->_loops = self->_erased = self->_heard = 0;
	self->_peak = 0;
	self->_t0 = mach_absolute_time();
	st->seed = st->seed + 1;
	self->stamp();
	if (ydk_audio_start(YDK_AUDIO_OUT, self->_ring->getBytesNoCopy(), A2_FRAMES, A2_RATE, A2_CH) != 0) {
		IOLog("YdkAudio2: ホストが始められない\n");
		return kIOReturnNotReady;
	}
	IOLog("YdkAudio2: 始めた\n");
	ydk_audio_gain(YDK_AUDIO_OUT, 0, 0);
	ydk_audio_sync(YDK_AUDIO_OUT, self->elapsed());
	self->_users = 1;
	self->_timer->setTimeoutMS(A2_TICK_MS);
	return kIOReturnSuccess;
}

IOReturn
IOAudio2Device::setIO(bool on)
{
	return _gate->runAction(&IOAudio2Device::ioGate, on ? (void *)this : NULL);
}

IOMemoryDescriptor *
IOAudio2Device::memory(uint32_t type)
{
	return type == 0 ? _status : type == 0x10000000u + A2_STREAM_ID ? _ring : NULL;
}

IOReturn
IOAudio2Device::newUserClient(task_t task, void *sec, UInt32 type, OSDictionary *props, IOUserClient **out)
{
	if (type != 0) {
		return IOService::newUserClient(task, sec, type, props, out);
	}
	IOAudio2DeviceUserClient *uc = OSTypeAlloc(IOAudio2DeviceUserClient);
	if (!uc) {
		return kIOReturnNoMemory;
	}
	if (!uc->initWithTask(task, sec, type) || !uc->attach(this)) {
		uc->release();
		return kIOReturnError;
	}
	if (!uc->start(this)) {
		uc->detach(this);
		uc->release();
		return kIOReturnError;
	}
	char who[32] = "";
	proc_selfname(who, sizeof(who));
	IOLog("YdkAudio2: %s が開いた\n", who);
	*out = uc;
	return kIOReturnSuccess;
}

/* 独占する客の pid (-1 = 居ない) を CoreAudio が書く。覚えるだけでよい: 守るのも、居なくなった客の分を消すのも CoreAudio の側 */
IOReturn
IOAudio2Device::setProperties(OSObject *properties)
{
	OSDictionary *d = OSDynamicCast(OSDictionary, properties);
	OSNumber *n = d ? OSDynamicCast(OSNumber, d->getObject(A2_OWNER)) : NULL;
	if (!n || d->getCount() != 1) {
		IOLog("YdkAudio2: 知らない欄への書き込み\n");
		return kIOReturnUnsupported;
	}
	IOLog("YdkAudio2: 独占 %d\n", (int)n->unsigned32BitValue());
	return setProperty(A2_OWNER, n) ? kIOReturnSuccess : kIOReturnNoMemory;
}

/* ---- 客 (audiomxd) ---- */

bool
IOAudio2DeviceUserClient::start(IOService *provider)
{
	_dev = OSDynamicCast(IOAudio2Device, provider);
	_lock = IOLockAlloc();
	return _dev && _lock && IOUserClient::start(provider);
}

IOReturn
IOAudio2DeviceUserClient::io(bool on)
{
	IOReturn r = kIOReturnSuccess;
	IOLockLock(_lock);
	if (_io != on) {
		r = _dev->setIO(on);
		if (r == kIOReturnSuccess) {
			_io = on;
		}
	}
	IOLockUnlock(_lock);
	return r;
}

/* 止めずに居なくなった客の分も止める */
void
IOAudio2DeviceUserClient::stop(IOService *provider)
{
	(void)io(false);
	IOUserClient::stop(provider);
}

void
IOAudio2DeviceUserClient::free(void)
{
	if (_port != MACH_PORT_NULL) {
		releaseNotificationPort(_port);
		_port = MACH_PORT_NULL;
	}
	if (_lock) {
		IOLockFree(_lock);
		_lock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOAudio2DeviceUserClient::clientClose(void)
{
	(void)io(false);
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOAudio2DeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)dispatch;
	(void)target;
	(void)reference;
	if (!args) {
		return kIOReturnBadArgument;
	}
	switch (selector) {
	case 0:
	case 10:
		return io(true);
	case 1:
	case 11:
		return io(false);
	case 5: { /* 形: 出しているのは 1 つだけなので、それと同じか見る */
		const struct stream_format *f = (const struct stream_format *)args->structureInput;
		if (args->scalarInputCount != 1 || args->scalarInput[0] != A2_STREAM_ID || !f || args->structureInputSize != sizeof(*f)) {
			return kIOReturnBadArgument;
		}
		IOLog("YdkAudio2: 形 %u Hz、id %#x、flags %#x、%u ch、%u ビット\n", f->rate, f->id, f->flags, f->channels, f->bits);
		return f->rate == A2_RATE && f->id == FMT_LPCM && (f->flags & 1) && f->channels == A2_CH && f->bits == 32 ?
		       kIOReturnSuccess : kIOReturnUnsupported;
	}
	case 6: /* stream を使う・使わない。使わない間は audiomxd が書かないだけ (輪は消してある) */
		return args->scalarInputCount == 2 && args->scalarInput[0] == A2_STREAM_ID ? kIOReturnSuccess : kIOReturnBadArgument;
	default:
		IOLog("YdkAudio2: 知らない呼び出し %u\n", selector);
		return kIOReturnUnsupported;
	}
}

IOReturn
IOAudio2DeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	IOMemoryDescriptor *m = _dev->memory(type);
	IOLog("YdkAudio2: 共有メモリ %#x%s\n", (unsigned)type, m ? "" : " は無い");
	if (!m) {
		return kIOReturnBadArgument;
	}
	m->retain(); /* 呼ぶ側が放す */
	*options = 0;
	*memory = m;
	return kIOReturnSuccess;
}

/* 形や部品が変わらないので、知らせを送ることは無い。受け口だけ預かる */
IOReturn
IOAudio2DeviceUserClient::registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon)
{
	(void)type;
	(void)refCon;
	IOLockLock(_lock);
	mach_port_t old = _port;
	_port = port;
	IOLockUnlock(_lock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}
