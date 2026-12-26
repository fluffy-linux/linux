/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The kwemu software CPU: one per kernel CPU. Its translation cache plays
 * the role of the TLB for the currently loaded user page table.
 *
 * SMP: each CPU's kwemu belongs to its own thread, so another CPU's TLB is
 * flushed by an IPI to it (smp_call_function_many(), waiting for the
 * answer), to the CPUs in the mm's mm_cpumask: those whose kwemu has that
 * page table loaded (switch_mm() keeps it so), except those in lazy TLB
 * mode, which flush when they use the mm again (below). Pages and page
 * tables are freed only after such a flush (mmu_gather), and the software
 * uaccess walk (fault.c) has no poll point between its walk and the end of
 * its copy, so a CPU that is copying cannot answer before it is done.
 * A PTE that only gains access needs no other CPU's flush
 * (update_mmu_cache_range()). Nor is a CPU waited for while its kwemu
 * compiles (kw_flush_later()).
 */

#include <linux/cma.h>
#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/smp.h>
#include <linux/workqueue.h>
#include <asm/cacheflush.h>
#include <asm/hwcap.h>
#include <asm/irq.h>
#include <asm/kwcpu.h>
#include <asm/mmu_context.h>
#include <asm/progs.h>
#include <asm/tlbflush.h>
#include <asm/wasm.h>

/* 0 until kw_cpu_alloc_boot() when the command line has no kw.cache=. */
unsigned long kw_cpu_size;

/*
 * kw.cache=MiB: the size of each CPU's struct kw_cpu, from KW_CPU_SIZE to
 * KW_CPU_SIZE_MAX (the default: kw_cache_default()). kwemu's caches of
 * decoded and compiled code start with what KW_CPU_SIZE holds and take
 * what is beyond it when the guest keeps compiling code they dropped
 * (kw_cpu_init()); until then the guest has it (kw_cache_lend()).
 */
static int __init kw_cache_param(char *arg)
{
	unsigned long mib;

	if (!arg || kstrtoul(arg, 10, &mib) || mib < KW_CPU_SIZE >> 20 ||
	    mib > KW_CPU_SIZE_MAX >> 20) {
		pr_warn("kw.cache: ignoring '%s': not a size in MiB from %d to %d\n",
			arg ?: "", KW_CPU_SIZE >> 20, KW_CPU_SIZE_MAX >> 20);
		return 0;
	}
	kw_cpu_size = mib << 20;
	return 0;
}
early_param("kw.cache", kw_cache_param);

/*
 * Without kw.cache=: KW_CPU_SIZE_MAX, since a CPU that never grows costs
 * the guest one pageblock (kw_cache_lend()). Only movable pages can use
 * what is lent, so where all CPUs' reserves together are more than an
 * eighth of the free memory the default is KW_CPU_SIZE, and nothing grows.
 */
static unsigned long __init kw_cache_default(void)
{
	phys_addr_t free = memblock_phys_mem_size() - memblock_reserved_size();
	int cpus = 1;

#ifdef CONFIG_SMP
	cpus = min_t(int, wasm_cpu_count(), nr_cpu_ids);
#endif
	if ((phys_addr_t)(KW_CPU_SIZE_MAX - KW_CPU_SIZE) * cpus > free / 8)
		return KW_CPU_SIZE;
	return KW_CPU_SIZE_MAX;
}

struct kw_cpu *__init kw_cpu_alloc(void)
{
	/* Whole pageblocks of it can be a CMA area (kw_cache_lend()). */
	return memblock_alloc_raw(kw_cpu_size, CMA_MIN_ALIGNMENT_BYTES);
}

#ifdef CONFIG_SMP
struct kw_cpu *kw_cpus[NR_CPUS];

/* The mm whose page table this CPU's kwemu walks. */
static DEFINE_PER_CPU(struct mm_struct *, kw_loaded_mm_pcpu);
#define kw_loaded_mm (*this_cpu_ptr(&kw_loaded_mm_pcpu))
#else
struct kw_cpu *wasm_kw_cpu;

/* The mm whose page table the emulator currently walks. */
static struct mm_struct *kw_loaded_mm;
#endif

void __init kw_cpu_alloc_boot(void)
{
	struct kw_cpu *cpu;

	if (!kw_cpu_size)
		kw_cpu_size = kw_cache_default();
	cpu = kw_cpu_alloc();
	if (!cpu)
		panic("no memory for kwemu's state (%lu MiB)", kw_cpu_size >> 20);
#ifdef CONFIG_SMP
	kw_cpus[0] = cpu;
#else
	wasm_kw_cpu = cpu;
#endif
}

