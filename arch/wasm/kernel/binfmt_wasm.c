// SPDX-License-Identifier: GPL-2.0-only
/*
 * WebAssembly programs (prog.c tells the whole story): their files, and their
 * memory.
 *
 * A file, whether program, ld.so or library, is a WebAssembly module that
 * begins with an ELF file, in a section of its own: headers, names,
 * relocations and data, but no code. This kernel reads the ELF file, as
 * binfmt_elf.c does; the host reads the rest. In the ELF file an address from
 * 4 GiB on is a function: 4 GiB + k is number k in the file's part of the
 * process's function table.
 *
 * execve() lays out, from below, the C stack, the program and its interpreter
 * (ld.so), and enters the interpreter, which gets the auxiliary vector and does
 * the rest: it reads each library into memory that it takes from its heap, and
 * asks for the library's instance. Nothing is ever mapped.
 */

#include <linux/binfmts.h>
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/elf.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/oom.h>
#include <linux/random.h>
#include <linux/sched/signal.h>
#include <linux/sched/task_stack.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/swap.h>
#include <linux/syscalls.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <asm/progs.h>
#include <asm/tlbflush.h>
#include <asm/wasm.h>
#include "../../../fs/mount.h"

/* The ELF file begins at this byte: behind the module's header and that of the section it is in. */
#define KW_PROG_ELF		24
/* The "address" of a file's first function. */
#define KW_PROG_FUNCTIONS	SZ_4G
/* A program's memory grows by pages of this size, WebAssembly's, and no further than this. */
#define KW_PROG_MAX		SZ_4G
/*
 * The C stack, unless the file says how much or the limit less. Half of what
 * Linux gives elsewhere: there a stack takes the pages that were touched, here
 * the whole of it, at once, from what the browser gives all programs; and it
 * needs less, as calls and most variables are on the engine's stack, which a
 * program that recurses uses up long before.
 */
#define KW_PROG_STACK		SZ_4M
/*
 * What a program is told as its limit (RLIMIT_STACK). Its calls take room on
 * the engine's own stack, which it can't see, and which ends first: on the C
 * stack are only the variables whose address is taken. V8 gives 984 KB to each
 * stack of JSPI's, on which a task of this kernel runs. Who asks how deep it may
 * go, as Python does, means that one, and can only guess how much of it a call
 * takes: hence a fifth less.
 */
#define KW_PROG_STACK_LIMIT	(768 * SZ_1K)

/*
 * What tells @file. A mount is in it because the files of an image may have
 * the same times in every version of a package, and device numbers are used
 * again; its unique number is not. Not the mount that @file was opened by: a
 * sandbox (bwrap) has mounts of its own of the same images, and would get
 * every module anew. The oldest one of the filesystem's that is left: another
 * filesystem never has that. False if the file changed just now: it may
 * do so again within a tick of its ctime. (While the module is sent, writers
 * don't matter: this is from before, and will never be true again.)
 */
static bool kw_prog_identify(struct file *file, struct kw_prog_file *id)
{
	struct timespec64 now;
	struct kstat st;

	if (vfs_getattr(&file->f_path, &st, STATX_BASIC_STATS, AT_STATX_SYNC_AS_STAT))
		return false;
	id->mount = U64_MAX;
	scoped_guard(mount_locked_reader)
		for (struct mount *m = file->f_path.mnt->mnt_sb->s_mounts; m; m = m->mnt_next_for_sb)
			id->mount = min(id->mount, m->mnt_id_unique);
	id->dev = new_encode_dev(st.dev);
	id->ino = st.ino;
	id->size = st.size;
	id->mtime = timespec64_to_ns(&st.mtime);
	id->ctime = timespec64_to_ns(&st.ctime);
	ktime_get_real_ts64(&now);
	return timespec64_to_ns(&now) - id->ctime >= 2 * NSEC_PER_SEC;
}

/*
 * "kw.trust": all files are the system's own (below). Only a test machine sets
 * it, which runs what was built just now from a filesystem that it can write to.
 */
static bool kw_prog_trust __ro_after_init;
static int __init kw_prog_trust_param(char *arg)
{
	kw_prog_trust = true;
	pr_notice("programs: every file is trusted (kw.trust)\n");
	return 0;
}
early_param("kw.trust", kw_prog_trust_param);

