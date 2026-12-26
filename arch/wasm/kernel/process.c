/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Tasks and context switching.
 *
 * Every kernel task runs on its own Wasm stack. __switch_to() calls the host
 * (wasm_switch_to, a JSPI suspending import) which suspends the current stack
 * and resumes the next task's suspended stack, or starts a new one through
 * the ret_from_fork export. The kernel C stack (__stack_pointer) and
 * `current` are Wasm globals, saved/restored around the switch in entry.S.
 */

#include <linux/entry-common.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/sched/stat.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <asm/entry.h>
#include <asm/kw_emu.h>
#include <asm/kwcpu.h>
#include <asm/park.h>
#include <asm/progs.h>
#include <asm/wasm.h>

/* Parts of a WebAssembly program on the task's stack, and at rest (prog.c). */
static inline int kw_prog_depth(struct task_struct *p)
{
#ifdef CONFIG_BINFMT_WASM
	return p->thread.prog_depth;
#else
	return 0;
#endif
}

static inline int kw_prog_parts(struct task_struct *p)
{
#ifdef CONFIG_BINFMT_WASM
	return p->thread.prog_parts;
#else
	return 0;
#endif
}

#ifdef CONFIG_SMP
/*
 * Moving tasks between CPUs. A task's wasm stack lives in the host thread
 * of the CPU that started it (thread.stack_cpu), and only that thread can
 * resume it, so the task is held on that CPU (migrate_disable() from its
 * first run on) except where nothing on its stack is needed again:
 *
 * - a user task at the reschedule on its way to user mode
 *   (kw_exit_to_user_schedule(), called by exit_to_user_mode_loop() after
 *   a system call, a fault or an interrupt, the slice end among them): its
 *   state is all in pt_regs and task_struct (but for a WebAssembly program's
 *   while that is on this stack: it has to leave it first, kw_prog_move());
 * - a kthread at a restart point (arch_kthread_restart_point()).
 *
 * There sched_stay_release() lets it go until it runs again. Switched in on
 * its stack's CPU, it resumes that stack as usual and is held again.
 * Switched in on another CPU (the load balancer pulled it, an affinity
 * change sent it there), it starts on a fresh stack (__ret_from_fork()): a
 * user task finishes the switch and runs the exit to user mode again from
 * the top (kw_user_resume()), which finds whatever work the interrupted
 * pass had left in the TIF flags; a kthread calls its restart function.
 * The old stack never runs again: the CPU that holds it tells its host to
 * drop it at its next switch or idle (kw_stack_drain()), before it could
 * switch to that task again.
 *
 * An affinity change that excludes a held user task's CPU is recorded
 * without waiting (kernel/sched/core.c): arch_stay_move() sets TIF_KW_MOVE,
 * and the exit work (asm/entry-common.h) then releases the task, which the
 * stopper moves as soon as it is off the CPU.
 */
#define KW_STACK_DROPS	32

struct kw_stack_drops {
	raw_spinlock_t lock;
	unsigned int n;
	struct task_struct *task[KW_STACK_DROPS];
};

static DEFINE_PER_CPU(struct kw_stack_drops, kw_stack_drops) = {
	.lock = __RAW_SPIN_LOCK_UNLOCKED(kw_stack_drops.lock),
};

/* /proc/kwmove */
struct kw_move_stats {
	unsigned long released;		/* user tasks switched out where they may move */
	unsigned long resumed;		/* ... and switched in on their stack's CPU */
	unsigned long moved;		/* ... and started on another CPU */
	unsigned long restarted;	/* kthreads started again on another CPU */
	unsigned long dropped;		/* stacks this CPU's host was told to drop */
	unsigned long lost;		/* drops that found the list full */
	unsigned long hinted;		/* exits that found a better CPU named (exec, wakeup) */
	unsigned long followed;		/* ... and moved to an idle one (this CPU was busy) */
};

static DEFINE_PER_CPU(struct kw_move_stats, kw_move_stats);

