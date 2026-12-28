/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: ブートローダー (EFI の boot.efi) がカーネルに渡す平たいデバイスツリーの、最小限のもの。
 *
 * 形は pexpert/pexpert/device_tree.h のとおり: 節は「属性の数、子の数」(各 32 ビット) に続けて属性を並べ、その後に
 * 子の節を同じ形で並べる (前順)。属性は名前 (32 バイト、0 で終わる)、長さ (32 ビット)、値 (4 バイトの倍数に詰める)。
 * 節は "name" 属性で探される。
 *
 * 今入れているのは、x86 の起動の早い所が探す節だけ: /chosen、/chosen/memory-map、/efi、/efi/platform。中身が
 * 要ると名指しされたら、その属性を足す。
 * - /chosen/random-seed: 起動の早い乱数 (osfmk/prng の early_random) の種。boot.efi と同じく 64 バイトを、CPU の
 *   rdrand から作る (ユーザーモードで使える)
 */
#include <stdint.h>
#include <string.h>
#include <pexpert/device_tree.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;
extern void kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define YDK_DT_SIZE 32768
static uint8_t dt_buf[YDK_DT_SIZE] __attribute__((aligned(16)));
static uint32_t dt_len;
static int dt_overflow;

static void
dt_put(const void *p, uint32_t len)
{
	uint32_t padded = (len + 3) & ~3u;
	if (dt_len + padded > YDK_DT_SIZE) {
		dt_overflow = 1;
		return;
	}
	memcpy(dt_buf + dt_len, p, len);
	memset(dt_buf + dt_len + len, 0, padded - len);
	dt_len += padded;
}

static void
dt_node(uint32_t nprops, uint32_t nchildren)
{
	uint32_t h[2] = { nprops, nchildren };
	dt_put(h, sizeof(h));
}

static void
dt_prop(const char *name, const void *val, uint32_t len)
{
	char n[kPropNameLength] = { 0 };
	strlcpy(n, name, sizeof(n));
	dt_put(n, sizeof(n));
	dt_put(&len, sizeof(len));
	dt_put(val, len);
}

static void
dt_prop_str(const char *name, const char *s)
{
	dt_prop(name, s, (uint32_t)strlen(s) + 1);
}

/* rdrand (失敗したら何度かやり直す) */
static uint64_t
rdrand64(void)
{
	uint64_t v;
	unsigned char ok;
	for (int i = 0; i < 100; i++) {
		__asm__ volatile ("rdrand %0; setc %1" : "=r"(v), "=qm"(ok));
		if (ok) {
			return v;
		}
	}
	return __builtin_ia32_rdtsc() * 0x9e3779b97f4a7c15ull;
}

/*
 * NVRAM の中身 (/chosen の nvram-proxy-data)。本物の Mac では iBoot / EFI が渡す。IONVRAMCHRPHandler の形 (Apple の
 * CHRP の NVRAM、版 1): 先頭に "nvram" の見出し (CHRP の見出し 16 バイト + adler32・世代・詰め物 16 バイト)、続けて
 * "common" と "system" の区画。区画の中身は 0 (変数なし)。adler32 は世代の欄から終わりまで。
 * ydkd-xnu --nvram=ファイル (host ops 版 22 の nvram_io) なら、前の起動が書いた像を読んで渡し、変わったら
 * nvram_ydk.cpp の IONVRAMController がホストに書かせる (再起動しても残る)。無ければメモリの中だけ
 */
#define YDK_NVRAM_SIZE   0x2000u
/*
 * common の区画の長さ (見出しを含む)。インストールの段 1 が IASInstallPhaseList (約 1.7 KB) などを common に書き、
 * 0x1000 では Apple Secure Boot の変数 (nvram_ydk.cpp) が入らなかったので 0x1C00 にした (system は prev-lang:kbd ほど
 * なので 0x3E0 で足りる)。前の割り振りの nvram.bin は nv_load が写し替える
 */
#define YDK_NVRAM_COMMON 0x1C00u
static uint8_t nv_image[YDK_NVRAM_SIZE] __attribute__((aligned(16)));

static void
nv_chrp(uint8_t *h, uint8_t sig, uint32_t len, const char *name)
{
	h[0] = sig;
	h[2] = (uint8_t)(len / 16);
	h[3] = (uint8_t)((len / 16) >> 8);
	memset(h + 4, 0, 12);
	memcpy(h + 4, name, strlen(name));
	uint16_t sum = h[0];
	for (int i = 2; i < 16; i++) {
		sum += h[i];
	}
	while (sum > 0xff) {
		sum = (uint16_t)((sum & 0xff) + (sum >> 8));
	}
	h[1] = (uint8_t)sum;
}

/*
 * 起動の引数 ydk_lang=言語:キーボード (例 ja:14、en:0): NVRAM の prev-lang:kbd (本物の Mac では最初の設定で選んだ言語) に
 * 置く。Recovery の Language Chooser はこれがあると言語の一覧を出さずに macOS 復旧へ進む。無いと一覧を出すが、
 * 進み具合の窓 (Installer Progress) が自分の時間切れ (60 秒) まで上に残り、一覧が見えるのが 60 秒遅れる。
 * dst に「prev-lang:kbd=値」と 0 を書き、0 を含まない長さを返す (無ければ 0)
 */
/* 起動の引数 key (「名前=」の形) の値の頭と長さ (空白まで)。無ければ NULL */
static const char *
cmd_arg(const char *key, uint32_t *len)
{
	const char *c = ydk_host->cmdline;
	size_t kl = strlen(key);
	for (const char *p = c; p && *p; p++) {
		if ((p != c && p[-1] != ' ') || strncmp(p, key, kl) != 0) {
			continue;
		}
		const char *v = p + kl;
		uint32_t n = 0;
		while (v[n] && v[n] != ' ') {
			n++;
		}
		*len = n;
		return v;
	}
	return NULL;
}

/* 起動の引数 key の値を dst に 0 で終わる文字列で写し、0 を含む長さを返す (無い、空、入らない時は 0) */
static uint32_t
cmd_arg_copy(const char *key, char *dst, uint32_t room)
{
	uint32_t n = 0;
	const char *v = cmd_arg(key, &n);
	if (!v || n == 0 || n + 1 > room) {
		return 0;
	}
	memcpy(dst, v, n);
	dst[n] = 0;
	return n + 1;
}

