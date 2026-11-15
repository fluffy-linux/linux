/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_WASM_H
#define _ASM_WASM_WASM_H

#include <linux/compiler.h>
#include <linux/init.h>
#include <linux/types.h>

/*
 * The host interface has two parts:
 *
 *  - Generic services (clocks, randomness, the console, idle, exit, the
 *    command line and the initrd) are WASI preview 1 imports (asm/wasi.h).
 *    The wrappers below are in arch/wasm/kernel/wasi.c.
 *  - Everything else is imported from module "unkernel" (__unkernel_import),
 *    which only an unkernel host provides (js/core/kernel.ts in unkernel):
 *    task switching, kwblk, kwnet, the console window size and a host stack
 *    trace.
 *  - When kwemu is built with its JIT tier (unkernel's default), the kwemu
 *    library itself also imports kw_host_jit_caps, kw_host_jit_compile and
 *    kw_host_jit_free from module "unkernel" (contract in asm/kw_emu.h).
 *    The kernel never calls them; a host without a JIT returns 0 from
 *    kw_host_jit_caps(), and kwemu then only interprets.
 *
 * Functions marked (JSPI) may suspend the current Wasm stack: in the
 * JavaScript host they are WebAssembly.Suspending imports.
 */
#define __unkernel_import(name) \
	__attribute__((import_module("unkernel"), import_name(#name)))

struct task_struct;

/* WASI wrappers (wasi.c). */
u64 wasm_cpu_clock_get_monotonic(void);
u64 wasm_clock_get_realtime(void);
/* Power off (0), halt (1) or restart (2): proc_exit(code). */
void __noreturn wasm_halt(int code);
/* Panic text to stderr, then proc_exit(253). */
void __noreturn wasm_panic(const char *msg);
/* (JSPI) Sleep until @timeout_ns passes (-1: forever) or a host event. */
void wasm_idle(long long timeout_ns);
/* (JSPI) Let the host event loop run (input, timers) and come back. */
void wasm_yield(void);
/* Console (fds 1 and 0). wasm_console_read() never blocks. */
ssize_t wasm_console_write(const u8 *buf, size_t count);
ssize_t wasm_console_read(u8 *buf, size_t count);
/* Fill boot_command_line from the WASI arguments (argv[1..], joined). */
void __init wasm_setup_cmdline(void);
/* Read the file "initrd" of a preopened directory, if any (CONFIG_BLK_DEV_INITRD). */
void __init wasm_load_initrd(void);

void wasm_dump_stacktrace(char *buffer, unsigned long max_size)
	__unkernel_import(wasm_dump_stacktrace);

/*
 * A snapshot the host asked for (WASM_IRQ_SNAPSHOT) reached its end:
 * result 0 means every task is parked and this is the consistent point
 * (park.c), where the host copies the memory during the call; otherwise
 * it is the error, with @blocker naming the task that did not park. At
 * the consistent point, @free_map (or NULL) has a bit set for each free
 * pfn below @free_bits, pages the host may leave out (they restore as
 * zeros). The host returns 0 if it saved the snapshot, or a negative errno.
 */
int wasm_snapshot_point(int result, const char *blocker,
			const unsigned long *free_map, unsigned long free_bits)
	__unkernel_import(wasm_snapshot_point);

/*
 * Console window size, rows << 16 | cols, or 0 if unknown. hvc_wasm reads it
 * when the tty is opened and on each input poll; the host raises
 * WASM_IRQ_CONSOLE after a change.
 */
u32 wasm_driver_console_size(void)
	__unkernel_import(wasm_driver_console_size);

/*
 * (JSPI) Suspend @prev, then run @next: resume it, or if @next has never run,
 * start it on a fresh Wasm stack via the ret_from_fork export. Returns the
 * task that switched back to @prev. When @prev_dead is set, @prev will never
 * be resumed and the host may drop its stack. Called from entry.S.
 */
struct task_struct *wasm_switch_to(struct task_struct *prev,
				   struct task_struct *next,
				   int next_is_new, int prev_dead)
	__unkernel_import(wasm_switch_to);

#ifdef CONFIG_SMP
/*
 * Address of the module's __wasm_init_memory_flag (wasm-ld's guard of the
 * passive data segments of a shared memory; setup.c), or 0.
 */
unsigned long wasm_init_flag(void)
	__unkernel_import(wasm_init_flag);

/* How many CPUs the host offers (at least 1: this one). */
int wasm_cpu_count(void)
	__unkernel_import(wasm_cpu_count);

/*
 * Start CPU @cpu: the host creates another instance of this module on the
 * same memory, in its own thread (a worker), and calls the export
 * kw_secondary_entry(@idle) there, or kw_secondary_resume(@idle) in a
 * restored snapshot (the host knows it restored one). Returns 0, or a
 * negative errno if it cannot. Called on CPU 0 from __cpu_up(), and from
 * __kw_resume() for each CPU that was online (park.c).
 */
int wasm_cpu_start(int cpu, struct task_struct *idle)
	__unkernel_import(wasm_cpu_start);

/*
 * @task's suspended stack in this CPU's thread will never run: the task
 * started on a fresh stack on another CPU (process.c). The host forgets
 * it, if it still holds one for @task. Called on this CPU only.
 */
void wasm_stack_drop(struct task_struct *task)
	__unkernel_import(wasm_stack_drop);

/*
 * The host's device imports answer on CPU 0 alone (its devices live in
 * CPU 0's thread; another CPU's host ends the session if one is called
 * there), but for kwblk's reads of a disk the host marks KWBLK_F_ANY_CPU
 * (wasm_driver_block_submit(), kwblk.c). Run @fn(@arg) on CPU 0 and
 * return its result: at once on CPU 0, else in a work item there while
 * the caller sleeps (smp.c). Process context only; the caller may hold
 * locks that @fn does not take.
 */
long kw_host_call(long (*fn)(void *), void *arg);
#endif

/* Bits set by the host in wasm_host_irqs (see irq.h). */
extern u32 wasm_host_irqs;

#endif /* _ASM_WASM_WASM_H */
