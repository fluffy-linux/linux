/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_TIME_H
#define _ASM_WASM_TIME_H

#include <linux/percpu.h>

/* Why the running user slice is to be cut anew (traps.c): */
#define KW_RECUT_TIMER	1	/* the clockevent was programmed (time.c) */
#define KW_RECUT_GAP	2	/* the CPU waited idle, blocked or yielded to the host (irq.c, wait.c) */
DECLARE_PER_CPU(u8, kw_slice_recut);

#ifdef CONFIG_SMP

/* Expiry (monotonic ns) of this CPU's one-shot clockevent, or -1. */
DECLARE_PER_CPU(long long, kw_timer_expiry);
#define wasm_timer_expiry (*this_cpu_ptr(&kw_timer_expiry))
/* A secondary CPU starts its clockevent (smp.c). */
void kw_timer_start_cpu(void);
#else
/* Expiry (monotonic ns) of the one-shot clockevent, or -1. */
extern long long wasm_timer_expiry;
#endif

#endif /* _ASM_WASM_TIME_H */
