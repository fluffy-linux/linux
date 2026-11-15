/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_ELF_H
#define _ASM_WASM_ELF_H

/*
 * User mode is arm64 (AArch64, little-endian, LP64): this mirrors
 * arch/arm64/include/asm/elf.h without compat (AArch32) and without a vDSO.
 */

#include <uapi/linux/elf.h>
#include <asm/auxvec.h>
#include <asm/byteorder.h>
#include <asm/hwcap.h>
#include <asm/ptrace.h>

typedef unsigned long elf_greg_t;

#define ELF_NGREG (sizeof(struct user_pt_regs) / sizeof(elf_greg_t))
typedef elf_greg_t elf_gregset_t[ELF_NGREG];
typedef struct user_fpsimd_state elf_fpregset_t;

#define ELF_ARCH	EM_AARCH64
#define ELF_CLASS	ELFCLASS64
#define ELF_DATA	ELFDATA2LSB

#define elf_check_arch(x) (((x)->e_machine == EM_AARCH64) && \
			   ((x)->e_ident[EI_CLASS] == ELF_CLASS))

#define ELF_EXEC_PAGESIZE	(PAGE_SIZE)
#define ELF_ET_DYN_BASE		((DEFAULT_MAP_WINDOW / 3) * 2)
#define STACK_RND_MASK		(0x3ffff >> (PAGE_SHIFT - 12))

#define ELF_PLATFORM_SIZE	16
#define ELF_PLATFORM		("aarch64")

/* cpu.c: FP, ASIMD and what kw_set_isa() enabled; nothing in HWCAP2/3. */
#define ELF_HWCAP		(kw_elf_hwcap)
#define ELF_HWCAP2		(0UL)
#define ELF_HWCAP3		(0UL)

/* No vDSO, so no AT_SYSINFO_EHDR: musl and glibc fall back to syscalls. */
#define ARCH_DLINFO						\
do {								\
	NEW_AUX_ENT(AT_MINSIGSTKSZ, signal_minsigstksz);	\
} while (0)

extern unsigned long signal_minsigstksz;

#define ARCH_HAS_SETUP_ADDITIONAL_PAGES
struct linux_binprm;
extern int arch_setup_additional_pages(struct linux_binprm *bprm,
				       int uses_interp);

/* Core dump notes come from the ptrace regsets (ptrace.c), as on arm64. */
#define CORE_DUMP_USE_REGSET

/* struct user_pt_regs: x0..x30, sp, pc, pstate (NZCV, EL0t). */
#define ELF_CORE_COPY_REGS(dest, regs)					\
do {									\
	struct user_pt_regs *__d = (struct user_pt_regs *)&(dest);	\
	memcpy(__d->regs, (regs)->user.x, sizeof(__d->regs));		\
	__d->sp = (regs)->user.sp;					\
	__d->pc = (regs)->user.pc;					\
	__d->pstate = (regs)->user.nzcv;				\
} while (0);

#define SET_PERSONALITY(ex)						\
({									\
	current->personality &= ~READ_IMPLIES_EXEC;			\
})

#endif /* _ASM_WASM_ELF_H */
