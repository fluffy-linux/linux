// SPDX-License-Identifier: GPL-2.0-only
/*
 * Page faults and user memory access.
 *
 * User memory is reachable only through the Sv39 page tables. Faults come
 * from two places: the kwemu CPU (KW_EV_FAULT while running user code) and
 * the uaccess helpers below, which walk the tables in software and fault
 * pages in as a hardware page-table walker + fault handler would.
 */

#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/perf_event.h>
#include <linux/ratelimit.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <linux/hugetlb.h>
#include <asm/entry.h>
#include <asm/kw_emu.h>
#include <asm/kwcpu.h>
#include <asm/pgtable.h>
#include <asm/tlbflush.h>

/*
 * Find the PTE for @addr in @mm, or NULL if no page table covers it. Runs
 * without the mmap lock or the PTE lock, as a hardware walker: another CPU
 * may clear an entry meanwhile (free_pgtables() after munmap() downgraded
 * to a read lock), so each level is read once and the next table found
 * from that value (as gup-fast does); the table itself stays allocated
 * until that CPU's flush, which waits for this one (kw_user_addr()).
 */
static pte_t *kw_walk(struct mm_struct *mm, unsigned long addr)
{
	pgd_t *pgd = pgd_offset(mm, addr);
	p4d_t p4d = __p4d(READ_ONCE(p4d_val(*p4d_offset(pgd, addr))));
	pud_t pud;
	pmd_t pmd;

	if (p4d_none(p4d) || !p4d_present(p4d))
		return NULL;
	pud = __pud(READ_ONCE(pud_val(*(p4d_pgtable(p4d) + pud_index(addr)))));
	if (pud_none(pud) || !pud_present(pud))
		return NULL;
	pmd = __pmd(READ_ONCE(pmd_val(*(pud_pgtable(pud) + pmd_index(addr)))));
	if (pmd_none(pmd) || !(pmd_val(pmd) & _PAGE_PRESENT))
		return NULL;
	return (pte_t *)pmd_page_vaddr(pmd) + pte_index(addr);
}

static bool access_error(unsigned int access, struct vm_area_struct *vma)
{
	switch (access) {
	case KW_ACCESS_EXEC:
		return !(vma->vm_flags & VM_EXEC);
	case KW_ACCESS_WRITE:
		return !(vma->vm_flags & VM_WRITE);
	default:
		return !(vma->vm_flags & (VM_READ | VM_WRITE));
	}
}

/*
 * Set A/D (@bits) in the PTE at @ptep, which held @v. On SMP atomically, as
 * a hardware walker does: the generic code changes PTEs under the PTE lock
 * but this runs without it, so a plain store could bring back a PTE that
 * another CPU just cleared or write-protected (pgtable.h makes those
 * atomic too). False if the PTE changed meanwhile.
 */
static bool kw_set_ad(pte_t *ptep, unsigned long v, unsigned long bits)
{
#ifdef CONFIG_SMP
	return try_cmpxchg((unsigned long *)ptep, &v, v | bits);
#else
	set_pte(ptep, __pte(v | bits));
	return true;
#endif
}

/*
 * What a hardware walker with Svadu would do: the mapping allows the access
 * but A (or D for a store) is clear. Returns true if fixed.
 */
static bool kw_fixup_ad(struct mm_struct *mm, unsigned long addr,
			unsigned int access)
{
	pte_t *ptep = kw_walk(mm, addr);
	unsigned long v, need;

	if (!ptep)
		return false;
	v = pte_val(READ_ONCE(*ptep));
	if (!(v & _PAGE_PRESENT) || !(v & _PAGE_USER))
		return false;
	need = access == KW_ACCESS_WRITE ? _PAGE_WRITE :
	       access == KW_ACCESS_EXEC ? _PAGE_EXEC : _PAGE_READ;
	if (!(v & need))
		return false;
	need = _PAGE_ACCESSED | (access == KW_ACCESS_WRITE ? _PAGE_DIRTY : 0);
	if ((v & need) != need && !kw_set_ad(ptep, v, need))
		return false;	/* changed under us: the full fault path decides */
	kw_flush_tlb_range(wasm_kw_cpu, addr & PAGE_MASK,
			   (addr & PAGE_MASK) + PAGE_SIZE);
	return true;
}

/*
 * Fault in @addr for @access. Returns 0 on success, otherwise the
 * VM_FAULT_* error (or VM_FAULT_SIGSEGV with *code set) for the caller.
 */
