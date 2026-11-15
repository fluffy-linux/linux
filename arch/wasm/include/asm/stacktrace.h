/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_STACKTRACE_H
#define _ASM_WASM_STACKTRACE_H

#include <linux/sched.h>
#include <asm/ptrace.h>

#define WASM_STACKTRACE_MAX_SIZE 2000U

static inline bool on_thread_stack(void)
{
	return true;
}

#endif /* _ASM_WASM_STACKTRACE_H */