/*
 * 機種の情報 (host ops 版 28 の smbios_kv、ydkd-xnu の --smbios。internal/design/smbios.md): 利用者の Mac の値の「名前=値」の
 * 行から key の値を dst に 0 で終わる文字列で写し、0 を含む長さを返す (無い、空、入らない時は 0)。値は記録に出さない
 */
static uint32_t
smbios_copy(const char *key, char *dst, uint32_t room)
{
	const char *c = ydk_host->smbios_kv;
	size_t kl = strlen(key);
	for (const char *p = c; p && *p;) {
		const char *e = p;
		while (*e && *e != '\n') {
			e++;
		}
		if ((size_t)(e - p) > kl && strncmp(p, key, kl) == 0 && p[kl] == '=') {
			const char *v = p + kl + 1;
			uint32_t n = (uint32_t)(e - v);
			if (n && v[n - 1] == '\r') {
				n--;
			}
			if (n == 0 || n + 1 > room) {
				return 0;
			}
			memcpy(dst, v, n);
			dst[n] = 0;
			return n + 1;
		}
		p = *e ? e + 1 : e;
	}
	return 0;
}

/* nvram_ydk.cpp から: 機種の情報の key の値 (mlb と rom)。0 を含む長さ (無ければ 0)。値は記録に出さない */
uint32_t ydk_smbios_value(const char *key, char *dst, uint32_t room);
uint32_t
ydk_smbios_value(const char *key, char *dst, uint32_t room)
{
	if (ydk_host->version < 28) {
		return 0;
	}
	return smbios_copy(key, dst, room);
}

static int
hexval(char ch)
{
	return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
}

/* smbios_kv の key の値の先頭と長さ (写さない。長い 16 進の表のため)。無ければ NULL */
static const char *
smbios_find(const char *key, uint32_t *len)
{
	const char *c = ydk_host->smbios_kv;
	size_t kl = strlen(key);
	for (const char *p = c; p && *p;) {
		const char *e = p;
		while (*e && *e != '\n') {
			e++;
		}
		if ((size_t)(e - p) > kl && strncmp(p, key, kl) == 0 && p[kl] == '=') {
			uint32_t n = (uint32_t)(e - (p + kl + 1));
			if (n && p[kl + n] == '\r') {
				n--;
			}
			*len = n;
			return p + kl + 1;
		}
		p = *e ? e + 1 : e;
	}
	return NULL;
}

/* 16 進の文字列 (2n 文字) を n バイトにする。成功で n、形が違えば 0 */
static uint32_t
hex_decode(const char *h, uint32_t hl, uint8_t *dst, uint32_t room)
{
	if (h == NULL || hl == 0 || (hl & 1) || hl / 2 > room) {
		return 0;
	}
	for (uint32_t i = 0; i < hl / 2; i++) {
		int a = hexval(h[2 * i]), b = hexval(h[2 * i + 1]);
		if (a < 0 || b < 0) {
			return 0;
		}
		dst[i] = (uint8_t)(a << 4 | b);
	}
	return hl / 2;
}

/*
 * SMBIOS の表 (internal/design/smbios.md): 利用者の Mac の表 (smbios_table) と入口 (smbios_eps、SMBIOS 2.x の「_SM_」31 バイト) を
 * ゲストの物理メモリに置く。AppleSMBIOS は /efi/configuration-table/<SMBIOS の GUID> の table (入口の物理番地) から読む。
 * 置く所は、ホストが置いた画面・起動時の kext・RAM ディスクのさらに下 (4GB より下。入口の表の番地は 32 ビット)。boot.c は
 * ydk_smbios_pa から上を使える範囲から外す。入口の表の番地と長さを置いた所に合わせ、2 つの検査和を直す。
 * 置けなければ 0 (表は置かない)
 */
uint64_t ydk_smbios_pa;

static uint64_t
smbios_place(void)
{
	uint32_t el = 0, tl = 0;
	const char *eh = smbios_find("smbios_eps", &el), *th = smbios_find("smbios_table", &tl);
	uint8_t eps[32];
	if (eh == NULL || th == NULL || hex_decode(eh, el, eps, sizeof(eps)) != 31 || memcmp(eps, "_SM_", 4) != 0 ||
	    eps[5] != 31 || memcmp(eps + 0x10, "_DMI_", 5) != 0 || tl / 2 > 0xffff) {
		return 0;
	}
	uint64_t top = ydk_host->ramdisk_size ? ydk_host->ramdisk_pa : ydk_host->phys_size;
	if (ydk_host->bootkexts_size && ydk_host->bootkexts_pa < top) {
		top = ydk_host->bootkexts_pa;
	}
	if (ydk_host->fb_width && ydk_host->fb_pa < top) {
		top = ydk_host->fb_pa;
	}
	if (top > YDK_LOW_PLACE_TOP) {
		top = YDK_LOW_PLACE_TOP;
	}
	uint64_t size = (0x20 + tl / 2 + 0xfff) & ~(uint64_t)0xfff;
	if (top < size + (64ull << 20)) {
		return 0;
	}
	uint64_t pa = (top - size) & ~(uint64_t)0xfff;
	uint8_t *mem = (uint8_t *)(uintptr_t)(YDK_PHYSMAP_BASE_XNU + pa);
	memset(mem, 0, (size_t)size);
	if (hex_decode(th, tl, mem + 0x20, (uint32_t)(size - 0x20)) != tl / 2) {
		return 0;
	}
	uint16_t len16 = (uint16_t)(tl / 2);
	uint32_t addr32 = (uint32_t)(pa + 0x20);
	memcpy(eps + 0x16, &len16, 2);
	memcpy(eps + 0x18, &addr32, 4);
	uint8_t s = 0;
	eps[0x15] = 0;
	for (int i = 0x10; i < 0x1f; i++) {
		s += eps[i];
	}
	eps[0x15] = (uint8_t)-s;
	s = 0;
	eps[4] = 0;
	for (int i = 0; i < 31; i++) {
		s += eps[i];
	}
	eps[4] = (uint8_t)-s;
	memcpy(mem, eps, 31);
	ydk_smbios_pa = pa;
	return pa;
}

static uint32_t
nv_prev_lang(char *dst, uint32_t room)
{
	static const char var[] = "prev-lang:kbd=";
	uint32_t n = 0;
	const char *v = cmd_arg("ydk_lang=", &n);
	if (!v || n == 0 || sizeof(var) - 1 + n + 1 > room) {
		return 0;
	}
	memcpy(dst, var, sizeof(var) - 1);
	memcpy(dst + sizeof(var) - 1, v, n);
	dst[sizeof(var) - 1 + n] = 0;
	return (uint32_t)(sizeof(var) - 1 + n);
}

