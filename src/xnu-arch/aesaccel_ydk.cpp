/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: arm64e ゲスト向けの仮想 IOAESAccelerator ドライバ。
 *
 * Apple Silicon 実機では IOCryptoAcceleratorFamily.kext + AppleS8000AES.kext が IOAESAccelerator サービスを
 * 提供し、FairPlayIOKit.kext 等が IOService::waitForService("IOAESAccelerator") と仮想関数 (+0x890 performAES、
 * +0x8a0 getSupportedOptions) を通じてハードウェア AES エンジンを使う。x86_64 ホストにはその実ハードウェアが無いため、
 * FairPlayIOKit::_initKernelAESHW が status == -40 で失敗し、fairplayd が即終了していた。
 *
 * ここでは実機のハードウェア鍵 (UID/GID/SEP) の偽装や抽出は一切行わず、この VM のローカルなシード (SMBIOS の
 * system-id / serial 等を SHA-256 でハッシュしたローカル鍵) と、カーネル内蔵のソフトウェア AES (aes_ydk.c:
 * FIPS-197 検証済みの ECB / CBC / CTR) のみで仮想 IOAESAccelerator を実装する。
 *
 * arm64e の kext から x86_64 カーネル内のこのクラスの仮想関数を呼ぶため、a64k_ydk.c の a64k_arm_for_x86 から
 * ydk_aesaccel_armvt_slots / ydk_aesaccel_patch_armvt を呼び、arm64e の vtable 配列 (+0x888, +0x890, +0x8a0, +0x8c0)
 * を対応する C 関数へ結ぶ。
 *
 * ydk_a64=1 の時のみ登録し、起動引数 ydk_a64_aesaccel=0 で無効化できる。
 * getSupportedOptions の戻り値は既定 0x05 (基本 AES + CTR) で、ydk_a64_aesaccel_opts=<整数> で変更可能。
 */
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
int ydk_aes_crypt_raw(int mode, int enc, const uint8_t *key, size_t key_nbytes, uint8_t iv[16],
    const uint8_t *in, uint8_t *out, size_t len); /* aes_ydk.c */
void ydk_sha256_buf(const void *data, size_t len, uint8_t out[32]); /* crypto_ydk.c */
uint32_t ydk_smbios_value(const char *key, char *dst, uint32_t room); /* devtree.c */
uint32_t ydk_aesaccel_armvt_slots(const char *class_name);
void ydk_aesaccel_patch_armvt(uint64_t *slots, uint32_t nslots);
}

/* IOCryptoAcceleratorFamily.kext の IOAESAccelerator と同じメモリ配置 */
struct YdkIOAESIV {
	uint8_t iv[16];
};

struct YdkIOAESKeyData {
	uint32_t keyLength; /* ビット数 (128, 192, 256) */
	uint8_t  key[32];   /* カスタム鍵 (keyType == 0 の時) */
	uint32_t keyType;   /* 下位 31 ビットが鍵種別 (0=custom, 0x3e8=GID0, 0x3e9=GID1, 0x7d0=UID, ...) */
	uint32_t extra;
};

/* IOAESOperation (AppleS8000AES::_configureAES で確認した値) */
enum {
	YDK_IOAES_OP_CBC_ENCRYPT = 0,
	YDK_IOAES_OP_CBC_DECRYPT = 1,
	YDK_IOAES_OP_ECB_ENCRYPT = 2,
	YDK_IOAES_OP_ECB_DECRYPT = 3,
	YDK_IOAES_OP_CTR_ENCRYPT = 4,
	YDK_IOAES_OP_CTR_DECRYPT = 5,
};

/* この VM ローカルの種 (再起動を跨いで一貫させるが、実機の鍵は一切使わない) */
static uint8_t g_local_seed[32];
static bool g_local_seed_ready;

