/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_ENTRY_COMMON_H
#define _ASM_WASM_ENTRY_COMMON_H

#include <asm/stacktrace.h>

#ifdef CONFIG_SMP
/*
 * A user task's stack lives in the host thread of its CPU; it may move to
 * another CPU only at the reschedule on its way to user mode, and starts
 * there on a fresh stack (process.c).
 */
void kw_exit_to_user_schedule(void);
void kw_exit_to_user_move(void);
#define arch_exit_to_user_mode_schedule kw_exit_to_user_schedule

/*
 * An affinity change that excludes the CPU (arch_stay_move()) or a better
 * CPU named by the scheduler (arch_stay_move_to()) sets TIF_KW_MOVE.
 */
#define ARCH_EXIT_TO_USER_MODE_WORK	_TIF_KW_MOVE

static inline void arch_exit_to_user_mode_work(struct pt_regs *regs,
					       unsigned long ti_work)
{
	if (unlikely(ti_work & _TIF_KW_MOVE)) {
		clear_thread_flag(TIF_KW_MOVE);
		kw_exit_to_user_move();
	}
}
#define arch_exit_to_user_mode_work arch_exit_to_user_mode_work
#endif

#endif /* _ASM_WASM_ENTRY_COMMON_H */