static vm_fault_t kw_handle_fault(struct pt_regs *regs, unsigned long addr,
				  unsigned int access, bool user, int *code)
{
	struct mm_struct *mm = current->mm;
	unsigned int flags = FAULT_FLAG_DEFAULT;
	struct vm_area_struct *vma;
	vm_fault_t fault;

	*code = SEGV_MAPERR;
	/*
	 * Only a fatal signal ends a kernel access (the uaccess walk, below),
	 * so it also waits killable only, as GUP without FOLL_INTERRUPTIBLE:
	 * with FAULT_FLAG_INTERRUPTIBLE any pending signal would end each
	 * wait at once (handle_userfault()) and the retries would spin, and
	 * the kernel does not poll the tick in such a loop, so on UP the task
	 * that would resolve the fault might never run.
	 */
	if (user)
		flags |= FAULT_FLAG_USER;
	else
		flags &= ~FAULT_FLAG_INTERRUPTIBLE;
	if (access == KW_ACCESS_WRITE)
		flags |= FAULT_FLAG_WRITE;
	else if (access == KW_ACCESS_EXEC)
		flags |= FAULT_FLAG_INSTRUCTION;

	perf_sw_event(PERF_COUNT_SW_PAGE_FAULTS, 1, regs, addr);

retry:
	vma = lock_mm_and_find_vma(mm, addr, regs);
	if (unlikely(!vma))
		return VM_FAULT_SIGSEGV;

	if (unlikely(access_error(access, vma))) {
		mmap_read_unlock(mm);
		*code = SEGV_ACCERR;
		return VM_FAULT_SIGSEGV;
	}

	fault = handle_mm_fault(vma, addr, flags, regs);

	/*
	 * fault_signal_pending(), with @user for user_mode(regs): the uaccess
	 * walk passes no regs. Only a fatal signal ends a kernel access (it
	 * fails with EFAULT); any signal ends a user fault, which comes again
	 * if the instruction runs again after the handler.
	 */
	if (unlikely((fault & VM_FAULT_RETRY) &&
		     (fatal_signal_pending(current) ||
		      (user && signal_pending(current)))))
		return user ? 0 : VM_FAULT_SIGSEGV;

	if (fault & VM_FAULT_COMPLETED)
		return 0;

	if (unlikely(fault & VM_FAULT_RETRY)) {
		flags |= FAULT_FLAG_TRIED;
		goto retry;
	}

	mmap_read_unlock(mm);
	return fault & VM_FAULT_ERROR;
}

/*
 * The line for an unhandled SIGSEGV (show_unhandled_signals), as arm64's:
 * ratelimited first, then pc with the file and file offset it is in
 * (print_vma_addr()), so the instruction can be found in the binary
 * without a debugger.
 */
static void kw_show_segv(struct pt_regs *regs, const char *what,
			 unsigned long addr, unsigned int access)
{
	static DEFINE_RATELIMIT_STATE(rs, DEFAULT_RATELIMIT_INTERVAL,
				      DEFAULT_RATELIMIT_BURST);

	if (!show_unhandled_signals || !unhandled_signal(current, SIGSEGV) ||
	    !__ratelimit(&rs))
		return;
	pr_info("%s[%d]: %s at %lx pc %llx", current->comm,
		task_pid_nr(current), what, addr, regs->user.pc);
	print_vma_addr(KERN_CONT " in ", regs->user.pc);
	pr_cont(" sp %llx lr %llx (%s)\n", regs->user.sp, regs->user.x[30],
		access == KW_ACCESS_WRITE ? "write" :
		access == KW_ACCESS_EXEC ? "exec" : "read");
}

void do_user_page_fault(struct pt_regs *regs, unsigned long addr,
			unsigned int access)
{
	struct mm_struct *mm = current->mm;
	vm_fault_t fault;
	int code;

	if (addr < TASK_SIZE && kw_fixup_ad(mm, addr, access))
		return;

	if (addr >= TASK_SIZE) {
		kw_show_segv(regs, "fault above TASK_SIZE", addr, access);
		force_sig_fault(SIGSEGV, SEGV_MAPERR, (void __user *)addr);
		return;
	}

	fault = kw_handle_fault(regs, addr, access, true, &code);
	if (likely(!fault))
		return;

	if (fault & VM_FAULT_OOM)
		pagefault_out_of_memory();
	else if (fault & (VM_FAULT_SIGBUS | VM_FAULT_HWPOISON |
			  VM_FAULT_HWPOISON_LARGE))
		force_sig_fault(SIGBUS, BUS_ADRERR, (void __user *)addr);
	else {
		kw_show_segv(regs, "segfault", addr, access);
		force_sig_fault(SIGSEGV, code, (void __user *)addr);
	}
}

/* ---------------------------------------------------------------------- */

/*
 * The kernel address of @len bytes (within one page) at user @uaddr, faulted
 * in. SMP: valid until the caller's next poll point (an interrupt enable,
 * cpu_relax(), idle), which the copies below do not reach: a CPU that
 * unmaps the page or frees the page table waits for this CPU's answer to
 * its TLB shootdown first (tlb.c), as gup-fast relies on interrupts being
 * off.
 */
