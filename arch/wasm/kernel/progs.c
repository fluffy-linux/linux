// SPDX-License-Identifier: GPL-2.0-only
/*
 * WebAssembly programs on several CPUs (prog.c tells the whole story, for one).
 *
 * Each CPU is a thread of the host's, with an engine of its own. Of what makes
 * a process, only its memory and its files' compiled modules can be given to
 * another thread; table, instances, globals and shim cannot. So the process is
 * described here, in this kernel's memory, which all CPUs share, and each CPU's
 * host makes what the description says when the process is about to run there
 * (kw_prog_ready()), and keeps it for the next time. This file has the
 * functions that a kernel for one CPU imports from the host (asm/prog.h).
 *
 * Messages. A thread gives a memory or a module to another by a message, which
 * arrives when the receiver returns to its event loop: never while its kernel
 * runs. The kernel can return there from any place that may sleep, and counts
 * for each CPU what was sent and what has arrived. So:
 *
 * - A memory is used only when every CPU's host has it, and functions for it:
 *   then any code of this kernel can copy from and to it, on any CPU, at any
 *   time. They are used again and again, and from the first program on some are
 *   made ahead (kw_progs_more()). CPU 0's host has the first one when the clock
 *   runs, without which no program may.
 * - A module may still be on its way when a CPU needs it: kw_prog_ready() waits.
 *
 * A program looks at one word of its memory whether the kernel wants it (prog.c,
 * "Its time"); its threads on several CPUs have the same. So that word has a bit
 * for each CPU. The host's clock sets those of the CPUs that run programs, and
 * kw_irq_raise() that of the CPU it interrupts; each CPU clears its own only.
 */

#include <linux/delay.h>
#include <linux/file.h>
#include <linux/hashtable.h>
#include <linux/jhash.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/moduleparam.h>
#include <linux/proc_fs.h>
#include <linux/sched/mm.h>
#include <linux/sched/stat.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <asm/irq.h>
#include <asm/progs.h>
#include <asm/tlbflush.h>
#include <asm/wasm.h>
#include "../../../fs/mount.h"

/* Host imports, module "unkernel" (js/core/progs.ts). None of them suspends; each answers for its own CPU. */

/* Pieces of a file (@len 0: forget those that were sent, it begins anew); all were sent: compile it, for all CPUs (its second module begins at @second); forget it. */
void wasm_prog_piece(int file, const void *bytes, unsigned long len)
	__unkernel_import(wasm_prog_piece);
/*
 * A file about to be sent is number @ino in the image that is mounted from
 * @source. If the host has its module from before this kernel ran, it is that
 * file's from now on: returns where the second module begins. Else 0.
 */
long wasm_prog_kept(int file, const char *source, unsigned int len, u64 ino)
	__unkernel_import(wasm_prog_kept);
int wasm_prog_compile(int file, u64 second, bool user)
	__unkernel_import(wasm_prog_compile);
/* The pieces were its second module. */
void wasm_prog_second(int file)
	__unkernel_import(wasm_prog_second);
void wasm_prog_forget_file(int file)
	__unkernel_import(wasm_prog_forget_file);

/* A new memory of @pages zero pages, for all CPUs: its number is to be @prog. The hosts set their bits in *@known, and read *@end. */
int wasm_prog_memory(int prog, unsigned long pages, const u64 *end, const u32 *known)
	__unkernel_import(wasm_prog_memory);
/* All hosts are to let go of it, and take their bits away. */
void wasm_prog_memory_drop(int prog)
	__unkernel_import(wasm_prog_memory_drop);
/* All hosts' engines are to look now for memories that nobody has any more. */
void wasm_prog_collect(void)
	__unkernel_import(wasm_prog_collect);
int wasm_prog_memory_grow(int prog, unsigned long pages)
	__unkernel_import(wasm_prog_memory_grow);
/* Another CPU has made it grow. */
void wasm_prog_memory_grown(int prog)
	__unkernel_import(wasm_prog_memory_grown);
/* What it has, in pages: its program can make it grow, too. */
unsigned int wasm_prog_memory_size(int prog)
	__unkernel_import(wasm_prog_memory_size);
void wasm_prog_memory_wipe(int prog, unsigned long from, unsigned long to)
	__unkernel_import(wasm_prog_memory_wipe);
int wasm_prog_memory_copy(int to, int from, unsigned long at, unsigned long end)
	__unkernel_import(wasm_prog_memory_copy);

/*
 * Instances of the first @count of @parts on this CPU; the first @have are there.
 * 0; or 1, if that is code of a user's that could change more than its memory; or
 * an error: -EAGAIN if a module is still on its way. What the CPU has from another
 * @life of this memory is not used.
 */
struct kw_part;
int wasm_prog_ready(int prog, struct kw_part *const *parts, unsigned int have, unsigned int count, u32 life)
	__unkernel_import(wasm_prog_ready);
/* What the programs' memories may have together, in pages. */
unsigned long wasm_prog_limit(void)
	__unkernel_import(wasm_prog_limit);

struct kw_prog_cpu kw_prog_cpus[NR_CPUS];

/* The clock's thread (js/core/progs.ts): 1 while it sleeps, because no CPU runs a program. */
u32 kw_prog_clock;

/* Files. */

enum { KW_FILE_SENT = 1 };

struct kw_file {
	struct hlist_node hash;
	struct list_head lru;		/* while nobody uses it */
	struct kw_prog_file id;
	u32 number;			/* never used again for another file */
	int users;			/* processes, and those who have it in hand */
	int state;			/* 0: somebody is sending it; KW_FILE_SENT; or an error */
	bool known;			/* it is in kw_files, by its id */
	bool user;			/* it is not the system's own */
	/* Its second module begins at this byte. Until it is sent, whoever uses the file keeps it open. */
	loff_t second;
	bool second_sent;
	struct file *file;
};

/*
 * So many are kept that nobody uses. The engine keeps the machine code that it
 * made of a module as long as that. Of files that users bring, who may make a
 * new one every minute, no more than so many bytes are kept.
 */
