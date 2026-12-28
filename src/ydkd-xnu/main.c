/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: XNU (Mach-O の dylib) を読み込み、arch 層の入口 (_ydk_xnu_start) を呼ぶ。今は X1c の最初の段階で、
 * XNU のコードが kprintf で出す行を標準出力に出すところまで。
 *
 *   ydkd-xnu [--test=missing-call|missing-read|panic|assert|poison|hang|kmap] [--dump-startup] [--boot] [--boot-args=...] [--mem=MB] [--ramdisk=ファイル] [--hostdir=ゲストのパス=ディレクトリ] [--kextdir=ディレクトリ|--no-kexts] [--disk=ファイル[:ro]] [--patchdir=ディレクトリ] [--rtpatch=ディレクトリ] [--shadowdir=ディレクトリ] [--nvram=ファイル] [--smc-keys=ファイル] [--smbios=ファイル] [--share=フォルダ] [--share-name=名前] [--share-write] [--share-drives] [--share-drives-skip=文字] [--share-drives-write=文字] [--share-local] [--fb=幅x高さ] [--cpus=N] [--net] [--watchdog=秒] [--stall=秒] [--bad-ops] xnu.dylib
 *
 * - arch 層がまだ用意していない記号 (ホストに無い記号) には、名前ごとに別の番地を割り当てる。番地は触れない領域
 *   (PAGE_NOACCESS) の中で 64KB ずつ離す (構造体の中の位置を読んでも同じ名前に当たる)。触れたら VEH が名前と、
 *   呼んだのか読んだのか書いたのかを出して止まる (終了コード 3)
 * - XNU の中で例外が起きたら、いちばん近い記号の名前を出して止まる (終了コード 4)。ただし XNU の assert などの
 *   致命的なトラップ (ud1l <code>(%eax), %eax) は、arch 層の _ydk_xnu_fatal_trap に渡し、XNU が文を panic で出す
 *   (終了コード 6)
 * - XNU は、スタックを全部コミットした専用のスレッドで動かす (XNU のコードはガードページを 1 ページずつ踏む前提で
 *   書かれていない)
 * - ユーザーモードで例外にならずに誤動作する命令 (%gs の読み書き、pushf / popf、swapgs など) を含む関数は、
 *   dylib の隣の <dylib>.poison (tools/wsl/xnu-insnscan.sh が作る) に並ぶ。読み込み時にその先頭を int3 で塞ぎ、
 *   呼ばれたら名前と呼んだ所を出して止まる (終了コード 3。arch 層の版が要る)
 * - XNU はカーネルの窓 (ydk_xnu/window.h) の中の決まった番地 YDK_KERNEL_IMAGE_BASE に置き、窓の残りは placeholder で
 *   予約する (後で pmap が MapViewOfFile3 で置く。internal/design/x1-plan.md の確かめた結果 1)
 *
 * 終了コード: 0 は入口が 0 を返した。2 は使い方か読み込みの誤り。3、4 は上のとおり。5 は入口が負を返した。
 * 6 は XNU が ops->halt で止まった (panic なら、その文は先に標準出力に出ている)。
 * 9 は --stall: コンソールへの出力がその秒数止まった (スレッドの一覧を出す)。10 は ydkproc がカーネルの頼みなしに
 * 終わった (Windows が例外を配れずに消したなど。スレッドの一覧を出す)。
 * 8 は見張り: XNU のスレッドが --watchdog の秒数 (既定 60、0 で見張らない) のうちに戻らなかった。rip とフレームの鎖を
 * 記号で出す。
 * 11 はゲストが電源を切った (reboot(2) の RB_HALT。shutdown -h now など)。12 はゲストが再起動を頼んだ (RB_HALT なし。
 * shutdown -r now など。ydkd-xnu 自身は終わるだけで、起動し直すのは呼んだ側 (tools/play/play.ps1))。
 * 13 は iOS の窓で強制終了を選んだ (hostfb.c)。
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kload.h"
#include "physmem.h"
#include "uproc.h"
#include "shadow.h"
#include "rdrewrite.h"
#include "hostfs.h"
#include "bootkext.h"
#include "hostdisk.h"
#include "hostfb.h"
#include "hostinput.h"
#include "hostseamless.h"
#include "hostnet.h"
#include "hostaudio.h"
#include "hostsmc.h"
#include "hostshare.h"
#include "hostclip.h"
#include "hostgpu.h"
#include "perf.h"
#include "ushared.h"
#include "../xnu-arch/include/ydk_xnu/host.h"
#include "../xnu-arch/include/ydk_xnu/window.h"
#include "../a64/aottidy.h"
#include "elog.h"
#include "defaults.h"

#define SLOT_SPAN (64u << 10)
#define MAX_MISSING 4096
#define XNU_STACK (16u << 20)

static struct kload_image img;
static uint8_t *missing_base;
static const char *missing_names[MAX_MISSING];
static int nmissing;
static DWORD cpu_tls;
static ydk_xnu_fatal_trap_fn fatal_trap;
static DWORD xnu_tid; /* XNU の CPU 0 を動かすスレッド */
/* ホスト用のスタック (下の「ホストのスタック」。CPU ごと) */
#define HOST_STACK_SIZE (1u << 20)
/*
 * XNU の CPU (--cpus。CPU 1 つを Windows のスレッド 1 本が受け持つ)。スレッドが受け持つ CPU の番号 + 1 は、TEB の
 * TlsSlots の host_cpu_tls の欄に置く (例外の処理の中でも読めるように TlsGetValue を使わずに読む。0 は CPU でない)
 */
static unsigned ncpus = 1;
static DWORD host_cpu_tls;
static struct hcpu {
	HANDLE thread;
	DWORD tid;
	HANDLE wake;          /* この CPU を起こす (cpu_wake)。自動で戻る */
	volatile LONG kick;   /* 起こされた (cpu_wake が立て、idle_wait が落とす) */
	volatile LONG idle;   /* idle_wait の中 (起こす側はこれを見てからイベントを鳴らす) */
	uint8_t *stack;       /* ホスト用のスタック (HOST_STACK_SIZE) */
	void (YDK_SYSV *entry)(uint32_t cpu);
	uint64_t cpu_data;
	uint64_t last_rip, last_addr; /* 同じ所のフォルトの繰り返しを数える */
	int repeats;
	volatile int cur_op; /* プロファイラーが見る: 今のホストの取り決めの番号 (-1 は XNU の中) */
	/* 取り決めに入った時の XNU の側の枠 (host_call の枠。panic の時に、取り決めの中の CPU の呼んだ所の鎖をたどる) */
	volatile uint64_t guest_fp;
} hcpu[YDK_MAX_CPUS];
int ydk_perf;
/* XNU の panic を最初に受けた CPU が立てる (HC_HALT)。ほかの CPU の dump の途中に別の CPU が例外を起こしても終わらせない */
static volatile LONG panic_once;

static int cur_cpu(void)
{
	return (int)__readgsqword(0x1480 + 8 * host_cpu_tls) - 1;
}
/* カーネルのページフォルトの受け渡し (src/xnu-arch/trap_ydk.c。CPU ごと) */
static struct ydk_trap_regs *trap_regs;
/* arm64 の kext の image の範囲 ([lo, hi) の組。arch 層の ydk_a64k_ranges。src/xnu-arch/a64k_ydk.c) */
#define YDK_A64K_RANGES 32
static volatile const uint64_t *a64k_ranges;
static uint64_t trap_entry;
/* XNU のスタックの上で例外の処理が始まったときの、残りのスタックのいちばん小さい値 */
static uint64_t min_headroom = ~0ull;

#define MAX_POISON 256
static struct {
	uint8_t *addr;
	char name[96];
	char kind[48];
} poison[MAX_POISON];
static int npoison;

/* ExitProcess の前にコンソールの設定を戻す (atexit は ExitProcess では走らない) */
static void cons_restore(void);
static void prof_dump(void);
static void plana_summary(void);
static void perf_dump(void);
static void log_line(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
static void cout_flush(DWORD ms);
static void __attribute__((noreturn)) host_exit(UINT code)
{
	/* 速さの記録: ゲストの中からシステム終了した時も、名前ごとの数 (perf-name) を出す (台本は終わりに Mend を送っていた) */
	if (ydk_perf)
		perf_mark("end");
	cout_flush(3000); /* 溜めたコンソールの行 (panic の文など) を先に書き切る */
	hostseamless_shutdown(); /* シームレスモードのウィンドウとトレイアイコンを片付ける */
	cons_restore();
	uint64_t uc, ub, uf;
	if (hostdisk_unmap_stats(&uc, &ub, &uf))
		log_line("ディスク: ゲストが返した所 (unmap) %llu 回、%llu MB を穴にした (失敗 %llu 回)", (unsigned long long)uc,
			 (unsigned long long)(ub >> 20), (unsigned long long)uf);
	dscfill_finish(); /* YDK_DSCFILL=sim: 終わりの様子と頼んだ順 */
	shadow_finish(); /* 疎な影 (YDK_DSCFILL=sparse) の埋めた粒の印 */
	hostfs_tab_flush(10000); /* 取り込みの表のうち裏で書き残したもの (todo の firstfast)。書き終わらなければ次の起動で取り込み直す */
	if (code == 11 || code == 12) /* 電源断と再起動: パイプラインのキャッシュを書かせる (次の起動で作り直さない) */
		hostgpu_quiesce(3000);
	hostgpu_pool_report();   /* Shared pool のうち使った量 (YDK_GPU_POOL_RESERVE=1 の時だけ) */
	physmem_dev_report();    /* BAR 2 のうち使った量 (YDK_GPU_REGION_RESERVE=1 の時だけ) */
	hostgpu_cursor_report(); /* 入力からゲストのカーソルが動くまで */
	hostinput_report();      /* 入力がカーネルに届くまで */
	prof_dump();
	perf_dump();
	plana_summary();
	ExitProcess(code);
}

void host_force_off(void)
{
	log_line("窓から強制終了する");
	hostdisk_flush();
	host_exit(13);
}

static void log_line(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
static void log_line(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof buf - 2)
		n = (int)sizeof buf - 2;
	buf[n++] = '\n';
	eprintf("ydkd-xnu: %.*s", n, buf); /* 頭と本文を 1 回で (ほかのスレッドの行と混ざらない) */
}

/* --- ホストに無い記号 --------------------------------------------------------------------- */
typedef PVOID(WINAPI *VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);

/* 窓のうち XNU を置いた所を除いた残りを placeholder で予約する (Windows がほかのものを置かないように) */
static int reserve_window(void)
{
	VirtualAlloc2_t va2 = (VirtualAlloc2_t)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "VirtualAlloc2");
	if (!va2)
		return -1;
	uint64_t lo = YDK_KERNEL_WINDOW_BASE, hi = YDK_KERNEL_WINDOW_BASE + YDK_KERNEL_WINDOW_SIZE;
	uint64_t ilo = (uint64_t)img.base, ihi = ((uint64_t)img.base + img.size + 0xffff) & ~0xffffull;
	uint64_t parts[2][2] = {{lo, ilo}, {ihi, hi}};
	for (int i = 0; i < 2; i++) {
		if (parts[i][1] <= parts[i][0])
			continue;
		void *p = va2(GetCurrentProcess(), (void *)parts[i][0], parts[i][1] - parts[i][0],
			      MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		if (p != (void *)parts[i][0]) {
			log_line("窓 [%#llx, %#llx) を予約できない (err=%lu)", (unsigned long long)parts[i][0],
				 (unsigned long long)parts[i][1], GetLastError());
			return -1;
		}
	}
	return 0;
}

/* <dylib>.poison の関数の先頭を int3 にする。ファイルが無ければ何もしない。見つからない名前は報告して飛ばす */
static void poison_functions(const char *dylib)
{
	char path[MAX_PATH];
	snprintf(path, sizeof path, "%s.poison", dylib);
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	char line[256];
	while (fgets(line, sizeof line, f) && npoison < MAX_POISON) {
		line[strcspn(line, "\r\n")] = 0;
		char *tab = strchr(line, '\t');
		if (!tab)
			continue;
		*tab = 0;
		uint8_t *a = kload_sym_any(&img, line);
		if (!a) {
			log_line("塞ぐ関数 %s が dylib に無い", line);
			continue;
		}
		DWORD old;
		if (!VirtualProtect(a, 1, PAGE_EXECUTE_READWRITE, &old))
			continue;
		*a = 0xcc;
		VirtualProtect(a, 1, old, &old);
		poison[npoison].addr = a;
		snprintf(poison[npoison].name, sizeof poison[npoison].name, "%.95s", line);
		snprintf(poison[npoison].kind, sizeof poison[npoison].kind, "%.47s", tab + 1);
		npoison++;
	}
	fclose(f);
	FlushInstructionCache(GetCurrentProcess(), NULL, 0);
}

static void *resolve(const char *name, void *ctx)
{
	(void)ctx;
	for (int i = 0; i < nmissing; i++)
		if (!strcmp(missing_names[i], name))
			return missing_base + (size_t)i * SLOT_SPAN;
	if (nmissing == MAX_MISSING)
		return NULL; /* kload が「見つからない記号」として失敗にする */
	missing_names[nmissing] = name;
	return missing_base + (size_t)nmissing++ * SLOT_SPAN;
}

/* 読める番地か (フレームの鎖をたどるときに、壊れた rbp で落ちないように) */
static int readable(const void *p, size_t n)
{
	MEMORY_BASIC_INFORMATION mbi;
	if (!VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT)
		return 0;
	if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
		return 0;
	return (const uint8_t *)p + n <= (const uint8_t *)mbi.BaseAddress + mbi.RegionSize;
}

static int in_kext_code(const uint8_t *ip);
static const char *describe_ip(const uint8_t *ip, char *buf, size_t n);

/* 呼んだ所の鎖を記号で出す。[rsp] (関数の入口や、呼んだ直後の不正な番地で止まったとき) と rbp の鎖。kext の枠は kext+オフセット */
static void print_callers(const CONTEXT *c)
{
	uint64_t off = 0;
	const char *s;
	char where[160];
	if (readable((const void *)c->Rsp, 8)) {
		s = kload_addr2sym(&img, *(void **)c->Rsp, &off);
		if (s)
			log_line("  [rsp]: %s+%#llx", s, (unsigned long long)off);
		else if (in_kext_code(*(const uint8_t **)c->Rsp))
			log_line("  [rsp]: %s", describe_ip(*(const uint8_t **)c->Rsp, where, sizeof where));
	}
	/* XNU は Darwin の取り決めどおりフレームポインタを残す: [rbp] = 前の rbp、[rbp+8] = 戻り先 */
	const uint64_t *fp = (const uint64_t *)c->Rbp;
	for (int i = 0; i < 16 && fp && readable(fp, 16); i++) {
		off = 0;
		s = kload_addr2sym(&img, (void *)fp[1], &off);
		if (!s && in_kext_code((const uint8_t *)fp[1]))
			s = describe_ip((const uint8_t *)fp[1], where, sizeof where);
		else if (s) {
			snprintf(where, sizeof where, "%s+%#llx", s, (unsigned long long)off);
			s = where;
		}
		if (!s)
			break;
		log_line("  呼んだ所 %d: %s", i, s);
		if (fp[0] <= (uint64_t)fp)
			break;
		fp = (const uint64_t *)fp[0];
	}
}

/* 模倣する MSR (veh の rdmsr / wrmsr)。seen: 1 = 読んだと報告した、2 = 書いたと報告した */
#define MAX_MSR 128
static struct {
	uint32_t msr;
	uint64_t val;
	int seen;
} msrs[MAX_MSR];
static int nmsr;

/* 読む前の値。分からないものは 0 */
static uint64_t msr_initial(uint32_t msr)
{
	switch (msr) {
	case 0x35: /* MSR_CORE_THREAD_COUNT: ビット 31:16 がコアの数、15:0 がスレッドの数 (今は CPU 1 つ) */
		return 0x10001;
	case 0x277: /* IA32_PAT: 電源を入れた時の既定 (WB、WT、UC-、UC の 2 回)。reims の kext が entry 2 を書き換える */
		return 0x0007040600070406ull;
	default:
		return 0;
	}
}

static int msr_slot(uint32_t msr)
{
	for (int i = 0; i < nmsr; i++)
		if (msrs[i].msr == msr)
			return i;
	if (nmsr == MAX_MSR)
		return -1;
	msrs[nmsr].msr = msr;
	msrs[nmsr].val = msr_initial(msr);
	return nmsr++;
}

/* 模倣する CR (CR0 は PE、MP、ET、NE、WP、PG が立った形で始める) */
static uint64_t crs[16] = {[0] = 0x80050033};
#define MAX_REPORTED 4096
static const uint8_t *reported[MAX_REPORTED];
static int nreported;
/* 案 A の安全網が直した回数 (全部、XNU の image の中、kext の中) と、直した場所の数 (終わる時に出す) */
static uint64_t plana_fix_total, plana_fix_kext;
static int plana_sites, plana_sites_kext;

static void plana_summary(void)
{
	if (plana_fix_total)
		log_line("案 A の安全網: %llu 回 (kext の中 %llu 回)、場所 %d か所 (kext の中 %d か所)",
			 (unsigned long long)plana_fix_total, (unsigned long long)plana_fix_kext, plana_sites, plana_sites_kext);
}

/* 場所ごとに初めてなら 1。表があふれたら 0 (報告をやめる。kext の案 A の直しは場所が多い) */
static int report_once(const uint8_t *ip)
{
	for (int i = 0; i < nreported; i++)
		if (reported[i] == ip)
			return 0;
	if (nreported >= MAX_REPORTED)
		return 0;
	reported[nreported++] = ip;
	return 1;
}

/*
 * kext のコード: kxld は kext を image の終わりから 2GB 以内 (KEXT_ALLOC_MAX_OFFSET。image より下) に置く (パッチ 0008 の
 * kext_alloc.c)。Apple の出来合いの kext (KDK の apfs.kext など) は案 A の WinPass を通っていないので、整数 (本物の形)
 * の番地をそのままポインタにする所がある。XNU の image と同じ安全網 (本物の形のポインタの直し、カーネルの
 * ページフォルトの受け渡し) を kext のコードにも掛ける
 */
#define KEXT_ALLOC_SPAN (2ull << 30)
static int in_kext_code(const uint8_t *ip)
{
	return (uint64_t)ip >= (uint64_t)img.base + img.size - KEXT_ALLOC_SPAN && ip < img.base;
}

static int in_xnu_code(const uint8_t *ip)
{
	return (ip >= img.base && ip < img.base + img.size) || in_kext_code(ip);
}

/*
 * ip を「関数+オフセット」(XNU) か「kext の名前+見出しからのオフセット」(kext) の文字列にする。kext は見出し (MH_MAGIC_64、
 * MH_KEXT_BUNDLE か MH_OBJECT) を 4KB ごとに戻って探し、LC_UUID で起動時の kext と突き合わせる。kxld は区画の並びを
 * 変えないので、MH_KEXT_BUNDLE ならオフセットは元のファイルの vmaddr と同じ (KDK のファイルの記号で引ける)
 */
static const char *describe_ip(const uint8_t *ip, char *buf, size_t n)
{
	uint64_t off = 0;
	const char *fn = kload_addr2sym(&img, ip, &off);
	if (fn) {
		snprintf(buf, n, "%s+%#llx", fn, (unsigned long long)off);
		return buf;
	}
	if (in_kext_code(ip)) {
		const uint8_t *p = (const uint8_t *)((uint64_t)ip & ~0xfffull);
		for (int i = 0; i < 16384 && p >= img.base + img.size - KEXT_ALLOC_SPAN; i++, p -= 0x1000) {
			if (!readable(p, 0x1000))
				break;
			uint32_t magic, filetype;
			memcpy(&magic, p, 4);
			memcpy(&filetype, p + 12, 4);
			if (magic != 0xfeedfacf || (filetype != 0xb && filetype != 1))
				continue;
			const char *path = NULL;
			int has_uuid = bootkext_uuid_find(p, 0x1000, &path);
			const char *name = path ? strrchr(path, '/') : NULL;
			snprintf(buf, n, "kext %s@%p+%#llx", name ? name + 1 : has_uuid ? "(kextload)" : "?", (const void *)p,
				 (unsigned long long)(ip - p));
			return buf;
		}
		snprintf(buf, n, "kext?%p", (const void *)ip);
		return buf;
	}
	snprintf(buf, n, "?%p", (const void *)ip);
	return buf;
}

/* CONTEXT の汎用レジスタ (Rax、Rcx、Rdx、Rbx、Rsp、Rbp、Rsi、Rdi、R8〜R15 の順に並んでいる) */
static DWORD64 *gpr(CONTEXT *c, int n)
{
	return &c->Rax + n;
}

/* ModRM (と SIB、変位) の長さ。ModRM の 1 バイトを含む */
static int modrm_len(const uint8_t *m)
{
	int mod = m[0] >> 6, rm = m[0] & 7, n = 1;
	if (mod == 3)
		return n;
	if (rm == 4) {
		n++;
		if (mod == 0 && (m[1] & 7) == 5)
			n += 4;
	}
	if (mod == 0 && rm == 5)
		n += 4;
	else if (mod == 1)
		n += 1;
	else if (mod == 2)
		n += 4;
	return n;
}

/*
 * GPU の BAR 0 (レジスタ、裏付けの無い物理番地。hostgpu.c) に触れた mov を 1 命令だけ真似る。off は BAR 0 の中の位置。
 * 真似られたら命令の長さ、できなければ 0。読み書きは 32 ビットの単位でライブラリに回す (reims の kext は 32 ビットで
 * しか触らない。64 ビットは 2 回、8 / 16 ビットは 32 ビットを読んで切り出す / 読んで混ぜて書く)
 */
static int emulate_mmio(CONTEXT *c, const uint8_t *ip, uint64_t off)
{
	int p = 0, rex = 0, opsize16 = 0;
	for (;; p++) {
		uint8_t b = ip[p];
		if (b == 0x66)
			opsize16 = 1;
		else if (b == 0x67 || b == 0x2e || b == 0x3e || b == 0x26 || b == 0x36 || b == 0x64 || b == 0x65 || b == 0xf0)
			;
		else
			break;
		if (p > 4)
			return 0;
	}
	if ((ip[p] & 0xf0) == 0x40)
		rex = ip[p++];
	int w = (rex & 8) ? 8 : opsize16 ? 2 : 4;
	int op = ip[p++], op2 = 0;
	if (op == 0x0f)
		op2 = ip[p++];
	const uint8_t *m = ip + p;
	int reg = ((m[0] >> 3) & 7) | ((rex & 4) ? 8 : 0);
	int len = p + modrm_len(m);
	uint64_t base = off & ~3ull;
	int sh = (int)(off & 3) * 8;
	if (op == 0x8b || op == 0x8a || (op == 0x0f && (op2 == 0xb6 || op2 == 0xb7))) {
		/* 読み: mov r, m (8B / 8A)、movzx r, m8 / m16 (0F B6 / 0F B7) */
		int rw = op == 0x8a || op2 == 0xb6 ? 1 : op2 == 0xb7 ? 2 : w;
		uint64_t v;
		if (rw == 8)
			v = hostgpu_mmio_read(base) | ((uint64_t)hostgpu_mmio_read(base + 4) << 32);
		else
			v = (hostgpu_mmio_read(base) >> sh) & (rw == 4 ? 0xffffffffull : rw == 2 ? 0xffffull : 0xffull);
		DWORD64 *r = gpr(c, reg);
		if (op == 0x8a) {
			if (!rex && reg >= 4 && reg < 8) /* ah、ch、dh、bh */
				*gpr(c, reg - 4) = (*gpr(c, reg - 4) & ~0xff00ull) | (v << 8);
			else
				*r = (*r & ~0xffull) | v;
		} else if (op == 0x8b && rw == 2) {
			*r = (*r & ~0xffffull) | v;
		} else {
			*r = v; /* 32 ビットの書き込みは上位を 0 にする。movzx も同じ */
		}
		return len;
	}
	if (op == 0x89 || op == 0x88 || op == 0xc7 || op == 0xc6) {
		/* 書き: mov m, r (89 / 88)、mov m, imm (C7 /0 / C6 /0) */
		int rw = op == 0x88 || op == 0xc6 ? 1 : w;
		uint64_t v;
		if (op == 0xc7) {
			int32_t imm;
			memcpy(&imm, ip + len, rw == 2 ? 2 : 4);
			if (rw == 2)
				imm = (int16_t)imm;
			len += rw == 2 ? 2 : 4;
			v = (uint64_t)(int64_t)imm;
		} else if (op == 0xc6) {
			v = ip[len];
			len += 1;
		} else if (op == 0x88 && !rex && reg >= 4 && reg < 8) {
			v = (*gpr(c, reg - 4) >> 8) & 0xff;
		} else {
			v = *gpr(c, reg);
		}
		if (rw == 8) {
			hostgpu_mmio_write(base, (uint32_t)v);
			hostgpu_mmio_write(base + 4, (uint32_t)(v >> 32));
		} else if (rw == 4) {
			hostgpu_mmio_write(base, (uint32_t)v);
		} else {
			uint32_t mask = (rw == 2 ? 0xffffu : 0xffu) << sh;
			uint32_t old = hostgpu_mmio_read(base);
			hostgpu_mmio_write(base, (old & ~mask) | (((uint32_t)v << sh) & mask));
		}
		return len;
	}
	return 0;
}

/* 模倣できたら命令の長さ、できなければ 0 */
static int emulate_cr_invlpg(CONTEXT *c, const uint8_t *ip)
{
	/* XNU の image の中か、kext の領域 ([YDK_KERNEL_WINDOW_BASE, YDK_KERNEL_MIN)。reims の kext は PAT を変える時に CR0 / CR4 と wbinvd を使う) */
	int in_kext = (uintptr_t)ip >= YDK_KERNEL_WINDOW_BASE && (uintptr_t)ip + 16 <= YDK_KERNEL_MIN;
	if (!in_kext && (ip < img.base || ip + 16 > img.base + img.size))
		return 0;
	/*
	 * int $0xdd (CD DD): machine_idle が、近いタイマーをすぐ処理するためにローカル APIC のタイマーの割り込みを
	 * ソフトウェアで起こす。ユーザーモードでは実行できないので飛ばす (近いタイマーは、次に割り込みを許した所か
	 * 次の手すきで idle_ydk.c が配る)
	 */
	if (ip[0] == 0xcd && ip[1] == 0xdd) {
		if (report_once(ip)) {
			uint64_t off = 0;
			const char *fn = kload_addr2sym(&img, ip, &off);
			log_line("int $0xdd を飛ばした (%s+%#llx)", fn ? fn : "?", (unsigned long long)off);
		}
		return 2;
	}
	int p = 0, rex = 0;
	if ((ip[p] & 0xf0) == 0x40)
		rex = ip[p++];
	if (ip[p] != 0x0f)
		return 0;
	uint8_t op = ip[p + 1], m = ip[p + 2];
	uint64_t off = 0;
	const char *fn = kload_addr2sym(&img, ip, &off);
	if (op == 0x20 || op == 0x22) {
		int cr = ((m >> 3) & 7) | ((rex & 4) ? 8 : 0), reg = (m & 7) | ((rex & 1) ? 8 : 0);
		if ((m >> 6) != 3)
			return 0;
		if (op == 0x20)
			*gpr(c, reg) = crs[cr];
		else
			crs[cr] = *gpr(c, reg);
		if (report_once(ip))
			log_line("CR%d を%s %#llx (模倣。%s+%#llx)", cr, op == 0x20 ? "読んだ →" : "書いた ←",
				 (unsigned long long)crs[cr], fn ? fn : "?", (unsigned long long)off);
		return p + 3;
	}
	/* clts (0F 06): CR0 の TS を消す。wbinvd (0F 09): キャッシュの書き戻し (何もしない) */
	if (op == 0x06 || op == 0x09) {
		if (op == 0x06)
			crs[0] &= ~8ull;
		if (report_once(ip))
			log_line("%s (模倣。%s+%#llx)", op == 0x06 ? "clts" : "wbinvd", fn ? fn : "?", (unsigned long long)off);
		return p + 2;
	}
	/* xsetbv (0F 01 D1): XCR0 は Windows が既に決めている。同じ値を書くときだけ受け付ける */
	if (op == 0x01 && m == 0xd1) {
		uint32_t lo, hi;
		__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
		uint64_t cur = ((uint64_t)hi << 32) | lo, want = ((uint64_t)(uint32_t)c->Rdx << 32) | (uint32_t)c->Rax;
		if ((uint32_t)c->Rcx != 0 || (want & ~cur)) {
			log_line("xsetbv XCR%u ← %#llx は Windows の XCR0 (%#llx) に無いビットを含む (%s+%#llx)", (unsigned)c->Rcx,
				 (unsigned long long)want, (unsigned long long)cur, fn ? fn : "?", (unsigned long long)off);
			host_exit(4);
		}
		if (report_once(ip))
			log_line("xsetbv XCR0 ← %#llx (模倣。Windows の XCR0 は %#llx。%s+%#llx)", (unsigned long long)want,
				 (unsigned long long)cur, fn ? fn : "?", (unsigned long long)off);
		return p + 3;
	}
	if (op == 0x01 && ((m >> 3) & 7) == 7 && (m >> 6) != 3) {
		if (report_once(ip))
			log_line("invlpg (模倣、何もしない。%s+%#llx)", fn ? fn : "?", (unsigned long long)off);
		return p + 2 + modrm_len(ip + p + 2);
	}
	return 0;
}

/*
 * ヒープの破壊 (0xc0000374) の時だけ: ntdll が例外に付けるもの (HEAP_FAILURE_INFORMATION: 種類、ヒープ、塊、前後の塊、見つけた時の
 * 呼び出しの列) と、今の呼び出しの列を、モジュール + ずれで出す。壊した所ではなく、見つけた所と壊れた塊が分かる。確保はしない。
 * ずれは addr2line -e ydkd-xnu.exe (image base を足す) で引く
 */
static void heap_where(const char *what, unsigned k, uint64_t v)
{
	HMODULE m = NULL;
	char path[MAX_PATH] = "";
	if (v > 0x10000 && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)v, &m) && m)
		GetModuleFileNameA(m, path, sizeof path - 1);
	const char *b = strrchr(path, '\\');
	if (m)
		log_line("ヒープ: %s[%u] %#llx = %s+%#llx", what, k, (unsigned long long)v, b ? b + 1 : path, (unsigned long long)(v - (uint64_t)(uintptr_t)m));
	else if (v)
		log_line("ヒープ: %s[%u] %#llx", what, k, (unsigned long long)v);
}
static void heap_report(const EXCEPTION_RECORD *er)
{
	uint64_t q[46];
	SIZE_T got = 0;
	if (er->NumberParameters >= 1 && ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(uintptr_t)er->ExceptionInformation[0], q, sizeof q, &got) && got == sizeof q) {
		log_line("ヒープ: 版 %u、大きさ %u、種類 %u", (unsigned)q[0], (unsigned)(q[0] >> 32), (unsigned)q[1]);
		for (unsigned k = 2; k < 46; k++)
			heap_where("知らせ", k, q[k]);
		/* 壊れた塊の前後 (塊の番地は 3 つ目) */
		uint64_t d[24];
		if (ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(uintptr_t)(q[3] - 64), d, sizeof d, &got) && got == sizeof d)
			for (unsigned k = 0; k < 24; k += 4)
				log_line("ヒープ: 塊%+d: %016llx %016llx %016llx %016llx", (int)k * 8 - 64, (unsigned long long)d[k], (unsigned long long)d[k + 1],
					 (unsigned long long)d[k + 2], (unsigned long long)d[k + 3]);
	}
	void *fr[40];
	unsigned n = RtlCaptureStackBackTrace(0, 40, fr, NULL);
	for (unsigned k = 0; k < n; k++)
		heap_where("鎖", k, (uint64_t)(uintptr_t)fr[k]);
}

