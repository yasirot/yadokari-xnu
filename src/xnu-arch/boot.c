/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: XNU の起動 (x86 の vstart と i386_init に当たる所)。ydkd-xnu --boot で ydk_xnu_start が呼ぶ。
 *
 * vstart / i386_init (osfmk/i386/i386_init.c) をそのまま写さず、機種に依らない XNU の起動の処理を同じ順で呼ぶ。
 * x86 の特権の要る処理 (GDT / IDT、MSR、ページの表、APIC) は呼ばない。足りない所は、ydkd-xnu が名指しする
 * (まだ無い記号、特権命令、塞いだ関数、固まったときの見張り)。そこを 1 つずつ arch 層で埋める。
 *
 * 段 (internal/design/x1-plan.md の「段の刻み方」) ごとに「xnu: boot: ...」の行を出し、試験にする。
 *   段 1: 起動の表の KPRINTF 段まで (kernel_startup_bootstrap、timer_call_init、kernel_startup_initialize_upto)
 */
#include <stdint.h>
#include <string.h>
#include <i386/cpu_data.h>
#include <kern/startup.h>
#include <kern/timer_call.h>
#include <pexpert/pexpert.h>
#include <pexpert/i386/boot.h>
#include <mach/vm_param.h>
#include <kern/debug.h>
#include <i386/pmap.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;
extern void kprintf(const char *fmt, ...) __printflike(1, 2);
extern vm_offset_t ml_static_ptovirt(vm_offset_t paddr);
void *ydk_devtree_build(uint32_t *len);
void ydk_crypto_register(void);
void ydk_pthread_register(void);
void ydk_amfi_register(void);
int ydk_real_amfi(void);
int ydk_halt_restart(unsigned int type);
extern int (*PE_halt_restart)(unsigned int type);
/* osfmk/i386/tsc.c、rtclock.c */
extern void tsc_init(void);
extern void rtclock_early_init(void);
extern uint64_t tscFreq;
/* osfmk/i386/mp_desc.c、i386_vm_init.c */
extern unsigned int max_cpus_from_firmware;
extern void cpu_init(void);
extern void ml_set_max_cpus(unsigned int max_cpus);
extern void i386_vm_init(uint64_t maxmem, boolean_t IA32e, boot_args *args);

/* ブートローダー (EFI) が渡すもの。今はコマンドラインだけを埋める。メモリの表とデバイスツリーは、要る所が名指し
 * されたときに足す */
static boot_args ydk_boot_args;
static EfiMemoryRange ydk_memmap[2];

/* osfmk/i386/i386_init.c、i386_vm_init.c、mp_desc.c */
extern char *physfree;
extern pmap_paddr_t first_avail;
extern uint64_t physmap_base, physmap_max;
extern cpu_data_t *cpu_data_alloc(boolean_t is_boot_cpu);
extern void cpu_desc_init(cpu_data_t *cdp);
extern vm_offset_t vm_kernel_base, vm_kernel_top, vm_kernel_stext, vm_kernel_etext;
extern const char version[];
extern pml4_entry_t *IdlePML4;
/* osfmk/kern、osfmk/i386 */
extern thread_t thread_bootstrap(void);
extern void machine_set_current_thread(thread_t thread);
extern void processor_bootstrap(void);
extern void machine_startup(void);
extern void PE_create_console(void);

/* 起動引数の文字列 line に「name=」で始まる語があるか (PE_parse_boot_argn は PE_init_platform の後でないと使えない) */
static int
PE_parse_boot_arg_str_ydk(const char *name, const char *line)
{
	size_t n = strlen(name);
	for (const char *p = line; *p;) {
		while (*p == ' ') {
			p++;
		}
		if (strncmp(p, name, n) == 0 && p[n] == '=') {
			return 1;
		}
		while (*p && *p != ' ') {
			p++;
		}
	}
	return 0;
}