static void
aesaccel_init_seed(void)
{
	if (g_local_seed_ready) {
		return;
	}
	uint8_t material[256];
	size_t pos = 0;
	static const char tag[] = "yadokari-xnu:virtual-ioaes-local-seed:v1:";
	memcpy(material + pos, tag, sizeof(tag) - 1);
	pos += sizeof(tag) - 1;

	char buf[96];
	uint32_t n = ydk_smbios_value("system-id", buf, sizeof(buf));
	if (n > 1 && pos + n - 1 < sizeof(material)) {
		memcpy(material + pos, buf, n - 1);
		pos += n - 1;
	}
	memset_s(buf, sizeof(buf), 0, sizeof(buf));

	n = ydk_smbios_value("serial", buf, sizeof(buf));
	if (n > 1 && pos + n - 1 < sizeof(material)) {
		memcpy(material + pos, buf, n - 1);
		pos += n - 1;
	}
	memset_s(buf, sizeof(buf), 0, sizeof(buf));

	ydk_sha256_buf(material, pos, g_local_seed);
	memset_s(material, sizeof(material), 0, sizeof(material));
	g_local_seed_ready = true;
}

static void
aesaccel_derive_local_key(uint32_t key_type, uint8_t out_key[32])
{
	aesaccel_init_seed();
	uint8_t in[48];
	memcpy(in, g_local_seed, 32);
	static const char ktag[12] = "YDK-KEY-V1:";
	memcpy(in + 32, ktag, 12);
	in[44] = (uint8_t)(key_type & 0xff);
	in[45] = (uint8_t)((key_type >> 8) & 0xff);
	in[46] = (uint8_t)((key_type >> 16) & 0xff);
	in[47] = (uint8_t)((key_type >> 24) & 0xff);
	ydk_sha256_buf(in, sizeof(in), out_key);
	memset_s(in, sizeof(in), 0, sizeof(in));
}

static bool
aesaccel_decode_op(uint32_t op, int *mode, int *enc)
{
	switch (op) {
	case YDK_IOAES_OP_CBC_ENCRYPT: *mode = 1; *enc = 1; return true;
	case YDK_IOAES_OP_CBC_DECRYPT: *mode = 1; *enc = 0; return true;
	case YDK_IOAES_OP_ECB_ENCRYPT: *mode = 0; *enc = 1; return true;
	case YDK_IOAES_OP_ECB_DECRYPT: *mode = 0; *enc = 0; return true;
	case YDK_IOAES_OP_CTR_ENCRYPT: *mode = 2; *enc = 1; return true;
	case YDK_IOAES_OP_CTR_DECRYPT: *mode = 2; *enc = 0; return true;
	default: return false;
	}
}

static bool
aesaccel_select_key(const YdkIOAESKeyData *kd, uint8_t key_buf[32], size_t *key_nbytes)
{
	if (kd == NULL) {
		return false;
	}
	uint32_t kt = kd->keyType & 0x7fffffffu;
	uint32_t bits = kd->keyLength;
	if (kt == 0) {
		if (bits != 128 && bits != 192 && bits != 256) {
			return false;
		}
		*key_nbytes = bits / 8;
		memcpy(key_buf, kd->key, *key_nbytes);
		return true;
	}
	/* 非カスタム鍵 (UID / GID / 派生特殊鍵): ローカル仮想鍵を鍵種別ごとに決定論的に生成 */
	aesaccel_derive_local_key(kt, key_buf);
	if (bits == 128 || bits == 192 || bits == 256) {
		*key_nbytes = bits / 8;
	} else {
		*key_nbytes = 32; /* 既定 256-bit */
	}
	return true;
}

static uint32_t
aesaccel_options_value(void)
{
	static int cached = -1;
	if (cached < 0) {
		uint32_t v = 0x05u; /* bit0: 基本 AES (CBC/ECB), bit2: CTR */
		(void)PE_parse_boot_argn("ydk_a64_aesaccel_opts", &v, sizeof(v));
		cached = (int)v;
	}
	return (uint32_t)cached;
}

