/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_IRQFLAGS_H
#define _ASM_WASM_IRQFLAGS_H

/*
 * "Interrupts" (timer expiry, host events, IPIs) are only taken at
 * well-defined poll points, so the irq state is just a flag.
 */
#define ARCH_IRQ_DISABLED	0
#define ARCH_IRQ_ENABLED	1

#ifndef __ASSEMBLER__
#ifndef CONFIG_SMP
/* Uniprocessor: the flag is in memory, and nothing polls on enable. */
extern unsigned long wasm_irq_flags;

#define arch_local_save_flags arch_local_save_flags
static inline unsigned long arch_local_save_flags(void)
{
	return *(volatile unsigned long *)&wasm_irq_flags;
}

#define arch_local_irq_restore arch_local_irq_restore
static inline void arch_local_irq_restore(unsigned long flags)
{
	*(volatile unsigned long *)&wasm_irq_flags = flags;
}
#else
#include <asm/asm.h>

/*
 * SMP: the flag is a wasm global of the CPU's instance (entry.S), and so is
 * the address of the CPU's word of pending interrupts (asm/irq.h). Another
 * CPU waiting for an IPI to be handled (a TLB shootdown, a function call)
 * needs this CPU to poll, so enabling interrupts delivers what is pending,
 * as hardware would (kw_irq_enable_pending(), irq.c).
 */
__ASM_DECL(kw_irq_flags, "i32")
__ASM_DECL(kw_irq_word, iLONG)

#define arch_local_save_flags arch_local_save_flags
static __always_inline unsigned long arch_local_save_flags(void)
{
	unsigned int flags;

	__asm__ volatile("global.get kw_irq_flags\n\t"
			 "local.set %0" : "=r"(flags));
	return flags;
}

static __always_inline void kw_irq_flags_set(unsigned long flags)
{
	__asm__ volatile("local.get %0\n\t"
			 "global.set kw_irq_flags" : : "r"((unsigned int)flags) : "memory");
}

/* This CPU's word of pending interrupts and IPIs (non-zero: something to take). */
static __always_inline unsigned int kw_irq_pending(void)
{
	const volatile unsigned int *word;

	__asm__ volatile("global.get kw_irq_word\n\t"
			 "local.set %0" : "=r"(word));
	return *word;
}

void kw_irq_enable_pending(void);

#define arch_local_irq_restore arch_local_irq_restore
static __always_inline void arch_local_irq_restore(unsigned long flags)
{
	if (flags == ARCH_IRQ_ENABLED && unlikely(kw_irq_pending()))
		kw_irq_enable_pending();
	else
		kw_irq_flags_set(flags);
}

#define arch_local_irq_save arch_local_irq_save
static __always_inline unsigned long arch_local_irq_save(void)
{
	unsigned long flags = arch_local_save_flags();

	kw_irq_flags_set(ARCH_IRQ_DISABLED);
	return flags;
}

#define arch_local_irq_disable arch_local_irq_disable
static __always_inline void arch_local_irq_disable(void)
{
	kw_irq_flags_set(ARCH_IRQ_DISABLED);
}
#endif /* CONFIG_SMP */
#endif /* __ASSEMBLER__ */

#include <asm-generic/irqflags.h>

#endif /* _ASM_WASM_IRQFLAGS_H */