#define KW_FILES	1024
#define KW_FILES_USERS	SZ_128M

static DEFINE_MUTEX(kw_files_lock);
static DEFINE_HASHTABLE(kw_files, 8);
static DEFINE_XARRAY_ALLOC1(kw_file_numbers);
static LIST_HEAD(kw_files_unused);
static unsigned int kw_files_unused_count;
static u64 kw_files_unused_users;	/* bytes */
static DECLARE_WAIT_QUEUE_HEAD(kw_files_wait);

/* These with kw_files_lock. */
static void kw_file_free(struct kw_file *f)
{
	wasm_prog_forget_file(f->number);
	xa_erase(&kw_file_numbers, f->number);
	kfree(f);
}

static void kw_file_unused(struct kw_file *f, bool unused)
{
	if (unused)
		list_add_tail(&f->lru, &kw_files_unused);
	else
		list_del(&f->lru);
	kw_files_unused_count += unused ? 1 : -1;
	if (f->user)
		kw_files_unused_users += unused ? f->id.size : -f->id.size;
}

static void kw_file_put(struct kw_file *f)
{
	struct kw_file *next;

	if (--f->users)
		return;
	if (f->file)
		fput(f->file);
	f->file = NULL;
	if (!f->known) {
		kw_file_free(f);
		return;
	}
	kw_file_unused(f, true);
	/* The oldest go first. */
	list_for_each_entry_safe(f, next, &kw_files_unused, lru) {
		if (kw_files_unused_count <= KW_FILES && kw_files_unused_users <= KW_FILES_USERS)
			break;
		if (kw_files_unused_count <= KW_FILES && !f->user)
			continue;
		kw_file_unused(f, false);
		hash_del(&f->hash);
		kw_file_free(f);
	}
}

static void kw_file_get(struct kw_file *f, struct file *file)
{
	if (!f->users++ && f->known)
		kw_file_unused(f, false);
	if (file && !f->file && !f->second_sent)
		f->file = get_file(file);
}

/* Sending has ended, with KW_FILE_SENT or an error: then the next one who wants this file sends it again. */
static void kw_file_state(struct kw_file *f, int state)
{
	WRITE_ONCE(f->state, state);
	if (state != KW_FILE_SENT && f->known) {
		hash_del(&f->hash);
		f->known = false;
	}
	wake_up_all(&kw_files_wait);
}

int wasm_prog_file(const struct kw_prog_file *id, bool user, struct file *file)
{
	u32 key = id ? jhash(id, sizeof(*id), 0) : 0;
	static u32 next;
	struct kw_file *f;
	const char *source;
	long kept;
	int err;

	mutex_lock(&kw_files_lock);
again:
	if (id) {
		hash_for_each_possible(kw_files, f, hash, key) {
			if (memcmp(&f->id, id, sizeof(*id)) || f->user != user)
				continue;
			kw_file_get(f, file);
			mutex_unlock(&kw_files_lock);
			if (READ_ONCE(f->state) == KW_FILE_SENT)
				return f->number;
			/* Whoever sends it reads it and compiles it: no signal has to end this. */
			wait_event(kw_files_wait, READ_ONCE(f->state));
			if (READ_ONCE(f->state) == KW_FILE_SENT)
				return f->number;
			mutex_lock(&kw_files_lock);
			kw_file_put(f);
			goto again;
		}
	}
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	err = f ? xa_alloc_cyclic(&kw_file_numbers, &f->number, f, XA_LIMIT(1, INT_MAX), &next, GFP_KERNEL) : -ENOMEM;
	if (err < 0) {
		mutex_unlock(&kw_files_lock);
		kfree(f);
		return 0;
	}
	f->users = 1;
	f->user = user;
	f->file = get_file(file);
	if (id) {
		f->id = *id;
		f->known = true;
		hash_add(kw_files, &f->hash, key);
	}
	/* (Of other mounts a user may have said what they are mounted from.) */
	source = user ? NULL : real_mount(file->f_path.mnt)->mnt_devname;
	kept = source ? wasm_prog_kept(f->number, source, strlen(source), file_inode(file)->i_ino) : 0;
	if (kept) {
		f->second = kept;
		f->state = KW_FILE_SENT;
	}
	mutex_unlock(&kw_files_lock);
	return kept ? f->number : -f->number;
}

void wasm_prog_send(int file, const void *bytes, unsigned long len)
{
	wasm_prog_piece(file, bytes, len);
}

/*
 * Its second module, for all CPUs: a program has frames of this file, or the
 * file could change. This CPU's host has it then; another one's may have to
 * take its mail first.
 */
int kw_prog_second(int file, struct file *from)
{
	struct kw_file *f = xa_load(&kw_file_numbers, file);
	static DEFINE_MUTEX(sending);
	int err = 0;

	guard(mutex)(&sending);
	if (f->second_sent)
		return 0;
	if (!from)
		from = f->file;
	/* (Whoever did this before may have been killed while it read.) */
	wasm_prog_piece(file, NULL, 0);
	err = kw_prog_send(from, file, f->second, MAX_LFS_FILESIZE);
	if (err)
		return err;
	wasm_prog_second(file);
	mutex_lock(&kw_files_lock);
	f->second_sent = true;
	if (f->file)
		fput(f->file);
	f->file = NULL;
	mutex_unlock(&kw_files_lock);
	return 0;
}

int wasm_prog_sent(int file, loff_t second)
{
	struct kw_file *f = xa_load(&kw_file_numbers, file);
	int err = wasm_prog_compile(file, second, f->user);

	if (err == -EBUSY)
		return err;
	f->second = second;
	mutex_lock(&kw_files_lock);
	kw_file_state(f, err ?: KW_FILE_SENT);
	mutex_unlock(&kw_files_lock);
	return err;
}

void wasm_prog_close(int file)
{
	struct kw_file *f;

	mutex_lock(&kw_files_lock);
	f = xa_load(&kw_file_numbers, file);
	if (!f->state)
		kw_file_state(f, -EIO);
	kw_file_put(f);
	mutex_unlock(&kw_files_lock);
}