/*
 * Is @file the system's own, as root has installed it: in an image that nobody
 * can write to, and that nobody else can have mounted? (Users may mount some
 * filesystems in a namespace of their own, or with a server of their own.) Such
 * code looks at the clock wherever it could compute for long, and changes
 * nothing but its process's memory, as the linker has made it so. Of other code
 * nobody knows that.
 */
bool kw_prog_installed(struct file *file)
{
	struct super_block *sb = file_inode(file)->i_sb;

	return kw_prog_trust ||
	       (sb_rdonly(sb) && sb->s_user_ns == &init_user_ns && !(sb->s_type->fs_flags & FS_USERNS_MOUNT));
}

/* The host needs several times as much memory as a file has bytes to look through it: a user's may have so many. */
#define KW_PROG_LARGEST		SZ_64M

/* What @file has from @pos to @end (or to where it ends now, if that is before) to the host. */
int kw_prog_send(struct file *file, int number, loff_t pos, loff_t end)
{
	/* The most that the allocator always finds in one piece: a program must not fail to start because the memory is in many. */
	const size_t size = PAGE_SIZE << PAGE_ALLOC_COSTLY_ORDER;
	ssize_t n = -ENOMEM;
	void *buf;

	end = min(end, i_size_read(file_inode(file)));
	if (end - pos > KW_PROG_LARGEST && !kw_prog_installed(file)) {
		pr_info_ratelimited("%pD cannot run: a user's program can have %d MB at most\n", file, KW_PROG_LARGEST / SZ_1M);
		return -EFBIG;
	}
	buf = kmalloc(size, GFP_KERNEL);
	while (buf && (n = kernel_read(file, buf, min_t(loff_t, size, end - pos), &pos)) > 0) {
		wasm_prog_send(number, buf, n);
		cond_resched();
	}
	kfree(buf);
	return n;
}

/* A number as WebAssembly writes it, at *@at; its end becomes *@at. */
static u32 kw_prog_leb(const u8 **at, const u8 *end)
{
	u32 n = 0;
	int shift = 0;

	while (*at < end && shift < 32) {
		u8 b = *(*at)++;

		n |= (u32)(b & 127) << shift;
		shift += 7;
		if (!(b & 128))
			break;
	}
	return n;
}

/*
 * A file's last section, "resume", is a second module, half of all its bytes:
 * the code that builds a program's stack again from its frames (prog.c). It is
 * needed only where a process has such frames, and most have none. Returns
 * where that section begins, and in *@second its content; in *@first where the
 * file's first section ends, which is "linux.elf": the engine has no use for
 * that, and would keep it.
 */
static loff_t kw_prog_second_at(struct file *file, loff_t *first, loff_t *second)
{
	loff_t size = i_size_read(file_inode(file)), at = 8;
	int sections = 0;
	u8 b[24];

	/* (Our linker makes some twenty.) */
	while (at < size && ++sections <= 1000) {
		loff_t pos = at;
		ssize_t n = kernel_read(file, b, sizeof(b), &pos);
		const u8 *p = b + 1, *end = b + n, *name;
		loff_t next;

		if (n <= 0)
			return n ?: -ENOEXEC;
		next = kw_prog_leb(&p, end);
		next += at + (p - b);
		if (at == 8)
			*first = next;
		if (!b[0] && next == size) {
			name = p;
			if (kw_prog_leb(&name, end) == 6 && end - name >= 6 && !memcmp(name, "resume", 6)) {
				*second = at + (name - b) + 6;
				return at;
			}
		}
		at = next;
	}
	pr_info_ratelimited("%pD cannot run: %s\n", file, at < size ? "it has too many sections" :
			    "it has no section \"resume\" at its end: it cannot leave its stack");
	return -ENOEXEC;
}

/* The host's answer; if that is an error, its reason goes to the log: the system call returns but a number. */
static long kw_prog_told(struct file *file, long ret)
{
	if (ret < 0) {
		char why[160];

		wasm_prog_why(why, sizeof(why));
		pr_info_ratelimited("%pD cannot run: %s\n", file, why);
	}
	return ret;
}

