/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の入力の kext (com.yadokari.driver.YdkHID)。ydkd-xnu の --fb のウィンドウのキーボードとマウスを、
 * USB の HID の機器と同じく IOHIDFamily の IOHIDDevice として見せる。その上に IOHIDFamily の IOHIDInterface と
 * IOHIDEventDriver (IOHIDEventService) が載り、本物の Mac と同じ道で hidd / WindowServer (と single-user の
 * コンソール。IOHIDSystem の古い口) に届く。
 *
 * - YdkHIDController が IOResources に合わせて起動し、ホストに入力があれば (host ops 版 19) 2 つの機器を作る:
 *   キーボード (USB の boot keyboard と同じ report) と、絶対の位置のポインタ (QEMU の usb-tablet と同じ形。
 *   Generic Desktop の Mouse の中の絶対の X / Y。IOHIDEventDriver は digitizer の transducer として扱う)
 * - 受け取りのスレッドが arch 層の ydk_input_next / ydk_input_wait (src/xnu-arch/input_ydk.c) で入力を 1 つずつ
 *   受け、HID の report にして handleReport に渡す (USB の割り込みの転送が届いた時と同じ)
 * - その上の IOHIDInterface には、この kext の personality (Info.plist の「YdkHID Keyboard / Pointer Event Driver」。
 *   VendorID と ProductID で自分の機器だけに合う) で、IOHIDFamily の in-kernel の IOHIDEventDriver を付ける。
 *   本物の Mac (macOS 26) の USB の HID の機器には、kernelmanagerd が渡す DriverKit の AppleUserHIDDrivers.dext
 *   (AppleUserHIDEventDriver。IOProbeScore 1 で IOHIDFamily の PlugIns の personality に勝つ) が付く。IOHIDFamily の
 *   PlugIns の personality はどれも IOMatchDefer なので、kernelmanagerd が personality を渡すまで (ここでは起動から
 *   9 分ほど) IOHIDInterface の上に何も付かず、event の service も無い。自前の personality は IOMatchDefer を持たず、
 *   VendorID の点 (5000) で dext にも勝つので、機器ができた時に付く (dext の道で出る案 A の漏れも避ける)。
 *   起動の引数 ydk_hiddext=1 で ProductID を変えて自前の personality を外す (本物と同じ dext の道を試すとき)。
 *   どちらの道も機器に HIDDefaultBehavior が要る (initAs)
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSSerialize.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <ydk_xnu/host.h>

extern "C" {
int ydk_input_present(void);
int ydk_input_next(struct ydk_input_event *ev);
void ydk_input_wait(void);
}

/* KDK 26.7 の IOHIDFamily (2238.161) の IOHIDDevice の大きさ (MetaClass の構築子が渡す 0xd0)。見出しは 2238.120.5 */
static_assert(sizeof(IOHIDDevice) == 0xd0, "IOHIDDevice の見出しが出来合いの IOHIDFamily と合わない");

#define YDK_VENDOR 0x1209 /* pid.codes (試験用の番号) */

/* 起動の引数 ydk_hiddext=1: 自前の IOHIDEventDriver の personality を外し、DriverKit の dext に任せる */
static int ydk_hiddext;
/* 起動の引数 ydk_ios=1: ポインタを iOS 向けタッチスクリーン + Consumer ホーム/電源ボタンとして見せる */
static int ydk_ios_hid;

enum YdkHIDKind {
	YDK_HID_KBD = 0,
	YDK_HID_PTR = 1,
	YDK_HID_BTN = 2,   /* ydk_ios=1: Consumer Control (Menu=Home 0x40, Power 0x30) */
	YDK_HID_TOUCH = 3, /* ydk_ios=1: Digitizer Touch Screen (0x0D / 0x04) */
};

/* USB の boot keyboard と同じ: 修飾キー 8 ビット、予約 1 バイト、キー 6 個 (配列)。出力は LED 5 ビット */
static const uint8_t kbd_desc[] = {
	0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,                         /* Generic Desktop / Keyboard / Application */
	0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, /* 修飾キー (0xE0〜0xE7) */
	0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
	0x95, 0x01, 0x75, 0x08, 0x81, 0x01,                         /* 予約 */
	0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, /* LED (Num、Caps、Scroll、Compose、Kana) */
	0x91, 0x02,
	0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
	0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x26, 0xff, 0x00,       /* キー 6 個 (0〜0xFF) */
	0x05, 0x07, 0x19, 0x00, 0x2a, 0xff, 0x00, 0x81, 0x00,
	0xc0,
};
#define KBD_REPORT 8

/* 絶対の位置のポインタ: ボタン 5 個、X / Y (0〜32767、絶対)、ホイール (相対)、横のホイール (AC Pan、相対) */
static const uint8_t ptr_desc[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01,                         /* Generic Desktop / Mouse / Application */
	0x09, 0x01, 0xa1, 0x00,                                     /* Pointer / Physical */
	0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01, /* ボタン 1〜5 */
	0x95, 0x05, 0x75, 0x01, 0x81, 0x02,
	0x95, 0x01, 0x75, 0x03, 0x81, 0x01,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f, /* X、Y (絶対) */
	0x35, 0x00, 0x46, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
	0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x35, 0x00, 0x45, 0x00, /* ホイール (相対) */
	0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
	0x05, 0x0c, 0x0a, 0x38, 0x02, 0x15, 0x81, 0x25, 0x7f,       /* Consumer / AC Pan (相対) */
	0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
	0xc0,
	0xc0,
};
#define PTR_REPORT 7