/* @t started on a fresh stack here: @cpu's host must drop its old one. */
static void kw_stack_drop(int cpu, struct task_struct *t)
{
	struct kw_stack_drops *d = per_cpu_ptr(&kw_stack_drops, cpu);

	raw_spin_lock(&d->lock);
	if (d->n < KW_STACK_DROPS) {
		d->task[d->n] = t;
		WRITE_ONCE(d->n, d->n + 1);
	} else {
		/* The host keeps that stack until the task's next fresh start there. */
		this_cpu_inc(kw_move_stats.lost);
	}
	raw_spin_unlock(&d->lock);
}

/*
 * Tell this CPU's host to drop the stacks that started again elsewhere.
 * Called before every switch, so before this CPU could hold a newer stack
 * of one of those tasks (or of a new task at the same address).
 */
void kw_stack_drain(void)
{
	struct kw_stack_drops *d = this_cpu_ptr(&kw_stack_drops);
	unsigned long flags;
	unsigned int i;

	if (likely(!READ_ONCE(d->n)))
		return;
	raw_spin_lock_irqsave(&d->lock, flags);
	for (i = 0; i < d->n; i++)
		wasm_stack_drop(d->task[i]);
	this_cpu_add(kw_move_stats.dropped, d->n);
	WRITE_ONCE(d->n, 0);
	raw_spin_unlock_irqrestore(&d->lock, flags);
}

/*
 * A restored snapshot, on CPU 0 before the others start again: the stacks
 * a CPU held at the snapshot point had still to drop were the old hosts',
 * which are gone with all the others.
 */
void kw_stack_drops_reset(void)
{
	int cpu;

	for_each_possible_cpu(cpu)
		WRITE_ONCE(per_cpu_ptr(&kw_stack_drops, cpu)->n, 0);
}

static int kw_move_show(struct seq_file *m, void *v)
{
	struct kw_move_stats s = { };
	int cpu;

	for_each_possible_cpu(cpu) {
		struct kw_move_stats *c = per_cpu_ptr(&kw_move_stats, cpu);

		s.released += READ_ONCE(c->released);
		s.resumed += READ_ONCE(c->resumed);
		s.moved += READ_ONCE(c->moved);
		s.restarted += READ_ONCE(c->restarted);
		s.dropped += READ_ONCE(c->dropped);
		s.lost += READ_ONCE(c->lost);
		s.hinted += READ_ONCE(c->hinted);
		s.followed += READ_ONCE(c->followed);
	}
	seq_printf(m, "released %lu resumed %lu moved %lu restarted %lu dropped %lu lost %lu hinted %lu followed %lu\n",
		   s.released, s.resumed, s.moved, s.restarted, s.dropped, s.lost, s.hinted, s.followed);
	return 0;
}

static int __init kw_move_proc_init(void)
{
	proc_create_single("kwmove", 0444, NULL, kw_move_show);
	return 0;
}
fs_initcall(kw_move_proc_init);
#endif

struct task_struct *__sched
__switch_to(struct task_struct *prev, struct task_struct *next)
{
	int is_new = 0;

#ifdef CONFIG_SMP
	int cpu = smp_processor_id();

	kw_stack_drain();
	if (prev->thread.movable)
		this_cpu_inc(kw_move_stats.released);
	/* Atomic: other CPUs set flags of these tasks (need_resched). */
	if (test_ti_thread_flag(task_thread_info(next), TIF_NEVER_RUN)) {
		clear_ti_thread_flag(task_thread_info(next), TIF_NEVER_RUN);
		/*
		 * A parked task resumes where it is held, so its old stack is
		 * this host's, which drops it now; were it elsewhere, that
		 * CPU's host must learn it.
		 */
		if (unlikely(READ_ONCE(next->thread.park_state) == KW_PARK_RESUMING &&
			     next->thread.stack_cpu != cpu))
			kw_stack_drop(next->thread.stack_cpu, next);
		is_new = 1;
	} else if (unlikely(next->thread.stack_cpu != cpu)) {
		/* Moved while released: start it here, drop the old stack there. */
		WARN_ON_ONCE(!next->thread.movable && !next->thread.restart_fn);
		kw_stack_drop(next->thread.stack_cpu, next);
		if (next->thread.movable)
			this_cpu_inc(kw_move_stats.moved);
		else
			this_cpu_inc(kw_move_stats.restarted);
		is_new = 1;
	} else if (next->thread.movable) {
		this_cpu_inc(kw_move_stats.resumed);
	}
	if (is_new)
		next->thread.stack_cpu = cpu;
#else
	if (task_thread_info(next)->flags & _TIF_NEVER_RUN) {
		task_thread_info(next)->flags &= ~_TIF_NEVER_RUN;
		is_new = 1;
	}
#endif

	return wasm_arch_switch(prev, next, is_new,
				READ_ONCE(prev->__state) == TASK_DEAD);
}

