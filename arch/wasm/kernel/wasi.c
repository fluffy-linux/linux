// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host services through WASI preview 1: clocks, the console (fds 0-2), idle
 * and yield (poll_oneoff, sched_yield), exit (proc_exit), the command line
 * (the program arguments) and the initrd (a file in a preopened directory).
 *
 * A CPU runs nothing else while a host call is in progress (a suspended
 * call only lets the host event loop run), so the static argument buffers
 * below are never used by two calls at once: the clock and write ones are
 * per CPU, and the rest (console input, idle, yield) is used by CPU 0
 * alone on SMP. They are in the kernel image, below 4 GiB, as the wasm32
 * ABI of preview 1 requires; console data that may be anywhere in RAM is
 * copied through the bounce buffer when it is not.
 */

#include <linux/init.h>
#include <linux/initrd.h>
#include <linux/kernel.h>
#include <linux/memblock.h>
#include <linux/minmax.h>
#include <linux/printk.h>
#include <linux/sizes.h>
#include <linux/smp.h>
#include <linux/string.h>
#include <linux/atomic.h>
#include <linux/time64.h>
#include <asm/irq.h>
#include <asm/page.h>
#include <asm/setup.h>
#include <asm/wasi.h>
#include <asm/wasm.h>

#define WASI_EXIT_PANIC		253

/* Subscription userdata, and the bits wasi_poll() returns. */
#define WASI_POLL_CLOCK		BIT(0)
#define WASI_POLL_STDIN		BIT(1)

static struct wasi_cpu_buf {
	u8 bounce[512];
	struct wasi_iovec iov;
	u32 nbytes;
	u64 time;
} ____cacheline_aligned wasi_cpu_bufs[NR_CPUS];

#define wasi_buf	(&wasi_cpu_bufs[raw_smp_processor_id()])
#define wasi_bounce	(wasi_buf->bounce)
#define wasi_iov	(wasi_buf->iov)
#define wasi_nbytes	(wasi_buf->nbytes)
#define wasi_time	(wasi_buf->time)
static struct wasi_subscription wasi_subs[2];
static struct wasi_event wasi_events[2];
static u32 wasi_nevents;

/* stdin is closed, at end of file or not pollable: stop polling it. */
static bool wasi_stdin_gone;

/*
 * A poll reported stdin readable and nothing has read it since, so one
 * fd_read will not block. Needed because some hosts (uvwasi in node:wasi)
 * answer a zero-timeout poll_oneoff with the clock event alone, without
 * looking at ready descriptors, so re-probing before the read would never
 * see the input the idle poll just reported.
 *
 * That report raised the console interrupt, and until the read nothing asks
 * about stdin again: input can wait for long (the tty is throttled or not
 * open, or hvc_wasm's FIFO is full), and an idle poll that includes it would
 * return at once each time. What ends the wait reads by itself: opening or
 * unthrottling the tty kicks khvcd, and room in the FIFO raises the
 * interrupt.
 */
static bool wasi_stdin_readable;

void __noreturn wasi_bad_ptr(const void *p)
{
	panic("wasi: argument at %px is above 4 GiB\n", p);
}

static bool wasi_low(const void *p, size_t len)
{
	return (unsigned long)p + len <= (unsigned long)U32_MAX + 1;
}

static u64 notrace wasi_clock(u32 id)
{
	if (wasi_clock_time_get(id, 1, wasi_ptr(&wasi_time)))
		return 0;
	return READ_ONCE(wasi_time);
}

u64 notrace wasm_cpu_clock_get_monotonic(void)
{
	return wasi_clock(WASI_CLOCK_MONOTONIC);
}

u64 wasm_clock_get_realtime(void)
{
	return wasi_clock(WASI_CLOCK_REALTIME);
}

void __noreturn wasm_halt(int code)
{
	wasi_proc_exit(code);
}

static ssize_t wasi_write(u32 fd, const u8 *buf, size_t count)
{
	size_t done = 0;

	while (done < count) {
		const u8 *p = buf + done;
		size_t n = count - done;

		if (!wasi_low(p, n)) {
			n = min(n, sizeof(wasi_bounce));
			memcpy(wasi_bounce, p, n);
			p = wasi_bounce;
		}
		wasi_iov.buf = wasi_ptr(p);
		wasi_iov.buf_len = n;
		if (wasi_fd_write(fd, wasi_ptr(&wasi_iov), 1, wasi_ptr(&wasi_nbytes)))
			return done ? done : -EIO;
		if (!wasi_nbytes)
			break;
		done += wasi_nbytes;
	}
	return done;
}

void __noreturn wasm_panic(const char *msg)
{
	wasi_write(2, msg, strlen(msg));
	wasi_write(2, "\n", 1);
	wasi_proc_exit(WASI_EXIT_PANIC);
}

