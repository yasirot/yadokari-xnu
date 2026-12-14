/* SPDX-License-Identifier: MIT */
#ifndef YDKD_XNU_UPROC_H
#define YDKD_XNU_UPROC_H

#include <windows.h>
#include <stdint.h>
#include "../xnu-arch/include/ydk_xnu/host.h"

/* Windows の省電力の絞り (EcoQoS) をプロセス p から外す (YDK_THROTTLE=1 で外さない) */
void uproc_no_throttle(HANDLE p);
/* wake_event: ydkproc がトラップを渡したときに鳴らす (CPU の idle_wait を起こす) */
int uproc_init(HANDLE wake_event, char *err, size_t errlen);
volatile int32_t *uproc_mailbox(void);
int32_t uproc_create(void);
int32_t uproc_create_ex(uint32_t flags);
void uproc_destroy(int32_t upid);
int32_t uproc_map(int32_t upid, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);
int32_t uproc_map_batch(int32_t upid, const struct ydk_umap_ent *ents, uint32_t n, uint32_t flags);
int32_t uproc_unmap(int32_t upid, uint64_t va, uint64_t size);
int32_t uproc_protect(int32_t upid, uint64_t va, uint64_t size, uint32_t prot);
int32_t uproc_range_free(int32_t upid, uint64_t va, uint64_t size);
int32_t uproc_busy(int32_t upid, uint64_t *ranges, uint32_t max);
int32_t uproc_run(int32_t upid, int32_t *utid, const struct ydk_uregs *regs);
int32_t uproc_stop(int32_t upid, int32_t utid, struct ydk_uregs *regs);
/* 版 27: トラップで止めてあるスレッドのレジスタを取る (レジスタを後で取る形。host.h の YDK_UEV_LAZY) */
int32_t uproc_getregs(int32_t upid, int32_t utid, struct ydk_uregs *regs);
/* デバッガーが書いた番地 (host ops 版 34 の udbg_site) */
int32_t uproc_dbg_site(int32_t upid, uint64_t addr, uint64_t len);
/* 書き換えずに debug register で受ける %gs の命令がある物理ページ (hostfs.c の page_patch から。todo の fairplay) */
void uproc_dr_page_note(uint64_t pa, const uint16_t *off, int n);
int32_t uproc_poll(struct ydk_uevent *ev);
void uproc_thread_exit(int32_t upid, int32_t utid);
void uproc_dump(void);
/*
 * 表の錠。項目の出し入れは排他 (uproc_lock。uproc_create / uproc_destroy は自分で取るので、持たずに呼ぶ)、
 * ほかの取り決め (urun、upoll など) は共有 (uproc_lock_shared)
 */
void uproc_lock(void);
void uproc_unlock(void);
void uproc_lock_shared(void);
void uproc_unlock_shared(void);
/*
 * 取り決め (urun、upoll など) の読みの区間。XNU の CPU のスレッド (cpu が 0 以上) は共有の錠を取らず、CPU ごとの数を
 * 奇数にするだけ (消す側が、消す印を付けた後にその時の区間が終わるのを待つ)。cpu が負なら共有の錠。戻り値を exit に渡す。
 * upid: 区間で触る ydkproc (その項目しか触らない取り決め)。0 は全部 (upoll)。消す側は同じ upid か 0 の区間だけを待つ
 */
int uproc_read_enter(int cpu, int32_t upid);
void uproc_read_exit(int cpu, int how);
/* 調べるため: CPU 役のスレッドが wake_event で起きた時刻 (QueryPerformanceCounter) */
extern volatile uint64_t uproc_last_wake;
/* uproc_poll が最後に呼ばれた時の mailbox の数 (それまでに数えたトラップはすべて受け取った。main.c の HC_IDLE_WAIT) */
extern volatile int32_t uproc_poll_seen;
int32_t uproc_take(int32_t upid, int32_t utid, struct ydk_uevent *ev);
volatile int32_t *uproc_uslot(int32_t upid, int32_t utid); /* host ops 版 39 (ydk_kslot=1) */
/* 共有キャッシュのビュー (host ops 版 24 の ushadow_sync、版 41 の ushadow_sync_units) */
int32_t uproc_shadow_sync(int32_t upid, int32_t sid, uint64_t slide, uint64_t va, uint64_t size, uint8_t *holes);
int32_t uproc_shadow_sync_units(const struct ydk_sh_units_req *req);
/* 版 38: 無名メモリの Windows ネイティブ委譲 (ydk_win_anon=1) */
int32_t uproc_win_anon(uint32_t op, int32_t upid, uint64_t va, uint64_t size, uint64_t arg);
void uproc_shadow_perf_dump(double tsc_per_us);
/* YDK_DSCWS=1: 生きている全部の ydkproc の影のビューで触ったページを数えて出す (入力の項目 W<label>。shadow.h) */
void uproc_dscws_scan(const char *label);
/* YDK_PERF: 区切りの印ごとに名前ごとの積み上げを出す (perf_mark が呼ぶ) */
void uproc_names_mark(const char *label);
/* 名前の合う ydkproc の枠ごとの状態と、最後に渡した時のユーザーの rbp の鎖を出す (入力の項目 K<名前>) */
void uproc_chain_dump(const char *name);
/* 調べ: その名前の ydkproc が新しくできたら、主スレッドを止めて rip と鎖を見本に取る (入力の項目 X<名前>) */
void uproc_prof_start(const char *name);
/* トラップをデバッガーの口で受けるか (YDK_TRAP=debug) */
int uproc_trap_debug(void);
/*
 * カーネルが頼んでいないのに ydkproc が終わった (Windows が例外を配れずに消したなど): その upid と終了コード。
 * main.c の見張りが見て、スレッドの一覧を出して止まる (終了コード 10)
 */
extern volatile LONG uproc_crash_upid;
extern volatile DWORD uproc_crash_code;

#endif