/* 起動引数の文字列 line に語 flag (-v など) がそのままあるか */
static int
ydk_boot_arg_flag(const char *flag, const char *line)
{
	size_t n = strlen(flag);
	for (const char *p = line; *p;) {
		while (*p == ' ') {
			p++;
		}
		if (strncmp(p, flag, n) == 0 && (p[n] == ' ' || p[n] == 0)) {
			return 1;
		}
		while (*p && *p != ' ') {
			p++;
		}
	}
	return 0;
}

/* 起動引数 ydk_stop=<段> のとき、その段の終わりで戻る (試験を段ごとに固定するため) */
static int
ydk_stop_at(int stage)
{
	int stop = 0;
	if (PE_parse_boot_argn("ydk_stop", &stop, sizeof(stop)) && stop == stage) {
		kprintf("xnu: boot: stopped after stage %d (ydk_stop)\n", stage);
		return 1;
	}
	return 0;
}

/*
 * 起動引数 ydk_fbtest=1: 起動の画面 (--fb) の物理番地を ml_io_map で置き、試しの模様を描く (カーネルの番地 → pmap →
 * ホストのビュー → ホストのウィンドウの道を、ydkd-xnu の YDK_FB_DUMP で確かめる)。
 * 模様: 上の 1/4 を左から赤、緑、青、白の 4 本の帯、残りは灰色 (0x404040)、真ん中に 64x64 の黄色の四角。
 * 画素は xRGB (メモリの中では B G R x)
 */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
static void
ydk_fb_test_pattern(void)
{
	int on = 0;
	if (!ydk_host->fb_width || !PE_parse_boot_argn("ydk_fbtest", &on, sizeof(on)) || !on) {
		return;
	}
	uint32_t w = ydk_host->fb_width, h = ydk_host->fb_height, rb = ydk_host->fb_rowbytes;
	vm_offset_t va = ml_io_map((vm_offset_t)ydk_host->fb_pa, (vm_size_t)rb * h);
	static const uint32_t bars[4] = {0x00ff0000, 0x0000ff00, 0x000000ff, 0x00ffffff};
	for (uint32_t y = 0; y < h; y++) {
		uint32_t *row = (uint32_t *)(va + (vm_offset_t)y * rb);
		for (uint32_t x = 0; x < w; x++) {
			uint32_t px = y < h / 4 ? bars[x * 4 / w] : 0x00404040;
			if (x >= w / 2 - 32 && x < w / 2 + 32 && y >= h / 2 - 32 && y < h / 2 + 32) {
				px = 0x00ffff00;
			}
			row[x] = px;
		}
	}
	kprintf("xnu: boot: fb test pattern %ux%u at pa %#llx va %#lx\n", w, h, (unsigned long long)ydk_host->fb_pa,
	    (unsigned long)va);
}

/*
 * 案 A: kload は Mach-O のヘッダの番地 (セグメントとセクション) を、置いた番地 (窓の形) に直している。XNU はそれを
 * 整数として読む (i386_vm_init の vm_kernel_base など) ので、本物の形にする (ホストはロードの後でヘッダを読まない)
 */
#include <mach-o/loader.h>
extern struct mach_header_64 _mh_execute_header;
static void
ydk_header_to_xnu(void)
{
	struct mach_header_64 *mh = &_mh_execute_header;
	struct load_command *lc = (struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		if (lc->cmd == LC_SEGMENT_64) {
			struct segment_command_64 *sg = (struct segment_command_64 *)lc;
			sg->vmaddr = ydk_xnu_addr(sg->vmaddr);
			struct section_64 *sc = (struct section_64 *)(sg + 1);
			for (uint32_t k = 0; k < sg->nsects; k++) {
				sc[k].addr = ydk_xnu_addr(sc[k].addr);
			}
		}
		lc = (struct load_command *)((char *)lc + lc->cmdsize);
	}
}

