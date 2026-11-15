/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_IRQ_WORK_H
#define _ASM_WASM_IRQ_WORK_H

/*
 * There is no self-IPI to raise: queued irq_work runs from the timer tick
 * (irq_work_tick()), and NO_HZ keeps the tick while some is pending.
 */
static inline bool arch_irq_work_has_interrupt(void)
{
	return false;
}

#endif /* _ASM_WASM_IRQ_WORK_H */