ssize_t wasm_console_write(const u8 *buf, size_t count)
{
	return wasi_write(1, buf, count);
}

/*
 * poll_oneoff on the first @n entries of wasi_subs (stdin and/or a clock,
 * tagged with WASI_POLL_* in userdata). Returns the WASI_POLL_* bits that
 * fired. A host may also return no event at all (a spurious wakeup).
 */
static unsigned int wasi_poll(unsigned int n)
{
	unsigned int fired = 0;
	u32 i;

	if (wasi_poll_oneoff(wasi_ptr(wasi_subs), wasi_ptr(wasi_events), n,
			     wasi_ptr(&wasi_nevents))) {
		/* E.g. a host that cannot poll stdin: stop asking. */
		for (i = 0; i < n; i++)
			if (wasi_subs[i].userdata == WASI_POLL_STDIN)
				wasi_stdin_gone = true;
		return 0;
	}
	for (i = 0; i < min_t(u32, wasi_nevents, ARRAY_SIZE(wasi_events)); i++) {
		struct wasi_event *ev = &wasi_events[i];

		if (ev->userdata == WASI_POLL_STDIN && ev->error) {
			wasi_stdin_gone = true;
			continue;
		}
		fired |= ev->userdata;
	}
	if (fired & WASI_POLL_STDIN)
		wasi_stdin_readable = true;
	return fired;
}

static void wasi_sub_stdin(struct wasi_subscription *s)
{
	*s = (struct wasi_subscription){
		.userdata = WASI_POLL_STDIN,
		.tag = WASI_EVENTTYPE_FD_READ,
		.u.fd_readwrite.fd = 0,
	};
}

static void wasi_sub_clock(struct wasi_subscription *s, u64 timeout_ns)
{
	*s = (struct wasi_subscription){
		.userdata = WASI_POLL_CLOCK,
		.tag = WASI_EVENTTYPE_CLOCK,
		.u.clock = {
			.id = WASI_CLOCK_MONOTONIC,
			.timeout = timeout_ns,
			.precision = 1,
		},
	};
}

/* Is console input waiting? Never blocks. */
static bool wasi_stdin_ready(void)
{
	if (wasi_stdin_gone)
		return false;
	wasi_sub_stdin(&wasi_subs[0]);
	wasi_sub_clock(&wasi_subs[1], 0);
	return wasi_poll(2) & WASI_POLL_STDIN;
}

static void wasi_raise_console_irq(void)
{
#ifdef CONFIG_SMP
	/* Other CPUs set IPI bits in the same word. */
	atomic_or(BIT(WASM_IRQ_CONSOLE), (atomic_t *)&wasm_host_irqs);
#else
	WRITE_ONCE(wasm_host_irqs,
		   READ_ONCE(wasm_host_irqs) | BIT(WASM_IRQ_CONSOLE));
#endif
}

ssize_t wasm_console_read(u8 *buf, size_t count)
{
	int err;

	if (!count || (!wasi_stdin_readable && !wasi_stdin_ready()))
		return 0;
	wasi_stdin_readable = false;
	wasi_iov.buf = wasi_ptr(wasi_bounce);
	wasi_iov.buf_len = min(count, sizeof(wasi_bounce));
	err = wasi_fd_read(0, wasi_ptr(&wasi_iov), 1, wasi_ptr(&wasi_nbytes));
	if (err == WASI_EAGAIN)
		return 0;
	if (err || !wasi_nbytes) {
		/* End of file: a closed stdin stays readable forever. */
		wasi_stdin_gone = true;
		return 0;
	}
	memcpy(buf, wasi_bounce, wasi_nbytes);
	return wasi_nbytes;
}

void wasm_idle(long long timeout_ns)
{
	unsigned int n = 0;

	if (!wasi_stdin_gone && !wasi_stdin_readable)
		wasi_sub_stdin(&wasi_subs[n++]);
	if (timeout_ns >= 0)
		wasi_sub_clock(&wasi_subs[n++], timeout_ns);
	else if (!n)
		/* Nothing to wait for: poll_oneoff needs a subscription. */
		wasi_sub_clock(&wasi_subs[n++], 60 * NSEC_PER_SEC);

	if (wasi_poll(n) & WASI_POLL_STDIN)
		wasi_raise_console_irq();
}

void wasm_yield(void)
{
	wasi_sched_yield();
#ifdef CONFIG_SMP
	/* Only CPU 0's host has stdin (and takes the console interrupt). */
	if (smp_processor_id())
		return;
#endif
	/* A host that cannot raise WASM_IRQ_CONSOLE by itself (plain WASI). */
	if (!wasi_stdin_readable && wasi_stdin_ready())
		wasi_raise_console_irq();
}

/*
 * The command line is the program arguments after argv[0], joined with
 * spaces: `wasmtime run vmlinux32.wasm console=hvc0 rdinit=/init`, or one
 * argument holding the whole line (what the unkernel host passes).
 */
