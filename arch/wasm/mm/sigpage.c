// SPDX-License-Identifier: GPL-2.0-only
/*
 * The signal return trampoline page (there is no vDSO). Mapped read+exec
 * into every process at exec; a handler whose sigaction has no
 * SA_RESTORER returns to it through x30 (signal.c).
 */

#include <linux/binfmts.h>
#include <linux/elf.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/mman.h>

static struct page *sigpage;

static int sigpage_mremap(const struct vm_special_mapping *sm,
			  struct vm_area_struct *new_vma)
{
	current->mm->context.sigpage = new_vma->vm_start;
	return 0;
}

static const struct vm_special_mapping sigpage_mapping = {
	.name = "[sigpage]",
	.pages = &sigpage,
	.mremap = sigpage_mremap,
};

static int __init sigpage_init(void)
{
	u32 *insn;

	sigpage = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!sigpage)
		return -ENOMEM;
	insn = page_address(sigpage);
	insn[0] = 0xd2801168;	/* mov x8, #139 (__NR_rt_sigreturn) */
	insn[1] = 0xd4000001;	/* svc #0 */
	return 0;
}
arch_initcall(sigpage_init);

int arch_setup_additional_pages(struct linux_binprm *bprm, int uses_interp)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long addr;
	int ret = 0;

	if (mmap_write_lock_killable(mm))
		return -EINTR;

	addr = get_unmapped_area(NULL, 0, PAGE_SIZE, 0, 0);
	if (IS_ERR_VALUE(addr)) {
		ret = addr;
		goto out;
	}

	/*
	 * VM_MAYWRITE lets a debugger set a breakpoint here, as in arm64's
	 * vDSO: the mapping is private, so the write goes to a copy.
	 */
	vma = _install_special_mapping(mm, addr, PAGE_SIZE,
				       VM_READ | VM_EXEC |
				       VM_MAYREAD | VM_MAYWRITE | VM_MAYEXEC,
				       &sigpage_mapping);
	if (IS_ERR(vma)) {
		ret = PTR_ERR(vma);
		goto out;
	}
	mm->context.sigpage = addr;
out:
	mmap_write_unlock(mm);
	return ret;
}
