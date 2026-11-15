/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_ENTRY_H
#define _ASM_WASM_ENTRY_H

struct task_struct;
struct pt_regs;

struct task_struct *__switch_to(struct task_struct *prev,
				struct task_struct *next);

/* entry.S: suspend prev, run next; restores __stack_pointer and current. */
struct task_struct *wasm_arch_switch(struct task_struct *prev,
				     struct task_struct *next,
				     int next_is_new, int prev_dead);

asmlinkage void __ret_from_fork(struct task_struct *prev);
void __noreturn user_mode_loop(struct pt_regs *regs);

/* mm/fault.c: a KW_EV_FAULT from user mode; access is a KW_ACCESS_* value. */
void do_user_page_fault(struct pt_regs *regs, unsigned long addr,
			unsigned int access);

#endif /* _ASM_WASM_ENTRY_H */