#ifdef CONFIG_SMP
/*
 * A kthread is about to sleep with nothing on its stack that it needs
 * again (a new one waiting for its first wakeup, a park before its
 * function, an idle workqueue worker), and may be bound to another CPU
 * meanwhile: let it move until it runs again. Woken here, it returns from
 * schedule() as usual; woken on another CPU, __switch_to() starts it on a
 * fresh stack and __ret_from_fork() calls @fn.
 */
void arch_kthread_restart_point(int (*fn)(void *), void *arg)
{
	current->thread.restart_arg = arg;
	WRITE_ONCE(current->thread.restart_fn, fn);
	migrate_enable();
}

/* It woke without switching out: still on its stack, so it stays here. */
void arch_kthread_restart_cancel(void)
{
	migrate_disable();
	current->thread.restart_fn = NULL;
}

/*
 * Let current go (sched_stay_release(), to @dest if >= 0) and reschedule:
 * the task may move to another CPU while it is switched out here, and then
 * never returns from this schedule() (kw_user_resume()).
 */
static void kw_stay_schedule(int dest)
{
	struct task_struct *p = current;

	if (kw_prog_depth(p)) {
		/* A WebAssembly program's frames are on this stack. Before it waits here for its turn, is there a CPU with nothing to do? */
		dest = kw_prog_other_cpu(p);
		if (dest < 0 || wasm_prog_deep()) {
			schedule();
			return;
		}
		p->thread.move_to = dest + 1;
		p->thread.prog_move = 1;
		clear_tsk_need_resched(p);
		return;
	}
	if (!sched_stay_release(dest)) {
		schedule();
		return;
	}
	p->thread.movable = 1;
	schedule();
	/* Not switched out, or switched in again on this CPU: held again. */
	p->thread.movable = 0;
	migrate_disable();
}

/* exit_to_user_mode_loop()'s reschedule (asm/entry-common.h). */
void kw_exit_to_user_schedule(void)
{
	kw_stay_schedule(-1);
}

/*
 * @cpu if it is idle, else another idle CPU that @p may use, else @cpu if
 * it is about to go idle, else -1. A wakeup names the waker's CPU, and a
 * woken task may get here before the waker has gone to sleep there; with
 * two CPUs there is no other one to take.
 */
static int kw_move_idle_cpu(struct task_struct *p, int cpu)
{
	int dest;

	for_each_cpu_wrap(dest, &p->cpus_mask, cpu)
		if (cpu_active(dest) && idle_cpu(dest))
			return dest;
	if (cpumask_test_cpu(cpu, &p->cpus_mask) && cpu_active(cpu) &&
	    sched_stay_idle_soon(cpu))
		return cpu;
	return -1;
}

/*
 * TIF_KW_MOVE: an affinity change that excludes this CPU (arch_stay_move()),
 * or a better CPU named while the task was held (arch_stay_move_to()). That
 * one, or another if it is busy by now, is taken only if it is idle (or about
 * to be) and this CPU has other work: a move costs a fresh stack, and the
 * code the JIT compiled for the task here.
 */