static IOReturn
ydk_aesaccel_perform_iomd(void *self, IOMemoryDescriptor *src, IOMemoryDescriptor *dst, uint64_t len,
    YdkIOAESIV *iv, uint32_t op, YdkIOAESKeyData *keyData, uint64_t srcOffset, uint64_t dstOffset,
    void (*cb)(void *, int), void *cbArg)
{
	(void)self;
	static uint32_t log_count;
	if (log_count < 32) {
		log_count++;
		uint32_t kt = keyData ? (keyData->keyType & 0x7fffffffu) : 0xffffffffu;
		uint32_t kl = keyData ? keyData->keyLength : 0;
		IOLog("ydk: IOAESAccelerator: performAES #%u op=%u keyType=%#x keyBits=%u len=%llu iv=%d off=(%llu,%llu) cb=%d\n",
		    log_count, op, kt, kl, (unsigned long long)len, iv != NULL ? 1 : 0,
		    (unsigned long long)srcOffset, (unsigned long long)dstOffset, cb != NULL ? 1 : 0);
	}
	if (src == NULL || dst == NULL || keyData == NULL) {
		return kIOReturnBadArgument;
	}
	if (len == 0 || (len & 15) != 0 || len > (8ULL * 1024 * 1024)) {
		return kIOReturnBadArgument;
	}
	int mode = 0, enc = 0;
	if (!aesaccel_decode_op(op, &mode, &enc)) {
		IOLog("ydk: IOAESAccelerator: 未対応の op=%u\n", op);
		return kIOReturnUnsupported;
	}
	uint8_t key[32];
	size_t key_nbytes = 0;
	if (!aesaccel_select_key(keyData, key, &key_nbytes)) {
		IOLog("ydk: IOAESAccelerator: 不正な鍵指定 keyType=%#x keyBits=%u\n",
		    keyData->keyType, keyData->keyLength);
		return kIOReturnBadArgument;
	}

	/* src / dst を準備 (src == dst のインプレース呼び出しが多い) */
	bool same = (src == dst);
	IOReturn pr = src->prepare(kIODirectionNone);
	if (pr != kIOReturnSuccess) {
		memset_s(key, sizeof(key), 0, sizeof(key));
		IOLog("ydk: IOAESAccelerator: src->prepare 失敗 (%#x)\n", pr);
		return pr;
	}
	if (!same) {
		pr = dst->prepare(kIODirectionNone);
		if (pr != kIOReturnSuccess) {
			src->complete(kIODirectionNone);
			memset_s(key, sizeof(key), 0, sizeof(key));
			IOLog("ydk: IOAESAccelerator: dst->prepare 失敗 (%#x)\n", pr);
			return pr;
		}
	}

	uint8_t iv_local[16] = { 0 };
	if (iv != NULL) {
		memcpy(iv_local, iv->iv, 16);
	}

	uint8_t stack_buf[4096];
	uint8_t *buf = stack_buf;
	size_t chunk_cap = sizeof(stack_buf);
	if (len > chunk_cap) {
		size_t alloc_sz = len > 65536 ? 65536 : (size_t)len;
		uint8_t *heap = (uint8_t *)IOMallocData(alloc_sz);
		if (heap != NULL) {
			buf = heap;
			chunk_cap = alloc_sz;
		}
	}

	IOReturn ret = kIOReturnSuccess;
	uint64_t done = 0;
	while (done < len) {
		size_t chunk = (size_t)((len - done) > chunk_cap ? chunk_cap : (len - done));
		IOByteCount got = src->readBytes((IOByteCount)(srcOffset + done), buf, chunk);
		if (got != chunk) {
			ret = kIOReturnVMError;
			break;
		}
		if (ydk_aes_crypt_raw(mode, enc, key, key_nbytes, iv_local, buf, buf, chunk) != 0) {
			ret = kIOReturnError;
			break;
		}
		IOByteCount put = dst->writeBytes((IOByteCount)(dstOffset + done), buf, chunk);
		if (put != chunk) {
			ret = kIOReturnVMError;
			break;
		}
		done += chunk;
	}

	if (ret == kIOReturnSuccess && iv != NULL && mode != 0) {
		memcpy(iv->iv, iv_local, 16);
	}

	memset_s(buf, chunk_cap, 0, chunk_cap);
	if (buf != stack_buf) {
		IOFreeData(buf, chunk_cap);
	}
	memset_s(key, sizeof(key), 0, sizeof(key));
	memset_s(iv_local, sizeof(iv_local), 0, sizeof(iv_local));

	if (!same) {
		dst->complete(kIODirectionNone);
	}
	src->complete(kIODirectionNone);

	if (cb != NULL) {
		cb(cbArg, ret);
	}
	return ret;
}