/*
 * Lending the reserve (asm/kw_emu.h). Until a CPU's caches grow, kwemu
 * writes only the first KW_CPU_SIZE bytes of its struct kw_cpu and the
 * last KW_CACHE_KEPT. The whole pageblocks between are a CMA area per CPU,
 * so the page allocator uses them for movable pages (page cache, anonymous
 * memory) and MemTotal counts them. When a CPU's kwemu asks for its
 * reserve, a work item takes the area, which migrates what is in it, and
 * clears cache_hold with a release store. If a page cannot move, or the
 * area is more than an eighth of the memory that is available (as in
 * kw_cache_default(): the caches only save time), they stay as they are
 * and a later request tries again.
 */
#define KW_CACHE_KEPT	(64 << 10)
#define KW_CACHE_RETRY	HZ

static struct cma *kw_cache_cma[NR_CPUS] __ro_after_init;
static u64 kw_cache_next_try[NR_CPUS];
static struct cpumask kw_cache_asked;

static void kw_cache_take(struct work_struct *work)
{
	int cpu;

	for_each_cpu(cpu, &kw_cache_asked) {
		struct cma *cma = kw_cache_cma[cpu];
		unsigned long pages = cma_get_size(cma) >> PAGE_SHIFT;

		cpumask_clear_cpu(cpu, &kw_cache_asked);
		if (!READ_ONCE(kw_cpu_of(cpu)->cache_hold))
			continue;
		if (si_mem_available() < (long)(8 * pages))
			continue;
		if (cma_alloc(cma, pages, 0, true))
			smp_store_release(&kw_cpu_of(cpu)->cache_hold, 0);
	}
}
static DECLARE_WORK(kw_cache_work, kw_cache_take);

void kw_cache_ask(struct kw_cpu *cpu)
{
	int self = smp_processor_id();

	cpu->cache_ask = 0;
	if (time_before64(get_jiffies_64(), kw_cache_next_try[self]))
		return;
	kw_cache_next_try[self] = get_jiffies_64() + KW_CACHE_RETRY;
	cpumask_set_cpu(self, &kw_cache_asked);
	schedule_work(&kw_cache_work);
}

/* Before cma_init_reserved_areas() (a core_initcall) hands the areas out. */
static void __init kw_cache_lend(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		phys_addr_t at = __pa(kw_cpu_of(cpu));
		phys_addr_t base = ALIGN(at + KW_CPU_SIZE, CMA_MIN_ALIGNMENT_BYTES);
		phys_addr_t end = ALIGN_DOWN(at + kw_cpu_size - KW_CACHE_KEPT,
					     CMA_MIN_ALIGNMENT_BYTES);
		char name[CMA_MAX_NAME];

		if (end <= base)
			continue;
		snprintf(name, sizeof(name), "kwcache%d", cpu);
		/* On an error (too many areas) the CPU keeps its reserve. */
		if (cma_init_reserved_mem(base, end - base, pageblock_order, name,
					  &kw_cache_cma[cpu]))
			pr_warn("kw.cache: no CMA area for CPU%d, which keeps its reserve\n", cpu);
	}
}

static int __init kw_cpu_setup(void)
{
	struct kw_cpu *cpu = wasm_kw_cpu;

	if (kw_abi_version() != KW_ABI_VERSION)
		panic("kwemu ABI version %u, kernel expects %u",
		      kw_abi_version(), KW_ABI_VERSION);
	kw_cpu_init(cpu, kw_cpu_size);
	/* Every CPU's caches start alike: with all of it, or able to grow. */
	if (cpu->cache_size < kw_cpu_size)
		kw_cache_lend();
	cpu->cache_hold = !!kw_cache_cma[0];
	kw_isa_init(cpu);
	cpu->phys_base = 0;
	cpu->irq_pending = &wasm_host_irqs;
	kw_set_pgd(cpu, __pa(swapper_pg_dir));
	kw_loaded_mm = &init_mm;
	return 0;
}
early_initcall(kw_cpu_setup);

#ifdef CONFIG_SMP
/* A secondary CPU sets up its kwemu (smp.c), with the ISA CPU 0 enabled. */
void kw_cpu_start(void)
{
	struct kw_cpu *cpu = wasm_kw_cpu;

	kw_cpu_init(cpu, kw_cpu_size);
	cpu->cache_hold = !!kw_cache_cma[smp_processor_id()];
	kw_set_isa(cpu, kw_isa_enabled());
	cpu->phys_base = 0;
	cpu->irq_pending = kw_irq_word_of(smp_processor_id());
	kw_set_pgd(cpu, __pa(swapper_pg_dir));
	kw_loaded_mm = &init_mm;
}
#endif