/* YDK_PROFILE: 例外の処理に来た XNU の命令の番地ごとの回数 */
#define VEH_PROF_MAX 512
static const uint8_t *veh_prof_ip[VEH_PROF_MAX];
static unsigned veh_prof_n[VEH_PROF_MAX];
static DWORD veh_prof_code[VEH_PROF_MAX];
static int veh_prof_enabled;

static LONG veh_body(EXCEPTION_POINTERS *ep)
{
	EXCEPTION_RECORD *er = ep->ExceptionRecord;
	CONTEXT *c = ep->ContextRecord;
	if (veh_prof_enabled) {
		const uint8_t *ip = (const uint8_t *)c->Rip;
		for (int i = 0; i < VEH_PROF_MAX; i++) {
			if (veh_prof_ip[i] == ip || !veh_prof_ip[i]) {
				veh_prof_ip[i] = ip;
				veh_prof_code[i] = er->ExceptionCode;
				veh_prof_n[i]++;
				break;
			}
		}
	}
	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
		uint8_t *a = (uint8_t *)er->ExceptionInformation[1];
		if (a >= missing_base && a < missing_base + (size_t)MAX_MISSING * SLOT_SPAN) {
			size_t i = (size_t)(a - missing_base) / SLOT_SPAN;
			const char *kind = er->ExceptionInformation[0] == 8 ? "呼んだ" : er->ExceptionInformation[0] == 1 ? "書いた" : "読んだ";
			const char *name = i < (size_t)nmissing ? missing_names[i] : "?";
			uint64_t off = 0;
			/* 呼んだときは rip がその番地なので、戻り先 ([rsp]) から呼んだ所を引く */
			const void *from = er->ExceptionInformation[0] == 8 ? *(void **)c->Rsp : (void *)c->Rip;
			const char *caller = kload_addr2sym(&img, from, &off);
			log_line("arch 層にまだ無い記号 %s を%s (%s+%#llx から、+%#zx)", name, kind, caller ? caller : "?",
				 (unsigned long long)off, (size_t)(a - missing_base) % SLOT_SPAN);
			host_exit(3);
		}
		if (physmem_dev_fault((uint64_t)(uintptr_t)a))
			return EXCEPTION_CONTINUE_EXECUTION;
		/* GPU の BAR 0 (裏付けの無い物理番地をカーネルの窓に写した所): 1 命令を真似てライブラリに回す */
		uint64_t mpa;
		if (hostgpu_present() && physmem_mmio_lookup((uint64_t)(uintptr_t)a, &mpa)) {
			struct hostgpu_bars gb;
			hostgpu_bars(&gb);
			int len = mpa >= gb.bar0_pa && mpa < gb.bar0_pa + gb.bar0_size ?
					  emulate_mmio(c, (const uint8_t *)c->Rip, mpa - gb.bar0_pa) : 0;
			if (len > 0) {
				c->Rip += len;
				return EXCEPTION_CONTINUE_EXECUTION;
			}
			uint64_t off = 0;
			const char *fn = kload_addr2sym(&img, (void *)c->Rip, &off);
			const uint8_t *ip = (const uint8_t *)c->Rip;
			log_line("GPU の BAR 0 (物理番地 %#llx) に、真似られない命令で触った (%s+%#llx: %02x %02x %02x %02x %02x %02x)",
				 (unsigned long long)mpa, fn ? fn : "?", (unsigned long long)off, ip[0], ip[1], ip[2], ip[3], ip[4], ip[5]);
			host_exit(3);
		}
	}
	/*
	 * rdmsr (0F 32) / wrmsr (0F 30): 特権命令の例外になる。x86 の機種依存のファイルのあちこち (proc_reg.h の rdmsr64
	 * など) にあるので、ここで模倣する。値は表から返し (書いた値は覚える)、MSR ごとに初めての読み書きを 1 行報告する
	 */
	if (er->ExceptionCode == EXCEPTION_PRIV_INSTRUCTION) {
		const uint8_t *ip = (const uint8_t *)c->Rip;
		/* XNU の image の中か、kext の領域 (窓の頭の [YDK_KERNEL_WINDOW_BASE, YDK_KERNEL_MIN)。reims の kext は PAT を直に読み書きする) */
		int in_kernel = (ip >= img.base && ip + 2 <= img.base + img.size) ||
				((uintptr_t)ip >= YDK_KERNEL_WINDOW_BASE && (uintptr_t)ip + 2 <= YDK_KERNEL_MIN);
		if (in_kernel && ip[0] == 0x0f && (ip[1] == 0x32 || ip[1] == 0x30)) {
			uint32_t msr = (uint32_t)c->Rcx;
			int k = msr_slot(msr);
			uint64_t off = 0;
			const char *fn = kload_addr2sym(&img, ip, &off);
			if (k < 0) {
				log_line("模倣する MSR の表があふれた (%#x)", msr);
				host_exit(4);
			}
			if (ip[1] == 0x32) {
				c->Rax = (uint32_t)msrs[k].val;
				c->Rdx = msrs[k].val >> 32;
				if (!(msrs[k].seen & 1))
					log_line("MSR %#x を読んだ → %#llx を返す (模倣。%s+%#llx)", msr,
						 (unsigned long long)msrs[k].val, fn ? fn : "?", (unsigned long long)off);
				msrs[k].seen |= 1;
			} else {
				msrs[k].val = ((uint64_t)(uint32_t)c->Rdx << 32) | (uint32_t)c->Rax;
				if (!(msrs[k].seen & 2))
					log_line("MSR %#x に %#llx を書いた (模倣。%s+%#llx)", msr,
						 (unsigned long long)msrs[k].val, fn ? fn : "?", (unsigned long long)off);
				msrs[k].seen |= 2;
			}
			c->Rip += 2;
			return EXCEPTION_CONTINUE_EXECUTION;
		}
	}
	/*
	 * mov %crN, %reg (0F 20 /r) / mov %reg, %crN (0F 22 /r) / invlpg m (0F 01 /7): x86 の機種依存のファイルに残る
	 * 特権命令。CR は表の値を返し (書いた値は覚える)、invlpg は何もしない (ホストのビューが TLB なので、pmap が
	 * pmap_flush_tlbs で合わせる)。場所ごとに初めての 1 回を報告する
	 */
	/* xsetbv などの一般保護例外は、Windows では「番地 -1 の読み書きの違反」として届く */
	if (er->ExceptionCode == EXCEPTION_PRIV_INSTRUCTION ||
	    (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2 &&
	     er->ExceptionInformation[1] == ~(ULONG_PTR)0)) {
		const uint8_t *ip = (const uint8_t *)c->Rip;
		int len = emulate_cr_invlpg(c, ip);
		if (len > 0) {
			c->Rip += len;
			return EXCEPTION_CONTINUE_EXECUTION;
		}
	}
	if (er->ExceptionCode == EXCEPTION_BREAKPOINT) {
		for (int i = 0; i < npoison; i++) {
			if ((uint8_t *)er->ExceptionAddress != poison[i].addr)
				continue;
			uint64_t off = 0;
			const char *caller = kload_addr2sym(&img, *(void **)c->Rsp, &off);
			log_line("ユーザーモードで誤動作する命令 (%s) を含む関数 %s を呼んだ (%s+%#llx から)。arch 層の版が要る",
				 poison[i].kind, poison[i].name, caller ? caller : "?", (unsigned long long)off);
			host_exit(3);
		}
	}
	/*
	 * 案 A (tools/wsl/winpass) の安全網: XNU のコードが本物の形の番地 (上位 20 ビットが 1。ホストでは置けない) に触れた
	 * = ファイルをまたぐ pun などで、整数の番地がキャストを通らずにポインタとして使われた。その番地の近くの値を持つ
	 * レジスタを窓の形 (下 44 ビット) にして、同じ命令からやり直す。場所ごとに 1 回報告する (パッチで直す一覧)
	 */
	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2 && cur_cpu() >= 0) {
		uint64_t a = er->ExceptionInformation[1];
		const uint8_t *ip = (const uint8_t *)c->Rip;
		/* kext のコードも (in_xnu_code。Apple の出来合いの kext は WinPass を通っていない) */
		if (a >= YDK_KADDR_REAL_LO && a != ~(uint64_t)0 && in_xnu_code(ip)) {
			DWORD64 *g = &c->Rax;
			int fixed = 0;
			for (int i = 0; i < 16; i++) {
				uint64_t v = g[i];
				if (i != 4 && v >= YDK_KADDR_REAL_LO && (v > a ? v - a : a - v) < (1ull << 32)) {
					g[i] = v & ~YDK_KADDR_HIGH_BITS;
					fixed++;
				}
			}
			if (fixed) {
				static unsigned long total;
				total++;
				/*
				 * XNU の関数 (memmove など) の中なら、呼んだ kext の戻り先で場所を分ける (同じ XNU の命令に別の kext
				 * の呼び出しが来るので、XNU の番地だけでは 1 回しか報告されない)
				 */
				const uint8_t *key = ip, *from = NULL;
				if (!in_kext_code(ip)) {
					if (readable((const void *)c->Rsp, 8) && in_kext_code(*(const uint8_t **)c->Rsp))
						from = *(const uint8_t **)c->Rsp;
					const uint64_t *fp = (const uint64_t *)c->Rbp;
					for (int i = 0; !from && i < 16 && fp && readable(fp, 16); i++) {
						if (in_kext_code((const uint8_t *)fp[1]))
							from = (const uint8_t *)fp[1];
						if (fp[0] <= (uint64_t)fp)
							break;
						fp = (const uint64_t *)fp[0];
					}
					if (from)
						key = from;
				}
				if (report_once(key)) {
					char where[160], fromw[160];
					log_line("案 A: 本物の形のポインタを窓の形に直して続けた (%s%s%s、番地 %#llx、レジスタ %d 個、通算 %lu 回)",
						 describe_ip(ip, where, sizeof where), from ? "、呼んだ kext: " : "",
						 from ? describe_ip(from, fromw, sizeof fromw) : "", (unsigned long long)a, fixed, total);
					if (getenv("YDK_PLANA_CALLERS"))
						print_callers(c);
				}
				return EXCEPTION_CONTINUE_EXECUTION;
			}
		}
	}
	/*
	 * カーネルのページフォルト: XNU のスレッドが、image (か kext) の中の命令で、窓の中 (image の外) の番地に触れた。レジスタを
	 * trap_regs に写し、そのスレッドを arch 層の入口に向けて続ける (入口が kernel_trap を呼ぶ)
	 */
	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2 && trap_regs && trap_entry &&
	    cur_cpu() >= 0) {
		struct hcpu *hc = &hcpu[cur_cpu()];
		struct ydk_trap_regs *tr = &trap_regs[cur_cpu()];
		uint64_t a = er->ExceptionInformation[1];
		const uint8_t *ip = (const uint8_t *)c->Rip;
		const uint8_t *sp = (const uint8_t *)c->Rsp;
		/*
		 * arm64 の kext (src/xnu-arch/a64k_ydk.c): x86_64 のコードが arm64 の image の中の関数を呼んだ (コールバック、vtable)。
		 * image は実行できないページなので、飛んだ所で実行のフォルトになる。arch 層が登録した範囲の中だけを、ページフォルトとして
		 * 渡す (arch 層が arm64 の入口へ回す)。範囲は arm64 の kext を読み込んだ時 (ydk_a64=1 の時だけ) にしか無い
		 */
		int a64x = 0;
		if (a64k_ranges && er->ExceptionInformation[0] == 8 && a == c->Rip) {
			for (int i = 0; i < YDK_A64K_RANGES; i++)
				a64x |= a >= a64k_ranges[2 * i] && a < a64k_ranges[2 * i + 1];
		}
		if ((in_xnu_code(ip) || a64x) && !(sp >= hc->stack && sp < hc->stack + HOST_STACK_SIZE) &&
		    a >= YDK_KERNEL_WINDOW_BASE && a < YDK_KERNEL_WINDOW_BASE + YDK_KERNEL_WINDOW_SIZE &&
		    !(a >= (uint64_t)img.base && a < (uint64_t)img.base + img.size)) {
			uint64_t off = 0;
			const char *fn = kload_addr2sym(&img, ip, &off);
			if (tr->busy) {
				log_line("ページフォルトの受け渡しの途中でまたフォルトした: %s+%#llx 番地 %#llx", fn ? fn : "?",
					 (unsigned long long)off, (unsigned long long)a);
				print_callers(c);
				host_exit(4);
			}
			/* arm64 の関数の呼び出し (a64x) は、同じ関数を続けて呼ぶたびに同じ所と番地になるので数えない */
			hc->repeats = (!a64x && c->Rip == hc->last_rip && a == hc->last_addr) ? hc->repeats + 1 : 0;
			hc->last_rip = c->Rip;
			hc->last_addr = a;
			/*
			 * 解けないフォルトは arch 層 (trap_ydk.c) が 8 回で名指しする。ここは、そこまで届かない時の最後の止め方 (1 回 数 µs なので
			 * 数秒)。前は 8 回で、同じ番地に「置く、触る、外す」を繰り返すだけのもの (1 ページの IOSurface) まで止めていた
			 */
			if (hc->repeats >= 1 << 20) {
				char where[160];
				log_line("同じ所で同じ番地のページフォルトを繰り返す: %s (%s) 番地 %#llx", describe_ip(ip, where, sizeof where),
					 er->ExceptionInformation[0] == 1 ? "書く" : er->ExceptionInformation[0] == 8 ? "実行" : "読む", (unsigned long long)a);
				print_callers(c);
				host_exit(4);
			}
			ULONG_PTR kind = er->ExceptionInformation[0];
			memcpy(tr->gpr, &c->Rax, sizeof tr->gpr);
			tr->rip = c->Rip;
			tr->rflags = c->EFlags;
			tr->addr = a;
			tr->err = (physmem_is_mapped(a) ? 1 : 0) | (kind == 1 ? 2 : 0) | (kind == 8 ? 0x10 : 0);
			tr->busy = 1;
			c->Rsp -= 128;
			c->Rip = trap_entry;
			return EXCEPTION_CONTINUE_EXECUTION;
		}
	}
	/*
	 * XNU の致命的なトラップ: ud1l disp32(%eax), %eax。64 ビットのモードでは番地の大きさの接頭辞が付き
	 * 67 0F B9 80 <disp32> になる。disp32 がコード
	 */
	const uint8_t *ip = (const uint8_t *)c->Rip;
	if (er->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION && fatal_trap && ip >= (const uint8_t *)img.base &&
	    ip + 8 <= (const uint8_t *)img.base + img.size && ip[0] == 0x67 && ip[1] == 0x0f && ip[2] == 0xb9 &&
	    ip[3] == 0x80) {
		int32_t code;
		memcpy(&code, ip + 4, sizeof code);
		fatal_trap((uint32_t)code, c->Rip, c->Rax, c->R10, c->R11); /* 戻らない */
	}
	uint64_t off = 0;
	const char *sym = kload_addr2sym(&img, (void *)c->Rip, &off);
	if (sym) {
		log_line("XNU の中で例外 %#lx: %s+%#llx (rip %#llx、番地 %#llx)", (unsigned long)er->ExceptionCode, sym,
			 (unsigned long long)off, (unsigned long long)c->Rip,
			 (unsigned long long)(er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0));
		print_callers(c);
		if (panic_once) {
			/* panic の dump の途中 (panic の文を出している CPU が落ちた時など): dump を出している CPU に終わらせる */
			log_line("panic の dump の途中なので、この CPU は止めたまま待つ");
			for (;;)
				Sleep(INFINITE);
		}
		host_exit(4);
	}
	/*
	 * dylib の外 (ホストの関数、窓の中の不正な番地への飛び先など) で XNU のスレッドが例外を起こした。呼んだ所の鎖に
	 * XNU の関数があれば出す。ホストの main のスレッドの例外は Windows に任せる
	 */
	if (cur_cpu() >= 0 && er->ExceptionCode != 0x406d1388 /* スレッドの名付け */) {
		char where[160];
		log_line("XNU のスレッドで dylib の外の例外 %#lx (rip %#llx = %s、番地 %#llx)", (unsigned long)er->ExceptionCode,
			 (unsigned long long)c->Rip, describe_ip((const uint8_t *)c->Rip, where, sizeof where),
			 (unsigned long long)(er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0));
		print_callers(c);
		if (er->ExceptionCode == 0xc0000374)
			heap_report(er);
		host_exit(4);
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

/* --- ホストのスタック ------------------------------------------------------------------------
 * XNU は自分のカーネルのスタック (16KB) の上で走る。そこから Windows の API (WriteFile、MapViewOfFile3 など。SEH を
 * 使うものは 6.5KB ほど積む、実験 E6) を呼ぶと足りなくなるので、ホストの取り決めの関数と例外の処理の本体は、ホスト用の
 * スタックに移ってから走らせる。移る間は TEB のスタックの範囲もホスト用のスタックにし、戻るときに元に戻す。
 * スタックは CPU ごと (hcpu の stack)
 */

/* fn(arg) をホストのスタック [lo, lo + HOST_STACK_SIZE) で呼ぶ (MS の呼び出しの取り決め: rcx = fn、rdx = arg、r8 = lo) */
void run_on_host_stack(void (*fn)(void *), void *arg, uint8_t *lo);
__asm__(".text\n"
	".globl run_on_host_stack\n"
	"run_on_host_stack:\n"
	"	pushq %rbp\n"
	"	movq %rsp, %rbp\n"
	"	pushq %gs:0x8\n"		/* TEB の StackBase */
	"	pushq %gs:0x10\n"		/* TEB の StackLimit */
	"	movq %r8, %rax\n"
	"	movq %rax, %gs:0x10\n"
	"	addq $0x100000, %rax\n"
	"	movq %rax, %gs:0x8\n"
	"	movq %rax, %rsp\n"
	"	pushq %rbp\n"
	"	subq $0x28, %rsp\n"		/* shadow の 32 バイトと 16 バイト境界 */
	"	movq %rcx, %rax\n"
	"	movq %rdx, %rcx\n"
	"	call *%rax\n"
	"	addq $0x28, %rsp\n"
	"	popq %rbp\n"
	"	leaq -16(%rbp), %rsp\n"
	"	popq %gs:0x10\n"
	"	popq %gs:0x8\n"
	"	popq %rbp\n"
	"	ret\n");

/* 今の CPU のホストのスタックの上か (CPU でないスレッドは、もともと Windows のスタックの上なので 1) */
static int on_host_stack(void)
{
	int cpu = cur_cpu();
	if (cpu < 0)
		return 1;
	uint8_t *sp = (uint8_t *)__builtin_frame_address(0);
	return sp >= hcpu[cpu].stack && sp < hcpu[cpu].stack + HOST_STACK_SIZE;
}

/* ホストのスタックで走らせる取り決めの関数。op ごとに引数と戻り値を詰める */
/*
 * コンソールの入力 (host ops 版 8 の cons_getc)。標準入力を別のスレッドで読み、リングにためる。標準入力が
 * Windows のコンソールなら、行の編集とエコーを外す (XNU の tty が行の編集とエコーをする)
 */
static CRITICAL_SECTION cons_cs;
static unsigned char cons_ring[4096];
static unsigned cons_r, cons_w;

static DWORD WINAPI cons_reader(void *arg)
{
	(void)arg;
	HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
	for (;;) {
		unsigned char b[256];
		DWORD n = 0;
		if (!ReadFile(in, b, sizeof b, &n, NULL) || n == 0)
			return 0; /* 終わり (パイプが閉じた、標準入力が無い) */
		EnterCriticalSection(&cons_cs);
		for (DWORD i = 0; i < n; i++) {
			if (((cons_w + 1) % sizeof cons_ring) == cons_r)
				break; /* いっぱい: 捨てる */
			cons_ring[cons_w] = b[i];
			cons_w = (cons_w + 1) % sizeof cons_ring;
		}
		LeaveCriticalSection(&cons_cs);
	}
}

/*
 * 標準の入出力が Windows のコンソールなら、文字を UTF-8 にし、出力のエスケープシーケンス (busybox の行の編集が
 * 使う) を解釈させる。終わるときに元へ戻す (コード ページはコンソールに残るため)
 */
static UINT cons_old_cp, cons_old_outcp;
static DWORD cons_old_outmode, cons_old_inmode;
static int cons_changed, cons_in_changed;

static void cons_restore(void)
{
	if (cons_in_changed)
		SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), cons_old_inmode);
	if (!cons_changed)
		return;
	SetConsoleCP(cons_old_cp);
	SetConsoleOutputCP(cons_old_outcp);
	SetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), cons_old_outmode);
}