/*
 * boot.efi が物理メモリに置いて boot_args で渡すファイル。本物の Intel Mac では boot.efi が Preboot の
 * <グループの UUID>/usr/standalone/OS.dmg.root_hash (root hash の IM4P) と OS.dmg.root_hash.x86legacyap.im4m (その
 * manifest) を読み、boot_args の arvRootHash* / arvManifest* で渡す。apfs.kext は IOGetARVRootHashData /
 * IOGetARVManifestData (IOKeyStoreHelper.cpp) で受け取り、封印したスナップショットの root hash を確かめる。
 * ここではホストが --hostdir=/.ydk-efi=<dir> で見せるファイル (play.ps1 が Preboot から取り出す) を、first_avail の
 * ページに置く (IdlePML4 と同じく physmap から書く)。物理番地を返し、大きさを *size に書く。無ければ 0
 */
static uint64_t
ydk_efi_load(const char *path, uint64_t *size)
{
	*size = 0;
	if (ydk_host->hfile_read == NULL) {
		return 0;
	}
	for (uint32_t i = 0; i < ydk_host->nhfiles; i++) {
		const struct ydk_hfile *h = &ydk_host->hfiles[i];
		if (strcmp(h->path, path) != 0 || h->size == 0 || h->size > 16 * 1024 * 1024) {
			continue;
		}
		uint64_t pa = first_avail, len = round_page(h->size);
		void *va = (void *)(uintptr_t)(physmap_base + pa);
		bzero(va, len);
		if (ydk_host->hfile_read(i, 0, va, h->size) != 0) {
			kprintf("xnu: boot: %s を読めない\n", path);
			return 0;
		}
		first_avail += len;
		physfree += len;
		*size = h->size;
		kprintf("xnu: boot: %s (%llu バイト) を物理 %#llx に置いた\n", path, (unsigned long long)h->size,
		    (unsigned long long)pa);
		return pa;
	}
	return 0;
}