/* ydk_ios=1: Consumer Control (bit 0 = Menu/Home 0x40, bit 1 = Power 0x30) */
static const uint8_t btn_desc[] = {
	0x05, 0x0c,                   /* Usage Page (Consumer) */
	0x09, 0x01,                   /* Usage (Consumer Control) */
	0xa1, 0x01,                   /* Collection (Application) */
	0x15, 0x00,                   /*   Logical Minimum (0) */
	0x25, 0x01,                   /*   Logical Maximum (1) */
	0x75, 0x01,                   /*   Report Size (1) */
	0x95, 0x02,                   /*   Report Count (2) */
	0x09, 0x40,                   /*   Usage (Menu = iOS Home Button) */
	0x09, 0x30,                   /*   Usage (Power = iOS Lock/Wake) */
	0x81, 0x02,                   /*   Input (Data, Var, Abs) */
	0x75, 0x06,                   /*   Report Size (6) */
	0x95, 0x01,                   /*   Report Count (1) */
	0x81, 0x01,                   /*   Input (Const) */
	0xc0,                         /* End Collection */
};
#define BTN_REPORT 1

/* ydk_ios=1: Digitizer Touch Screen (single finger, abs X/Y 0..32767) */
static const uint8_t touch_desc[] = {
	0x05, 0x0d,                   /* Usage Page (Digitizers) */
	0x09, 0x04,                   /* Usage (Touch Screen) */
	0xa1, 0x01,                   /* Collection (Application) */
	0x09, 0x22,                   /*   Usage (Finger) */
	0xa1, 0x02,                   /*   Collection (Logical) */
	0x09, 0x42,                   /*     Usage (Tip Switch) */
	0x09, 0x32,                   /*     Usage (In Range) */
	0x09, 0x47,                   /*     Usage (Confidence) */
	0x15, 0x00,                   /*     Logical Minimum (0) */
	0x25, 0x01,                   /*     Logical Maximum (1) */
	0x75, 0x01,                   /*     Report Size (1) */
	0x95, 0x03,                   /*     Report Count (3) */
	0x81, 0x02,                   /*     Input (Data, Var, Abs) */
	0x75, 0x05,                   /*     Report Size (5) */
	0x95, 0x01,                   /*     Report Count (1) */
	0x81, 0x03,                   /*     Input (Const, Var, Abs) */
	0x09, 0x51,                   /*     Usage (Contact Identifier) */
	0x75, 0x08,                   /*     Report Size (8) */
	0x95, 0x01,                   /*     Report Count (1) */
	0x25, 0x7f,                   /*     Logical Maximum (127) */
	0x81, 0x02,                   /*     Input (Data, Var, Abs) */
	0x05, 0x01,                   /*     Usage Page (Generic Desktop) */
	0x09, 0x30,                   /*     Usage (X) */
	0x09, 0x31,                   /*     Usage (Y) */
	0x15, 0x00,                   /*     Logical Minimum (0) */
	0x26, 0xff, 0x7f,             /*     Logical Maximum (32767) */
	0x35, 0x00,                   /*     Physical Minimum (0) */
	0x46, 0xff, 0x7f,             /*     Physical Maximum (32767) */
	0x75, 0x10,                   /*     Report Size (16) */
	0x95, 0x02,                   /*     Report Count (2) */
	0x81, 0x02,                   /*     Input (Data, Var, Abs) */
	0xc0,                         /*   End Collection */
	0x05, 0x0d,                   /*   Usage Page (Digitizers) */
	0x09, 0x54,                   /*   Usage (Contact Count) */
	0x15, 0x00,                   /*   Logical Minimum (0) */
	0x25, 0x0a,                   /*   Logical Maximum (10) */
	0x35, 0x00,                   /*   Physical Minimum (0) */
	0x45, 0x00,                   /*   Physical Maximum (0) */
	0x75, 0x08,                   /*   Report Size (8) */
	0x95, 0x01,                   /*   Report Count (1) */
	0x81, 0x02,                   /*   Input (Data, Var, Abs) */
	0xc0,                         /* End Collection */
};
#define TOUCH_REPORT 7