/* What is in the ELF file of a file, and where that lies in a process. */
struct kw_prog_image {
	struct file *file;
	int number;			/* the host's */
	struct elf_phdr *headers;
	unsigned int count;
	unsigned long phoff, entry;	/* entry: which one of its functions (a library has none) */
	unsigned long size, align;	/* its data's in the memory */
	unsigned long functions;
	unsigned long stack;		/* what it asks for, or 0 */
	const struct elf_phdr *interpreter;
	unsigned long base;		/* where its data begin in the memory, */
	long table;			/* and its functions in the table */
};

static int kw_prog_read(struct file *file, void *buf, size_t len, unsigned long offset)
{
	loff_t pos = KW_PROG_ELF + offset;
	ssize_t n = kernel_read(file, buf, len, &pos);

	return n == len ? 0 : n < 0 ? n : -ENOEXEC;
}

/* The host has the module of @file, from before or from now on: its number for the file. wasm_prog_close() has to follow, also after an error, if there is a number. */
static int kw_prog_module(struct file *file, int *number)
{
	/* (What the kernel starts itself, init above all, root has chosen.) */
	bool user = current->mm && !kw_prog_installed(file);
	loff_t first = 8, at = MAX_LFS_FILESIZE, second = 0, pos = 0;
	unsigned int wait = 20;		/* us */
	struct kw_prog_file id;
	u8 magic[4];
	int err;

	*number = wasm_prog_file(kw_prog_identify(file, &id) ? &id : NULL, user, file);
	if (*number > 0)
		return 0;
	if (!*number)
		return -ENOMEM;
	*number = -*number;
	if (kernel_read(file, magic, sizeof(magic), &pos) != sizeof(magic) || memcmp(magic, "\0asm", sizeof(magic)))
		return -ENOEXEC;
	if (IS_ENABLED(CONFIG_SMP))
		at = kw_prog_second_at(file, &first, &second);
	if (at < 0)
		return at;
	err = kw_prog_send(file, *number, 0, 8) ?: kw_prog_send(file, *number, first, at);
	if (err)
		return err;
	while ((err = wasm_prog_sent(*number, second)) == -EBUSY) {
		if (fatal_signal_pending(current))
			return -EINTR;
		/* (Its other threads tell it that they are done in its event loop.) */
		kw_yield_to_host();
		usleep_range(wait, 2 * wait);
		wait = min(2 * wait, 1000);
	}
	kw_prog_told(file, err);
	/* (What can be written to could be something else later.) */
	if (!err && !sb_rdonly(file_inode(file)->i_sb))
		err = kw_prog_second(*number, file);
	return err;
}

/* kw_prog_close() has to follow, also after an error. */
static int kw_prog_open(struct file *file, struct kw_prog_image *im)
{
	struct elfhdr e;
	unsigned int i;
	int err;

	memset(im, 0, sizeof(*im));
	im->file = file;
	err = kw_prog_read(file, &e, sizeof(e), 0);
	if (err)
		return err;
	if (memcmp(e.e_ident, ELFMAG, SELFMAG) || !elf_check_arch(&e) || e.e_type != ET_DYN ||
	    e.e_phentsize != sizeof(*im->headers) || !e.e_phnum || e.e_phnum > 64)
		return -ENOEXEC;
	im->headers = kmalloc_array(e.e_phnum, sizeof(*im->headers), GFP_KERNEL);
	if (!im->headers)
		return -ENOMEM;
	im->count = e.e_phnum;
	im->phoff = e.e_phoff;
	im->entry = e.e_entry - KW_PROG_FUNCTIONS;
	im->align = 16;
	err = kw_prog_read(file, im->headers, im->count * sizeof(*im->headers), im->phoff);
	if (err)
		return err;

	for (i = 0; i < im->count; i++) {
		const struct elf_phdr *ph = &im->headers[i];

		switch (ph->p_type) {
		case PT_LOAD:
			if (ph->p_vaddr >= KW_PROG_FUNCTIONS) {
				im->functions = ph->p_memsz;
				break;
			}
			if (ph->p_memsz > KW_PROG_MAX || ph->p_filesz > ph->p_memsz ||
			    ph->p_align > KW_PROG_MAX || (ph->p_align && !is_power_of_2(ph->p_align)))
				return -ENOEXEC;
			im->size = max(im->size, ph->p_vaddr + ph->p_memsz);
			im->align = max(im->align, ph->p_align);
			break;
		case PT_INTERP:
			im->interpreter = ph;
			break;
		case PT_GNU_STACK:
			im->stack = ph->p_memsz;
			break;
		}
	}
	if (im->stack > KW_PROG_MAX)
		return -ENOEXEC;

	return kw_prog_module(file, &im->number);
}

