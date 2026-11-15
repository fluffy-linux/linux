/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_SMP_H
#define _ASM_WASM_SMP_H

#include <linux/cpumask.h>
#include <linux/thread_info.h>

#ifdef CONFIG_SMP
/*
 * Each CPU is an instance of the kernel module on its own host thread;
 * `current` is a wasm global of the instance, so it is per CPU, and a task
 * moves to another CPU only while it is switched out where its stack can
 * be dropped (ARCH_TASKS_STAY_ON_CPU, process.c).
 */
#define raw_smp_processor_id() (current_thread_info()->cpu)

void arch_send_call_function_ipi_mask(const struct cpumask *mask);
void arch_send_call_function_single_ipi(int cpu);

/* process.c: tell this CPU's host which stacks will never run again. */
void kw_stack_drain(void);

/*
 * kernel/smp.c: wait for a cross-CPU call's answer (wait.c): spin for a
 * while, then block until csd_unlock() kicks, an interrupt or a timeout.
 */
void kw_csd_lock_wait(unsigned int *flags);
#define arch_csd_lock_wait kw_csd_lock_wait
void kw_csd_kick(unsigned int *flags);
extern int kw_csd_sleepers;
static inline void arch_csd_unlocked(unsigned int *flags)
{
	/*
	 * Dekker with kw_csd_lock_wait(): smp_store_release() is a seq_cst
	 * store (asm/barrier.h), which this seq_cst load cannot pass.
	 */
	if (unlikely(__atomic_load_n(&kw_csd_sleepers, __ATOMIC_SEQ_CST)))
		kw_csd_kick(flags);
}
#define arch_csd_unlocked arch_csd_unlocked

/* setup_arch(): the CPUs the host offers become possible and present. */
void __init kw_smp_init_cpus(void);
/* The other CPUs come up after boot (smp.c): from CPU 0's idle, or now. */
bool kw_smp_idle(long long timeout);
void kw_smp_tick(void);
void kw_smp_bringup_sync(void);
/* kw_secondary_entry (entry.S): a secondary CPU's idle task starts here. */
asmlinkage void __noreturn kw_secondary_start(void);
/* kw_secondary_resume (entry.S): the same CPU in a restored snapshot. */
asmlinkage void __noreturn kw_secondary_restart(void);
/* A restored snapshot (park.c): forget every CPU's stacks to drop (process.c). */
void kw_stack_drops_reset(void);
/* ... and every other CPU's pending interrupts (irq.c). */
void kw_irq_words_reset(void);
#else
static inline void kw_smp_init_cpus(void)
{
}
static inline bool kw_smp_idle(long long timeout)
{
	return false;
}
static inline void kw_smp_tick(void)
{
}
static inline void kw_smp_bringup_sync(void)
{
}
#endif

#endif /* _ASM_WASM_SMP_H */