/* Memories, and the processes that have them. */

/* One of a process's files. The hosts read this. */
struct kw_part {
	u32 file, memory, table, functions;
};

/* They lie in pieces that never move, as other CPUs read them. */
#define KW_PIECE	128
#define KW_PIECES	16

#define KW_PROGS	256
/* A new memory's size: most programs are smaller. */
#define KW_PROG_FIRST	96
/* A memory grows by a quarter at least, and by so many pages: the engine tells every instance of the process each time. */
#define KW_PROG_STEP	64UL
/* So many wait for a new process, */
#define KW_PROGS_FREE	6
/* and of those that ended processes have left so many before one of them serves another program: until then it may have the instances for the same one. */
#define KW_PROGS_SPARE	12
/* More than this many don't stay (kw_progs_thin()). The desktop leaves 31. */
#define KW_PROGS_KEPT	48
/* And so many when no process has ended for a while: each has some 10 MB of the computer's memory. */
#define KW_PROGS_REST	6
#define KW_PROGS_CALM	(5 * HZ)

static struct kw_prog_memory {
	u64 end;			/* the process's memory ends here: its size in bytes */
	u32 known;			/* the CPUs whose hosts have it, a bit each */
	enum { KW_NONE, KW_FREE, KW_USED, KW_DROPPED, KW_CLEANED } state;
	unsigned long pages;		/* what it has: another process may have had more */
	unsigned long dirty;		/* so many of them may not be zero */
	/*
	 * A program can write to all that its memory has, also beyond the end that
	 * this kernel has given it. So what earlier ones could reach, @old pages, is
	 * not zero for certain: from page @clean on nobody has looked. That is done
	 * when a process gets it.
	 */
	unsigned long clean, old;
	bool spoilt;			/* code ran in it that could have changed more than the memory: */
	u32 life;			/* then this begins anew when the process has ended */
	u64 left;			/* when its last process ended, by kw_progs_left; 0: it never had one */
	/* The process's files are the first @count. Behind them, up to @filled, are those that the last one had, in case that this one wants the same. */
	unsigned int count, filled;
	struct kw_part *part[KW_PIECES];
	/* So many of them each CPU has instances of. */
	unsigned int ready[NR_CPUS];
	/* fork()'s child, which has not run yet: it had better begin there, or -1. */
	int cpu;
	/* So many forks copy it: the process's threads wait. */
	atomic_t still;
} kw_progs[KW_PROGS];

/* /proc/kwprogs */
struct kw_prog_stats {
	unsigned long parts, ready, ready_ns, waited, taken, warm, coming, copied, left, left_cold;
};
static DEFINE_PER_CPU(struct kw_prog_stats, kw_prog_stats);

static DEFINE_SPINLOCK(kw_progs_lock);
static u64 kw_progs_left;
/*
 * What all memories have together, and what those had that were dropped since
 * the engines collected last, which have them still, for all we know. A
 * browser's tab may have so much memory, touched or not (Chrome: RLIMIT_DATA,
 * 8 GiB on a PC with 16), and when the engine itself gets none any more, for
 * code or a stack, that is the tab's end. So the sum has a limit.
 */
static atomic_long_t kw_progs_pages, kw_progs_garbage;
static unsigned int kw_progs_count;
/* The host has no addresses for another memory. */
static bool kw_progs_full;

static struct kw_part *kw_part(struct kw_prog_memory *p, unsigned int i)
{
	return &p->part[i / KW_PIECE][i % KW_PIECE];
}

static u32 kw_cpus_online(void)
{
	return cpumask_bits(cpu_online_mask)[0];
}

/* Give the CPUs that sleep a chance to take what was sent to them. */
static void kw_prog_mail(void)
{
	int cpu;

	for_each_online_cpu(cpu)
		if (cpu != raw_smp_processor_id() && kw_prog_mail_due(cpu))
			kw_irq_raise(cpu, BIT(KW_IPI_MAIL));
}

static bool kw_progs_fits(long more)
{
	return atomic_long_read(&kw_progs_pages) + atomic_long_read(&kw_progs_garbage) + more <= (long)wasm_prog_limit();
}

/* @more pages, if the sum allows it. */
static bool kw_progs_charge(long more)
{
	if (atomic_long_add_return(more, &kw_progs_pages) + atomic_long_read(&kw_progs_garbage) <= (long)wasm_prog_limit())
		return true;
	atomic_long_sub(more, &kw_progs_pages);
	return false;
}

/* Nobody has this one any more, whose state is KW_DROPPED now. */
static void kw_prog_drop(int prog)
{
	atomic_long_add(kw_progs[prog].pages, &kw_progs_garbage);
	atomic_long_sub(kw_progs[prog].pages, &kw_progs_pages);
	wasm_prog_memory_drop(prog);
}

/*
 * Memories never shrink, and what a process has touched of its one stays the
 * host's until the memory goes. So the largest of those that are free go,
 * until the others have at most @keep pages together, or they had @need.
 */
static void kw_progs_drop(unsigned long keep, unsigned long need)
{
	unsigned long had = 0;

	for (;;) {
		unsigned long all = 0;
		int n, largest = 0;

		spin_lock(&kw_progs_lock);
		for (n = 1; n < kw_progs_count; n++) {
			/* (A host that does not have it yet could not let go of it.) */
			if (kw_progs[n].state != KW_FREE || kw_cpus_online() & ~READ_ONCE(kw_progs[n].known))
				continue;
			all += kw_progs[n].pages;
			if (!largest || kw_progs[n].pages > kw_progs[largest].pages)
				largest = n;
		}
		if (all <= keep || had >= need) {
			spin_unlock(&kw_progs_lock);
			break;
		}
		kw_progs[largest].state = KW_DROPPED;
		spin_unlock(&kw_progs_lock);
		had += kw_progs[largest].pages;
		kw_prog_drop(largest);
	}
	if (had)
		kw_prog_mail();
}

