// SPDX-License-Identifier: GPL-2.0-only
/*
 * Programs that are WebAssembly modules, beside arm64's ELF files. kwemu runs
 * those; these are run by the engine that runs this kernel, on their task's
 * own Wasm stack. binfmt_wasm.c has their files and their memory, this file is
 * their user mode:
 *
 *   user_mode_loop -> kw_prog_run -> shim -> the program's functions -> shim
 *     -> kw_prog_syscall -> the system call -> perhaps wasm_switch_to
 *
 * So the program's frames lie between the kernel's, and are suspended with
 * them when a call sleeps. No JavaScript may be among them (JSPI could not
 * suspend it): the host (js/core/prog.ts in unkernel) compiles and
 * instantiates, and all that is called afterwards is Wasm.
 *
 * Its memory is its own, not the kernel's, and there are no page tables for
 * it. It belongs to the process's mm, which only says whose it is
 * (mm->context.prog). The user copies reach it through the shim, a small
 * module of the host's for each process, the only one that has that memory and
 * this kernel's (asm/prog.h): so every system call works that copies, whatever
 * it is. What takes user pages by their page tables (get_user_pages():
 * O_DIRECT, vmsplice(), process_vm_readv(), MSG_ZEROCOPY, futexes shared
 * between processes) finds none at the program's addresses and fails with
 * EFAULT. What the mm does have pages for is the first stack, where exec put
 * the arguments and the environment: /proc goes on reading them there, and the
 * program gets a copy.
 *
 * Its registers. A program has two that the kernel must know, the C stack
 * pointer and the thread pointer: globals of the process, which all its tasks
 * share. The shim gives them with each call and sets them again at its end,
 * from kw_prog_registers. The rest of a program's state is on the engine's
 * stack, which nobody can read or copy. In pt_regs x0 to x8 are used as arm64
 * does. pc is 0 while the program is where it made its system call; else it is
 * the number of a function in the program's table that is to be entered (the
 * program's first one, a thread's, a signal's handler), or -4, "the same
 * system call once more" (signal.c).
 *
 * At rest. The kernel can answer a system call or a poll with KW_PROG_SAVE.
 * Then the program writes its frames into its own memory, below its C stack
 * pointer, and returns from all its functions: it is at rest, all of it is in
 * its memory and in pt_regs, as an arm64 program always is, and nothing is
 * left of it on the stack. Now its memory can be copied, or thrown away. What
 * can be done only then is done then: fork() and execve(). Afterwards the
 * program builds its stack again from the frames, here or in a copy, and asks
 * for the result with restart_syscall. (Compilers know nothing of this; the
 * linker prepares each file for it.)
 *
 * Parts. A signal's handler runs on top of what it interrupts, so a program
 * can be on the stack in several parts, with functions of the kernel between
 * them. If the handler has to rest, all below it have to: the innermost part
 * leaves first, and puts its frames highest. thread.prog_part[] says where
 * they are. They are built again in the opposite order: each part asks for its
 * result, and the kernel, instead of answering, builds the next one on top.
 *
 * Its time. Nothing can interrupt Wasm code from outside. So each loop of a
 * program looks at a word of its memory, which another thread of the host's
 * sets again and again, and calls kw_prog_poll() if it is set. Interrupts are
 * taken, and the program is preempted, there and after its system calls.
 *
 * That is the linker's work, and a program can also be one that it did not make,
 * or that clears that word. So the host changes the files that a user brings
 * (binfmt_wasm.c says which are the system's own): they pay for all that they do,
 * and when they have paid so much, and the clock says so, call kw_prog_yield().
 * They can be anywhere then. So others have their turn, and it can be killed; but
 * it cannot leave its stack there, nor can its signal handlers run: that waits
 * until it looks at the word, or makes a system call.
 *
 * Several CPUs (progs.c). Each has a thread of the host's, and that its own
 * instances, table and shim for a process, on the one memory; "the process"
 * above is then the process on one CPU. While a program is on its task's stack
 * the task stays on its CPU (thread.prog_depth); at rest it can go on on any.
 *
 * Its end. exit_group() finds the program at rest. A fatal signal runs
 * do_exit() on top of its frames, and the task's last switch lets the host drop
 * the stack. A trap in the program takes the stack with it: the host then calls
 * kw_prog_fault() on a fresh one, in the name of the same task.
 *
 * What it leaves. Its memory and its instances serve the next process that
 * begins with the same files, whoever's that is: to make them takes ten times
 * as long as all else in a fork. So nothing of the one may reach the other. The
 * memory is cleared. The function table is as those files have made it, if
 * nobody wrote to it since; and the system's files (kw_prog_installed()) have no
 * instruction that does. In a file that a user brings the host looks for one,
 * and for all else that would stay: where such code ran, only the memory is used
 * again.
 */

