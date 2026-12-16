/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu のディスクの kext (com.yadokari.driver.YdkDisk)。ydkd-xnu の --disk=ファイル (Windows のファイルの
 * 生のディスクのイメージ) を IOBlockStorageDevice として見せる。その上に IOStorageFamily の IOBlockStorageDriver、
 * IOMedia、区画の表 (GUID など)、IOMediaBSDClient が載り、/dev/disk0、/dev/disk0s1 … ができる。
 *
 * YdkDiskController が IOResources に合わせて起動し、ホストのディスクの数だけ YdkBlockDevice を作る。読み書きは
 * arch 層の ydk_disk_io (src/xnu-arch/disk_ydk.c、host ops の disk_io) で、その場で終わらせる (完了をすぐに呼ぶ)。
 * ホストのファイルが疎なら UNMAP (TRIM) も受ける (IOStorageFeatures の Unmap。APFS などが使わなくなったブロックを
 * 知らせると、ホストがファイルに穴を開けて場所を返す。arch 層の ydk_disk_unmap、host ops 版 23 の disk_unmap)
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorage.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <kern/thread.h>

extern "C" {
uint32_t ydk_disk_count(void);
uint64_t ydk_disk_size(uint32_t idx);
int ydk_disk_readonly(uint32_t idx);
int ydk_disk_io(uint32_t idx, int write, uint64_t off, void *buf, uint64_t len);
int ydk_disk_can_unmap(uint32_t idx);
int ydk_disk_unmap(uint32_t idx, uint64_t off, uint64_t len);
int ydk_disk_orig(uint64_t pa, uint64_t n, void *buf);
}

#define YDK_BLOCK 512ULL
#define YDK_CHUNK (1024 * 1024ULL)

class YdkBlockDevice : public IOBlockStorageDevice {
	OSDeclareDefaultStructors(YdkBlockDevice);
	uint32_t _idx;
	uint64_t _blocks;
	bool _ro;
	bool _unmapSeen;
	/*
	 * 中継のバッファ (YDK_CHUNK バイト) と錠は、読みと書き込みで別にする。前は 1 組で、1 回 200〜500 ms の書き込み
	 * (Windows の書き込みの絞り、疎なファイルの割り当て) の間、Windows のキャッシュに当たる速い読み (ページイン) まで
	 * その後ろで待った (g12h の ydk_fs: 1 ms を超えたフォルトの見本の半分以上がこの錠)。読み同士、書き込み同士は前と
	 * 同じく 1 つずつ (全部を同時にしても USB の HDD のシークが増えて消し合った。perf-3.md の 8)
	 */
	void *_buf;     /* 読みの中継 */
	IOLock *_lock;  /* 読みの錠 */
	void *_wbuf;    /* 書き込みの中継 */
	IOLock *_wlock; /* 書き込みの錠 */
public:
	bool initWithDisk(uint32_t idx);
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn doEjectMedia(void) APPLE_KEXT_OVERRIDE { return kIOReturnUnsupported; }
	virtual IOReturn doFormatMedia(UInt64) APPLE_KEXT_OVERRIDE { return kIOReturnUnsupported; }
	virtual UInt32 doGetFormatCapacities(UInt64 *caps, UInt32 max) const APPLE_KEXT_OVERRIDE
	{
		if (caps && max) {
			caps[0] = _blocks * YDK_BLOCK;
		}
		return 1;
	}
	virtual char *getVendorString(void) APPLE_KEXT_OVERRIDE { return (char *)"yadokari"; }
	virtual char *getProductString(void) APPLE_KEXT_OVERRIDE { return (char *)"Virtual Disk"; }
	virtual char *getRevisionString(void) APPLE_KEXT_OVERRIDE { return (char *)"1.0"; }
	virtual char *getAdditionalDeviceInfoString(void) APPLE_KEXT_OVERRIDE { return (char *)""; }
	virtual IOReturn reportBlockSize(UInt64 *bs) APPLE_KEXT_OVERRIDE { *bs = YDK_BLOCK; return kIOReturnSuccess; }
	virtual IOReturn reportEjectability(bool *e) APPLE_KEXT_OVERRIDE { *e = false; return kIOReturnSuccess; }
	virtual IOReturn reportMaxValidBlock(UInt64 *mb) APPLE_KEXT_OVERRIDE { *mb = _blocks - 1; return kIOReturnSuccess; }
	virtual IOReturn reportMediaState(bool *present, bool *changed) APPLE_KEXT_OVERRIDE
	{
		*present = true;
		if (changed) {
			*changed = false;
		}
		return kIOReturnSuccess;
	}
	virtual IOReturn reportRemovability(bool *r) APPLE_KEXT_OVERRIDE { *r = false; return kIOReturnSuccess; }
	virtual IOReturn reportWriteProtection(bool *wp) APPLE_KEXT_OVERRIDE { *wp = _ro; return kIOReturnSuccess; }
	virtual IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
	    IOStorageAttributes *attributes, IOStorageCompletion *completion) APPLE_KEXT_OVERRIDE;
	/*
	 * キャッシュの書き出しと barrier: 読み書きはホストのファイルへ直に (完了を返す前に) するので、装置の側に溜まる
	 * ものは無く、いつでも済んでいる。既定 (kIOReturnUnsupported) のままだと APFS の tx_flush が ENOTSUP で
	 * 進まず、書いた中身がディスクに出ない (umount も終わらない)
	 */
	virtual IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) APPLE_KEXT_OVERRIDE
	{
		return kIOReturnSuccess;
	}
	virtual IOReturn doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
	    IOStorageUnmapOptions options) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkBlockDevice, IOBlockStorageDevice);

