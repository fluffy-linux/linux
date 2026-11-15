/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_MMU_CONTEXT_H
#define _ASM_WASM_MMU_CONTEXT_H

#include <linux/mm_types.h>
#include <asm-generic/mm_hooks.h>

void switch_mm(struct mm_struct *prev, struct mm_struct *next,
	       struct task_struct *task);

#define activate_mm activate_mm
static inline void activate_mm(struct mm_struct *prev, struct mm_struct *next)
{
	switch_mm(prev, next, NULL);
}

#ifdef CONFIG_SMP
#define enter_lazy_tlb enter_lazy_tlb
void enter_lazy_tlb(struct mm_struct *mm, struct task_struct *tsk);
#endif

void kw_mm_release(struct mm_struct *mm);

#define destroy_context destroy_context
static inline void destroy_context(struct mm_struct *mm)
{
	kw_mm_release(mm);
}

#include <asm-generic/mmu_context.h>

#endif /* _ASM_WASM_MMU_CONTEXT_H */
