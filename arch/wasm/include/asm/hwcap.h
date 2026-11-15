/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_HWCAP_H
#define _ASM_WASM_HWCAP_H

#include <uapi/asm/hwcap.h>

#ifndef __ASSEMBLY__
#include <linux/types.h>

struct kw_cpu;

/*
 * The arm64 features user space sees (cpu.c): kw.isa= masks kwemu's
 * optional ones, kw_isa_init() picks the effective set once at boot, and
 * AT_HWCAP and the /proc/cpuinfo "Features" line report it.
 */
void kw_isa_init(struct kw_cpu *cpu);
/* The KW_ISA_* set kw_isa_init() enabled (for the other CPUs' kwemu). */
u64 kw_isa_enabled(void);
/* AT_HWCAP. */
extern unsigned long kw_elf_hwcap;
#endif

#endif /* _ASM_WASM_HWCAP_H */