bool
YdkBlockDevice::initWithDisk(uint32_t idx)
{
	if (!IOBlockStorageDevice::init(NULL)) {
		return false;
	}
	_idx = idx;
	_blocks = ydk_disk_size(idx) / YDK_BLOCK;
	_ro = ydk_disk_readonly(idx) != 0;
	_buf = IOMallocData(YDK_CHUNK);
	_lock = IOLockAlloc();
	if (!_buf || !_lock || !_blocks) {
		return false;
	}
	if (!_ro) {
		/* 書けるディスクだけ、書き込みの組を別に持つ (取れなければ読みの組を一緒に使う。前の形) */
		_wbuf = IOMallocData(YDK_CHUNK);
		_wlock = IOLockAlloc();
		if (!_wbuf || !_wlock) {
			if (_wbuf) {
				IOFreeData(_wbuf, YDK_CHUNK);
			}
			if (_wlock) {
				IOLockFree(_wlock);
			}
			_wbuf = NULL;
			_wlock = NULL;
		}
	}
	/*
	 * ディスクユーティリティなどが見る「つながり方」。Virtual Interface は DiskManagement が「ディスクイメージ」と
	 * 見なす (diskutil list の "(disk image)"、インストーラの isDiskImage)。読むだけのディスク (Recovery の
	 * BaseSystem。本物でもディスクイメージ) はそのまま、書けるディスク (macOS を入れる先) は本物の内蔵の SSD
	 * (T2 の Mac と同じ PCI-Express) として見せる
	 */
	if (!_ro) {
		OSDictionary *dc = OSDictionary::withCapacity(1);
		OSString *m = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
		if (dc && m) {
			dc->setObject(kIOPropertyMediumTypeKey, m);
			setProperty(kIOPropertyDeviceCharacteristicsKey, dc);
		}
		if (m) {
			m->release();
		}
		if (dc) {
			dc->release();
		}
	}
	/*
	 * UNMAP (TRIM): ホストのファイルが疎なら。IOBlockStorageDriver と IOMedia はこの欄を親へたどって読み、
	 * DKIOCGETFEATURES が DK_FEATURE_UNMAP を返す (APFS が使わなくなったブロックを知らせてくる)
	 */
	if (ydk_disk_can_unmap(idx)) {
		OSDictionary *f = OSDictionary::withCapacity(1);
		if (f) {
			f->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue);
			setProperty(kIOStorageFeaturesKey, f);
			f->release();
		}
	}
	OSDictionary *pc = OSDictionary::withCapacity(2);
	if (pc) {
		OSString *t = OSString::withCString(_ro ? kIOPropertyPhysicalInterconnectTypeVirtual :
		    kIOPropertyPhysicalInterconnectTypePCIExpress);
		OSString *l = OSString::withCString(kIOPropertyInternalKey);
		if (t) {
			pc->setObject(kIOPropertyPhysicalInterconnectTypeKey, t);
			t->release();
		}
		if (l) {
			pc->setObject(kIOPropertyPhysicalInterconnectLocationKey, l);
			l->release();
		}
		setProperty(kIOPropertyProtocolCharacteristicsKey, pc);
		pc->release();
	}
	return true;
}

void
YdkBlockDevice::free(void)
{
	if (_buf) {
		IOFreeData(_buf, YDK_CHUNK);
	}
	if (_lock) {
		IOLockFree(_lock);
	}
	if (_wbuf) {
		IOFreeData(_wbuf, YDK_CHUNK);
	}
	if (_wlock) {
		IOLockFree(_wlock);
	}
	IOBlockStorageDevice::free();
}

