/* SPDX-License-Identifier: GPL-2.0-only */

#include <asm/asm-offsets.h>

#include <asm/vmlinux.lds.h>
#include <asm/thread_info.h>
#include <asm/cache.h>
#include <asm/page.h>

/*
 * The rudimentary linker script support in wasm-ld does not permit a section to
 * be aligned directly. This workaround overcomes that limitation by immediately
 * aligning the dot at the start of each section instead. Otherwise, it's
 * functionally identical to the code in asm-generic/vmlinux.lds.h.
 */
#undef FW_LOADER_BUILT_IN_DATA
#define FW_LOADER_BUILT_IN_DATA						\
	. = ALIGN(8);							\
	.builtin_fw : AT(ADDR(.builtin_fw) - LOAD_OFFSET) {		\
		BOUNDED_SECTION_PRE_LABEL(.builtin_fw, _builtin_fw, __start, __end) \
	}

/*
 * wasm-ld defines a symbol of the script only if an object refers to it or
 * the module exports it, and an expression of the script can then not use
 * one that is neither: nothing refers to __start_init_stack, so the end of
 * the initial stack is taken from init_stack, which head.S uses. Otherwise
 * identical to the code in asm-generic/vmlinux.lds.h.
 */
#undef INIT_TASK_DATA
#define INIT_TASK_DATA(align)						\
	. = ALIGN(align);						\
	__start_init_stack = .;						\
	init_thread_union = .;						\
	init_stack = .;							\
	KEEP(*(.data..init_thread_info))				\
	. = init_stack + THREAD_SIZE;					\
	__end_init_stack = .;

/*
 * Linker scripts in wasm-ld currently does not support alignment sorting.
 */
#define SORT_BY_ALIGNMENT(files) files

SECTIONS
{
	/* To refer to addres 0 in assembly, but as a relocation. */
	zeroptr = 0;

	. = CONFIG_KERNEL_START;

	__init_begin = .;
	HEAD_TEXT_SECTION
	INIT_TEXT_SECTION(PAGE_SIZE)
	INIT_DATA_SECTION(16)
	PERCPU_SECTION(L1_CACHE_BYTES)
	__init_end = .;

	.text : {
		_text = .;
		_stext = .;
		TEXT_TEXT
		SCHED_TEXT
		LOCK_TEXT
		KPROBES_TEXT
		ENTRY_TEXT
		IRQENTRY_TEXT
		SOFTIRQENTRY_TEXT
		_etext = .;
	}

	_sdata = .;
	RO_DATA(PAGE_SIZE)
	RW_DATA(L1_CACHE_BYTES, PAGE_SIZE, THREAD_SIZE)
	/*
	 * CPU 0's word of pending interrupts and its padding (irq.c). A section
	 * that no rule here places goes behind _end, into memory that
	 * setup_arch() gives to the page allocator.
	 */
	. = ALIGN(128);
	.data..kw_irq0 : AT(ADDR(.data..kw_irq0) - LOAD_OFFSET) {
		*(.data..kw_irq0)
	}
	_edata = .;

	EXCEPTION_TABLE(16)

	BSS_SECTION(0, 0, 0)
	_end = .;

	/*
	 * Not MODINFO, an (INFO) output section, which wasm-ld cannot make: a
	 * kernel without modules has no use for the modinfo of built-in code.
	 */
	/DISCARD/ : { *(.modinfo) }
/*
	Not supported by wasm-ld linker script hack:
	STABS_DEBUG
	DWARF_DEBUG
	ELF_DETAILS
*/

	DISCARDS		// must be the last
}

/*
 * Due to the way linker scripts are implemented in wasm-ld, any symbol-alias
 * assignments have to happen after the symbol has been placed into the output.
 */
jiffies = jiffies_64;