static void kw_prog_close(struct kw_prog_image *im)
{
	if (im->number)
		wasm_prog_close(im->number);
	kfree(im->headers);
}

/* The program's interpreter, as open_exec() gives it, or NULL if it names none. */
static struct file *kw_prog_interpreter(const struct kw_prog_image *im)
{
	const struct elf_phdr *ph = im->interpreter;
	struct file *interpreter;
	char *name;
	int err;

	if (!ph)
		return NULL;
	if (ph->p_filesz < 2 || ph->p_filesz > PATH_MAX)
		return ERR_PTR(-ENOEXEC);
	name = kmalloc(ph->p_filesz, GFP_KERNEL);
	if (!name)
		return ERR_PTR(-ENOMEM);
	err = kw_prog_read(im->file, name, ph->p_filesz, ph->p_offset);
	if (!err && name[ph->p_filesz - 1])
		err = -ENOEXEC;
	interpreter = err ? ERR_PTR(err) : open_exec(name);
	kfree(name);
	return interpreter;
}

/*
 * instance (fd, memory, -1): ld.so has read a file's data to @memory, and wants
 * its functions. They get the places at the end of the process's table, never
 * others: those of another file could go to the next process with that file's
 * instance. The one system call that Linux has not. With @memory -1 it only
 * makes the file's module ready, for the programs that will want it (kwprogs,
 * of the guest's tools): nothing is read if the host has it, and ENOEXEC says
 * that the file is no module.
 */
#define KW_NR_INSTANCE	1000
static long kw_prog_instance_fd(int fd, unsigned long memory, long table)
{
	CLASS(fd, f)(fd);
	struct kw_prog_image im;
	long ret;

	if (fd_empty(f) || !(fd_file(f)->f_mode & FMODE_READ))
		return -EBADF;
	if (path_noexec(&fd_file(f)->f_path))
		return -EPERM;
	if (memory == -1UL) {
		int number;

		ret = kw_prog_module(fd_file(f), &number);
		if (number)
			wasm_prog_close(number);
		return ret;
	}
	if (table != -1)
		return -EINVAL;
	ret = kw_prog_open(fd_file(f), &im);
	if (!ret)
		ret = kw_prog_told(im.file, wasm_prog_instance(kw_prog(current->mm), im.number, memory, -1, im.functions));
	kw_prog_close(&im);
	return ret;
}

/*
 * The books. A program's memory is not this kernel's, but it is the process's:
 * mm->brk is its end, and all of it counts as resident, as nobody can say what
 * was touched. So ps, the limits and the OOM killer see it.
 */
static void kw_prog_count(struct mm_struct *mm, long bytes)
{
	add_mm_counter(mm, MM_ANONPAGES, bytes / (long)PAGE_SIZE);
}

static void kw_prog_extend(struct mm_struct *mm, unsigned long bytes)
{
	mm->brk += bytes;
	mm->total_vm += bytes >> PAGE_SHIFT;
	mm->data_vm += bytes >> PAGE_SHIFT;
	kw_prog_count(mm, bytes);
}

/*
 * The host has no more memory for programs, and somebody asks for @bytes. As
 * when this kernel's own is used up, the largest process has to go
 * (mm/oom_kill.c). But if with them that is the one that asks, it is told so,
 * ENOMEM, and nobody dies. True if there may be some now.
 */
static bool kw_prog_make_room(unsigned long bytes)
{
	struct oom_control oc = { .gfp_mask = GFP_KERNEL };
	unsigned long total = totalram_pages() + total_swap_pages;
	struct task_struct *p;
	bool larger = false;

	if (fatal_signal_pending(current))
		return false;
	scoped_guard(rcu) {
		long mine = oom_badness(current, total) + (bytes >> PAGE_SHIFT);

		for_each_process(p)
			larger |= oom_badness(p, total) > mine;
	}
	if (!larger)
		return false;
	mutex_lock(&oom_lock);
	larger = out_of_memory(&oc);
	mutex_unlock(&oom_lock);
	/* It ends when it runs. */
	schedule_timeout_killable(1);
	return larger;
}
/* The host can also say -EBUSY: some is being freed, ask again in a moment. */
#define kw_prog_ask(bytes, call) ({				\
	long __ret;						\
								\
	do							\
		__ret = (call);					\
	while ((__ret == -EBUSY && !schedule_timeout_killable(1) && !fatal_signal_pending(current)) || \
	       (__ret == -ENOMEM && kw_prog_make_room(bytes))); \
	__ret;							\
})