static void
nv_build(void)
{
	memset(nv_image, 0, sizeof(nv_image));
	nv_chrp(nv_image, 0x5a, 0x20, "nvram");
	nv_chrp(nv_image + 0x20, 0x70, YDK_NVRAM_COMMON, "common");
	nv_chrp(nv_image + 0x20 + YDK_NVRAM_COMMON, 0x70, YDK_NVRAM_SIZE - 0x20 - YDK_NVRAM_COMMON, "system");
	uint32_t gen = 1;
	memcpy(nv_image + 20, &gen, 4);
}

/* adler32 (世代の欄から終わりまで) を付け直す */
static void
nv_seal(void)
{
	uint32_t a = 1, b = 0;
	for (uint32_t i = 20; i < YDK_NVRAM_SIZE; i++) {
		a = (a + nv_image[i]) % 65521;
		b = (b + a) % 65521;
	}
	uint32_t adler = (b << 16) | a;
	memcpy(nv_image + 16, &adler, 4);
}

/*
 * ydk_lang があれば system の区画の prev-lang:kbd を置き換える (保存した NVRAM より起動の引数を優先する)。変数は区画の
 * 見出しの後に「名前=値\0」の並びで、空の名前で終わる。prev-lang:kbd は XNU の IONVRAMSystemVariableList にあり、
 * system の区画 (Apple の system の GUID) から読まれる (common に置くと見えなかった)
 */
static void
nv_apply_lang(void)
{
	char ent[64];
	uint32_t n = nv_prev_lang(ent, sizeof(ent));
	if (n == 0) {
		return;
	}
	char *base = (char *)nv_image + 0x20 + YDK_NVRAM_COMMON + 16;
	char *end = (char *)nv_image + YDK_NVRAM_SIZE;
	char *p = base;
	while (p < end && *p) {
		size_t l = strnlen(p, (size_t)(end - p));
		if (p + l >= end) {
			return; /* 終わりの無い並び。触らない */
		}
		if (strncmp(p, "prev-lang:kbd=", 14) == 0) {
			memmove(p, p + l + 1, (size_t)(end - (p + l + 1)));
			memset(end - (l + 1), 0, l + 1);
			continue;
		}
		p += l + 1;
	}
	if (p + n + 1 > end) {
		return; /* 入らない */
	}
	memcpy(p, ent, n);
	p[n] = 0;
	nv_seal();
}

/* 前の起動が書いた像の形を確かめる (見出しの印と名前、adler32)。壊れていれば使わない */
static int
nv_valid(const uint8_t *p)
{
	if (p[0] != 0x5a || memcmp(p + 4, "nvram", 5) != 0) {
		return 0;
	}
	uint32_t a = 1, b = 0, want;
	for (uint32_t i = 20; i < YDK_NVRAM_SIZE; i++) {
		a = (a + p[i]) % 65521;
		b = (b + a) % 65521;
	}
	memcpy(&want, p + 16, 4);
	return want == ((b << 16) | a);
}

/* CHRP の区画の見出しの長さ (16 バイト単位) */
static uint32_t
nv_part_len(const uint8_t *h)
{
	return ((uint32_t)h[2] | ((uint32_t)h[3] << 8)) * 16;
}

/* 「名前=値\0」の並び (空の名前で終わる) の長さ */
static uint32_t
nv_vars_len(const uint8_t *p, uint32_t room)
{
	uint32_t i = 0;
	while (i < room && p[i]) {
		while (i < room && p[i]) {
			i++;
		}
		i++;
	}
	return i > room ? room : i;
}

/* 前の割り振り (common が YDK_NVRAM_COMMON より短い) の像を、今の割り振りに写し替える。変数の並びはそのまま */
static void
nv_migrate(const uint8_t *old)
{
	uint32_t oc = nv_part_len(old + 0x20);
	if (oc < 32 || oc >= YDK_NVRAM_COMMON || 0x20 + oc + 16 > YDK_NVRAM_SIZE || memcmp(old + 0x20 + 4, "common", 6) != 0) {
		return;
	}
	const uint8_t *sh = old + 0x20 + oc;
	uint32_t cl = nv_vars_len(old + 0x20 + 16, oc - 16);
	uint32_t sl = memcmp(sh + 4, "system", 6) == 0 ? nv_vars_len(sh + 16, YDK_NVRAM_SIZE - 0x20 - oc - 16) : 0;
	uint32_t gen;
	memcpy(&gen, old + 20, 4);
	nv_build();
	memcpy(nv_image + 20, &gen, 4);
	memcpy(nv_image + 0x20 + 16, old + 0x20 + 16, cl);
	if (sl <= YDK_NVRAM_SIZE - 0x20 - YDK_NVRAM_COMMON - 16) {
		memcpy(nv_image + 0x20 + YDK_NVRAM_COMMON + 16, sh + 16, sl);
	}
	nv_seal();
}

static void
nv_load(void)
{
	nv_build();
	nv_seal();
	if (ydk_host->version >= 22 && ydk_host->nvram_io != NULL) {
		static uint8_t tmp[YDK_NVRAM_SIZE] __attribute__((aligned(16)));
		if (ydk_host->nvram_io(0, ydk_host_addr((unsigned long long)(uintptr_t)tmp), YDK_NVRAM_SIZE) == 0 &&
		    nv_valid(tmp)) {
			memcpy(nv_image, tmp, sizeof(nv_image));
			if (nv_part_len(tmp + 0x20) < YDK_NVRAM_COMMON) {
				nv_migrate(tmp);
			}
		}
	}
	nv_apply_lang();
}

/* nvram_ydk.cpp (IONVRAMController) の置き場 */
uint8_t *ydk_nvram_image(uint32_t *len);
uint8_t *
ydk_nvram_image(uint32_t *len)
{
	*len = YDK_NVRAM_SIZE;
	return nv_image;
}

/* 0 書いた、1 書く所が無い (--nvram なし)、-1 失敗 */
int ydk_nvram_save(void);
int
ydk_nvram_save(void)
{
	if (ydk_host->version < 22 || ydk_host->nvram_io == NULL) {
		return 1;
	}
	return ydk_host->nvram_io(1, ydk_host_addr((unsigned long long)(uintptr_t)nv_image), YDK_NVRAM_SIZE);
}

