/*
 * SPDX-License-Identifier: MIT
 *
 * AOT: 変換したコード (jit.c) をファイルに取っておき、次からは変換せずに使う (jit.h、internal/design/arm64.md の段 5)。
 *
 * - 単位は 4 KB のページ。変換の結果はページの中身だけで決まるので、鍵はページの中身そのもの: ファイルには中身も入れておき、使う前に
 *   4,096 バイトを全部比べる。UUID も slide も要らず、どのプロセスのどの番地でも使い回せる。中身が違えば使わない
 * - 変換器を作り直したら (stamp)、CPU の機能が違えば (feat)、前のファイルは使わずに作り直す
 * - 書くのは後ろへの追記だけ。塊を書き終えてから表 (slot) を指し替えるので、読む側は錠を取らない。塊ごとに検査値を持ち、合わなければ
 *   使わずに変換し直す。同じページがもうあれば、その中身に足して書き直す (pack)。前の塊は残り、次に macOS を起こす時に詰め直す (aottidy.c)
 * - よく使うページの一覧 (hot。2026-12-17): 3 つ以上のプロセスが使った共有キャッシュのページを、番地 (キャッシュの頭から) と鍵の組で覚える。作り置きの
 *   ydkproc が、使ったプロセスの多い順に HOT_LOAD 枚を先に入れておくと、exec の後も fork の子もほとんど変換せずに始まる。キャッシュの番地と UUID が
 *   変われば空からやり直し、使う側も初めて使う時に UUID を比べる (a64_hot_check)
 * - 先に入れたページは、本当に使われたかが分からない。数えるのは何も先に入れていないプロセスだけで、新しく作る HOT_SAMPLE 個に 1 個をそうする
 *   (使い回しで戻る時に、ふつうのものになる)
 * - ほかのプロセスの書いたコードを動かすことになる。このファイルを書けるのは ydkd-xnu と同じ Windows の利用者だけで、arm64 のプロセスも
 *   その利用者の権限で動いているので、守りの境目は増えも減りもしない
 */
#include "jit_int.h"
#include "aot_file.h"
#include <stdio.h>
#include <stdlib.h>
#include <x86intrin.h>

#define HOT_MIN 3                   /* これだけのプロセスが使ったら一覧に入れる */
/*
 * 前もって入れる枚数。窓のあるアプリはどれも 1,000 枚ほどを共通に使い、数が横並びになるので、512 枚では起動で必ず使うものの 1/3 がこぼれた。
 * ふだんの macOS で出来た一覧を小さな環境で使って、posix_spawn は 512 枚 10.4 ms、1,024 枚 9.2 ms、2,048 枚 9.5 ms。多いほど使い回しの掃除が
 * 重くなる (ydkproc の中が 1.6、1.6、3.4 ms)
 */
#define HOT_LOAD 1024
#define HOT_SAMPLE 8
#define HOT_STALE 8                 /* 数えたプロセスがこれだけ増えたら、使い回す時に選び直す */
#define HOT_CODE ((size_t)12 << 20) /* 前もって入れるコードの大きさの上限 */
#define REGION_LEN 0x180000000ull   /* 共有キャッシュの長さの上限 (arm64 の共有領域) */

static struct hot *hot; /* 読み書きするビュー */
static HANDLE fh = INVALID_HANDLE_VALUE;
static const u8 *view;
static u64 view_size;
static u64 view_resv; /* ビューの後ろまで押さえてある番地の長さ (0 なら、伸びた分は見られない) */
static int hot_old;   /* 前もって入れたページより新しいものが、ファイルにある */
#define VIEW_MAX ((u64)2 << 30)
typedef PVOID(WINAPI *va2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *mv3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *uv2_t)(HANDLE, PVOID, ULONG);
#define HEAD ((const struct head *)(const void *)view)
#define SLOT ((const struct slot *)(const void *)(view + 4096))

static const u8 *dview; /* 共有キャッシュの分のファイル (読む側。YA64DSC9 または direct map の YA64DMA1) */
static u64 dview_size, dsc_va; /* dsc_va: このプロセスの共有キャッシュの頭 */
static int dsc_writing;  /* 同じく、作っている最中 (a64_dsc_create / a64_dmap_create から finish まで) */
static int dmap_want;    /* 1: direct map を使う (YDK_A64_DMAP=1) */
static int dmap_on;      /* 1: dview が direct map のファイル (PAGE_EXECUTE_READ) */
static volatile int dmap_dead; /* 1: direct map 対象のページが書き換わった (このプロセスでは使わない) */
static u64 dmap_code_lo, dmap_code_hi;
static struct saved_jc_ent {
	u64 pc, host;
} *saved_dsc_jc;
static u64 saved_dsc_jc_va;
static int saved_dsc_jc_ok;
static const struct dmrev *dmap_rev;
static const u32 *dmap_index;
static u32 dmap_nrev, dmap_npages;
/* 単体バイナリ (dyld 等) 用の direct map スロット (jit_base + 76 GB に写し、recycle で保持して bin_va だけ替える) */
static const u8 *bview;
static u64 bview_size, bin_va;
static u8 bin_uuid[16];
static int bmap_on;
static volatile int bmap_dead;
static u64 bmap_code_lo, bmap_code_hi;
static const struct dmrev *bmap_rev;
static const u32 *bmap_index;
static u32 bmap_nrev, bmap_npages;
static u64 bin_entry_off, bin_entry_sig;
static int bin_scanned;
#define DMHEAD ((const struct dmhead *)(const void *)dview)
int a64_aot_on(void)
{
	return view != NULL || dview != NULL || bview != NULL || dsc_writing;
}
void a64_dmap_mode(int on)
{
	dmap_want = on != 0;
}
static inline int dmap_dsc_active(void)
{
	return dmap_on && !__atomic_load_n(&dmap_dead, __ATOMIC_ACQUIRE);
}
int a64_dmap_bin_active(void)
{
	return bmap_on && bin_va && !__atomic_load_n(&bmap_dead, __ATOMIC_ACQUIRE);
}
int a64_dmap_active(void)
{
	extern int a64_img_active(void);
	return dmap_dsc_active() || a64_dmap_bin_active() || a64_img_active();
}
/*
 * 1: 共有領域を外したプロセス (iOS シミュレーター)。同じ番地に iOS のキャッシュが来るので、番地だけで direct map のページとみなすと、変換したものを
 * a64.aot に書かず、プロセスごとに変換し直していた (2026-12-24)
 */
static int region_gone;
static int img_has_page(u64 base);
static int sim_has_page(u64 base);
static volatile LONG img_live; /* 下の kind 3 の、使える席の数 (0 なら何も見ない) */
static void jc2_clear(void);
void a64_aot_region_gone(void)
{
	region_gone = 1;
	jc2_clear();
	/*
	 * 前もって入れた物が合うかを確かめる (a64_hot_check) と、もう無い共有キャッシュの頭を読み、フォルトのやり直しが終わらない。捨てるのは
	 * a64_jit_inval が先に済ませているので、「確かめた」(2) にする。0 にすると、もう一度の a64_aot_preload が 1 に戻しうる
	 * (2026-12-25、launchd_sim の 12 本が回り続けて 6.7 コアを使った)
	 */
	InterlockedExchange(&a64_hot_state, 2);
}
static int dm_is_dead(u64 pc);
static int dmap_has_page(u64 base)
{
	if (dm_is_dead(base))
		return 0;
	if (dmap_on && dview && !region_gone && base >= dsc_va) {
		const u64 pg = (base - dsc_va) >> 12;
		if (pg < dmap_npages && dmap_index[pg])
			return 1;
	}
	if (bmap_on && bview && bin_va && base >= bin_va) {
		const u64 pg = (base - bin_va) >> 12;
		if (pg < bmap_npages && bmap_index[pg])
			return 1;
	}
	return img_has_page(base) || sim_has_page(base);
}

/* 表の場所。hash の欄か、空きの欄。無ければ -1 */
static i64 slot_of(u64 h)
{
	for (u32 k = 0, s = (u32)(h >> 40) & (SLOTS - 1); k < 256; k++, s = (s + 1) & (SLOTS - 1)) {
		u64 v = __atomic_load_n(&SLOT[s].hash, __ATOMIC_ACQUIRE);
		if (v == h || !v)
			return s;
	}
	return -1;
}
/*
 * --- 使う所だけ写すビュー (2026-12-22) ---
 *
 * 大きいファイルを丸ごと写すと、触らなくてもページの表の分 (2 MB ごとに 4 KB。8.46 GB で 17 MB) がプロセスごとにコミットされる。27.3 の約 600
 * プロセスで 10 GB になっていた。番地だけを placeholder で押さえておき、触った 2 MB の区画を例外 (ydkproc の veh の頭) で写す。1 つのプロセスが
 * 触る区画は、direct map で平均 147 個、a64.aot で 49 個 (実測)。
 * 例外を受ける人がいる時だけ (a64_view_lazy)。先に変換する道具と試験は、前のとおり丸ごと写す。錠は葉 (この中でほかの錠を取らない。ビューの中も触らない)
 */
#define LZ_CHUNK ((u64)2 << 20)
#define LZ_MAX ((u64)32 << 30)
enum { LZ_DSC, LZ_DSC2, LZ_AOT, LZ_N };
static struct lazyv {
	u8 *volatile base;   /* 最後に書く (読む側は錠なしで範囲を見る) */
	volatile u64 size;   /* 4 KB に切り上げた長さ。a64.aot は伸びる */
	u64 fsize;	     /* m の長さ */
	HANDLE m;
	DWORD prot;
	u8 *done;            /* 区画の頭から写してある長さ (64 KB の数、切り上げ)。使う分だけ確保 */
	u64 done_n;
} lzv[LZ_N];
static SRWLOCK lz_lock = SRWLOCK_INIT;
static int lz_want;
static u64 lz_maps; /* 写した区画の数 (a64_aot_detail) */
static mv3_t lz_mv3;
static uv2_t lz_uv2;
void a64_view_lazy(int on)
{
	lz_want = on != 0;
}
/* 読むか実行するかで addr に触れて落ちた。まだ写していない所なら写して 1 (同じ命令からやり直す)。違えば 0 */
int a64_view_fault(u64 addr)
{
	for (int k = 0; k < LZ_N; k++) {
		struct lazyv *z = &lzv[k];
		u8 *base = __atomic_load_n(&z->base, __ATOMIC_ACQUIRE);
		if (!base || addr - (u64)(uintptr_t)base >= z->size)
			continue;
		const u64 i = (addr - (u64)(uintptr_t)base) / LZ_CHUNK;
		int ok = 1;
		AcquireSRWLockExclusive(&lz_lock);
		const u64 off = i * LZ_CHUNK + ((u64)z->done[i] << 16);
		const u64 end = (i + 1) * LZ_CHUNK < z->size ? (i + 1) * LZ_CHUNK : z->size;
		if ((u64)(uintptr_t)base + off <= addr) { /* 違えば、ほかのスレッドが先に写した */
			/* 切り出し。両隣が先に写してあれば、もうちょうどの大きさなので失敗する (そのまま置ける) */
			(void)VirtualFree(base + off, (SIZE_T)(end - off), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
			/* ファイルの終わりは端数のまま渡す (4 KB に切り上げると、ファイルより大きいと断られる) */
			ok = lz_mv3(z->m, GetCurrentProcess(), base + off, off, (SIZE_T)((end < z->fsize ? end : z->fsize) - off), MEM_REPLACE_PLACEHOLDER, z->prot, NULL, 0) == base + off;
			if (ok) {
				z->done[i] = (u8)((end - i * LZ_CHUNK + 0xffff) >> 16);
				lz_maps++;
			} else {
				fprintf(stderr, "ydkproc: 変換のファイル %d の区画 %llu を写せない (%lu)\n", k, (unsigned long long)i, GetLastError());
			}
		}
		ReleaseSRWLockExclusive(&lz_lock);
		return ok;
	}
	return 0;
}
/* section m (長さ size) を at に、使う所だけ写す形で置く。後ろは resv まで番地を押さえる (0 なら size まで)。m はここが持つ。できなければ 0 (m は呼んだ側のまま) */
static int lz_open(int slot, HANDLE m, u64 size, u64 resv, u8 *at, DWORD prot)
{
	struct lazyv *z = &lzv[slot];
	va2_t va2 = (va2_t)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "VirtualAlloc2");
	const u64 full = (size + 4095) & ~(u64)4095;
	if (!lz_mv3)
		lz_mv3 = (mv3_t)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "MapViewOfFile3");
	const u64 cap = resv > full ? resv : full;
	const u64 nchk = (cap + LZ_CHUNK - 1) / LZ_CHUNK;
	if (!lz_want || z->base || !va2 || !lz_mv3 || !size || size > LZ_MAX || resv > LZ_MAX)
		return 0;
	u8 *dn = calloc((size_t)(nchk ? nchk : 1), 1);
	if (!dn)
		return 0;
	if (va2(NULL, at, (SIZE_T)cap, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0) != at) {
		free(dn);
		return 0;
	}
	z->done = dn;
	z->done_n = nchk;
	z->size = full;
	z->fsize = size;
	z->m = m;
	z->prot = prot;
	__atomic_store_n(&z->base, at, __ATOMIC_RELEASE);
	if (a64_view_fault((u64)(uintptr_t)at)) /* 見出し */
		return 1;
	__atomic_store_n(&z->base, NULL, __ATOMIC_RELEASE);
	VirtualFree(at, 0, MEM_RELEASE);
	free(z->done);
	z->done = NULL;
	z->done_n = 0;
	return 0;
}
/* lz_open で置いたものを外す (形が違った時だけ。ほかのスレッドはまだ見ていない)。違えば 0 */
static int lz_drop(const u8 *v)
{
	for (int k = 0; k < LZ_N; k++) {
		struct lazyv *z = &lzv[k];
		if (!v || z->base != v)
			continue;
		u8 *base = z->base;
		__atomic_store_n(&z->base, NULL, __ATOMIC_RELEASE);
		for (;;) { /* 頭から: 押さえた番地が無くなるまで */
			MEMORY_BASIC_INFORMATION mi;
			if (!VirtualQuery(base, &mi, sizeof mi) || mi.State == MEM_FREE)
				break;
			base = (u8 *)mi.BaseAddress + mi.RegionSize;
			if (mi.Type == MEM_MAPPED ? !UnmapViewOfFile(mi.AllocationBase) : !VirtualFree(mi.AllocationBase, 0, MEM_RELEASE))
				break;
			if ((u64)(base - (u8 *)(uintptr_t)v) >= z->size)
				break;
		}
		CloseHandle(z->m);
		free(z->done);
		z->done = NULL;
		z->done_n = 0;
		return 1;
	}
	return 0;
}
/* 休止時の縮小: 区画 1 以降で写してある 2 MB ビューを placeholder に戻してページテーブルを返す (次に触れば a64_view_fault が写し直す) */
static void lz_trim_all(void)
{
	if (!lz_uv2)
		lz_uv2 = (uv2_t)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "UnmapViewOfFile2");
	if (!lz_uv2)
		return;
	HANDLE self = GetCurrentProcess();
	AcquireSRWLockExclusive(&lz_lock);
	for (int k = 0; k < LZ_N; k++) {
		struct lazyv *z = &lzv[k];
		u8 *base = z->base;
		if (!base || !z->done)
			continue;
		for (u64 i = 1; i < z->done_n; i++) {
			if (!z->done[i])
				continue;
			u64 co = i * LZ_CHUNK;
			if (co >= z->size)
				break;
			u64 end = co + LZ_CHUNK < z->size ? co + LZ_CHUNK : z->size;
			if (k != LZ_AOT) {
				if (lz_uv2(self, base + co, MEM_PRESERVE_PLACEHOLDER))
					z->done[i] = 0;
				continue;
			}
			/* LZ_AOT は view_grow で区画内が複数ビューに分かれていることがある */
			u64 cur = co;
			int nviews = 0, ok = 1;
			while (cur < end) {
				MEMORY_BASIC_INFORMATION mi;
				if (VirtualQuery(base + cur, &mi, sizeof mi) != sizeof mi || !mi.RegionSize) {
					ok = 0;
					break;
				}
				u64 next = (u64)((u8 *)mi.BaseAddress - base) + mi.RegionSize;
				if (mi.Type == MEM_MAPPED) {
					if (!lz_uv2(self, mi.AllocationBase, MEM_PRESERVE_PLACEHOLDER)) {
						ok = 0;
						break;
					}
					nviews++;
				}
				if (next <= cur) {
					ok = 0;
					break;
				}
				cur = next;
			}
			if (ok) {
				if (nviews > 1)
					(void)VirtualFree(base + co, (SIZE_T)(end - co), MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
				z->done[i] = 0;
			}
		}
	}
	ReleaseSRWLockExclusive(&lz_lock);
}
/* direct map のファイルを写す。*own = 1 なら m はビューが持つ */
static const u8 *dmap_view(HANDLE m, u64 size, int slot, u8 *at, int *own)
{
	*own = lz_open(slot, m, size, 0, at, PAGE_EXECUTE_READ);
	return *own ? at : MapViewOfFileEx(m, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, 0, at);
}
/*
 * 先に開いた後でファイルが伸びた分を、ビューのすぐ後ろに足す。見えないままだと、新しい所に書き直されたページが全部「無い」になり、変換し直して、
 * 中身の少ないものを書き足していた (2026-12-17)。jit_lock の中で
 */
static int view_grow(void)
{
	LARGE_INTEGER z;
	if (!view_resv || !GetFileSizeEx(fh, &z) || (u64)z.QuadPart <= view_size || (view_size & 0xffff))
		return 0;
	u64 len = ((u64)z.QuadPart < view_resv ? (u64)z.QuadPart & ~(u64)0xffff : view_resv) - view_size;
	mv3_t mv3 = (mv3_t)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "MapViewOfFile3");
	u8 *at = (u8 *)(uintptr_t)view + view_size;
	HANDLE m = len ? CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
	if (!m)
		return 0;
	if (lzv[LZ_AOT].base == view) { /* 新しい長さの section に替えるだけ。写してある所はそのまま使える */
		struct lazyv *lz = &lzv[LZ_AOT];
		AcquireSRWLockExclusive(&lz_lock);
		CloseHandle(lz->m);
		lz->m = m;
		lz->fsize = view_size + len;
		__atomic_store_n(&lz->size, view_size + len, __ATOMIC_RELEASE);
		ReleaseSRWLockExclusive(&lz_lock);
		__atomic_store_n(&view_size, view_size + len, __ATOMIC_RELEASE);
		return 1;
	}
	int ok = (view_size + len == view_resv || VirtualFree(at, len, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) &&
		 mv3(m, GetCurrentProcess(), at, view_size, len, MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, NULL, 0) == at;
	CloseHandle(m);
	if (ok)
		__atomic_store_n(&view_size, view_size + len, __ATOMIC_RELEASE);
	else
		view_resv = 0;
	return ok;
}
u64 a64_page_hash(const u8 *page)
{
	return hash64(page, 4096);
}
/* bytes が NULL なら、中身は鍵だけで見分ける (a64_aot_preload) */
static const struct chunk *chunk_of(const u8 *bytes, u64 h)
{
	i64 s = slot_of(h);
	if (s < 0 || SLOT[s].hash != h)
		return NULL;
	u64 off = __atomic_load_n(&SLOT[s].off, __ATOMIC_ACQUIRE);
	if (off < DATA_OFF || (off & 63) || (off + sizeof(struct chunk) > view_size && (!view_grow() || off + sizeof(struct chunk) > view_size)))
		return NULL;
	const struct chunk *c = (const struct chunk *)(const void *)(view + off);
	if (c->magic == CHUNK_MAGIC && off + c->size > view_size)
		view_grow();
	if (c->magic != CHUNK_MAGIC || c->size < CHUNK_PAGE || c->body != CHUNK_PAGE || off + c->size > view_size || (u64)c->code_off + c->code_size > c->size ||
	    (bytes && memcmp(c + 1, bytes, 4096)))
		return NULL;
	if (hash64(&c->nblk, c->size - offsetof(struct chunk, nblk)) != c->check)
		return NULL;
	return c;
}
#define UP8(n) (((n) + 7) & ~(size_t)7)
/* 共通の部分への差の 4 バイト (at)。ファイルの中では共通の部分の頭からの位置で、置く時 (load) に at からの差に直し、書く時に戻す */
static void rel_s(u8 *x, const u8 *at, int load) /* x: 直すバイト、at: そのバイトが走る時にある番地 */
{
	u32 v;
	memcpy(&v, x, 4);
	v = load ? (u32)((u64)(uintptr_t)jit_base + v - (u64)(uintptr_t)at) : (u32)((u64)(uintptr_t)at + v - (u64)(uintptr_t)jit_base);
	memcpy(x, &v, 4);
}

