/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * User mode: the "return to user" path of every user task is a loop around
 * kw_run(), which executes arm64 user code until it traps back into the
 * kernel (syscall, page fault, illegal instruction, budget/interrupt).
 * A WebAssembly program (prog.c) calls the kernel itself instead.
 */

#include <linux/entry-common.h>
#include <linux/irq-entry-common.h>
#include <linux/kw_park.h>
#include <linux/math64.h>
#include <linux/nospec.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/signal.h>
#include <linux/syscalls.h>
#include <asm/entry.h>
#include <asm/irq.h>
#include <asm/kw_emu.h>
#include <asm/kwcpu.h>
#include <asm/kwprof.h>
#include <asm/park.h>
#include <asm/progs.h>
#include <asm/syscall.h>
#include <asm/time.h>
#include <asm/tlbflush.h>
#include <asm/wasm.h>

/*
 * Instructions per slice; timers, host IRQs and the host yield are checked
 * between slices. The slice belongs to the CPU, not to one kw_run() call:
 * it runs on across kernel entries and task switches, and each syscall or
 * page fault is charged KW_ENTRY_COST instructions. Otherwise a loop that
 * keeps entering the kernel never ends a slice, so the timer never fires,
 * nothing is preempted and the host never runs: apt polls dpkg's status
 * pipe with pselect() after EOF until dpkg exits, and dpkg never ran again.
 */
#define KW_SLICE	200000ULL
#define KW_ENTRY_COST	1000ULL

/*
 * The CPU's timer is only checked between slices, so a slice is cut to end
 * about when the timer expires: from the time left and the rate at which
 * this CPU used its budget lately (user instructions, and KW_ENTRY_COST for
 * each syscall and fault). The rate is the highest one measured, lowered by
 * 1/16 at each measurement, so that one slice with a sleep in it hardly
 * lowers it. When it is too high the slice ends late (at most as late as an
 * uncut one), when it is too low the slice ends early and the rest of the
 * wait gets a slice of its own. On a coarse clock (100 us in a page that is
 * not cross-origin isolated) a slice cut to a timer less than one step away
 * is cut the same way again at each refill until the clock steps.
 */
#define KW_SLICE_MIN	2000ULL
/* Slices are added up until they last this long, then measure the rate. */
#define KW_SLICE_RATED_NS	(20 * NSEC_PER_USEC)
/*
 * The lowest rate assumed, a budget of about 50 million a second, so that
 * a rate measured in a slow phase does not cut the slices of faster code
 * after it far too short, each at the cost of a clock read. Code slower
 * than that ends its slices late.
 */
#define KW_RATE_MIN	50

struct kw_slice {
	u64 start_ns;
	u64 start_budget;
	/* start_* belong to the running slice. */
	bool measuring;
	/* Slices measured so far, not yet KW_SLICE_RATED_NS long together. */
	u64 sum_ns;
	u64 sum_used;
	/* Budget used per 1024 ns. */
	u32 rate;
};
static DEFINE_PER_CPU(struct kw_slice, kw_slice) = { .rate = 400 };

DEFINE_PER_CPU(u8, kw_slice_recut);

/* The slice, or the part of it since the last cut, ended at @now: what it says about the rate. */
static void kw_slice_rate(struct kw_cpu *cpu, u64 now)
{
	struct kw_slice *slice = this_cpu_ptr(&kw_slice);
	u64 used = slice->start_budget - min(slice->start_budget, cpu->budget);
	u64 rate;

	if (!slice->measuring)
		return;
	slice->measuring = false;
	/* A clock that went back has nothing to count; equal readings (a coarse clock) do. */
	if ((s64)(now - slice->start_ns) < 0) {
		slice->sum_ns = 0;
		slice->sum_used = 0;
		return;
	}
	slice->sum_ns += now - slice->start_ns;
	slice->sum_used += used;
	if (slice->sum_ns < KW_SLICE_RATED_NS)
		return;
	slice->rate = max_t(u32, slice->rate - slice->rate / 16, KW_RATE_MIN);
	rate = div64_u64(slice->sum_used << 10, slice->sum_ns);
	if (rate > slice->rate)
		slice->rate = min_t(u64, rate, 1U << 20);
	slice->sum_ns = 0;
	slice->sum_used = 0;
}