/* 木を組み立て、先頭と長さを返す。失敗 (領域が足りない) なら NULL */
void *ydk_devtree_build(uint32_t *len);
void *
ydk_devtree_build(uint32_t *len)
{
	dt_len = 0;
	dt_overflow = 0;

	/*
	 * / : 本物の Intel Mac の根と同じ欄 (sysctl の hw.model / hw.product / hw.target、IOPlatformExpertDevice の
	 * 属性として Apple のユーザーランドが読む)。値は mac_data の写し元の Mac mini 2018 に合わせた。compatible の
	 * 2 つ目に yadokari-xnu を置く
	 */
	/*
	 * 利用者の Mac の機種の情報 (--smbios) があれば、model、product-name、board-id、manufacturer をその値にし、
	 * serial-number (IOPlatformExpertDevice::configureDefaults が IOPlatformSerialNumber にする) を足す。無ければ
	 * 今までの既定 (Macmini8,1、シリアルなし)。compatible は機種名と yadokari-xnu (Mac の compatible の値は使わない)
	 */
	static char sm_model[64], sm_product[64], sm_board[64], sm_manu[64], sm_serial[64], compat[96];
	const char *model = smbios_copy("model", sm_model, sizeof(sm_model)) ? sm_model : "Macmini8,1";
	const char *product = smbios_copy("product_name", sm_product, sizeof(sm_product)) ? sm_product : model;
	const char *board = smbios_copy("board_id", sm_board, sizeof(sm_board)) ? sm_board : "Mac-7BA5B2DFE22DDD8C";
	const char *manu = smbios_copy("manufacturer", sm_manu, sizeof(sm_manu)) ? sm_manu : "Apple Inc.";
	uint32_t serial_len = smbios_copy("serial", sm_serial, sizeof(sm_serial));
	size_t ml = strlen(model);
	memcpy(compat, model, ml + 1);
	memcpy(compat + ml + 1, "yadokari-xnu", sizeof("yadokari-xnu"));
	uint32_t compat_len = (uint32_t)(ml + 1 + sizeof("yadokari-xnu"));
	/*
	 * bridge-model (T2 の機種名。hw.target になる) は置かない。T2 の無い Mac や仮想マシンと同じ形にする。置くと
	 * (J174AP)、macOS の更新 (MSU の update brain) が global manifest を apticket.j174ap.im4m で探し、Tahoe の更新には
	 * J174AP のものが無い (対応する T2 の Mac と x86legacyap だけ) ので「Splat global ticket failed to verify」で止まった
	 */
	/*
	 * SMBIOS の表 (利用者の Mac の表があれば。上の smbios_place)。/efi/configuration-table に入口の番地を出し、/cpus を
	 * 足す (下。表が無ければ今までどおり子は 4 つ)
	 */
	uint64_t smbios_pa = ydk_host->smbios_kv != NULL ? smbios_place() : 0;
	/* arm64 のプロセスと kext を動かす時 (ydk_a64=1) だけ置く節 (下の /arm-io、/product、/chosen/manifest-properties) */
	uint32_t a64n = 0, iosn = 0;
	const char *a64v = cmd_arg("ydk_a64=", &a64n);
	const char *iosv = cmd_arg("ydk_ios=", &iosn);
	int a64 = a64v != NULL && a64n == 1 && a64v[0] == '1';
	int ios = a64 && iosv != NULL && iosn == 1 && iosv[0] == '1';
	if (ios) {
		static const char ios_compat[] = "D93AP\0iPhone17,1\0AppleARM\0yadokari-xnu";
		dt_node(8 + (serial_len != 0), 4 + (smbios_pa != 0) + 3); /* +/arm-io, /product, /filesystems */
		dt_prop_str("name", "device-tree");
		dt_prop("compatible", ios_compat, sizeof(ios_compat));
		dt_prop_str("model", "iPhone17,1");
		dt_prop_str("product-name", "iPhone 16 Pro");
		dt_prop_str("target-type", "D93");
		dt_prop_str("target-sub-type", "D93AP");
		dt_prop_str("manufacturer", "Apple Inc.");
		dt_prop_str("board-id", "D93AP");
		if (serial_len) {
			dt_prop("serial-number", sm_serial, serial_len);
		}
	} else {
		dt_node(7 + (serial_len != 0), 4 + (smbios_pa != 0) + (a64 ? 2 : 0));
		dt_prop_str("name", "device-tree");
		dt_prop("compatible", compat, compat_len);
		dt_prop_str("model", model);
		dt_prop_str("product-name", product);
		dt_prop_str("target-type", "Mac");
		dt_prop_str("manufacturer", manu);
		dt_prop_str("board-id", board);
		if (serial_len) {
			dt_prop("serial-number", sm_serial, serial_len);
		}
	}

	uint64_t seed[8];
	for (int i = 0; i < 8; i++) {
		seed[i] = rdrand64();
	}
	/*
	 * nvram-*: IODTNVRAM (IONVRAMCHRPHandler) が要る NVRAM の大きさと中身。空の CHRP の NVRAM (nv_build) を渡す
	 */
	static const uint32_t nv_size = YDK_NVRAM_SIZE, nv_count = 1, nv_cur = 0;
	nv_load();
	/*
	 * 入れた macOS (封印された APFS のシステムボリューム) の起動 (段 3。internal/design/install-stage3.md)。本物では boot.efi が
	 * 置くもの:
	 * - root-snapshot-name (起動の引数 ydk_rootsnap=): ルートにするスナップショット (com.apple.os.update-<ハッシュ>)。
	 *   無いと apfs.kext は封印されたボリュームの生の fs からは起動できないと panic する
	 * - boot-uuid (ydk_bootuuid=): ルートのボリュームの UUID。IOFindBSDRoot が boot-uuid-media (apfs が出す) を待つ
	 * - root-matching: boot-uuid と rd=diskNsM (か rootdev=) が両方ある時だけ、rd= のディスクを BSD の名前で指す。
	 *   IOFindBSDRoot は /chosen の boot-uuid を rd= より先に見て、そちらをルートにしてしまう。root-matching は
	 *   boot-uuid よりさらに先に見る。SU RAM ディスク (段 3a) がこの形: ルートは RAM ディスクのボリューム、boot-uuid は
	 *   更新する先 (Data ボリューム)。本物では boot.efi が com.apple.Boot.plist の Root UUID を boot-uuid にし、
	 *   ramrod の patchd は /chosen の boot-uuid だけで更新する先を探す (無いと MSU 1008)。
	 *   鍵は kIOBSDNameKey の中身 "BSD Name" (IOBSDNameMatching と同じ形)。"IOBSDName" と書くと、知らない鍵として
	 *   無視されて最初の IOMedia (disk0) に当たった
	 * - apfs-preboot-uuid: boot-uuid があれば同じ値。本物では boot.efi が Preboot のグループの UUID を置く (ここでは
	 *   ボリュームグループの UUID = boot-uuid)。kern.apfsprebootuuid になり、-bsdmgroot の BaseSystem の
	 *   migrationModeSwitcher がこれで Preboot の template migration の cookie を探す (無いと「Unable to determine APFS
	 *   Preboot UUID」で再起動する。internal/design/install-stage3.md 7.2)
	 */
	static char rootsnap[128], bootuuid[64], rdname[48], rootmatch[160];
	uint32_t rootsnap_len = cmd_arg_copy("ydk_rootsnap=", rootsnap, sizeof(rootsnap));
	uint32_t bootuuid_len = cmd_arg_copy("ydk_bootuuid=", bootuuid, sizeof(bootuuid));
	uint32_t rootmatch_len = 0;
	/*
	 * ydk_rootuuid=<ボリュームの UUID>: ルートのボリュームを UUID で指す (IOMedia::matchPropertyTable が UUID の鍵を見る)。
	 * 入れた macOS (段 3) では boot-uuid はボリュームグループ (Data) の UUID で、apfs はそれに boot-uuid-media を出さない
	 * (25 分待って出なかった)。ルートは封印した System ボリューム。BSD 名はディスクの並びで変わるので UUID の方が確か
	 */
	int by_uuid = cmd_arg_copy("ydk_rootuuid=", rdname, sizeof(rdname)) != 0;
	if (by_uuid || (bootuuid_len && (cmd_arg_copy("rd=", rdname, sizeof(rdname)) || cmd_arg_copy("rootdev=", rdname, sizeof(rdname))) &&
	    strncmp(rdname, "disk", 4) == 0)) {
		static const char head_bsd[] = "<dict><key>IOProviderClass</key><string>IOMedia</string>"
		    "<key>BSD Name</key><string>";
		static const char head_uuid[] = "<dict><key>IOProviderClass</key><string>IOMedia</string>"
		    "<key>UUID</key><string>";
		const char *head = by_uuid ? head_uuid : head_bsd;
		size_t hl = by_uuid ? sizeof(head_uuid) - 1 : sizeof(head_bsd) - 1;
		static const char tail[] = "</string></dict>";
		size_t rl = strlen(rdname);
		if (hl + rl + sizeof(tail) <= sizeof(rootmatch)) {
			memcpy(rootmatch, head, hl);
			memcpy(rootmatch + hl, rdname, rl);
			memcpy(rootmatch + hl + rl, tail, sizeof(tail)); /* 0 も */
			rootmatch_len = (uint32_t)(hl + rl + sizeof(tail));
		}
	}
	dt_node(6 + (rootsnap_len != 0) + 2 * (bootuuid_len != 0) + (rootmatch_len != 0) + (a64 ? 5 : 0) + (ios ? 13 : 0), 1 + (a64 ? 1 : 0)); /* /chosen */
	dt_prop_str("name", "chosen");
	if (rootsnap_len) {
		dt_prop("root-snapshot-name", rootsnap, rootsnap_len);
	}
	if (bootuuid_len) {
		dt_prop("boot-uuid", bootuuid, bootuuid_len);
		dt_prop("apfs-preboot-uuid", bootuuid, bootuuid_len);
	}
	if (rootmatch_len) {
		dt_prop("root-matching", rootmatch, rootmatch_len);
	}
	dt_prop("random-seed", seed, sizeof(seed));
	dt_prop("nvram-bank-size", &nv_size, sizeof(nv_size));
	dt_prop("nvram-bank-count", &nv_count, sizeof(nv_count));
	dt_prop("nvram-current-bank", &nv_cur, sizeof(nv_cur));
	dt_prop("nvram-proxy-data", nv_image, sizeof(nv_image));
	if (a64) {
		/*
		 * /chosen/crypto-hash-method (ydk_a64=1 の時だけ): arm64 の libimage4.dylib (__darwin_el0_query_chip) が
		 * "sha1" か "sha2-384" を要求し、無ければ BRK #1 (panic: non-sensical crypto hash method) で落ちる
		 * (cryptexd、mobileassetd、kmutil)
		 */
		dt_prop_str("crypto-hash-method", "sha2-384");
		/*
		 * /chosen/osenvironment (ydk_a64=1 の時だけ): Apple Silicon の iBoot が置く値 ("macos")。
		 * /usr/libexec/IOMFB_bics_daemon が起動時に IODeviceTree:/chosen の "osenvironment" を読み、
		 * NULL チェックより先に CFDataGetLength() を呼ぶため、無いと毎起動 SIGSEGV (0x0) で落ちる
		 */
		dt_prop_str("osenvironment", ios ? "iphoneos" : "macos");
		/*
		 * /chosen/mac-address-{wifi0,bluetooth0,ethernet0} (ydk_a64=1 の時だけ): arm64 の libMobileGestalt.dylib は
		 * WifiAddress / BluetoothAddress / UniqueDeviceID を引く時にまず IODeviceTree:/chosen のこれら 6 バイトを読む。
		 * 無いと IONetworkController (wlan / marconi-wifi / bluetooth) の出現を CFRunLoop で毎回 5 秒ずつ待ち、
		 * akd の FetchAttestation が 1 回 10 秒 (直列キューで最大 99 秒) 詰まって appleaccountd が NSURLError -1001
		 * (60 秒タイムアウト) で Apple Account サインインに失敗する。
		 */
		uint8_t mac_eth[6] = { 0x02, 0x59, 0x44, 0x4b, 0x00, 0x01 };
		uint32_t rl = 0;
		const char *rh = smbios_find("rom", &rl);
		uint8_t rom6[6];
		if (rh != NULL && hex_decode(rh, rl, rom6, sizeof(rom6)) == 6) {
			memcpy(mac_eth, rom6, 6);
		}
		uint8_t mac_wifi[6], mac_bt[6];
		memcpy(mac_wifi, mac_eth, 6);
		memcpy(mac_bt, mac_eth, 6);
		mac_wifi[5] ^= 0x01;
		mac_bt[5] ^= 0x02;
		dt_prop("mac-address-wifi0", mac_wifi, sizeof(mac_wifi));
		dt_prop("mac-address-bluetooth0", mac_bt, sizeof(mac_bt));
		dt_prop("mac-address-ethernet0", mac_eth, sizeof(mac_eth));
		memset(rom6, 0, sizeof(rom6));
		memset(mac_eth, 0, sizeof(mac_eth));
		memset(mac_wifi, 0, sizeof(mac_wifi));
		memset(mac_bt, 0, sizeof(mac_bt));
	}
	if (ios) {
		static const uint32_t u1 = 1, u0 = 0, scale3 = 3, chip_id = 0x8140;
		static const uint64_t die_id = 0x0000123456789abcULL;
		static const uint8_t udid[16] = { 0x59, 0x44, 0x4b, 0x69, 0x4f, 0x53, 0x32, 0x37, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01 };
		dt_prop("protected-data-access", &u1, sizeof(u1));
		dt_prop("amfi-allows-trust-cache-load", &u1, sizeof(u1));
		dt_prop("display-scale", &scale3, sizeof(scale3));
		dt_prop("display-rotation", &u0, sizeof(u0));
		dt_prop("unique-device-id", udid, sizeof(udid));
		dt_prop("die-id", &die_id, sizeof(die_id));
		dt_prop("chip-id", &chip_id, sizeof(chip_id));
		dt_prop_str("cs-system-policy", "default");
		dt_prop("effective-production-status-ap", &u0, sizeof(u0));
		dt_prop("system-trusted", &u1, sizeof(u1));
		dt_prop("certificate-production-status", &u0, sizeof(u0));
		dt_prop("certificate-security-mode", &u1, sizeof(u1));
		dt_prop("effective-security-mode-sep", &u1, sizeof(u1));
	}
	memset(seed, 0, sizeof(seed));
	int has_rd = ydk_host->ramdisk_size != 0;
	/*
	 * 起動時の kext (ydkd-xnu の --kextdir。版 14): ホストが置いた struct ydk_bootkext_pack の各かたまりを、boot.efi と
	 * 同じく Driver-<物理番地> (32 ビットの物理番地と長さ。XNU の _DeviceTreeBuffer) に載せる
	 */
	const struct ydk_bootkext_pack *pk = NULL;
	uint32_t nbk = 0;
	if (ydk_host->bootkexts_size >= sizeof(*pk)) {
		pk = (const struct ydk_bootkext_pack *)(uintptr_t)(YDK_PHYSMAP_BASE_XNU + ydk_host->bootkexts_pa);
		if (pk->magic == YDK_BOOTKEXT_MAGIC) {
			nbk = pk->count;
		}
	}
	dt_node(1 + has_rd + nbk, 0);           /* /chosen/memory-map */
	dt_prop_str("name", "memory-map");
	if (has_rd) {
		/* RAM ディスク: 物理番地と大きさ (uintptr_t 2 つ。IOFindBSDRoot が ml_static_ptovirt して mdevadd する) */
		uint64_t rd[2] = { ydk_host->ramdisk_pa, ydk_host->ramdisk_size };
		dt_prop("RAMDisk", rd, sizeof(rd));
	}
	for (uint32_t i = 0; i < nbk; i++) {
		static const char hx[] = "0123456789abcdef";
		char nm[32] = "Driver-";
		uint32_t pa = pk->ent[i].pa;
		int n = 7;
		for (int sh = 28; sh >= 0; sh -= 4) {
			if ((pa >> sh) || sh == 0 || n > 7) {
				nm[n++] = hx[(pa >> sh) & 15];
			}
		}
		nm[n] = 0;
		uint32_t db[2] = { pa, pk->ent[i].len };
		dt_prop(nm, db, sizeof(db));
	}
	if (a64) {
		/*
		 * /chosen/manifest-properties (ydk_a64=1 の時だけ): arm64 の libimage4.dylib (__darwin_el0_init) が
		 * IODeviceTree:/chosen/manifest-properties と /product を引き、無ければ BRK #1 で落ちる
		 * (cryptexd、mobileassetd、kmutil)
		 */
		dt_node(1, 0);                  /* /chosen/manifest-properties */
		dt_prop_str("name", "manifest-properties");
	}

	/*
	 * /efi/platform/ARTFrequency: tsc_init は TSC = ART × N / M (CPUID 0x15) とし、無ければ ART を 24 MHz と見る。
	 * 水晶が 38.4 MHz の CPU ではゲストの時計が 1.6 倍速くなるので、CPUID 0x15 の ECX (水晶の周波数) を渡す。
	 * ECX が 0 の CPU では置かない (本物の Mac の EFI と同じく 24 MHz のまま)
	 */
	uint32_t a15, b15, c15, d15;
	__asm__ volatile ("cpuid" : "=a"(a15), "=b"(b15), "=c"(c15), "=d"(d15) : "a"(0x15), "c"(0));
	(void)a15; (void)b15; (void)d15;
	uint64_t art = c15;
	dt_node(1, smbios_pa ? 2 : 1);          /* /efi (SMBIOS の表があれば configuration-table も) */
	dt_prop_str("name", "efi");
	dt_node(art ? 3 : 2, 0);                /* /efi/platform */
	dt_prop_str("name", "platform");
	if (art) {
		dt_prop("ARTFrequency", &art, sizeof(art));
	}
	/*
	 * /efi/platform/system-id (本物の boot.efi は SMBIOS の UUID を置く): IOPlatformExpert がここから IOPlatformUUID を
	 * 作って publishResource する (パッチ 0005)。無いと gethostuuid(2) が資源を待ち続け、configd (IPConfiguration の
	 * 起動) の本体のスレッドが止まって DHCP が進まず、Security.framework は 30 秒の時間切れごとに待って Recovery の
	 * Aqua のセッションが 120 秒遅れた。ホストの番地などから作らず、決まった値
	 */
	static uint8_t system_id[16] = { 'Y', 'D', 'K', '-', 'x', 'n', 'u', '-', 0, 0, 0, 0, 0, 0, 0, 1 };
	/*
	 * 利用者の Mac の機種の情報 (--smbios) があれば、SMBIOS の型 1 の UUID (表のままのバイト) を system-id にする。
	 * IOPlatformUUID はこれの SHA-1 から作られ (IOPlatformExpertDevice::generatePlatformUUID)、その Mac の IOPlatformUUID と
	 * 一致するのを確かめた (2026-12-03、internal/design/smbios.md)
	 */
	char sm_uuid[40];
	int sm_uuid_ok = smbios_copy("sys_uuid_raw", sm_uuid, sizeof(sm_uuid)) == 33;
	for (int i = 0; sm_uuid_ok && i < 32; i++) {
		sm_uuid_ok = hexval(sm_uuid[i]) >= 0;
	}
	if (sm_uuid_ok) {
		for (int i = 0; i < 16; i++) {
			system_id[i] = (uint8_t)(hexval(sm_uuid[2 * i]) << 4 | hexval(sm_uuid[2 * i + 1]));
		}
	}
	dt_prop("system-id", system_id, sizeof(system_id));
	if (smbios_pa) {
		/*
		 * /efi/configuration-table/<SMBIOS の GUID>: 本物の boot.efi は EFI の configuration table を節にして置く。
		 * guid は EFI の GUID の並び (前の 3 つの欄は小さい順)、table は入口の物理番地 (8 バイト)
		 */
		static const uint8_t smbios_guid[16] = { 0x31, 0x2d, 0x9d, 0xeb, 0x88, 0x2d, 0xd3, 0x11, 0x9a, 0x16, 0x00, 0x90,
			                                 0x27, 0x3f, 0xc1, 0x4d };
		dt_node(1, 1);                  /* /efi/configuration-table */
		dt_prop_str("name", "configuration-table");
		dt_node(4, 0);                  /* /efi/configuration-table/EB9D2D31-2D88-11D3-9A16-0090273FC14D */
		dt_prop_str("name", "EB9D2D31-2D88-11D3-9A16-0090273FC14D");
		dt_prop_str("alias", "SMBIOS");
		dt_prop("guid", smbios_guid, sizeof(smbios_guid));
		dt_prop("table", &smbios_pa, sizeof(smbios_pa));
	}
	if (ydk_host->smbios_kv != NULL) {
		/* 値は出さない。どの欄を利用者の値にしたかだけ */
		kprintf("ydk: devtree: machine info from the user's file:%s%s%s%s%s\n", sm_model[0] ? " model" : "",
		    sm_board[0] ? " board-id" : "", serial_len ? " serial" : "", sm_uuid_ok ? " system-id" : "",
		    smbios_pa ? " smbios-table" : "");
	}

	/*
	 * /options: NVRAM の変数を見せる節 (IOPlatformExpertDevice::configureDefaults が IODTNVRAM にし、0005 が登録する)。
	 * 本物の Intel Mac では EFI の NVRAM (AppleEFINVRAM) が裏にある。ここではメモリの中だけ (再起動で消える)。
	 * kmutil (macOS 15 の kextstat が起動する) は NVRAM が無いと止まる
	 */
	dt_node(1, 0);                          /* /options */
	dt_prop_str("name", "options");

	/*
	 * /defaults/sleep-disabled: 眠り (S3) はまねていないので、本物の仮想マシンと同じく眠れないと見せる。
	 * IOPMrootDomain は PE_get_default("sleep-disabled") が 0 でなければ、どの理由でも眠りに入らない
	 * (checkSystemSleepAllowed の kPMConfigPreventSystemSleep)。無いと放っておいて約 12 分で眠りに入り、
	 * IOCPUSleepKernel で panic した (internal/design/install.md の「見つけたこと」)
	 */
	static const uint32_t sleep_disabled = 1;
	dt_node(2, 0);                          /* /defaults */
	dt_prop_str("name", "defaults");
	dt_prop("sleep-disabled", &sleep_disabled, sizeof(sleep_disabled));

	/*
	 * /cpus (SMBIOS の表を置いた時だけ): AppleSMBIOS は SMBIOS の Apple の型 131 (プロセッサの種類) を /cpus の子に
	 * cpu-type として書き、「この Mac について」のプロセッサの名前はそこから引く [推測]。無いと「3 GHz 不明」(g10d)。
	 * 本物の Intel の Mac では CPU ごとの節がある。CPU の数 (--cpus) だけ CPU<n>@<n> を置く
	 */
	if (smbios_pa) {
		uint32_t ncpu = ydk_host->ncpus ? ydk_host->ncpus : 1;
		dt_node(1, ncpu);               /* /cpus */
		dt_prop_str("name", "cpus");
		for (uint32_t c = 0; c < ncpu; c++) {
			char nm[16] = "CPU";
			uint32_t pos = 3;
			if (c >= 10) {
				nm[pos++] = (char)('0' + c / 10);
			}
			nm[pos++] = (char)('0' + c % 10);
			nm[pos] = 0;
			dt_node(3, 0);          /* /cpus/CPU<n> */
			dt_prop_str("name", nm);
			dt_prop_str("device_type", "cpu");
			dt_prop("reg", &c, sizeof(c));
		}
	}

	/*
	 * /arm-io (ydk_a64=1 の時だけ。子は置かない。x86_64 の Mac には無い): arm64 の画面の kext (IOMobileFramebuffer の子) は、ここに
	 * device_type が display-subsystem の自分の節を付ける (reims の arm64e の ReimsGraphics、tests/a64/kext/ydkfb.cpp)。arm64 の
	 * IOMobileFramebuffer.framework はその数だけ画面があると数え、その数の IOMobileFramebuffer のサービスを待つ
	 * (iomfb_populate_all_display_infos)。画面の kext を載せなければ数は 0 で、何も待たない
	 */
	if (a64) {
		/*
		 * ydk_displays=N (2〜4): マルチディスプレイ構成の時、ReimsGraphics.kext が MULTI_DISPLAY を取るために
		 * ファームウェア由来の /arm-io/reims-display0 .. reims-display(N-1) ノードを配置する
		 * (ReimsGraphicsMobile.cpp の countMobileNodes)。1 画面の時は従来どおり子 0 個のまま
		 */
		uint32_t dpn = 0, ndisp = 0;
		const char *dpv = cmd_arg("ydk_displays=", &dpn);
		if (dpv != NULL && dpn == 1 && dpv[0] >= '2' && dpv[0] <= '4') {
			ndisp = (uint32_t)(dpv[0] - '0');
		}
		dt_node(2, ndisp);              /* /arm-io */
		dt_prop_str("name", "arm-io");
		dt_prop_str("device_type", "arm-io");
		for (uint32_t d = 0; d < ndisp; d++) {
			char dnm[24] = "reims-display0";
			dnm[13] = (char)('0' + d);
			dt_node(2, 0);
			dt_prop_str("name", dnm);
			dt_prop_str("device_type", "display-subsystem");
		}

		/*
		 * /product (ydk_a64=1 の時だけ): arm64 の libimage4.dylib (__darwin_el0_init) が起動時に
		 * IODeviceTree:/product を引き、無ければ BRK #1 で落ちる (上の /chosen/manifest-properties と対)
		 *
		 * sub-product-type: libMobileGestalt の ProductTypeDescForAnalytics はこの欄を読むだけの関数で、無いと nil を返す。
		 * macOS 27 の apsd は nil のまま dict[@"ProductType"] に入れて NSException で落ち、launchd に起こし直されるたびに
		 * また落ちた (Setup Assistant がその apsd に同期の XPC で聞いて待つ)。値は model と同じ機種名にする
		 *
		 * product-name: libMobileGestalt の marketing-name (Z/dqyWS6OZTRy10UcmUAhw) が IODeviceTree:/product の
		 * product-name を読む。無いと nil を返し、tipsd の -[TPSLocalNotificationController personalizedStringForText:] が
		 * stringByReplacingOccurrencesOfString:withString:nil で NSInvalidArgumentException (SIGABRT) を繰り返す
		 */
		if (ios) {
			static const uint32_t u1 = 1, scale3 = 3, memcls = 8, subtyp = 0x0a3e, acoustic = 8016;
			dt_node(17, 1);         /* /product (iOS D93AP / iPhone17,1) */
			dt_prop_str("name", "product");
			dt_prop_str("product-name", "iPhone 16 Pro");
			dt_prop_str("product-description", "iPhone 16 Pro");
			dt_prop_str("sub-product-type", "iPhone17,1");
			dt_prop_str("unique-model", "D93AP");
			dt_prop_str("artwork-device-idiom", "phone");
			dt_prop("artwork-scale-factor", &scale3, sizeof(scale3));
			dt_prop("artwork-device-subtype", &subtyp, sizeof(subtyp));
			/*
			 * 実機は P3 だが、こちらの画面 (reims の scanout) は 8 bit の sRGB。P3 と答えると HasExtendedColorDisplay が YES になり、
			 * Photos の MTKView が BGR10_XR を選んで CAMetalLayerInvalid で落ちる (reims の bundle は supportsExtendedXR10Formats を持たず、
			 * runtime は XR10 への blend を断る)。変えたら hostfs_ydk.c の ydk_ios_drop_p3_gestalt も見る (答えはイメージに cache される)
			 */
			dt_prop_str("artwork-display-gamut", "sRGB");
			dt_prop_str("graphics-featureset-class", "APPLE9");
			dt_prop_str("partition-style", "iOS");
			dt_prop("single-stage-boot", &u1, sizeof(u1));
			dt_prop("device-perf-memory-class", &memcls, sizeof(memcls));
			dt_prop_str("app-macho-architecture", "arm64e");
			dt_prop("oled-display", &u1, sizeof(u1));
			dt_prop_str("framebuffer-identifier", "4E5532ED-1470-47D1-BDF4-7AA90C26957A");
			dt_prop("allow-hactivation", &u1, sizeof(u1));
			/*
			 * MobileGestalt の AcousticID。VirtualAudio はこれで調整のフォルダ (/Library/Audio/Tunings/AID8016) を選ぶ。
			 * (初期化の "Need valid DSPConfig for webcam recording" はこれでは直らない。src/a64/tbfile.h)
			 * 実機のほかの欄 (supports-barge-in など) は、支えるものが無いので置かない
			 */
			dt_node(2, 0);          /* /product/audio */
			dt_prop_str("name", "audio");
			dt_prop("acoustic-id", &acoustic, sizeof(acoustic));

			/*
			 * /filesystems/fstab (iOS /sbin/mount -P 1 / -P 2 が IODeviceTree:/filesystems/fstab から読む)。
			 * DeviceTree.d93ap.im4p の 7 ボリューム構成そのまま。
			 * 注意: e-apfs を置くと usermanagerd が Enhanced APFS (別 User Volume + usersession.kb) モードに入り
			 * "no UserSessions to Load" で panic するため、e-apfs は置かない (通常の Data ボリューム構成にする)
			 */
			static const uint32_t os_env = 1, max_fs = 7;
			static const struct {
				const char *node, *name, *file, *type, *opts;
				uint32_t role, passno, mntorder;
			} fstab[7] = {
				{ "system-vol",   "System",        "/",                                  "ro", "",                       0x0001, 1, 0 },
				{ "preboot-vol",  "Preboot",       "/private/preboot",                   "ro", "nosuid,nodev,nobrowse",  0x0010, 1, 1 },
				{ "xart-vol",     "xART",          "/private/xarts",                     "rw", "nosuid,nodev,nobrowse",  0x0100, 1, 2 },
				{ "data-vol",     "Data",          "/private/var",                       "rw", "nosuid,nodev",           0x0040, 2, 3 },
				{ "baseband-vol", "Baseband-Data", "/private/var/wireless/baseband_data","rw", "nosuid,nodev,nobrowse",  0x0080, 2, 4 },
				{ "update-vol",   "Update",        "/private/var/MobileSoftwareUpdate",  "rw", "nosuid,nodev,nobrowse",  0x00c0, 2, 5 },
				{ "hardware-vol", "Hardware",      "/private/var/hardware",              "rw", "nosuid,nodev,nobrowse",  0x0140, 2, 6 },
			};
			dt_node(1, 1);          /* /filesystems */
			dt_prop_str("name", "filesystems");
			dt_node(3, 7);          /* /filesystems/fstab */
			dt_prop_str("name", "fstab");
			dt_prop("os_env_type", &os_env, sizeof(os_env));
			dt_prop("max_fs_entries", &max_fs, sizeof(max_fs));
			for (int i = 0; i < 7; i++) {
				dt_node(8, 0);
				dt_prop_str("name", fstab[i].node);
				dt_prop_str("vol.fs_name", fstab[i].name);
				dt_prop_str("vol.fs_file", fstab[i].file);
				dt_prop_str("vol.fs_type", fstab[i].type);
				dt_prop("vol.fs_mntopts", fstab[i].opts, fstab[i].opts[0] ? (uint32_t)strlen(fstab[i].opts) + 1 : 0);
				dt_prop("vol.fs_role", &fstab[i].role, sizeof(uint32_t));
				dt_prop("vol.fs_passno", &fstab[i].passno, sizeof(uint32_t));
				dt_prop("vol.fs_mntorder", &fstab[i].mntorder, sizeof(uint32_t));
			}
		} else {
			dt_node(3, 0);          /* /product */
			dt_prop_str("name", "product");
			dt_prop_str("product-name", product);
			dt_prop_str("sub-product-type", model);
		}
	}
	if (dt_overflow) {
		return NULL;
	}
	*len = dt_len;
	return dt_buf;
}