#include <linux/entry-common.h>
#include <linux/moduleparam.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <asm/entry.h>
#include <asm/progs.h>
#include <asm/syscall.h>
#include <asm/tlbflush.h>

/* What the shim does with other answers than a system call's result. */
#define KW_PROG_SAVE	LONG_MIN	/* the program is to leave its stack */
#define KW_PROG_THROW	(LONG_MIN + 1)	/* the exception goes on that left a handler */

/* The program's stack pointer and thread pointer, for the shim, which finds them by this name. */
#ifdef CONFIG_SMP
#define kw_prog_registers	kw_prog_cpus[raw_smp_processor_id()]
#else
struct {
	u64 sp, tp;
} kw_prog_registers;
#endif

/*
 * For tests: every so many-th system call or poll is answered with
 * KW_PROG_SAVE, though nothing needs it (/sys/module/prog/parameters/).
 */
static unsigned int save;
module_param(save, uint, 0644);
static unsigned int save_poll;
module_param(save_poll, uint, 0644);

/*
 * Host imports, Wasm: from module to module, with no JavaScript between. Enter
 * @prog on this stack: function number @pc of its table with these arguments,
 * or, if that is 0, the frames at @sp. Returns how the program gave the stack
 * back, and in the lower half an address:
 */
#define KW_PROG_RETURNED	0	/* that function returned; the stack pointer */
#define KW_PROG_LEFT		1	/* after KW_PROG_SAVE; the lowest frame */
#define KW_PROG_THREW		2	/* an exception left that function */
u64 wasm_prog_run(int prog, unsigned long pc, unsigned long sp, unsigned long tp, long a, long b, long c)
	__unkernel_import(wasm_prog_run);
/* The same on top of another part. (An exception that leaves wasm_prog_run() is the program's end, as a trap is.) */
u64 wasm_prog_call(int prog, unsigned long pc, unsigned long sp, unsigned long tp, long a, long b, long c)
	__unkernel_import(wasm_prog_call);
/*
 * Host import: makes ready what the frames at @sp need to be entered. 1: it is.
 * 2: too, but that is code of a user's that could change more than its memory.
 * 0: it cannot be. < 0: it needs the second module of file number -it, which has
 * not been sent, or is on its way.
 */
int wasm_prog_resume(int prog, unsigned long sp)
	__unkernel_import(wasm_prog_resume);

/* The program ends by @signo, with interrupts disabled as when user mode is left. */
static void __noreturn kw_prog_end(struct pt_regs *regs, int signo)
{
	irqentry_enter_from_user_mode(regs);
	local_irq_enable();
	do_group_exit(signo);
}

/* SMP: the process's instances on this CPU, if it has not all of them (progs.c). Interrupts are disabled before and after. */
static void kw_prog_instances(struct pt_regs *regs)
{
	int prog = kw_prog(current->mm), err;

	while (unlikely(kw_prog_behind(prog))) {
		char why[160];

		local_irq_enable();
		err = kw_prog_ready(prog);
		local_irq_disable();
		if (!err)
			continue;
		/* Its files are good (exec, or the program itself, looked at them before): there is no memory. */
		wasm_prog_why(why, sizeof(why));
		pr_info_ratelimited("%s[%d]: CPU %d: %s (%d)\n", current->comm, task_pid_nr(current), raw_smp_processor_id(), why, err);
		kw_prog_end(regs, SIGKILL);
	}
}

/* What the frames at @sp need. Interrupts are disabled before and after. */
static void kw_prog_frames(struct pt_regs *regs, unsigned long sp)
{
	int prog = kw_prog(current->mm), ready, err = 0;

	while ((ready = wasm_prog_resume(prog, sp)) < 0 && !err) {
		local_irq_enable();
		err = kw_prog_second(-ready, NULL);
		if (!err && wasm_prog_resume(prog, sp) < 0) {
			/* Another CPU has sent it; or a user has brought it, and the host has more to do. */
			kw_yield_to_host();
			cond_resched();
			if (fatal_signal_pending(current))
				err = -EINTR;
		}
		local_irq_disable();
	}
	if (ready != 1)
		kw_prog_spoil(prog);
	if (err && !fatal_signal_pending(current))
		pr_info_ratelimited("%s[%d]: a file cannot be read: %d\n", current->comm, task_pid_nr(current), err);
	if (!err && !ready) {
		char why[160];

		wasm_prog_why(why, sizeof(why));
		pr_info_ratelimited("%s[%d] cannot go on: %s\n", current->comm, task_pid_nr(current), why);
	}
	if (err || !ready)
		kw_prog_end(regs, SIGSEGV);
}

