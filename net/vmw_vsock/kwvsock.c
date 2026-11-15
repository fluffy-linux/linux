// SPDX-License-Identifier: GPL-2.0-only
/*
 * kwvsock: an AF_VSOCK transport to the JavaScript host (unkernel).
 *
 * Copyright (C) 2026 Pooya Parsa <pooya@pi0.io>
 *
 * The guest is CID KWVSOCK_GUEST_CID, the host VMADDR_CID_HOST (2). The
 * packets are virtio-vsock's (struct virtio_vsock_hdr, little-endian, then
 * the payload), and everything above the packets (connections, credit flow
 * control, shutdown and reset) is virtio_transport_common, the way
 * vsock_loopback uses it. No virtio device or virtqueue is involved: the
 * packets cross through host imports, so the host runs the other end of the
 * protocol itself (js/core/vsock.ts in unkernel).
 *
 * Present only when the host offers it: wasm_driver_vsock_init() < 0 means
 * no device, and then no transport is registered and nothing is allocated
 * (AF_VSOCK sockets can still be created, and connect() fails with ENODEV
 * as without any transport).
 *
 * Guest to host: send_pkt hands a packet to wasm_driver_vsock_send(), which
 * copies it during the call. The host may refuse one (-EAGAIN) when it
 * cannot take more; the packet then stays first in a queue, with everything
 * sent after it, and a work item retries once the host raises
 * WASM_IRQ_VSOCK. Nothing is dropped. Data packets are bounded anyway by
 * the credit the host grants.
 *
 * Host to guest: the host queues packets and raises WASM_IRQ_VSOCK; like the
 * other host interrupts it is polled when user mode returns to the kernel
 * and in the idle loop. The handler schedules a work item, which takes each
 * packet with wasm_driver_vsock_rx_len() and wasm_driver_vsock_recv() into a
 * fresh skb and hands it to virtio_transport_recv_pkt() in process context.
 * It never waits for memory, since the memory may only come back with the
 * help of a packet that waits here (host file systems run over this device):
 * a packet whose skb cannot be allocated stays with the host and is retried
 * a little later. The host keeps each packet within the size given at init,
 * for a linear skb of at most PAGE_ALLOC_COSTLY_ORDER.
 *
 * After a snapshot is restored into a new host instance, the host has none
 * of the old connections except those it took over from the snapshot (a
 * host file system's 9p session): like virtio-vsock's TRANSPORT_RESET event
 * after a live migration, every other connected socket is reset
 * (ECONNRESET), from the park restore notifier, which asks the host about
 * each established one (wasm_driver_vsock_keep()). Listening sockets stay,
 * so new connections work.
 *
 * No import here suspends.
 */

#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kthread.h>
#include <linux/kw_park.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/sched/mm.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/virtio_vsock.h>
#include <asm/irq.h>
#include <asm/wasm.h>

/* The guest's CID (3, QEMU's usual first guest CID). The host is 2. */
#define KWVSOCK_GUEST_CID	3

/* Largest packet (header and payload) the host may queue for the guest. */
#define KWVSOCK_RX_MAX		SKB_WITH_OVERHEAD(PAGE_SIZE << PAGE_ALLOC_COSTLY_ORDER)

/*
 * Packets a work item moves per run; with more left it requeues itself.
 * Each run ends with a yield to the other kwvsock thread if that one waits.
 */
#define KWVSOCK_BATCH		64

/* Host imports, module "unkernel" (js/core/vsock.ts). None of them suspends. */
/*
 * Offer the device: the guest's CID and the largest packet (header and
 * payload) the guest takes. < 0: the host has no vsock device.
 */
int wasm_driver_vsock_init(u32 guest_cid, u32 rx_max)
	__unkernel_import(wasm_driver_vsock_init);
/*
 * One packet to the host: the 44-byte header at @hdr, @len payload bytes at
 * @data. The host copies both during the call. 0: taken; -EAGAIN: not now,
 * the host raises WASM_IRQ_VSOCK once it takes packets again.
 */
int wasm_driver_vsock_send(const void *hdr, const void *data, u32 len)
	__unkernel_import(wasm_driver_vsock_send);
