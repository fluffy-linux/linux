/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_THREAD_INFO_H
#define _ASM_WASM_THREAD_INFO_H

#include <asm/page.h>
#include <asm/cache.h>

/*
 * The kernel stack is the C "shadow" stack in linear memory, addressed by the
 * __stack_pointer Wasm global. Wasm locals and return addresses live on the
 * engine's own stack (one per task, switched with JSPI), so usage is modest,
 * but the emulator and deep VFS paths share it: use 16 KiB.
 */
#define THREAD_SIZE_ORDER	(2)
#define THREAD_SIZE		(PAGE_SIZE << THREAD_SIZE_ORDER)
#define THREAD_MASK		(~(THREAD_SIZE - 1))

#ifndef __ASSEMBLER__

struct thread_info {
	unsigned long		flags;		/* low level flags */
	int			preempt_count;
	unsigned int		cpu;
	unsigned long		syscall_work;	/* SYSCALL_WORK_ flags */
};

#define INIT_THREAD_INFO(tsk)			\
{						\
	.flags = 0,				\
	.preempt_count = INIT_PREEMPT_COUNT,	\
}

void arch_setup_new_exec(void);
#define arch_setup_new_exec	arch_setup_new_exec

#endif /* !__ASSEMBLER__ */

#include <asm-generic/thread_info_tif.h>

/* Architecture specific bits (16-31): */
#define TIF_NEVER_RUN		16	/* was never run by the scheduler */
#define _TIF_NEVER_RUN		(1 << TIF_NEVER_RUN)
/* SMP: the affinity excludes its CPU; move on the way to user mode */
#define TIF_KW_MOVE		17
#define _TIF_KW_MOVE		(1 << TIF_KW_MOVE)
/* ptrace single-step: kw_run() one instruction at a time (traps.c) */
#define TIF_SINGLESTEP		18
#define _TIF_SINGLESTEP		(1 << TIF_SINGLESTEP)

#endif /* _ASM_WASM_THREAD_INFO_H */