/*
 * Lower cpu->budget to what fits before the timer expires, but not below
 * KW_SLICE_MIN unless less is left. Cut anew after the timer was set, the
 * slice keeps the work it did so far for the rate; after an idle wait, a
 * wait for another CPU or a host yield, neither it nor the slices summed so
 * far count. A recut never lengthens a slice: after the timer moved later
 * the slice ends early once, and the refill cuts afresh. @now: a clock
 * reading still current, or 0 to read the clock (also after any recut).
 */
static void kw_slice_cut(struct kw_cpu *cpu, u64 now)
{
	struct kw_slice *slice = this_cpu_ptr(&kw_slice);
	long long expiry = READ_ONCE(wasm_timer_expiry);
	u8 recut = __this_cpu_read(kw_slice_recut);

	__this_cpu_write(kw_slice_recut, 0);
	if (recut & KW_RECUT_GAP) {
		slice->measuring = false;
		slice->sum_ns = 0;
		slice->sum_used = 0;
	}
	/* No timer, or nothing left to cut (the refill cuts). */
	if (expiry < 0 || !cpu->budget)
		return;
	if (!now || recut)
		now = wasm_cpu_clock_get_monotonic();
	kw_slice_rate(cpu, now);
	if ((long long)now >= expiry)
		cpu->budget = min(cpu->budget, KW_SLICE_MIN);
	/* Not cut for a timer this far away, which also bounds the product. */
	else if ((u64)expiry - now < 20 * NSEC_PER_MSEC)
		cpu->budget = min(cpu->budget, max((((u64)expiry - now) * slice->rate) >> 10,
						   KW_SLICE_MIN));
	slice->start_ns = now;
	slice->start_budget = cpu->budget;
	slice->measuring = true;
}

int show_unhandled_signals = 1;

asmlinkage long sys_ni_syscall(void);

asmlinkage long __wasm_sys_ni_syscall(const struct pt_regs *__unused)
{
	return sys_ni_syscall();
}

/* The system call in regs, without what follows it on the way back to user mode. @prog: a WebAssembly program's. */
static __always_inline void do_syscall_enter(struct pt_regs *regs, bool prog)
{
	/* The low 32 bits, as arm64's el0_svc_common() takes an int. */
	long nr = (int)regs->user.x[8];

	regs->orig_x0 = regs->user.x[0];
	regs->syscallno = nr;
	regs->cause = PT_CAUSE_SYSCALL;

	/*
	 * As arm64's el0_svc_common(): x0 keeps the first argument for a
	 * tracer's entry stop, and only a user's syscall(-1) presets -ENOSYS,
	 * since a tracer skips a syscall by setting its number to -1 and x0
	 * to the result.
	 */
	if (nr == NO_SYSCALL)
		regs->user.x[0] = -ENOSYS;

	/* False: skip the call and keep x0 (a tracer or seccomp may have set it). */
	if (syscall_enter_from_user_mode_randomize_stack(regs, &nr) &&
	    nr != NO_SYSCALL && !(prog && kw_prog_syscall_differs(regs, nr))) {
		if (nr >= 0 && nr < NR_syscalls) {
			nr = array_index_nospec(nr, NR_syscalls);
			regs->user.x[0] = ((syscall_t)sys_call_table[nr])(regs);
		} else {
			regs->user.x[0] = -ENOSYS;
		}
	}
}

static void do_syscall(struct pt_regs *regs)
{
	do_syscall_enter(regs, false);
	syscall_exit_to_user_mode(regs);
}

static void do_user_trap(struct pt_regs *regs, int signo, int code,
			 unsigned long addr)
{
	irqentry_enter_from_user_mode(regs);
	local_irq_enable();
	if (show_unhandled_signals && unhandled_signal(current, signo))
		pr_info_ratelimited("%s[%d]: unhandled trap sig=%d pc=%llx addr=%lx insn=%llx\n",
				    current->comm, task_pid_nr(current), signo,
				    regs->user.pc, addr,
				    (unsigned long long)wasm_kw_cpu->ev.insn);
	force_sig_fault(signo, code, (void __user *)addr);
	local_irq_disable();
	irqentry_exit_to_user_mode(regs);
}

static void do_user_fault(struct pt_regs *regs, unsigned long addr,
			  unsigned int access)
{
	regs->badaddr = addr;
	irqentry_enter_from_user_mode(regs);
	local_irq_enable();
	do_user_page_fault(regs, addr, access);
	local_irq_disable();
	irqentry_exit_to_user_mode(regs);
}