static void cons_setup(void)
{
	/* 入力: 行の編集とエコーを外す (XNU の tty が行の編集とエコーをする) */
	HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
	if (GetConsoleMode(in, &cons_old_inmode)) {
		cons_in_changed = 1;
		SetConsoleMode(in, (cons_old_inmode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT)) |
					   ENABLE_VIRTUAL_TERMINAL_INPUT);
	}
	atexit(cons_restore);
	HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
	if (!GetConsoleMode(out, &cons_old_outmode))
		return;
	cons_old_cp = GetConsoleCP();
	cons_old_outcp = GetConsoleOutputCP();
	cons_changed = 1;
	SetConsoleCP(CP_UTF8);
	SetConsoleOutputCP(CP_UTF8);
	SetConsoleMode(out, cons_old_outmode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
}

static int32_t cons_getc(void)
{
	int32_t c = -1;
	EnterCriticalSection(&cons_cs);
	if (cons_r != cons_w) {
		c = cons_ring[cons_r];
		cons_r = (cons_r + 1) % sizeof cons_ring;
	}
	LeaveCriticalSection(&cons_cs);
	return c;
}

enum { HC_WRITE, HC_TLS_SET, HC_HALT, HC_ADDR2SYM, HC_KMAP, HC_KUNMAP, HC_KPROTECT, HC_IDLE_WAIT,
       HC_UPROC_CREATE, HC_UPROC_DESTROY, HC_UMAP, HC_UUNMAP, HC_UPROTECT, HC_URUN, HC_UPOLL, HC_UTAKE, HC_UTHREAD_EXIT, HC_CONS_GETC,
       HC_UTC_TIME, HC_USTOP, HC_HFILE_READ, HC_UFREE, HC_UBUSY, HC_DISK_IO, HC_PAGE_PATCH, HC_CPU_START, HC_CPU_WAKE,
       HC_CODE_INGEST, HC_NET_SEND, HC_NVRAM_IO, HC_DISK_UNMAP, HC_SHADOW_OPEN, HC_SHADOW_SAME, HC_USHADOW_SYNC, HC_SMC_IO,
       HC_UGETREGS, HC_GPU_CFG, HC_SHARE_CALL, HC_CLIP_CALL, HC_UDBG_SITE, HC_BLOB_GET, HC_BLOB_PUT, HC_SHADOW_BAND,
       HC_UMAP_BATCH, HC_USHADOW_SYNC_UNITS, HC_PAGE_ORIG, HC_UA64, HC_COUNT };
static const char *const hc_names[HC_COUNT] = {"write", "tls_set", "halt", "addr2sym", "kmap", "kunmap", "kprotect",
	"idle_wait", "uproc_create", "uproc_destroy", "umap", "uunmap", "uprotect", "urun", "upoll", "utake", "uthread_exit",
	"cons_getc", "utc_time", "ustop", "hfile_read", "ufree", "ubusy", "disk_io", "page_patch", "cpu_start", "cpu_wake",
	"code_ingest", "net_send", "nvram_io", "disk_unmap", "shadow_open", "shadow_same", "ushadow_sync", "smc_io", "ugetregs", "gpu_cfg",
	"share_call", "clip_call", "udbg_site", "blob_get", "blob_put", "shadow_band",
	"umap_batch", "ushadow_sync_units", "page_orig", "ua64"};

/* --nvram=ファイル: 再起動しても消えない NVRAM の像 (版 22) */
static const char *nvram_path;
/* --smc-keys=ファイル: SMC を真似る (版 25。hostsmc.h) */
static int smc_present;
/*
 * --smbios=ファイル: 機種の情報 (版 28。internal/design/smbios.md)。利用者の Mac の値 (tools/smbios-extract.py の出力) を
 * 読んで、そのまま arch 層に渡す。値は記録に出さない (項目の数だけ)
 */
static char *smbios_kv;

static int smbios_load(const char *path, char *err, size_t errlen)
{
	HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		snprintf(err, errlen, "--smbios のファイルを開けない: %s (エラー %lu)", path, GetLastError());
		return -1;
	}
	LARGE_INTEGER sz;
	DWORD got = 0;
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (64 << 10)) {
		CloseHandle(h);
		snprintf(err, errlen, "--smbios のファイルの大きさがおかしい (64KB まで): %s", path);
		return -1;
	}
	char *buf = malloc((size_t)sz.QuadPart + 1);
	if (!buf || !ReadFile(h, buf, (DWORD)sz.QuadPart, &got, NULL) || got != (DWORD)sz.QuadPart) {
		CloseHandle(h);
		free(buf);
		snprintf(err, errlen, "--smbios のファイルを読めない: %s", path);
		return -1;
	}
	CloseHandle(h);
	buf[got] = 0;
	int n = 0;
	for (char *p = buf; *p;) {
		char *e = strchr(p, '\n');
		if (*p != '#' && *p != '\n' && *p != '\r' && memchr(p, '=', e ? (size_t)(e - p) : strlen(p)))
			n++;
		if (!e)
			break;
		p = e + 1;
	}
	if (memchr(buf, 0, got)) {
		free(buf);
		snprintf(err, errlen, "--smbios のファイルが文字の行でない: %s", path);
		return -1;
	}
	smbios_kv = buf;
	log_line("SMBIOS: 機種の情報のファイルから %d 項目 (値は記録に出さない)", n);
	return 0;
}

