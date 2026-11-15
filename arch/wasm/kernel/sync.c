/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host-requested sync. The host sets WASM_IRQ_SYNC in wasm_host_irqs when it
 * may lose the session soon (a browser tab being hidden or closed). The
 * handler runs in interrupt context, so it only queues the work, which does
 * what sync(2) does (write back every filesystem, commit the journals) and
 * then flushes the device of every writable one, since ksys_sync() flushes
 * only what a filesystem's ->sync_fs() does. The work tells the host when
 * each sync begins and ends (on CPU 0, whose host serves the disks), and the
 * host waits for the end of one that began after its request: a device flush
 * does not say the sync has written back, since the guest also flushes for
 * other reasons. Requests that arrive before the work runs coalesce into one
 * sync; one that arrives while it runs queues it once more.
 */

#include <linux/blkdev.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/syscalls.h>
#include <linux/workqueue.h>
#include <asm/irq.h>
#include <asm/wasm.h>

void wasm_sync_begin(void) __unkernel_import(wasm_sync_begin);
void wasm_sync_end(void) __unkernel_import(wasm_sync_end);

static long wasm_sync_began(void *unused)
{
	wasm_sync_begin();
	return 0;
}

static long wasm_sync_ended(void *unused)
{
	wasm_sync_end();
	return 0;
}

static void wasm_sync_tell_host(long (*fn)(void *))
{
#ifdef CONFIG_SMP
	kw_host_call(fn, NULL);
#else
	fn(NULL);
#endif
}

static void wasm_sync_flush_sb(struct super_block *sb, void *unused)
{
	if (sb->s_bdev && !sb_rdonly(sb))
		blkdev_issue_flush(sb->s_bdev);
}

static void wasm_sync_work_fn(struct work_struct *work)
{
	wasm_sync_tell_host(wasm_sync_began);
	ksys_sync();
	iterate_supers(wasm_sync_flush_sb, NULL);
	wasm_sync_tell_host(wasm_sync_ended);
}

static DECLARE_WORK(wasm_sync_work, wasm_sync_work_fn);

static irqreturn_t wasm_sync_irq(int irq, void *dev_id)
{
	queue_work(system_dfl_wq, &wasm_sync_work);
	return IRQ_HANDLED;
}

static int __init wasm_sync_init(void)
{
	return request_irq(WASM_IRQ_SYNC, wasm_sync_irq, 0, "sync", NULL);
}
device_initcall(wasm_sync_init);
