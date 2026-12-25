/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu: XNU (dylib の中の arch 層) と ydkd-xnu (Windows のプロセス) の取り決め。
 *
 * 両側がこのヘッダを読む。XNU の側は Darwin 向けの clang (LP64、SysV)、ホストの側は mingw (LLP64、MS x64) で
 * コンパイルするので、次を守る。
 * - 大きさの決まった型 (int32_t、uint64_t など) だけを使う。long は使わない (ホストでは 32 ビット)
 * - 関数ポインタはすべて YDK_SYSV (sysv_abi)。XNU の側ではもともと SysV なので何も変わらない
 * - 可変長の引数は渡さない
 * - 構造体の先頭に大きさと版を置き、XNU の側の入口で確かめる (dylib は WSL、ホストは MSYS2 でビルドするので、
 *   片方だけが古くなることがある)
 */
#ifndef YDK_XNU_HOST_H
#define YDK_XNU_HOST_H

#include <stdint.h>

#define YDK_SYSV __attribute__((sysv_abi))

#define YDK_HOST_OPS_VERSION 49

/* CPU の数の上限 (XNU の x86 の MAX_CPUS と同じ) */
#define YDK_MAX_CPUS 64

/* ops->test (試験だけで使う) */
#define YDK_TEST_NONE 0
#define YDK_TEST_CALL_MISSING 1 /* arch 層にまだ無い関数を呼ぶ */
#define YDK_TEST_READ_MISSING 2 /* arch 層にまだ無い変数を読む */
#define YDK_TEST_PANIC 3        /* XNU の panic() を呼ぶ */
#define YDK_TEST_ASSERT 4       /* XNU の assert() を失敗させる */
#define YDK_TEST_POISON 5       /* ホストが塞いだ関数 (ユーザーモードで誤動作する命令を含む) を呼ぶ */
#define YDK_TEST_DUMP_STARTUP 6 /* 起動の表を並べた順に書き出して戻る (実行はしない) */
#define YDK_TEST_HANG 7         /* 戻らない (ホストの見張りの試験) */
#define YDK_TEST_BOOT 8         /* XNU を起動する (src/xnu-arch/boot.c。今は進んだ所まで走って戻る) */
#define YDK_TEST_SMALL_PANIC 10  /* 16KB の別のスタックから panic (スレッドの切り替えの前の確かめ) */
#define YDK_TEST_SMALL_ASSERT 11 /* 同じく assert */
#define YDK_TEST_SMALL_MISSING 12 /* 同じく、まだ無い記号を呼ぶ */
#define YDK_TEST_FAULT 13        /* カーネルのページフォルトの受け渡しを単独で試す */
#define YDK_TEST_KMAP 9         /* kmap / kunmap / kprotect を単独で試す (最後に読み出しだけのページに書いて止まる) */

/* kmap / kprotect の prot */
#define YDK_PROT_READ 1
#define YDK_PROT_WRITE 2
#define YDK_PROT_EXEC 4

/* ユーザーのスレッドのレジスタ (版 7) */
/* arm64 のスレッドのレジスタ (版 47) */
struct ydk_a64_regs {
	uint64_t x[31], sp, pc;
	uint32_t nzcv, fpcr, fpsr, pad;
	uint64_t v[64];         /* v0〜v31 (下の 64 ビット、上の 64 ビット) */
};

struct ydk_uregs {
	uint64_t gpr[16];       /* Windows の CONTEXT の順: rax rcx rdx rbx rsp rbp rsi rdi r8〜r15 */
	uint64_t rip;
	uint64_t rflags;
	/*
	 * 版 11: スレッドの TSD の基点 (macOS のユーザーランドは %gs で読む。thread_fast_set_cthread_self などで決まる)。
	 * urun で渡す。ユーザーモードでは GS の基点を変えられないので、デバッガーの口のときホストがその中身を TEB に写す
	 */
	uint64_t gsbase;
};

/* ユーザーのスレッドから届いたトラップ (ydk_uevent の kind) */
#define YDK_UEV_SYSCALL 1   /* syscall 命令 (書き換えた int3)。rip は syscall の次、rcx = rip、r11 = rflags にしてある */
#define YDK_UEV_FAULT 2     /* ページフォルト。addr が番地、err が x86 の誤りの印 (T_PF_WRITE 2、T_PF_USER 4、T_PF_EXECUTE 0x10) */
#define YDK_UEV_STOP 4      /* 版 46: arm64 のプロセスが、止める頼み (ustop が 0 を返した後) に応えて渡した。AST だけを処理する */
#define YDK_UEV_EXCEPTION 3 /* そのほかの例外。code が x86 のトラップの番号 (T_INVALID_OPCODE など) */

struct ydk_uevent {
	int32_t upid, utid;
	uint32_t kind, code;
	uint64_t addr, err;
	struct ydk_uregs regs;
};

/*
 * 版 27: レジスタを後で取る (デバッガーの口のページフォルト。internal/design/perf-3.md の 9、10)。ホストは例外の記録から
 * 分かる rip、番地、誤りの印だけでトラップを渡し、ほかのレジスタを取らない (GetThreadContext は 1 回 約 25 µs)。
 * - kind が YDK_UEV_FAULT で code が YDK_UEV_LAZY なら、regs は rip だけが本物 (ほかは 0)。ホストのスレッドは止めたまま
 * - 全部のレジスタが要る時は ugetregs で取る (止めたスレッドのその時のレジスタ。ホストは再開の比べにも覚える)
 * - そのまま続ける (カーネルがレジスタを変えなかった) 時は、urun の regs->rflags に YDK_UREGS_ASIS を立てる。ホストは
 *   regs の汎用のレジスタと rflags を見ずに、止めた所から再開する (rip は止めた所と同じでなければならない)
 */
#define YDK_UEV_LAZY 1
#define YDK_UREGS_ASIS (1ull << 63)
/*
 * 版 49: urun の regs->rflags のビット 60〜61 に、スレッドの優先度の組を入れる (2026-12-25)。0 ふつう、1 画面と操作 (XNU の優先度 37 以上。前に出ているアプリは 46、ほかのプロセスの USER_INTERACTIVE は 37)、
 * 2 裏の仕事 (4 以下)、3 リアルタイム (音など)。ユーザーのコードは Windows が割り振るので、写さないとどのスレッドも同じに扱われる
 */
#define YDK_UREGS_CLS_SHIFT 60
#define YDK_UREGS_CLS (3ull << YDK_UREGS_CLS_SHIFT)
/* arm64 のスレッドを 1 命令だけ走らせて止める (デバッガーの ARM_DEBUG_STATE64 の MDSCR_EL1.SS)。urun の regs->rflags に立てる */
#define YDK_UREGS_STEP (1ull << 62)
/* udbg_site の len に立てる: arm64 のプロセスだけ、変換したコードを捨てさせる (x86_64 なら何もしない) */
#define YDK_DBGSITE_A64 (1ull << 63)
enum { YDK_CLS_NORMAL, YDK_CLS_UI, YDK_CLS_BG, YDK_CLS_RT };

/*
 * 版 12: ホストのファイルを裏に持つ ramfs のファイル (ydkd-xnu の --hostdir。macOS の共有キャッシュなど、RAM ディスクに
 * 載らない大きなもの)。path はルートからの絶対パス。中身は hfile_read で読む (書けない)
 */
struct ydk_hfile {
	const char *path;
	uint64_t size;
	int64_t mtime; /* 1970 年からの秒 */
	uint32_t mode; /* 許可のビット (07777) */
	uint32_t pad;
};

struct ydk_input_event; /* 版 19 (下) */
struct ydk_shadow_page; /* 版 24 (下) */