/* Size (header and payload) of the next queued packet, 0 if none. */
u32 wasm_driver_vsock_rx_len(void)
	__unkernel_import(wasm_driver_vsock_rx_len);
/*
 * Copy the next packet into @buf (at most @max bytes) and dequeue it;
 * returns its size. @buf NULL drops it.
 */
int wasm_driver_vsock_recv(void *buf, u32 max)
	__unkernel_import(wasm_driver_vsock_recv);
/*
 * After a snapshot restore: does the new host have this established
 * connection (the guest's port, the host's port)? 1: keep it; 0: reset it.
 */
int wasm_driver_vsock_keep(u32 guest_port, u32 host_port)
	__unkernel_import(wasm_driver_vsock_keep);

struct kwvsock {
	struct sk_buff_head tx_queue;	/* packets the host has not taken yet */
	/*
	 * Receiving and the queued sends run on threads of their own, with
	 * more than one CPU SCHED_FIFO at the priority of threaded interrupt
	 * handlers (sched_set_fifo()): they preempt the default policy's
	 * tasks and real-time tasks of a lower priority. Two threads, so that
	 * a send does not wait while the receive work sleeps (lock_sock()).
	 */
	struct kthread_worker *rx_worker, *tx_worker;
	struct kthread_work tx_work;
	struct kthread_delayed_work rx_work;
	void *tx_bounce;		/* a nonlinear packet's payload, made linear */
	void *rx_bounce;		/* a packet on its way into a nonlinear skb */
	unsigned long rx_dropped;	/* malformed packets from the host */
};

static struct kwvsock kwvsock;

/*
 * SMP: the host's imports answer on CPU 0 alone, so the workers run there,
 * and another CPU's packets wait in tx_queue for tx_work.
 */
#ifdef CONFIG_SMP
#define KWVSOCK_CPU	0
#define kwvsock_worker(name)	kthread_run_worker_on_cpu(KWVSOCK_CPU, 0, name "/%u")
#else
#define kwvsock_worker(name)	kthread_run_worker(0, name)
#endif

static u32 kwvsock_get_local_cid(void)
{
	return KWVSOCK_GUEST_CID;
}

/* Hand @skb to the host; true if it took it (the skb is then consumed). */
static bool kwvsock_xmit(struct sk_buff *skb)
{
	const void *data = skb->data;
	int ret;

	if (skb->len && skb_is_nonlinear(skb)) {
		skb_copy_bits(skb, 0, kwvsock.tx_bounce, skb->len);
		data = kwvsock.tx_bounce;
	}
	ret = wasm_driver_vsock_send(virtio_vsock_hdr(skb), skb->len ? data : NULL, skb->len);
	if (ret == -EAGAIN)
		return false;
	/* Any other result: the host has it, or never will (an error). */
	virtio_transport_deliver_tap_pkt(skb);
	virtio_transport_consume_skb_sent(skb, true);
	return true;
}

static void kwvsock_tx_work(struct kthread_work *work)
{
	int n;

	for (n = 0; n < KWVSOCK_BATCH; n++) {
		struct sk_buff *skb = virtio_vsock_skb_dequeue(&kwvsock.tx_queue);

		if (!skb)
			break;
		if (!kwvsock_xmit(skb)) {
			virtio_vsock_skb_queue_head(&kwvsock.tx_queue, skb);
			break;	/* until the host raises WASM_IRQ_VSOCK */
		}
	}
	/* More may be queued: go on in a fresh item (the thread may park between). */
	if (n == KWVSOCK_BATCH)
		kthread_queue_work(kwvsock.tx_worker, &kwvsock.tx_work);
	/*
	 * Equal SCHED_FIFO threads take no turns: let a waiting receive go
	 * first, also before an item that other CPUs queued meanwhile.
	 */
	if (task_is_running(kwvsock.rx_worker->task))
		yield();
}