void kw_exit_to_user_move(void)
{
	struct task_struct *p = current;
	int dest = p->thread.move_to - 1;

	if (kw_prog_depth(p)) {
		/*
		 * A WebAssembly program is on this stack. It leaves it for an
		 * affinity change; not because it was woken while this CPU was
		 * busy, for most that wake sleep again before that would pay.
		 */
		p->thread.move_to = 0;
		if (!cpumask_test_cpu(smp_processor_id(), &p->cpus_mask) && !wasm_prog_deep())
			p->thread.prog_move = 1;
		return;
	}
	p->thread.move_to = 0;
	if (p->thread.prog_move == 3) {
		/* execve() of a WebAssembly program: that CPU has all its instances (progs.c). */
		p->thread.prog_move = 0;
		if (dest >= 0 && cpumask_test_cpu(dest, &p->cpus_mask) && cpu_active(dest) && idle_cpu(dest)) {
			kw_stay_schedule(dest);
			return;
		}
	}
	if (dest >= 0) {
		this_cpu_inc(kw_move_stats.hinted);
		dest = single_task_running() ? -1 : kw_move_idle_cpu(p, dest);
		if (dest < 0) {
			/* Unless an affinity change also wants it elsewhere. */
			if (cpumask_test_cpu(smp_processor_id(), &p->cpus_mask))
				return;
		} else {
			this_cpu_inc(kw_move_stats.followed);
		}
	}
	kw_stay_schedule(dest);
}

#ifdef CONFIG_BINFMT_WASM
/*
 * A program that the kernel asked to leave its stack does so at the end of a
 * system call or a poll (prog.c): is it still worth it? It writes its frames
 * into its memory and builds them again on the other CPU, where it may need
 * new instances of its files.
 */
bool kw_prog_should_move(void)
{
	struct task_struct *p = current;
	int dest = p->thread.move_to ? kw_prog_other_cpu(p) : -1;

	p->thread.move_to = dest + 1;
	if (dest >= 0 || !cpumask_test_cpu(smp_processor_id(), &p->cpus_mask))
		return true;
	/* Then somebody may still wait for this CPU (kw_stay_schedule()). */
	set_tsk_need_resched(p);
	return false;
}

/* It is at rest: all of it is in its memory and in pt_regs, nothing on its stack. Interrupts are disabled before and after. */
void kw_prog_move(void)
{
	int dest = current->thread.move_to - 1;

	local_irq_enable();
	current->thread.move_to = 0;
	if (dest >= 0)
		kw_prog_count_move(dest);
	kw_stay_schedule(dest);
	local_irq_disable();
}
#endif

/*
 * The scheduler would have moved @p, held, to @cpu (sched_exec(), a wakeup
 * on a busy CPU while @cpu was idle): let a user task try on its way to
 * user mode (kw_exit_to_user_move()). Called with p->pi_lock held, for
 * current or a task being woken, so no kick.
 */
void arch_stay_move_to(struct task_struct *p, int cpu)
{
	if (p->flags & (PF_KTHREAD | PF_USER_WORKER))
		return;
	p->thread.move_to = cpu + 1;
	set_tsk_thread_flag(p, TIF_KW_MOVE);
}

/*
 * A user task switched out in kw_exit_to_user_schedule() starts on this
 * CPU on a fresh stack: finish that schedule() and run the exit to user
 * mode again from the top. What the old pass had still to do (a signal,
 * notify-resume work, another reschedule) is in the TIF flags, which only
 * the task itself clears; its system call's exit work (tracing, a ptrace
 * stop, audit) came before the reschedule and is not repeated; pt_regs
 * (cause, x0 for a restart) are as the old pass left them.
 */
static void __noreturn kw_user_resume(struct task_struct *prev)
{
	struct pt_regs *regs = current_pt_regs();

	sched_stay_switch_tail(prev);
	local_irq_disable();
	/* (A WebAssembly program at rest does all that when it is on its stack again.) */
	if (!kw_prog_parts(current))
		irqentry_exit_to_user_mode(regs);
	user_mode_loop(regs);
}

/*
 * An affinity change that excludes a held task's CPU (kernel/sched/core.c):
 * a user task moves on its way to user mode, a kthread only as
 * arch_kthread_move() moves itself. Others get EBUSY.
 */
bool arch_stay_may_move(struct task_struct *p)
{
	if (p->flags & PF_KTHREAD)
		return p == current && p->thread.restart_fn;
	return !(p->flags & PF_USER_WORKER);
}