static bool kw_prog_may_have(struct mm_struct *mm, unsigned long bytes)
{
	return bytes <= wasm_prog_most() * KW_PROG_PAGE - mm->brk &&
	       bytes <= rlimit(RLIMIT_AS) - min(rlimit(RLIMIT_AS), mm->total_vm << PAGE_SHIFT) &&
	       bytes <= rlimit(RLIMIT_DATA) - min(rlimit(RLIMIT_DATA), mm->data_vm << PAGE_SHIFT);
}

/*
 * mmap() has one use here: a program gets more memory, zeroed, at its memory's
 * end. All else that mmap() does is made of that and read() in the C library,
 * which also keeps what munmap() gives back: Wasm's memories never shrink.
 */
static long kw_prog_mmap(unsigned long len, unsigned long flags)
{
	struct mm_struct *mm = current->mm;
	long ret;

	if ((flags & (MAP_TYPE | MAP_ANONYMOUS | MAP_FIXED | MAP_FIXED_NOREPLACE)) != (MAP_PRIVATE | MAP_ANONYMOUS))
		return -ENOSYS;
	if (!len || len > KW_PROG_MAX)
		return len ? -ENOMEM : -EINVAL;
	len = ALIGN(len, KW_PROG_PAGE);
	if (mmap_write_lock_killable(mm))
		return -EINTR;
	ret = -ENOMEM;
	if (kw_prog_may_have(mm, len))
		ret = kw_prog_ask(len, wasm_prog_grow(kw_prog(mm), (mm->brk + len) / KW_PROG_PAGE));
	if (!ret) {
		ret = mm->brk;
		kw_prog_extend(mm, len);
	}
	mmap_write_unlock(mm);
	return ret;
}

/*
 * fork(): the parent is at rest. Below its stack pointer there is nothing that
 * the child needs. (Unless that is not in the first stack: for a thread's all
 * counts, as a pointer into the first stack may be left.)
 */
int kw_prog_dup(struct mm_struct *oldmm, struct mm_struct *mm)
{
	unsigned long sp = current_pt_regs()->user.sp;
	int prog;

	if (!kw_prog(oldmm))
		return 0;
	prog = kw_prog_ask(mm->brk, wasm_prog_fork(kw_prog(oldmm), sp < oldmm->start_stack ? sp : 0));
	if (prog < 0)
		return prog;
	mm->context.prog = prog;
	kw_prog_count(mm, mm->brk);
	return 0;
}

void kw_prog_exit_mm(struct mm_struct *mm)
{
	if (!kw_prog(mm))
		return;
	wasm_prog_free(kw_prog(mm));
	mm->context.prog = 0;
	kw_prog_count(mm, -mm->brk);
}

/*
 * System calls that mean something else for a program, or can't work: what the
 * refused ones return is an address in the process's mm, where the program has
 * nothing; and clone3() starts a child behind the end of its stack, where no
 * function's address can be (kw_prog_clone()). True if the answer is in x0.
 */
bool kw_prog_syscall_differs(struct pt_regs *regs, long nr)
{
	u64 *x = regs->user.x;

	switch (nr) {
	case __NR_mmap:
		x[0] = kw_prog_mmap(x[1], x[3]);
		return true;
	case KW_NR_INSTANCE:
		x[0] = kw_prog_instance_fd(x[0], x[1], x[2]);
		return true;
	case __NR_brk:
	case __NR_mremap:
	case __NR_shmat:
	case __NR_io_setup:
	case __NR_clone3:
		x[0] = -ENOSYS;
		return true;
	}
	return false;
}

/* What is on the first stack besides pointers to strings and the strings. */
#define KW_PROG_AUXV	(2 * 16)
#define KW_PROG_SEED	16

