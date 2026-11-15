/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The kwemu software CPU of the running CPU (arch/wasm/mm/tlb.c), and the
 * word of pending interrupts it polls (asm/irq.h).
 */

#ifndef _ASM_WASM_KWCPU_H
#define _ASM_WASM_KWCPU_H

#include <linux/smp.h>
#include <asm/kw_emu.h>

/* Bytes of each CPU's struct kw_cpu: what kw.cache= says, or its default (tlb.c). */
extern unsigned long kw_cpu_size;
/* A struct kw_cpu from memblock, not initialised; NULL without memory. */
struct kw_cpu *kw_cpu_alloc(void);
/* This CPU's kwemu set cache_ask (tlb.c, "Lending the reserve"). Interrupts are off. */
void kw_cache_ask(struct kw_cpu *cpu);
/* CPU 0's (setup_arch()). */
void kw_cpu_alloc_boot(void);

#ifdef CONFIG_SMP
/* The other CPUs' come from kw_smp_init_cpus() (smp.c). */
extern struct kw_cpu *kw_cpus[NR_CPUS];
#define wasm_kw_cpu (kw_cpus[raw_smp_processor_id()])
#define kw_cpu_of(cpu) (kw_cpus[cpu])
/* A secondary CPU sets up its kwemu (tlb.c). */
void kw_cpu_start(void);
#else
extern struct kw_cpu *wasm_kw_cpu;
#define kw_cpu_of(cpu) wasm_kw_cpu
#endif

#endif /* _ASM_WASM_KWCPU_H */