void arch_stay_move(struct task_struct *p)
{
	if (p->flags & PF_KTHREAD)
		return;
	set_tsk_thread_flag(p, TIF_KW_MOVE);
	/* In user mode on another CPU: make it enter the kernel and leave again. */
	kick_process(p);
}

void arch_kthread_move(int cpu, int (*fn)(void *), void *arg)
{
	struct task_struct *p = current;

	if (WARN_ON_ONCE(!(p->flags & PF_KTHREAD) || p->thread.restart_fn))
		return;
	p->thread.restart_arg = arg;
	p->thread.restart_fn = fn;
	/*
	 * The affinity is recorded without waiting (arch_stay_may_move()),
	 * and sched_stay_release() has the stopper move this thread once it
	 * is off the CPU; switched in there, it starts on a fresh stack.
	 */
	if (!set_cpus_allowed_ptr(p, cpumask_of(cpu)) && sched_stay_release(-1)) {
		schedule();
		/* Picked again here: it did not move (cpu not active?). */
		migrate_disable();
	}
	p->thread.restart_fn = NULL;
}
#endif

/*
 * Called from ret_from_fork (entry.S) on the new task's fresh Wasm stack:
 * a task's first run, a task that moved to this CPU (SMP), or a parked
 * task resuming (park.c).
 */
asmlinkage void __ret_from_fork(struct task_struct *prev)
{
	struct pt_regs *regs = current_pt_regs();

#ifdef CONFIG_SMP
	/* A parked task is still held here from before it parked (park.c). */
	if (unlikely(READ_ONCE(current->thread.park_state) != KW_PARK_NONE))
		kw_park_resume(prev);
	/*
	 * From now on the task's wasm stack lives in this CPU's thread, which
	 * alone can resume it: hold it here (ARCH_TASKS_STAY_ON_CPU). Still
	 * in the switch, with the runqueue locked, so nothing moved it yet.
	 */
	migrate_disable();
	if (current->thread.restart_fn) {
		int (*fn)(void *) = current->thread.restart_fn;

		/* A kthread woken here from arch_kthread_restart_point(). */
		current->thread.restart_fn = NULL;
		schedule_tail(prev);
		kthread_exit(fn(current->thread.restart_arg));
	}
	if (current->thread.movable) {
		current->thread.movable = 0;
		kw_user_resume(prev);
	}
#else
	if (unlikely(READ_ONCE(current->thread.park_state) != KW_PARK_NONE))
		kw_park_resume(prev);
#endif

	schedule_tail(prev);

	if (current->thread.fn) {
		/* Kernel thread. Returns only after a successful kernel_execve(). */
		current->thread.fn(current->thread.fn_arg);
		current->thread.fn = NULL;
	}

#ifdef CONFIG_BINFMT_WASM
	/* fork's child in WebAssembly is at rest, and ends its system call when it is on its stack again (prog.c). */
	if (current->thread.prog_parts) {
		local_irq_disable();
		user_mode_loop(regs);
	}
#endif
	syscall_exit_to_user_mode(regs);
	user_mode_loop(regs);
}

void flush_thread(void)
{
#ifdef CONFIG_BINFMT_WASM
	current->thread.prog_parts = 0;
	current->thread.prog_depth = 0;
	current->thread.prog_fault = 0;
#endif
}