/*
 * To user mode with interrupts enabled. On SMP what is pending by now is not
 * taken here, but by the program's next poll, which the shim sees to: there a
 * reschedule is honoured, on the way back to user mode.
 */
static void kw_prog_irq_enable(void)
{
#ifdef CONFIG_SMP
	kw_irq_flags_set(ARCH_IRQ_ENABLED);
#else
	local_irq_enable();
#endif
}

/*
 * Enter the program: the function that pc says, or, if that is 0, its
 * outermost part at rest. Returns how it left. Interrupts are disabled before
 * and after.
 */
static int kw_prog_enter(struct pt_regs *regs, bool bottom)
{
	struct thread_struct *t = &current->thread;
	int prog = kw_prog(current->mm);
	unsigned long pc = regs->user.pc, sp = regs->user.sp;
	long a;
	u64 how;

	/* Handlers on top of handlers use up this stack too. */
	if (__builtin_frame_address(0) < task_stack_page(current) + THREAD_SIZE / 2)
		kw_prog_end(regs, SIGSEGV);
	kw_prog_instances(regs);
	if (!pc) {
		/* (Nothing is at rest: it trapped, and the handler has returned; or that pc came from a signal's frame that no signal wrote.) */
		if (!t->prog_parts)
			kw_prog_end(regs, t->prog_fault ?: SIGSEGV);
		sp = t->prog_part[t->prog_parts - 1];
		kw_prog_frames(regs, sp);
		/* (That may have slept.) */
		kw_prog_instances(regs);
	}
	/* The first function of a program or a thread gets its stack; x0 is 0 then, as on arm64, and never so for a handler. */
	a = regs->user.x[0] ?: sp;

	regs->user.pc = 0;
	t->prog_depth++;
	kw_prog_irq_enable();
	if (bottom)
		how = wasm_prog_run(prog, pc, sp, regs->user.tpidr_el0, a, regs->user.x[1], regs->user.x[2]);
	else
		how = wasm_prog_call(prog, pc, sp, regs->user.tpidr_el0, a, regs->user.x[1], regs->user.x[2]);
	local_irq_disable();
	t->prog_depth--;
	regs->user.sp = (u32)how;
	if (how >> 32 == KW_PROG_LEFT) {
		if (t->prog_parts == KW_PROG_PARTS)
			kw_prog_end(regs, SIGSEGV);
		t->prog_part[t->prog_parts++] = (u32)how;
	}
	return how >> 32;
}

/* A handler has returned: that is the system call that ends it. The stack pointer is where it was when it began, at the signal's frame. */
static void kw_prog_sigreturn(struct pt_regs *regs)
{
	regs->user.x[8] = __NR_rt_sigreturn;
	kw_syscall(regs);
}

/* user_mode_loop()'s turn for a program: until it has left this stack, and then what it left it for. */
void kw_prog_run(struct pt_regs *regs)
{
	if (kw_prog_enter(regs, true) != KW_PROG_LEFT) {
		/* This handler ran before the program's first function. (That one itself never returns; if it does, there is no signal's frame, which is SIGSEGV.) */
		kw_prog_sigreturn(regs);
		return;
	}
	if (regs->cause != PT_CAUSE_SYSCALL) {
		kw_prog_move();
		return;
	}
	kw_syscall_enter(regs);
	if (current->thread.prog_parts) {
		/* The rest of the call, signals above all, when it is on its stack again. */
		local_irq_disable();
	} else {
		/* execve(): that was another program. */
		syscall_exit_to_user_mode(regs);
		regs->cause = PT_CAUSE_NONE;
	}
}

/* Is there a reason to make this call while the program is at rest? */
static bool kw_prog_rests(struct pt_regs *regs)
{
	static unsigned int calls;

	switch ((int)regs->user.x[8]) {
	case __NR_clone:
		/* fork: the child goes on where its parent is. */
		if (!(regs->user.x[0] & CLONE_VM) && !regs->user.x[1])
			return true;
		break;
	case __NR_execve:
	case __NR_execveat:
		/* The old program's frames have to go. */
		return true;
	case __NR_exit:
	case __NR_exit_group:
		/* They need not: but the engine takes ten times as long to drop them. */
		return true;
	}
	return save && ++calls % save == 0;
}

