/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_TLBFLUSH_H
#define _ASM_WASM_TLBFLUSH_H

#include <linux/mm_types.h>

/*
 * The only "TLB" is each CPU's kwemu translation cache, which belongs to
 * the user address space loaded on that CPU (mm/tlb.c).
 */
void flush_tlb_all(void);
void flush_tlb_mm(struct mm_struct *mm);
void flush_tlb_page(struct vm_area_struct *vma, unsigned long addr);
void flush_tlb_range(struct vm_area_struct *vma, unsigned long start,
		     unsigned long end);

/* wasm_yield() from task context; SMP: flushes do not wait for it (tlb.c). */
#ifdef CONFIG_SMP
void kw_yield_to_host(void);
#else
#define kw_yield_to_host() wasm_yield()
#endif

static inline void flush_tlb_kernel_range(unsigned long start,
					  unsigned long end)
{
}

#endif /* _ASM_WASM_TLBFLUSH_H */
