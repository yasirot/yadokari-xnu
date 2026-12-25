/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu: ydkd-xnu (カーネル) と ydkproc (ユーザーのプロセス) が共有するメモリの形。
 *
 * ydkproc 1 つにつき、ydkd-xnu がセクションを 1 つ作り、両方に置く。ゲストのスレッド 1 本につき枠 (slot) を 1 つ
 * 使う (枠の番号 = utid。0 は使わない)。
 *
 * 1 回の往復:
 * 1. カーネル (ydkd-xnu の urun): 枠にレジスタを書き、state を US_USER にして、枠のイベントを鳴らす
 * 2. ydkproc: スレッドがそのレジスタで走る (新しいスレッドも続きも、ホストのスタックの host_wait で待っている)
 * 3. ydkproc: トラップ (書き換えた syscall、フォルト、例外) を VEH で受け、枠にレジスタと種類を書いて host_wait へ
 *    向ける。host_wait が state を US_PENDING にし、全体の数 (mailbox) を増やし、カーネルのイベント (wake_child) を
 *    鳴らして、枠のイベントを待つ
 * 4. カーネル (upoll): US_PENDING の枠を US_KERNEL にして受け取り、XNU の中で処理して 1 に戻る
 * そのほか、カーネル (uproc_stop) は US_USER のスレッドを SuspendThread で止めて US_STOPPED にすることがある
 * (シグナル)。次の urun は SetThreadContext と ResumeThread で続ける。
 *
 * 両側とも mingw の LLP64 でコンパイルする (arch 層からは読まない)。
 */
#ifndef YDKD_XNU_USHARED_H
#define YDKD_XNU_USHARED_H

#include <stddef.h>
#include <stdint.h>
#include "../xnu-arch/include/ydk_xnu/host.h"

#define YDK_USHARED_MAGIC 0x55444b59u /* "YDKU" */
#define YDK_USHARED_VERSION 18

/*
 * CreateRemoteThread に渡す引数 (枠の番号) に足す印 (版 6): デバッガーの口でも入口で止まらず (ydk_park を踏まず)、
 * host_wait で枠のレジスタを待ってゲストへ入る。止まる形は SetThreadContext (他のプロセスのスレッドに 1 回 200〜400 µs)
 * とデバッグの知らせの往復が要った
 */
#define YDK_ENTRY_NOPARK 0x100

/*
 * スレッドの TSD の基点 (macOS のユーザーランドが %gs で読むもの) を置く TEB の欄: TlsSlots[63]。ydkproc が起動の直後に
 * TlsAlloc で予約する。%gs を使う命令のトランポリン (src/ydkd-xnu/gstramp.h の YDK_TSD_TEB_OFF と同じ値) がここを読む。
 * internal/design/x1-plan.md の「2: %gs のトランポリン」
 */
#define YDK_TSD_TLS_INDEX 63
#define YDK_TSD_TEB_OFFSET (0x1480 + 8 * YDK_TSD_TLS_INDEX)
/*
 * 1 つの ydkproc (ゲストのプロセス) のスレッドの枠の数 (版 7 で 64 から 256。64 では、スレッドの多いプロセスが
 * 64 本目を作ろうとすると urun が失敗し、XNU が「cannot run user thread」で panic した。段 4 の CP2 の終わり)
 */
#define YDK_USLOTS 256

/*
 * syscall の速い経路 (internal/design/x1-plan.md の「syscall の速い経路」)。hostfs が syscall を jmp rel32 にし、
 * トランポリンが rcx に「syscall の次」を入れて jmp *%gs:YDK_SYS_TEB_ENTRY で ydkproc の入口 (ydk_sys_entry) へ来る。
 * ydkproc はレジスタを枠に書いてカーネルに渡し (例外を使わない)、空回りで答えを待ち、返ったレジスタでゲストへ jmp する。
 * TEB の欄 (どれもスレッドごと。ydkproc が TlsAlloc で 60〜63 を予約する):
 * - TlsSlots[60]: 入口の番地 (トランポリンはファイルの中身なので、ydkproc の番地を書き込めない)
 * - TlsSlots[61]: そのスレッドの速い経路の作業場 (ydkproc の中の struct ydk_sysblk)
 * - TlsSlots[62]: ゲストへ戻る rip を置く所 (戻りの最後の jmp *%gs:... が読む)
 */