/* Back to the shim. */
static long kw_prog_answer(struct pt_regs *regs, long answer)
{
	kw_prog_registers.sp = regs->user.sp;
	kw_prog_registers.tp = regs->user.tpidr_el0;
	kw_prog_irq_enable();
	return answer;
}

static long kw_prog_leave(struct pt_regs *regs, unsigned long cause)
{
	regs->cause = cause;
	return kw_prog_answer(regs, KW_PROG_SAVE);
}

/*
 * SMP: is the program to leave its stack, so that its task can go on on another
 * CPU? The answer of the call that it made stays in regs, and it asks for it
 * when it is back on a stack.
 */
static bool kw_prog_leaves(struct pt_regs *regs)
{
#ifdef CONFIG_SMP
	struct thread_struct *t = &current->thread;

	if (likely(!t->prog_move))
		return false;
	t->prog_move = kw_prog_should_move() ? 2 : 0;
	return t->prog_move;
#else
	return false;
#endif
}

/* It had left its stack for that. */
static bool kw_prog_moved(void)
{
#ifdef CONFIG_SMP
	struct thread_struct *t = &current->thread;

	if (t->prog_move == 2) {
		t->prog_move = 0;
		return true;
	}
#endif
	return false;
}

/*
 * What Linux has left to do in regs before the part of the program below us
 * goes on, whose stack pointer is @sp: a signal's handler, the interrupted
 * system call once more. With @inner there is another part to be built on top
 * of this one first.
 */
static long kw_prog_exit(struct pt_regs *regs, unsigned long sp, bool inner)
{
	for (;;) {
		if (!inner) {
			kw_slice_check(regs);
			/* (Another thread may have got the process a library meanwhile.) */
			kw_prog_instances(regs);
			if (!regs->user.pc) {
				if (kw_prog_leaves(regs))
					return kw_prog_leave(regs, PT_CAUSE_NONE);
				return kw_prog_answer(regs, regs->user.x[0]);
			}
			if (regs->user.pc == -4ULL) {
				regs->user.pc = 0;
				if (kw_prog_rests(regs))
					return kw_prog_leave(regs, PT_CAUSE_SYSCALL);
				kw_syscall(regs);
				continue;
			}
		}
		inner = false;
		switch (kw_prog_enter(regs, false)) {
		case KW_PROG_LEFT:
			/*
			 * regs have what that part left for. This one leaves as
			 * well, with its frames below that part's: but not on a
			 * signal stack, where there may be no room for them.
			 */
			if (on_sig_stack(regs->user.sp) && !on_sig_stack(sp))
				regs->user.sp = sp;
			return kw_prog_answer(regs, KW_PROG_SAVE);
		case KW_PROG_THREW:
			return kw_prog_answer(regs, KW_PROG_THROW);
		}
		kw_prog_sigreturn(regs);
	}
}

/*
 * A part of the program is on the stack again, and asks what became of the
 * call or the poll in which it left it. True if it is the innermost one.
 */
static bool kw_prog_is_back(struct pt_regs *regs, unsigned long sp)
{
	regs->user.sp = sp;
	return !--current->thread.prog_parts;
}

/*
 * Exported: the program's linux.syscall(), which the shim forwards on the
 * program's stack. As for an SVC, the call is in pt_regs, so tracing, seccomp
 * and restarts work as they do for arm64 code.
 */
long kw_prog_syscall(long nr, long a0, long a1, long a2, long a3, long a4, long a5, unsigned long sp, unsigned long tp);
long kw_prog_syscall(long nr, long a0, long a1, long a2, long a3, long a4, long a5, unsigned long sp, unsigned long tp)
{
	struct pt_regs *regs = current_pt_regs();

	if (current->thread.prog_parts) {
		/* restart_syscall: the call was made while the program was at rest, or before. */
		if (kw_prog_is_back(regs, sp)) {
			if (kw_prog_moved()) {
				/* That one had ended before the program left; a signal may have come since. */
				local_irq_disable();
				kw_slice_end(regs);
			} else {
				syscall_exit_to_user_mode(regs);
			}
			regs->cause = PT_CAUSE_NONE;
			return kw_prog_exit(regs, sp, false);
		}
		local_irq_disable();
		return kw_prog_exit(regs, sp, true);
	}
	local_irq_disable();
	regs->user.sp = sp;
	regs->user.tpidr_el0 = tp;
	regs->user.x[8] = nr;
	regs->user.x[0] = a0;
	regs->user.x[1] = a1;
	regs->user.x[2] = a2;
	regs->user.x[3] = a3;
	regs->user.x[4] = a4;
	regs->user.x[5] = a5;
	if (kw_prog_rests(regs))
		return kw_prog_leave(regs, PT_CAUSE_SYSCALL);
	kw_syscall(regs);
	return kw_prog_exit(regs, sp, false);
}