/*
 * Returns its clock reading if it took no interrupt, else 0. @work: with all
 * that there is to do on the way back to user mode; else no more of it than a
 * reschedule.
 */
static u64 do_user_interrupt(struct pt_regs *regs, bool work)
{
	u64 now = wasm_cpu_clock_get_monotonic();
	bool yield = kw_yield_due(now);
	bool took;

	/* Before another task can run on this CPU's slice. */
	kw_slice_rate(wasm_kw_cpu, now);

	/*
	 * SMP: every CPU yields to its own host. CPU 0's serves the devices;
	 * the others' event loops run the engine's housekeeping, without
	 * which modules the JIT freed are never collected (finalizers and
	 * the collector's last pass run as tasks there). That can take
	 * milliseconds, so on SMP it comes after the pending interrupts are
	 * taken (an IPI's sender may be waiting), and TLB flushes sent during
	 * it do not wait for it (tlb.c).
	 */
	if (yield && !IS_ENABLED(CONFIG_SMP))
		kw_yield_now();

	irqentry_enter_from_user_mode(regs);
	took = wasm_poll_irqs(regs);
	/* A time sample of user code, which needs task context (prof.c). */
	kw_prof_user_tick();
	if (work) {
		irqentry_exit_to_user_mode(regs);
	} else {
		local_irq_enable();
		cond_resched();
		local_irq_disable();
		exit_to_user_mode();
	}

	if (IS_ENABLED(CONFIG_SMP) && (yield || kw_prog_mail_due(raw_smp_processor_id())))
		kw_yield_now();
	return took ? 0 : now;
}

/* A budget of 0 ends the next kw_run() at once (KW_EV_BUDGET). */
static void kw_charge_entry(struct kw_cpu *cpu)
{
	cpu->budget -= min(cpu->budget, KW_ENTRY_COST);
}

static void do_slice_end(struct pt_regs *regs, bool work)
{
	struct kw_cpu *cpu = wasm_kw_cpu;
	unsigned long switches = current->nvcsw + current->nivcsw;
	u64 now = do_user_interrupt(regs, work);

	/* Another task's slice may have run meanwhile: not measured across the refill. */
	this_cpu_ptr(&kw_slice)->measuring = false;
	cpu->budget = KW_SLICE;
	/*
	 * Its clock reading, unless it took an interrupt or this task was
	 * switched out meanwhile (kw_slice_cut() also reads anew after a
	 * recut was asked for).
	 */
	kw_slice_cut(cpu, current->nvcsw + current->nivcsw == switches ? now : 0);
}

/* The slice ended: interrupts, the host's turn, a reschedule, signals; then the next slice. */
void kw_slice_end(struct pt_regs *regs)
{
	do_slice_end(regs, true);
}

#ifdef CONFIG_BINFMT_WASM
/* The same without signals and whatever else would change regs, for a WebAssembly program that is where it cannot take that (kw_prog_yield()). */
void kw_slice_yield(struct pt_regs *regs)
{
	do_slice_end(regs, false);
}

/* What else such a program uses of all this: its system calls are charged to the slice too, */
void kw_syscall_enter(struct pt_regs *regs)
{
	kw_charge_entry(wasm_kw_cpu);
	do_syscall_enter(regs, true);
}

void kw_syscall(struct pt_regs *regs)
{
	kw_syscall_enter(regs);
	syscall_exit_to_user_mode(regs);
	regs->cause = PT_CAUSE_NONE;
}

static bool kw_irq_word_set(void)
{
#ifdef CONFIG_SMP
	return kw_irq_pending();
#else
	return READ_ONCE(wasm_host_irqs);
#endif
}

/* and end it, as kw_run() would at once. */
void kw_slice_check(struct pt_regs *regs)
{
	if (!wasm_kw_cpu->budget || kw_irq_word_set())
		kw_slice_end(regs);
}
#endif

