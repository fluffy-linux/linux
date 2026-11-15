/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_CACHEFLUSH_H
#define _ASM_WASM_CACHEFLUSH_H

struct vm_area_struct;
struct page;

/*
 * There are no caches, but kwemu keeps decoded and compiled user code
 * (kw_emu.h, Decoded-code cache), and sees the kernel's writes into it
 * only after a flush of a page that maps it (mm/tlb.c). The kernel writes
 * user code through copy_to_user_page(): ptrace's POKETEXT and
 * /proc/PID/mem.
 */
void flush_icache_user_page(struct vm_area_struct *vma, struct page *page,
			    unsigned long addr, int len);
#define flush_icache_user_page flush_icache_user_page

#include <asm-generic/cacheflush.h>

#endif /* _ASM_WASM_CACHEFLUSH_H */
