/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: ユーザーのプロセス (ydkproc) を作り、メモリを置き、スレッドを走らせる (host ops の版 7)。
 *
 * - ydkproc.exe (ydkd-xnu.exe と同じディレクトリ) を、共有のセクション 2 つ (枠と mailbox) を継承させて起動し、
 *   準備ができる (ready) まで待つ
 * - メモリ: XNU の pmap が決めた物理ページを、物理メモリのセクションから ydkproc の番地に直接置く (physmem_map)
 * - スレッド: 新しいスレッドは CreateRemoteThread で ydkproc の入口に作る。走らせるときは枠にレジスタを書いて枠の
 *   イベントを鳴らす。トラップは ydkproc が枠に書き、mailbox の数を増やし、カーネルのイベント (wake_event) を鳴らす
 * 往復の形は src/ydkd-xnu/ushared.h。
 */
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "perf.h"
#include "physmem.h"
#include "shadow.h"
#include "hostfs.h"
#include "uproc.h"
#include "../xnu-arch/include/ydk_xnu/window.h"
#include "ushared.h"
#include "../a64/a64.h"
#include "rzcount.h"
#include "gstramp.h"
#include "gsabs.h"
#include "../core/x86dec.h"
#include "../a64/aottidy.h"
#include "elog.h"
#include <intrin.h>

/*
 * ゲストのプロセスの数の上限 (Recovery の GUI では Aqua のセッションのエージェントで 64 を超えた。入れた macOS の設定
 * アシスタントのセッションでは 256 を超えた (g3smc3)。27.3 で iPhone のシミュレーターを動かすと 936 まで来る (2026-12-24))。使い切ると新しいプロセスを作れず、
 * XNU が panic する。arch 層の MAX_UPMAP (src/xnu-arch/user_ydk.c)、SH_MAX_PM (shadow_ydk.c)、YDK_SBX_MAX と YDK_SBX_CPATH_MAX
 * (macf_ydk.c) と同じ
 */
#define MAX_UPROC 2040

/* struct uproc の used */
enum { UP_FREE = 0, UP_READY = 1, UP_BUSY = 2 /* 作っている途中か、消している途中 (表の外の扱い) */,
       UP_SPARE = 3 /* 作り置き (uproc_create が渡すまで表の外の扱い) */,
       UP_SPARE_VEH = 4 /* YDK_TRAP=hybrid 用 VEH 専用作り置きプール (デバッガーなし) */,
       UP_SPARE_A64 = 5 /* arm64 のプロセス用の作り置き (a64_spare_thread) */ };

/*
 * ydkproc に置いたページ (4KB の番地) の集まり。arch 層の user_sync は PTE の無いページごとに uunmap を呼び
 * (Recovery の起動 1 回で約 1,700 万回、1 回 約 2 µs の VirtualQueryEx。ydkproc を作るときの全体の写しと、
 * プロセスの終わりの pmap_remove でまとめて来る)、その大半は何も置いていない所。置いていない所の uunmap は
 * Windows を呼ばずに済ませる。uproc_map / uproc_unmap は arch 層が pmap ごとの錠の中で呼ぶので、ydkproc ごとに
 * 1 つずつ (錠は要らない)。開番地法 (0 は空き、1 は消した印。番地は 64KB 以上の 4KB の倍数)
 */
/* 置いたページの集まり (pageset.h) */
#include "pageset.h"

#define UPROC_MAX_IMG 64

/* YDK_PERF: デバッガーの口のトラップの種類 */
enum { TC_SYS_INT3, TC_SIDT_INT3, TC_INT3, TC_PF_R, TC_PF_W, TC_PF_X, TC_GP, TC_UD, TC_OTHER, TC_N };
static const char *const tc_names[TC_N] = {"syscall-int3", "sidt-int3", "other-int3", "PF-read", "PF-write", "PF-exec",
	"#GP", "#UD", "other"};
#define PERF_NAME 40

struct uproc {
	volatile int used;
	/*
	 * 配った枠の番号の上端 (run_new_thread がスレッドを作る前に上げる。上げるだけで、create_one の memset でだけ戻る)。
	 * uproc_poll と dbg_slot_of はここまでしか見ない (前は毎回 255 枠を全部見ていて、ydkproc が 300 個の設定アシスタント
	 * では upoll 1 回で枠を 7.6 万個読み、CPU 8 個がほぼそれで埋まった。install-stage3.md の 7.5)。uproc_poll が
	 * used、sh と同じキャッシュ行で読めるように頭に置く
	 */
	volatile LONG slot_hi;
	HANDLE proc;
	HANDLE shm;
	struct ydk_ushared *sh;
	HANDLE ev[YDK_USLOTS];
	HANDLE th[YDK_USLOTS];
	/* デバッガーの口 (YDK_TRAP=debug) */
	DWORD tid[YDK_USLOTS];          /* 枠のスレッドの Windows のスレッドの番号 */
	/*
	 * 終わらせた (TerminateThread) スレッドの番号の、最近の YDK_USLOTS 個。終わらせた時にそのスレッドが例外を起こしている
	 * 最中だと、知らせは枠を片付けた後に届く (dbg_exception が飲む)。飲むのは番号ごとに 1 回きり (当たったら欄を 0 に):
	 * Windows は番号をすぐ使い回すので、同じ番号を引き継いだ別のスレッドの例外まで飲み続けない
	 */
	DWORD dead_tid[YDK_USLOTS];
	volatile LONG dead_n;
	volatile LONG dsusp[YDK_USLOTS]; /* トラップでデバッグのスレッドが止めた (urun が書いて再開する) */
	uint64_t gsb[YDK_USLOTS];        /* TEB に写した TSD の基点 */
	uint64_t teb[YDK_USLOTS];        /* 枠のスレッドの TEB の番地 */
	uint64_t tslot[YDK_USLOTS];      /* TEB の TlsSlots[63] に書いた TSD の基点 (デバッガーの口) */
	uint8_t tslot_set[YDK_USLOTS];
	uint8_t pool[YDK_USLOTS];        /* YDK_THREAD_POOL: ydkproc に作り置きを頼んだ枠 (まだ th に入れていない) */
	HANDLE mk_ev;                    /* ydkproc の作り置きのイベント (sh->mk_event をこちらへ写したもの) */
	uint8_t poisoned[YDK_USLOTS];    /* TEB の最初の 4 KB に毒を置いた (YDK_TSD_POISON) */
	uint64_t *tsnap[YDK_USLOTS];     /* 最後にそろえたときの TSD (YDK_TSD_COPY バイト。tsd_sync の 3 者の突き合わせ) */
	HANDLE dbg_thread, dbg_created, dbg_done;
	HANDLE park_ev;               /* 新しいスレッドが入口 (ydk_park) で止まった知らせ (デバッグのスレッドが鳴らす) */
	HANDLE exit_wait;             /* プロセスが終わった知らせ (on_exit) */
	volatile LONG destroying;     /* uproc_destroy が終わらせている */
	uint32_t pf_handout;          /* YDK_PERF: 作り置きを渡した時の Windows のページフォルトの数 (その後の分だけ数える) */
	uint64_t destroy_td0;         /* uproc_destroy に入った時刻 (片付けはスレッドプールで。YDK_PERF の消す時間) */
	char cmd[MAX_PATH + 96];
	PROCESS_INFORMATION pi;
	int create_ok, loader_bp;
	/* デバッガーが書いた番地 (host ops 版 34 の udbg_site。ブレークポイント)。64 個の輪。dbg_exception が見る */
#define UDBGS_N 64
	uint64_t dbgs_lo[UDBGS_N], dbgs_hi[UDBGS_N];
	volatile LONG dbgs_n;
	/* 書き換えずに debug register で受ける %gs の命令の番地 (Dr0〜Dr3。dr_arm。todo の fairplay) */
	uint64_t drs[4];
	volatile LONG ndr;
	volatile LONG dbg_req;          /* 止める要求 (uproc_stop) */
	int32_t dbg_req_utid, dbg_req_result;
	struct ydk_uregs *dbg_req_regs;
	/* YDK_PERF: トラップの種類ごとの数 (デバッグのスレッドが書く)、枠ごとの最後のトラップの種類と hot の欄 */
	uint64_t tc_n[TC_N];
	uint8_t tcls[YDK_USLOTS];
	int32_t hot_idx[YDK_USLOTS];
	uint64_t kern_tsc, wait_tsc, create_tsc;
	uint64_t m_trap_n, m_trap_tsc; /* YDK_PERF: 枠 1 (主スレッド) がトラップで止まっていた回数と時間 (渡してから再開まで) */
	uint64_t m_trap_wait, m_trap_kern; /* そのうち XNU が受け取るまで (t_post → t_pick) と XNU の中 (t_pick → t_run) */
	HANDLE inh[3]; /* 起動の時に受け継がせる handle (shm、mailbox、準備の知らせ。create_ydkproc) */
	uint64_t cr_t0; /* YDK_PERF: デバッグのスレッドを作る直前の時刻 (perf_cr_thr) */
	char name[PERF_NAME];
	int name_tried;
	/* この ydkproc の枠を取る / 止める / 捨てる (新しいスレッド、ustop、uthread_exit) を 1 つずつにする */
	CRITICAL_SECTION cs;
	/*
	 * 置いたページの帳簿 (下の mapped、ph、ph64、hv) と、その番地のビューの置き外し。umap / uunmap / uprotect / 影の置き直しの全体で持つ
	 * (入れ子に入れる)。同じ ydkproc の umap が 2 つの CPU から同時に来ることがあり (12-22 の起動で
	 * ログイン前だけで 5 回以上)、錠が無いと 2 つが同時に表を広げ得る (ps_grow の free で ydkd-xnu が 0xc0000374 で 2 回終わった)。順番は map_cs → sv_lock。持ったまま裏のスレッドを待たない (uproc_async_drain は取る前に)
	 */
	CRITICAL_SECTION map_cs;
	/*
	 * デバッガーの口のトラップで止めた時のスレッドの本当のレジスタ (CONTEXT の汎用のレジスタ、rip、rflags)。再開の
	 * レジスタがこれと同じなら (ページフォルトの多く) SetThreadContext を省く
	 */
	struct ydk_uregs tctx[YDK_USLOTS];
	uint8_t tctx_valid[YDK_USLOTS];
	uint8_t idle[YDK_USLOTS]; /* 終わったゲストのスレッドの Windows のスレッドを、速い経路で待たせたまま取ってある */
	struct pageset *mapped; /* 置いたページ (uproc_map / uproc_unmap。下の pageset) */
	/*
	 * ちょうど 4KB の placeholder だと分かっているページ (置いたビューを外した所)。uproc_map はここなら問い合わせずに
	 * 置く (physmem_map_known)。影の置き直し (placeholder をまとめる) の範囲は忘れる
	 */
	struct pageset *ph;
	/*
	 * YDK_PH_KNOWN=1: 自分で置いた (問い合わせる形の physmem_map で置けた) ページを含む 64KB の塊の頭。塊の中で mapped にも
	 * ph にも無いページは「大きい placeholder の一部」とみて、問わずに切り出して置く (違えば Windows が断るので、問い合わせる
	 * 形でやり直す)。影の置き直しの範囲は忘れる
	 */
	struct pageset *ph64;
	/*
	 * YDK_BIGVIEW=2: 64KB の倍数の大きいビュー (下の huge_map_try) の 64KB の塊ごとの控え。値は ビューの頭 | 塊の数。
	 * 無い塊の PS_BIG のページは 64KB のビュー (頭は塊の頭)
	 */
	struct pageset *hv;
	/*
	 * ydkproc の実行ファイルと DLL (MEM_IMAGE) の範囲 (下の in_guest_code)。デバッグのスレッドが足し (CREATE_PROCESS と
	 * LOAD_DLL の知らせ)、準備ができた時に番地の空間を 1 度だけ歩いて足す。足すのは項目を書いてから数を増やす (読み手は
	 * 錠を取らない)。あふれたら img_full を立て、in_guest_code は前の形 (VirtualQueryEx) に戻る
	 */
	uint64_t img_lo[UPROC_MAX_IMG], img_hi[UPROC_MAX_IMG];
	volatile LONG nimg, img_full;
	/* YDK_VAD_TRACK=1: img_scan 時に記録した初期 MEM_FREE でない範囲 (64KB 境)。uproc_busy と umap の VirtualQueryEx を省く */
#define UPROC_MAX_BUSY 512
	uint64_t busy_lo[UPROC_MAX_BUSY], busy_hi[UPROC_MAX_BUSY];
	int nbusy, busy_ok;
	uint8_t busy_has_t1; /* 枠 1 (spare_prethread) の初期化後に img_scan 済み */
	uint8_t reuse_from_kern; /* 非同期リサイクル用: US_KERNEL からの回収 */
	uint8_t reuse_to_veh;    /* 非同期リサイクル用: UP_SPARE_VEH プールへ戻す */
	volatile LONG use_debug; /* プロセス単位のデバッガー接続状態 (YDK_TRAP=hybrid で切り離し後 0) */
	volatile LONG want_veh;  /* YDK_TRAP=hybrid: 非 GUI / 非デバッグ対象プロセスなので VEH へ切り離す */
	uint8_t hybrid_checked;
	uint8_t a64; /* arm64 のプロセス (YDK_UCREATE_A64) */
	/* 使い回しで持ち越した影のビューが、まだ今のプロセスのものと確かめ終わっていない (uproc_map がぶつかれば剥がす) */
	volatile uint8_t warm_unconfirmed;
	/*
	 * YDK_PT_ANCHOR=1 (12-16): くり返し空になる 2MB ごとの錨 (下の pta_note)。reg は 2MB の頭、va は置いた錨 (0 なら無い)、
	 * n は「外した」回数、off はこの 2MB に置かない印 (ゲストが錨の塊を使った、空にならない、置ける所が無い)
	 */
	struct pt_anchor {
		uint64_t reg;
		volatile LONG64 va;
		uint32_t used; /* 最後に外した順 (古い欄から譲る) */
		uint16_t n;
		uint8_t miss, off;
		uint8_t full; /* 調べた時に空でなかった回数 */
	} pta[16];
	uint32_t pta_clock;
	volatile LONG pta_live;
	/*
	 * 共有キャッシュのビュー (影。shadow.c) を置いた範囲 (番地の順)。書くのは ushadow_sync (arch 層が pmap ごとの同期の
	 * 錠の中で呼ぶ) だけで排他、uunmap などが共有で読む。この範囲の番地は VirtualQueryEx で問わない (ビューの終わりまで
	 * 歩いて ms の桁になる。exp/e11-bigview)
	 */
	struct sview {
		uint64_t lo, hi;
		HANDLE sec;
		uint64_t foff;
		DWORD prot;
		uint8_t confirmed; /* 1: 今のプロセスが ushadow_sync で確定済み。0: 使い回しで持ち越した未確定ビュー */
		uint8_t hib;       /* 0: 写し済み、1: 休止中 (placeholder)、2: 休止中 (MEM_FREE) */
	} *sv;
	size_t nsv, capsv;
	int32_t sv_sid;
	uint64_t sv_slide;
	uint64_t sv_blo, sv_bhi; /* YDK_DSCFILL=sim: 影の本体の mapping の帯 (スライド後)。uproc_map のきっかけの前の比べ */
	SRWLOCK sv_lock;
	SRWLOCK trim_rw;                /* 休止縮小/復帰と uproc_run_in の排他 (順序: trim_rw → cs → map_cs → sv_lock) */
	volatile uint32_t a64_last_sec; /* 最後に uproc_run した時刻 (GetTickCount64() >> 10) */
	volatile uint8_t a64_hib;       /* 0: 通常、2: sv 休止中 (uproc_run 前に sv_wake 必須) */
	volatile uint8_t a64_trimmed;   /* 1: 休止縮小済み (再び動いたら 0 に戻す) */
	volatile uint8_t sv_hibernated; /* 1: u->sv の中に hib != 0 のエントリがある */
	volatile LONG mapped_hib_n;     /* u->mapped の中で PS_HIB (休止中) のページ数 */
	volatile LONG64 hib_lo;         /* 休止中 (PS_HIB) ページの仮想番地の下限 */
	volatile LONG64 hib_hi;         /* 休止中 (PS_HIB) ページの仮想番地の上限 (排他) */
	volatile LONG64 hib_bloom[32];  /* 64KB 塊の 2048 ビット Bloom filter (hib_fault_try のロック無し除外) */
	/* YDK_RZ_COUNT=1: red zone の重なりの数え (rzcount.h)。デバッガーの口は見込みを書く。ctxbuf は XSTATE の CONTEXT */
	struct rzc_hdr *rzc;
	void *rz_ctxbuf;
	CONTEXT *rz_ctx;
	/* デバッガーの口の %gs の int3 のトランポリン (gs_dbg_stub): サイトの番地 → ydkproc の中の番地。使った長さ */
	struct gsd_ent {
		uint64_t site, stub;
		uint8_t insn[16];
	} *gsd;
	uint64_t gsd_used;
	/* 低い番地の置き場 (gsabs.h): 区画を写せたか、戻りの欄のコミットしたページ (1 ビットが 4KB) */
	uint8_t gsabs_ok;
	LONG gsabs_commit[GSABS_RCELL_SIZE / 4096 / 32];
	/* YDK_TRACE_RIP: その番地の例外の後、このプロセスの次の例外をいくつ出すか (dbg_trace)。数えた例外 (プロセス、枠ごと) */
	int trace_left;
	uint32_t nexc_all, nexc_slot[YDK_USLOTS];
	/* YDK_UMAP_F_ASYNC: 非同期 umap_batch 処理中のレーン番号 + 1 (0 は未使用) とその直列化ロック */
	volatile LONG async_lane;
	SRWLOCK async_lock;
	uint8_t pcls[YDK_USLOTS]; /* 枠のホストのスレッドに今付けている優先度の組 (thr_class) */
};

static struct uproc up[MAX_UPROC + 1];
_Static_assert(MAX_UPROC < YDK_PEND_WORDS * 64, "mailbox の pend のビットが足りない (ushared.h の YDK_PEND_WORDS)");
/*
 * 表 (up) の錠。項目を出し入れする (作る / 消すの印の付け替え) のは排他 (uproc_lock)、ほかの取り決め (urun、upoll、
 * utake、ustop、uthread_exit、ufree、ubusy。main.c の host_dispatch) は共有 (uproc_lock_shared) で、CPU をまたいで
 * 並んで走る。共有を持つ間は READY の項目は消えない (消すときは排他で UP_BUSY にしてから外す)。同じ ydkproc の中で
 * 枠を取る / 止める / 捨てるのは ydkproc ごとの錠 (u->cs)。止めたスレッドの再開 (デバッガーの口で 1 回 約 200 µs) を
 * 全部の ydkproc で 1 つずつにすると、4 CPU の起動で upoll と urun の錠待ちが CPU の時間の 3 割になった (YDK_PERF)。
 * ydkproc を作る / 消す (数十 ms かかる) 間は持たない: 枠を UP_BUSY にして錠を外し、終わったら錠を取り直して印を付け替える
 */
static SRWLOCK uproc_rw = SRWLOCK_INIT;

void uproc_lock(void)
{
	AcquireSRWLockExclusive(&uproc_rw);
}

void uproc_unlock(void)
{
	ReleaseSRWLockExclusive(&uproc_rw);
}

void uproc_lock_shared(void)
{
	AcquireSRWLockShared(&uproc_rw);
}

void uproc_unlock_shared(void)
{
	ReleaseSRWLockShared(&uproc_rw);
}

/*
 * CPU ごとの読みの区間 (uproc.h の uproc_read_enter)。共有の錠では、ある CPU が区間の中で長く待つ (u->cs、スレッドを作る、
 * 止めたスレッドの再開) 所に排他 (作る / 消す) が来ると、後から来たほかの CPU の共有も排他の後ろに並び、全部の CPU が
 * 止まった (YDK_PERF の錠待ち: 起動とログインの 106 秒で urun 26.3 秒 + upoll 25.1 秒。perf-3.md の 17)。
 * 読む側: 自分の CPU の数を 1 増やして奇数 (区間の中) にし、出る時にもう 1 増やす。lock の付いた命令なので、増やすのと
 * 表の読み (u->used) は入れ替わらない。
 * 消す側 (uproc_destroy): 排他で READY → BUSY にした後 (錠を放してから) rd_sync で、その時に区間の中だった CPU が出るのを
 * 待つ。後から入った CPU は BUSY を見て項目に来ない。作る側の印の付け替え (FREE → BUSY → READY、SPARE → READY) は、
 * 読む側が READY でない項目に触らないので待たない。
 * 区間には触る ydkproc の番号を添える (upoll は全部を見るので 0)。消す側は、ほかの ydkproc だけを触る区間は待たない
 * (ustop などで 1 回 数百 ms 止まる区間が、関係の無い ydkproc を消す CPU を止めた。rd-new-1 で最大 756 ms)。
 * 読む側は番号を書いてから数を奇数にし、消す側は数を読んでから番号を読む。番号が違って見えた時は、その数の区間は
 * もう終わっている (番号を書き換えるのは区間を出た後だけ)。
 * 環境変数 YDK_UPROC_RW=1 で前の形 (CPU も共有の錠)
 */
#define RD_CPUS 64
static struct {
	volatile LONG64 seq;
	volatile LONG upid;
	char pad[52];
} rd_cpu[RD_CPUS] __attribute__((aligned(64)));
static int rd_srw = -1; /* 1 = 前の形 (共有の錠) */
static volatile LONG64 perf_rdsync_n, perf_rdsync_tsc, perf_rdsync_max;

int uproc_read_enter(int cpu, int32_t upid)
{
	if (rd_srw < 0) {
		const char *e = getenv("YDK_UPROC_RW");
		rd_srw = e && *e == '1';
	}
	if (rd_srw || cpu < 0 || cpu >= RD_CPUS) {
		AcquireSRWLockShared(&uproc_rw);
		return 1;
	}
	rd_cpu[cpu].upid = upid > 0 && upid <= MAX_UPROC ? upid : 0;
	InterlockedIncrement64(&rd_cpu[cpu].seq); /* lock の付いた命令: 番号の書きはこれより先に見える */
	return 0;
}

void uproc_read_exit(int cpu, int how)
{
	if (how) {
		ReleaseSRWLockShared(&uproc_rw);
		return;
	}
	InterlockedIncrement64(&rd_cpu[cpu].seq);
}

/* 今 区間の中で upid (か全部) を触りうる CPU が出るのを待つ (消す印を付けた後、片付けの前に。錠は持たずに呼ぶ) */
static void rd_sync(int32_t upid)
{
	if (rd_srw > 0)
		return; /* 前の形: 排他を取った時に共有の持ち手はもういない */
	MemoryBarrier(); /* 消す印 (u->used) の書きが、下の数の読みより先に見える */
	uint64_t t0 = __rdtsc();
	int waited = 0;
	for (int c = 0; c < RD_CPUS; c++) {
		LONG64 s = rd_cpu[c].seq;
		if (!(s & 1))
			continue;
		LONG who = rd_cpu[c].upid; /* 数の後に読む (x86 は読みどうしを入れ替えない) */
		if (who != 0 && who != upid)
			continue;
		waited = 1;
		for (unsigned i = 0; rd_cpu[c].seq == s; i++) {
			if (i < 4000)
				YieldProcessor();
			else
				SwitchToThread();
		}
	}
	if (ydk_perf && waited) {
		LONG64 d = (LONG64)(__rdtsc() - t0), m;
		InterlockedIncrement64(&perf_rdsync_n);
		InterlockedAdd64(&perf_rdsync_tsc, d);
		while (d > (m = perf_rdsync_max) && InterlockedCompareExchange64(&perf_rdsync_max, d, m) != m)
			;
	}
}
volatile uint64_t uproc_last_wake;
static uint64_t st_n, st_post2wake, st_wake2pick, st_nowake;
static HANDLE mailbox_section;
static struct ydk_umailbox *mailbox;
static HANDLE wake;
static HANDLE job; /* ydkd-xnu が終わると ydkproc もすべて終わる (KILL_ON_JOB_CLOSE) */
static char ydkproc_path[MAX_PATH];
/* 往復の時間は rdtsc で測る (ushared.h の版 5)。µs に直すための、uproc_init の時の rdtsc と QPC */
static uint64_t tsc0;
static LARGE_INTEGER qpc0;

static double tsc_per_us(void)
{
	LARGE_INTEGER f, q;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&q);
	double us = (double)(q.QuadPart - qpc0.QuadPart) * 1e6 / (double)f.QuadPart;
	return us > 0 ? (double)(__rdtsc() - tsc0) / us : 1.0;
}

/* --- YDK_PERF (perf.h) --- */
double perf_tsc_per_us(void)
{
	static double cached;
	if (cached)
		return cached;
	LARGE_INTEGER f, q;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&q);
	double us = (double)(q.QuadPart - qpc0.QuadPart) * 1e6 / (double)f.QuadPart;
	double r = us > 0 ? (double)(__rdtsc() - tsc0) / us : 1.0;
	if (us > 1e6)
		cached = r;
	return r;
}

static struct {
	volatile LONG64 n, dbg, wait, kern, resume, nres;
} perf_tc[TC_N];
/*
 * カーネルの時間 (XNU が受け取ってから再開を頼むまで。vm_fault の中のディスクの読みや錠の待ちも入る) の度数。種類ごと、
 * 2 の冪の µs: 箱 i は [2^(i-1), 2^i) µs (0 は 1 µs 未満、最後はそれ以上)。回数と、その箱の時間の合計。平均 (g9d で
 * 読み 276 µs) が少数の長い待ちによるのか、全部が遅いのかを分ける
 */
#define KH_N 18
static volatile LONG64 perf_kh_n[TC_N][KH_N], perf_kh_t[TC_N][KH_N];
/* デバッガーの口の処理 (dbg_exception) の内訳: GetThreadContext、TSD をそろえる、SuspendThread、ContinueDebugEvent */
static volatile LONG64 perf_dx_n, perf_dx_ctx, perf_dx_tsd, perf_dx_susp, perf_dx_cont;
/* レジスタを後で取る (YDK_LAZY_REGS): 取らずに渡したフォルト、カーネルに頼まれて取った回数と時間、そのまま続けた回数 */
static volatile LONG64 perf_lazy_n, perf_lazy_fill, perf_lazy_fill_tsc, perf_lazy_asis;
static volatile LONG64 perf_pf_shared[3];  /* PF のうち共有領域 (0x7FF800000000〜) の番地: 読み、書き、実行 */
/* デバッガーの口の処理 (dbg_exception) 1 回の時間の度数 (µs の上限ごと。最後はそれ以上) */
#define DBG_HIST 9
static const double dbg_hist_lim[DBG_HIST - 1] = {5, 10, 20, 50, 100, 500, 2000, 10000};
static volatile LONG64 perf_dbg_hist[DBG_HIST];
static volatile LONG64 perf_dbg_ev[10];    /* デバッグの知らせ (dwDebugEventCode) ごとの数 */
static volatile LONG64 perf_cr_n, perf_cr_spawn, perf_cr_ready, perf_cr_total, perf_destroy_n, perf_destroy_tsc;
/* 12-13: 起動の内訳 (CreateProcess そのもの、デバッグのスレッドが CreateProcess に入るまで、job に入れる、作った後の残り) */
static volatile LONG64 perf_cr_cp, perf_cr_thr, perf_cr_job, perf_cr_post;
/* ydkproc の使い回し (YDK_PROC_REUSE=1): 成功回数、掃除時間、弾いた理由別 */
static volatile LONG64 perf_reuse_ok, perf_reuse_ok_kern, perf_reuse_tsc, perf_reuse_views, perf_reuse_phs;
/* 12-15 の調べ: 使い回しで残した 4KB の placeholder と、[4GB, 共有キャッシュの上) のビューを残せなかった訳 (熱くない、ph64 に無い、ほか) */
static volatile LONG64 perf_reuse_kept4k, perf_reuse_nokeep_cold, perf_reuse_nokeep_noph64, perf_reuse_nokeep_other;
static volatile LONG64 perf_reuse_trim; /* 64KB の塊の一部だけを空きにしないよう、解放を塊の境で止めた回 (12-15) */
static volatile LONG64 perf_reuse_fail_full, perf_reuse_fail_slot, perf_reuse_fail_state, perf_reuse_fail_misc, perf_reuse_fail_mem, perf_reuse_fail_verify;
/* 消す時間の内訳: TerminateProcess と終わりを待つ、デバッグのスレッドの終わりを待つ (残りは閉じる、外す、解放) */
static volatile LONG64 perf_destroy_term_tsc, perf_destroy_dbg_tsc;
/* そのうち、呼んだ CPU のスレッドの上の分 (TerminateProcess まで。残りはスレッドプール) */
static volatile LONG64 perf_destroy_front_tsc;
static volatile LONG64 perf_thr_n, perf_thr_tsc, perf_thr_reuse;
/*
 * YDK_PERF: 新しく Windows のスレッドを作った回の内訳 (使い回しを除く): イベントを作って渡す、CreateRemoteThread、
 * ResumeThread と SetEvent。CreateRemoteThread の長さの度数 (ms 以下: 0.1 1 10 100 それ以上)
 */
static volatile LONG64 thr_new_n, thr_ev_tsc, thr_crt_tsc, thr_res_tsc, thr_crt_max, thr_crt_hist[5];
static void thr_split_note(uint64_t ev, uint64_t crt, uint64_t res)
{
	InterlockedIncrement64(&thr_new_n);
	InterlockedAdd64(&thr_ev_tsc, (LONG64)ev);
	InterlockedAdd64(&thr_crt_tsc, (LONG64)crt);
	InterlockedAdd64(&thr_res_tsc, (LONG64)res);
	LONG64 m = thr_crt_max;
	while ((LONG64)crt > m && InterlockedCompareExchange64(&thr_crt_max, (LONG64)crt, m) != m)
		m = thr_crt_max;
	double ms = (double)crt / (perf_tsc_per_us() * 1000.0);
	int b = ms <= 0.1 ? 0 : ms <= 1 ? 1 : ms <= 10 ? 2 : ms <= 100 ? 3 : 4;
	InterlockedIncrement64(&thr_crt_hist[b]);
}
/* 再開 (resume_suspended) の内訳: TEB の欄を書く、GetThreadContext、SetThreadContext、ResumeThread */
static volatile LONG64 perf_rs_n, perf_rs_wpm, perf_rs_get, perf_rs_set, perf_rs_resume, perf_rs_same;

/* トラップの多い命令の番地 (種類ごと) */
#define HOT_N 16384
static struct hot {
	uint64_t rip;
	uint32_t cls;
	int32_t upid;
	char name[PERF_NAME];
	volatile LONG64 n, kern;
} hot[HOT_N];
static SRWLOCK hot_lock = SRWLOCK_INIT;

static int32_t hot_add(uint64_t rip, uint32_t cls, int32_t upid, const char *name)
{
	uint64_t key = rip ^ ((uint64_t)cls << 58);
	uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 40) & (HOT_N - 1);
	int32_t r = -1;
	AcquireSRWLockExclusive(&hot_lock);
	/*
	 * 探すのは 64 欄まで (表が埋まると、新しい番地のたびに全部を探して、デバッグのスレッドの処理 (プロセス全体が止まる
	 * 間) を延ばしていた。あふれた番地は数えない。多い番地は早く入るので上位の表は変わらない)
	 */
	for (uint32_t k = 0; k < 64; k++, h = (h + 1) & (HOT_N - 1)) {
		if (hot[h].n && hot[h].rip == rip && hot[h].cls == cls) {
			hot[h].n++;
			r = (int32_t)h;
			break;
		}
		if (!hot[h].n) {
			hot[h].rip = rip;
			hot[h].cls = cls;
			hot[h].upid = upid;
			snprintf(hot[h].name, sizeof hot[h].name, "%s", name);
			hot[h].n = 1;
			r = (int32_t)h;
			break;
		}
	}
	ReleaseSRWLockExclusive(&hot_lock);
	return r;
}

/* プロセスの名前: スタックの上の apple の文字列「executable_path=...」を探す (最初のトラップで 1 度だけ) */
static void perf_scan_name(struct uproc *u, uint64_t rsp)
{
	static const char key[] = "executable_path=";
	static char buf[4096 + 256 + 1]; /* デバッグのスレッドごとに呼ばれるので、下で錠を取る */
	static SRWLOCK lk = SRWLOCK_INIT;
	u->name_tried++;
	snprintf(u->name, sizeof u->name, "?");
	AcquireSRWLockExclusive(&lk);
	uint64_t pg = rsp & ~0xfffull;
	for (int i = 0; i < 1024; i++, pg += 4096) {
		SIZE_T got = 0;
		memset(buf, 0, sizeof buf);
		if (!ReadProcessMemory(u->proc, (void *)(uintptr_t)pg, buf, 4096 + 256, &got) &&
		    (!ReadProcessMemory(u->proc, (void *)(uintptr_t)pg, buf, 4096, &got) || got != 4096))
			break;
		for (int j = 0; j < 4096; j++) {
			if (buf[j] != 'e' || memcmp(buf + j, key, sizeof key - 1))
				continue;
			const char *p = buf + j + sizeof key - 1, *base = p;
			for (const char *q = p; *q; q++)
				if (*q == '/')
					base = q + 1;
			snprintf(u->name, sizeof u->name, "%s", base);
			ReleaseSRWLockExclusive(&lk);
			return;
		}
	}
	ReleaseSRWLockExclusive(&lk);
}

/*
 * 名前ごとの合計 (消した ydkproc の分)。192 欄では GUI の 1 回の起動であふれ (名前は 200 を超える)、あふれた分は最後の欄に
 * まとまるので、後から開いたアプリ (Safari) が「(ほか)」に入って区間の内訳が読めなかった (20261204-134957)
 */
#define PERF_NAMES 1024
struct pname {
	char name[PERF_NAME];
	uint64_t nproc, live, tc[TC_N], kern, wait, create;
	uint64_t fast_n, fast_wait, fast_kern, fast_resume;
	double cpu_user, cpu_kern;
	uint64_t win_pf; /* ydkproc の Windows のページフォルト (PageFaultCount。置いたビューに初めて触ったソフトフォルトを含む) */
	/*
	 * 枠 1 (主スレッド) だけの分: Windows のスレッドの user / kernel の時間、トラップで止まっていた回数と時間、速い syscall の
	 * 回数と時間 (カーネルの中で待っている時間を含む)。アプリを開く区間の壁時計を「走っていた / Windows のカーネル /
	 * トラップ / syscall」に分ける (名前ごとの合計は全部のスレッドの分で、主スレッドの道の上の時間ではない)
	 */
	double m_user, m_kern;
	uint64_t m_trap_n, m_trap_tsc, m_fast_n, m_fast_tsc;
	/* 12-12: 主スレッドの往復の内訳 (受け取り待ち / XNU の中。残りが戻り)。初回と温かい回の差が XNU の取り合いかを見る */
	uint64_t m_trap_wait, m_trap_kern, m_fast_wait, m_fast_kern;
};
static struct pname pnames[PERF_NAMES];
static SRWLOCK pname_lock = SRWLOCK_INIT;

/*
 * 調べるため (環境変数 YDK_SLOWTRAP=<名前>): その名前の ydkproc の、遅かった取り決めを輪に溜め、区切りの印 (perf_mark) の時に
 * まとめて出す (slow_dump)。種類は トラップ (カーネルの中が 100 µs を超えた)、umap / uunmap (100 µs を超えた)。
 * その場で 1 行ずつ書き出す形は使わない: 書き出しが 1 行 約 0.6 ms かかり、続くフォルトがその分遅くなって次々に記録される
 * 連鎖が起きた (20261204-154707: 窓を最大にした所の読みのフォルト 2,266 回 / 1.7 秒は、この調べが作ったもの)
 */
struct slow_ev {
	uint8_t kind, same, cls, pad;
	uint16_t slot;
	int32_t upid;
	uint32_t us, wait_us, p1_us, p2_us, p3_us, path;
	uint64_t addr, x, tsc;
};
#define SLOW_N 65536
static struct slow_ev slow_ring[SLOW_N];
static volatile LONG slow_w;
static LONG slow_r;
static const char *slow_name;
static volatile LONG slow_init;
static __thread uint32_t umap_path; /* uproc_map が通った道の印 (下の UP_*) */
extern __thread uint64_t physmem_win_tsc; /* physmem.c: MapViewOfFile3 / UnmapViewOfFile2 の中の時間 (4KB の分かっている道) */
/* YDK_SLOWTRAP の名前の ydkproc の umap / uunmap の全部の回数と時間 (遅い回の分母) */
static volatile LONG64 slow_all_n[3], slow_all_tsc[3];
enum { UP_SAME = 1, UP_PROT = 2, UP_IN_PH = 4, UP_KNOWN_VIEW = 8, UP_KNOWN_PH = 16, UP_ASK = 32, UP_SPLIT = 64, UP_BIG = 128, UP_HUGE = 256 };

static int slow_match(const char *name)
{
	if (!slow_init) {
		slow_name = getenv("YDK_SLOWTRAP");
		InterlockedExchange(&slow_init, 1);
	}
	return slow_name && slow_name[0] && !strcmp(name, slow_name);
}

static struct slow_ev *slow_put(void)
{
	struct slow_ev *e = &slow_ring[(uint32_t)(InterlockedIncrement(&slow_w) - 1) & (SLOW_N - 1)];
	e->tsc = __rdtsc();
	return e;
}

static struct pname *pname_get(struct pname *tab, const char *name)
{
	for (int i = 0; i < PERF_NAMES; i++) {
		if (!tab[i].name[0]) {
			snprintf(tab[i].name, sizeof tab[i].name, "%s", name);
			return &tab[i];
		}
		if (!strcmp(tab[i].name, name))
			return &tab[i];
	}
	return &tab[PERF_NAMES - 1];
}

static double ft2ms(FILETIME f)
{
	return (double)(((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime) / 10000.0;
}

static void perf_fold(struct uproc *u, struct pname *p, int live)
{
	p->nproc++;
	p->live += live ? 1 : 0;
	for (int i = 0; i < TC_N; i++)
		p->tc[i] += u->tc_n[i];
	p->kern += u->kern_tsc;
	p->wait += u->wait_tsc;
	p->create += u->create_tsc;
	if (u->sh) {
		for (int t = 1; t < YDK_USLOTS; t++) {
			struct ydk_uslot *s = &u->sh->slot[t];
			p->fast_n += s->n_trips;
			p->fast_wait += s->sum_wait;
			p->fast_kern += s->sum_kernel;
			p->fast_resume += s->sum_resume;
		}
	}
	FILETIME a, b, k, us;
	if (u->proc && GetProcessTimes(u->proc, &a, &b, &k, &us)) {
		p->cpu_user += ft2ms(us);
		p->cpu_kern += ft2ms(k);
	}
	if (u->th[1] && GetThreadTimes(u->th[1], &a, &b, &k, &us)) {
		p->m_user += ft2ms(us);
		p->m_kern += ft2ms(k);
	}
	p->m_trap_n += u->m_trap_n;
	p->m_trap_tsc += u->m_trap_tsc;
	p->m_trap_wait += u->m_trap_wait;
	p->m_trap_kern += u->m_trap_kern;
	if (u->sh) {
		struct ydk_uslot *s = &u->sh->slot[1];
		p->m_fast_n += s->n_trips;
		p->m_fast_tsc += s->sum_wait + s->sum_kernel + s->sum_resume;
		p->m_fast_wait += s->sum_wait;
		p->m_fast_kern += s->sum_kernel;
	}
	PROCESS_MEMORY_COUNTERS pmc = {.cb = sizeof pmc};
	if (u->proc && K32GetProcessMemoryInfo(u->proc, &pmc, sizeof pmc))
		p->win_pf += pmc.PageFaultCount - u->pf_handout;
}

/*
 * トラップの受け方 (環境変数 YDK_TRAP。internal/design/x1-plan.md の「実験 E8」):
 * - 既定 (veh): ydkproc の中の VEH が受け、枠に書いて渡す。速い (往復 約 3.5 µs) が、Windows は例外の記録をゲストの
 *   rsp の下に積むので、AVX の状態が使われていると red zone が壊れる
 * - debug: ydkd-xnu のデバッグのスレッドが、デバッガーとして ydkproc の例外の知らせ (WaitForDebugEvent) を受ける。
 *   ゲストのスタックには何も積まない。知らせのたびにプロセスの全スレッドが止まり、1 回 約 40 µs 足される
 *   トラップのスレッドは SuspendThread してすぐ ContinueDebugEvent し、urun が SetThreadContext と ResumeThread で
 *   続ける。止める要求 (uproc_stop) もデバッグのスレッドが受け、先に届いている知らせを全部処理してから答える
 *   (トラップの途中のスレッドを止めた形にしない)
 */
static int trap_debug;
static int trap_hybrid; /* YDK_TRAP=hybrid: XNU 側の許可リストに基づき uproc_create_ex(YDK_UCREATE_VEH) で VEH 専用プールを使う */
static volatile LONG64 perf_hybrid_detach;
/* デバッガーの口に来た int3 (書き換えた syscall の int3; nop を除く) と、そのうち sidt の数 (uproc_dump が出す) */
static volatile LONG64 n_int3, n_sidt_int3;
#define DBG_DONE_ALREADY 0xffffffffu
/* uproc_stop: ホストのコードの中で止めた時に、走らせて止め直す数 (速い経路の戻りは 1 µs もかからない) */
#define STOP_RETRIES 2000
/* 調べるため: 環境変数 YDK_STOP_RETRY=0 で止め直さない (前の形) */
static int stop_retries(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_STOP_RETRY");
		v = (e && *e == '0') ? 0 : STOP_RETRIES;
	}
	return v;
}

static int dbg_slot_of(struct uproc *u, DWORD tid)
{
	for (int t = 1; t <= u->slot_hi && t < YDK_USLOTS; t++)
		if (u->th[t] && u->tid[t] == tid)
			return t;
	return 0;
}

/*
 * TSD (macOS のスレッドの領域、%gs で読む) を TEB に写す。GS の基点は TEB のまま変えられないので、%gs:x は TEB + x を
 * 読み書きする。デバッガーの口ではゲストのスレッドは Windows のユーザーモードのコードを走らないので、TEB を使ってよい
 * (案 A。internal/design/x1-plan.md の「X3」)。写した後は TEB が正 (ゲストの構造体の中の TSD とは食い違う)
 */
#define YDK_TSD_COPY 0x1000
typedef LONG(NTAPI *nt_query_thread_fn)(HANDLE, int, void *, ULONG, ULONG *);
static uint64_t teb_of(HANDLE th)
{
	static nt_query_thread_fn q;
	if (!q)
		q = (nt_query_thread_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
	struct {
		LONG ExitStatus;
		void *TebBaseAddress;
		void *pid, *tid;
		ULONG_PTR AffinityMask;
		LONG Priority, BasePriority;
	} tbi;
	if (!q || q(th, 0 /* ThreadBasicInformation */, &tbi, sizeof tbi, NULL) != 0)
		return 0;
	return (uint64_t)(uintptr_t)tbi.TebBaseAddress;
}

static void tsd_to_teb(struct uproc *u, int t, uint64_t gsbase)
{
	if (!gsbase || gsbase == u->gsb[t])
		return;
	if (!u->teb[t])
		u->teb[t] = teb_of(u->th[t]);
	if (!u->tsnap[t])
		u->tsnap[t] = malloc(YDK_TSD_COPY);
	SIZE_T n = 0;
	BOOL rd = u->teb[t] && u->tsnap[t] &&
		  ReadProcessMemory(u->proc, (void *)(uintptr_t)gsbase, u->tsnap[t], YDK_TSD_COPY, &n) && n == YDK_TSD_COPY;
	if (rd && WriteProcessMemory(u->proc, (void *)(uintptr_t)u->teb[t], u->tsnap[t], YDK_TSD_COPY, &n))
		u->gsb[t] = gsbase;
	if (getenv("YDK_TSD_LOG"))
		eprintf("ydkd-xnu: TSD %#llx -> TEB %#llx (slot %d): %s (read %zu)\n", (unsigned long long)gsbase,
			(unsigned long long)u->teb[t], t, u->gsb[t] == gsbase ? "ok" : "FAILED", (size_t)n);
}

/*
 * TSD の扱い (デバッガーの口):
 * - 0: TEB の最初の 4 KB に TSD を写し、トラップのたびに突き合わせる (YDK_TSD_MIRROR=1。段取りの 5 までの形)
 * - 1: 写さない (既定。%gs は hostfs が作るトランポリンと、カーネルの int3 の真似だけで扱う)
 * - 2: 写さず、TEB の最初の 4 KB に正規でない値 (0xDEAD << 48 | 位置) を置く (YDK_TSD_POISON=1)。書き換え漏れの %gs の
 *   読みがその値をポインターに使うと分かる番地で落ち、漏れた書き込みはトラップのたびに毒の変化として見つかる
 */
static int tsd_mode(void)
{
	static int m = -1;
	if (m < 0) {
		const char *p = getenv("YDK_TSD_POISON"), *e = getenv("YDK_TSD_MIRROR");
		m = (p && *p == '1') ? 2 : (e && *e == '1') ? 0 : 1;
	}
	return m;
}

#define TSD_POISON(i) (0xDEAD000000000000ull | (uint64_t)(i) * 8)

static void tsd_poison(struct uproc *u, int t)
{
	if (!u->teb[t])
		u->teb[t] = teb_of(u->th[t]);
	uint64_t *b = malloc(YDK_TSD_COPY);
	SIZE_T n = 0;
	if (!b || !u->teb[t])
		goto out;
	for (int i = 0; i < YDK_TSD_COPY / 8; i++)
		b[i] = TSD_POISON(i);
	if (WriteProcessMemory(u->proc, (void *)(uintptr_t)u->teb[t], b, YDK_TSD_COPY, &n) && n == YDK_TSD_COPY)
		u->poisoned[t] = 1;
out:
	free(b);
}

/* トラップのたび: 毒が変わっていたら知らせて戻す (書き換え漏れの %gs の書き込み) */
static void tsd_poison_check(struct uproc *u, int t, uint64_t rip)
{
	if (!u->poisoned[t])
		return;
	uint64_t *b = malloc(YDK_TSD_COPY);
	SIZE_T n = 0;
	if (b && ReadProcessMemory(u->proc, (void *)(uintptr_t)u->teb[t], b, YDK_TSD_COPY, &n) && n == YDK_TSD_COPY) {
		int bad = 0;
		for (int i = 0; i < YDK_TSD_COPY / 8; i++) {
			if (b[i] != TSD_POISON(i)) {
				static int logged;
				if (logged++ < 32)
					eprintf("ydkd-xnu: %%gs の書き換え漏れ? TEB+%#x が %#llx に (この前のトラップから。今の rip %#llx)\n",
						i * 8, (unsigned long long)b[i], (unsigned long long)rip);
				bad = 1;
			}
		}
		if (bad)
			tsd_poison(u, t);
	}
	free(b);
}

/*
 * TEB と、ゲストのメモリの TSD をそろえる (トラップを受けたときと、再開するとき)。ゲストのコードは %gs で TEB を、
 * pthread の構造体のポインタでメモリの TSD を読み書きする (本物の CPU では同じメモリ)。最後にそろえたときの写し
 * (tsnap) と比べ、片方だけ変わった 8 バイトの欄はもう片方に運ぶ。両方が違う値に変わっていたら TEB (%gs) を採る。
 * トラップを挟まずに片方で書いてもう片方で読むと、まだ食い違う (%gs のトランポリンで直す。x1-plan.md の「X3」)
 */
static void tsd_sync(struct uproc *u, int t)
{
	if (!u->gsb[t] || !u->tsnap[t])
		return;
	/* 作業の場所は呼ぶたびに取る (プロセスごとのデバッグのスレッドと再開の経路から同時に呼ばれる) */
	uint64_t *a = malloc(2 * YDK_TSD_COPY), *g = a ? a + YDK_TSD_COPY / 8 : NULL;
	SIZE_T n1 = 0, n2 = 0;
	if (!a || !ReadProcessMemory(u->proc, (void *)(uintptr_t)u->teb[t], a, YDK_TSD_COPY, &n1) || n1 != YDK_TSD_COPY ||
	    !ReadProcessMemory(u->proc, (void *)(uintptr_t)u->gsb[t], g, YDK_TSD_COPY, &n2) || n2 != YDK_TSD_COPY) {
		free(a);
		return;
	}
	uint64_t *snap = u->tsnap[t];
	int to_teb = 0, to_guest = 0;
	for (int i = 0; i < YDK_TSD_COPY / 8; i++) {
		if (a[i] == g[i]) {
			snap[i] = a[i];
			continue;
		}
		if (g[i] != snap[i] && a[i] == snap[i]) {
			a[i] = g[i]; /* メモリの側で書いた */
			to_teb = 1;
		} else {
			g[i] = a[i]; /* %gs の側で書いた (両方なら %gs) */
			to_guest = 1;
		}
		snap[i] = a[i];
	}
	if (to_teb)
		WriteProcessMemory(u->proc, (void *)(uintptr_t)u->teb[t], a, YDK_TSD_COPY, &n1);
	if (to_guest)
		WriteProcessMemory(u->proc, (void *)(uintptr_t)u->gsb[t], g, YDK_TSD_COPY, &n2);
	free(a);
}

/*
 * YDK_PERF: VirtualQueryEx を呼ぶ所ごとの回数と時間 (rdtsc)。ゲストのビューの中の番地を問うと、ビューの終わりまで
 * 歩いて ms の桁になる (exp/e11-bigview)。どこが呼んでいるかを残す
 */
enum { VQ_GUEST_CODE, VQ_STOP, VQ_BUSY, VQ_RANGE_FREE, VQ_IMG_SCAN, VQ_N };
static const char *const vq_names[VQ_N] = {"in_guest_code (表があふれた時だけ)", "uproc_stop (VEH の口)", "uproc_busy",
	"uproc_range_free", "MEM_IMAGE の表を作る"};
static volatile LONG64 perf_vq_n[VQ_N], perf_vq_tsc[VQ_N];

static SIZE_T vq(int site, HANDLE p, uint64_t va, MEMORY_BASIC_INFORMATION *m)
{
	uint64_t t0 = ydk_perf ? __rdtsc() : 0;
	SIZE_T r = VirtualQueryEx(p, (void *)(uintptr_t)va, m, sizeof *m);
	if (ydk_perf) {
		InterlockedIncrement64(&perf_vq_n[site]);
		InterlockedAdd64(&perf_vq_tsc[site], (LONG64)(__rdtsc() - t0));
	}
	return r;
}

/* [lo, hi) を MEM_IMAGE の表に足す (もう入っていれば何もしない) */
static void img_add(struct uproc *u, uint64_t lo, uint64_t hi)
{
	LONG n = u->nimg;
	for (LONG i = 0; i < n; i++)
		if (lo >= u->img_lo[i] && hi <= u->img_hi[i])
			return;
	if (n >= UPROC_MAX_IMG) {
		InterlockedExchange(&u->img_full, 1);
		return;
	}
	u->img_lo[n] = lo;
	u->img_hi[n] = hi;
	MemoryBarrier();
	InterlockedExchange(&u->nimg, n + 1);
}

/* 読み込まれた PE (実行ファイルか DLL) の範囲を、頭の SizeOfImage で足す */
static void img_add_pe(struct uproc *u, HANDLE p, uint64_t base)
{
	uint8_t h[0x40], nt[0x58];
	SIZE_T n = 0;
	if (!p || !ReadProcessMemory(p, (void *)(uintptr_t)base, h, sizeof h, &n) || n != sizeof h || h[0] != 'M' || h[1] != 'Z')
		return;
	uint32_t lfa;
	memcpy(&lfa, h + 0x3c, 4);
	if (lfa > 0x1000 || !ReadProcessMemory(p, (void *)(uintptr_t)(base + lfa), nt, sizeof nt, &n) || n != sizeof nt ||
	    memcmp(nt, "PE\0\0", 4))
		return;
	uint32_t size; /* IMAGE_OPTIONAL_HEADER64.SizeOfImage (署名 4 + ファイルの見出し 20 + 56) */
	memcpy(&size, nt + 0x50, 4);
	if (size)
		img_add(u, base, base + ((size + 0xfffull) & ~0xfffull));
}

/*
 * 番地の空間を歩いて、MEM_IMAGE の割り当て (AllocationBase ごと) を足す。ydkproc の準備ができた時 (ゲストのページを
 * 置く前) に 1 度だけ。デバッガーの口では知らせでも足すが、VEH の口にはそれが無い
 */
static void img_scan(struct uproc *u)
{
	uint64_t a = 0x10000, cur_lo = 0, cur_hi = 0, cur_base = 0;
	int nb = 0, bok = 1;
	MEMORY_BASIC_INFORMATION m;
	while (a < 0x800000000000ull && vq(VQ_IMG_SCAN, u->proc, a, &m) == sizeof m) {
		uint64_t b = (uint64_t)(uintptr_t)m.BaseAddress, e = b + m.RegionSize;
		if (m.State != MEM_FREE) {
			uint64_t blo = b & ~0xffffull, bhi = (e + 0xffffull) & ~0xffffull;
			if (nb && u->busy_hi[nb - 1] >= blo)
				u->busy_hi[nb - 1] = bhi > u->busy_hi[nb - 1] ? bhi : u->busy_hi[nb - 1];
			else if (nb < UPROC_MAX_BUSY) {
				u->busy_lo[nb] = blo;
				u->busy_hi[nb] = bhi;
				nb++;
			} else {
				bok = 0;
			}
		}
		if (m.Type == MEM_IMAGE && cur_hi && (uint64_t)(uintptr_t)m.AllocationBase == cur_base && b == cur_hi) {
			cur_hi = e;
		} else {
			if (cur_hi)
				img_add(u, cur_lo, cur_hi);
			cur_hi = 0;
			if (m.Type == MEM_IMAGE) {
				cur_base = (uint64_t)(uintptr_t)m.AllocationBase;
				cur_lo = b;
				cur_hi = e;
			}
		}
		if (e <= a)
			break;
		a = e;
	}
	if (cur_hi)
		img_add(u, cur_lo, cur_hi);
	u->nbusy = nb;
	u->busy_ok = bok;
}

/* [lo, hi) が初期の Windows 占有領域 (busy) に掛かるか */
static int busy_hit(const struct uproc *u, uint64_t lo, uint64_t hi)
{
	int a = 0, b = u->nbusy;
	while (a < b) {
		int m = (a + b) / 2;
		if (u->busy_hi[m] <= lo)
			a = m + 1;
		else
			b = m;
	}
	return a < u->nbusy && u->busy_lo[a] < hi;
}

/* [lo, hi) が初期の Windows 占有領域 (busy) の 1 区間に完全に含まれるか */
static int busy_contains(const struct uproc *u, uint64_t lo, uint64_t hi)
{
	int a = 0, b = u->nbusy;
	while (a < b) {
		int m = (a + b) / 2;
		if (u->busy_hi[m] <= lo)
			a = m + 1;
		else
			b = m;
	}
	return a < u->nbusy && u->busy_lo[a] <= lo && hi <= u->busy_hi[a];
}

static int vad_track_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_VAD_TRACK");
		v = e && *e == '1';
	}
	return v;
}

static uint32_t ulock_local_mode(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_ULOCK_LOCAL");
		v = e && *e ? atoi(e) : 0;
	}
	return v > 0 ? (uint32_t)v : 0u;
}

static volatile LONG64 perf_vad_new64, perf_vad_bignew, perf_vad_busy_hit, perf_warm_hit, perf_local_ulock;

/*
 * ゲストのコードか: ydkproc の実行ファイルや Windows の DLL (MEM_IMAGE) の中でなければゲスト (まだ置いていないページを
 * 実行しようとしたフォルトでは、その番地は空いている)。例外のたびに呼ぶので、VirtualQueryEx ではなく表で引く
 * (VirtualQueryEx は 1 回 約 1 µs、番地が大きなビューの中なら終わりまで歩いて ms の桁。exp/e11-bigview)
 */
static int in_guest_code(struct uproc *u, uint64_t rip)
{
	if (u->img_full) {
		MEMORY_BASIC_INFORMATION mbi;
		if (vq(VQ_GUEST_CODE, u->proc, rip, &mbi) == 0)
			return 1;
		return mbi.Type != MEM_IMAGE;
	}
	LONG n = u->nimg;
	MemoryBarrier();
	for (LONG i = 0; i < n; i++)
		if (rip >= u->img_lo[i] && rip < u->img_hi[i])
			return 0;
	return 1;
}

/*
 * YDK_RZ_COUNT=1 のデバッガーの口: 止めたスレッドの XSTATE のマスクを読み、VEH ならこの例外の記録が red zone に
 * 何バイト入ったかを E13 の式 (rzc_predict) で見込んで数える。名前も (YDK_PERF と同じ探し方で) 見出しに書く
 */
static void rz_debug_note(struct uproc *u, int t, uint64_t rip, uint64_t rsp, int cls)
{
	if (u->name_tried < 4 && (!u->name[0] || u->name[0] == '?')) {
		perf_scan_name(u, rsp);
		snprintf(u->rzc->name, sizeof u->rzc->name, "%s", u->name);
	}
	if (!u->rz_ctx) {
		DWORD len = 0;
		InitializeContext(NULL, CONTEXT_CONTROL | CONTEXT_XSTATE, NULL, &len);
		u->rz_ctxbuf = len ? malloc(len) : NULL;
		if (!u->rz_ctxbuf || !InitializeContext(u->rz_ctxbuf, CONTEXT_CONTROL | CONTEXT_XSTATE, &u->rz_ctx, &len)) {
			free(u->rz_ctxbuf);
			u->rz_ctxbuf = NULL;
			u->rz_ctx = NULL;
		} else {
			SetXStateFeaturesMask(u->rz_ctx, XSTATE_MASK_AVX);
		}
	}
	DWORD64 mask = 0;
	int ok = 0;
	if (u->rz_ctx) {
		u->rz_ctx->ContextFlags = CONTEXT_CONTROL | CONTEXT_XSTATE;
		ok = GetThreadContext(u->th[t], u->rz_ctx) && GetXStateFeaturesMask(u->rz_ctx, &mask);
	}
	if (!ok)
		InterlockedIncrement64(&u->rzc->n_noxs);
	static const int k[TC_N] = {[TC_SYS_INT3] = RZK_SYS_INT3, [TC_SIDT_INT3] = RZK_INT3, [TC_INT3] = RZK_INT3,
				    [TC_PF_R] = RZK_PF_R, [TC_PF_W] = RZK_PF_W, [TC_PF_X] = RZK_PF_X, [TC_GP] = RZK_OTHER,
				    [TC_UD] = RZK_UD, [TC_OTHER] = RZK_OTHER};
	rzc_note(u->rzc, rip, k[cls], ok ? rzc_predict(rsp, mask) : 0, mask);
}

/*
 * デバッガーの口の %gs の int3 (hostfs がトランポリンの置き場所が足りずに 0x65 を int3 にしたもの)。ydkproc の VEH の
 * gs_veh と同じく、gs_plan のトランポリンの本体と元の命令の次へ戻る jmp を、ydkproc が取った置き場 (sh->gs_arena) に
 * 書き、その番地を返す。サイトと元のバイトで覚えて使い回す。トランポリンにできない形 (mov %gs:N(%rsp) など) と sidt は
 * 0 (カーネルが真似る)。カーネルの真似 (user_ydk.c) は mov と cmp だけで xmm を持たず、共有キャッシュの無い単体の
 * libdispatch の movaps %gs:0xa0,%xmm0 などは SIGTRAP になっていた。環境変数 YDK_GS_DBG=0 で使わない
 */
/*
 * YDK_PERF: デバッガーの口の int3 の場所ごとの数 (打つ時の引っかかりの内訳。decisions-2026-12-04.md)。kind 0 はカーネルへ
 * 渡した (%gs の真似か SIGTRAP)、1 は gs_dbg_stub で向け直した (SetThreadContext の時間も)。場所、プロセスの名前、命令の
 * 頭のバイト。終わりに回数の多い順に出す
 */
#define INT3_SITES 16384
static struct int3_site {
	uint64_t site, n, tsc;
	uint8_t kind, bytes[10];
	char name[24];
} int3_sites[INT3_SITES];
static SRWLOCK int3_lock = SRWLOCK_INIT;
static volatile LONG64 int3_gsd_n, int3_gsd_tsc, int3_kern_n, int3_full;

static void int3_site_note(struct uproc *u, uint64_t site, int kind, uint64_t tsc)
{
	InterlockedIncrement64(kind ? &int3_gsd_n : &int3_kern_n);
	if (kind)
		InterlockedAdd64(&int3_gsd_tsc, (LONG64)tsc);
	uint32_t h = (uint32_t)(((site ^ ((uint64_t)kind << 63)) * 0x9e3779b97f4a7c15ull) >> 50) & (INT3_SITES - 1);
	AcquireSRWLockExclusive(&int3_lock);
	for (uint32_t k = 0; k < INT3_SITES; k++) {
		struct int3_site *s = &int3_sites[(h + k) & (INT3_SITES - 1)];
		if (s->n && (s->site != site || s->kind != kind))
			continue;
		if (!s->n) {
			s->site = site;
			s->kind = (uint8_t)kind;
			SIZE_T got = 0;
			ReadProcessMemory(u->proc, (void *)(uintptr_t)site, s->bytes, sizeof s->bytes, &got);
			snprintf(s->name, sizeof s->name, "%s", u->name[0] ? u->name : "?");
		}
		s->n++;
		s->tsc += tsc;
		ReleaseSRWLockExclusive(&int3_lock);
		return;
	}
	ReleaseSRWLockExclusive(&int3_lock);
	InterlockedIncrement64(&int3_full);
}

static int cmp_int3_site(const void *a, const void *b)
{
	const struct int3_site *x = a, *y = b;
	return x->n < y->n ? 1 : x->n > y->n ? -1 : 0;
}

static void int3_site_dump(double tpu)
{
	if (!int3_kern_n && !int3_gsd_n)
		return;
	eprintf("ydkd-xnu: perf: int3 の場所: カーネルへ %lld 回、gs_dbg_stub で向け直した %lld 回 (SetThreadContext 平均 %.1f µs)、表あふれ %lld\n",
		(long long)int3_kern_n, (long long)int3_gsd_n, int3_gsd_n ? (double)int3_gsd_tsc / tpu / (double)int3_gsd_n : 0.0,
		(long long)int3_full);
	struct int3_site *c = malloc(sizeof int3_sites);
	if (!c)
		return;
	memcpy(c, int3_sites, sizeof int3_sites);
	qsort(c, INT3_SITES, sizeof *c, cmp_int3_site);
	for (int i = 0; i < 30 && c[i].n; i++)
		eprintf("ydkd-xnu: perf:   %6llu 回 %s %-22s %#llx  %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x%s\n",
			(unsigned long long)c[i].n, c[i].kind ? "向け直し" : "カーネル", c[i].name, (unsigned long long)c[i].site, c[i].bytes[0],
			c[i].bytes[1], c[i].bytes[2], c[i].bytes[3], c[i].bytes[4], c[i].bytes[5], c[i].bytes[6], c[i].bytes[7], c[i].bytes[8],
			c[i].bytes[9], c[i].kind ? "" : "");
	free(c);
}

/*
 * 止めたスレッドのレジスタを書く。環境変数 YDK_STC_BOOST=1 なら、書く間だけ相手のスレッドの優先度を一番上げる (試し)。
 * 別のプロセスのスレッドへの SetThreadContext は、相手のスレッド自身が APC で書くので、相手に CPU が回るまで待つ。この PC では
 * 1 回 0.3〜50 ms (logd の gs_dbg_stub の向け直しで、ページを開く 12 秒のうち 11.8 秒)。ESET を止めても変わらなかったので、
 * 相手が走る順番を待つのが長いのかを見る
 */
static BOOL set_ctx(HANDLE th, const CONTEXT *c)
{
	static int boost = -1;
	if (boost < 0) {
		const char *e = getenv("YDK_STC_BOOST");
		boost = e && *e == '1';
	}
	if (!boost)
		return SetThreadContext(th, c);
	int old = GetThreadPriority(th);
	SetThreadPriority(th, THREAD_PRIORITY_TIME_CRITICAL);
	BOOL ok = SetThreadContext(th, c);
	if (old != THREAD_PRIORITY_ERROR_RETURN)
		SetThreadPriority(th, old);
	return ok;
}
#define GSD_N 16384
#define GSD_STUB 80
static uint64_t gs_dbg_stub(struct uproc *u, uint64_t site, int dr)
{
	static int off = -1;
	if (off < 0) {
		const char *e = getenv("YDK_GS_DBG");
		off = e && *e == '0';
	}
	if (off || !u->sh->gs_arena)
		return 0;
	uint8_t p[16] = {0};
	SIZE_T n = 0;
	if (!ReadProcessMemory(u->proc, (void *)(uintptr_t)site, p, 15, &n) || n < 15) {
		n = 0; /* ページの終わり: 読めるだけ */
		while (n < 15) {
			SIZE_T g = 0;
			if (!ReadProcessMemory(u->proc, (void *)(uintptr_t)(site + n), p + n, 1, &g) || g != 1)
				break;
			n++;
		}
	}
	if (dr) {
		/* debug register で止めた元のままの %gs の命令 (書き換えないファイル) */
		if (n < 3 || p[0] != 0x65)
			return 0;
	} else {
		if (n < 3 || p[0] != 0xcc || p[1] == 0x90)
			return 0;
		p[0] = 0x65;
		if (p[1] == 0x01 && (p[2] >> 6) != 3 && ((p[2] >> 3) & 7) == 1)
			return 0; /* sidt の 0F を int3 にしたもの */
	}
	if (!u->gsd && !(u->gsd = calloc(GSD_N, sizeof *u->gsd)))
		return 0;
	uint32_t h = (uint32_t)((site * 0x9e3779b97f4a7c15ull) >> 50) & (GSD_N - 1);
	struct gsd_ent *slot = NULL;
	for (uint32_t k = 0; k < GSD_N; k++) {
		struct gsd_ent *en = &u->gsd[(h + k) & (GSD_N - 1)];
		if (en->site == site && !memcmp(en->insn, p, 16))
			return en->stub;
		if (en->site == 0 || en->site == site) {
			slot = en;
			break;
		}
	}
	int fl = 0;
	int len = x86_insn_decode(p, n, &fl);
	if (!slot || len < 3 || !gs_tsd_shaped(p, len))
		return 0;
	uint8_t t[GSD_STUB];
	int tn = 0;
	int kind = gs_plan(p, len, t, &tn);
	if ((kind != GS_COMPACT && kind != GS_GENERIC) || tn <= 0 || tn > GS_TRAMP_MAX)
		return 0;
	static const uint8_t jmp_abs[] = {0xff, 0x25, 0x00, 0x00, 0x00, 0x00}; /* jmp *0(%rip); 戻る番地 */
	memcpy(t + tn, jmp_abs, sizeof jmp_abs);
	uint64_t ret = site + (uint64_t)len;
	memcpy(t + tn + sizeof jmp_abs, &ret, 8);
	SIZE_T sz = (SIZE_T)tn + sizeof jmp_abs + 8, w = 0;
	if (u->gsd_used + GSD_STUB > u->sh->gs_arena_size)
		return 0;
	uint64_t stub = u->sh->gs_arena + u->gsd_used;
	/* 置き場は番地だけ取ってある (src/ydkproc/main.c の gsv_init)。コミット済みの所に重ねてもよい */
	if (!VirtualAllocEx(u->proc, (void *)(uintptr_t)stub, GSD_STUB, MEM_COMMIT, PAGE_EXECUTE_READWRITE))
		return 0;
	if (!WriteProcessMemory(u->proc, (void *)(uintptr_t)stub, t, sz, &w) || w != sz)
		return 0;
	FlushInstructionCache(u->proc, (void *)(uintptr_t)stub, sz);
	u->gsd_used += GSD_STUB;
	slot->site = site;
	slot->stub = stub;
	memcpy(slot->insn, p, 16);
	return stub;
}

/*
 * 書き換えずに debug register で受ける %gs の命令 (todo の fairplay)。FairPlay の CoreFP は自分の __text を読んで確かめ、
 * こちらの書き換え (%gs の命令をトランポリンへの jmp に) を見つけると初期化を断る (-42408)。そうしたファイル (hostfs.c の
 * tab_dr_file) は書き換えず、page_patch が物理ページ (pa) とページの中の位置をここに知らせる (uproc_dr_page_note)。
 * そのページが実行できる形で process に写されたら (uproc_map)、番地を process の Dr0〜Dr3 に置いて全部のスレッドに当てる
 * (dr_arm。後から来るスレッドは入口の park で)。当たったら (#DB、Dr6 の B0〜B3)、gs_dbg_stub と同じトランポリンで真似て
 * 命令の次へ戻す (dbg_exception)。コードのバイトは元のままなので、自己検査は通る
 */
#define DRP_N 64
static struct {
	uint64_t pa;
	uint16_t off[4];
	uint8_t n;
} drp[DRP_N];
static SRWLOCK drp_lock = SRWLOCK_INIT;
static volatile LONG drp_any;

void uproc_dr_page_note(uint64_t pa, const uint16_t *off, int n)
{
	AcquireSRWLockExclusive(&drp_lock);
	int slot = -1, empty = -1;
	for (int i = 0; i < DRP_N && slot < 0; i++) {
		if (drp[i].n && drp[i].pa == pa)
			slot = i;
		else if (!drp[i].n && empty < 0)
			empty = i;
	}
	if (slot < 0)
		slot = empty >= 0 ? empty : (int)((pa >> 12) % DRP_N);
	drp[slot].pa = pa;
	drp[slot].n = (uint8_t)(n > 4 ? 4 : n);
	for (int k = 0; k < drp[slot].n; k++)
		drp[slot].off[k] = off[k];
	ReleaseSRWLockExclusive(&drp_lock);
	InterlockedExchange(&drp_any, 1);
	static volatile LONG logged;
	if (InterlockedIncrement(&logged) <= 20)
		eprintf("ydkd-xnu: debug register で受けるページ: 物理 %#llx、%d か所\n", (unsigned long long)pa, n);
}

/* スレッド t に今の Dr0〜Dr3 を当てる (止めて、置いて、続ける) */
static void dr_apply(struct uproc *u, int t)
{
	HANDLE th = u->th[t];
	if (!th)
		return;
	if (SuspendThread(th) == (DWORD)-1)
		return;
	CONTEXT c = {.ContextFlags = CONTEXT_DEBUG_REGISTERS};
	if (GetThreadContext(th, &c)) {
		LONG n = u->ndr;
		DWORD64 *dr[4] = {&c.Dr0, &c.Dr1, &c.Dr2, &c.Dr3};
		DWORD64 dr7 = 0;
		for (int k = 0; k < 4; k++) {
			*dr[k] = k < n ? u->drs[k] : 0;
			if (k < n)
				dr7 |= 1ull << (2 * k); /* Lk。RW と LEN は 00 (実行) */
		}
		c.Dr7 = dr7;
		SetThreadContext(th, &c);
	}
	ResumeThread(th);
}

/* va から size の写しが pa の物理ページを含むなら、そこの %gs の命令を process の debug register に置く */
static void dr_check_map(struct uproc *u, uint64_t va, uint64_t pa, uint64_t size)
{
	uint64_t add[4];
	int na = 0;
	AcquireSRWLockShared(&drp_lock);
	for (int i = 0; i < DRP_N; i++) {
		if (!drp[i].n || drp[i].pa < pa || drp[i].pa >= pa + size)
			continue;
		for (int k = 0; k < drp[i].n && na < 4; k++) {
			/* 物理ページはほかの中身に使い回されるので、今もそこが %gs の頭かを確かめる */
			if (*(volatile uint8_t *)(uintptr_t)(YDK_PHYSMAP_BASE + drp[i].pa + drp[i].off[k]) == 0x65)
				add[na++] = va + (drp[i].pa - pa) + drp[i].off[k];
		}
	}
	ReleaseSRWLockShared(&drp_lock);
	int changed = 0;
	for (int k = 0; k < na; k++) {
		int have = 0;
		for (LONG j = 0; j < u->ndr; j++)
			if (u->drs[j] == add[k])
				have = 1;
		if (have)
			continue;
		if (u->ndr >= 4) {
			eprintf("ydkd-xnu: debug register が足りない: ydkproc %d の %#llx を置けない\n", (int)(u - up),
				(unsigned long long)add[k]);
			continue;
		}
		u->drs[u->ndr] = add[k];
		InterlockedIncrement(&u->ndr);
		changed = 1;
		eprintf("ydkd-xnu: debug register を置いた: ydkproc %d (%s) の %#llx (Dr%ld)\n", (int)(u - up),
			u->name[0] ? u->name : "?", (unsigned long long)add[k], (long)u->ndr - 1);
	}
	if (changed)
		for (int t = 1; t < YDK_USLOTS; t++)
			dr_apply(u, t);
}
/*
 * 調べるため (YDK_TRACE_RIP=16 進の番地,...): その番地の例外の後、同じプロセスの次の例外を 16 個まで play.log に出す
 * (rip、rsp、番地、rsp の下のページがホストで置かれているか)。VEH の口が決まった所 (730 回目の例外の後) で止まる件を、
 * デバッガーの口で同じ所の後に何が起きるかから見る (perf-3.md の 5)。出す回数は全部で 8 回まで
 */
static uint64_t trace_rips[4], trace_addrs[4]; /* 「rip@番地」なら番地も合うものだけ (0 は問わない) */
static int trace_nrips = -1;
static volatile LONG trace_budget = 8;

static const char *mem_state(struct uproc *u, uint64_t a, char *buf, size_t n)
{
	MEMORY_BASIC_INFORMATION mi;
	if (!VirtualQueryEx(u->proc, (void *)(uintptr_t)a, &mi, sizeof mi)) {
		snprintf(buf, n, "?");
		return buf;
	}
	snprintf(buf, n, "%s/%s/%#lx", mi.State == MEM_COMMIT ? "commit" : mi.State == MEM_RESERVE ? "reserve" : "free",
		 mi.Type == MEM_MAPPED ? "mapped" : mi.Type == MEM_PRIVATE ? "private" : mi.Type == MEM_IMAGE ? "image" : "-",
		 (unsigned long)mi.Protect);
	return buf;
}

static void dbg_trace(struct uproc *u, int t, EXCEPTION_RECORD *er, const CONTEXT *c)
{
	if (trace_nrips < 0) {
		int n = 0;
		const char *e = getenv("YDK_TRACE_RIP");
		while (e && *e && n < 4) {
			char *end;
			uint64_t v = strtoull(e, &end, 16), a = 0;
			if (end == e)
				break;
			if (*end == '@')
				a = strtoull(end + 1, &end, 16);
			trace_addrs[n] = a;
			trace_rips[n++] = v;
			e = *end == ',' ? end + 1 : end;
		}
		trace_nrips = n;
	}
	uint64_t at = (uint64_t)(uintptr_t)er->ExceptionAddress;
	uint64_t ea = er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0;
	u->nexc_all++;
	u->nexc_slot[t]++;
	int hit = 0;
	for (int i = 0; i < trace_nrips; i++)
		hit |= trace_rips[i] == at && (!trace_addrs[i] || trace_addrs[i] == ea);
	if (hit && u->trace_left <= 0 && InterlockedDecrement(&trace_budget) >= 0) {
		u->trace_left = 16;
		eprintf("ydkd-xnu: trace: ydkproc %d (%s) 枠 %d の %#llx で始める (プロセスの例外 %u 回目、枠の %u 回目)\n",
			(int)(u - up), u->name[0] ? u->name : "?", t, (unsigned long long)at, u->nexc_all, u->nexc_slot[t]);
	}
	if (u->trace_left <= 0)
		return;
	u->trace_left--;
	uint64_t addr = er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0;
	char s1[64], s2[64], s3[64];
	eprintf("ydkd-xnu: trace:   枠 %d #%u code %#lx kind %llu rip %#llx rsp %#llx addr %#llx | rsp-0x800 %s rsp %s addr %s\n", t,
		u->nexc_slot[t], (unsigned long)er->ExceptionCode,
		er->NumberParameters >= 1 ? (unsigned long long)er->ExceptionInformation[0] : 0ull, (unsigned long long)at,
		(unsigned long long)c->Rsp, (unsigned long long)addr, mem_state(u, c->Rsp - 0x800, s1, sizeof s1),
		mem_state(u, c->Rsp, s2, sizeof s2), addr ? mem_state(u, addr, s3, sizeof s3) : "-");
}

/*
 * レジスタを後で取るか (既定。環境変数 YDK_LAZY_REGS=0 で切る。host.h の YDK_UEV_LAZY、perf-3.md の 10): ページフォルトなら、カーネルが
 * 使うのは rip、番地、誤りの印だけで、どれも例外の記録にある。ほかのレジスタは、カーネルが要る時に ugetregs で取る。
 * rsp が要るもの (red zone の数え、YDK_TRACE_RIP、YDK_PERF の名前探し) の間は取る
 */
static int lazy_ok(struct uproc *u, const EXCEPTION_RECORD *er)
{
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("YDK_LAZY_REGS"); /* 既定で入れる (g9w で確かめた)。0 で切る */
		on = !(e && *e == '0') && !getenv("YDK_TRACE_RIP");
	}
	return on && er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2 &&
	       er->ExceptionInformation[1] != UINT64_MAX && !u->rzc &&
	       !(ydk_perf && u->name_tried < 4 && (!u->name[0] || u->name[0] == '?'));
}

/*
 * デバッガーの口で、例外を「こちらのものでない」として Windows に返す時に 1 行残す (200 行まで)。返された例外は Windows が
 * 利用者のスタックに記録を積んで配ろうとし、ゲストのスレッドでは rsp の下が Windows から見て書けないので、ydkproc ごと
 * 0xc0000005 で消える (「カーネルの頼みなしに終わった」→ 全体を止める。2026-12-04 の 021324 と 152523)。どの訳で返したかが
 * 記録に無かったので足した。通るのは返す時だけ (ふだんのトラップの道は変わらない)。Windows が自分で使う知らせ
 * (スレッドの名前 0x406d1388、デバッグの文字 0x40010006 / 0x4001000a) は出さない
 */
static DWORD dbg_unhandled(struct uproc *u, const DEBUG_EVENT *ev, int t, const char *why)
{
	static volatile LONG lines;
	const EXCEPTION_RECORD *er = &ev->u.Exception.ExceptionRecord;
	DWORD code = er->ExceptionCode;
	if (!trap_debug || code == 0x406d1388 || code == 0x40010006 || code == 0x4001000a || InterlockedIncrement(&lines) > 200)
		return DBG_EXCEPTION_NOT_HANDLED;
	const struct ydk_uslot *s = t > 0 && t < YDK_USLOTS && u->sh ? &u->sh->slot[t] : NULL;
	eprintf("ydkd-xnu: 例外を Windows に返す (%s): ydkproc %d (%s) スレッド %lu 枠 %d 状態 %d、例外 %#lx (%s) 番地 %#llx、"
		"種類 %#llx 触った番地 %#llx、枠の rip %#llx rsp %#llx、スレッドの数の上端 %ld\n", why, (int)(u - up),
		u->name[0] ? u->name : "?", (unsigned long)ev->dwThreadId, t, s ? (int)s->state : -1, (unsigned long)code,
		ev->u.Exception.dwFirstChance ? "初めて" : "2 回目", (unsigned long long)(uintptr_t)er->ExceptionAddress,
		(unsigned long long)(er->NumberParameters >= 1 ? er->ExceptionInformation[0] : 0),
		(unsigned long long)(er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0),
		(unsigned long long)(s ? s->regs.rip : 0), (unsigned long long)(s ? s->regs.gpr[4] : 0), (long)u->slot_hi);
	return DBG_EXCEPTION_NOT_HANDLED;
}

static int dbg_site_hit(struct uproc *u, uint64_t at);

/* ゲストのトラップの知らせ: 止めて続け、枠に書いて渡す。扱わない例外は DBG_EXCEPTION_NOT_HANDLED */
static DWORD dbg_exception(struct uproc *u, DEBUG_EVENT *ev)
{
	EXCEPTION_RECORD *er = &ev->u.Exception.ExceptionRecord;
	if (er->ExceptionCode == EXCEPTION_BREAKPOINT && u->loader_bp) {
		u->loader_bp = 0; /* ntdll の最初のブレークポイント */
		return DBG_CONTINUE;
	}
	int t = dbg_slot_of(u, ev->dwThreadId);
	if (!t && trap_debug && ev->u.Exception.dwFirstChance && er->ExceptionCode != EXCEPTION_BREAKPOINT) {
		/*
		 * 終わらせたスレッドの、途中だったフォルトの知らせ: uproc_thread_exit が TerminateThread して枠を片付けた後に届く。
		 * 前は「どの枠か分からない」として Windows に返し、Windows が利用者のスタックに記録を積めずに ydkproc ごと
		 * 0xc0000005 で消して、全体が止まった (20261204-182622: cfprefsd のスレッド 2 本、_os_log_impl_flatten_and_send の
		 * スタックの読み)。スレッドは終わる途中なので、知らせは飲む (続けさせると、利用者のコードへ戻る前に終わる)
		 */
		LONG dn = u->dead_n;
		for (LONG i = 0; i < YDK_USLOTS && i < dn; i++) {
			if (u->dead_tid[i] != ev->dwThreadId)
				continue;
			u->dead_tid[i] = 0; /* 1 回きり */
			static volatile LONG dead_logged;
			LONG n = InterlockedIncrement(&dead_logged);
			if (n <= 50)
				eprintf("ydkd-xnu: 終わらせたスレッドの、途中だったフォルトの知らせを飲んだ (%ld 回目): ydkproc %d (%s) スレッド %lu、"
					"例外 %#lx 番地 %#llx\n", (long)n, (int)(u - up), u->name[0] ? u->name : "?", (unsigned long)ev->dwThreadId,
					(unsigned long)er->ExceptionCode, (unsigned long long)(uintptr_t)er->ExceptionAddress);
			return DBG_CONTINUE;
		}
	}
	if (!t || !ev->u.Exception.dwFirstChance)
		return dbg_unhandled(u, ev, t, !t ? "どの枠のスレッドか分からない" : "2 回目の知らせ");
	if (er->ExceptionCode == EXCEPTION_BREAKPOINT && (uint64_t)(uintptr_t)er->ExceptionAddress == u->sh->park_rip) {
		/* 新しいスレッドが入口で止まった: 止めて、urun がゲストのレジスタで再開する */
		SuspendThread(u->th[t]);
		InterlockedExchange(&u->dsusp[t], 1);
		if (u->ndr)
			dr_apply(u, t); /* 書き換えずに受ける %gs の命令の debug register (todo の fairplay) */
		ContinueDebugEvent(ev->dwProcessId, ev->dwThreadId, DBG_CONTINUE);
		SetEvent(u->park_ev);
		return DBG_DONE_ALREADY;
	}
	struct ydk_uslot *s = &u->sh->slot[t];
	if (trap_debug && s->state == US_STOPPED && er->ExceptionCode != EXCEPTION_BREAKPOINT &&
	    (uint64_t)(uintptr_t)er->ExceptionAddress == s->regs.rip) {
		/*
		 * 止める前に起きたフォルトの知らせが、止めた後に届いた: dbg_serve_stop は SuspendThread の後に届いている知らせを
		 * 先に渡すが、スレッドがちょうど例外を起こしている最中 (Windows が知らせを積む前) だと、知らせは枠を US_STOPPED に
		 * した後に来る。前はこれを Windows に返し、Windows が利用者のスタックに記録を積めずに ydkproc ごと 0xc0000005 で
		 * 消して、全体が止まった (20261204-182021: cfprefsd の枠 52 と 119、状態 4、例外の番地 = 止めた rip)。
		 * スレッドは止めた命令 (= フォルトした命令) で SuspendThread のままなので、知らせは飲む。次の urun が再開した時に、
		 * まだ要るならその命令がもう一度フォルトして、ふつうのトラップとして届く (カーネルが rip を変えたなら要らない)。
		 * フォルトは命令の頭に戻るので飲んでよい。ブレークポイント (int3) は命令の後ろに進んでいるので飲まない
		 */
		static volatile LONG stale_logged;
		LONG n = InterlockedIncrement(&stale_logged);
		if (n <= 50)
			eprintf("ydkd-xnu: 止めた後に届いたフォルトの知らせを飲んだ (%ld 回目): ydkproc %d (%s) 枠 %d、例外 %#lx 番地 %#llx、"
				"触った番地 %#llx\n", (long)n, (int)(u - up), u->name[0] ? u->name : "?", t, (unsigned long)er->ExceptionCode,
				(unsigned long long)s->regs.rip,
				(unsigned long long)(er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0));
		return DBG_CONTINUE;
	}
	if (er->ExceptionCode == EXCEPTION_SINGLE_STEP && u->ndr) {
		/*
		 * debug register (Dr0〜Dr3) に当たったか (TF の 1 命令ずつと同じ例外。Dr6 の B0〜B3 で見分ける)。当たったら、元のままの
		 * %gs の命令をトランポリンで真似て命令の次へ戻す (dr_check_map。todo の fairplay)
		 */
		CONTEXT dc = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_DEBUG_REGISTERS};
		if (GetThreadContext(u->th[t], &dc) && (dc.Dr6 & 0xf)) {
			uint64_t hat = (uint64_t)(uintptr_t)er->ExceptionAddress;
			uint64_t stub = 0;
			for (LONG k = 0; k < u->ndr && k < 4; k++)
				if (((dc.Dr6 >> k) & 1) && u->drs[k] == hat)
					stub = gs_dbg_stub(u, hat, 1);
			dc.Dr6 = 0;
			static volatile LONG dr_logged;
			if (stub) {
				dc.Rip = stub;
				if (InterlockedIncrement(&dr_logged) <= 20)
					eprintf("ydkd-xnu: debug register で %%gs の命令を受けた: ydkproc %d (%s) %#llx\n", (int)(u - up),
						u->name[0] ? u->name : "?", (unsigned long long)hat);
			} else {
				/* 真似られない: その命令を 1 回だけそのまま走らせる (RF)。Windows の TEB を指すので危ない。記録に残す */
				dc.EFlags |= 0x10000;
				eprintf("ydkd-xnu: debug register の %%gs の命令を真似られない: ydkproc %d %#llx (そのまま走らせる)\n", (int)(u - up),
					(unsigned long long)hat);
			}
			if (SetThreadContext(u->th[t], &dc))
				return DBG_CONTINUE;
			return dbg_unhandled(u, ev, t, "debug register の後を続けられない");
		}
	}
	/* 低い番地の置き場のトランポリン (gsabs.h) も同じ扱い */
	if (er->ExceptionCode == EXCEPTION_SINGLE_STEP && s->state == US_USER &&
	    ((u->sh->gs_arena &&
	      (uint64_t)(uintptr_t)er->ExceptionAddress - (u->sh->gs_arena - u->sh->gs_arena_size) < 2 * u->sh->gs_arena_size) ||
	     (u->gsabs_ok && (uint64_t)(uintptr_t)er->ExceptionAddress - GSABS_TRAMP < (uint64_t)GSABS_SLOT * GSABS_MAX))) {
		/*
		 * デバッガーの 1 命令ずつ (trap flag) が %gs の命令のトランポリン (ydkproc の置き場。前半は VEH の道、後半は
		 * gs_dbg_stub) の中に入った: ゲストから見えない所なので知らせず、TF を立て直して進める。元の命令の次へ戻る jmp の
		 * 後、ゲストのコードで止まった所を T_DEBUG として知らせる (下の switch)。ゲストからは %gs の命令 1 つを 1 歩で進めたのと同じ
		 */
		CONTEXT cc = {.ContextFlags = CONTEXT_CONTROL};
		if (GetThreadContext(u->th[t], &cc)) {
			cc.EFlags |= 0x100; /* TF */
			if (SetThreadContext(u->th[t], &cc))
				return DBG_CONTINUE;
		}
		return dbg_unhandled(u, ev, t, "トランポリンの中の 1 命令ずつを続けられない");
	}
	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && u->sh->ulock_probe_lo &&
	    (uint64_t)(uintptr_t)er->ExceptionAddress >= u->sh->ulock_probe_lo &&
	    (uint64_t)(uintptr_t)er->ExceptionAddress < u->sh->ulock_probe_hi) {
		/* YDK_ULOCK_LOCAL: ulock アドレスの安全な読み取りで AV したら失敗ラベルへ飛ばして XNU へ戻す */
		CONTEXT pc = {.ContextFlags = CONTEXT_CONTROL};
		if (GetThreadContext(u->th[t], &pc)) {
			pc.Rip = u->sh->ulock_probe_fail;
			if (SetThreadContext(u->th[t], &pc))
				return DBG_CONTINUE;
		}
	}
	if (s->state != US_USER)
		return dbg_unhandled(u, ev, t, "枠がユーザーの状態でない"); /* ホストのコード (guest_entry) の中 */
	if (er->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION && u->gsb[t] && getenv("YDK_TSD_LOG")) {
		/* 調べるため: TEB (今の %gs の中身) と、ゲストのメモリの TSD の、違う欄 */
		uint64_t a[64], b[64];
		SIZE_T n1 = 0, n2 = 0;
		ReadProcessMemory(u->proc, (void *)(uintptr_t)u->teb[t], a, sizeof a, &n1);
		ReadProcessMemory(u->proc, (void *)(uintptr_t)u->gsb[t], b, sizeof b, &n2);
		for (int i = 0; i < 64; i++)
			if (a[i] != b[i])
				eprintf("ydkd-xnu: TSD[%d] TEB %#llx guest %#llx\n", i, (unsigned long long)a[i],
					(unsigned long long)b[i]);
	}
	uint64_t d0 = ydk_perf ? __rdtsc() : 0;
	CONTEXT c = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
	int lazy = lazy_ok(u, er);
	if (lazy)
		c.Rip = (DWORD64)(uintptr_t)er->ExceptionAddress; /* ほかのレジスタは 0 のまま (カーネルは読まない) */
	if (!lazy && !GetThreadContext(u->th[t], &c))
		return dbg_unhandled(u, ev, t, "レジスタが読めない");
	if (!in_guest_code(u, (uint64_t)(uintptr_t)er->ExceptionAddress))
		return dbg_unhandled(u, ev, t, "ホストのコードの中");
	uint64_t d1 = ydk_perf ? __rdtsc() : 0;
	{
		/*
		 * 試し (YDK_DBG_DELAY_US=µs): ページフォルトの口の処理をその時間だけ延ばす。レジスタを後で取る形 (1 回 約 25 µs
		 * 減る) が目に見える速さに効くかを、先に逆向きに確かめる (延ばしても変わらないなら、減らしても変わらない)
		 */
		static double delay_tsc = -1;
		if (delay_tsc < 0) {
			const char *e = getenv("YDK_DBG_DELAY_US");
			delay_tsc = e ? atof(e) * tsc_per_us() : 0;
		}
		if (delay_tsc > 0 && er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->ExceptionInformation[1] != UINT64_MAX) {
			uint64_t s0 = __rdtsc();
			while ((double)(__rdtsc() - s0) < delay_tsc)
				__builtin_ia32_pause();
		}
	}
	if (!lazy)
		dbg_trace(u, t, er, &c);
	tsd_sync(u, t); /* カーネルがメモリの TSD を見る前に、%gs で書いたものを運ぶ */
	tsd_poison_check(u, t, (uint64_t)(uintptr_t)er->ExceptionAddress);
	if (ydk_perf) {
		InterlockedIncrement64(&perf_dx_n);
		InterlockedAdd64(&perf_dx_ctx, (LONG64)(d1 - d0));
		InterlockedAdd64(&perf_dx_tsd, (LONG64)(__rdtsc() - d1));
	}
	struct ydk_uregs r = {0};
	const DWORD64 *g = &c.Rax;
	for (int i = 0; i < 16; i++)
		r.gpr[i] = g[i];
	r.rflags = c.EFlags;
	/* 止めた所の本当のレジスタ (再開で SetThreadContext を省けるかを見るため) */
	struct ydk_uregs real = r;
	real.rip = c.Rip;
	uint64_t at = (uint64_t)(uintptr_t)er->ExceptionAddress;
	uint32_t kind = YDK_UEV_EXCEPTION, code = 0;
	uint64_t addr = 0, err = 0;
	int cls = TC_OTHER;
	switch (er->ExceptionCode) {
	case EXCEPTION_BREAKPOINT: {
		if (dbg_site_hit(u, at)) {
			/* デバッガーのブレークポイント (パッチ 0036 の udbg_site): 書き換えた syscall や %gs の命令と見なさない */
			static volatile LONG bp_logged;
			if (InterlockedIncrement(&bp_logged) <= 40)
				eprintf("ydkd-xnu: デバッガーのブレークポイント: ydkproc %d (%s) 番地 %#llx\n", (int)(u - up), u->name[0] ? u->name : "?", (unsigned long long)at);
			cls = TC_INT3;
			code = 3;
			r.rip = at + 1;
			break;
		}
		uint8_t b[3] = {0, 0, 0};
		SIZE_T n = 0;
		ReadProcessMemory(u->proc, er->ExceptionAddress, b, 3, &n);
		if (n < 2)
			ReadProcessMemory(u->proc, er->ExceptionAddress, b, 2, &n); /* ページの終わり */
		cls = TC_INT3;
		if (n >= 2 && b[0] == 0xcc && b[1] != 0x90) {
			uint64_t st = gs_dbg_stub(u, at, 0);
			if (st) {
				/* %gs の命令: ydkproc の中のトランポリンへ向けて、そのまま続ける (カーネルへ渡さない) */
				c.Rip = st;
				uint64_t s0 = ydk_perf ? __rdtsc() : 0;
				BOOL okc = set_ctx(u->th[t], &c);
				if (ydk_perf)
					int3_site_note(u, at, 1, __rdtsc() - s0);
				if (okc)
					return DBG_CONTINUE;
			}
			if (ydk_perf)
				int3_site_note(u, at, 0, 0); /* カーネルへ渡す (真似か SIGTRAP) */
		}
		if (n >= 2 && b[0] == 0xcc && b[1] != 0x90) {
			InterlockedIncrement64(&n_int3);
			if (n == 3 && b[1] == 0x01 && (b[2] >> 6) != 3 && ((b[2] >> 3) & 7) == 1) {
				InterlockedIncrement64(&n_sidt_int3); /* hostfs が int3 にした sidt (0F の所) */
				cls = TC_SIDT_INT3;
			}
		}
		if (n >= 2 && b[0] == 0xcc && b[1] == 0x90) {
			cls = TC_SYS_INT3;
			/* 書き換えた syscall (int3; nop)。syscall 命令がすること: rcx に次の命令、r11 に rflags */
			kind = YDK_UEV_SYSCALL;
			r.rip = at + 2;
			r.gpr[1] = r.rip;
			r.gpr[11] = c.EFlags;
		} else {
			code = 3; /* T_INT3: 次の命令の番地で */
			r.rip = at + 1;
		}
		break;
	}
	case EXCEPTION_ACCESS_VIOLATION: {
		uint64_t k = er->ExceptionInformation[0], a = er->ExceptionInformation[1];
		r.rip = c.Rip;
		if (a == UINT64_MAX) {
			code = 13; /* T_GENERAL_PROTECTION */
			cls = TC_GP;
		} else {
			kind = YDK_UEV_FAULT;
			addr = a;
			err = 0x4 | (k == 1 ? 0x2 : 0) | (k == 8 ? 0x10 : 0); /* T_PF_USER、WRITE、EXECUTE */
			cls = k == 1 ? TC_PF_W : k == 8 ? TC_PF_X : TC_PF_R;
		}
		break;
	}
	case EXCEPTION_ILLEGAL_INSTRUCTION:
		code = 6;
		r.rip = c.Rip;
		cls = TC_UD;
		break;
	case EXCEPTION_SINGLE_STEP:
		/*
		 * ゲストのデバッガー (Xcode の debugserver) が thread_set_state で立てた trap flag (TF) の #DB。Windows の番地は
		 * 次の命令 (x86 の #DB の trap と同じ)。XNU の user_trap が T_DEBUG を EXC_BREAKPOINT / EXC_I386_SGL にして
		 * debugserver に届ける。前は「知らない種類の例外」で Windows に返して、ydkproc ごとゲスト全体が止まった
		 * (20261205-191326: Xcode で組んだアプリをデバッガーの下で動かした時、終了コード 0x80000004)。
		 * ハードウェアのブレークポイント (DR0〜DR3) はまだホストのスレッドに写していないので、ここに来るのは TF だけ
		 */
		code = 1; /* T_DEBUG */
		r.rip = c.Rip;
		break;
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_INT_OVERFLOW: /* 割り算の溢れも x86 では同じ #DE (Windows は命令の形でどちらかを返す) */
		code = 0;
		r.rip = c.Rip;
		break;
	case EXCEPTION_PRIV_INSTRUCTION:
		code = 13;
		r.rip = c.Rip;
		cls = TC_GP;
		break;
	default:
		return dbg_unhandled(u, ev, t, "知らない種類の例外");
	}
	if (ydk_perf && u->name_tried < 4 && (!u->name[0] || u->name[0] == '?'))
		perf_scan_name(u, c.Rsp);
	if (ydk_perf) {
		u->tcls[t] = (uint8_t)cls;
		u->tc_n[cls]++;
		u->hot_idx[t] = hot_add(at, (uint32_t)cls, (int32_t)(u - up), u->name);
		if (kind == YDK_UEV_FAULT && addr >= 0x7FF800000000ull && addr < 0x7FFFFE000000ull)
			InterlockedIncrement64(&perf_pf_shared[cls - TC_PF_R]);
	}
	if (u->rzc)
		rz_debug_note(u, t, at, c.Rsp, cls);
	u->tctx[t] = real;
	u->tctx_valid[t] = lazy ? 2 : 1; /* 2: rip だけ (ugetregs で取ると 1 になる) */
	if (lazy) {
		code = YDK_UEV_LAZY;
		if (ydk_perf)
			InterlockedIncrement64(&perf_lazy_n);
	}
	uint64_t d2 = ydk_perf ? __rdtsc() : 0;
	SuspendThread(u->th[t]);
	uint64_t d3 = ydk_perf ? __rdtsc() : 0;
	InterlockedExchange(&u->dsusp[t], 1);
	ContinueDebugEvent(ev->dwProcessId, ev->dwThreadId, DBG_CONTINUE);
	if (ydk_perf) {
		InterlockedAdd64(&perf_dx_susp, (LONG64)(d3 - d2));
		InterlockedAdd64(&perf_dx_cont, (LONG64)(__rdtsc() - d3));
	}
	s->regs = r;
	s->kind = kind;
	s->code = code;
	s->addr = addr;
	s->err = err;
	s->t_post = __rdtsc();
	InterlockedExchange((volatile LONG *)&s->state, US_PENDING);
	YDK_PEND_SET(mailbox, (int32_t)(u - up));
	InterlockedIncrement((volatile LONG *)&mailbox->count);
	if (!mailbox->kernel_spinning)
		SetEvent(wake);
	if (ydk_perf) {
		uint64_t dt = __rdtsc() - d0;
		InterlockedIncrement64(&perf_tc[cls].n);
		InterlockedAdd64(&perf_tc[cls].dbg, (LONG64)dt);
		double us = (double)dt / perf_tsc_per_us();
		int b = 0;
		while (b < DBG_HIST - 1 && us >= dbg_hist_lim[b])
			b++;
		InterlockedIncrement64(&perf_dbg_hist[b]);
	}
	return DBG_DONE_ALREADY;
}

/* 知らせを 1 つ処理する。プロセスが終わったら 1 */
static int dbg_handle(struct uproc *u, DEBUG_EVENT *ev)
{
	DWORD st = DBG_CONTINUE;
	int ended = 0;
	if (ydk_perf && ev->dwDebugEventCode < 10)
		InterlockedIncrement64(&perf_dbg_ev[ev->dwDebugEventCode]);
	switch (ev->dwDebugEventCode) {
	case CREATE_PROCESS_DEBUG_EVENT:
		if (ev->u.CreateProcessInfo.hFile)
			CloseHandle(ev->u.CreateProcessInfo.hFile);
		img_add_pe(u, ev->u.CreateProcessInfo.hProcess, (uint64_t)(uintptr_t)ev->u.CreateProcessInfo.lpBaseOfImage);
		break;
	case LOAD_DLL_DEBUG_EVENT:
		if (ev->u.LoadDll.hFile)
			CloseHandle(ev->u.LoadDll.hFile);
		img_add_pe(u, u->pi.hProcess, (uint64_t)(uintptr_t)ev->u.LoadDll.lpBaseOfDll);
		break;
	case EXCEPTION_DEBUG_EVENT:
		st = dbg_exception(u, ev);
		break;
	case EXIT_PROCESS_DEBUG_EVENT:
		ended = 1;
		break;
	default:
		break;
	}
	if (st != DBG_DONE_ALREADY)
		ContinueDebugEvent(ev->dwProcessId, ev->dwThreadId, st);
	return ended;
}

/* 止める要求に答える (デバッグのスレッドの上で) */
static int dbg_serve_stop(struct uproc *u)
{
	int ended = 0;
	int t = u->dbg_req_utid;
	struct ydk_uslot *s = &u->sh->slot[t];
	int32_t res = 0;
	if (s->state == US_STOPPED) {
		res = 1;
	} else if (s->state == US_USER) {
		/*
		 * ホストのコード (ydkproc) の中なら、トラップを渡す途中 (もうすぐ state が変わる) か、syscall の速い経路から
		 * ゲストへ戻る途中 (トラップは来ない)。どちらか分かるまで、少し走らせてから止め直す
		 */
		for (int tries = 0; !ended && SuspendThread(u->th[t]) != (DWORD)-1; tries++) {
			/* 止める前に起きた例外の知らせは、先に全部トラップとして渡す */
			DEBUG_EVENT ev;
			while (!ended && WaitForDebugEvent(&ev, 0))
				ended = dbg_handle(u, &ev);
			CONTEXT c = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
			if (s->state != US_USER || !GetThreadContext(u->th[t], &c)) {
				ResumeThread(u->th[t]);
				break;
			}
			if (in_guest_code(u, c.Rip)) {
				const DWORD64 *g = &c.Rax;
				for (int i = 0; i < 16; i++)
					u->dbg_req_regs->gpr[i] = g[i];
				u->dbg_req_regs->rip = c.Rip;
				u->dbg_req_regs->rflags = c.EFlags;
				s->regs = *u->dbg_req_regs;
				InterlockedExchange((volatile LONG *)&s->state, US_STOPPED);
				res = 1;
				break;
			}
			ResumeThread(u->th[t]);
			if (tries >= stop_retries())
				break;
			SwitchToThread();
		}
	}
	u->dbg_req_result = res;
	InterlockedExchange(&u->dbg_req, 0);
	SetEvent(u->dbg_done);
	return ended;
}

/*
 * ydkproc を起こす (12-13)。handle を受け継がせない (bInheritHandles=FALSE)。要る 3 つ (shm、mailbox、準備の知らせ) と stderr は、
 * ydkproc が引数の pid から自分で写す (ydkproc/main.c)。受け継がせると、CreateProcess は親のハンドル表を全部たどる。macOS 全体の
 * ydkd-xnu は ydkproc ごとのプロセス、スレッド、イベントの handle で表が大きく、ydkproc 1 個の CreateProcess が 約 49 ms (小さな環境
 * 3〜6 ms、同じ時にホストの別のプロセスから起こすと 10〜14 ms)。作り手 8 本では 1 個 約 7.5 ms ごとにしか足せず、ubench の fork_exit
 * はその速さで頭打ち (平均 7.0 ms) だった。受け継げる handle を限るだけ (PROC_THREAD_ATTRIBUTE_HANDLE_LIST) では変わらなかった
 */
static int uproc_below_normal;
static BOOL create_ydkproc(struct uproc *u, const char *cmdline, DWORD flags, PROCESS_INFORMATION *pi)
{
	(void)u;
	char cmd[MAX_PATH + 96];
	snprintf(cmd, sizeof cmd, "%s", cmdline);
	STARTUPINFOA si = {sizeof si};
	/*
	 * DETACHED_PROCESS (12-13): ydkd-xnu のコンソールに付けない。コンソールのプログラムを起こすと、子は親のコンソールの
	 * conhost に 1 つずつ登録される (順番待ち)。環境変数 YDK_CON_ATTACH=1 で前の形 (付ける)
	 */
	static int attach = -1;
	if (attach < 0) {
		const char *e = getenv("YDK_CON_ATTACH");
		attach = e && *e == '1';
	}
	if (uproc_below_normal)
		flags |= BELOW_NORMAL_PRIORITY_CLASS;
	return CreateProcessA(ydkproc_path, cmd, NULL, NULL, FALSE, flags | (attach ? 0 : DETACHED_PROCESS), NULL, NULL, &si, pi);
}
/*
 * 環境変数 YDK_DBG_PRIO=1 (ABOVE_NORMAL) / 2 (HIGHEST) (12-13。試し): デバッグのスレッド (トラップの受け渡し) と作り置きの
 * スレッドの優先度を上げる。macOS 全体では、ydkd-xnu の中で作ったスレッドが走り出すまで 約 2 ms (小さな環境 0.07 ms) かかっていた
 */
static int dbg_prio(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_DBG_PRIO");
		v = e && *e == '2' ? THREAD_PRIORITY_HIGHEST : e && *e == '1' ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL;
	}
	return v;
}

static DWORD WINAPI dbg_thread(void *arg)
{
	struct uproc *u = arg;
	if (dbg_prio() != THREAD_PRIORITY_NORMAL)
		SetThreadPriority(GetCurrentThread(), dbg_prio());
	uint64_t c0 = __rdtsc();
	if (ydk_perf && u->cr_t0)
		InterlockedAdd64(&perf_cr_thr, (LONG64)(c0 - u->cr_t0));
	u->create_ok = create_ydkproc(u, u->cmd, DEBUG_ONLY_THIS_PROCESS, &u->pi);
	if (ydk_perf)
		InterlockedAdd64(&perf_cr_cp, (LONG64)(__rdtsc() - c0));
	if (!u->create_ok)
		eprintf("ydkd-xnu: ydkproc を起動できない: %s (err=%lu)\n", ydkproc_path, GetLastError());
	u->loader_bp = 1;
	SetEvent(u->dbg_created);
	if (!u->create_ok)
		return 0;
	for (;;) {
		DEBUG_EVENT ev;
		/*
		 * 時間切れは止める要求 (dbg_req。uproc_stop、まれ) を見るためだけ。前は 1 ms で、ydkproc が 350 個だと
		 * デバッグのスレッドが毎秒 35 万回起きていた。知らせはすぐ返るので、延ばしても遅れるのは uproc_stop だけ。
		 * 知らせの後 50 µs 眠らずに見回る形 (時間 0 で続けて呼ぶ) も試したが、spawn と fork_exec が 1〜2 割遅くなった
		 * (CPU を取り合う。perf-3.md の 15)
		 */
		DWORD wt = u->want_veh ? 1 : 20;
		if (WaitForDebugEvent(&ev, wt)) {
			if (dbg_handle(u, &ev))
				break;
		}
		if (u->dbg_req && dbg_serve_stop(u))
			break;
		if (u->want_veh && u->use_debug && !u->destroying && u->dbgs_n == 0) {
			/* uproc_stop が u->cs を持って dbg_done を待つ時の AB-BA デッドロックを防ぐ */
			if (!TryEnterCriticalSection(&u->cs))
				continue;
			int busy = u->dbg_req != 0;
			int hi = u->slot_hi;
			for (int i = 1; !busy && i <= hi; i++)
				if (u->dsusp[i])
					busy = 1;
			if (!busy && u->use_debug && !u->destroying && u->dbgs_n == 0) {
				InterlockedExchange(&u->use_debug, 0);
				if (u->sh)
					u->sh->trap_debug = 0;
				BOOL okd = DebugActiveProcessStop(u->pi.dwProcessId);
				if (okd) {
					InterlockedIncrement64(&perf_hybrid_detach);
					LeaveCriticalSection(&u->cs);
					break;
				}
				InterlockedExchange(&u->use_debug, 1);
				if (u->sh)
					u->sh->trap_debug = 1;
				InterlockedExchange(&u->want_veh, 0);
			}
			LeaveCriticalSection(&u->cs);
		}
	}
	return 0;
}

/*
 * 調べ (VEH の口、環境変数 YDK_VEH_WATCH=1): ydkproc をデバッガーとして起動し、例外の最初の知らせはどれも「処理しない」で
 * 返して VEH に任せる。Windows が例外の記録をゲストのスタックに積めなかった時は、2 度目の知らせ (dwFirstChance = 0) が
 * 来るので、その時の rip、rsp、番地、枠と、rsp の上下のページの状態を記録に出す。例外ごとにデバッガーを通るので遅い
 */
static int veh_watch(void)
{
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("YDK_VEH_WATCH");
		on = e && *e == '1';
	}
	return on;
}

static void veh_watch_report(struct uproc *u, const DEBUG_EVENT *ev)
{
	const EXCEPTION_RECORD *er = &ev->u.Exception.ExceptionRecord;
	CONTEXT c = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
	HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, ev->dwThreadId);
	int ok = th && GetThreadContext(th, &c);
	if (th)
		CloseHandle(th);
	int slot = -1;
	for (int t = 1; t < YDK_USLOTS; t++)
		if (u->th[t] && GetThreadId(u->th[t]) == ev->dwThreadId) {
			slot = t;
			break;
		}
	eprintf("ydkd-xnu: VEH の見張り: ydkproc %d (%s) 枠 %d (Windows のスレッド %lu) の例外 %#lx を配れなかった。例外の番地 "
		"%#llx、情報 %llu / %#llx。rip %#llx rsp %#llx rbp %#llx (取れた %d)\n", (int)(u - up), u->name[0] ? u->name : "?", slot,
		(unsigned long)ev->dwThreadId, (unsigned long)er->ExceptionCode, (unsigned long long)(uintptr_t)er->ExceptionAddress,
		er->NumberParameters > 0 ? (unsigned long long)er->ExceptionInformation[0] : 0ull,
		er->NumberParameters > 1 ? (unsigned long long)er->ExceptionInformation[1] : 0ull, (unsigned long long)c.Rip,
		(unsigned long long)c.Rsp, (unsigned long long)c.Rbp, ok);
	if (slot > 0) {
		struct ydk_uslot *s = &u->sh->slot[slot];
		eprintf("ydkd-xnu:   枠 %d: 状態 %d、枠の rip %#llx rsp %#llx、VEH が見た例外 %u 回、最後 %#x rip %#llx rsp %#llx 番地 %#llx\n",
			slot, s->state, (unsigned long long)s->regs.rip, (unsigned long long)s->regs.gpr[4], s->nexc, s->last_code,
			(unsigned long long)s->last_rip, (unsigned long long)s->last_rsp, (unsigned long long)s->last_addr);
	}
	if (!ok)
		return;
	for (uint64_t va = (c.Rsp - 16384) & ~0xfffull; va <= ((c.Rsp + 4096) & ~0xfffull); va += 4096) {
		MEMORY_BASIC_INFORMATION mbi;
		if (VirtualQueryEx(u->pi.hProcess, (LPCVOID)(uintptr_t)va, &mbi, sizeof mbi))
			eprintf("ydkd-xnu:   %#llx%s: 状態 %#lx 保護 %#lx 型 %#lx\n", (unsigned long long)va,
				va == (c.Rsp & ~0xfffull) ? " (rsp)" : "", (unsigned long)mbi.State, (unsigned long)mbi.Protect,
				(unsigned long)mbi.Type);
	}
}

static DWORD WINAPI veh_watch_thread(void *arg)
{
	struct uproc *u = arg;
	u->create_ok = create_ydkproc(u, u->cmd, DEBUG_ONLY_THIS_PROCESS, &u->pi);
	if (!u->create_ok)
		eprintf("ydkd-xnu: ydkproc を起動できない: %s (err=%lu)\n", ydkproc_path, GetLastError());
	SetEvent(u->dbg_created);
	if (!u->create_ok)
		return 0;
	for (;;) {
		DEBUG_EVENT ev;
		if (!WaitForDebugEvent(&ev, INFINITE))
			return 0;
		DWORD st = DBG_CONTINUE;
		switch (ev.dwDebugEventCode) {
		case CREATE_PROCESS_DEBUG_EVENT:
			if (ev.u.CreateProcessInfo.hFile)
				CloseHandle(ev.u.CreateProcessInfo.hFile);
			break;
		case LOAD_DLL_DEBUG_EVENT:
			if (ev.u.LoadDll.hFile)
				CloseHandle(ev.u.LoadDll.hFile);
			break;
		case EXCEPTION_DEBUG_EVENT:
			if (!ev.u.Exception.dwFirstChance) {
				veh_watch_report(u, &ev);
				st = DBG_EXCEPTION_NOT_HANDLED;
			} else if (ev.u.Exception.ExceptionRecord.ExceptionCode == EXCEPTION_BREAKPOINT && !u->sh->ready) {
				st = DBG_CONTINUE; /* ローダーの int3 (VEH を置く前) */
			} else {
				st = DBG_EXCEPTION_NOT_HANDLED;
			}
			break;
		case EXIT_PROCESS_DEBUG_EVENT:
			ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE);
			return 0;
		default:
			break;
		}
		ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, st);
	}
}

static void spare_init(void);

/*
 * Windows の省電力の絞り (EcoQoS) を外す。Windows 11 は、窓の見えないプロセス (最小化した ydkd-xnu、窓の無い ydkproc)
 * を「裏の仕事」と見て、遅い CPU の核と低い周波数に回す。この PC (Core Ultra 7 155H) では、ydkd-xnu の窓を最小化すると
 * Recovery の GUI の窓までが 33 秒から 61 秒になった。環境変数 YDK_THROTTLE=1 で外さない (比べるため)
 */
void uproc_no_throttle(HANDLE p)
{
	/*
	 * YDK_THROTTLE=2: 逆に絞りを強いる (ydkd-xnu と全部の ydkproc)。止まりの再現のため (internal/design/stalls.md)。
	 * YDK_THROTTLE=1 は Windows に任せるだけで、電源や窓の具合によっては絞られない
	 */
	static int keep = -1;
	if (keep < 0) {
		const char *e = getenv("YDK_THROTTLE");
		keep = e && (*e == '1' || *e == '2') ? *e - '0' : 0;
		/* 長い実行の記録で、どの形で走ったかが分かるように 1 行出す */
		eprintf("ydkd-xnu: 省電力の絞り (EcoQoS): %s\n",
			keep == 2 ? "強いる (YDK_THROTTLE=2)" : keep == 1 ? "Windows に任せる (YDK_THROTTLE=1)" : "外す");
	}
	if (keep == 1)
		return;
	PROCESS_POWER_THROTTLING_STATE st = {0};
	st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
	st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
	st.StateMask = keep == 2 ? st.ControlMask : 0; /* 既定はどちらも「絞らない」 */
	typedef BOOL(WINAPI * spi_t)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD);
	static spi_t spi;
	if (!spi)
		spi = (spi_t)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation");
	if (!spi || !spi(p, ProcessPowerThrottling, &st, sizeof st)) {
		static int logged;
		if (!logged++)
			eprintf("ydkd-xnu: 省電力の絞りを外せない (err=%lu)\n", GetLastError());
	}
}

int uproc_init(HANDLE wake_event, char *err, size_t errlen)
{
	wake = wake_event;
	tsc0 = __rdtsc();
	QueryPerformanceCounter(&qpc0);
	const char *tm = getenv("YDK_TRAP");
	trap_hybrid = tm && !strcmp(tm, "hybrid");
	trap_debug = trap_hybrid || (tm && !strcmp(tm, "debug"));
	if (trap_hybrid)
		eprintf("ydkd-xnu: トラップはハイブリッド VEH で受ける (YDK_TRAP=hybrid)\n");
	else if (trap_debug)
		eprintf("ydkd-xnu: トラップはデバッガーの口で受ける (YDK_TRAP=debug)\n");
	const char *bn = getenv("YDK_UPROC_BELOW_NORMAL");
	uproc_below_normal = bn && *bn && strcmp(bn, "0") != 0;
	if (uproc_below_normal)
		eprintf("ydkd-xnu: ydkproc の優先度: BELOW_NORMAL (YDK_UPROC_BELOW_NORMAL=1、EcoQoS は外したまま)\n");
	job = CreateJobObjectA(NULL, NULL);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {0};
	li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li)) {
		snprintf(err, errlen, "ジョブを作れない (err=%lu)", GetLastError());
		return -1;
	}
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	/* 64KB: ydkproc の中で、置いたページのビュー (4KB) と見分けがつくように (physmem_unmap) */
	mailbox_section = CreateFileMappingA(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, 65536, NULL);
	mailbox = mailbox_section ? MapViewOfFile(mailbox_section, FILE_MAP_ALL_ACCESS, 0, 0, 65536) : NULL;
	if (!mailbox) {
		snprintf(err, errlen, "mailbox のセクションを作れない (err=%lu)", GetLastError());
		return -1;
	}
	DWORD n = GetModuleFileNameA(NULL, ydkproc_path, sizeof ydkproc_path);
	char *slash = n ? strrchr(ydkproc_path, '\\') : NULL;
	if (!slash || (size_t)(slash - ydkproc_path) + 16 > sizeof ydkproc_path) {
		snprintf(err, errlen, "ydkd-xnu.exe の場所が分からない");
		return -1;
	}
	strcpy(slash + 1, "ydkproc.exe");
	spare_init();
	return 0;
}

volatile int32_t *uproc_mailbox(void)
{
	return mailbox ? &mailbox->count : NULL;
}

static struct uproc *get(int32_t upid)
{
	if (upid <= 0 || upid > MAX_UPROC || up[upid].used != UP_READY)
		return NULL;
	return &up[upid];
}

volatile LONG uproc_crash_upid;
volatile DWORD uproc_crash_code;

int uproc_trap_debug(void)
{
	return trap_hybrid ? 2 : trap_debug;
}

/* ydkproc が終わった (スレッドプールから)。uproc_destroy が終わらせたのでなければ、知らせて見張りに止めさせる */
static VOID CALLBACK on_exit(void *ctx, BOOLEAN timed_out)
{
	(void)timed_out;
	int32_t id = (int32_t)(intptr_t)ctx;
	struct uproc *u = &up[id];
	if (u->destroying)
		return;
	DWORD code = 0;
	GetExitCodeProcess(u->proc, &code);
	eprintf("ydkd-xnu: ydkproc %d がカーネルの頼みなしに終わった (終了コード %#lx%s)\n", id, (unsigned long)code,
		code == 0xc0000005 ? "。Windows が例外を配れなかった (ゲストの rsp の下が置かれていない?)" : "");
	for (int t = 1; t < YDK_USLOTS; t++) {
		struct ydk_uslot *s = &u->sh->slot[t];
		if (!u->th[t])
			continue;
		eprintf("ydkd-xnu:   スレッド %d: 枠 %d、枠の rip %#llx rsp %#llx、VEH が見た例外 %u 回、最後 %#x rip %#llx rsp %#llx 番地 %#llx\n",
			t, s->state, (unsigned long long)s->regs.rip, (unsigned long long)s->regs.gpr[4], s->nexc, s->last_code,
			(unsigned long long)s->last_rip, (unsigned long long)s->last_rsp, (unsigned long long)s->last_addr);
	}
	uproc_crash_code = code;
	InterlockedExchange(&uproc_crash_upid, id);
}
static int32_t uproc_create_unlocked(struct uproc *u, int use_dbg);

/*
 * 作り置きの ydkproc (環境変数 YDK_SPARE=数、既定 2。0 で作らない)。ydkproc を作るのは 1 個 数 ms〜20 ms かかり (Windows の
 * プロセスを作る、デバッガーをつなぐ、準備を待つ)、fork、exec、posix_spawn のたびに要る。後ろのスレッドが先に作っておき、
 * uproc_create はそれを渡して作り足しを頼む。作り置きは表の上では UP_SPARE (get や upoll からは見えない)
 */
static int spare_target;
static HANDLE spare_wake;
static volatile LONG spare_count;
static volatile LONG64 perf_spare_hit;
static int32_t create_one(int final_state, int use_dbg);
#define UP_READY_A64 (UP_READY | 0x100) /* create_one の頼み方: arm64 のものをその場で */

/*
 * 作っている途中の数 (作り手が複数の時に作り過ぎないため)。環境変数 YDK_SPARE_WORKERS=数 で作り手のスレッドを増やす
 * (既定 1)。ydkproc 1 個を作るのに約 5 ms 掛かり、fork の輪 (1 回 約 3 ms) では作り手 1 本では追いつかず、作り置きが
 * 尽きた回はその場で作って 5〜8 ms 待っていた (internal/design/perf-3.md の 22)
 */
static volatile LONG spare_pending;
static volatile LONG reuse_pending;

/* YDK_TRAP=hybrid 用の VEH 専用作り置きプール (UP_SPARE_VEH。デバッガーなし、使い回し対応) */
static int veh_spare_target;
static HANDLE veh_spare_wake;
static volatile LONG veh_spare_count;
static volatile LONG veh_spare_pending;
static volatile LONG veh_reuse_pending;

static int proc_reuse_mode(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_PROC_REUSE");
		v = e && *e ? atoi(e) : 0;
	}
	return v;
}

static int proc_reuse_on(void)
{
	return proc_reuse_mode() > 0;
}

static int reuse_verify_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_REUSE_VERIFY");
		v = e && *e == '1';
	}
	return v;
}

static int spare_lowprio_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_SPARE_LOWPRIO");
		v = e && *e == '1';
	}
	return v;
}

static DWORD WINAPI spare_thread(void *arg)
{
	(void)arg;
	if (spare_lowprio_on())
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
	else if (dbg_prio() != THREAD_PRIORITY_NORMAL)
		SetThreadPriority(GetCurrentThread(), dbg_prio());
	for (;;) {
		WaitForSingleObject(spare_wake, INFINITE);
		for (;;) {
			if (InterlockedIncrement(&spare_pending) + spare_count > spare_target) {
				InterlockedDecrement(&spare_pending);
				break;
			}
			int32_t r = create_one(UP_SPARE, trap_debug ? 1 : 0);
			if (r >= 0)
				InterlockedIncrement(&spare_count);
			InterlockedDecrement(&spare_pending);
			if (r < 0)
				break;
		}
	}
	return 0;
}

static DWORD WINAPI veh_spare_thread(void *arg)
{
	(void)arg;
	if (spare_lowprio_on())
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
	for (;;) {
		WaitForSingleObject(veh_spare_wake, INFINITE);
		for (;;) {
			if (InterlockedIncrement(&veh_spare_pending) + veh_spare_count > veh_spare_target) {
				InterlockedDecrement(&veh_spare_pending);
				break;
			}
			int32_t r = create_one(UP_SPARE_VEH, 0);
			if (r >= 0)
				InterlockedIncrement(&veh_spare_count);
			InterlockedDecrement(&veh_spare_pending);
			if (r < 0)
				break;
		}
	}
	return 0;
}

/*
 * arm64 のプロセス用の作り置き (2026-12-17)。作るのに 1 つ 約 14 ms かかり、fork の時間のほとんどだった。最初の arm64 のプロセスが来てから作り始めるので、
 * x86_64 だけの起動では何もしない。作り置きのうちに、枠 1 のスレッドと JIT の準備まで済ませる (ydkproc の guest_entry)。
 * 環境変数 YDK_SPARE_A64=数 (既定 24、0 で使わない)
 */
static int a64_spare_target = -1;
static HANDLE a64_spare_wake;
static volatile LONG a64_spare_count, a64_spare_pending, a64_spare_hit, a64_spare_miss;
static INIT_ONCE a64_spare_once = INIT_ONCE_STATIC_INIT;
/*
 * 終わった arm64 の ydkproc の使い回し (2026-12-17。下の a64_reuse_work): 作り置きに戻し、作り手が動くのは残りが半分を切った時だけにする。
 * 環境変数 YDK_A64_REUSE=0 で使わない
 */
#define A64_REUSE_OVER 8 /* 作り置きの数を、これだけ超えるまで戻す */
static volatile LONG a64_reuse_pending, a64_reuse_ok, a64_reuse_ng, a64_reuse_no;
static volatile LONG64 a64_reuse_tsc, a64_reuse_child_tsc, a64_reuse_views;
static int a64_trim_sec;
static volatile LONG64 perf_a64_thr_clean, perf_a64_thr_term;
static volatile LONG64 perf_a64_trim_n, perf_a64_trim_child_ok, perf_a64_trim_child_skip, perf_a64_trim_sv, perf_a64_trim_wake,
	perf_a64_trim_idle_thr, perf_a64_map_hib_pg, perf_a64_map_wake_n, perf_a64_map_wake_pg,
	perf_a64_trim_skip_pool, perf_a64_trim_skip_state, perf_a64_trim_skip_ulock;
static DWORD WINAPI a64_trim_thread(void *arg);
static int a64_map_hib_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_A64_MAP_HIB");
		v = e && *e == '1';
	}
	return v;
}
static int a64_reuse_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_A64_REUSE");
		v = !(e && *e == '0');
	}
	return v;
}

static DWORD WINAPI a64_spare_thread(void *arg)
{
	(void)arg;
	for (;;) {
		WaitForSingleObject(a64_spare_wake, INFINITE);
		for (;;) {
			if (InterlockedIncrement(&a64_spare_pending) + a64_spare_count > a64_spare_target) {
				InterlockedDecrement(&a64_spare_pending);
				break;
			}
			SetEvent(a64_spare_wake); /* ほかの作り手も起こす (足りていれば、すぐ眠る) */
			int32_t r = create_one(UP_SPARE_A64, 0);
			if (r >= 0)
				InterlockedIncrement(&a64_spare_count);
			InterlockedDecrement(&a64_spare_pending);
			if (r < 0)
				break;
		}
	}
	return 0;
}

static BOOL CALLBACK a64_spare_init(PINIT_ONCE o, PVOID p, PVOID *q)
{
	(void)o, (void)p, (void)q;
	a64_aot_tidy_wait(); /* ydkproc がファイルを開く前に */
	const char *e = getenv("YDK_SPARE_A64");
	a64_spare_target = e && *e ? atoi(e) : 24;
	a64_spare_wake = a64_spare_target > 0 ? CreateEventA(NULL, FALSE, FALSE, NULL) : NULL;
	e = getenv("YDK_SPARE_A64_WORKERS");
	int workers = e && *e ? atoi(e) : 3; /* Windows がプロセスを作る速さ (1 秒に 約 110 個) で頭打ちなので、増やしても変わらない */
	for (int i = 0; i < workers && a64_spare_wake; i++) {
		HANDLE th = CreateThread(NULL, 0, a64_spare_thread, NULL, 0, NULL);
		if (th)
			CloseHandle(th);
		else if (i == 0)
			a64_spare_target = 0;
	}
	e = getenv("YDK_A64_IDLE_TRIM");
	a64_trim_sec = e && *e ? atoi(e) : 0;
	if (a64_trim_sec > 0) {
		HANDLE th = CreateThread(NULL, 64 * 1024, a64_trim_thread, NULL, 0, NULL);
		if (th) {
			SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
			CloseHandle(th);
		}
	}
	return TRUE;
}

/* 作り置きがあれば渡す。無ければ 0 */
static int32_t a64_spare_take(void)
{
	InitOnceExecuteOnce(&a64_spare_once, a64_spare_init, NULL, NULL);
	if (a64_spare_target <= 0)
		return 0;
	int32_t id = 0;
	uproc_lock();
	for (int32_t i = 1; i <= MAX_UPROC && !id; i++)
		if (up[i].used == UP_SPARE_A64)
			id = i;
	if (id) {
		up[id].a64_last_sec = (uint32_t)(GetTickCount64() >> 10);
		up[id].used = UP_READY;
	}
	uproc_unlock();
	if (id)
		InterlockedDecrement(&a64_spare_count);
	InterlockedIncrement(id ? &a64_spare_hit : &a64_spare_miss);
	if (!id || !a64_reuse_on() || a64_spare_count + a64_reuse_pending < (a64_spare_target + 1) / 2)
		SetEvent(a64_spare_wake);
	return id;
}

static void spare_init(void)
{
	const char *e = getenv("YDK_SPARE");
	spare_target = e && *e ? atoi(e) : 2;
	if (spare_target <= 0)
		return;
	const char *w = getenv("YDK_SPARE_WORKERS");
	int workers = w && *w ? atoi(w) : 1;
	if (workers < 1)
		workers = 1;
	if (workers > 32)
		workers = 32;
	spare_wake = CreateEventA(NULL, FALSE, TRUE, NULL); /* 最初から鳴らしておく (起動してすぐ作り始める) */
	for (int i = 0; i < workers; i++) {
		HANDLE th = spare_wake ? CreateThread(NULL, 0, spare_thread, NULL, 0, NULL) : NULL;
		if (!th) {
			if (i == 0) {
				eprintf("ydkd-xnu: 作り置きの ydkproc のスレッドを作れない (err=%lu)。作り置きなしで続ける\n", GetLastError());
				spare_target = 0;
				return;
			}
			break;
		}
		CloseHandle(th);
	}
	if (trap_hybrid) {
		veh_spare_target = spare_target >= 8 ? 8 : (spare_target >= 2 ? spare_target : 4);
		veh_spare_wake = CreateEventA(NULL, FALSE, TRUE, NULL);
		int vworkers = workers >= 2 ? 2 : 1;
		for (int i = 0; i < vworkers && veh_spare_wake; i++) {
			HANDLE th = CreateThread(NULL, 0, veh_spare_thread, NULL, 0, NULL);
			if (th)
				CloseHandle(th);
		}
	}
}

int32_t uproc_create(void)
{
	if (spare_target > 0) {
		int32_t id = 0, cold = 0;
		uproc_lock();
		for (int32_t i = 1; i <= MAX_UPROC; i++) {
			if (up[i].used == UP_SPARE) {
				if (up[i].nsv > 0) {
					id = i;
					break;
				}
				if (!cold)
					cold = i;
			}
		}
		if (!id)
			id = cold;
		if (id)
			up[id].used = UP_READY;
		uproc_unlock();
		/* 数を減らしてから鳴らす (逆だと、作り足しのスレッドが減る前の数を見て眠り、1 個足りないままになる) */
		LONG rem = id ? InterlockedDecrement(&spare_count) : spare_count;
		int low = proc_reuse_on() && spare_target >= 4 ? spare_target / 2 : spare_target;
		if (!id || rem + reuse_pending < low)
			SetEvent(spare_wake);
		if (id) {
			if (ydk_perf) {
				InterlockedIncrement64(&perf_spare_hit);
				PROCESS_MEMORY_COUNTERS pmc = {.cb = sizeof pmc};
				if (K32GetProcessMemoryInfo(up[id].proc, &pmc, sizeof pmc))
					up[id].pf_handout = (uint32_t)pmc.PageFaultCount;
			}
			return id;
		}
	}
	return create_one(UP_READY, trap_debug ? 1 : 0);
}

/* 版 40: YDK_UCREATE_VEH なら YDK_TRAP=hybrid の VEH 専用作り置きプール (UP_SPARE_VEH) から返す */
int32_t uproc_create_ex(uint32_t flags)
{
	if (flags & YDK_UCREATE_A64) {
		/* 版 45: arm64 のプロセス。デバッガーなしで (例外はインタプリタの中で起き、VEH で受ける)。作り置きも使い回しも専用のもの */
		int32_t id = a64_spare_take();
		return id > 0 ? id : create_one(UP_READY_A64, 0);
	}
	if (!(flags & YDK_UCREATE_VEH) || !trap_hybrid)
		return uproc_create();
	if (veh_spare_target > 0) {
		int32_t id = 0, cold = 0;
		uproc_lock();
		for (int32_t i = 1; i <= MAX_UPROC; i++) {
			if (up[i].used == UP_SPARE_VEH) {
				if (up[i].nsv > 0) {
					id = i;
					break;
				}
				if (!cold)
					cold = i;
			}
		}
		if (!id)
			id = cold;
		if (id)
			up[id].used = UP_READY;
		uproc_unlock();
		LONG rem = id ? InterlockedDecrement(&veh_spare_count) : veh_spare_count;
		int low = proc_reuse_on() && veh_spare_target >= 4 ? veh_spare_target / 2 : veh_spare_target;
		if ((!id || rem + veh_reuse_pending < low) && veh_spare_wake)
			SetEvent(veh_spare_wake);
		if (id) {
			InterlockedIncrement64(&perf_hybrid_detach);
			if (ydk_perf) {
				InterlockedIncrement64(&perf_spare_hit);
				PROCESS_MEMORY_COUNTERS pmc = {.cb = sizeof pmc};
				if (K32GetProcessMemoryInfo(up[id].proc, &pmc, sizeof pmc))
					up[id].pf_handout = (uint32_t)pmc.PageFaultCount;
			}
			return id;
		}
	}
	int32_t r = create_one(UP_READY, 0);
	if (r > 0)
		InterlockedIncrement64(&perf_hybrid_detach);
	return r;
}

/*
 * 環境変数 YDK_SPARE_THREAD=1: 作り置きの ydkproc に、初めのスレッドを使い回し待ちの形 (枠 1、US_FREE、idle) で作っておく。
 * スレッドは入口 (ydkproc の guest_entry → host_wait) で枠が US_USER になるのを眠って待つので、初めの urun は
 * run_new_thread の使い回しの道 (枠を書いて SetEvent) で済む。前は CreateRemoteThread、デバッグの知らせの往復、DLL の
 * スレッドの初めの処理で、fork の子の初めの urun からゲストのコードが走るまで約 0.5 ms (internal/design/perf-3.md の 22)
 */
static volatile LONG64 perf_spare_thr;
static void spare_prethread(struct uproc *u);

static void gsabs_setup(struct uproc *u);
static void gsabs_fill(struct uproc *u, uint64_t va, uint64_t pa, uint64_t size);
static void sv_unmap_in(struct uproc *u, uint64_t lo, uint64_t hi);
static int sv_covers(const struct uproc *u, uint64_t lo, uint64_t hi);
static int sv_evict_unconfirmed(struct uproc *u, uint64_t lo, uint64_t hi);
void uproc_gsabs_perf(void);

static int32_t create_one(int final_state, int use_dbg)
{
	int32_t id = 0;
	const int a64 = final_state == UP_SPARE_A64 || final_state == UP_READY_A64;
	uproc_lock();
	for (int32_t i = 1; i <= MAX_UPROC; i++) {
		if (up[i].used == UP_FREE) {
			id = i;
			break;
		}
	}
	if (!id) {
		uproc_unlock();
		static volatile LONG full_logged;
		if (!InterlockedExchange(&full_logged, 1))
			eprintf("ydkd-xnu: ゲストのプロセスが上限 (MAX_UPROC %d) に達した。新しいプロセスを作れない\n", MAX_UPROC);
		return -1;
	}
	struct uproc *u = &up[id];
	memset(u, 0, sizeof *u);
	InitializeCriticalSection(&u->cs);
	InitializeCriticalSection(&u->map_cs);
	u->used = UP_BUSY;
	uproc_unlock();
	uint64_t t0 = __rdtsc();
	int32_t r = uproc_create_unlocked(u, use_dbg);
	if (r >= 0 && a64) {
		u->a64 = 1;
		u->a64_last_sec = (uint32_t)(GetTickCount64() >> 10);
		u->sh->a64 = 1; /* 枠 1 のスレッドを作る前に (guest_entry が見て、JIT の準備をする) */
		if (final_state == UP_SPARE_A64 || a64_reuse_on()) {
			spare_prethread(u);
			for (int w = 0; w < 500 && u->th[1] && !u->sh->slot1_ready; w++)
				Sleep(w < 20 ? 0 : 1);
			if (u->th[1] && u->sh->slot1_ready && a64_reuse_on()) {
				img_scan(u); /* JIT の置き場と AOT のビューまで入れて、初めの形を覚える */
				u->busy_has_t1 = 1;
			}
		}
	} else if (r >= 0 && (final_state == UP_SPARE || final_state == UP_SPARE_VEH || proc_reuse_on())) {
		spare_prethread(u);
		if (u->th[1] && u->sh) {
			/* 枠 1 の guest_entry が stack_touch/xsave/hctx を確保し終えてから busy_lo..hi を取り直す */
			for (int w = 0; w < 500 && !u->sh->slot1_ready; w++)
				Sleep(w < 20 ? 0 : 1);
			if (u->sh->slot1_ready) {
				img_scan(u);
				u->busy_has_t1 = 1;
			}
		}
	}
	u->create_tsc = __rdtsc() - t0;
	if (ydk_perf) {
		InterlockedIncrement64(&perf_cr_n);
		InterlockedAdd64(&perf_cr_total, (LONG64)u->create_tsc);
	}
	uproc_lock();
	if (r < 0) {
		DeleteCriticalSection(&u->cs);
		DeleteCriticalSection(&u->map_cs);
	}
	u->used = r < 0 ? UP_FREE : final_state == UP_READY_A64 ? UP_READY : final_state;
	uproc_unlock();
	return r < 0 ? -1 : id;
}

/* 速い経路の空回りの長さ (rdtsc の数)。uproc_init から 0.1 秒たっていなければ 0 (ydkproc が自分で測る) */
static uint64_t child_spin_ticks(void)
{
	LARGE_INTEGER f, q;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&q);
	double us = (double)(q.QuadPart - qpc0.QuadPart) * 1e6 / (double)f.QuadPart;
	if (us < 100000)
		return 0;
	/* 環境変数 YDK_USPIN_US=µs (小数可): 空回りの長さを変える (試すため。0 でもほぼ空回りしない 1 にする) */
	static double uspin = -1;
	if (uspin < 0) {
		const char *e = getenv("YDK_USPIN_US");
		uspin = e && *e ? atof(e) : YDK_SPIN_US;
	}
	uint64_t t = (uint64_t)((double)(__rdtsc() - tsc0) / us * uspin);
	return t ? t : 1;
}

static int32_t uproc_create_unlocked(struct uproc *u, int use_dbg)
{
	uint64_t t_start = __rdtsc();
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	u->shm = CreateFileMappingA(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, sizeof(struct ydk_ushared), NULL);
	u->sh = u->shm ? MapViewOfFile(u->shm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(struct ydk_ushared)) : NULL;
	if (!u->sh)
		return -1;
	memset(u->sh, 0, sizeof *u->sh);
	u->sh->magic = YDK_USHARED_MAGIC;
	u->sh->version = YDK_USHARED_VERSION;
	u->sh->upid = (int32_t)(u - up);
	u->use_debug = use_dbg ? 1 : 0;
	u->want_veh = 0;
	u->hybrid_checked = 1;
	u->sh->trap_debug = (uint32_t)u->use_debug;
	u->sh->spin_ticks = child_spin_ticks();
	u->sh->ulock_local = ulock_local_mode();
	/* 準備ができた知らせ (継承させ、ydkproc が鳴らす。作れなければ前のとおり見回る) */
	HANDLE ready_ev = CreateEventA(&sa, TRUE, FALSE, NULL);
	u->sh->ready_event = (uint64_t)(uintptr_t)ready_ev;

	char cmd[MAX_PATH + 96];
	/* 3 つ目と 4 つ目 (12-13): ydkd-xnu の pid と stderr。ydkproc が handle を自分で写す (create_ydkproc は受け継がせない) */
	HANDLE se = GetStdHandle(STD_ERROR_HANDLE);
	snprintf(cmd, sizeof cmd, "\"%s\" %llx %llx %lu %llx", ydkproc_path, (unsigned long long)(uintptr_t)u->shm,
		 (unsigned long long)(uintptr_t)mailbox_section, (unsigned long)GetCurrentProcessId(),
		 (unsigned long long)(uintptr_t)(se == INVALID_HANDLE_VALUE ? NULL : se));
	u->inh[0] = u->shm;
	u->inh[1] = mailbox_section;
	u->inh[2] = ready_ev;
	PROCESS_INFORMATION pi;
	if (use_dbg) {
		/* デバッガーの口: 例外の知らせは起動したスレッドに届くので、デバッグのスレッドが起動する */
		strcpy(u->cmd, cmd);
		u->dbg_created = CreateEventA(NULL, FALSE, FALSE, NULL);
		u->dbg_done = CreateEventA(NULL, FALSE, FALSE, NULL);
		u->park_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
		u->cr_t0 = __rdtsc();
		u->dbg_thread = u->dbg_created && u->dbg_done && u->park_ev ? CreateThread(NULL, 0, dbg_thread, u, 0, NULL) : NULL;
		if (!u->dbg_thread) {
			eprintf("ydkd-xnu: デバッグのスレッドかイベントを作れない (err=%lu)\n", GetLastError());
			u->create_ok = 0;
		} else {
			WaitForSingleObject(u->dbg_created, INFINITE);
		}
		if (!u->create_ok) {
			if (u->dbg_thread) {
				WaitForSingleObject(u->dbg_thread, INFINITE);
				CloseHandle(u->dbg_thread);
			}
			HANDLE evs[] = {u->dbg_created, u->dbg_done, u->park_ev, ready_ev};
			for (int k = 0; k < 4; k++)
				if (evs[k])
					CloseHandle(evs[k]);
			UnmapViewOfFile(u->sh);
			CloseHandle(u->shm);
			return -1;
		}
		pi = u->pi;
	} else if (veh_watch()) {
		/* VEH の口の調べ (veh_watch_thread): 見張りのスレッドがデバッガーとして起動する */
		strcpy(u->cmd, cmd);
		u->dbg_created = CreateEventA(NULL, FALSE, FALSE, NULL);
		HANDLE wt = u->dbg_created ? CreateThread(NULL, 0, veh_watch_thread, u, 0, NULL) : NULL;
		if (!wt) {
			eprintf("ydkd-xnu: VEH の見張りのスレッドを作れない (err=%lu)\n", GetLastError());
			u->create_ok = 0;
		} else {
			CloseHandle(wt);
			WaitForSingleObject(u->dbg_created, INFINITE);
		}
		if (!u->create_ok) {
			if (ready_ev)
				CloseHandle(ready_ev);
			UnmapViewOfFile(u->sh);
			CloseHandle(u->shm);
			return -1;
		}
		pi = u->pi;
	} else if (!create_ydkproc(u, cmd, 0, &pi)) {
		eprintf("ydkd-xnu: ydkproc を起動できない: %s (err=%lu)\n", ydkproc_path, GetLastError());
		if (ready_ev)
			CloseHandle(ready_ev);
		UnmapViewOfFile(u->sh);
		CloseHandle(u->shm);
		return -1;
	}
	if (!use_dbg)
		CloseHandle(pi.hThread); /* デバッガーの口では、知らせの終わりにシステムが閉じる */
	u->proc = pi.hProcess;
	uint64_t j0 = __rdtsc();
	AssignProcessToJobObject(job, u->proc);
	if (ydk_perf)
		InterlockedAdd64(&perf_cr_job, (LONG64)(__rdtsc() - j0));
	uproc_no_throttle(u->proc);
	HANDLE wc;
	if (!DuplicateHandle(GetCurrentProcess(), wake, u->proc, &wc, EVENT_MODIFY_STATE, FALSE, 0)) {
		if (ready_ev)
			CloseHandle(ready_ev);
		TerminateProcess(u->proc, 1);
		return -1;
	}
	u->sh->wake_child = (uint64_t)(uintptr_t)wc;
	uint64_t t_spawned = __rdtsc();
	/* 準備を待つ (VEH と入口。最大 5 秒) */
	if (ready_ev) {
		HANDLE hs[2] = {ready_ev, u->proc};
		DWORD w = WaitForMultipleObjects(2, hs, FALSE, 5000);
		CloseHandle(ready_ev);
		if (w == WAIT_OBJECT_0 + 1 && !u->sh->ready) {
			eprintf("ydkd-xnu: ydkproc が準備の前に終わった\n");
			return -1;
		}
	}
	for (int i = 0; i < 500 && !u->sh->ready; i++) {
		if (WaitForSingleObject(u->proc, 10) == WAIT_OBJECT_0) {
			eprintf("ydkd-xnu: ydkproc が準備の前に終わった\n");
			return -1;
		}
	}
	if (!u->sh->ready) {
		eprintf("ydkd-xnu: ydkproc の準備が終わらない\n");
		TerminateProcess(u->proc, 1);
		return -1;
	}
	if (ydk_perf) {
		InterlockedAdd64(&perf_cr_spawn, (LONG64)(t_spawned - t_start));
		InterlockedAdd64(&perf_cr_ready, (LONG64)(__rdtsc() - t_spawned));
	}
	gsabs_setup(u); /* 低い番地の置き場 (ゲストのページを置く前に) */
	/* in_guest_code の表 (ゲストのページを置く前に。作り置きでは作り置きのスレッドが歩く) */
	img_scan(u);
	int32_t id = (int32_t)(u - up);
	u->rzc = rzc_open(GetProcessId(u->proc), use_dbg ? 2 : 0);
	if (u->rzc)
		u->rzc->upid = id;
	if (!RegisterWaitForSingleObject(&u->exit_wait, u->proc, on_exit, (void *)(intptr_t)id, INFINITE,
					 WT_EXECUTEONLYONCE))
		u->exit_wait = NULL;
	return 0;
}

static void destroy_rest(struct uproc *u);
static void ws_destroy_scan(struct uproc *u);
static int uproc_reuse_try(struct uproc *u);
static int a64_reuse_try(struct uproc *u);
/* arm64 の片付けを 1 つずつ: 一度に何十個も消すと、Windows の中で作り置きを作る側とぶつかって、両方が遅くなる */
static SRWLOCK a64_reap_lock = SRWLOCK_INIT;
static volatile LONG a64_reaping;
static void a64_reap(struct uproc *u)
{
	AcquireSRWLockExclusive(&a64_reap_lock);
	TerminateProcess(u->proc, 0);
	destroy_rest(u);
	ReleaseSRWLockExclusive(&a64_reap_lock);
	InterlockedDecrement(&a64_reaping);
}
static VOID CALLBACK destroy_work(PTP_CALLBACK_INSTANCE inst, PVOID arg)
{
	CallbackMayRunLong(inst);
	a64_reap(arg);
}
static inline void uproc_async_drain(struct uproc *u, int32_t upid);

void uproc_destroy(int32_t upid)
{
	uproc_lock();
	struct uproc *u = get(upid);
	if (!u) {
		uproc_unlock();
		return;
	}
	u->used = UP_BUSY;
	uproc_unlock();
	/* BUSY を見る前に区間へ入った CPU (urun、upoll などの途中) が出るのを待つ。この後は誰もこの項目に来ない */
	rd_sync(upid);
	uproc_async_drain(u, upid);
	/* 環境変数 YDK_UTIMING=1: 往復の時間の内訳を出す (トラップを渡してから再開まで) */
	if (getenv("YDK_UTIMING")) {
		double f = tsc_per_us();
		uint64_t n = 0, w = 0, k = 0, r = 0, nf = 0, ns = 0;
		for (int i = 1; i < YDK_USLOTS; i++) {
			n += u->sh->slot[i].n_trips;
			w += u->sh->slot[i].sum_wait;
			k += u->sh->slot[i].sum_kernel;
			r += u->sh->slot[i].sum_resume;
			nf += u->sh->slot[i].n_fast;
			ns += u->sh->slot[i].n_fast_slept;
		}
		if (st_n)
			eprintf("ydkd-xnu: 受け取りのうち起こした %llu 回 (渡す→起きる %.2f µs、起きる→受け取る %.2f µs)、"
				"起こさずに受け取った %llu 回\n", (unsigned long long)st_n, st_post2wake / f / st_n,
				st_wake2pick / f / st_n, (unsigned long long)st_nowake);
		if (n)
			eprintf("ydkd-xnu: ydkproc %d の往復 %llu 回 (syscall の速い経路 %llu 回、うち眠った %llu 回)、"
				"1 回の平均: 受け取るまで %.2f µs、カーネル %.2f µs、再開まで %.2f µs (rdtsc は 1 µs に %.1f)\n",
				upid, (unsigned long long)n, (unsigned long long)nf, (unsigned long long)ns, w / f / n, k / f / n,
				r / f / n, f);
	}
	if (u->rzc) {
		/* VEH の口では名前をまだ探していない: 枠に残ったスタックから探す (プロセスが生きている間に) */
		for (int i = 1; i < YDK_USLOTS && (!u->name[0] || u->name[0] == '?'); i++)
			if (u->sh->slot[i].regs.gpr[4] && u->name_tried < 8)
				perf_scan_name(u, u->sh->slot[i].regs.gpr[4]);
		if (u->name[0])
			snprintf(u->rzc->name, sizeof u->rzc->name, "%s", u->name);
	}
	ws_destroy_scan(u); /* YDK_DSCWS=1 の時だけ。消す時間に乗るので td0 の前に */
	if (u->a64 ? a64_reuse_try(u) : proc_reuse_on() && uproc_reuse_try(u))
		return;
	uint64_t td0 = __rdtsc();
	InterlockedExchange(&u->destroying, 1);
	/*
	 * 使い回さない arm64 のものは、ここに来る。TerminateProcess (約 4 ms) と、消え切るのを待つ (約 7 ms) のを、終わるプロセスのスレッドの上でしない。
	 * 残ったスレッドは全部、枠の答えを待って止まっていて、ゲストのメモリに触らない (答えはもう来ない。項目は片付くまで UP_BUSY)
	 */
	u->destroy_td0 = td0;
	if (u->a64) {
		if (InterlockedIncrement(&a64_reaping) <= 64 && TrySubmitThreadpoolCallback(destroy_work, u, NULL))
			return;
		InterlockedDecrement(&a64_reaping); /* 溜まりすぎ: 番号 (MAX_UPROC) を使い切らないように、ここで待つ */
	}
	TerminateProcess(u->proc, 0);
	if (ydk_perf)
		InterlockedAdd64(&perf_destroy_front_tsc, (LONG64)(__rdtsc() - td0));
	u->destroy_td0 = td0;
	destroy_rest(u);
}

/* uproc_destroy の残り: プロセスの終わりを待ち、ハンドルと枠を片付けて項目を空ける */
static void destroy_rest(struct uproc *u)
{
	uint64_t td0 = u->destroy_td0;
	WaitForSingleObject(u->proc, 1000);
	uint64_t td1 = __rdtsc();
	if (ydk_perf) {
		uint64_t lu = 0;
		for (int i = 1; i < YDK_USLOTS; i++) {
			lu += u->sh->slot[i].n_local_ulock;
		}
		if (lu)
			InterlockedAdd64(&perf_local_ulock, (LONG64)lu);
		AcquireSRWLockExclusive(&pname_lock);
		perf_fold(u, pname_get(pnames, u->name[0] ? u->name : "?"), 0);
		ReleaseSRWLockExclusive(&pname_lock);
	}
	if (u->exit_wait)
		UnregisterWaitEx(u->exit_wait, INVALID_HANDLE_VALUE); /* 知らせが走っていれば終わるまで待つ */
	uint64_t td2 = __rdtsc();
	if (u->dbg_thread) {
		WaitForSingleObject(u->dbg_thread, 2000);
		td2 = __rdtsc();
		CloseHandle(u->dbg_thread);
		CloseHandle(u->dbg_created);
		CloseHandle(u->dbg_done);
		CloseHandle(u->park_ev);
	}
	for (int i = 0; i < YDK_USLOTS; i++) {
		if (u->ev[i])
			CloseHandle(u->ev[i]);
		if (u->th[i])
			CloseHandle(u->th[i]);
		free(u->tsnap[i]);
	}
	if (u->mk_ev)
		CloseHandle(u->mk_ev);
	CloseHandle(u->proc);
	UnmapViewOfFile(u->sh);
	CloseHandle(u->shm);
	if (ydk_perf) {
		InterlockedIncrement64(&perf_destroy_n);
		InterlockedAdd64(&perf_destroy_tsc, (LONG64)(__rdtsc() - td0));
		InterlockedAdd64(&perf_destroy_term_tsc, (LONG64)(td1 - td0));
		InterlockedAdd64(&perf_destroy_dbg_tsc, (LONG64)(td2 - td1));
	}
	/* UP_BUSY にして rd_sync で待った後は、読みの区間の取り決めはこの項目に来ないので、u->cs はもう誰も持たない */
	DeleteCriticalSection(&u->cs);
	DeleteCriticalSection(&u->map_cs);
	if (u->mapped) {
		ps_free(u->mapped);
		free(u->mapped);
	}
	if (u->ph) {
		ps_free(u->ph);
		free(u->ph);
	}
	if (u->ph64) {
		ps_free(u->ph64);
		free(u->ph64);
	}
	if (u->hv) {
		ps_free(u->hv);
		free(u->hv);
	}
	free(u->sv);
	if (u->rzc)
		UnmapViewOfFile(u->rzc);
	free(u->rz_ctxbuf);
	free(u->gsd);
	uproc_lock();
	memset(u, 0, sizeof *u);
	uproc_unlock();
}

/* --- 共有キャッシュのビュー (影。shadow.c) を置いた範囲 --- */

/* [lo, hi) に掛かる最初のビューの番号 (無ければ nsv)。sv_lock を持って呼ぶ */
static size_t sv_first(const struct uproc *u, uint64_t lo)
{
	size_t a = 0, b = u->nsv;
	while (a < b) {
		size_t m = (a + b) / 2;
		if (u->sv[m].hi <= lo)
			a = m + 1;
		else
			b = m;
	}
	return a;
}

/* [lo, hi) が影のビューに掛かるか (sv_lock 保持中または UP_BUSY) */
static int sv_hit_locked(const struct uproc *u, uint64_t lo, uint64_t hi)
{
	if (!u->nsv)
		return 0;
	size_t i = sv_first(u, lo);
	return i < u->nsv && u->sv[i].lo < hi;
}

/* [lo, hi) が影のビューに掛かるか */
static int sv_hit(struct uproc *u, uint64_t lo, uint64_t hi)
{
	if (!u->nsv)
		return 0;
	AcquireSRWLockShared(&u->sv_lock);
	int r = sv_hit_locked(u, lo, hi);
	ReleaseSRWLockShared(&u->sv_lock);
	return r;
}

static volatile LONG64 perf_umap_same; /* 同じものが置いてあって省いた umap */
static volatile LONG64 perf_umap_known_view, perf_umap_known_ph; /* 帳簿で状態が分かり、問い合わせずに置いた */
static volatile LONG64 perf_umap_prot, perf_umap_in_ph; /* 保護だけ変えた (YDK_UPROT=1)、大きい placeholder から問わずに (YDK_PH_KNOWN=1) */

/* 環境変数 YDK_UPROT=1: 同じ物理ページで保護だけ違う umap は、外して置き直さずに VirtualProtectEx だけにする */
static int uprot_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_UPROT");
		v = e && *e == '1';
	}
	return v;
}

/*
 * 環境変数 YDK_BIGVIEW=1 (計画の 5 番の段 2): arch 層が 64KB の境から 16 枚続いた物理ページを 1 回の umap で渡したら、
 * ビュー 1 つで置く (physmem_map_big)。帳簿の 16 ページの控えに PS_BIG を立てる (ビューの頭は va & ~0xffff)。1 ページだけ
 * 変わる時は、保護だけなら VirtualProtectEx (ビューの中の 4KB にできる。exp/e14-view-batch)、ほかはビューを外して 4KB の
 * ビュー 16 枚に割ってから (big_split)。外す時は、塊がまるごと範囲に入れば UnmapViewOfFile2 1 回 (big_unmap_chunk)、
 * 一部なら割ってから。印のあるページは、YDK_UNMAP_KNOWN によらず帳簿の道で外す (問い合わせる形の physmem_unmap は
 * 4KB ちょうどでないビューを飛ばすので、大きいビューが解放済みのページを指したまま残る)
 */
#define PS_HIB 0x200ull
#define PS_BIG 0x400ull
#define PS_VIEW_FLAGS (PS_BIG | PS_HIB)
static volatile LONG64 perf_big_placed, perf_big_split, perf_big_unmap, perf_big_refused;

static int bigview_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_BIGVIEW");
		v = e && (*e == '1' || *e == '2');
	}
	return v;
}

/*
 * 環境変数 YDK_BIGVIEW=2 (1 の働きに足す): arch 層 (起動の引数 ydk_bigrun=1) が、物理番地でも続いた 64KB の塊の並びを
 * 1 回の umap (64KB の倍数) で渡したら、ビュー 1 つで置く (huge_map_try)。塊ごとの控えを hv に入れる。外す時は、ビューが
 * まるごと範囲に入れば UnmapViewOfFile2 1 回、一部なら 64KB のビューに戻してから (huge_break) 今の 64KB の道に渡す。
 * ビューの途中の番地で UnmapViewOfFile2 を呼ぶと断られる (err=487。exp/e14-view-batch) ので、外すのはいつも頭から
 */
static volatile LONG64 perf_huge_placed, perf_huge_chunks, perf_huge_refused, perf_huge_break, perf_huge_unmap, perf_huge_fallback;
static int hugeview_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_BIGVIEW");
		v = e && *e == '2';
	}
	return v;
}

/*
 * 環境変数 YDK_BIGPH=1: 帳簿の ph64 にある塊 (自分の placeholder の中) で、4KB の placeholder の控えも無ければ、前に外した
 * 大きいビューの跡 (ちょうど 64KB の placeholder) と見込んで、問わずに置いてみる (physmem_map_big_ph)
 */
static volatile LONG64 perf_bigph_hit, perf_bigph_miss;
static int bigph_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_BIGPH");
		v = e && *e == '1';
	}
	return v;
}

/* [va, va + 64KB) の 16 ページがどれも置いていなければ、ビュー 1 つで置く。0 で置けた、-2 で置かなかった */
static int32_t big_map_try(struct uproc *u, uint64_t va, uint64_t pa, uint32_t prot)
{
	int ph4 = 0;
	for (int k = 0; k < 16; k++) {
		if (ps_has(u->mapped, va + (uint64_t)k * 0x1000))
			return -2;
		ph4 |= ps_has(u->ph, va + (uint64_t)k * 0x1000);
	}
	int done = 0;
	if (ph4 && u->ph64 && ps_has(u->ph64, va) &&
	    VirtualFreeEx(u->proc, (void *)(uintptr_t)va, 0x10000, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) {
		if (u->ph)
			ps_range(u->ph, va, va + 0x10000, 1);
		(void)ps_set(u->ph64, va, 0x10000ull);
		ph4 = 0;
	}
	if (bigph_on() && !ph4 && ps_has(u->ph64, va)) {
		done = physmem_map_big_ph(u->proc, va, pa, 0x10000, prot) == 0;
		InterlockedIncrement64(done ? &perf_bigph_hit : &perf_bigph_miss);
	}
	if (!done && vad_track_on() && u->busy_ok && !ph4 && !ps_has(u->ph64, va) && !busy_hit(u, va, va + 0x10000)) {
		done = physmem_map_big_new(u->proc, va, pa, 0x10000, prot) == 0;
		if (done) {
			InterlockedIncrement64(&perf_vad_bignew);
			if (u->ph64 || (u->ph64 = calloc(1, sizeof *u->ph64)))
				(void)ps_add(u->ph64, va);
		}
	}
	if (!done && physmem_map_big(u->proc, va, pa, 0x10000, prot) != 0) {
		InterlockedIncrement64(&perf_big_refused);
		return -2;
	}
	for (int k = 0; k < 16; k++) {
		uint64_t v = va + (uint64_t)k * 0x1000;
		if (u->ph)
			ps_del(u->ph, v);
		if (ps_set(u->mapped, v, PS_VAL(pa + (uint64_t)k * 0x1000, prot) | PS_BIG) < 0)
			return -1;
	}
	InterlockedIncrement64(&perf_big_placed);
	return 0;
}

/* PS_BIG のページ a を含むビューの頭と大きさ。hv に無ければ 64KB のビュー */
static uint64_t big_head(struct uproc *u, uint64_t a, uint64_t *size)
{
	uint64_t c = a & ~0xffffull, v = u->hv ? ps_val(u->hv, c) : 0;
	if (!v) {
		*size = 0x10000;
		return c;
	}
	*size = (v & 0xff) << 16;
	return v & ~0xffffull;
}

/*
 * YDK_BIGVIEW=2: [va, va + size) (64KB の倍数) のページがどれも置いていなければ、ビュー 1 つで置く。0 で置けた、-2 で
 * 置かなかった (呼ぶ側は 64KB ごとに置く)
 */
static int32_t huge_map_try(struct uproc *u, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	uint64_t n = size >> 16;
	if (n < 2 || n > 255)
		return -2;
	int ph4 = 0, all64 = 1, any64 = 0;
	for (uint64_t o = 0; o < size; o += 0x1000) {
		if (ps_has(u->mapped, va + o))
			return -2;
		if (!ph4 && u->ph && ps_has(u->ph, va + o))
			ph4 = 1;
	}
	for (uint64_t o = 0; o < size; o += 0x10000) {
		int h = ps_has(u->ph64, va + o);
		all64 &= h;
		any64 |= h;
	}
	if (!u->hv && !(u->hv = calloc(1, sizeof *u->hv)))
		return -2;
	int done = 0;
	if (ph4 && all64 &&
	    VirtualFreeEx(u->proc, (void *)(uintptr_t)va, (SIZE_T)size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) {
		if (u->ph)
			ps_range(u->ph, va, va + size, 1);
		for (uint64_t o = 0; o < size; o += 0x10000)
			(void)ps_set(u->ph64, va + o, 0x10000ull);
		ph4 = 0;
	}
	if (bigph_on() && !ph4 && all64) {
		done = physmem_map_big_ph(u->proc, va, pa, size, prot) == 0;
		InterlockedIncrement64(done ? &perf_bigph_hit : &perf_bigph_miss);
	}
	if (!done && vad_track_on() && u->busy_ok && !ph4 && !any64 && !busy_hit(u, va, va + size)) {
		done = physmem_map_big_new(u->proc, va, pa, size, prot) == 0;
		if (done) {
			InterlockedIncrement64(&perf_vad_bignew);
			if (u->ph64 || (u->ph64 = calloc(1, sizeof *u->ph64)))
				for (uint64_t o = 0; o < size; o += 0x10000)
					(void)ps_add(u->ph64, va + o);
		}
	}
	if (!done && physmem_map_big(u->proc, va, pa, size, prot) != 0) {
		InterlockedIncrement64(&perf_huge_refused);
		return -2;
	}
	for (uint64_t o = 0; o < size; o += 0x1000) {
		uint64_t v = va + o;
		if (u->ph)
			ps_del(u->ph, v);
		if (ps_set(u->mapped, v, PS_VAL(pa + o, prot) | PS_BIG) < 0)
			return -1;
	}
	for (uint64_t o = 0; o < size; o += 0x10000)
		if (ps_set(u->hv, va + o, va | n) < 0)
			return -1;
	InterlockedIncrement64(&perf_huge_placed);
	InterlockedAdd64(&perf_huge_chunks, (LONG64)n);
	return 0;
}

static int32_t big_split(struct uproc *u, uint64_t base);

/*
 * YDK_BIGVIEW=2: 大きいビュー (head から) を外し、塊ごとに置き直す。塊の 16 枚の控えの保護がそろっていれば、その保護で
 * 64KB のビュー 1 つ。混ざっていれば (fork の後の写しの読むだけなど) 4KB のビュー 16 枚に割り、控えの保護で 1 枚ずつ。
 * 控えより強い保護で一時でも置かない (置いてから下げると、その間に別のスレッドが分け合うページに書けてしまう)。置け
 * なかったページは帳簿から消す (arch 層が次のフォルトで置き直す)。帳簿の欄は消すか直に書くだけ (unmap_known_pages は
 * 表を走りながら呼ぶ)
 */
static int32_t huge_break(struct uproc *u, uint64_t head)
{
	uint64_t size = 0;
	(void)big_head(u, head, &size);
	uint64_t n = size >> 16;
	if (n < 2)
		return 0;
	InterlockedIncrement64(&perf_huge_break);
	if (physmem_unmap_known(u->proc, head) != 0) {
		eprintf("ydkd-xnu: ydkproc %d: 大きいビュー %#llx (%#llx) を外せない (err=%lu)\n", (int)(u - up), (unsigned long long)head,
			(unsigned long long)size, GetLastError());
		return -1;
	}
	for (uint64_t i = 0; i < n; i++)
		ps_del(u->hv, head + (i << 16));
	int ok = physmem_split_ph_by(u->proc, head, size, 0x10000) == 0;
	int32_t r = ok ? 0 : -1;
	for (uint64_t i = 0; i < n; i++) {
		uint64_t c = head + (i << 16);
		uint64_t v0 = ps_val(u->mapped, c);
		int same = v0 != 0;
		for (int k = 1; k < 16 && same; k++) {
			uint64_t vk = ps_val(u->mapped, c + (uint64_t)k * 0x1000);
			same = vk != 0 && (vk & 7) == (v0 & 7);
		}
		if (ok && same) {
			uint64_t pa = v0 & ~0xfffull;
			uint32_t pr = (uint32_t)(v0 & 7);
			if (physmem_map_big_ph(u->proc, c, pa, 0x10000, pr) == 0 || physmem_map_big(u->proc, c, pa, 0x10000, pr) == 0)
				continue; /* 64KB のビュー (控えは PS_BIG のまま、hv に無い) */
		}
		int ok4 = ok && physmem_split_ph(u->proc, c, 0x10000) == 0;
		for (int k = 0; k < 16; k++) {
			uint64_t v = c + (uint64_t)k * 0x1000;
			size_t idx = ps_find(u->mapped, v);
			if (idx == SIZE_MAX)
				continue;
			uint64_t val = u->mapped->val[idx];
			if (!ok4 || !val) {
				ps_del(u->mapped, v); /* 置いていない (割れなかった時は placeholder のまま) */
				continue;
			}
			uint64_t pa = val & ~0xfffull;
			uint32_t pr = (uint32_t)(val & 7);
			int32_t rr = physmem_map_known(u->proc, v, pa, pr, 0);
			u->mapped->val[idx] = rr == 0 ? PS_VAL(pa, pr) : 0;
		}
		if (!ok4) {
			r = -1;
			if (u->ph64 || (u->ph64 = calloc(1, sizeof *u->ph64)))
				(void)ps_add(u->ph64, c);
		} else {
			InterlockedIncrement64(&perf_big_split);
		}
	}
	return r;
}

/* 大きいビュー (base から 64KB) を外し、4KB のビュー 16 枚に置き直す (控えの物理番地と保護で) */
static int32_t big_split(struct uproc *u, uint64_t base)
{
	uint64_t hsize = 0, hh = big_head(u, base, &hsize);
	if (hsize > 0x10000) {
		/* 64KB の倍数のビューの一部: まず 64KB のビューに戻す */
		int32_t hr = huge_break(u, hh);
		int big = 0;
		for (int k = 0; k < 16 && !big; k++)
			big = (ps_val(u->mapped, base + (uint64_t)k * 0x1000) & PS_BIG) != 0;
		if (!big)
			return hr; /* 戻せなかった (帳簿から消した) か、もう 4KB に割った */
	}
	uint64_t vals[16];
	for (int k = 0; k < 16; k++)
		vals[k] = ps_val(u->mapped, base + (uint64_t)k * 0x1000);
	if (physmem_unmap_known(u->proc, base) != 0) {
		eprintf("ydkd-xnu: ydkproc %d: 大きいビュー %#llx を外せない (err=%lu)\n", (int)(u - up), (unsigned long long)base,
			GetLastError());
		return -1;
	}
	int ok = physmem_split_ph(u->proc, base, 0x10000) == 0;
	for (int k = 0; k < 16; k++) {
		uint64_t v = base + (uint64_t)k * 0x1000;
		if (!ok || !vals[k]) {
			ps_del(u->mapped, v); /* 置いていない (割れなかった時は 64KB の placeholder のまま) */
			continue;
		}
		uint64_t pa = vals[k] & ~0xfffull;
		uint32_t prot = (uint32_t)(vals[k] & 7);
		int32_t rr = physmem_map_known(u->proc, v, pa, prot, 0);
		/* 欄はもうあるので控えだけ直に書く (ps_set は表を大きくしうる。unmap_known_pages は表を走りながら呼ぶ) */
		size_t idx = ps_find(u->mapped, v);
		if (idx != SIZE_MAX)
			u->mapped->val[idx] = rr == 0 ? PS_VAL(pa, prot) : 0;
	}
	InterlockedIncrement64(&perf_big_split);
	return ok ? 0 : -1;
}

/* 大きいビュー (head から size) をまるごと外す。跡はちょうど size の placeholder */
static int32_t big_unmap_view(struct uproc *u, uint64_t head, uint64_t size)
{
	if (physmem_unmap_known(u->proc, head) != 0) {
		eprintf("ydkd-xnu: ydkproc %d: 大きいビュー %#llx (%#llx) を外せない (err=%lu)\n", (int)(u - up), (unsigned long long)head,
			(unsigned long long)size, GetLastError());
		return -1;
	}
	for (uint64_t o = 0; o < size; o += 0x1000)
		ps_del(u->mapped, head + o);
	for (uint64_t o = 0; o < size; o += 0x10000) {
		if (u->hv)
			ps_del(u->hv, head + o);
		if (u->ph64 || (u->ph64 = calloc(1, sizeof *u->ph64)))
			(void)ps_set(u->ph64, head + o, size == 0x10000 ? 0x10000ull : 0);
	}
	InterlockedIncrement64(size > 0x10000 ? &perf_huge_unmap : &perf_big_unmap);
	return 0;
}

/*
 * 外す範囲 [va, end) に掛かった PS_BIG のページ a のビューを片付ける。ビューがまるごと範囲に入れば外して 1 (*skip に
 * ビューの終わり)、64KB の倍数のビューの一部なら 64KB のビューに戻し、その塊がまるごと範囲に入れば外して 1、ほかは
 * 4KB に割って 0 (呼ぶ側は a を 1 ページで外す)。*r に失敗を足す
 */
static int big_unmap_or_split(struct uproc *u, uint64_t a, uint64_t va, uint64_t end, uint64_t *skip, int32_t *r)
{
	uint64_t size = 0, head = big_head(u, a, &size);
	if (size > 0x10000 && !(head >= va && head + size <= end)) {
		*r |= huge_break(u, head);
		size = 0x10000;
		head = a & ~0xffffull;
		if (!(ps_val(u->mapped, a) & PS_BIG))
			return 0; /* 戻せなかった (帳簿から消した) か、4KB に割った */
	}
	if (head >= va && head + size <= end) {
		*r |= big_unmap_view(u, head, size);
		*skip = head + size;
		return 1;
	}
	*r |= big_split(u, head);
	return 0;
}

/*
 * YDK_DSCFILL=sim (shadow.h、dscfill.c): メモリの影の決まりごとを今のファイルの影の上で試す。置く時に穴にした粒の数、
 * 帯の中の埋まっていない粒に 4KB で置いたページの数
 */
static volatile LONG64 perf_sim_holes, perf_sim_pages;
/* band: 4KB で置いたページを、粒が埋まっていない訳で分ける (書き換えのある粒、表がまだ、単位が無い、ページが揃っていない) */
static volatile LONG64 perf_sim_why[4];
static int sim_flag = -1;

void uproc_sim_why(uint64_t out[4])
{
	for (int i = 0; i < 4; i++)
		out[i] = (uint64_t)perf_sim_why[i];
}

static int sim_on(void)
{
	if (sim_flag < 0)
		sim_flag = shadow_sim_on();
	return sim_flag;
}

uint64_t uproc_sim_holes(void)
{
	return (uint64_t)perf_sim_holes;
}

uint64_t uproc_sim_pages(void)
{
	return (uint64_t)perf_sim_pages;
}

/*
 * uproc_map から: [va, va + size) が影の本体の帯にあり、まだ埋まっていない粒なら数え、初めてならその粒を埋めさせる
 * (dscfill_want)。-Fast の大きいビュー (YDK_BIGVIEW=2) では size が 4KB とは限らないので、掛かる粒を全部見る
 */
static void sim_touch(struct uproc *u, uint64_t va, uint64_t size)
{
	int32_t sid = u->sv_sid;
	const struct ydk_shadow_desc *d = shadow_desc(sid);
	if (!d)
		return;
	uint64_t slide = u->sv_slide, end = va + size;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		if (d->maps[i].flags & YDK_SHADOW_MAP_DC)
			continue;
		uint64_t a = d->maps[i].addr + slide, e = a + d->maps[i].size;
		uint64_t c0 = va > a ? va : a, c1 = end < e ? end : e;
		for (uint64_t v = c0; v < c1;) {
			uint64_t gend = ((v - a) | ((1ull << YDK_SHADOW_GRAN_SHIFT) - 1)) + 1 + a;
			uint32_t g = d->maps[i].gbase + (uint32_t)((v - a) >> YDK_SHADOW_GRAN_SHIFT);
			uint64_t pe = gend < c1 ? gend : c1;
			if (!shadow_filled(sid, g)) {
				InterlockedAdd64(&perf_sim_pages, (LONG64)((pe - v + 0xfff) >> 12));
				shadow_band_use(sid, g, 1); /* band: 初めて使った順を覚える */
				int why = shadow_band_why(sid, g); /* band: 埋まっていない訳 (1〜4) */
				if (why >= 1 && why <= 4)
					InterlockedAdd64(&perf_sim_why[why - 1], (LONG64)((pe - v + 0xfff) >> 12));
				if (shadow_want(sid, g))
					dscfill_want(sid, g);
			}
			v = pe;
		}
	}
}

static int32_t umap_do(int32_t upid, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);

/*
 * 錨 (環境変数 YDK_PT_ANCHOR=1。12-16、exp/e21-pt-anchor): Windows は、ある 2MB の中の最後のビューを外すと、その 2MB の
 * ページの表 (まわりに何も無ければ上の段の表も) を解放し、次に触った時に作り直す。最後の 1 枚だけ 11〜13 µs (ほかは 3 µs)、
 * 次の初めての触りも 3.1 µs (ほかは 1.3 µs) かかる。スレッドのスタック (0x7000... に離れて置かれる) は作って返すたびに
 * これを払っていた (ubench の pthread_create_join の 1 周 約 55 µs のうち約 17 µs)。同じ 2MB が PTA_AFTER 回外されて空に
 * なったら、ゲストが使っていない 64KB の塊に、触れない (PAGE_NOACCESS) 自分のメモリを 1 枚置き、PTE を 0 でないまま残す。
 * - ゲストがその塊に何かを置く前に必ず返す (umap_do の頭の pta_evict)。返した回が PTA_MISS 回、空でなかった回が PTA_FULL 回になった 2MB にはもう置かない
 * - 共有領域 (0x7ff800000000 から上) と 4GB より下には置かない
 * - ゲストが錨の番地を触れば、空いている所と同じくページフォルトになり XNU へ行く
 * - 呼ぶのは pmap の同期の錠の中 (umap / uunmap) だけ。使い回しの時は全部返す
 */
#define PTA_AFTER 8
#define PTA_MISS 4
#define PTA_FULL 64
static volatile LONG64 perf_pta_put, perf_pta_evict;

static int pta_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_PT_ANCHOR");
		v = e && *e == '1';
	}
	return v;
}

static void pta_evict(struct uproc *u, uint64_t lo, uint64_t hi)
{
	if (!u->pta_live)
		return;
	for (size_t i = 0; i < sizeof u->pta / sizeof u->pta[0]; i++) {
		struct pt_anchor *p = &u->pta[i];
		uint64_t va = (uint64_t)p->va;
		if (!va || va + 0x10000 <= lo || va >= hi)
			continue;
		if (!VirtualFreeEx(u->proc, (void *)(uintptr_t)va, 0, MEM_RELEASE))
			eprintf("ydkd-xnu: 錨を返せない: %#llx (err=%lu)\n", (unsigned long long)va, GetLastError());
		p->va = 0;
		p->n = 0;
		p->off = ++p->miss >= PTA_MISS; /* 次は別の塊に (ゲストの置いた塊は ph64 で避ける) */
		InterlockedDecrement(&u->pta_live);
		InterlockedIncrement64(&perf_pta_evict);
	}
}

/* va のページを外した後に呼ぶ。1MB までの範囲だけ (大きい領域は 1 回の重さに占める割合が小さく、置き直しの損が勝つ) */
static void pta_note(struct uproc *u, uint64_t va)
{
	if (va < 0x100000000ull || va >= 0x7ff800000000ull || !vad_track_on() || !u->busy_ok)
		return;
	uint64_t reg = va & ~0x1fffffull;
	/* 欄はどの 2MB でも使える。無ければ一番古い欄を譲らせる (番地で欄を決めていた時は、ほかの錨と 32MB ごとに取り合い、まれに置けなかった) */
	struct pt_anchor *p = NULL, *old = &u->pta[0];
	for (size_t i = 0; i < sizeof u->pta / sizeof u->pta[0]; i++) {
		if (u->pta[i].reg == reg) {
			p = &u->pta[i];
			break;
		}
		if (u->pta[i].used < old->used)
			old = &u->pta[i];
	}
	if (!p) {
		p = old;
		uint64_t ova = (uint64_t)p->va;
		if (ova) {
			p->va = 0;
			InterlockedDecrement(&u->pta_live);
			VirtualFreeEx(u->proc, (void *)(uintptr_t)ova, 0, MEM_RELEASE);
		}
		*p = (struct pt_anchor){.reg = reg};
	}
	p->used = ++u->pta_clock;
	if (p->va || p->off || ++p->n < PTA_AFTER)
		return;
	p->n = 0;
	for (uint64_t a = reg; a < reg + 0x200000; a += 0x1000) {
		if (ps_has(u->mapped, a)) {
			/*
			 * まだ空でない: 次に外した時にもう一度見る。スレッド 1 本の片付けはビューを 2 回外すので、決まった回数ごとに見ると
			 * いつも 1 回目 (まだ空でない) に当たる並びがあり、空になる 2MB をあきらめていた
			 */
			p->n = PTA_AFTER - 1;
			p->off = ++p->full >= PTA_FULL; /* 空にならない 2MB */
			return;
		}
	}
	/* 上の端から、ゲストのページを置いたことの無い塊を探す (予約できれば空いている) */
	for (uint64_t c = reg + 0x1f0000; c >= reg && c >= 0x10000; c -= 0x10000) {
		if (busy_hit(u, c, c + 0x10000) || ps_has(u->ph64, c))
			continue;
		void *v = VirtualAllocEx(u->proc, (void *)(uintptr_t)c, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (!v)
			continue;
		char one = 1;
		SIZE_T w;
		DWORD old;
		if (v != (void *)(uintptr_t)c || !WriteProcessMemory(u->proc, v, &one, 1, &w) ||
		    !VirtualProtectEx(u->proc, v, 0x1000, PAGE_NOACCESS, &old)) {
			VirtualFreeEx(u->proc, v, 0, MEM_RELEASE);
			break;
		}
		p->va = (LONG64)c;
		InterlockedIncrement(&u->pta_live);
		InterlockedIncrement64(&perf_pta_put);
		return;
	}
	p->off = 1;
}

/* 外側: 遅かった回 (100 µs を超えた) を、YDK_SLOWTRAP の名前の ydkproc なら輪に入れる (番地、長さ、通った道) */
static int32_t uproc_map_inner(int32_t upid, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);

/* map_cs を取る。ほかのスレッドとぶつかった初めの 5 回 (と 1024 回からの 2 の累乗の回) は記録に出す */
static void map_lock(struct uproc *u, const char *who)
{
	static volatile LONG n;
	if (TryEnterCriticalSection(&u->map_cs))
		return;
	DWORD owner = (DWORD)(uintptr_t)u->map_cs.OwningThread;
	EnterCriticalSection(&u->map_cs);
	LONG k = InterlockedIncrement(&n);
	if (k <= 5 || (k >= 1024 && !(k & (k - 1))))
		eprintf("ydkd-xnu: 帳簿の錠: %s がスレッド %lu を待った (ydkproc %s、裏の係 %ld、通算 %ld 回)\n", who,
			(unsigned long)owner, u->name[0] ? u->name : "?", (long)u->async_lane, (long)k);
}

static inline void uproc_async_drain(struct uproc *u, int32_t upid);

int32_t uproc_map(int32_t upid, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	struct uproc *u0 = get(upid);
	if (u0)
		uproc_async_drain(u0, upid);
	if ((prot & YDK_PROT_EXEC) && hostfs_gsabs_on()) {
		/* 低い番地の置き場のサイトの戻りの欄 (実行できる形で写す前に) */
		struct uproc *gu = get(upid);
		if (gu)
			gsabs_fill(gu, va, pa, size);
	}
	int32_t r = uproc_map_inner(upid, va, pa, size, prot);
	if (r == 0 && drp_any && (prot & YDK_PROT_EXEC)) {
		struct uproc *u = get(upid);
		if (u)
			dr_check_map(u, va, pa, size);
	}
	return r;
}

typedef struct {
	PVOID VirtualAddress;
	SIZE_T NumberOfBytes;
} uproc_prefetch_entry_t;
typedef BOOL(WINAPI *uproc_prefetch_fn_t)(HANDLE, ULONG_PTR, uproc_prefetch_entry_t *, ULONG);
static uproc_prefetch_fn_t uproc_prefetch_fn;
static int uproc_prefetch_mode = -1;

static int uproc_prefetch_on(void)
{
	if (uproc_prefetch_mode < 0) {
		const char *e = getenv("YDK_PREFETCH");
		uproc_prefetch_mode = e ? atoi(e) : 2;
		if (uproc_prefetch_mode > 0) {
			HMODULE k = GetModuleHandleA("kernel32.dll");
			uproc_prefetch_fn = k ? (uproc_prefetch_fn_t)(void *)GetProcAddress(k, "PrefetchVirtualMemory") : NULL;
		}
	}
	return uproc_prefetch_mode > 0 && uproc_prefetch_fn != NULL;
}

static int32_t uunmap_do(int32_t upid, uint64_t va, uint64_t size);

static int32_t uproc_map_batch_sync(struct uproc *u, int32_t upid, const struct ydk_umap_ent *ents, uint32_t n, uint32_t flags)
{
	int32_t r = 0;
	int do_pf = (flags & YDK_UMAP_F_PREFETCH) && uproc_prefetch_on();
	uproc_prefetch_entry_t pfe[128];
	ULONG_PTR npf = 0;
	int gsabs = hostfs_gsabs_on();
	for (uint32_t i = 0; i < n; i++) {
		if (ents[i].pad == YDK_UMAP_OP_UNMAP) {
			int32_t rr = uunmap_do(upid, ents[i].va, ents[i].size);
			if (rr != 0)
				r = rr;
			continue;
		}
		uint64_t va = ents[i].va, pa = ents[i].pa, size = ents[i].size;
		uint32_t prot = ents[i].prot;
		if ((prot & YDK_PROT_EXEC) && gsabs)
			gsabs_fill(u, va, pa, size);
		int32_t rr = uproc_map_inner(upid, va, pa, size, prot);
		if (rr != 0)
			r = rr;
		else {
			if (drp_any && (prot & YDK_PROT_EXEC))
				dr_check_map(u, va, pa, size);
			if (do_pf && (uproc_prefetch_mode >= 2 || !(prot & YDK_PROT_WRITE))) {
				if (npf > 0 &&
				    (uintptr_t)pfe[npf - 1].VirtualAddress + pfe[npf - 1].NumberOfBytes == (uintptr_t)va) {
					pfe[npf - 1].NumberOfBytes += (SIZE_T)size;
				} else if (npf < 128) {
					pfe[npf].VirtualAddress = (PVOID)(uintptr_t)va;
					pfe[npf].NumberOfBytes = (SIZE_T)size;
					npf++;
				}
			}
		}
	}
	if (do_pf && npf > 0)
		(void)uproc_prefetch_fn(u->proc, npf, pfe, 0);
	return r;
}

/*
 * YDK_UMAP_F_ASYNC / YDK_UMAP_F_SYNC: fork_start / file_replay の vm_fault とホスト側の MapViewOfFile3 を
 * 重ねて実行するための軽量パイプライン (2026-12-20)。初回 ASYNC 時のみワーカースレッドを起動するため、
 * 既定 (ydk_fork_pipe=0) ではスレッドを作らずオーバーヘッド 0。
 */
#define ASYNC_LANES 4
#define ASYNC_RING 512u
#define ASYNC_MASK (ASYNC_RING - 1u)
struct umap_async_lane {
	_Alignas(64) volatile LONG claimed;
	volatile LONG state; /* 0: idle, 1: active, 2: done */
	volatile uint32_t head, tail;
	volatile LONG sync_req;
	volatile LONG w_sleep, p_sleep;
	int32_t upid;
	struct uproc *u;
	uint32_t do_pf;
	int32_t err;
	HANDLE thr, wake_ev, done_ev;
	struct ydk_umap_ent ring[ASYNC_RING];
};
static struct umap_async_lane async_lanes[ASYNC_LANES];
static volatile LONG async_inited; /* 0: uninit, 1: initing, 2: ready */

static DWORD WINAPI umap_async_worker(LPVOID arg)
{
	struct umap_async_lane *l = (struct umap_async_lane *)arg;
	uproc_prefetch_entry_t pfe[128];
	uint64_t spin_lim = (uint64_t)(tsc_per_us() * 50.0);
	if (spin_lim < 20000)
		spin_lim = 20000;
	for (;;) {
		/* アイドル待ち: state == 1 になるまで短く空回りして眠る */
		uint64_t t0 = __rdtsc();
		while (__atomic_load_n(&l->state, __ATOMIC_ACQUIRE) != 1) {
			if (__rdtsc() - t0 < spin_lim) {
				_mm_pause();
				continue;
			}
			__atomic_store_n(&l->w_sleep, 1, __ATOMIC_SEQ_CST);
			if (__atomic_load_n(&l->state, __ATOMIC_SEQ_CST) != 1)
				WaitForSingleObject(l->wake_ev, INFINITE);
			__atomic_store_n(&l->w_sleep, 0, __ATOMIC_SEQ_CST);
			t0 = __rdtsc();
		}
		struct uproc *u = l->u;
		int32_t upid = l->upid;
		int gsabs = hostfs_gsabs_on();
		int pf_en = uproc_prefetch_on();
		ULONG_PTR npf = 0;
		int32_t err = 0;
		uint32_t t = l->tail;
		for (;;) {
			uint32_t h = __atomic_load_n(&l->head, __ATOMIC_ACQUIRE);
			if (t != h) {
				while (t != h) {
					const struct ydk_umap_ent *e = &l->ring[t & ASYNC_MASK];
					if (e->pad == YDK_UMAP_OP_UNMAP) {
						int32_t rr = uunmap_do(upid, e->va, e->size);
						if (rr != 0)
							err = rr;
						t++;
						continue;
					}
					uint64_t va = e->va, pa = e->pa, size = e->size;
					uint32_t prot = e->prot;
					if ((prot & YDK_PROT_EXEC) && gsabs)
						gsabs_fill(u, va, pa, size);
					int32_t rr = uproc_map_inner(upid, va, pa, size, prot);
					if (rr != 0)
						err = rr;
					else {
						if (drp_any && (prot & YDK_PROT_EXEC))
							dr_check_map(u, va, pa, size);
						if (pf_en && (uproc_prefetch_mode >= 2 || !(prot & YDK_PROT_WRITE))) {
							if (npf > 0 &&
							    (uintptr_t)pfe[npf - 1].VirtualAddress + pfe[npf - 1].NumberOfBytes == (uintptr_t)va) {
								pfe[npf - 1].NumberOfBytes += (SIZE_T)size;
							} else if (npf < 128) {
								pfe[npf].VirtualAddress = (PVOID)(uintptr_t)va;
								pfe[npf].NumberOfBytes = (SIZE_T)size;
								npf++;
							}
						}
					}
					t++;
				}
				__atomic_store_n(&l->tail, t, __ATOMIC_RELEASE);
				continue;
			}
			if (__atomic_load_n(&l->sync_req, __ATOMIC_ACQUIRE)) {
				if (__atomic_load_n(&l->head, __ATOMIC_ACQUIRE) != t)
					continue;
				break;
			}
			uint64_t w0 = __rdtsc();
			while (__atomic_load_n(&l->head, __ATOMIC_ACQUIRE) == t &&
			       !__atomic_load_n(&l->sync_req, __ATOMIC_ACQUIRE)) {
				if (__rdtsc() - w0 < spin_lim) {
					_mm_pause();
					continue;
				}
				__atomic_store_n(&l->w_sleep, 1, __ATOMIC_SEQ_CST);
				if (__atomic_load_n(&l->head, __ATOMIC_SEQ_CST) == t &&
				    !__atomic_load_n(&l->sync_req, __ATOMIC_SEQ_CST))
					WaitForSingleObject(l->wake_ev, INFINITE);
				__atomic_store_n(&l->w_sleep, 0, __ATOMIC_SEQ_CST);
				w0 = __rdtsc();
			}
		}
		if (l->do_pf && pf_en && npf > 0)
			(void)uproc_prefetch_fn(u->proc, npf, pfe, 0);
		l->err = err;
		__atomic_store_n(&l->state, 2, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&l->p_sleep, __ATOMIC_SEQ_CST))
			SetEvent(l->done_ev);
	}
	return 0;
}

static void umap_async_ensure_init(void)
{
	if (__atomic_load_n(&async_inited, __ATOMIC_ACQUIRE) == 2)
		return;
	if (InterlockedCompareExchange(&async_inited, 1, 0) == 0) {
		for (int i = 0; i < ASYNC_LANES; i++) {
			async_lanes[i].wake_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
			async_lanes[i].done_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
			async_lanes[i].thr = CreateThread(NULL, 64 * 1024, umap_async_worker, &async_lanes[i], 0, NULL);
		}
		__atomic_store_n(&async_inited, 2, __ATOMIC_RELEASE);
	} else {
		while (__atomic_load_n(&async_inited, __ATOMIC_ACQUIRE) != 2)
			_mm_pause();
	}
}

static inline void umap_async_push(struct umap_async_lane *l, const struct ydk_umap_ent *ents, uint32_t n)
{
	uint32_t off = 0;
	while (off < n) {
		uint32_t h = l->head;
		uint32_t t = __atomic_load_n(&l->tail, __ATOMIC_ACQUIRE);
		uint32_t avail = ASYNC_RING - (h - t);
		if (avail == 0) {
			_mm_pause();
			continue;
		}
		uint32_t chunk = n - off;
		if (chunk > avail)
			chunk = avail;
		for (uint32_t i = 0; i < chunk; i++)
			l->ring[(h + i) & ASYNC_MASK] = ents[off + i];
		__atomic_store_n(&l->head, h + chunk, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&l->w_sleep, __ATOMIC_SEQ_CST))
			SetEvent(l->wake_ev);
		off += chunk;
	}
}

static int32_t uproc_async_sync_u(struct uproc *u, int32_t upid, const struct ydk_umap_ent *ents, uint32_t n, uint32_t flags)
{
	AcquireSRWLockExclusive(&u->async_lock);
	LONG li = u->async_lane;
	if (li == 0) {
		ReleaseSRWLockExclusive(&u->async_lock);
		return n > 0 ? uproc_map_batch_sync(u, upid, ents, n, flags & YDK_UMAP_F_PREFETCH) : 0;
	}
	struct umap_async_lane *l = &async_lanes[li - 1];
	if (n > 0)
		umap_async_push(l, ents, n);
	l->do_pf = (flags & YDK_UMAP_F_PREFETCH) != 0;
	__atomic_store_n(&l->sync_req, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&l->w_sleep, __ATOMIC_SEQ_CST))
		SetEvent(l->wake_ev);
	uint64_t t0 = __rdtsc();
	uint64_t spin_lim = (uint64_t)(tsc_per_us() * 200.0);
	while (__atomic_load_n(&l->state, __ATOMIC_ACQUIRE) != 2) {
		if (__rdtsc() - t0 < spin_lim) {
			_mm_pause();
			continue;
		}
		__atomic_store_n(&l->p_sleep, 1, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&l->state, __ATOMIC_SEQ_CST) != 2)
			WaitForSingleObject(l->done_ev, INFINITE);
		__atomic_store_n(&l->p_sleep, 0, __ATOMIC_SEQ_CST);
		t0 = __rdtsc();
	}
	int32_t err = l->err;
	__atomic_store_n(&u->async_lane, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&l->state, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&l->claimed, 0, __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&u->async_lock);
	return err;
}

int32_t uproc_map_batch(int32_t upid, const struct ydk_umap_ent *ents, uint32_t n, uint32_t flags)
{
	struct uproc *u = get(upid);
	if (!u)
		return -1;
	if (__builtin_expect((flags & (YDK_UMAP_F_ASYNC | YDK_UMAP_F_SYNC)) == 0, 1)) {
		uproc_async_drain(u, upid);
		return uproc_map_batch_sync(u, upid, ents, n, flags);
	}
	if (flags & YDK_UMAP_F_ASYNC) {
		if (n == 0)
			return 0;
		AcquireSRWLockExclusive(&u->async_lock);
		LONG li = u->async_lane;
		struct umap_async_lane *l = NULL;
		if (li == 0) {
			umap_async_ensure_init();
			for (int i = 0; i < ASYNC_LANES; i++) {
				if (InterlockedCompareExchange(&async_lanes[i].claimed, 1, 0) == 0) {
					l = &async_lanes[i];
					l->upid = upid;
					l->u = u;
					l->head = 0;
					l->tail = 0;
					l->sync_req = 0;
					l->p_sleep = 0;
					l->do_pf = 0;
					l->err = 0;
					__atomic_store_n(&u->async_lane, i + 1, __ATOMIC_RELEASE);
					/* 最初のエントリを積んでから state=1 で起こす */
					uint32_t first = n < ASYNC_RING ? n : ASYNC_RING;
					for (uint32_t j = 0; j < first; j++)
						l->ring[j] = ents[j];
					l->head = first;
					__atomic_store_n(&l->state, 1, __ATOMIC_SEQ_CST);
					if (__atomic_load_n(&l->w_sleep, __ATOMIC_SEQ_CST))
						SetEvent(l->wake_ev);
					if (first < n)
						umap_async_push(l, ents + first, n - first);
					ReleaseSRWLockExclusive(&u->async_lock);
					return 0;
				}
			}
			/* 全レーン使用中なら同期にフォールバック */
			ReleaseSRWLockExclusive(&u->async_lock);
			return uproc_map_batch_sync(u, upid, ents, n, flags & YDK_UMAP_F_PREFETCH);
		}
		l = &async_lanes[li - 1];
		umap_async_push(l, ents, n);
		ReleaseSRWLockExclusive(&u->async_lock);
		return 0;
	}
	/* YDK_UMAP_F_SYNC */
	return uproc_async_sync_u(u, upid, ents, n, flags);
}

static int32_t uproc_map_inner(int32_t upid, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	if (!ydk_perf)
		return umap_do(upid, va, pa, size, prot);
	struct uproc *u = get(upid);
	if (!u || !slow_match(u->name))
		return umap_do(upid, va, pa, size, prot);
	/* 待っていたのか働いていたのか: このスレッドが使った CPU のサイクル (QueryThreadCycleTime) と、Windows の呼び出しの中の時間 */
	umap_path = 0;
	ULONG64 c0 = 0, c1 = 0;
	QueryThreadCycleTime(GetCurrentThread(), &c0);
	uint64_t w0 = physmem_win_tsc, t0 = __rdtsc();
	int32_t r = umap_do(upid, va, pa, size, prot);
	uint64_t dt = __rdtsc() - t0;
	QueryThreadCycleTime(GetCurrentThread(), &c1);
	double tpu = perf_tsc_per_us();
	uint64_t us = (uint64_t)((double)dt / tpu);
	InterlockedIncrement64(&slow_all_n[1]);
	InterlockedAdd64(&slow_all_tsc[1], (LONG64)dt);
	if (us > 100) {
		struct slow_ev *e = slow_put();
		e->kind = 1;
		e->cls = (uint8_t)prot;
		e->slot = 0;
		e->upid = upid;
		e->us = (uint32_t)us;
		e->p1_us = (uint32_t)((double)(c1 - c0) / tpu);
		e->p2_us = (uint32_t)((double)(physmem_win_tsc - w0) / tpu);
		e->path = umap_path;
		e->addr = va;
		e->x = size;
		e->wait_us = (uint32_t)(pa >> 12); /* 物理のページの番号 (6 GB のゲストなら 32 ビットに入る) */
	}
	return r;
}

static int32_t umap_locked(int32_t upid, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);
static int32_t umap_do(int32_t upid, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	struct uproc *u = get(upid);
	if (!u)
		return -1;
	map_lock(u, "umap");
	int32_t r = umap_locked(upid, va, pa, size, prot);
	LeaveCriticalSection(&u->map_cs);
	return r;
}
static int32_t umap_locked(int32_t upid, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	struct uproc *u = get(upid);
	if (!u)
		return -1;
	pta_evict(u, va, va + size); /* 錨 (YDK_PT_ANCHOR=1) の塊を使うなら先に返す */
	if (!u->mapped && !(u->mapped = calloc(1, sizeof *u->mapped)))
		return -1;
	/*
	 * 同じ物理ページを同じ保護で置いてあるなら何もしない (pageset.h の控え)。arch 層の同期は範囲の PTE のあるページを
	 * 全部置き直すので、変わっていないページを外して置き直していた。環境変数 YDK_UMAP_SAME=0 で前の形 (比べるため)
	 */
	static int same_on = -1;
	if (same_on < 0) {
		const char *e = getenv("YDK_UMAP_SAME");
		same_on = !(e && *e == '0');
	}
	if (same_on) {
		uint64_t o = 0;
		while (o < size) {
			uint64_t cv = ps_val(u->mapped, va + o);
			if ((cv & PS_HIB) || (cv & ~PS_VIEW_FLAGS) != PS_VAL(pa + o, prot))
				break;
			o += 0x1000;
		}
		if (o >= size) {
			InterlockedIncrement64(&perf_umap_same);
			umap_path |= UP_SAME;
			return 0;
		}
	}
	/* YDK_DSCFILL=sim: 影の本体の帯の中の、まだ埋まっていない粒に置く 4KB (穴の道)。数えて、初めてならその粒を埋めさせる */
	if (sim_on() > 0 && u->sv_sid && va < u->sv_bhi && va + size > u->sv_blo)
		sim_touch(u, va, size);
	if (sv_evict_unconfirmed(u, va, va + size)) {
		/* arch 層は影の上 (穴でない粒) に置かない約束。置くとビューの中を VirtualQueryEx で問うことになる */
		eprintf("ydkd-xnu: ydkproc %d: 共有キャッシュのビューの上に置こうとした (va %#llx size %#llx)\n", upid,
			(unsigned long long)va, (unsigned long long)size);
		return -1;
	}
	/*
	 * 1 ページずつ。今の状態が帳簿で分かっていれば問い合わせずに置く (自分の置いたビューなら外してから置く、外した後の
	 * 4KB の placeholder ならそのまま置く)。分からないか、思った状態でなかった時は physmem_map (問い合わせる形)
	 */
	if (bigview_on() && size >= 0x10000 && !(va & 0xffff) && !(size & 0xffff) && uprot_on() &&
	    (ps_val(u->mapped, va) & PS_BIG)) {
		/* 既存の PS_BIG ビューと同じ物理ページで保護だけ違う: ビュー単位で VirtualProtectEx を 1 回ずつ呼ぶ */
		int all_match = 1;
		for (uint64_t o = 0; o < size; o += 0x1000) {
			uint64_t cv = ps_val(u->mapped, va + o);
			if (!(cv & PS_BIG) || (cv & ~0xfffull) != pa + o) {
				all_match = 0;
				break;
			}
		}
		if (all_match) {
			int ok = 1;
			for (uint64_t cur = va; cur < va + size;) {
				uint64_t vsz = 0, vh = big_head(u, cur, &vsz);
				uint64_t seg_end = vh + vsz;
				if (seg_end > va + size)
					seg_end = va + size;
				if (physmem_protect_known_range(u->proc, cur, seg_end - cur, prot) != 0) {
					ok = 0;
					break;
				}
				for (uint64_t v = cur; v < seg_end; v += 0x1000)
					(void)ps_set(u->mapped, v, PS_VAL(pa + (v - va), prot) | PS_BIG);
				InterlockedAdd64(&perf_umap_prot, (LONG64)((seg_end - cur) >> 12));
				cur = seg_end;
			}
			if (ok) {
				umap_path |= UP_PROT;
				return 0;
			}
		}
	}
	if (bigview_on() && size > 0x10000 && !(va & 0xffff) && !(size & 0xffff)) {
		/* 64KB の倍数 (arch 層の ydk_bigrun=1): ビュー 1 つで置けなければ 64KB ごとに */
		umap_path |= UP_HUGE;
		if (hugeview_on()) {
			int32_t hr = huge_map_try(u, va, pa, size, prot);
			if (hr != -2)
				return hr;
		}
		InterlockedIncrement64(&perf_huge_fallback);
		int32_t r = 0;
		for (uint64_t o = 0; o < size; o += 0x10000)
			r |= umap_do(upid, va + o, pa + o, 0x10000, prot);
		return r;
	}
	if (bigview_on() && size == 0x10000 && !(va & 0xffff)) {
		umap_path |= UP_BIG;
		int32_t br = big_map_try(u, va, pa, prot);
		if (br != -2)
			return br;
	}
	int32_t r = 0;
	int ph_known = physmem_ph_known_on();
	for (uint64_t o = 0; o < size; o += 0x1000) {
		uint64_t v = va + o, p = pa + o;
		uint64_t cur = ps_val(u->mapped, v);
		if (cur & PS_HIB) {
			InterlockedDecrement(&u->mapped_hib_n);
			cur = 0;
		}
		if (cur & PS_BIG) {
			if ((cur & ~PS_BIG) == PS_VAL(p, prot)) {
				InterlockedIncrement64(&perf_umap_same);
				continue;
			}
			if ((cur & ~0xfffull) == p && physmem_protect_known(u->proc, v, prot) == 0) {
				/* 大きいビューの中の 4KB の保護だけ変える (印は残す) */
				InterlockedIncrement64(&perf_umap_prot);
				(void)ps_set(u->mapped, v, PS_VAL(p, prot) | PS_BIG);
				continue;
			}
			umap_path |= UP_SPLIT;
			if (big_split(u, v & ~0xffffull) != 0)
				r = -1;
			cur = ps_val(u->mapped, v);
		}
		int st = cur ? 2 : ps_has(u->ph, v) ? 0 : -1;
		int32_t rr = -2;
		if (st == 2 && uprot_on() && cur == PS_VAL(p, prot)) {
			InterlockedIncrement64(&perf_umap_same); /* 範囲の中の、同じものが置いてあるページ (前は置き直していた) */
			continue;
		}
		if (st == 2 && uprot_on() && (cur & ~0xfffull) == p) {
			/* 同じ物理ページで保護だけ違う (fork の写しの読むだけ、mprotect): 保護だけ変える。上げられなければ置き直す */
			rr = physmem_protect_known(u->proc, v, prot);
			umap_path |= UP_PROT;
			if (rr == 0)
				InterlockedIncrement64(&perf_umap_prot);
		}
		uint64_t base64 = v & ~0xffffull;
		unsigned k64 = (unsigned)((v >> 12) & 15);
		size_t p64i = (rr == -2 && st < 0 && ph_known && u->ph64) ? ps_find(u->ph64, base64) : SIZE_MAX;
		if (p64i != SIZE_MAX) {
			uint64_t mask = u->ph64->val[p64i];
			/* 16-bit split mask (bit 16 = 既知の 64KB placeholder): 両隣が切り出し済みか端なら 4KB ちょうどなので切り出しを省く */
			int exact4k = (mask & 0x10000ull) &&
				      ((k64 == 0 || ((mask >> (k64 - 1)) & 1)) && (k64 == 15 || ((mask >> (k64 + 1)) & 1)));
			if (exact4k) {
				rr = physmem_map_known(u->proc, v, p, prot, 0);
				umap_path |= UP_KNOWN_PH;
				if (rr == 0) {
					u->ph64->val[p64i] = mask | (1ull << k64);
					InterlockedIncrement64(&perf_umap_known_ph);
				}
			} else {
				rr = physmem_map_in_ph(u->proc, v, p, prot);
				umap_path |= UP_IN_PH;
				if (rr == 0) {
					if (mask & 0x10000ull)
						u->ph64->val[p64i] = mask | (1ull << k64);
					InterlockedIncrement64(&perf_umap_in_ph);
				}
			}
		}
		if (rr == -2 && st >= 0) {
			rr = physmem_map_known(u->proc, v, p, prot, st);
			umap_path |= st == 2 ? UP_KNOWN_VIEW : UP_KNOWN_PH;
			if (rr == 0)
				InterlockedIncrement64(st == 2 ? &perf_umap_known_view : &perf_umap_known_ph);
		}
		if (rr == -2 && st < 0 && vad_track_on() && u->busy_ok && !ps_has(u->ph64, base64) &&
		    !busy_hit(u, base64, base64 + 0x10000)) {
			rr = physmem_map_new_64k(u->proc, v, p, prot);
			if (rr == 0) {
				InterlockedIncrement64(&perf_vad_new64);
				if (u->ph64 || (u->ph64 = calloc(1, sizeof *u->ph64)))
					(void)ps_set(u->ph64, base64, 0x10000ull | (1ull << k64));
			}
		}
		if (rr == -2) {
			umap_path |= UP_ASK;
			rr = physmem_map(u->proc, v, p, 0x1000, prot);
			if (rr == 0 && ph_known && (u->ph64 || (u->ph64 = calloc(1, sizeof *u->ph64)))) {
				size_t idx64 = ps_find(u->ph64, base64);
				if (idx64 == SIZE_MAX)
					(void)ps_set(u->ph64, base64, 0);
				else if (u->ph64->val[idx64] & 0x10000ull)
					u->ph64->val[idx64] |= (1ull << k64);
			}
		}
		if (u->ph)
			ps_del(u->ph, v);
		/* 失敗しても置いたかもしれないので入れる (多めに入っているのは uunmap を Windows に回すだけ)。控えは置けた時だけ */
		if (ps_set(u->mapped, v, rr == 0 ? PS_VAL(p, prot) : 0) < 0)
			return -1;
		if (rr != 0)
			r = rr;
	}
	return r;
}

static volatile LONG64 perf_uunmap_skip, perf_uunmap_cut, perf_uunmap_known, perf_uunmap_asked;

/*
 * 環境変数 YDK_UNMAP_KNOWN=1: 帳簿で物理番地と保護を確かめた (控えのある) ページは、VirtualQueryEx で問わずに
 * UnmapViewOfFile2 だけで外す。ubench の munmap で問い合わせが 1 ページ 0.5 µs、全体の 4 分の 1 だった
 * (internal/design/perf-3.md の 19)。控えの無いページ (置くのに失敗した、保護を変えた) は前の形 (問い合わせる) で外す
 */
static int unmap_known_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_UNMAP_KNOWN");
		v = e && *e == '1';
	}
	return v;
}

/*
 * 帳簿にある 1 ページを外す (i は欄の番号)。控えがあれば問わずに外し、外した所を 4KB の placeholder として覚える。
 * 控えが無いか問わずに外せなければ、そのページだけ前の形 (問い合わせる) で外す
 */
static int32_t unmap_one(struct uproc *u, size_t i)
{
	struct pageset *s = u->mapped;
	uint64_t a = s->slot[i];
	if (s->val[i] & PS_HIB) {
		s->slot[i] = 1;
		s->val[i] = 0;
		s->n--;
		InterlockedDecrement(&u->mapped_hib_n);
		return 0;
	}
	int known = s->val[i] != 0;
	int32_t r = 0;
	if (known && physmem_unmap_known(u->proc, a) == 0) {
		if (ydk_perf)
			InterlockedIncrement64(&perf_uunmap_known);
	} else {
		known = 0;
		r = physmem_unmap(u->proc, a, 0x1000);
		if (ydk_perf)
			InterlockedIncrement64(&perf_uunmap_asked);
	}
	if (r == 0) {
		s->slot[i] = 1;
		s->val[i] = 0;
		s->n--;
		if (known && (u->ph || (u->ph = calloc(1, sizeof *u->ph))))
			(void)ps_set(u->ph, a, 1);
	}
	return r;
}

/* YDK_UNMAP_KNOWN=1 の形: [va, end) の帳簿にあるページを 1 枚ずつ外す (帳簿に無いページは置いていない) */
static int32_t unmap_known_pages(struct uproc *u, uint64_t va, uint64_t end)
{
	struct pageset *s = u->mapped;
	if (!s || !s->n || end <= va) {
		if (ydk_perf)
			InterlockedIncrement64(&perf_uunmap_skip);
		return 0;
	}
	int32_t r = 0;
	int any = 0;
	if (((end - va) >> 12) <= s->cap) {
		for (uint64_t a = va; a < end; a += 0x1000) {
			size_t i = ps_find(s, a);
			if (i == SIZE_MAX)
				continue;
			any = 1;
			if (s->val[i] & PS_BIG) {
				uint64_t skip = 0;
				if (big_unmap_or_split(u, a, va, end, &skip, &r)) {
					a = skip - 0x1000; /* ビューがまるごと範囲の中 */
					continue;
				}
				if ((i = ps_find(s, a)) == SIZE_MAX)
					continue;
			}
			r |= unmap_one(u, i);
		}
		if (!any && ydk_perf)
			InterlockedIncrement64(&perf_uunmap_skip);
		return r;
	}
	for (size_t j = 0; j < s->cap; j++) {
		uint64_t a = s->slot[j];
		if (a <= 1 || a < va || a >= end)
			continue;
		any = 1;
		if (s->val[j] & PS_BIG) {
			/* 外すのは欄を消すだけ、置き直しは今ある欄の書き換えか消すだけ (表は大きくならない) */
			uint64_t skip = 0;
			if (big_unmap_or_split(u, a, va, end, &skip, &r))
				continue;
			if (s->slot[j] != a)
				continue;
		}
		r |= unmap_one(u, j);
	}
	if (!any && ydk_perf)
		InterlockedIncrement64(&perf_uunmap_skip);
	return r;
}

static int32_t unmap_piece(struct uproc *u, uint64_t va, uint64_t end)
{
	if (end <= va) {
		if (ydk_perf)
			InterlockedIncrement64(&perf_uunmap_skip);
		return 0;
	}
	if (unmap_known_on() || bigview_on() || u->mapped_hib_n) {
		size_t n0 = u->mapped ? u->mapped->n : 0;
		int32_t kr = unmap_known_pages(u, va, end);
		if (kr == 0 && n0 && u->mapped->n != n0 && end - va <= 0x100000 && pta_on()) {
				pta_note(u, end - 0x1000);
				if ((va ^ (end - 0x1000)) >> 21)
					pta_note(u, va);
			}
		return kr;
	}
	if (!ps_range(u->mapped, va, end, 0)) {
		if (ydk_perf)
			InterlockedIncrement64(&perf_uunmap_skip);
		return 0; /* 置いたページが無い */
	}
	int32_t r = physmem_unmap(u->proc, va, end - va);
	if (r == 0) {
		/* 置いたと分かっていたビューは、外した後ちょうど 4KB の placeholder になっている (physmem_unmap の PRESERVE) */
		if (u->ph || (u->ph = calloc(1, sizeof *u->ph)))
			ps_copy_known(u->mapped, u->ph, va, end);
		ps_range(u->mapped, va, end, 1);
	}
	return r;
}

static int32_t uunmap_do(int32_t upid, uint64_t va, uint64_t size);

/* 外側: 遅かった回 (100 µs を超えた) を輪に入れる (uproc_map と同じ) */
static inline void uproc_async_drain(struct uproc *u, int32_t upid)
{
	if (__builtin_expect(__atomic_load_n(&u->async_lane, __ATOMIC_ACQUIRE) == 0, 1))
		return;
	(void)uproc_async_sync_u(u, upid, NULL, 0, YDK_UMAP_F_SYNC);
}

int32_t uproc_unmap(int32_t upid, uint64_t va, uint64_t size)
{
	struct uproc *u0 = get(upid);
	if (u0)
		uproc_async_drain(u0, upid);
	if (!ydk_perf)
		return uunmap_do(upid, va, size);
	struct uproc *u = get(upid);
	if (!u || !slow_match(u->name))
		return uunmap_do(upid, va, size);
	ULONG64 c0 = 0, c1 = 0;
	QueryThreadCycleTime(GetCurrentThread(), &c0);
	uint64_t w0 = physmem_win_tsc, t0 = __rdtsc();
	int32_t r = uunmap_do(upid, va, size);
	uint64_t dt = __rdtsc() - t0;
	QueryThreadCycleTime(GetCurrentThread(), &c1);
	double tpu = perf_tsc_per_us();
	uint64_t us = (uint64_t)((double)dt / tpu);
	InterlockedIncrement64(&slow_all_n[2]);
	InterlockedAdd64(&slow_all_tsc[2], (LONG64)dt);
	if (us > 100) {
		struct slow_ev *e = slow_put();
		e->kind = 2;
		e->cls = 0;
		e->slot = 0;
		e->upid = upid;
		e->us = (uint32_t)us;
		e->p1_us = (uint32_t)((double)(c1 - c0) / tpu);
		e->p2_us = (uint32_t)((double)(physmem_win_tsc - w0) / tpu);
		e->path = 0;
		e->addr = va;
		e->x = size;
		e->wait_us = 0;
	}
	return r;
}

static int32_t uunmap_locked(int32_t upid, uint64_t va, uint64_t size);
static int32_t uunmap_do(int32_t upid, uint64_t va, uint64_t size)
{
	struct uproc *u = get(upid);
	if (!u)
		return -1;
	map_lock(u, "uunmap");
	int32_t r = uunmap_locked(upid, va, size);
	LeaveCriticalSection(&u->map_cs);
	return r;
}
static int32_t uunmap_locked(int32_t upid, uint64_t va, uint64_t size)
{
	struct uproc *u = get(upid);
	if (!u)
		return -1;
	uint64_t end = va + size;
	if (!u->nsv)
		return unmap_piece(u, va, end);
	/* 使い回しで持ち越した未確定の影ビューが [va, end) に掛かっていれば MEM_FREE へ戻す (確定済みは残す) */
	if (u->warm_unconfirmed)
		(void)sv_evict_unconfirmed(u, va, end);
	/* 影のビューの所を除いて外す (ビューの中は 4KB のページを置いていない) */
	AcquireSRWLockShared(&u->sv_lock);
	int32_t r = 0;
	uint64_t a = va;
	for (size_t i = sv_first(u, va); i < u->nsv && u->sv[i].lo < end; i++) {
		if (ydk_perf)
			InterlockedIncrement64(&perf_uunmap_cut);
		if (u->sv[i].lo > a)
			r |= unmap_piece(u, a, u->sv[i].lo);
		if (u->sv[i].hi > a)
			a = u->sv[i].hi;
	}
	if (a < end)
		r |= unmap_piece(u, a, end);
	ReleaseSRWLockShared(&u->sv_lock);
	return r;
}

/*
 * ydkproc の中で空いていない範囲 (host ops 版 13 の ubusy)。となり合うものはまとめる。割り当ての単位 (64KB) に広げる:
 * Windows の割り当ての終わりが 64KB の境でないと (例: 32MB + 4KB の予約)、同じ 64KB の残りは MEM_FREE でも placeholder
 * を作れず、ゲストがそこを使うと umap が失敗して panic した (「user map failed ... va 0x7ff5fffe1000」)。
 * 影のビューは問わずに飛ばす (Windows の物ではない)
 */
int32_t uproc_busy(int32_t upid, uint64_t *ranges, uint32_t max)
{
	struct uproc *u = get(upid);
	if (!u)
		return -1;
	uproc_async_drain(u, upid);
	if (vad_track_on() && u->busy_ok) {
		uint32_t n = (uint32_t)u->nbusy < max ? (uint32_t)u->nbusy : max;
		for (uint32_t i = 0; i < n; i++) {
			ranges[2 * i] = u->busy_lo[i];
			ranges[2 * i + 1] = u->busy_hi[i];
		}
		InterlockedIncrement64(&perf_vad_busy_hit);
		return (int32_t)n;
	}
	uint32_t n = 0;
	uint64_t a = 0x10000;
	MEMORY_BASIC_INFORMATION m;
	AcquireSRWLockShared(&u->sv_lock);
	for (;;) {
		size_t vi = u->nsv ? sv_first(u, a) : 0;
		if (vi < u->nsv && u->sv[vi].lo <= a) {
			a = u->sv[vi].hi;
			continue;
		}
		if (a >= 0x800000000000ull || vq(VQ_BUSY, u->proc, a, &m) != sizeof m)
			break;
		uint64_t b = (uint64_t)(uintptr_t)m.BaseAddress & ~0xffffull;
		uint64_t e = ((uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize + 0xffff) & ~0xffffull;
		if (m.State != MEM_FREE) {
			if (n && ranges[2 * n - 1] >= b)
				ranges[2 * n - 1] = e;
			else if (n < max) {
				ranges[2 * n] = b;
				ranges[2 * n + 1] = e;
				n++;
			}
		}
		if (e <= a)
			break;
		a = e;
	}
	ReleaseSRWLockShared(&u->sv_lock);
	return (int32_t)n;
}

/* ydkproc の [va, va + size) がすべて空いていれば 0、何かあれば 1、upid が無ければ -1 (host ops 版 12 の ufree) */
int32_t uproc_range_free(int32_t upid, uint64_t va, uint64_t size)
{
	struct uproc *u = get(upid);
	if (!u)
		return -1;
	uproc_async_drain(u, upid);
	uint64_t end = va + size;
	if (sv_evict_unconfirmed(u, va, end))
		return 1;
	while (va < end) {
		MEMORY_BASIC_INFORMATION m;
		if (vq(VQ_RANGE_FREE, u->proc, va, &m) != sizeof m)
			return 1; /* ユーザーの番地の外 */
		if (m.State != MEM_FREE)
			return 1;
		uint64_t next = (uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize;
		if (next <= va)
			return 1;
		va = next;
	}
	return 0;
}

static int32_t uprotect_locked(struct uproc *u, uint64_t va, uint64_t size, uint32_t prot);
int32_t uproc_protect(int32_t upid, uint64_t va, uint64_t size, uint32_t prot)
{
	struct uproc *u = get(upid);
	if (!u)
		return -1;
	uproc_async_drain(u, upid);
	map_lock(u, "uprotect");
	int32_t r = uprotect_locked(u, va, size, prot);
	LeaveCriticalSection(&u->map_cs);
	return r;
}
static int32_t uprotect_locked(struct uproc *u, uint64_t va, uint64_t size, uint32_t prot)
{
	if (!u->mapped || u->mapped->n == 0 || size == 0)
		return 0;
	/*
	 * pmap_protect_options (保護を下げる側のみ) の 1 hostcall 高速経路:
	 * prot を keep_mask として u->mapped の既存ビューに newp = oldp & prot を適用する。
	 * PS_BIG ビューは割らずに連続区間を 1 回の VirtualProtectEx で更新し、未マップ領域は飛ばす。
	 * 失敗時は -2 を返し、呼ぶ側が従来の user_sync_range にフォールバックする
	 */
	struct pageset *s = u->mapped;
	uint64_t end = va + size;
	if (((end - va) >> 12) <= s->cap) {
		for (uint64_t a = va; a < end; a += 0x1000) {
			size_t idx = ps_find(s, a);
			if (idx == SIZE_MAX)
				continue;
			uint64_t cur = s->val[idx];
			if (!cur)
				continue;
			uint32_t oldp = (uint32_t)(cur & 7);
			uint32_t newp = oldp & prot;
			if (newp == oldp)
				continue;
			if (cur & PS_HIB) {
				s->val[idx] = PS_VAL(cur & ~0xfffull, newp) | PS_HIB;
				continue;
			}
			if (cur & PS_BIG) {
				uint64_t vsz = 0, vh = big_head(u, a, &vsz);
				uint64_t limit = vh + vsz;
				if (limit > end)
					limit = end;
				uint64_t run_end = a + 0x1000;
				while (run_end < limit) {
					uint64_t nv = ps_val(s, run_end);
					if (!(nv & PS_BIG) || ((uint32_t)(nv & 7) & prot) != newp)
						break;
					run_end += 0x1000;
				}
				if (physmem_protect_known_range(u->proc, a, run_end - a, newp) != 0)
					return -2;
				for (uint64_t v = a; v < run_end; v += 0x1000) {
					size_t vi = ps_find(s, v);
					if (vi != SIZE_MAX)
						s->val[vi] = PS_VAL(s->val[vi] & ~0xfffull, newp) | PS_BIG;
				}
				InterlockedAdd64(&perf_umap_prot, (LONG64)((run_end - a) >> 12));
				a = run_end - 0x1000;
				continue;
			}
			if (physmem_protect_known(u->proc, a, newp) != 0)
				return -2;
			s->val[idx] = PS_VAL(cur & ~0xfffull, newp);
			InterlockedIncrement64(&perf_umap_prot);
		}
		return 0;
	}
	for (size_t j = 0; j < s->cap; j++) {
		uint64_t a = s->slot[j];
		if (a <= 1 || a < va || a >= end)
			continue;
		uint64_t cur = s->val[j];
		if (!cur)
			continue;
		uint32_t oldp = (uint32_t)(cur & 7);
		uint32_t newp = oldp & prot;
		if (newp == oldp)
			continue;
		if (cur & PS_HIB) {
			s->val[j] = PS_VAL(cur & ~0xfffull, newp) | PS_HIB;
			continue;
		}
		if (physmem_protect_known(u->proc, a, newp) != 0)
			return -2;
		s->val[j] = PS_VAL(cur & ~0xfffull, newp) | (cur & PS_VIEW_FLAGS);
		InterlockedIncrement64(&perf_umap_prot);
	}
	return 0;
}

/*
 * 影のビューを置く (host ops 版 24 の ushadow_sync)。internal/design/shared-cache-view.md の「置く時」と「穴にする手順」。
 * 塊 (既定 64MB。環境変数 YDK_DSCVIEW_CHUNK_MB) ごとに、今あるビューを外し (placeholder に戻す)、穴でない粒の並びごとに
 * placeholder を 1 つにそろえて区画のビューで置き換える。Windows が使っている粒、そろえられなかった並びは holes に足す
 */
typedef PVOID(WINAPI *sv_VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *sv_MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *sv_UnmapViewOfFile2_t)(HANDLE, PVOID, ULONG);
static sv_VirtualAlloc2_t sv_va2;
static sv_MapViewOfFile3_t sv_mv3;
static sv_UnmapViewOfFile2_t sv_uv2;
static uint64_t sv_chunk;
static volatile LONG64 perf_sv_place_n, perf_sv_place_tsc, perf_sv_unmap_n, perf_sv_unmap_tsc, perf_sv_fail, perf_sv_busy,
	perf_sv_sync_n, perf_sv_sync_tsc;

#define SV_GRAN (1ull << YDK_SHADOW_GRAN_SHIFT)
#define HOLE(h, g) (((h)[(g) >> 3] >> ((g) & 7)) & 1)

/* 穴の印を立てる。新しく立てた数を *nn に足す (arch 層はその分の PTE のあるページを写し直す) */
static void set_hole(uint8_t *h, uint32_t g, uint32_t *nn)
{
	if (!HOLE(h, g)) {
		h[g >> 3] |= (uint8_t)(1u << (g & 7));
		(*nn)++;
	}
}

static int sv_init(void)
{
	if (sv_mv3)
		return 0;
	HMODULE k = GetModuleHandleA("kernelbase.dll");
	sv_va2 = (sv_VirtualAlloc2_t)(void *)GetProcAddress(k, "VirtualAlloc2");
	sv_uv2 = (sv_UnmapViewOfFile2_t)(void *)GetProcAddress(k, "UnmapViewOfFile2");
	const char *e = getenv("YDK_DSCVIEW_CHUNK_MB");
	uint64_t mb = e && atoi(e) > 0 ? (uint64_t)atoi(e) : 64;
	/*
	 * arch 層の遅延の置きの単位 (shadow_ydk.c の SH_UNIT、mapping の頭から 64MB ごと) が塊をちょうど含むように、塊は
	 * 64MB を割り切る 2 の冪に限る (含まないと、単位を置く時に隣の単位まで置かれ、arch 層の印とずれる)
	 */
	if (mb > 64 || (mb & (mb - 1))) {
		eprintf("ydkd-xnu: YDK_DSCVIEW_CHUNK_MB=%llu は 64 を割り切る 2 の冪でないので 64 にする\n", (unsigned long long)mb);
		mb = 64;
	}
	sv_chunk = mb << 20;
	sv_mv3 = (sv_MapViewOfFile3_t)(void *)GetProcAddress(k, "MapViewOfFile3");
	return sv_va2 && sv_uv2 && sv_mv3 ? 0 : -1;
}


/*
 * --- 低い番地の置き場 (gsabs.h。環境変数 YDK_GS_ABS=1) ---
 * ydkproc の準備の後に、hostfs の区画 (欄とトランポリン) を同じ番地 (GSABS_TPTR) に読むだけと実行で写し、戻りの欄
 * (GSABS_RCELL) を取っておく (コミットは書く時にページごと)。そのページを実行できる形で写す前 (uproc_map、uproc_protect) に、
 * ページの中のサイトの戻りの欄 (サイトの番地 + 命令の長さ) を書く
 */
static volatile LONG64 perf_gsabs_fill, perf_gsabs_cells, perf_gsabs_nomap;

static void gsabs_setup(struct uproc *u)
{
	u->gsabs_ok = 0;
	void *sec = hostfs_gsabs_section();
	if (!sec)
		return;
	if (sv_init() < 0) {
		eprintf("ydkd-xnu: 低い番地の置き場: MapViewOfFile3 が無い\n");
		return;
	}
	void *v = sv_mv3((HANDLE)sec, u->proc, (PVOID)(uintptr_t)GSABS_TPTR, 0, (SIZE_T)GSABS_MAP_SIZE, 0, PAGE_EXECUTE_READ, NULL, 0);
	void *rc = v ? VirtualAllocEx(u->proc, (LPVOID)(uintptr_t)GSABS_RCELL, (SIZE_T)GSABS_RCELL_SIZE, MEM_RESERVE, PAGE_READWRITE) : NULL;
	if (v != (void *)(uintptr_t)GSABS_TPTR || rc != (void *)(uintptr_t)GSABS_RCELL) {
		/* 置けないプロセスでサイトを踏むと SIGSEGV になる (黙って違う所へは飛ばない) */
		eprintf("ydkd-xnu: 低い番地の置き場を ydkproc %d に置けない (区画 %p、戻りの欄 %p、err=%lu)\n", (int)(u - up), v, rc,
			GetLastError());
		return;
	}
	u->gsabs_ok = 1;
}

/* va (pa を置く、size バイト) のページのサイトの戻りの欄を書く。ページを実行できる形で写す前に呼ぶ */
static void gsabs_fill(struct uproc *u, uint64_t va, uint64_t pa, uint64_t size)
{
	for (uint64_t o = 0; o < size; o += 4096) {
		/* 1 ページに置けるサイトは 4096 / 7 = 585 か所まで */
		uint16_t off[586];
		uint32_t id[586];
		uint8_t len[586];
		int n = hostfs_gsabs_sites(pa + o, off, id, len, 586);
		if (n <= 0)
			continue;
		InterlockedIncrement64(&perf_gsabs_fill);
		if (!u->gsabs_ok) {
			InterlockedIncrement64(&perf_gsabs_nomap);
			continue;
		}
		/* id は同じページの中では続くことが多い: 続く並びごとに 1 回書く */
		for (int i = 0; i < n;) {
			int j = i + 1;
			while (j < n && id[j] == id[j - 1] + 1 && j - i < 64)
				j++;
			uint64_t cells[64];
			for (int k = i; k < j; k++)
				cells[k - i] = va + o + off[k] + len[k];
			uint64_t lo = GSABS_RCELL + 8ull * id[i], hi = lo + 8ull * (uint64_t)(j - i);
			for (uint64_t pg = lo & ~0xfffull; pg < hi; pg += 4096) {
				uint32_t b = (uint32_t)((pg - GSABS_RCELL) >> 12);
				if (!_bittest(&u->gsabs_commit[b >> 5], b & 31)) {
					if (!VirtualAllocEx(u->proc, (LPVOID)(uintptr_t)pg, 4096, MEM_COMMIT, PAGE_READWRITE))
						eprintf("ydkd-xnu: 低い番地の置き場: 戻りの欄をコミットできない (ydkproc %d、%#llx、err=%lu)\n",
							(int)(u - up), (unsigned long long)pg, GetLastError());
					_interlockedbittestandset(&u->gsabs_commit[b >> 5], b & 31);
				}
			}
			SIZE_T w = 0;
			if (!WriteProcessMemory(u->proc, (LPVOID)(uintptr_t)lo, cells, (SIZE_T)(hi - lo), &w) || w != hi - lo)
				eprintf("ydkd-xnu: 低い番地の置き場: 戻りの欄を書けない (ydkproc %d、id %u、err=%lu)\n", (int)(u - up), id[i],
					GetLastError());
			InterlockedAdd64(&perf_gsabs_cells, j - i);
			i = j;
		}
	}
}

void uproc_gsabs_perf(void)
{
	if (perf_gsabs_fill || perf_gsabs_nomap)
		eprintf("ydkd-xnu: perf: 低い番地の置き場: サイトのあるページを写した %lld 回、戻りの欄を書いた %lld 個、置き場の無い ydkproc "
			"%lld 回\n",
			(long long)perf_gsabs_fill, (long long)perf_gsabs_cells, (long long)perf_gsabs_nomap);
}

/* ビューの表に足す (sv_lock を排他で持って) */
static int sv_add(struct uproc *u, uint64_t lo, uint64_t hi, HANDLE sec, uint64_t foff, DWORD prot)
{
	if (u->nsv == u->capsv) {
		size_t c = u->capsv ? u->capsv * 2 : 64;
		struct sview *n = realloc(u->sv, c * sizeof *n);
		if (!n)
			return -1;
		u->sv = n;
		u->capsv = c;
	}
	size_t i = sv_first(u, lo);
	memmove(&u->sv[i + 1], &u->sv[i], (u->nsv - i) * sizeof *u->sv);
	u->sv[i].lo = lo;
	u->sv[i].hi = hi;
	u->sv[i].sec = sec;
	u->sv[i].foff = foff;
	u->sv[i].prot = prot;
	u->sv[i].confirmed = 1;
	u->sv[i].hib = 0;
	u->nsv++;
	return 0;
}

/*
 * 環境変数 YDK_DSCWS=1 (shadow.h の shadow_ws_*): 影のビュー [lo, hi) の作業セットに入っているページ (Valid) に印を付ける。
 * ファイルのビューは触ったページだけが Valid になる (隣は入らない。exp/e16-ws-cluster)。sv_lock を持って (外す前は排他、
 * なめる時は共有) 呼ぶ。Valid の数を返す
 */
static volatile LONG64 ws_unmap_n, ws_unmap_tsc, ws_destroy_n, ws_destroy_tsc;

static uint64_t ws_scan_view(struct uproc *u, uint64_t lo, uint64_t hi, int now)
{
	const uint64_t step = 16384; /* 64MB ずつ */
	static __thread PSAPI_WORKING_SET_EX_INFORMATION *w;
	if (!w && !(w = malloc(step * sizeof *w)))
		return 0;
	uint64_t nv = 0;
	for (uint64_t a = lo; a < hi; a += step << 12) {
		uint64_t n = (hi - a) >> 12 < step ? (hi - a) >> 12 : step;
		for (uint64_t i = 0; i < n; i++)
			w[i].VirtualAddress = (void *)(uintptr_t)(a + (i << 12));
		if (!QueryWorkingSetEx(u->proc, w, (DWORD)(n * sizeof *w)))
			break;
		for (uint64_t i = 0; i < n; i++)
			if (w[i].VirtualAttributes.Flags & 1) {
				shadow_ws_mark(u->sv_sid, a + (i << 12) - u->sv_slide, now);
				nv++;
			}
	}
	return nv;
}

/* ydkproc 1 つの影のビューを全部なめる。並び 1 本ずつ sv_lock を共有で取る */
static uint64_t ws_scan_proc(struct uproc *u, int now)
{
	uint64_t a = 0, nv = 0;
	for (;;) {
		AcquireSRWLockShared(&u->sv_lock);
		size_t i = sv_first(u, a);
		if (i >= u->nsv) {
			ReleaseSRWLockShared(&u->sv_lock);
			break;
		}
		uint64_t lo = u->sv[i].lo, hi = u->sv[i].hi;
		if (!u->sv[i].hib)
			nv += ws_scan_view(u, lo, hi, now);
		ReleaseSRWLockShared(&u->sv_lock);
		a = hi;
	}
	return nv;
}

/* uproc_destroy から、ydkproc を終わらせる前に (今まで に足す) */
static void ws_destroy_scan(struct uproc *u)
{
	if (!shadow_ws_on() || !u->nsv)
		return;
	uint64_t w0 = __rdtsc();
	ws_scan_proc(u, 0);
	InterlockedIncrement64(&ws_destroy_n);
	InterlockedAdd64(&ws_destroy_tsc, (LONG64)(__rdtsc() - w0));
}

/*
 * 入力の項目 W<label> (hostinput.c): 今 生きている全部の ydkproc の影のビューをなめて、今 と 今まで を出す。項目ごとに
 * uproc_rw を共有で取る (作る / 消すを長く止めない)
 */
void uproc_dscws_scan(const char *label)
{
	if (!shadow_ws_on()) {
		eprintf("ydkd-xnu: 影の触った量: YDK_DSCWS=1 でないので数えていない\n");
		return;
	}
	uint64_t t0 = __rdtsc();
	shadow_ws_now_clear();
	uint64_t nv = 0, np = 0, npv = 0;
	for (int32_t id = 1; id <= MAX_UPROC; id++) {
		uproc_lock_shared();
		struct uproc *u = get(id);
		if (u) {
			np++;
			if (u->nsv) {
				npv++;
				nv += ws_scan_proc(u, 1);
			}
		}
		uproc_unlock_shared();
	}
	double tpu = tsc_per_us();
	eprintf("ydkd-xnu: 影の触った量 [%s]: ydkproc %llu (影のビューのあるもの %llu)、ビューの中の Valid 延べ %llu ページ (%.0f MB)、"
		"なめた %.0f ms。外す前になめた %lld 回 (%.0f ms)、消す前になめた %lld 回 (%.0f ms)\n", label, (unsigned long long)np,
		(unsigned long long)npv, (unsigned long long)nv, (double)nv / 256.0, (double)(__rdtsc() - t0) / tpu / 1000.0,
		(long long)ws_unmap_n, (double)ws_unmap_tsc / tpu / 1000.0, (long long)ws_destroy_n, (double)ws_destroy_tsc / tpu / 1000.0);
	shadow_ws_report(label, 1);
}

/*
 * YDK_PERF: 区切りの印 (perf_mark) ごとに、名前ごとの積み上げ (消したものと生きているもの) を 1 行ずつ出す。区間の差を名前
 * ごとに取って、区間の重さが打っているアプリのものか、裏で起きて消えるプロセスのものかを分ける (exp/stage3/namedelta.py)。
 * 欄はタブ区切り: 名前、PF の読み / 書き / 実行、int3、トラップのカーネルの ms、速い syscall の回数と kern-ms、ydkproc の
 * CPU の user / kern ms、作った数
 */
/*
 * 輪に溜めた遅い取り決め (YDK_SLOWTRAP) を、前に出した所から今までの分だけ出す。区切りの印の時 (入力のスレッド) に呼ぶので、
 * 取り決めの道を遅くしない。label は今入れた印で、出すのはその前の区間の分。行の頭の ms は今からさかのぼった時刻
 */
static void slow_dump(const char *label)
{
	LONG w = slow_w;
	if (w == slow_r) {
		/* 遅い回が無い区間でも、分母の行は出す (区間の差を取るため) */
		if (slow_name && slow_name[0])
			eprintf("ydkd-xnu: 遅い取り決めの分母 (%s まで、%s): umap %lld 回 / %.1f ms、uunmap %lld 回 / %.1f ms\n", label, slow_name,
				(long long)slow_all_n[1], (double)slow_all_tsc[1] / perf_tsc_per_us() / 1000.0, (long long)slow_all_n[2],
				(double)slow_all_tsc[2] / perf_tsc_per_us() / 1000.0);
		return;
	}
	if ((uint32_t)(w - slow_r) > SLOW_N) {
		eprintf("ydkd-xnu: 遅い取り決め: 輪があふれた (%ld 件のうち古い %ld 件は無い)\n", (long)(w - slow_r), (long)(w - slow_r - SLOW_N));
		slow_r = w - SLOW_N;
	}
	double tpu = perf_tsc_per_us();
	uint64_t now = __rdtsc();
	static const char *const kn[] = {"トラップ", "umap", "uunmap"};
	for (LONG i = slow_r; i != w; i++) {
		const struct slow_ev *e = &slow_ring[(uint32_t)i & (SLOW_N - 1)];
		double ago = (double)(now - e->tsc) / tpu / 1000.0;
		if (e->kind == 0)
			eprintf("ydkd-xnu: 遅い %s (%s の前 %.1f ms) upid %d 枠 %u 種類 %s 番地 %#llx rip %#llx: カーネル %u µs、渡すまで %u µs、"
				"再開 TSD %u / 読み %u / 書き %u µs%s\n", kn[0], label, ago, e->upid, e->slot,
				e->cls < TC_N ? tc_names[e->cls] : "?", (unsigned long long)e->addr, (unsigned long long)e->x, e->us, e->wait_us,
				e->p1_us, e->p2_us, e->p3_us, e->same ? " (そのまま)" : "");
		else
			eprintf("ydkd-xnu: 遅い %s (%s の前 %.1f ms) upid %d 番地 %#llx 長さ %#llx: %u µs、道 %#x、CPU %u µs、Windows の中 %u µs、"
				"物理 %#llx 保護 %u\n", kn[e->kind < 3 ? e->kind : 1], label, ago, e->upid, (unsigned long long)e->addr,
				(unsigned long long)e->x, e->us, e->path, e->p1_us, e->p2_us, (unsigned long long)e->wait_us << 12, e->cls);
	}
	eprintf("ydkd-xnu: 遅い取り決めの分母 (%s まで、%s): umap %lld 回 / %.1f ms、uunmap %lld 回 / %.1f ms\n", label,
		slow_name ? slow_name : "", (long long)slow_all_n[1], (double)slow_all_tsc[1] / tpu / 1000.0, (long long)slow_all_n[2],
		(double)slow_all_tsc[2] / tpu / 1000.0);
	slow_r = w;
}

void uproc_names_mark(const char *label)
{
	static struct pname tab[PERF_NAMES];
	static SRWLOCK mark_lock = SRWLOCK_INIT;
	AcquireSRWLockExclusive(&mark_lock);
	slow_dump(label);
	AcquireSRWLockShared(&pname_lock);
	memcpy(tab, pnames, sizeof tab);
	ReleaseSRWLockShared(&pname_lock);
	uproc_lock_shared();
	for (int32_t id = 1; id <= MAX_UPROC; id++) {
		struct uproc *u = &up[id];
		if (u->used == UP_READY)
			perf_fold(u, pname_get(tab, u->name[0] ? u->name : "?"), 1);
	}
	uproc_unlock_shared();
	double tpm = tsc_per_us() * 1000.0;
	for (int i = 0; i < PERF_NAMES && tab[i].name[0]; i++) {
		struct pname *p = &tab[i];
		/* 表があふれた分は最後の欄にまとまる (pname_get)。名前は最初に入ったものなので「(ほか)」と出す */
		const char *nm = i == PERF_NAMES - 1 ? "(ほか)" : p->name;
		/*
		 * 13〜18 欄は枠 1 (主スレッド) の分: user ms、kernel ms、トラップの回数と ms、速い syscall の回数と ms。19〜22 欄 (12-12) は
		 * その内訳: トラップの受け取り待ち ms と XNU の中 ms、速い syscall の受け取り待ち ms と XNU の中 ms (残りが戻り)
		 */
		eprintf("ydkd-xnu: perf-name\t%s\t%s\t%llu\t%llu\t%llu\t%llu\t%.1f\t%llu\t%.1f\t%.0f\t%.0f\t%llu\t%.0f\t%.0f\t%llu\t%.1f\t%llu\t%.1f"
			"\t%.1f\t%.1f\t%.1f\t%.1f\n",
			label, nm, (unsigned long long)p->tc[TC_PF_R], (unsigned long long)p->tc[TC_PF_W], (unsigned long long)p->tc[TC_PF_X],
			(unsigned long long)p->tc[TC_INT3], (double)p->kern / tpm, (unsigned long long)p->fast_n,
			(double)p->fast_kern / tpm, p->cpu_user, p->cpu_kern, (unsigned long long)p->nproc, p->m_user, p->m_kern,
			(unsigned long long)p->m_trap_n, (double)p->m_trap_tsc / tpm, (unsigned long long)p->m_fast_n,
			(double)p->m_fast_tsc / tpm, (double)p->m_trap_wait / tpm, (double)p->m_trap_kern / tpm, (double)p->m_fast_wait / tpm,
			(double)p->m_fast_kern / tpm);
	}
	ReleaseSRWLockExclusive(&mark_lock);
}

/*
 * 調べるため (入力の項目 K<名前>): 名前の合う ydkproc の枠ごとに、状態と、最後に渡した時 (syscall の速い経路やトラップ) の
 * ユーザーのレジスタ (枠の regs) から rbp の鎖を ReadProcessMemory でたどって出す。アプリを閉じる時に何を待っているかを
 * 見るため (decisions-2026-12-04.md の「アプリを閉じる区間」)。tools/perf/chainsym.py が「呼び出しの鎖:」を記号に引く。
 * 走っている枠 (user) の regs は前に渡した時のもので、今の場所ではない。rax は渡した時の syscall の番号
 */
void uproc_chain_dump(const char *want)
{
	static const char *const sn[] = {"free", "user", "pending", "kernel", "stopped"};
	int found = 0;
	for (int32_t id = 1; id <= MAX_UPROC; id++) {
		uproc_lock_shared();
		struct uproc *u = get(id);
		if (u && u->name[0] && !strcmp(u->name, want)) {
			found++;
			for (int t = 1; t <= u->slot_hi && t < YDK_USLOTS; t++) {
				if (!u->th[t])
					continue;
				struct ydk_uslot *s = &u->sh->slot[t];
				struct ydk_uregs r = s->regs;
				int st = s->state;
				char chain[17 * 20];
				int cn = snprintf(chain, sizeof chain, "%#llx", (unsigned long long)r.rip);
				uint64_t fp = r.gpr[5];
				for (int k = 0; k < 16 && cn < (int)sizeof chain - 24; k++) {
					uint64_t f[2] = {0, 0};
					SIZE_T got = 0;
					if (!fp || (fp & 7) || !ReadProcessMemory(u->proc, (void *)(uintptr_t)fp, f, sizeof f, &got) ||
					    got != sizeof f || !f[1])
						break;
					cn += snprintf(chain + cn, sizeof chain - (size_t)cn, " %#llx", (unsigned long long)f[1]);
					if (f[0] <= fp)
						break;
					fp = f[0];
				}
				/* 信じてよいのは syscall で渡して (速い経路は全部のレジスタを書く) まだ答えを待っている枠だけ。フォルトはレジスタを後で取る形 (rip だけ) */
				int ok = s->kind == YDK_UEV_SYSCALL && (st == US_PENDING || st == US_KERNEL);
				eprintf("ydkd-xnu: 鎖 ydkproc %d (%s) 枠 %d %s kind %u ok %d rax %#llx rsp %#llx 呼び出しの鎖: %s\n", id, u->name,
					t, st >= 0 && st <= 4 ? sn[st] : "?", s->kind, ok, (unsigned long long)r.gpr[0],
					(unsigned long long)r.gpr[4], chain);
			}
		}
		uproc_unlock_shared();
	}
	if (!found)
		eprintf("ydkd-xnu: 鎖: 名前 %s の ydkproc が無い\n", want);
}

/*
 * 調べ (入力の項目 X<名前>。12-11、Safari を開く時の user mode の CPU が本物の 2.6 倍だった訳を見る): その名前の ydkproc が新しくできるのを
 * 待ち (15 秒まで)、YDK_PROF_MS (既定 4000) ms の間、YDK_PROF_US (既定 1000) µs おきに主スレッド (枠 1) を SuspendThread で本当に止めて、
 * rip と rbp の鎖 (16 段まで) を取る。ゲストの sample は XNU が最後に見たレジスタ (trap の時) しか見えないので使えない。
 * 枠が user でない (trap か syscall の答えを待っている) 時は「K <kind> <state>」と、枠の regs の鎖 (syscall なら正しい) を書く。
 * 結果は YDK_PROF_OUT (Windows のフォルダ。既定は今のフォルダ) の prof-<名前>.txt (見本ごとに 1 行) と prof-<名前>.addrs (番地の一覧。
 * ゲストで `atos -p <pid> -f` に渡す)
 */
#define PROF_STK 16
struct prof_arg {
	char name[64];
};

/*
 * 見本の番地を含む Mach-O (12-15、xpcproxy_sim の dyld_sim): 番地のページから前へ 4KB ずつ 16 MB まで MH_MAGIC_64 を探し、
 * 見つけた先頭の番地、名前 (LC_ID_DYLIB / LC_ID_DYLINKER)、UUID を覚える。終わりに「B 先頭 UUID 名前」の行で書く
 * (ゲストで `atos -o <ファイル> -l <先頭>` に渡す。プロセスが消えた後でも引ける)
 */
#define PROF_IMG 32
struct prof_img {
	uint64_t base, lo, hi; /* lo / hi: この像に入ると分かった番地の範囲 (探し直しを省く) */
	uint8_t uuid[16];
	char name[160];
};

static int prof_img_find(HANDLE proc, struct prof_img *im, int *nim, uint64_t a)
{
	for (int i = 0; i < *nim; i++)
		if (a >= im[i].lo && a <= im[i].hi)
			return i;
	uint64_t pg = a & ~0xfffull;
	for (int k = 0; k < 4096 && pg; k++, pg -= 0x1000) {
		uint32_t mh[8];
		SIZE_T got = 0;
		if (!ReadProcessMemory(proc, (void *)(uintptr_t)pg, mh, sizeof mh, &got) || got != sizeof mh)
			continue;
		if (mh[0] != 0xfeedfacfu)
			continue;
		for (int i = 0; i < *nim; i++)
			if (im[i].base == pg) {
				if (a < im[i].lo)
					im[i].lo = a;
				if (a > im[i].hi)
					im[i].hi = a;
				return i;
			}
		if (*nim >= PROF_IMG)
			return -1;
		struct prof_img *m = &im[(*nim)++];
		memset(m, 0, sizeof *m);
		m->base = pg;
		m->lo = m->hi = a;
		uint32_t ncmds = mh[4], sz = mh[5];
		if (sz > 0x10000)
			sz = 0x10000;
		uint8_t *lc = malloc(sz);
		if (lc && ReadProcessMemory(proc, (void *)(uintptr_t)(pg + 32), lc, sz, &got) && got == sz) {
			uint32_t off = 0;
			for (uint32_t c = 0; c < ncmds && off + 8 <= sz; c++) {
				uint32_t cmd = *(uint32_t *)(lc + off), csz = *(uint32_t *)(lc + off + 4);
				if (csz < 8 || off + csz > sz)
					break;
				if (cmd == 0x1b && csz >= 24)
					memcpy(m->uuid, lc + off + 8, 16);
				if ((cmd == 0xd || cmd == 0xf) && csz >= 12) {
					uint32_t no = *(uint32_t *)(lc + off + 8);
					if (no < csz)
						snprintf(m->name, sizeof m->name, "%.*s", (int)(csz - no), (const char *)(lc + off + no));
				}
				off += csz;
			}
		}
		free(lc);
		if (!m->name[0])
			snprintf(m->name, sizeof m->name, "(名前なし。主の実行ファイルか)");
		return *nim - 1;
	}
	return -1;
}
static int prof_cmp(const void *x, const void *y)
{
	uint64_t a = *(const uint64_t *)x, b = *(const uint64_t *)y;
	return a < b ? -1 : a > b;
}
static DWORD WINAPI prof_thread(void *arg)
{
	struct prof_arg *a = arg;
	const char *e = getenv("YDK_PROF_MS");
	int ms = e && atoi(e) > 0 ? atoi(e) : 4000;
	e = getenv("YDK_PROF_US");
	int every = e && atoi(e) > 0 ? atoi(e) : 1000;
	e = getenv("YDK_PROF_OUT");
	const char *dir = e && *e ? e : ".";
	/* 今いる同じ名前の ydkproc は相手にしない (新しくできるものを待つ) */
	static uint8_t had[MAX_UPROC + 1];
	memset(had, 0, sizeof had);
	uproc_lock_shared();
	for (int32_t id = 1; id <= MAX_UPROC; id++) {
		struct uproc *u = get(id);
		had[id] = u && u->name[0] && !strcmp(u->name, a->name);
	}
	uproc_unlock_shared();
	int32_t pid = 0;
	ULONGLONG t0 = GetTickCount64();
	while (!pid && GetTickCount64() - t0 < 15000) {
		uproc_lock_shared();
		for (int32_t id = 1; id <= MAX_UPROC && !pid; id++) {
			struct uproc *u = get(id);
			if (u && !had[id] && u->name[0] && !strcmp(u->name, a->name) && u->th[1])
				pid = id;
		}
		uproc_unlock_shared();
		if (!pid)
			Sleep(1);
	}
	if (!pid) {
		eprintf("ydkd-xnu: 見本取り: %s が 15 秒のうちにできない\n", a->name);
		free(a);
		return 0;
	}
	size_t cap = (size_t)ms * 1000 / (size_t)every + 16, n = 0;
	uint64_t(*smp)[PROF_STK + 2] = calloc(cap, sizeof *smp);
	if (!smp) {
		free(a);
		return 0;
	}
	LARGE_INTEGER f, q0, q;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&q0);
	int64_t end = q0.QuadPart + f.QuadPart * ms / 1000, step = f.QuadPart * every / 1000000, next = q0.QuadPart;
	uint64_t nuser = 0, nwait = 0, nfail = 0;
	static struct prof_img imgs[PROF_IMG];
	int nimg = 0;
	for (;;) {
		QueryPerformanceCounter(&q);
		if (q.QuadPart >= end || n >= cap)
			break;
		if (q.QuadPart < next) {
			YieldProcessor();
			continue;
		}
		next += step;
		uproc_lock_shared();
		struct uproc *u = get(pid);
		if (!u || !u->th[1]) {
			uproc_unlock_shared();
			break;
		}
		struct ydk_uslot *s = &u->sh->slot[1];
		uint64_t *o = smp[n];
		int st = s->state;
		uint64_t rip = 0, fp = 0;
		if (st == US_USER) {
			CONTEXT c;
			memset(&c, 0, sizeof c);
			c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
			if (SuspendThread(u->th[1]) != (DWORD)-1) {
				if (GetThreadContext(u->th[1], &c)) {
					rip = c.Rip;
					fp = c.Rbp;
				}
				/* 止めている間に trap で渡った (state が変わった) 時は、その時の rip を使う (止めた所は ydkproc の中) */
				st = s->state;
				ResumeThread(u->th[1]);
			}
		}
		if (st != US_USER) {
			struct ydk_uregs r = s->regs;
			rip = r.rip;
			fp = r.gpr[5];
			o[0] = 1 | ((uint64_t)s->kind << 8) | ((uint64_t)st << 16);
			nwait++;
		} else if (rip) {
			o[0] = 0;
			nuser++;
		} else {
			uproc_unlock_shared();
			nfail++;
			continue;
		}
		o[1] = rip;
		for (int k = 0; k < PROF_STK; k++) {
			uint64_t fr[2] = {0, 0};
			SIZE_T got = 0;
			if (!fp || (fp & 7) || !ReadProcessMemory(u->proc, (void *)(uintptr_t)fp, fr, sizeof fr, &got) || got != sizeof fr || !fr[1])
				break;
			o[2 + k] = fr[1];
			if (fr[0] <= fp)
				break;
			fp = fr[0];
		}
		for (int k = 1; k < PROF_STK + 2 && o[k]; k++)
			(void)prof_img_find(u->proc, imgs, &nimg, o[k]);
		uproc_unlock_shared();
		n++;
	}
	char path[MAX_PATH * 2];
	snprintf(path, sizeof path, "%s\\prof-%s.txt", dir, a->name);
	FILE *fo = fopen(path, "w");
	snprintf(path, sizeof path, "%s\\prof-%s.addrs", dir, a->name);
	FILE *fa = fopen(path, "w");
	/* 番地の一覧は重ねない (並べてから同じものを飛ばす) */
	uint64_t *all = malloc(n * (PROF_STK + 1) * sizeof(uint64_t) + 8);
	size_t na = 0;
	for (size_t i = 0; i < n && fo; i++) {
		fprintf(fo, "%s", smp[i][0] ? "K" : "U");
		if (smp[i][0])
			fprintf(fo, " %llu %llu", (unsigned long long)((smp[i][0] >> 8) & 0xff), (unsigned long long)((smp[i][0] >> 16) & 0xff));
		for (int k = 1; k < PROF_STK + 2 && smp[i][k]; k++) {
			fprintf(fo, " %#llx", (unsigned long long)smp[i][k]);
			if (all)
				all[na++] = smp[i][k];
		}
		fprintf(fo, "\n");
	}
	for (int i = 0; i < nimg && fo; i++) {
		fprintf(fo, "B %#llx %#llx %#llx ", (unsigned long long)imgs[i].base, (unsigned long long)imgs[i].lo,
			(unsigned long long)imgs[i].hi);
		for (int k = 0; k < 16; k++)
			fprintf(fo, "%02X", imgs[i].uuid[k]);
		fprintf(fo, " %s\n", imgs[i].name);
	}
	if (all && fa) {
		qsort(all, na, sizeof *all, prof_cmp);
		for (size_t i = 0; i < na; i++)
			if (i == 0 || all[i] != all[i - 1])
				fprintf(fa, "%#llx\n", (unsigned long long)all[i]);
	}
	if (fo)
		fclose(fo);
	if (fa)
		fclose(fa);
	free(all);
	free(smp);
	eprintf("ydkd-xnu: 見本取り: %s (ydkproc %d) の主スレッドを %d ms、%llu 回 (user %llu、trap か syscall の待ち %llu、取れない %llu)。%s\\prof-%s.txt\n",
		a->name, pid, ms, (unsigned long long)n, (unsigned long long)nuser, (unsigned long long)nwait, (unsigned long long)nfail, dir, a->name);
	free(a);
	return 0;
}

void uproc_prof_start(const char *name)
{
	struct prof_arg *a = calloc(1, sizeof *a);
	if (!a)
		return;
	snprintf(a->name, sizeof a->name, "%s", name);
	HANDLE th = CreateThread(NULL, 0, prof_thread, a, 0, NULL);
	if (th) {
		SetThreadPriority(th, THREAD_PRIORITY_HIGHEST);
		CloseHandle(th);
	} else {
		free(a);
	}
}

/* [lo, hi) の中のビューをすべて外す (placeholder に戻す。sv_lock を排他で持って) */
static void sv_unmap_in(struct uproc *u, uint64_t lo, uint64_t hi)
{
	size_t i = sv_first(u, lo);
	while (i < u->nsv && u->sv[i].lo < hi) {
		if (!u->sv[i].hib) {
			if (shadow_ws_on()) {
				/* 外すと触った印 (作業セット) が消えるので、外す前に 今まで に足す */
				uint64_t w0 = __rdtsc();
				ws_scan_view(u, u->sv[i].lo, u->sv[i].hi, 0);
				InterlockedIncrement64(&ws_unmap_n);
				InterlockedAdd64(&ws_unmap_tsc, (LONG64)(__rdtsc() - w0));
			}
			uint64_t t0 = ydk_perf ? __rdtsc() : 0;
			if (!sv_uv2(u->proc, (void *)(uintptr_t)u->sv[i].lo, MEM_PRESERVE_PLACEHOLDER))
				eprintf("ydkd-xnu: 共有キャッシュのビューを外せない: %#llx (err=%lu)\n",
					(unsigned long long)u->sv[i].lo, GetLastError());
			if (ydk_perf) {
				InterlockedIncrement64(&perf_sv_unmap_n);
				InterlockedAdd64(&perf_sv_unmap_tsc, (LONG64)(__rdtsc() - t0));
			}
		}
		memmove(&u->sv[i], &u->sv[i + 1], (u->nsv - i - 1) * sizeof *u->sv);
		u->nsv--;
	}
	if (!u->nsv) {
		u->warm_unconfirmed = 0;
		u->sv_hibernated = 0;
	}
}

/*
 * [lo, hi) に掛かる未確定 (confirmed==0) の影ビューだけを MEM_FREE へ戻して表から消す。
 * 確定済み (confirmed==1) の影ビューが 1 つでも掛かっていれば 1、なければ 0 を返す
 */
static int sv_evict_unconfirmed(struct uproc *u, uint64_t lo, uint64_t hi)
{
	if (!u->nsv || !sv_hit(u, lo, hi))
		return 0;
	if (!u->warm_unconfirmed)
		return 1;
	int conf = 0;
	AcquireSRWLockExclusive(&u->sv_lock);
	size_t i = sv_first(u, lo);
	while (i < u->nsv && u->sv[i].lo < hi) {
		if (u->sv[i].confirmed) {
			conf = 1;
			i++;
			continue;
		}
		uint64_t t0 = ydk_perf ? __rdtsc() : 0;
		/*
		 * 跡は placeholder に戻す (12-15)。影のビューは 64KB の境で始まるとは限らない (iPad の cache は 0x7ff801801000 から)。
		 * 空き (MEM_FREE) に戻すと、塊の頭の 4KB のビューを残したまま残り 60KB だけが空きになり、そこにはもう placeholder を
		 * 作れず (64KB の境でないので予約できない) 4KB を置けない → arch 層の panic「user map failed」(iPad の起動で毎回)
		 */
		if (!u->sv[i].hib && !sv_uv2(u->proc, (void *)(uintptr_t)u->sv[i].lo, MEM_PRESERVE_PLACEHOLDER))
			eprintf("ydkd-xnu: 未確定の影ビューを外せない: %#llx (err=%lu)\n",
				(unsigned long long)u->sv[i].lo, GetLastError());
		if (ydk_perf) {
			InterlockedIncrement64(&perf_sv_unmap_n);
			InterlockedAdd64(&perf_sv_unmap_tsc, (LONG64)(__rdtsc() - t0));
		}
		memmove(&u->sv[i], &u->sv[i + 1], (u->nsv - i - 1) * sizeof *u->sv);
		u->nsv--;
	}
	if (!u->nsv)
		u->warm_unconfirmed = 0;
	ReleaseSRWLockExclusive(&u->sv_lock);
	return conf;
}

/* [lo, hi) に空き (MEM_FREE) でない領域が 1 つでもあれば 1 (64KB の塊の一部だけを空きにしないための確かめ。12-15) */
static int range_nonfree(HANDLE p, uint64_t lo, uint64_t hi)
{
	while (lo < hi) {
		MEMORY_BASIC_INFORMATION m;
		if (VirtualQueryEx(p, (void *)(uintptr_t)lo, &m, sizeof m) != sizeof m || !m.RegionSize)
			return 1; /* 分からない時は空きでないとみる (解放しない側に倒す) */
		if (m.State != MEM_FREE)
			return 1;
		lo = (uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize;
	}
	return 0;
}

/*
 * ydkproc の使い回し (YDK_PROC_REUSE=1):
 * 短命・単一スレッド (slot_hi <= 1)・シンプル構成の ydkproc を TerminateProcess せず、ゲストが置いたビューと
 * placeholder を初期スナップショット (busy_lo..hi) の外側からすべて解放して UP_SPARE に返す。
 * 少しでも条件から外れるか、未知の領域があれば即 0 を返して従来の TerminateProcess にフォールバックする。
 */
static int uproc_reuse_can(struct uproc *u, int *from_kern_out, int *to_veh_out)
{
	int to_veh = (trap_hybrid && !u->use_debug) ? 1 : 0;
	if (to_veh) {
		if (veh_spare_target <= 0 || veh_spare_count + veh_reuse_pending >= veh_spare_target) {
			InterlockedIncrement64(&perf_reuse_fail_full);
			return 0;
		}
	} else {
		if (spare_target <= 0 || spare_count + reuse_pending >= spare_target) {
			InterlockedIncrement64(&perf_reuse_fail_full);
			return 0;
		}
	}
	/*
	 * YDK_ULOCK_LOCAL の表 (ydkproc の ulock_waiters と ulock_xnu_ever) は持ち越してよい: スレッド 1 本で、そのスレッドが
	 * プロセス内の待ちに居ない (下の s->ulock_wait) なら待ちの数は 0 に戻っていて、残るのは「XNU へ通す」印だけ (遅い方へ
	 * 倒れるだけで正しい)
	 */
	if (!u->proc || !u->sh || !u->busy_ok || u->rzc || u->dbgs_n || u->ndr || u->a64 ||
	    u->dbg_req || u->want_veh || u->sh->mk_head != 0 ||
	    (!to_veh && u->use_debug != (trap_debug ? 1 : 0))) {
		InterlockedIncrement64(&perf_reuse_fail_misc);
		return 0;
	}
	*to_veh_out = to_veh;
	if (u->slot_hi > 1 || u->dead_n != 0) {
		InterlockedIncrement64(&perf_reuse_fail_slot);
		return 0;
	}
	if (WaitForSingleObject(u->proc, 0) != WAIT_TIMEOUT) {
		InterlockedIncrement64(&perf_reuse_fail_state);
		return 0;
	}
	int from_kern = 0;
	if (u->th[1]) {
		if (!u->busy_has_t1) {
			InterlockedIncrement64(&perf_reuse_fail_misc);
			return 0;
		}
		struct ydk_uslot *s = &u->sh->slot[1];
		if (u->poisoned[1] || u->tsnap[1] || u->dsusp[1] || s->ulock_wait) {
			InterlockedIncrement64(&perf_reuse_fail_state);
			return 0;
		}
		if (u->idle[1] && s->state == US_FREE) {
			/* 既に idle で眠っている */
		} else if (!u->idle[1] && s->state == US_KERNEL) {
			from_kern = 1;
		} else {
			InterlockedIncrement64(&perf_reuse_fail_state);
			return 0;
		}
		/* sys_spin 中なら抜けて Wait に入るまで軽く待つ */
		for (int w = 0; w < 500 && s->child_spinning; w++)
			Sleep(w < 20 ? 0 : 1);
		if (s->child_spinning) {
			InterlockedIncrement64(&perf_reuse_fail_state);
			return 0;
		}
	}
	if (!sv_uv2 && sv_init() < 0) {
		InterlockedIncrement64(&perf_reuse_fail_misc);
		return 0;
	}
	*from_kern_out = from_kern;
	return 1;
}

/* to_veh: 0 と 1 は x86_64 の作り置き (UP_SPARE、UP_SPARE_VEH)、REUSE_TO_A64 は arm64 の */
#define REUSE_TO_A64 2
static int uproc_reuse_exec(struct uproc *u, int from_kern, int to_veh)
{
	uint64_t t0 = __rdtsc();
	int64_t n_views = 0, n_phs = 0;

	/* 0. 錨 (YDK_PT_ANCHOR=1) を全部返し、数えも初めから */
	pta_evict(u, 0, UINT64_MAX);
	memset(u->pta, 0, sizeof u->pta);

	/*
	 * 1. 共有キャッシュの影のビュー (u->sv): 使い回しでそのまま残し (confirmed=0, warm_unconfirmed=1)、
	 * 次の fork/spawn が同じ (sid, slide) なら 1,700〜2,800 個の unmap/remap を丸ごと省く (12-14)
	 */
	int keep_sv = 0;
	if (u->nsv) {
		AcquireSRWLockExclusive(&u->sv_lock);
		if (u->sv_sid > 0 && !u->sv_hibernated) {
			for (size_t i = 0; i < u->nsv; i++)
				u->sv[i].confirmed = 0;
			keep_sv = 1;
		} else {
			for (size_t i = 0; i < u->nsv; i++) {
				/* 跡は placeholder に戻し、下の 3. で塊を崩さずに解放する (12-15。sv_evict_unconfirmed と同じ訳) */
				if (!u->sv[i].hib) {
					if (!sv_uv2(u->proc, (void *)(uintptr_t)u->sv[i].lo, MEM_PRESERVE_PLACEHOLDER)) {
						ReleaseSRWLockExclusive(&u->sv_lock);
						InterlockedIncrement64(&perf_reuse_fail_mem);
						return 0;
					}
					n_views++;
				}
			}
			u->nsv = 0;
			u->sv_hibernated = 0;
			u->sv_sid = 0;
			u->sv_slide = 0;
			u->sv_blo = 0;
			u->sv_bhi = 0;
		}
		ReleaseSRWLockExclusive(&u->sv_lock);
	}

	/* 2. gsabs の戻りの欄にコミットがあれば一括 decommit (MEM_RESERVE は残るので busy_lo..hi と一致) */
	if (u->gsabs_ok) {
		int any = 0;
		for (size_t i = 0; i < sizeof(u->gsabs_commit) / sizeof(u->gsabs_commit[0]); i++) {
			if (u->gsabs_commit[i]) {
				any = 1;
				break;
			}
		}
		if (any && !VirtualFreeEx(u->proc, (LPVOID)(uintptr_t)GSABS_RCELL, (SIZE_T)GSABS_RCELL_SIZE, MEM_DECOMMIT)) {
			InterlockedIncrement64(&perf_reuse_fail_mem);
			return 0;
		}
	}

	/*
	 * 3. アドレス空間を 1 パス歩き、初期スナップショット (busy_lo..hi) の外側のビューと placeholder を全解放。
	 * 共有キャッシュ固定帯 [0x7ff800000000, 0x7fffffe01000) に加え、このプロセスで実際に 4KB マップした
	 * [0x100000000, 0x7ff800000000) 帯の熱い 64KB 塊も最大 384 塊まで 4KB placeholder を温存する (fork 子の
	 * 同一番地での切り出し 0 化。使われなくなった ASLR 塊は次の回収で自動解放される)
	 */
#define REUSE_PH_ALL_LO 0x100000000ull
#define REUSE_PH_NANO_LO 0x600000000000ull
#define REUSE_PH_NANO_HI 0x600040000000ull
#define REUSE_PH_LO 0x7ff800000000ull
#define REUSE_PH_HI 0x7fffffe01000ull
#define REUSE_PH_MAX64 384
/* arm64 の ydkproc が後から置くビューの帯 (src/ydkproc/a64run.c の JIT_AT から数える。src/a64/aot.c): a64.aot のビューと hot (+4〜+8 GB)、shared cache と dyld の AOT (+16〜+80 GB)、
 * ふつうのプログラムの AOT (+126〜+512 GB。kind 3) */
#define REUSE_A64_JIT 0x7e0000000000ull
#define REUSE_A64_AOT_LO (REUSE_A64_JIT + (4ull << 30))
#define REUSE_A64_AOT_HI (REUSE_A64_JIT + (8ull << 30))
#define REUSE_A64_DSC_LO (REUSE_A64_JIT + (16ull << 30))
#define REUSE_A64_DSC_HI (REUSE_A64_JIT + (512ull << 30))
/* その帯の、写したビューか、まだ写していない区画の placeholder (aot.c の a64_view_fault / lz_trim_all) */
#define REUSE_A64_KEPT(m, b, e) \
	((((m).Type == MEM_MAPPED || (m).State == MEM_RESERVE) && (b) >= REUSE_A64_AOT_LO && (e) <= REUSE_A64_AOT_HI) || \
	 (((m).Type == MEM_MAPPED || (m).State == MEM_RESERVE) && (b) >= REUSE_A64_DSC_LO && (e) <= REUSE_A64_DSC_HI))
	struct pageset *kept_ph = NULL, *kept_ph64 = NULL;
	uint64_t a = 0x10000;
	MEMORY_BASIC_INFORMATION m;
	while (a < 0x800000000000ull) {
		if (keep_sv) {
			size_t vi = sv_first(u, a);
			if (vi < u->nsv && u->sv[vi].lo <= a) {
				a = u->sv[vi].hi;
				continue;
			}
		}
		if (VirtualQueryEx(u->proc, (void *)(uintptr_t)a, &m, sizeof m) != sizeof m)
			break;
		uint64_t b = (uint64_t)(uintptr_t)m.BaseAddress, e = b + m.RegionSize;
		if (e <= a) {
			InterlockedIncrement64(&perf_reuse_fail_mem);
			goto reuse_fail;
		}
		if (m.State == MEM_FREE || busy_contains(u, b, e) || (keep_sv && sv_covers(u, b, e))) {
			a = e;
			continue;
		}
		/*
		 * arm64 の ydkproc が後から置くビュー (a64.aot の伸びた分、shared cache の AOT): ydkproc のもの。shared cache の AOT のビューは作り置きの後
		 * (ゲストが shared cache を聞いた時) に置くので、初期のスナップショットに無く、前はここで外していた。ydkproc はビューがあるつもりで読み、
		 * 使い回した子が SIGSEGV で落ちた (2026-12-20、ubench の fork)。ydkproc はこの帯の外には置かない (aot.c)
		 */
		if (to_veh == REUSE_TO_A64 && REUSE_A64_KEPT(m, b, e)) {
			a = e;
			continue;
		}
		if (busy_hit(u, b, e) || (keep_sv && sv_hit_locked(u, b, e))) {
			/* 初期領域または保持中影ビューと部分重なり: 安全のためリサイクルしない */
			InterlockedIncrement64(&perf_reuse_fail_mem);
			goto reuse_fail;
		}
		uint64_t base64 = b & ~0xffffull;
		int fixed_band = (b >= REUSE_PH_LO && e <= REUSE_PH_HI) ||
				 (b >= REUSE_PH_NANO_LO && e <= REUSE_PH_NANO_HI);
		int hot_band = fixed_band ||
			       (b >= REUSE_PH_ALL_LO && e <= REUSE_PH_HI && u->mapped &&
				ps_range(u->mapped, base64, base64 + 0x10000, 0));
		int can_keep64 = keep_sv && hot_band &&
				 base64 == ((e - 1) & ~0xffffull) &&
				 u->ph64 && ps_has(u->ph64, base64) &&
				 !busy_hit(u, base64, base64 + 0x10000) &&
				 !sv_hit_locked(u, base64, base64 + 0x10000) &&
				 (!kept_ph64 || kept_ph64->n < REUSE_PH_MAX64 || ps_has(kept_ph64, base64));
		if (m.Type == MEM_MAPPED) {
			uint64_t ab = (uint64_t)(uintptr_t)m.AllocationBase;
			if (busy_hit(u, ab, ab + 0x1000)) {
				InterlockedIncrement64(&perf_reuse_fail_mem);
				goto reuse_fail;
			}
			if (can_keep64 && e - b == 0x1000 && b == ab) {
				if (!sv_uv2(u->proc, (void *)(uintptr_t)ab, MEM_PRESERVE_PLACEHOLDER)) {
					InterlockedIncrement64(&perf_reuse_fail_mem);
					goto reuse_fail;
				}
				if ((kept_ph || (kept_ph = calloc(1, sizeof *kept_ph))) &&
				    (kept_ph64 || (kept_ph64 = calloc(1, sizeof *kept_ph64)))) {
					(void)ps_set(kept_ph, b, 1);
					uint64_t cur = ps_val(kept_ph64, base64);
					(void)ps_set(kept_ph64, base64, cur | 0x10000ull | (1ull << ((b >> 12) & 15)));
				}
				n_views++;
				a = e;
				continue;
			}
			if (ydk_perf && keep_sv && b >= REUSE_PH_ALL_LO && e <= REUSE_PH_HI) {
				if (!hot_band)
					InterlockedIncrement64(&perf_reuse_nokeep_cold);
				else if (!(u->ph64 && ps_has(u->ph64, base64)))
					InterlockedIncrement64(&perf_reuse_nokeep_noph64);
				else
					InterlockedIncrement64(&perf_reuse_nokeep_other);
			}
			/*
			 * 64KB の境に合わないビュー (4KB のビューなど) は跡を placeholder に戻し、次の回で placeholder として扱う
			 * (12-15)。空きに戻すと、同じ塊のほかの部分を残した時に塊の一部だけが空きになり、次に使う ydkproc がそこに
			 * placeholder を作れず置けない (arch 層の panic「user map failed」)。塊を丸ごと解放するかどうかは下で決める
			 */
			int unaligned = ((ab | e) & 0xffffull) != 0;
			if (!sv_uv2(u->proc, (void *)(uintptr_t)ab, unaligned ? MEM_PRESERVE_PLACEHOLDER : 0)) {
				InterlockedIncrement64(&perf_reuse_fail_mem);
				goto reuse_fail;
			}
			n_views++;
			if (unaligned && ab == a)
				continue; /* a のまま: 跡の placeholder をもう一度問う */
			a = e;
			continue;
		}
		if (m.State == MEM_RESERVE && m.Type == MEM_PRIVATE && b >= 0x100000000ull &&
		    m.AllocationProtect == PAGE_NOACCESS && b == (uint64_t)(uintptr_t)m.AllocationBase) {
			if (can_keep64) {
				if ((kept_ph || (kept_ph = calloc(1, sizeof *kept_ph))) &&
				    (kept_ph64 || (kept_ph64 = calloc(1, sizeof *kept_ph64)))) {
					uint64_t cur = ps_val(kept_ph64, base64);
					if (e - b == 0x1000) {
						(void)ps_set(kept_ph, b, 1);
						cur |= (1ull << ((b >> 12) & 15)) | 0x10000ull;
					} else if (cur == 0) {
						cur = 0x10000ull;
					}
					(void)ps_set(kept_ph64, base64, cur);
				}
				a = e;
				continue;
			}
			/*
			 * placeholder のみを解放する (4GB 未満の Windows スタック/ヒープ帯や PAGE_READWRITE 予約は絶対に触らない)。
			 * 連続する placeholder を最大 64 個まとめて coalesce + MEM_RELEASE (失敗時は個別解放)。
			 * 末尾の直後に同じ AllocationBase のリージョンが続く場合 (部分コミット領域) は安全のため破棄する。
			 */
			uint64_t bases[64];
			int cnt = 0;
			uint64_t run_lo = b, run_hi = e;
			bases[cnt++] = b;
			while (cnt < 64 && run_hi < 0x800000000000ull) {
				MEMORY_BASIC_INFORMATION m2;
				if (VirtualQueryEx(u->proc, (void *)(uintptr_t)run_hi, &m2, sizeof m2) != sizeof m2)
					break;
				uint64_t b2 = (uint64_t)(uintptr_t)m2.BaseAddress, e2 = b2 + m2.RegionSize;
				if (b2 == run_hi && (uint64_t)(uintptr_t)m2.AllocationBase == bases[cnt - 1]) {
					/* 直前の MEM_RESERVE と同じ AllocationBase が続いている (= 部分コミットされた予約) */
					InterlockedIncrement64(&perf_reuse_fail_mem);
					goto reuse_fail;
				}
				if (b2 != run_hi || e2 <= b2 || m2.State != MEM_RESERVE || m2.Type != MEM_PRIVATE ||
				    m2.AllocationProtect != PAGE_NOACCESS || b2 != (uint64_t)(uintptr_t)m2.AllocationBase ||
				    busy_hit(u, b2, e2) ||
				    (keep_sv && b2 >= REUSE_PH_ALL_LO && e2 <= REUSE_PH_HI && u->ph64 &&
				     ps_has(u->ph64, b2 & ~0xffffull) &&
				     (b2 >= REUSE_PH_LO || (b2 >= REUSE_PH_NANO_LO && e2 <= REUSE_PH_NANO_HI) ||
				      (u->mapped && ps_range(u->mapped, b2 & ~0xffffull, (b2 & ~0xffffull) + 0x10000, 0)))))
					break;
				bases[cnt++] = b2;
				run_hi = e2;
			}
			/* cnt == 64 で打ち切った場合も、末尾の次リージョンが同じ AllocationBase でないことを必ず確かめる */
			if (cnt == 64 && run_hi < 0x800000000000ull) {
				MEMORY_BASIC_INFORMATION m3;
				if (VirtualQueryEx(u->proc, (void *)(uintptr_t)run_hi, &m3, sizeof m3) == sizeof m3 &&
				    (uint64_t)(uintptr_t)m3.AllocationBase == bases[cnt - 1]) {
					InterlockedIncrement64(&perf_reuse_fail_mem);
					goto reuse_fail;
				}
			}
			/*
			 * 12-15: 64KB の塊の一部だけを空き (MEM_FREE) にしない。Windows は 64KB の境でしか予約できないので、塊の
			 * ほかの部分 (残した 4KB の placeholder、ビュー、初めの領域) が空きでないまま、ここだけを空きにすると、次に使う
			 * ydkproc はそこに placeholder を作れずページを置けない (arch 層の panic「user map failed」。iPad の起動で毎回、
			 * 0x7ff801801000)。塊の頭か尻が空きでなければ、その塊に掛かる分は placeholder のまま残す (残した塊は
			 * kept_ph64 に載せる。値は前のまま、無ければ 0 = 印なし。置く側は問わずに切り出し、断られたら問う道へ落ちる)
			 */
			uint64_t rel_lo = run_lo, rel_hi = run_hi;
			if ((run_lo & 0xffffull) && range_nonfree(u->proc, run_lo & ~0xffffull, run_lo)) {
				rel_lo = (run_lo + 0xffffull) & ~0xffffull;
				if (rel_lo > run_hi)
					rel_lo = run_hi;
			}
			if ((run_hi & 0xffffull) && rel_lo < run_hi &&
			    range_nonfree(u->proc, run_hi, (run_hi + 0xffffull) & ~0xffffull)) {
				rel_hi = run_hi & ~0xffffull;
				if (rel_hi < rel_lo)
					rel_hi = rel_lo;
			}
			if (rel_lo != run_lo || rel_hi != run_hi) {
				if (!kept_ph64 && !(kept_ph64 = calloc(1, sizeof *kept_ph64))) {
					InterlockedIncrement64(&perf_reuse_fail_mem);
					goto reuse_fail;
				}
				for (int k = 0; k < cnt; k++) {
					uint64_t bk = bases[k], ek = k + 1 < cnt ? bases[k + 1] : run_hi;
					uint64_t lo2 = bk > rel_lo ? bk : rel_lo, hi2 = ek < rel_hi ? ek : rel_hi;
					if (lo2 >= hi2)
						continue; /* 全部残す */
					if ((lo2 != bk || hi2 != ek) &&
					    !VirtualFreeEx(u->proc, (void *)(uintptr_t)lo2, (SIZE_T)(hi2 - lo2),
							   MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
						InterlockedIncrement64(&perf_reuse_fail_mem);
						goto reuse_fail;
					}
					if (!VirtualFreeEx(u->proc, (void *)(uintptr_t)lo2, 0, MEM_RELEASE)) {
						InterlockedIncrement64(&perf_reuse_fail_mem);
						goto reuse_fail;
					}
					n_phs++;
				}
				if (rel_lo != run_lo)
					(void)ps_set(kept_ph64, run_lo & ~0xffffull, ps_val(kept_ph64, run_lo & ~0xffffull));
				if (rel_hi != run_hi)
					(void)ps_set(kept_ph64, (run_hi - 1) & ~0xffffull, ps_val(kept_ph64, (run_hi - 1) & ~0xffffull));
				if (ydk_perf)
					InterlockedIncrement64(&perf_reuse_trim);
				a = run_hi;
				continue;
			}
			int freed = 0;
			if (cnt > 1 && VirtualFreeEx(u->proc, (void *)(uintptr_t)run_lo, (SIZE_T)(run_hi - run_lo),
						     MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) {
				if (VirtualFreeEx(u->proc, (void *)(uintptr_t)run_lo, 0, MEM_RELEASE)) {
					freed = 1;
					n_phs += cnt;
				}
			}
			if (!freed) {
				for (int k = 0; k < cnt; k++) {
					if (!VirtualFreeEx(u->proc, (void *)(uintptr_t)bases[k], 0, MEM_RELEASE)) {
						InterlockedIncrement64(&perf_reuse_fail_mem);
						goto reuse_fail;
					}
					n_phs++;
				}
			}
			a = run_hi;
			continue;
		}
		/* 初期スナップショットの外に未知の MEM_PRIVATE/MEM_IMAGE が増えている: 安全のため破棄 */
		InterlockedIncrement64(&perf_reuse_fail_mem);
		goto reuse_fail;
	}

	/* 4. YDK_REUSE_VERIFY=1: 初期スナップショット・温存影ビュー・温存 4KB placeholder の外側が 100% MEM_FREE であることを検証 */
	if (reuse_verify_on()) {
		uint64_t va = 0x10000;
		MEMORY_BASIC_INFORMATION mv;
		while (va < 0x800000000000ull && VirtualQueryEx(u->proc, (void *)(uintptr_t)va, &mv, sizeof mv) == sizeof mv) {
			uint64_t b = (uint64_t)(uintptr_t)mv.BaseAddress, e = b + mv.RegionSize;
			if (e <= va)
				break;
			/* 上の端は 0x800000000000 (12-15: 塊の境で解放を止めて残した placeholder は commpage の塊にもある) */
			int kept_ok = kept_ph64 && mv.State == MEM_RESERVE && mv.Type == MEM_PRIVATE &&
				      mv.AllocationProtect == PAGE_NOACCESS && b >= REUSE_PH_ALL_LO && e <= 0x800000000000ull &&
				      (b & ~0xffffull) == ((e - 1) & ~0xffffull) && ps_has(kept_ph64, b & ~0xffffull);
			const int a64_kept = to_veh == REUSE_TO_A64 && REUSE_A64_KEPT(mv, b, e); /* 上の 3. で残した arm64 の ydkproc のビュー */
			if (mv.State != MEM_FREE && !busy_contains(u, b, e) && !(keep_sv && sv_covers(u, b, e)) && !kept_ok && !a64_kept) {
				eprintf("ydkd-xnu: REUSE_VERIFY 失敗: ydkproc %d に残存領域 [%#llx, %#llx) state=%#lx type=%#lx\n",
					(int)(u - up), (unsigned long long)b, (unsigned long long)e, (unsigned long)mv.State,
					(unsigned long)mv.Type);
				InterlockedIncrement64(&perf_reuse_fail_verify);
				goto reuse_fail;
			}
			va = e;
		}
	}

	/* 5. 集計と帳簿リセット (ここから失敗しない) */
	if (ydk_perf) {
		uint64_t lu = u->sh->slot[1].n_local_ulock;
		if (lu)
			InterlockedAdd64(&perf_local_ulock, (LONG64)lu);
		AcquireSRWLockExclusive(&pname_lock);
		perf_fold(u, pname_get(pnames, u->name[0] ? u->name : "?"), 0);
		ReleaseSRWLockExclusive(&pname_lock);
	}
	if (u->mapped) {
		ps_free(u->mapped);
		free(u->mapped);
		u->mapped = NULL;
	}
	if (u->ph) {
		ps_free(u->ph);
		free(u->ph);
	}
	u->ph = kept_ph;
	if (ydk_perf && kept_ph)
		InterlockedAdd64(&perf_reuse_kept4k, (LONG64)kept_ph->n);
	if (u->ph64) {
		ps_free(u->ph64);
		free(u->ph64);
	}
	u->ph64 = kept_ph64;
	if (0) {
	reuse_fail:
		if (kept_ph) {
			ps_free(kept_ph);
			free(kept_ph);
		}
		if (kept_ph64) {
			ps_free(kept_ph64);
			free(kept_ph64);
		}
		return 0;
	}
	if (u->hv) {
		ps_free(u->hv);
		free(u->hv);
		u->hv = NULL;
	}
	free(u->gsd);
	u->gsd = NULL;
	u->gsd_used = 0;
	memset(u->gsabs_commit, 0, sizeof u->gsabs_commit);
	memset(u->name, 0, sizeof u->name);
	u->name_tried = 0;
	memset(u->tc_n, 0, sizeof u->tc_n);
	memset(u->tcls, 0, sizeof u->tcls);
	memset(u->hot_idx, 0, sizeof u->hot_idx);
	u->kern_tsc = 0;
	u->wait_tsc = 0;
	u->create_tsc = 0;
	u->m_trap_n = 0;
	u->m_trap_tsc = 0;
	u->m_trap_wait = 0;
	u->m_trap_kern = 0;
	u->pf_handout = 0;
	u->warm_unconfirmed = keep_sv ? 1 : 0;
	u->a64_hib = 0;
	u->a64_trimmed = 0;
	u->a64_last_sec = 0;
	u->mapped_hib_n = 0;
	u->hib_lo = 0;
	u->hib_hi = 0;
	memset((void *)u->hib_bloom, 0, sizeof u->hib_bloom);
	u->hybrid_checked = 1;
	u->trace_left = 0;
	u->nexc_all = 0;
	memset(u->nexc_slot, 0, sizeof u->nexc_slot);
	memset(u->tctx_valid, 0, sizeof u->tctx_valid);
	u->gsb[1] = 0;
	u->tslot[1] = 0;
	u->tslot_set[1] = 0;

	if (u->th[1]) {
		struct ydk_uslot *s = &u->sh->slot[1];
		s->kind = 0;
		s->code = 0;
		s->addr = 0;
		s->err = 0;
		memset(&s->regs, 0, sizeof s->regs);
		s->nexc = 0;
		s->last_code = 0;
		s->last_rip = 0;
		s->last_rsp = 0;
		s->last_addr = 0;
		s->t_post = 0;
		s->t_pick = 0;
		s->t_run = 0;
		s->n_trips = 0;
		s->sum_wait = 0;
		s->sum_kernel = 0;
		s->sum_resume = 0;
		s->n_fast = 0;
		s->n_fast_slept = 0;
		s->ulock_abort = 0;
		s->n_local_ulock = 0;
		u->idle[1] = 1;
		InterlockedExchange((volatile LONG *)&s->state, US_FREE);
		if (u->ev[1])
			ResetEvent(u->ev[1]);
	}

	int32_t id = (int32_t)(u - up);
	if (mailbox)
		InterlockedAnd64(&mailbox->pend[(uint32_t)id >> 6 & (YDK_PEND_WORDS - 1)], ~((LONG64)1 << (id & 63)));

	uproc_lock();
	u->used = to_veh == REUSE_TO_A64 ? UP_SPARE_A64 : to_veh ? UP_SPARE_VEH : UP_SPARE;
	uproc_unlock();
	if (to_veh == REUSE_TO_A64) {
		InterlockedIncrement(&a64_spare_count);
		InterlockedIncrement(&a64_reuse_ok);
		InterlockedAdd64(&a64_reuse_views, n_views);
		return 1;
	}
	if (to_veh)
		InterlockedIncrement(&veh_spare_count);
	else
		InterlockedIncrement(&spare_count);

	InterlockedIncrement64(&perf_reuse_ok);
	if (from_kern)
		InterlockedIncrement64(&perf_reuse_ok_kern);
	InterlockedAdd64(&perf_reuse_tsc, (LONG64)(__rdtsc() - t0));
	InterlockedAdd64(&perf_reuse_views, n_views);
	InterlockedAdd64(&perf_reuse_phs, n_phs);
	return 1;
}

static DWORD WINAPI reuse_async_work(void *arg)
{
	struct uproc *u = arg;
	int to_veh = u->reuse_to_veh;
	int ok = uproc_reuse_exec(u, u->reuse_from_kern, to_veh);
	if (to_veh)
		InterlockedDecrement(&veh_reuse_pending);
	else
		InterlockedDecrement(&reuse_pending);
	if (!ok) {
		/* 掃除失敗: 通常の破棄経路に安全フォールバック */
		uint64_t td0 = __rdtsc();
		InterlockedExchange(&u->destroying, 1);
		TerminateProcess(u->proc, 0);
		u->destroy_td0 = td0;
		destroy_rest(u);
	}
	return 0;
}

static int uproc_reuse_try(struct uproc *u)
{
	int from_kern = 0, to_veh = 0;
	if (!uproc_reuse_can(u, &from_kern, &to_veh))
		return 0;
	if (proc_reuse_mode() >= 2) {
		u->reuse_from_kern = (uint8_t)from_kern;
		u->reuse_to_veh = (uint8_t)to_veh;
		if (to_veh)
			InterlockedIncrement(&veh_reuse_pending);
		else
			InterlockedIncrement(&reuse_pending);
		if (QueueUserWorkItem(reuse_async_work, u, WT_EXECUTELONGFUNCTION))
			return 1;
		if (to_veh)
			InterlockedDecrement(&veh_reuse_pending);
		else
			InterlockedDecrement(&reuse_pending);
	}
	return uproc_reuse_exec(u, from_kern, to_veh);
}

/*
 * arm64 の使い回し。x86_64 と同じ条件 (短命、スレッド 1 本) で、同じ掃除をして、専用の作り置きに戻す。違うのは、先に ydkproc の中の片付け
 * (変換したコード、レジスタ、スタック) をその枠 1 のスレッドにさせる所だけ。どこかで外れたら、今までどおり消す
 */
static int a64_child_clean(struct uproc *u)
{
	struct ydk_uslot *s = &u->sh->slot[1];
	uint64_t t0 = __rdtsc();
	s->a64_stop = 0;
	s->a64_set = 0;
	s->a64_cpu = 0;
	s->fresh_fp = 0;
	s->t_run = 0;
	InterlockedExchange((volatile LONG *)&u->sh->a64_recycle, 1);
	InterlockedExchange((volatile LONG *)&s->state, US_USER);
	SetEvent(u->ev[1]);
	ULONGLONG w0 = GetTickCount64();
	for (int w = 0; u->sh->a64_recycle == 1; w++) {
		if (GetTickCount64() - w0 > 2000 || (w % 64 == 63 && WaitForSingleObject(u->proc, 0) != WAIT_TIMEOUT))
			return 0;
		if (w < 4000)
			YieldProcessor();
		else
			Sleep(w < 4200 ? 0 : 1);
	}
	int ok = u->sh->a64_recycle == 2;
	u->sh->a64_recycle = 0;
	InterlockedAdd64(&a64_reuse_child_tsc, (LONG64)(__rdtsc() - t0));
	return ok;
}

static VOID CALLBACK a64_reuse_work(PTP_CALLBACK_INSTANCE inst, PVOID arg)
{
	struct uproc *u = arg;
	CallbackMayRunLong(inst); /* 1 つの仕事で 2 回呼ぶと、Windows が例外にして ydkd-xnu ごと落ちる */
	uint64_t t0 = __rdtsc();
	static volatile LONG turn; /* 試験: YDK_A64_REUSE=N (2 以上) なら、N 回に 1 回は途中でやめる */
	const char *e = getenv("YDK_A64_REUSE");
	const int every = e ? atoi(e) : 0;
	/* 子の片付けはゲストのメモリに触らないので、先でよい。終わると枠は US_FREE で、スレッドは host_wait で次を待つ */
	int ok = !(every > 1 && InterlockedIncrement(&turn) % every == 0) && a64_child_clean(u) && uproc_reuse_exec(u, 0, REUSE_TO_A64);
	InterlockedAdd64(&a64_reuse_tsc, (LONG64)(__rdtsc() - t0));
	InterlockedDecrement(&a64_reuse_pending);
	if (ok)
		return;
	InterlockedIncrement(&a64_reuse_ng);
	u->destroy_td0 = __rdtsc();
	InterlockedExchange(&u->destroying, 1);
	InterlockedIncrement(&a64_reaping);
	a64_reap(u);
	if (a64_spare_wake && a64_spare_count + a64_reuse_pending < (a64_spare_target + 1) / 2)
		SetEvent(a64_spare_wake); /* 戻るはずだった分 */
}

/* 1: 引き受けた (項目は片付くまで UP_BUSY) */
static int a64_reuse_try(struct uproc *u)
{
	if (!a64_reuse_on() || a64_spare_target <= 0)
		return 0;
	struct ydk_uslot *s = &u->sh->slot[1];
	if (!u->proc || !u->busy_ok || !u->busy_has_t1 || !u->th[1] || !u->ev[1] || u->slot_hi > 1 || u->dead_n || (u->nsv && !shadow_is_a64(u->sv_sid)) || u->rzc || u->dbgs_n ||
	    u->ndr || u->dbg_req || u->want_veh || u->use_debug || u->sh->mk_head != 0 || u->poisoned[1] || u->tsnap[1] || u->dsusp[1] ||
	    !(u->idle[1] ? s->state == US_FREE : s->state == US_KERNEL) || WaitForSingleObject(u->proc, 0) != WAIT_TIMEOUT ||
	    (!sv_uv2 && sv_init() < 0) || a64_spare_count + a64_reuse_pending >= a64_spare_target + A64_REUSE_OVER) {
		InterlockedIncrement(&a64_reuse_no);
		return 0;
	}
	InterlockedIncrement(&a64_reuse_pending);
	if (TrySubmitThreadpoolCallback(a64_reuse_work, u, NULL))
		return 1;
	InterlockedDecrement(&a64_reuse_pending);
	return 0;
}

/*
 * [lo, hi) (64KB の境。影のビューは無い) を 1 つの placeholder にそろえる。そろえられなければ -1 で、Windows のものや
 * 4KB のビューのある粒は bad[粒] を 1 にする (lo からの 64KB ごと)
 */
static int sv_prepare(struct uproc *u, uint64_t lo, uint64_t hi, uint8_t *bad)
{
	MEMORY_BASIC_INFORMATION m;
	int nph = 0, ok = 1;
	for (uint64_t a = lo; a < hi;) {
		if (VirtualQueryEx(u->proc, (void *)(uintptr_t)a, &m, sizeof m) != sizeof m)
			return -1;
		uint64_t rb = (uint64_t)(uintptr_t)m.BaseAddress, re = rb + m.RegionSize;
		uint64_t s = rb < a ? a : rb, e = re > hi ? hi : re;
		if (m.State == MEM_FREE) {
			uint64_t s2 = (s + SV_GRAN - 1) & ~(SV_GRAN - 1);
			if (s2 != s) {
				/* 64KB の境でない空き (前の割り当ての残り): その粒は置けない */
				bad[(s - lo) >> YDK_SHADOW_GRAN_SHIFT] = 1;
				ok = 0;
			}
			if (s2 < e && sv_va2(u->proc, (void *)(uintptr_t)s2, e - s2, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
					     PAGE_NOACCESS, NULL, 0) != (void *)(uintptr_t)s2) {
				for (uint64_t g = s2; g < e; g += SV_GRAN)
					bad[(g - lo) >> YDK_SHADOW_GRAN_SHIFT] = 1;
				ok = 0;
			} else if (s2 < e) {
				nph++;
			}
		} else if (m.State == MEM_RESERVE && m.Type == MEM_PRIVATE) {
			/*
			 * placeholder (と見る)。範囲をまたいでいれば、中の分を切り出す。頭は AllocationBase で見る (BaseAddress は
			 * 問うた番地のページで、placeholder の頭ではない。塊に穴を開けた後の、穴の後ろの並びがこれで置けなかった)
			 */
			uint64_t ab = (uint64_t)(uintptr_t)m.AllocationBase;
			if ((ab < lo || re > hi) &&
			    !VirtualFreeEx(u->proc, (void *)(uintptr_t)s, e - s, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
				for (uint64_t g = s & ~(SV_GRAN - 1); g < e; g += SV_GRAN)
					bad[(g - lo) >> YDK_SHADOW_GRAN_SHIFT] = 1;
				ok = 0;
			} else {
				nph++;
			}
		} else {
			/* 4KB のビュー (arch 層が外し忘れた) か Windows のもの */
			for (uint64_t g = s & ~(SV_GRAN - 1); g < e; g += SV_GRAN)
				bad[(g - lo) >> YDK_SHADOW_GRAN_SHIFT] = 1;
			if (ydk_perf)
				InterlockedIncrement64(&perf_sv_busy);
			ok = 0;
		}
		if (re <= a)
			return -1;
		a = re;
	}
	if (!ok)
		return -1;
	if (nph > 1 && !VirtualFreeEx(u->proc, (void *)(uintptr_t)lo, hi - lo, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS))
		return -1;
	return 0;
}

/* 穴でない粒の並び [lo, hi) を置く。g0 は塊の頭 clo の粒の番号 */
static void sv_place_run(struct uproc *u, HANDLE sec, int32_t sid, uint64_t slide, uint64_t lo, uint64_t hi,
			 uint8_t *holes, uint32_t g0, uint64_t clo, int depth, uint32_t *nn)
{
	size_t ng = (size_t)((hi - lo) >> YDK_SHADOW_GRAN_SHIFT);
	uint32_t gl = g0 + (uint32_t)((lo - clo) >> YDK_SHADOW_GRAN_SHIFT);
	uint8_t *bad = calloc(ng ? ng : 1, 1);
	if (!bad)
		return;
	if (sv_prepare(u, lo, hi, bad) < 0) {
		int any = 0;
		for (size_t k = 0; k < ng; k++)
			any |= bad[k];
		if (!any || depth > 0) {
			/* どの粒が悪いか分からない (まとめられなかった): 並び全体を穴に */
			memset(bad, 1, ng);
			InterlockedIncrement64(&perf_sv_fail);
		}
		for (size_t k = 0; k < ng; k++)
			if (bad[k])
				set_hole(holes, gl + (uint32_t)k, nn);
		/* 残りの並びを置き直す */
		for (size_t k = 0; k < ng;) {
			if (bad[k]) {
				k++;
				continue;
			}
			size_t k2 = k;
			while (k2 < ng && !bad[k2])
				k2++;
			sv_place_run(u, sec, sid, slide, lo + ((uint64_t)k << YDK_SHADOW_GRAN_SHIFT),
				     lo + ((uint64_t)k2 << YDK_SHADOW_GRAN_SHIFT), holes, g0, clo, depth + 1, nn);
			k = k2;
		}
		free(bad);
		return;
	}
	free(bad);
	uint32_t prot = 0;
	HANDLE msec = NULL;
	shadow_prepare(sid, lo - slide, hi - lo);
	uint64_t fo = shadow_locate(sid, lo - slide, &prot, &msec);
	if (msec)
		sec = msec; /* __DATA_CONST は別の区画 (版 26) */
	DWORD wp = (prot & YDK_PROT_EXEC) ? PAGE_EXECUTE_READ : PAGE_READONLY;
	uint64_t t0 = ydk_perf ? __rdtsc() : 0;
	void *v = fo == UINT64_MAX ? NULL :
		sv_mv3(sec, u->proc, (void *)(uintptr_t)lo, fo, hi - lo, MEM_REPLACE_PLACEHOLDER, wp, NULL, 0);
	if (ydk_perf) {
		InterlockedIncrement64(&perf_sv_place_n);
		InterlockedAdd64(&perf_sv_place_tsc, (LONG64)(__rdtsc() - t0));
	}
	if (v != (void *)(uintptr_t)lo || sv_add(u, lo, hi, sec, fo, wp) < 0) {
		static volatile LONG logged;
		if (InterlockedIncrement(&logged) <= 8)
			eprintf("ydkd-xnu: 共有キャッシュのビューを置けない: ydkproc %d %#llx〜%#llx (err=%lu)\n",
				(int)(u - up), (unsigned long long)lo, (unsigned long long)hi, GetLastError());
		if (v == (void *)(uintptr_t)lo)
			sv_uv2(u->proc, v, MEM_PRESERVE_PLACEHOLDER);
		for (size_t k = 0; k < ng; k++)
			set_hole(holes, gl + (uint32_t)k, nn);
		InterlockedIncrement64(&perf_sv_fail);
	}
}

/* [lo, hi) が u->sv の既存ビューで隙間なく覆われているか (sv_lock 保持中) */
static int sv_covers(const struct uproc *u, uint64_t lo, uint64_t hi)
{
	if (!u->nsv || hi <= lo)
		return 0;
	uint64_t cur = lo;
	size_t i = sv_first(u, lo);
	while (i < u->nsv && cur < hi) {
		if (u->sv[i].lo > cur)
			return 0;
		if (u->sv[i].hi > cur)
			cur = u->sv[i].hi;
		i++;
	}
	return cur >= hi;
}

static int32_t shadow_sync_locked(int32_t upid, int32_t sid, uint64_t slide, uint64_t va, uint64_t size, uint8_t *holes);
int32_t uproc_shadow_sync(int32_t upid, int32_t sid, uint64_t slide, uint64_t va, uint64_t size, uint8_t *holes)
{
	struct uproc *u = get(upid);
	if (!u)
		return -1;
	uproc_async_drain(u, upid); /* 錠を取る前に */
	map_lock(u, "影");
	int32_t r = shadow_sync_locked(upid, sid, slide, va, size, holes);
	LeaveCriticalSection(&u->map_cs);
	return r;
}
static int32_t shadow_sync_locked(int32_t upid, int32_t sid, uint64_t slide, uint64_t va, uint64_t size, uint8_t *holes)
{
	struct uproc *u = get(upid);
	const struct ydk_shadow_desc *d = shadow_desc(sid);
	HANDLE sec = shadow_section(sid);
	if (!u || !d || !sec || sv_init() < 0)
		return -1;
	uint64_t t0 = ydk_perf ? __rdtsc() : 0;
	uint32_t nn = 0;
	int sim = sim_on();
	/* 使い回しで持ち越した影: すでに同じ (sid, slide) で事前 map 済みで一致していれば即返す */
	if (u->nsv && !u->sv_hibernated && u->sv_sid == sid && u->sv_slide == slide) {
		uint64_t end0 = va + size;
		int match = 1, any_need = 0;
		uint32_t sim_nn = 0;
		AcquireSRWLockShared(&u->sv_lock);
		if (u->sv_sid != sid || u->sv_slide != slide) {
			match = 0;
		} else {
			for (uint32_t i = 0; i < d->nmaps && match; i++) {
				uint64_t mlo = d->maps[i].addr + slide, mhi = mlo + d->maps[i].size;
				if (mhi <= va || mlo >= end0)
					continue;
				int is_dc = (d->maps[i].flags & YDK_SHADOW_MAP_DC) != 0;
				uint64_t clo = va > mlo ? va : mlo, chi = end0 < mhi ? end0 : mhi;
				uint32_t g0 = d->maps[i].gbase + (uint32_t)((clo - mlo) >> YDK_SHADOW_GRAN_SHIFT);
				uint32_t ng = (uint32_t)((chi - clo) >> YDK_SHADOW_GRAN_SHIFT);
				for (uint32_t k = 0; k < ng; k++) {
					uint64_t glo = clo + ((uint64_t)k << YDK_SHADOW_GRAN_SHIFT);
					uint64_t ghi = glo + (1ull << YDK_SHADOW_GRAN_SHIFT);
					int want = !HOLE(holes, g0 + k) && (!sim || is_dc || shadow_filled(sid, g0 + k));
					if (want) {
						any_need = 1;
						if (!sv_covers(u, glo, ghi)) {
							match = 0;
							break;
						}
					} else {
						if (sv_hit_locked(u, glo, ghi)) {
							match = 0;
							break;
						}
					}
				}
			}
			if (match && any_need) {
				for (size_t i = sv_first(u, va); i < u->nsv && u->sv[i].lo < end0; i++)
					u->sv[i].confirmed = 1;
			}
		}
		ReleaseSRWLockShared(&u->sv_lock);
		if (match && any_need) {
			/* sim で未充填の粒を holes に印付けて返す */
			if (sim) {
				uint32_t sim_before = sim_nn;
				for (uint32_t i = 0; i < d->nmaps; i++) {
					uint64_t mlo = d->maps[i].addr + slide, mhi = mlo + d->maps[i].size;
					if (mhi <= va || mlo >= end0 || (d->maps[i].flags & YDK_SHADOW_MAP_DC))
						continue;
					uint64_t clo = va > mlo ? va : mlo, chi = end0 < mhi ? end0 : mhi;
					uint32_t g0 = d->maps[i].gbase + (uint32_t)((clo - mlo) >> YDK_SHADOW_GRAN_SHIFT);
					uint32_t ng = (uint32_t)((chi - clo) >> YDK_SHADOW_GRAN_SHIFT);
					for (uint32_t k = 0; k < ng; k++)
						if (!HOLE(holes, g0 + k) && !shadow_filled(sid, g0 + k))
							set_hole(holes, g0 + k, &sim_nn);
				}
				if (sim_nn > sim_before)
					InterlockedAdd64(&perf_sim_holes, (LONG64)(sim_nn - sim_before));
			}
			InterlockedIncrement64(&perf_warm_hit);
			if (ydk_perf) {
				InterlockedIncrement64(&perf_sv_sync_n);
				InterlockedAdd64(&perf_sv_sync_tsc, (LONG64)(__rdtsc() - t0));
			}
			return (int32_t)sim_nn;
		}
	}
	/* 影を置く所は placeholder をまとめ直すので、ちょうど 4KB の placeholder だという控えを忘れる */
	if (u->ph)
		ps_range(u->ph, va, va + size, 1);
	if (u->ph64)
		ps_range(u->ph64, va & ~0xffffull, va + size, 1);
	AcquireSRWLockExclusive(&u->sv_lock);
	if (u->nsv && (u->sv_sid != sid || u->sv_slide != slide))
		sv_unmap_in(u, 0, UINT64_MAX); /* 別の影に替わった */
	if (sim && (u->sv_sid != sid || u->sv_slide != slide || !u->sv_bhi)) {
		uint64_t blo = UINT64_MAX, bhi = 0;
		for (uint32_t i = 0; i < d->nmaps; i++)
			if (!(d->maps[i].flags & YDK_SHADOW_MAP_DC)) {
				blo = d->maps[i].addr + slide < blo ? d->maps[i].addr + slide : blo;
				bhi = d->maps[i].addr + slide + d->maps[i].size > bhi ? d->maps[i].addr + slide + d->maps[i].size : bhi;
			}
		u->sv_blo = blo;
		u->sv_bhi = bhi;
	}
	u->sv_sid = sid;
	u->sv_slide = slide;
	if (u->rzc)
		u->rzc->slide = slide;
	uint64_t end = va + size;
	/*
	 * 塊は渡された範囲の大きさを超えない 2 の冪 (sv_chunk まで)。arch 層の遅延の置きは単位 (2MB〜64MB、mapping の頭から)
	 * ちょうどの範囲で呼ぶので、その単位の外のビューに触らない。全範囲の呼び (前の形の置き、影をやめる時) は sv_chunk
	 */
	uint64_t chunk = sv_chunk;
	while (chunk > SV_GRAN && chunk > size)
		chunk >>= 1;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint64_t mlo = d->maps[i].addr + slide, mhi = mlo + d->maps[i].size;
		if (mhi <= va || mlo >= end)
			continue;
		for (uint64_t clo = mlo; clo < mhi; clo += chunk) {
			uint64_t chi = clo + chunk < mhi ? clo + chunk : mhi;
			if (chi <= va || clo >= end)
				continue;
			sv_unmap_in(u, clo, chi);
			uint32_t g0 = d->maps[i].gbase + (uint32_t)((clo - mlo) >> YDK_SHADOW_GRAN_SHIFT);
			uint32_t ng = (uint32_t)((chi - clo) >> YDK_SHADOW_GRAN_SHIFT);
			/*
			 * YDK_DSCFILL=sim: まだ埋まっていない粒は穴にしてから置く (ビューは埋まった並びにだけ)。ホストが足した穴は
			 * arch 層の穴の数 (nholes) に入らないので、影をやめる上限に当たらない。arch 層はその粒の PTE のページを 4KB で写す
			 */
			if (sim && !(d->maps[i].flags & YDK_SHADOW_MAP_DC)) {
				uint32_t nn_before = nn;
				for (uint32_t k = 0; k < ng; k++)
					if (!HOLE(holes, g0 + k) && !shadow_filled(sid, g0 + k))
						set_hole(holes, g0 + k, &nn);
				if (nn > nn_before)
					InterlockedAdd64(&perf_sim_holes, (LONG64)(nn - nn_before));
			}
			for (uint32_t k = 0; k < ng;) {
				if (HOLE(holes, g0 + k)) {
					k++;
					continue;
				}
				uint32_t k2 = k;
				/* band (版 36): 物理番地で続かない粒の所でビューを分ける */
				while (k2 < ng && !HOLE(holes, g0 + k2) && (k2 == k || !shadow_break(sid, g0 + k2)))
					k2++;
				shadow_band_use(sid, g0 + k, k2 - k); /* band: 初めて使った順を覚える (ビューに置いた粒) */
				sv_place_run(u, sec, sid, slide, clo + ((uint64_t)k << YDK_SHADOW_GRAN_SHIFT),
					     clo + ((uint64_t)k2 << YDK_SHADOW_GRAN_SHIFT), holes, g0, clo, 0, &nn);
				k = k2;
			}
		}
	}
	ReleaseSRWLockExclusive(&u->sv_lock);
	if (ydk_perf) {
		InterlockedIncrement64(&perf_sv_sync_n);
		InterlockedAdd64(&perf_sv_sync_tsc, (LONG64)(__rdtsc() - t0));
	}
	return (int32_t)nn;
}

int32_t uproc_shadow_sync_units(const struct ydk_sh_units_req *req)
{
	if (!req || req->nranges == 0)
		return 0;
	int32_t upid = req->upid, sid = req->sid;
	uint64_t slide = req->slide;
	uint32_t nr = req->nranges;
	const uint64_t *ranges = req->ranges;
	uint8_t *holes = req->holes;
	int32_t *res = req->res;
	struct uproc *u = get(upid);
	const struct ydk_shadow_desc *d = shadow_desc(sid);
	HANDLE sec = shadow_section(sid);
	if (!u || !d || !sec || sv_init() < 0) {
		for (uint32_t j = 0; j < nr; j++)
			res[j] = -1;
		return -1;
	}
	uproc_async_drain(u, upid);
	uint64_t t0 = ydk_perf ? __rdtsc() : 0;
	int sim = sim_on();
	uint8_t hit_buf[512];
	uint8_t *hit = nr <= sizeof(hit_buf) ? hit_buf : calloc(nr, 1);
	if (!hit) {
		for (uint32_t j = 0; j < nr; j++)
			res[j] = uproc_shadow_sync(upid, sid, slide, ranges[2 * j], ranges[2 * j + 1], holes);
		return 0;
	}
	if (nr <= sizeof(hit_buf))
		memset(hit, 0, nr);

	uint32_t nhits = 0;
	if (u->nsv && !u->sv_hibernated && u->sv_sid == sid && u->sv_slide == slide) {
		AcquireSRWLockShared(&u->sv_lock);
		if (u->sv_sid == sid && u->sv_slide == slide) {
			uint32_t mi = 0;
			size_t sv_cur = 0;
			for (uint32_t j = 0; j < nr; j++) {
				uint64_t va = ranges[2 * j], sz = ranges[2 * j + 1], end0 = va + sz;
				int match = 1, any_need = 0;
				while (mi < d->nmaps && d->maps[mi].addr + slide + d->maps[mi].size <= va)
					mi++;
				for (uint32_t i = mi; i < d->nmaps && match; i++) {
					uint64_t mlo = d->maps[i].addr + slide, mhi = mlo + d->maps[i].size;
					if (mlo >= end0)
						break;
					if (mhi <= va)
						continue;
					int is_dc = (d->maps[i].flags & YDK_SHADOW_MAP_DC) != 0;
					uint64_t clo = va > mlo ? va : mlo, chi = end0 < mhi ? end0 : mhi;
					uint32_t g0 = d->maps[i].gbase + (uint32_t)((clo - mlo) >> YDK_SHADOW_GRAN_SHIFT);
					uint32_t ng = (uint32_t)((chi - clo) >> YDK_SHADOW_GRAN_SHIFT);
					while (sv_cur < u->nsv && u->sv[sv_cur].hi <= clo)
						sv_cur++;
					size_t si = sv_cur;
					for (uint32_t k = 0; k < ng; k++) {
						uint64_t glo = clo + ((uint64_t)k << YDK_SHADOW_GRAN_SHIFT);
						uint64_t ghi = glo + (1ull << YDK_SHADOW_GRAN_SHIFT);
						while (si < u->nsv && u->sv[si].hi <= glo)
							si++;
						int want = !HOLE(holes, g0 + k) && (!sim || is_dc || shadow_filled(sid, g0 + k));
						if (want) {
							any_need = 1;
							/* glo..ghi (64KB) が既存 sv で覆われているか (通常 1 エントリで完結) */
							if (si >= u->nsv || u->sv[si].lo > glo || u->sv[si].hi < ghi) {
								if (!sv_covers(u, glo, ghi)) {
									match = 0;
									break;
								}
							}
						} else {
							if (si < u->nsv && u->sv[si].lo < ghi) {
								match = 0;
								break;
							}
						}
					}
				}
				if (match && any_need) {
					size_t s0 = sv_cur;
					while (s0 < u->nsv && u->sv[s0].hi <= va)
						s0++;
					for (size_t s1 = s0; s1 < u->nsv && u->sv[s1].lo < end0; s1++)
						u->sv[s1].confirmed = 1;
					hit[j] = 1;
					nhits++;
				}
			}
		}
		ReleaseSRWLockShared(&u->sv_lock);
	}

	if (nhits) {
		uint32_t mi = 0;
		uint64_t sim_holes_add = 0;
		for (uint32_t j = 0; j < nr; j++) {
			if (!hit[j])
				continue;
			uint64_t va = ranges[2 * j], sz = ranges[2 * j + 1], end0 = va + sz;
			uint32_t sim_nn = 0;
			if (sim) {
				while (mi < d->nmaps && d->maps[mi].addr + slide + d->maps[mi].size <= va)
					mi++;
				for (uint32_t i = mi; i < d->nmaps; i++) {
					uint64_t mlo = d->maps[i].addr + slide, mhi = mlo + d->maps[i].size;
					if (mlo >= end0)
						break;
					if (mhi <= va || (d->maps[i].flags & YDK_SHADOW_MAP_DC))
						continue;
					uint64_t clo = va > mlo ? va : mlo, chi = end0 < mhi ? end0 : mhi;
					uint32_t g0 = d->maps[i].gbase + (uint32_t)((clo - mlo) >> YDK_SHADOW_GRAN_SHIFT);
					uint32_t ng = (uint32_t)((chi - clo) >> YDK_SHADOW_GRAN_SHIFT);
					for (uint32_t k = 0; k < ng; k++)
						if (!HOLE(holes, g0 + k) && !shadow_filled(sid, g0 + k))
							set_hole(holes, g0 + k, &sim_nn);
				}
				sim_holes_add += sim_nn;
			}
			res[j] = (int32_t)sim_nn;
		}
		if (sim_holes_add)
			InterlockedAdd64(&perf_sim_holes, (LONG64)sim_holes_add);
		InterlockedAdd64(&perf_warm_hit, (LONG64)nhits);
		if (ydk_perf) {
			InterlockedAdd64(&perf_sv_sync_n, (LONG64)nhits);
			InterlockedAdd64(&perf_sv_sync_tsc, (LONG64)(__rdtsc() - t0));
		}
	}

	for (uint32_t j = 0; j < nr; j++) {
		if (!hit[j])
			res[j] = uproc_shadow_sync(upid, sid, slide, ranges[2 * j], ranges[2 * j + 1], holes);
	}
	if (hit != hit_buf)
		free(hit);
	return 0;
}

void uproc_shadow_perf_dump(double tpu)
{
	int3_site_dump(tpu);
	uproc_gsabs_perf();
	eprintf("ydkd-xnu: perf: 共有キャッシュのビュー: ushadow_sync %lld 回 (平均 %.1f µs)、置いた %lld 回 (平均 %.1f µs)、"
		"外した %lld 回 (平均 %.1f µs)、置けなかった並び %lld、Windows の物 / 4KB のビューに当たった %lld、"
		"uunmap で切った %lld\n", (long long)perf_sv_sync_n, perf_sv_sync_n ? perf_sv_sync_tsc / tpu / perf_sv_sync_n : 0,
		(long long)perf_sv_place_n, perf_sv_place_n ? perf_sv_place_tsc / tpu / perf_sv_place_n : 0, (long long)perf_sv_unmap_n,
		perf_sv_unmap_n ? perf_sv_unmap_tsc / tpu / perf_sv_unmap_n : 0, (long long)perf_sv_fail, (long long)perf_sv_busy,
		(long long)perf_uunmap_cut);
	eprintf("ydkd-xnu: perf: umap で同じものが置いてあって省いた %lld 回、問い合わせずに置いた %lld 回 (ビューの置き換え %lld、"
		"placeholder %lld)\n", (long long)perf_umap_same, (long long)(perf_umap_known_view + perf_umap_known_ph),
		(long long)perf_umap_known_view, (long long)perf_umap_known_ph);
	if (uprot_on() || physmem_ph_known_on())
		eprintf("ydkd-xnu: perf: umap: 保護だけ変えた %lld 回 (YDK_UPROT=1)、自分の大きい placeholder から問わずに置いた %lld 回 "
			"(YDK_PH_KNOWN=1)\n", (long long)perf_umap_prot, (long long)perf_umap_in_ph);
	if (bigview_on())
		eprintf("ydkd-xnu: perf: 64KB のビュー (YDK_BIGVIEW=1): 置いた %lld、置けなかった %lld、割った %lld、まるごと外した %lld\n",
			(long long)perf_big_placed, (long long)perf_big_refused, (long long)perf_big_split, (long long)perf_big_unmap);
	if (bigph_on())
		eprintf("ydkd-xnu: perf: 大きいビューを問わずに置いた (YDK_BIGPH=1) %lld、断られて問う道に落ちた %lld\n",
			(long long)perf_bigph_hit, (long long)perf_bigph_miss);
	if (bigview_on() && (hugeview_on() || perf_huge_fallback))
		eprintf("ydkd-xnu: perf: 64KB の倍数のビュー (YDK_BIGVIEW=2): 置いた %lld (64KB の塊 %lld)、置けなかった %lld、"
			"64KB ごとに置いた umap %lld、64KB に戻した %lld、まるごと外した %lld\n", (long long)perf_huge_placed,
			(long long)perf_huge_chunks, (long long)perf_huge_refused, (long long)perf_huge_fallback,
			(long long)perf_huge_break, (long long)perf_huge_unmap);
}

/*
 * 止めてあるスレッド (デバッガーの口のトラップ、入口の ydk_park、uproc_stop) にレジスタを書いて再開する。浮動小数点などは
 * 止めた時のまま。デバッガーの口では TSD を TEB に写す
 */
static int32_t resume_suspended(struct uproc *u, int t, const struct ydk_uregs *regs, int timed)
{
	struct ydk_uslot *s = &u->sh->slot[t];
	uint64_t r0 = ydk_perf ? __rdtsc() : 0;
	if (trap_debug) {
		/* TSD の基点を TEB の TlsSlots[63] に (%gs のトランポリンが読む。変わったら、0 になるときも書く) */
		if (!u->tslot_set[t] || u->tslot[t] != regs->gsbase) {
			if (!u->teb[t])
				u->teb[t] = teb_of(u->th[t]);
			SIZE_T nw = 0;
			if (u->teb[t] && WriteProcessMemory(u->proc, (void *)(uintptr_t)(u->teb[t] + YDK_TSD_TEB_OFFSET),
							    &regs->gsbase, 8, &nw) && nw == 8) {
				u->tslot[t] = regs->gsbase;
				u->tslot_set[t] = 1;
			}
		}
		int mode = tsd_mode();
		if (mode == 2 && !u->poisoned[t])
			tsd_poison(u, t);
		if (mode != 0)
			;
		else if (regs->gsbase != u->gsb[t])
			tsd_to_teb(u, t, regs->gsbase);
		else
			tsd_sync(u, t); /* カーネルがメモリの TSD に書いたものを運ぶ */
	}
	uint64_t r1 = ydk_perf ? __rdtsc() : 0, r2 = r1, r3 = r1;
	/*
	 * デバッガーの口のトラップで止めたスレッドを、止めた所のレジスタのまま続ける (ページフォルトの多くは、カーネルが
	 * ページを置いて同じ命令からやり直す) なら、レジスタを書かずに ResumeThread だけにする。この PC では
	 * SetThreadContext がほかのプロセスの止めたスレッドに 1 回 300〜450 µs かかり、起動のページフォルトの往復の大半だった
	 */
	int same = 0;
	if (regs->rflags & YDK_UREGS_ASIS) {
		/* レジスタを取らずに渡したフォルトで、カーネルが何も変えなかった: 止めた所からそのまま (host.h の YDK_UEV_LAZY) */
		same = 1;
		if (ydk_perf)
			InterlockedIncrement64(&perf_lazy_asis);
	} else if (u->tctx_valid[t] == 2) {
		/* 取らずに渡したのに、取り直しも「そのまま」も無い (arch 層の誤り): 汎用のレジスタが分からないので書けない */
		eprintf("ydkd-xnu: urun: 枠 %d はレジスタを取らずに渡したのに、取り直さずに書こうとした (rip %#llx)\n", t,
			(unsigned long long)regs->rip);
		return -1;
	} else if (timed && u->tctx_valid[t]) {
		const struct ydk_uregs *o = &u->tctx[t];
		same = regs->rip == o->rip && ((regs->rflags ^ o->rflags) & 0x240dd5u) == 0 && (o->rflags & 0x202u) == 0x202u;
		for (int i = 0; same && i < 16; i++)
			same = regs->gpr[i] == o->gpr[i];
	}
	u->tctx_valid[t] = 0;
	if (!same) {
		CONTEXT c = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
		if (!GetThreadContext(u->th[t], &c)) {
			eprintf("ydkd-xnu: urun: 枠 %d のレジスタを読めない (err=%lu)\n", t, GetLastError());
			return -1;
		}
		r2 = ydk_perf ? __rdtsc() : 0;
		DWORD64 *g = &c.Rax;
		for (int i = 0; i < 16; i++)
			g[i] = regs->gpr[i];
		c.Rip = regs->rip;
		c.EFlags = (c.EFlags & ~0x240dd5u) | ((DWORD)regs->rflags & 0x240dd5u) | 0x202u;
		if (!set_ctx(u->th[t], &c)) {
			eprintf("ydkd-xnu: urun: 枠 %d のレジスタを書けない (err=%lu)\n", t, GetLastError());
			return -1;
		}
		r3 = ydk_perf ? __rdtsc() : 0;
	} else if (ydk_perf) {
		InterlockedIncrement64(&perf_rs_same);
	}
	s->regs = *regs;
	s->regs.rflags &= ~YDK_UREGS_ASIS;
	if (timed)
		s->t_run = __rdtsc();
	/* 再開した後はゲストの速い経路やデバッグのスレッドが書き換えうるので、先に読む */
	uint64_t tpost = s->t_post, tpick = s->t_pick, trun = s->t_run;
	uint64_t taddr = s->addr, terr = s->err;
	int cls = u->tcls[t];
	int32_t hi = u->hot_idx[t];
	InterlockedExchange(&u->dsusp[t], 0);
	InterlockedExchange((volatile LONG *)&s->state, US_USER);
	ResumeThread(u->th[t]);
	if (ydk_perf) {
		InterlockedIncrement64(&perf_rs_n);
		InterlockedAdd64(&perf_rs_wpm, (LONG64)(r1 - r0));
		InterlockedAdd64(&perf_rs_get, (LONG64)(r2 - r1));
		InterlockedAdd64(&perf_rs_set, (LONG64)(r3 - r2));
		InterlockedAdd64(&perf_rs_resume, (LONG64)(__rdtsc() - r3));
	}
	if (ydk_perf && timed && tpost && tpick >= tpost && trun >= tpick) {
		uint64_t wait = tpick - tpost, kern = trun - tpick;
		InterlockedIncrement64(&perf_tc[cls].nres);
		InterlockedAdd64(&perf_tc[cls].wait, (LONG64)wait);
		InterlockedAdd64(&perf_tc[cls].kern, (LONG64)kern);
		InterlockedAdd64(&perf_tc[cls].resume, (LONG64)(__rdtsc() - r0));
		uint64_t kus = (uint64_t)((double)kern / perf_tsc_per_us());
		int kb = kus ? 64 - __builtin_clzll(kus) : 0;
		if (kb >= KH_N)
			kb = KH_N - 1;
		InterlockedIncrement64(&perf_kh_n[cls][kb]);
		InterlockedAdd64(&perf_kh_t[cls][kb], (LONG64)kern);
		u->kern_tsc += kern;
		u->wait_tsc += wait;
		if (t == 1) {
			u->m_trap_n++;
			u->m_trap_tsc += __rdtsc() - tpost;
			u->m_trap_wait += wait;
			u->m_trap_kern += kern;
		}
		if (kus > 100 && slow_match(u->name)) {
			struct slow_ev *e = slow_put();
			double tpu2 = perf_tsc_per_us();
			e->kind = 0;
			e->same = (uint8_t)(r3 == r1); /* レジスタを書かずに再開した */
			e->cls = (uint8_t)cls;
			e->slot = (uint16_t)t;
			e->upid = (int32_t)(u - up);
			e->us = (uint32_t)kus;
			e->wait_us = (uint32_t)((double)wait / tpu2);
			e->p1_us = (uint32_t)((double)(r1 - r0) / tpu2);
			e->p2_us = (uint32_t)((double)(r2 - r1) / tpu2);
			e->p3_us = (uint32_t)((double)(r3 - r2) / tpu2);
			e->path = 0;
			e->addr = taddr;
			e->x = regs->rip;
			(void)terr;
		}
		if (hi >= 0 && hi < HOT_N)
			InterlockedAdd64(&hot[hi].kern, (LONG64)kern);
	}
	return 0;
}

/*
 * 終わったゲストのスレッドの Windows のスレッドを、次のゲストのスレッドに使い回すか (環境変数 YDK_THREAD_REUSE=0 で
 * 使い回さない)。デバッガーの口で TEB を書き換えない形 (既定) だけ: そのときゲストのスレッドの終わり (bsdthread_terminate
 * などの syscall) は速い経路で答えを待っていて、答えのレジスタは全部枠から読み直される (ydkproc の ydk_sys_entry の戻り)。
 * CreateRemoteThread、デバッグの知らせ 2 回 (作る、終わる)、イベントを作る手間を省く
 */
#define IDLE_MAX 16
static int idle_max_for(int a64)
{
	if (!a64)
		return IDLE_MAX;
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_A64_IDLE_MAX");
		v = e && *e ? atoi(e) : IDLE_MAX;
		if (v < 0 || v > IDLE_MAX)
			v = IDLE_MAX;
	}
	return v;
}
static int reuse_ok(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_THREAD_REUSE");
		v = !(e && *e == '0');
	}
	return v && tsd_mode() == 1;
}

/*
 * スレッドの作り置き (環境変数 YDK_THREAD_POOL=N、arm64 は YDK_A64_THREAD_POOL=N。既定 0 = 使わない): ydkproc ごとに、使い回し待ちと作り置きを合わせて
 * N 本になるように、ydkproc 自身に CreateThread で作らせておく (ushared.h の版 10)。ゲストがスレッドを作る時
 * (run_new_thread) は、できたものを th に入れて使い回しと同じ道で走らせる。前は urun の中で CreateRemoteThread を
 * 呼び、この PC では 1 回 1〜180 ms (最大 1.4 秒) かかって、その間ゲストの CPU が止まっていた (ページを開く 12 秒で
 * 66 回、12 秒。decisions-2026-12-04.md の「スレッドを作る重さ」)。デバッガーの口で TEB を書き換えない形 (reuse_ok) だけ
 */
static int thread_pool_n(int a64)
{
	static int v = -1, va = -2;
	if (v < 0) {
		const char *e = getenv("YDK_THREAD_POOL");
		v = e ? atoi(e) : 0;
		if (v < 0 || v > 16)
			v = 0;
	}
	if (a64) {
		if (va == -2) {
			const char *e = getenv("YDK_A64_THREAD_POOL");
			va = e && *e ? atoi(e) : -1;
			if (va > 16)
				va = 16;
		}
		if (va >= 0)
			return reuse_ok() ? va : 0;
	}
	return reuse_ok() ? v : 0;
}

static volatile LONG64 perf_thr_pool, perf_thr_pool_req, perf_thr_pool_fail;

/* 作り置きができた枠を th に入れ、使い回し待ち (idle) にする (u->cs を持って) */
static void pool_harvest(struct uproc *u)
{
	for (int i = 1; i < YDK_USLOTS; i++) {
		if (!u->pool[i])
			continue;
		uint32_t r = u->sh->mk[i].ready;
		if (r == 0)
			continue;
		u->pool[i] = 0;
		HANDLE h = NULL;
		if (r == 1 && DuplicateHandle(u->proc, (HANDLE)(uintptr_t)u->sh->mk[i].handle, GetCurrentProcess(), &h, 0, FALSE,
					      DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE)) {
			u->th[i] = h;
			u->tid[i] = u->sh->mk[i].tid;
			u->pcls[i] = 0; /* 新しい Windows のスレッドは普通の優先度。前にこの枠にいたスレッドの組を残すと、同じ組の時に thr_class が飛ばされる */
			u->tctx_valid[i] = 0;
			u->idle[i] = 1; /* 枠は US_FREE のまま: スレッドは host_wait で眠って待つ */
			InterlockedIncrement64(&perf_thr_pool);
		} else {
			InterlockedIncrement64(&perf_thr_pool_fail);
			if (u->ev[i])
				CloseHandle(u->ev[i]);
			u->ev[i] = NULL;
		}
	}
}

/* 使い回し待ちと作り置きを合わせて N 本になるまで、ydkproc に作り置きを頼む (u->cs を持って。待たない) */
static void pool_refill(struct uproc *u)
{
	int want = thread_pool_n(u->a64);
	if (!want || !u->sh || !u->sh->mk_event || !u->sh->thread_entry)
		return;
	if (!u->mk_ev &&
	    !DuplicateHandle(u->proc, (HANDLE)(uintptr_t)u->sh->mk_event, GetCurrentProcess(), &u->mk_ev, EVENT_MODIFY_STATE, FALSE, 0)) {
		u->mk_ev = NULL;
		return;
	}
	int have = 0, live = 0;
	for (int i = 1; i < YDK_USLOTS; i++) {
		have += u->pool[i] || (u->idle[i] && u->th[i]);
		live += u->th[i] && !u->idle[i];
	}
	/*
	 * ゲストのスレッドが 2 本以上のプロセスだけ (1 本しか使わないプロセスにまで作ると、Windows のスレッドが 1,600 本ほど
	 * 増えた。120345 / 122541)。最初のゲストのスレッドも使い回しの道を通るので、ここで数えて絞る
	 */
	if (live < 2)
		return;
	int asked = 0;
	for (int i = 1; i < YDK_USLOTS && have < want; i++) {
		struct ydk_uslot *s = &u->sh->slot[i];
		if (s->state != US_FREE || u->th[i] || u->pool[i] || u->ev[i])
			continue;
		if (u->sh->mk_head - u->sh->mk_tail >= 64)
			break;
		HANDLE ec;
		u->ev[i] = CreateEventA(NULL, FALSE, FALSE, NULL);
		if (!u->ev[i] || !DuplicateHandle(GetCurrentProcess(), u->ev[i], u->proc, &ec, SYNCHRONIZE, FALSE, 0)) {
			if (u->ev[i])
				CloseHandle(u->ev[i]);
			u->ev[i] = NULL;
			break;
		}
		s->ev_child = (uint64_t)(uintptr_t)ec;
		memset(&s->regs, 0, sizeof s->regs);
		if (i > u->slot_hi)
			InterlockedExchange(&u->slot_hi, i);
		u->gsb[i] = 0;
		u->teb[i] = 0;
		u->sh->mk[i].ready = 0;
		u->pool[i] = 1;
		u->sh->mk_req[u->sh->mk_head % 64] = (uint32_t)i;
		InterlockedIncrement((volatile LONG *)&u->sh->mk_head);
		have++;
		asked++;
	}
	if (asked) {
		SetEvent(u->mk_ev);
		InterlockedAdd64(&perf_thr_pool_req, asked);
	}
}

/* YDK_SPARE_THREAD=1 (上の create_one): 作り置きの ydkproc に、使い回し待ちのスレッドを枠 1 に作る */
static void spare_prethread(struct uproc *u)
{
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("YDK_SPARE_THREAD");
		on = e && *e == '1';
	}
	if (!on || !reuse_ok() || tsd_mode() != 1 || !u->sh || !u->sh->thread_entry)
		return;
	const int t = 1;
	struct ydk_uslot *s = &u->sh->slot[t];
	if (u->th[t] || s->state != US_FREE)
		return;
	HANDLE ec;
	u->ev[t] = CreateEventA(NULL, FALSE, FALSE, NULL);
	if (!u->ev[t] || !DuplicateHandle(GetCurrentProcess(), u->ev[t], u->proc, &ec, SYNCHRONIZE, FALSE, 0)) {
		if (u->ev[t])
			CloseHandle(u->ev[t]);
		u->ev[t] = NULL;
		return;
	}
	s->ev_child = (uint64_t)(uintptr_t)ec;
	memset(&s->regs, 0, sizeof s->regs);
	if (t > u->slot_hi)
		InterlockedExchange(&u->slot_hi, t);
	u->gsb[t] = 0;
	u->teb[t] = 0;
	u->th[t] = CreateRemoteThread(u->proc, NULL, 256 * 1024, (LPTHREAD_START_ROUTINE)(uintptr_t)u->sh->thread_entry,
				      (void *)(intptr_t)(t | YDK_ENTRY_NOPARK), CREATE_SUSPENDED | STACK_SIZE_PARAM_IS_A_RESERVATION,
				      &u->tid[t]);
	if (!u->th[t]) {
		CloseHandle(u->ev[t]);
		u->ev[t] = NULL;
		return;
	}
	u->pcls[t] = 0;
	u->tctx_valid[t] = 0;
	u->idle[t] = 1; /* 枠は US_FREE のまま: スレッドは host_wait で眠って待つ */
	ResumeThread(u->th[t]);
	InterlockedIncrement64(&perf_spare_thr);
	/*
	 * 作り置き (YDK_THREAD_POOL) はここでは頼まない。頼むのは run_new_thread で、ゲストのスレッドが 2 本以上の時だけ
	 * (pool_refill の live)
	 */
}

static void thr_class(struct uproc *u, int32_t t, int cls);
/* 新しいスレッドを作って走らせる (u->cs を持って呼ぶ。同じ ydkproc の枠の取り合いと uthread_exit を 1 つずつに)。cls は優先度の組 (thr_class) */
static int32_t run_new_thread(struct uproc *u, int32_t *utid, const struct ydk_uregs *regs, int cls)
{
	const uint8_t ss = cls >> 2 & 1; /* 1 命令ずつ (YDK_UREGS_STEP) */
	cls &= 3;
	uint64_t tt0 = __rdtsc();
	int32_t t = 0;
	if (thread_pool_n(u->a64))
		pool_harvest(u); /* ydkproc が作り終えた作り置きを使い回し待ちに */
	if (reuse_ok()) {
		int hi = (int)u->slot_hi;
		if (hi >= YDK_USLOTS)
			hi = YDK_USLOTS - 1;
		for (int i = 1; i <= hi; i++) {
			if (u->idle[i] && u->th[i]) {
				/* 空回り中 (child_spinning) のスレッドを優先: SetEvent と OS 起こしを省ける */
				if (u->sh->slot[i].child_spinning) {
					t = i;
					break;
				}
				if (!t)
					t = i;
			}
		}
	}
	if (t) {
		struct ydk_uslot *s = &u->sh->slot[t];
		u->idle[t] = 0;
		u->tctx_valid[t] = 0;
		u->gsb[t] = 0;
		s->regs = *regs;
		s->t_post = 0;
		s->t_run = 0;
		s->fresh_fp = 1;
		/* 速い経路の戻り (sys_done) が TlsSlots[63] に gsbase を書く */
		u->tslot[t] = regs->gsbase;
		u->tslot_set[t] = 1;
		*utid = t;
		thr_class(u, t, cls); /* 前のゲストのスレッドの優先度のまま走り出さない */
		u->sh->a64_ss[t] = ss;
		InterlockedExchange((volatile LONG *)&s->state, US_USER);
		if (!s->child_spinning)
			SetEvent(u->ev[t]);
		if (ydk_perf) {
			InterlockedIncrement64(&perf_thr_reuse);
			InterlockedIncrement64(&perf_thr_n);
			InterlockedAdd64(&perf_thr_tsc, (LONG64)(__rdtsc() - tt0));
		}
		pool_refill(u); /* 使った分を作り置きに頼む (待たない) */
		return 0;
	}
	for (int i = 1; i < YDK_USLOTS; i++) {
		if (u->sh->slot[i].state == US_FREE && !u->th[i] && !u->pool[i]) {
			t = i;
			break;
		}
	}
	if (t == 0) {
		/* 漏れか本当に多いかを分けるため、枠の状態を数える (arch 層は待ち直す。g10m では panic だった) */
		static volatile LONG logged;
		if (InterlockedIncrement(&logged) <= 16) {
			int nidle = 0, nuser = 0, nkern = 0;
			for (int i = 1; i < YDK_USLOTS; i++) {
				nidle += u->idle[i];
				nuser += u->sh->slot[i].state == US_USER;
				nkern += u->sh->slot[i].state == US_KERNEL;
			}
			eprintf("ydkd-xnu: urun: ydkproc %d (%s) に空いた枠が無い (%d 個。使い回し待ち %d、ユーザー %d、カーネル %d)\n",
				(int)(u - up), u->name[0] ? u->name : "?", YDK_USLOTS - 1, nidle, nuser, nkern);
		}
		return -1;
	}
	struct ydk_uslot *s = &u->sh->slot[t];
	HANDLE ec;
	uint64_t tp0 = ydk_perf ? __rdtsc() : 0;
	u->ev[t] = CreateEventA(NULL, FALSE, FALSE, NULL);
	if (!u->ev[t] || !DuplicateHandle(GetCurrentProcess(), u->ev[t], u->proc, &ec, SYNCHRONIZE, FALSE, 0)) {
		eprintf("ydkd-xnu: urun: 枠 %d のイベントを作れない (err=%lu)\n", t, GetLastError());
		return -1;
	}
	s->ev_child = (uint64_t)(uintptr_t)ec;
	s->regs = *regs;
	s->child_spinning = 0;
	s->fresh_fp = 0;
	s->ulock_wait = 0;
	s->ulock_abort = 0;
	s->a64_stop = 0;
	s->a64_set = 0;
	s->t_post = 0;
	s->t_run = 0;
	s->a64_cpu = 0;
	/* スレッドが走り出して枠にトラップを置く前に、uproc_poll の見る範囲に入れる */
	if (t > u->slot_hi)
		InterlockedExchange(&u->slot_hi, t);
	s->state = US_USER;
	u->gsb[t] = 0;
	u->teb[t] = 0;
	/*
	 * 止めた形で作り、th と tid を覚えてから走らせる。すぐ走らせると、こちらが CreateRemoteThread から戻る前に新しい
	 * スレッドが ydk_park に着くことがあり (PC が混んでいる時)、デバッグのスレッドがどの枠か分からずに int3 を ydkproc の
	 * VEH に回して、入口で止まらなかった (「新しいスレッドが入口で止まらない」→ cannot run user thread の panic)
	 */
	/*
	 * デバッガーの口でも、TEB を書き換えない形 (tsd_mode 1、既定) なら入口で止めない: ydkproc の host_wait が枠の
	 * レジスタでゲストへ入る (VEH の口と同じ)。止める形は SetThreadContext (1 回 200〜400 µs) とデバッグの知らせの往復で、
	 * pthread_create と join が 1 回 約 1 ms かかっていた (tools/perf/ubench)。TEB を写す・毒を置く形は、ゲストへ入る前に
	 * TEB を書くので止める
	 */
	int nopark = u->use_debug && tsd_mode() == 1;
	uint64_t tp1 = ydk_perf ? __rdtsc() : 0;
	/*
	 * スタックは 256KB を予約だけして、使う分だけ (ガードのページで) コミットする。前は 256KB を初めからコミットし、
	 * スレッドが 3,000 本で 750MB になっていた。この PC はページファイルが無く、コミットの上限 = 物理メモリなので、
	 * 8GB のゲストではホストのコミットの残りが 2GB を切って止まった (g8a。install-stage3.md の 7.6)
	 */
	u->th[t] = CreateRemoteThread(u->proc, NULL, 256 * 1024, (LPTHREAD_START_ROUTINE)(uintptr_t)u->sh->thread_entry,
				      (void *)(intptr_t)(t | (nopark ? YDK_ENTRY_NOPARK : 0)),
				      CREATE_SUSPENDED | STACK_SIZE_PARAM_IS_A_RESERVATION, &u->tid[t]);
	if (!u->th[t]) {
		eprintf("ydkd-xnu: ydkproc にスレッドを作れない (err=%lu)\n", GetLastError());
		return -1;
	}
	u->pcls[t] = 0;
	thr_class(u, t, cls);
	u->sh->a64_ss[t] = ss;
	uint64_t tp2 = ydk_perf ? __rdtsc() : 0;
	*utid = t;
	if (u->use_debug && !nopark)
		ResetEvent(u->park_ev);
	if (nopark || !u->use_debug) {
		/* host_wait が TlsSlots[63] に gsbase を書く (uproc_run の枠の道と同じ覚え) */
		u->tslot[t] = regs->gsbase;
		u->tslot_set[t] = 1;
	}
	ResumeThread(u->th[t]);
	if (!u->use_debug || nopark) {
		SetEvent(u->ev[t]);
		if (ydk_perf) {
			uint64_t tp3 = __rdtsc();
			InterlockedIncrement64(&perf_thr_n);
			InterlockedAdd64(&perf_thr_tsc, (LONG64)(tp3 - tt0));
			thr_split_note(tp1 - tp0, tp2 - tp1, tp3 - tp2);
		}
		pool_refill(u);
		return 0;
	}
	/* デバッガーの口: 入口の ydk_park で止まるのを待ち (最大 10 秒)、ゲストのレジスタで再開する (TSD を TEB に写してから) */
	ULONGLONG t0 = GetTickCount64(), el;
	while (!u->dsusp[t] && (el = GetTickCount64() - t0) < 10000)
		WaitForSingleObject(u->park_ev, (DWORD)(10000 - el));
	if (!u->dsusp[t]) {
		DWORD tc = 0;
		GetExitCodeThread(u->th[t], &tc);
		eprintf("ydkd-xnu: 新しいスレッドが入口で止まらない (枠 %d の状態 %d、スレッド %s、VEH が見た例外 %u 回、"
			"最後 %#x rip %#llx、入口 %#llx)\n", t, s->state, tc == STILL_ACTIVE ? "生きている" : "終わった", s->nexc,
			s->last_code, (unsigned long long)s->last_rip, (unsigned long long)u->sh->park_rip);
		return -1;
	}
	int32_t rr = resume_suspended(u, t, regs, 0);
	if (ydk_perf) {
		InterlockedIncrement64(&perf_thr_n);
		InterlockedAdd64(&perf_thr_tsc, (LONG64)(__rdtsc() - tt0));
	}
	return rr;
}

/*
 * 調べ (VEH の口、環境変数 YDK_VEH_CHECK=1): 再開する前に、ゲストの rsp の下 8KB が ydkproc に書ける形で置かれているかを
 * Windows に問う。置かれていないと、次の例外の記録を積めずに ydkproc が消える (arch 層の prefault_stack は XNU の PTE しか
 * 見ない)。足りなければ記録に出す (50 行まで)
 */
static void veh_check_stack(struct uproc *u, int32_t upid, int t, uint64_t rsp, const char *why)
{
	static int on = -1;
	static volatile LONG lines;
	if (on < 0) {
		const char *e = getenv("YDK_VEH_CHECK");
		on = e && *e == '1';
	}
	if (!on || u->use_debug || rsp < 0x20000 || lines >= 50)
		return;
	for (uint64_t va = (rsp - 8192) & ~0xfffull; va <= ((rsp - 1) & ~0xfffull); va += 4096) {
		MEMORY_BASIC_INFORMATION mbi;
		if (!VirtualQueryEx(u->proc, (LPCVOID)(uintptr_t)va, &mbi, sizeof mbi))
			continue;
		DWORD p = mbi.Protect & 0xff;
		int ok = mbi.State == MEM_COMMIT && (p == PAGE_READWRITE || p == PAGE_EXECUTE_READWRITE || p == PAGE_WRITECOPY ||
						     p == PAGE_EXECUTE_WRITECOPY);
		if (!ok && InterlockedIncrement(&lines) <= 50)
			eprintf("ydkd-xnu: VEH の調べ (%s): ydkproc %d (%s) 枠 %d rsp %#llx の下のページ %#llx が書けない "
				"(状態 %#lx、保護 %#lx、型 %#lx)\n", why, upid, u->name[0] ? u->name : "?", t, (unsigned long long)rsp,
				(unsigned long long)va, (unsigned long)mbi.State, (unsigned long)mbi.Protect, (unsigned long)mbi.Type);
	}
}

/*
 * XNU の優先度の組 (host.h の YDK_UREGS_CLS) を、枠のホストのスレッドに写す。変わった時だけ (2026-12-25)。
 * 環境変数 YDK_UTHREAD_QOS のビット: 1 画面と操作 → HIGHEST (BELOW_NORMAL の中で +2。vCPU と同じ高さ)、2 リアルタイム → TIME_CRITICAL、
 * 4 裏の仕事 → 省電力の絞り (E コアへ。優先度は下げない: 錠を持ったまま止まると、画面の側が待たされる)。--a64 の時の既定は 7、0 で前の形。
 * ビルドなどで CPU が一杯の時に、WindowServer とアプリの主のスレッドが、コンパイラーや裏のデーモンと同じ列に並んでいた
 */
static void thr_class(struct uproc *u, int32_t t, int cls)
{
	static int mode = -1;
	if (mode < 0) {
		const char *e = getenv("YDK_UTHREAD_QOS");
		mode = e && *e ? atoi(e) & 7 : 0;
	}
	if (cls == YDK_CLS_UI ? !(mode & 1) : cls == YDK_CLS_RT ? !(mode & 2) : cls == YDK_CLS_BG ? !(mode & 4) : 0)
		cls = YDK_CLS_NORMAL;
	const int was = u->pcls[t];
	if (was == cls || !u->th[t])
		return;
	u->pcls[t] = (uint8_t)cls;
	SetThreadPriority(u->th[t], cls == YDK_CLS_UI ? THREAD_PRIORITY_HIGHEST : cls == YDK_CLS_RT ? THREAD_PRIORITY_TIME_CRITICAL : THREAD_PRIORITY_NORMAL);
	if (was == YDK_CLS_BG || cls == YDK_CLS_BG) {
		THREAD_POWER_THROTTLING_STATE st = {.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION, .ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED,
						    .StateMask = cls == YDK_CLS_BG ? THREAD_POWER_THROTTLING_EXECUTION_SPEED : 0};
		typedef BOOL(WINAPI * sti_t)(HANDLE, THREAD_INFORMATION_CLASS, LPVOID, DWORD);
		static sti_t sti;
		if (!sti)
			sti = (sti_t)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetThreadInformation");
		if (sti)
			sti(u->th[t], (THREAD_INFORMATION_CLASS)3 /* ThreadPowerThrottling */, &st, sizeof st);
	}
}

static int32_t uproc_run_in(int32_t upid, int32_t *utid, const struct ydk_uregs *regs, int cls);
int32_t uproc_run(int32_t upid, int32_t *utid, const struct ydk_uregs *regs)
{
	struct ydk_uregs r = *regs;
	const int cls = (int)(r.rflags >> YDK_UREGS_CLS_SHIFT & 3);
	const uint8_t ss = (r.rflags & YDK_UREGS_STEP) != 0;
	r.rflags &= ~(YDK_UREGS_CLS | YDK_UREGS_STEP);
	struct uproc *u = *utid > 0 && *utid < YDK_USLOTS ? get(upid) : NULL;
	if (u && u->pcls[*utid] != cls)
		thr_class(u, *utid, cls);
	if (u && u->sh->a64_ss[*utid] != ss)
		u->sh->a64_ss[*utid] = ss;
	return uproc_run_in(upid, utid, &r, cls | ss << 2);
}
/* 休止していた u->sv を再マップする (trim_rw を排他で持って呼ぶ) */
static void sv_wake_locked(struct uproc *u)
{
	if (!u->a64_hib)
		return;
	map_lock(u, "wake");
	AcquireSRWLockExclusive(&u->sv_lock);
	if (u->sv_hibernated) {
		for (size_t i = 0; i < u->nsv; i++) {
			if (!u->sv[i].hib)
				continue;
			void *lo = (void *)(uintptr_t)u->sv[i].lo;
			SIZE_T len = (SIZE_T)(u->sv[i].hi - u->sv[i].lo);
			int ok = 1;
			if (u->sv[i].hib == 2)
				ok = sv_va2(u->proc, lo, len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0) == lo;
			if (ok)
				ok = sv_mv3(u->sv[i].sec, u->proc, lo, u->sv[i].foff, len, MEM_REPLACE_PLACEHOLDER, u->sv[i].prot, NULL, 0) == lo;
			if (!ok) {
				static volatile LONG logged;
				if (InterlockedIncrement(&logged) <= 16)
					eprintf("ydkd-xnu: 休止した共有キャッシュのビューを戻せない: ydkproc %d (%s) %#llx〜%#llx hib=%u (err=%lu)\n",
						(int)(u - up), u->name[0] ? u->name : "?", (unsigned long long)u->sv[i].lo,
						(unsigned long long)u->sv[i].hi, (unsigned)u->sv[i].hib, GetLastError());
			} else {
				u->sv[i].hib = 0;
			}
		}
		u->sv_hibernated = 0;
		InterlockedIncrement64(&perf_a64_trim_wake);
	}
	u->a64_hib = 0;
	ReleaseSRWLockExclusive(&u->sv_lock);
	LeaveCriticalSection(&u->map_cs);
}

/* arm64 スレッドを安全終了させて a64_thr / hctx / ev_child を解放する (u->cs 保持中)。終了を確認できたら 1 */
static int a64_clean_exit_slot(struct uproc *u, int utid, DWORD wait_ms)
{
	struct ydk_uslot *s = &u->sh->slot[utid];
	s->fresh_fp = 2;
	InterlockedExchange((volatile LONG *)&s->state, US_USER);
	SetEvent(u->ev[utid]);
	if (WaitForSingleObject(u->th[utid], wait_ms) == WAIT_OBJECT_0) {
		InterlockedIncrement64(&perf_a64_thr_clean);
		return 1;
	}
	return 0;
}

static void a64_clear_slot(struct uproc *u, int utid)
{
	struct ydk_uslot *s = &u->sh->slot[utid];
	u->idle[utid] = 0;
	CloseHandle(u->th[utid]);
	CloseHandle(u->ev[utid]);
	u->th[utid] = NULL;
	u->ev[utid] = NULL;
	s->child_spinning = 0;
	s->fresh_fp = 0;
	s->ulock_wait = 0;
	s->ulock_abort = 0;
	s->a64_stop = 0;
	s->a64_set = 0;
	s->t_post = 0;
	s->t_run = 0;
	s->a64_cpu = 0;
	s->state = US_FREE;
	u->gsb[utid] = 0;
	u->teb[utid] = 0;
	u->tslot_set[utid] = 0;
	u->poisoned[utid] = 0;
}

static inline uint32_t hib_bloom_bit(uint64_t chunk64k)
{
	return (uint32_t)(((chunk64k >> 16) * 0x9e3779b97f4a7c15ull) >> 53); /* 0..2047 */
}

static void hib_note_range(struct uproc *u, uint64_t lo, uint64_t hi)
{
	for (uint64_t c = lo; c < hi; c += 0x10000) {
		uint32_t b = hib_bloom_bit(c);
		InterlockedOr64(&u->hib_bloom[b >> 6], (LONG64)(1ull << (b & 63)));
	}
	uint64_t cur_lo = (uint64_t)u->hib_lo;
	if (!cur_lo || lo < cur_lo)
		InterlockedExchange64(&u->hib_lo, (LONG64)lo);
	uint64_t cur_hi = (uint64_t)u->hib_hi;
	if (hi > cur_hi)
		InterlockedExchange64(&u->hib_hi, (LONG64)hi);
}

/* 休止中 arm64 プロセスの通常ゲストビュー (u->mapped) を 64 KB 塊単位で MEM_FREE へ戻す (map_cs + sv_lock 共有保持中) */
static void map_hib_locked(struct uproc *u)
{
	struct pageset *s = u->mapped;
	if (!s || !s->n || !sv_uv2 || !a64_map_hib_on())
		return;
	pta_evict(u, 0, UINT64_MAX);
	const uint64_t lo_lim = 0x100000000ull, hi_lim = 0x7ff000000000ull;
	int64_t nhib_pg = 0;
	if (u->mapped_hib_n == 0) {
		u->hib_lo = 0;
		u->hib_hi = 0;
		memset((void *)u->hib_bloom, 0, sizeof u->hib_bloom);
	}

	/* パス 1: PS_BIG (64 KB 以上の大ビュー) をビュー単位で即 MEM_FREE 解放 */
	for (size_t j = 0; j < s->cap; j++) {
		uint64_t a = s->slot[j];
		if (a <= 1)
			continue;
		uint64_t val = s->val[j];
		if (!(val & PS_BIG) || (val & PS_HIB) || !(val & 0x800u))
			continue;
		uint64_t vsz = 0, vh = big_head(u, a, &vsz);
		if (vh < lo_lim || vh + vsz > hi_lim || ((vh | vsz) & 0xffffull) ||
		    busy_hit(u, vh, vh + vsz) || sv_hit_locked(u, vh, vh + vsz))
			continue;
		int all_ok = 1;
		for (uint64_t o = 0; o < vsz; o += 0x1000) {
			uint64_t pv = ps_val(s, vh + o);
			if (!(pv & PS_BIG) || (pv & PS_HIB) || !(pv & 0x800u)) {
				all_ok = 0;
				break;
			}
		}
		if (!all_ok)
			continue;
		hib_note_range(u, vh, vh + vsz);
		if (!sv_uv2(u->proc, (void *)(uintptr_t)vh, 0))
			continue;
		for (uint64_t o = 0; o < vsz; o += 0x10000) {
			if (u->hv)
				ps_del(u->hv, vh + o);
			if (u->ph64)
				ps_del(u->ph64, vh + o);
		}
		for (uint64_t o = 0; o < vsz; o += 0x1000) {
			size_t idx = ps_find(s, vh + o);
			if (idx != SIZE_MAX)
				s->val[idx] = (s->val[idx] & ~PS_BIG) | PS_HIB;
		}
		uint32_t np = (uint32_t)(vsz >> 12);
		InterlockedAdd(&u->mapped_hib_n, (LONG)np);
		nhib_pg += np;
	}

	/* パス 2: 4 KB ビュー群を 64 KB 塊単位で MEM_FREE 解放 */
	for (size_t j = 0; j < s->cap; j++) {
		uint64_t a = s->slot[j];
		if (a <= 1)
			continue;
		uint64_t val = s->val[j];
		if ((val & (PS_BIG | PS_HIB)) || !(val & 0x800u))
			continue;
		uint64_t c = a & ~0xffffull;
		if (c < lo_lim || c + 0x10000 > hi_lim || busy_hit(u, c, c + 0x10000) || sv_hit_locked(u, c, c + 0x10000))
			continue;
		int ok = 1, np = 0;
		size_t idxs[16];
		for (int k = 0; k < 16; k++) {
			size_t idx = ps_find(s, c + ((uint64_t)k << 12));
			idxs[k] = idx;
			if (idx == SIZE_MAX)
				continue;
			uint64_t pv = s->val[idx];
			if ((pv & (PS_BIG | PS_HIB)) || !(pv & 0x800u)) {
				ok = 0;
				break;
			}
			np++;
		}
		if (!ok || np == 0)
			continue;
		/* 塊 [c, c+64KB) が完全にビュー / placeholder / 空きだけで構成されていることを確認 */
		uint64_t mv[16];
		int nmv = 0;
		uint64_t cur = c;
		while (cur < c + 0x10000) {
			MEMORY_BASIC_INFORMATION mi;
			if (VirtualQueryEx(u->proc, (void *)(uintptr_t)cur, &mi, sizeof mi) != sizeof mi || !mi.RegionSize) {
				ok = 0;
				break;
			}
			uint64_t b = (uint64_t)(uintptr_t)mi.BaseAddress, e = b + mi.RegionSize;
			if (e <= cur) {
				ok = 0;
				break;
			}
			if (mi.State == MEM_FREE) {
				cur = e < c + 0x10000 ? e : c + 0x10000;
				continue;
			}
			if (b < c || e > c + 0x10000 || (uint64_t)(uintptr_t)mi.AllocationBase != b) {
				ok = 0;
				break;
			}
			if (mi.Type == MEM_MAPPED) {
				if (nmv >= 16) {
					ok = 0;
					break;
				}
				mv[nmv++] = b;
			} else if (!(mi.State == MEM_RESERVE && mi.Type == MEM_PRIVATE && mi.AllocationProtect == PAGE_NOACCESS)) {
				ok = 0;
				break;
			}
			cur = e;
		}
		if (!ok || nmv == 0)
			continue;
		hib_note_range(u, c, c + 0x10000);
		int unmapped_all = 1;
		for (int i = 0; i < nmv; i++) {
			if (!sv_uv2(u->proc, (void *)(uintptr_t)mv[i], MEM_PRESERVE_PLACEHOLDER)) {
				unmapped_all = 0;
				break;
			}
		}
		if (!unmapped_all)
			continue;
		/* 塊内の placeholder 連続区間をまとめて MEM_FREE へ解放 */
		int freed_all = 1;
		cur = c;
		while (cur < c + 0x10000) {
			MEMORY_BASIC_INFORMATION mi;
			if (VirtualQueryEx(u->proc, (void *)(uintptr_t)cur, &mi, sizeof mi) != sizeof mi || !mi.RegionSize) {
				freed_all = 0;
				break;
			}
			uint64_t b = (uint64_t)(uintptr_t)mi.BaseAddress, e = b + mi.RegionSize;
			if (mi.State == MEM_FREE) {
				cur = e < c + 0x10000 ? e : c + 0x10000;
				continue;
			}
			if (mi.State != MEM_RESERVE || mi.Type != MEM_PRIVATE || mi.AllocationProtect != PAGE_NOACCESS || b < c || e > c + 0x10000) {
				freed_all = 0;
				break;
			}
			uint64_t run_lo = b, run_hi = e;
			int cnt = 1;
			while (run_hi < c + 0x10000) {
				MEMORY_BASIC_INFORMATION m2;
				if (VirtualQueryEx(u->proc, (void *)(uintptr_t)run_hi, &m2, sizeof m2) != sizeof m2 || !m2.RegionSize)
					break;
				uint64_t b2 = (uint64_t)(uintptr_t)m2.BaseAddress, e2 = b2 + m2.RegionSize;
				if (b2 != run_hi || m2.State != MEM_RESERVE || m2.Type != MEM_PRIVATE ||
				    m2.AllocationProtect != PAGE_NOACCESS || e2 > c + 0x10000)
					break;
				run_hi = e2;
				cnt++;
			}
			if (cnt > 1)
				(void)VirtualFreeEx(u->proc, (void *)(uintptr_t)run_lo, (SIZE_T)(run_hi - run_lo),
						    MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
			if (!VirtualFreeEx(u->proc, (void *)(uintptr_t)run_lo, 0, MEM_RELEASE)) {
				freed_all = 0;
				break;
			}
			cur = run_hi;
		}
		if (freed_all) {
			if (u->ph)
				ps_range(u->ph, c, c + 0x10000, 1);
			if (u->ph64)
				ps_del(u->ph64, c);
		}
		for (int k = 0; k < 16; k++) {
			if (idxs[k] != SIZE_MAX)
				s->val[idxs[k]] |= PS_HIB;
		}
		InterlockedAdd(&u->mapped_hib_n, np);
		nhib_pg += np;
	}
	if (nhib_pg)
		InterlockedAdd64(&perf_a64_map_hib_pg, nhib_pg);
	/* 休止後に空になった pageset (ph / ph64 / hv) を解放して ydkd-xnu 側ヒープも返す */
	if (u->ph && u->ph->n == 0) {
		ps_free(u->ph);
		free(u->ph);
		u->ph = NULL;
	}
	if (u->ph64 && u->ph64->n == 0) {
		ps_free(u->ph64);
		free(u->ph64);
		u->ph64 = NULL;
	}
	if (u->hv && u->hv->n == 0) {
		ps_free(u->hv);
		free(u->hv);
		u->hv = NULL;
	}
}

/* 休止中の u->mapped ページ (PS_HIB) で起きたフォルトを XNU を通さずに 64 KB 塊単位で即時復帰する。解決できたら 1 */
static int hib_fault_try(struct uproc *u, int32_t id, int t)
{
	if (!u->a64 || !u->mapped_hib_n)
		return 0;
	struct ydk_uslot *s = &u->sh->slot[t];
	if (s->kind != YDK_UEV_FAULT)
		return 0;
	uint64_t va = s->addr & ~0xfffull;
	uint64_t lo = (uint64_t)u->hib_lo, hi = (uint64_t)u->hib_hi;
	if (va < lo || va >= hi)
		return 0;
	uint32_t bb = hib_bloom_bit(va & ~0xffffull);
	if (!((uint64_t)u->hib_bloom[bb >> 6] & (1ull << (bb & 63))))
		return 0;
	map_lock(u, "hibfault");
	uint64_t cur = u->mapped ? ps_val(u->mapped, va) : 0;
	if (!(cur & PS_HIB)) {
		LeaveCriticalSection(&u->map_cs);
		return 0;
	}
	uint32_t prot = (uint32_t)(cur & 7);
	/* 本物の権限違反 (書き込み不可ページへの書き込み = COW 等、実行不可への実行) は XNU の vm_fault へ渡す */
	if (((s->err & 2) && !(prot & YDK_PROT_WRITE)) || ((s->err & 0x10) && !(prot & YDK_PROT_EXEC))) {
		LeaveCriticalSection(&u->map_cs);
		return 0;
	}
	uint64_t c = va & ~0xffffull;
	int all16 = 1, nhas = 0;
	uint64_t pa0 = 0, p_pa[16];
	uint32_t pr0 = 0, p_pr[16];
	uint8_t p_has[16];
	for (int k = 0; k < 16; k++) {
		uint64_t v = ps_val(u->mapped, c + ((uint64_t)k << 12));
		if (v & PS_HIB) {
			p_has[k] = 1;
			p_pa[k] = v & ~0xfffull;
			p_pr[k] = (uint32_t)(v & 7);
			nhas++;
			if (k == 0) {
				pa0 = p_pa[0];
				pr0 = p_pr[0];
			} else if (p_pa[k] != pa0 + ((uint64_t)k << 12) || p_pr[k] != pr0) {
				all16 = 0;
			}
		} else {
			p_has[k] = 0;
			all16 = 0;
		}
	}
	int32_t rr = 0;
	if (all16 && bigview_on()) {
		for (int k = 0; k < 16; k++)
			ps_del(u->mapped, c + ((uint64_t)k << 12));
		InterlockedAdd(&u->mapped_hib_n, -16);
		if (big_map_try(u, c, pa0, pr0) != 0) {
			for (int k = 0; k < 16; k++)
				rr |= umap_locked(id, c + ((uint64_t)k << 12), pa0 + ((uint64_t)k << 12), 0x1000, pr0);
		}
	} else {
		for (int k = 0; k < 16; k++) {
			if (!p_has[k])
				continue;
			rr |= umap_locked(id, c + ((uint64_t)k << 12), p_pa[k], 0x1000, p_pr[k]);
		}
	}
	LeaveCriticalSection(&u->map_cs);
	if (rr != 0)
		return 0;
	InterlockedIncrement64(&perf_a64_map_wake_n);
	InterlockedAdd64(&perf_a64_map_wake_pg, nhas);
	uint32_t now_s = (uint32_t)(GetTickCount64() >> 10);
	if (u->a64_last_sec != now_s)
		u->a64_last_sec = now_s;
	InterlockedExchange((volatile LONG *)&s->state, US_USER);
	if (!s->child_spinning)
		SetEvent(u->ev[t]);
	return 1;
}

/* 一定時間動きのない arm64 ydkproc のキャッシュ (JIT/AOT/遅延ビュー/共有キャッシュ影/通常ビュー/余剰アイドルスレッド) を回収する */
static void a64_trim_one(int32_t id, uint32_t now_s)
{
	int how = uproc_read_enter(RD_CPUS - 1, id);
	struct uproc *u = get(id);
	if (!u || !u->a64 || u->destroying || u->a64_trimmed || !u->proc || !u->sh ||
	    (uint32_t)(now_s - u->a64_last_sec) < (uint32_t)a64_trim_sec) {
		uproc_read_exit(RD_CPUS - 1, how);
		return;
	}
	if (!TryAcquireSRWLockExclusive(&u->trim_rw)) {
		uproc_read_exit(RD_CPUS - 1, how);
		return;
	}
	if (u->used != UP_READY || u->destroying || u->a64_trimmed ||
	    (uint32_t)(now_s - u->a64_last_sec) < (uint32_t)a64_trim_sec ||
	    WaitForSingleObject(u->proc, 0) != WAIT_TIMEOUT) {
		ReleaseSRWLockExclusive(&u->trim_rw);
		uproc_read_exit(RD_CPUS - 1, how);
		return;
	}
	EnterCriticalSection(&u->cs);
	/* 作成済みで未回収の作り置きスレッド (u->pool[i] == 1, mk[i].ready == 1) をここで回収する。これをしないと 2 本以上のプロセスが永久に縮小されない */
	pool_harvest(u);
	int hi = (int)u->slot_hi;
	if (hi >= YDK_USLOTS)
		hi = YDK_USLOTS - 1;
	int all_idle = 1, live_cnt = 0;
	for (int i = 1; i <= hi && all_idle; i++) {
		if (u->pool[i]) {
			InterlockedIncrement64(&perf_a64_trim_skip_pool);
			all_idle = 0;
			break;
		}
		if (!u->th[i])
			continue;
		struct ydk_uslot *s = &u->sh->slot[i];
		if (u->dsusp[i] || s->child_spinning || s->ulock_wait) {
			InterlockedIncrement64(&perf_a64_trim_skip_ulock);
			all_idle = 0;
			break;
		}
		if (u->idle[i]) {
			if (s->state != US_FREE) {
				InterlockedIncrement64(&perf_a64_trim_skip_state);
				all_idle = 0;
			}
		} else {
			if (s->state != US_KERNEL) {
				InterlockedIncrement64(&perf_a64_trim_skip_state);
				all_idle = 0;
			} else {
				live_cnt++;
			}
		}
	}
	if (!all_idle || __atomic_load_n(&u->async_lane, __ATOMIC_ACQUIRE) != 0)
		goto out_cs;

	/* 使い回し待ちスレッドを安全終了してスタック + a64_thr を返す (現役スレッドが別にあれば枠 1 のアイドルも解放) */
	for (int i = live_cnt > 0 ? 1 : 2; i <= hi; i++) {
		if (u->idle[i] && u->th[i] && u->sh->slot[i].state == US_FREE && !u->dsusp[i]) {
			if (a64_clean_exit_slot(u, i, 500)) {
				a64_clear_slot(u, i);
				InterlockedIncrement64(&perf_a64_trim_idle_thr);
			} else {
				goto out_cs;
			}
		}
	}

	/* ydkproc 内部 (JIT/AOT/遅延ビュー/jc2/img) の縮小を mk スレッドへ頼む */
	if (!u->mk_ev && u->sh->mk_event &&
	    !DuplicateHandle(u->proc, (HANDLE)(uintptr_t)u->sh->mk_event, GetCurrentProcess(), &u->mk_ev, EVENT_MODIFY_STATE, FALSE, 0))
		u->mk_ev = NULL;
	if (u->mk_ev && __atomic_load_n(&u->sh->a64_recycle, __ATOMIC_ACQUIRE) == 0) {
		InterlockedExchange((volatile LONG *)&u->sh->a64_recycle, 10);
		SetEvent(u->mk_ev);
		ULONGLONG w0 = GetTickCount64();
		for (int w = 0; __atomic_load_n(&u->sh->a64_recycle, __ATOMIC_ACQUIRE) == 10; w++) {
			if (w % 32 == 31 && WaitForSingleObject(u->proc, 0) != WAIT_TIMEOUT)
				break;
			if (GetTickCount64() - w0 > 5000)
				break;
			if (w < 200)
				YieldProcessor();
			else
				Sleep(1);
		}
		LONG res = InterlockedExchange((volatile LONG *)&u->sh->a64_recycle, 0);
		if (res == 11)
			InterlockedIncrement64(&perf_a64_trim_child_ok);
		else
			InterlockedIncrement64(&perf_a64_trim_child_skip);
	}

	/* 共有キャッシュの影ビュー (u->sv) と通常ゲストビュー (u->mapped) を外してページテーブルを返す */
	if (sv_uv2 && sv_va2 && sv_mv3) {
		map_lock(u, "hib");
		if (u->nsv) {
			AcquireSRWLockExclusive(&u->sv_lock);
			size_t nhib = 0, ndrop = 0, out = 0, n_unconf = 0;
			for (size_t i = 0; i < u->nsv; i++) {
				struct sview e = u->sv[i];
				uint64_t lo = e.lo, hi_v = e.hi;
				/* 使い回しで持ち越した未確定かつ 64 KB 境界揃いのビューは休止せず即破棄 (復帰時に張り直す必要もない) */
				if (!e.confirmed && ((lo | hi_v) & 0xffffull) == 0) {
					if (!e.hib) {
						if (sv_uv2(u->proc, (void *)(uintptr_t)lo, 0)) {
							ndrop++;
							continue;
						}
					} else if (e.hib == 2) {
						ndrop++;
						continue;
					}
				}
				if (!e.hib) {
					if (((lo | hi_v) & 0xffffull) == 0) {
						if (sv_uv2(u->proc, (void *)(uintptr_t)lo, 0)) {
							e.hib = 2;
							nhib++;
						}
					} else {
						if (sv_uv2(u->proc, (void *)(uintptr_t)lo, MEM_PRESERVE_PLACEHOLDER)) {
							e.hib = 1;
							nhib++;
						}
					}
				} else {
					nhib++;
				}
				if (!e.confirmed)
					n_unconf++;
				u->sv[out++] = e;
			}
			u->nsv = out;
			if (!n_unconf)
				u->warm_unconfirmed = 0;
			if (nhib) {
				u->sv_hibernated = 1;
				u->a64_hib = 2;
			} else {
				u->sv_hibernated = 0;
				u->a64_hib = 0;
			}
			if (nhib + ndrop)
				InterlockedAdd64(&perf_a64_trim_sv, (LONG64)(nhib + ndrop));
			ReleaseSRWLockExclusive(&u->sv_lock);
		}
		AcquireSRWLockShared(&u->sv_lock);
		map_hib_locked(u);
		ReleaseSRWLockShared(&u->sv_lock);
		LeaveCriticalSection(&u->map_cs);
	}
	u->a64_trimmed = 1;
	InterlockedIncrement64(&perf_a64_trim_n);
out_cs:
	LeaveCriticalSection(&u->cs);
	ReleaseSRWLockExclusive(&u->trim_rw);
	uproc_read_exit(RD_CPUS - 1, how);
}

static DWORD WINAPI a64_trim_thread(void *arg)
{
	(void)arg;
	DWORD period = a64_trim_sec < 5 ? 1000 : 5000;
	for (;;) {
		Sleep(period);
		uint32_t now_s = (uint32_t)(GetTickCount64() >> 10);
		for (int32_t id = 1; id <= MAX_UPROC; id++) {
			if (up[id].used != UP_READY || !up[id].a64 || up[id].destroying || up[id].a64_trimmed)
				continue;
			if ((uint32_t)(now_s - up[id].a64_last_sec) < (uint32_t)a64_trim_sec)
				continue;
			a64_trim_one(id, now_s);
		}
	}
	return 0;
}

static int32_t uproc_run_in(int32_t upid, int32_t *utid, const struct ydk_uregs *regs, int cls)
{
	struct uproc *u = get(upid);
	if (u)
		uproc_async_drain(u, upid);
	if (u)
		veh_check_stack(u, upid, *utid, regs->gpr[4], *utid ? "再開" : "新しいスレッド");
	if (!u) {
		/* 失敗の訳 (システム終了の途中の panic「cannot run user thread」の調べ。perf-3.md の 7) */
		eprintf("ydkd-xnu: urun: ydkproc %d が使えない (状態 %d、utid %d、rip %#llx)\n", upid,
			upid > 0 && upid <= MAX_UPROC ? (int)up[upid].used : -1, *utid, (unsigned long long)regs->rip);
		return -1;
	}
	int locked_trim = 0;
	if (u->a64) {
		uint32_t now_s = (uint32_t)(GetTickCount64() >> 10);
		if (u->a64_last_sec != now_s)
			u->a64_last_sec = now_s;
		if (u->a64_trimmed)
			u->a64_trimmed = 0;
		AcquireSRWLockShared(&u->trim_rw);
		while (u->a64_hib) {
			ReleaseSRWLockShared(&u->trim_rw);
			AcquireSRWLockExclusive(&u->trim_rw);
			if (u->a64_hib)
				sv_wake_locked(u);
			ReleaseSRWLockExclusive(&u->trim_rw);
			AcquireSRWLockShared(&u->trim_rw);
		}
		locked_trim = 1;
	}
	int32_t ret = 0;
	int32_t t = *utid;
	if (t == 0) {
		EnterCriticalSection(&u->cs);
		ret = run_new_thread(u, utid, regs, cls);
		LeaveCriticalSection(&u->cs);
		if (ret != 0)
			eprintf("ydkd-xnu: urun: ydkproc %d (%s) に新しいスレッドを走らせられない (rip %#llx、終わらせ中 %ld)\n", upid,
				u->name[0] ? u->name : "?", (unsigned long long)regs->rip, (long)u->destroying);
	} else {
		if (t <= 0 || t >= YDK_USLOTS || !u->th[t]) {
			eprintf("ydkd-xnu: urun: ydkproc %d の枠 %d にスレッドが無い\n", upid, t);
			ret = -1;
		} else {
			struct ydk_uslot *s = &u->sh->slot[t];
			if (u->dsusp[t]) {
				ret = resume_suspended(u, t, regs, 1); /* デバッガーの口のトラップで止めたスレッド */
			} else if (regs->rflags & YDK_UREGS_ASIS) {
				eprintf("ydkd-xnu: urun: 枠 %d は止めていないのに「そのまま続ける」を頼まれた\n", t);
				ret = -1;
			} else if (s->state == US_STOPPED) {
				ret = resume_suspended(u, t, regs, 0); /* uproc_stop で止めたスレッド */
			} else {
				s->regs = *regs;
				s->t_run = __rdtsc();
				/*
				 * 枠の道で続けるのは、VEH の口のトラップと syscall の速い経路。どちらも ydkproc が TlsSlots[63] に gsbase を
				 * 書くので、デバッガーの口の覚え (resume_suspended が書いた値) もそれに合わせる
				 */
				u->tslot[t] = regs->gsbase;
				u->tslot_set[t] = 1;
				InterlockedExchange((volatile LONG *)&s->state, US_USER);
				/* 相手が空回りで待っていれば、イベントは鳴らさない (ushared.h の YDK_SPIN_US) */
				if (!s->child_spinning)
					SetEvent(u->ev[t]);
			}
		}
	}
	if (locked_trim)
		ReleaseSRWLockShared(&u->trim_rw);
	return ret;
}

/* デバッガーが書いた番地を覚える (host ops 版 34 の udbg_site。パッチ 0036) */
int32_t uproc_dbg_site(int32_t upid, uint64_t addr, uint64_t len)
{
	struct uproc *u = get(upid);
	if (!u || !len)
		return -1;
	if (len & YDK_DBGSITE_A64) {
		if (!u->a64 || !u->sh)
			return 0;
		EnterCriticalSection(&u->cs);
		/* 捨てるのはページごとなので、まだ済んでいない同じページは 1 つにする (debugserver は 1 か所に、書き込みとキャッシュの掃除の 2 回来る) */
		const uint32_t n = u->sh->a64_dbg_n;
		const uint64_t lo = addr & ~0xfffull, sz = ((addr + (len & ~YDK_DBGSITE_A64) + 0xfff) & ~0xfffull) - lo;
		int dup = 0;
		for (uint32_t k = __atomic_load_n(&u->sh->a64_dbg_seen, __ATOMIC_ACQUIRE); k != n && n - k <= YDK_A64DBG_N && !dup; k++)
			dup = u->sh->a64_dbg[k % YDK_A64DBG_N].addr == lo && u->sh->a64_dbg[k % YDK_A64DBG_N].len == sz;
		if (dup && __atomic_load_n(&u->sh->a64_dbg_seen, __ATOMIC_SEQ_CST) == n)
			dup = 0; /* 見ている間に済んだ: もう一度頼む */
		if (!dup) {
			u->sh->a64_dbg[n % YDK_A64DBG_N].addr = lo;
			u->sh->a64_dbg[n % YDK_A64DBG_N].len = sz;
			__atomic_store_n(&u->sh->a64_dbg_n, n + 1, __ATOMIC_SEQ_CST);
		}
		/* 変換したコードの途中 (フォルトの答え待ちなど) にいるスレッドも、次の切れ目で一度出てこさせる */
		for (int i = 1; i <= (int)u->slot_hi && i < YDK_USLOTS; i++)
			if (u->sh->slot[i].state != US_FREE)
				InterlockedExchange((volatile LONG *)&u->sh->slot[i].a64_stop, 1);
		LeaveCriticalSection(&u->cs);
		return 0;
	}
	if (u->a64)
		return 0;
	LONG k = InterlockedIncrement(&u->dbgs_n) - 1;
	int i = (int)(k % UDBGS_N);
	u->dbgs_hi[i] = 0; /* 書き終えるまでは当たらないように */
	MemoryBarrier();
	u->dbgs_lo[i] = addr;
	MemoryBarrier();
	u->dbgs_hi[i] = addr + len;
	return 0;
}

/* at がデバッガーの書いた所か (そこの int3 は本物のブレークポイント) */
static int dbg_site_hit(struct uproc *u, uint64_t at)
{
	LONG n = u->dbgs_n;
	if (n > UDBGS_N)
		n = UDBGS_N;
	for (LONG i = 0; i < n; i++)
		if (at >= u->dbgs_lo[i] && at < u->dbgs_hi[i])
			return 1;
	return 0;
}

/* トラップで止めてあるスレッドのレジスタを取る (host ops 版 27 の ugetregs。レジスタを後で取る形の取り直し) */
int32_t uproc_getregs(int32_t upid, int32_t utid, struct ydk_uregs *regs)
{
	struct uproc *u = get(upid);
	if (!u || utid <= 0 || utid >= YDK_USLOTS || !u->th[utid] || !u->dsusp[utid]) {
		eprintf("ydkd-xnu: ugetregs: ydkproc %d の枠 %d は止めていない\n", upid, utid);
		return -1;
	}
	uint64_t t0 = ydk_perf ? __rdtsc() : 0;
	CONTEXT c = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
	if (!GetThreadContext(u->th[utid], &c)) {
		eprintf("ydkd-xnu: ugetregs: 枠 %d のレジスタを読めない (err=%lu)\n", utid, GetLastError());
		return -1;
	}
	const DWORD64 *g = &c.Rax;
	for (int i = 0; i < 16; i++)
		regs->gpr[i] = g[i];
	regs->rip = c.Rip;
	regs->rflags = c.EFlags;
	regs->gsbase = 0;
	/* 再開の比べ (resume_suspended) にも使う: カーネルが変えなければ SetThreadContext を省ける */
	u->tctx[utid] = *regs;
	u->tctx_valid[utid] = 1;
	if (ydk_perf) {
		InterlockedIncrement64(&perf_lazy_fill);
		InterlockedAdd64(&perf_lazy_fill_tsc, (LONG64)(__rdtsc() - t0));
	}
	return 0;
}

/* arm64 のスレッドのレジスタを読み書きする (host ops 版 47 の ua64)。XNU に渡してある間だけ、ydkproc の中の a64_cpu が正しい */
int32_t uproc_a64(int32_t upid, int32_t utid, struct ydk_a64_regs *r, uint32_t write)
{
	struct uproc *u = get(upid);
	if (!u || !u->a64 || !u->sh || utid <= 0 || utid >= YDK_USLOTS)
		return -1;
	struct ydk_uslot *s = &u->sh->slot[utid];
	struct a64_cpu c;
	SIZE_T n = 0;
	_Static_assert(sizeof c.v == sizeof r->v && sizeof c.x == sizeof r->x, "a64 regs");
	if (!s->a64_cpu)
		return -1;
	if (s->state == US_USER) { /* まだ走っている: 切れ目で渡すように頼む (呼んだ側がもう一度聞く) */
		InterlockedExchange((volatile LONG *)&s->a64_stop, 1);
		return -2;
	}
	if ((s->state != US_PENDING && s->state != US_KERNEL) ||
	    !ReadProcessMemory(u->proc, (void *)(uintptr_t)s->a64_cpu, &c, sizeof c, &n) || n != sizeof c)
		return -1;
	if (!write) {
		memcpy(r->x, c.x, sizeof r->x);
		r->sp = c.sp;
		r->pc = c.pc;
		r->nzcv = c.nzcv;
		r->fpcr = c.fpcr;
		r->fpsr = c.fpsr;
		r->pad = 0;
		memcpy(r->v, c.v, sizeof r->v);
		return 0;
	}
	memcpy(c.x, r->x, sizeof c.x);
	c.sp = r->sp;
	c.pc = r->pc;
	c.nzcv = r->nzcv & 0xf0000000u;
	c.fpcr = r->fpcr;
	c.fpsr = r->fpsr;
	memcpy(c.v, r->v, sizeof c.v);
	c.ex_size = 0;
	if (!WriteProcessMemory(u->proc, (void *)(uintptr_t)s->a64_cpu, &c, sizeof c, &n) || n != sizeof c)
		return -1;
	InterlockedExchange((volatile LONG *)&s->a64_set, 1);
	return 0;
}

/*
 * ユーザーのモードのスレッドをその場で止める (host ops 版 10 の ustop)。ゲストのコード (物理メモリのビュー、
 * MEM_MAPPED) の途中なら、止めたままレジスタを返して 1。ホストのコード (ydkproc の VEH や host_wait、ntdll の
 * 例外の配り。MEM_IMAGE) の中なら、トラップがもうすぐ届くので、再開して 0
 */
static int32_t stop_locked(struct uproc *u, int32_t utid, struct ydk_uregs *regs);

int32_t uproc_stop(int32_t upid, int32_t utid, struct ydk_uregs *regs)
{
	struct uproc *u = get(upid);
	if (!u || utid <= 0 || utid >= YDK_USLOTS)
		return -1;
	/* 止める要求 (dbg_req) は ydkproc ごとに 1 つ */
	EnterCriticalSection(&u->cs);
	int32_t r = u->th[utid] ? stop_locked(u, utid, regs) : -1;
	LeaveCriticalSection(&u->cs);
	return r;
}

static int32_t stop_locked(struct uproc *u, int32_t utid, struct ydk_uregs *regs)
{
	struct ydk_uslot *s = &u->sh->slot[utid];
	if (s->state == US_STOPPED)
		return 1;
	if (s->state != US_USER)
		return 0;
	if (s->ulock_wait)
		InterlockedExchange((volatile LONG *)&s->ulock_abort, 1); /* YDK_ULOCK_LOCAL: WaitOnAddress から抜けて XNU へ戻させる */
	if (u->a64) {
		/* arm64: 走っている途中ではレジスタが揃わない。印を立て、インタプリタが自分から渡すのを待ってもらう */
		InterlockedExchange((volatile LONG *)&s->a64_stop, 1);
		return 0;
	}
	if (u->use_debug) {
		/* デバッグのスレッドに頼む (届いている知らせを先に処理してから止める) */
		u->dbg_req_utid = utid;
		u->dbg_req_regs = regs;
		InterlockedExchange(&u->dbg_req, 1);
		WaitForSingleObject(u->dbg_done, INFINITE);
		return u->dbg_req_result;
	}
	CONTEXT c = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
	for (int tries = 0;; tries++) {
		if (SuspendThread(u->th[utid]) == (DWORD)-1)
			return -1;
		if (!GetThreadContext(u->th[utid], &c) || s->state != US_USER) {
			ResumeThread(u->th[utid]);
			return 0;
		}
		/*
		 * ゲストのコード (物理メモリのビュー、MEM_MAPPED) か。MEM_IMAGE の表に入っていればホストのコード。共有キャッシュの
		 * ビュー (影) の中ならゲスト (そこは VirtualQueryEx で問わない)
		 */
		if (in_guest_code(u, c.Rip) && sv_hit(u, c.Rip, c.Rip + 1))
			break;
		if (in_guest_code(u, c.Rip)) {
			MEMORY_BASIC_INFORMATION mbi;
			if (vq(VQ_STOP, u->proc, c.Rip, &mbi) == 0) {
				ResumeThread(u->th[utid]);
				return 0;
			}
			if (mbi.Type == MEM_MAPPED)
				break;
		}
		/* ホストのコードの中: トラップを渡す途中か、速い経路からゲストへ戻る途中 (dbg_serve_stop と同じ) */
		ResumeThread(u->th[utid]);
		if (tries >= stop_retries())
			return 0;
		SwitchToThread();
	}
	const DWORD64 *g = &c.Rax;
	for (int i = 0; i < 16; i++)
		regs->gpr[i] = g[i];
	regs->rip = c.Rip;
	regs->rflags = c.EFlags;
	s->regs = *regs;
	InterlockedExchange((volatile LONG *)&s->state, US_STOPPED);
	return 1;
}

volatile int32_t uproc_poll_seen;

/* 1 つの ydkproc の枠 1〜t_lim から、待っているトラップを 1 つ受け取る。あれば 1 */
static int32_t poll_one(int32_t id, int full, struct ydk_uevent *ev)
{
	struct uproc *u = &up[id];
	if (u->used != UP_READY)
		return 0;
	int t_lim = full ? YDK_USLOTS - 1 : u->slot_hi;
	for (int t = 1; t <= t_lim; t++) {
		struct ydk_uslot *s = &u->sh->slot[t];
		if (s->state != US_PENDING)
			continue;
		if (InterlockedCompareExchange((volatile LONG *)&s->state, US_KERNEL, US_PENDING) != US_PENDING)
			continue;
		if (hib_fault_try(u, id, t))
			continue;
		if (t > u->slot_hi) {
			static volatile LONG missed;
			if (InterlockedIncrement(&missed) <= 20)
				eprintf("ydkd-xnu: *** uproc_poll が枠の上端の外のトラップを拾った (ydkproc %d 枠 %d、上端 %ld)。"
					"上端の更新に漏れがある ***\n", id, t, (long)u->slot_hi);
		}
		s->t_pick = __rdtsc();
		if (uproc_last_wake > s->t_post && uproc_last_wake <= s->t_pick) {
			st_n++;
			st_post2wake += uproc_last_wake - s->t_post;
			st_wake2pick += s->t_pick - uproc_last_wake;
		} else {
			st_nowake++;
		}
		ev->upid = id;
		ev->utid = t;
		ev->kind = s->kind;
		ev->code = s->code;
		ev->addr = s->addr;
		ev->err = s->err;
		ev->regs = s->regs;
		return 1;
	}
	return 0;
}

int32_t uproc_poll(struct ydk_uevent *ev)
{
	/*
	 * ydkproc は state を US_PENDING にしてから数を増やすので、ここで読んだ数までのトラップは、下の走査 (この呼び出しか、
	 * arch 層の続く呼び出し) で必ず見つかる
	 */
	uproc_poll_seen = mailbox ? mailbox->count : 0;
	/*
	 * 保険: 1 秒に 1 回、1 つの CPU だけが全部の番号と枠を見て、待ちの枠があるのに pend のビットが落ちている ydkproc の
	 * ビットを立て直す (取りこぼすとゲストのスレッドが黙って止まり続けるため)。受け取りはしない (下のふつうの道が拾う)。
	 * 置く側が state を書いてからビットを立てるまでの間に当たると、漏れでなくても数えるので、数は目安
	 */
	static volatile LONG64 last_full;
	LONG64 now = (LONG64)GetTickCount64(), prev = last_full;
	if (now - prev >= 1000 && InterlockedCompareExchange64(&last_full, now, prev) == prev) {
		for (int32_t id = 1; id <= MAX_UPROC; id++) {
			struct uproc *u = &up[id];
			if (u->used != UP_READY)
				continue;
			for (int t = 1; t < YDK_USLOTS; t++) {
				if (u->sh->slot[t].state != US_PENDING)
					continue;
				/* 見張られている枠 (ydk_kslot=1) は pend のビットを立てない形 (見張っている CPU が受け取る) */
				if (u->sh->slot[t].kernel_watching)
					continue;
				if (!(mailbox->pend[id >> 6] & ((LONG64)1 << (id & 63)))) {
					static volatile LONG fixed;
					LONG n = InterlockedIncrement(&fixed);
					if (n <= 20 || (n & (n - 1)) == 0)
						eprintf("ydkd-xnu: uproc_poll の見回り: ydkproc %d 枠 %d の待ちに pend のビットが無かった "
							"(%ld 回目。たまになら置く途中に当たっただけ。続くなら立て忘れ)\n", id, t, (long)n);
					YDK_PEND_SET(mailbox, id);
				}
				break;
			}
		}
	}
	/*
	 * pend のビットの立った ydkproc だけを見る。ビットは落としてから枠を見る (落とした後に置かれたものは、置く側が
	 * また立てる)。1 つ受け取ったら、同じ ydkproc にほかの待ちが残りうるので立て直す (次の poll が見て、無ければ落とす)
	 */
	for (int32_t w = 0; w <= MAX_UPROC >> 6; w++) {
		uint64_t bits = (uint64_t)mailbox->pend[w];
		while (bits) {
			int b = __builtin_ctzll(bits);
			bits &= bits - 1;
			int32_t id = w * 64 + b;
			InterlockedAnd64(&mailbox->pend[w], ~((LONG64)1 << b));
			if (id >= 1 && id <= MAX_UPROC && poll_one(id, 0, ev)) {
				InterlockedOr64(&mailbox->pend[w], (LONG64)1 << b);
				return 1;
			}
		}
	}
	return 0;
}

/*
 * host ops 版 39 の uslot (ydk_kslot=1): upid / utid の枠の state の番地。arch 層が直に呼ぶ (host_call を通らない。表を引く
 * だけ)。返した番地は、その ydkproc が消えるまで使える (arch 層はスレッドの upid / utid が変われば引き直す)
 */
volatile int32_t *uproc_uslot(int32_t upid, int32_t utid)
{
	struct uproc *u = get(upid);
	if (!u || !u->sh || utid <= 0 || utid >= YDK_USLOTS)
		return NULL;
	return &u->sh->slot[utid].state;
}

/* upid / utid の枠に届いたトラップだけを受け取る (host ops 版 18 の utake)。あれば 1 */
int32_t uproc_take(int32_t upid, int32_t utid, struct ydk_uevent *ev)
{
	struct uproc *u = get(upid);
	if (!u || utid <= 0 || utid >= YDK_USLOTS)
		return 0;
	struct ydk_uslot *s = &u->sh->slot[utid];
	if (s->state != US_PENDING ||
	    InterlockedCompareExchange((volatile LONG *)&s->state, US_KERNEL, US_PENDING) != US_PENDING)
		return 0;
	if (hib_fault_try(u, upid, utid)) {
		if (mailbox) {
			int32_t seen = uproc_poll_seen;
			if (mailbox->count == seen + 1)
				InterlockedCompareExchange((volatile LONG *)&uproc_poll_seen, seen + 1, seen);
		}
		return 0;
	}
	s->t_pick = __rdtsc();
	st_nowake++;
	/*
	 * 数が「最後に upoll した時 + 1」なら、それはこの枠の分として、比べる数 (uproc_poll_seen) を進める。ほかの枠の分
	 * だった時は、この枠の分の数がこの後で増えるので、idle_wait は眠らずに戻る (CPU が複数のとき、ほかの CPU の
	 * idle_wait がすぐ戻り続けて upoll を繰り返さないように)
	 */
	if (mailbox) {
		int32_t seen = uproc_poll_seen;
		if (mailbox->count == seen + 1)
			InterlockedCompareExchange((volatile LONG *)&uproc_poll_seen, seen + 1, seen);
	}
	ev->upid = upid;
	ev->utid = utid;
	ev->kind = s->kind;
	ev->code = s->code;
	ev->addr = s->addr;
	ev->err = s->err;
	ev->regs = s->regs;
	return 1;
}

void uproc_thread_exit(int32_t upid, int32_t utid)
{
	struct uproc *u = get(upid);
	if (!u || utid <= 0 || utid >= YDK_USLOTS)
		return;
	EnterCriticalSection(&u->cs);
	struct ydk_uslot *s = &u->sh->slot[utid];
	int nidle = 0;
	for (int i = 1; i < YDK_USLOTS; i++)
		nidle += u->idle[i];
	if (u->th[utid] && !u->idle[utid] && reuse_ok() && !u->dsusp[utid] && s->state == US_KERNEL && nidle < idle_max_for(u->a64)) {
		/* 速い経路で答えを待っている (ホストのコードの中): 終わらせずに取っておく (run_new_thread が使い回す) */
		u->idle[utid] = 1;
		u->tctx_valid[utid] = 0;
		InterlockedExchange((volatile LONG *)&s->state, US_FREE);
	} else if (u->th[utid]) {
		int clean = 0;
		if (u->a64 && !u->dsusp[utid] && (s->state == US_KERNEL || (u->idle[utid] && s->state == US_FREE)))
			clean = a64_clean_exit_slot(u, utid, 200);
		if (!clean) {
			/* 番号を覚えてから終わらせる (途中だった例外の知らせが後から届く。dbg_exception) */
			u->dead_tid[(uint32_t)u->dead_n % YDK_USLOTS] = u->tid[utid];
			InterlockedIncrement(&u->dead_n);
			TerminateThread(u->th[utid], 0);
			if (u->a64)
				InterlockedIncrement64(&perf_a64_thr_term);
		}
		a64_clear_slot(u, utid);
	}
	LeaveCriticalSection(&u->cs);
}

/* 見張りが鳴ったとき (main.c の watchdog_fire): 各 ydkproc が生きているか、生きていれば各スレッドの枠の状態と rip */
void uproc_dump(void)
{
	if (trap_debug)
		eprintf("ydkd-xnu: デバッガーの口の int3 %lld 回 (syscall の int3; nop を除く)、うち sidt %lld 回\n",
			(long long)n_int3, (long long)n_sidt_int3);
	for (int32_t id = 1; id <= MAX_UPROC; id++) {
		struct uproc *u = &up[id];
		if (u->used != UP_READY)
			continue;
		DWORD code = 0;
		GetExitCodeProcess(u->proc, &code);
		/* 名前 (どのデーモンの鎖かを取り違えないため)。主のスレッドの rsp から apple の文字列を探す */
		if (!u->name_tried && code == STILL_ACTIVE && u->sh->slot[1].regs.gpr[4])
			perf_scan_name(u, u->sh->slot[1].regs.gpr[4]);
		/*
		 * 環境変数 YDK_DUMP_NAMES=名前,名前...: 名前にどれかを含む ydkproc だけを出す (ydkproc が 370 個、スレッドが 3,000 本
		 * だと全部で数分かかり、外から kill されて見たいプロセスまで届かなかった)。名前の分からないもの (?) は出さない
		 */
		const char *only = getenv("YDK_DUMP_NAMES");
		if (only && *only) {
			int hit = 0;
			char want[256];
			snprintf(want, sizeof want, "%s", only);
			for (char *tok = strtok(want, ","); tok && !hit; tok = strtok(NULL, ","))
				hit = u->name[0] && strstr(u->name, tok) != NULL;
			if (!hit)
				continue;
		}
		eprintf("ydkd-xnu: ydkproc %d: %s (終了コード %#lx) 名前 %s\n", id,
			code == STILL_ACTIVE ? "生きている" : "終わった", code, u->name[0] ? u->name : "?");
		for (int t = 1; t < YDK_USLOTS; t++) {
			if (!u->th[t])
				continue;
			CONTEXT c = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
			DWORD tc = 0;
			GetExitCodeThread(u->th[t], &tc);
			if (tc == STILL_ACTIVE && SuspendThread(u->th[t]) != (DWORD)-1) {
				GetThreadContext(u->th[t], &c);
				ResumeThread(u->th[t]);
			}
			struct ydk_uslot *s = &u->sh->slot[t];
			eprintf("ydkd-xnu:   スレッド %d: 枠 %d、%s、rip %#llx rsp %#llx (枠の rip %#llx rsp %#llx)\n", t,
				s->state, tc == STILL_ACTIVE ? "生きている" : "終わった", (unsigned long long)c.Rip,
				(unsigned long long)c.Rsp, (unsigned long long)s->regs.rip, (unsigned long long)s->regs.gpr[4]);
			eprintf("ydkd-xnu:     VEH が見た例外 %u 回、最後 %#x rip %#llx rsp %#llx 番地 %#llx\n", s->nexc,
				s->last_code, (unsigned long long)s->last_rip, (unsigned long long)s->last_rsp,
				(unsigned long long)s->last_addr);
			/*
			 * ゲストの呼び出しの鎖 (枠に残った最後のトラップのレジスタの rbp をたどる)。デーモンが何を待って止まって
			 * いるかを見るため。番地は tools/dsc/dscimg.py と dscsym.py で共有キャッシュの関数に引く (slide を引く)
			 */
			if (s->regs.rip) {
				char line[2048];
				int n = snprintf(line, sizeof line, "ydkd-xnu:     呼び出しの鎖: %#llx", (unsigned long long)s->regs.rip);
				uint64_t fp = s->regs.gpr[5];
				/* 64 段まで (24 段では深い待ちの下の main が切れて、どのプロセスかを取り違えた) */
				for (int k = 0; k < 64 && fp && n < (int)sizeof line - 24; k++) {
					uint64_t fr[2] = {0, 0};
					SIZE_T got = 0;
					if (!ReadProcessMemory(u->proc, (const void *)(uintptr_t)fp, fr, sizeof fr, &got) || got != sizeof fr ||
					    !fr[1])
						break;
					n += snprintf(line + n, sizeof line - (size_t)n, " %#llx", (unsigned long long)fr[1]);
					if (fr[0] <= fp)
						break;
					fp = fr[0];
				}
				eprintf("%s\n", line);
			}
		}
	}
}

static int cmp_pname_cost(const void *a, const void *b)
{
	/* デバッガーの口のトラップの多い順 */
	const struct pname *x = a, *y = b;
	uint64_t tx = 0, ty = 0;
	for (int i = 0; i < TC_N; i++) {
		tx += x->tc[i];
		ty += y->tc[i];
	}
	return tx < ty ? 1 : tx > ty ? -1 : 0;
}

static int cmp_hot(const void *a, const void *b)
{
	const struct hot *x = a, *y = b;
	return x->n < y->n ? 1 : x->n > y->n ? -1 : 0;
}

void uproc_perf_snap(char *buf, size_t len)
{
	double tpm = perf_tsc_per_us() * 1000.0;
	struct pname tot = {.name = ""};
	AcquireSRWLockShared(&pname_lock);
	for (int i = 0; i < PERF_NAMES && pnames[i].name[0]; i++) {
		tot.fast_n += pnames[i].fast_n;
		tot.fast_wait += pnames[i].fast_wait;
		tot.fast_kern += pnames[i].fast_kern;
		tot.cpu_user += pnames[i].cpu_user;
		tot.cpu_kern += pnames[i].cpu_kern;
	}
	ReleaseSRWLockShared(&pname_lock);
	int live = 0;
	/* 錠の中なら、消している途中の ydkproc (枠のメモリを外す) は UP_BUSY で飛ばせる */
	uproc_lock_shared();
	for (int32_t id = 1; id <= MAX_UPROC; id++) {
		struct uproc *u = &up[id];
		if (u->used == UP_READY) {
			perf_fold(u, &tot, 1);
			live++;
		}
	}
	uproc_unlock_shared();
	int n = snprintf(buf, len, "live=%d", live);
	for (int i = 0; i < TC_N && n < (int)len; i++)
		n += snprintf(buf + n, len - (size_t)n, " %s=%lld/%.0fms", tc_names[i], (long long)perf_tc[i].n,
			(double)perf_tc[i].kern / tpm);
	if (n < (int)len)
		n += snprintf(buf + n, len - (size_t)n, " fast=%llu/%.0fms ydkproc_cpu=%.0f/%.0f", (unsigned long long)tot.fast_n,
			      (double)tot.fast_kern / tpm, tot.cpu_user, tot.cpu_kern);
	/* int3 の行き先: カーネルへ渡した回数、gs_dbg_stub で向け直した回数と SetThreadContext の時間 (区間の差を取るため) */
	if (n > 0 && n < (int)len)
		n += snprintf(buf + n, len - (size_t)n, " int3kern=%lld gsdbg=%lld/%.0fms", (long long)int3_kern_n,
			      (long long)int3_gsd_n, (double)int3_gsd_tsc / tpm);
	/* ゲストのスレッドを作った回数と時間 (使い回しを含む)、そのうち新しく作った回数と CreateRemoteThread の時間 */
	if (n > 0 && n < (int)len)
		snprintf(buf + n, len - (size_t)n, " thr=%lld/%.0fms thrnew=%lld/%.0fms", (long long)perf_thr_n,
			 (double)perf_thr_tsc / tpm, (long long)thr_new_n, (double)thr_crt_tsc / tpm);
}

/* YDK_PERF: 終わるとき (main.c の perf_dump)。uproc_lock は取らない (見張りが CPU のスレッドを止めた後でも呼ぶ) */
void uproc_perf_dump(void)
{
	double tpu = perf_tsc_per_us(), tpm = tpu * 1000.0;
	eprintf("ydkd-xnu: perf: ydkproc を作った %lld 回 (合計 %.0f ms、平均 %.1f ms: 起動 %.1f ms + 準備待ち %.1f ms)、消した %lld 回 (合計 %.0f ms)\n",
		(long long)perf_cr_n, (double)perf_cr_total / tpm, perf_cr_n ? (double)perf_cr_total / tpm / (double)perf_cr_n : 0,
		perf_cr_n ? (double)perf_cr_spawn / tpm / (double)perf_cr_n : 0, perf_cr_n ? (double)perf_cr_ready / tpm / (double)perf_cr_n : 0,
		(long long)perf_destroy_n, (double)perf_destroy_tsc / tpm);
	if (perf_cr_n)
		eprintf("ydkd-xnu: perf: 起動の内訳 (1 回 ms): デバッグのスレッドが CreateProcess に入るまで %.2f、CreateProcess %.2f、job に入れる %.2f\n",
			(double)perf_cr_thr / tpm / (double)perf_cr_n, (double)perf_cr_cp / tpm / (double)perf_cr_n,
			(double)perf_cr_job / tpm / (double)perf_cr_n);
	eprintf("ydkd-xnu: perf: 消す内訳 (合計 ms): 終わらせて待つ %.0f、デバッグのスレッドを待つ %.0f、残り %.0f。"
		"呼んだ CPU のスレッドの上は %.0f\n",
		(double)perf_destroy_term_tsc / tpm, (double)perf_destroy_dbg_tsc / tpm,
		(double)(perf_destroy_tsc - perf_destroy_term_tsc - perf_destroy_dbg_tsc) / tpm, (double)perf_destroy_front_tsc / tpm);
	if (a64_spare_hit + a64_spare_miss)
		eprintf("ydkd-xnu: perf: arm64 の作り置き: 渡した %ld 回、無かった %ld 回、今 %ld 個\n", a64_spare_hit, a64_spare_miss, a64_spare_count);
	if (a64_reuse_ok + a64_reuse_ng + a64_reuse_no) {
		double n = a64_reuse_ok + a64_reuse_ng ? (double)(a64_reuse_ok + a64_reuse_ng) : 1, t = tsc_per_us() * 1000;
		eprintf("ydkd-xnu: perf: arm64 の使い回し: 戻した %ld 回、途中でやめた %ld 回、条件に合わない %ld 回。平均 %.2f ms (うち ydkproc の中 %.2f ms)、"
			"外したビュー %.0f 枚\n", a64_reuse_ok, a64_reuse_ng, a64_reuse_no, (double)a64_reuse_tsc / t / n, (double)a64_reuse_child_tsc / t / n,
			(double)a64_reuse_views / n);
	}
	if (perf_a64_thr_clean + perf_a64_thr_term)
		eprintf("ydkd-xnu: perf: arm64 スレッド終了: 安全解放 %lld 本、強制終了 %lld 本\n",
			(long long)perf_a64_thr_clean, (long long)perf_a64_thr_term);
	if (perf_a64_trim_n || perf_a64_trim_wake)
		eprintf("ydkd-xnu: perf: arm64 休止縮小 (YDK_A64_IDLE_TRIM=%d): 縮小 %lld 回 (子 OK %lld / skip %lld)、影ビュー休止 %lld 枚、復帰 %lld 回、余剰スレッド解放 %lld 本、通常ページ休止 %lld 枚 (復帰 %lld 回 / %lld 枚)、見送り (pool %lld / state %lld / ulock %lld)\n",
			a64_trim_sec, (long long)perf_a64_trim_n, (long long)perf_a64_trim_child_ok, (long long)perf_a64_trim_child_skip,
			(long long)perf_a64_trim_sv, (long long)perf_a64_trim_wake, (long long)perf_a64_trim_idle_thr,
			(long long)perf_a64_map_hib_pg, (long long)perf_a64_map_wake_n, (long long)perf_a64_map_wake_pg,
			(long long)perf_a64_trim_skip_pool, (long long)perf_a64_trim_skip_state, (long long)perf_a64_trim_skip_ulock);
	eprintf("ydkd-xnu: perf: 作り置きの ydkproc を渡した %lld 回 (YDK_SPARE=%d)、初めのスレッドを作っておいた %lld 個 "
		"(YDK_SPARE_THREAD=1)\n", (long long)perf_spare_hit, spare_target, (long long)perf_spare_thr);
	if (proc_reuse_on() || perf_reuse_ok)
		eprintf("ydkd-xnu: perf: ydkproc 使い回し (YDK_PROC_REUSE=1): 成功 %lld 回 (うち US_KERNEL 回収 %lld)、合計 %.1f ms (平均 %.2f ms)、"
			"外したビュー %lld、解放 placeholder %lld。弾いた: 満杯 %lld、複数スレッド %lld、状態 %lld、条件外 %lld、メモリ %lld、検証 %lld\n",
			(long long)perf_reuse_ok, (long long)perf_reuse_ok_kern, (double)perf_reuse_tsc / tpm,
			perf_reuse_ok ? (double)perf_reuse_tsc / tpm / (double)perf_reuse_ok : 0.0,
			(long long)perf_reuse_views, (long long)perf_reuse_phs, (long long)perf_reuse_fail_full,
			(long long)perf_reuse_fail_slot, (long long)perf_reuse_fail_state, (long long)perf_reuse_fail_misc,
			(long long)perf_reuse_fail_mem, (long long)perf_reuse_fail_verify);
	if (proc_reuse_on() || perf_reuse_ok)
		eprintf("ydkd-xnu: perf: 使い回しで残した 4KB の placeholder %lld。残せなかったビュー ([4GB, 共有キャッシュの上)): 熱くない %lld、"
			"ph64 に無い %lld、ほか %lld。解放を 64KB の塊の境で止めた %lld 回\n", (long long)perf_reuse_kept4k,
			(long long)perf_reuse_nokeep_cold, (long long)perf_reuse_nokeep_noph64, (long long)perf_reuse_nokeep_other,
			(long long)perf_reuse_trim);
	if (perf_vad_new64 || perf_vad_bignew || perf_vad_busy_hit)
		eprintf("ydkd-xnu: perf: VAD 追跡 (YDK_VAD_TRACK=1): new64 %lld、bignew %lld、ubusy キャッシュ %lld\n",
			(long long)perf_vad_new64, (long long)perf_vad_bignew, (long long)perf_vad_busy_hit);
	if (perf_warm_hit)
		eprintf("ydkd-xnu: perf: 持ち越した影のビューをそのまま使った %lld 回\n", (long long)perf_warm_hit);
	if (perf_local_ulock)
		eprintf("ydkd-xnu: perf: プロセス内で済ませた ulock %lld 回 (YDK_ULOCK_LOCAL)\n", (long long)perf_local_ulock);
	if (trap_hybrid)
		eprintf("ydkd-xnu: perf: ハイブリッド VEH (YDK_TRAP=hybrid): デバッガー切り離し %lld プロセス\n",
			(long long)perf_hybrid_detach);
	eprintf("ydkd-xnu: perf: ゲストのスレッドに Windows のスレッドを使い回した %lld 回\n", (long long)perf_thr_reuse);
	eprintf("ydkd-xnu: perf: ゲストのスレッドを作った %lld 回 (平均 %.2f ms)\n", (long long)perf_thr_n,
		perf_thr_n ? (double)perf_thr_tsc / tpm / (double)perf_thr_n : 0);
	if (perf_thr_pool_req)
		eprintf("ydkd-xnu: perf: スレッドの作り置き (YDK_THREAD_POOL=%d): 頼んだ %lld 本、使い回し待ちに入れた %lld 本、作れなかった %lld 本\n",
			thread_pool_n(0), (long long)perf_thr_pool_req, (long long)perf_thr_pool, (long long)perf_thr_pool_fail);
	if (thr_new_n)
		eprintf("ydkd-xnu: perf: 新しく Windows のスレッドを作った %lld 回、平均 ms: イベント %.3f、CreateRemoteThread %.3f "
			"(最大 %.1f)、ResumeThread と SetEvent %.3f。CreateRemoteThread の度数 (ms 以下): 0.1:%lld 1:%lld 10:%lld "
			"100:%lld それ以上:%lld\n",
			(long long)thr_new_n, (double)thr_ev_tsc / tpm / (double)thr_new_n, (double)thr_crt_tsc / tpm / (double)thr_new_n,
			(double)thr_crt_max / tpm, (double)thr_res_tsc / tpm / (double)thr_new_n, (long long)thr_crt_hist[0],
			(long long)thr_crt_hist[1], (long long)thr_crt_hist[2], (long long)thr_crt_hist[3], (long long)thr_crt_hist[4]);
	eprintf("ydkd-xnu: perf: 置いたページの無い所の uunmap を Windows を呼ばずに済ませた %lld 回\n", (long long)perf_uunmap_skip);
	if (pta_on())
		eprintf("ydkd-xnu: perf: 錨 (YDK_PT_ANCHOR=1): 置いた %lld、ゲストが使うので返した %lld\n", (long long)perf_pta_put,
			(long long)perf_pta_evict);
	if (unmap_known_on())
		eprintf("ydkd-xnu: perf: uunmap (YDK_UNMAP_KNOWN=1): 問わずに外したページ %lld、問い合わせて外したページ %lld\n",
			(long long)perf_uunmap_known, (long long)perf_uunmap_asked);
	physmem_perf_dump(tpu);
	uproc_shadow_perf_dump(tpu);
	shadow_perf_dump();
	for (int i = 0; i < VQ_N; i++)
		if (perf_vq_n[i])
			eprintf("ydkd-xnu: perf: VirtualQueryEx (%s) %lld 回、平均 %.2f µs\n", vq_names[i], (long long)perf_vq_n[i],
				(double)perf_vq_tsc[i] / tpu / (double)perf_vq_n[i]);
	if (perf_rs_n) {
		uint64_t nset = (uint64_t)(perf_rs_n - perf_rs_same);
		eprintf("ydkd-xnu: perf: 止めたスレッドの再開 %lld 回 (レジスタが同じで SetThreadContext を省いた %lld 回)、平均µs: TEB を書く %.1f、"
			"GetThreadContext %.1f、SetThreadContext %.1f (書いた分の平均)、ResumeThread %.1f\n",
			(long long)perf_rs_n, (long long)perf_rs_same, (double)perf_rs_wpm / tpu / (double)perf_rs_n,
			nset ? (double)perf_rs_get / tpu / (double)nset : 0, nset ? (double)perf_rs_set / tpu / (double)nset : 0,
			(double)perf_rs_resume / tpu / (double)perf_rs_n);
	}
	eprintf("ydkd-xnu: perf: デバッグの知らせ: 例外 %lld、スレッド作成 %lld、プロセス作成 %lld、スレッド終了 %lld、プロセス終了 %lld、DLL %lld、DLL 外し %lld、文字列 %lld\n",
		(long long)perf_dbg_ev[1], (long long)perf_dbg_ev[2], (long long)perf_dbg_ev[3], (long long)perf_dbg_ev[4],
		(long long)perf_dbg_ev[5], (long long)perf_dbg_ev[6], (long long)perf_dbg_ev[7], (long long)perf_dbg_ev[8]);
	eprintf("ydkd-xnu: perf: デバッガーの口のトラップ: 種類 回数 | 平均µs: 口の処理 受け取り待ち カーネル 再開 | 合計ms: 口 待ち カーネル 再開\n");
	uint64_t all = 0;
	for (int i = 0; i < TC_N; i++) {
		uint64_t n = (uint64_t)perf_tc[i].n, nr = (uint64_t)perf_tc[i].nres;
		all += n;
		if (!n)
			continue;
		eprintf("ydkd-xnu: perf:   %-13s %9llu | %7.1f %7.1f %7.1f %7.1f | %8.0f %8.0f %8.0f %8.0f\n", tc_names[i],
			(unsigned long long)n, (double)perf_tc[i].dbg / tpu / (double)n, nr ? (double)perf_tc[i].wait / tpu / (double)nr : 0,
			nr ? (double)perf_tc[i].kern / tpu / (double)nr : 0, nr ? (double)perf_tc[i].resume / tpu / (double)nr : 0,
			(double)perf_tc[i].dbg / tpm, (double)perf_tc[i].wait / tpm, (double)perf_tc[i].kern / tpm,
			(double)perf_tc[i].resume / tpm);
	}
	if (perf_dx_n)
		eprintf("ydkd-xnu: perf: 口の処理の内訳 (%lld 回、平均 µs): GetThreadContext %.1f、TSD をそろえる %.1f、SuspendThread %.1f、"
			"ContinueDebugEvent %.1f\n", (long long)perf_dx_n, (double)perf_dx_ctx / tpu / (double)perf_dx_n,
			(double)perf_dx_tsd / tpu / (double)perf_dx_n, (double)perf_dx_susp / tpu / (double)perf_dx_n,
			(double)perf_dx_cont / tpu / (double)perf_dx_n);
	if (perf_lazy_n)
		eprintf("ydkd-xnu: perf: レジスタを後で取った (YDK_LAZY_REGS) フォルト %lld 回: カーネルに頼まれて取った %lld 回 (平均 %.1f µs)、"
			"そのまま続けた %lld 回\n", (long long)perf_lazy_n, (long long)perf_lazy_fill,
			perf_lazy_fill ? (double)perf_lazy_fill_tsc / tpu / (double)perf_lazy_fill : 0.0, (long long)perf_lazy_asis);
	eprintf("ydkd-xnu: perf: カーネルの時間の度数 (種類ごと。µs の上限: 回数/合計ms。空の箱は出さない)\n");
	for (int i = 0; i < TC_N; i++) {
		if (!perf_tc[i].nres)
			continue;
		char line[1536];
		int o = snprintf(line, sizeof line, "ydkd-xnu: perf:   %-13s", tc_names[i]);
		for (int b = 0; b < KH_N && o < (int)sizeof line - 64; b++) {
			if (!perf_kh_n[i][b])
				continue;
			if (b == KH_N - 1)
				o += snprintf(line + o, sizeof line - (size_t)o, " >=%llu:", 1ull << (KH_N - 2));
			else
				o += snprintf(line + o, sizeof line - (size_t)o, " <%llu:", 1ull << b);
			o += snprintf(line + o, sizeof line - (size_t)o, "%lld/%.0f", (long long)perf_kh_n[i][b],
				(double)perf_kh_t[i][b] / tpm);
		}
		eprintf("%s\n", line);
	}
	eprintf("ydkd-xnu: perf: デバッガーの口のトラップの合計 %llu 回。PF のうち共有領域: 読み %lld、書き %lld、実行 %lld\n",
		(unsigned long long)all, (long long)perf_pf_shared[0], (long long)perf_pf_shared[1], (long long)perf_pf_shared[2]);
	eprintf("ydkd-xnu: perf: 口の処理 1 回の度数 (µs): <5 %lld、<10 %lld、<20 %lld、<50 %lld、<100 %lld、<500 %lld、"
		"<2000 %lld、<10000 %lld、それ以上 %lld\n", (long long)perf_dbg_hist[0], (long long)perf_dbg_hist[1],
		(long long)perf_dbg_hist[2], (long long)perf_dbg_hist[3], (long long)perf_dbg_hist[4], (long long)perf_dbg_hist[5],
		(long long)perf_dbg_hist[6], (long long)perf_dbg_hist[7], (long long)perf_dbg_hist[8]);
	eprintf("ydkd-xnu: perf: 表の読みの区間 (%s): 消す時に区間の終わりを待った %lld 回、合計 %.1f ms、最大 %.2f ms\n",
		rd_srw > 0 ? "前の形: 共有の錠" : "CPU ごと", (long long)perf_rdsync_n, (double)perf_rdsync_tsc / tsc_per_us() / 1000.0,
		(double)perf_rdsync_max / tsc_per_us() / 1000.0);

	/* 名前ごと (消したものと生きているもの) */
	static struct pname tab[PERF_NAMES];
	AcquireSRWLockShared(&pname_lock);
	memcpy(tab, pnames, sizeof tab);
	ReleaseSRWLockShared(&pname_lock);
	/* 錠は 2 秒だけ試す (持ったまま止まったスレッドがあっても固まらない) */
	int locked = 0;
	for (int i = 0; i < 200 && !(locked = TryAcquireSRWLockShared(&uproc_rw)); i++)
		Sleep(10);
	for (int32_t id = 1; id <= MAX_UPROC; id++) {
		struct uproc *u = &up[id];
		if (u->used == UP_READY)
			perf_fold(u, pname_get(tab, u->name[0] ? u->name : "?"), 1);
	}
	if (locked)
		ReleaseSRWLockShared(&uproc_rw);
	int nt = 0;
	while (nt < PERF_NAMES && tab[nt].name[0])
		nt++;
	struct pname tot = {.name = "(合計)"};
	for (int i = 0; i < nt; i++) {
		tot.nproc += tab[i].nproc;
		tot.live += tab[i].live;
		for (int k = 0; k < TC_N; k++)
			tot.tc[k] += tab[i].tc[k];
		tot.kern += tab[i].kern;
		tot.wait += tab[i].wait;
		tot.create += tab[i].create;
		tot.fast_n += tab[i].fast_n;
		tot.fast_wait += tab[i].fast_wait;
		tot.fast_kern += tab[i].fast_kern;
		tot.fast_resume += tab[i].fast_resume;
		tot.cpu_user += tab[i].cpu_user;
		tot.cpu_kern += tab[i].cpu_kern;
		tot.win_pf += tab[i].win_pf;
	}
	qsort(tab, (size_t)nt, sizeof tab[0], cmp_pname_cost);
	eprintf("ydkd-xnu: perf: 名前ごと: 名前 数(生) | PF r/w/x | int3 sys/sidt/other | trap-kern-ms trap-wait-ms | 速い syscall 回数 待ち-ms kern-ms 再開-ms | 作るms | ydkproc user/kern ms | Windows の PF (作り置きは渡した後の分)\n");
	for (int i = -1; i < nt && i < 60; i++) {
		struct pname *p = i < 0 ? &tot : &tab[i];
		eprintf("ydkd-xnu: perf:   %-28s %3llu(%llu) | %llu/%llu/%llu | %llu/%llu/%llu | %.0f %.0f | %llu %.0f %.0f %.0f | %.0f | %.0f/%.0f | %llu\n",
			p->name, (unsigned long long)p->nproc, (unsigned long long)p->live, (unsigned long long)p->tc[TC_PF_R],
			(unsigned long long)p->tc[TC_PF_W], (unsigned long long)p->tc[TC_PF_X], (unsigned long long)p->tc[TC_SYS_INT3],
			(unsigned long long)p->tc[TC_SIDT_INT3], (unsigned long long)p->tc[TC_INT3], (double)p->kern / tpm,
			(double)p->wait / tpm, (unsigned long long)p->fast_n, (double)p->fast_wait / tpm, (double)p->fast_kern / tpm,
			(double)p->fast_resume / tpm, (double)p->create / tpm, p->cpu_user, p->cpu_kern,
			(unsigned long long)p->win_pf);
	}

	/* トラップの多い命令 */
	static struct hot hs[HOT_N];
	AcquireSRWLockShared(&hot_lock);
	memcpy(hs, hot, sizeof hs);
	ReleaseSRWLockShared(&hot_lock);
	qsort(hs, HOT_N, sizeof hs[0], cmp_hot);
	int used = 0;
	for (int i = 0; i < HOT_N; i++)
		used += hs[i].n ? 1 : 0;
	eprintf("ydkd-xnu: perf: トラップの多い命令 (%d か所のうち): rip 種類 回数 カーネルms 最初の upid 名前\n", used);
	for (int i = 0; i < 60 && hs[i].n; i++)
		eprintf("ydkd-xnu: perf:   %#llx %-13s %8lld %8.1f %3d %s\n", (unsigned long long)hs[i].rip, tc_names[hs[i].cls],
			(long long)hs[i].n, (double)hs[i].kern / tpm, hs[i].upid, hs[i].name);
}
