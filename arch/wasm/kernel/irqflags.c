/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/export.h>
#include <asm/irqflags.h>

#ifndef CONFIG_SMP
/* Boot with interrupts disabled. (SMP: a wasm global per CPU, entry.S.) */
unsigned long wasm_irq_flags = ARCH_IRQ_DISABLED;
EXPORT_SYMBOL(wasm_irq_flags);
#endif