#define YDK_SYS_TLS_FIRST 60
#define YDK_SYS_TEB_ENTRY (0x1480 + 8 * 60)
#define YDK_SYS_TEB_BLK (0x1480 + 8 * 61)
#define YDK_SYS_TEB_RIP (0x1480 + 8 * 62)

enum {
	US_FREE = 0,
	US_USER = 1,    /* ユーザーのモードで走っている (またはこれから走る) */
	US_PENDING = 2, /* トラップをカーネルに渡した */
	US_KERNEL = 3,  /* カーネルが受け取った */
	US_STOPPED = 4, /* カーネルがゲストのコードの途中で止めた (SuspendThread のまま。次の urun が続ける) */
};

struct ydk_uslot {
	/*
	 * 版 16: 枠を 64 バイトに揃える。ほかのスレッドの枠と同じキャッシュの行に載ると、2 本のスレッドのやりとり (mach_msg、pipe) が 3〜6% 遅い。
	 * 版 13 までは 320 バイトで、たまたま揃っていた (arm64 の欄を足して崩れた)
	 */
	_Alignas(64) volatile int32_t state;
	/* ydkproc のスレッドが答えを空回りで待っている (カーネルは urun のイベントを鳴らさなくてよい) */
	volatile int32_t child_spinning;
	uint32_t kind; /* YDK_UEV_* */
	uint32_t code;
	/*
	 * 版 6: 1 なら、次に速い経路からゲストへ戻るとき浮動小数点の状態 (x87、SSE、AVX) を初めの形にする (ydkproc の
	 * sys_done)。終わったスレッドの Windows のスレッドを次のゲストのスレッドに使い回すとき (uproc.c の run_new_thread)
	 */
	volatile uint32_t fresh_fp;
	/*
	 * (12-13、前の詰め物の 4 バイト。形は変わらないので版はそのまま) カーネルの CPU がこの枠のトラップを空回りで見張っている
	 * (arch 層の ydk_user_spin_take、起動の引数 ydk_kslot=1)。ydkproc は state を US_PENDING にした後にこれを読み、1 なら
	 * 全部の CPU に共通の mailbox (pend のビット、count、wake_child のイベント) に触らない (見張っている CPU が state を見て
	 * 受け取る)。両側とも「自分の側を Interlocked で書く → 相手の側を読む」なので取りこぼさない (見張りを下ろした CPU は
	 * state を読み直す)
	 */
	volatile int32_t kernel_watching;
	uint64_t addr, err;
	struct ydk_uregs regs;
	uint64_t ev_child; /* 枠のイベント (ydkproc の中のハンドルの値) */
	/* 調べるため: ydkproc の VEH が最後に見た例外 (VEH まで届かずに消されたなら、その前のものが残る) */
	uint32_t nexc, last_code;
	uint64_t last_rip, last_rsp, last_addr;
	/* 往復の時間 (rdtsc の値。プロセスをまたいで同じ時計。版 5 から): 渡した、受け取った、答えた */
	uint64_t t_post, t_pick, t_run;
	/* 合計 (回数と、渡す→受け取る、受け取る→答える、答える→再開の時間) */
	uint64_t n_trips, sum_wait, sum_kernel, sum_resume;
	/* 版 5: 速い経路で渡した syscall の数 (n_trips のうち) と、イベントで眠った数 */
	uint64_t n_fast, n_fast_slept;
	/* 版 11: プロセス内 ulock 待機 (YDK_ULOCK_LOCAL) */
	volatile int32_t ulock_wait;  /* 1: ydkproc が WaitOnAddress で待機中 */
	volatile int32_t ulock_abort; /* 1: uproc_stop が待機の中断を要求 */
	uint64_t n_local_ulock;       /* ローカル完結した ulock 回数 */
	/* 版 14: arm64 のプロセス。uproc_stop が 1 にし、インタプリタが命令の切れ目で見て、自分から渡す (YDK_UEV_STOP) */
	volatile int32_t a64_stop;
	/* 版 15: カーネルが下の a64_cpu を書き換えた (thread_set_state)。ydkproc は、止まっていた所を捨てて新しい状態から走る */
	volatile int32_t a64_set;
	uint64_t a64_cpu; /* 版 15: この枠のスレッドの struct a64_cpu (ydkproc の中の番地)。US_PENDING と US_KERNEL の間は正しい */
};
_Static_assert(sizeof(struct ydk_uslot) % 64 == 0, "ydk_uslot");
_Static_assert(offsetof(struct ydk_uslot, t_post) == YDK_USLOT_T_POST && offsetof(struct ydk_uslot, t_run) == YDK_USLOT_T_RUN, "ydk_uslot の時刻");