IOReturn
YdkBlockDevice::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
    IOStorageAttributes *attributes, IOStorageCompletion *completion)
{
	(void)attributes;
	if (block + nblks > _blocks || !buffer) {
		return kIOReturnBadArgument;
	}
	bool write = buffer->getDirection() == kIODirectionOut;
	if (write && _ro) {
		return kIOReturnNotWritable;
	}
	uint64_t total = nblks * YDK_BLOCK, done = 0;
	IOReturn rc = kIOReturnSuccess;
	IOLock *lock = write && _wlock ? _wlock : _lock;
	void *buf = write && _wbuf ? _wbuf : _buf;
	IOLockLock(lock);
	while (done < total) {
		uint64_t n = total - done < YDK_CHUNK ? total - done : YDK_CHUNK;
		if (write) {
			if (buffer->readBytes(done, buf, n) != n) {
				rc = kIOReturnIOError;
				break;
			}
			/* 実行のために書き換えたコードのページ (arch 層の patch_ydk.c) は、元の中身で書き出す */
			for (uint64_t o = 0; o < n;) {
				IOByteCount seg = 0;
				addr64_t pa = buffer->getPhysicalSegment(done + o, &seg, kIOMemoryMapperNone);
				if (pa == 0 || seg == 0) {
					break;
				}
				uint64_t m = seg < n - o ? seg : n - o;
				(void)ydk_disk_orig(pa, m, (uint8_t *)buf + o);
				o += m;
			}
			if (ydk_disk_io(_idx, 1, block * YDK_BLOCK + done, buf, n) < 0) {
				rc = kIOReturnIOError;
				break;
			}
		} else {
			if (ydk_disk_io(_idx, 0, block * YDK_BLOCK + done, buf, n) < 0 || buffer->writeBytes(done, buf, n) != n) {
				rc = kIOReturnIOError;
				break;
			}
		}
		done += n;
	}
	IOLockUnlock(lock);
	IOStorage::complete(completion, rc, rc == kIOReturnSuccess ? total : 0);
	return kIOReturnSuccess;
}

/*
 * 使わなくなったブロックを返す。ホストがファイルに穴を開ける (後で読むと 0)。読み書きの中継 (_buf) を使わないので
 * 錠は取らない (ホストの FSCTL_SET_ZERO_DATA は、ほかの所の ReadFile / WriteFile と同時でよい)
 */
IOReturn
YdkBlockDevice::doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount, IOStorageUnmapOptions options)
{
	(void)options;
	if (!ydk_disk_can_unmap(_idx)) {
		return kIOReturnUnsupported;
	}
	if (!_unmapSeen) {
		_unmapSeen = true;
		IOLog("YdkDisk: ディスク %u に UNMAP が届いた (最初の 1 回。回数と量は ydkd-xnu が終わる時に出す)\n", _idx);
	}
	for (UInt32 i = 0; i < extentsCount; i++) {
		UInt64 b = extents[i].blockStart, n = extents[i].blockCount;
		if (b > _blocks || n > _blocks - b) {
			return kIOReturnBadArgument;
		}
		if (n && ydk_disk_unmap(_idx, b * YDK_BLOCK, n * YDK_BLOCK) < 0) {
			return kIOReturnIOError;
		}
	}
	return kIOReturnSuccess;
}

/*
 * ホストのディスクの数だけ YdkBlockDevice を作る。
 *
 * 出す時: IOResources の IOBSD の照合が済んでから (IOFindBSDRoot が「!BSD」の前に待つのと同じ条件)。コントローラーは
 * IOResources (IOResourceMatch IOKit) に合わせて IOResources の IOConfigThread の上で起動するので、ここで直に
 * registerService すると、ディスクの照合 (GPT、APFS の入れ物) が IOResources の照合の残り (apfs.kext の IOResources
 * の driver など) と並んで走る。apfs の入れ物の起動が先に進むと待ち合いになりうる (止まり D。internal/design/stalls.md)。
 * 本物の Mac の内蔵のディスクは PCI の装置の上に遅れて出る。ここでは IOBSD の照合を待つスレッドから出す
 * (IOResources のスレッドの上で待つと、その照合そのものを止めてしまうので、別のスレッドで)。
 * 調べるための起動の引数: ydk_disk_early=1 (前の形: start の中で直に出す)、ydk_disk_delay=ミリ秒 (start の終わりで
 * IOResources のスレッドを止める。待ち合いの窓を広げて D を再現するため)
 */
class YdkDiskController : public IOService {
	OSDeclareDefaultStructors(YdkDiskController);
	void publishDisks(bool waitBsd);
	static void publishThread(void *arg, wait_result_t wr);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkDiskController, IOService);