static u64 lc_room, lc_copy, lc_fix, lc_pub, lc_relink; /* load_chunk の内訳 (調べ) */
static int load_chunk(struct jpage *pg, const struct chunk *c)
{
	u64 l0 = __rdtsc();
	size_t need = c->nblk * (sizeof(struct jblk) + 64);
	const u8 *np = (const u8 *)c + c->body;
	for (u32 k = 0; k < c->nblk; k++) {
		const struct cblk *cb = (const struct cblk *)(const void *)np;
		need += cb->nlink * sizeof(struct jlink) + cb->nent * sizeof(struct jent) + 16;
		np += cblk_size(cb);
	}
	if (!jit_space(c->code_size + 128, need, c->nblk))
		return 0;
	u64 l1 = __rdtsc();
	lc_room += l1 - l0;
	u8 *code = (u8 *)(((uintptr_t)jit_ptr + 63) & ~(uintptr_t)63);
	memcpy(code, (const u8 *)c + c->code_off, c->code_size);
	u64 l2 = __rdtsc();
	lc_copy += l2 - l1;
	const u8 *p = (const u8 *)c + c->body;
	struct jblk *b = jit_meta(c->nblk * sizeof *b);
	if (!b)
		return 0;
	for (u32 k = 0; k < c->nblk; k++) {
		const struct cblk *cb = (const struct cblk *)(const void *)p;
		struct jlink *lk = cb->nlink ? jit_meta(cb->nlink * sizeof *lk) : NULL;
		if (cb->nlink && !lk)
			return 0;
		/* 読むだけの並びは、ファイルのビューをそのまま指す (aot_file.h の cblk の並び) */
		b[k] = (struct jblk){.pc = pg->base + 4ull * cblk_idx(cb), .host = code + cb->host, .size = cb->size, .n = cb->n, .nlink = cb->nlink, .nent = cb->nent, .nmap = cb->nmap, .nrel = cb->nrel,
				     .npromo = (u16)cblk_npromo(cb), .from_aot = 1, .link = lk, .map = (u8 *)(uintptr_t)cblk_map(cb), .ent = (u8 *)(uintptr_t)cblk_ent(cb), .rel = (u8 *)(uintptr_t)cblk_rel(cb),
				     .promo = cblk_npromo(cb) ? (struct jpromo *)(uintptr_t)cblk_promo(cb) : NULL};
		/*
		 * つなぐ所。帳簿の並び (jit_int.h の jlink) は、口のある分が前、BL の call が後ろ (どちらも site の小さい順)。
		 * 口のある分は、ファイルの link の並びから (aot_file.h)。口の call と、BL の call (共通の口へ) も、ここで置く番地に直す
		 */
		i64 dict[LINK_DICT];
		u32 nd = 0, site = 0, nstub = 0;
		const u8 *q = cblk_link(cb), *const qe = q + cb->nlinkb;
		while (q < qe) {
			const u32 d = uv_get(&q);
			site += d;
			if ((nstub && !d) || d > 0xffff || site < 1 || site + 4 > cb->size || q >= qe || nstub >= cb->nlink || jlink_is_call(b[k].host, site))
				return 0;
			u32 v = uv_get(&q);
			i64 t;
			if (v & 1) {
				if (v >> 1 >= nd)
					return 0;
				t = dict[v >> 1];
			} else {
				v >>= 1;
				t = (i64)(i32)(v >> 1 ^ -(v & 1)) * 4;
				if (nd < LINK_DICT)
					dict[nd++] = t;
			}
			lk[nstub++] = (struct jlink){.site = site, .target = pg->base + (u64)t, .from = &b[k]};
		}
		if (nstub * JSTUB > cb->size)
			return 0;
		b[k].nstub = (u16)nstub;
		/* BL の call は、ファイルの link に無い: 場所は map から (JMAP_CALL の命令のコードの終わりの 6 バイトが「call rel32、pop」)、行き先は、その rel32 の所に入れてある */
		u32 ic = nstub, end = 0;
		struct jmit mp = {b[k].map, 0};
		for (u32 m = 0; m < cb->n; m++) {
			u32 form;
			end += jmap_get(&mp, &form);
			if (form != JMAP_CALL)
				continue;
			if (ic >= cb->nlink || end < 6 || end > cb->size || !jlink_is_call(b[k].host, end - 5))
				return 0;
			i32 w;
			memcpy(&w, b[k].host + end - 5, 4);
			lk[ic++] = (struct jlink){.site = end - 5, .target = pg->base + (u64)((i64)w * 4), .from = &b[k]};
		}
		if (ic != cb->nlink)
			return 0;
		for (u32 m = 0; m < cb->nlink; m++) {
			u8 *const at = b[k].host + lk[m].site;
			if (m < nstub) { /* 口はコードの終わりに、link の順に並ぶ */
				lk[m].stub = cb->size - JSTUB * (nstub - m);
				rel_s(b[k].host + lk[m].stub + 1, b[k].host + lk[m].stub + 1, 1);
			} else {
				const u32 d = (u32)(jit_linkcall - (at + 4));
				memcpy(at, &d, 4);
			}
		}
		u32 off = 0;
		for (const u8 *r = b[k].rel, *const re = r + cb->nrel; r < re;) {
			int pc = jrel_get(&r, &off);
			if (off + (pc ? 8u : 4u) > cb->size)
				return 0;
			u8 *at = b[k].host + off;
			if (pc) {
				u64 v;
				memcpy(&v, at, 8);
				v += pg->base;
				memcpy(at, &v, 8);
			} else {
				rel_s(at, at, 1);
			}
		}
		p += cblk_size(cb);
	}
	jit_ptr = code + c->code_size;
	u64 l3 = __rdtsc();
	lc_fix += l3 - l2;
	for (u32 k = 0; k < c->nblk; k++)
		jit_publish(&b[k]);
	u64 l4 = __rdtsc();
	lc_pub += l4 - l3;
	jit_relink(b, c->nblk);
	lc_relink += __rdtsc() - l4;
	a64_jstat.aot_pages++;
	a64_jstat.aot_blocks += c->nblk;
	return (int)c->nblk;
}

/* --- 共有キャッシュの分のファイル (aot_file.h の dhead)。読むだけ --- */
static char dsc_dir[MAX_PATH];
static u8 dsc_uuid[16];
volatile long a64_dsc_state; /* 1: 置き場は決まっているが、まだ開いていない (find が a64_dsc_probe を呼ぶ) */
const char *a64_dsc_why;
#define DHEAD ((const struct dhead *)(const void *)dview)

int a64_dsc_vdir(const char *root, char *out, size_t n)
{
	size_t l = strlen(root);
	while (l && (root[l - 1] == '\\' || root[l - 1] == '/'))
		l--;
	int k = snprintf(out, n, "%.*s\\v%016llx-%02x\\dsc", (int)l, root, (unsigned long long)jit_stamp(), (unsigned)jit_feat);
	return jit_base && l && k > 0 && (size_t)k < n;
}
void a64_dsc_dir(const char *dir)
{
	if (snprintf(dsc_dir, sizeof dsc_dir, "%s", dir) >= (int)sizeof dsc_dir)
		dsc_dir[0] = 0;
	a64_dsc_why = dsc_dir[0] ? "まだ開いていない (共有キャッシュの場所を聞いていない)" : NULL;
	InterlockedExchange(&a64_dsc_state, dsc_dir[0] && !dview);
}
/*
 * path のファイルを、頭が va にある共有キャッシュ (uuid) の分として使う。1: 使える。変換器 (stamp、feat) か UUID が違えば使わない。
 * 前に開いたビューは外さない (そこを指すブロックの表が残っているかもしれない。キャッシュが替わるのは、ふつう起こらない)。
 * 2 つ目は、もう 1 つの決めた番地に写す (下)
 */
