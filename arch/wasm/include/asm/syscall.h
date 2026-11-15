/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_SYSCALL_H
#define _ASM_WASM_SYSCALL_H

#include <uapi/linux/audit.h>
#include <linux/sched.h>
#include <linux/err.h>
#include <asm/ptrace.h>

/*
 * arm64 syscall convention: x8 = nr, x0..x5 = args, x0 = return. As on
 * arm64 the number in progress is kept apart from x8 (pt_regs syscallno,
 * NT_ARM_SYSTEM_CALL), and the first argument in orig_x0.
 */

typedef long (*syscall_t)(const struct pt_regs *);
extern void * const sys_call_table[];

static inline int syscall_get_nr(struct task_struct *task, struct pt_regs *regs)
{
	return regs->cause == PT_CAUSE_SYSCALL ? regs->syscallno : NO_SYSCALL;
}

static inline void syscall_set_nr(struct task_struct *task,
				  struct pt_regs *regs, int sysno)
{
	regs->syscallno = sysno;
}

static inline void syscall_rollback(struct task_struct *task,
				    struct pt_regs *regs)
{
	regs->user.x[0] = regs->orig_x0;
}

static inline long syscall_get_error(struct task_struct *task,
				     struct pt_regs *regs)
{
	unsigned long error = regs->user.x[0];

	return IS_ERR_VALUE(error) ? error : 0;
}

static inline long syscall_get_return_value(struct task_struct *task,
					    struct pt_regs *regs)
{
	return regs->user.x[0];
}

static inline void syscall_set_return_value(struct task_struct *task,
					    struct pt_regs *regs,
					    int error, long val)
{
	regs->user.x[0] = (long)error ?: val;
}

static inline void syscall_get_arguments(struct task_struct *task,
					 struct pt_regs *regs,
					 unsigned long *args)
{
	args[0] = regs->orig_x0;
	args[1] = regs->user.x[1];
	args[2] = regs->user.x[2];
	args[3] = regs->user.x[3];
	args[4] = regs->user.x[4];
	args[5] = regs->user.x[5];
}

static inline void syscall_set_arguments(struct task_struct *task,
					 struct pt_regs *regs,
					 const unsigned long *args)
{
	regs->orig_x0 = args[0];
	regs->user.x[0] = args[0];
	regs->user.x[1] = args[1];
	regs->user.x[2] = args[2];
	regs->user.x[3] = args[3];
	regs->user.x[4] = args[4];
	regs->user.x[5] = args[5];
}

static inline int syscall_get_arch(struct task_struct *task)
{
	return AUDIT_ARCH_AARCH64;
}

static inline bool arch_syscall_is_vdso_sigreturn(struct pt_regs *regs)
{
	return false;
}

asmlinkage long __wasm_sys_ni_syscall(const struct pt_regs *);

#endif /* _ASM_WASM_SYSCALL_H */