static IOReturn
ydk_aesaccel_perform_va(void *self, void *src, void *dst, task_t task, uint64_t len,
    YdkIOAESIV *iv, uint32_t op, YdkIOAESKeyData *keyData, void (*cb)(void *, int), void *cbArg)
{
	if (src == NULL || dst == NULL || len == 0) {
		return kIOReturnBadArgument;
	}
	IOMemoryDescriptor *smd = IOMemoryDescriptor::withAddressRange(
	    (mach_vm_address_t)(uintptr_t)src, (mach_vm_size_t)len, kIODirectionOut, task);
	IOMemoryDescriptor *dmd = (src == dst) ? smd : IOMemoryDescriptor::withAddressRange(
	    (mach_vm_address_t)(uintptr_t)dst, (mach_vm_size_t)len, kIODirectionIn, task);
	if (smd == NULL || dmd == NULL) {
		if (dmd != NULL && dmd != smd) {
			dmd->release();
		}
		if (smd != NULL) {
			smd->release();
		}
		return kIOReturnNoMemory;
	}
	IOReturn r = ydk_aesaccel_perform_iomd(self, smd, dmd, len, iv, op, keyData, 0, 0, cb, cbArg);
	if (dmd != smd) {
		dmd->release();
	}
	smd->release();
	return r;
}

static uint32_t
ydk_aesaccel_supported_options(void *self)
{
	(void)self;
	uint32_t opts = aesaccel_options_value();
	static bool logged;
	if (!logged) {
		logged = true;
		IOLog("ydk: IOAESAccelerator: getSupportedOptions -> %#x\n", opts);
	}
	return opts;
}

static void
ydk_aesaccel_disable_hw_key(void *self, uint32_t key_id)
{
	(void)self;
	IOLog("ydk: IOAESAccelerator: disableHardwareKey(%#x) (仮想鍵のため無視)\n", key_id);
}

/*
 * a64k_ydk.c の a64k_arm_for_x86 から呼ばれる: IOAESAccelerator の arm64e vtable 拡張枠。
 * IOCryptoAcceleratorFamily.kext (arm64e) の vtable 配置:
 *   +0x888 (slot 273): performAES(void*, void*, task*, ...)
 *   +0x890 (slot 274): performAES(IOMemoryDescriptor*, IOMemoryDescriptor*, ...)
 *   +0x8a0 (slot 276): getSupportedOptions()
 *   +0x8c0 (slot 280): disableHardwareKey(uint32_t)
 */
uint32_t
ydk_aesaccel_armvt_slots(const char *class_name)
{
	if (class_name != NULL && strcmp(class_name, "IOAESAccelerator") == 0) {
		return 288;
	}
	return 0;
}

void
ydk_aesaccel_patch_armvt(uint64_t *slots, uint32_t nslots)
{
	if (nslots > (0x888u / 8u)) {
		slots[0x888u / 8u] = (uint64_t)(uintptr_t)ydk_aesaccel_perform_va;
	}
	if (nslots > (0x890u / 8u)) {
		slots[0x890u / 8u] = (uint64_t)(uintptr_t)ydk_aesaccel_perform_iomd;
	}
	if (nslots > (0x8a0u / 8u)) {
		slots[0x8a0u / 8u] = (uint64_t)(uintptr_t)ydk_aesaccel_supported_options;
	}
	if (nslots > (0x8c0u / 8u)) {
		slots[0x8c0u / 8u] = (uint64_t)(uintptr_t)ydk_aesaccel_disable_hw_key;
	}
}

class IOAESAccelerator : public IOService
{
	OSDeclareDefaultStructors(IOAESAccelerator);
};

OSDefineMetaClassAndStructors(IOAESAccelerator, IOService);

void
ydk_aesaccel_register(void)
{
	int on = 1;
	(void)PE_parse_boot_argn("ydk_a64_aesaccel", &on, sizeof(on));
	if (!on) {
		IOLog("ydk: IOAESAccelerator: ydk_a64_aesaccel=0 のため登録しない\n");
		return;
	}
	aesaccel_init_seed();
	IOAESAccelerator *acc = OSTypeAlloc(IOAESAccelerator);
	if (acc == NULL) {
		return;
	}
	if (acc->init() && acc->attach(IOService::getPlatform())) {
		acc->setProperty("Algorithm", "AES-CBC");
		acc->setProperty("ydk-virtual", kOSBooleanTrue);
		acc->registerService();
		IOLog("ydk: IOAESAccelerator: arm64 向け仮想 AES アクセラレータを登録した (ローカル鍵 + SW AES、opts=%#x)\n",
		    aesaccel_options_value());
	}
	acc->release();
}