class YdkHIDDevice : public IOHIDDevice {
	OSDeclareDefaultStructors(YdkHIDDevice);
	YdkHIDKind _kind;
	uint32_t _count;
	IOBufferMemoryDescriptor *_md;
	uint8_t _report[KBD_REPORT]; /* 最後に送った report (getReport に答える) */
public:
	bool initAs(YdkHIDKind kind);
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn newReportDescriptor(IOMemoryDescriptor **desc) const APPLE_KEXT_OVERRIDE;
	virtual OSString *newTransportString() const APPLE_KEXT_OVERRIDE
	{
		if (_kind == YDK_HID_TOUCH || _kind == YDK_HID_BTN) {
			return OSString::withCString("SPI");
		}
		return OSString::withCString(kIOHIDTransportUSBValue);
	}
	virtual OSString *newManufacturerString() const APPLE_KEXT_OVERRIDE { return OSString::withCString("yadokari"); }
	virtual OSString *newProductString() const APPLE_KEXT_OVERRIDE
	{
		switch (_kind) {
		case YDK_HID_KBD: return OSString::withCString("yadokari Virtual Keyboard");
		case YDK_HID_BTN: return OSString::withCString("yadokari Virtual Buttons");
		case YDK_HID_TOUCH: return OSString::withCString("yadokari Virtual TouchScreen");
		default: return OSString::withCString("yadokari Virtual Tablet");
		}
	}
	virtual OSNumber *newVendorIDNumber() const APPLE_KEXT_OVERRIDE { return OSNumber::withNumber(YDK_VENDOR, 32); }
	/* Info.plist の自前の personality は ProductID 1〜4 に合う。ydk_hiddext=1 なら +0x10 (合わせない) */
	virtual OSNumber *newProductIDNumber() const APPLE_KEXT_OVERRIDE
	{
		uint32_t pid = (uint32_t)_kind + 1;
		return OSNumber::withNumber(pid + (ydk_hiddext ? 0x10 : 0), 32);
	}
	virtual OSNumber *newVersionNumber() const APPLE_KEXT_OVERRIDE { return OSNumber::withNumber(0x100, 32); }
	virtual OSNumber *newLocationIDNumber() const APPLE_KEXT_OVERRIDE
	{
		return OSNumber::withNumber(0x59440001u + (uint32_t)_kind, 32);
	}
	virtual OSString *newSerialNumberString() const APPLE_KEXT_OVERRIDE
	{
		switch (_kind) {
		case YDK_HID_KBD: return OSString::withCString("YDK-KBD");
		case YDK_HID_BTN: return OSString::withCString("YDK-BTN");
		case YDK_HID_TOUCH: return OSString::withCString("YDK-TOUCH");
		default: return OSString::withCString("YDK-PTR");
		}
	}
	virtual OSNumber *newCountryCodeNumber() const APPLE_KEXT_OVERRIDE { return OSNumber::withNumber((uint32_t)0, 32); }
	virtual IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void send(const uint8_t *rep, uint32_t len);
	uint32_t count() const { return _count; }
};

OSDefineMetaClassAndStructors(YdkHIDDevice, IOHIDDevice);

bool
YdkHIDDevice::initAs(YdkHIDKind kind)
{
	if (!IOHIDDevice::init(NULL)) {
		return false;
	}
	_kind = kind;
	_md = IOBufferMemoryDescriptor::withCapacity(KBD_REPORT, kIODirectionOutIn);
	/*
	 * IOHIDFamily の IOHIDEventDriver の personality は「HIDDefaultBehavior」を持ち、機器の側にもそれが無いと合わない
	 * (IOHIDFamilyPrivate.cpp の MatchPropertyTable)。本物の Mac では USB などの HID の機器のドライバーの personality
	 * が持っていて、機器の性質になる
	 */
	setProperty("HIDDefaultBehavior", "");
	if (_kind == YDK_HID_TOUCH || _kind == YDK_HID_BTN) {
		setProperty("Built-In", kOSBooleanTrue);
		if (_kind == YDK_HID_TOUCH) {
			setProperty("DisplayIntegrated", kOSBooleanTrue);
			setProperty("MTBuiltin", kOSBooleanTrue);
			setProperty("Authenticated", kOSBooleanTrue);
			setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
			setProperty("displayUUID", "52564700-5247-8000-8000-000052470001");
			setProperty("ReportInterval", (uint32_t)8000, 32);
			OSDictionary *sd = OSDictionary::withCapacity(2);
			if (sd) {
				OSNumber *w = OSNumber::withNumber((uint32_t)6850, 32);
				OSNumber *h = OSNumber::withNumber((uint32_t)14850, 32);
				if (w) { sd->setObject("Width", w); w->release(); }
				if (h) { sd->setObject("Height", h); h->release(); }
				setProperty("SurfaceDimensions", sd);
				sd->release();
			}
		}
	}
	return _md != NULL;
}

void
YdkHIDDevice::free(void)
{
	OSSafeReleaseNULL(_md);
	IOHIDDevice::free();
}

IOReturn
YdkHIDDevice::newReportDescriptor(IOMemoryDescriptor **desc) const
{
	const uint8_t *d = ptr_desc;
	size_t n = sizeof(ptr_desc);
	switch (_kind) {
	case YDK_HID_KBD: d = kbd_desc; n = sizeof(kbd_desc); break;
	case YDK_HID_BTN: d = btn_desc; n = sizeof(btn_desc); break;
	case YDK_HID_TOUCH: d = touch_desc; n = sizeof(touch_desc); break;
	default: break;
	}
	IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(d, n, kIODirectionOutIn);
	if (!md) {
		return kIOReturnNoMemory;
	}
	*desc = md;
	return kIOReturnSuccess;
}

IOReturn
YdkHIDDevice::getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options)
{
	(void)options;
	if (type != kIOHIDReportTypeInput || !report) {
		return kIOReturnUnsupported;
	}
	uint32_t len = PTR_REPORT;
	if (_kind == YDK_HID_KBD) len = KBD_REPORT;
	else if (_kind == YDK_HID_BTN) len = BTN_REPORT;
	else if (_kind == YDK_HID_TOUCH) len = TOUCH_REPORT;
	report->writeBytes(0, _report, len);
	return kIOReturnSuccess;
}

