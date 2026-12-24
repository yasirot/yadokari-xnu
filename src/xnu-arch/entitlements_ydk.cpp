/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: コード署名の権限 (entitlement) を辞書にして引く (AMFI の kext の OSEntitlements の代わり)。
 *
 * 本物の Mac では AMFI の kext が署名を受け付けるとき (mpo_vnode_check_signature) に権限から OSEntitlements を作って
 * cs_blob の csb_entitlements に置き、XNU の権限の問い合わせ (IOTaskHasEntitlement など。amfi_t の
 * queryEntitlementBooleanWithProc ほか) に答える。ここには AMFI が無く、問い合わせにはどれも「無い」と答えていたので、
 * 権限の要る操作が断られた (Recovery の UserEventAgent の setiopolicy_np が EPERM で終わるなど)。
 *
 * ここでは署名の中の XML の権限 (CSMAGIC_EMBEDDED_ENTITLEMENTS) を OSUnserializeXML で OSDictionary にし、それを
 * csb_entitlements に置く (cs_blob を捨てるとき XNU が osobject_release する)。macf_ydk.c が作り、amfi_ydk.c が引く。
 * 権限の中身は確かめない (本物では AMFI が制限された権限を署名の種類と突き合わせる)。
 */
#include <libkern/c++/OSUnserialize.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSerialize.h>

extern "C" {
void *ydk_ent_from_blob(const void *blob, size_t len);
int ydk_ent_bool(void *ent, const char *name);
int ydk_ent_str(void *ent, const char *name, const char *value);
void *ydk_ent_copy(void *ent, const char *name);
void *ydk_ent_retain(void *ent);
void *ydk_ent_serialize(void *dict, const void **bytes, size_t *len);
}

/* blob: CS_GenericBlob (magic と長さ、big endian) と XML。長さは blob 全体 */
void *
ydk_ent_from_blob(const void *blob, size_t len)
{
	if (blob == nullptr || len <= 8 || len > (1u << 20)) {
		return nullptr;
	}
	const unsigned char *b = (const unsigned char *)blob;
	uint32_t magic = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
	if (magic != 0xfade7171u) { /* CSMAGIC_EMBEDDED_ENTITLEMENTS (XML) */
		return nullptr;
	}
	/* OSUnserializeXML は 0 で終わる文字列を要る */
	OSData *d = OSData::withBytes(b + 8, (unsigned int)(len - 8));
	if (d == nullptr) {
		return nullptr;
	}
	unsigned char z = 0;
	d->appendBytes(&z, 1);
	OSObject *o = OSUnserializeXML((const char *)d->getBytesNoCopy(), (size_t)d->getLength(), nullptr);
	d->release();
	OSDictionary *dict = OSDynamicCast(OSDictionary, o);
	if (dict == nullptr) {
		if (o != nullptr) {
			o->release();
		}
		return nullptr;
	}
	return dict;
}

static OSObject *
lookup(void *ent, const char *name)
{
	OSDictionary *dict = OSDynamicCast(OSDictionary, (OSObject *)ent);
	if (dict == nullptr || name == nullptr) {
		return nullptr;
	}
	return dict->getObject(name);
}

int
ydk_ent_bool(void *ent, const char *name)
{
	return lookup(ent, name) == kOSBooleanTrue;
}

int
ydk_ent_str(void *ent, const char *name, const char *value)
{
	OSString *s = OSDynamicCast(OSString, lookup(ent, name));
	return s != nullptr && value != nullptr && s->isEqualTo(value);
}

void *
ydk_ent_copy(void *ent, const char *name)
{
	OSObject *o = lookup(ent, name);
	if (o != nullptr) {
		o->retain();
	}
	return o;
}

void *
ydk_ent_retain(void *ent)
{
	if (ent != nullptr) {
		((OSObject *)ent)->retain();
	}
	return ent;
}

/*
 * 権限の辞書を OSSerialize の binary の形にする (本物の Quarantine.kext の entitlements_serialize と同じ)。返したものを呼んだ側が
 * osobject_release するまで bytes が使える。空か作れなければ NULL
 */
void *
ydk_ent_serialize(void *dict, const void **bytes, size_t *len)
{
	OSDictionary *d = OSDynamicCast(OSDictionary, (OSObject *)dict);
	if (d == nullptr || d->getCount() == 0) {
		return nullptr;
	}
	OSSerialize *s = OSSerialize::binaryWithCapacity(0x80);
	if (s == nullptr) {
		return nullptr;
	}
	if (!d->serialize(s)) {
		s->release();
		return nullptr;
	}
	*bytes = s->text();
	*len = s->getLength();
	return s;
}
