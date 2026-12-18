/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 (AArch64) のユーザーモードのコードを動かす部品 (internal/design/arm64.md の段 0)。ゲストの OS に依らない。
 * ゲストの番地はホストの番地と同じ。メモリのフォルトはホストの例外のまま出る: その時 cpu->pc はフォルトを起こした命令を指し、
 * レジスタはその命令の前の値 (書き戻しも済んでいない)。
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

union a64_v {
	uint8_t b[16];
	uint16_t h[8];
	uint32_t s[4];
	uint64_t d[2];
};

struct a64_cpu {
	uint64_t x[31];
	uint64_t sp;
	uint64_t pc;
	uint32_t nzcv; /* N Z C V をビット 31〜28 に (MRS の形) */
	uint32_t fpcr, fpsr;
	uint64_t tpidr_el0, tpidrro_el0;
	_Alignas(16) union a64_v v[32];
	/* LDXR / LDAXR の覚え。STXR は、覚えた中身と今の中身が同じなら成功とする */
	uint64_t ex_addr, ex_val[2];
	uint32_t ex_size; /* 0 は覚え無し */
	uint32_t insn;    /* 止まった時の命令 */
	uint64_t pacga_key[2];
	uint64_t (*counter)(void); /* CNTVCT_EL0。NULL なら rdtsc */
	uint64_t counter_freq;     /* CNTFRQ_EL0 */
	/* IC IVAU: [va, va + 64) のコードが変わった (JIT が捨てる)。NULL でよい */
	void (*icache_inval)(struct a64_cpu *cpu, uint64_t va);
	/*
	 * PACDA (op 2) と AUTDA (op 6) の値を差し替える。NULL なら値はそのまま (ユーザーモード)。カーネルの arm64 の kext が
	 * C++ のオブジェクトの vtable のポインタを署名する所 (src/xnu-arch/a64k_ydk.c が x86_64 の並びの vtable と取り替える)
	 */
	uint64_t (*pac_hook)(struct a64_cpu *cpu, unsigned op, uint64_t value, uint64_t modifier);
};

enum a64_stop {
	A64_OK = 0,
	A64_SVC,   /* svc。pc は svc の次、imm は insn から */
	A64_BRK,   /* brk。pc は brk を指す */
	A64_UNDEF, /* 知らない命令。pc はその命令を指す (SIGILL) */
	A64_ALIGN, /* pc か sp が揃っていない */
	A64_LIMIT, /* a64_run の回数を使い切った */
};

#define A64_N 0x80000000u
#define A64_Z 0x40000000u
#define A64_C 0x20000000u
#define A64_V 0x10000000u

void a64_init(struct a64_cpu *cpu);
/* 1 命令。A64_OK なら pc は次の命令 */
enum a64_stop a64_step(struct a64_cpu *cpu);
/* 止まるか、max 命令 (0 は無制限) まで */
enum a64_stop a64_run(struct a64_cpu *cpu, uint64_t max);

/* --- 中だけで使う --- */
/* 浮動小数点と NEON のデータ処理 (simd.c)。知らなければ A64_UNDEF (状態は変えない) */
enum a64_stop a64_simd(struct a64_cpu *cpu, uint32_t i);
int a64_cond(const struct a64_cpu *cpu, unsigned cond);
/* ビットマスクの即値 (DecodeBitMasks)。形が無ければ 0 */
int a64_bitmask(unsigned n, unsigned imms, unsigned immr, int logical, uint64_t *wmask, uint64_t *tmask);
