/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Interrupts. There is no asynchronous delivery: pending "interrupts" (the
 * clockevent expiring, host events such as console input) are polled when
 * user mode traps back into the kernel, in the idle loop and in
 * cond_resched(). On SMP each CPU has a word of pending bits (CPU 0's is
 * wasm_host_irqs, which also gets the host's device bits), IPIs among them,
 * and a CPU also polls it when interrupts are enabled and in cpu_relax()
 * (but not its timer: wait.c, kw_spin_timer()).
 */

#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irq-entry-common.h>
#include <linux/hardirq.h>
#include <linux/interrupt.h>
#include <linux/sched.h>
#include <linux/atomic.h>
#include <linux/export.h>
#include <asm/irq.h>
#include <asm/irq_regs.h>
#include <asm/kwprof.h>
#include <asm/park.h>
#include <asm/progs.h>
#include <asm/smp.h>
#include <asm/time.h>
#include <asm/tlbflush.h>
#include <asm/wasm.h>

/*
 * Written by the host (any time the kernel is suspended; on SMP with an
 * atomic OR, since other CPUs set IPI bits in it too).
 *
 * Each CPU's word has 128 bytes to itself (KW_IRQ_WORD_ALIGN): compiled
 * user code polls its word with an atomic load, which JavaScriptCore runs
 * as a read-modify-write, so CPUs whose words share a cache line (128
 * bytes on Apple's cores) would take it from each other at every block.
 */
#define KW_IRQ_WORD_ALIGN	128
u32 wasm_host_irqs __aligned(KW_IRQ_WORD_ALIGN) __section(".data..kw_irq0");
static u8 kw_irq0_pad[KW_IRQ_WORD_ALIGN - sizeof(u32)] __used __section(".data..kw_irq0");

#ifdef CONFIG_SMP
/* The other CPUs' words (index 0 is unused: CPU 0's is wasm_host_irqs). */
static struct {
	u32 pending;
} __aligned(KW_IRQ_WORD_ALIGN) kw_irq_words[NR_CPUS];

u32 *kw_irq_word_of(int cpu)
{
	return cpu ? &kw_irq_words[cpu].pending : &wasm_host_irqs;
}

void kw_irq_raise(int cpu, u32 bits)
{
	u32 *word = kw_irq_word_of(cpu);

	atomic_or(bits, (atomic_t *)word);
	/* Ends an idle wait: memory.atomic.wait32 there, Atomics.waitAsync on CPU 0. */
	__builtin_wasm_memory_atomic_notify((int *)word, ~0U);
	/* A WebAssembly program looks at a word of its own. */
	kw_prog_kick(cpu);
}

/*
 * A restored snapshot, on CPU 0 before the others start again: what their
 * words held (a kick at most: a CPU held at the snapshot point takes no
 * other IPI) belonged to the old session. The host clears CPU 0's.
 */
void kw_irq_words_reset(void)
{
	int cpu;

	for (cpu = 1; cpu < NR_CPUS; cpu++)
		WRITE_ONCE(kw_irq_words[cpu].pending, 0);
}

static u32 *kw_this_irq_word(void)
{
	u32 *word;

	__asm__ volatile("global.get kw_irq_word\n\t"
			 "local.set %0" : "=r"(word));
	return word;
}
#endif

static void wasm_irq_noop(struct irq_data *data)
{
}

/*
 * A host interrupt taken before its driver had a handler (a snapshot the
 * host asked for while the kernel boots) is only marked pending in its
 * irq_desc; request_irq() and enable_irq() then call this to raise it
 * again, on CPU 0 where the host's bits are taken, so it is not lost.
 */
static int wasm_irq_retrigger(struct irq_data *data)
{
#ifdef CONFIG_SMP
	kw_irq_raise(0, BIT(data->irq));
#else
	WRITE_ONCE(wasm_host_irqs, READ_ONCE(wasm_host_irqs) | BIT(data->irq));
#endif
	return 1;
}

static struct irq_chip wasm_irq_chip = {
	.name		= "wasm",
	.irq_mask	= wasm_irq_noop,
	.irq_unmask	= wasm_irq_noop,
	.irq_retrigger	= wasm_irq_retrigger,
	.flags		= IRQCHIP_SKIP_SET_WAKE,
};

void __init init_IRQ(void)
{
	int irq;

	for (irq = 0; irq < NR_IRQS; ++irq)
		irq_set_chip_and_handler(irq, &wasm_irq_chip, handle_simple_irq);
#ifdef CONFIG_SMP
	/* Each CPU has its own clockevent (time.c). */
	irq_set_percpu_devid(WASM_IRQ_TIMER);
	irq_set_chip_and_handler(WASM_IRQ_TIMER, &wasm_irq_chip,
				 handle_percpu_devid_irq);
#endif
}

long long wasm_timer_timeout(void)
{
	long long expiry = READ_ONCE(wasm_timer_expiry);
	long long now;

	if (expiry < 0)
		return -1;
	now = wasm_cpu_clock_get_monotonic();
	return now >= expiry ? 0 : expiry - now;
}

static u32 wasm_pending_irqs(void)
{
#ifdef CONFIG_SMP
	u32 *word = kw_this_irq_word();
	u32 pending = READ_ONCE(*word);

	if (pending)
		pending = xchg(word, 0);
#else
	u32 pending = READ_ONCE(wasm_host_irqs);

	if (pending)
		WRITE_ONCE(wasm_host_irqs, 0);
#endif
	if (wasm_timer_timeout() == 0) {
		WRITE_ONCE(wasm_timer_expiry, -1);
		pending |= 1U << WASM_IRQ_TIMER;
	}
	return pending;
}

/* Caller did irqentry_enter*(): we are "in the interrupt" with irqs off. */
/* True if anything was pending. */
bool wasm_poll_irqs(struct pt_regs *regs)
{
	struct pt_regs *old_regs;
	u32 pending = wasm_pending_irqs();
	int irq;

	if (!pending)
		return false;

	irq_enter_rcu();
	old_regs = set_irq_regs(regs);
#ifdef CONFIG_SMP
	if (pending & KW_IPI_MASK)
		kw_handle_ipis(pending & KW_IPI_MASK);
	pending &= ~KW_IPI_MASK;
#endif
	if (pending & BIT(WASM_IRQ_PROFILE)) {
		kw_prof_tick(regs);
		pending &= ~BIT(WASM_IRQ_PROFILE);
	}
	for (irq = 0; pending; irq++, pending >>= 1)
		if (pending & 1)
			generic_handle_irq(irq);
	set_irq_regs(old_regs);
	irq_exit_rcu();
	return true;
}

/* Let the host event loop breathe at least this often while the guest is busy. */
#define KW_YIELD_NS		(20 * NSEC_PER_MSEC)

#ifdef CONFIG_SMP
static DEFINE_PER_CPU(u64, kw_last_yield_ns_pcpu);
#define kw_last_yield_ns (*this_cpu_ptr(&kw_last_yield_ns_pcpu))
#else
static u64 kw_last_yield_ns;
#endif

bool kw_yield_due(u64 now)
{
	return now - kw_last_yield_ns >= KW_YIELD_NS;
}

u64 kw_yield_now(void)
{
	u64 now;

	kw_yield_to_host();
	/* It may have taken milliseconds. */
	__this_cpu_or(kw_slice_recut, KW_RECUT_GAP);
	now = wasm_cpu_clock_get_monotonic();
	kw_last_yield_ns = now;
	return now;
}

/* Calls of cond_resched() per poll: reading the clock is a host call. */
#define KW_RESCHED_POLL		128

static DEFINE_PER_CPU(unsigned int, kw_resched_calls);

static bool kw_irq_due_at(u64 now)
{
	long long expiry;

#ifdef CONFIG_SMP
	if (kw_irq_pending())
		return true;
#else
	if (READ_ONCE(wasm_host_irqs))
		return true;
#endif
	expiry = READ_ONCE(wasm_timer_expiry);
	return expiry >= 0 && (long long)now >= expiry;
}

/* Out of line, so that a call that does not poll does not clear a pt_regs. */
static noinline void kw_resched_take_irqs(void)
{
	struct pt_regs regs = { .kernel = 1, .irqflags = ARCH_IRQ_ENABLED,
				.cause = PT_CAUSE_NONE };
	irqentry_state_t state;

	/* The handlers expect interrupts off. */
	raw_local_irq_disable();
	state = irqentry_enter(&regs);
	wasm_poll_irqs(&regs);
	irqentry_exit(&regs, state);
	raw_local_irq_enable();
}

/*
 * __cond_resched(), before it looks at need_resched: take what is pending,
 * as an interrupt arriving here, and yield to the host at most every
 * KW_YIELD_NS (on UP and on CPU 0 of SMP). A loop that stays in the kernel
 * would otherwise never see the tick that sets need_resched, so that its
 * cond_resched() never let another task run; and without shared memory
 * (worker mode with messages), console input, vsock and block completions
 * reach the guest only when the kernel yields. Direct reclaim is such a
 * loop: once the OOM killer has a victim, the allocator retries until the
 * victim has exited, and a GFP_NOFS stall retries until another task's
 * GFP_KERNEL allocation triggers the OOM killer.
 */
void kw_cond_resched_poll(void)
{
	u64 now;
	bool yield;

	if (likely(raw_cpu_inc_return(kw_resched_calls) % KW_RESCHED_POLL) ||
	    irqs_disabled() || in_interrupt())
		return;

	now = wasm_cpu_clock_get_monotonic();
	yield = kw_yield_due(now);
#ifdef CONFIG_SMP
	if (kw_irq_due_at(now))
		kw_resched_take_irqs();
	if (yield && smp_processor_id() == 0) {
		now = kw_yield_now();
		if (kw_irq_due_at(now))
			kw_resched_take_irqs();
	}
#else
	if (yield)
		now = kw_yield_now();
	if (kw_irq_due_at(now))
		kw_resched_take_irqs();
#endif
}

/*
 * CPU 0 has nothing to run: sleep in the host until @timeout (ns, -1: none)
 * or a host event. Once init runs, the first long enough idle brings up
 * the other CPUs instead (kw_smp_idle()).
 */
static void kw_idle(long long timeout)
{
	if (kw_smp_idle(timeout))
		return;
	wasm_idle(timeout);
}

/* Called with interrupts disabled; the generic idle loop re-enables them. */
void arch_cpu_idle(void)
{
	struct pt_regs regs = { .kernel = 1, .irqflags = ARCH_IRQ_ENABLED,
				.cause = PT_CAUSE_NONE };
	irqentry_state_t state;
	long long timeout = wasm_timer_timeout();

	/*
	 * Every other task is parked (park.c). Nothing is runnable, and with
	 * interrupts off nothing can become so: this is the consistent point.
	 * SMP: once CPU 0 holds every other CPU here (park.c, the rendezvous).
	 */
	if (unlikely(READ_ONCE(kw_park_final))) {
		/* A park cycle; the tick may stay programmed across it. */
		__this_cpu_or(kw_slice_recut, KW_RECUT_GAP);
#ifdef CONFIG_SMP
		if (kw_park_rendezvous())
			return;
		/* Held for a while, perhaps: the timer may be due by now. */
		timeout = wasm_timer_timeout();
		if (timeout < 0 || timeout > KW_PARK_POLL_NS)
			timeout = KW_PARK_POLL_NS;
#else
		state = irqentry_enter(&regs);
		kw_park_idle();
		irqentry_exit(&regs, state);
		return;
#endif
	}

#ifdef CONFIG_SMP
	/* Stacks of tasks that moved away: dropped before this CPU sleeps. */
	kw_stack_drain();
	if (!kw_irq_pending() && timeout != 0) {
		__this_cpu_or(kw_slice_recut, KW_RECUT_GAP);
		if (kw_prog_mail_due(smp_processor_id()))
			kw_yield_to_host();	/* to its event loop, which takes it */
		else if (smp_processor_id() == 0)
			kw_idle(timeout);	/* the host's devices may wake it too */
		else
			/* Until an IPI (kw_irq_raise()) or the timer; no JSPI needed. */
			__builtin_wasm_memory_atomic_wait32((int *)kw_this_irq_word(),
							    0, timeout);
	}
#else
	if (!READ_ONCE(wasm_host_irqs) && timeout != 0) {
		__this_cpu_or(kw_slice_recut, KW_RECUT_GAP);
		kw_idle(timeout);
	}
#endif

	state = irqentry_enter(&regs);
	wasm_poll_irqs(&regs);
	irqentry_exit(&regs, state);
}

#ifdef CONFIG_SMP
/*
 * arch_local_irq_restore() is enabling interrupts and something is pending:
 * take it first, as an interrupt arriving right after the enable, with
 * interrupts still off while the handlers run.
 */
void kw_irq_enable_pending(void)
{
	struct pt_regs regs = { .kernel = 1, .irqflags = ARCH_IRQ_ENABLED,
				.cause = PT_CAUSE_NONE };
	irqentry_state_t state;

	do {
		state = irqentry_enter(&regs);
		wasm_poll_irqs(&regs);
		irqentry_exit(&regs, state);
	} while (kw_irq_pending());
	kw_irq_flags_set(ARCH_IRQ_ENABLED);
}

void kw_cpu_relax(void)
{
	unsigned int pending = kw_irq_pending();

	if (likely(!pending))
		return;
	if (arch_local_save_flags() == ARCH_IRQ_ENABLED) {
		kw_irq_flags_set(ARCH_IRQ_DISABLED);
		kw_irq_enable_pending();
	} else if (pending & BIT(KW_IPI_STOP)) {
		/*
		 * A panic elsewhere, or the session ended on another CPU (its
		 * host raises this on CPU 0): the CPU this one spins for may
		 * never answer. Stop, so that CPU 0's host can take the exit.
		 */
		kw_handle_ipis(BIT(KW_IPI_STOP));
	}
}
EXPORT_SYMBOL(kw_cpu_relax);
#endif