/* キーボードの LED (出力の report)。光らせる物は無いので受けるだけ */
IOReturn
YdkHIDDevice::setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options)
{
	(void)report;
	(void)type;
	(void)options;
	return kIOReturnSuccess;
}

/* report を 1 つ送る (受け取りのスレッドだけが呼ぶ) */
void
YdkHIDDevice::send(const uint8_t *rep, uint32_t len)
{
	memcpy(_report, rep, len);
	_md->setLength(len);
	_md->writeBytes(0, rep, len);
	IOReturn r = handleReport(_md, kIOHIDReportTypeInput, 0);
	_count++;
	if (_count <= 4 || r != kIOReturnSuccess) {
		const char *kname = _kind == YDK_HID_KBD ? "キーボード" :
		    _kind == YDK_HID_BTN ? "ボタン" : _kind == YDK_HID_TOUCH ? "タッチ" : "ポインタ";
		IOLog("YdkHID: %s の report %u (%02x %02x %02x %02x %02x %02x %02x) -> %#x\n", kname,
		    _count, rep[0], len > 1 ? rep[1] : 0, len > 2 ? rep[2] : 0, len > 3 ? rep[3] : 0,
		    len > 4 ? rep[4] : 0, len > 5 ? rep[5] : 0, len > 6 ? rep[6] : 0, r);
	}
	setProperty("YdkReportCount", _count, 32);
}

/*
 * 確かめるための見張り (起動引数 ydk_hidtap=1)。ポインタの IOHIDEventService (IOHIDEventDriver) を、hidd の
 * IOHIDEventServiceUserClient と同じ口 (IOHIDEventService::open に Action を渡す) で開き、届いた IOHIDEvent の種類と
 * 位置を IOLog に出す。single-user では hidd が動かず、digitizer の event は古い口 (IOHIDSystem) にも行かないので、
 * ポインタが IOHIDFamily の上まで届いたことをこれで見る。キーボードの service は開かない (開くと single-user の
 * コンソールへの古い口 (keyboard shim) が閉じる。IOHIDEventService::open)。
 * IOHIDEvent と IOHIDEventService の見出しは公開のソースに無いもの (IOHIDEventTypes.h、iig の出力) を読むので、要る
 * 関数だけをここで宣言し、仮想でない呼び方 (記号への直の呼び出し) にする (出来合いの IOHIDFamily と vtable の並びが
 * 違っても呼び違えない)。event の種類と欄の番号は macOS の SDK の IOKit/hid/IOHIDEventTypes.h のもの
 */
class IOHIDEvent : public OSObject {
public:
	static IOHIDEvent *digitizerEvent(uint64_t timeStamp, uint32_t transducerID, uint32_t type, bool inRange,
	    uint32_t buttonState, IOFixed x, IOFixed y, IOFixed z, IOFixed tipPressure, IOFixed auxPressure,
	    IOFixed twist, IOOptionBits options);
	uint32_t getType();
	IOFixed getFixedValue(uint32_t key, IOOptionBits options);
	SInt32 getIntegerValue(uint32_t key, IOOptionBits options);
	void setIntegerValue(uint32_t key, SInt32 value, IOOptionBits options);
	void setFixedValue(uint32_t key, IOFixed value, IOOptionBits options);
	void appendChild(IOHIDEvent *child);
};
class IOHIDEventService : public IOService {
public:
	typedef void (*Action)(OSObject *target, OSObject *sender, void *context, OSObject *event, IOOptionBits options);
	bool open(IOService *client, IOOptionBits options, void *context, Action action);
	void dispatchEvent(IOHIDEvent *event, IOOptionBits options);
};
#define YDK_EV_KEYBOARD 3
#define YDK_EV_SCROLL 6
#define YDK_EV_DIGITIZER 11
#define YDK_EV_POINTER 17
#define YDK_EV_FIELD(type, n) (((uint32_t)(type) << 16) | (n))

static uint32_t ydk_tap_count;

static void
ydk_tap_event(OSObject *target, OSObject *sender, void *context, OSObject *obj, IOOptionBits options)
{
	(void)target;
	(void)sender;
	(void)context;
	(void)options;
	IOHIDEvent *ev = (IOHIDEvent *)obj;
	uint32_t n = ++ydk_tap_count;
	uint32_t type = ev->getType();
	/* 最初の 16 個、100 個ごと、種類かボタンが変わった時に出す */
	static uint32_t last_type;
	static int last_b;
	int nb = type != YDK_EV_SCROLL ? ev->getIntegerValue(YDK_EV_FIELD(type, 3), 0) : 0;
	bool changed = type != last_type || nb != last_b;
	last_type = type;
	last_b = nb;
	if (n > 16 && n % 100 != 0 && !changed) {
		return;
	}
	if (type == YDK_EV_DIGITIZER || type == YDK_EV_POINTER || type == YDK_EV_SCROLL) {
		/* X、Y (と Z) は欄の 0、1、2。pointer と digitizer の 3 はボタン。IOFixed (16.16) を 1/1000 にして出す */
		IOFixed x = ev->getFixedValue(YDK_EV_FIELD(type, 0), 0);
		IOFixed y = ev->getFixedValue(YDK_EV_FIELD(type, 1), 0);
		int b = nb;
		IOLog("YdkHID tap: event %u 種類 %u x %d/1000 y %d/1000 ボタン %#x\n", n, type,
		    (int)(((int64_t)x * 1000) >> 16), (int)(((int64_t)y * 1000) >> 16), b);
	} else {
		IOLog("YdkHID tap: event %u 種類 %u\n", n, type);
	}
}