/* The addresses of @n strings and a NULL to *@sp. The first string is at *@at, which becomes their end. */
static int kw_prog_pointers(unsigned long __user **sp, int n, unsigned long *at)
{
	for (; n; n--) {
		unsigned long len = strnlen_user((char __user *)*at, MAX_ARG_STRLEN);

		if (!len || put_user(*at, (*sp)++))
			return -EFAULT;
		*at += len;
	}
	return put_user(0UL, (*sp)++);
}

/*
 * The program's first stack, as every Linux program finds it: argc, argv, the
 * environment, the auxiliary vector, and above them the strings. Those are in
 * the mm's pages, from bprm->p to @top, and the program gets a copy at the same
 * addresses. bprm->p becomes the stack pointer.
 */
static int kw_prog_stack(struct linux_binprm *bprm, unsigned long top, const struct kw_prog_image *program, unsigned long base)
{
	struct mm_struct *mm = current->mm;
	const struct cred *cred = current_cred();
	unsigned long at, len, random;
	unsigned long __user *sp;
	u8 seed[KW_PROG_SEED];

	for (at = bprm->p; at < top; at += len) {
		void *page;

		len = min(top - at, PAGE_SIZE - offset_in_page(at));
		page = kw_user_addr((void __user *)at, len, false);
		if (!page || copy_to_user((void __user *)at, page, len))
			return -EFAULT;
	}
	get_random_bytes(seed, sizeof(seed));
	random = bprm->p - sizeof(seed);
	if (copy_to_user((void __user *)random, seed, sizeof(seed)))
		return -EFAULT;

	/* Also /proc/PID/auxv; the addresses are the program's. */
	const unsigned long auxv[KW_PROG_AUXV] = {
		AT_PAGESZ, KW_PROG_PAGE,
		AT_CLKTCK, CLOCKS_PER_SEC,
		AT_PHDR, program->base + program->phoff,
		AT_PHENT, sizeof(struct elf_phdr),
		AT_PHNUM, program->count,
		AT_BASE, base,
		AT_ENTRY, program->table + program->entry,
		AT_UID, from_kuid_munged(cred->user_ns, cred->uid),
		AT_EUID, from_kuid_munged(cred->user_ns, cred->euid),
		AT_GID, from_kgid_munged(cred->user_ns, cred->gid),
		AT_EGID, from_kgid_munged(cred->user_ns, cred->egid),
		AT_SECURE, bprm->secureexec,
		AT_RANDOM, random,
		AT_EXECFN, bprm->exec,
		AT_MINSIGSTKSZ, signal_minsigstksz,
		AT_NULL, 0,
	};
	BUILD_BUG_ON(sizeof(auxv) > sizeof(mm->saved_auxv));
	memset(mm->saved_auxv, 0, sizeof(mm->saved_auxv));
	memcpy(mm->saved_auxv, auxv, sizeof(auxv));

	sp = (unsigned long __user *)round_down(random - sizeof(auxv) -
			(1 + bprm->argc + 1 + bprm->envc + 1) * sizeof(*sp), 16);
	bprm->p = (unsigned long)sp;
	if (put_user((unsigned long)bprm->argc, sp++))
		return -EFAULT;
	mm->arg_end = mm->arg_start;
	if (kw_prog_pointers(&sp, bprm->argc, &mm->arg_end))
		return -EFAULT;
	mm->env_end = mm->env_start = mm->arg_end;
	if (kw_prog_pointers(&sp, bprm->envc, &mm->env_end))
		return -EFAULT;
	return copy_to_user(sp, auxv, sizeof(auxv)) ? -EFAULT : 0;
}

/* Copy the file's data to their place in the process that runs. (What the file has no bytes for is zero already.) */
static int kw_prog_load(const struct kw_prog_image *im)
{
	unsigned int i;

	for (i = 0; i < im->count; i++) {
		const struct elf_phdr *ph = &im->headers[i];
		loff_t pos = KW_PROG_ELF + ph->p_offset, end = pos + ph->p_filesz;

		if (ph->p_type != PT_LOAD || ph->p_vaddr >= KW_PROG_FUNCTIONS)
			continue;
		while (pos < end) {
			ssize_t n = vfs_read(im->file, (char __user *)(im->base + ph->p_vaddr + ph->p_filesz - (end - pos)), end - pos, &pos);

			if (n <= 0)
				return n ?: -ENOEXEC;
		}
	}
	return 0;
}