static DEFINE_MUTEX(kw_progs_collecting);
static unsigned int kw_progs_collected;

/*
 * All engines collect what was dropped (with kw_progs_collecting). That has to
 * stay rare: each stands still for 0.1 s and more, and V8 also throws away what
 * its first compiler has made.
 */
static void kw_progs_collect(void)
{
	unsigned long garbage = atomic_long_read(&kw_progs_garbage);
	int cpu;

	wasm_prog_collect();
	/* Until every host has: then it has taken all that was sent to it. */
	for_each_online_cpu(cpu) {
		while (cpu != raw_smp_processor_id() && kw_prog_mail_due(cpu) && !fatal_signal_pending(current)) {
			kw_irq_raise(cpu, BIT(KW_IPI_MAIL));
			usleep_range(200, 1000);
		}
	}
	atomic_long_sub(garbage, &kw_progs_garbage);
	kw_progs_full = false;
	WRITE_ONCE(kw_progs_collected, kw_progs_collected + 1);
}

/*
 * There is no room for @more pages: the sum would be too large, or the host has
 * refused. First the engines collect what was dropped, then memories go that
 * wait for a process. True if it is worth to ask again.
 */
static bool kw_progs_room(unsigned long more)
{
	unsigned int before = READ_ONCE(kw_progs_collected);
	unsigned long garbage;
	bool refused;

	guard(mutex)(&kw_progs_collecting);
	refused = kw_progs_fits(more);
	/* Somebody else has made room, while this one waited to begin. */
	if (kw_progs_collected != before && refused)
		return true;
	garbage = atomic_long_read(&kw_progs_garbage);
	if (garbage < more)
		kw_progs_drop(0, more - garbage);
	garbage = atomic_long_read(&kw_progs_garbage);
	if (!garbage)
		return false;
	kw_progs_collect();
	return refused ? garbage >= more : kw_progs_fits(more);
}

/*
 * Each memory takes 8 GiB of addresses, however small it is, and a browser's
 * tab has 1 TiB (Chrome) for these and for all else that it does. So after a
 * crowd of programs no more than @keep wait; who waited longest goes.
 */
static void kw_progs_thin(unsigned int keep)
{
	bool any = false;

	guard(mutex)(&kw_progs_collecting);
	for (;;) {
		unsigned int n, all = 0, oldest = 0;

		spin_lock(&kw_progs_lock);
		for (n = 1; n < kw_progs_count; n++) {
			struct kw_prog_memory *p = &kw_progs[n];

			if (p->state != KW_FREE || !p->left || kw_cpus_online() & ~READ_ONCE(p->known))
				continue;
			all++;
			if (!oldest || p->left < kw_progs[oldest].left)
				oldest = n;
		}
		if (all > keep)
			kw_progs[oldest].state = KW_DROPPED;
		spin_unlock(&kw_progs_lock);
		if (all <= keep)
			break;
		kw_prog_drop(oldest);
		any = true;
	}
	if (any)
		kw_progs_collect();
}

/* A new memory. It is free when all CPUs' hosts have it. */
static int kw_prog_make(void)
{
	static DEFINE_MUTEX(making);
	struct kw_prog_memory *p;
	int n, err;

	/* (EAGAIN: there are too many. Nobody has to die for that.) */

	guard(mutex)(&making);
	for (n = 1; n < KW_PROGS && kw_progs[n].state != KW_NONE; n++)
		if (kw_progs[n].state == KW_DROPPED && !READ_ONCE(kw_progs[n].known))
			break;
	if (n == KW_PROGS || kw_progs_full)
		return -EAGAIN;
	if (!kw_progs_charge(KW_PROG_FIRST))
		return -ENOMEM;
	p = &kw_progs[n];
	p->known = 0;
	p->pages = KW_PROG_FIRST;
	p->dirty = p->clean = p->old = p->count = p->filled = 0;
	p->left = 0;
	p->spoilt = false;
	memset(p->ready, 0, sizeof(p->ready));
	err = wasm_prog_memory(n, KW_PROG_FIRST, &p->end, &p->known);
	if (err) {
		atomic_long_sub(KW_PROG_FIRST, &kw_progs_pages);
		kw_progs_full = true;
		return -EAGAIN;
	}
	spin_lock(&kw_progs_lock);
	/* Pairs with kw_progs_wait(): that CPU sees this memory, or kw_prog_take() here sees that CPU. */
	smp_store_mb(p->state, KW_FREE);
	kw_progs_count = max(kw_progs_count, n + 1);
	spin_unlock(&kw_progs_lock);
	kw_prog_mail();
	return 0;
}

/* Those that are free: @fresh, no process ever had them. */
static unsigned int kw_progs_free(unsigned int *fresh)
{
	unsigned int n, all = 0;

	*fresh = 0;
	for (n = 1; n < READ_ONCE(kw_progs_count); n++) {
		if (READ_ONCE(kw_progs[n].state) != KW_FREE)
			continue;
		all++;
		*fresh += !kw_progs[n].left;
	}
	return all;
}

static void kw_progs_more_fn(struct work_struct *work)
{
	unsigned int fresh, all;

	while (all = kw_progs_free(&fresh), all < KW_PROGS_FREE || (fresh < 2 && all - fresh <= KW_PROGS_SPARE))
		if (kw_prog_make())
			break;
}
static DECLARE_WORK(kw_progs_more, kw_progs_more_fn);

/*
 * The instances of a program with many libraries take a CPU 10 ms. So a program
 * begins where they are from the last time, if that CPU has nothing to do; and
 * a new thread, of which most do little, begins on such a CPU or where it was
 * made: if it computes, it will move (kw_prog_other_cpu()). For a program with
 * no more files than this the scheduler chooses.
 */
#define KW_PROG_SMALL	8

/*
 * How well does memory @p serve a process of @pages pages that begins with
 * @file, or is a copy of @like? Best if this CPU has the instances from the
 * last process, or another one that has nothing to do: then that is *@cpu, else
 * -1. (@leaves: this CPU has other work, so the process begins on another one.) Next
 * is a memory that a process has used (to clear it takes a fifth of the time
 * that new memory takes), if it is large enough and not much too large, and
 * @many others stay that may still serve their own programs; then one that
 * nobody ever had. Of several, the one that waits longest.
 */
