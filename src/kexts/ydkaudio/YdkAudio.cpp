/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu のオーディオの kext (com.yadokari.driver.YdkAudio)。ydkd-xnu の --audio (Windows の WASAPI) へ鳴らす出力と、
 * --audio-in の時だけマイクの入力を、IOAudioFamily の IOAudioDevice / IOAudioEngine として見せる。coreaudiod は macOS 26 (x86_64、arm64e) でも
 * 27 (arm64e) でも、IOAudioFamily の装置を自分で見つける (CoreAudio の HALS_IOA1Device)。
 *
 * - 形は 48 kHz、2 チャンネル、32 ビットの float だけ (ほかの速さは coreaudiod が換える)。カーネルは浮動小数点を使わないので、
 *   clipOutputSamples / convertInputSamples は写すだけ。音量は dB のままホストへ渡し、掛け算はホストがする
 * - 装置の時計は mach_absolute_time そのもの: 始めた時刻から 48,000 分の 1 秒ごとに 1 フレーム進む。輪 (YDK_AUDIO_FRAMES) を 1 周する
 *   たびに、遅れて起きても、ちょうどの時刻で takeTimeStamp する。Windows の装置の時計との差は、ホスト (src/ydkd-xnu/hostaudio.c) が吸収する
 * - 輪はカーネルのメモリで、ホストのスレッドが直に読む (マイクは書く)。読み終わった所はホストが done に書く。IOAudioFamily が消すのは
 *   そこまで (getCurrentSampleFrame)
 * IOAudioFamily は KDK の出来合いのもの (740.1)。見出しは同じ版のソース
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/audio/IOAudioDevice.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/audio/IOAudioStream.h>
#include <IOKit/audio/IOAudioLevelControl.h>
#include <IOKit/audio/IOAudioToggleControl.h>
#include <IOKit/audio/IOAudioDefines.h>
#include <IOKit/audio/IOAudioTypes.h>
#include <ydk_xnu/host.h>

extern "C" {
uint32_t ydk_audio_present(void);
int ydk_audio_start(uint32_t stream, void *buf, uint32_t frames, uint32_t rate, uint32_t channels);
void ydk_audio_stop(uint32_t stream);
void ydk_audio_sync(uint32_t stream, uint64_t ns);
void ydk_audio_gain(uint32_t stream, int32_t db_fixed, int muted);
uint64_t ydk_audio_done(uint32_t stream);
}

#define YDK_AUDIO_RATE 48000u
#define YDK_AUDIO_CH 2u
#define YDK_AUDIO_FRAMES 16384u /* 341 ms */
#define YDK_AUDIO_FRAME_BYTES (YDK_AUDIO_CH * 4u)
#define YDK_AUDIO_MIN_DB (-64)
#define YDK_AUDIO_VOL_MAX 128

/* 始めてから loops 周目の頭のナノ秒 */
static inline uint64_t
loop_ns(uint64_t loops)
{
	/* 16384 / 48000 秒 = 1,024,000,000 / 3 ナノ秒。掛けてから割ると 4 日半であふれる */
	static_assert(YDK_AUDIO_FRAMES == 16384 && YDK_AUDIO_RATE == 48000, "loop_ns");
	return loops * 1024000000ull / 3;
}