#ifdef CONFIG_SMP
/*
 * Lazy TLB: running a kthread or idle, a CPU keeps the user mm it had
 * (kw_loaded_mm, still in that mm's mm_cpumask) without using it. A flush
 * does not wait for such a CPU (an idle one would have to wake its host
 * thread): it marks the CPU stale instead, and the CPU flushes when it
 * switches back to that mm (as x86 does). The pairing:
 *   flusher:          stale = 1; smp_mb(); lazy?  skip : IPI
 *   back to the mm:   lazy = 0;  smp_mb(); stale? flush
 * so either the flusher sees the CPU in use and waits for it, or the CPU
 * sees the mark. A lazy CPU runs no user code and does no uaccess walk
 * (its task has no mm; kthread_use_mm() goes through switch_mm()), and
 * kwemu walks the table only when it runs user code and caches no table
 * entries, so page tables may be freed without its answer as well (x86
 * still waits then, for its hardware's speculative walks). Switching to
 * another mm drops everything anyway (kw_set_pgd()).
 */
static DEFINE_PER_CPU(int, kw_tlb_lazy);
static DEFINE_PER_CPU(int, kw_tlb_stale);

/*
 * The callers' smp_mb__after_spinlock() (__schedule(), exit_mm(),
 * kthread_unuse_mm()) orders this CPU's user stores before the mark, for
 * kw_flush_later().
 */
void enter_lazy_tlb(struct mm_struct *mm, struct task_struct *tsk)
{
	kw_prog_switch(0);
	if (mm != &init_mm)
		this_cpu_write(kw_tlb_lazy, 1);
}

/*
 * The yield to the host every 20 ms while the guest is busy (traps.c, irq.c).
 * The host's event loop may take milliseconds there (on a secondary: the
 * engine's finalizers and collections of freed JIT modules; on CPU 0 the
 * devices too), and the CPU takes no interrupt meanwhile. It runs no user
 * code and does no uaccess walk in it, so a flush need not wait for it: it
 * counts as lazy (above) until it is back, and then flushes everything if a
 * flusher marked it, before it runs user code again. A kthread may already
 * be in lazy TLB mode; keep it so across the yield.
 */
void kw_yield_to_host(void)
{
	bool was_lazy = this_cpu_read(kw_tlb_lazy);

	if (!was_lazy)
		smp_store_release(this_cpu_ptr(&kw_tlb_lazy), 1);
	wasm_yield();
	if (!was_lazy) {
		this_cpu_write(kw_tlb_lazy, 0);
		smp_mb();
		if (this_cpu_read(kw_tlb_stale)) {
			this_cpu_write(kw_tlb_stale, 0);
			kw_flush_tlb_all(wasm_kw_cpu);
		}
	}
}
#endif

void switch_mm(struct mm_struct *prev, struct mm_struct *next,
	       struct task_struct *task)
{
	kw_prog_switch(kw_prog(next));
#ifdef CONFIG_SMP
	if (next == kw_loaded_mm) {
		if (this_cpu_read(kw_tlb_lazy)) {
			this_cpu_write(kw_tlb_lazy, 0);
			smp_mb();
			if (this_cpu_read(kw_tlb_stale)) {
				this_cpu_write(kw_tlb_stale, 0);
				kw_flush_tlb_all(wasm_kw_cpu);
			}
		}
		return;
	}
	/*
	 * In the mask and in use before the page table is loaded: a flusher
	 * either sees both and waits for this CPU, or changed the table before
	 * the smp_mb() (which pairs with those of kw_flush_cpus() and
	 * kw_flush_later()), so that this CPU's walks see the change;
	 * kw_set_pgd() drops everything older. The previous mm is still
	 * referenced (lazy TLB refcount), and nothing of it stays cached here.
	 */
	cpumask_set_cpu(smp_processor_id(), mm_cpumask(next));
	this_cpu_write(kw_tlb_lazy, 0);
	smp_mb();
	this_cpu_write(kw_tlb_stale, 0);
	kw_set_pgd(wasm_kw_cpu, __pa(next->pgd));
	cpumask_clear_cpu(smp_processor_id(), mm_cpumask(kw_loaded_mm));
#else
	if (next == kw_loaded_mm)
		return;
	kw_set_pgd(wasm_kw_cpu, __pa(next->pgd));
#endif
	kw_loaded_mm = next;
}

#ifdef CONFIG_SMP
struct kw_flush {
	struct mm_struct *mm;	/* NULL: every mm */
	unsigned long start, end;	/* end 0: the whole mm */
};