static char wasi_argv_buf[4 * COMMAND_LINE_SIZE] __initdata;
static u32 wasi_argv[64] __initdata;
static u32 wasi_argc __initdata;
static u32 wasi_argv_size __initdata;

void __init wasm_setup_cmdline(void)
{
	unsigned long lo = (unsigned long)wasi_argv_buf;
	unsigned long hi = lo + sizeof(wasi_argv_buf);
	size_t len = 0;
	u32 i;

	if (wasi_args_sizes_get(wasi_ptr(&wasi_argc), wasi_ptr(&wasi_argv_size)))
		return;
	if (wasi_argc > ARRAY_SIZE(wasi_argv) ||
	    wasi_argv_size > sizeof(wasi_argv_buf)) {
		pr_warn("wasi: command line too long (%u arguments, %u bytes), ignored\n",
			wasi_argc, wasi_argv_size);
		return;
	}
	if (wasi_args_get(wasi_ptr(wasi_argv), wasi_ptr(wasi_argv_buf)))
		return;

	boot_command_line[0] = '\0';
	for (i = 1; i < wasi_argc; i++) {
		unsigned long arg = wasi_argv[i];

		if (arg < lo || arg >= hi)
			continue;
		len += scnprintf(boot_command_line + len, COMMAND_LINE_SIZE - len,
				 "%s%.*s", len ? " " : "", (int)(hi - arg),
				 (const char *)arg);
	}
	if (len >= COMMAND_LINE_SIZE - 1)
		pr_warn("wasi: command line truncated to %d bytes\n",
			COMMAND_LINE_SIZE - 1);
}

#ifdef CONFIG_BLK_DEV_INITRD
/*
 * The initrd is the file "initrd" in the first preopened directory (fd 3
 * and up) that has one: `wasmtime run --dir boot::/ vmlinux32.wasm ...`
 * with the image at boot/initrd. The unkernel host preopens "/" with the
 * bundled or given initramfs as "initrd". The file is read into memory
 * that memblock reserves, below 4 GiB.
 */
static const char wasi_initrd_name[] __initconst = "initrd";
static struct wasi_prestat wasi_prestat __initdata;
static struct wasi_filestat wasi_filestat __initdata;
static u32 wasi_initrd_fd __initdata;

static int __init wasi_read_initrd(u32 fd)
{
	phys_addr_t base;
	u64 size, done = 0;

	if (wasi_fd_filestat_get(fd, wasi_ptr(&wasi_filestat)))
		return -EIO;
	if (wasi_filestat.filetype != WASI_FILETYPE_REGULAR_FILE)
		return -EINVAL;
	size = wasi_filestat.size;
	if (!size)
		return 0;

	base = memblock_phys_alloc_range(size, PAGE_SIZE, 0,
					 min_t(phys_addr_t, memory_end, SZ_4G));
	if (!base) {
		pr_err("initrd: cannot allocate %llu MiB\n", size >> 20);
		return -ENOMEM;
	}
	while (done < size) {
		wasi_iov.buf = wasi_ptr(__va(base + done));
		wasi_iov.buf_len = min_t(u64, size - done, SZ_1G);
		if (wasi_fd_read(fd, wasi_ptr(&wasi_iov), 1,
				 wasi_ptr(&wasi_nbytes)) || !wasi_nbytes) {
			memblock_phys_free(base, size);
			return -EIO;
		}
		done += wasi_nbytes;
	}

	initrd_start = (unsigned long)__va(base);
	initrd_end = initrd_start + size;
	initrd_below_start_ok = 1;
	return 0;
}

void __init wasm_load_initrd(void)
{
	u32 dir;
	int err;

	for (dir = 3; dir < 3 + 64; dir++) {
		err = wasi_fd_prestat_get(dir, wasi_ptr(&wasi_prestat));
		if (err == WASI_EBADF)
			break;
		if (err || wasi_prestat.tag != WASI_PREOPENTYPE_DIR)
			continue;
		err = wasi_path_open(dir, WASI_LOOKUP_SYMLINK_FOLLOW,
				     wasi_ptr(wasi_initrd_name),
				     strlen(wasi_initrd_name), 0,
				     WASI_RIGHT_FD_READ | WASI_RIGHT_FD_FILESTAT_GET,
				     0, 0, wasi_ptr(&wasi_initrd_fd));
		if (err == WASI_ENOENT)
			continue;
		if (err) {
			pr_warn("initrd: cannot open it in preopen %u (WASI errno %d)\n",
				dir, err);
			continue;
		}
		err = wasi_read_initrd(wasi_initrd_fd);
		wasi_fd_close(wasi_initrd_fd);
		if (err)
			pr_err("initrd: cannot read it (%d)\n", err);
		return;
	}
}
#endif
