/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_SPINLOCK_H
#define _ASM_WASM_SPINLOCK_H

/*
 * asm-generic's ticket lock with the wait out of line (wait.c): a guest CPU
 * is a host thread that the host may deschedule at any moment, so a waiter
 * spins only for a while (kw_spin_us=) and then blocks its thread until
 * the unlock kicks it or a short timeout passes. The unlock is one atomic
 * 16-bit add on the owner half (as cheap as smp_store_release() on x86-64),
 * which also orders it before the read of kw_lock_sleepers.
 *
 * A ticket waiter whose thread the host has descheduled holds up every
 * waiter behind it, even once the lock is free. So by default
 * (kw_spin_unfair=1, wait.c) a CPU takes no ticket: it takes the lock as
 * arch_spin_trylock() does, only while no ticket is outstanding, and
 * otherwise waits for that in kw_steal_wait() (spinning, blocking and
 * kicked as a ticket waiter). Waiters are then served in no particular
 * order, as on x86 guests without PV spinlocks (virt_spin_lock()). Both
 * kinds share the word, the unlock and the kick, so the parameter may
 * change at any time: a ticket holder is served in turn, a CPU without
 * one never overtakes a ticket, and one still waiting when the parameter
 * turns 0 takes a ticket. arch_spin_is_contended() sees only tickets.
 */
#include <linux/atomic.h>
#include <asm-generic/spinlock_types.h>

void kw_ticket_wait(arch_spinlock_t *lock, u16 ticket);
void kw_ticket_kick(arch_spinlock_t *lock);
void kw_steal_wait(arch_spinlock_t *lock);
/* CPUs blocked in a lock wait (wait.c; the unlock kicks them). */
extern int kw_lock_sleepers;
extern bool kw_spin_unfair;

static __always_inline bool arch_spin_trylock(arch_spinlock_t *lock)
{
	u32 old = atomic_read(&lock->val);

	if ((old >> 16) != (old & 0xffff))
		return false;

	return atomic_try_cmpxchg(&lock->val, &old, old + (1 << 16)); /* SC, for RCsc */
}

static __always_inline void kw_ticket_lock(arch_spinlock_t *lock)
{
	u32 val = atomic_fetch_add(1 << 16, &lock->val);
	u16 ticket = val >> 16;

	if (ticket == (u16)val)
		return;
	kw_ticket_wait(lock, ticket);
}

static __always_inline void arch_spin_lock(arch_spinlock_t *lock)
{
	if (!READ_ONCE(kw_spin_unfair))
		kw_ticket_lock(lock);
	else if (unlikely(!arch_spin_trylock(lock)))
		kw_steal_wait(lock);
}

static __always_inline void arch_spin_unlock(arch_spinlock_t *lock)
{
	/* Little endian: the owner is the low half. */
	__atomic_fetch_add((u16 *)lock, 1, __ATOMIC_SEQ_CST);
	if (unlikely(__atomic_load_n(&kw_lock_sleepers, __ATOMIC_SEQ_CST)))
		kw_ticket_kick(lock);
}

static __always_inline int arch_spin_value_unlocked(arch_spinlock_t lock)
{
	u32 val = lock.val.counter;

	return ((val >> 16) == (val & 0xffff));
}

static __always_inline int arch_spin_is_locked(arch_spinlock_t *lock)
{
	arch_spinlock_t val = READ_ONCE(*lock);

	return !arch_spin_value_unlocked(val);
}

static __always_inline int arch_spin_is_contended(arch_spinlock_t *lock)
{
	u32 val = atomic_read(&lock->val);

	return (s16)((val >> 16) - (val & 0xffff)) > 1;
}
#define arch_spin_is_contended arch_spin_is_contended

/*
 * The lock is an RMW, which without LSE lets a later load pass an earlier
 * store on arm64 hosts (asm/barrier.h).
 */
#define smp_mb__after_spinlock()	smp_mb()

#include <asm/qrwlock.h>

#endif /* _ASM_WASM_SPINLOCK_H */