static void kw_flush_local(void *info)
{
	const struct kw_flush *f = info;

	if (f->mm && f->mm != kw_loaded_mm)
		return;
	if (f->end)
		kw_flush_tlb_range(wasm_kw_cpu, f->start, f->end);
	else
		kw_flush_tlb_all(wasm_kw_cpu);
}

/*
 * Whether @cpu may flush later instead of answering a flush now: it is in
 * lazy TLB mode (above; kw_yield_to_host() too), or its kwemu is inside a
 * JIT compile, a few hundred microseconds of host time in which the CPU
 * takes no interrupt (kw_emu.h, "Flushes during a JIT compile"). In one, kwemu runs no user
 * code and reads no user memory or page table, and at its end, if it sees
 * flush_all, it flushes everything (as kw_flush_tlb_all()) before it runs
 * user code again. The same pairing as for lazy TLB:
 *   flusher:  flush_all = 1; smp_mb();      jit_busy (acquire)?  skip : IPI
 *   kwemu:    jit_busy = 0;  full barrier;  flush_all (xchg 0)?  flush
 * The acquires pair with kwemu's release store of jit_busy = 1 (and with
 * kw_yield_to_host()'s of kw_tlb_lazy, or the barrier before
 * enter_lazy_tlb()'s), so the user stores that CPU made before are visible
 * here before the caller frees or reuses their pages (as csd_unlock() makes
 * them when the CPU answers). A flush of a range becomes a flush of
 * everything there.
 */
static bool kw_flush_later(int cpu)
{
	struct kw_cpu *k = kw_cpus[cpu];

	if (READ_ONCE(per_cpu(kw_tlb_lazy, cpu))) {
		WRITE_ONCE(per_cpu(kw_tlb_stale, cpu), 1);
		smp_mb();
		if (smp_load_acquire(&per_cpu(kw_tlb_lazy, cpu)))
			return true;
	}
	if (READ_ONCE(k->jit_busy)) {
		WRITE_ONCE(k->flush_all, 1);
		smp_mb();
		if (smp_load_acquire(&k->jit_busy))
			return true;
	}
	return false;
}

/*
 * Flush here and on every other CPU in @mask (every online CPU if NULL),
 * waiting for those that cannot flush later.
 */
static void kw_flush_cpus(const struct cpumask *mask, struct kw_flush *f)
{
	int self = get_cpu(), cpu;
	cpumask_t wait;

	kw_flush_local(f);
	/*
	 * The caller's page table change before the read of the mask: pairs
	 * with switch_mm(), which adds its CPU and then walks the table. The
	 * acquire pairs with the removal of a CPU that used the mm before: its
	 * user stores are visible here, as in kw_flush_later().
	 */
	smp_mb();
	BUILD_BUG_ON(NR_CPUS > BITS_PER_LONG);
	wait.bits[0] = smp_load_acquire(&(mask ?: cpu_online_mask)->bits[0]);
	for_each_cpu(cpu, &wait) {
		if (cpu == self || kw_flush_later(cpu))
			__cpumask_clear_cpu(cpu, &wait);
	}
	if (!cpumask_empty(&wait))
		smp_call_function_many(&wait, kw_flush_local, f, true);
	put_cpu();
}

/* Flush here and on every other CPU that has @mm loaded. */
static void kw_flush_mm(struct mm_struct *mm, unsigned long start,
			unsigned long end)
{
	struct kw_flush f = { .mm = mm, .start = start, .end = end };

	kw_flush_cpus(mm_cpumask(mm), &f);
}

/*
 * Every CPU. One in lazy TLB mode need not answer either: it flushes when
 * it takes its mm again, and another mm drops everything (kw_set_pgd()).
 */
void flush_tlb_all(void)
{
	struct kw_flush f = { };

	kw_flush_cpus(NULL, &f);
}

void flush_tlb_mm(struct mm_struct *mm)
{
	kw_flush_mm(mm, 0, 0);
}

void flush_tlb_page(struct vm_area_struct *vma, unsigned long addr)
{
	kw_flush_mm(vma->vm_mm, addr & PAGE_MASK, (addr & PAGE_MASK) + PAGE_SIZE);
}

void flush_tlb_range(struct vm_area_struct *vma, unsigned long start,
		     unsigned long end)
{
	kw_flush_mm(vma->vm_mm, start, end);
}

/*
 * A PTE that became present, writable, young or dirty with the same page
 * (the cases that end here, and the spurious-fault flush) needs no other
 * CPU's flush: kwemu caches only translations that allowed the access
 * when they were filled, never a non-present or narrower entry that would
 * hide the new one (separate read and write TLBs; a miss walks the table),
 * so another CPU at worst walks again. Every change that removes access or
 * moves the page flushes first (ptep_clear_flush(), flush_tlb_*()). The
 * local flush only mirrors riscv's update_mmu_cache_range().
 */
