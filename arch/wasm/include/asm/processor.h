/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_PROCESSOR_H
#define _ASM_WASM_PROCESSOR_H

#include <linux/const.h>

/* Calling C code requires the stack to be 16-byte alignment (LLVM mandated). */
#define STACK_ALIGN 16

/*
 * User address space: the whole 48 bits (256 TiB) that the four levels of
 * the Sv48-format page tables kwemu walks index (kw_emu.h), as arm64 with
 * 48-bit VAs gives user space. There is no sign-extended upper half: kernel
 * memory is never mapped in these tables. User and kernel addresses overlap
 * numerically; they are different address spaces (user memory is only
 * reachable through page-table walks).
 */
#define TASK_SIZE		(_AC(1, UL) << 48)
#define TASK_SIZE_MAX		TASK_SIZE
#define DEFAULT_MAP_WINDOW	TASK_SIZE
#define STACK_TOP		TASK_SIZE
#define STACK_TOP_MAX		TASK_SIZE
#define TASK_UNMAPPED_BASE	PAGE_ALIGN(TASK_SIZE / 3)

#ifndef __ASSEMBLER__

struct task_struct;
struct pt_regs;

#ifdef CONFIG_SMP
/*
 * A CPU spinning with interrupts on (a lock, a csd wait) takes pending
 * IPIs here: the CPU it waits for may be waiting for this one's answer
 * (a TLB shootdown from the lock holder). irq.c.
 */
void kw_cpu_relax(void);
#define cpu_relax()	kw_cpu_relax()
#else
#define cpu_relax()	barrier()
#endif

/*
 * A loop in the kernel sees its CPU's timer tick, and so lets other tasks
 * run, only where it polls: cond_resched() does (irq.c).
 */
void kw_cond_resched_poll(void);
#define arch_cond_resched_poll kw_cond_resched_poll

struct thread_struct {
	int (*fn)(void *);	/* kernel thread entry (until first run) */
	void *fn_arg;
	/* Parking (kernel/park.c): how the task resumes on a fresh stack. */
	int (*park_fn)(void *);	/* kernel thread: re-enters its loop */
	void *park_arg;
	int park_state;		/* KW_PARK_* (asm/park.h) */
#ifdef CONFIG_SMP
	/* The CPU whose host thread holds the task's wasm stack (process.c). */
	int stack_cpu;
	/*
	 * Switched in on another CPU than stack_cpu, the task starts there on
	 * a fresh stack: a user task switched out at the reschedule on its way
	 * to user mode (movable) goes on to user mode, a kthread asleep at
	 * arch_kthread_restart_point() (linux/kthread.h) runs
	 * kthread_exit(restart_fn(restart_arg)).
	 */
	int movable;
	/*
	 * 1 + a CPU the scheduler named as better while the task was held
	 * (arch_stay_move_to(): exec, a wakeup on a busy CPU), 0 for none.
	 */
	int move_to;
	int (*restart_fn)(void *);
	void *restart_arg;
#endif
};

#define INIT_THREAD { }

__visible unsigned long wasm_memory_size(void);
__visible unsigned long wasm_memory_grow(unsigned long delta_pages);

void start_thread(struct pt_regs *regs, unsigned long pc, unsigned long sp);

static inline unsigned long __get_wchan(struct task_struct *p)
{
	return 0;
}

#define task_pt_regs(task) \
	((struct pt_regs *)(task_stack_page(task) + THREAD_SIZE) - 1)

#define KSTK_EIP(tsk)	(task_pt_regs(tsk)->user.pc)
#define KSTK_ESP(tsk)	(task_pt_regs(tsk)->user.sp)

#endif /* __ASSEMBLER__ */

#endif /* _ASM_WASM_PROCESSOR_H */
