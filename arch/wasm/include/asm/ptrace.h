/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_PTRACE_H
#define _ASM_WASM_PTRACE_H

#include <uapi/asm/ptrace.h>

#ifndef __ASSEMBLER__

#include <asm/kw_emu.h>

/*
 * Kernel entry frame. For user tasks it sits at the top of the kernel stack
 * and holds the arm64 user context run by kwemu. Frames for interrupts
 * taken while in the kernel (idle) are built on the stack with kernel=1.
 */
struct pt_regs {
	struct kw_regs user;	/* x0..x30, sp, pc, nzcv, fpcr, fpsr, tpidr_el0, v0..v31 */
	unsigned long orig_x0;
	unsigned long cause;	/* PT_CAUSE_* */
	long syscallno;		/* the syscall being run, if cause is SYSCALL */
	unsigned long badaddr;
	unsigned long kernel;	/* non-zero: frame interrupted kernel code */
	unsigned long irqflags;	/* irq state at entry (kernel frames) */
};

#define PT_CAUSE_NONE		(-1UL)
#define PT_CAUSE_SYSCALL	0x15UL	/* like arm64 ESR_ELx_EC_SVC64 */

/* syscall_get_nr() outside a syscall; also the syscall a tracer skips. */
#define NO_SYSCALL		(-1)

/* The FPCR and FPSR bits kwemu keeps (src/a64/common.zig, FPCR_MASK, FPSR_MASK). */
#define KW_FPCR_MASK	((1U << 26) | (1U << 25) | (1U << 24) | (3U << 22) | (1U << 19))
#define KW_FPSR_MASK	((1U << 27) | (1U << 7) | 0x1fU)

#define user_mode(regs)			(!(regs)->kernel)
#define instruction_pointer(regs)	((regs)->user.pc)
#define user_stack_pointer(regs)	((regs)->user.sp)
#define profile_pc(regs)		instruction_pointer(regs)

static inline void instruction_pointer_set(struct pt_regs *regs,
					   unsigned long val)
{
	regs->user.pc = val;
}

static inline unsigned long regs_return_value(struct pt_regs *regs)
{
	return regs->user.x[0];
}

static inline void regs_set_return_value(struct pt_regs *regs,
					 unsigned long val)
{
	regs->user.x[0] = val;
}

/* In software: user_mode_loop() runs one instruction per kw_run(). */
#define arch_has_single_step()		(1)

#define current_pt_regs()		task_pt_regs(current)
#define current_user_stack_pointer()	user_stack_pointer(current_pt_regs())

static inline int regs_irqs_disabled(struct pt_regs *regs)
{
	return regs->kernel && !regs->irqflags;
}

#endif /* !__ASSEMBLER__ */

#endif /* _ASM_WASM_PTRACE_H */
