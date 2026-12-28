/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * WebAssembly programs (kernel/prog.c, whose top tells the whole story): what
 * the rest of the architecture's code needs to know of them.
 */

#ifndef _ASM_WASM_PROG_H
#define _ASM_WASM_PROG_H

#include <linux/mm_types.h>
#include <asm/wasm.h>

struct pt_regs;
struct kernel_clone_args;

/* The host's number of the WebAssembly program that runs in @mm, or 0: arm64 code does. */
static inline int kw_prog(struct mm_struct *mm)
{
#ifdef CONFIG_BINFMT_WASM
	return mm ? mm->context.prog : 0;
#else
	return 0;
#endif
}

/*
 * uname(): the machine is wasm64 for a WebAssembly program, and stays aarch64
 * for an arm64 one, as a 32-bit program is told a machine of 32 bits elsewhere.
 * What goes by that name (config.guess, Python, pip) would take arm64's files.
 */
#define KW_PROG_UTS_MACHINE	"wasm64"
#define override_architecture(name) \
	(kw_prog(current->mm) && \
	 copy_to_user((name)->machine, KW_PROG_UTS_MACHINE, sizeof(KW_PROG_UTS_MACHINE)))

/*
 * A program's page (AT_PAGESZ), the unit in which its memory grows. In /proc a
 * number of pages is one of these for who reads it as such a program
 * (fs/proc/array.c): it multiplies by sysconf(_SC_PAGESIZE).
 */
#define KW_PROG_PAGE		SZ_64K
#define proc_user_pages(n) \
	(kw_prog(current->mm) ? DIV_ROUND_UP(n, KW_PROG_PAGE / PAGE_SIZE) : (n))

#ifdef CONFIG_BINFMT_WASM
/* kernel/prog.c: user mode */
void kw_prog_run(struct pt_regs *regs);
int kw_prog_clone(struct task_struct *p, const struct kernel_clone_args *args);
/* kernel/binfmt_wasm.c: memory and files */
int kw_prog_dup(struct mm_struct *oldmm, struct mm_struct *mm);
void kw_prog_exit_mm(struct mm_struct *mm);
bool kw_prog_syscall_differs(struct pt_regs *regs, long nr);
/* kernel/traps.c */
void kw_syscall_enter(struct pt_regs *regs);
void kw_syscall(struct pt_regs *regs);
void kw_slice_check(struct pt_regs *regs);
void kw_slice_yield(struct pt_regs *regs);
#else
static inline void kw_prog_run(struct pt_regs *regs) { }
static inline int kw_prog_clone(struct task_struct *p, const struct kernel_clone_args *args) { return 0; }
static inline int kw_prog_dup(struct mm_struct *oldmm, struct mm_struct *mm) { return 0; }
static inline void kw_prog_exit_mm(struct mm_struct *mm) { }
static inline bool kw_prog_syscall_differs(struct pt_regs *regs, long nr) { return false; }
#endif
void kw_slice_end(struct pt_regs *regs);

/*
 * Copy from and to the memory of program @prog, or clear a part of it. Each
 * returns how many bytes at the end it could not do, as raw_copy_from_user():
 * those beyond the memory. No program has its first 4096 bytes, so that NULL
 * is a bad address.
 */
unsigned long wasm_prog_copy_from(int prog, void *to, const void __user *from, unsigned long n)
	__unkernel_import(wasm_prog_copy_from);
unsigned long wasm_prog_copy_to(int prog, void __user *to, const void *from, unsigned long n)
	__unkernel_import(wasm_prog_copy_to);
unsigned long wasm_prog_clear(int prog, void __user *to, unsigned long n)
	__unkernel_import(wasm_prog_clear);

/*
 * What the host has to say, in words (@size bytes at @why): why the last file
 * cannot run, or how the program trapped. Returns the signal that says the
 * same of a trap.
 */
int wasm_prog_why(char *why, int size)
	__unkernel_import(wasm_prog_why);

/* Where its C stack ended when the program trapped, and what it may have below that: a function that calls no other keeps things there. */
unsigned long wasm_prog_sp(void)
	__unkernel_import(wasm_prog_sp);
#define KW_PROG_RED_ZONE	128

/* SMP (asm/futex.h): an atomic compare and exchange of the word at @uaddr: what was there, or -1 if there is no memory. */
s64 wasm_prog_swap(int prog, u32 __user *uaddr, u32 old, u32 new)
	__unkernel_import(wasm_prog_swap);

#endif /* _ASM_WASM_PROG_H */