/* 機器を作り、受け取りのスレッドを動かす */
class YdkHIDController : public IOService {
	OSDeclareDefaultStructors(YdkHIDController);
	YdkHIDDevice *_kbd;
	YdkHIDDevice *_ptr;
	YdkHIDDevice *_btn;
	YdkHIDDevice *_touch;
	IOHIDEventService *volatile _touch_svc;
	uint8_t _mods;
	uint8_t _keys[6];
	uint8_t _btn_state;
	bool _touch_down;
	uint32_t _touch_ev_count;
	int _tap;
	static void run(void *arg, wait_result_t wr);
	static void watch(void *arg, wait_result_t wr);
	void handle(const struct ydk_input_event *ev);
	YdkHIDDevice *make(YdkHIDKind kind);
	static bool tap_published(void *target, void *ref, IOService *svc, IONotifier *n);
	static bool ios_touch_published(void *target, void *ref, IOService *svc, IONotifier *n);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkHIDController, IOService);

YdkHIDDevice *
YdkHIDController::make(YdkHIDKind kind)
{
	YdkHIDDevice *d = OSTypeAlloc(YdkHIDDevice);
	if (!d || !d->initAs(kind) || !d->attach(this)) {
		IOLog("YdkHID: kind %d を作れない\n", (int)kind);
		OSSafeReleaseNULL(d);
		return NULL;
	}
	if (!d->start(this)) {
		IOLog("YdkHID: kind %d の start に失敗\n", (int)kind);
		d->detach(this);
		OSSafeReleaseNULL(d);
		return NULL;
	}
	return d;
}

bool
YdkHIDController::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	int dext = 0, ios = 0;
	ydk_hiddext = PE_parse_boot_argn("ydk_hiddext", &dext, sizeof(dext)) && dext;
	ydk_ios_hid = PE_parse_boot_argn("ydk_ios", &ios, sizeof(ios)) && ios;
	if (!ydk_input_present()) {
		IOLog("YdkHID: ホストに入力が無い (--fb の無い起動)\n");
		return false;
	}
	_kbd = make(YDK_HID_KBD);
	if (ydk_ios_hid) {
		OSDictionary *tm = serviceMatching("IOHIDEventService");
		if (tm) {
			(void)addMatchingNotification(gIOFirstPublishNotification, tm, &YdkHIDController::ios_touch_published, this);
			tm->release();
		}
		_touch = make(YDK_HID_TOUCH);
		_btn = make(YDK_HID_BTN);
	} else {
		_ptr = make(YDK_HID_PTR);
	}
	thread_t th;
	if (kernel_thread_start(&YdkHIDController::run, this, &th) != KERN_SUCCESS) {
		IOLog("YdkHID: 受け取りのスレッドを作れない\n");
		return false;
	}
	thread_deallocate(th);
	int tap = 0;
	if (PE_parse_boot_argn("ydk_hidtap", &tap, sizeof(tap)) && tap) {
		_tap = tap;
		if (tap & 5) {
			OSDictionary *m = serviceMatching("IOHIDEventService");
			if (m) {
				(void)addMatchingNotification(gIOFirstPublishNotification, m, &YdkHIDController::tap_published, this);
				m->release();
			}
		}
		if ((tap & 2) && kernel_thread_start(&YdkHIDController::watch, this, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		}
	}
	registerService();
	if (ydk_ios_hid) {
		IOLog("YdkHID: iOS モード (キーボード%s、タッチ%s、ホーム/電源ボタン%s)\n",
		    _kbd ? "あり" : "なし", _touch ? "あり" : "なし", _btn ? "あり" : "なし");
	} else {
		IOLog("YdkHID: キーボード%s、ポインタ%s\n", _kbd ? "あり" : "なし", _ptr ? "あり" : "なし");
	}
	return true;
}

/*
 * 見張り: 出てきた IOHIDEventService のうち自分のもの (VendorID と PrimaryUsage で見分ける) を開く。ydk_hidtap の
 * 1 のビットでポインタ、4 のビットでキーボード (multi-user で。single-user ではコンソールへの古い口が閉じるので付けない)
 */
bool
YdkHIDController::tap_published(void *target, void *ref, IOService *svc, IONotifier *n)
{
	(void)ref;
	(void)n;
	OSNumber *vid = OSDynamicCast(OSNumber, svc->getProperty(kIOHIDVendorIDKey));
	OSNumber *pu = OSDynamicCast(OSNumber, svc->getProperty(kIOHIDPrimaryUsageKey));
	int tap = ((YdkHIDController *)target)->_tap;
	bool ptr = pu && pu->unsigned32BitValue() == kHIDUsage_GD_Mouse && (tap & 1);
	bool kbd = pu && pu->unsigned32BitValue() == kHIDUsage_GD_Keyboard && (tap & 4);
	if (!vid || vid->unsigned32BitValue() != YDK_VENDOR || !(ptr || kbd)) {
		return true;
	}
	bool ok = ((IOHIDEventService *)svc)->open((IOService *)target, 0, NULL, ydk_tap_event);
	IOLog("YdkHID tap: %s を開いた (%d)\n", svc->getName(), ok);
	return true;
}

