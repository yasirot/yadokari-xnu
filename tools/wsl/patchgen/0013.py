#!/usr/bin/env python3
# patches/xnu/0013 (Apple の出来合いの kext を読み込めるようにする: corecrypto.kext と AppleImage4.kext) を作る。
#   python3 -I tools/wsl/patchgen/0013.py
# yadokari-xnu では arch 層 (src/xnu-arch/crypto_ydk.c) が起動の早い段で暗号の関数の表とカーネルの乱数の生成器
# (cckprng) を登録する (本物の Mac では corecrypto の kext の仕事)。APFS を試すために KDK の corecrypto.kext
# (apfs.kext と AppleImage4.kext が依存する) を読み込むと、その kext の start も register_and_init_prng を呼び、
# assert(!prng_ready) で止まる。先に登録した arch 層の生成器を残し、二度目の登録は報告して無視する
# (register_crypto_functions は元から二度目に -1 を返すだけ)。corecrypto の kext が書き出す cc* の関数は、登録と
# 関係なく依存する kext から直接呼ばれる。
# AppleImage4.kext の start (image4_start → expert_dump → _darwin_cpl0_query_property_bool) は、名前の無い (NULL の)
# 性質を IORegistryEntry::getProperty(const char *) で引き、OSSymbol::withCString(NULL) の strnlen で落ちる。NULL の
# 名前には NULL (性質なし) を返す。
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
from common import make_patch

HEADER = """From: yasirot <none@none.com>
Subject: [PATCH 0013] prng, iokit: room for Apple's prebuilt corecrypto and AppleImage4 kexts

A user-mode XNU registers its crypto table and kernel PRNG from the arch
layer early in boot, because there is no kernel collection that brings
corecrypto.kext in first. Apple's prebuilt corecrypto.kext (a dependency
of apfs.kext and AppleImage4.kext) can still be loaded later as a
booter kext; its start routine calls register_and_init_prng again and
trips assert(!prng_ready). When YDK_XNU_USER is defined, keep the PRNG
that is already running and ignore the second registration (with a log
line), the same way register_crypto_functions already refuses a second
table. The kext's exported cc* functions are linked directly by the
kexts that depend on it and do not need the registration. Builds
without YDK_XNU_USER are unchanged.

Neither can be done in the arch layer: the PRNG registration and
IORegistryEntry::getProperty are XNU code that the prebuilt kexts call
directly, and the arch layer's own PRNG must be registered before any
kext can load.

AppleImage4.kext's start routine dumps its "darwin cpl0" expert
(image4_start -> expert_dump -> _darwin_cpl0_query_property_bool) and
asks IORegistryEntry::getProperty(const char *) for a property whose
name is NULL; OSSymbol::withCString(NULL) then faults in strnlen. When
YDK_XNU_USER is defined, a NULL name finds no property.

"""

EDITS = {
    "osfmk/prng/prng_random.c": [
        ("""	assert3s(cpu_number(), ==, boot_cpu_id);
	assert(!prng_ready);

	entropy_init(sizeof(entropyseed), entropyseed);
""", """	assert3s(cpu_number(), ==, boot_cpu_id);
#if defined(YDK_XNU_USER)
	/*
	 * yadokari-xnu (patch 0013): the arch layer registered a PRNG at boot; a corecrypto kext loaded later
	 * (Apple's prebuilt one) registers again. Keep the running one.
	 */
	if (prng_ready) {
		printf("prng: already registered; ignoring another kernel PRNG (funcs %p)\\n", funcs);
		return;
	}
#endif
	assert(!prng_ready);

	entropy_init(sizeof(entropyseed), entropyseed);
"""),
    ],
    "iokit/Kernel/IORegistryEntry.cpp": [
        ("""IORegistryEntry::getProperty( const char * aKey) const
{
	const OSSymbol * tmpKey = OSSymbol::withCString( aKey );""", """IORegistryEntry::getProperty( const char * aKey) const
{
#if defined(YDK_XNU_USER)
	/* yadokari-xnu (patch 0013): AppleImage4.kext asks for a property with no name */
	if (aKey == NULL) {
		return NULL;
	}
#endif
	const OSSymbol * tmpKey = OSSymbol::withCString( aKey );"""),
    ],
}

make_patch("0013-prng-iokit-room-for-prebuilt-kexts.patch", HEADER, EDITS)