static u64 kw_prog_serves(struct kw_prog_memory *p, unsigned long pages, int file, struct kw_prog_memory *like,
			  bool leaves, bool many, int *cpu)
{
	unsigned int need = like ? like->count : 1, i;
	int here = raw_smp_processor_id(), c;
	u64 waits = BIT_ULL(60) - p->left;
	bool same = p->filled >= need;

	*cpu = -1;
	if (!p->left)
		return 2ULL << 61;
	if (like)
		for (i = 0; same && i < need; i++)
			same = !memcmp(kw_part(p, i), kw_part(like, i), sizeof(struct kw_part));
	else
		same = kw_part(p, 0)->file == file;
	if (same) {
		if (!leaves && p->ready[here] >= need)
			return 7ULL << 61 | p->ready[here];
		if (!like)
			need = p->filled;
		if (leaves || need > KW_PROG_SMALL) {
			for_each_cpu(c, &current->cpus_mask) {
				if (c != here && p->ready[c] >= need && cpu_active(c) && idle_cpu(c)) {
					*cpu = c;
					return 6ULL << 61;
				}
			}
		}
		if (p->ready[here] >= need)
			return 5ULL << 61;
	}
	if (p->pages >= pages && p->pages <= 4 * pages)
		return (many ? 3ULL : 1ULL) << 61 | waits;
	return waits;
}

/* A memory for a new process; it is not cleared. If its process had better begin on another CPU, that is *@cpu, else -1. */
static int kw_prog_take(unsigned long pages, int file, struct kw_prog_memory *like, int *cpu)
{
	/* (A parent in vfork() goes on when its child executes.) */
	bool leaves = !single_task_running() || (!like && current->vfork_done);
	unsigned int n, best, fresh, free, tries = 0;
	bool coming;
	u64 top, serves;
	int err, c;

	for (;;) {
		best = top = coming = 0;
		*cpu = -1;
		free = kw_progs_free(&fresh);
		spin_lock(&kw_progs_lock);
		for (n = 1; n < kw_progs_count; n++) {
			struct kw_prog_memory *p = &kw_progs[n];

			if (p->state != KW_FREE)
				continue;
			if (kw_cpus_online() & ~READ_ONCE(p->known)) {
				coming = true;
				continue;
			}
			serves = kw_prog_serves(p, pages, file, like, leaves, free - fresh > KW_PROGS_SPARE, &c);
			if (serves > top) {
				top = serves;
				best = n;
				*cpu = c;
			}
		}
		if (best)
			kw_progs[best].state = KW_USED;
		spin_unlock(&kw_progs_lock);
		if (kw_progs_free(&fresh) < KW_PROGS_FREE || !fresh)
			schedule_work(&kw_progs_more);
		if (best) {
			this_cpu_inc(kw_prog_stats.taken);
			if (top >> 63)
				this_cpu_inc(kw_prog_stats.warm);
			return best;
		}
		this_cpu_inc(kw_prog_stats.coming);
		if (!coming) {
			err = kw_prog_make();
			if (err)
				return kw_progs_room(KW_PROG_FIRST) ? -EBUSY : err;
		} else if (++tries % 64 == 0) {
			kw_prog_mail();
		}
		if (fatal_signal_pending(current))
			return -EINTR;
		/*
		 * This CPU's own host may have to take one, too; or, CPU 0's, start
		 * the clock before it says that it has the first one. It does so in
		 * its event loop, to which so short a sleep doesn't lead.
		 */
		kw_yield_to_host();
		usleep_range(20, 50);
	}
}

static int kw_prog_enlarge(int prog, unsigned long pages)
{
	struct kw_prog_memory *p = &kw_progs[prog];
	long more = pages - p->pages;
	int err;

	if (!kw_progs_charge(more))
		return -ENOMEM;
	err = wasm_prog_memory_grow(prog, pages);
	if (err)
		atomic_long_sub(more, &kw_progs_pages);
	else
		p->pages = pages;
	return err;
}

/* The process in @prog is to have @pages pages, all that are new to it are zero. */
static int kw_prog_size(int prog, unsigned long pages)
{
	struct kw_prog_memory *p = &kw_progs[prog];

	if (pages > p->pages) {
		unsigned long more = pages - p->pages, step = max(p->pages / 4, KW_PROG_STEP);
		int err = -ENOMEM;

		if (step > more)
			err = kw_prog_enlarge(prog, min(p->pages + step, wasm_prog_most()));
		if (err)
			err = kw_prog_enlarge(prog, pages);
		if (err)
			return kw_progs_room(more) ? -EBUSY : err;
	}
	if (pages > p->clean) {
		if (p->clean < p->old)
			wasm_prog_memory_wipe(prog, p->clean * SZ_64K, min(pages, p->old) * SZ_64K);
		p->clean = pages;
	}
	p->dirty = max(p->dirty, pages);
	WRITE_ONCE(p->end, (u64)pages * SZ_64K);
	return 0;
}

/*
 * Every other CPU that runs @prog calls @func, or at least passes through its
 * kernel. (One that begins to run it now has its smp_mb() behind the caller's:
 * kw_prog_switch().)
 */
static void kw_prog_others(int prog, smp_call_func_t func)
{
	cpumask_t cpus = { };
	int cpu;

	smp_mb();
	preempt_disable();
	for_each_online_cpu(cpu)
		if (cpu != smp_processor_id() && READ_ONCE(kw_prog_cpus[cpu].running) == prog)
			cpumask_set_cpu(cpu, &cpus);
	if (!cpumask_empty(&cpus))
		smp_call_function_many(&cpus, func, (void *)(long)prog, true);
	preempt_enable();
}