/*
 * Exported: a program that computes calls this when the clock's word is set,
 * and that is its slice's end: nothing else could interrupt it. @sp is the
 * lowest address that may be in use: below the function's red zone, which is
 * the shim's business.
 */
long kw_prog_poll(unsigned long sp, unsigned long tp);
long kw_prog_poll(unsigned long sp, unsigned long tp)
{
	static unsigned int polls;
	struct pt_regs *regs = current_pt_regs();

	local_irq_disable();
	if (current->thread.prog_parts) {
		if (!kw_prog_is_back(regs, sp))
			return kw_prog_exit(regs, sp, true);
		/* It rested here because of save_poll, or to move: what the poll is for is still to do. */
		kw_prog_moved();
	} else {
		regs->user.sp = sp;
		regs->user.tpidr_el0 = tp;
		regs->user.x[0] = 0;
		if (save_poll && ++polls % save_poll == 0)
			return kw_prog_leave(regs, PT_CAUSE_NONE);
	}
	kw_slice_end(regs);
	return kw_prog_exit(regs, sp, false);
}

/*
 * Exported: a program that a user brought has used up what it had paid for, and
 * the clock says that its slice is over, or another CPU wants something of this
 * one. It is anywhere in its code, perhaps just leaving its stack or building it
 * again: so this is as if it had made a system call that does nothing, and what
 * would change its registers stays pending.
 */
void kw_prog_yield(void);
void kw_prog_yield(void)
{
	struct pt_regs *regs = current_pt_regs();

	local_irq_disable();
	kw_slice_yield(regs);
	if (__fatal_signal_pending(current))
		kw_prog_end(regs, SIGKILL);
	/* (Another thread may have got the process a library meanwhile, or copy it.) */
	kw_prog_instances(regs);
	kw_prog_irq_enable();
}

/*
 * The registers of a new task of the program that runs (copy_thread()). With a
 * stack of its own it begins at the function whose address is the first word
 * there. Without one it is fork's child, which goes on where its parent is, at
 * rest; two tasks cannot use one stack.
 */
int kw_prog_clone(struct task_struct *p, const struct kernel_clone_args *args)
{
	if (!args->stack)
		return args->flags & CLONE_VM ? -EINVAL : 0;
	p->thread.prog_parts = 0;
	return get_user(task_pt_regs(p)->user.pc, (u64 __user *)args->stack);
}

/*
 * kw_prog_fault (entry.S): the program trapped, and what was on the task's
 * stack is gone. That is a signal, as on any machine. A handler of it runs on
 * the C stack below all that the program had there: so it can say what has
 * happened, and exit. If it returns, or jumps out (longjmp()), nothing is there
 * that could go on: that is the program's end, by the same signal
 * (kw_prog_enter()).
 */
asmlinkage void __noreturn __kw_prog_fault(void);
asmlinkage void __noreturn __kw_prog_fault(void)
{
	struct pt_regs *regs = current_pt_regs();
	struct thread_struct *t = &current->thread;
	char why[160];
	int signo = wasm_prog_why(why, sizeof(why));

	if (show_unhandled_signals && unhandled_signal(current, signo))
		pr_info_ratelimited("%s[%d]: %s\n", current->comm, task_pid_nr(current), why);
	local_irq_disable();
	t->prog_depth = 0;
	t->prog_parts = 0;
	if (signo == SIGABRT && t->prog_fault) /* longjmp() out of the handler, which nobody takes */
		kw_prog_end(regs, t->prog_fault);
	t->prog_fault = signo;
	regs->user.pc = 0;
	regs->user.sp = wasm_prog_sp() - KW_PROG_RED_ZONE;
	regs->cause = PT_CAUSE_NONE;
	irqentry_enter_from_user_mode(regs);
	local_irq_enable();
	force_sig_fault(signo, signo == SIGSEGV ? SEGV_MAPERR : signo == SIGFPE ? FPE_INTDIV : signo == SIGBUS ? BUS_ADRALN : ILL_ILLOPC, NULL);
	local_irq_disable();
	irqentry_exit_to_user_mode(regs);
	user_mode_loop(regs);
}
