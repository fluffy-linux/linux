/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * WebAssembly programs: what the files that run them (kernel/prog.c,
 * binfmt_wasm.c, and on SMP progs.c) and those that switch, interrupt and move
 * tasks have to tell each other. What the rest of the kernel needs is in
 * asm/prog.h.
 */

#ifndef _ASM_WASM_PROGS_H
#define _ASM_WASM_PROGS_H

#include <linux/fs.h>
#include <linux/sched.h>
#include <asm/prog.h>

#ifdef CONFIG_BINFMT_WASM
/*
 * What identifies a file to the host: while all this is the same, so is what
 * is in the file.
 */
struct kw_prog_file {
	u64 mount, dev, ino, size;
	s64 mtime, ctime;		/* ns */
};

/*
 * A kernel for one CPU imports these from its host (js/core/prog.ts), where
 * none of them suspends. For several CPUs they are functions of this kernel,
 * which may sleep (kernel/progs.c).
 */
#ifdef CONFIG_SMP
#define __prog_import(name)
#else
#define __prog_import(name)	__unkernel_import(name)
#endif

/*
 * A number for a file. > 0: the host has its module, from the last time that
 * it was used. < 0: the module of -number has to be sent, piece by piece.
 * 0: no memory. (@id is NULL: it cannot be told from others.)
 *
 * @user: a user has brought it (kw_prog_installed() says no). The host changes
 * such a module, so that it can be interrupted wherever it is, and looks whether
 * it could change anything that outlives its process (js/core/prog-user.ts).
 */
#ifdef CONFIG_SMP
int wasm_prog_file(const struct kw_prog_file *id, bool user, struct file *file);
#else
int __wasm_prog_file(const struct kw_prog_file *id, bool user)
	__unkernel_import(wasm_prog_file);
#define wasm_prog_file(id, user, file)	__wasm_prog_file(id, user)
#endif
void wasm_prog_send(int file, const void *bytes, unsigned long len)
	__prog_import(wasm_prog_send);
/*
 * All of @file was sent; for several CPUs but its second module, whose bytes
 * begin at @second. The host compiles it: for that this kernel stands still for
 * 2 to 3 ms for each MB. 0, or why it is no program. -EBUSY: a user's takes much
 * longer, and is done bit by bit, or by the host's other threads: ask again.
 */
int wasm_prog_sent(int file, loff_t second)
	__prog_import(wasm_prog_sent);
/* The number is not used any more. */
void wasm_prog_close(int file)
	__prog_import(wasm_prog_close);

/*
 * A new process, with a memory of @pages pages, all zero. Its number, > 0, or
 * an error. @file will be its first one: the host may still have the memory
 * and the instances of a process that has ended and began with that file too.
 */
int wasm_prog_new(unsigned long pages, int file)
	__prog_import(wasm_prog_new);
/*
 * An instance of the module of @file for @prog, on its memory and its table,
 * for data at @memory and with @functions functions from place @table of the
 * table on (< 0: at its end). Returns that place, or an error.
 */
long wasm_prog_instance(int prog, int file, unsigned long memory, long table, unsigned long functions)
	__prog_import(wasm_prog_instance);
/* A new process with a copy of the memory of @prog, from the address @from on, and the same instances. Its number, or an error. */
int wasm_prog_fork(int prog, unsigned long from)
	__prog_import(wasm_prog_fork);
/* The memory of @prog is to have @pages pages, more than before. 0, or an error. */
int wasm_prog_grow(int prog, unsigned long pages)
	__prog_import(wasm_prog_grow);
/*
 * The host forgets @prog. What is still on its tasks' stacks never runs again.
 * The next process that begins with the same files may get its instances, but
 * not if code that a user brought could have put functions of its own in their
 * table, for the next one to call.
 */
void wasm_prog_free(int prog)
	__prog_import(wasm_prog_free);
/* The most pages that one program's memory can have. */
unsigned long wasm_prog_most(void)
	__unkernel_import(wasm_prog_most);

/* kernel/binfmt_wasm.c */
int kw_prog_send(struct file *file, int number, loff_t pos, loff_t end);
bool kw_prog_installed(struct file *file);
#endif /* CONFIG_BINFMT_WASM */

/* kernel/process.c: another CPU for a program */
#if defined(CONFIG_BINFMT_WASM) && defined(CONFIG_SMP)
bool kw_prog_should_move(void);
void kw_prog_move(void);
/* kernel/progs.c: which one, if there is one */
int kw_prog_other_cpu(struct task_struct *p);
void kw_prog_count_move(int cpu);
#else
static inline void kw_prog_move(void) { }
static inline int kw_prog_other_cpu(struct task_struct *p) { return -1; }
#endif

#if defined(CONFIG_BINFMT_WASM) && defined(CONFIG_SMP)
/* A CPU's part of all this (kernel/progs.c). The host reads and writes it (js/core/progs.ts), so does its shim. */
struct kw_prog_cpu {
	u64 sp, tp;		/* the registers that the program goes on with */
	u32 running;		/* the program whose user mode this CPU is in, or goes back to */
	u32 user;		/* it is in it; for the clock */
	u32 sent, got;		/* messages to its host's thread, and those that have arrived */
	u64 irqs;		/* the address of its word of pending interrupts */
	u32 tick;		/* the clock: its slice is over (for a user's program, which can change the word that it looks at) */
} __aligned(128);
extern struct kw_prog_cpu kw_prog_cpus[];

static inline bool kw_prog_mail_due(int cpu)
{
	return READ_ONCE(kw_prog_cpus[cpu].sent) != READ_ONCE(kw_prog_cpus[cpu].got);
}

/* Send its second module too, from @from, or if it is NULL from the file that was opened. */
int kw_prog_second(int file, struct file *from);
/* Code ran in @prog that could have changed more than its memory. */
void kw_prog_spoil(int prog);
bool kw_prog_behind(int prog);
bool kw_prog_behind_on(int prog, int cpu);
int kw_prog_thread_cpu(struct task_struct *p);
int kw_prog_ready(int prog);
void kw_prog_switch(int prog);
void kw_prog_kick(int cpu);
void kw_progs_wait(void);
void kw_progs_reset(void);

/*
 * Is current, whose program is on this stack, too deep in its calls to leave it?
 * Its frames, written into its memory and built again, are those of the second
 * modules: larger ones, and the engine's stack might be too small for them.
 */
bool wasm_prog_deep(void)
	__unkernel_import(wasm_prog_deep);

/* Set @bits in the word of @prog at which it looks (any context). */
void wasm_prog_kick(int prog, u32 bits)
	__unkernel_import(wasm_prog_kick);
#else
static inline bool kw_prog_mail_due(int cpu) { return false; }
static inline int kw_prog_second(int file, struct file *from) { return 0; }
static inline void kw_prog_spoil(int prog) { }
static inline bool kw_prog_behind(int prog) { return false; }
static inline int kw_prog_ready(int prog) { return 0; }
static inline void kw_prog_switch(int prog) { }
static inline void kw_prog_kick(int cpu) { }
static inline void kw_progs_wait(void) { }
static inline void kw_progs_reset(void) { }
static inline bool wasm_prog_deep(void) { return false; }
#endif

#endif /* _ASM_WASM_PROGS_H */