/* The next part of @prog, which is being made, or whose mmap_lock the caller has for writing. */
static int kw_prog_part(int prog, const struct kw_part *part)
{
	struct kw_prog_memory *p = &kw_progs[prog];
	unsigned int i = p->count;
	int cpu;

	if (i == KW_PIECE * KW_PIECES)
		return -ENOMEM;
	if (!p->part[i / KW_PIECE]) {
		void *piece = kcalloc(KW_PIECE, sizeof(struct kw_part), GFP_KERNEL);

		if (!piece)
			return -ENOMEM;
		smp_store_release(&p->part[i / KW_PIECE], piece);
	}
	if (i >= p->filled || memcmp(kw_part(p, i), part, sizeof(*part))) {
		*kw_part(p, i) = *part;
		p->filled = i + 1;
		for_each_possible_cpu(cpu)
			if (p->ready[cpu] > i)
				p->ready[cpu] = i;
	}
	mutex_lock(&kw_files_lock);
	kw_file_get(xa_load(&kw_file_numbers, part->file), NULL);
	mutex_unlock(&kw_files_lock);
	smp_store_release(&p->count, i + 1);
	return 0;
}

static void kw_prog_files_put(struct kw_prog_memory *p, unsigned int from)
{
	mutex_lock(&kw_files_lock);
	while (p->count > from)
		kw_file_put(xa_load(&kw_file_numbers, kw_part(p, --p->count)->file));
	mutex_unlock(&kw_files_lock);
}

int wasm_prog_new(unsigned long pages, int file)
{
	int cpu, prog = kw_prog_take(pages, file, NULL, &cpu), err;

	if (prog < 0)
		return prog;
	if (cpu >= 0) {
		/* On its way to user mode, when this execve() is done (kw_exit_to_user_move()). */
		current->thread.prog_move = 3;
		current->thread.move_to = cpu + 1;
		set_thread_flag(TIF_KW_MOVE);
	}
	wasm_prog_memory_wipe(prog, 0, kw_progs[prog].dirty * SZ_64K);
	kw_progs[prog].dirty = 0;
	err = kw_prog_size(prog, pages);
	if (!err)
		return prog;
	wasm_prog_free(prog);
	return err;
}

static void kw_prog_nothing(void *prog)
{
}

long wasm_prog_instance(int prog, int file, unsigned long memory, long table, unsigned long functions)
{
	struct kw_prog_memory *p = &kw_progs[prog];
	bool runs = prog == kw_prog(current->mm);
	struct kw_part part = { file, memory, table, functions }, *last;
	int err;

	/* exec: nobody else knows of it. Its instances are made where it begins to run. */
	if (!runs)
		return kw_prog_part(prog, &part) ?: table;

	if (mmap_write_lock_killable(current->mm))
		return -EINTR;
	last = kw_part(p, p->count - 1);
	if (table < 0)
		part.table = last->table + last->functions;
	err = kw_prog_part(prog, &part);
	if (!err) {
		err = kw_prog_ready(prog);
		if (err)
			kw_prog_files_put(p, p->count - 1);
	}
	mmap_write_unlock(current->mm);
	if (err)
		return err;
	/* Its threads on other CPUs may hear of these functions from this one, so they get theirs first, on their way back to user mode. */
	kw_prog_others(prog, kw_prog_nothing);
	return part.table;
}

static int kw_prog_copy(int prog, unsigned long from)
{
	struct kw_prog_memory *p = &kw_progs[prog], *c;
	unsigned long end = p->end, had;
	unsigned int i;
	int cpu, child = kw_prog_take(end / SZ_64K, 0, p, &cpu), err;

	if (child < 0)
		return child;
	c = &kw_progs[child];
	c->cpu = cpu;
	from &= PAGE_MASK;
	had = c->dirty * SZ_64K;
	wasm_prog_memory_wipe(child, 0, min(from, had));
	if (had > end)
		wasm_prog_memory_wipe(child, end, had);
	c->dirty = 0;
	err = kw_prog_size(child, end / SZ_64K);
	if (!err)
		err = wasm_prog_memory_copy(child, prog, from, end);
	this_cpu_add(kw_prog_stats.copied, end - from);
	for (i = 0; !err && i < p->count; i++)
		err = kw_prog_part(child, kw_part(p, i));
	if (!err)
		return child;
	c->dirty = c->pages;
	wasm_prog_free(child);
	return err;
}

/*
 * What another thread of the process changed meanwhile, a list of malloc()'s
 * perhaps, would be in the copy in part. So they all wait in the kernel until it
 * is done: there each asks kw_prog_behind() before it goes on.
 */
int wasm_prog_fork(int prog, unsigned long from)
{
	int child;

	atomic_inc(&kw_progs[prog].still);
	kw_prog_others(prog, kw_prog_nothing);
	child = kw_prog_copy(prog, from);
	atomic_dec(&kw_progs[prog].still);
	return child;
}

static void kw_prog_grown(void *prog)
{
	wasm_prog_memory_grown((long)prog);
}

int wasm_prog_grow(int prog, unsigned long pages)
{
	bool grows = pages > kw_progs[prog].pages;
	int err = kw_prog_size(prog, pages);

	/* The engine tells its other threads in its own time, and until then the new part is out of bounds there. */
	if (!err && grows)
		kw_prog_others(prog, kw_prog_grown);
	return err;
}

/*
 * To clear the memory of a large program takes 10 ms, and an execve() would
 * wait for it. So memories are cleared while they wait for a process, if they
 * do so for a moment: in small steps from the end on, and between these
 * anybody can have the memory, and clears the rest himself.
 */