bool
YdkHIDController::ios_touch_published(void *target, void *ref, IOService *svc, IONotifier *n)
{
	(void)target;
	(void)ref;
	(void)n;
	OSNumber *vid = OSDynamicCast(OSNumber, svc->getProperty(kIOHIDVendorIDKey));
	OSNumber *pup = OSDynamicCast(OSNumber, svc->getProperty(kIOHIDPrimaryUsagePageKey));
	OSNumber *pu = OSDynamicCast(OSNumber, svc->getProperty(kIOHIDPrimaryUsageKey));
	if (!vid || vid->unsigned32BitValue() != YDK_VENDOR) {
		return true;
	}
	uint32_t up = pup ? pup->unsigned32BitValue() : 0;
	uint32_t u = pu ? pu->unsigned32BitValue() : 0;
	if (up == 0x0d && u == 0x04) {
		svc->setProperty("Built-In", kOSBooleanTrue);
		svc->setProperty("DisplayIntegrated", kOSBooleanTrue);
		svc->setProperty("Authenticated", kOSBooleanTrue);
		svc->setProperty("MTBuiltin", kOSBooleanTrue);
		svc->setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
		svc->setProperty("Transport", "SPI");
		svc->setProperty("displayUUID", "52564700-5247-8000-8000-000052470001");
		OSDictionary *sd = OSDictionary::withCapacity(2);
		if (sd) {
			OSNumber *w = OSNumber::withNumber((uint32_t)6850, 32);
			OSNumber *h = OSNumber::withNumber((uint32_t)14850, 32);
			if (w) { sd->setObject("Width", w); w->release(); }
			if (h) { sd->setObject("Height", h); h->release(); }
			svc->setProperty("SurfaceDimensions", sd);
			sd->release();
		}
		YdkHIDController *ctrl = (YdkHIDController *)target;
		if (ctrl && !ctrl->_touch_svc) {
			svc->retain();
			ctrl->_touch_svc = (IOHIDEventService *)svc;
		}
		IOLog("YdkHID: iOS touch service %s (0x%llx) decorated + hooked for direct digitizer dispatch\n",
		    svc->getName(), svc->getRegistryEntryID());
	} else if (up == 0x0c) {
		svc->setProperty("Built-In", kOSBooleanTrue);
		svc->setProperty("Transport", "SPI");
	}
	return true;
}

/*
 * 見張り (ydk_hidtap の 2 のビット): 機器から下の IOService の木 (IOHIDInterface、その上のドライバー (IOHIDEventDriver
 * か DriverKit の AppleUserHIDEventService)、user client (WindowServer などの IOHIDEventServiceUserClient)) を 5 秒ごとに
 * 見て、木か report の数が変わったら IOLog に出す。ioreg の代わり (multi-user の Recovery にはシェルが無い)。
 * IOHIDEventServiceUserClient は DebugState (入れた event の数、共有の輪の head / tail) も出す。tail まで head が
 * 進んでいれば、利用者のプロセス (WindowServer の IOHIDEventSystem) が event を読み出している
 */
#define YDK_WATCH_UC 8
struct ydk_walk {
	char *buf;
	size_t size;
	size_t at;
	IORegistryEntry *uc[YDK_WATCH_UC];
	int nuc;
};

static void
ydk_tree(IORegistryEntry *e, int depth, struct ydk_walk *w)
{
	if (w->at + 160 >= w->size) {
		return;
	}
	char line[160];
	const char *creator = "";
	OSString *cr = OSDynamicCast(OSString, e->getProperty(kIOUserClientCreatorKey));
	if (cr) {
		creator = cr->getCStringNoCopy();
	}
	const char *cls = e->getMetaClass()->getClassName();
	snprintf(line, sizeof(line), "%*s%s <%s>%s%s\n", depth * 2, "", e->getName(), cls, *creator ? " " : "", creator);
	size_t n = strlen(line);
	memcpy(w->buf + w->at, line, n + 1);
	w->at += n;
	if (e->getProperty("DebugState") && w->nuc < YDK_WATCH_UC) {
		e->retain();
		w->uc[w->nuc++] = e;
	}
	if (depth >= 5) {
		return;
	}
	OSIterator *it = e->getChildIterator(gIOServicePlane);
	if (!it) {
		return;
	}
	while (IORegistryEntry *c = OSDynamicCast(IORegistryEntry, it->getNextObject())) {
		ydk_tree(c, depth + 1, w);
	}
	it->release();
}

/* 長い文字列を行に分けて出す (IOLog の 1 回の長さには限りがある) */
static void
ydk_log_chunks(const char *tag, const char *s)
{
	char part[200];
	size_t len = strlen(s);
	for (size_t off = 0; off < len; off += sizeof(part) - 1) {
		strlcpy(part, s + off, sizeof(part));
		IOLog("%s%s\n", tag, part);
	}
}