int a64_dsc_attach(const char *path, u64 va, const u8 *uuid)
{
	if (dview && dsc_va == va && !memcmp(dsc_uuid, uuid, 16))
		return 1;
	if (!jit_base)
		return 0;
	if (jit_bbase && jit_bbase != va) {
		/* 前の基点で作ったコード (前のファイルの分) が残っているかもしれない。キャッシュの番地が替わるのは、ふつう起こらない (同じ起動の間は同じ) */
		a64_dsc_why = "共有キャッシュの番地が前と違う (基点を替えられない)";
		return 0;
	}
	if (dview) { /* 違うキャッシュか、違う番地: 前のファイルは、もう引かない */
		AcquireSRWLockExclusive(&jit_lock);
		dview = NULL;
		ReleaseSRWLockExclusive(&jit_lock);
	}
	HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		a64_dsc_why = "この共有キャッシュ (UUID) のファイルが無い";
		return 0;
	}
	LARGE_INTEGER z;
	HANDLE m = GetFileSizeEx(f, &z) && z.QuadPart >= (LONGLONG)DSC_INDEX ? CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
	/* ゲストの番地とぶつからないように、コードの置き場の後ろ (a64.aot のビューのさらに後ろ) に */
	/*
	 * 置くのは決めた番地だけ (置き場の頭 + 16 GB、2 つ目のキャッシュなら + 48 GB。どちらも 32 GB まで)。ydkd-xnu が ydkproc を使い回す時に、この帯を外さない
	 * (uproc.c の REUSE_A64_DSC_*)。前は置けない時に番地を選ばずに写していて、ゲストの番地に入るおそれがあり、使い回しで外されもした
	 */
	const u8 *v = m ? MapViewOfFileEx(m, FILE_MAP_READ, 0, 0, 0, jit_base + ((size_t)16 << 30)) : NULL;
	if (m && !v && (u64)z.QuadPart <= (32ull << 30))
		v = MapViewOfFileEx(m, FILE_MAP_READ, 0, 0, 0, jit_base + ((size_t)48 << 30));
	if (m)
		CloseHandle(m);
	CloseHandle(f);
	const struct dhead *h = (const struct dhead *)(const void *)v;
	if (!v || h->magic != DSC_MAGIC || h->stamp != jit_stamp() || h->feat != (u32)jit_feat || memcmp(h->uuid, uuid, 16) || h->used > (u64)z.QuadPart ||
	    dsc_data(h->npages) > h->used) {
		a64_dsc_why = !v ? "写せない" : h->magic != DSC_MAGIC ? "形が違うか、作りかけ" : h->stamp != jit_stamp() || h->feat != (u32)jit_feat ? "変換器が違う (作り直しが要る)"
			    : memcmp(h->uuid, uuid, 16) ? "UUID が違う" : "大きさが合わない";
		if (v)
			UnmapViewOfFile(v);
		return 0;
	}
	a64_dsc_why = "開いた";
	a64_jit_bbase(va, jit_bemit); /* ファイルのコードは、基点がキャッシュの頭のつもりで作ってある (jit.h の a64_jit_bbase) */
	AcquireSRWLockExclusive(&jit_lock);
	dview = v;
	dview_size = h->used;
	dsc_va = va;
	jc2_clear();
	memcpy(dsc_uuid, uuid, 16);
	/* この後、範囲の内でふつうに変換するブロックは、頭で戻り番地の積みすぎを見る (jit.c の ras_check: ファイルのコードは、呼ぶ側で見ない) */
	const int first = !jit_bspan;
	if (((u64)h->npages << 12) > jit_bspan)
		jit_bspan = (u64)h->npages << 12;
	ReleaseSRWLockExclusive(&jit_lock);
	if (first) /* 開く前に範囲の内で変換したブロックがあれば (ふつうは無い)、作り直させる */
		a64_jit_inval(va, (u64)h->npages << 12);
	InterlockedExchange(&a64_dsc_state, 0);
	return 1;
}
static int dsc_attach_uuid(u64 va, const u8 *uuid)
{
	char path[MAX_PATH + 48];
	int n = snprintf(path, sizeof path, "%s\\", dsc_dir);
	for (int k = 0; k < 16; k++)
		n += snprintf(path + n, sizeof path - (size_t)n, "%02x", uuid[k]);
	if (dmap_want) {
		snprintf(path + n, sizeof path - (size_t)n, ".dmaot");
		if (a64_dmap_attach(path, va, uuid))
			return 1;
	}
	snprintf(path + n, sizeof path - (size_t)n, ".aot");
	return a64_dsc_attach(path, va, uuid);
}
/* direct map 用のファイル (<UUID>.dmaot) を PAGE_EXECUTE_READ で直に写す */
int a64_dmap_attach(const char *path, u64 va, const u8 *uuid)
{
	if (dmap_on && dview && dsc_va == va && !memcmp(dsc_uuid, uuid, 16)) {
		__atomic_store_n(&dmap_dead, 0, __ATOMIC_RELEASE);
		return 1;
	}
	if (!jit_base)
		return 0;
	if (jit_bbase && jit_bbase != va) {
		a64_dsc_why = "共有キャッシュの番地が前と違う (基点を替えられない)";
		return 0;
	}
	if (dview) {
		AcquireSRWLockExclusive(&jit_lock);
		dview = NULL;
		dmap_on = 0;
		ReleaseSRWLockExclusive(&jit_lock);
	}
	HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		a64_dsc_why = "この共有キャッシュ (UUID) の direct map ファイルが無い";
		return 0;
	}
	LARGE_INTEGER z;
	HANDLE m = GetFileSizeEx(f, &z) && z.QuadPart >= (LONGLONG)DSC_INDEX ? CreateFileMappingA(f, NULL, PAGE_EXECUTE_READ, 0, 0, NULL) : NULL;
	int own = 0; /* 1: m はビューが持つ (使う所だけ写す) */
	const u8 *v = m ? dmap_view(m, (u64)z.QuadPart, LZ_DSC, jit_base + ((size_t)16 << 30), &own) : NULL;
	if (m && !v && (u64)z.QuadPart <= (32ull << 30))
		v = dmap_view(m, (u64)z.QuadPart, LZ_DSC2, jit_base + ((size_t)48 << 30), &own);
	if (m && !own)
		CloseHandle(m);
	CloseHandle(f);
	const struct dmhead *h = (const struct dmhead *)(const void *)v;
	if (!v || h->magic != DMAP_MAGIC || h->kind != 0 || h->stamp != jit_stamp() || h->feat != (u32)jit_feat || memcmp(h->uuid, uuid, 16) || h->used > (u64)z.QuadPart ||
	    dsc_data(h->npages) > h->code_lo || h->code_lo > h->code_hi || h->rev_off < h->code_hi || h->rev_off + 8ull * h->nrev > h->used) {
		a64_dsc_why = !v ? "direct map を写せない" : h->magic != DMAP_MAGIC ? "direct map の形が違うか、作りかけ" :
			h->stamp != jit_stamp() || h->feat != (u32)jit_feat ? "変換器が違う (作り直しが要る)" :
			memcmp(h->uuid, uuid, 16) ? "UUID が違う" : "大きさが合わない";
		if (v && !lz_drop(v))
			UnmapViewOfFile(v);
		return 0;
	}
	a64_dsc_why = "direct map で開いた";
	a64_jit_bbase(va, jit_bemit);
	const int first = !jit_bspan;
	if (first) /* dmap_on を立てる前に、開く前に範囲内で変換した古いブロックを捨てる */
		a64_jit_inval(va, (u64)h->npages << 12);
	AcquireSRWLockExclusive(&jit_lock);
	dview = v;
	dview_size = h->used;
	dsc_va = va;
	jc2_clear();
	memcpy(dsc_uuid, uuid, 16);
	dmap_npages = h->npages;
	dmap_nrev = h->nrev;
	dmap_index = (const u32 *)(const void *)(v + DSC_INDEX);
	dmap_rev = (const struct dmrev *)(const void *)(v + h->rev_off);
	dmap_code_lo = (u64)(uintptr_t)(v + h->code_lo);
	dmap_code_hi = (u64)(uintptr_t)(v + h->code_hi);
	__atomic_store_n(&dmap_dead, 0, __ATOMIC_RELEASE);
	dmap_on = 1;
	if (((u64)h->npages << 12) > jit_bspan)
		jit_bspan = (u64)h->npages << 12;
	ReleaseSRWLockExclusive(&jit_lock);
	InterlockedExchange(&a64_dsc_state, 0);
	return 1;
}
/* dsc_dir 内の kind==2 (dyld 等) の .dmaot を 1 つだけ先に写しておく (作り置きの ydkproc や初回 probe で使用) */
static void dmap_bin_warm(void)
{
	if (bin_scanned || !dmap_want || !dsc_dir[0] || !jit_base || bmap_on)
		return;
	bin_scanned = 1;
	char pat[MAX_PATH + 32], path[MAX_PATH * 2 + 4];
	snprintf(pat, sizeof pat, "%s\\*.dmaot", dsc_dir);
	WIN32_FIND_DATAA fd;
	HANDLE fh2 = FindFirstFileA(pat, &fd);
	if (fh2 == INVALID_HANDLE_VALUE)
		return;
	do {
		if (fd.nFileSizeHigh || fd.nFileSizeLow > (64u << 20))
			continue; /* 64 MB 超は DSC 本体なので飛ばす */
		snprintf(path, sizeof path, "%s\\%s", dsc_dir, fd.cFileName);
		HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (f == INVALID_HANDLE_VALUE)
			continue;
		struct dmhead hd = {0};
		DWORD got = 0;
		const int ok = ReadFile(f, &hd, sizeof hd, &got, NULL) && got == sizeof hd && hd.magic == DMAP_MAGIC && hd.kind == 2 &&
			       hd.stamp == jit_stamp() && hd.feat == (u32)jit_feat && hd.entry_sig;
		if (!ok) {
			CloseHandle(f);
			continue;
		}
		LARGE_INTEGER z;
		HANDLE m = GetFileSizeEx(f, &z) && hd.used <= (u64)z.QuadPart && dsc_data(hd.npages) <= hd.code_lo && hd.code_lo <= hd.code_hi &&
			   hd.rev_off >= hd.code_hi && hd.rev_off + 8ull * hd.nrev <= hd.used ? CreateFileMappingA(f, NULL, PAGE_EXECUTE_READ, 0, 0, NULL) : NULL;
		const u8 *v = m ? MapViewOfFileEx(m, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, 0, jit_base + ((size_t)76 << 30)) : NULL;
		if (m)
			CloseHandle(m);
		CloseHandle(f);
		if (v) {
			AcquireSRWLockExclusive(&jit_lock);
			bview = v;
			bview_size = hd.used;
			bin_va = 0;
			memcpy(bin_uuid, hd.uuid, 16);
			bmap_npages = hd.npages;
			bmap_nrev = hd.nrev;
			bmap_index = (const u32 *)(const void *)(v + DSC_INDEX);
			bmap_rev = (const struct dmrev *)(const void *)(v + hd.rev_off);
			bmap_code_lo = (u64)(uintptr_t)(v + hd.code_lo);
			bmap_code_hi = (u64)(uintptr_t)(v + hd.code_hi);
			bin_entry_off = hd.entry_off;
			bin_entry_sig = hd.entry_sig;
			__atomic_store_n(&bmap_dead, 0, __ATOMIC_RELEASE);
			bmap_on = 1;
			ReleaseSRWLockExclusive(&jit_lock);
			break;
		}
	} while (FindNextFileA(fh2, &fd));
	FindClose(fh2);
}
/* 単体バイナリ (dyld 等) の direct map ファイル (<UUID>.dmaot、kind==2) を PAGE_EXECUTE_READ で jit_base + 76 GB に写す */
int a64_dmap_bin_attach(const char *path, u64 va, const u8 *uuid)
{
	if (!jit_base || !va)
		return 0;
	if (bmap_on && bview && !memcmp(bin_uuid, uuid, 16)) {
		bin_va = va;
		jc2_clear();
		a64_jit_bbase_bin(va);
		__atomic_store_n(&bmap_dead, 0, __ATOMIC_RELEASE);
		return 1;
	}
	HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return 0;
	LARGE_INTEGER z;
	HANDLE m = GetFileSizeEx(f, &z) && z.QuadPart >= (LONGLONG)DSC_INDEX ? CreateFileMappingA(f, NULL, PAGE_EXECUTE_READ, 0, 0, NULL) : NULL;
	const u8 *v = m && (u64)z.QuadPart <= (4ull << 30) ? MapViewOfFileEx(m, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, 0, jit_base + ((size_t)76 << 30)) : NULL;
	if (m)
		CloseHandle(m);
	CloseHandle(f);
	const struct dmhead *h = (const struct dmhead *)(const void *)v;
	if (!v || h->magic != DMAP_MAGIC || h->kind != 2 || h->stamp != jit_stamp() || h->feat != (u32)jit_feat || memcmp(h->uuid, uuid, 16) || h->used > (u64)z.QuadPart ||
	    dsc_data(h->npages) > h->code_lo || h->code_lo > h->code_hi || h->rev_off < h->code_hi || h->rev_off + 8ull * h->nrev > h->used) {
		if (v)
			UnmapViewOfFile(v);
		return 0;
	}
	a64_jit_bbase_bin(va);
	AcquireSRWLockExclusive(&jit_lock);
	bview = v;
	bview_size = h->used;
	bin_va = va;
	jc2_clear();
	memcpy(bin_uuid, uuid, 16);
	bmap_npages = h->npages;
	bmap_nrev = h->nrev;
	bmap_index = (const u32 *)(const void *)(v + DSC_INDEX);
	bmap_rev = (const struct dmrev *)(const void *)(v + h->rev_off);
	bmap_code_lo = (u64)(uintptr_t)(v + h->code_lo);
	bmap_code_hi = (u64)(uintptr_t)(v + h->code_hi);
	bin_entry_off = h->entry_off;
	bin_entry_sig = h->entry_sig;
	__atomic_store_n(&bmap_dead, 0, __ATOMIC_RELEASE);
	bmap_on = 1;
	ReleaseSRWLockExclusive(&jit_lock);
	return 1;
}
/* Mach-O ヘッダ va が arm64 MH_DYLINKER で LC_UUID を持てば、対応する <UUID>.dmaot を結び付ける */
static int dmap_bin_try_mh(u64 va)
{
	const u8 *mh = (const u8 *)(uintptr_t)va;
	u32 magic, cpu, ftype, ncmds, scmds;
	memcpy(&magic, mh, 4);
	if (magic != 0xfeedfacfu)
		return 0;
	memcpy(&cpu, mh + 4, 4);
	memcpy(&ftype, mh + 12, 4);
	memcpy(&ncmds, mh + 16, 4);
	memcpy(&scmds, mh + 20, 4);
	if (cpu != 0x0100000cu || ftype != 7 || scmds > 4096 - 32)
		return 0;
	const u8 *lc = mh + 32, *end = lc + scmds;
	for (u32 i = 0; i < ncmds && lc + 8 <= end; i++) {
		u32 cmd, sz;
		memcpy(&cmd, lc, 4);
		memcpy(&sz, lc + 4, 4);
		if (sz < 8 || lc + sz > end)
			break;
		if (cmd == 0x1bu && sz == 24) {
			if (bmap_on && bview && !memcmp(bin_uuid, lc + 8, 16)) {
				bin_va = va;
				jc2_clear();
				a64_jit_bbase_bin(va);
				__atomic_store_n(&bmap_dead, 0, __ATOMIC_RELEASE);
				return 1;
			}
			char path[MAX_PATH + 48];
			int n = snprintf(path, sizeof path, "%s\\", dsc_dir);
			for (int j = 0; j < 16; j++)
				n += snprintf(path + n, sizeof path - (size_t)n, "%02x", lc[8 + j]);
			snprintf(path + n, sizeof path - (size_t)n, ".dmaot");
			return a64_dmap_bin_attach(path, va, lc + 8);
		}
		lc += sz;
	}
	return 0;
}
/* exec の先頭 pc (dyld の入口) から Mach-O ヘッダと LC_UUID を探し、対応する <UUID>.dmaot があれば直に写す */
void a64_dmap_bin_probe(u64 pc)
{
	static int env = -1;
	if (env < 0) {
		const char *e = getenv("YDK_A64_DMAP_BIN");
		env = !(e && e[0] == '0');
	}
	if (!env || !dmap_want || !dsc_dir[0] || pc < 0x100000000ull || (pc & 3))
		return;
	if (a64_dmap_bin_active() && pc >= bin_va && ((pc - bin_va) >> 12) < bmap_npages)
		return;
	dmap_bin_warm();
	/* 既知のエントリ命令 8 B とオフセットが一致すれば、page 0 がまだ未マップでも安全に読んで UUID を確かめる */
	if (bmap_on && bin_entry_sig && pc >= bin_entry_off && !((pc - bin_entry_off) & 0xfffull)) {
		u64 sig = 0;
		memcpy(&sig, (const void *)(uintptr_t)pc, 8);
		if (sig == bin_entry_sig && dmap_bin_try_mh(pc - bin_entry_off))
			return;
	}
	const u64 p0 = pc & ~0xfffull;
	for (u64 k = 0; k < 16 && p0 >= k * 4096; k++) {
		const u64 va = p0 - k * 4096;
		MEMORY_BASIC_INFORMATION mbi;
		if (VirtualQuery((const void *)(uintptr_t)va, &mbi, sizeof mbi) != sizeof mbi || mbi.State != MEM_COMMIT ||
		    !(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
			continue;
		if (dmap_bin_try_mh(va))
			return;
	}
}
static inline u32 dmblk_entry_off(const struct dmblk *db, u32 widx, u32 *found)
{
	const u32 k = widx - dmblk_idx(db);
	const u8 *ent = dmblk_ent(db);
	if (!(ent[k >> 3] >> (k & 7) & 1)) {
		*found = 0;
		return 0;
	}
	u32 off = 0, m = 0;
	struct jmit mp = {(u8 *)(uintptr_t)dmblk_map(db), 0};
	if (k >= 128) {
		const struct dmchk *ck = dmblk_chk(db) + ((k >> 7) - 1);
		off = ck->code_off;
		mp.p += ck->map_nib >> 1;
		mp.hi = ck->map_nib & 1;
		m = k & ~127u;
	}
	for (; m < k; m++) {
		u32 form;
		off += jmap_get(&mp, &form);
	}
	*found = 1;
	return off;
}
static inline u8 *dm_find_in(const u8 *v, u64 base, u32 npages, const u32 *index, u64 pc)
{
	if (pc < base)
		return NULL;
	const u64 rel = pc - base;
	const u64 pg = rel >> 12;
	if (pg >= npages)
		return NULL;
	const u32 ci = index[pg];
	if (!ci)
		return NULL;
	const u64 coff = (u64)ci << 6;
	const struct dmchunk *c = (const struct dmchunk *)(const void *)(v + coff);
	const u32 widx = (u32)(rel >> 2) & 1023;
	const u8 *p = (const u8 *)(c + 1);
	for (u32 k = 0; k < c->nblk; k++) {
		const struct dmblk *db = (const struct dmblk *)(const void *)p;
		if (widx >= dmblk_idx(db) && widx < dmblk_idx(db) + db->n) {
			u32 ok = 0, off = dmblk_entry_off(db, widx, &ok);
			if (!ok)
				return NULL;
			__atomic_fetch_add(&a64_jstat.dmap_hits, 1, __ATOMIC_RELAXED);
			return (u8 *)(uintptr_t)(v + coff + c->code_off + db->host + off);
		}
		p += dmblk_size(db);
	}
	return NULL;
}
/*
 * 中身の書き換わったページ (a64_dmap_patch)。先に変換した物の残りはそのまま使い、ここにあるページだけを使わない。足すだけで、読む側は錠を取らない
 */
#define DM_DEAD_N 256
static u64 dm_dead[DM_DEAD_N];
static volatile int dm_ndead;
static volatile int dm_patched; /* 1: ビューを書き換えた。この ydkproc は使い回さない */
static int dm_is_dead(u64 pc)
{
	const int n = __atomic_load_n(&dm_ndead, __ATOMIC_ACQUIRE);
	for (int k = 0; k < n; k++)
		if (dm_dead[k] == (pc & ~0xfffull))
			return 1;
	return 0;
}
static u8 *img_find(u64 pc);
static int img_loc(const u8 *rip, struct jloc *out);
static int img_state; /* images.idx を 0: まだ見ていない、1: 使える、-1: 無い */
static int img_inval(u64 lo, u64 hi);
static volatile int sim_st;
static const u8 *volatile sim_v;
static u64 sim_va, sim_clo, sim_chi;
static u32 sim_nrev;
static const struct dmrev *sim_rev;
static u8 *sim_find(u64 pc);
static int sim_inval(u64 lo, u64 hi);
/*
 * 間接分岐の行き先の、2 段目の控え (2026-12-25)。スレッドごとの表 (jc、4,096 個) に無い時、前は毎回 dm_find_in がブロックを頭から見て、詰めた表を
 * ほどいていた。Xcode のエディタをスクロールしている間、メインスレッドの仕事の 13% がこれだった。プロセスに 1 つで、錠は取らない: key は pc ^ val で、
 * 2 つの書き込みが混ざれば合わない。何度も引くプロセスだけが場所を取る (JC2_AFTER 回から。512 KB。数千回のプロセスでは、入れる手間の方が大きい)。先に変換した物の番地だけを入れ、使えなくなる物が
 * 1 つでも出たら全部消す (jc2_clear)。YDK_A64_JC2=0 で使わない
 */
#define JC2_N 32768u
#define JC2_AFTER 24576 /* clang は 1 回に 5 千〜2 万回、swift-frontend -O は 18 万回、Xcode は何百万回 */
#define JC2_AT ((size_t)125 << 30) /* jit_base から。Windows に任せると、ゲストの使う番地に入ってぶつかる */
static struct jc2 {
	volatile u64 key, val;
} *volatile jc2;
static volatile LONG jc2_gen, jc2_cnt;
static inline struct jc2 *jc2_at(struct jc2 *t, u64 pc)
{
	return &t[(pc >> 2 ^ pc >> 15 ^ pc >> 28) & (JC2_N - 1)];
}
static void jc2_clear(void)
{
	InterlockedIncrement(&jc2_gen); /* 引いている途中のスレッドが、この後に古い答えを入れないように (a64_dmap_find) */
	struct jc2 *t = jc2;
	for (u32 k = 0; t && k < JC2_N; k++)
		if (t[k].val)
			__atomic_store_n(&t[k].val, 0, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}
static __attribute__((noinline, cold)) void jc2_open(void)
{
	const char *e = getenv("YDK_A64_JC2");
	if (!jc2 && !(e && e[0] == '0'))
		jc2 = VirtualAlloc(jit_base + JC2_AT, JC2_N * sizeof *jc2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}
static u8 *dmap_find(u64 pc);
u8 *a64_dmap_find(u64 pc)
{
	struct jc2 *t = jc2, *e = NULL;
	if (t) {
		e = jc2_at(t, pc);
		const u64 v = __atomic_load_n(&e->val, __ATOMIC_RELAXED);
		if (v && (__atomic_load_n(&e->key, __ATOMIC_RELAXED) ^ v) == pc)
			return (u8 *)(uintptr_t)v;
	}
	const LONG gen = __atomic_load_n(&jc2_gen, __ATOMIC_SEQ_CST);
	u8 *h = dmap_find(pc);
	if (h && e) {
		__atomic_store_n(&e->val, (u64)(uintptr_t)h, __ATOMIC_RELAXED);
		__atomic_store_n(&e->key, pc ^ (u64)(uintptr_t)h, __ATOMIC_SEQ_CST);
		if (gen != __atomic_load_n(&jc2_gen, __ATOMIC_SEQ_CST))
			__atomic_store_n(&e->val, 0, __ATOMIC_SEQ_CST);
	} else if (h && jc2_cnt < JC2_AFTER && InterlockedIncrement(&jc2_cnt) == JC2_AFTER) {
		jc2_open();
	}
	return h;
}
static u8 *dmap_find(u64 pc)
{
	if (__builtin_expect(dm_ndead, 0) && dm_is_dead(pc))
		return NULL;
	if (dmap_dsc_active()) {
		u8 *h = dm_find_in(dview, dsc_va, dmap_npages, dmap_index, pc);
		if (h)
			return h;
	}
	if (a64_dmap_bin_active()) {
		u8 *h = dm_find_in(bview, bin_va, bmap_npages, bmap_index, pc);
		if (h)
			return h;
	}
	if (sim_st == 1 || sim_st == 2) {
		u8 *h = sim_find(pc);
		if (h)
			return h;
	}
	return img_live ? img_find(pc) : NULL;
}
static int dm_loc_in(const u8 *v, u64 base, u64 clo, u64 chi, const struct dmrev *rev, u32 nrev, const u8 *rip, struct jloc *out)
{
	if (!v || (u64)(uintptr_t)rip < clo || (u64)(uintptr_t)rip >= chi || !nrev)
		return 0;
	const u64 roff = (u64)(rip - v);
	u32 lo = 0, hi = nrev;
	while (lo < hi) {
		const u32 m = lo + (hi - lo) / 2;
		if (((u64)rev[m].host_off_q << 4) <= roff)
			lo = m + 1;
		else
			hi = m;
	}
	if (!lo)
		return 0;
	const struct dmrev *rv = &rev[lo - 1];
	const u64 coff = (u64)rv->chunk_off_q << 6;
	const struct dmchunk *c = (const struct dmchunk *)(const void *)(v + coff);
	const u8 *p = (const u8 *)(c + 1);
	for (u32 k = 0; k < c->nblk; k++) {
		const struct dmblk *db = (const struct dmblk *)(const void *)p;
		const u64 bstart = coff + c->code_off + db->host;
		if (roff >= bstart && roff < bstart + db->size) {
			*out = (struct jloc){.pc = base + ((u64)c->pg_idx << 12) + 4ull * dmblk_idx(db), .host = v + bstart, .size = db->size, .n = db->n, .map = dmblk_map(db), .ent = dmblk_ent(db),
					     .promo = dmblk_npromo(db) ? dmblk_promo(db) : NULL, .npromo = (u16)dmblk_npromo(db), .dmap = 1};
			return 1;
		}
		p += dmblk_size(db);
	}
	return 0;
}
/*
 * --- ふつうのプログラムの direct map (kind 3。2026-12-25) ---
 *
 * 共有キャッシュの外の Mach-O (Xcode の clang、swift-frontend、ld、アプリの大きい framework など) も、先に変換したファイル (<UUID>.dmaot。a64aot の
 * build-img-dmap) を直に写して走らせる。a64.aot の道は、使うページごとにハッシュを取り、写し、直し、表に入れるので、起きるたびに 1 ページ約 13 µs と 8.5 KB の
 * 私的なメモリがかかる。clang は 1 回に数千ページを使う。
 *
 * - コードは、番地を作る時に「基点」(実行時の __TEXT の頭) を、自分のビューのすぐ前の 64 KB (IMG_GAP) から rip の差で読む。スレッドの状態には置かないので、
 *   1 つのプロセスにいくつでも写せる (IMG_N 個まで。Xcode は 400 個ほどのライブラリを読む)
 * - 置く所: 大きい物 (clang など) は jit_base + 128 GB から 2 GB ずつ IMG_BIG 個、256 MB までの物は + 256 GB から 256 MB ずつ IMG_SMALL 個。席の頭の 64 KB が
 *   基点 (プロセスごとのセクションのビュー)、その後ろがファイル
 * - どれがあるかは images.idx (UUID の順。a64aot の index が作る) を 2 分探しで見る。無いもののためにファイルを開きに行かない
 * - 使ってよいか: UUID と、見出し (load command の終わりまで) のハッシュが同じ時だけ。UUID は ld が中身から作るので、作り直した物とは合わない。
 *   見出しも見るので、install_name_tool や署名のし直しで変わった物は a64.aot の道になる
 * - 写すのは、そこのコードを初めて走らせる時 (a64_dmap_find)。使い回し (a64_aot_recycle) ではビューを残し、同じ UUID なら次のプロセスがそのまま使う
 * - 外した席 (on = 0) は、そのプロセスの間は使い回さない: ほかのスレッドが、錠なしで表を見ている
 */
#define IMG_BIG 48
#define IMG_SMALL 1024
#define IMG_N (IMG_BIG + IMG_SMALL)
#define IMG_KEEP 64 /* 次のプロセスに残すビューの数 */
#define IMG_IDX_AT ((size_t)127 << 30)
#define IMG_CELL_AT ((size_t)126 << 30)
#define IMG_AT ((size_t)128 << 30)
#define IMG_STEP ((size_t)2 << 30)
#define IMG_SAT ((size_t)256 << 30)
#define IMG_SSTEP ((size_t)256 << 20)
#define IMG_GAP 65536u
static struct img {
	volatile u64 va;  /* このプロセスで __TEXT を置いた所。0: 今は使っていない */
	volatile int on;  /* 1: 使える。0 で va があれば、中身が変わったか外された (フォルトの逆引きだけに使う) */
	volatile int bad; /* 開けなかった */
	const u8 *volatile v; /* ファイルのビュー (前のプロセスの物を残していることがある) */
	u64 len;
	const u32 *index;
	const struct dmrev *rev;
	u32 npages, nrev;
	u64 clo, chi;
	u8 uuid[16];
} *img;
static int img_hi, img_big_hi, img_sm_hi = IMG_BIG; /* 使ったことのある席の上端 (大 0..IMG_BIG、小 IMG_BIG..IMG_N) */
/* 使える席を、番地の順に。書くのは img_lock の中だけで、読む側は錠を取らず、読んだ前後で img_seq が同じ偶数かを見る */
static struct img_ord_ent {
	u64 va, end;
	struct img *g;
} *img_ord;
static int img_ord_cap;
static volatile LONG img_seq;
static volatile int img_nord;
static u8 *img_cells;	       /* 席ごとに 64 KB。同じ物を、読み書き用にここと、読む用に席の頭に写す */
static HANDLE img_cellm;
static const struct imgidx *img_idx;
static u32 img_nidx;
static SRWLOCK img_lock = SRWLOCK_INIT; /* 葉 (jit_lock の中からも取る。中でほかの錠を取らない) */

static int img_slot_ensure(int k)
{
	return img && k >= 0 && k < IMG_N && VirtualAlloc(&img[k], sizeof img[k], MEM_COMMIT, PAGE_READWRITE) != NULL;
}
static int img_ord_ensure(int n)
{
	if (n <= img_ord_cap)
		return 1;
	if (!img_ord || n > IMG_N || !VirtualAlloc(img_ord, (size_t)n * sizeof *img_ord, MEM_COMMIT, PAGE_READWRITE))
		return 0;
	img_ord_cap = n;
	return 1;
}
static inline int img_slot_used(int k)
{
	return (k >= 0 && k < img_big_hi) || (k >= IMG_BIG && k < img_sm_hi);
}
static u8 *img_at(const struct img *g)
{
	const size_t k = (size_t)(g - img);
	return jit_base + (k < IMG_BIG ? IMG_AT + k * IMG_STEP : IMG_SAT + (k - IMG_BIG) * IMG_SSTEP);
}
/* img_ord を作り直す。img_lock の中で */
static void img_order(void)
{
	InterlockedIncrement(&img_seq);
	int n = 0;
	for (int k = 0; k < img_hi; k++) {
		if (k == img_big_hi && k < IMG_BIG) {
			k = IMG_BIG - 1;
			continue;
		}
		if (!img[k].on)
			continue;
		if (!img_ord_ensure(n + 1))
			break;
		int i = n++;
		for (; i > 0 && img_ord[i - 1].va > img[k].va; i--)
			img_ord[i] = img_ord[i - 1];
		img_ord[i].va = img[k].va;
		img_ord[i].end = img[k].va + img[k].len;
		img_ord[i].g = &img[k];
	}
	img_nord = n;
	InterlockedIncrement(&img_seq);
}
static struct img *img_of(u64 pc)
{
	for (;;) {
		const LONG s = __atomic_load_n(&img_seq, __ATOMIC_ACQUIRE);
		int lo = 0, hi = img_nord;
		struct img *g = NULL;
		while (lo < hi) {
			const int m = (lo + hi) / 2;
			if (pc < img_ord[m].va)
				hi = m;
			else if (pc >= img_ord[m].end)
				lo = m + 1;
			else {
				g = img_ord[m].g;
				break;
			}
		}
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (!(s & 1) && s == img_seq)
			return g;
		_mm_pause();
	}
}
static int img_init(void)
{
	if (img_state)
		return img_state > 0;
	img_state = -1;
	const char *e = getenv("YDK_A64_DMAP_IMG");
	if ((e && e[0] == '0') || !dmap_want || !dsc_dir[0] || !jit_base)
		return 0;
	char path[MAX_PATH + 32];
	snprintf(path, sizeof path, "%s\\img\\images.idx", dsc_dir);
	HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return 0;
	LARGE_INTEGER z;
	HANDLE m = GetFileSizeEx(f, &z) && z.QuadPart >= 16 && z.QuadPart < (64 << 20) ? CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
	const u8 *v = m ? MapViewOfFileEx(m, FILE_MAP_READ, 0, 0, 0, jit_base + IMG_IDX_AT) : NULL;
	if (m)
		CloseHandle(m);
	CloseHandle(f);
	if (!v)
		return 0;
	u64 magic;
	u32 n;
	memcpy(&magic, v, 8);
	memcpy(&n, v + 8, 4);
	if (magic != IMGIDX_MAGIC || 16 + (u64)n * sizeof(struct imgidx) > (u64)z.QuadPart || !n) {
		UnmapViewOfFile(v);
		return 0;
	}
	_Static_assert(IMG_N * sizeof *img <= (128u << 10), "img が JIT_AUX_IMG を超えた");
	_Static_assert(IMG_N * sizeof *img_ord <= (64u << 10), "img_ord が JIT_AUX_IMG_ORD を超えた");
	img = (struct img *)(void *)(jit_aux + JIT_AUX_IMG);
	img_ord = (struct img_ord_ent *)(void *)(jit_aux + JIT_AUX_IMG_ORD);
	img_cellm = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_RESERVE, 0, IMG_N * IMG_GAP, NULL); /* コミットは席を取る時に 4 KB ずつ */
	img_cells = img_cellm ? MapViewOfFileEx(img_cellm, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0, jit_base + IMG_CELL_AT) : NULL;
	if (!img_cells) {
		img = NULL;
		img_ord = NULL;
		UnmapViewOfFile(v);
		return 0;
	}
	img_idx = (const struct imgidx *)(const void *)(v + 16);
	img_nidx = n;
	img_state = 1;
	return 1;
}
static const struct imgidx *img_has(const u8 *uuid)
{
	u32 lo = 0, hi = img_nidx;
	while (lo < hi) {
		const u32 mid = (lo + hi) / 2;
		const int c = memcmp(img_idx[mid].uuid, uuid, 16);
		if (!c)
			return &img_idx[mid];
		if (c < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	return NULL;
}
static void img_unview(struct img *g)
{
	u8 *at = img_at(g);
	if (g->v) {
		UnmapViewOfFile(g->v);
		UnmapViewOfFile(at);
	}
	g->v = NULL;
}
/* 席 g のファイルを写す。img_lock の中で */
static int img_open(struct img *g)
{
	if (g->v)
		return 1;
	if (g->bad)
		return 0;
	g->bad = 1;
	u8 *at = img_at(g);
	const size_t step = g - img < IMG_BIG ? IMG_STEP : IMG_SSTEP;
	char path[MAX_PATH + 64];
	int n = snprintf(path, sizeof path, "%s\\img\\", dsc_dir);
	for (int k = 0; k < 16; k++)
		n += snprintf(path + n, sizeof path - (size_t)n, "%02x", g->uuid[k]);
	snprintf(path + n, sizeof path - (size_t)n, ".dmaot");
	HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return 0;
	LARGE_INTEGER z;
	HANDLE m = GetFileSizeEx(f, &z) && z.QuadPart >= (LONGLONG)DSC_INDEX && (u64)z.QuadPart <= step - 2 * IMG_GAP ? CreateFileMappingA(f, NULL, PAGE_EXECUTE_READ, 0, 0, NULL) : NULL;
	const u8 *c = m ? MapViewOfFileEx(img_cellm, FILE_MAP_READ, 0, (DWORD)(g - img) * IMG_GAP, IMG_GAP, at) : NULL;
	const u8 *v = c ? MapViewOfFileEx(m, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, 0, at + IMG_GAP) : NULL;
	if (m)
		CloseHandle(m);
	CloseHandle(f);
	const struct dmhead *h = (const struct dmhead *)(const void *)v;
	if (!v || h->magic != DMAP_MAGIC || h->kind != 3 || h->stamp != jit_stamp() || h->feat != (u32)jit_feat || memcmp(h->uuid, g->uuid, 16) || h->used > (u64)z.QuadPart ||
	    ((u64)h->npages << 12) != g->len || dsc_data(h->npages) > h->code_lo || h->code_lo > h->code_hi || h->rev_off < h->code_hi || h->rev_off + 8ull * h->nrev > h->used) {
		if (v)
			UnmapViewOfFile(v);
		if (c)
			UnmapViewOfFile(c);
		return 0;
	}
	g->npages = h->npages;
	g->nrev = h->nrev;
	g->index = (const u32 *)(const void *)(v + DSC_INDEX);
	g->rev = (const struct dmrev *)(const void *)(v + h->rev_off);
	g->clo = (u64)(uintptr_t)(v + h->code_lo);
	g->chi = (u64)(uintptr_t)(v + h->code_hi);
	g->bad = 0;
	__atomic_store_n(&g->v, v, __ATOMIC_RELEASE);
	return 1;
}
/* va に、UUID が uuid で長さ len の __TEXT が置かれた。先に変換したファイルがあれば席を取る (写すのは、初めて走らせる時)。hash: 見出しのハッシュ (0 なら見ない) */
static int img_bind(u64 va, const u8 *uuid, u64 hash)
{
	const struct imgidx *x = img_has(uuid);
	if (!x || (hash && x->hash != hash))
		return 0;
	int got = -1;
	const int small = x->mb < 250;
	const int k0 = small ? IMG_BIG : 0, k1 = small ? IMG_N : IMG_BIG;
	AcquireSRWLockExclusive(&img_lock);
	for (int k = 0; k < img_hi && got < 0; k++) { /* 前のプロセスの残した同じ物 */
		if (k == img_big_hi && k < IMG_BIG) {
			k = IMG_BIG - 1;
			continue;
		}
		if (!img[k].va && img[k].v && !memcmp(img[k].uuid, uuid, 16))
			got = k;
	}
	const int kh = small ? img_sm_hi : img_big_hi;
	for (int k = k0; k < kh && got < 0; k++)
		if (!img[k].va && !img[k].v)
			got = k;
	if (got < 0 && kh < k1 && img_slot_ensure(kh)) {
		got = kh;
		if (small)
			img_sm_hi = kh + 1;
		else
			img_big_hi = kh + 1;
	}
	for (int k = k0; k < kh && got < 0; k++)
		if (!img[k].va)
			got = k;
	if (got >= 0 && !VirtualAlloc(img_cells + (size_t)got * IMG_GAP, 4096, MEM_COMMIT, PAGE_READWRITE))
		got = -1;
	if (got >= 0) {
		struct img *g = &img[got];
		if (g->v && memcmp(g->uuid, uuid, 16))
			img_unview(g);
		memcpy(g->uuid, uuid, 16);
		g->bad = 0;
		g->len = (u64)x->npages << 12;
		*(volatile u64 *)(void *)(img_cells + (size_t)got * IMG_GAP) = va;
		__atomic_store_n(&g->va, va, __ATOMIC_RELEASE);
		__atomic_store_n(&g->on, 1, __ATOMIC_RELEASE);
		if (got >= img_hi)
			__atomic_store_n(&img_hi, got + 1, __ATOMIC_RELEASE);
		img_order();
		InterlockedIncrement(&img_live);
	}
	ReleaseSRWLockExclusive(&img_lock);
	return got >= 0;
}
/* ゲストの番地 va に Mach-O の __TEXT が置かれた (mmap か exec の後。ゲストのメモリを読むので、フォルトしてよい所で) */
int a64_img_note(u64 va)
{
	if (!img_init() || !va || (va & 0xfff))
		return 0;
	u32 w[8];
	memcpy(w, (const void *)(uintptr_t)va, sizeof w); /* mach_header_64: magic、cputype、subtype、filetype、ncmds、sizeofcmds */
	if (w[0] != 0xfeedfacfu || w[1] != 0x0100000cu || w[5] > IMG_HDR_MAX - 32) /* 種類は問わない (iOS シミュレーターの dyld_sim は MH_DYLINKER) */
		return 0;
	const u32 n = (32 + w[5]) & ~7u;
	for (u32 k = 0; k < n; k += 4096) /* フォルトを済ませる */
		(void)*(const volatile u8 *)(uintptr_t)(va + k);
	u8 *buf = malloc(n);
	if (!buf)
		return 0;
	memcpy(buf, (const void *)(uintptr_t)va, n);
	const u64 h = hash64(buf, n);
	u8 uuid[16];
	int have = 0;
	for (u32 i = 0, o = 32; i < w[4] && o + 8 <= n; i++) {
		u32 lc[2];
		memcpy(lc, buf + o, 8);
		if (lc[1] < 8 || lc[1] > n - o)
			break;
		if (lc[0] == 0x1b && lc[1] >= 24) {
			memcpy(uuid, buf + o + 8, 16);
			have = 1;
			break;
		}
		o += lc[1];
	}
	free(buf);
	return have && img_bind(va, uuid, h);
}
/* fork: 親の席の一覧を書き出し (n 個まで。書いた数)、子で同じ席を取る (親が確かめた物なので、見出しはもう見ない) */
u32 a64_img_export(struct a64_imgref *out, u32 n)
{
	u32 k = 0;
	for (int i = 0; img_live && i < img_hi && k < n; i++) {
		if (i == img_big_hi && i < IMG_BIG) {
			i = IMG_BIG - 1;
			continue;
		}
		if (img[i].on && img[i].v) { /* 走らせた物だけ (子はたいてい、すぐに exec する) */
			out[k].va = img[i].va;
			memcpy(out[k++].uuid, img[i].uuid, 16);
		}
	}
	return k;
}
void a64_img_import(const struct a64_imgref *in, u32 n)
{
	if (!n || n > A64_IMGREF_MAX || !img_init())
		return;
	for (u32 k = 0; k < n; k++)
		img_bind(in[k].va, in[k].uuid, 0);
}
/* 次のゲストのプロセスへ (スレッドは 1 本): 席を空ける。ビューは残す */
void a64_img_reset(void)
{
	int keep = 0, top = 0;
	for (int k = 0; k < img_hi; k++) {
		if (k == img_big_hi && k < IMG_BIG) {
			k = IMG_BIG - 1;
			continue;
		}
		img[k].on = 0;
		img[k].va = 0;
		if (img[k].v && ++keep > IMG_KEEP)
			img_unview(&img[k]);
		if (img[k].v)
			top = k + 1;
	}
	if (img_live)
		img_order();
	img_hi = top;
	img_live = 0;
}
/* 席を「使わない」にする (番地は、フォルトの逆引きのために残す)。img_lock の外で */
static void img_off(struct img *g)
{
	AcquireSRWLockExclusive(&img_lock);
	if (g->on) {
		jc2_clear();
		__atomic_store_n(&g->on, 0, __ATOMIC_RELEASE);
		img_order();
		InterlockedDecrement(&img_live);
	}
	ReleaseSRWLockExclusive(&img_lock);
}
static u8 *img_find(u64 pc)
{
	struct img *g = img_of(pc);
	if (!g)
		return NULL;
	if (!__atomic_load_n(&g->v, __ATOMIC_ACQUIRE)) {
		AcquireSRWLockExclusive(&img_lock);
		const int ok = img_open(g);
		ReleaseSRWLockExclusive(&img_lock);
		if (!ok) {
			img_off(g);
			return NULL;
		}
	}
	return dm_find_in(g->v, g->va, g->npages, g->index, pc);
}
static int img_has_page(u64 base)
{
	const struct img *g = img_live ? img_of(base) : NULL;
	return g && g->v && g->index[(base - g->va) >> 12] != 0;
}
static int img_loc(const u8 *rip, struct jloc *out)
{
	if (!img)
		return 0;
	const u64 d = (u64)(uintptr_t)rip - (u64)(uintptr_t)jit_base;
	const u64 k = d - IMG_AT < (u64)IMG_BIG * IMG_STEP ? (d - IMG_AT) / IMG_STEP : d - IMG_SAT < (u64)IMG_SMALL * IMG_SSTEP ? IMG_BIG + (d - IMG_SAT) / IMG_SSTEP : IMG_N;
	if (k >= IMG_N || !img_slot_used((int)k))
		return 0;
	const struct img *g = &img[k];
	return g->v && g->va && dm_loc_in(g->v, g->va, g->clo, g->chi, g->rev, g->nrev, rip, out);
}
static int img_inval(u64 lo, u64 hi)
{
	int hit = 0;
	for (int k = 0; img_live && k < img_hi; k++) {
		if (k == img_big_hi && k < IMG_BIG) {
			k = IMG_BIG - 1;
			continue;
		}
		struct img *g = &img[k];
		if (!g->on || hi <= g->va || lo >= g->va + g->len)
			continue;
		int any = !g->v; /* まだ走らせていない: 中身が変わったかもしれないので、そのまま使わない */
		for (u64 p = (lo > g->va ? lo : g->va); g->v && !any && p < hi && p < g->va + g->len; p += 4096)
			any = g->index[(p - g->va) >> 12] != 0;
		if (any) {
			img_off(g);
			hit = 1;
		}
	}
	return hit;
}
/*
 * --- iOS シミュレーターの共有キャッシュの direct map (kind 4。2026-12-25) ---
 * dyld_sim が、共有領域を外した後のプロセスに、ファイルから mmap で置く。番地はいつも同じ (maxSlide が 0) なので、コードは番地をそのまま持つ。
 * 席は 1 つ (jit_base + 48 GB。Mac の共有キャッシュの 2 つ目の置き場と同じ所なので、そちらが使っていれば写さない)。
 * 割り当てはいくつもの mmap で来て、そのたびに a64_jit_inval が呼ばれる。だから、1 つ目 (__TEXT) を見た時は「待ち」にしておき、そこのコードを初めて
 * 走らせる時 (dyld_sim が全部を置き終えた後) に開く
 */
#define SIM_AT ((size_t)48 << 30)
/* sim_st は 0: 無い、1: 待ち、2: 使える、3: 中身が変わった (逆引きだけ) */
static u64 sim_text;
static u8 sim_uuid[16];
static u32 sim_np;
static const u32 *sim_index;
/* va に __TEXT (長さ text) を置いた。中身の直し (tb_apply) が済んでから呼ぶ。1: 先に変換した物があるかもしれない */
int a64_sim_note(u64 va, u64 text, const u8 *uuid)
{
	const char *e = getenv("YDK_A64_DMAP_SIM");
	if ((e && e[0] == '0') || !dmap_want || !dsc_dir[0] || !jit_base || sim_st == 2)
		return 0;
	if (sim_v && memcmp(sim_uuid, uuid, 16))
		return 0; /* 前のプロセスの残した、別の版 */
	memcpy(sim_uuid, uuid, 16);
	sim_va = va;
	sim_text = text;
	__atomic_store_n(&sim_st, 1, __ATOMIC_RELEASE);
	return 1;
}
/* fork で子に渡す: 使っているか待ちなら 1 */
int a64_sim_export(u64 *va, u64 *text, u8 *uuid)
{
	if (sim_st != 1 && sim_st != 2)
		return 0;
	*va = sim_va;
	*text = sim_text;
	memcpy(uuid, sim_uuid, 16);
	return 1;
}
static int sim_open(void)
{
	if (sim_v)
		return 1;
	char path[MAX_PATH + 64];
	int n = snprintf(path, sizeof path, "%s\\", dsc_dir);
	for (int k = 0; k < 16; k++)
		n += snprintf(path + n, sizeof path - (size_t)n, "%02x", sim_uuid[k]);
	snprintf(path + n, sizeof path - (size_t)n, ".dmaot");
	HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return 0;
	LARGE_INTEGER z;
	HANDLE m = GetFileSizeEx(f, &z) && z.QuadPart >= (LONGLONG)DSC_INDEX && (u64)z.QuadPart <= ((u64)28 << 30) ? CreateFileMappingA(f, NULL, PAGE_EXECUTE_READ, 0, 0, NULL) : NULL;
	int own = 0;
	const u8 *v = m ? dmap_view(m, (u64)z.QuadPart, LZ_DSC2, jit_base + SIM_AT, &own) : NULL;
	if (m && !own)
		CloseHandle(m);
	CloseHandle(f);
	const struct dmhead *h = (const struct dmhead *)(const void *)v;
	if (!v || h->magic != DMAP_MAGIC || h->kind != 4 || h->stamp != jit_stamp() || h->feat != (u32)jit_feat || memcmp(h->uuid, sim_uuid, 16) || h->base != sim_va || h->used > (u64)z.QuadPart ||
	    dsc_data(h->npages) > h->code_lo || h->code_lo > h->code_hi || h->rev_off < h->code_hi || h->rev_off + 8ull * h->nrev > h->used) {
		if (v && !lz_drop(v))
			UnmapViewOfFile(v);
		return 0;
	}
	sim_np = h->npages;
	sim_nrev = h->nrev;
	sim_index = (const u32 *)(const void *)(v + DSC_INDEX);
	sim_rev = (const struct dmrev *)(const void *)(v + h->rev_off);
	sim_clo = (u64)(uintptr_t)(v + h->code_lo);
	sim_chi = (u64)(uintptr_t)(v + h->code_hi);
	__atomic_store_n(&sim_v, v, __ATOMIC_RELEASE);
	return 1;
}
static u8 *sim_find(u64 pc)
{
	if (pc < sim_va || pc - sim_va >= (u64)1 << 32)
		return NULL;
	if (sim_st == 1) {
		AcquireSRWLockExclusive(&img_lock);
		if (sim_st == 1)
			__atomic_store_n(&sim_st, sim_open() ? 2 : 0, __ATOMIC_RELEASE);
		ReleaseSRWLockExclusive(&img_lock);
	}
	return sim_st == 2 ? dm_find_in(sim_v, sim_va, sim_np, sim_index, pc) : NULL;
}
static int sim_has_page(u64 base)
{
	return sim_st == 2 && base >= sim_va && (base - sim_va) >> 12 < sim_np && sim_index[(base - sim_va) >> 12] != 0;
}
static int sim_inval(u64 lo, u64 hi)
{
	if (sim_st == 1) { /* まだ開いていない: __TEXT の中が変わったら、あきらめる (ほかの割り当てが置かれるのは、ふつうのこと) */
		if (hi > sim_va && lo < sim_va + sim_text)
			sim_st = 0;
		return 0;
	}
	const u64 end = sim_va + ((u64)sim_np << 12);
	if (sim_st != 2 || hi <= sim_va || lo >= end)
		return 0;
	for (u64 p = lo > sim_va ? lo : sim_va; p < hi && p < end; p += 4096)
		if (sim_index[(p - sim_va) >> 12]) {
			__atomic_store_n(&sim_st, 3, __ATOMIC_RELEASE);
			return 1;
		}
	return 0;
}
int a64_img_active(void)
{
	return img_live != 0 || sim_st == 1 || sim_st == 2;
}
int a64_dmap_has(u64 pc)
{
	return a64_dmap_active() && dmap_has_page(pc & ~0xfffull);
}
int a64_dmap_loc(const u8 *rip, struct jloc *out)
{
	if (dmap_on && dm_loc_in(dview, dsc_va, dmap_code_lo, dmap_code_hi, dmap_rev, dmap_nrev, rip, out))
		return 1;
	if (bmap_on && bin_va && dm_loc_in(bview, bin_va, bmap_code_lo, bmap_code_hi, bmap_rev, bmap_nrev, rip, out))
		return 1;
	if (sim_v && sim_st >= 2 && dm_loc_in(sim_v, sim_va, sim_clo, sim_chi, sim_rev, sim_nrev, rip, out))
		return 1;
	return img_state > 0 && img_loc(rip, out);
}
int a64_dmap_inval(u64 lo, u64 hi)
{
	int hit = (img_live ? img_inval(lo, hi) : 0) | (sim_st ? sim_inval(lo, hi) : 0);
	if (dmap_dsc_active() && dview) {
		const u64 dlo = dsc_va, dhi = dsc_va + ((u64)dmap_npages << 12);
		if (hi > dlo && lo < dhi) {
			const u64 a = lo > dlo ? lo : dlo, b = hi < dhi ? hi : dhi;
			for (u64 p = a; p < b; p += 4096)
				if (dmap_index[(p - dlo) >> 12]) {
					__atomic_store_n(&dmap_dead, 1, __ATOMIC_RELEASE);
					saved_dsc_jc_ok = 0;
					hit = 1;
					break;
				}
		}
	}
	if (a64_dmap_bin_active() && bview) {
		const u64 blo = bin_va, bhi = bin_va + ((u64)bmap_npages << 12);
		if (hi > blo && lo < bhi) {
			const u64 a = lo > blo ? lo : blo, b = hi < bhi ? hi : bhi;
			for (u64 p = a; p < b; p += 4096)
				if (bmap_index[(p - blo) >> 12]) {
					__atomic_store_n(&bmap_dead, 1, __ATOMIC_RELEASE);
					hit = 1;
					break;
				}
		}
	}
	if (hit)
		jc2_clear();
	return hit;
}
/*
 * ページ pg の塊の、全部の入口と BL / BLR から戻る所を hlt にする (2026-12-25)。先に変換したファイルの中の直の分岐は、外せる形になっていないので、
 * 飛び先の側で止める。踏むと a64_jit_priv が S_miss へ渡し、今の中身を変換して走る。ビューは書き込みで写しになる形に変える (このプロセスだけ)。
 * ループ昇格の区間 (レジスタが入れ替わっている) の中の入口は、外からは飛んでこないので触らない
 */
static int dm_kill(const u8 *v, u32 npages, const u32 *index, u64 pg)
{
	if (pg >= npages || !index[pg])
		return 1; /* このページのコードは無い */
	const u64 coff = (u64)index[pg] << 6;
	const struct dmchunk *c = (const struct dmchunk *)(const void *)(v + coff);
	u8 *code = (u8 *)(uintptr_t)(v + coff + c->code_off);
	const u64 a = (u64)(uintptr_t)code & ~0xfffull, b = ((u64)(uintptr_t)code + c->code_size + 0xfff) & ~0xfffull;
	for (u64 p = a; p < b;) {
		MEMORY_BASIC_INFORMATION mi;
		if (!VirtualQuery((const void *)(uintptr_t)p, &mi, sizeof mi) || (mi.State != MEM_COMMIT && !a64_view_fault(p)))
			return 0;
		if (mi.State != MEM_COMMIT)
			continue; /* まだ写していなかった区画: 写したので、見直す */
		const u64 e0 = (u64)(uintptr_t)mi.BaseAddress + mi.RegionSize, e = e0 < b ? e0 : b;
		DWORD old;
		if (!(mi.Protect & (PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) && !VirtualProtect((void *)(uintptr_t)p, (SIZE_T)(e - p), PAGE_EXECUTE_WRITECOPY, &old))
			return 0;
		p = e;
	}
	dm_patched = 1;
	const u8 *q = (const u8 *)(c + 1);
	for (u32 k = 0; k < c->nblk; k++) {
		const struct dmblk *db = (const struct dmblk *)(const void *)q;
		const u8 *ent = dmblk_ent(db);
		const struct jpromo *pr = dmblk_promo(db);
		struct jmit mp = {(u8 *)(uintptr_t)dmblk_map(db), 0};
		u8 *host = code + db->host;
		for (u32 i = 0, off = 0; i < db->n; i++) {
			u32 form, in = 0;
			const u32 len = jmap_get(&mp, &form);
			for (u32 m = 0; m < dmblk_npromo(db); m++)
				in |= off >= pr[m].lo && off < pr[m].hi;
			if ((ent[i >> 3] >> (i & 7) & 1) && !in)
				__atomic_store_n(host + off, JLAND_DEAD, __ATOMIC_SEQ_CST);
			off += len;
			if (JMAP_ISCALL(form))
				__atomic_store_n(host + off - 1, JLAND_DEAD, __ATOMIC_SEQ_CST);
		}
		q += dmblk_size(db);
	}
	return 1;
}
/*
 * [lo, hi) のコードの中身が書き換わった。先に変換した物のうち、そのページだけを使わなくする。できない所は a64_dmap_inval (その物を丸ごと使わない)。
 * 1: どれかに当たった (飛び先の控えを消すこと)
 */
int a64_dmap_patch(u64 lo, u64 hi)
{
	static SRWLOCK lk = SRWLOCK_INIT;
	if (hi - lo > 64 * 4096)
		return a64_dmap_inval(lo, hi);
	int hit = 0;
	AcquireSRWLockExclusive(&lk);
	for (u64 p = lo; p < hi; p += 4096) {
		int ok = 1, mine = 0;
		if (dmap_on && dview && !region_gone && dsc_va && p >= dsc_va && (p - dsc_va) >> 12 < dmap_npages && dmap_index[(p - dsc_va) >> 12])
			mine = 1, ok &= dm_kill(dview, dmap_npages, dmap_index, (p - dsc_va) >> 12);
		if (bmap_on && bview && bin_va && p >= bin_va && (p - bin_va) >> 12 < bmap_npages && bmap_index[(p - bin_va) >> 12])
			mine = 1, ok &= dm_kill(bview, bmap_npages, bmap_index, (p - bin_va) >> 12);
		if (sim_st && p >= sim_va && p - sim_va < (u64)1 << 32) {
			(void)a64_dmap_find(p); /* 待ちなら、ここで開く */
			if (sim_st >= 2 && sim_v && (p - sim_va) >> 12 < sim_np && sim_index[(p - sim_va) >> 12])
				mine = 1, ok &= dm_kill(sim_v, sim_np, sim_index, (p - sim_va) >> 12);
		}
		for (int k = 0; k < img_hi; k++) {
			if (k == img_big_hi && k < IMG_BIG) {
				k = IMG_BIG - 1;
				continue;
			}
			struct img *g = &img[k];
			if (!g->va || p < g->va || p >= g->va + g->len)
				continue;
			if (!g->v && g->on)
				(void)a64_dmap_find(p); /* まだ走らせていない: 後から写すと直せないので、今写す */
			if (g->v && g->index[(p - g->va) >> 12])
				mine = 1, ok &= dm_kill(g->v, g->npages, g->index, (p - g->va) >> 12);
		}
		if (!mine)
			continue;
		hit = 1;
		if (dm_is_dead(p))
			continue;
		if (ok && dm_ndead < DM_DEAD_N) {
			dm_dead[dm_ndead] = p;
			__atomic_store_n(&dm_ndead, dm_ndead + 1, __ATOMIC_RELEASE);
		} else {
			(void)a64_dmap_inval(p, p + 4096);
		}
	}
	if (hit)
		jc2_clear();
	ReleaseSRWLockExclusive(&lk);
	return hit;
}
/* ページ base (このプロセスの番地) の塊。中身のハッシュが h のものだけ。jit_lock の中で */
static const struct chunk *dsc_chunk(u64 base, u64 h)
{
	if (!dview || dmap_on || base < dsc_va || (base - dsc_va) >> 12 >= DHEAD->npages)
		return NULL;
	u32 i;
	memcpy(&i, dview + DSC_INDEX + 4 * ((base - dsc_va) >> 12), 4);
	u64 off = (u64)i << 6;
	if (!i || off + CHUNK_HASH > dview_size)
		return NULL;
	const struct chunk *c = (const struct chunk *)(const void *)(dview + off);
	u64 key;
	memcpy(&key, c + 1, 8);
	if (c->magic != CHUNK_MAGIC || c->body != CHUNK_HASH || c->size < CHUNK_HASH || off + c->size > dview_size || (u64)c->code_off + c->code_size > c->size || key != h)
		return NULL;
	if (hash64(&c->nblk, c->size - offsetof(struct chunk, nblk)) != c->check)
		return NULL;
	return c;
}

/* 読み込みの内訳 (調べ。a64run.c が YDK_A64_STAT=1 の時に a64_aot_detail で出す): hash、塊を引く、写してつなぐ の rdtsc */
static u64 ld_hash, ld_find, ld_load, ld_n;
void a64_aot_detail(void *file)
{
	fprintf(file, "a64aot: 読み込み %llu ページ: hash %.2f ms、塊を引く %.2f ms、写してつなぐ %.2f ms (置き場 %.2f、写す %.2f、直す %.2f、表に入れる %.2f、つなぐ %.2f)\n", (unsigned long long)ld_n, (double)ld_hash / 3.9e6, (double)ld_find / 3.9e6, (double)ld_load / 3.9e6,
		(double)lc_room / 3.9e6, (double)lc_copy / 3.9e6, (double)lc_fix / 3.9e6, (double)lc_pub / 3.9e6, (double)lc_relink / 3.9e6);
	fprintf(file, "a64aot: 触って写したファイルの区画 %llu\n", (unsigned long long)lz_maps);
	/* 直に写せず、このプロセスで写したか変換したページが、どの番地にあるか (1 MB ごと。多い所から探す) */
	struct {
		u64 mb;
		u32 n, blk;
	} at[64] = {0};
	int na = 0;
	for (const struct jpage *p = jit_pages; p; p = p->all) {
		if (!p->first)
			continue;
		int k = 0;
		while (k < na && at[k].mb != p->base >> 20)
			k++;
		if (k == 64)
			continue;
		if (k == na)
			at[na++].mb = p->base >> 20;
		at[k].n++;
		at[k].blk += p->nblk;
	}
	fprintf(file, "a64aot: 写しの場所:");
	for (int k = 0; k < na; k++)
		fprintf(file, " %#llx:%u/%u", (unsigned long long)at[k].mb << 20, at[k].n, at[k].blk);
	fprintf(file, " (番地:ページ/ブロック)\n");
}
/*
 * find (jit.c) が pg->bytes に取ったばかりのページの写し (4 KB) を返す。帳簿の置き場 (jit_meta) は積むだけなので、いちばん上にある時だけ、
 * 負の長さで戻す (jit.o は作り直さない: 作り直すと取り置きのファイルが全部使えなくなる)。jit_lock の中で
 */
static void bytes_back(struct jpage *pg)
{
	if (pg->bytes && (u8 *)jit_meta(0) == pg->bytes + 4096)
		jit_meta((size_t)0 - 4096);
	pg->bytes = NULL;
}
int a64_aot_load(struct jpage *pg, const u8 *bytes)
{
	u64 t0 = __rdtsc(), h = hash64(bytes, 4096), th = __rdtsc();
	ld_hash += th - t0;
	ld_n++;
	/*
	 * direct map にあるページ: 足りないのは先に見つけられなかった入口だけ。a64.aot の塊 (direct map の無かった頃の、ページの全部の変換) は入れずに、
	 * その入口だけを変換する (2026-12-22。前は 1 プロセスに 8,000 ブロックを写していた)。中身の写しは持たず、ハッシュで比べる
	 */
	if (a64_dmap_active() && dmap_has_page(pg->base)) {
		bytes_back(pg);
		pg->khash = h;
		pg->dsc = 1;
		a64_jstat.aot_miss++;
		return 0;
	}
	/*
	 * 共有キャッシュの分が先 (ページを丸ごと変換してある)。そこから入れたページは a64.aot に書かない (pg->dsc): 中身はハッシュでしか確かめて
	 * いないので、ゲストの作った同じハッシュのページの写しと一緒に a64.aot に入れば、ほかのプロセスに渡ってしまう。実行中に足される入口は
	 * 少ない (cmpa.sh の 1 回で 13 個) ので、毎回変換し直す
	 */
	const struct chunk *c = dsc_chunk(pg->base, h);
	const int dsc = c != NULL;
	if (!c && view)
		c = chunk_of(bytes, h);
	u64 tf = __rdtsc();
	ld_find += tf - th;
	int r = 0;
	if (c) {
		if (!dsc) { /* 中身は塊が持っている (chunk_of が比べた)。写しを返して、ファイルのビューを指す */
			bytes_back(pg);
			pg->bytes = (u8 *)(uintptr_t)(c + 1);
		}
		r = load_chunk(pg, c);
	} else {
		a64_jstat.aot_miss++;
	}
	ld_load += __rdtsc() - tf;
	pg->dsc = (dsc && r > 0) || dmap_has_page(pg->base);
	a64_jstat.dsc_pages += dsc && r > 0;
	a64_jstat.aot_tsc += __rdtsc() - t0;
	return r;
}

/* --- よく使うページ --- */
volatile long a64_hot_state;
u64 a64_hot_lo, a64_hot_hi;
static u64 hot_va, region_va;
static u8 hot_uuid[16];
static LONG hot_at, hot_gen; /* 先に入れた枚数 (0 なら、このプロセスは数える係)、その時の hot->gen */

/* 候補の欄。make なら、無い時に作る */
static volatile LONG *cand_of(u64 rel, u64 hash, int make)
{
	u64 m = (rel ^ hash) * 0x9fb21c651e98df25ull;
	LONG tag = (LONG)((u32)(m >> 32) | 1);
	for (u32 k = 0, i = (u32)(m >> 16) & (HOT_CAND - 1); k < 16; k++, i = (i + 1) & (HOT_CAND - 1)) {
		LONG t = hot->cand[i].tag;
		if (!t && !make)
			return NULL;
		if (!t)
			t = InterlockedCompareExchange(&hot->cand[i].tag, tag, 0), t = t ? t : tag;
		if (t == tag)
			return &hot->cand[i].count;
	}
	return NULL;
}
static int by_count(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;
	return x < y ? 1 : x > y ? -1 : 0;
}
/* 使ったプロセスの多い順に。同じ数なら、先に一覧に入ったもの (起動で先に触るもの) から */
int a64_aot_preload(void)
{
	if (region_gone || !view || !hot || hot_at || a64_hot_state == 2)
		return 0;
	u64 va = hot->va, lo = ~0ull, hi = 0;
	LONG n = hot->n, gen = hot->gen;
	int got = 0;
	if (!va || (n <= 0 && !dmap_want))
		return 0;
	n = n > HOT_N ? HOT_N : n;
	memcpy(hot_uuid, hot->uuid, 16);
	/* 共有キャッシュの分のファイルも、一覧の覚えている番地と UUID で先に開く (本当に同じキャッシュかは、a64_hot_check が初めて使う時に見る) */
	if (dsc_dir[0])
		dsc_attach_uuid(va, hot_uuid);
	if (dmap_dsc_active()) {
		/* direct map はファイル全体が実行可能に写っているので、hot ページのコピーは不要 (初回だけ is_cache で UUID を確かめる) */
		hot_va = va;
		a64_hot_lo = va;
		a64_hot_hi = va + ((u64)dmap_npages << 12);
		InterlockedExchange(&a64_hot_state, 1);
		return 0;
	}
	if (n <= 0)
		return 0;
	u64 *key = malloc((size_t)n * sizeof *key);
	if (!key)
		return 0;
	AcquireSRWLockExclusive(&jit_lock);
	for (LONG i = 0; i < n; i++) {
		const volatile LONG *c = cand_of(hot->list[i].rel, hot->list[i].hash, 0);
		key[i] = (u64)(u32)(c ? *c : 0) << 32 | (u32)(HOT_N - 1 - i);
	}
	qsort(key, (size_t)n, sizeof *key, by_count);
	for (LONG k = 0; k < n && got < HOT_LOAD && (size_t)(jit_ptr - jit_stubs_end) < HOT_CODE; k++) {
		u32 i = HOT_N - 1 - (u32)key[k];
		u64 h = hot->list[i].hash, a = va + hot->list[i].rel;
		const struct chunk *c = h ? dsc_chunk(a, h) : NULL;
		if (!c && h)
			c = chunk_of(NULL, h);
		struct jpage *pg = c ? jit_page(a, 1) : NULL;
		if (!pg || pg->first)
			continue;
		pg->aot_tried = pg->hot = 1;
		/* dsc のファイルの塊は中身の写しを持たない: ハッシュだけ覚え、新しい入口が要る時に今の中身と比べる (a64_aot_same) */
		pg->bytes = c->body == CHUNK_PAGE ? (u8 *)(uintptr_t)(c + 1) : NULL;
		pg->khash = c->body == CHUNK_PAGE ? 0 : h;
		pg->dsc = c->body != CHUNK_PAGE;
		if (load_chunk(pg, c) <= 0)
			continue;
		a64_jstat.dsc_pages += pg->dsc;
		lo = a < lo ? a : lo;
		hi = a + 4096 > hi ? a + 4096 : hi;
		got++;
	}
	if (got) {
		hot_va = va;
		hot_at = got;
		hot_gen = gen;
		a64_hot_lo = lo;
		a64_hot_hi = hi;
		a64_jstat.hot_pages += (u64)got;
		InterlockedExchange(&a64_hot_state, 1);
	}
	ReleaseSRWLockExclusive(&jit_lock);
	free(key);
	return got;
}
/* 新しく作った ydkproc で。HOT_SAMPLE 個に 1 個は数える係にして、何も入れない */
void a64_aot_warm(void)
{
	if (dmap_want && dsc_dir[0])
		dmap_bin_warm();
	if (view && hot && (dmap_want || InterlockedIncrement(&hot->made) % HOT_SAMPLE))
		a64_aot_preload();
}
void a64_dmap_jc_save(const struct a64_jthr *j)
{
	if (!j || j->jc_decom || !jit_aux || !dmap_dsc_active() || !dview || !dsc_va || !dmap_npages)
		return;
	if (!saved_dsc_jc) {
		_Static_assert(A64_JC_N * sizeof *saved_dsc_jc <= (64u << 10), "saved_dsc_jc が JIT_AUX_SAVED_JC を超えた");
		saved_dsc_jc = VirtualAlloc(jit_aux + JIT_AUX_SAVED_JC, A64_JC_N * sizeof *saved_dsc_jc, MEM_COMMIT, PAGE_READWRITE);
		if (!saved_dsc_jc)
			return;
		saved_dsc_jc_ok = 0;
	}
	const u64 dlo = dsc_va, dhi = dsc_va + ((u64)dmap_npages << 12);
	if (!saved_dsc_jc_ok || saved_dsc_jc_va != dlo) {
		for (int k = 0; k < A64_JC_N; k++) {
			saved_dsc_jc[k].pc = 1;
			saved_dsc_jc[k].host = 0;
		}
		saved_dsc_jc_va = dlo;
		saved_dsc_jc_ok = 1;
	}
	for (int k = 0; k < A64_JC_N; k++) {
		const u64 pc = j->jc[k].pc, host = j->jc[k].host;
		if (pc >= dlo && pc < dhi && host >= dmap_code_lo && host < dmap_code_hi) {
			saved_dsc_jc[k].pc = pc;
			saved_dsc_jc[k].host = host;
		}
	}
}
void a64_dmap_jc_restore(struct a64_jthr *j)
{
	if (!j || !saved_dsc_jc || !saved_dsc_jc_ok || !dmap_dsc_active())
		return;
	if (a64_hot_state == 1)
		a64_hot_check();
	if (a64_hot_state != 2 || saved_dsc_jc_va != dsc_va)
		return;
	a64_jc_ensure(j);
	for (int k = 0; k < A64_JC_N; k++) {
		const u64 pc = saved_dsc_jc[k].pc;
		if (pc > 1 && j->jc[k].pc <= 1) {
			j->jc[k].host = saved_dsc_jc[k].host;
			__atomic_store_n(&j->jc[k].pc, pc, __ATOMIC_RELEASE);
		}
	}
	/* 復元し終えたらすぐ返す (走っているプロセスに 64 KB を残さない。予約は jit_aux の中に残る) */
	VirtualFree(saved_dsc_jc, A64_JC_N * sizeof *saved_dsc_jc, MEM_DECOMMIT);
	saved_dsc_jc = NULL;
	saved_dsc_jc_ok = 0;
}

int a64_aot_recycle(void)
{
	/* ファイルがビューより伸び、後ろに足せない: 新しい変換が見えないので、使い回さずに作り直す (64 MB ごと) */
	if (view && !view_resv && HEAD->used > view_size)
		return 0;
	if (dm_patched || dm_ndead) /* デバッガーなどがビューを書き換えた */
		return 0;
	int keep = !hot_at || (!hot_old && hot->va == hot_va && !memcmp(hot->uuid, hot_uuid, 16) && (u32)(hot->gen - hot_gen) < HOT_STALE);
	region_va = 0;
	region_gone = 0;
	a64_img_reset();
	sim_st = 0;
	jc2_clear();
	jc2_cnt = 0;
	if (dmap_on)
		__atomic_store_n(&dmap_dead, 0, __ATOMIC_RELEASE);
	if (bmap_on) {
		bin_va = 0;
		__atomic_store_n(&bmap_dead, 0, __ATOMIC_RELEASE);
		a64_jit_bbase_bin(0);
	}
	keep = a64_jit_rewind(keep);
	if (keep < 0)
		return 0;
	if (!keep)
		hot_at = 0;
	hot_old = 0;
	InterlockedExchange(&a64_hot_state, hot_at || dmap_on ? 1 : 0);
	a64_aot_preload();
	a64_jit_mark();
	return 1;
}
void a64_aot_trim(void)
{
	/* jc2 (512 KB) を解放: 再び熱くなれば JC2_AFTER 回で再確保される */
	struct jc2 *t = jc2;
	if (t) {
		InterlockedIncrement(&jc2_gen);
		__atomic_store_n(&jc2, NULL, __ATOMIC_SEQ_CST);
		VirtualFree(t, 0, MEM_RELEASE);
	}
	InterlockedExchange(&jc2_cnt, 0);
	/* saved_dsc_jc (64 KB) が残っていれば decommit */
	if (saved_dsc_jc) {
		VirtualFree(saved_dsc_jc, A64_JC_N * sizeof *saved_dsc_jc, MEM_DECOMMIT);
		saved_dsc_jc = NULL;
		saved_dsc_jc_ok = 0;
	}
	/* デバッガーがビューを書き換えていなければ、img ビューと遅延 2 MB ビューを外す (次に触れば再マップされる) */
	if (!dm_patched) {
		if (img) {
			AcquireSRWLockExclusive(&img_lock);
			for (int k = 0; k < img_hi; k++) {
				if (k == img_big_hi && k < IMG_BIG) {
					k = IMG_BIG - 1;
					continue;
				}
				if (img[k].v)
					img_unview(&img[k]);
			}
			ReleaseSRWLockExclusive(&img_lock);
		}
		lz_trim_all();
	}
}

static int is_cache(u64 va, const u8 *uuid)
{
	const u8 *g = (const u8 *)(uintptr_t)va;
	u8 h[0x68];
	memcpy(h, g, sizeof h); /* ゲストのメモリ (フォルトすれば XNU が置く) */
	return !memcmp(h, "dyld_v1  arm64e", 16) && !memcmp(h + 0x58, uuid, 16);
}
void a64_hot_check(void)
{
	if (region_gone) {
		InterlockedExchange(&a64_hot_state, 2);
		return;
	}
	if (!hot_va) {
		if (!dmap_on || !dsc_va)
			return;
		hot_va = dsc_va;
		memcpy(hot_uuid, dsc_uuid, 16);
	}
	if (is_cache(hot_va, hot_uuid)) {
		InterlockedCompareExchange(&a64_hot_state, 2, 1);
	} else if (InterlockedCompareExchange(&a64_hot_state, 0, 1) == 1) {
		if (dmap_on)
			__atomic_store_n(&dmap_dead, 1, __ATOMIC_RELEASE);
		a64_jit_inval(a64_hot_lo, a64_hot_hi - a64_hot_lo);
	}
}

/*
 * 前もって入れた共有キャッシュのページ (中身の写しが無く、ハッシュだけ覚えている) に新しい入口が要る時: 今の中身 page が同じか。
 * 写しは持たせない: dsc のファイルから入れたページは a64.aot に書かないので、要らない
 */
int a64_aot_same(struct jpage *pg, const u8 *page)
{
	return hash64(page, 4096) == pg->khash;
}
/* 置き場は決まっているが、共有キャッシュの場所をまだ聞いていないプロセス (fork の子など) で: 一覧の覚えている番地に同じキャッシュがあれば開く。錠の外で */
void a64_dsc_probe(u64 pc)
{
	u8 uuid[16];
	u64 va = hot ? hot->va : 0;
	if (region_gone || !va || pc - va >= REGION_LEN)
		return;
	memcpy(uuid, hot->uuid, 16);
	if (InterlockedCompareExchange(&a64_dsc_state, 0, 1) == 1 && is_cache(va, uuid))
		dsc_attach_uuid(va, uuid);
}

void a64_aot_region(u64 va)
{
	u8 h[0x68];
	if (!va || region_va == va || (!dsc_dir[0] && (!view || !hot)))
		return;
	memcpy(h, (const void *)(uintptr_t)va, sizeof h);
	if (memcmp(h, "dyld_v1  arm64e", 16))
		return;
	if (dsc_dir[0])
		if (dsc_attach_uuid(va, h + 0x58) && dmap_dsc_active())
			InterlockedExchange(&a64_hot_state, 2);
	if (!view || !hot)
		return;
	if (hot->va != va || memcmp(hot->uuid, h + 0x58, 16)) { /* 初めてか、キャッシュが替わった: 数え直す */
		OVERLAPPED lk = {.Offset = 0xfffffff0u, .OffsetHigh = 0x7fffffffu};
		if (!LockFileEx(fh, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &lk))
			return;
		if (hot->va != va || memcmp(hot->uuid, h + 0x58, 16)) {
			hot->va = 0;
			hot->n = hot->gen = 0;
			memset((void *)(uintptr_t)hot->list, 0, sizeof hot->list);
			memset((void *)(uintptr_t)hot->cand, 0, sizeof hot->cand);
			memcpy(hot->uuid, h + 0x58, 16);
			__atomic_store_n(&hot->va, va, __ATOMIC_RELEASE);
		}
		UnlockFileEx(fh, 0, 1, 0, &lk);
	}
	region_va = va;
}

static void bump(u64 rel, u64 hash)
{
	volatile LONG *c = cand_of(rel, hash, 1);
	if (!c || InterlockedIncrement(c) != HOT_MIN)
		return;
	LONG at = hot->n < HOT_N ? InterlockedIncrement(&hot->n) - 1 : HOT_N;
	if (at < HOT_N) {
		hot->list[at].rel = rel;
		__atomic_store_n(&hot->list[at].hash, hash, __ATOMIC_RELEASE);
	}
}
/* 先に触ったページから数える (jit_pages は新しいものが頭)。前もって入れたプロセスでは数えない */
void a64_aot_count(void)
{
	if (!region_va || hot->va != region_va || hot_at)
		return;
	AcquireSRWLockExclusive(&jit_lock);
	size_t n = 0, k = 0;
#define COUNTED(p) ((p)->first && !(p)->hot && (p)->bytes && (p)->base - region_va < REGION_LEN)
	for (const struct jpage *p = jit_pages; p; p = p->all)
		n += COUNTED(p);
	struct jpage **v = n ? VirtualAlloc(NULL, n * sizeof *v, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) : NULL;
	for (struct jpage *p = jit_pages; v && p; p = p->all)
		if (COUNTED(p))
			v[k++] = p;
#undef COUNTED
	if (k)
		InterlockedIncrement(&hot->gen);
	while (k) {
		struct jpage *p = v[--k];
		p->hot = 1;
		bump(p->base - region_va, hash64(p->bytes, 4096));
	}
	if (v)
		VirtualFree(v, 0, MEM_RELEASE);
	ReleaseSRWLockExclusive(&jit_lock);
}
static int wr(u64 off, const void *p, u32 n)
{
	OVERLAPPED o = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32)};
	DWORD k = 0;
	return WriteFile(fh, p, n, &k, &o) && k == n;
}
/*
 * ファイルを need まで使えるように伸ばす (疎なファイルにしておくと、ビューで読む時のフォルトが 1 回 約 50 µs になった)。先に開いたプロセスの
 * ビューは前の大きさのままで、その後ろに書かれたものは使わない
 */
static int grow(u64 need)
{
	LARGE_INTEGER z, e;
	if (!GetFileSizeEx(fh, &z))
		return 0;
	if ((u64)z.QuadPart >= need)
		return 1;
	e.QuadPart = (LONGLONG)((need + GROW - 1) / GROW * GROW);
	return SetFilePointerEx(fh, e, NULL, FILE_BEGIN) && SetEndOfFile(fh);
}
/* 入口の集まり (ページの中の命令ごとに 1 ビット) */
struct ents {
	u64 b[16];
};
static int ent_test(const struct ents *e, u32 i)
{
	return e->b[i >> 6 & 15] >> (i & 63) & 1;
}
/* 入口のビットの並び eb (n 命令。ページの中の idx 番目の命令から) を e に足す */
static void ents_add(struct ents *e, const u8 *eb, u32 n, u32 idx)
{
	for (u32 k = 0; k < n; k++)
		if (eb[k >> 3] >> (k & 7) & 1) {
			u32 i = idx + k;
			e->b[i >> 6 & 15] |= 1ull << (i & 63);
		}
}
static int cblk_new(const struct cblk *cb, const struct ents *e) /* e に無い入口があるか */
{
	const u8 *eb = cblk_ent(cb);
	for (u32 k = 0; k < cb->n; k++)
		if ((eb[k >> 3] >> (k & 7) & 1) && !ent_test(e, cblk_idx(cb) + k))
			return 1;
	return 0;
}
static void page_ents(const struct jpage *pg, struct ents *e)
{
	memset(e, 0, sizeof *e);
	for (const struct jblk *b = pg->first; b; b = b->page_next)
		if (!b->dead)
			ents_add(e, b->ent, b->n, (u32)(b->pc - pg->base) / 4);
}
/*
 * b のつなぐ所のうち BL の call の分。ファイルの link には書かない: 場所は map から分かり (JMAP_CALL の命令のコードの終わりの 6 バイトが「call rel32、pop」)、
 * 行き先は、コードの rel32 の所に入れる (ページの頭からの差を命令の数で。code が NULL なら確かめるだけ)。読む側 (load_chunk) が同じ順で帳簿に戻せなければ 0
 */
static int call_pack(const struct jblk *b, u64 base, u8 *code)
{
	u32 ic = b->nstub, end = 0;
	struct jmit mp = {b->map, 0};
	for (u32 k = 0; k < b->n; k++) {
		u32 form;
		end += jmap_get(&mp, &form);
		if (form != JMAP_CALL)
			continue;
		if (ic >= b->nlink)
			return 0;
		const struct jlink *l = &b->link[ic++];
		const i64 t = (i64)(l->target - base);
		if (end < 6 || end > b->size || l->site != end - 5 || !jlink_is_call(b->host, l->site) || l->stub || (t & 3) || t >= ((i64)1 << 30) || t < -((i64)1 << 30))
			return 0;
		if (code) {
			const i32 w = (i32)(t / 4);
			memcpy(code + l->site, &w, 4);
		}
	}
	return ic == b->nlink;
}
/* b のつなぐ所のうち口のある分 (jmp / jcc) を、ファイルの並び (aot_file.h) にして out に書く (1 つ 8 バイトまで)。バイトの数。書けなければ -1 */
static int link_pack(const struct jblk *b, u64 base, u8 *out)
{
	i64 dict[LINK_DICT];
	u32 nd = 0, prev = 0;
	u8 tmp[16];
	u8 *q = out;
	int total = 0;
	for (u32 m = 0; m < b->nstub; m++) {
		const struct jlink *l = &b->link[m];
		const i64 t = (i64)(l->target - base);
		/* 読む側の決まり (load_chunk): 口は link の順にコードの終わりに並ぶ。site は小さい順 */
		if (l->site < 1 || l->site + 4 > b->size || jlink_is_call(b->host, l->site) || l->stub != b->size - JSTUB * (b->nstub - m) || (m && l->site <= prev) || (t & 3) ||
		    t >= ((i64)1 << 30) || t < -((i64)1 << 30))
			return -1;
		u8 *p = out ? q : tmp;
		u8 *e = uv_put(p, l->site - prev);
		prev = l->site;
		u32 d = 0;
		while (d < nd && dict[d] != t)
			d++;
		if (d < nd) {
			e = uv_put(e, d << 1 | 1);
		} else {
			const i32 w = (i32)(t / 4);
			e = uv_put(e, (((u32)w << 1) ^ (u32)(w >> 31)) << 1);
			if (nd < LINK_DICT)
				dict[nd++] = t;
		}
		total += (int)(e - p);
		if (out)
			q = e;
	}
	return total;
}
/* ページの入口が、ファイルの塊に全部あるか */
static int covered(const struct ents *e, const struct chunk *c)
{
	struct ents f = {0};
	const u8 *p = (const u8 *)c + c->body;
	for (u32 k = 0; k < c->nblk; k++, p += cblk_size((const struct cblk *)(const void *)p)) {
		const struct cblk *cb = (const struct cblk *)(const void *)p;
		ents_add(&f, cblk_ent(cb), cb->n, cblk_idx(cb));
	}
	for (int k = 0; k < 16; k++)
		if (e->b[k] & ~f.b[k])
			return 0;
	return 1;
}
/*
 * ページのブロックを全部 1 つの塊に。大きさを返す (入らなければ 0)。old はファイルにある今の塊で、こちらに無い入口のブロックは写して残す:
 * 置き換えると、ほかのプログラムの使うブロックが消え、互いに変換し直しては書き足し合った (2026-12-17)
 */
static u32 pack(const struct jpage *pg, const struct ents *mine, const struct chunk *old, u8 *buf, u32 cap, const void *key, u32 keylen)
{
	struct chunk *c = (struct chunk *)(void *)buf;
	const u32 body = (u32)sizeof *c + keylen; /* 見出しの後ろに鍵 (元のページの中身か、そのハッシュ) */
	size_t meta = body, code = 0;
	u32 n = 0;
	const u8 *op = old ? (const u8 *)old + old->body : NULL;
	for (u32 k = 0; old && k < old->nblk; k++, op += cblk_size((const struct cblk *)(const void *)op)) {
		const struct cblk *cb = (const struct cblk *)(const void *)op;
		if (cblk_new(cb, mine))
			meta += cblk_size(cb), code += 64 + cb->size, n++;
	}
	for (const struct jblk *b = pg->first; b; b = b->page_next) {
		if (b->dead)
			continue;
		if (b->size >= JBLK_MAX || b->nlink > 4096)
			return 0; /* 帳簿の欄に入らない (作る所で JBLK_MAX を超えないようにしてあるので、無いはず) */
		const int lb = link_pack(b, pg->base, NULL);
		if (lb < 0 || lb > 0xffff || !call_pack(b, pg->base, NULL))
			return 0;
		struct cblk h = {.idx = (u16)(b->npromo << 10), .n = b->n, .nmap = b->nmap, .nrel = b->nrel, .nlinkb = (u16)lb};
		meta += cblk_size(&h);
		code += 64 + b->size;
		n++;
	}
	if (!n || meta + code + 128 > cap)
		return 0;
	memset(buf, 0, meta);
	u32 code_off = (u32)((meta + 63) & ~(size_t)63), at = 0;
	memcpy(c + 1, key, keylen);
	u8 *p = buf + body, *co = buf + code_off;
	for (const struct jblk *b = pg->first; b; b = b->page_next) {
		if (b->dead)
			continue;
		/* 64 バイトの中での位置を変えない (つなぎ替える所が境目をまたがないように) */
		u32 want = (u32)((uintptr_t)b->host & 63), h = (at & ~63u) + want;
		if (h < at)
			h += 64;
		memset(co + at, 0xcc, h - at);
		jit_pristine(b, co + h);
		call_pack(b, pg->base, co + h);
		struct cblk *cb = (struct cblk *)(void *)p;
		*cb = (struct cblk){.host = h, .idx = (u16)(((b->pc - pg->base) / 4) | ((u32)b->npromo << 10)), .size = (u16)b->size, .nrel = b->nrel, .n = b->n, .nlink = b->nlink,
				    .nent = b->nent, .nmap = b->nmap};
		u8 *q = (u8 *)(cb + 1);
		memcpy(q, b->map, b->nmap);
		q += b->nmap;
		memcpy(q, b->ent, (b->n + 7u) / 8);
		q += (b->n + 7u) / 8;
		memcpy(q, b->rel, b->nrel);
		q += b->nrel;
		cb->nlinkb = (u16)link_pack(b, pg->base, q); /* 揃えの残りは、頭の memset で 0 */
		if (b->npromo)
			memcpy((u8 *)cb + cblk_promo_off(cb), b->promo, b->npromo * sizeof(struct jpromo));
		/* コードの中の、置く番地で直した所を、ファイルの形に戻す */
		u32 off = 0;
		for (const u8 *r = b->rel, *const re = r + b->nrel; r < re;) {
			u8 *x;
			if (jrel_get(&r, &off)) {
				u64 v;
				x = co + h + off;
				memcpy(&v, x, 8);
				v -= pg->base;
				memcpy(x, &v, 8);
			} else {
				rel_s(co + h + off, b->host + off, 0);
			}
		}
		for (u32 m = 0; m < b->nlink; m++)
			if (b->link[m].stub) /* call の link に口は無い (site には call_pack が行き先を入れた) */
				rel_s(co + h + b->link[m].stub + 1, b->host + b->link[m].stub + 1, 0);
		p += cblk_size(cb);
		at = h + b->size;
	}
	op = old ? (const u8 *)old + old->body : NULL;
	for (u32 k = 0; old && k < old->nblk; k++, op += cblk_size((const struct cblk *)(const void *)op)) {
		const struct cblk *o = (const struct cblk *)(const void *)op;
		if (!cblk_new(o, mine))
			continue;
		u32 h = (at & ~63u) + (o->host & 63); /* ファイルの中の形は、置く番地によらない */
		if (h < at)
			h += 64;
		memset(co + at, 0xcc, h - at);
		memcpy(co + h, (const u8 *)old + old->code_off + o->host, o->size);
		memcpy(p, o, cblk_size(o));
		((struct cblk *)(void *)p)->host = h;
		p += cblk_size(o);
		at = h + o->size;
	}
	u32 size = (code_off + at + 15) & ~15u;
	memset(co + at, 0, size - code_off - at);
	c->magic = CHUNK_MAGIC;
	c->size = size;
	c->nblk = n;
	c->body = body;
	c->code_off = code_off;
	c->code_size = at;
	c->check = hash64(&c->nblk, size - offsetof(struct chunk, nblk));
	return size;
}

/*
 * ほかのプロセスが書いていたら、待たずにやめる (新しい分は次の時に)。書いている間、このプロセスは止める頼みに答えられず、終わることもできない:
 * 空のファイルから始めた時に、ARM のアプリが全部ここで並んで、macOS が終了できなくなった (2026-12-17)。同じ訳で、1 回に書く量も max まで
 */
int a64_aot_save(u64 max)
{
	enum { CAP = CHUNK_MAX };
	if (!view || jit_bemit) /* 基点からの形のコードは、中身が鍵の a64.aot には書けない (jit.h の a64_jit_bbase) */
		return 0;
	u64 t0 = __rdtsc();
	u32 fresh = 0;
	AcquireSRWLockShared(&jit_lock);
#define SAVED(p) ((p)->bytes && (p)->fresh && !(p)->dsc && !dmap_has_page((p)->base))
	for (const struct jpage *p = jit_pages; p; p = p->all)
		fresh += SAVED(p) ? p->fresh : 0;
	ReleaseSRWLockShared(&jit_lock);
	if (!fresh || (fresh < 64 && fresh * 20 < a64_jstat.blocks)) /* 走るたびに少しだけ違う分のために、毎回は書かない */
		return 0;
	u8 *buf = VirtualAlloc(NULL, CAP, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!buf)
		return 0;
	OVERLAPPED lk = {.Offset = 0xfffffff0u, .OffsetHigh = 0x7fffffffu};
	int n = 0;
	if (LockFileEx(fh, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &lk)) {
		AcquireSRWLockExclusive(&jit_lock);
		u64 used = HEAD->used, at = used;
		u32 fill = 0; /* buf にためて、まとめて書く */
		struct {
			i64 slot;
			u64 hash, off;
			struct jpage *pg;
		} pend[512];
		int np = 0;
		struct jpage *p = jit_pages;
		for (;;) {
			u32 sz = 0;
			u64 h = 0;
			if (at - used >= max)
				p = NULL; /* ここまで。ためた分を書いて終わる */
			if (p && SAVED(p) && np < 512) {
				struct ents e;
				h = hash64(p->bytes, 4096);
				const struct chunk *old = chunk_of(p->bytes, h);
				page_ents(p, &e);
				if (old && covered(&e, old)) { /* ほかのプロセスが、もう書いている */
					p->fresh = 0;
					hot_old |= p->hot && hot_at;
					p = p->all;
					continue;
				}
				sz = pack(p, &e, old, buf + fill, CAP - fill, p->bytes, 4096);
			}
			int flush = !p || np == 512 || (SAVED(p) && !sz && fill);
			if (flush && np) {
				if (!wr(at - fill, buf, fill))
					break;
				/* 中身を書き終えてから、表を指し替える */
				for (int k = 0; k < np; k++) {
					u64 h[2] = {pend[k].hash, pend[k].off};
					if (!wr(4096 + (u64)pend[k].slot * sizeof(struct slot) + 8, &h[1], 8) || !wr(4096 + (u64)pend[k].slot * sizeof(struct slot), &h[0], 8))
						break;
					pend[k].pg->fresh = 0;
					hot_old |= pend[k].pg->hot && hot_at;
					n++;
				}
				wr(offsetof(struct head, used), &at, 8);
				np = 0;
				fill = 0;
				continue;
			}
			if (!p)
				break;
			if (sz) {
				sz = (sz + 63) & ~63u;
				i64 s = slot_of(h);
				/* 同じ桶に、まだ書いていない新しい欄がぶつかるものは次の時に */
				for (int k = 0; k < np && s >= 0; k++)
					if (pend[k].slot == s)
						s = -1;
				if (s >= 0 && at + sz <= HEAD->limit && grow(at + sz)) {
					pend[np].slot = s;
					pend[np].hash = h;
					pend[np].off = at;
					pend[np++].pg = p;
					at += sz;
					fill += sz;
				}
			}
			p = p->all;
		}
		ReleaseSRWLockExclusive(&jit_lock);
		UnlockFileEx(fh, 0, 1, 0, &lk);
	}
#undef SAVED
	VirtualFree(buf, 0, MEM_RELEASE);
	a64_jstat.aot_saved += (u64)n;
	a64_jstat.aot_tsc += __rdtsc() - t0;
	return n;
}

int a64_aot_open(const char *path, uint64_t limit)
{
	if (view || !jit_base)
		return view != NULL;
	if (!limit)
		limit = (u64)2 << 30;
	fh = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (fh == INVALID_HANDLE_VALUE)
		return 0;
	struct head h = {0};
	DWORD k = 0;
	const u64 stamp = jit_stamp();
	OVERLAPPED o = {0};
	int good = ReadFile(fh, &h, sizeof h, &k, &o) && k == sizeof h && h.magic == AOT_MAGIC && h.stamp == stamp && h.feat == (u32)jit_feat && h.slots == SLOTS;
	if (!good) { /* 新しいか、変換器が変わった: 空から (ほかのプロセスが使っている間は大きさを縮められないので、表だけを消す) */
		OVERLAPPED lk = {.Offset = 0xfffffff0u, .OffsetHigh = 0x7fffffffu}, o2 = {0};
		if (!LockFileEx(fh, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &lk))
			goto bad;
		good = ReadFile(fh, &h, sizeof h, &k, &o2) && k == sizeof h && h.magic == AOT_MAGIC && h.stamp == stamp && h.feat == (u32)jit_feat && h.slots == SLOTS;
		if (!good) {
			LARGE_INTEGER z = {.QuadPart = 0};
			SetFilePointerEx(fh, z, NULL, FILE_BEGIN);
			if (!SetEndOfFile(fh)) { /* 空にすれば、伸ばした所は 0 */
				static const u8 zero[65536];
				for (u64 at = 0; at < DATA_OFF; at += sizeof zero)
					wr(at, zero, sizeof zero);
			}
			h = (struct head){.magic = AOT_MAGIC, .stamp = stamp, .limit = limit, .used = (DATA_OFF + 0xffff) & ~(u64)0xffff, .feat = (u32)jit_feat, .slots = SLOTS};
			good = grow(h.used) && wr(0, &h, sizeof h);
		}
		UnlockFileEx(fh, 0, 1, 0, &lk);
		if (!good)
			goto bad;
	}
	HANDLE m = CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL);
	if (!m)
		goto bad;
	/* ゲストの番地とぶつからないように、コードの置き場の後ろに。伸びた時に続きを置けるよう、上限まで番地を押さえておく (view_grow) */
	u8 *want = jit_base + ((size_t)4 << 30);
	HMODULE kb = GetModuleHandleA("kernelbase.dll");
	va2_t va2 = (va2_t)(void *)GetProcAddress(kb, "VirtualAlloc2");
	mv3_t mv3 = (mv3_t)(void *)GetProcAddress(kb, "MapViewOfFile3");
	LARGE_INTEGER fz;
	int lazy = 0;
	if (GetFileSizeEx(fh, &fz) && fz.QuadPart > 0 && (u64)fz.QuadPart < VIEW_MAX && !(fz.QuadPart & 0xffff) &&
	    lz_open(LZ_AOT, m, (u64)fz.QuadPart, VIEW_MAX, want, PAGE_READONLY)) {
		view = want;
		view_resv = VIEW_MAX;
		view_size = (u64)fz.QuadPart;
		lazy = 1;
	}
	if (!lazy && va2 && mv3 && GetFileSizeEx(fh, &fz) && fz.QuadPart > 0 && (u64)fz.QuadPart < VIEW_MAX && !(fz.QuadPart & 0xffff) &&
	    va2(NULL, want, VIEW_MAX, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0) == want) {
		if (VirtualFree(want, (size_t)fz.QuadPart, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
		    mv3(m, GetCurrentProcess(), want, 0, (size_t)fz.QuadPart, MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, NULL, 0) == want) {
			view = want;
			view_resv = VIEW_MAX;
		}
	}
	if (!view)
		view = MapViewOfFileEx(m, FILE_MAP_READ, 0, 0, 0, want);
	if (!view)
		view = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
	if (!lazy)
		CloseHandle(m);
	if (!view)
		goto bad;
	LARGE_INTEGER sz;
	if (!lazy) {
		view_size = GetFileSizeEx(fh, &sz) ? (u64)sz.QuadPart : 0;
		MEMORY_BASIC_INFORMATION mi; /* 伸ばしている最中なら、ビューの方が小さいことがある */
		if (VirtualQuery(view, &mi, sizeof mi) && mi.RegionSize < view_size)
			view_size = mi.RegionSize;
	}
	HANDLE w = CreateFileMappingA(fh, NULL, PAGE_READWRITE, 0, 0, NULL);
	if (w) {
		hot = MapViewOfFileEx(w, FILE_MAP_READ | FILE_MAP_WRITE, 0, (DWORD)HOT_OFF, sizeof *hot, jit_base + ((size_t)7 << 30));
		CloseHandle(w);
	}
	if (view_size < DATA_OFF) {
		if (!lz_drop(view))
			UnmapViewOfFile(view);
		view = NULL;
		goto bad;
	}
	return 1;
bad:
	CloseHandle(fh);
	fh = INVALID_HANDLE_VALUE;
	return 0;
}

/* --- 共有キャッシュの分のファイルを作る (先に変換する道具だけ。aottool.c の build-dsc) --- */
static HANDLE dout = INVALID_HANDLE_VALUE;
static struct dhead dhd;
static u32 *dindex;
static u64 dsc_wr_err;

/* path に、頭が base (slide の前) で npages ページの共有キャッシュ (uuid) の分を新しく作る。1: 作れた */
int a64_dsc_create(const char *path, const u8 *uuid, u64 base, u32 npages)
{
	if (dout != INVALID_HANDLE_VALUE || !jit_base)
		return 0;
	dindex = VirtualAlloc(NULL, 4ull * npages + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	dout = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (!dindex || dout == INVALID_HANDLE_VALUE)
		return 0;
	dhd = (struct dhead){.magic = 0, .stamp = jit_stamp(), .feat = (u32)jit_feat, .npages = npages, .base = base, .used = dsc_data(npages)};
	memcpy(dhd.uuid, uuid, 16);
	dsc_wr_err = 0;
	dsc_writing = 1;
	a64_jit_bbase(base, 1); /* この後に変換するコードは、基点 (キャッシュの頭) からの形で (このファイルにだけ書く) */
	return 1;
}
static int dwr(u64 off, const void *p, u32 n)
{
	OVERLAPPED o = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32)};
	DWORD k = 0;
	return WriteFile(dout, p, n, &k, &o) && k == n;
}
/* 今あるページの変換を全部書く (この後 a64_jit_reset で消してよい)。書いたページの数 */
int a64_dsc_save(void)
{
	enum { CAP = CHUNK_MAX };
	if (dout == INVALID_HANDLE_VALUE)
		return 0;
	u8 *buf = VirtualAlloc(NULL, CAP, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!buf)
		return 0;
	int n = 0;
	u32 fill = 0;
	AcquireSRWLockExclusive(&jit_lock);
	for (struct jpage *p = jit_pages;; p = p->all) {
		u32 sz = 0;
		u64 i = p ? (p->base - dhd.base) >> 12 : 0;
		if (p && p->bytes && p->first && p->base >= dhd.base && i < dhd.npages && !dindex[i]) {
			struct ents e;
			u64 h = hash64(p->bytes, 4096);
			page_ents(p, &e);
			sz = pack(p, &e, NULL, buf + fill, CAP - fill, &h, 8);
			if (!sz && fill) { /* 入れ物がいっぱい: 書いてから、もう一度 */
				dsc_wr_err += !dwr(dhd.used, buf, fill);
				dhd.used += fill;
				fill = 0;
				sz = pack(p, &e, NULL, buf, CAP, &h, 8);
			}
		}
		if (sz) {
			u32 al = (sz + 63) & ~63u;
			memset(buf + fill + sz, 0, al - sz);
			dindex[i] = (u32)((dhd.used + fill) >> 6);
			fill += al;
			p->fresh = 0;
			n++;
		}
		if (!p)
			break;
	}
	ReleaseSRWLockExclusive(&jit_lock);
	if (fill) {
		dsc_wr_err += !dwr(dhd.used, buf, fill);
		dhd.used += fill;
	}
	VirtualFree(buf, 0, MEM_RELEASE);
	a64_jstat.aot_saved += (u64)n;
	return n;
}
/* 表と見出しを書いて閉じる。見出しの magic は最後に入れる (途中で止まったファイルは使われない)。1: 書けた */
int a64_dsc_finish(void)
{
	if (dout == INVALID_HANDLE_VALUE)
		return 0;
	int ok = !dsc_wr_err;
	for (u64 at = 0; ok && at < 4ull * dhd.npages; at += 1 << 20) {
		u64 left = 4ull * dhd.npages - at;
		ok = dwr(DSC_INDEX + at, (const u8 *)dindex + at, (u32)(left < (1 << 20) ? left : (1 << 20)));
	}
	dhd.magic = DSC_MAGIC;
	ok = ok && dwr(0, &dhd, sizeof dhd) && FlushFileBuffers(dout);
	CloseHandle(dout);
	dout = INVALID_HANDLE_VALUE;
	VirtualFree(dindex, 0, MEM_RELEASE);
	dindex = NULL;
	dsc_writing = 0;
	return ok;
}

/* --- direct map 用の共有キャッシュのファイルを作る (aottool.c の build-dmap、試験) --- */
static HANDLE dmout = INVALID_HANDLE_VALUE, dmfixh = INVALID_HANDLE_VALUE;
static char dmfix_path[1080];
static struct dmhead dmhd;
static u32 *dmindex;
static struct dmrev *dmrevs;
static u32 dmrev_n, dmrev_cap;
static u64 dm_island, dm_wr_err, dm_nfix;
struct dmfix {
	u64 site_off;
	u32 target_word, pad;
};
#define DMFIX_CAP (1u << 18) /* 4 MB 分 (262,144 件 × 16 B) */
static struct dmfix *dmfix_buf;
static u32 dmfix_fill;

static int dmwr(u64 off, const void *p, u32 n)
{
	OVERLAPPED o = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32)};
	DWORD k = 0;
	return WriteFile(dmout, p, n, &k, &o) && k == n;
}
static void dmfix_flush(void)
{
	if (!dmfix_fill)
		return;
	DWORD k = 0, want = dmfix_fill * (u32)sizeof *dmfix_buf;
	if (!WriteFile(dmfixh, dmfix_buf, want, &k, NULL) || k != want)
		dm_wr_err++;
	dm_nfix += dmfix_fill;
	dmfix_fill = 0;
}
static int dm_emit_island(void)
{
	u8 isl[JIT_ISLAND_SIZE];
	jit_island_emit(isl);
	dm_island = dmhd.used;
	if (!dmwr(dmhd.used, isl, sizeof isl)) {
		dm_wr_err++;
		return 0;
	}
	dmhd.used += sizeof isl;
	return 1;
}
static int cmp_jpage(const void *a, const void *b)
{
	const struct jpage *x = *(const struct jpage *const *)a, *y = *(const struct jpage *const *)b;
	return x->base < y->base ? -1 : x->base > y->base;
}
static int cmp_jblk(const void *a, const void *b)
{
	const struct jblk *x = *(const struct jblk *const *)a, *y = *(const struct jblk *const *)b;
	return x->pc < y->pc ? -1 : x->pc > y->pc;
}
static int dmap_create_ex(const char *path, const u8 *uuid, u64 base, u32 npages, u32 kind, u64 entry_off, u64 entry_sig)
{
	if (dmout != INVALID_HANDLE_VALUE || !jit_base)
		return 0;
	dmindex = VirtualAlloc(NULL, 4ull * npages + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	dmfix_buf = VirtualAlloc(NULL, (size_t)DMFIX_CAP * sizeof *dmfix_buf, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	dmout = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	snprintf(dmfix_path, sizeof dmfix_path, "%s.fix.tmp", path);
	dmfixh = CreateFileA(dmfix_path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (!dmindex || !dmfix_buf || dmout == INVALID_HANDLE_VALUE || dmfixh == INVALID_HANDLE_VALUE) {
		if (dmout != INVALID_HANDLE_VALUE) CloseHandle(dmout), dmout = INVALID_HANDLE_VALUE;
		if (dmfixh != INVALID_HANDLE_VALUE) CloseHandle(dmfixh), dmfixh = INVALID_HANDLE_VALUE, DeleteFileA(dmfix_path);
		if (dmindex) VirtualFree(dmindex, 0, MEM_RELEASE), dmindex = NULL;
		if (dmfix_buf) VirtualFree(dmfix_buf, 0, MEM_RELEASE), dmfix_buf = NULL;
		return 0;
	}
	const u64 start = dsc_data(npages);
	dmhd = (struct dmhead){.magic = 0, .stamp = jit_stamp(), .feat = (u32)jit_feat, .npages = npages, .base = base, .used = start, .kind = kind, .code_lo = start, .entry_off = entry_off, .entry_sig = entry_sig};
	memcpy(dmhd.uuid, uuid, 16);
	dmrev_n = dmrev_cap = 0;
	dmrevs = NULL;
	dm_wr_err = dm_nfix = 0;
	dmfix_fill = 0;
	if (!dm_emit_island())
		return 0;
	dsc_writing = 1;
	jit_dmap = kind ? (int)kind : 1;
	a64_jit_bbase(base, 1);
	return 1;
}
int a64_dmap_create(const char *path, const u8 *uuid, u64 base, u32 npages)
{
	return dmap_create_ex(path, uuid, base, npages, 0, 0, 0);
}
int a64_dmap_create_bin(const char *path, const u8 *uuid, u64 base, u32 npages, u64 entry_off, u64 entry_sig)
{
	return dmap_create_ex(path, uuid, base, npages, 2, entry_off, entry_sig);
}
int a64_dmap_same(const char *path, const u8 *uuid, u64 hash)
{
	struct dmhead d;
	FILE *f = fopen(path, "rb");
	const int ok = f && fread(&d, sizeof d, 1, f) == 1 && d.magic == DMAP_MAGIC && d.kind == 3 && d.stamp == jit_stamp() && d.feat == (u32)jit_feat && !memcmp(d.uuid, uuid, 16) && d.entry_sig == hash;
	if (f)
		fclose(f);
	return ok;
}
/* いつも base に置く共有キャッシュの分 (kind 4。iOS シミュレーター) */
int a64_dmap_create_fixed(const char *path, const u8 *uuid, u64 base, u32 npages)
{
	return dmap_create_ex(path, uuid, base, npages, 4, 0, 0);
}
/* ふつうのプログラムの分 (kind 3)。hdr_len、hash: 見出しの長さとハッシュ (a64_img_note が見る) */
/* kind 3 の 1 つの大きさの上限は、席の大きさ (2 GB) から */
int a64_dmap_create_img(const char *path, const u8 *uuid, u64 base, u32 npages, u64 hdr_len, u64 hash)
{
	return dmap_create_ex(path, uuid, base, npages, 3, hdr_len, hash);
}
int a64_dmap_save(void)
{
	enum { CAP = CHUNK_MAX };
	if (dmout == INVALID_HANDLE_VALUE)
		return 0;
	u8 *buf = VirtualAlloc(NULL, CAP, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!buf)
		return 0;
	AcquireSRWLockExclusive(&jit_lock);
	size_t np = 0, cap_p = 0;
	for (struct jpage *p = jit_pages; p; p = p->all) {
		u64 i = (p->base - dmhd.base) >> 12;
		if (p->first && p->base >= dmhd.base && i < dmhd.npages && !dmindex[i])
			np++;
	}
	struct jpage **plist = np ? malloc(np * sizeof *plist) : NULL;
	if (plist) {
		for (struct jpage *p = jit_pages; p; p = p->all) {
			u64 i = (p->base - dmhd.base) >> 12;
			if (p->first && p->base >= dmhd.base && i < dmhd.npages && !dmindex[i])
				plist[cap_p++] = p;
		}
		qsort(plist, cap_p, sizeof *plist, cmp_jpage);
	}
	int saved = 0;
	u32 fill = 0;
	for (size_t pi = 0; pi < cap_p; pi++) {
		struct jpage *pg = plist[pi];
		u32 pg_idx = (u32)((pg->base - dmhd.base) >> 12);
		/* 512 MB 超える前に新しい island を置く (全命令が常に最寄り island から ±512 MB 以内) */
		if ((dmhd.used + fill) - dm_island >= (512ull << 20)) {
			if (fill) {
				dm_wr_err += !dmwr(dmhd.used, buf, fill);
				dmhd.used += fill;
				fill = 0;
			}
			dm_emit_island();
		}
		const struct jblk *bl[64];
		u32 nb = 0;
		for (const struct jblk *b = pg->first; b && nb < 64; b = b->page_next)
			if (!b->dead)
				bl[nb++] = b;
		if (!nb)
			continue;
		qsort(bl, nb, sizeof *bl, cmp_jblk);
		u32 meta = (u32)sizeof(struct dmchunk), codesz = 0;
		for (u32 k = 0; k < nb; k++) {
			struct dmblk h = {.idx = (u16)(bl[k]->npromo << 10), .n = bl[k]->n, .nmap = bl[k]->nmap};
			meta += dmblk_size(&h);
			codesz += (bl[k]->size + 15u) & ~15u;
		}
		u32 code_off = (meta + 15u) & ~15u;
		u32 total = (code_off + codesz + 63u) & ~63u;
		if (total > CAP) {
			dm_wr_err++;
			continue;
		}
		if (fill + total > CAP) {
			dm_wr_err += !dmwr(dmhd.used, buf, fill);
			dmhd.used += fill;
			fill = 0;
		}
		const u64 chunk_off = dmhd.used + fill;
		u8 *dst = buf + fill;
		memset(dst, 0, total);
		struct dmchunk *ch = (struct dmchunk *)(void *)dst;
		*ch = (struct dmchunk){.pg_idx = pg_idx, .nblk = (u16)nb, .code_off = code_off, .code_size = codesz};
		u8 *mp = dst + sizeof *ch, *co = dst + code_off;
		u32 at = 0;
		for (u32 k = 0; k < nb; k++) {
			const struct jblk *b = bl[k];
			struct dmblk *db = (struct dmblk *)(void *)mp;
			*db = (struct dmblk){.host = at, .idx = (u16)(((b->pc - pg->base) / 4) | ((u32)b->npromo << 10)), .size = (u16)b->size, .n = b->n, .nmap = b->nmap};
			u8 *q = (u8 *)(db + 1);
			memcpy(q, b->map, b->nmap);
			memcpy(q + b->nmap, b->ent, (b->n + 7u) / 8);
			const u32 nck = dmblk_nchk(b->n);
			if (nck) {
				struct dmchk *ck = (struct dmchk *)(void *)((u8 *)db + dmblk_chk_off(db));
				struct jmit cmi = {b->map, 0};
				u32 coff2 = 0;
				for (u32 mi = 0, ci = 0; ci < nck; mi++) {
					u32 form;
					coff2 += jmap_get(&cmi, &form);
					if (((mi + 1) & 127) == 0) {
						ck[ci].code_off = (u16)coff2;
						ck[ci].map_nib = (u16)(((u32)(cmi.p - b->map) << 1) | cmi.hi);
						ci++;
					}
				}
			}
			if (b->npromo)
				memcpy((u8 *)db + dmblk_promo_off(db), b->promo, b->npromo * sizeof(struct jpromo));
			mp += dmblk_size(db);
			const u64 blk_off = chunk_off + code_off + at;
			memcpy(co + at, b->host, b->size);
			/* REL_S を最寄りの island (pool_data / stub jmp [rbp+...]) へ静的に解決 */
			u32 roff = 0;
			for (const u8 *r = b->rel, *const re = r + b->nrel; r < re;) {
				int is_pc = jrel_get(&r, &roff);
				if (is_pc || roff + 4u > b->size) {
					fprintf(stderr, "a64dmap: REL_PC が残っているか壊れている (pc %#llx、off %u、pc=%d)\n", (unsigned long long)b->pc, roff, is_pc);
					dm_wr_err++;
					break;
				}
				u32 orig;
				memcpy(&orig, co + at + roff, 4);
				const u32 d = (u32)((u64)(uintptr_t)(b->host + roff) + orig - (u64)(uintptr_t)jit_base);
				i64 nv;
				if ((i32)d >= (i32)JIT_IMG_CELL - 64) { /* 基点 (kind 3): ファイルのビューの 64 KB 前 */
				nv = -(i64)IMG_GAP + ((i64)(i32)d - (i64)JIT_IMG_CELL) - (i64)(blk_off + roff);
			} else if ((i32)d < (i32)(JIT_ISLAND_POOL - 4)) {
					/* pool_data 参照 (immlen は d に既に含まれている) */
					nv = (i64)dm_island + (i64)(i32)d - (i64)(blk_off + roff);
				} else {
					const int id = jit_stub_id(jit_base + (u32)((i32)d + 4));
					if (id < 0) {
						fprintf(stderr, "a64dmap: 未知の stub 参照 (pc %#llx、d=%u)\n", (unsigned long long)b->pc, d);
						dm_wr_err++;
						break;
					}
					nv = (i64)(dm_island + JIT_ISLAND_STUB(id)) - (i64)(blk_off + roff + 4);
				}
				if (nv != (i32)nv) {
					fprintf(stderr, "a64dmap: island までの距離が rel32 に収まらない (%lld)\n", (long long)nv);
					dm_wr_err++;
					break;
				}
				u32 v32 = (u32)(i32)nv;
				memcpy(co + at + roff, &v32, 4);
			}
			/* 直接分岐のサイトを Pass 2 用の fixup ファイルへ記録 */
			for (u32 m = 0; m < b->nlink; m++) {
				const struct jlink *l = &b->link[m];
				if (l->stub || l->target < dmhd.base || (l->target & 3)) {
					fprintf(stderr, "a64dmap: 結合できない link (pc %#llx → %#llx、stub %u)\n", (unsigned long long)b->pc, (unsigned long long)l->target, l->stub);
					dm_wr_err++;
					continue;
				}
				const u64 tw = (l->target - dmhd.base) >> 2;
				if (tw > 0xffffffffull) {
					dm_wr_err++;
					continue;
				}
				if (dmfix_fill == DMFIX_CAP)
					dmfix_flush();
				dmfix_buf[dmfix_fill++] = (struct dmfix){.site_off = blk_off + l->site, .target_word = (u32)tw};
				memset(co + at + l->site, 0, 4);
			}
			if (dmrev_n == dmrev_cap) {
				dmrev_cap = dmrev_cap ? dmrev_cap * 2 : 4096;
				dmrevs = realloc(dmrevs, (size_t)dmrev_cap * sizeof *dmrevs);
			}
			dmrevs[dmrev_n++] = (struct dmrev){.host_off_q = (u32)(blk_off >> 4), .chunk_off_q = (u32)(chunk_off >> 6)};
			u32 step = (b->size + 15u) & ~15u;
			memset(co + at + b->size, 0xcc, step - b->size);
			at += step;
		}
		dmindex[pg_idx] = (u32)(chunk_off >> 6);
		fill += total;
		pg->fresh = 0;
		saved++;
	}
	ReleaseSRWLockExclusive(&jit_lock);
	if (fill) {
		dm_wr_err += !dmwr(dmhd.used, buf, fill);
		dmhd.used += fill;
	}
	free(plist);
	VirtualFree(buf, 0, MEM_RELEASE);
	a64_jstat.aot_saved += (u64)saved;
	return saved;
}
static u64 dmap_resolve_word(const u8 *mv, u32 tw)
{
	const u32 pg = tw >> 10, widx = tw & 1023;
	if (pg >= dmhd.npages)
		return 0;
	const u32 ci = dmindex[pg];
	if (!ci)
		return 0;
	const u64 coff = (u64)ci << 6;
	const struct dmchunk *c = (const struct dmchunk *)(const void *)(mv + coff);
	const u8 *p = (const u8 *)(c + 1);
	for (u32 k = 0; k < c->nblk; k++) {
		const struct dmblk *db = (const struct dmblk *)(const void *)p;
		if (widx >= dmblk_idx(db) && widx < dmblk_idx(db) + db->n) {
			u32 ok = 0, off = dmblk_entry_off(db, widx, &ok);
			if (ok)
				return coff + c->code_off + db->host + off;
			return 0;
		}
		p += dmblk_size(db);
	}
	return 0;
}
int a64_dmap_finish(void)
{
	if (dmout == INVALID_HANDLE_VALUE)
		return 0;
	dmfix_flush();
	int ok = !dm_wr_err;
	dmhd.code_hi = dmhd.used;
	dmhd.rev_off = (dmhd.used + 63ull) & ~63ull;
	dmhd.nrev = dmrev_n;
	const u64 rev_bytes = 8ull * dmrev_n;
	for (u64 at = 0; ok && at < rev_bytes; at += 1 << 20) {
		u64 left = rev_bytes - at;
		ok = dmwr(dmhd.rev_off + at, (const u8 *)dmrevs + at, (u32)(left < (1 << 20) ? left : (1 << 20)));
	}
	dmhd.used = (dmhd.rev_off + rev_bytes + 63ull) & ~63ull;
	if (dmhd.kind == 3 && dmhd.used > IMG_STEP - 2 * IMG_GAP) {
		fprintf(stderr, "a64dmap: 大きすぎる (%llu MB。1 つ 2 GB まで)\n", (unsigned long long)(dmhd.used >> 20));
		ok = 0;
	}
	for (u64 at = 0; ok && at < 4ull * dmhd.npages; at += 1 << 20) {
		u64 left = 4ull * dmhd.npages - at;
		ok = dmwr(DSC_INDEX + at, (const u8 *)dmindex + at, (u32)(left < (1 << 20) ? left : (1 << 20)));
	}
	/* ファイル末尾を dmhd.used に揃えてから Pass 2: 全直接分岐の rel32 を結ぶ */
	if (ok) {
		LARGE_INTEGER ez = {.QuadPart = (LONGLONG)dmhd.used};
		ok = SetFilePointerEx(dmout, ez, NULL, FILE_BEGIN) && SetEndOfFile(dmout);
	}
	if (ok && dm_nfix) {
		HANDLE m = CreateFileMappingA(dmout, NULL, PAGE_READWRITE, 0, 0, NULL);
		u8 *mv = m ? MapViewOfFile(m, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0) : NULL;
		if (m)
			CloseHandle(m);
		const u32 tcn = dmrev_n > 8192 ? (1u << 22) : (1u << 16);
		struct {
			u32 word, pad;
			u64 off;
		} *tc = mv ? VirtualAlloc(NULL, (size_t)tcn * 16, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) : NULL;
		if (!mv || !tc) {
			fprintf(stderr, "a64dmap: Pass 2 のマップまたは表を確保できない (%lu)\n", GetLastError());
			ok = 0;
		} else {
			LARGE_INTEGER z = {0};
			SetFilePointerEx(dmfixh, z, NULL, FILE_BEGIN);
			u64 linked = 0, maxd = 0;
			const u32 mask = tcn - 1;
			while (ok) {
				DWORD got = 0;
				if (!ReadFile(dmfixh, dmfix_buf, DMFIX_CAP * (DWORD)sizeof *dmfix_buf, &got, NULL)) {
					ok = 0;
					break;
				}
				u32 cnt = got / (u32)sizeof *dmfix_buf;
				if (!cnt)
					break;
				for (u32 k = 0; k < cnt; k++) {
					const u32 tw = dmfix_buf[k].target_word;
					const u32 h = (tw * 2654435761u) & mask;
					u64 toff = tc[h].off && tc[h].word == tw ? tc[h].off : 0;
					if (!toff) {
						toff = dmap_resolve_word(mv, tw);
						if (!toff) {
							fprintf(stderr, "a64dmap: Pass 2 行き先が見つからない (pc %#llx)\n", (unsigned long long)(dmhd.base + 4ull * tw));
							ok = 0;
							break;
						}
						tc[h].word = tw;
						tc[h].off = toff;
					}
					const i64 rel = (i64)toff - (i64)(dmfix_buf[k].site_off + 4);
					if (rel != (i32)rel) {
						fprintf(stderr, "a64dmap: Pass 2 分岐距離が ±2GB を超えた (%lld、pc %#llx)\n", (long long)rel, (unsigned long long)(dmhd.base + 4ull * tw));
						ok = 0;
						break;
					}
					const u64 ad = rel < 0 ? (u64)(-rel) : (u64)rel;
					if (ad > maxd)
						maxd = ad;
					i32 r32 = (i32)rel;
					memcpy(mv + dmfix_buf[k].site_off, &r32, 4);
					linked++;
				}
			}
			if (ok && linked > 100000)
				printf("a64dmap: Pass 2 結合 %llu 件、最大分岐距離 %.1f MB\n", (unsigned long long)linked, (double)maxd / (1024.0 * 1024.0));
		}
		if (tc)
			VirtualFree(tc, 0, MEM_RELEASE);
		if (mv)
			UnmapViewOfFile(mv);
	}
	if (ok) {
		dmhd.magic = DMAP_MAGIC;
		ok = dmwr(0, &dmhd, sizeof dmhd) && FlushFileBuffers(dmout);
	}
	CloseHandle(dmout);
	dmout = INVALID_HANDLE_VALUE;
	CloseHandle(dmfixh);
	dmfixh = INVALID_HANDLE_VALUE;
	DeleteFileA(dmfix_path);
	VirtualFree(dmindex, 0, MEM_RELEASE);
	dmindex = NULL;
	VirtualFree(dmfix_buf, 0, MEM_RELEASE);
	dmfix_buf = NULL;
	free(dmrevs);
	dmrevs = NULL;
	dmrev_n = dmrev_cap = 0;
	dsc_writing = 0;
	jit_dmap = 0;
	return ok;
}
