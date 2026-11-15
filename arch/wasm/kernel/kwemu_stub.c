// SPDX-License-Identifier: GPL-2.0-only
/* Placeholder kwemu (include/kw_emu.h) used when building without KWEMU=. */

#include <linux/kernel.h>
#include <linux/string.h>
#include <asm/kw_emu.h>

void kw_cpu_init(struct kw_cpu *cpu, uint64_t size)
{
	memset(cpu, 0, size);
	cpu->cache_size = size;
}

uint32_t kw_run(struct kw_cpu *cpu, struct kw_regs *regs)
{
	cpu->ev.kind = KW_EV_ILLEGAL;
	cpu->ev.insn = 0;
	cpu->ev.addr = regs->pc;
	return KW_EV_ILLEGAL;
}

void kw_set_pgd(struct kw_cpu *cpu, uint64_t pgd)
{
	cpu->pgd = pgd;
}

void kw_flush_tlb_all(struct kw_cpu *cpu) { }
void kw_flush_tlb_range(struct kw_cpu *cpu, uint64_t start, uint64_t end) { }
void kw_clear_reservation(struct kw_cpu *cpu) { }

uint32_t kw_abi_version(void)
{
	return KW_ABI_VERSION;
}

uint64_t kw_isa_supported(void)
{
	return 0;
}

uint64_t kw_set_isa(struct kw_cpu *cpu, uint64_t isa)
{
	return 0;
}

void kw_host_reset(struct kw_cpu *cpu) { }

u32 kw_debug_last_stop(struct kw_cpu *cpu, u64 *block)
{
	*block = 0;
	return 0;
}