#define KW_PROG_STEP_CLEAN	16UL
static void kw_progs_clean_fn(struct work_struct *work)
{
	unsigned int n;

	for (n = 1; n < READ_ONCE(kw_progs_count); n++) {
		struct kw_prog_memory *p = &kw_progs[n];

		for (;;) {
			unsigned long from;

			spin_lock(&kw_progs_lock);
			/* (Only if this CPU's host has it.) */
			if (p->state != KW_FREE || !p->dirty || !(READ_ONCE(p->known) & BIT(raw_smp_processor_id()))) {
				spin_unlock(&kw_progs_lock);
				break;
			}
			p->state = KW_CLEANED;
			spin_unlock(&kw_progs_lock);
			from = p->dirty - min(p->dirty, KW_PROG_STEP_CLEAN);
			wasm_prog_memory_wipe(n, from * SZ_64K, p->dirty * SZ_64K);
			spin_lock(&kw_progs_lock);
			p->dirty = from;
			p->state = KW_FREE;
			spin_unlock(&kw_progs_lock);
			cond_resched();
		}
	}
	kw_progs_thin(KW_PROGS_KEPT);
}
static DECLARE_DELAYED_WORK(kw_progs_clean, kw_progs_clean_fn);

static void kw_progs_rest_fn(struct work_struct *work)
{
	kw_progs_thin(KW_PROGS_REST);
}
static DECLARE_DELAYED_WORK(kw_progs_rest, kw_progs_rest_fn);

void kw_prog_spoil(int prog)
{
	WRITE_ONCE(kw_progs[prog].spoilt, true);
}

void wasm_prog_free(int prog)
{
	struct kw_prog_memory *p = &kw_progs[prog];
	unsigned long pages = wasm_prog_memory_size(prog);

	kw_prog_files_put(p, 0);
	WRITE_ONCE(p->end, 0);
	atomic_long_add(pages - p->pages, &kw_progs_pages);
	p->pages = p->old = pages;
	p->clean = p->dirty;
	if (p->spoilt) {
		p->spoilt = false;
		p->filled = 0;
		memset(p->ready, 0, sizeof(p->ready));
		p->life++;
	}
	spin_lock(&kw_progs_lock);
	p->left = ++kw_progs_left;
	p->state = KW_FREE;
	spin_unlock(&kw_progs_lock);
	/* What waits for a process has half of all, at most; beyond that the largest go. */
	if (p->pages > KW_PROG_FIRST)
		kw_progs_drop(wasm_prog_limit() / 2, ULONG_MAX);
	/* (From the last one's end on.) */
	mod_delayed_work(system_unbound_wq, &kw_progs_clean, msecs_to_jiffies(100));
	mod_delayed_work(system_unbound_wq, &kw_progs_rest, KW_PROGS_CALM);
}

/* /proc/kwprogs: the program of current has left its stack to go on on @cpu. */
void kw_prog_count_move(int cpu)
{
	this_cpu_inc(kw_prog_stats.left);
	if (kw_prog_behind_on(kw_prog(current->mm), cpu))
		this_cpu_inc(kw_prog_stats.left_cold);
}

/* Is there a part of @prog that this CPU has no instance of? */
bool kw_prog_behind(int prog)
{
	return kw_prog_behind_on(prog, raw_smp_processor_id()) || atomic_read(&kw_progs[prog].still);
}

bool kw_prog_behind_on(int prog, int cpu)
{
	struct kw_prog_memory *p = &kw_progs[prog];

	return READ_ONCE(p->ready[cpu]) < READ_ONCE(p->count);
}

static bool kw_prog_small(int prog)
{
	return READ_ONCE(kw_progs[prog].count) <= KW_PROG_SMALL;
}

/* A CPU for the new task @p, or -1 if the scheduler is to choose. */
int kw_prog_thread_cpu(struct task_struct *p)
{
	int prog = kw_prog(p->mm), here = raw_smp_processor_id(), cpu;

	if (!prog)
		return -1;
	if (p->mm != current->mm) {
		/* fork()'s child */
		cpu = kw_progs[prog].cpu;
		return cpu >= 0 && cpumask_test_cpu(cpu, p->cpus_ptr) && cpu_active(cpu) && idle_cpu(cpu) ? cpu : -1;
	}
	if (kw_prog_small(prog))
		return -1;
	for_each_cpu_wrap(cpu, p->cpus_ptr, here)
		if (cpu != here && cpu_active(cpu) && idle_cpu(cpu) && !kw_prog_behind_on(prog, cpu))
			return cpu;
	return cpumask_test_cpu(here, p->cpus_ptr) ? here : -1;
}

/* Then make them, and wait; process context. */
int kw_prog_ready(int prog)
{
	struct kw_prog_memory *p = &kw_progs[prog];
	unsigned int *ready, count;
	u64 start;
	int err;

	while (atomic_read(&p->still))
		usleep_range(20, 100);
	ready = &p->ready[raw_smp_processor_id()];
	start = wasm_cpu_clock_get_monotonic();
	this_cpu_inc(kw_prog_stats.ready);
	while (*ready < (count = smp_load_acquire(&p->count))) {
		err = wasm_prog_ready(prog, p->part, *ready, count, p->life);
		if (err == -EAGAIN) {
			this_cpu_inc(kw_prog_stats.waited);
			kw_yield_to_host();
			continue;
		}
		if (err)
			kw_prog_spoil(prog);
		if (err < 0) {
			/* Nobody knows how far it came. */
			*ready = 0;
			return err;
		}
		this_cpu_add(kw_prog_stats.parts, count - *ready);
		*ready = count;
	}
	this_cpu_add(kw_prog_stats.ready_ns, wasm_cpu_clock_get_monotonic() - start);
	return 0;
}

/* 1: a WebAssembly program that is on its stack may move to an idle CPU, too; 0: only an affinity change moves it. */
static int kw_prog_follow = 1;
core_param(kw_prog_follow, kw_prog_follow, int, 0644);

/*
 * An idle CPU for the program of current, which has to share this one, or -1.
 * The program leaves its stack and builds it again there (prog.c), and two more
 * tasks run for that: 100 us altogether. So it is for one that computes: it has
 * had this CPU for KW_PROG_STINT without a pause. And only for one with few
 * files: to build a stack again takes the second modules of the files that are
 * on it, which are larger than the first. The desktop's programs, with 60 to 90
 * files each, brought 95 of those into the tab: 170 MB, and as much again for
 * the engine, and its first start was no faster.
 */