static int kwvsock_send_pkt(struct sk_buff *skb, struct net *net)
{
	int len = skb->len;

	/*
	 * Straight to the host while nothing waits before it (the kernel has
	 * no preemption, and only CPU 0 sends, so the check and the send
	 * cannot race the work item); else in order behind the waiting
	 * packets.
	 */
#ifdef CONFIG_SMP
	if (smp_processor_id()) {
		virtio_vsock_skb_queue_tail(&kwvsock.tx_queue, skb);
		kthread_queue_work(kwvsock.tx_worker, &kwvsock.tx_work);
		return len;
	}
#endif
	if (skb_queue_empty_lockless(&kwvsock.tx_queue) && kwvsock_xmit(skb))
		return len;
	virtio_vsock_skb_queue_tail(&kwvsock.tx_queue, skb);
	return len;
}

static int kwvsock_cancel_pkt(struct vsock_sock *vsk)
{
	virtio_transport_purge_skbs(vsk, &kwvsock.tx_queue);
	return 0;
}

static bool kwvsock_stream_allow(struct vsock_sock *vsk, u32 cid, u32 port)
{
	return vsock_net_mode_global(vsk);
}

static bool kwvsock_seqpacket_allow(struct vsock_sock *vsk, u32 remote_cid)
{
	return false;	/* the host does not do SEQPACKET (VIRTIO_VSOCK_F_SEQPACKET) */
}

static struct virtio_transport kwvsock_transport = {
	.transport = {
		.module                   = THIS_MODULE,

		.get_local_cid            = kwvsock_get_local_cid,

		.init                     = virtio_transport_do_socket_init,
		.destruct                 = virtio_transport_destruct,
		.release                  = virtio_transport_release,
		.connect                  = virtio_transport_connect,
		.shutdown                 = virtio_transport_shutdown,
		.cancel_pkt               = kwvsock_cancel_pkt,

		.dgram_bind               = virtio_transport_dgram_bind,
		.dgram_dequeue            = virtio_transport_dgram_dequeue,
		.dgram_enqueue            = virtio_transport_dgram_enqueue,
		.dgram_allow              = virtio_transport_dgram_allow,

		.stream_dequeue           = virtio_transport_stream_dequeue,
		.stream_enqueue           = virtio_transport_stream_enqueue,
		.stream_has_data          = virtio_transport_stream_has_data,
		.stream_has_space         = virtio_transport_stream_has_space,
		.stream_rcvhiwat          = virtio_transport_stream_rcvhiwat,
		.stream_is_active         = virtio_transport_stream_is_active,
		.stream_allow             = kwvsock_stream_allow,

		.seqpacket_dequeue        = virtio_transport_seqpacket_dequeue,
		.seqpacket_enqueue        = virtio_transport_seqpacket_enqueue,
		.seqpacket_allow          = kwvsock_seqpacket_allow,
		.seqpacket_has_data       = virtio_transport_seqpacket_has_data,

		.notify_poll_in           = virtio_transport_notify_poll_in,
		.notify_poll_out          = virtio_transport_notify_poll_out,
		.notify_recv_init         = virtio_transport_notify_recv_init,
		.notify_recv_pre_block    = virtio_transport_notify_recv_pre_block,
		.notify_recv_pre_dequeue  = virtio_transport_notify_recv_pre_dequeue,
		.notify_recv_post_dequeue = virtio_transport_notify_recv_post_dequeue,
		.notify_send_init         = virtio_transport_notify_send_init,
		.notify_send_pre_block    = virtio_transport_notify_send_pre_block,
		.notify_send_pre_enqueue  = virtio_transport_notify_send_pre_enqueue,
		.notify_send_post_enqueue = virtio_transport_notify_send_post_enqueue,
		.notify_buffer_size       = virtio_transport_notify_buffer_size,
		.notify_set_rcvlowat      = virtio_transport_notify_set_rcvlowat,

		.unsent_bytes             = virtio_transport_unsent_bytes,

		.read_skb                 = virtio_transport_read_skb,
	},

	.send_pkt = kwvsock_send_pkt,
};

/*
 * An skb for a packet of @len bytes, without waiting for memory: a task that
 * holds memory, or that the OOM killer chose, may itself wait for a packet
 * behind this one (a page of a host file system). GFP_ATOMIC may use the part
 * of the reserves that is there for this. Without a free run of pages for a
 * linear skb the payload goes into whatever pages there are.
 */
