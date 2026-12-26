/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/clocksource.h>
#include <linux/clockchips.h>
#include <linux/interrupt.h>
#include <linux/timekeeping.h>
#include <linux/sched_clock.h>

#include <asm/irq.h>
#include <asm/smp.h>
#include <asm/time.h>
#include <asm/wasm.h>

#ifdef CONFIG_SMP
DEFINE_PER_CPU(long long, kw_timer_expiry) = -1;
#else
long long wasm_timer_expiry = -1;
#endif

static u64 wasm_clocksource_read(struct clocksource *cs)
{
	return wasm_cpu_clock_get_monotonic();
}

static u64 notrace wasm_sched_clock_read(void)
{
	return wasm_cpu_clock_get_monotonic();
}

static struct clocksource wasm_clocksource = {
	.name	= "wasm_clock",
	.flags	= CLOCK_SOURCE_IS_CONTINUOUS,
	.rating	= 300,
	.read	= wasm_clocksource_read,
	.mask	= CLOCKSOURCE_MASK(64),
	.mult	= 1 << 22,		/* it counts nanoseconds */
	.shift	= 22,
};

/*
 * Timekeeping has it from its first moment on. With jiffies, the default, the
 * time stands still until the first tick: the wall clock was 60 ms late.
 */
struct clocksource * __init clocksource_default_clock(void)
{
	return &wasm_clocksource;
}

static int wasm_clockevent_set_next_event(unsigned long delta,
					  struct clock_event_device *dev)
{
	__this_cpu_or(kw_slice_recut, KW_RECUT_TIMER);
	WRITE_ONCE(wasm_timer_expiry,
		   (long long)wasm_cpu_clock_get_monotonic() + delta);
	return 0;
}

static int wasm_clockevent_shutdown(struct clock_event_device *dev)
{
	WRITE_ONCE(wasm_timer_expiry, -1);
	return 0;
}

#define WASM_CLOCKEVENT_INIT {						\
	.name			= "wasm_timer",				\
	.features		= CLOCK_EVT_FEAT_ONESHOT,		\
	.rating			= 300,					\
	.set_next_event		= wasm_clockevent_set_next_event,	\
	.set_state_shutdown	= wasm_clockevent_shutdown,		\
	.set_state_oneshot_stopped = wasm_clockevent_shutdown,		\
}

static irqreturn_t wasm_timer_interrupt(int irq, void *dev_id)
{
	struct clock_event_device *ce = dev_id;

	ce->event_handler(ce);
	kw_smp_tick();
	return IRQ_HANDLED;
}

void read_persistent_clock64(struct timespec64 *ts)
{
	u64 ns = wasm_clock_get_realtime();

	ts->tv_sec = div_u64(ns, NSEC_PER_SEC);
	ts->tv_nsec = ns - ts->tv_sec * NSEC_PER_SEC;
}

#ifdef CONFIG_SMP
/*
 * One clockevent per CPU, each with its own expiry, checked by that CPU
 * against the host clock (wasm_timer_timeout(), irq.c); IRQ 0 is a per-CPU
 * interrupt.
 */
static DEFINE_PER_CPU(struct clock_event_device, wasm_clockevent) = WASM_CLOCKEVENT_INIT;

/* On the CPU itself: the boot CPU from time_init(), the others from smp.c. */
void kw_timer_start_cpu(void)
{
	struct clock_event_device *ce = this_cpu_ptr(&wasm_clockevent);

	ce->cpumask = cpumask_of(smp_processor_id());
	ce->irq = WASM_IRQ_TIMER;
	clockevents_config_and_register(ce, NSEC_PER_SEC, 1000, ULONG_MAX);
	enable_percpu_irq(WASM_IRQ_TIMER, IRQ_TYPE_NONE);
}

void __init time_init(void)
{
	sched_clock_register(wasm_sched_clock_read, 64, NSEC_PER_SEC);
	if (__clocksource_register(&wasm_clocksource))
		panic("wasm: cannot register clocksource");

	if (request_percpu_irq(WASM_IRQ_TIMER, wasm_timer_interrupt,
			       "wasm-timer", &wasm_clockevent))
		panic("wasm: cannot request timer irq");
	kw_timer_start_cpu();
}
#else
static struct clock_event_device wasm_clockevent = WASM_CLOCKEVENT_INIT;

void __init time_init(void)
{
	sched_clock_register(wasm_sched_clock_read, 64, NSEC_PER_SEC);
	if (__clocksource_register(&wasm_clocksource))
		panic("wasm: cannot register clocksource");

	if (request_irq(WASM_IRQ_TIMER, wasm_timer_interrupt, IRQF_TIMER,
			"wasm-timer", &wasm_clockevent))
		panic("wasm: cannot request timer irq");

	wasm_clockevent.cpumask = cpumask_of(0);
	wasm_clockevent.irq = WASM_IRQ_TIMER;
	clockevents_config_and_register(&wasm_clockevent, NSEC_PER_SEC, 1000,
					ULONG_MAX);
}
#endif
