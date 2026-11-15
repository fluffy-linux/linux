/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/init.h>
#include <linux/initrd.h>
#include <linux/memblock.h>
#include <linux/module.h>
#include <linux/mm.h>
#include <linux/sched/task.h>
#include <asm/kwcpu.h>
#include <asm/processor.h>
#include <asm/random.h>
#include <asm/sections.h>
#include <asm/smp.h>
#include <asm/wasm.h>

unsigned long memory_start;
EXPORT_SYMBOL(memory_start);

unsigned long memory_end;
EXPORT_SYMBOL(memory_end);

__visible unsigned long wasm_memory_size(void)
{
	return __builtin_wasm_memory_size(0);
}

__visible unsigned long wasm_memory_grow(unsigned long delta_pages)
{
	return __builtin_wasm_memory_grow(0, delta_pages);
}

void __init setup_arch(char **cmdline_p)
{
	unsigned long kernel_end = PAGE_ALIGN(__pa(_end));

	setup_initial_init_mm(_stext, _etext, _edata, _end);

	wasm_setup_cmdline();
	*cmdline_p = boot_command_line;
	parse_early_param();

	memblock_add(memory_start, memory_end - memory_start);
	memblock_reserve(memory_start, kernel_end - memory_start);
#ifdef CONFIG_SMP
	/*
	 * With a shared memory the data segments are passive, and the start
	 * function (__wasm_init_memory) of every instance of the module
	 * initialises them only if a word that wasm-ld places after all the
	 * data, past _end, is 0; it leaves it at 2. The other CPUs' instances
	 * start later, so it must stay 2: keep it from the allocator. Only the
	 * host can see where it is (the module exports its address).
	 */
	if (wasm_init_flag())
		memblock_reserve(wasm_init_flag(), sizeof(u32));
#endif

#ifdef CONFIG_BLK_DEV_INITRD
	wasm_load_initrd();
#endif

	max_pfn = PFN_DOWN(memory_end);
	min_low_pfn = PFN_DOWN(memory_start);
	max_low_pfn = max_pfn;
	high_memory = __va(memory_end);

	memblock_dump_all();

	paging_init();
	setup_boot_rng();
	kw_cpu_alloc_boot();
	kw_smp_init_cpus();
}