static int32_t nvram_io(uint32_t write, void *buf, uint32_t len)
{
	if (!write) {
		HANDLE h = CreateFileA(nvram_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (h == INVALID_HANDLE_VALUE)
			return -1; /* 初めての起動 */
		LARGE_INTEGER sz;
		DWORD got = 0;
		int ok = GetFileSizeEx(h, &sz) && sz.QuadPart == len && ReadFile(h, buf, len, &got, NULL) && got == len;
		CloseHandle(h);
		if (!ok)
			eprintf("ydkd-xnu: --nvram のファイルが壊れている (使わない): %s\n", nvram_path);
		return ok ? 0 : -1;
	}
	/* 書きかけで止まっても前の中身が残るように、隣に書いてから置き換える */
	char tmp[MAX_PATH * 2 + 8];
	if ((size_t)snprintf(tmp, sizeof tmp, "%s.tmp", nvram_path) >= sizeof tmp)
		return -1;
	HANDLE h = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return -1;
	DWORD w = 0;
	int ok = WriteFile(h, buf, len, &w, NULL) && w == len && FlushFileBuffers(h);
	CloseHandle(h);
	if (!ok || !MoveFileExA(tmp, nvram_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
		DeleteFileA(tmp);
		return -1;
	}
	return 0;
}

/* YDK_PERF: CPU ごと、取り決めごとの回数と時間 (rdtsc)。最後の欄は XNU のスレッドの例外 (VEH) */
#define PERF_VEH HC_COUNT
static struct perf_hc {
	uint64_t n, tsc, lock_tsc, bytes;
} perf_hc[YDK_MAX_CPUS][HC_COUNT + 1];
/* YDK_PERF: idle_wait の内訳 (CPU ごと) */
#define IDLE_HIST 9
static const char *const idle_hist_names[IDLE_HIST] = {"<1ms", "1-2ms", "2-5ms", "5-10ms", "10-16ms", "16-50ms",
	"50-200ms", "200ms-1s", ">=1s"};
static struct perf_idle {
	uint64_t n, n_inf, n_early, n_spin_hit, n_block, n_timeout, n_wake_cpu, n_wake_trap, n_short;
	uint64_t spin_tsc, block_tsc, req_ns_timed, over_tsc;
	uint64_t req_hist[IDLE_HIST], over_hist[IDLE_HIST];
} perf_idle[YDK_MAX_CPUS];
/* VEH の内訳: 0 カーネルのページフォルト (kernel_trap へ)、1 特権命令の真似、2 そのほか */
static uint64_t perf_veh_kind[YDK_MAX_CPUS][3];
/* CPU 役のスレッドが走り始めた時刻 (rdtsc) */
static uint64_t perf_cpu_t0[YDK_MAX_CPUS];

static int idle_bucket(uint64_t ns)
{
	static const uint64_t lim[IDLE_HIST - 1] = {1000000, 2000000, 5000000, 10000000, 16000000, 50000000, 200000000,
		1000000000};
	int i = 0;
	while (i < IDLE_HIST - 1 && ns >= lim[i])
		i++;
	return i;
}

/* YDK_IDLE_CLAIM=1: idle の見張りから戻る CPU が取った mailbox の数 (HC_IDLE_WAIT) */
static volatile LONG idle_claimed;

/* 最後にコンソールに出した時刻 (--stall の見張り) */
static volatile ULONGLONG last_out_ms;

/*
 * コンソール (標準出力) は別のスレッドで書く。HC_WRITE は溜めるだけ。標準出力はふつう drive.py などのパイプで、読む側が
 * 遅れると WriteFile が待ち、呼んだゲストの CPU のスレッドが止まる (g9c の起動の 23〜33 秒に 5,755 回で 16.8 秒、
 * 1 回 2.9 ms。arch 層の serial_putc は錠を持ったまま書くので、ほかの CPU もその間回る)。溜めがあふれる時だけ待つ
 * (捨てない)。終わる時 (host_exit、main から戻る) に書き切る
 */
#define COUT_SIZE (8u << 20)
#define COUT_MARKS 4096 /* 溜めた時刻の印 (書くまでの遅れを測る。あふれたら印を付けないだけ) */
static char *cout_buf;
static uint64_t cout_r, cout_w; /* 読んだ / 溜めたバイトの通し番号 */
static SRWLOCK cout_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE cout_data = CONDITION_VARIABLE_INIT, cout_room = CONDITION_VARIABLE_INIT;
static struct {
	uint64_t end, tsc;
} cout_mark[COUT_MARKS];
static unsigned cout_mr, cout_mw;
static uint64_t cout_hiwat, cout_full_waits, cout_max_delay_tsc, cout_writes;

static DWORD WINAPI cout_thread(void *arg)
{
	(void)arg;
	HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
	AcquireSRWLockExclusive(&cout_lock);
	for (;;) {
		while (cout_r == cout_w)
			SleepConditionVariableSRW(&cout_data, &cout_lock, INFINITE, 0);
		uint64_t r = cout_r;
		size_t off = (size_t)(r % COUT_SIZE), n = (size_t)(cout_w - r);
		if (n > COUT_SIZE - off)
			n = COUT_SIZE - off;
		ReleaseSRWLockExclusive(&cout_lock);
		DWORD w;
		(void)WriteFile(out, cout_buf + off, (DWORD)n, &w, NULL); /* 書けなくても進める (読む側がいない時など) */
		uint64_t now = __rdtsc();
		AcquireSRWLockExclusive(&cout_lock);
		cout_r = r + n;
		cout_writes++;
		while (cout_mr != cout_mw && cout_mark[cout_mr % COUT_MARKS].end <= cout_r) {
			uint64_t d = now - cout_mark[cout_mr % COUT_MARKS].tsc;
			if (d > cout_max_delay_tsc)
				cout_max_delay_tsc = d;
			cout_mr++;
		}
		WakeAllConditionVariable(&cout_room);
	}
	return 0;
}

static void cout_start(void)
{
	cout_buf = VirtualAlloc(NULL, COUT_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	HANDLE t = cout_buf ? CreateThread(NULL, 0, cout_thread, NULL, 0, NULL) : NULL;
	if (!t) {
		if (cout_buf)
			VirtualFree(cout_buf, 0, MEM_RELEASE);
		cout_buf = NULL; /* 溜めずにその場で書く (前の形) */
		return;
	}
	CloseHandle(t);
}

static void cout_put(const char *p, size_t n)
{
	if (!cout_buf) {
		DWORD w;
		WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), p, (DWORD)n, &w, NULL);
		return;
	}
	AcquireSRWLockExclusive(&cout_lock);
	while (n) {
		while (cout_w - cout_r == COUT_SIZE) {
			cout_full_waits++;
			SleepConditionVariableSRW(&cout_room, &cout_lock, INFINITE, 0);
		}
		size_t off = (size_t)(cout_w % COUT_SIZE), k = (size_t)(COUT_SIZE - (cout_w - cout_r));
		if (k > n)
			k = n;
		if (k > COUT_SIZE - off)
			k = COUT_SIZE - off;
		memcpy(cout_buf + off, p, k);
		cout_w += k;
		p += k;
		n -= k;
	}
	if (cout_w - cout_r > cout_hiwat)
		cout_hiwat = cout_w - cout_r;
	if (cout_mw - cout_mr < COUT_MARKS) {
		cout_mark[cout_mw % COUT_MARKS].end = cout_w;
		cout_mark[cout_mw % COUT_MARKS].tsc = __rdtsc();
		cout_mw++;
	}
	ReleaseSRWLockExclusive(&cout_lock);
	WakeConditionVariable(&cout_data);
}

/* 溜めた分を書き切るまで待つ (読む側が止まっていても ms で諦める) */
static void cout_flush(DWORD ms)
{
	if (!cout_buf)
		return;
	ULONGLONG end = GetTickCount64() + ms;
	AcquireSRWLockExclusive(&cout_lock);
	while (cout_r != cout_w) {
		ULONGLONG now = GetTickCount64();
		if (now >= end)
			break;
		SleepConditionVariableSRW(&cout_room, &cout_lock, (DWORD)(end - now), 0);
	}
	ReleaseSRWLockExclusive(&cout_lock);
}

static void cout_flush_atexit(void)
{
	cout_flush(3000);
}

/*
 * ユーザーのプロセス (ydkproc) がトラップを渡したときに鳴らすイベント (自動で戻る)。止まっている CPU のどれか 1 つが
 * 起きて受け取る
 */
static HANDLE wake_event;
/*
 * ユーザーのプロセスの表 (uproc.c) を触る取り決めは、読みの区間に入る (uproc_read_enter。CPU のスレッドは CPU ごとの数、
 * ほかは表の錠を共有で。CPU をまたいで並んで走る。
 * 同じ ydkproc の枠の取り合いは uproc.c が ydkproc ごとの錠で 1 つずつにする)。umap / uunmap / uprotect は arch 層が
 * pmap ごとの錠の中で呼ぶ (同じ ydkproc には 1 つずつ。ydkproc を作る / 消すのとは重ならない) ので除く。作る / 消すは、
 * 時間のかかる所で錠を外すので uproc.c が自分で (排他で) 取る
 */
static DWORD WINAPI cpu_thread(void *arg);
struct host_call {
	int op;
	uint64_t a, b, c, d, e;
	int64_t ret;
};

/* p が call 命令の直後 (戻り先) に見えるか: E8 rel32、FF /2 (間接の call。ModRM と SIB、変位の長さは 2〜7 バイト) */
static int looks_like_ret(const uint8_t *p)
{
	if (!readable(p - 7, 7))
		return 0;
	if (p[-5] == 0xe8)
		return 1;
	for (int n = 2; n <= 7; n++)
		if (p[-n] == 0xff && (p[-n + 1] & 0x38) == 0x10)
			return 1;
	return 0;
}

/*
 * panic の時: ほかの CPU のスレッドが何をしていたかを出す (todo の smphang。mp_rendezvous に応えない CPU は panic しない
 * ので、XNU の panic の文には出てこない)。止めている間は記録を書かず (止めたスレッドが stderr や heap の錠を持って
 * いると固まる)、rip と呼んだ所の鎖を写してすぐ戻してから書く。取り決めの中の CPU は、入った時の XNU の枠からたどる
 */
static void panic_dump_cpus(int self)
{
	for (unsigned k = 0; k < ncpus; k++) {
		if ((int)k == self || !hcpu[k].thread)
			continue;
		CONTEXT ck = {.ContextFlags = CONTEXT_FULL};
		uint64_t ret[20];
		int nret = 0;
		if (SuspendThread(hcpu[k].thread) == (DWORD)-1) {
			log_line("CPU %u: スレッドを止められない", k);
			continue;
		}
		BOOL ok = GetThreadContext(hcpu[k].thread, &ck);
		int op = hcpu[k].cur_op;
		LONG idle = hcpu[k].idle, kick = hcpu[k].kick;
		uint64_t gfp = hcpu[k].guest_fp, leaf = 0;
		if (ok && op >= 0 && readable((const void *)(uintptr_t)gfp, 8 * 34)) {
			/*
			 * 取り決めを呼んだ XNU の関数 (例 ydk_cpu_halt) は枠を作らない取り決めの口を通るので鎖に出ない。host_call の
			 * 枠の上のスタックで最初に見つかる、XNU のコードの中で call 命令の直後の番地を、その戻り先の候補にする
			 * (取り決めの口は SysV から Windows の呼び方へ移る時に xmm と rdi、rsi を積むので、データを指す値が混じる)
			 */
			const uint64_t *q = (const uint64_t *)(uintptr_t)gfp;
			for (int i = 2; i < 34 && !leaf; i++) {
				const uint8_t *v = (const uint8_t *)(uintptr_t)q[i];
				if (((v >= img.base && v < img.base + img.size) || in_kext_code(v)) && looks_like_ret(v))
					leaf = q[i];
			}
		}
		if (ok) {
			const uint64_t *fp = (const uint64_t *)(uintptr_t)(op >= 0 ? gfp : ck.Rbp);
			for (int i = 0; i < 24 && nret < 20 && fp && readable(fp, 16); i++) {
				ret[nret++] = fp[1];
				if (fp[0] <= (uint64_t)(uintptr_t)fp)
					break;
				fp = (const uint64_t *)(uintptr_t)fp[0];
			}
		}
		ResumeThread(hcpu[k].thread);
		if (!ok) {
			log_line("CPU %u: スレッドの状態を読めない", k);
			continue;
		}
		uint64_t off = 0;
		char where[160];
		const char *s = kload_addr2sym(&img, (void *)ck.Rip, &off);
		if (s)
			snprintf(where, sizeof where, "%s+%#llx", s, (unsigned long long)off);
		else if (in_kext_code((const uint8_t *)ck.Rip))
			describe_ip((const uint8_t *)ck.Rip, where, sizeof where);
		else
			snprintf(where, sizeof where, "XNU の外 %#llx", (unsigned long long)ck.Rip);
		log_line("CPU %u: rip %s、%s%s%s、idle %ld kick %ld", k, where, op >= 0 ? "取り決めの中 " : "XNU の中",
			 op >= 0 && op < HC_COUNT ? hc_names[op] : "", op == HC_HALT ? " (panic で止まった)" : "", (long)idle,
			 (long)kick);
		if (leaf) {
			off = 0;
			s = kload_addr2sym(&img, (void *)(uintptr_t)leaf, &off);
			if (s)
				snprintf(where, sizeof where, "%s+%#llx", s, (unsigned long long)off);
			else
				describe_ip((const uint8_t *)(uintptr_t)leaf, where, sizeof where);
			log_line("  取り決めを呼んだ所 (スタックから拾った候補): %s", where);
		}
		int unknown = 0;
		for (int i = 0; i < nret; i++) {
			off = 0;
			s = kload_addr2sym(&img, (void *)(uintptr_t)ret[i], &off);
			if (s)
				snprintf(where, sizeof where, "%s+%#llx", s, (unsigned long long)off);
			else if (in_kext_code((const uint8_t *)(uintptr_t)ret[i]))
				describe_ip((const uint8_t *)(uintptr_t)ret[i], where, sizeof where);
			else if (++unknown <= 3) /* ホストの枠 (取り決めの入口) は飛ばして先へ */
				snprintf(where, sizeof where, "? %#llx", (unsigned long long)ret[i]);
			else
				break;
			log_line("  呼んだ所 %d: %s", i, where);
		}
	}
}

/*
 * 走っている間に全部の CPU の居場所を出す (hostinput.c の YDK_INPUT_WATCH から。入力がカーネルに届かないまま止まった時に、
 * カーネルが何をしていたかを見る)。panic の時と同じく、止めて写してすぐ戻してから書く
 */
void diag_dump_cpus(const char *why)
{
	log_line("CPU の様子 (%s)", why);
	panic_dump_cpus(-1);
}

static void host_dispatch_body(struct host_call *h);
static void host_dispatch(void *p)
{
	struct host_call *h = p;
	int cpu = cur_cpu();
	int prev = cpu >= 0 ? hcpu[cpu].cur_op : -1;
	int locked = 0, how = 0;
	uint64_t t0 = ydk_perf ? __rdtsc() : 0;
	switch (h->op) {
	case HC_URUN:
	case HC_USTOP:
	case HC_UPOLL:
	case HC_UTAKE:
	case HC_UTHREAD_EXIT:
	case HC_UFREE:
	case HC_UBUSY:
	case HC_UGETREGS:
	case HC_UA64:
		/* CPU のスレッドは CPU ごとの区間 (uproc.c の rd_sync)、ほかは共有の錠。upoll は全部の ydkproc を見るので 0 */
		how = uproc_read_enter(cpu, h->op == HC_UPOLL ? 0 : (int32_t)(uint32_t)h->a);
		locked = 1;
		break;
	}
	uint64_t t1 = ydk_perf ? __rdtsc() : 0;
	if (cpu >= 0)
		hcpu[cpu].cur_op = h->op;
	host_dispatch_body(h);
	if (cpu >= 0)
		hcpu[cpu].cur_op = prev;
	if (locked)
		uproc_read_exit(cpu, how);
	if (ydk_perf && cpu >= 0 && h->op >= 0 && h->op < HC_COUNT) {
		struct perf_hc *ph = &perf_hc[cpu][h->op];
		ph->n++;
		ph->tsc += __rdtsc() - t0;
		ph->lock_tsc += t1 - t0;
		/* 大きさの引数 (どの引数かは取り決めごと) */
		if (h->op == HC_UMAP)
			ph->bytes += h->d;
		else if (h->op == HC_UUNMAP || h->op == HC_UPROTECT || h->op == HC_KMAP)
			ph->bytes += h->c;
		else if (h->op == HC_KUNMAP || h->op == HC_KPROTECT)
			ph->bytes += h->b;
		else if (h->op == HC_DISK_IO)
			ph->bytes += h->e;
	}
}

static void host_dispatch_body(struct host_call *h)
{
	switch (h->op) {
	case HC_WRITE:
		last_out_ms = GetTickCount64();
		cout_put((const char *)(uintptr_t)h->a, (size_t)h->b);
		break;
	case HC_TLS_SET:
		TlsSetValue(cpu_tls, (void *)(uintptr_t)h->a);
		break;
	case HC_HALT:
		if ((int32_t)h->a == YDK_HALT_PANIC) {
			/*
			 * 複数の CPU が同時に panic する (mp_rendezvous の時間切れは待っていた CPU が全部)。最初の 1 つだけが
			 * ほかの CPU を書き出して終わらせ、後から来たものはここで待つ (終わるのは最初の 1 つの host_exit)
			 */
			if (InterlockedExchange(&panic_once, 1))
				for (;;)
					Sleep(INFINITE);
		}
		hostfb_dump();
		/* 電源を切る / 再起動 (reboot(2)。ゲストはファイルシステムを書き出した後): ディスクのファイルも書き出してから */
		if ((int32_t)h->a == YDK_HALT_POWEROFF) {
			hostdisk_flush();
			log_line("XNU が電源を切った (shutdown -h など)");
			host_exit(11);
		}
		if ((int32_t)h->a == YDK_HALT_RESTART) {
			hostdisk_flush();
			log_line("XNU が再起動を頼んだ (shutdown -r など)。ydkd-xnu は終わる (play.ps1 は起動し直す)");
			host_exit(12);
		}
		if ((int32_t)h->a == YDK_HALT_PANIC) {
			log_line("XNU が panic で止まった (cpu %d)。ほかの CPU:", cur_cpu());
			panic_dump_cpus(cur_cpu());
		} else
			log_line("XNU が止まった (%d)", (int)(int32_t)h->a);
		host_exit(6);
		break;
	case HC_ADDR2SYM: {
		uint64_t off = 0;
		const char *s = kload_addr2sym(&img, (const void *)(uintptr_t)h->a, &off);
		h->ret = 0;
		if (s && h->c) {
			snprintf((char *)(uintptr_t)h->b, (size_t)h->c, off ? "%s+%#llx" : "%s", s, (unsigned long long)off);
			h->ret = 1;
		} else if (h->c && in_kext_code((const uint8_t *)(uintptr_t)h->a)) {
			/*
			 * kext のコード: 「kext 名前@見出し+オフセット」(見張りのスレッドの一覧で kext の関数が「?」になって、どの
			 * kext で待っているかが分からなかった。internal/design/stalls.md の D)
			 */
			char kb[256];
			snprintf((char *)(uintptr_t)h->b, (size_t)h->c, "%s",
				 describe_ip((const uint8_t *)(uintptr_t)h->a, kb, sizeof kb));
			h->ret = 1;
		}
		break;
	}
	case HC_KMAP:
		h->ret = physmem_kmap(h->a, h->b, h->c, (uint32_t)h->d);
		break;
	case HC_KUNMAP:
		h->ret = physmem_kunmap(h->a, h->b);
		break;
	case HC_KPROTECT:
		h->ret = physmem_kprotect(h->a, h->b, (uint32_t)h->c);
		break;
	case HC_UPROC_CREATE:
		h->ret = h->a ? uproc_create_ex((uint32_t)h->a) : uproc_create();
		break;
	case HC_UPROC_DESTROY:
		uproc_destroy((int32_t)h->a);
		break;
	case HC_UMAP:
		h->ret = uproc_map((int32_t)h->a, h->b, h->c, h->d, (uint32_t)h->e);
		break;
	case HC_UMAP_BATCH:
		h->ret = uproc_map_batch((int32_t)h->a, (const struct ydk_umap_ent *)(uintptr_t)h->b, (uint32_t)h->c, (uint32_t)h->d);
		break;
	case HC_UUNMAP:
		h->ret = uproc_unmap((int32_t)h->a, h->b, h->c);
		break;
	case HC_UPROTECT:
		h->ret = uproc_protect((int32_t)h->a, h->b, h->c, (uint32_t)h->d);
		break;
	case HC_URUN:
		h->ret = uproc_run((int32_t)h->a, (int32_t *)(uintptr_t)h->b, (const struct ydk_uregs *)(uintptr_t)h->c);
		break;
	case HC_USTOP:
		h->ret = uproc_stop((int32_t)h->a, (int32_t)h->b, (struct ydk_uregs *)(uintptr_t)h->c);
		break;
	case HC_HFILE_READ:
		h->ret = (uint64_t)(int64_t)hostfs_read((uint32_t)h->a, h->b, (void *)(uintptr_t)h->c, h->d);
		break;
	case HC_UFREE:
		h->ret = (uint64_t)(int64_t)uproc_range_free((int32_t)h->a, h->b, h->c);
		break;
	case HC_UBUSY:
		h->ret = (uint64_t)(int64_t)uproc_busy((int32_t)h->a, (uint64_t *)(uintptr_t)h->b, (uint32_t)h->c);
		break;
	case HC_PAGE_PATCH:
		h->ret = hostfs_page_patch(h->a, h->b, h->c);
		break;
	case HC_PAGE_ORIG:
		h->ret = hostfs_page_orig(h->a, h->b, (uint32_t)h->c, (uint32_t)h->d);
		break;
	case HC_CODE_INGEST:
		if ((uint32_t)h->a == YDK_INGEST_AUDIO) {
			h->ret = hostaudio_call((uint32_t)h->b, (uint32_t)h->c, h->d, h->e);
			break;
		}
		h->ret = hostfs_code_ingest((uint32_t)h->a, h->b, h->c, h->d, h->e);
		break;
	case HC_DISK_IO:
		h->ret = (int64_t)hostdisk_io((uint32_t)h->a, (uint32_t)(h->b & 1), h->c, h->d, h->e);
		break;
	case HC_UPOLL:
		h->ret = uproc_poll((struct ydk_uevent *)(uintptr_t)h->a);
		break;
	case HC_UTAKE:
		h->ret = uproc_take((int32_t)h->a, (int32_t)h->b, (struct ydk_uevent *)(uintptr_t)h->c);
		break;
	case HC_CONS_GETC:
		h->ret = cons_getc();
		break;
	case HC_UTC_TIME: {
		/* FILETIME (1601 年からの 100 ナノ秒) を 1970 年からに */
		FILETIME ft;
		GetSystemTimePreciseAsFileTime(&ft);
		uint64_t t = (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - 116444736000000000ull;
		*(uint64_t *)(uintptr_t)h->a = t / 10000000u;
		*(uint32_t *)(uintptr_t)h->b = (uint32_t)(t % 10000000u) * 100u;
		break;
	}
	case HC_UTHREAD_EXIT:
		uproc_thread_exit((int32_t)h->a, (int32_t)h->b);
		break;
	case HC_IDLE_WAIT: {
		/* ミリ秒に切り上げる。時間切れなしは INFINITE (見張りが固まりとして名指しする) */
		DWORD ms = h->a == UINT64_MAX ? INFINITE : (DWORD)((h->a + 999999) / 1000000 > 0x7fffffff ? 0x7fffffff : (h->a + 999999) / 1000000);
		struct hcpu *hc = &hcpu[cur_cpu()];
		struct perf_idle *pi = &perf_idle[cur_cpu()];
		uint64_t it0 = ydk_perf ? __rdtsc() : 0;
		LARGE_INTEGER idle_t0;
		QueryPerformanceCounter(&idle_t0);
		if (ydk_perf) {
			pi->n++;
			if (h->a == UINT64_MAX)
				pi->n_inf++;
			else
				pi->req_hist[idle_bucket(h->a)]++;
		}
		/* 起こす側 (cpu_wake) は kick を立ててから idle を見る。こちらは idle を立ててから kick を見る (取りこぼさない) */
		InterlockedExchange(&hc->idle, 1);
		if (InterlockedExchange(&hc->kick, 0)) {
			InterlockedExchange(&hc->idle, 0);
			pi->n_early += ydk_perf ? 1 : 0;
			break;
		}
		/*
		 * 眠る前に、ユーザーのプロセスのトラップ (mailbox の数が変わる) を少しの間、空回りで待つ。空回りの間は ydkproc が
		 * wake_event を鳴らさないので、終わってから数を読み直す (ushared.h の YDK_SPIN_US)。空回りしている CPU の数を
		 * 数える (どれか 1 つでも空回りしていれば、ydkproc は鳴らさない)
		 */
		volatile int32_t *mbc = uproc_mailbox();
		/* 環境変数 YDK_IDLESPIN_US=µs: この空回りの長さ (既定 YDK_SPIN_US。0 で空回りせずにすぐ眠る。todo の simcpu の切り分け、12-13) */
		static int64_t idle_spin_us = -1;
		if (idle_spin_us < 0) {
			const char *e = getenv("YDK_IDLESPIN_US");
			idle_spin_us = e && *e ? atoi(e) : YDK_SPIN_US;
		}
		/*
		 * 環境変数 YDK_IDLE_SPINNERS=N (12-13、todo の simcpu): 同時に見張る CPU を N 個までにする (既定 0 は上限なし)。1 つの
		 * トラップを受け取るのは 1 個だけなのに、idle に入る CPU がどれも ydk_spin_us 見張ってから眠るので、vCPU の数に
		 * 比例して空回りが増えた (iOS シミュレーターの起動の区間で、vCPU 12 個は idle の空回り 99.7 秒、6 個は 6.0 秒。
		 * -Perf の 231503 と 231808)。上限を超えた CPU は見張らずに眠る (見張りがいなければ ydkproc が wake_event で 1 個起こす)
		 */
		static int idle_spinners = -1;
		if (idle_spinners < 0) {
			const char *e = getenv("YDK_IDLE_SPINNERS");
			idle_spinners = e && *e ? atoi(e) : 0;
		}
		if (mbc && idle_spin_us > 0 && (idle_spinners <= 0 || mbc[1] < idle_spinners)) {
			volatile int32_t *spin = mbc + 1;
			/*
			 * 比べる数は、最後に受け取った時の数 (uproc_poll_seen)。ここで読み直すと、受け取った後で届いたトラップが
			 * ydkproc から見て「空回り中なので鳴らさない」と重なった時に、数が変わらないまま眠って取りこぼす
			 */
			int32_t seen = uproc_poll_seen;
			InterlockedIncrement((volatile LONG *)spin);
			LARGE_INTEGER f, t0, t;
			QueryPerformanceFrequency(&f);
			QueryPerformanceCounter(&t0);
			int64_t limit = f.QuadPart * idle_spin_us / 1000000;
			if (h->a != UINT64_MAX && (int64_t)(h->a * (uint64_t)f.QuadPart / 1000000000u) < limit)
				limit = (int64_t)(h->a * (uint64_t)f.QuadPart / 1000000000u);
			/*
			 * ほかの CPU が自分のスレッドのトラップを待っている間 (kernel_taking) は、数が変わっても起きない (その CPU
			 * が受け取ると utake が uproc_poll_seen を進める。自分のものでなければその CPU が upoll する)。比べる数は
			 * そのたびに uproc_poll_seen を読み直す
			 */
			volatile int32_t *taking = mbc + 2;
			/*
			 * 環境変数 YDK_IDLE_CLAIM=1 (12-13、todo の simcpu): 数が変わった時に戻る CPU を、変わった数ごとに 1 つにする
			 * (idle_claimed を cmpxchg で進めた CPU だけ)。前は見張っている CPU が全部同時に戻り、1 つだけがトラップを受け取って、
			 * 残りは仕事を探しにスケジューラーのロック (チケット順) を取って idle に戻っていた (トラップ 1 つで idle の vCPU が
			 * 全部起きる。vCPU 12 個の iOS シミュレーターの起動で、ロックの待ちの大部分が processor_idle → thread_select と
			 * 起こした先の thread_setrun。YDK_PROFILE=mark の 225502)
			 */
			static int idle_claim = -1;
			if (idle_claim < 0) {
				const char *e = getenv("YDK_IDLE_CLAIM");
				idle_claim = e && *e == '1';
			}
			int claimed = 0;
			do {
				YieldProcessor();
				QueryPerformanceCounter(&t);
				int32_t cnow = *mbc;
				if (cnow != seen && *taking == 0) {
					if (!idle_claim)
						break;
					LONG old = idle_claimed;
					if ((int32_t)(cnow - old) > 0 && InterlockedCompareExchange(&idle_claimed, cnow, old) == old) {
						claimed = 1;
						break;
					}
				}
				seen = uproc_poll_seen;
			} while (!hc->kick && t.QuadPart - t0.QuadPart < limit);
			InterlockedDecrement((volatile LONG *)spin);
			/*
			 * 見張りを下ろした後: 取った CPU は戻る。取る形では、ほかの CPU が取った分では戻らない (その CPU が受け取る)。
			 * ただし、誰も取っていない新しい数 (下ろした後に届いたもの) は取ってから戻る (取れなければ眠る。ydkproc は見張りが
			 * 0 になったのを見て wake_event を鳴らす)
			 */
			int arrived;
			if (!idle_claim) {
				arrived = *mbc != uproc_poll_seen;
			} else {
				arrived = claimed;
				int32_t cnow = *mbc;
				LONG old = idle_claimed;
				if (!arrived && cnow != uproc_poll_seen && (int32_t)(cnow - old) > 0 &&
				    InterlockedCompareExchange(&idle_claimed, cnow, old) == old)
					arrived = 1;
			}
			if (arrived || InterlockedExchange(&hc->kick, 0)) {
				InterlockedExchange(&hc->idle, 0);
				if (ydk_perf) {
					pi->n_spin_hit++;
					pi->spin_tsc += __rdtsc() - it0;
				}
				break; /* 届いた */
			}
		}
		/*
		 * 環境変数 YDK_IDLE_SHORT_US=µs (既定 0 は使わない。--a64 の時は 250): 頼まれた時間がこれより短ければ、眠らずに時刻まで見張る。下の
		 * WaitForMultipleObjects は 1 ms 刻みなので、10〜200 µs の待ちが 1〜2 ms になっていた。XNU の mutex_pause (VM の錠がぶつかった時に少し
		 * 待ってやり直す) がこの長さで、fork の直後に親と子が同じページを写す時によく当たる (27.3 の fork 1 回で平均 2 ms。2026-12-22)
		 */
		static int64_t idle_short_ns = -1;
		if (idle_short_ns < 0) {
			const char *e = getenv("YDK_IDLE_SHORT_US");
			idle_short_ns = e && *e ? (int64_t)atoi(e) * 1000 : 0;
		}
		if (idle_short_ns > 0 && h->a <= (uint64_t)idle_short_ns) {
			LARGE_INTEGER f, t;
			QueryPerformanceFrequency(&f);
			QueryPerformanceCounter(&t);
			const int64_t end = idle_t0.QuadPart + (int64_t)(h->a * (uint64_t)f.QuadPart / 1000000000u);
			/* 起こされたか、見張りの CPU がいない間にトラップが届いたら、時刻の前でも戻る (呼んだ側が見直すので、早く戻るのは構わない) */
			while (t.QuadPart < end && !hc->kick && !(mbc && mbc[1] == 0 && mbc[2] == 0 && *mbc != uproc_poll_seen)) {
				YieldProcessor();
				QueryPerformanceCounter(&t);
			}
			InterlockedExchange(&hc->idle, 0);
			InterlockedExchange(&hc->kick, 0);
			if (ydk_perf) {
				pi->n_short++;
				pi->spin_tsc += __rdtsc() - it0;
			}
			break;
		}
		uint64_t it1 = ydk_perf ? __rdtsc() : 0;
		/*
		 * 環境変数 YDK_IDLE_HIRES=1 (--a64 の時の既定。2026-12-25): 上より長く 50 ms までの待ちは、CPU ごとの高い分解能のタイマーで起きる。ms に切り上げて
		 * WaitForMultipleObjects の時間切れで待つと、1.2 ms の頼みが平均 0.9 ms、悪いと 1.6 ms 遅れた。このタイマーは平均 0.3 ms 遅れるので、その分だけ
		 * 早く頼む。早く起きすぎたら、XNU の idle がもう一度来て、残りは上の短い待ちで合わせる
		 */
		static int hires = -1;
		if (hires < 0) {
			const char *e = getenv("YDK_IDLE_HIRES");
			hires = e && *e == '1';
		}
		HANDLE ws[3] = {hc->wake, wake_event, NULL};
		DWORD nws = 2;
		if (hires && h->a > (uint64_t)(idle_short_ns > 0 ? idle_short_ns : 0) && h->a <= 50000000) {
			static __thread HANDLE ht;
			static __thread int ht_bad;
			if (!ht && !ht_bad) {
				ht = CreateWaitableTimerExW(NULL, NULL, 2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
				ht_bad = !ht;
			}
			LARGE_INTEGER due = {.QuadPart = -(LONGLONG)((h->a > 400000 ? h->a - 300000 : 100000) / 100)};
			if (ht && SetWaitableTimer(ht, &due, 0, NULL, NULL, FALSE)) {
				ws[2] = ht;
				nws = 3;
				ms = INFINITE;
			}
		}
		DWORD wr = WaitForMultipleObjects(nws, ws, FALSE, ms);
		if (wr == WAIT_OBJECT_0 + 2)
			wr = WAIT_TIMEOUT;
		InterlockedExchange(&hc->idle, 0);
		InterlockedExchange(&hc->kick, 0);
		if (wr == WAIT_OBJECT_0 + 1)
			uproc_last_wake = __rdtsc(); /* ushared.h の版 5 から往復の時間は rdtsc */
		if (ydk_perf) {
			uint64_t it2 = __rdtsc();
			pi->n_block++;
			pi->spin_tsc += it1 - it0;
			pi->block_tsc += it2 - it1;
			if (wr == WAIT_TIMEOUT) {
				/* 頼まれた時間より長く眠った分 (Windows の待ちの時間切れは既定で 15.6 ms 刻み) */
				double tpu = perf_tsc_per_us();
				uint64_t want = (uint64_t)((double)h->a / 1000.0 * tpu);
				uint64_t got = it2 - it0;
				pi->n_timeout++;
				pi->req_ns_timed += h->a;
				if (got > want) {
					pi->over_tsc += got - want;
					pi->over_hist[idle_bucket((uint64_t)((double)(got - want) * 1000.0 / tpu))]++;
				} else {
					pi->over_hist[0]++;
				}
			} else if (wr == WAIT_OBJECT_0) {
				pi->n_wake_cpu++;
			} else if (wr == WAIT_OBJECT_0 + 1) {
				pi->n_wake_trap++;
			}
		}
		break;
	}
	case HC_CPU_START: {
		/* CPU のスレッドを作る (スタックは XNU の CPU 0 と同じく全部コミットする。最初のスレッドに移るまで使う) */
		uint32_t cpu = (uint32_t)h->a;
		h->ret = -1;
		if (cpu == 0 || cpu >= ncpus || hcpu[cpu].thread)
			break;
		hcpu[cpu].cpu_data = h->b;
		hcpu[cpu].entry = (void (YDK_SYSV *)(uint32_t))(uintptr_t)h->c;
		hcpu[cpu].thread = CreateThread(NULL, 1u << 20, cpu_thread, (void *)(uintptr_t)cpu, 0, &hcpu[cpu].tid);
		if (hcpu[cpu].thread)
			h->ret = 0;
		break;
	}
	case HC_CPU_WAKE: {
		uint32_t cpu = (uint32_t)h->a;
		if (cpu >= ncpus)
			break;
		InterlockedExchange(&hcpu[cpu].kick, 1);
		if (hcpu[cpu].idle)
			SetEvent(hcpu[cpu].wake);
		break;
	}
	case HC_NET_SEND:
		/* 送る輪に写して、ネットワークの受け持ちのスレッドを起こすだけ (uproc の錠は取らない) */
		h->ret = hostnet_send(h->a, (uint32_t)h->b);
		break;
	case HC_NVRAM_IO:
		h->ret = nvram_io((uint32_t)h->a, (void *)(uintptr_t)h->b, (uint32_t)h->c);
		break;
	case HC_DISK_UNMAP:
		h->ret = hostdisk_unmap((uint32_t)h->a, h->b, h->c);
		break;
	case HC_SHADOW_OPEN:
		h->ret = shadow_open((const uint8_t *)(uintptr_t)h->a, h->d, (struct ydk_shadow_page *)(uintptr_t)h->b,
				     (uint64_t *)(uintptr_t)h->c);
		break;
	case HC_SHADOW_SAME:
		h->ret = shadow_same((int32_t)h->a, h->b, h->c);
		break;
	case HC_SMC_IO:
		h->ret = hostsmc_io((uint32_t)h->a, (uint32_t)h->b, (uint32_t)h->c);
		break;
	case HC_UGETREGS:
		h->ret = uproc_getregs((int32_t)h->a, (int32_t)h->b, (struct ydk_uregs *)(uintptr_t)h->c);
		break;
	case HC_UA64:
		h->ret = uproc_a64((int32_t)h->a, (int32_t)h->b, (struct ydk_a64_regs *)(uintptr_t)h->c, (uint32_t)h->d);
		break;
	case HC_SHARE_CALL:
		h->ret = hostshare_call((struct ydk_share_req *)(uintptr_t)h->a);
		break;
	case HC_UDBG_SITE:
		h->ret = uproc_dbg_site((int32_t)h->a, h->b, h->c);
		break;
	case HC_BLOB_GET:
		h->ret = hostfs_blob_get((const char *)(uintptr_t)h->a, (void *)(uintptr_t)h->b, h->c);
		break;
	case HC_BLOB_PUT:
		h->ret = hostfs_blob_put((const char *)(uintptr_t)h->a, (const void *)(uintptr_t)h->b, h->c);
		break;
	case HC_SHADOW_BAND:
		h->ret = shadow_band((int32_t)(uint32_t)h->a, h->b, h->c, (uint32_t)(h->a >> 32), h->d);
		break;
	case HC_CLIP_CALL:
		h->ret = hostclip_call((uint32_t)h->a, (char *)(uintptr_t)h->b, h->c, (uint64_t *)(uintptr_t)h->d);
		break;
	case HC_GPU_CFG:
		if (h->a) {
			hostgpu_cfg_write((uint32_t)h->b, (int)h->c, (uint32_t)h->d);
			h->ret = 0;
		} else {
			h->ret = hostgpu_cfg_read((uint32_t)h->b, (int)h->c);
		}
		break;
	case HC_USHADOW_SYNC:
		h->ret = uproc_shadow_sync((int32_t)(uint32_t)h->a, (int32_t)(h->a >> 32), h->b, h->c, h->d,
					   (uint8_t *)(uintptr_t)h->e);
		break;
	case HC_USHADOW_SYNC_UNITS:
		h->ret = uproc_shadow_sync_units((const struct ydk_sh_units_req *)(uintptr_t)h->a);
		break;
	}
}

static int64_t host_call(int op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
	struct host_call h = {.op = op, .a = a, .b = b, .c = c, .d = d};
	if (on_host_stack()) {
		host_dispatch(&h);
	} else {
		struct hcpu *hc = &hcpu[cur_cpu()];
		hc->guest_fp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
		run_on_host_stack(host_dispatch, &h, hc->stack);
	}
	return h.ret;
}

/* --- ホストの取り決め (XNU の側から SysV で呼ばれる) ----------------------------------------- */
static void YDK_SYSV host_write(const char *buf, uint64_t len)
{
	host_call(HC_WRITE, (uint64_t)(uintptr_t)buf, len, 0, 0);
}

static void YDK_SYSV host_tls_set(uint64_t value)
{
	host_call(HC_TLS_SET, value, 0, 0, 0);
}

static void YDK_SYSV host_halt(int32_t code)
{
	host_call(HC_HALT, (uint64_t)(uint32_t)code, 0, 0, 0);
}

static int32_t YDK_SYSV host_addr2sym(uint64_t addr, char *buf, uint64_t len)
{
	return (int32_t)host_call(HC_ADDR2SYM, addr, (uint64_t)(uintptr_t)buf, len, 0);
}

static int32_t YDK_SYSV host_kmap(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	return (int32_t)host_call(HC_KMAP, va, pa, size, prot);
}

static int32_t YDK_SYSV host_kunmap(uint64_t va, uint64_t size)
{
	return (int32_t)host_call(HC_KUNMAP, va, size, 0, 0);
}

static int32_t YDK_SYSV host_kprotect(uint64_t va, uint64_t size, uint32_t prot)
{
	return (int32_t)host_call(HC_KPROTECT, va, size, prot, 0);
}

static void YDK_SYSV host_idle_wait(uint64_t ns)
{
	host_call(HC_IDLE_WAIT, ns, 0, 0, 0);
}

/* SMC のポート (版 25。--smc-keys。hostsmc.c の手順の中で記録を書くので、ホストのスタックで) */
static uint32_t YDK_SYSV host_smc_io(uint32_t port, uint32_t write, uint32_t value)
{
	return (uint32_t)host_call(HC_SMC_IO, port, write, value, 0);
}

/* GPU の設定空間 (版 29。--gpu。hostgpu.c) */
static uint32_t YDK_SYSV host_gpu_cfg(uint32_t write, uint32_t off, uint32_t width, uint32_t value)
{
	return (uint32_t)host_call(HC_GPU_CFG, write, off, width, value);
}

/* 共有のフォルダ (版 30。--share。hostshare.c) */
static int32_t YDK_SYSV host_share_call(struct ydk_share_req *req)
{
	return (int32_t)host_call(HC_SHARE_CALL, (uint64_t)(uintptr_t)req, 0, 0, 0);
}

/* デバッガーが書いた番地 (版 34。uproc.c) */
static int64_t YDK_SYSV host_blob_get(const char *name, void *buf, uint64_t len)
{
	return host_call(HC_BLOB_GET, (uint64_t)(uintptr_t)name, (uint64_t)(uintptr_t)buf, len, 0);
}

static int64_t YDK_SYSV host_blob_put(const char *name, const void *buf, uint64_t len)
{
	return host_call(HC_BLOB_PUT, (uint64_t)(uintptr_t)name, (uint64_t)(uintptr_t)buf, len, 0);
}

static int32_t YDK_SYSV host_udbg_site(int32_t upid, uint64_t addr, uint64_t len)
{
	return (int32_t)host_call(HC_UDBG_SITE, (uint64_t)(uint32_t)upid, addr, len, 0);
}

/* クリップボード (版 33。--clipboard。hostclip.c) */
static int64_t YDK_SYSV host_clip_call(uint32_t op, char *buf, uint64_t len, uint64_t *need)
{
	return host_call(HC_CLIP_CALL, op, (uint64_t)(uintptr_t)buf, len, (uint64_t)(uintptr_t)need);
}

static int32_t YDK_SYSV host_ugetregs(int32_t upid, int32_t utid, struct ydk_uregs *regs)
{
	return (int32_t)host_call(HC_UGETREGS, (uint64_t)(uint32_t)upid, (uint64_t)(uint32_t)utid, (uint64_t)(uintptr_t)regs, 0);
}

/* 版 48: arm64 の kext の浮動小数点と NEON の命令 (src/xnu-arch/a64k_interp.c が呼ぶ。ydkproc と同じ src/a64/simd.c) */
#include "../a64/a64.h"
static int32_t YDK_SYSV host_a64_simd(void *cpu, uint32_t insn)
{
	return (int32_t)a64_simd((struct a64_cpu *)cpu, insn);
}

static int32_t YDK_SYSV host_ua64(int32_t upid, int32_t utid, struct ydk_a64_regs *regs, uint32_t write)
{
	return (int32_t)host_call(HC_UA64, (uint64_t)(uint32_t)upid, (uint64_t)(uint32_t)utid, (uint64_t)(uintptr_t)regs, write);
}

/* --- ユーザーのプロセス (版 7。uproc.c) --- */
static int64_t host_call5(int op, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
	struct host_call h = {.op = op, .a = a, .b = b, .c = c, .d = d, .e = e};
	if (on_host_stack()) {
		host_dispatch(&h);
	} else {
		struct hcpu *hc = &hcpu[cur_cpu()];
		hc->guest_fp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
		run_on_host_stack(host_dispatch, &h, hc->stack);
	}
	return h.ret;
}

/* --- CPU (版 18) --- */
static int32_t YDK_SYSV host_cpu_start(uint32_t cpu, uint64_t cpu_data, void (YDK_SYSV *entry)(uint32_t cpu))
{
	return (int32_t)host_call(HC_CPU_START, cpu, cpu_data, (uint64_t)(uintptr_t)entry, 0);
}

static void YDK_SYSV host_cpu_wake(uint32_t cpu)
{
	host_call(HC_CPU_WAKE, cpu, 0, 0, 0);
}

/* --- 入力 (版 19。hostinput.c) --- */
/* ウィンドウのスレッドから: 入力が溜まったので CPU 0 を起こす (HC_CPU_WAKE と同じ。kick を立ててから idle を見る) */
static void input_wake(void)
{
	InterlockedExchange(&hcpu[0].kick, 1);
	if (hcpu[0].idle) {
		SetEvent(hcpu[0].wake);
		return;
	}
	/*
	 * CPU 0 がカーネルの長い仕事の途中 (2026-12-25): 受け取りはどの CPU でもできる (idle_ydk.c の ydk_timer_check) ので、空いている CPU を 1 つ起こす。
	 * 前は CPU 0 が割り込みを許すまで、入力も画面の割り込みも待っていた (たいていは 0.5 ms 以内、長いと 15〜35 ms)
	 */
	for (uint32_t c = 1; c < ncpus; c++)
		if (hcpu[c].idle) {
			InterlockedExchange(&hcpu[c].kick, 1);
			SetEvent(hcpu[c].wake);
			return;
		}
}

/* --- ネットワーク (版 21。hostnet.c)。ゲストへのフレームが溜まった時も input_wake で CPU 0 を起こす --- */
static int32_t YDK_SYSV host_net_send(uint64_t frame, uint32_t len)
{
	return (int32_t)host_call(HC_NET_SEND, frame, len, 0, 0);
}

static int32_t YDK_SYSV host_uproc_create(void)
{
	return (int32_t)host_call(HC_UPROC_CREATE, 0, 0, 0, 0);
}
static int32_t YDK_SYSV host_uproc_create_ex(uint32_t flags)
{
	return (int32_t)host_call(HC_UPROC_CREATE, flags, 0, 0, 0);
}

static void YDK_SYSV host_uproc_destroy(int32_t upid)
{
	host_call(HC_UPROC_DESTROY, (uint64_t)(uint32_t)upid, 0, 0, 0);
}

static int32_t YDK_SYSV host_umap(int32_t upid, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	return (int32_t)host_call5(HC_UMAP, (uint64_t)(uint32_t)upid, va, pa, size, prot);
}

static int32_t YDK_SYSV host_umap_batch(int32_t upid, const struct ydk_umap_ent *ents, uint32_t n, uint32_t flags)
{
	return (int32_t)host_call(HC_UMAP_BATCH, (uint64_t)(uint32_t)upid, (uint64_t)(uintptr_t)ents, n, flags);
}

static int32_t YDK_SYSV host_uunmap(int32_t upid, uint64_t va, uint64_t size)
{
	return (int32_t)host_call(HC_UUNMAP, (uint64_t)(uint32_t)upid, va, size, 0);
}

static int32_t YDK_SYSV host_uprotect(int32_t upid, uint64_t va, uint64_t size, uint32_t prot)
{
	return (int32_t)host_call(HC_UPROTECT, (uint64_t)(uint32_t)upid, va, size, prot);
}

static int32_t YDK_SYSV host_ustop(int32_t upid, int32_t utid, struct ydk_uregs *regs)
{
	return (int32_t)host_call(HC_USTOP, (uint64_t)(uint32_t)upid, (uint64_t)(uint32_t)utid, (uint64_t)(uintptr_t)regs,
				  0);
}

static int32_t YDK_SYSV host_urun(int32_t upid, int32_t *utid, const struct ydk_uregs *regs)
{
	return (int32_t)host_call(HC_URUN, (uint64_t)(uint32_t)upid, (uint64_t)(uintptr_t)utid,
				  (uint64_t)(uintptr_t)regs, 0);
}

static int32_t YDK_SYSV host_upoll(struct ydk_uevent *ev)
{
	return (int32_t)host_call(HC_UPOLL, (uint64_t)(uintptr_t)ev, 0, 0, 0);
}

/* host ops 版 39 (ydk_kslot=1): 枠の state の番地。表を引くだけなので host_call を通さない */
static volatile int32_t *YDK_SYSV host_uslot(int32_t upid, int32_t utid)
{
	return uproc_uslot(upid, utid);
}

static int32_t YDK_SYSV host_utake(int32_t upid, int32_t utid, struct ydk_uevent *ev)
{
	return (int32_t)host_call(HC_UTAKE, (uint64_t)(uint32_t)upid, (uint64_t)(uint32_t)utid, (uint64_t)(uintptr_t)ev, 0);
}

static int32_t YDK_SYSV host_cons_getc(void)
{
	return (int32_t)host_call(HC_CONS_GETC, 0, 0, 0, 0);
}

/* コードのページの書き換え (版 16。hostfs.c の --patchdir の表) */
static int32_t YDK_SYSV host_page_patch(uint64_t page, uint64_t fileoff, uint64_t filesize)
{
	return (int32_t)host_call(HC_PAGE_PATCH, page, fileoff, filesize, 0);
}

/* 書き換えたページの元の中身 (版 44。hostfs.c) */
static int32_t YDK_SYSV host_page_orig(uint64_t pa, uint64_t buf, uint32_t lo, uint32_t hi)
{
	return (int32_t)host_call(HC_PAGE_ORIG, pa, buf, lo, hi);
}

/* 書き換えの表に無いコードのファイルの取り込み (版 20。hostfs.c の --rtpatch) */
static int64_t YDK_SYSV host_code_ingest(uint32_t phase, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
	return host_call5(HC_CODE_INGEST, phase, a, b, c, d);
}

/* 再起動しても消えない NVRAM (版 22。--nvram) */
static int32_t YDK_SYSV host_nvram_io(uint32_t write, uint64_t buf, uint32_t len)
{
	return (int32_t)host_call(HC_NVRAM_IO, write, buf, len, 0);
}

/* 共有キャッシュのビュー (版 24。shadow.c と uproc.c) */
static int32_t YDK_SYSV host_shadow_open(const uint8_t *uuid, uint64_t slide, struct ydk_shadow_page *page, uint64_t *stats)
{
	return (int32_t)host_call(HC_SHADOW_OPEN, (uint64_t)(uintptr_t)uuid, (uint64_t)(uintptr_t)page, (uint64_t)(uintptr_t)stats,
				  slide);
}

static int32_t YDK_SYSV host_shadow_same(int32_t sid, uint64_t addr, uint64_t page)
{
	return (int32_t)host_call(HC_SHADOW_SAME, (uint64_t)(uint32_t)sid, addr, page, 0);
}

/* 版 36 (band) */
static int32_t YDK_SYSV host_shadow_band(int32_t sid, uint64_t gpa, uint64_t valid, uint32_t ngran, uint64_t maps)
{
	return (int32_t)host_call5(HC_SHADOW_BAND, (uint64_t)(uint32_t)sid | ((uint64_t)ngran << 32), gpa, valid, maps, 0);
}

static int32_t YDK_SYSV host_ushadow_sync(int32_t upid, int32_t sid, uint64_t slide, uint64_t va, uint64_t size, uint8_t *holes)
{
	return (int32_t)host_call5(HC_USHADOW_SYNC, (uint64_t)(uint32_t)upid | ((uint64_t)(uint32_t)sid << 32), slide, va, size,
				   (uint64_t)(uintptr_t)holes);
}

static int32_t YDK_SYSV host_ushadow_sync_units(const struct ydk_sh_units_req *req)
{
	return (int32_t)host_call(HC_USHADOW_SYNC_UNITS, (uint64_t)(uintptr_t)req, 0, 0, 0);
}

/* ディスクの使わなくなった所を穴にする (版 23。hostdisk.c) */
static int32_t YDK_SYSV host_disk_unmap(uint32_t idx, uint64_t off, uint64_t len)
{
	return (int32_t)host_call(HC_DISK_UNMAP, idx, off, len, 0);
}

/* ディスクの読み書き (版 15。hostdisk.c) */
static int32_t YDK_SYSV host_disk_io(uint32_t idx, uint32_t write, uint64_t off, uint64_t buf, uint64_t len)
{
	return (int32_t)host_call5(HC_DISK_IO, idx, write, off, buf, len);
}

static int32_t YDK_SYSV host_hfile_read(uint32_t idx, uint64_t off, void *buf, uint64_t len)
{
	return (int32_t)host_call(HC_HFILE_READ, idx, off, (uint64_t)(uintptr_t)buf, len);
}

static int32_t YDK_SYSV host_ufree(int32_t upid, uint64_t va, uint64_t size)
{
	return (int32_t)host_call(HC_UFREE, (uint64_t)(uint32_t)upid, va, size, 0);
}

static int32_t YDK_SYSV host_ubusy(int32_t upid, uint64_t *ranges, uint32_t max)
{
	return (int32_t)host_call(HC_UBUSY, (uint64_t)(uint32_t)upid, (uint64_t)(uintptr_t)ranges, max, 0);
}

static void YDK_SYSV host_utc_time(uint64_t *sec, uint32_t *nsec)
{
	host_call(HC_UTC_TIME, (uint64_t)(uintptr_t)sec, (uint64_t)(uintptr_t)nsec, 0, 0);
}

static void YDK_SYSV host_uthread_exit(int32_t upid, int32_t utid)
{
	host_call(HC_UTHREAD_EXIT, (uint64_t)(uint32_t)upid, (uint64_t)(uint32_t)utid, 0, 0);
}

/* 例外の処理: 本体 (名前の表示、模倣) はホストのスタックで走らせる (XNU のスタックは小さい) */
struct veh_call {
	EXCEPTION_POINTERS *ep;
	LONG ret;
};

static void veh_trampoline(void *p)
{
	struct veh_call *v = p;
	v->ret = veh_body(v->ep);
}


static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	struct veh_call v = {.ep = ep, .ret = EXCEPTION_CONTINUE_SEARCH};
	/* XNU のスタックの上なら、Windows が例外の記録などを積んだ後の残りを記録する (小さすぎると黙って落ちるため) */
	if (!on_host_stack()) {
		uint64_t here = (uint64_t)(uintptr_t)__builtin_frame_address(0);
		uint64_t lim = (uint64_t)(uintptr_t)((NT_TIB *)NtCurrentTeb())->StackLimit;
		if (here > lim && here - lim < min_headroom) {
			min_headroom = here - lim;
			if (min_headroom < 8192)
				log_line("XNU のスタックの残りが %llu バイトしかない所で例外を処理した", (unsigned long long)min_headroom);
		}
	}
	uint64_t t0 = ydk_perf ? __rdtsc() : 0;
	if (on_host_stack())
		veh_trampoline(&v);
	else
		run_on_host_stack(veh_trampoline, &v, hcpu[cur_cpu()].stack);
	int cpu = cur_cpu();
	if (ydk_perf && cpu >= 0) {
		perf_hc[cpu][PERF_VEH].n++;
		perf_hc[cpu][PERF_VEH].tsc += __rdtsc() - t0;
		DWORD code = ep->ExceptionRecord->ExceptionCode;
		int k = (code == EXCEPTION_ACCESS_VIOLATION && trap_entry && ep->ContextRecord->Rip == trap_entry) ? 0 :
			code == EXCEPTION_PRIV_INSTRUCTION ? 1 : 2;
		perf_veh_kind[cpu][k]++;
	}
	return v.ret;
}

static struct ydk_host_ops ops;
static ydk_xnu_start_fn entry;
static int32_t entry_result;

static void set_host_cpu(int cpu)
{
	TlsSetValue(host_cpu_tls, (void *)(uintptr_t)(cpu + 1));
}

static DWORD WINAPI xnu_thread(void *arg)
{
	(void)arg;
	set_host_cpu(0);
	perf_cpu_t0[0] = __rdtsc();
	entry_result = entry(&ops);
	return 0;
}

/* CPU 1 から上のスレッド (arch 層の cpu_start で作る)。この CPU の cpu_data を TLS に置いて、arch 層の入口へ (戻らない) */
static DWORD WINAPI cpu_thread(void *arg)
{
	int cpu = (int)(uintptr_t)arg;
	set_host_cpu(cpu);
	perf_cpu_t0[cpu] = __rdtsc();
	TlsSetValue(cpu_tls, (void *)(uintptr_t)hcpu[cpu].cpu_data);
	hcpu[cpu].entry((uint32_t)cpu);
	log_line("CPU %d の入口が戻った", cpu);
	host_exit(4);
}

/* 見張り: XNU のスレッドが決めた秒数のうちに戻らなければ (固まっていれば)、止めて rip とフレームの鎖を記号で出す */

/*
 * 環境変数 YDK_PROFILE=1: XNU の CPU 役のスレッドの rip を 1 ms ごとに見て、関数ごとに数え、終わるときに多い順に出す
 * (ホストの中 (host_call の先、idle_wait など) は「host」)
 */
#define PROF_MAX 4096
static const char *prof_name[PROF_MAX];
static unsigned prof_count[PROF_MAX], prof_total;
static volatile LONG prof_on;
static char prof_opname[HC_COUNT][24];

/*
 * YDK_PROFILE=mark (12-08、todo の coldlaunch): 区切りの印 (perf_mark) ごとに、前の印からの見本だけを多い順に出して消す。見本は
 * 番地のまま輪に溜め (止めている間は記号を引かない)、出す時に引く。呼んだ所も 1 段: 取り決めの中なら取り決めを呼んだ XNU の関数
 * (入った時の枠の上で、call の直後の番地を探す。panic_dump_cpus と同じ)、XNU の中なら [rbp+8] (枠を作らない関数では 2 段上)
 */
#define PROF_CHAIN 12
struct prof_ev {
	uint64_t ip, caller;
	uint64_t chain[PROF_CHAIN]; /* 呼んだ所の鎖 (XNU と kext の番地だけ。0 で終わり) */
	int16_t op;
	uint16_t cpu;
};
#define PROF_RING (1u << 20)
static struct prof_ev *prof_ring;
static volatile LONG prof_w;
static LONG prof_r;
static int prof_mark_mode;

/* 見本の番地を「関数」か「kext:名前」にする (出す時だけ。kext は見出しを探すので重い。同じ番地は覚える) */
static const char *prof_group(uint64_t ip, char *buf, size_t n)
{
	uint64_t off = 0;
	const char *fn = kload_addr2sym(&img, (const void *)ip, &off);
	if (fn)
		return fn;
	if (!in_kext_code((const uint8_t *)ip))
		return "?";
	/* kext の名前は 4KB のページごとに覚える (describe_ip は見出しを探してページを戻るので重い) */
	static struct {
		uint64_t page;
		char name[64];
	} kc[4096];
	uint64_t pg = ip >> 12;
	unsigned h = (unsigned)(pg * 2654435761u) & 4095;
	if (kc[h].page != pg) {
		char d[200];
		describe_ip((const uint8_t *)ip, d, sizeof d);
		char *at = strchr(d, '@');
		if (at)
			*at = 0;
		kc[h].page = pg;
		snprintf(kc[h].name, sizeof kc[h].name, "%s", d);
	}
	snprintf(buf, n, "%s", kc[h].name);
	return buf;
}

static void prof_mark_dump(const char *label)
{
	if (!prof_mark_mode || !prof_ring)
		return;
	LONG w = prof_w;
	if ((uint32_t)(w - prof_r) > PROF_RING)
		prof_r = w - PROF_RING;
	/* 名前の表 (区間ごとに作り直す) */
	enum { NMAX = 4096, PMAX = 8192 };
	static char names[NMAX][96];
	static unsigned ncount[NMAX];
	static int pa[PMAX], pb[PMAX];
	static unsigned pcount[PMAX];
	static int *sidx; /* 見本ごとの頭の名前の番号 (鎖を出すため。-1 は数えない) */
	if (!sidx)
		sidx = malloc(sizeof *sidx * PROF_RING);
	if (!sidx)
		return;
	int nn = 0, np = 0;
	unsigned total = 0, idle = 0;
	LONG r0 = prof_r;
	for (LONG i = prof_r; i != w; i++) {
		const struct prof_ev *e = &prof_ring[(uint32_t)i & (PROF_RING - 1)];
		sidx[(uint32_t)i & (PROF_RING - 1)] = -1;
		total++;
		if (e->op == HC_IDLE_WAIT || e->op == HC_HALT) {
			idle++;
			continue;
		}
		char b1[96], b2[96];
		const char *a = e->op >= 0 && e->op < HC_COUNT ? prof_opname[e->op] : prof_group(e->ip, b1, sizeof b1);
		const char *c = e->caller ? prof_group(e->caller, b2, sizeof b2) : "-";
		int ia = -1, ic = -1;
		for (int k = 0; k < nn && (ia < 0 || ic < 0); k++) {
			if (ia < 0 && !strcmp(names[k], a))
				ia = k;
			if (ic < 0 && !strcmp(names[k], c))
				ic = k;
		}
		if (ia < 0 && nn < NMAX) {
			snprintf(names[nn], sizeof names[nn], "%s", a);
			ncount[nn] = 0;
			ia = nn++;
		}
		if (ic < 0 && nn < NMAX) {
			snprintf(names[nn], sizeof names[nn], "%s", c);
			ncount[nn] = 0;
			ic = nn++;
		}
		if (ia < 0 || ic < 0)
			continue;
		sidx[(uint32_t)i & (PROF_RING - 1)] = ia;
		ncount[ia]++;
		int k;
		for (k = 0; k < np && !(pa[k] == ia && pb[k] == ic); k++)
			;
		if (k == np && np < PMAX) {
			pa[np] = ia;
			pb[np] = ic;
			pcount[np++] = 0;
		}
		if (k < np)
			pcount[k]++;
	}
	prof_r = w;
	unsigned busy = total - idle;
	eprintf("ydkd-xnu: prof-mark %s: 見本 %u (CPU %u 個、止まって待つ %u、働く %u)\n", label, total, ncpus, idle, busy);
	if (!busy)
		return;
	int toplist[8], ntop = 0;
	for (int t = 0; t < 40; t++) {
		int best = -1;
		for (int k = 0; k < nn; k++)
			if (ncount[k] && (best < 0 || ncount[k] > ncount[best]))
				best = k;
		if (best < 0)
			break;
		eprintf("ydkd-xnu: prof-mark %s:   %5.1f%% %6u %s\n", label, 100.0 * ncount[best] / busy, ncount[best], names[best]);
		if (ntop < 8)
			toplist[ntop++] = best;
		ncount[best] = 0;
	}
	/* 多い頭 8 つの、呼んだ所の鎖 (4 段) の多い順 */
	enum { CMAX = 2048 };
	static char chains[CMAX][1100];
	static unsigned ccount[CMAX];
	for (int t = 0; t < ntop; t++) {
		int nc = 0;
		for (LONG i = r0; i != w; i++) {
			uint32_t s = (uint32_t)i & (PROF_RING - 1);
			if (sidx[s] != toplist[t])
				continue;
			const struct prof_ev *e = &prof_ring[s];
			char key[1100] = "", b[96];
			size_t kl = 0;
			for (int j = 0; j < PROF_CHAIN && e->chain[j] && kl < sizeof key - 100; j++)
				kl += (size_t)snprintf(key + kl, sizeof key - kl, "%s%s", j ? " < " : "", prof_group(e->chain[j], b, sizeof b));
			int k;
			for (k = 0; k < nc && strcmp(chains[k], key); k++)
				;
			if (k == nc && nc < CMAX) {
				snprintf(chains[nc], sizeof chains[nc], "%s", key);
				ccount[nc++] = 0;
			}
			if (k < nc)
				ccount[k]++;
		}
		for (int q = 0; q < 6; q++) {
			int best = -1;
			for (int k = 0; k < nc; k++)
				if (ccount[k] && (best < 0 || ccount[k] > ccount[best]))
					best = k;
			if (best < 0)
				break;
			eprintf("ydkd-xnu: prof-chain %s: %s %6u < %s\n", label, names[toplist[t]], ccount[best], chains[best]);
			ccount[best] = 0;
		}
	}
	for (int t = 0; t < 40; t++) {
		int best = -1;
		for (int k = 0; k < np; k++)
			if (pcount[k] && (best < 0 || pcount[k] > pcount[best]))
				best = k;
		if (best < 0)
			break;
		eprintf("ydkd-xnu: prof-mark %s:   %5.1f%% %6u %s <- %s\n", label, 100.0 * pcount[best] / busy, pcount[best], names[pa[best]],
			names[pb[best]]);
		pcount[best] = 0;
	}
}

/* CPU ごとに 1 ms ごと (高分解能のタイマー) に止めて rip を見る。ホストの中は「host:取り決めの名前」 */
static DWORD WINAPI prof_thread(void *arg)
{
	(void)arg;
	for (int k = 0; k < HC_COUNT; k++)
		snprintf(prof_opname[k], sizeof prof_opname[k], "host:%s", hc_names[k]);
	HANDLE tm = CreateWaitableTimerExW(NULL, NULL, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
	while (prof_on) {
		if (tm) {
			LARGE_INTEGER due = {.QuadPart = -10000};
			SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE);
			WaitForSingleObject(tm, INFINITE);
		} else {
			Sleep(1);
		}
		for (unsigned cpu = 0; cpu < ncpus; cpu++) {
			HANDLE th = hcpu[cpu].thread;
			if (!th || SuspendThread(th) == (DWORD)-1)
				continue;
			CONTEXT c = {.ContextFlags = prof_mark_mode ? CONTEXT_CONTROL | CONTEXT_INTEGER : CONTEXT_CONTROL};
			BOOL ok = GetThreadContext(th, &c);
			int op = hcpu[cpu].cur_op;
			if (ok && prof_mark_mode) {
				/* 止めている間に呼んだ所を 1 段だけ拾う (戻した後はスタックが変わる) */
				uint64_t caller = 0;
				if (op >= 0) {
					if (op != HC_IDLE_WAIT && op != HC_HALT) {
						uint64_t gfp = hcpu[cpu].guest_fp;
						if (readable((const void *)(uintptr_t)gfp, 8 * 34)) {
							const uint64_t *q = (const uint64_t *)(uintptr_t)gfp;
							for (int i = 2; i < 34 && !caller; i++)
								if (in_xnu_code((const uint8_t *)(uintptr_t)q[i]) && looks_like_ret((const uint8_t *)(uintptr_t)q[i]))
									caller = q[i];
						}
					}
				} else if (readable((const void *)(uintptr_t)c.Rbp, 16)) {
					caller = ((const uint64_t *)(uintptr_t)c.Rbp)[1];
					if (!in_xnu_code((const uint8_t *)(uintptr_t)caller))
						caller = 0;
				}
				/* 鎖: 取り決めの中は入った時の枠から、XNU の中は rbp から。ホストの枠 (取り決めの入口) は 3 つまで飛ばす */
				uint64_t chain[PROF_CHAIN] = {0};
				int nch = 0, unknown = 0;
				const uint64_t *fp = (const uint64_t *)(uintptr_t)(op >= 0 ? hcpu[cpu].guest_fp : c.Rbp);
				if (!(op == HC_IDLE_WAIT || op == HC_HALT))
					for (int i = 0; i < 16 && nch < PROF_CHAIN && fp && readable(fp, 16); i++) {
						if (in_xnu_code((const uint8_t *)(uintptr_t)fp[1]))
							chain[nch++] = fp[1];
						else if (++unknown > 3)
							break;
						if (fp[0] <= (uint64_t)(uintptr_t)fp)
							break;
						fp = (const uint64_t *)(uintptr_t)fp[0];
					}
				ResumeThread(th);
				struct prof_ev *e = &prof_ring[((uint32_t)InterlockedIncrement(&prof_w) - 1) & (PROF_RING - 1)];
				e->ip = c.Rip;
				e->caller = caller;
				memcpy(e->chain, chain, sizeof chain);
				e->op = (int16_t)op;
				e->cpu = (uint16_t)cpu;
				continue;
			}
			ResumeThread(th);
			if (!ok)
				continue;
			const uint8_t *ip = (const uint8_t *)c.Rip;
			const char *name = op >= 0 && op < HC_COUNT ? prof_opname[op] : "host:other";
			if (ip >= img.base && ip < img.base + img.size) {
				uint64_t off = 0;
				name = kload_addr2sym(&img, ip, &off);
				if (!name)
					name = "?";
			} else if (in_kext_code(ip)) {
				name = "kext";
			}
			int i;
			for (i = 0; i < PROF_MAX && prof_name[i] && prof_name[i] != name; i++)
				;
			if (i < PROF_MAX) {
				prof_name[i] = name;
				prof_count[i]++;
			}
			prof_total++;
		}
	}
	return 0;
}

static void prof_dump(void)
{
	if (veh_prof_enabled) {
		veh_prof_enabled = 0;
		eprintf("ydkd-xnu: 例外の処理に来た所 (多い順)\n");
		for (int k = 0; k < 15; k++) {
			int best = -1;
			for (int i = 0; i < VEH_PROF_MAX && veh_prof_ip[i]; i++)
				if (veh_prof_n[i] && (best < 0 || veh_prof_n[i] > veh_prof_n[best]))
					best = i;
			if (best < 0)
				break;
			uint64_t off = 0;
			const char *fn = kload_addr2sym(&img, veh_prof_ip[best], &off);
			eprintf("  %8u 回 %#lx %s+%#llx\n", veh_prof_n[best], (unsigned long)veh_prof_code[best],
				fn ? fn : "?", (unsigned long long)off);
			veh_prof_n[best] = 0;
		}
	}
	if (!prof_total)
		return;
	InterlockedExchange(&prof_on, 0);
	eprintf("ydkd-xnu: プロファイル (%u 回の見本、CPU %u 個)\n", prof_total, ncpus);
	for (int k = 0; k < 150; k++) {  /* XNU の 4 割は裾が長いので 150 まで */
		int best = -1;
		for (int i = 0; i < PROF_MAX && prof_name[i]; i++)
			if (prof_count[i] && (best < 0 || prof_count[i] > prof_count[best]))
				best = i;
		if (best < 0)
			break;
		eprintf("  %5.1f%% %s\n", 100.0 * prof_count[best] / prof_total, prof_name[best]);
		prof_count[best] = 0;
	}
}

static double ft_ms(FILETIME f)
{
	return (double)(((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime) / 10000.0;
}

/* 10 秒ごとの累計の 1 行 (段階ごとに差を取るため) */
static void perf_snap(unsigned sec)
{
	double tpm = perf_tsc_per_us() * 1000.0;
	uint64_t n[HC_COUNT] = {0}, tsc[HC_COUNT] = {0}, by_umap = 0, idle_block = 0, idle_spin = 0, veh = 0, veh_tsc = 0;
	uint64_t vk[3] = {0};
	for (unsigned c = 0; c < ncpus; c++) {
		for (int op = 0; op < HC_COUNT; op++) {
			n[op] += perf_hc[c][op].n;
			tsc[op] += perf_hc[c][op].tsc;
		}
		by_umap += perf_hc[c][HC_UMAP].bytes;
		idle_block += perf_idle[c].block_tsc;
		idle_spin += perf_idle[c].spin_tsc;
		veh += perf_hc[c][PERF_VEH].n;
		veh_tsc += perf_hc[c][PERF_VEH].tsc;
		for (int k = 0; k < 3; k++)
			vk[k] += perf_veh_kind[c][k];
	}
	uint64_t hc_other = 0;
	for (int op = 0; op < HC_COUNT; op++)
		if (op != HC_IDLE_WAIT)
			hc_other += tsc[op];
	FILETIME a, b, k, u;
	double pu = 0, pk = 0;
	if (GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u)) {
		pu = ft_ms(u);
		pk = ft_ms(k);
	}
	char ub[1024];
	uproc_perf_snap(ub, sizeof ub);
	eprintf("ydkd-xnu: perf-snap t=%u hc_ms=%.0f idle_block_ms=%.0f idle_spin_ms=%.0f umap=%llu/%lluKB/%.0fms "
		"uunmap=%llu/%.0fms kmap=%llu/%.0fms urun=%llu/%.0fms ustop=%llu/%.0fms create=%llu/%.0fms destroy=%llu/%.0fms "
		"disk=%llu/%.0fms pp=%llu/%.0fms veh=%llu/%.0fms veh_kind=%llu/%llu/%llu ydkd_cpu=%.0f/%.0f %s\n", sec,
		(double)hc_other / tpm,
		(double)idle_block / tpm, (double)idle_spin / tpm, (unsigned long long)n[HC_UMAP], (unsigned long long)(by_umap >> 10),
		(double)tsc[HC_UMAP] / tpm, (unsigned long long)n[HC_UUNMAP], (double)tsc[HC_UUNMAP] / tpm,
		(unsigned long long)n[HC_KMAP], (double)tsc[HC_KMAP] / tpm, (unsigned long long)n[HC_URUN],
		(double)tsc[HC_URUN] / tpm, (unsigned long long)n[HC_USTOP], (double)tsc[HC_USTOP] / tpm,
		(unsigned long long)n[HC_UPROC_CREATE], (double)tsc[HC_UPROC_CREATE] / tpm, (unsigned long long)n[HC_UPROC_DESTROY],
		(double)tsc[HC_UPROC_DESTROY] / tpm, (unsigned long long)n[HC_DISK_IO], (double)tsc[HC_DISK_IO] / tpm,
		(unsigned long long)n[HC_PAGE_PATCH], (double)tsc[HC_PAGE_PATCH] / tpm, (unsigned long long)veh,
		(double)veh_tsc / tpm, (unsigned long long)vk[0], (unsigned long long)vk[1], (unsigned long long)vk[2], pu, pk, ub);
	/* 上の行に名前の出ない取り決め (hc_ms の残り。upoll、utake、ushadow_sync など)。回数のあるものだけ */
	char ob[1536];
	int on = snprintf(ob, sizeof ob, "ydkd-xnu: perf-snap2 t=%u", sec);
	for (int op = 0; op < HC_COUNT && on < (int)sizeof ob - 64; op++) {
		switch (op) {
		case HC_IDLE_WAIT: case HC_UMAP: case HC_UUNMAP: case HC_KMAP: case HC_URUN: case HC_USTOP:
		case HC_UPROC_CREATE: case HC_UPROC_DESTROY: case HC_DISK_IO: case HC_PAGE_PATCH:
			continue;
		}
		if (n[op])
			on += snprintf(ob + on, sizeof ob - (size_t)on, " %s=%llu/%.0fms", hc_names[op], (unsigned long long)n[op],
				       (double)tsc[op] / tpm);
	}
	eprintf("%s\n", ob);
	fflush(stderr);
}

void perf_mark(const char *label)
{
	FILETIME c, x, k, u, now;
	double up = 0;
	if (GetProcessTimes(GetCurrentProcess(), &c, &x, &k, &u)) {
		GetSystemTimeAsFileTime(&now);
		ULARGE_INTEGER a = {.LowPart = c.dwLowDateTime, .HighPart = c.dwHighDateTime};
		ULARGE_INTEGER b = {.LowPart = now.dwLowDateTime, .HighPart = now.dwHighDateTime};
		up = (double)(b.QuadPart - a.QuadPart) / 1e7;
	}
	eprintf("ydkd-xnu: perf-mark %s: 起動から %.2f 秒\n", label, up);
	prof_mark_dump(label); /* YDK_PROFILE=mark: 前の印からの rip の見本 */
	if (ydk_perf) {
		perf_snap((unsigned)up);
		uproc_names_mark(label); /* 名前ごとの積み上げ (区間の重さをプロセスに分ける) */
	}
	hostgpu_write_counts(); /* Reims の数と、前の印 (2〜60 秒前) からの pacing の行 */
	fflush(stderr);
}
static void perf_dump(void)
{
	static volatile LONG done;
	if (!ydk_perf || InterlockedExchange(&done, 1))
		return;
	double tpu = perf_tsc_per_us(), tpm = tpu * 1000.0;
	uint64_t now = __rdtsc();
	eprintf("ydkd-xnu: perf: rdtsc %.1f / µs\n", tpu);
	FILETIME a, b, k, u;
	if (GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u))
		eprintf("ydkd-xnu: perf: ydkd-xnu の CPU 時間 user %.0f ms kernel %.0f ms\n", ft_ms(u), ft_ms(k));
	hostdisk_perf_dump(tpu);
	if (cout_buf)
		eprintf("ydkd-xnu: perf: コンソールの溜め: 書き出し %llu 回、溜まった最大 %llu KB、溜めてから書くまでの最大 %.1f ms、"
			"あふれて待った %llu 回\n", (unsigned long long)cout_writes, (unsigned long long)(cout_hiwat >> 10),
			(double)cout_max_delay_tsc / tpu / 1000.0, (unsigned long long)cout_full_waits);
	/* CPU ごと: 走った時間 (wall)、スレッドの CPU 時間、取り決め (idle_wait を除く) の時間、idle_wait の時間 */
	eprintf("ydkd-xnu: perf: CPU  wall(ms)  thread-user  thread-kern  hostcall(ms 除 idle)  idle_wait(ms)  VEH(ms/回)  残り=XNU(ms)\n");
	for (unsigned c = 0; c < ncpus; c++) {
		double wall = perf_cpu_t0[c] ? (double)(now - perf_cpu_t0[c]) / tpm : 0;
		double hc = 0, idle = (double)perf_hc[c][HC_IDLE_WAIT].tsc / tpm, veh = (double)perf_hc[c][PERF_VEH].tsc / tpm;
		for (int op = 0; op < HC_COUNT; op++)
			if (op != HC_IDLE_WAIT)
				hc += (double)perf_hc[c][op].tsc / tpm;
		double tu = 0, tk = 0;
		if (hcpu[c].thread && GetThreadTimes(hcpu[c].thread, &a, &b, &k, &u)) {
			tu = ft_ms(u);
			tk = ft_ms(k);
		}
		eprintf("ydkd-xnu: perf: %3u %9.0f %12.0f %12.0f %21.0f %14.0f %8.0f/%llu %13.0f\n", c, wall, tu, tk, hc, idle,
			veh, (unsigned long long)perf_hc[c][PERF_VEH].n, wall - hc - idle - veh);
	}
	eprintf("ydkd-xnu: perf: 取り決め (CPU の合計): 名前 回数 合計ms 平均µs 錠待ちms 大きさ(KB)\n");
	for (int op = 0; op < HC_COUNT; op++) {
		uint64_t n = 0, t = 0, l = 0, by = 0;
		for (unsigned c = 0; c < ncpus; c++) {
			n += perf_hc[c][op].n;
			t += perf_hc[c][op].tsc;
			l += perf_hc[c][op].lock_tsc;
			by += perf_hc[c][op].bytes;
		}
		if (!n)
			continue;
		eprintf("ydkd-xnu: perf:   %-14s %10llu %10.1f %9.2f %9.1f %10llu\n", hc_names[op], (unsigned long long)n,
			(double)t / tpm, (double)t / tpu / (double)n, (double)l / tpm, (unsigned long long)(by >> 10));
	}
	for (unsigned c = 0; c < ncpus; c++)
		eprintf("ydkd-xnu: perf: CPU %u の VEH: カーネルのページフォルト %llu、特権命令 %llu、ほか %llu\n", c,
			(unsigned long long)perf_veh_kind[c][0], (unsigned long long)perf_veh_kind[c][1],
			(unsigned long long)perf_veh_kind[c][2]);
	eprintf("ydkd-xnu: perf: idle_wait: CPU 回数 無期限 すぐ戻る 空回りで受取 眠った 時間切れ CPU起こし トラップ起こし 空回りms 眠りms 時間切れの頼みms 寝過ぎms\n");
	for (unsigned c = 0; c < ncpus; c++) {
		struct perf_idle *p = &perf_idle[c];
		eprintf("ydkd-xnu: perf:   %u %llu %llu %llu %llu %llu %llu %llu %llu %.0f %.0f %.0f %.0f\n", c,
			(unsigned long long)p->n, (unsigned long long)p->n_inf, (unsigned long long)p->n_early,
			(unsigned long long)p->n_spin_hit, (unsigned long long)p->n_block, (unsigned long long)p->n_timeout,
			(unsigned long long)p->n_wake_cpu, (unsigned long long)p->n_wake_trap, (double)p->spin_tsc / tpm,
			(double)p->block_tsc / tpm, (double)p->req_ns_timed / 1e6, (double)p->over_tsc / tpm);
	}
	uint64_t nshort = 0;
	for (unsigned c = 0; c < ncpus; c++)
		nshort += perf_idle[c].n_short;
	eprintf("ydkd-xnu: perf: idle_wait の短い待ち (YDK_IDLE_SHORT_US) を眠らずに待った %llu 回\n", (unsigned long long)nshort);
	char line[512];
	int n = snprintf(line, sizeof line, "ydkd-xnu: perf: idle_wait の頼んだ時間 (全 CPU):");
	for (int i = 0; i < IDLE_HIST; i++) {
		uint64_t s = 0;
		for (unsigned c = 0; c < ncpus; c++)
			s += perf_idle[c].req_hist[i];
		n += snprintf(line + n, sizeof line - (size_t)n, " %s %llu", idle_hist_names[i], (unsigned long long)s);
	}
	eprintf("%s\n", line);
	n = snprintf(line, sizeof line, "ydkd-xnu: perf: 時間切れの寝過ぎ (全 CPU):");
	for (int i = 0; i < IDLE_HIST; i++) {
		uint64_t s = 0;
		for (unsigned c = 0; c < ncpus; c++)
			s += perf_idle[c].over_hist[i];
		n += snprintf(line + n, sizeof line - (size_t)n, " %s %llu", idle_hist_names[i], (unsigned long long)s);
	}
	eprintf("%s\n", line);
	hostfs_perf_dump(tpu);
	uproc_perf_dump();
	fflush(stderr);
}

/* stalled: 0 見張り (--watchdog)、1 --stall、2 ydkproc が勝手に終わった (uproc_crash_upid) */
static void watchdog_fire(HANDLE t, unsigned sec, int stalled)
{
	/*
	 * CPU が止まって待っている (idle_wait) なら、arch 層にスレッドの一覧を書き出させてから止める (idle_ydk.c の
	 * ydk_dump_request。起こすと見て書き出す)。走り続けて固まっているなら書き出されないので、少し待って先へ進む
	 */
	volatile int32_t *dump = (volatile int32_t *)kload_sym(&img, "_ydk_dump_request");
	if (dump) {
		*dump = 1;
		SetEvent(wake_event);
		for (int i = 0; i < 30 && *dump; i++)
			Sleep(100);
		Sleep(200);
	}
	/*
	 * CPU のスレッドを止める前に (止めたスレッドが錠や stderr を持っていると固まる)。内訳とプロファイルはスレッドの一覧より
	 * 先に出す (ydkproc が 300 個、スレッドが 3,000 本だと一覧に 5 分以上かかり、外から kill されて内訳が残らなかった)
	 */
	perf_dump();
	prof_dump();
	uproc_dump();
	SuspendThread(t);
	CONTEXT c = {.ContextFlags = CONTEXT_FULL};
	if (!GetThreadContext(t, &c)) {
		log_line("XNU が %u 秒たっても戻らない (スレッドの状態を読めない)", sec);
		host_exit(8);
	}
	uint64_t off = 0;
	const char *s = kload_addr2sym(&img, (void *)c.Rip, &off);
	if (stalled == 2)
		log_line("ydkproc %ld が終わった (終了コード %#lx) ので止める: XNU の rip %s+%#llx (%#llx)", (long)uproc_crash_upid,
			 (unsigned long)uproc_crash_code, s ? s : "?", (unsigned long long)off, (unsigned long long)c.Rip);
	else if (stalled)
		log_line("コンソールへの出力が %u 秒止まった (--stall): rip %s+%#llx (%#llx)", sec, s ? s : "?",
			 (unsigned long long)off, (unsigned long long)c.Rip);
	else
		log_line("XNU が %u 秒たっても戻らない (固まっている): rip %s+%#llx (%#llx)", sec, s ? s : "?",
			 (unsigned long long)off, (unsigned long long)c.Rip);
	print_callers(&c);
	/* ほかの CPU */
	for (unsigned k = 1; k < ncpus; k++) {
		if (!hcpu[k].thread)
			continue;
		CONTEXT ck = {.ContextFlags = CONTEXT_FULL};
		if (SuspendThread(hcpu[k].thread) == (DWORD)-1 || !GetThreadContext(hcpu[k].thread, &ck)) {
			log_line("CPU %u: スレッドの状態を読めない", k);
			continue;
		}
		off = 0;
		s = kload_addr2sym(&img, (void *)ck.Rip, &off);
		log_line("CPU %u: rip %s+%#llx (%#llx)%s", k, s ? s : "?", (unsigned long long)off, (unsigned long long)ck.Rip,
			 hcpu[k].idle ? " (止まって待っている)" : "");
		print_callers(&ck);
	}
	hostfb_dump();
	host_exit(stalled == 2 ? 10 : stalled ? 9 : 8);
}

/*
 * 先に変換した共有キャッシュのファイル (<YDK_A64_AOTROOT>\v*\dsc\*.dmaot。Mac が 8 GB、iOS シミュレーターが 5 GB) を、起動と並んで裏で読み、Windows の
 * キャッシュに入れておく (2026-12-25)。ydkproc はこれを直に写して走らせるので、キャッシュに無いページは、初めて走る時に 1 枚ずつディスクから来る。HDD に
 * 置いていた時は、それだけで 1 つのプログラムの起動に 5 秒かかることがあった。I/O の優先度はいちばん下 (THREAD_MODE_BACKGROUND_BEGIN) なので、起動の読みを
 * 待たせない。空きメモリが、読む大きさ + 16 GB より少なければ、そのファイルは読まない。環境変数 YDK_A64_WARM=0 で切る
 */
static DWORD WINAPI a64_warm_thread(void *arg)
{
	(void)arg;
	const char *root = getenv("YDK_A64_AOTROOT");
	char pat[MAX_PATH * 2], dir[MAX_PATH * 2], path[MAX_PATH * 3];
	WIN32_FIND_DATAA v, f;
	uint8_t *buf = root ? VirtualAlloc(NULL, 4u << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) : NULL;
	if (!buf)
		return 0;
	SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
	snprintf(pat, sizeof pat, "%s\\v*", root);
	HANDLE hv = FindFirstFileA(pat, &v);
	if (hv != INVALID_HANDLE_VALUE)
		do {
			snprintf(dir, sizeof dir, "%s\\%s\\dsc", root, v.cFileName);
			for (int pass = 0; pass < 2; pass++) { /* 大きい方 (Mac の共有キャッシュ) から */
				snprintf(pat, sizeof pat, "%s\\*.dmaot", dir);
				HANDLE hf = FindFirstFileA(pat, &f);
				if (hf == INVALID_HANDLE_VALUE)
					break;
				do {
					const uint64_t size = (uint64_t)f.nFileSizeHigh << 32 | f.nFileSizeLow;
					MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
					if ((size > (6ull << 30)) != (pass == 0) || !GlobalMemoryStatusEx(&ms) || ms.ullAvailPhys < size + (16ull << 30))
						continue;
					snprintf(path, sizeof path, "%s\\%s", dir, f.cFileName);
					HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
					if (h == INVALID_HANDLE_VALUE)
						continue;
					const ULONGLONG t0 = GetTickCount64();
					uint64_t n = 0;
					DWORD got = 0;
					while (ReadFile(h, buf, 4u << 20, &got, NULL) && got)
						n += got;
					CloseHandle(h);
					eprintf("ydkd-xnu: 変換した共有キャッシュを先に読んだ: %s (%.1f GB、%.0f 秒)\n", f.cFileName, (double)n / 1073741824.0, (double)(GetTickCount64() - t0) / 1000.0);
				} while (FindNextFileA(hf, &f));
				FindClose(hf);
			}
		} while (FindNextFileA(hv, &v));
	if (hv != INVALID_HANDLE_VALUE)
		FindClose(hv);
	VirtualFree(buf, 0, MEM_RELEASE);
	return 0;
}

int main(int argc, char **argv)
{
	int bad_ops = 0;
	unsigned watchdog_sec = 60;
	unsigned stall_sec = 0;
	const char *cmdline = "";
	const char *ramdisk_path = NULL;
	const char *gpu_dll = NULL;
	const char *share_dir = NULL, *share_nm = NULL, *share_skip = NULL, *share_dwrite = NULL;
	int share_write = 0, share_drives = 0, share_local = 0;
	const char *a64_dir = NULL;
	int hostdirs = 0;
	const char *shadow_dir = NULL, *first_patchdir = NULL;
	int kextdirs = 0, no_kexts = 0;
	uint64_t mem_mb = 1024;
	uint32_t test = YDK_TEST_NONE;
	const int user_spare = getenv("YDK_SPARE") != NULL;
	defaults_env(); /* いつもの形の環境変数 (defaults.c)。ほかのどの getenv よりも先に */
	const char *perf_env = getenv("YDK_PERF");
	ydk_perf = perf_env && *perf_env == '1';
	/* 窓を最小化しても遅くならないように (uproc.c の uproc_no_throttle) */
	uproc_no_throttle(GetCurrentProcess());
	/* プロセス全体を Per-Monitor DPI v2 対応にする (fb 窓・IME バー・シームレス窓の座標と鮮明さを一致) */
	{
		HMODULE u32 = GetModuleHandleA("user32.dll");
		if (u32) {
			typedef BOOL(WINAPI *pfn_pdpi)(void *);
			pfn_pdpi fn = (pfn_pdpi)(void *)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
			if (fn)
				fn((void *)(intptr_t)-4 /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */);
		}
	}
	int i = 1;
	for (; i < argc && argv[i][0] == '-'; i++) {
		if (!strcmp(argv[i], "--test=missing-call"))
			test = YDK_TEST_CALL_MISSING;
		else if (!strcmp(argv[i], "--test=missing-read"))
			test = YDK_TEST_READ_MISSING;
		else if (!strcmp(argv[i], "--test=panic"))
			test = YDK_TEST_PANIC;
		else if (!strcmp(argv[i], "--test=assert"))
			test = YDK_TEST_ASSERT;
		else if (!strcmp(argv[i], "--test=poison"))
			test = YDK_TEST_POISON;
		else if (!strcmp(argv[i], "--dump-startup"))
			test = YDK_TEST_DUMP_STARTUP;
		else if (!strcmp(argv[i], "--test=hang"))
			test = YDK_TEST_HANG;
		else if (!strcmp(argv[i], "--boot"))
			test = YDK_TEST_BOOT;
		else if (!strncmp(argv[i], "--boot-args=", 12))
			cmdline = argv[i] + 12;
		else if (!strncmp(argv[i], "--mem=", 6))
			mem_mb = strtoull(argv[i] + 6, NULL, 10);
		else if (!strncmp(argv[i], "--ramdisk=", 10))
			ramdisk_path = argv[i] + 10;
		else if (!strncmp(argv[i], "--hostdir=", 10)) {
			/* --hostdir=ゲストのパス=Windows のディレクトリ (hostfs.h) */
			char spec[1024], herr[512];
			snprintf(spec, sizeof spec, "%s", argv[i] + 10);
			char *eq = strchr(spec, '=');
			if (!eq || eq == spec) {
				eprintf("--hostdir はゲストのパス=Windows のディレクトリ\n");
				return 2;
			}
			*eq = 0;
			if (hostfs_add_dir(spec, eq + 1, herr, sizeof herr) < 0) {
				eprintf("ydkd-xnu: %s\n", herr);
				return 2;
			}
			hostdirs++;
		}
		else if (!strncmp(argv[i], "--kextdir=", 10)) {
			/* --kextdir=Windows のディレクトリ: その下の *.kext を起動時の kext として渡す (bootkext.h) */
			char kerr[512];
			if (bootkext_add_dir(argv[i] + 10, kerr, sizeof kerr) < 0) {
				eprintf("ydkd-xnu: %s\n", kerr);
				return 2;
			}
			kextdirs++;
		}
		else if (!strcmp(argv[i], "--no-kexts"))
			no_kexts = 1;
		else if (!strncmp(argv[i], "--fb=", 5)) {
			/* --fb=幅x高さ: 画面 (hostfb.h) */
			char ferr[256];
			if (hostfb_parse(argv[i] + 5, ferr, sizeof ferr) < 0) {
				eprintf("ydkd-xnu: %s\n", ferr);
				return 2;
			}
		}
		else if (!strncmp(argv[i], "--shadowdir=", 12))
			shadow_dir = argv[i] + 12; /* 共有キャッシュのビューの影の置き場所 (YDK_DSCVIEW=1。shadow.c) */
		else if (!strncmp(argv[i], "--patchdir=", 11)) {
			/* --patchdir=Windows のディレクトリ: ディスクのイメージの中身を写したもの。コードのページの書き換えの表を作る */
			if (!first_patchdir)
				first_patchdir = argv[i] + 11;
			char perr[512];
			if (hostfs_add_patchdir(argv[i] + 11, perr, sizeof perr) < 0) {
				eprintf("ydkd-xnu: %s\n", perr);
				return 2;
			}
			hostdirs++;
		}
		else if (!strncmp(argv[i], "--rtpatch=", 10)) {
			/* --rtpatch=Windows のディレクトリ: 表に無いコードのファイルをゲストから受け取って置く (hostfs.h) */
			char perr[512];
			if (hostfs_set_rtpatch(argv[i] + 10, perr, sizeof perr) < 0) {
				eprintf("ydkd-xnu: %s\n", perr);
				return 2;
			}
			hostdirs++;
		}
		else if (!strncmp(argv[i], "--disk=", 7)) {
			/* --disk=Windows のファイル[:ro]: 生のディスクのイメージを XNU のディスクにする (hostdisk.h) */
			char derr[512];
			if (hostdisk_add(argv[i] + 7, derr, sizeof derr) < 0) {
				eprintf("ydkd-xnu: %s\n", derr);
				return 2;
			}
		}
		else if (!strcmp(argv[i], "--test=kmap"))
			test = YDK_TEST_KMAP;
		else if (!strcmp(argv[i], "--test=fault"))
			test = YDK_TEST_FAULT;
		else if (!strcmp(argv[i], "--test=small-panic"))
			test = YDK_TEST_SMALL_PANIC;
		else if (!strcmp(argv[i], "--test=small-assert"))
			test = YDK_TEST_SMALL_ASSERT;
		else if (!strcmp(argv[i], "--test=small-missing"))
			test = YDK_TEST_SMALL_MISSING;
		else if (!strncmp(argv[i], "--watchdog=", 11))
			watchdog_sec = (unsigned)strtoul(argv[i] + 11, NULL, 10);
		else if (!strncmp(argv[i], "--stall=", 8))
			stall_sec = (unsigned)strtoul(argv[i] + 8, NULL, 10);
		else if (!strcmp(argv[i], "--bad-ops"))
			bad_ops = 1;
		else if (!strcmp(argv[i], "--audio"))
			hostaudio_enable(YDK_AUDIO_HAS_OUT); /* ゲストの音を Windows で鳴らす (WASAPI。hostaudio.h) */
		else if (!strcmp(argv[i], "--audio-in"))
			hostaudio_enable(YDK_AUDIO_HAS_IN); /* Windows のマイクをゲストに見せる (ゲストが録る間だけ開く) */
		else if (!strcmp(argv[i], "--net"))
			hostnet_request(); /* ユーザーモードの NAT (libslirp)。hostnet.h */
		else if (!strncmp(argv[i], "--nvram=", 8))
			nvram_path = argv[i] + 8; /* 再起動しても消えない NVRAM のファイル (無ければ最初の書き込みで作る) */
		else if (!strncmp(argv[i], "--smc-keys=", 11)) {
			/* --smc-keys=Windows のファイル: SMC を真似る。鍵の値は利用者のファイルから (hostsmc.h) */
			char serr[512];
			if (hostsmc_init(argv[i] + 11, serr, sizeof serr) < 0) {
				eprintf("ydkd-xnu: SMC: %s\n", serr);
				return 2;
			}
			smc_present = 1;
		}
		else if (!strncmp(argv[i], "--smbios=", 9)) {
			/* --smbios=Windows のファイル: 利用者の Mac の機種の情報 (internal/design/smbios.md) */
			char serr[512];
			if (smbios_load(argv[i] + 9, serr, sizeof serr) < 0) {
				eprintf("ydkd-xnu: %s\n", serr);
				return 2;
			}
		}
		else if (!strncmp(argv[i], "--gpu=", 6)) {
			/* --gpu=reims_vgpu_c.dll: ゲストに GPU を見せる (Metal の段 1。internal/design/metal-stage1.md) */
			gpu_dll = argv[i] + 6;
		}
		else if (!strncmp(argv[i], "--share=", 8)) {
			/* --share=Windows のフォルダ: ゲストの /Volumes の下に見せる (hostFS。internal/todo/plan-hostfs.md) */
			share_dir = argv[i] + 8;
		}
		else if (!strncmp(argv[i], "--a64=", 6)) {
			/* --a64=フォルダ: arm64e の共有キャッシュなど (internal/design/arm64.md)。/Volumes/.ydk-arm64 に、読むだけで見せる */
			a64_dir = argv[i] + 6;
			/* 変換したもの (src/a64/aot.c) の置き場: この exe の横。YDK_A64_AOT=0 で使わない */
			if (!getenv("YDK_A64_AOT")) {
				char aot[MAX_PATH + 32] = "YDK_A64_AOT=";
				DWORD n = GetModuleFileNameA(NULL, aot + 12, MAX_PATH);
				char *s = n && n < MAX_PATH ? strrchr(aot, '\\') : NULL;
				if (s) {
					strcpy(s + 1, "a64.aot");
					_putenv(aot);
				}
			}
			/* 共有キャッシュの分のファイル (a64aot build-dsc が作る) の置き場の根: この exe の 1 つ上の aot (build\play-a64 なら build\aot)。
			 * ydkproc が、その下のこの変換器の分のフォルダ (v<stamp>-<feat>\dsc) を見る。YDK_A64_DSC=0 で使わない */
			if (!getenv("YDK_A64_AOTROOT") && !getenv("YDK_A64_DSC")) {
				char exe[MAX_PATH], root[MAX_PATH + 32] = "YDK_A64_AOTROOT=";
				DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
				char *s = n && n < MAX_PATH ? strrchr(exe, '\\') : NULL;
				if (s && snprintf(s + 1, (size_t)(exe + MAX_PATH - (s + 1)), "..\\aot") < (int)(exe + MAX_PATH - (s + 1)) &&
				    GetFullPathNameA(exe, MAX_PATH, root + 16, NULL) - 1u < MAX_PATH - 1u)
					_putenv(root);
			}
			/* arm64e の shared cache の影 (shadow.c の a64_find): cache の file はこのフォルダの直下 */
			if (!getenv("YDK_A64_CACHE")) {
				char c[MAX_PATH + 32] = "YDK_A64_CACHE=";
				if (GetFullPathNameA(a64_dir, MAX_PATH, c + 14, NULL) - 1u < MAX_PATH - 1u)
					_putenv(c);
			}
			/* ARM64 高速化 (2026-12-20〜21): 影・__DATA_CONST 遅延影・TBFIX 影化・direct map AOT・ループ昇格・JC 維持を既定有効 (=0 で無効化可) */
			if (!getenv("YDK_A64_SHADOW"))
				_putenv("YDK_A64_SHADOW=1");
			if (!getenv("YDK_A64_SHADOW_DC"))
				_putenv("YDK_A64_SHADOW_DC=1");
			if (!getenv("YDK_A64_TBFIX_K"))
				_putenv("YDK_A64_TBFIX_K=1");
			if (!getenv("YDK_A64_DMAP"))
				_putenv("YDK_A64_DMAP=1");
			if (!getenv("YDK_A64_LOOP_PROMO"))
				_putenv("YDK_A64_LOOP_PROMO=1");
			if (!getenv("YDK_A64_JC_KEEP"))
				_putenv("YDK_A64_JC_KEEP=1");
			if (!getenv("YDK_UPROC_BELOW_NORMAL"))
				_putenv("YDK_UPROC_BELOW_NORMAL=1");
			/* iOS シミュレーターの apsd が Apple の push サーバーにつなぎ直し続けるのを止める (pushbrake.h) */
			if (!getenv("YDK_NET_PUSH_BRAKE"))
				_putenv("YDK_NET_PUSH_BRAKE=1");
			if (!getenv("YDK_IDLE_SHORT_US"))
				_putenv("YDK_IDLE_SHORT_US=250");
			/* Reims の Shared pool (hostgpu.c)。x86_64 だけの起動は前の形のままにするので、ここで入れる */
			if (!getenv("YDK_GPU_POOL_MB"))
				_putenv("YDK_GPU_POOL_MB=4096");
			/* プールは番地だけ取り、使う分だけコミットする (hostgpu.c の on_pool_commit。macOS 27.3 で最大 160 MB だった)。=0 で丸ごと */
			if (!getenv("YDK_GPU_POOL_RESERVE"))
				_putenv("YDK_GPU_POOL_RESERVE=1");
			/* BAR 2 (1 GiB) も 2 MB 単位で自動コミットする (physmem.c の physmem_dev_fault / pa_backing)。=0 で丸ごと */
			if (!getenv("YDK_GPU_REGION_RESERVE"))
				_putenv("YDK_GPU_REGION_RESERVE=1");
			/* ARM64 のメモリ消費を抑える既定 (12-25): 作り置き・アイドルスレッドを引き締め、休止中の ydkproc のキャッシュを回収する (x86_64 には触らない) */
			if (!getenv("YDK_SPARE_A64"))
				_putenv("YDK_SPARE_A64=8");
			if (!getenv("YDK_A64_THREAD_POOL"))
				_putenv("YDK_A64_THREAD_POOL=1");
			if (!getenv("YDK_A64_IDLE_MAX"))
				_putenv("YDK_A64_IDLE_MAX=4");
			if (!getenv("YDK_A64_IDLE_TRIM"))
				_putenv("YDK_A64_IDLE_TRIM=20");
			if (!getenv("YDK_A64_MAP_HIB"))
				_putenv("YDK_A64_MAP_HIB=1");
			/* arm64 のゲストにも Shared pool を出す (reims のパッチ 0004)。出さないと、動画の壁紙などを毎フレーム 25 MB ずつ写し直す */
			if (!getenv("REIMS_VGPU_ARM64_POOL"))
				_putenv("REIMS_VGPU_ARM64_POOL=1");
			/* ゲストの TRIM の穴開けは電源を切る時だけ (hostdisk.c の punch_mode) */
			if (!getenv("YDK_DISK_PUNCH"))
				_putenv("YDK_DISK_PUNCH=2");
			/* 0.25〜50 ms の待ちを 1 ms に丸めない (下の HC_IDLE_WAIT)。XNU の優先度を Windows のスレッドに写す (uproc.c の thr_class) */
			if (!getenv("YDK_IDLE_HIRES"))
				_putenv("YDK_IDLE_HIRES=1");
			if (!getenv("YDK_UTHREAD_QOS"))
				_putenv("YDK_UTHREAD_QOS=7");
			/*
			 * ゲストの vsync は、165 Hz までの画面ならその速さのまま (2026-12-25)。reims の既定 (auto) は 120 Hz 以上の画面を 100 Hz 以下に割る。
			 * 160 Hz の画面を 80 Hz で見せると、1 枚に 12.5 ms を少し超えるアプリが 25 ms おきになり、Xcode のスクロールが 45 枚/秒だった (160 Hz で
			 * 76 枚/秒)。Safari は自分で 80 fps に抑え、止まっている時の CPU も変わらない。もっと速い画面だけ、165 Hz 以下になるように割る
			 */
			if (!getenv("REIMS_VGPU_WINDOW_REFRESH_DIV") && !getenv("REIMS_VGPU_WINDOW_REFRESH")) {
				DEVMODEA dm = {.dmSize = sizeof dm};
				const DWORD hz = EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm) ? dm.dmDisplayFrequency : 0;
				const DWORD by = hz > 165 ? (hz + 164) / 165 : 1;
				char v[48];
				snprintf(v, sizeof v, "REIMS_VGPU_WINDOW_REFRESH_DIV=%lu", by > 4 ? 4 : by);
				_putenv(v);
			}
		}
		else if (!strncmp(argv[i], "--share-name=", 13)) {
			share_nm = argv[i] + 13;
		}
		else if (!strcmp(argv[i], "--share-write")) {
			/* --share-write: 共有に書いてもよい (段 3。無ければ読むだけ) */
			share_write = 1;
		}
		else if (!strcmp(argv[i], "--share-drives")) {
			/* --share-drives: ドライブを全部 /Volumes/C などに見せる (WSL の /mnt/c の形。既定は読むだけ) */
			share_drives = 1;
		}
		else if (!strcmp(argv[i], "--clipboard")) {
			hostclip_enable(); /* Windows とゲストでクリップボードの文字を行き来させる (hostclip.c) */
		}
		else if (!strcmp(argv[i], "--share-local")) {
			share_local = 1; /* 共有をローカルのボリュームとして付ける (試し。Finder でディスクの扱い) */
		}
		else if (!strncmp(argv[i], "--share-drives-skip=", 20)) {
			share_skip = argv[i] + 20;   /* 見せないドライブの文字 (例 EF) */
		}
		else if (!strncmp(argv[i], "--share-drives-write=", 21)) {
			share_dwrite = argv[i] + 21; /* 書いてよいドライブの文字 (例 R) */
		}
		else if (!strncmp(argv[i], "--cpus=", 7)) {
			ncpus = (unsigned)strtoul(argv[i] + 7, NULL, 10);
			if (ncpus < 1 || ncpus > YDK_MAX_CPUS) {
				eprintf("--cpus は 1〜%d\n", YDK_MAX_CPUS);
				return 2;
			}
		}
		else
			break;
	}
	if (i != argc - 1) {
		eprintf("使い方: ydkd-xnu [--test=missing-call|missing-read|panic|assert|poison|hang|kmap] [--dump-startup] [--boot] [--boot-args=...] [--mem=MB] [--ramdisk=ファイル] [--hostdir=ゲストのパス=ディレクトリ] [--kextdir=ディレクトリ|--no-kexts] [--disk=ファイル[:ro]] [--patchdir=ディレクトリ] [--rtpatch=ディレクトリ] [--shadowdir=ディレクトリ] [--nvram=ファイル] [--smc-keys=ファイル] [--smbios=ファイル] [--share=フォルダ] [--share-name=名前] [--share-write] [--share-drives] [--share-drives-skip=文字] [--share-drives-write=文字] [--share-local] [--fb=幅x高さ] [--cpus=N] [--net] [--watchdog=秒] [--stall=秒] [--bad-ops] xnu.dylib\n");
		return 2;
	}
	/* フル ARM64 起動 (ydk_a64_ok=*) では x86_64 の作り置き 32 個はほぼ使われないため、明示指定が無ければ 2 個に抑える */
	if (a64_dir && !user_spare && strstr(cmdline, "ydk_a64_ok=*")) {
		SetEnvironmentVariableA("YDK_SPARE", "2");
		_putenv("YDK_SPARE=2");
	}
	wake_event = CreateEventA(NULL, FALSE, FALSE, NULL);
	InitializeCriticalSection(&cons_cs);
	host_cpu_tls = TlsAlloc();
	if (host_cpu_tls == TLS_OUT_OF_INDEXES || host_cpu_tls >= 64) {
		log_line("TLS のスロットを TlsSlots (0〜63) の中に取れない (%lu)", (unsigned long)host_cpu_tls);
		return 2;
	}
	for (unsigned k = 0; k < ncpus; k++) {
		hcpu[k].cur_op = -1;
		hcpu[k].wake = CreateEventA(NULL, FALSE, FALSE, NULL);
		hcpu[k].stack = VirtualAlloc(NULL, HOST_STACK_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (!hcpu[k].wake || !hcpu[k].stack) {
			log_line("CPU %u のイベントかホストのスタックを作れない", k);
			return 2;
		}
	}
	cons_setup();
	cout_start();
	atexit(cout_flush_atexit);
	CloseHandle(CreateThread(NULL, 0, cons_reader, NULL, 0, NULL));
	/*
	 * このプロセスの Windows のタイマーの分解能を 1 ms にする (既定。環境変数 YDK_TIMER_RES=0 で切る)。Windows の既定
	 * (15.6 ms) では idle_wait の時間切れ (WaitForMultipleObjects) が 15.6 ms 刻みに丸められ、ゲストの短いタイマーが遅れる
	 * (YDK_PERF の「時間切れの寝過ぎ」)。g10k / g10l (2026-12-03、internal/design/perf-3.md の 11): 寝過ぎの 10〜16 ms の帯
	 * 6,792 → 11 回、カレンダーのその起動での初回 8 → 4 秒 (1 回ずつ、2 秒刻み)
	 */
	{
		const char *tr = getenv("YDK_TIMER_RES");
		if (!(tr && *tr == '0')) {
			typedef LONG(NTAPI * set_res_fn)(ULONG, BOOLEAN, PULONG);
			set_res_fn set_res = (set_res_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtSetTimerResolution");
			ULONG cur = 0;
			LONG st = set_res ? set_res(10000, TRUE, &cur) : -1;
			log_line("タイマーの分解能を 1 ms に (NtSetTimerResolution %#lx、今 %.2f ms)", (unsigned long)st, cur / 10000.0);
		}
	}
	{
		char uerr[256];
		if (uproc_init(wake_event, uerr, sizeof uerr) < 0) {
			log_line("%s", uerr);
			return 2;
		}
	}
	cpu_tls = TlsAlloc();
	if (cpu_tls == TLS_OUT_OF_INDEXES || cpu_tls >= 64) {
		log_line("TLS のスロットを TlsSlots (0〜63) の中に取れない (%lu)", (unsigned long)cpu_tls);
		return 2;
	}
	missing_base = VirtualAlloc(NULL, (size_t)MAX_MISSING * SLOT_SPAN, MEM_RESERVE, PAGE_NOACCESS);
	if (!missing_base) {
		log_line("まだ無い記号のための領域を予約できない");
		return 2;
	}
	AddVectoredExceptionHandler(1, veh);

	char err[1024];
	if (kload_open_at(argv[i], (void *)YDK_KERNEL_IMAGE_BASE, resolve, NULL, &img, err, sizeof err) < 0) {
		log_line("読み込めない: %s", err);
		return 2;
	}
	if (reserve_window() < 0)
		return 2;
	uint64_t image_hi = ((uint64_t)img.base + img.size + 0xffff) & ~0xffffull;
	/* 物理メモリ。physmap の [0, image の終わりの静的な物理番地) は触れないようにする (physmem.c) */
	if (physmem_init(mem_mb << 20, image_hi - YDK_KERNEL_MIN, err, sizeof err) < 0) {
		log_line("%s", err);
		return 2;
	}
	if (a64_dir && !(getenv("YDK_A64_WARM") && getenv("YDK_A64_WARM")[0] == '0')) {
		HANDLE wt = CreateThread(NULL, 0, a64_warm_thread, NULL, 0, NULL);
		if (wt)
			CloseHandle(wt);
	}
	a64_aot_tidy_start(); /* 変換したもののファイルの詰め直し (arm64 を使う時だけ。YDK_A64_AOT) */
	/* GPU (--gpu): region と BAR 0 を RAM の後ろの物理番地に置き、ライブラリで装置を作る */
	hostshare_set_local(share_local);
	if ((a64_dir && hostshare_add_a64(a64_dir, err, sizeof err) < 0) ||
	    (share_dir && hostshare_add(share_dir, share_nm, share_write, err, sizeof err) < 0) ||
	    (share_drives && hostshare_add_drives(share_skip, share_dwrite, err, sizeof err) < 0)) {
		log_line("共有: %s", err);
		return 2;
	}
	if (gpu_dll && hostgpu_init(gpu_dll, mem_mb << 20, err, sizeof err) < 0) {
		log_line("GPU: %s", err);
		return 2;
	}
	/*
	 * RAM ディスク: ファイルの中身を物理メモリの末尾 (4KB にそろえる) に置く。arch 層はその範囲を XNU に使わせず、
	 * デバイスツリーの RAMDisk に載せる (md0。boot-args の rd=md0 で root にする)
	 */
	uint64_t ramdisk_pa = 0, ramdisk_size = 0;
	if (ramdisk_path) {
		FILE *f = fopen(ramdisk_path, "rb");
		if (!f) {
			log_line("RAM ディスクのファイルを開けない: %s", ramdisk_path);
			return 2;
		}
		fseek(f, 0, SEEK_END);
		long n = ftell(f);
		fseek(f, 0, SEEK_SET);
		ramdisk_size = ((uint64_t)n + 0xfff) & ~0xfffull;
		if (n <= 0 || ramdisk_size > physmem_size() / 2) {
			log_line("RAM ディスクの大きさが合わない: %ld バイト", n);
			return 2;
		}
		ramdisk_pa = physmem_size() - ramdisk_size;
		uint8_t *dst = (uint8_t *)(uintptr_t)(YDK_PHYSMAP_BASE + ramdisk_pa);
		memset(dst, 0, ramdisk_size);
		if (fread(dst, 1, (size_t)n, f) != (size_t)n) {
			log_line("RAM ディスクのファイルを読めない: %s", ramdisk_path);
			return 2;
		}
		fclose(f);
		size_t nsys = 0, nmacho = 0;
		int rw = rd_rewrite(dst, (size_t)n, &nsys, &nmacho);
		if (rw < 0) {
			log_line("RAM ディスクの Mach-O か cpio が壊れている: %s", ramdisk_path);
			return 2;
		}
		log_line("RAM ディスク %s (%ld バイト) を物理番地 %#llx に置いた%s (Mach-O %zu 個、syscall の書き換え %zu)",
			 ramdisk_path, n, (unsigned long long)ramdisk_pa, rw == 2 ? " (cpio)" : rw ? " (Mach-O)" : "", nmacho,
			 nsys);
	}
	/*
	 * 起動時の kext: --kextdir の、無ければ xnu.dylib の横の xnu-kexts (xnu-arch-build.sh が作る。KPI の仮の kext
	 * の System.kext など) の下の *.kext を、RAM ディスクの下に置く。arch 層が /chosen/memory-map の Driver-* に載せる
	 */
	uint64_t bootkexts_pa = 0, bootkexts_size = 0;
	if (test == YDK_TEST_BOOT && !no_kexts) {
		char kerr[512];
		if (!kextdirs) {
			char d[MAX_PATH * 2];
			snprintf(d, sizeof d, "%s", argv[i]);
			char *sl = strrchr(d, '\\'), *sl2 = strrchr(d, '/');
			if (!sl || (sl2 && sl2 > sl))
				sl = sl2;
			if (sl)
				snprintf(sl + 1, sizeof d - (size_t)(sl + 1 - d), "xnu-kexts");
			else
				snprintf(d, sizeof d, "xnu-kexts");
			DWORD a = GetFileAttributesA(d);
			if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) &&
			    bootkext_add_dir(d, kerr, sizeof kerr) < 0) {
				log_line("%s", kerr);
				return 2;
			}
		}
		/* 画面: RAM ディスクの下 (その下に起動の時の kext) */
		uint64_t ktop = ramdisk_size ? ramdisk_pa : physmem_size();
		if (ktop > YDK_LOW_PLACE_TOP)
			ktop = YDK_LOW_PLACE_TOP; /* boot_args の 32 ビットの欄 (host.h)。上は arch 層が別の範囲にする */
		if (hostfb_enabled()) {
			ktop -= hostfb_region_size();
			hostfb_set_pa(ktop);
			memset((void *)(uintptr_t)(YDK_PHYSMAP_BASE + ktop), 0, (size_t)hostfb_region_size());
		}
		if (bootkext_place(ktop, &bootkexts_pa, &bootkexts_size, kerr, sizeof kerr) < 0) {
			log_line("%s", kerr);
			return 2;
		}
		if (bootkext_count())
			log_line("起動時の kext %u 個を物理番地 %#llx に置いた (%llu バイト)", bootkext_count(),
				 (unsigned long long)bootkexts_pa, (unsigned long long)bootkexts_size);
	}
	entry = (ydk_xnu_start_fn)kload_sym(&img, "_ydk_xnu_start");
	if (!entry) {
		log_line("入口 _ydk_xnu_start が無い (arch 層の入っていない dylib)");
		return 2;
	}
	fatal_trap = (ydk_xnu_fatal_trap_fn)kload_sym(&img, "_ydk_xnu_fatal_trap");
	trap_regs = (struct ydk_trap_regs *)kload_sym(&img, "_ydk_trap_regs");
	trap_entry = (uint64_t)(uintptr_t)kload_sym(&img, "_ydk_trap_entry");
	a64k_ranges = (volatile const uint64_t *)kload_sym(&img, "_ydk_a64k_ranges");
	poison_functions(argv[i]);
	if (kload_slide_header(&img) < 0) {
		log_line("Mach-O のヘッダの番地を直せない");
		return 2;
	}
	/*
	 * x86 の XNU は起動の早い段で TEXT を書き換える (static_if の ml_static_if_entry_patch。本物の x86 でもこの時点の
	 * TEXT は書き込める)。lockdown の段で読み出しと実行だけに戻す (まだ)
	 */
	{
		uint8_t *ta;
		size_t ts;
		DWORD old;
		if (kload_segment(&img, "__TEXT", &ta, &ts) < 0 || !VirtualProtect(ta, ts, PAGE_EXECUTE_READWRITE, &old)) {
			log_line("__TEXT を書き込み可にできない (err=%lu)", GetLastError());
			return 2;
		}
	}
	log_line("XNU を %p に置いた (rebase %zu、bind %zu、まだ無い記号 %d 個、塞いだ関数 %d 個)", (void *)img.base,
		 img.rebases, img.binds, nmissing, npoison);

	uint32_t nhfiles = 0;
	const struct ydk_hfile *hfiles = hostfs_table(&nhfiles);
	if (hostdirs) {
		char herr[512];
		if (hostfs_finish(herr, sizeof herr) < 0) {
			log_line("%s", herr);
			return 1;
		}
		log_line("ホストのファイル %u 個 (--hostdir)", nhfiles);
		/* YDK_RTPATCH_COMPACT=only: 書き換えの表を表だけの形に変えたら (hostfs.c の tab_compact_all)、ゲストを起こさずに終わる */
		const char *cm = getenv("YDK_RTPATCH_COMPACT");
		if (cm && !strcmp(cm, "only")) {
			log_line("表だけの形に変えたので終わる (YDK_RTPATCH_COMPACT=only)");
			return 0;
		}
		/* YDK_DSCTAB=only: 共有キャッシュの組の表を書いたら (hostfs.c の dsc_tab_thread)、ゲストを起こさずに終わる */
		const char *dt = getenv("YDK_DSCTAB");
		if (dt && !strcmp(dt, "only")) {
			log_line("共有キャッシュの表を書いたので終わる (YDK_DSCTAB=only)");
			return 0;
		}
		if (hostfs_patch_pages())
			log_line("コードのページの書き換えの表: %zu ページ (--patchdir)", hostfs_patch_pages());
	}

	/*
	 * 共有キャッシュのビュー (既定で使う。YDK_DSCVIEW=0 で使わない)。影の置き場所: --shadowdir、環境変数 YDK_SHADOW_DIR、
	 * YDK_PATCH_CACHE (YDK_DSCVIEW=1 の時だけ)、
	 * 最初の --patchdir の親の shadow (download/work/bs26 なら download/work/shadow) の順
	 */
	{
		char sd[MAX_PATH * 2] = "";
		const char *e1 = getenv("YDK_SHADOW_DIR"), *e2 = getenv("YDK_PATCH_CACHE"), *on = getenv("YDK_DSCVIEW");
		if (shadow_dir)
			snprintf(sd, sizeof sd, "%s", shadow_dir);
		else if (e1 && *e1)
			snprintf(sd, sizeof sd, "%s", e1);
		else if (e2 && *e2 && on && *on == '1')
			snprintf(sd, sizeof sd, "%s", e2); /* 書き換えの表の置き場所は、YDK_DSCVIEW=1 と言われた時だけ (RAM ディスクのことがある) */
		else if (first_patchdir) {
			snprintf(sd, sizeof sd, "%s", first_patchdir);
			size_t l = strlen(sd);
			while (l > 0 && (sd[l - 1] == '\\' || sd[l - 1] == '/'))
				sd[--l] = 0;
			char *sl = strrchr(sd, '\\'), *s2 = strrchr(sd, '/');
			sl = s2 > sl ? s2 : sl;
			if (sl)
				snprintf(sl + 1, sizeof sd - (size_t)(sl + 1 - sd), "shadow");
			else
				snprintf(sd, sizeof sd, "shadow");
		}
		shadow_init(sd);
	}

	uint32_t ndisks_v = 0;
	(void)hostdisk_table(&ndisks_v);
	/*
	 * --a64= フォルダに iSC 仮想ディスク (isc.img) があり、既に起動ディスク (--disk) が付いている時は自動で追加する
	 * (arm64e の apfs_boot_util がマウントする xART / iSCPreboot / Hardware と、mobileactivationd 向け。YDK_A64_ISC=0 で切る)
	 */
	if (a64_dir && ndisks_v > 0 && (!getenv("YDK_A64_ISC") || getenv("YDK_A64_ISC")[0] != '0')) {
		char isc[MAX_PATH * 2];
		if (snprintf(isc, sizeof isc, "%s\\isc.img", a64_dir) < (int)sizeof isc && GetFileAttributesA(isc) != INVALID_FILE_ATTRIBUTES) {
			char derr[512];
			if (hostdisk_add(isc, derr, sizeof derr) == 0)
				log_line("arm64 iSC 仮想ディスク: %s", isc);
			else
				eprintf("ydkd-xnu: arm64 iSC 仮想ディスクを開けない (%s): %s\n", isc, derr);
		}
	}
	(void)hostdisk_table(&ndisks_v);
	ops = (struct ydk_host_ops){
		.size = sizeof ops - (bad_ops ? 8 : 0),
		.version = YDK_HOST_OPS_VERSION,
		.cpu_tls_index = cpu_tls,
		.test = test,
		.write = host_write,
		.tls_set = host_tls_set,
		.halt = host_halt,
		.addr2sym = host_addr2sym,
		.cmdline = test == YDK_TEST_BOOT ? defaults_boot_args(cmdline) : cmdline,
		.phys_size = physmem_size(),
		.image_base = (uint64_t)img.base,
		.image_size = image_hi - (uint64_t)img.base,
		.kmap = host_kmap,
		.kunmap = host_kunmap,
		.kprotect = host_kprotect,
		.idle_wait = host_idle_wait,
		.ramdisk_pa = ramdisk_pa,
		.ramdisk_size = ramdisk_size,
		.uproc_create = host_uproc_create,
		.uproc_destroy = host_uproc_destroy,
		.umap = host_umap,
		.uunmap = host_uunmap,
		.uprotect = host_uprotect,
		.urun = host_urun,
		.upoll = host_upoll,
		.utake = host_utake,
		.uthread_exit = host_uthread_exit,
		.umailbox = uproc_mailbox(),
		.cons_getc = host_cons_getc,
		.utc_time = host_utc_time,
		.ustop = host_ustop,
		.hfiles = hfiles,
		.nhfiles = nhfiles,
		.hfile_read = host_hfile_read,
		.ufree = host_ufree,
		.ubusy = host_ubusy,
		.bootkexts_pa = bootkexts_pa,
		.bootkexts_size = bootkexts_size,
		.disks = hostdisk_table(&ndisks_v),
		.ndisks = ndisks_v,
		.disk_io = host_disk_io,
		.page_patch = host_page_patch,
		.rw_map = hostfs_rw_map(),
		.page_orig = host_page_orig,
		.code_ingest = host_code_ingest,
		.nvram_io = nvram_path ? host_nvram_io : NULL,
		.disk_unmap = host_disk_unmap,
		.shadow_enabled = shadow_enabled() ? 1u : 0u,
		.shadow_open = host_shadow_open,
		.shadow_same = host_shadow_same,
	.shadow_band = host_shadow_band,
		.ushadow_sync = host_ushadow_sync,
		.ncpus = ncpus,
		.cpu_start = host_cpu_start,
		.cpu_wake = host_cpu_wake,
		.input_present = hostfb_enabled() ? 1u : 0u,
		.input_mailbox = hostinput_mailbox(),
		.input_poll = hostinput_poll,
		.smc_present = smc_present ? 1u : 0u,
		.smc_io = smc_present ? host_smc_io : NULL,
		.ugetregs = host_ugetregs,
		.ua64 = host_ua64,
		.a64_simd = host_a64_simd,
		.smbios_kv = smbios_kv,
		.share_names = hostshare_names(),
		.share_count = hostshare_count(),
		.audio_present = hostaudio_present(),
		.share_call = host_share_call,
		.clip_call = hostclip_enabled() ? host_clip_call : NULL,
		.udbg_site = host_udbg_site,
		.blob_get = host_blob_get,
		.blob_put = host_blob_put,
		.uslot = host_uslot,
		.uproc_create_ex = host_uproc_create_ex,
		.umap_batch = host_umap_batch,
		.ushadow_sync_units = host_ushadow_sync_units,
	};
	hostinput_init(input_wake);
	if (a64_dir && strstr(cmdline, "ydk_ios=1"))
		hostinput_set_ios(a64_dir);
	hostclip_start();
	hostinput_ime_start();
	hostfb_info(&ops.fb_pa, &ops.fb_width, &ops.fb_height, &ops.fb_rowbytes);
	ops.trap_debug = (uint32_t)uproc_trap_debug();
	if (hostnet_start(input_wake)) {
		ops.net_present = 1;
		hostnet_mac(ops.net_mac);
		ops.net_mailbox = hostnet_mailbox();
		ops.net_send = host_net_send;
		ops.net_recv = hostnet_recv;
	}
	if (hostgpu_present()) {
		struct hostgpu_bars gb;
		hostgpu_bars(&gb);
		ops.gpu_present = 1;
		ops.gpu_bars[0] = gb.bar0_pa;
		ops.gpu_bars[1] = gb.bar0_size;
		ops.gpu_bars[2] = gb.bar2_pa;
		ops.gpu_bars[3] = gb.bar2_size;
		ops.gpu_mailbox = hostgpu_mailbox();
		ops.gpu_cfg = host_gpu_cfg;
		hostgpu_set_wake(input_wake);
	}
	dscfill_set_wake(input_wake); /* 共有キャッシュの中身をゲストに読ませる頼み (dscfill.c、YDK_DSCFILL) */
	hostfb_start();
	hostseamless_start();
	/* STACK_SIZE_PARAM_IS_A_RESERVATION を付けないので、XNU_STACK がそのままコミットされる */
	HANDLE t = CreateThread(NULL, XNU_STACK, xnu_thread, NULL, 0, &xnu_tid);
	hcpu[0].thread = t;
	hcpu[0].tid = xnu_tid;
	if (!t) {
		log_line("XNU のスレッドを作れない (err=%lu)", GetLastError());
		return 2;
	}
	if (getenv("YDK_PROFILE")) {
		/* YDK_PROFILE=mark: 区切りの印ごとに区間の分を出す (prof_mark_dump)。それ以外は終わりにまとめて (前の形) */
		if (!strcmp(getenv("YDK_PROFILE"), "mark")) {
			prof_ring = VirtualAlloc(NULL, sizeof *prof_ring * PROF_RING, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
			prof_mark_mode = prof_ring != NULL;
		}
		veh_prof_enabled = !prof_mark_mode;
		prof_on = 1;
		atexit(prof_dump);
		CloseHandle(CreateThread(NULL, 0, prof_thread, NULL, 0, NULL));
	}
	/*
	 * 見張り: --watchdog は全体の時間、--stall はコンソールへの出力が止まった時間 (起動が止まったら早く次へ進むため。
	 * 止まった所のスレッドの一覧を出して 9 で終わる)
	 */
	last_out_ms = GetTickCount64();
	ULONGLONG t0 = GetTickCount64(), last_snap = t0;
	for (;;) {
		if (WaitForSingleObject(t, 500) != WAIT_TIMEOUT)
			break;
		ULONGLONG now = GetTickCount64();
		if (ydk_perf && now - last_snap >= 10000) {
			last_snap = now;
			perf_snap((unsigned)((now - t0) / 1000));
		}
		/*
		 * 環境変数 YDK_DUMP_FILE=ファイル: そのファイルが現れたら、中身 (1 行目。名前,名前...) の名前の ydkproc の
		 * スレッドの一覧 (呼び出しの鎖つき) を出し、ファイルを消して走り続ける。止めずに、虹色のくるくるの間の主の
		 * スレッドを見るため (前は見張りで止めた時しか出せなかった)
		 */
		static const char *dump_file = (const char *)-1;
		if (dump_file == (const char *)-1)
			dump_file = getenv("YDK_DUMP_FILE");
		if (dump_file && *dump_file && GetFileAttributesA(dump_file) != INVALID_FILE_ATTRIBUTES) {
			char names[256] = "";
			FILE *df = fopen(dump_file, "r");
			if (df) {
				if (!fgets(names, sizeof names, df))
					names[0] = 0;
				fclose(df);
			}
			DeleteFileA(dump_file);
			names[strcspn(names, "\r\n")] = 0;
			_putenv_s("YDK_DUMP_NAMES", names);
			eprintf("ydkd-xnu: 頼まれた一覧 (t=%u 秒、名前 %s)\n", (unsigned)((now - t0) / 1000),
				names[0] ? names : "(全部)");
			uproc_dump();
			eprintf("ydkd-xnu: 頼まれた一覧の終わり\n");
			fflush(stderr);
		}
		if (watchdog_sec && now - t0 >= (ULONGLONG)watchdog_sec * 1000)
			watchdog_fire(t, watchdog_sec, 0);
		if (stall_sec && now - last_out_ms >= (ULONGLONG)stall_sec * 1000)
			watchdog_fire(t, stall_sec, 1);
		if (uproc_crash_upid)
			watchdog_fire(t, 0, 2);
	}
	if (entry_result != YDK_XNU_START_OK) {
		log_line("入口が %d を返した%s", (int)entry_result,
			 entry_result == YDK_XNU_START_EBADOPS ? " (取り決めの大きさか版が違う)" : "");
		return 5;
	}
	return 0;
}