#define YDK_A64DBG_N 256
struct ydk_ushared {
	uint32_t magic, version;
	volatile int32_t ready;   /* ydkproc が準備を終えたら 1 */
	int32_t upid;             /* 版 9: この ydkproc の番号 (ydkd-xnu が書く。mailbox の pend のビットの位置) */
	uint64_t thread_entry;    /* ydkproc の中の、ゲストのスレッドの入口 (CreateRemoteThread に渡す) */
	uint64_t wake_child;      /* カーネルを起こすイベント (ydkproc の中のハンドルの値) */
	uint64_t mailbox_child;   /* 全体の数 (ydkproc の中に置いた mailbox の番地) */
	/*
	 * デバッガーの口 (YDK_TRAP=debug) のとき 1。新しいスレッドは入口で ydk_park (int3) を踏み、ydkd-xnu のデバッグの
	 * スレッドが止める。urun がレジスタを書き (TSD を TEB に写し) 再開する。park_rip はその int3 の番地 (ydkproc が書く)
	 */
	uint32_t trap_debug;
	volatile int32_t slot1_ready; /* 枠 1 の guest_entry が stack_touch/xsave/hctx 初期化を終えたら 1 (img_scan 用) */
	uint64_t park_rip;
	/*
	 * 版 11: YDK_ULOCK_LOCAL (1/2: COMPARE_AND_WAIT、3: UNFAIR_LOCK も。12-14) と、ulock アドレス
	 * 読み取り失敗時の安全復帰範囲
	 */
	uint32_t ulock_local;
	uint32_t a64; /* 版 13: 1 なら arm64 のプロセス (ydkproc のインタプリタで走らせる。a64run.c) */
	uint64_t ulock_probe_lo, ulock_probe_hi, ulock_probe_fail;
	/* 版 5: syscall の速い経路の入口から戻りの jmp までの番地の範囲 (ydkproc が書く。uproc_stop が見る) */
	uint64_t sys_entry, sys_entry_end;
	/*
	 * 版 6: 準備ができたら鳴らすイベント (ydkd-xnu が作って継承させたハンドルの値。0 なら鳴らさない)。前は ydkd-xnu が
	 * 10 ms ごとに ready を見回り、Windows のタイマーの刻みで 1 個あたり 15〜18 ms 待っていた
	 */
	uint64_t ready_event;
	/* 版 6: 速い経路の空回りの長さ (rdtsc の数。0 なら ydkproc が 1 ms かけて測る) */
	uint64_t spin_ticks;
	/*
	 * 版 8: %gs の int3 のトランポリンの置き場 (ydkproc が起動の時に取る、実行できるメモリ)。デバッガーの口では ydkd-xnu が
	 * 後ろ半分にトランポリンを書いてスレッドを向ける (uproc.c の gs_dbg_stub)。前半分は ydkproc の VEH が使う
	 */
	uint64_t gs_arena, gs_arena_size;
	struct ydk_uslot slot[YDK_USLOTS];
	/*
	 * 版 10: スレッドの作り置き (ydkd-xnu の YDK_THREAD_POOL。uproc.c の pool_refill)。ydkproc は起動の時に mk_event を
	 * 作る (自分の中のハンドルの値)。ydkd-xnu は枠の番号を mk_req に積んで mk_head を進め、mk_event を鳴らす。ydkproc の
	 * 主スレッドが自分のプロセスの中で CreateThread し (別のプロセスからの CreateRemoteThread はこの PC で 1 回 1〜180 ms。
	 * ウイルス対策の見張りの見込み)、mk[枠] に tid とハンドルの値を書いてから ready を 1 (作れなければ 2) にし、mk_tail を
	 * 進める。作ったスレッドは guest_entry から host_wait で枠のイベントを待つ (使い回しを待つスレッドと同じ)
	 */
	uint64_t mk_event;
	volatile uint32_t mk_head, mk_tail;
	uint32_t mk_req[64];
	struct {
		volatile uint32_t ready;
		uint32_t tid;
		uint64_t handle;
	} mk[YDK_USLOTS];
	/*
	 * 版 17: arm64 の ydkproc の使い回し。ydkd-xnu が 1 にして枠 1 を US_USER にすると、ydkproc は前のゲストのものを消し、枠を US_FREE に
	 * 戻して 2 (渡せる) か 3 (渡せない) にする
	 */
	volatile int32_t a64_recycle;
	/*
	 * 版 18 (2026-12-25): arm64 のデバッガー。a64_dbg は、ほかのプロセスが書いた所 (ブレークポイントなど) の輪で、ydkd-xnu が書いてから a64_dbg_n を進め、
	 * 全部の枠の a64_stop を立てる。ydkproc は変換したコードへ入る前に、そこの変換を捨てる。a64_ss[枠] が 1 なら、1 命令だけ走らせて例外にする
	 */
	volatile uint32_t a64_dbg_n, a64_dbg_seen; /* seen: ydkproc が済ませた数 */
	struct {
		uint64_t addr, len;
	} a64_dbg[YDK_A64DBG_N];
	volatile uint8_t a64_ss[YDK_USLOTS];
};