int copy_thread(struct task_struct *p, const struct kernel_clone_args *args)
{
	struct pt_regs *childregs = task_pt_regs(p);
	int err = 0;

	task_thread_info(p)->flags |= _TIF_NEVER_RUN;

	if (unlikely(args->fn)) {
		/* Kernel thread (or user worker). */
		memset(childregs, 0, sizeof(*childregs));
		p->thread.fn = args->fn;
		p->thread.fn_arg = args->fn_arg;
	} else {
		*childregs = *current_pt_regs();
		childregs->user.x[0] = 0; /* child returns 0 */
		if (args->stack)
			childregs->user.sp = args->stack;
		/* Otherwise the child keeps the parent's TPIDR_EL0, as on arm64. */
		if (args->flags & CLONE_SETTLS)
			childregs->user.tpidr_el0 = args->tls;
		p->thread.fn = NULL;
		p->thread.fn_arg = NULL;
		if (kw_prog(current->mm))
			err = kw_prog_clone(p, args);
	}
	childregs->kernel = 0;
	childregs->cause = PT_CAUSE_NONE;
#ifdef CONFIG_BINFMT_WASM
	p->thread.prog_depth = 0;
#endif
	p->thread.park_fn = NULL;
	p->thread.park_arg = NULL;
	p->thread.park_state = KW_PARK_NONE;
#ifdef CONFIG_SMP
	p->thread.restart_fn = NULL;
	p->thread.movable = 0;
	p->thread.move_to = 0;
	p->thread.prog_move = 0;
	clear_ti_thread_flag(task_thread_info(p), TIF_KW_MOVE);
	/*
	 * Not the parent's hold (fork copies migration_disabled and, for a
	 * migration-disabled parent, cpus_ptr): the child may start on any
	 * CPU its affinity allows, and is held where it first runs.
	 */
	p->migration_disabled = 0;
	p->cpus_ptr = &p->cpus_mask;
#endif

	return err;
}

/*
 * kwemu's data TLBs are direct-mapped and indexed by the virtual page number
 * modulo their 16384 entries, so pages 64 MiB apart share an entry. Without
 * randomisation the generic top-down layout puts mmap_base MIN_GAP (128 MiB)
 * below STACK_TOP for any stack limit under 127 MiB, so the top pages of the
 * stack would share entries with the first mappings below mmap_base (ld.so's
 * data and RELRO page with the stack guard, the static TLS block) and evict
 * them on every alternation. Lower mmap_base until the gap is an odd
 * multiple of 32 MiB, half the TLB's span: the top 32 MiB of the stack and
 * of the mmap area then never share an entry. The gap only grows, so the
 * stack keeps its room. With randomisation, or in the legacy bottom-up
 * layout, the generic choice stands. Keep KW_DTLB_SPAN at kwemu's data-TLB
 * entries times PAGE_SIZE (src/emu/kwemu.zig, dtlb_n).
 */
#define KW_DTLB_SPAN	SZ_64M

void arch_setup_new_exec(void)
{
	struct mm_struct *mm = current->mm;
	unsigned long gap;

	if ((current->flags & PF_RANDOMIZE) || !mm_flags_test(MMF_TOPDOWN, mm))
		return;
	gap = STACK_TOP - mm->mmap_base;
	mm->mmap_base -= (KW_DTLB_SPAN / 2 - gap) & (KW_DTLB_SPAN - 1);
}

/*
 * exec: every register zero (also TPIDR_EL0, FPCR and FPSR, as arm64's
 * flush_thread() leaves them), PSTATE EL0t with NZCV clear.
 */
void start_thread(struct pt_regs *regs, unsigned long pc, unsigned long sp)
{
	memset(&regs->user, 0, sizeof(regs->user));
	regs->user.pc = pc;
	regs->user.sp = sp;
	regs->kernel = 0;
}

void show_regs(struct pt_regs *regs)
{
	int i;

	show_regs_print_info(KERN_DEFAULT);
	pr_cont("pc : %016llx lr : %016llx sp : %016llx nzcv: %08x\n",
		regs->user.pc, regs->user.x[30], regs->user.sp,
		regs->user.nzcv);
	for (i = 0; i < 30; i += 3)
		pr_cont(" x%-2d %016llx x%-2d %016llx x%-2d %016llx\n",
			i, regs->user.x[i], i + 1, regs->user.x[i + 1],
			i + 2, regs->user.x[i + 2]);
}

void show_stack(struct task_struct *task, unsigned long *stack,
		const char *loglvl)
{
	char *stack_trace;

	if (task && task != current)
		return;

	stack_trace = kmalloc(WASM_STACKTRACE_MAX_SIZE, GFP_ATOMIC);
	if (stack_trace) {
		wasm_dump_stacktrace(stack_trace, WASM_STACKTRACE_MAX_SIZE);
		printk("%sCall trace (host):\n%s\n", loglvl, stack_trace);
	}
	kfree(stack_trace);
}