void
YdkHIDController::watch(void *arg, wait_result_t wr)
{
	(void)wr;
	YdkHIDController *self = (YdkHIDController *)arg;
	static char buf[8192], last[8192];
	struct ydk_walk w;
	uint32_t last_reports = 0;
	last[0] = 0;
	for (int round = 0; round < 360; round++) {
		w.buf = buf;
		w.size = sizeof(buf);
		w.at = 0;
		w.nuc = 0;
		buf[0] = 0;
		ydk_tree(self, 0, &w);
		uint32_t reports = (self->_kbd ? self->_kbd->count() : 0) + (self->_ptr ? self->_ptr->count() : 0) +
		    (self->_touch ? self->_touch->count() : 0) + (self->_btn ? self->_btn->count() : 0);
		if (strcmp(buf, last) != 0 || reports != last_reports) {
			IOLog("YdkHID 木 (%d 秒、report %u 個):\n", round * 5, reports);
			char *p = buf;
			while (*p) {
				char *e = strchr(p, '\n');
				if (!e) {
					break;
				}
				*e = 0;
				IOLog("YdkHID 木 | %s\n", p);
				*e = '\n';
				p = e + 1;
			}
			for (int i = 0; i < w.nuc; i++) {
				OSObject *ds = w.uc[i]->copyProperty("DebugState");
				OSSerialize *ser = OSSerialize::withCapacity(1024);
				if (ds && ser && ds->serialize(ser)) {
					char tag[64];
					snprintf(tag, sizeof(tag), "YdkHID 木 | %s 0x%llx DebugState: ", w.uc[i]->getName(),
					    w.uc[i]->getRegistryEntryID());
					ydk_log_chunks(tag, ser->text());
				}
				OSSafeReleaseNULL(ser);
				OSSafeReleaseNULL(ds);
			}
			memcpy(last, buf, w.at + 1);
			last_reports = reports;
		}
		for (int i = 0; i < w.nuc; i++) {
			w.uc[i]->release();
		}
		IOSleep(5000);
	}
}

void
YdkHIDController::run(void *arg, wait_result_t wr)
{
	(void)wr;
	YdkHIDController *self = (YdkHIDController *)arg;
	struct ydk_input_event ev;
	for (;;) {
		while (ydk_input_next(&ev)) {
			self->handle(&ev);
		}
		ydk_input_wait();
	}
}

