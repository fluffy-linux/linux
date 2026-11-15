/* SPDX-License-Identifier: GPL-2.0-only */

#include <asm/processor.h>
#include <asm/asm.h>

#include <asm/asm-offsets.h>

.functype start_kernel() -> ()

#ifdef CONFIG_SMP
.globaltype kw_irq_word, iLONG
#endif

/*
 * vmlinux entry point, called by the host (as a JSPI "promising" export) once
 * linear memory has been sized. The command line and the initrd come from
 * WASI (wasm_setup_cmdline(), wasm_load_initrd()).
 */
.globl _start
_start:
	.functype _start() -> ()

	iLONG.const init_task
	global.set current

	iLONG.const init_stack+THREAD_STACK_START
	global.set __stack_pointer

#ifdef CONFIG_SMP
	iLONG.const wasm_host_irqs
	global.set kw_irq_word
#endif

	iLONG.const memory_start
	iLONG.const CONFIG_KERNEL_START
	iLONG.store 0

	iLONG.const memory_end
	WASM_MEMORY_SIZE
	iLONG.const _WASM_PAGE_SIZE
	iLONG.mul
	iLONG.store 0

	call start_kernel
	end_function