static struct linux_binfmt wasm_format;

static int load_wasm_binary(struct linux_binprm *bprm)
{
	struct kw_prog_image program, ld = { };	/* (ld stays so if there is none) */
	struct file *interpreter;
	unsigned long stack, room, size;
	int prog, err;

	if (memcmp(bprm->buf, "\0asm\1\0\0\0", 8))
		return -ENOEXEC;

	/* First all that may fail, so that the caller of execve() hears of it. */
	err = kw_prog_open(bprm->file, &program);
	if (err)
		goto out_program;
	interpreter = kw_prog_interpreter(&program);
	err = PTR_ERR_OR_ZERO(interpreter);
	if (err)
		goto out_program;
	if (interpreter) {
		/* If it is not readable, the process is not either. */
		would_dump(bprm, interpreter);
		err = kw_prog_open(interpreter, &ld);
		if (err)
			goto out;
	}
	err = -ENOEXEC;
	if (program.entry >= program.functions || (interpreter && ld.entry >= ld.functions))
		goto out;

	/* From below: the stack, which then can't grow into anything, the program, the interpreter. */
	stack = max(bprm->rlim_stack.rlim_cur, KW_PROG_PAGE);
	if (stack >= KW_PROG_STACK_LIMIT) { /* that says nothing about the C stack */
		stack = KW_PROG_STACK;
		bprm->rlim_stack.rlim_cur = KW_PROG_STACK_LIMIT;
	}
	stack = ALIGN(program.stack ?: stack, KW_PROG_PAGE);
	program.base = ALIGN(stack, program.align);
	ld.base = ALIGN(program.base + program.size, max(ld.align, 1UL));
	size = ALIGN(ld.base + ld.size, KW_PROG_PAGE);
	err = -E2BIG;
	/* Linux's rule: arguments get a quarter of the stack, at most. */
	room = STACK_TOP - bprm->p + KW_PROG_SEED + (KW_PROG_AUXV + 1 + bprm->argc + 1 + bprm->envc + 1) * sizeof(long) + 16;
	if (room > stack / 4)
		goto out;
	err = -ENOMEM;
	if (!kw_prog_may_have(bprm->mm, size))
		goto out;
	err = prog = kw_prog_told(program.file, kw_prog_ask(size, wasm_prog_new(size / KW_PROG_PAGE, program.number)));
	if (err < 0)
		goto out;
	/* From here on it goes with the mm, whatever happens. */
	bprm->mm->context.prog = prog;
	kw_prog_extend(bprm->mm, size);

	/* Places in the table: none has number 0, which is NULL. */
	program.table = 1;
	ld.table = program.table + program.functions;
	err = kw_prog_told(program.file, wasm_prog_instance(prog, program.number, program.base, program.table, program.functions));
	if (err >= 0 && interpreter)
		err = kw_prog_told(ld.file, wasm_prog_instance(prog, ld.number, ld.base, ld.table, ld.functions));
	if (err < 0)
		goto out;

	err = begin_new_exec(bprm);
	if (err)
		goto out;

	/* User memory is the program's now. */
	setup_new_exec(bprm);
	set_binfmt(&wasm_format);
	err = setup_arg_pages(bprm, stack, EXSTACK_DISABLE_X);
	if (!err)
		err = kw_prog_load(&program);
	if (!err && interpreter)
		err = kw_prog_load(&ld);
	if (!err)
		err = kw_prog_stack(bprm, stack, &program, interpreter ? ld.base : 0);
	if (err)
		goto out;
	current->mm->start_stack = bprm->p;
	current->mm->start_brk = size;
	finalize_exec(bprm);
	start_thread(current_pt_regs(), interpreter ? ld.table + ld.entry : program.table + program.entry, bprm->p);
out:
	if (interpreter) {
		kw_prog_close(&ld);
		exe_file_allow_write_access(interpreter);
		fput(interpreter);
	}
out_program:
	kw_prog_close(&program);
	return err;
}

static struct linux_binfmt wasm_format = {
	.module		= THIS_MODULE,
	.load_binary	= load_wasm_binary,
};

static int __init init_wasm_binfmt(void)
{
	register_binfmt(&wasm_format);
	return 0;
}
core_initcall(init_wasm_binfmt);