static struct sk_buff *kwvsock_rx_alloc(u32 len)
{
	gfp_t gfp = GFP_ATOMIC | __GFP_NOWARN;
	struct sk_buff *skb = virtio_vsock_alloc_linear_skb(len, gfp);

	if (!skb && len > SKB_WITH_OVERHEAD(PAGE_SIZE))
		skb = __virtio_vsock_alloc_skb_with_frags(VIRTIO_VSOCK_SKB_HEADROOM,
							  len - VIRTIO_VSOCK_SKB_HEADROOM, gfp);
	return skb;
}

/* Take the host's next packet, of @len bytes, into @skb: header and payload. */
static void kwvsock_rx_copy(struct sk_buff *skb, u32 len)
{
	if (!skb_is_nonlinear(skb)) {
		/* The header lands in the headroom, the payload at skb->data. */
		wasm_driver_vsock_recv(skb->head, len);
		return;
	}
	wasm_driver_vsock_recv(kwvsock.rx_bounce, len);
	memcpy(skb->head, kwvsock.rx_bounce, VIRTIO_VSOCK_SKB_HEADROOM);
	/* skb_store_bits() goes by the length, which is set again later. */
	skb->len = skb->data_len;
	skb_store_bits(skb, 0, kwvsock.rx_bounce + VIRTIO_VSOCK_SKB_HEADROOM, skb->data_len);
	skb->len = 0;
}

static void kwvsock_rx_work(struct kthread_work *work)
{
	unsigned int noreclaim;
	int n;

	for (n = 0; n < KWVSOCK_BATCH; n++) {
		u32 len = wasm_driver_vsock_rx_len(), payload;
		struct virtio_vsock_hdr *hdr;
		struct sk_buff *skb;

		if (!len)
			break;
		if (len < sizeof(*hdr) || len > KWVSOCK_RX_MAX) {
			wasm_driver_vsock_recv(NULL, 0);
			kwvsock.rx_dropped++;
			continue;
		}
		skb = kwvsock_rx_alloc(len);
		if (!skb) {
			/* The host keeps the packet: try again a little later. */
			kthread_queue_delayed_work(kwvsock.rx_worker, &kwvsock.rx_work,
						   msecs_to_jiffies(10));
			break;
		}
		kwvsock_rx_copy(skb, len);
		hdr = virtio_vsock_hdr(skb);
		payload = le32_to_cpu(hdr->len);
		if (payload != len - sizeof(*hdr)) {
			kfree_skb(skb);
			kwvsock.rx_dropped++;
			continue;
		}
		if (payload)
			virtio_vsock_skb_put(skb, payload);
		virtio_transport_deliver_tap_pkt(skb);
		/*
		 * NULL: global mode, as virtio-vsock (no local-mode namespaces).
		 * The few small allocations below (an answer, a connection's
		 * socket) must not wait for memory either.
		 */
		noreclaim = memalloc_noreclaim_save();
		virtio_transport_recv_pkt(&kwvsock_transport, skb, NULL);
		memalloc_noreclaim_restore(noreclaim);
	}
	/* More may be queued: go on in a fresh item (the thread may park between). */
	if (n == KWVSOCK_BATCH)
		kthread_mod_delayed_work(kwvsock.rx_worker, &kwvsock.rx_work, 0);
	/* Equal SCHED_FIFO threads take no turns: let a waiting send go first. */
	if (task_is_running(kwvsock.tx_worker->task))
		yield();
}

static irqreturn_t kwvsock_irq(int irq, void *dev_id)
{
	kthread_mod_delayed_work(kwvsock.rx_worker, &kwvsock.rx_work, 0);
	if (!skb_queue_empty_lockless(&kwvsock.tx_queue))
		kthread_queue_work(kwvsock.tx_worker, &kwvsock.tx_work);
	return IRQ_HANDLED;
}

/*
 * As virtio_vsock_reset_sock(): under vsock_table_lock, without sk_lock.
 * An established connection the new host took over stays.
 */
