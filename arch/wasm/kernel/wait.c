// SPDX-License-Identifier: GPL-2.0-only
/*
 * SMP: how a CPU waits for another. A guest CPU is a host thread that the
 * host may deschedule at any moment and for as long as it likes: a busy or
 * oversubscribed host, a browser that throttles a worker, a garbage
 * collection or a synchronous compile in that thread. A CPU that spins
 * for a lock, a cross-CPU call's answer or a task leaving another CPU
 * while the CPU it waits for is not running burns its own host time for
 * nothing and, to the host, looks busy: it is then descheduled more often
 * itself, also while it holds a lock. With 24 busy host threads beside a
 * 4-CPU guest a pipe ping-pong ran 34-100x slower than its share of the
 * host explains, nearly all of it in spinlock waits of 1-15 ms (host load
 * study, 2026-11-16).
 *
 * So a waiter spins for kw_spin_us= (default 20 µs, far longer than a lock
 * is held while its holder runs) and then blocks its thread in
 * memory.atomic.wait32 on its own word of pending interrupts until the
 * word changes, for at most kw_spin_sleep_us= (default 100 µs) at a time.
 * An IPI to it ends the block at once (kw_irq_raise() sets a bit and
 * notifies the word), so it still answers shootdowns while it waits. A
 * spinlock unlock and csd_unlock() kick blocked waiters (KW_IPI_KICK); the
 * other spins (smp_cond_load_*(), asm/barrier.h) rely on the timeout.
 * kw_spin_us=0 spins as before. Every 256 spins the waiter also takes
 * its timer if it expired (kw_spin_timer()).
 *
 * kw_spin_unfair= (default 1) lets a CPU take a free spinlock out of turn
 * while no ticket is outstanding (asm/spinlock.h); 0 makes spinlocks fair
 * ticket locks. All three parameters are boot parameters and writable in
 * /sys/module/kernel/parameters/ at any time.
 *
 * Nothing here suspends under JSPI: memory.atomic.wait32 blocks the thread
 * (a CPU's thread may block: SMP runs every CPU in a worker), and the
 * clock is a plain import.
 */

#include <linux/init.h>
#include <linux/moduleparam.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <asm/irq.h>
#include <asm/time.h>
#include <asm/wasm.h>

bool kw_spin_unfair __read_mostly = true;
EXPORT_SYMBOL(kw_spin_unfair);
core_param(kw_spin_unfair, kw_spin_unfair, bool, 0644);
static unsigned int kw_spin_us = 20;
static unsigned int kw_spin_sleep_us = 100;
core_param(kw_spin_us, kw_spin_us, uint, 0644);
core_param(kw_spin_sleep_us, kw_spin_sleep_us, uint, 0644);

/*
 * Blocked waiters, for the kicks. arch_spin_unlock() and csd_unlock() read
 * the count after their release (an atomic RMW or a seq_cst store, which
 * the seq_cst read cannot pass), and then the per-CPU keys; a waiter
 * publishes its key and the count before it reads the lock word again.
 * Either the waiter sees the release or the releaser sees the waiter and
 * sets KW_IPI_KICK in its word, which ends or forestalls the block
 * (memory.atomic.wait32 compares the word first). A CPU publishes one key
 * at a time: nothing between the publication and its withdrawal takes an
 * interrupt.
 */
int kw_lock_sleepers;
EXPORT_SYMBOL(kw_lock_sleepers);
static DEFINE_PER_CPU(void *, kw_lock_waiting);
int kw_csd_sleepers;
static DEFINE_PER_CPU(void *, kw_csd_waiting);

static __always_inline u32 *kw_word(void)
{
	u32 *word;

	__asm__ volatile("global.get kw_irq_word\n\t"
			 "local.set %0" : "=r"(word));
	return word;
}

static __always_inline u64 kw_now(void)
{
	return wasm_cpu_clock_get_monotonic();
}

/*
 * A spinning CPU learns of its own timer only at a poll point: cpu_relax()
 * takes what is in its word of pending interrupts, but the clockevent's
 * deadline is compared with the clock only at slice ends, in idle and when
 * interrupts are enabled with something in the word. A long spin with
 * interrupts on (a descheduled lock holder) so starved this CPU's tick:
 * RCU reported its kthread's timer as not fired for 1000 jiffies on a
 * CPU that spun for a file lock. Take an expired timer as an interrupt.
 */
static void kw_spin_timer(void)
{
	if (arch_local_save_flags() == ARCH_IRQ_ENABLED && wasm_timer_timeout() == 0) {
		kw_irq_flags_set(ARCH_IRQ_DISABLED);
		kw_irq_enable_pending();
	}
}

/*
 * One spin of a wait, then every 256 spins: an expired timer, and whether
 * the CPU has spun for kw_spin_us= since the first such check (a short
 * wait never reads the clock).
 */
static __always_inline bool kw_spun_out(struct kw_spin *s)
{
	u64 limit, now;

	cpu_relax();
	if (++s->n & 255)
		return false;
	kw_spin_timer();
	now = kw_now();
	if (s->n == 256) {
		s->t0 = now;
		return false;
	}
	limit = (u64)READ_ONCE(kw_spin_us) * NSEC_PER_USEC;
	return limit && now - s->t0 >= limit;
}

/*
 * Block this CPU's thread until its word of pending interrupts changes (an
 * IPI, a kick, a device interrupt on CPU 0) or for kw_spin_sleep_us=. With
 * interrupts on, what is pending already is cpu_relax()'s to take, so do
 * not block over it. With interrupts off it may have to wait (a reschedule
 * IPI that arrived during an irqsave lock wait): block until something new
 * arrives. Never block over a kick or a stop.
 */