void
YdkDiskController::publishThread(void *arg, wait_result_t wr)
{
	(void)wr;
	YdkDiskController *self = (YdkDiskController *)arg;
	OSDictionary *m = IOService::serviceMatching("IOResources");
	const OSSymbol *bsd = OSSymbol::withCString("IOBSD");
	if (m && bsd) {
		m->setObject("IOResourceMatched", bsd);   /* kIOResourceMatchedKey。gIOResourceMatchedKey は kext に出ていない */
		/* IOFindBSDRoot と同じ待ち。30 秒で来なければ待たずに出す */
		IOService *r = IOService::waitForMatchingService(m, 30ULL * 1000 * 1000 * 1000);
		if (r) {
			r->release();
		} else {
			IOLog("YdkDisk: IOBSD の照合が 30 秒で済まないので、待たずにディスクを出す\n");
		}
	}
	OSSafeReleaseNULL(bsd);
	OSSafeReleaseNULL(m);
	self->publishDisks(true);
	self->release();
	thread_terminate(current_thread());
}

bool
YdkDiskController::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	int early = 0;
	(void)PE_parse_boot_argn("ydk_disk_early", &early, sizeof(early));
	bool threaded = false;
	if (!early) {
		thread_t th;
		retain();
		if (kernel_thread_start(&YdkDiskController::publishThread, this, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
			threaded = true;
		} else {
			release();
			IOLog("YdkDisk: ディスクを出すスレッドを作れないので、ここで出す\n");
		}
	}
	if (!threaded) {
		publishDisks(false);   /* IOResources のスレッドの上では、BSD の名前 (IOBSD の照合の後) を待てない */
	}
	registerService();
	int delay = 0;
	if (PE_parse_boot_argn("ydk_disk_delay", &delay, sizeof(delay)) && delay > 0) {
		IOLog("YdkDisk: ydk_disk_delay: IOResources のスレッドを %d ms 止める (調べるため)\n", delay);
		IOSleep((unsigned)delay);
	}
	return true;
}

/* dev の下 (IOBlockStorageDriver の上) の、ディスク全体の IOMedia に BSD の名前が付いたか */
static bool
ydk_disk_bsd_named(IOService *dev)
{
	bool named = false;
	IORegistryIterator *it = IORegistryIterator::iterateOver(dev, gIOServicePlane, kIORegistryIterateRecursively);
	if (!it) {
		return false;
	}
	for (IORegistryEntry *e; !named && (e = it->getNextObject());) {
		named = e->getProperty("BSD Name") != NULL && e->getProperty("Whole") == kOSBooleanTrue;
	}
	it->release();
	return named;
}

/*
 * ディスクは 1 つずつ、前のディスク全体の IOMedia に BSD の名前 (diskN) が付いてから次を出す。並べて出すと、後の
 * ディスク (target.img) の照合が先に進んで disk0 を取ることがあり、rd=disk0s1 がその区画 (EFI) を指して root を
 * 付けられなかった (負荷の高い時や、ディスクのファイルが Windows の cache に載っている時)。BSD の番号は
 * IOMediaBSDClient が付く順に小さいものから取るので、待てば --disk の順と diskN の順が合う
 */
void
YdkDiskController::publishDisks(bool waitBsd)
{
	uint32_t n = ydk_disk_count();
	for (uint32_t i = 0; i < n; i++) {
		YdkBlockDevice *d = OSTypeAlloc(YdkBlockDevice);
		/*
		 * 場所 (YdkBlockDevice@0、@1 …) を付ける。無いと 2 つのディスクのレジストリのパスが同じ名前の兄弟になり、パスで
		 * 引くと最初のディスクに入る。bless はコンテナのパス + IOAPFSPreBootDevice ("Preboot@2") で Preboot を引くので、
		 * 2 つ目のディスク (target.img) の Preboot に辿り着けず誤り 3 になった (macOS の更新の apply の bless)
		 */
		char loc[12];
		snprintf(loc, sizeof(loc), "%u", i);
		bool ok = d && d->initWithDisk(i);
		if (ok) {
			d->setLocation(loc);
		}
		if (!ok || !d->attach(this)) {
			IOLog("YdkDisk: ディスク %u を作れない\n", i);
			if (d) {
				d->release();
			}
			continue;
		}
		d->registerService();
		IOLog("YdkDisk: ディスク %u (%llu MB%s)\n", i, ydk_disk_size(i) >> 20,
		    ydk_disk_readonly(i) ? "、読むだけ" : ydk_disk_can_unmap(i) ? "、UNMAP あり" : "");
		if (waitBsd && i + 1 < n) {
			int ms = 0;
			while (!ydk_disk_bsd_named(d) && ms < 10000) {
				IOSleep(5);
				ms += 5;
			}
			if (ms >= 10000) {
				IOLog("YdkDisk: ディスク %u に 10 秒で BSD の名前が付かないので、待たずに次を出す\n", i);
			}
		}
		d->release();
	}
}
