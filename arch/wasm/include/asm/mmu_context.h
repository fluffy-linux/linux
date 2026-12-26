/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_MMU_CONTEXT_H
#define _ASM_WASM_MMU_CONTEXT_H

#include <linux/mm_types.h>
#include <asm/prog.h>

/* fork: the child gets a copy of a WebAssembly program's memory with the rest of its parent's, */
static inline int arch_dup_mmap(struct mm_struct *oldmm, struct mm_struct *mm)
{
	return kw_prog_dup(oldmm, mm);
}

/* and until then has none, though its mm began as a copy of its parent's. */
#define init_new_context init_new_context
static inline int init_new_context(struct task_struct *tsk, struct mm_struct *mm)
{
#ifdef CONFIG_BINFMT_WASM
	mm->context.prog = 0;
#endif
	return 0;
}

static inline void arch_exit_mmap(struct mm_struct *mm)
{
	kw_prog_exit_mm(mm);
}

/*
 * Another process's memory (/proc/PID/cmdline, environ and mem; ptrace()): a
 * WebAssembly program's is the engine's. In its pages is only what exec put
 * there, its arguments as they were then. @len: how much there was.
 */
#ifdef CONFIG_BINFMT_WASM
#define arch_access_remote_vm arch_access_remote_vm
static inline bool arch_access_remote_vm(struct mm_struct *mm, unsigned long addr, void *buf, int *len, bool write)
{
	int prog = kw_prog(mm);

	if (!prog)
		return false;
	*len -= write ? wasm_prog_copy_to(prog, (void __user *)addr, buf, *len) : wasm_prog_copy_from(prog, buf, (void __user *)addr, *len);
	return true;
}
#endif

static inline bool arch_vma_access_permitted(struct vm_area_struct *vma,
		bool write, bool execute, bool foreign)
{
	return true;
}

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