class YdkAudioEngine : public IOAudioEngine {
	OSDeclareDefaultStructors(YdkAudioEngine);
	uint32_t _stream; /* YDK_AUDIO_OUT / YDK_AUDIO_IN */
	IOBufferMemoryDescriptor *_mem;
	float *_buf;
	IOTimerEventSource *_timer;
	uint64_t _t0, _loops;
	bool _running;
	int32_t _vol;
	bool _muted;
	static void timerAction(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn volumeAction(OSObject *target, IOAudioControl *c, SInt32 oldv, SInt32 newv);
	static IOReturn muteAction(OSObject *target, IOAudioControl *c, SInt32 oldv, SInt32 newv);
	void sendGain(void);
	void arm(void);
	static IOReturn flushAction(OSObject *owner, void *a0, void *a1, void *a2, void *a3);
	uint64_t elapsed(void);
	bool addControls(void);
public:
	virtual bool init(uint32_t stream);
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual bool initHardware(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn performAudioEngineStart(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn performAudioEngineStop(void) APPLE_KEXT_OVERRIDE;
	virtual void performFlush(void) APPLE_KEXT_OVERRIDE;
	virtual UInt32 getCurrentSampleFrame(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn performFormatChange(IOAudioStream *s, const IOAudioStreamFormat *f, const IOAudioSampleRate *r) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clipOutputSamples(const void *mixBuf, void *sampleBuf, UInt32 first, UInt32 n, const IOAudioStreamFormat *f,
	    IOAudioStream *s) APPLE_KEXT_OVERRIDE;
	virtual IOReturn convertInputSamples(const void *sampleBuf, void *destBuf, UInt32 first, UInt32 n, const IOAudioStreamFormat *f,
	    IOAudioStream *s) APPLE_KEXT_OVERRIDE;
	using IOAudioEngine::performFormatChange;
	using IOAudioEngine::init;
};

OSDefineMetaClassAndStructors(YdkAudioEngine, IOAudioEngine);

bool
YdkAudioEngine::init(uint32_t stream)
{
	if (!IOAudioEngine::init(NULL)) {
		return false;
	}
	_stream = stream;
	_vol = YDK_AUDIO_VOL_MAX * 3 / 4;
	return true;
}

void
YdkAudioEngine::free(void)
{
	OSSafeReleaseNULL(_timer);
	OSSafeReleaseNULL(_mem);
	IOAudioEngine::free();
}

void
YdkAudioEngine::sendGain(void)
{
	/* 0〜VOL_MAX を MIN_DB〜0 dB の 16.16 に */
	int32_t db = (int32_t)(((int64_t)(YDK_AUDIO_VOL_MAX - _vol) * YDK_AUDIO_MIN_DB * 65536) / YDK_AUDIO_VOL_MAX);
	ydk_audio_gain(_stream, db, _muted || _vol == 0);
}

IOReturn
YdkAudioEngine::volumeAction(OSObject *target, IOAudioControl *c, SInt32 oldv, SInt32 newv)
{
	(void)c;
	(void)oldv;
	YdkAudioEngine *self = OSDynamicCast(YdkAudioEngine, target);
	if (!self || newv < 0 || newv > YDK_AUDIO_VOL_MAX) {
		return kIOReturnBadArgument;
	}
	self->_vol = newv;
	self->sendGain();
	return kIOReturnSuccess;
}

IOReturn
YdkAudioEngine::muteAction(OSObject *target, IOAudioControl *c, SInt32 oldv, SInt32 newv)
{
	(void)c;
	(void)oldv;
	YdkAudioEngine *self = OSDynamicCast(YdkAudioEngine, target);
	if (!self) {
		return kIOReturnBadArgument;
	}
	self->_muted = newv != 0;
	self->sendGain();
	return kIOReturnSuccess;
}

bool
YdkAudioEngine::addControls(void)
{
	uint32_t usage = _stream == YDK_AUDIO_OUT ? kIOAudioControlUsageOutput : kIOAudioControlUsageInput;
	IOAudioLevelControl *v = IOAudioLevelControl::createVolumeControl(_vol, 0, YDK_AUDIO_VOL_MAX, (IOFixed)(YDK_AUDIO_MIN_DB * 65536), 0,
	    kIOAudioControlChannelIDAll, kIOAudioControlChannelNameAll, 0, usage);
	if (!v) {
		return false;
	}
	v->setValueChangeHandler((IOAudioControl::IntValueChangeHandler)&YdkAudioEngine::volumeAction, this);
	addDefaultAudioControl(v);
	v->release();
	IOAudioToggleControl *m = IOAudioToggleControl::createMuteControl(false, kIOAudioControlChannelIDAll, kIOAudioControlChannelNameAll, 0, usage);
	if (!m) {
		return false;
	}
	m->setValueChangeHandler((IOAudioControl::IntValueChangeHandler)&YdkAudioEngine::muteAction, this);
	addDefaultAudioControl(m);
	m->release();
	return true;
}

bool
YdkAudioEngine::initHardware(IOService *provider)
{
	if (!IOAudioEngine::initHardware(provider)) {
		return false;
	}
	const bool out = _stream == YDK_AUDIO_OUT;
	const uint32_t bytes = YDK_AUDIO_FRAMES * YDK_AUDIO_FRAME_BYTES;
	_mem = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared, bytes, page_size);
	_timer = IOTimerEventSource::timerEventSource(this, &YdkAudioEngine::timerAction);
	if (!_mem || !_timer || getWorkLoop()->addEventSource(_timer) != kIOReturnSuccess) {
		return false;
	}
	_buf = (float *)_mem->getBytesNoCopy();
	bzero(_buf, bytes);

	setDescription(out ? "Windows Speakers" : "Windows Microphone");
	IOAudioSampleRate rate = { YDK_AUDIO_RATE, 0 };
	setSampleRate(&rate);
	setNumSampleFramesPerBuffer(YDK_AUDIO_FRAMES);
	/*
	 * オフセット: coreaudiod がこれだけ先 (入力なら前) を書く (読む)。起きるのが遅れても間に合う分。
	 * 遅れ: ホストが輪から取って装置に積み、実際に鳴るまで (hostaudio.c)。映像と合わせるのに使われる
	 */
	if (out) {
		setSampleOffset(480);
		setOutputSampleLatency(YDK_AUDIO_OUT_LATENCY);
	} else {
		setInputSampleOffset(1440);
		setInputSampleLatency(YDK_AUDIO_IN_LATENCY);
	}
	setClockIsStable(true);
	setClockDomain(0x79646b61); /* 出力と入力は同じ時計 */

	IOAudioStream *s = new IOAudioStream;
	if (!s) {
		return false;
	}
	bool ok = s->initWithAudioEngine(this, out ? kIOAudioStreamDirectionOutput : kIOAudioStreamDirectionInput, 1);
	if (ok) {
		IOAudioStreamFormat f;
		bzero(&f, sizeof(f));
		f.fNumChannels = YDK_AUDIO_CH;
		f.fSampleFormat = kIOAudioStreamSampleFormatLinearPCM;
		f.fNumericRepresentation = kIOAudioStreamNumericRepresentationIEEE754Float;
		f.fBitDepth = 32;
		f.fBitWidth = 32;
		f.fAlignment = kIOAudioStreamAlignmentHighByte;
		f.fByteOrder = kIOAudioStreamByteOrderLittleEndian;
		f.fIsMixable = true;
		s->setSampleBuffer(_buf, bytes);
		s->setTerminalType(out ? OUTPUT_SPEAKER : INPUT_MICROPHONE);
		s->addAvailableFormat(&f, &rate, &rate);
		s->setFormat(&f);
		ok = addAudioStream(s) == kIOReturnSuccess;
	}
	s->release();
	if (!ok || !addControls()) {
		return false;
	}
	sendGain();
	return true;
}

void
YdkAudioEngine::stop(IOService *provider)
{
	if (_running) {
		performAudioEngineStop();
	}
	if (_timer) {
		_timer->cancelTimeout();
		if (getWorkLoop()) {
			getWorkLoop()->removeEventSource(_timer);
		}
	}
	IOAudioEngine::stop(provider);
}

uint64_t
YdkAudioEngine::elapsed(void)
{
	uint64_t now = mach_absolute_time(), ns = 0;
	absolutetime_to_nanoseconds(now > _t0 ? now - _t0 : 0, &ns);
	return ns;
}

/* 次に輪の頭へ戻る時刻に起きる */
void
YdkAudioEngine::arm(void)
{
	uint64_t d = 0;
	nanoseconds_to_absolutetime(loop_ns(_loops + 1), &d);
	_timer->wakeAtTime(_t0 + d);
}

IOReturn
YdkAudioEngine::performAudioEngineStart(void)
{
	_loops = 0;
	_t0 = mach_absolute_time();
	AbsoluteTime t = _t0;
	takeTimeStamp(false, &t);
	if (ydk_audio_start(_stream, _buf, YDK_AUDIO_FRAMES, YDK_AUDIO_RATE, YDK_AUDIO_CH) != 0) {
		return kIOReturnNotReady;
	}
	sendGain();
	ydk_audio_sync(_stream, elapsed());
	_running = true;
	arm();
	return kIOReturnSuccess;
}

IOReturn
YdkAudioEngine::performAudioEngineStop(void)
{
	_running = false;
	_timer->cancelTimeout();
	ydk_audio_stop(_stream); /* 戻った後、ホストは輪に触らない */
	return kIOReturnSuccess;
}

/*
 * 最後の客が抜けた後、IOAudioFamily は輪が 1 周するまで装置を止めずにおき、消去のタイマー (専用のワークループ) の performFlush で止める。
 * それは客の始動 (commandGate の中) と排他されていない: 「客が 0」を見てから止め終わるまでに次の客が始めると、始動は「もう動いている」と見て
 * 何もせず、その後で止まる。客は居るのに装置は止まったままで、再生が丸ごと無音になる (書き込みは kIOReturnOffline)。
 * なので、確かめて止める間は commandGate を取る。始動の側はゲートを持ったままタイマーのワークループを待つことがあるので、ここでは待たない:
 * 取れなければ、次のタイマーでまた見る
 */
IOReturn
YdkAudioEngine::flushAction(OSObject *owner, void *a0, void *a1, void *a2, void *a3)
{
	(void)a0;
	(void)a1;
	(void)a2;
	(void)a3;
	YdkAudioEngine *self = OSDynamicCast(YdkAudioEngine, owner);
	if (self) {
		self->IOAudioEngine::performFlush();
	}
	return kIOReturnSuccess;
}

void
YdkAudioEngine::performFlush(void)
{
	if (commandGate) {
		commandGate->attemptAction(flushAction);
	}
}

void
YdkAudioEngine::timerAction(OSObject *owner, IOTimerEventSource *sender)
{
	(void)sender;
	YdkAudioEngine *self = OSDynamicCast(YdkAudioEngine, owner);
	if (!self || !self->_running) {
		return;
	}
	uint64_t ns = self->elapsed();
	while (ns >= loop_ns(self->_loops + 1)) {
		self->_loops++;
		uint64_t d = 0;
		nanoseconds_to_absolutetime(loop_ns(self->_loops), &d);
		AbsoluteTime t = self->_t0 + d;
		self->takeTimeStamp(true, &t);
	}
	ydk_audio_sync(self->_stream, self->elapsed());
	self->arm();
}

UInt32
YdkAudioEngine::getCurrentSampleFrame(void)
{
	if (_stream == YDK_AUDIO_OUT) {
		return (UInt32)(ydk_audio_done(_stream) % YDK_AUDIO_FRAMES);
	}
	uint64_t ns = elapsed();
	return (UInt32)(((ns / NSEC_PER_SEC) * YDK_AUDIO_RATE + (ns % NSEC_PER_SEC) * YDK_AUDIO_RATE / NSEC_PER_SEC) % YDK_AUDIO_FRAMES);
}

IOReturn
YdkAudioEngine::performFormatChange(IOAudioStream *s, const IOAudioStreamFormat *f, const IOAudioSampleRate *r)
{
	(void)s;
	(void)f;
	return !r || r->whole == YDK_AUDIO_RATE ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn
YdkAudioEngine::clipOutputSamples(const void *mixBuf, void *sampleBuf, UInt32 first, UInt32 n, const IOAudioStreamFormat *f, IOAudioStream *s)
{
	(void)f;
	(void)s;
	if (first > YDK_AUDIO_FRAMES || n > YDK_AUDIO_FRAMES - first) {
		return kIOReturnBadArgument;
	}
	const size_t at = (size_t)first * YDK_AUDIO_FRAME_BYTES;
	memcpy((char *)sampleBuf + at, (const char *)mixBuf + at, (size_t)n * YDK_AUDIO_FRAME_BYTES);
	return kIOReturnSuccess;
}

/* destBuf は頭から詰める */
IOReturn
YdkAudioEngine::convertInputSamples(const void *sampleBuf, void *destBuf, UInt32 first, UInt32 n, const IOAudioStreamFormat *f, IOAudioStream *s)
{
	(void)f;
	(void)s;
	if (first > YDK_AUDIO_FRAMES || n > YDK_AUDIO_FRAMES - first) {
		return kIOReturnBadArgument;
	}
	memcpy(destBuf, (const char *)sampleBuf + (size_t)first * YDK_AUDIO_FRAME_BYTES, (size_t)n * YDK_AUDIO_FRAME_BYTES);
	return kIOReturnSuccess;
}

class YdkAudioDevice : public IOAudioDevice {
	OSDeclareDefaultStructors(YdkAudioDevice);
	bool addEngine(uint32_t stream);
public:
	virtual bool initHardware(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkAudioDevice, IOAudioDevice);

bool
YdkAudioDevice::addEngine(uint32_t stream)
{
	YdkAudioEngine *e = new YdkAudioEngine;
	bool ok = e && e->init(stream) && activateAudioEngine(e) == kIOReturnSuccess;
	OSSafeReleaseNULL(e); /* activateAudioEngine が自分の分を持つ */
	return ok;
}

bool
YdkAudioDevice::initHardware(IOService *provider)
{
	if (!IOAudioDevice::initHardware(provider)) {
		return false;
	}
	uint32_t have = ydk_audio_present();
	if (!(have & (YDK_AUDIO_HAS_OUT | YDK_AUDIO_HAS_IN))) {
		IOLog("YdkAudio: ホストにオーディオが無い (--audio の無い起動)\n");
		return false;
	}
	setFamilyManagePower(false); /* 親は IOResources で、電源の木は要らない */
	setDeviceName("yadokari Audio");
	setDeviceShortName("yadokari");
	setManufacturerName("yadokari");
	setDeviceTransportType(kIOAudioDeviceTransportTypePCI);
	bool out = (have & YDK_AUDIO_HAS_OUT) && addEngine(YDK_AUDIO_OUT);
	bool in = (have & YDK_AUDIO_HAS_IN) && addEngine(YDK_AUDIO_IN);
	IOLog("YdkAudio: 出力 %s、入力 %s\n", out ? "あり" : "なし", in ? "あり" : "なし");
	return out || in;
}
