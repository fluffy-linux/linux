/* SPDX-License-Identifier: GPL-2.0-only */

#include <asm/thread_info.h>
#include <asm/asm.h>

#include <asm/asm-offsets.h>

.section .globals,"",@

/* The running task (like a "tp" register). */
.globl current
.globaltype current, iLONG
current:

#ifdef CONFIG_SMP
/* This CPU's interrupt flag (asm/irqflags.h); 0: disabled. */
.globl kw_irq_flags
.globaltype kw_irq_flags, i32
kw_irq_flags:

/* The address of this CPU's word of pending interrupts (asm/irq.h). */
.globl kw_irq_word
.globaltype kw_irq_word, iLONG
kw_irq_word:
#endif

.section .text,"",@

.functype wasm_switch_to(iLONG, iLONG, i32, i32) -> (iLONG)
.import_module wasm_switch_to, unkernel
.import_name wasm_switch_to, wasm_switch_to
.functype __ret_from_fork(iLONG) -> ()

/*
 * struct task_struct *wasm_arch_switch(prev, next, next_is_new, prev_dead)
 *
 * The host import suspends this Wasm stack (JSPI) and runs next. When some
 * task later switches back to prev, the import returns here: the Wasm locals
 * (and so prev's __stack_pointer) were preserved on the suspended stack.
 */
.globl wasm_arch_switch
wasm_arch_switch:
	.functype wasm_arch_switch(iLONG, iLONG, i32, i32) -> (iLONG)
	.local iLONG, iLONG /* 4: saved __stack_pointer, 5: last */

	global.get __stack_pointer
	local.set 4

	local.get 1
	global.set current

	local.get 0
	local.get 1
	local.get 2
	local.get 3
	call wasm_switch_to
	local.set 5

	local.get 4
	global.set __stack_pointer
	local.get 0
	global.set current

	local.get 5
	end_function

#ifdef CONFIG_KW_PARK
/*
 * kw_resume(): entry point of a restored snapshot, called by the host on a
 * fresh Wasm stack (JSPI "promising" export) instead of _start, after it
 * copied the saved memory into the new instance's. Runs CPU 0's idle task
 * (on SMP, __kw_resume() starts the other CPUs again: kw_secondary_resume).
 */
.functype __kw_resume() -> ()
.globl kw_resume
kw_resume:
	.functype kw_resume() -> ()

	iLONG.const init_task
	global.set current

	iLONG.const init_stack+THREAD_STACK_START
	global.set __stack_pointer

#ifdef CONFIG_SMP
	/* A global of the instance, as _start (head.S) sets it. */
	iLONG.const wasm_host_irqs
	global.set kw_irq_word
#endif

	call __kw_resume
	unreachable
	end_function
#endif

#ifdef CONFIG_BINFMT_WASM
/*
 * kw_prog_fault(): the WebAssembly program of the running task trapped,
 * which took the task's Wasm stack with it. Called by the host on a fresh
 * one (JSPI "promising" export); no other task ran since, so `current` is
 * still the task. Never returns (traps.c).
 */
.functype __kw_prog_fault() -> ()
.globl kw_prog_fault
kw_prog_fault:
	.functype kw_prog_fault() -> ()

	global.get current
	iLONG.const zeroptr+TASK_STRUCT_STACK
	iLONG.add
	iLONG.load 0
	iLONG.const zeroptr+THREAD_STACK_START
	iLONG.add
	global.set __stack_pointer

	call __kw_prog_fault
	unreachable
	end_function
#endif

#ifdef CONFIG_SMP
/*
 * kw_secondary_entry(idle): entry point of a secondary CPU, called by the
 * host (JSPI "promising" export) on a fresh Wasm stack of a new instance
 * of the module, in the CPU's own thread, with the idle task that
 * __cpu_up() passed to wasm_cpu_start(). Never returns.
 */
.functype kw_secondary_start() -> ()
.globl kw_secondary_entry
kw_secondary_entry:
	.functype kw_secondary_entry(iLONG) -> ()

	local.get 0
	global.set current

	local.get 0
	iLONG.const zeroptr+TASK_STRUCT_STACK
	iLONG.add
	iLONG.load 0
	iLONG.const zeroptr+THREAD_STACK_START
	iLONG.add
	global.set __stack_pointer

	call kw_secondary_start
	unreachable
	end_function

#ifdef CONFIG_KW_PARK
/*
 * kw_secondary_resume(idle): as kw_secondary_entry, for a CPU of a
 * restored snapshot: the host starts it again when __kw_resume() asks
 * (wasm_cpu_start() in a restored kernel), and its idle task runs on in
 * kw_secondary_restart() without the bring-up. Never returns.
 */
.functype kw_secondary_restart() -> ()
.globl kw_secondary_resume
kw_secondary_resume:
	.functype kw_secondary_resume(iLONG) -> ()

	local.get 0
	global.set current

	local.get 0
	iLONG.const zeroptr+TASK_STRUCT_STACK
	iLONG.add
	iLONG.load 0
	iLONG.const zeroptr+THREAD_STACK_START
	iLONG.add
	global.set __stack_pointer

	call kw_secondary_restart
	unreachable
	end_function
#endif
#endif

/*
 * ret_from_fork(prev, next): entry point of every new task, called by the
 * host on a fresh Wasm stack (JSPI "promising" export). Never returns.
 */
.globl ret_from_fork
ret_from_fork:
	.functype ret_from_fork(iLONG, iLONG) -> ()

	local.get 1
	global.set current

	local.get 1
	iLONG.const zeroptr+TASK_STRUCT_STACK
	iLONG.add
	iLONG.load 0
	iLONG.const zeroptr+THREAD_STACK_START
	iLONG.add
	global.set __stack_pointer

	local.get 0
	call __ret_from_fork
	unreachable
	end_function