void *kw_user_addr(const void __user *uaddr, size_t len, bool write)
{
	unsigned long addr = (unsigned long)uaddr;
	struct mm_struct *mm = current->mm;
	int rounds = 0, code;

	/*
	 * As a hardware MMU retries the access after every fault it took,
	 * walk again for as long as the fault handler succeeds: another
	 * thread of the mm may take the access away again before the walk
	 * (on SMP: MADV_DONTNEED zaps under the mmap read lock, fork
	 * write-protects for COW, mprotect(), migration), or change the PTE
	 * while the fault sleeps, which then succeeds without mapping it.
	 * Only a real error (SIGSEGV, SIGBUS, OOM), a fatal signal (checked
	 * each time round, as GUP does, so that the loop stays killable) or
	 * pagefault_disable() ends it. The 10000 rounds are a backstop for a
	 * fault handler that reports success without ever mapping the page:
	 * on UP nothing else would end the loop (no other task runs, and the
	 * kernel does not poll the tick). Under host load other threads were
	 * seen to take the page away up to 17 times in a row.
	 */
	if (!mm || addr >= TASK_SIZE || TASK_SIZE - addr < len)
		return NULL;

	for (;;) {
		pte_t *ptep = kw_walk(mm, addr);
		unsigned long v = ptep ? pte_val(READ_ONCE(*ptep)) : 0;
		unsigned long need = _PAGE_PRESENT | _PAGE_USER |
				     (write ? _PAGE_WRITE : _PAGE_READ);

		if ((v & need) == need) {
			unsigned long ad = _PAGE_ACCESSED |
					   (write ? _PAGE_DIRTY : 0);

			if ((v & ad) != ad) {
				if (!kw_set_ad(ptep, v, ad))
					continue;	/* changed under us: walk again */
				kw_flush_tlb_range(wasm_kw_cpu, addr & PAGE_MASK,
						   (addr & PAGE_MASK) + PAGE_SIZE);
			}
			return (void *)((__page_val_to_pfn(v) << PAGE_SHIFT) |
					(addr & ~PAGE_MASK));
		}

		if (faulthandler_disabled())
			return NULL;
		if (rounds) {
			/* Lost the page again since the last fault. */
			if (fatal_signal_pending(current))
				return NULL;
			if (rounds >= 10000) {
				pr_warn_once("%s[%d]: %d faults at %lx did not map it (pte %lx)\n",
					     current->comm, task_pid_nr(current),
					     rounds, addr, v);
				return NULL;
			}
			cond_resched();
		}
		rounds++;
		if (kw_handle_fault(NULL, addr,
				    write ? KW_ACCESS_WRITE : KW_ACCESS_READ,
				    false, &code))
			return NULL;
	}
}

static inline unsigned long chunk_len(unsigned long addr, unsigned long n)
{
	unsigned long left = PAGE_SIZE - (addr & ~PAGE_MASK);

	return n < left ? n : left;
}

unsigned long raw_copy_from_user(void *to, const void __user *from,
				 unsigned long n)
{
	unsigned long addr = (unsigned long)from;

	if (kw_prog(current->mm))
		return wasm_prog_copy_from(kw_prog(current->mm), to, from, n);
	while (n) {
		unsigned long len = chunk_len(addr, n);
		void *p = kw_user_addr((void __user *)addr, len, false);

		if (!p)
			break;
		memcpy(to, p, len);
		to += len;
		addr += len;
		n -= len;
	}
	return n;
}
EXPORT_SYMBOL(raw_copy_from_user);

unsigned long raw_copy_to_user(void __user *to, const void *from,
			       unsigned long n)
{
	unsigned long addr = (unsigned long)to;

	if (kw_prog(current->mm))
		return wasm_prog_copy_to(kw_prog(current->mm), to, from, n);
	while (n) {
		unsigned long len = chunk_len(addr, n);
		void *p = kw_user_addr((void __user *)addr, len, true);

		if (!p)
			break;
		memcpy(p, from, len);
		from += len;
		addr += len;
		n -= len;
	}
	return n;
}
EXPORT_SYMBOL(raw_copy_to_user);

unsigned long __clear_user(void __user *to, unsigned long n)
{
	unsigned long addr = (unsigned long)to;

	if (kw_prog(current->mm))
		return wasm_prog_clear(kw_prog(current->mm), to, n);
	while (n) {
		unsigned long len = chunk_len(addr, n);
		void *p = kw_user_addr((void __user *)addr, len, true);

		if (!p)
			break;
		memset(p, 0, len);
		addr += len;
		n -= len;
	}
	return n;
}
EXPORT_SYMBOL(__clear_user);
