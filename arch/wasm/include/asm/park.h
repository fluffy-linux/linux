/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_PARK_H
#define _ASM_WASM_PARK_H

#include <linux/compiler.h>
#include <linux/linkage.h>
#include <linux/types.h>

/*
 * thread_struct.park_state. A task that is still KW_PARK_PARKED when it
 * starts on a fresh stack was woken after a restore before kwparkd resumed
 * everything (park.c, kw_park_resume()).
 */
#define KW_PARK_NONE		0
#define KW_PARK_PARKED		1	/* asleep in kw_park_self(), stack not needed */
#define KW_PARK_RESUMING	2	/* resumes in kw_park_resume() on a fresh stack */

struct task_struct;

#ifdef CONFIG_SMP
/* How long an idle CPU waits at most while kw_park_final is set (irq.c). */
#define KW_PARK_POLL_NS		1000000
#endif

#ifdef CONFIG_KW_PARK
/* Set once every task but the idle tasks is parked: arch_cpu_idle() finishes. */
extern int kw_park_final;

/* Request a park cycle (any context). */
void kw_park_request(void);
/* user_mode_loop(), interrupts disabled: park this user task. */
void kw_park_user(void);
/* __ret_from_fork() of a task whose park_state is not KW_PARK_NONE. */
void __noreturn kw_park_resume(struct task_struct *prev);
/* kw_resume (entry.S): a restored snapshot starts here, on CPU 0. */
asmlinkage void __noreturn __kw_resume(void);
#ifdef CONFIG_SMP
/*
 * arch_cpu_idle(), interrupts off, once kw_park_final is set: the
 * rendezvous (CPU 0 leads, the others are held). False: wait in the idle
 * path (at most KW_PARK_POLL_NS) and come back.
 */
bool kw_park_rendezvous(void);
/*
 * kw_secondary_resume (entry.S, smp.c): another CPU of a restored snapshot,
 * started again by __kw_resume(), runs its idle task on from here.
 */
void __noreturn kw_park_cpu_resume(unsigned int cpu);
#else
/* arch_cpu_idle(), within irqentry_enter(), once kw_park_final is set. */
void kw_park_idle(void);
#endif
#else
static const int kw_park_final;
static inline void kw_park_user(void)
{
}

static inline void kw_park_resume(struct task_struct *prev)
{
}

static inline void kw_park_idle(void)
{
}

static inline bool kw_park_rendezvous(void)
{
	return true;
}
#endif

#endif /* _ASM_WASM_PARK_H */
