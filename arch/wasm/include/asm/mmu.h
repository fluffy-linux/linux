/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_MMU_H
#define _ASM_WASM_MMU_H

typedef struct {
	unsigned long sigpage;	/* user address of the rt_sigreturn trampoline */
#ifdef CONFIG_BINFMT_WASM
	int prog;		/* the WebAssembly program whose memory this is (asm/prog.h) */
#endif
} mm_context_t;

#endif /* _ASM_WASM_MMU_H */