int32_t ydk_boot(void);
int32_t
ydk_boot(void)
{
	ydk_header_to_xnu();
	ydk_boot_args.Revision = kBootArgsRevision2_0;
	ydk_boot_args.Version = kBootArgsVersion2;
	ydk_boot_args.efiMode = kBootArgsEfiMode64;
	strlcpy(ydk_boot_args.CommandLine, ydk_host->cmdline ? ydk_host->cmdline : "",
	    sizeof(ydk_boot_args.CommandLine));
	/*
	 * カーネルのスタックは既定で 64KB (x86 の 16KB の 4 倍)。ページフォルトや模倣する命令のたびに、Windows が例外の
	 * 記録と CONTEXT (合わせて数 KB) をそのスタックに積むため。起動引数で決めてあればそちら
	 */
	if (!PE_parse_boot_arg_str_ydk("kernel_stack_pages", ydk_boot_args.CommandLine)) {
		strlcat(ydk_boot_args.CommandLine, ydk_boot_args.CommandLine[0] ? " kernel_stack_pages=16" :
		    "kernel_stack_pages=16", sizeof(ydk_boot_args.CommandLine));
	}
	/*
	 * user_trap のページフォルトの前後で FP/SIMD の状態のハッシュを比べる見張り (DEVELOPMENT) を既定で切る。ユーザーの
	 * FP の状態は ydkproc のスレッドにあり、PCB の ifps と CPU のレジスタはカーネル (ホスト) の側のものなので、
	 * vm_fault の中でディスクを読んだりスレッドが切り替わったりすると変わり、誤って panic する
	 */
	if (!PE_parse_boot_arg_str_ydk("fpsimd_fault_popc", ydk_boot_args.CommandLine)) {
		strlcat(ydk_boot_args.CommandLine, " fpsimd_fault_popc=0", sizeof(ydk_boot_args.CommandLine));
	}
	/*
	 * ydk_recovery=1: macOS の Recovery (BaseSystem) から起動する。本物の boot.efi と同じく kBootArgsFlagCSRBoot を
	 * 立てる (kern_csr.c の csr_allow_all。BaseSystem の共有キャッシュには SIP の印 SF_RESTRICTED が無く、立てないと
	 * 共有キャッシュを置けない)
	 */
	if (PE_parse_boot_arg_str_ydk("ydk_recovery", ydk_boot_args.CommandLine)) {
		ydk_boot_args.flags |= kBootArgsFlagCSRBoot;
	}
	/*
	 * ydk_unauth_root=1: 入れた macOS (段 3) の封印の確かめを外す。kBootArgsFlagCSRBoot で csr_allow_all になり、
	 * csr_check(CSR_ALLOW_UNAUTHENTICATED_ROOT) と csr_check(CSR_ALLOW_APPLE_INTERNAL) が許す側を返すので、apfs.kext の
	 * is_root_hash_authentication_required が偽になる (boot.efi の root hash はここには無い。internal/design/install-stage3.md)
	 */
	if (PE_parse_boot_arg_str_ydk("ydk_unauth_root", ydk_boot_args.CommandLine)) {
		ydk_boot_args.flags |= kBootArgsFlagCSRBoot;
		/*
		 * ydk_user_noint=1 (既定): ユーザー空間の SIP の確かめには CSR_ALLOW_APPLE_INTERNAL を許さないと答える (パッチ 0038)。
		 * CSRBoot で全部許すと launchd が「社内の版」と覚え、MobileAsset が社内のサーバー gdmf-staging-int.apple.com
		 * (外からは引けない) に問い合わせて、Xcode の iOS のシミュレーターなどが落とせなかった (12-06)。カーネルの中の
		 * csr_check (AMFI の AMFITrustedKeys、apfs) は変わらない。ydk_user_noint=0 で前の形
		 */
		if (!PE_parse_boot_arg_str_ydk("ydk_user_noint", ydk_boot_args.CommandLine)) {
			strlcat(ydk_boot_args.CommandLine, " ydk_user_noint=1", sizeof(ydk_boot_args.CommandLine));
		}
	}
	kprintf("xnu: boot: boot-args \"%s\"\n", ydk_boot_args.CommandLine);

	/*
	 * デバイスツリー (devtree.c)。boot_args には物理番地で渡す。静的な対応 (machine_routines.c の
	 * ml_static_ptovirt: 物理 p = VM_MIN_KERNEL_ADDRESS | p) の逆で、image の中の番地から作る
	 */
	uint32_t dtlen = 0;
	void *dt = ydk_devtree_build(&dtlen);
	if (dt == NULL) {
		panic("ydk: device tree buffer too small");
	}
	vm_offset_t dtphys = (vm_offset_t)dt & ~VM_MIN_KERNEL_ADDRESS;
	if (ml_static_ptovirt(dtphys) != (vm_offset_t)dt || dtphys > UINT32_MAX) {
		panic("ydk: device tree %p has no static physical address", dt);
	}
	/*
	 * 起動の画面 (EFI の framebuffer に当たる): ホストの --fb。XNU の文字の画面 (-v) と、IOGraphics の
	 * IONDRVFramebuffer (getConsoleInfo) が使う。番地は物理番地
	 */
	if (ydk_host->fb_width) {
		/* -v (詳しい起動) なら文字の画面 (本物の boot.efi と同じ。XNU のコンソールの文字が画面に出る) */
		ydk_boot_args.Video.v_display = ydk_boot_arg_flag("-v", ydk_boot_args.CommandLine) ? FB_TEXT_MODE : GRAPHICS_MODE;
		ydk_boot_args.Video.v_rowBytes = ydk_host->fb_rowbytes;
		ydk_boot_args.Video.v_width = ydk_host->fb_width;
		ydk_boot_args.Video.v_height = ydk_host->fb_height;
		ydk_boot_args.Video.v_depth = 32;
		ydk_boot_args.Video.v_baseAddr = ydk_host->fb_pa;
	}
	ydk_boot_args.deviceTreeP = (uint32_t)dtphys;
	ydk_boot_args.deviceTreeLength = dtlen;

	/*
	 * image と物理メモリ (ホストの取り決めの image_base / image_size、phys_size)。image の静的な物理番地は
	 * image_base - VM_MIN_KERNEL_ADDRESS (= KERNEL_BASE_OFFSET の 1MB なので、KASLR のスライドは 0)。大きさはホストが
	 * 予約した分 (64KB に切り上げ) を使い、その次のページから先を空きの物理メモリにする
	 */
	ydk_boot_args.kaddr = (uint32_t)(ydk_xnu_addr(ydk_host->image_base) - VM_MIN_KERNEL_ADDRESS);
	ydk_boot_args.ksize = (uint32_t)ydk_host->image_size;
	ydk_boot_args.PhysicalMemorySize = ydk_host->phys_size;
	/*
	 * EFI のメモリの表: 物理メモリ全体を使える 1 つの範囲にする。image の分は first_avail より下なので使われない。
	 * RAM ディスク (ホストが物理メモリの末尾に置く) があれば、その手前で切る (XNU は使わない)
	 */
	ydk_memmap[0].Type = kEfiConventionalMemory;
	ydk_memmap[0].PhysicalStart = 0;
	/* 起動時の kext (版 14。RAM ディスクの下にある) があれば、さらにその手前で切る */
	uint64_t mem_top = ydk_host->ramdisk_size ? ydk_host->ramdisk_pa : ydk_host->phys_size;
	if (ydk_host->bootkexts_size && ydk_host->bootkexts_pa < mem_top) {
		mem_top = ydk_host->bootkexts_pa;
	}
	/* 画面 (版 17。起動の時の kext のさらに下) */
	if (ydk_host->fb_width && ydk_host->fb_pa < mem_top) {
		mem_top = ydk_host->fb_pa;
	}
	/* SMBIOS の表 (版 28。devtree.c の smbios_place が画面のさらに下に置いた。AppleSMBIOS が物理番地で読む) */
	extern uint64_t ydk_smbios_pa;
	if (ydk_smbios_pa && ydk_smbios_pa < mem_top) {
		mem_top = ydk_smbios_pa;
	}
	/*
	 * 物理メモリの上端を 2MB (512 ページ) 境界にそろえる (12-15):
	 * i386_vm_init は avail_end = (NumberOfPages - 1) * PAGE_SIZE にし、x86_64/pmap.c は pv_lock_table の直後に
	 * pv_lock_table_size(npages) = (npages + 7) / 8 バイト足して pv_hash_lock_table を置く。NumberOfPages が 32 の倍数で
	 * ないと (例: 2GB で bootkexts_pa 0x7fe10000 → npages 0x7fe0f → 0xffc2 バイト)、pv_hash_lock_table が 4 バイト境界から
	 * 2 バイトずれ、lock btsl / btrl が 64B キャッシュライン境界をまたぐ split lock になり 1 回 約 7 µs 止まる
	 */
	mem_top &= ~(uint64_t)0x1fffffull;
	ydk_memmap[0].NumberOfPages = mem_top >> 12;
	/*
	 * 画面と kext は min(上端, YDK_LOW_PLACE_TOP) の下に詰めてある (host.h)。物理メモリが 4GB を超える時は、その上から
	 * 上端までをもう 1 つの使える範囲にする
	 */
	uint64_t top = (ydk_host->ramdisk_size ? ydk_host->ramdisk_pa : ydk_host->phys_size) & ~(uint64_t)0x1fffffull;
	uint64_t place_top = top < YDK_LOW_PLACE_TOP ? top : YDK_LOW_PLACE_TOP;
	uint32_t nmap = 1;
	if (mem_top < top && place_top < top) {
		ydk_memmap[1].Type = kEfiConventionalMemory;
		ydk_memmap[1].PhysicalStart = place_top;
		ydk_memmap[1].NumberOfPages = (top - place_top) >> 12;
		nmap = 2;
	}
	ydk_boot_args.MemoryMap = (uint32_t)((vm_offset_t)ydk_memmap & ~VM_MIN_KERNEL_ADDRESS);
	ydk_boot_args.MemoryMapSize = nmap * (uint32_t)sizeof(ydk_memmap[0]);
	ydk_boot_args.MemoryMapDescriptorSize = sizeof(ydk_memmap[0]);
	/* vstart がすること: physfree と first_avail (image の後の最初の物理ページ)、physmap (i386_init.c の physmap_init) */
	physfree = (char *)(uintptr_t)(((uint64_t)ydk_boot_args.kaddr + ydk_boot_args.ksize + PAGE_SIZE - 1) & ~(uint64_t)PAGE_MASK);
	first_avail = (vm_offset_t)physfree;
	physmap_base = YDK_PHYSMAP_BASE_XNU;
	physmap_max = YDK_PHYSMAP_BASE_XNU + ydk_host->phys_size;
	/*
	 * カーネルの pmap の根の表 (vstart の Idle_PTs_init が作るもの)。x86 の pmap は根を ID_MAP_VTOP(IdlePML4) の物理番地で
	 * 持ち、physmap から読むので、物理メモリ (セクション) の中のページでなければならない。first_avail の 1 ページを取る
	 * (physmap の番地の下 32 ビットが物理番地になる。物理メモリが 4GB 未満の間だけ成り立つ)
	 */
	IdlePML4 = (pml4_entry_t *)(uintptr_t)(physmap_base + first_avail);
	bzero(IdlePML4, PAGE_SIZE);
	if ((uint64_t)(uintptr_t)ID_MAP_VTOP(IdlePML4) != first_avail) {
		panic("ydk: IdlePML4 %p does not map back to physical %#llx", IdlePML4, (unsigned long long)first_avail);
	}
	first_avail += PAGE_SIZE;
	physfree += PAGE_SIZE;
	/* ARV (封印したシステムの root hash と manifest)。ydk_efi_load の前の説明 */
	ydk_boot_args.arvRootHashStart = ydk_efi_load("/.ydk-efi/root_hash", &ydk_boot_args.arvRootHashSize);
	ydk_boot_args.arvManifestStart = ydk_efi_load("/.ydk-efi/manifest", &ydk_boot_args.arvManifestSize);
	kprintf("xnu: boot: kaddr %#x ksize %#x phys %llu MB first_avail %#llx physmap %#llx\n", ydk_boot_args.kaddr,
	    ydk_boot_args.ksize, (unsigned long long)(ydk_host->phys_size >> 20), (unsigned long long)first_avail,
	    (unsigned long long)physmap_base);

	/* vstart: 起動の引数とプラットフォームの初期化 */
	PE_init_platform(FALSE, &ydk_boot_args);
	/* vstart の中 (physmap_init など) で最初に呼ばれる早い乱数。種はデバイスツリーの /chosen/random-seed */
	(void)early_random();
	/* corecrypto の kext の代わりの暗号の関数の表 (crypto_ydk.c) */
	ydk_crypto_register();
	/* pthread の kext の代わりの表 (pthread_ydk.c。bsd_init の pthread_init と forkproc が使う) */
	ydk_pthread_register();
	/*
	 * AMFI の kext の代わりの表 (amfi_ydk.c)。本物の AMFI のモード (ydk_realamfi=1。macf_ydk.c) では本物の kext が
	 * 登録する (2 回目の amfi_interface_register は panic する) ので、ここでは登録しない
	 */
	if (!ydk_real_amfi()) {
		ydk_amfi_register();
	}
	/* 電源を切る / 再起動 (本物の Intel Mac では AppleACPIPlatform が置く。machine_routines.c) */
	PE_halt_restart = ydk_halt_restart;
	/* vstart: CPU 0 の cpu_data (cpu_processor を入れる) */
	cpu_data_alloc(TRUE);
	/* vstart: 記述子の表 (GDT、IDT、TSS) をメモリの中に作る。CPU に読ませる cpu_desc_load (lgdt など) は呼ばない */
	cpu_desc_init(cpu_datap(0));
	kprintf("xnu: boot: PE_init_platform done\n");

	/* i386_init: 時計 (TSC の周波数は cpuid の 0x15 などから。mach_absolute_time がここから使える) */
	tsc_init();
	rtclock_early_init();
	kprintf("xnu: boot: tsc %llu Hz\n", (unsigned long long)tscFreq);

	kernel_startup_bootstrap();
	kprintf("xnu: boot: kernel_startup_bootstrap done (TUNABLES, TIMEOUTS, LOCKS)\n");
	timer_call_init();
	/* CPU のタイマーの待ち行列と、CPU が走っている印 (cpu_running。無いとタイマーの時刻が設定されない) */
	cpu_init();
	kernel_startup_initialize_upto(STARTUP_SUB_KPRINTF);
	kprintf("xnu: boot: reached KPRINTF\n");
	if (ydk_stop_at(1)) {
		return 0;
	}

	/* i386_init の続き */
	/*
	 * シリアルのコンソール (serial_ydk.c がホストのコンソールにつなぐ)。i386_init の boot-arg serial と同じことを
	 * 既定で入れる: 出力をシリアルに (console と /dev/console の文字がホストに出る)、入力も (シリアルの
	 * キーボードのスレッドがホストの標準入力を tty に入れる)
	 */
	{
		extern unsigned int serialmode;
		extern bool serial_console_enabled;
		extern int switch_to_serial_console(void);
		extern int disableConsoleOutput;
		serialmode = 0x1 | 0x2; /* SERIALMODE_OUTPUT | SERIALMODE_INPUT */
		serial_console_enabled = true;
		(void)switch_to_serial_console();
		disableConsoleOutput = FALSE;
	}
	PE_init_printf(FALSE);
	/*
	 * ACPI の MADT を数える代わり: ホストの --cpus。CPU 0 のほかは、起動の LOCKDOWN 段で arch 層 (mp_ydk.c) が
	 * AppleACPICPU の代わりに登録して起こす
	 */
	max_cpus_from_firmware = ydk_host->ncpus;
	/* 本物の Mac では IOKit の CPU のドライバが呼ぶ (commpage などが ml_wait_max_cpus で待つ) */
	ml_set_max_cpus(max_cpus_from_firmware);
	i386_vm_init(0, TRUE, &ydk_boot_args);
	kprintf("xnu: boot: i386_vm_init done\n");
	/* image の範囲 (Mach-O のヘッダから。kload がヘッダの番地を置いた番地に直している) に、image の中身が入っているか */
	kprintf("xnu: boot: kernel base %#lx-%#lx text %#lx-%#lx version %p ydk_boot %p\n", vm_kernel_base, vm_kernel_top,
	    vm_kernel_stext, vm_kernel_etext, version, (void *)ydk_boot);

	/* i386_init の残り。電源の管理 (power_management_init、xcpm_bootstrap) はホストのものなので呼ばない */
	PE_init_platform(TRUE, &ydk_boot_args);
	thread_t thread = thread_bootstrap();
	machine_set_current_thread(thread);
	/*
	 * 起動の画面。本物の i386_init は thread_bootstrap の前に呼ぶが、arch 層の io_map (machine_routines.c) は kmem の前に
	 * ページの表を pmap_pre_expand で足し、それが pmap の rw の鍵を取る (今のスレッドが要る) ので、その後にする
	 */
	PE_create_console();
	ydk_fb_test_pattern();
	processor_bootstrap();
	kprintf("xnu: boot: machine_startup\n");
	/* kernel_bootstrap を呼ぶ。戻らない */
	machine_startup();
	return 0;
}