static void kwvsock_reset_sock(struct sock *sk)
{
	struct vsock_sock *vsk = vsock_sk(sk);

	if (sk->sk_state == TCP_ESTABLISHED &&
	    wasm_driver_vsock_keep(vsk->local_addr.svm_port, vsk->remote_addr.svm_port) > 0)
		return;
	sk->sk_state = TCP_CLOSE;
	sk->sk_err = ECONNRESET;
	sk_error_report(sk);
}

/*
 * A snapshot was restored: the new host knows none of the connections but
 * those it kept. Packets still queued for the others get an RST from it.
 */
static int kwvsock_restored(struct notifier_block *nb, unsigned long action, void *data)
{
	vsock_for_each_connected_socket(&kwvsock_transport.transport, kwvsock_reset_sock);
	return NOTIFY_OK;
}

static struct notifier_block kwvsock_restore_nb = {
	.notifier_call = kwvsock_restored,
};

static int __init kwvsock_init(void)
{
	int err;

	if (wasm_driver_vsock_init(KWVSOCK_GUEST_CID, KWVSOCK_RX_MAX) < 0) {
		pr_info("kwvsock: no host vsock\n");
		return 0;
	}

	skb_queue_head_init(&kwvsock.tx_queue);
	kthread_init_work(&kwvsock.tx_work, kwvsock_tx_work);
	kthread_init_delayed_work(&kwvsock.rx_work, kwvsock_rx_work);
	kwvsock.tx_bounce = kvmalloc(VIRTIO_VSOCK_MAX_PKT_BUF_SIZE, GFP_KERNEL);
	kwvsock.rx_bounce = kvmalloc(KWVSOCK_RX_MAX, GFP_KERNEL);
	err = -ENOMEM;
	if (!kwvsock.tx_bounce || !kwvsock.rx_bounce)
		goto err_free;
	kwvsock.rx_worker = kwvsock_worker("kwvsock-rx");
	if (IS_ERR(kwvsock.rx_worker)) {
		err = PTR_ERR(kwvsock.rx_worker);
		goto err_free;
	}
	kwvsock.tx_worker = kwvsock_worker("kwvsock-tx");
	if (IS_ERR(kwvsock.tx_worker)) {
		err = PTR_ERR(kwvsock.tx_worker);
		goto err_rx_worker;
	}
	/*
	 * Not on one CPU: a default-policy reader that a SCHED_FIFO thread
	 * wakes gets no wakeup preemption check, so it waits there until the
	 * slice of the busy task the thread interrupted ends. The other CPUs
	 * come up after boot: ask how many there can be, not how many run.
	 */
	if (num_possible_cpus() > 1) {
		sched_set_fifo(kwvsock.rx_worker->task);
		sched_set_fifo(kwvsock.tx_worker->task);
	}

	err = request_irq(WASM_IRQ_VSOCK, kwvsock_irq, 0, "kwvsock", &kwvsock);
	if (err)
		goto err_workers;
	err = vsock_core_register(&kwvsock_transport.transport, VSOCK_TRANSPORT_F_G2H);
	if (err)
		goto err_irq;
	kw_park_register_restore_notifier(&kwvsock_restore_nb);
	pr_info("kwvsock: host vsock, guest CID %u\n", KWVSOCK_GUEST_CID);
	/* Packets may have been queued before the handler existed. */
	kthread_queue_delayed_work(kwvsock.rx_worker, &kwvsock.rx_work, 0);
	return 0;

err_irq:
	free_irq(WASM_IRQ_VSOCK, &kwvsock);
	/* The IRQ may have queued them, and rx_work may have armed its retry. */
	kthread_cancel_delayed_work_sync(&kwvsock.rx_work);
	kthread_cancel_work_sync(&kwvsock.tx_work);
	skb_queue_purge(&kwvsock.tx_queue);
err_workers:
	kthread_destroy_worker(kwvsock.tx_worker);
err_rx_worker:
	kthread_destroy_worker(kwvsock.rx_worker);
err_free:
	kvfree(kwvsock.rx_bounce);
	kvfree(kwvsock.tx_bounce);
	return err;
}
device_initcall(kwvsock_init);