void
YdkHIDController::handle(const struct ydk_input_event *ev)
{
	if (ev->kind == YDK_INPUT_KEY) {
		uint32_t u = ev->usage;
		/* ydk_ios=1: Home (0x4A) / F1 (0x3A) -> iOS Home Button (Consumer Menu 0x40); End (0x4D) / F2 (0x3B) -> Power (0x30) */
		if (_btn && (u == 0x4a || u == 0x3a || u == 0x4d || u == 0x3b)) {
			uint8_t bit = (u == 0x4a || u == 0x3a) ? 0x01 : 0x02;
			_btn_state = ev->down ? (_btn_state | bit) : (_btn_state & ~bit);
			uint8_t rep[BTN_REPORT] = {_btn_state};
			_btn->send(rep, BTN_REPORT);
			return;
		}
		if (!_kbd) {
			return;
		}
		if (u >= 0xe0 && u <= 0xe7) {
			uint8_t bit = (uint8_t)(1u << (u - 0xe0));
			_mods = ev->down ? (_mods | bit) : (_mods & ~bit);
		} else if (u >= 0x04 && u <= 0xdd) {
			int at = -1;
			for (int i = 0; i < 6; i++) {
				if (_keys[i] == u) {
					at = i;
				}
			}
			if (ev->down && at < 0) {
				/* 7 個目からは捨てる (boot keyboard の配列は 6 個) */
				for (int i = 0; i < 6; i++) {
					if (_keys[i] == 0) {
						_keys[i] = (uint8_t)u;
						break;
					}
				}
			} else if (!ev->down && at >= 0) {
				for (int i = at; i < 5; i++) {
					_keys[i] = _keys[i + 1];
				}
				_keys[5] = 0;
			}
		} else {
			return;
		}
		uint8_t rep[KBD_REPORT] = {_mods, 0, _keys[0], _keys[1], _keys[2], _keys[3], _keys[4], _keys[5]};
		_kbd->send(rep, KBD_REPORT);
	} else if (ev->kind == YDK_INPUT_POINTER) {
		uint32_t x = ev->x > YDK_INPUT_ABS_MAX ? YDK_INPUT_ABS_MAX : ev->x;
		uint32_t y = ev->y > YDK_INPUT_ABS_MAX ? YDK_INPUT_ABS_MAX : ev->y;
		if (_touch) {
			bool down = (ev->buttons & 1) != 0;
			bool was_down = _touch_down;
			if (!down && !was_down) {
				return; /* ホバー移動は無視 */
			}
			_touch_down = down;
			IOHIDEventService *tsvc = _touch_svc;
			if (tsvc) {
				/*
				 * iOS backboardd (BKDirectTouchState) が要求するマルチタッチ IOHIDEvent コレクションを直接発行する:
				 * - options に IsAbsolute(0x1) | IsCollection(0x2) | IsBuiltIn(0x10) | IsDisplayIntegrated(0x80000) | Range/Touch を渡す
				 *   (IOHIDEvent::readBytes は event->_options [rdi+0x48] をそのままシリアライズするため options 引数が必須)
				 * - kIOHIDEventFieldIsBuiltIn (0x4) = 1 を親子両方に設定する
				 * - GenerationCount (0xb001b) は 0 のままにする (通常タッチ。非ゼロは deferred update 扱いになる)
				 */
				uint64_t ts = mach_absolute_time();
				IOFixed fx = (IOFixed)(((int64_t)x << 16) / YDK_INPUT_ABS_MAX);
				IOFixed fy = (IOFixed)(((int64_t)y << 16) / YDK_INPUT_ABS_MAX);
				uint32_t child_mask = down ? (was_down ? 0x04u /* Position */ : 0x27u /* Range|Touch|Position|Identity */) : 0x03u /* Range|Touch */;
				uint32_t parent_mask = down ? (was_down ? 0x04u /* Position */ : 0x03u /* Range|Touch */) : 0x03u /* Range|Touch */;
				IOOptionBits p_opts = 0x00080013u | (down ? 0x00030000u : 0u);
				IOOptionBits c_opts = 0x00080011u | (down ? 0x00030000u : 0u);
				IOHIDEvent *parent = IOHIDEvent::digitizerEvent(ts, 0, 3 /* Hand */, down, 0, fx, fy, 0,
				    down ? 0x10000 : 0, 0, 0, p_opts);
				IOHIDEvent *child = IOHIDEvent::digitizerEvent(ts, 1, 2 /* Finger */, down, 0, fx, fy, 0,
				    down ? 0x10000 : 0, 0, 0, c_opts);
				if (parent && child) {
					parent->setIntegerValue(0x00004 /* IsBuiltIn */, 1, 0);
					parent->setIntegerValue(0xb0016 /* Collection */, 1, 0);
					parent->setIntegerValue(0xb0019 /* IsDisplayIntegrated */, 1, 0);
					parent->setIntegerValue(0xb0007 /* EventMask */, (SInt32)parent_mask, 0);
					parent->setIntegerValue(0xb0008 /* Range */, down ? 1 : 0, 0);
					parent->setIntegerValue(0xb0009 /* Touch */, down ? 1 : 0, 0);
					parent->setIntegerValue(0xb0018 /* ChildEventMask */, (SInt32)child_mask, 0);

					child->setIntegerValue(0x00004 /* IsBuiltIn */, 1, 0);
					child->setIntegerValue(0xb0005 /* Index */, 1, 0);
					child->setIntegerValue(0xb0006 /* Identity */, 2, 0);
					child->setIntegerValue(0xb0007 /* EventMask */, (SInt32)child_mask, 0);
					child->setIntegerValue(0xb0008 /* Range */, down ? 1 : 0, 0);
					child->setIntegerValue(0xb0009 /* Touch */, down ? 1 : 0, 0);
					child->setIntegerValue(0xb0016 /* Collection */, 0, 0);
					child->setIntegerValue(0xb0019 /* IsDisplayIntegrated */, 1, 0);
					child->setFixedValue(0xb0011 /* Quality */, down ? (1 << 16) : 0, 0);
					child->setFixedValue(0xb0013 /* Density */, down ? (1 << 16) : 0, 0);
					child->setFixedValue(0xb0014 /* MajorRadius */, down ? (5 << 16) : 0, 0);
					child->setFixedValue(0xb0015 /* MinorRadius */, down ? (5 << 16) : 0, 0);

					parent->appendChild(child);
					child->release();
					tsvc->dispatchEvent(parent, 0);
					if (++_touch_ev_count <= 8) {
						IOLog("YdkHID: direct iOS touch #%u down=%d fx=%d/1000 fy=%d/1000 pm=%#x cm=%#x bi=%d di=%d col=%d\n",
						    _touch_ev_count, down ? 1 : 0,
						    (int)(((int64_t)fx * 1000) >> 16), (int)(((int64_t)fy * 1000) >> 16),
						    parent_mask, child_mask,
						    (int)parent->getIntegerValue(0x00004, 0),
						    (int)parent->getIntegerValue(0xb0019, 0),
						    (int)parent->getIntegerValue(0xb0016, 0));
					}
					parent->release();
					return;
				}
				if (child) child->release();
				if (parent) parent->release();
			}
			uint8_t flags = down ? 0x07 : 0x04; /* bit0=TipSwitch, bit1=InRange, bit2=Confidence */
			uint8_t rep[TOUCH_REPORT] = {flags, 1, (uint8_t)x, (uint8_t)(x >> 8),
				                     (uint8_t)y, (uint8_t)(y >> 8), 1};
			_touch->send(rep, TOUCH_REPORT);
			return;
		}
		if (!_ptr) {
			return;
		}
		int w = ev->wheel, h = ev->hwheel;
		w = w > 127 ? 127 : w < -127 ? -127 : w;
		h = h > 127 ? 127 : h < -127 ? -127 : h;
		uint8_t rep[KBD_REPORT] = {(uint8_t)(ev->buttons & 0x1f), (uint8_t)x, (uint8_t)(x >> 8), (uint8_t)y,
			                   (uint8_t)(y >> 8), (uint8_t)(int8_t)w, (uint8_t)(int8_t)h, 0};
		_ptr->send(rep, PTR_REPORT);
	}
}