#define KW_PROG_STINT		NSEC_PER_MSEC
int kw_prog_other_cpu(struct task_struct *p)
{
	int here = smp_processor_id(), prog = kw_prog(p->mm), cpu, other = -1;

	if (!READ_ONCE(kw_prog_follow) || !kw_prog_small(prog) || single_task_running() ||
	    p->se.sum_exec_runtime - p->se.prev_sum_exec_runtime < KW_PROG_STINT)
		return -1;
	for_each_cpu_wrap(cpu, &p->cpus_mask, here) {
		if (cpu == here || !cpu_active(cpu) || !idle_cpu(cpu))
			continue;
		if (!kw_prog_behind_on(prog, cpu))
			return cpu;
		if (other < 0)
			other = cpu;
	}
	return other;
}

/*
 * This CPU's user mode is @prog's from now on, or no program's. Pairs with
 * kw_prog_kick() and kw_prog_others(): whoever has something for this CPU and
 * does not find it here did so before the smp_mb(), and this CPU looks at its
 * interrupts, and whether it is behind, after it.
 */
void kw_prog_switch(int prog)
{
	struct kw_prog_cpu *c = &kw_prog_cpus[raw_smp_processor_id()];

	if (c->running == prog)
		return;
	WRITE_ONCE(c->running, prog);
	if (!prog)
		return;
	smp_mb();
	if (READ_ONCE(kw_prog_clock) && xchg(&kw_prog_clock, 0))
		__builtin_wasm_memory_atomic_notify((int *)&kw_prog_clock, 1);
}

/* An interrupt for @cpu, which may run a program: have that call its kernel. Any context. */
void kw_prog_kick(int cpu)
{
	int prog;

	smp_mb__after_atomic();
	prog = READ_ONCE(kw_prog_cpus[cpu].running);
	if (prog && cpu != raw_smp_processor_id())
		wasm_prog_kick(prog, BIT(cpu));
}

/* A CPU that comes up, online already, but no task runs on it yet: its host has to have all memories first. */
void kw_progs_wait(void)
{
	unsigned int n;

	smp_mb();
	for (n = 1; n < KW_PROGS; n++)
		while (READ_ONCE(kw_progs[n].state) != KW_NONE && READ_ONCE(kw_progs[n].state) != KW_DROPPED &&
		       !(READ_ONCE(kw_progs[n].known) & BIT(smp_processor_id())))
			kw_yield_to_host();
}

/* A restored snapshot: no program was in it, and the new hosts have nothing. */
void kw_progs_reset(void)
{
	struct kw_file *f;
	unsigned long i;
	unsigned int n;

	for (n = 1; n < KW_PROGS; n++) {
		kw_progs[n].state = KW_NONE;
		kw_progs[n].filled = 0;
	}
	kw_progs_count = 0;
	kw_progs_full = false;
	atomic_long_set(&kw_progs_pages, 0);
	atomic_long_set(&kw_progs_garbage, 0);
	xa_for_each(&kw_file_numbers, i, f) {
		if (f->known)
			hash_del(&f->hash);
		if (!f->users)
			list_del(&f->lru);
		xa_erase(&kw_file_numbers, i);
		kfree(f);
	}
	kw_files_unused_count = 0;
	/* (The counts of messages are the new hosts' already.) */
	for (n = 0; n < NR_CPUS; n++)
		kw_prog_cpus[n].running = 0;
	kw_prog_clock = 0;
}

static int __init kw_progs_init(void)
{
	unsigned int cpu;

	for_each_possible_cpu(cpu)
		kw_prog_cpus[cpu].irqs = (unsigned long)kw_irq_word_of(cpu);
	return 0;
}
early_initcall(kw_progs_init);

/* /proc/kwprogs: what the CPUs run, what they have made, and all memories. */
static int kw_progs_show(struct seq_file *m, void *v)
{
	unsigned int n, i;
	int cpu;

	for_each_online_cpu(cpu) {
		struct kw_prog_cpu *c = &kw_prog_cpus[cpu];
		struct kw_prog_stats *s = per_cpu_ptr(&kw_prog_stats, cpu);

		seq_printf(m, "cpu %d: runs %u%s, messages %u of %u, interrupts %x; instances of %lu files in %lu times, %lu us, waited %lu times for a file; memories taken %lu, of them warm %lu, waited for %lu; copied %lu kB; %lu left for another CPU, %lu of them for one without their instances\n",
			   cpu, READ_ONCE(c->running), READ_ONCE(c->user) ? " (user)" : "", READ_ONCE(c->got), READ_ONCE(c->sent), READ_ONCE(*kw_irq_word_of(cpu)),
			   s->parts, s->ready, s->ready_ns / 1000, s->waited, s->taken, s->warm, s->coming, s->copied >> 10, s->left, s->left_cold);
	}
	seq_printf(m, "memories: %ld pages, %ld dropped, limit %lu%s; clock %s; unused files %u\n", atomic_long_read(&kw_progs_pages), atomic_long_read(&kw_progs_garbage),
		   wasm_prog_limit(), kw_progs_full ? ", no more addresses" : "", READ_ONCE(kw_prog_clock) ? "asleep" : "awake", kw_files_unused_count);
	for (n = 1; n < READ_ONCE(kw_progs_count); n++) {
		struct kw_prog_memory *p = &kw_progs[n];

		if (p->state == KW_NONE)
			continue;
		seq_printf(m, "%3u %s known %x, %lu pages, %lu to clear, %u of %u files, first %u, instances:", n,
			   (const char *const []){ "", "free", "used", "gone", "free" }[p->state], READ_ONCE(p->known), p->pages, p->dirty, p->count, p->filled, p->filled ? kw_part(p, 0)->file : 0);
		for (i = 0; i < nr_cpu_ids; i++)
			seq_printf(m, " %u", READ_ONCE(p->ready[i]));
		seq_putc(m, '\n');
	}
	return 0;
}

static int __init kw_progs_proc_init(void)
{
	proc_create_single("kwprogs", 0444, NULL, kw_progs_show);
	return 0;
}
fs_initcall(kw_progs_proc_init);
