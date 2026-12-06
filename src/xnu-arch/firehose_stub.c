/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: libfirehose_kernel (os_log のカーネルのバッファ。本物のカーネルには libdispatch の
 * src/firehose から作った静的なライブラリがリンクされる) の仮の版。
 *
 * 予約 (__firehose_buffer_tracepoint_reserve) が NULL を返すと、libkern/os/log.c は起動の間だけの 1 チャンク
 * (firehose_boot_chunk) に書く。起動を進めるにはこれで足りる。ユーザーランドの logd がカーネルのログを読むように
 * なったら、libfirehose_kernel を libdispatch から作ってこの版と置き換える (internal/design/x1-plan.md)。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uintptr_t kernel_firehose_addr; /* bsd/kern/subr_log.c が kmem_alloc した場所 */

void *__firehose_buffer_tracepoint_reserve(uint64_t stamp, int stream, uint16_t pubsize, uint16_t privsize,
    uint8_t **privptr);
void *
__firehose_buffer_tracepoint_reserve(uint64_t stamp, int stream, uint16_t pubsize, uint16_t privsize,
    uint8_t **privptr)
{
	(void)stamp;
	(void)stream;
	(void)pubsize;
	(void)privsize;
	(void)privptr;
	return NULL;
}

void __firehose_buffer_tracepoint_flush(void *ft, uint64_t ftid);
void
__firehose_buffer_tracepoint_flush(void *ft, uint64_t ftid)
{
	(void)ft;
	(void)ftid;
}

bool __firehose_merge_updates(uint64_t update);
bool
__firehose_merge_updates(uint64_t update)
{
	(void)update;
	return false;
}

bool __firehose_kernel_configuration_valid(uint32_t chunk_count, uint32_t io_pages);
bool
__firehose_kernel_configuration_valid(uint32_t chunk_count, uint32_t io_pages)
{
	(void)chunk_count;
	(void)io_pages;
	return true;
}

void *__firehose_buffer_create(size_t *size);
void *
__firehose_buffer_create(size_t *size)
{
	(void)size;
	return (void *)kernel_firehose_addr;
}