static void kw_block(u32 *word)
{
	u32 cur = READ_ONCE(*word);

	if (cur & (BIT(KW_IPI_KICK) | BIT(KW_IPI_STOP)))
		return;
	if (cur && arch_local_save_flags() == ARCH_IRQ_ENABLED)
		return;
	__builtin_wasm_memory_atomic_wait32((int *)word, (int)cur,
			(u64)READ_ONCE(kw_spin_sleep_us) * NSEC_PER_USEC);
	/* Time passed outside the user slice (traps.c). */
	__this_cpu_or(kw_slice_recut, KW_RECUT_GAP);
}

/*
 * A kick that arrived after its waiter had stopped waiting (the releaser
 * read the key just before it was withdrawn). Cleared only while this CPU
 * publishes no key, so a kick for a current wait is never lost.
 */
static void kw_kick_clear(u32 *word)
{
	if (READ_ONCE(*word) & BIT(KW_IPI_KICK))
		atomic_andnot(BIT(KW_IPI_KICK), (atomic_t *)word);
}

/* Block until kicked: @key is what the releaser compares, @busy reads the lock again. */
static void kw_block_on(void __percpu *waiting, int *sleepers, void *key,
			bool (*busy)(void *key, unsigned long arg), unsigned long arg)
{
	void **mine = this_cpu_ptr((void * __percpu *)waiting);
	u32 *word = kw_word();

	kw_kick_clear(word);
	__atomic_store_n(mine, key, __ATOMIC_SEQ_CST);
	__atomic_fetch_add(sleepers, 1, __ATOMIC_SEQ_CST);
	if (busy(key, arg))
		kw_block(word);
	__atomic_fetch_sub(sleepers, 1, __ATOMIC_SEQ_CST);
	__atomic_store_n(mine, NULL, __ATOMIC_SEQ_CST);
	kw_kick_clear(word);
}

static void kw_kick(void __percpu *waiting, void *key)
{
	int cpu;

	/* Present, not online: a CPU coming up may wait before it is online. */
	for_each_present_cpu(cpu)
		if (__atomic_load_n(per_cpu_ptr((void * __percpu *)waiting, cpu),
				    __ATOMIC_SEQ_CST) == key)
			kw_irq_raise(cpu, BIT(KW_IPI_KICK));
}

static bool kw_ticket_busy(void *key, unsigned long ticket)
{
	arch_spinlock_t *lock = key;

	return (u16)__atomic_load_n(&lock->val.counter, __ATOMIC_SEQ_CST) != (u16)ticket;
}

void kw_ticket_wait(arch_spinlock_t *lock, u16 ticket)
{
	struct kw_spin s = { 0, 0 };

	while ((u16)atomic_read(&lock->val) != ticket)
		if (kw_spun_out(&s))
			kw_block_on(&kw_lock_waiting, &kw_lock_sleepers, lock,
				    kw_ticket_busy, ticket);
	/* As asm-generic's: RCsc acquire. */
	smp_mb();
}
EXPORT_SYMBOL(kw_ticket_wait);

void kw_ticket_kick(arch_spinlock_t *lock)
{
	kw_kick(&kw_lock_waiting, lock);
}
EXPORT_SYMBOL(kw_ticket_kick);

static bool kw_steal_busy(void *key, unsigned long arg)
{
	arch_spinlock_t *lock = key;
	u32 val = __atomic_load_n(&lock->val.counter, __ATOMIC_SEQ_CST);

	return (val >> 16) != (val & 0xffff);
}

/*
 * arch_spin_lock() with kw_spin_unfair=1: until the lock is free with no
 * ticket outstanding, then take it. Only an unlock makes it so, and every
 * unlock with sleepers kicks all of them, so the ticket protocol holds.
 * Once the parameter is 0, take a ticket: with fair waiters arriving all
 * the time the lock may never be free without one.
 */
void kw_steal_wait(arch_spinlock_t *lock)
{
	struct kw_spin s = { 0, 0 };

	do {
		if (kw_spun_out(&s))
			kw_block_on(&kw_lock_waiting, &kw_lock_sleepers, lock,
				    kw_steal_busy, 0);
		if (arch_spin_trylock(lock))
			return;
	} while (READ_ONCE(kw_spin_unfair));
	kw_ticket_lock(lock);
}
EXPORT_SYMBOL(kw_steal_wait);

static bool kw_csd_busy(void *key, unsigned long arg)
{
	return __atomic_load_n((unsigned int *)key, __ATOMIC_SEQ_CST) & CSD_FLAG_LOCK;
}

/* Until CSD_FLAG_LOCK is clear; the caller acquires afterwards. */
void kw_csd_lock_wait(unsigned int *flags)
{
	struct kw_spin s = { 0, 0 };

	while (READ_ONCE(*flags) & CSD_FLAG_LOCK)
		if (kw_spun_out(&s))
			kw_block_on(&kw_csd_waiting, &kw_csd_sleepers, flags, kw_csd_busy, 0);
}

void kw_csd_kick(unsigned int *flags)
{
	kw_kick(&kw_csd_waiting, flags);
}

/* One step of smp_cond_load_relaxed() (asm/barrier.h): no kick, an interrupt or the timeout ends a block. */
void kw_spin_step(struct kw_spin *s)
{
	u32 *word;

	if (!kw_spun_out(s))
		return;
	word = kw_word();
	kw_kick_clear(word);
	kw_block(word);
}
EXPORT_SYMBOL(kw_spin_step);