/* mailbox の pend の語の数 (ydkproc の番号 0〜2047。uproc.c の MAX_UPROC はこれより小さくする) */
#define YDK_PEND_WORDS 32

/* 待ちのビットを立てる (トラップを置く側。state を US_PENDING にした後、count を増やす前) */
#define YDK_PEND_SET(mb, upid) \
	__atomic_fetch_or(&(mb)->pend[(uint32_t)(upid) >> 6 & (YDK_PEND_WORDS - 1)], (int64_t)1 << ((upid) & 63), __ATOMIC_SEQ_CST)

/* 全部の ydkproc に共通の小さな領域: トラップが届くたびに count を増やす (arch 層は数が変わったときだけ upoll する) */
struct ydk_umailbox {
	volatile int32_t count;
	/* カーネルの CPU 役のスレッドのうち、眠る前にトラップを空回りで待っているものの数 (0 でなければ ydkproc は wake_child を鳴らさなくてよい) */
	volatile int32_t kernel_spinning;
	/*
	 * そのうち、走らせたばかりの自分のスレッドのトラップを待っている CPU の数 (arch 層の ydk_user_spin_take)。0 で
	 * なければ、止まっている CPU のホストの idle_wait は数が変わっても起きない (その CPU が受け取るか、自分のもので
	 * なければ upoll する。ほかの CPU が横から受け取ると、遅い起こしの道になる)。ydkproc は読まない
	 */
	volatile int32_t kernel_taking;
	int32_t pad;
	/*
	 * 版 9: 待ち (US_PENDING) の枠がありうる ydkproc の番号のビット。トラップを置く側 (ydkproc の host_wait と sys_post、
	 * ydkd-xnu のデバッグのスレッド) が state を US_PENDING にした後、count を増やす前に立てる。uproc_poll は立った番号
	 * だけを、ビットを落としてから見る (落とした後に置かれたものは、また立つ)。前は upoll のたびに全部の ydkproc の枠を
	 * 見ていて、ydkproc が 350 個で 1 回 10 µs、CPU 8 個のうち 1.3 個分を使っていた (install-stage3.md の 7.5)
	 */
	volatile int64_t pend[YDK_PEND_WORDS];
};

/*
 * 空回りで待つ長さ (µs)。往復はたいてい十数 µs で返るので、眠って起こし合う (イベント、約 8 µs) より速い。
 * 鳴らすのを省くかどうかは、両側が「数 (または state) を書いて、相手の spinning を読む」「spinning を 0 にして、数
 * (または state) を読み直す」を、どちらも全部の順序を保つ命令 (Interlocked) で行うので、取りこぼさない
 */
#define YDK_SPIN_US 50

#endif