void __noreturn user_mode_loop(struct pt_regs *regs)
{
	struct kw_cpu *cpu = wasm_kw_cpu;
	unsigned int ev;

	for (;;) {
		u64 prof_rest, step_rest = 0;
		bool prof, step;

		if (kw_prog(current->mm)) {
			kw_prog_run(regs);
			continue;
		}
		regs->cause = PT_CAUSE_NONE;

		/*
		 * The exit work is done: the task's whole state is in *regs, and
		 * it can park here (park.c) to resume on a fresh stack. A vfork
		 * child parks only once it has exec'd or exited: its parent waits
		 * for that in wait_for_vfork_done(), where it cannot park.
		 */
		if (kw_park_users_pending() && !READ_ONCE(current->vfork_done))
			kw_park_user();

		if (unlikely(__this_cpu_read(kw_slice_recut)))
			kw_slice_cut(cpu, 0);

		/*
		 * Each entry to user mode is an exception return, and on arm64
		 * ERET clears the local exclusive monitor (qemu-user does the
		 * same): an STXR after a syscall, a fault, an interrupt or a
		 * task switch fails, whatever the kernel ran meanwhile. This is
		 * the only call of kw_run() and nothing runs in between, so a
		 * task switch, signal delivery or sigreturn need not clear it.
		 */
		kw_clear_reservation(cpu);

		/*
		 * ptrace single-step: one instruction of the slice per kw_run().
		 * With the slice used up nothing runs, and the tick comes first.
		 */
		step = unlikely(test_thread_flag(TIF_SINGLESTEP)) && cpu->budget;
		if (unlikely(step)) {
			step_rest = cpu->budget - 1;
			cpu->budget = 1;
		}

		/* Guest PC sampling (prof.c): may lower the budget to its period's end. */
resume:
		prof = !step && kw_prof_active();
		prof_rest = unlikely(prof) ? kw_prof_enter(cpu) : 0;

		/*
		 * As after ERET, user mode runs with interrupts enabled. On SMP
		 * without taking what is pending here: kw_run() sees it at once
		 * (KW_EV_INTERRUPT), and do_user_interrupt() then takes it on
		 * the way to user mode, where a reschedule is honoured.
		 */
#ifdef CONFIG_SMP
		trace_hardirqs_on();
		kw_irq_flags_set(ARCH_IRQ_ENABLED);
#else
		local_irq_enable();
#endif
		ev = kw_run(cpu, &regs->user);
		local_irq_disable();
		if (unlikely(cpu->cache_ask))
			kw_cache_ask(cpu);

		/*
		 * A stop only for an instruction sample: user code goes on, as if
		 * it had not stopped (the exclusive monitor stays).
		 */
		if (unlikely(prof) && kw_prof_leave(cpu, regs, ev, prof_rest))
			goto resume;

		/*
		 * A step that retired its instruction (the budget of 1 used)
		 * traps with pc at the next one, as arm64's software step:
		 * SIGTRAP, TRAP_TRACE. kwemu may also see an interrupt then; it
		 * stays pending for the next kw_run(). A stepped SVC stops at
		 * the syscall's exit instead (SYSCALL_EXIT_TRAP); a fault or a
		 * trap retired nothing.
		 */
		if (unlikely(step)) {
			bool retired = !cpu->budget;

			cpu->budget += step_rest;
			if (retired && (ev == KW_EV_BUDGET || ev == KW_EV_INTERRUPT)) {
				do_user_trap(regs, SIGTRAP, TRAP_TRACE, regs->user.pc);
				continue;
			}
		}

		if (ev == KW_EV_SYSCALL || ev == KW_EV_FAULT)
			kw_charge_entry(cpu);

		switch (ev) {
		case KW_EV_SYSCALL:
			do_syscall(regs);
			break;
		case KW_EV_FAULT:
			do_user_fault(regs, cpu->ev.addr, cpu->ev.access);
			break;
		case KW_EV_ILLEGAL:
			do_user_trap(regs, SIGILL, ILL_ILLOPC, regs->user.pc);
			break;
		case KW_EV_BREAKPOINT:
			do_user_trap(regs, SIGTRAP, TRAP_BRKPT, regs->user.pc);
			break;
		case KW_EV_MISALIGNED:
			do_user_trap(regs, SIGBUS, BUS_ADRALN, cpu->ev.addr);
			break;
		case KW_EV_BUDGET:
		case KW_EV_INTERRUPT:
			kw_slice_end(regs);
			break;
		default:
			do_user_trap(regs, SIGILL, ILL_ILLTRP, regs->user.pc);
			break;
		}
	}
}
