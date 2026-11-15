/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Guest PC sampling for the host (prof.c; host js/core/profile.ts). The
 * host reads struct kw_prof (the exported symbol kw_prof) by the offsets
 * below, and the names of the files samples refer to at kw_prof.files, and
 * writes only `flags`, `insn_period` and each ring's `tail`.
 */

#ifndef _ASM_WASM_KWPROF_H
#define _ASM_WASM_KWPROF_H

#include <linux/cache.h>
#include <linux/compiler.h>
#include <linux/types.h>

/* The layout below; the host refuses another. */
#define KW_PROF_VERSION		2
/* Samples per CPU ring (a power of two). */
#define KW_PROF_RING		512
/* Files with a name in kw_prof.files, and the bytes of each name (with the NUL). */
#define KW_PROF_FILES		512
#define KW_PROF_PATH		128

/* kw_prof.flags (host): what to sample. */
#define KW_PROF_TIME		1	/* on WASM_IRQ_PROFILE, which the host sets */
#define KW_PROF_INSNS		2	/* every insn_period user instructions of a CPU */

/* kw_prof_sample.kind */
#define KW_PROF_USER		1	/* time: user code at pc, after block */
#define KW_PROF_KERNEL		2	/* time: in the kernel (pc: the task's user pc, or 0) */
#define KW_PROF_IDLE		3	/* time: the idle task */
#define KW_PROF_INSN		4	/* instructions: pc is the next one to retire */

/*
 * kw_prof_sample.file, for KW_PROF_USER and KW_PROF_INSN: what backs the
 * sample's address (`block` if set, else `pc`). 1..KW_PROF_FILES: a file,
 * whose name is kw_prof.files[file - 1] and `off` the address's offset in
 * it (stable across processes, whatever ASLR did); else one of these.
 */
#define KW_PROF_FILE_ANON	0		/* anonymous memory (a JIT's code, [vdso]): pc only */
#define KW_PROF_FILE_FULL	0xfffffffe	/* a file, but every name slot is taken */
#define KW_PROF_FILE_UNKNOWN	0xffffffff	/* not looked up (other kinds), no VMA, or mmap_lock busy */

struct kw_prof_sample {
	u64 pc;
	u64 block;	/* KW_PROF_USER: start pc of the block that ran before, 0 if unknown */
	u64 icount;	/* the CPU's retired user instructions */
	u32 pid;	/* the thread */
	u32 tgid;
	u16 cpu;
	u8 kind;
	u8 tier;	/* KW_PROF_USER: how kwemu saw the stop (kw_debug_last_stop) */
	u32 file;	/* KW_PROF_FILE_* or a file id (above) */
	char comm[16];
	u64 off;	/* a file id: the file offset of the sample's address */
};

struct kw_prof_ring {
	u32 head;	/* the CPU's next sample (release) */
	u32 dropped;	/* samples that found the ring full */
	u32 _pad0[6];
	u32 tail;	/* the host's next sample to read */
	u32 _pad1[7];
	struct kw_prof_sample s[KW_PROF_RING];
};

struct kw_prof {
	u32 version;
	u32 flags;
	u64 insn_period;
	u32 nr_rings;
	u32 ring_size;
	u32 rec_size;
	u32 ring_stride;
	u32 rings_off;
	u32 irq_bit;
	/* Address of the names, char[max_files][path_size] (filled at boot). */
	u32 files;
	u32 max_files;
	u32 path_size;
	/* Names written (release): file ids 1..nr_files have one. */
	u32 nr_files;
	/* Each possible CPU's word of pending interrupts (filled at boot). */
	u32 irq_word[NR_CPUS];
	struct kw_prof_ring rings[NR_CPUS] ____cacheline_aligned;
};

struct kw_cpu;
struct pt_regs;

extern struct kw_prof kw_prof;

static __always_inline bool kw_prof_active(void)
{
	return READ_ONCE(kw_prof.flags) != 0;
}

/* user_mode_loop() around kw_run() while kw_prof_active() (traps.c). */
u64 kw_prof_enter(struct kw_cpu *cpu);
bool kw_prof_leave(struct kw_cpu *cpu, struct pt_regs *regs, unsigned int ev, u64 rest);
/* WASM_IRQ_PROFILE taken (irq.c), with the frame it interrupted. */
void kw_prof_tick(struct pt_regs *regs);
/* do_user_interrupt() after the interrupts (traps.c): record a user time sample. */
void kw_prof_user_tick(void);

#endif /* _ASM_WASM_KWPROF_H */