struct ydk_share_req; /* 版 30 (下で定義) */
struct ydk_umap_ent; /* 版 41 (下で定義) */
struct ydk_sh_units_req; /* 版 41 (下で定義) */
struct ydk_host_ops {
	uint32_t size;          /* sizeof(struct ydk_host_ops) */
	uint32_t version;       /* YDK_HOST_OPS_VERSION */
	uint32_t cpu_tls_index; /* 今の CPU の cpu_data_t * を置く Windows の TLS のスロット (0〜63) */
	uint32_t test;          /* YDK_TEST_* */
	/* コンソールとログに len バイトを書く */
	void (YDK_SYSV *write)(const char *buf, uint64_t len);
	/* 呼んだスレッドの cpu_tls_index のスロットに値を書く */
	void (YDK_SYSV *tls_set)(uint64_t value);
	/* XNU を止める (戻らない) */
	void (YDK_SYSV *halt)(int32_t code);
	/* addr を含む dylib の記号を「名前+0xずれ」で buf に書く (len バイトまで、終わりに 0)。dylib の外なら 0 を返す */
	int32_t (YDK_SYSV *addr2sym)(uint64_t addr, char *buf, uint64_t len);
	/* 起動引数 (boot-args、0 で終わる。無ければ "")。XNU の boot_args の CommandLine に写す */
	const char *cmdline;
	/* 物理メモリ (ページファイル裏付けのセクション。中の位置 = 物理番地) の大きさ。全体が YDK_PHYSMAP_BASE に置いてある */
	uint64_t phys_size;
	/* XNU の image を置いた範囲 (ホストが予約した分。64KB に切り上げ) */
	uint64_t image_base, image_size;
	/* カーネルの窓の va から size バイトに、物理番地 pa からを置く (4KB の倍数。既に置いてあれば置き換える)。0 か -1 */
	int32_t (YDK_SYSV *kmap)(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);
	/* 外す (置いていない所は飛ばす)。0 か -1 */
	int32_t (YDK_SYSV *kunmap)(uint64_t va, uint64_t size);
	/* 置いてある所の保護を変える。0 か -1 */
	int32_t (YDK_SYSV *kprotect)(uint64_t va, uint64_t size, uint32_t prot);
	/* CPU を止めて待つ (hlt)。ns ナノ秒たつか、起こされたら戻る。UINT64_MAX は時間切れなし */
	void (YDK_SYSV *idle_wait)(uint64_t ns);
	/*
	 * 版 6: RAM ディスク (ydkd-xnu --ramdisk=ファイル)。ホストが物理メモリの末尾に置いた中身の物理番地と大きさ
	 * (ページの倍数)。無ければ 0。arch 層はこの範囲を EFI のメモリの表から外し、デバイスツリーの
	 * /chosen/memory-map の RAMDisk に載せる (IOFindBSDRoot が md0 にする。boot-args の rd=md0 で root にする)
	 */
	uint64_t ramdisk_pa;
	uint64_t ramdisk_size;
	/*
	 * 版 7: ユーザーのプロセス (ydkproc)。XNU のタスクの pmap ごとに 1 つ作り、ユーザーのモードはそこで走る
	 * (internal/design/x1-plan.md の「busybox までの道筋」の 4、5。internal/design/common-base.md の 4.2 の B)。
	 * upid はホストが決める番号 (1 から)、utid はその中のスレッドの番号 (1 から)
	 */
	/* 作る。upid (正) か負 */
	int32_t (YDK_SYSV *uproc_create)(void);
	/* 終わらせる (プロセスごと) */
	void (YDK_SYSV *uproc_destroy)(int32_t upid);
	/* kmap / kunmap / kprotect と同じことを、そのプロセスの番地に対して */
	int32_t (YDK_SYSV *umap)(int32_t upid, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);
	int32_t (YDK_SYSV *uunmap)(int32_t upid, uint64_t va, uint64_t size);
	int32_t (YDK_SYSV *uprotect)(int32_t upid, uint64_t va, uint64_t size, uint32_t prot);
	/*
	 * ユーザーのスレッドを regs で走らせる (戻らずに次へ)。*utid が 0 なら新しいスレッドを作って番号を書く。0 か -1。
	 * スレッドが次にトラップする (syscall、フォルト、例外) と、upoll で受け取れる
	 */
	int32_t (YDK_SYSV *urun)(int32_t upid, int32_t *utid, const struct ydk_uregs *regs);
	/* 届いたトラップを 1 つ受け取る。あれば 1、無ければ 0 */
	int32_t (YDK_SYSV *upoll)(struct ydk_uevent *ev);
	/* ユーザーのスレッドを終わらせる */
	void (YDK_SYSV *uthread_exit)(int32_t upid, int32_t utid);
	/* トラップが届くたびに増える数 (ホストの中の共有の領域)。arch 層は割り込みを許すたびにこれを見て、変わったら upoll する */
	volatile int32_t *umailbox;
	/* 版 8: コンソールの入力 (ホストの標準入力) から 1 文字。無ければ -1 (待たない) */
	int32_t (YDK_SYSV *cons_getc)(void);
	/* 版 9: 今の時刻 (UTC、1970 年からの秒とナノ秒)。XNU の時計の初め (RTC の代わり) */
	void (YDK_SYSV *utc_time)(uint64_t *sec, uint32_t *nsec);
	/*
	 * 版 10: ユーザーのモードで走っているスレッドをその場で止める (シグナルなどで、待ちが中断されたとき)。
	 * ゲストのコードの途中で止めたら、今のレジスタを regs に書いて 1 (スレッドは止めたまま。次の urun が
	 * そのレジスタで続ける)。トラップを渡す途中 (ホストのコードの中) なら止めずに 0 (トラップが upoll に届く)。
	 * そのスレッドが無ければ -1
	 */
	int32_t (YDK_SYSV *ustop)(int32_t upid, int32_t utid, struct ydk_uregs *regs);
	/*
	 * 版 12: ホストのファイル (struct ydk_hfile の表、nhfiles 個)。hfile_read は idx 番目のファイルの off から len バイトを
	 * buf に読む (ファイルの終わりより先は 0)。syscall 命令はホストが書き換えたバイトを返す。成功で 0、失敗で -1
	 */
	const struct ydk_hfile *hfiles;
	uint32_t nhfiles, pad12;
	int32_t (YDK_SYSV *hfile_read)(uint32_t idx, uint64_t off, void *buf, uint64_t len);
	/*
	 * 版 12: ydkproc の [va, va + size) がすべて空いていれば 0、何か (Windows の DLL など) があれば 1、upid が無ければ -1。
	 * 共有キャッシュのスライドを、ホストが置いたものを避けて選ぶ (patches/xnu/0007)
	 */
	int32_t (YDK_SYSV *ufree)(int32_t upid, uint64_t va, uint64_t size);
	/*
	 * 版 13: ydkproc の中で空いていない範囲 (Windows の DLL、CFG の bitmap などの予約、ydkproc 自身) を ranges に
	 * [先頭, 終わり) の組で最大 max 組書き、組の数を返す (upid が無ければ -1)。arch 層はゲストの地図でそこを先に取り、
	 * XNU がその番地をゲストに配らないようにする
	 */
	int32_t (YDK_SYSV *ubusy)(int32_t upid, uint64_t *ranges, uint32_t max);
	/*
	 * 版 14: 起動時の kext (ydkd-xnu の --kextdir。本物の Intel Mac で boot.efi が渡すもの)。ホストが物理メモリの
	 * RAM ディスクの下に置いた struct ydk_bootkext_pack の物理番地と大きさ (ページの倍数)。無ければ 0。arch 層は
	 * この範囲を EFI のメモリの表から外し、各 kext をデバイスツリーの /chosen/memory-map の Driver-<番地> に載せる
	 * (XNU の readBooterExtensions が OSKext にする)
	 */
	uint64_t bootkexts_pa;
	uint64_t bootkexts_size;
	/*
	 * 版 15: ディスク (ydkd-xnu の --disk=ファイル。生のディスクのイメージ)。yadokari-xnu のディスクの kext
	 * (src/kexts/ydkdisk) が IOBlockStorageDevice として見せる。disk_io は idx 番目のディスクの off から len バイトを
	 * buf (ホストの番地) に読む (write が 0) か、buf から書く。0 か -1。off と len は 512 の倍数
	 */
	uint32_t ndisks;
	uint32_t disks_pad;
	const struct ydk_hdisk *disks;
	int32_t (YDK_SYSV *disk_io)(uint32_t idx, uint32_t write, uint64_t off, uint64_t buf, uint64_t len);
	/*
	 * 版 16: コードのページの書き換え (パッチ 0009、src/xnu-arch/patch_ydk.c)。page は 4KB のページのホストの番地
	 * (physmap)、fileoff はそのページのファイルの中の位置、filesize はファイルの大きさ。ホストは前もって作った表
	 * (ydkd-xnu の --patchdir) を、ページの元の中身のハッシュと位置と大きさで引き、syscall と %gs の命令を書き換える。
	 * 書き換えたら 1 (表に無ければ 0)。NULL なら書き換えない
	 */
	int32_t (YDK_SYSV *page_patch)(uint64_t page, uint64_t fileoff, uint64_t filesize);
	/*
	 * 版 17: 画面 (ydkd-xnu の --fb=幅x高さ)。ホストが物理メモリに取った framebuffer (32 ビット、xRGB) の物理番地と
	 * 大きさ。無ければ fb_width が 0。arch 層は EFI のメモリの表から外し、起動の画面 (boot_args の Video) にする
	 */
	uint64_t fb_pa;
	uint32_t fb_width, fb_height, fb_rowbytes, fb_pad;
	/*
	 * 版 18: upoll と同じだが、upid / utid のスレッドに届いたトラップだけを受け取る。あれば 1、無ければ 0。ユーザーの
	 * スレッドを走らせた直後に、その次のトラップ (多くは syscall) を CPU を手放さずに受け取る (user_ydk.c の
	 * ydk_user_spin_take)
	 */
	int32_t (YDK_SYSV *utake)(int32_t upid, int32_t utid, struct ydk_uevent *ev);
	/*
	 * 版 18: トラップをデバッガーの口で受けるなら 1 (YDK_TRAP=debug)。VEH の口では Windows が例外の記録をゲストの rsp の
	 * 下に積むので、arch 層は戻る前にそこを置いておく (user_ydk.c の stack_ready)。デバッガーの口では要らない
	 */
	uint32_t trap_debug, pad18;
	/*
	 * 版 18: CPU の数 (ydkd-xnu の --cpus。1〜YDK_MAX_CPUS)。CPU 1 つを Windows のスレッド 1 本が受け持つ。CPU 0 は
	 * ydk_xnu_start を呼んだスレッド。ほかの CPU は arch 層が cpu_start で起こす (x86 の INIT / STARTUP の IPI に当たる)
	 */
	uint32_t ncpus;
	uint32_t cpus_pad;
	/*
	 * 版 18: CPU cpu を受け持つスレッドを作り、そのスレッドで cpu_tls_index のスロットに cpu_data (今の CPU の
	 * cpu_data_t *、ホストの番地) を置いてから entry(cpu) を呼ぶ (戻らない)。0 か -1
	 */
	int32_t (YDK_SYSV *cpu_start)(uint32_t cpu, uint64_t cpu_data, void (YDK_SYSV *entry)(uint32_t cpu));
	/*
	 * 版 18: CPU cpu を起こす (IPI)。止まっていれば (idle_wait の中) すぐ戻らせる。走っていれば、次の idle_wait が
	 * 待たずに戻る。何を届けるか (印) は arch 層が先に書いておく
	 */
	void (YDK_SYSV *cpu_wake)(uint32_t cpu);
	/*
	 * 版 19: 入力 (ydkd-xnu の --fb のウィンドウのキーボードとマウス。src/xnu-arch/input_ydk.c、src/kexts/ydkhid)。
	 * input_present が 1 なら、ホストはウィンドウの入力を USB HID の形 (struct ydk_input_event) にして溜め、1 つ溜める
	 * たびに *input_mailbox を増やして CPU 0 を起こす (idle_wait から戻す)。arch 層は割り込みを許すたびに数を見て、
	 * 変わっていたら入力の kext のスレッドを起こす。input_poll は溜まった入力を古い順に 1 つ受け取る (あれば 1、無ければ 0)
	 */
	uint32_t input_present;
	uint32_t input_pad;
	volatile int32_t *input_mailbox;
	int32_t (YDK_SYSV *input_poll)(struct ydk_input_event *ev);
	/*
	 * 版 20: 書き換えの表に無いコードのファイルを取り込む (src/xnu-arch/ingest_ydk.c、ydkd-xnu の --rtpatch)。
	 * BEGIN: a = ファイルの頭 4KB (ホストの番地)、b = 大きさ、c = ゲストのパス (0 で終わる。ホストの番地)。知っている
	 *   (または取り込まない) なら 0、送ってほしいなら枠の番号 (> 0)、同じファイルを取り込み中なら YDK_INGEST_BUSY、失敗は -1
	 * WRITE: a = 枠、b = ファイルの中の位置、c = 中身 (ホストの番地)、d = 長さ。0 か -1
	 * END: a = 枠。調べて表に足す。0 か -1。共有キャッシュの組がそろって調べ始めたら YDK_INGEST_SCANNING (BEGIN を
	 *   繰り返して、BUSY でなくなるまで待つ)。ABORT: a = 枠。捨てる
	 */
	int64_t (YDK_SYSV *code_ingest)(uint32_t phase, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
	/*
	 * 版 21: ネットワーク (ydkd-xnu の --net。src/ydkd-xnu/hostnet.c、src/xnu-arch/net_ydk.c、src/kexts/ydkethernet。
	 * internal/design/network.md)。net_present が 1 なら、ホストは Ethernet のフレーム (FCS なし、最大 YDK_NET_FRAME_MAX
	 * バイト) をユーザーモードの NAT (libslirp) と交換する。net_mac はゲストの en0 の MAC。
	 * net_send は frame (ホストの番地) の len バイトを写して戻る (0 か -1)。ゲストへのフレームが届くたびに、ホストは
	 * *net_mailbox を増やして CPU 0 を起こす。net_recv は届いたフレームを古い順に 1 つ buf (ホストの番地) に写す
	 * (長さ、無ければ 0、size に入らなければ捨てて -1。Win32 を呼ばないので、カーネルのスタックから直に呼ぶ)
	 */
	uint32_t net_present;
	uint32_t net_pad;
	uint8_t net_mac[8];
	volatile int32_t *net_mailbox;
	int32_t (YDK_SYSV *net_send)(uint64_t frame, uint32_t len);
	int32_t (YDK_SYSV *net_recv)(uint64_t buf, uint32_t size);
	/*
	 * 版 22: 再起動しても消えない NVRAM (ydkd-xnu の --nvram=ファイル。src/xnu-arch/devtree.c、nvram_ydk.cpp)。
	 * write が 0 なら、ファイルの中身を buf (ホストの番地) の len バイトに読む (ファイルが無いか大きさが違えば -1)。
	 * 1 なら buf の len バイトでファイルを置き換える (途中で止まっても前の中身が残るように)。0 か -1。NULL なら残さない
	 */
	int32_t (YDK_SYSV *nvram_io)(uint32_t write, uint64_t buf, uint32_t len);
	/*
	 * 版 23: ディスクの使わなくなった所を返す (TRIM / UNMAP。src/kexts/ydkdisk の doUnmap)。idx 番目のディスクの
	 * off から len バイト (512 の倍数) を、ホストのファイルの穴にする (NTFS の疎なファイルの FSCTL_SET_ZERO_DATA。
	 * 後で読むと 0)。disks[idx].flags に YDK_HDISK_UNMAP がある時だけ呼ぶ。0 か -1
	 */
	int32_t (YDK_SYSV *disk_unmap)(uint32_t idx, uint64_t off, uint64_t len);
	/*
	 * 版 24: 共有キャッシュのビュー (internal/design/shared-cache-view.md。ydkd-xnu の YDK_DSCVIEW。src/ydkd-xnu/shadow.c、
	 * src/xnu-arch/shadow_ydk.c)。shadow_enabled が 1 なら、ホストは共有キャッシュの読むだけでスライドに依らない mapping
	 * (__TEXT、__LINKEDIT) を書き換え済みのファイル (影) にし、ydkproc に 64KB の粒の大きなビューで置ける。
	 * shadow_open: UUID の共有キャッシュの影を開く。使えれば影の番号 (> 0) を返して desc を埋め、まだなら 0 (作り始める。
	 *   後でまた呼ぶ)、使えないなら -1。stats は arch 層の数の欄 (YDK_SHADOW_NSTATS 個。ホストが YDK_PERF で出す。NULL 可)
	 * shadow_same: 影の番号 sid の、スライド前の番地 addr の 4KB と、page (ホストの番地) の 4KB が同じなら 1、違えば 0
	 * ushadow_sync: ydkproc upid の [va, va + size) (スライド後の番地) に掛かる塊のビューを、holes (desc の粒の番号ごとの
	 *   ビット。1 は穴 = ビューにしない) に合わせて置き直す。ホストが置けない粒 (Windows が使っている所など) は holes に
	 *   1 を書き足す。書き足した粒の数 (0 以上) か -1。arch 層は pmap ごとの同期の錠の中で呼び、書き足されたら、その
	 *   粒にある PTE のページを写し直す
	 */
	uint32_t shadow_enabled;
	uint32_t shadow_pad;
	/* 版 26: slide はその共有領域のスライド (スライドを当てた __DATA_CONST の影の中身を決める) */
	int32_t (YDK_SYSV *shadow_open)(const uint8_t *uuid, uint64_t slide, struct ydk_shadow_page *page, uint64_t *stats);
	int32_t (YDK_SYSV *shadow_same)(int32_t sid, uint64_t addr, uint64_t page);
	int32_t (YDK_SYSV *ushadow_sync)(int32_t upid, int32_t sid, uint64_t slide, uint64_t va, uint64_t size, uint8_t *holes);
	/*
	 * 版 25: SMC (ydkd-xnu の --smc-keys=ファイル。src/ydkd-xnu/hostsmc.c、src/xnu-arch/smc_ydk.c、src/kexts/ydksmc)。
	 * smc_present が 1 なら、ホストは Intel の Mac の SMC の I/O ポート (32 個。0 がデータ、4 が命令と状態、0x1e が結果)
	 * を真似る。鍵の値はホストのファイルから読み、ゲストには本物の AppleSMC.kext がポートで読み出す分だけ渡る。
	 * smc_io: port (0〜31) を write が 0 なら読んで値を返し、1 なら value の下 8 ビットを書く (戻りは 0)
	 */
	uint32_t smc_present;
	uint32_t smc_pad;
	uint32_t (YDK_SYSV *smc_io)(uint32_t port, uint32_t write, uint32_t value);
	/*
	 * 版 27: レジスタを後で取る (上の YDK_UEV_LAZY)。upid / utid の、トラップで止めてあるスレッドのレジスタ (汎用、rip、
	 * rflags) を regs に書く。止めていなければ -1
	 */
	int32_t (YDK_SYSV *ugetregs)(int32_t upid, int32_t utid, struct ydk_uregs *regs);
	/*
	 * 版 28: 機種の情報 (ydkd-xnu の --smbios=ファイル。internal/design/smbios.md)。利用者の Mac から tools/smbios-extract.py が
	 * 作った「名前=値」の行 (# で始まる行は飛ばす) を 0 で終わる文字列のまま渡す (ホストの番地)。無ければ NULL。
	 * arch 層 (devtree.c) は model、product_name、board_id、manufacturer、serial、sys_uuid_raw を読む。
	 * 値は利用者の Mac のシリアル番号などなので、どちらの側も記録に出さない
	 */
	const char *smbios_kv;
	/*
	 * 版 29: GPU (ydkd-xnu の --gpu=DLL。Metal の段 1。src/ydkd-xnu/hostgpu.c、src/xnu-arch/gpu_ydk.c、src/kexts/ydkpci。
	 * internal/design/metal-stage1.md)。gpu_present が 1 なら、ホストは reims-vgpu の reims-graphics の PCI の装置
	 * (1234:5247) を真似る。BAR 0 (レジスタ) と BAR 2 (region) は RAM の後ろの物理番地 (gpu_bars: BAR 0 の番地と大きさ、
	 * BAR 2 の番地と大きさ)。BAR 2 は RAM と同じく写せる。BAR 0 は写すと placeholder のままで、カーネルが触るとホストが
	 * 1 命令を真似る。gpu_cfg は設定空間 (256 バイト) を write が 0 なら off から width (1、2、4) バイト読んで返し、1 なら
	 * value を書く。装置が割り込みを上げるたびに、ホストは *gpu_mailbox を増やして CPU 0 を起こす (net_mailbox と同じ)
	 */
	uint32_t gpu_present;
	uint32_t gpu_pad;
	uint64_t gpu_bars[4];
	volatile int32_t *gpu_mailbox;
	uint32_t (YDK_SYSV *gpu_cfg)(uint32_t write, uint32_t off, uint32_t width, uint32_t value);
	/*
	 * 版 30: 共有のフォルダ (hostFS。ydkd-xnu の --share=フォルダ と --share-name=名前。src/ydkd-xnu/hostshare.c、
	 * src/xnu-arch/hostfs_ydk.c。internal/todo/plan-hostfs.md)。share_name が NULL でなければ共有がある。share_call は
	 * 要求 (struct ydk_share_req。カーネルのメモリ) を 1 つ行い、0 か正の errno を返す。
	 * 版 31: 要求に fileid と flags を足し、書く操作 (--share-write の時だけ) を入れた。
	 * 版 32: 共有を複数 (--share のフォルダと --share-drives のドライブ)。share_names は名前の表 (share_count 個、NULL で
	 * 終わる。共有が無ければ NULL)、要求の share が番号
	 */
	const char *const *share_names;
	int32_t (YDK_SYSV *share_call)(struct ydk_share_req *req);
	uint32_t share_count;
	uint32_t audio_present; /* YDK_AUDIO_HAS_* (下の YDK_INGEST_AUDIO)。前の版では 0 の詰め物 */
	/*
	 * 版 33: クリップボード (ydkd-xnu の --clipboard。src/ydkd-xnu/hostclip.c、src/xnu-arch/clip_ydk.c、ゲストの agent は
	 * tools/guest/ydkclip)。NULL なら無い。文字だけ。
	 * op 0 (get): ホストの今の文字 (UTF-8、改行は LF) を buf (カーネルのメモリ、len バイト) に 0 で終えて写し (足りなければ
	 * 切る)、*need に要る大きさ (0 を含む) を入れる。buf は NULL でよい。
	 * op 1 (set): buf の len バイト (UTF-8、0 で終わらなくてよい) をホストのクリップボードに置くよう頼む (待たない)。
	 * どちらも今の番号 (seq) を返す。seq は Windows の側で中身が変わるたびに増え、ゲストが置いた分では増えない。誤りは負
	 */
	int64_t (YDK_SYSV *clip_call)(uint32_t op, char *buf, uint64_t len, uint64_t *need);
	/*
	 * 版 34: デバッガーが書いた番地 (パッチ 0036。debugserver の mach_vm_write がほかの task に書いた所 = ブレークポイント)。
	 * ホストはその process の表に覚え、そこで起きた int3 を、書き換えた syscall や %gs の命令と見なさずに T_INT3 で渡す
	 * (src/ydkd-xnu/uproc.c の dbg_exception)。0 か -1
	 */
	int32_t (YDK_SYSV *udbg_site)(int32_t upid, uint64_t addr, uint64_t len);
	/*
	 * 版 35: 小さな塊をホストに残す (起動をまたいで覚えるもの。shadow_ydk.c の名前ごとの単位の表)。name は英数字と - . _ で
	 * 32 字まで。ホストは rtpatch のフォルダの blob-<name>.bin に置く。get は読んだバイト数 (無ければ 0)、put は 0、失敗は -1
	 */
	int64_t (YDK_SYSV *blob_get)(const char *name, void *buf, uint64_t len);
	int64_t (YDK_SYSV *blob_put)(const char *name, const void *buf, uint64_t len);
	/*
	 * 版 36 (band。internal/design/shared-translation.md の 3.3): 影の番号 sid の共有キャッシュのページを、arch 層が物理番地の
	 * 決まった所 (band) に page-in させる。gpa は粒ごとの物理番地 (0 は band でない)、valid は粒ごとの 16 ビット (中身が
	 * 揃ったページ) が ngran 個、その後ろに書き換え済みのページの 16 ビットが ngran 個 (どちらも arch 層が書き、ホストは読むだけ)、
	 * さらに後ろに書き換えの要るページの 16 ビットが ngran 個 (ホストが shadow_band の時に書く)。ホストは 16 ページとも揃った粒を
	 * ゲストの物理メモリのセクションのビューで置く (影のファイルを使わない)。maps は arch 層の配列 (desc の mapping ごとに 2 個)
	 * で、ホストが mapping の中身のファイルの番号 (DSC_REF が返す番号。band に入れない mapping は UINT64_MAX) とそのファイルの中の
	 * 位置を書く。ホストが band を知らなければ -1
	 */
	int32_t (YDK_SYSV *shadow_band)(int32_t sid, uint64_t gpa, uint64_t valid, uint32_t ngran, uint64_t maps);
	/*
	 * 版 39 (起動の引数 ydk_kslot=1。todo の simcpu、12-13): upid / utid の枠の state の番地 (ushared.h の struct ydk_uslot の
	 * 頭。その 20 バイト先が kernel_watching)。枠が無ければ NULL。host_call を通さずに直に呼ぶ (表を引くだけで Windows の
	 * API を呼ばない)。arch 層の ydk_user_spin_take が、全部の CPU に共通の mailbox の数ではなく、走らせたスレッドの枠だけを見る
	 */
	volatile int32_t *(YDK_SYSV *uslot)(int32_t upid, int32_t utid);
	/* その枠の、トラップを渡した時刻と走り始めた時刻 (rdtsc) の位置 (ushared.h が確かめる。arch 層がプログラムの CPU 時間を数える) */
#define YDK_USLOT_T_POST 232
#define YDK_USLOT_T_RUN 248
	/*
	 * 版 40 (YDK_TRAP=hybrid の VEH 専用作り置きプール。12-14): flags に YDK_UCREATE_VEH (1) を渡すと
	 * デバッガーなし (VEH 専用) の作り置きプール (UP_SPARE_VEH) から ydkproc を返す
	 */
#define YDK_UCREATE_VEH 1u
	/* 版 45: YDK_UCREATE_A64 は、arm64 のプロセスを走らせる ydkproc (internal/design/arm64.md) */
#define YDK_UCREATE_A64 2u
	int32_t (YDK_SYSV *uproc_create_ex)(uint32_t flags);
	/*
	 * 版 41 (12-14):
	 * - umap_batch: 複数の umap を 1 回の host_call でまとめて行う。flags に YDK_UMAP_F_PREFETCH を立てると
	 *   置いた範囲を PrefetchVirtualMemory で一括先読みして Windows soft PF を省く
	 * - ushadow_sync_units: prof_place / hot_place の複数 2MB 単位を 1 回の host_call で一括確認・配置する
	 */
#define YDK_UMAP_F_PREFETCH 1u
#define YDK_UMAP_F_ASYNC    2u /* 後ろのスレッドに積んで即戻る (同じ upid への順は守る。終わる前に SYNC を呼ぶ) */
#define YDK_UMAP_F_SYNC     4u /* 残りを積んだ後、この upid の ASYNC が全部終わるまで待つ */
	int32_t (YDK_SYSV *umap_batch)(int32_t upid, const struct ydk_umap_ent *ents, uint32_t n, uint32_t flags);
	int32_t (YDK_SYSV *ushadow_sync_units)(const struct ydk_sh_units_req *req);
	/*
	 * 版 44 (12-16、todo の codesign): 書き換えたコードのページの元の中身。rw_map は物理ページごとの 1 ビット (page_patch が
	 * 書き換えた時にホストが立て、ページが解放される時に XNU が下ろす。パッチ 0046)。page_orig は、物理番地 pa のページの
	 * [lo, hi) を、書き換えを元に戻した形で buf (ページの頭に当たるホストの番地) の同じ位置に写す。buf が 0 なら、その範囲に
	 * 掛かる書き換えをページの上で元に戻して忘れる (これから書き込むため)。戻した所の数を返す
	 */
	volatile uint8_t *rw_map;
	int32_t (YDK_SYSV *page_orig)(uint64_t pa, uint64_t buf, uint32_t lo, uint32_t hi);
	/*
	 * 版 47 (2026-12-17): XNU に渡してある arm64 のスレッドのレジスタを読む (write が 0) か、書き換える (1。次に走る時はそこから)。
	 * カーネルの PCB には pc と sp しか無い。0、-1 (まだ一度も走っていない)、-2 (走っている。止まるように頼んだので、少し後でもう一度)
	 */
	int32_t (YDK_SYSV *ua64)(int32_t upid, int32_t utid, struct ydk_a64_regs *regs, uint32_t write);
	/*
	 * 版 48 (2026-12-18): arm64 の kext の浮動小数点と NEON のデータ処理の命令を 1 つ動かす (src/a64/simd.c の a64_simd)。カーネルは
	 * -msoft-float でコンパイルし、切り替えで XMM を保存しないので、ホストで動かす (呼んだスレッドで、その間だけ XMM を使う)。
	 * cpu は struct a64_cpu (src/a64/a64.h。両側で同じ並び)。返り値は enum a64_stop
	 */
	int32_t (YDK_SYSV *a64_simd)(void *cpu, uint32_t insn);
};

/* 版 41: umap_batch の 1 項目 */
#define YDK_UMAP_OP_MAP   0u
#define YDK_UMAP_OP_UNMAP 1u /* pad に指定: va から size を uunmap する (pa / prot は無視) */
struct ydk_umap_ent {
	uint64_t va;
	uint64_t pa;
	uint64_t size;
	uint32_t prot;
	uint32_t pad;
};

/* 版 41: ushadow_sync_units の要求 */
struct ydk_sh_units_req {
	int32_t upid;
	int32_t sid;
	uint64_t slide;
	const uint64_t *ranges; /* (ulo, len) ペア × nranges */
	uint32_t nranges;
	uint32_t pad;
	uint8_t *holes;
	int32_t *res;
};

/*
 * 画面 (fb_pa) と起動時の kext (bootkexts_pa) は boot_args の 32 ビットの欄で渡すので、ホストは物理メモリの上端 (RAM
 * ディスクがあればその手前) と YDK_LOW_PLACE_TOP の低い方の下に、上から画面、kext の順に詰めて置く。arch 層はその
 * 上端より上の物理メモリを、もう 1 つの使える範囲にする (--mem が 4096 MB を超える時)
 */
#define YDK_LOW_PLACE_TOP 0x100000000ULL

/* 版 25: SMC のポート (smc_io の port。基からのずれ) */
#define YDK_SMC_PORT_DATA 0x00
#define YDK_SMC_PORT_CMD 0x04   /* 書くと命令、読むと状態 */
#define YDK_SMC_PORT_RESULT 0x1e
#define YDK_SMC_NPORTS 0x20

/* 版 24: 共有キャッシュのビュー (上の shadow_open) */
#define YDK_SHADOW_GRAN_SHIFT 16 /* 粒は 64KB (Windows の割り当ての単位) */
/*
 * mapping の数の上限。32 までは shadow_open が 1 回で渡せる (struct ydk_shadow_page)。macOS 27.3 の arm64e の cache は file が 82 個で、影にする mapping が
 * 85 個ある (26 は 13 個と 23 個) ので、残りは続きのページで渡す (YDK_SHADOW_PAGE)
 */
#define YDK_SHADOW_MAXMAPS 96
#define YDK_SHADOW_PAGEMAPS 32
#define YDK_SHADOW_NSTATS 20
/*
 * 影にする粒の数の上限 (ホストの make_desc と arch 層の holes のビットの数)。前は 65536 (4GB) で、macOS 26 の x86_64h の
 * キャッシュ (__TEXT 3.6GB + __LINKEDIT 1.35GB) では最後の 3 つの mapping (1GB 余り) が影から漏れ、その読みのフォルトが
 * 300 秒で 54 万回残っていた (install-stage3.md の 7.5)。8GB にする
 */
#define YDK_SHADOW_MAXGRAN 131072
struct ydk_shadow_map {
	uint64_t addr;  /* スライド前の番地 (64KB の境) */
	uint64_t size;  /* 64KB の倍数 (mapping の終わりの 64KB に足りない分は影にしない) */
	uint32_t prot;  /* YDK_PROT_* (ビューの保護) */
	uint32_t gbase; /* この mapping の最初の粒の番号 */
	uint32_t flags; /* 版 26: YDK_SHADOW_MAP_* */
	uint32_t pad;
};
/* 版 26: スライドを当てた __DATA_CONST (中身が shadow_open に渡したスライドで決まる。arch 層が見本で確かめる) */
#define YDK_SHADOW_MAP_DC 1
/*
 * 12-11 (simshadow): iOS シミュレーターのキャッシュの書ける mapping (__DATA_CONST) を写しの中身のまま読むだけで置く。
 * dyld_sim が書いたページは私的な写しになり、arch 層の take が穴にする。その穴は __DATA_CONST と同じく「影をやめる」の数に入れない
 */
#define YDK_SHADOW_MAP_RAW 2
#define YDK_SHADOW_MAXCHECK 24
struct ydk_shadow_desc { /* 両側がそれぞれ持つ表 (受け渡しは下の ydk_shadow_page) */
	uint8_t uuid[16];
	uint32_t nmaps;
	uint32_t ngran; /* 粒の数 (holes のビットの数) */
	struct ydk_shadow_map maps[YDK_SHADOW_MAXMAPS];
	/* 版 26: __DATA_CONST の見本の番地 (スライド前)。arch 層が XNU の作ったページと突き合わせる */
	uint32_t ncheck, pad;
	uint64_t check[YDK_SHADOW_MAXCHECK];
};
/*
 * shadow_open が埋める形。並びは mapping が 32 個までだった時の ydk_shadow_desc と同じ (版を上げずに、前の dylib や前のホストとも動く)。
 * total は前の版では 0 の詰め物だった: 32 個を超える時だけ全部の数を入れる。arch 層は total が nmaps より大きければ、stats の代わりに
 * YDK_SHADOW_PAGE(1)、(2) … を渡して shadow_open を呼び、続きの mapping (nmaps 個) を受け取る
 */
struct ydk_shadow_page {
	uint8_t uuid[16];
	uint32_t nmaps; /* この maps に入れた数 */
	uint32_t ngran; /* 全部の粒の数 */
	struct ydk_shadow_map maps[YDK_SHADOW_PAGEMAPS];
	uint32_t ncheck, total;
	uint64_t check[YDK_SHADOW_MAXCHECK];
};
#define YDK_SHADOW_PAGE(k) ((uint64_t *)(uintptr_t)(k)) /* 1 から 15。数の欄の番地にはならない値 */
#define YDK_INGEST_BEGIN 0
#define YDK_INGEST_WRITE 1
#define YDK_INGEST_END   2
#define YDK_INGEST_ABORT 3
#define YDK_INGEST_BUSY  (-3)
#define YDK_INGEST_SCANNING 1
/*
 * code_ingest に足した段: 共有キャッシュの中身をゲストに読ませる (ydkd-xnu の YDK_DSCFILL。src/xnu-arch/dscfill_ydk.c、
 * src/ydkd-xnu/dscfill.c。internal/todo/decisions-2026-12-04.md の「2」)。知らない段には古いホストが -1 を返すので、arch 層は
 * 使わない。
 * DSC_REF: BEGIN が 0 (知っている) を返したファイルについて、a = 頭 4KB (ホストの番地)、b = 大きさ。ホストが中身を
 *   読んでほしい共有キャッシュの組のファイルなら番号 (>= 0)、ほかは -1。arch 層はその vnode の参照を持っておく
 * DSC_BOX: ホストが頼みを溜めるたびに増やす数 (volatile int32_t、ホストの番地) を返す。0 なら使わない (arch 層は最初に
 *   これを聞き、0 なら以後どの段も呼ばない)。増やしたら CPU 0 を起こす (net_mailbox と同じ)
 * DSC_NEXT: a = struct ydk_dscfill_req (ホストの番地) に頼みを 1 つ書いて 1。無ければ 0
 * DSC_DATA: a = 番号、b = ファイルの中の位置、c = 読んだ中身 (ホストの番地)、d = 長さ (読めなければ 0)。0
 */
#define YDK_INGEST_DSC_REF  4
#define YDK_INGEST_DSC_BOX  5
#define YDK_INGEST_DSC_NEXT 6
#define YDK_INGEST_DSC_DATA 7
/*
 * WANT: a = 枠、b = 今の位置。次に送ってほしい位置 (b 以上) を返す。ファイルの大きさ以上なら送り終わり。WRITE はその位置から
 * 1MB ずつ、位置が増える向きに送る。-1 は知らない段 (前のホスト): 頭から全部を順に送る (todo の firstrun)
 */
#define YDK_INGEST_WANT 8
/*
 * オーディオ (ydkd-xnu の --audio と --audio-in。src/ydkd-xnu/hostaudio.c、src/xnu-arch/audio_ydk.c、src/kexts/ydkaudio)。版を上げずに足すため、
 * code_ingest の段にした (版が違うと起動を断るので、上げると前のカーネルの組が起きなくなる)。audio_present のビットが立っている時だけ呼ぶ。
 * a = YDK_AUDIO_*、b = ストリームの番号 (YDK_AUDIO_OUT / IN)。0 か -1
 * START: c = struct ydk_audio_ring (ホストの番地)。ホストのスレッドが輪を読み (IN は書き) 始める。フレーム 0 が今。STOP まで輪を残しておく
 * STOP: 戻った後、ホストは輪に触らない
 * SYNC: c = 始めてからのナノ秒 (ゲストの時計)。ホストは今どのフレームかをこれで知る
 * GAIN: c = 音量 (dB、符号つきの 16.16 の下 32 ビット)、d = 1 なら消音
 */
#define YDK_INGEST_AUDIO 16
#define YDK_AUDIO_START 0
#define YDK_AUDIO_STOP 1
#define YDK_AUDIO_SYNC 2
#define YDK_AUDIO_GAIN 3
#define YDK_AUDIO_OUT 0u
#define YDK_AUDIO_IN 1u
#define YDK_AUDIO_NSTREAMS 2u
#define YDK_AUDIO_HAS_OUT (1u << YDK_AUDIO_OUT)
#define YDK_AUDIO_HAS_IN (1u << YDK_AUDIO_IN)
/* ホストの中の遅れ (48 kHz のフレーム): 輪の頭から遅らせて読む分 + WASAPI の置き場。kext が coreaudiod に伝える */
#define YDK_AUDIO_OUT_LAG 480u
#define YDK_AUDIO_OUT_LATENCY (YDK_AUDIO_OUT_LAG + 1440u)
#define YDK_AUDIO_IN_LAG 480u
#define YDK_AUDIO_IN_LATENCY (YDK_AUDIO_IN_LAG + 480u)
struct ydk_audio_ring {
	uint64_t buf;      /* float (32 ビット) を channels 個ずつ並べた輪 (ホストの番地) */
	uint32_t frames;   /* 輪の長さ (2 のべき) */
	uint32_t rate, channels, pad;
	volatile uint64_t done; /* ホストが書く: 読み終わった (IN は書き終わった) フレームの数。START から増えるだけ */
};
struct ydk_dscfill_req {
	uint32_t slot; /* DSC_REF が返した番号 */
	uint32_t len;  /* 読むバイト数 (YDK_DSCFILL_MAX まで) */
	uint64_t off;  /* ファイルの中の位置 */
};
#define YDK_DSCFILL_MAX (64u << 10)

#define YDK_NET_FRAME_MAX 1514 /* Ethernet の見出し 14 + MTU 1500 */

/*
 * 入力 1 つ (版 19)。キーボードは USB HID のキーボードのページ (0x07) の usage と押した / 離した。ポインタは
 * 絶対の位置 (画面の左上 0、右下 YDK_INPUT_ABS_MAX。ウィンドウを伸ばしていても framebuffer の画素に合わせる)、
 * ボタンの状態 (ビット 0 左、1 右、2 中、3 戻る、4 進む) と、ホイールの刻み (縦は上が正、横は右が正。相対)
 */
#define YDK_INPUT_KEY 1
#define YDK_INPUT_POINTER 2
#define YDK_INPUT_ABS_MAX 32767
struct ydk_input_event {
	uint32_t kind;          /* YDK_INPUT_KEY か YDK_INPUT_POINTER */
	uint32_t usage;         /* KEY: HID の usage (0x04 a 〜 0xE7 右の GUI) */
	uint32_t down;          /* KEY: 1 押した、0 離した */
	uint32_t buttons;       /* POINTER */
	uint32_t x, y;          /* POINTER: 0〜YDK_INPUT_ABS_MAX */
	int32_t wheel, hwheel;  /* POINTER */
	uint64_t time;          /* ホストで起きた時刻 (QueryPerformanceCounter をナノ秒にしたもの。記録だけ) */
};

/*
 * 共有のフォルダの要求 (版 30、31)。path は共有の根からの相対のパス (UTF-8、「/」区切り、先頭に「/」を付けない。根は "")。
 * ホストは「..」、「:」、Windows で使えない名前、根の外を指すものを断る。名前は NFC にして Windows に渡す。
 * fileid (版 31) が 0 でなければ、ホストは開いた物の Windows のファイル ID と比べ、違えば ESTALE を返す (rename で
 * 置き換えられた古いノードのパスが、別のファイルを指すため)。
 * 書く操作 (WRITE から SETTIMES) は ydkd-xnu の --share-write の時だけで、無ければ EROFS。書く操作は attr に後の属性を返す
 * (REMOVE、RMDIR、RENAME は返さない)。作る操作 (CREATE、MKDIR、RENAME の先) は、ホストが親を開いて根の下かを確かめてから、
 * その親の下に作る
 */
#define YDK_SHARE_STAT    1 /* path → attr */
#define YDK_SHARE_READDIR 2 /* path の cookie 番目から buf (len バイト) に ydk_share_dirent を詰める → count、next (終わりは count 0) */
#define YDK_SHARE_READ    3 /* path の off から len バイトを buf に → got (ファイルの終わりで短い) */
#define YDK_SHARE_STATFS  4 /* → total、avail (バイト)、flags (YDK_SHARE_F_WRITABLE) */
#define YDK_SHARE_WRITE    5 /* path の off に buf の len バイトを書く → got、attr */
#define YDK_SHARE_CREATE   6 /* path に空のファイルを作る (あれば EEXIST) → attr */
#define YDK_SHARE_MKDIR    7 /* path にフォルダを作る → attr */
#define YDK_SHARE_REMOVE   8 /* path のファイルを消す (開いている物があっても名前はすぐ消える) */
#define YDK_SHARE_RMDIR    9 /* path の空のフォルダを消す */
#define YDK_SHARE_RENAME   10 /* path → path2 (あれば置き換える。flags に YDK_SHARE_F_EXCL なら置き換えずに EEXIST) */
#define YDK_SHARE_TRUNCATE 11 /* path の大きさを off にする → attr */
#define YDK_SHARE_SETTIMES 12 /* flags の YDK_SHARE_SET_* の欄を attr から付ける → attr */

/*
 * 拡張属性 (版 31 の後半)。NTFS の名前付きストリーム「ファイル:名前」に持つ (macOS の SMB と同じ形)。path2 は属性の名前
 * (UTF-8)。名前付きストリームの無いファイルシステムでは、GET は ENOATTR、LIST は 0、SET と REMOVE は EPERM。
 * SET と REMOVE は元のファイルの更新時刻を変えない (APFS と同じ)
 */
#define YDK_SHARE_GETXATTR    13 /* buf が NULL か len が 0 なら total に大きさだけ。ほかは off から len バイトを buf に → got、total */
#define YDK_SHARE_SETXATTR    14 /* buf の len バイトを off に書く。flags は YDK_SHARE_X_* → attr */
#define YDK_SHARE_REMOVEXATTR 15 /* → attr */
#define YDK_SHARE_LISTXATTR   16 /* 名前を 0 区切りで buf に → got (要るバイト数)。buf が len より小さければ ERANGE */

#define YDK_SHARE_X_CREATE  0x2   /* SETXATTR: あれば EEXIST (XATTR_CREATE) */
#define YDK_SHARE_X_REPLACE 0x4   /* SETXATTR: 無ければ ENOATTR (XATTR_REPLACE) */
#define YDK_SHARE_X_CONT    0x100 /* SETXATTR: 続き (切り詰めずに off に書く。無ければ作る) */

#define YDK_SHARE_MAX 32 /* 共有の数の上限 (ドライブ 26 個とフォルダ) */

#define YDK_SHARE_F_WRITABLE 0x1 /* STATFS: 書いてよい (--share-write、--share-drives-write) */
#define YDK_SHARE_F_LOCAL    0x2 /* STATFS: ローカルのボリュームとして付ける (--share-local。試し。Finder でディスクの扱い) */
#define YDK_A64_SHARE ".ydk-arm64" /* --a64 の共有の名前 (起動の引数は ydk_a64_dsc=/Volumes/.ydk-arm64) */
#define YDK_SHARE_F_HIDDEN   0x4 /* STATFS: Finder に出さない (--a64 の arm64 の部品のフォルダだけ) */
#define YDK_SHARE_F_EXCL     0x1 /* RENAME: 先があれば置き換えない */

#define YDK_SHARE_SET_ATIME    0x01 /* attr.atime_ns */
#define YDK_SHARE_SET_MTIME    0x02 /* attr.mtime_ns */
#define YDK_SHARE_SET_BTIME    0x04 /* attr.btime_ns */
#define YDK_SHARE_SET_READONLY 0x08 /* attr.flags の YDK_SHARE_A_READONLY (ファイルだけ) */
#define YDK_SHARE_SET_HIDDEN   0x10 /* attr.flags の YDK_SHARE_A_HIDDEN */

#define YDK_SHARE_T_FILE  1
#define YDK_SHARE_T_DIR   2
#define YDK_SHARE_T_OTHER 3

#define YDK_SHARE_A_READONLY 0x1 /* Windows の読み取り専用 */
#define YDK_SHARE_A_HIDDEN   0x2 /* Windows の隠しファイル (macOS の UF_HIDDEN にする) */

struct ydk_share_attr {
	uint32_t type;          /* YDK_SHARE_T_* */
	uint32_t flags;         /* YDK_SHARE_A_* */
	uint64_t size;
	uint64_t fileid;        /* Windows のファイル ID (同じファイルなら同じ。大文字小文字が違う名前で引いても) */
	int64_t atime_ns, mtime_ns, ctime_ns, btime_ns; /* 1970 年からのナノ秒 */
};

struct ydk_share_dirent {
	uint16_t reclen;        /* この項目のバイト数 (8 の倍数) */
	uint8_t type;           /* YDK_SHARE_T_* */
	uint8_t namelen;        /* name のバイト数 (0 の終わりを含まない。255 まで) */
	uint32_t next;          /* この項目の次の cookie (ここまで入れたら、次はここから頼む) */
	uint64_t fileid;
	char name[];            /* UTF-8、0 で終わる */
};

struct ydk_share_req {
	uint32_t op;            /* YDK_SHARE_* */
	uint32_t count;         /* READDIR: 詰めた項目の数 */
	const char *path;
	const char *path2;      /* RENAME の先 (段 3) */
	void *buf;
	uint64_t off, len;
	uint64_t cookie, next;  /* READDIR */
	uint64_t got;           /* READ、WRITE */
	uint64_t total, avail;  /* STATFS */
	struct ydk_share_attr attr; /* STAT と書く操作 (後の属性)、SETTIMES (付ける値) */
	uint64_t fileid;        /* 版 31: 確かめるファイル ID (0 は確かめない) */
	uint32_t flags;         /* 版 31: YDK_SHARE_F_*、YDK_SHARE_SET_* */
	uint32_t share;         /* 版 32: 共有の番号 (0 から share_count - 1) */
};

struct ydk_hdisk {
	uint64_t size;          /* バイト数 (512 の倍数) */
	uint32_t readonly;      /* 1 なら書けない (--disk=ファイル:ro) */
	uint32_t flags;         /* 版 23: YDK_HDISK_* */
};
/* 版 23: disk_unmap で穴を開けられる (書けて、ホストのファイルが疎)。疎でないファイルに穴を開けると 0 を本当に書くので立てない */
#define YDK_HDISK_UNMAP 1

/*
 * 起動時の kext の並び (物理メモリの上)。ent[i] は XNU の _BooterKextFileInfo (libkern/c++/OSKext.cpp) で始まる
 * かたまりの物理番地と長さ。_BooterKextFileInfo の中の番地も物理番地 (32 ビット)。Info.plist は 0 で終わる
 */
#define YDK_BOOTKEXT_MAGIC 0x54584b59u /* "YKXT" */
struct ydk_bootkext_pack {
	uint32_t magic;
	uint32_t count;
	struct {
		uint32_t pa;
		uint32_t len;
	} ent[];
};
struct ydk_booter_kext_info {          /* XNU の _BooterKextFileInfo と同じ形 */
	uint32_t info_pa, info_len;
	uint32_t exec_pa, exec_len;
	uint32_t path_pa, path_len;
};

/*
 * カーネルのページフォルトの受け渡し (ホスト → arch 層)。XNU のスレッドが窓の中で例外を起こしたら、ホストの例外の
 * 処理が CPU ごとのこの領域 (記号 _ydk_trap_regs。版 18 から YDK_MAX_CPUS 個の配列で、CPU の番号で引く) にレジスタを写し、rip を arch 層の入口 (記号 _ydk_trap_entry) に、
 * rsp を例外の時の rsp より 128 バイト下にして続ける。入口はまずこれを自分のスタックに写して busy を 0 にする
 * (src/xnu-arch/trap_ydk.c)。CONTEXT やレジスタの写しを XNU のスタックの上に置かないのは、そこに Windows の
 * 例外の記録と CONTEXT が積まれていて、例外の処理から戻るときに読み直されるため
 */
struct ydk_trap_regs {
	uint64_t gpr[16];       /* Windows の CONTEXT の順: rax rcx rdx rbx rsp rbp rsi rdi r8〜r15 */
	uint64_t rip;
	uint64_t rflags;
	uint64_t addr;          /* 違反した番地 (CR2) */
	uint64_t err;           /* x86 のページフォルトの誤りの印 (T_PF_PROT 1、T_PF_WRITE 2、T_PF_EXECUTE 0x10) */
	uint32_t busy;          /* ホストが写してから入口が受け取るまで 1 */
	uint32_t pad;
};

/* ops->halt の code */
#define YDK_HALT_PANIC 1    /* XNU の panic (文は halt の前に write で出す) */
#define YDK_HALT_POWEROFF 2 /* 電源を切る (reboot(2) の RB_HALT。shutdown -h。XNU の kPEHaltCPU) */
#define YDK_HALT_RESTART 3  /* 再起動 (reboot(2) の RB_HALT なし。shutdown -r。XNU の kPERestartCPU) */

/* arch 層の入口 (dylib の外に見せる記号 _ydk_xnu_start)。0 か負のエラー */
#define YDK_XNU_START_OK 0
#define YDK_XNU_START_EBADOPS (-1)   /* 大きさか版が違う */
#define YDK_XNU_START_ETLSINDEX (-2) /* TLS のスロットの番号が 64 以上 */
typedef int32_t(YDK_SYSV *ydk_xnu_start_fn)(const struct ydk_host_ops *ops);

/*
 * 致命的なトラップの入口 (記号 _ydk_xnu_fatal_trap)。XNU の assert などが実行する ud1l <code>(%eax), %eax を
 * ホストの例外の処理が見分けて、同じスレッドで呼ぶ。文を出して止める (戻らない)
 */
typedef void(YDK_SYSV *ydk_xnu_fatal_trap_fn)(uint32_t code, uint64_t rip, uint64_t rax, uint64_t r10, uint64_t r11);

#endif