void update_mmu_cache_range(struct vm_fault *vmf, struct vm_area_struct *vma,
			    unsigned long addr, pte_t *ptep, unsigned int nr)
{
	if (vma->vm_mm == kw_loaded_mm)
		kw_flush_tlb_range(wasm_kw_cpu, addr,
				   addr + (unsigned long)nr * PAGE_SIZE);
}

void kw_flush_tlb_fix_spurious_fault(struct vm_area_struct *vma,
				     unsigned long addr)
{
	if (vma->vm_mm == kw_loaded_mm)
		kw_flush_tlb_range(wasm_kw_cpu, addr & PAGE_MASK,
				   (addr & PAGE_MASK) + PAGE_SIZE);
}

/*
 * The fault path's update (pgtable.h; generic: compare, then a plain store
 * of @entry, built from an older read): keep a D bit set since.
 */
int ptep_set_access_flags(struct vm_area_struct *vma, unsigned long address,
			  pte_t *ptep, pte_t entry, int dirty)
{
	unsigned long old = pte_val(READ_ONCE(*ptep)), new;

	do {
		new = pte_val(entry) | (old & _PAGE_DIRTY);
		if (old == new)
			return 0;
	} while (!try_cmpxchg(&pte_val(*ptep), &old, new));
	kw_flush_tlb_fix_spurious_fault(vma, address);
	return 1;
}
#else
void flush_tlb_all(void)
{
	kw_flush_tlb_all(wasm_kw_cpu);
}

void flush_tlb_mm(struct mm_struct *mm)
{
	if (mm == kw_loaded_mm)
		kw_flush_tlb_all(wasm_kw_cpu);
}

void flush_tlb_page(struct vm_area_struct *vma, unsigned long addr)
{
	if (vma->vm_mm == kw_loaded_mm)
		kw_flush_tlb_range(wasm_kw_cpu, addr & PAGE_MASK,
				   (addr & PAGE_MASK) + PAGE_SIZE);
}

void flush_tlb_range(struct vm_area_struct *vma, unsigned long start,
		     unsigned long end)
{
	if (vma->vm_mm == kw_loaded_mm)
		kw_flush_tlb_range(wasm_kw_cpu, start, end);
}

void update_mmu_cache_range(struct vm_fault *vmf, struct vm_area_struct *vma,
			    unsigned long addr, pte_t *ptep, unsigned int nr)
{
	if (vma->vm_mm == kw_loaded_mm)
		kw_flush_tlb_range(wasm_kw_cpu, addr,
				   addr + (unsigned long)nr * PAGE_SIZE);
}
#endif

/*
 * The kernel wrote user code (copy_to_user_page(): ptrace's POKETEXT,
 * /proc/PID/mem), which kwemu does not track as it tracks its guest's own
 * stores: a ptrace breakpoint must take effect, and its removal too, even
 * in a block decoded or compiled before. A flush of the page makes every
 * CPU check its blocks there against memory before running them again, as
 * IC IVAU would. A write to a private mapping went to a page of this mm
 * alone (a forced write broke COW), so flushing this mm's CPUs is enough,
 * and nothing runs from a page that is not executable. A shared page may
 * be code at any address of any mm: flush every CPU.
 */
void flush_icache_user_page(struct vm_area_struct *vma, struct page *page,
			    unsigned long addr, int len)
{
	if (vma->vm_flags & VM_SHARED)
		flush_tlb_all();
	else if (vma->vm_flags & VM_EXEC)
		flush_tlb_range(vma, addr & PAGE_MASK, PAGE_ALIGN(addr + len));
}

/* mm teardown: never leave the emulator pointing at a freed page table. */
void kw_mm_release(struct mm_struct *mm)
{
#ifdef CONFIG_SMP
	int self = get_cpu();

	if (mm == kw_loaded_mm) {
		kw_set_pgd(wasm_kw_cpu, __pa(swapper_pg_dir));
		cpumask_clear_cpu(self, mm_cpumask(mm));
		kw_loaded_mm = &init_mm;
	}
	/* Another CPU switches away before its lazy reference goes. */
	WARN_ON_ONCE(cpumask_any(mm_cpumask(mm)) < nr_cpu_ids);
	put_cpu();
#else
	if (mm == kw_loaded_mm) {
		kw_set_pgd(wasm_kw_cpu, __pa(swapper_pg_dir));
		kw_loaded_mm = &init_mm;
	}
#endif
}
