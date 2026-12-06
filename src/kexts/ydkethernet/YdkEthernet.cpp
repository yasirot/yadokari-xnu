/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の Ethernet の kext (com.yadokari.driver.YdkEthernet)。ydkd-xnu の --net (ユーザーモードの NAT、
 * libslirp) とフレームを交換する内蔵の Ethernet を、IONetworkingFamily の IOEthernetController として見せる。
 * その上に IONetworkingFamily の IOEthernetInterface (BSD の ifnet) が載り、configd の InterfaceNamer が en0 と
 * 名付け、IPConfiguration が DHCP で番地をもらう (本物の Mac の内蔵の Ethernet と同じ道。internal/design/network.md)。
 *
 * - YdkNetDevice が IOResources に (IOBSD が出てから) 合わせて起動し、ホストにネットワークがあれば "built-in" を
 *   持って registerService する (本物では内蔵の Ethernet の PCI の装置)。IONetworkInterface はこれを見て IOBuiltin と
 *   IOPrimaryInterface を決める
 * - YdkEthernet (IOEthernetController) がその上に合う。送るのは outputPacket (呼んだスレッドで、ホストに写して戻る)。
 *   受けるのは受け取りのスレッド (arch 層の ydk_net_recv / ydk_net_wait。入力の YdkHID と同じ形)
 * IONetworkingFamily は KDK の出来合いのもの (3.4)。見出しは IONetworkingFamily-188 のソースで、出荷版の vtable に
 * 合わせて __PRIVATE_SPI__ を定義して読む。大きさは出来合いの MetaClass の構築子が渡す値で確かめる
 */
#define __PRIVATE_SPI__ 1
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>
#include <kern/thread.h>
#include <net/ethernet.h>
#include <ydk_xnu/host.h>

extern "C" {
int ydk_net_present(void);
void ydk_net_mac(uint8_t mac[6]);
int ydk_net_send(const void *frame, uint32_t len);
int ydk_net_recv(void *buf, uint32_t size);
void ydk_net_wait(void);
}

/* KDK 26.7.3 (25G342) の IONetworkingFamily 3.4 の x86_64 の MetaClass の構築子が渡す大きさ */
static_assert(sizeof(IONetworkController) == 0x110, "IONetworkController の見出しが出来合いのものと合わない");
static_assert(sizeof(IOEthernetController) == 0x118, "IOEthernetController の見出しが出来合いのものと合わない");
static_assert(sizeof(IONetworkInterface) == 0x110, "IONetworkInterface の見出しが出来合いのものと合わない");
static_assert(sizeof(IOEthernetInterface) == 0x148, "IOEthernetInterface の見出しが出来合いのものと合わない");

#define YDK_LINK_SPEED (1000ULL * 1000 * 1000)

class YdkNetDevice : public IOService {
	OSDeclareDefaultStructors(YdkNetDevice);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkNetDevice, IOService);

bool
YdkNetDevice::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	if (!ydk_net_present()) {
		IOLog("YdkEthernet: ホストにネットワークが無い (--net の無い起動)\n");
		return false;
	}
	/* IONetworkInterface::init は controller の provider の "built-in" で IOBuiltin を、unit 0 なら IOPrimaryInterface を決める */
	OSData *d = OSData::withCapacity(0);
	if (d) {
		setProperty("built-in", d);
		d->release();
	}
	setProperty("location", "1");
	/*
	 * configd の InterfaceNamer は、名前の記録に無い新しい interface を IORegistry が静まるまで名付けない (ここでは
	 * configd の起動から 30 秒ほど)。本物の内蔵の Ethernet と同じく、親に予約の unit (デバイスツリーの
	 * network-interface-unit-en) を持たせて、静まるのを待たずに en0 と名付けさせる
	 */
	uint32_t unit = 0;
	OSData *u = OSData::withBytes(&unit, sizeof(unit));
	if (u) {
		setProperty("network-interface-unit-en", u);
		u->release();
	}
	registerService();
	return true;
}

class YdkEthernet : public IOEthernetController {
	OSDeclareDefaultStructors(YdkEthernet);
	IOEthernetInterface *_netif;
	IONetworkStats *_stats;
	IOLock *_txlock;
	volatile bool _enabled;
	uint8_t _mac[6];
	uint32_t _rxdrops, _txdrops;
	uint8_t _tx[YDK_NET_FRAME_MAX];
	uint8_t _rx[YDK_NET_FRAME_MAX];
	static void rxThread(void *arg, wait_result_t wr);
	void receive(void);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getHardwareAddress(IOEthernetAddress *addr) APPLE_KEXT_OVERRIDE;
	virtual IOReturn enable(IONetworkInterface *netif) APPLE_KEXT_OVERRIDE;
	virtual IOReturn disable(IONetworkInterface *netif) APPLE_KEXT_OVERRIDE;
	/* IOBSD は YdkNetDevice が待ったので、IONetworkController::start の待ちは要らない */
	virtual UInt32 getFeatures() const APPLE_KEXT_OVERRIDE { return kIONetworkFeatureNoBSDWait; }
	virtual UInt32 outputPacket(mbuf_t m, void *param) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setPromiscuousMode(bool active) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }
	virtual IOReturn setMulticastMode(bool active) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }
	virtual IOReturn setMulticastList(IOEthernetAddress *addrs, UInt32 count) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }
	virtual const OSString *newVendorString() const APPLE_KEXT_OVERRIDE { return OSString::withCString("yadokari"); }
	virtual const OSString *newModelString() const APPLE_KEXT_OVERRIDE { return OSString::withCString("Virtual Ethernet"); }
};

OSDefineMetaClassAndStructors(YdkEthernet, IOEthernetController);

bool
YdkEthernet::start(IOService *provider)
{
	if (!IOEthernetController::start(provider)) {
		return false;
	}
	ydk_net_mac(_mac);
	_txlock = IOLockAlloc();
	if (!_txlock) {
		return false;
	}
	OSDictionary *media = OSDictionary::withCapacity(1);
	IONetworkMedium *medium = IONetworkMedium::medium(kIOMediumEthernetAuto | kIOMediumOptionFullDuplex, YDK_LINK_SPEED);
	bool ok = media && medium && IONetworkMedium::addMedium(media, medium) && publishMediumDictionary(media);
	OSSafeReleaseNULL(media);
	if (!ok) {
		OSSafeReleaseNULL(medium);
		IOLog("YdkEthernet: medium を出せない\n");
		return false;
	}
	setSelectedMedium(medium);
	setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, medium, YDK_LINK_SPEED);
	medium->release();
	/* registerService は attachInterface に任せず、性質をそろえてから自分でする */
	if (!attachInterface((IONetworkInterface **)&_netif, false)) {
		IOLog("YdkEthernet: interface を付けられない\n");
		return false;
	}
	if (IONetworkData *nd = _netif->getNetworkData(kIONetworkStatsKey)) {
		_stats = (IONetworkStats *)nd->getBuffer();
	}
	thread_t th;
	if (kernel_thread_start(&YdkEthernet::rxThread, this, &th) != KERN_SUCCESS) {
		IOLog("YdkEthernet: 受け取りのスレッドを作れない\n");
		return false;
	}
	thread_deallocate(th);
	_netif->registerService();
	IOLog("YdkEthernet: MAC %02x:%02x:%02x:%02x:%02x:%02x\n", _mac[0], _mac[1], _mac[2], _mac[3], _mac[4], _mac[5]);
	return true;
}

void
YdkEthernet::free(void)
{
	if (_txlock) {
		IOLockFree(_txlock);
		_txlock = NULL;
	}
	IOEthernetController::free();
}

IOReturn
YdkEthernet::getHardwareAddress(IOEthernetAddress *addr)
{
	memcpy(addr->bytes, _mac, 6);
	return kIOReturnSuccess;
}

IOReturn
YdkEthernet::enable(IONetworkInterface *netif)
{
	(void)netif;
	_enabled = true;
	return kIOReturnSuccess;
}

IOReturn
YdkEthernet::disable(IONetworkInterface *netif)
{
	(void)netif;
	_enabled = false;
	return kIOReturnSuccess;
}

/*
 * 出力の待ち行列を持たないので、IONetworkInterface (if_output) を呼んだスレッドがそのまま来る (いくつも同時に来る)。
 * 戻り値は if_output の errno になるので、落としても kIOReturnOutputSuccess を返す (線の上で落ちたのと同じ)
 */
UInt32
YdkEthernet::outputPacket(mbuf_t m, void *param)
{
	(void)param;
	size_t len = mbuf_pkthdr_len(m);
	int r = -1;
	if (_enabled && len >= ETHER_HDR_LEN && len <= YDK_NET_FRAME_MAX) {
		if (mbuf_next(m) == NULL && mbuf_len(m) == len) {
			r = ydk_net_send(mbuf_data(m), (uint32_t)len);
		} else {
			IOLockLock(_txlock);
			if (mbuf_copydata(m, 0, len, _tx) == 0) {
				r = ydk_net_send(_tx, (uint32_t)len);
			}
			IOLockUnlock(_txlock);
		}
	}
	if (_stats) {
		r == 0 ? _stats->outputPackets++ : _stats->outputErrors++;
	}
	if (r != 0 && _txdrops++ < 4) {
		IOLog("YdkEthernet: 送れなかった (%zu バイト)\n", len);
	}
	freePacket(m);
	return kIOReturnOutputSuccess;
}

void
YdkEthernet::rxThread(void *arg, wait_result_t wr)
{
	(void)wr;
	YdkEthernet *self = (YdkEthernet *)arg;
	for (;;) {
		self->receive();
		ydk_net_wait();
	}
}

/* 届いたフレームを取り尽くす。inputPacket は待ち行列に積み、最後に flushInputQueue で BSD に渡す */
void
YdkEthernet::receive(void)
{
	uint32_t queued = 0;
	for (;;) {
		int n = ydk_net_recv(_rx, sizeof(_rx));
		if (n == 0) {
			break;
		}
		mbuf_t m = NULL;
		if (n < ETHER_HDR_LEN || !_enabled || !_netif || !(m = allocatePacket((UInt32)n)) ||
		    mbuf_copyback(m, 0, (size_t)n, _rx, MBUF_WAITOK) != 0) {
			if (m) {
				freePacket(m);
			}
			if (_stats) {
				_stats->inputErrors++;
			}
			/* enable の前 (起動の途中) に届いたものは落としてよい */
			if (_enabled && _rxdrops++ < 4) {
				IOLog("YdkEthernet: 受けたフレームを落とした (%d バイト)\n", n);
			}
			continue;
		}
		if (_stats) {
			_stats->inputPackets++;
		}
		_netif->inputPacket(m, (UInt32)n, IONetworkInterface::kInputOptionQueuePacket);
		if (++queued >= 64) {
			_netif->flushInputQueue();
			queued = 0;
		}
	}
	if (queued && _netif) {
		_netif->flushInputQueue();
	}
}
