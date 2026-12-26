/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_IRQ_H
#define _ASM_WASM_IRQ_H

#define NR_IRQS 32

#define WASM_IRQ_TIMER			0	/* kernel-internal clockevent */
#define WASM_IRQ_CONSOLE		1	/* host: console input pending */
#define WASM_IRQ_NET			2	/* host: network frames queued */
#define WASM_IRQ_BLOCK			3	/* host: kwblk completions */
#define WASM_IRQ_SYNC			4	/* host: write back all filesystems */
#define WASM_IRQ_INPUT			5	/* host: kwinput events queued */
#define WASM_IRQ_VSOCK			6	/* host: kwvsock packets queued, or room again */
#define WASM_IRQ_SHM			7	/* host: kwshm requests queued */
#define WASM_IRQ_SNAPSHOT		8	/* host: park every task, then wasm_snapshot_point() */
#define WASM_IRQ_PROFILE		9	/* host: take a time sample (prof.c), set in every CPU's word */
#define WASM_IRQ_VIRTIO			10	/* host: kwvirtio used buffers or a config change */
#define WASM_IRQ_DROP_CACHES		11	/* host: with WASM_IRQ_SNAPSHOT, drop the caches first (park.c) */
#define WASM_IRQ_SERIAL			12	/* host: a kwserial port has events (data, room, signals, errors) */
#define WASM_IRQ_USB			13	/* host: kwusb transfers completed, or a port changed */
#define WASM_IRQ_BT			14	/* host: kwbt packets received, room to send, or a controller attached or detached */

/*
 * SMP: inter-processor interrupts are bits of the target CPU's pending word
 * (CPU 0's is wasm_host_irqs, where the host sets the device bits above;
 * the others' are kw_irq_words[]), set atomically by the sender, which then
 * wakes the target (memory.atomic.notify).
 */
#define KW_IPI_RESCHEDULE		24
#define KW_IPI_CALL_FUNC		25
#define KW_IPI_STOP			26
/* No handler: ends a blocking wait for a lock or a csd (wait.c). */
#define KW_IPI_KICK			27
/* Something was sent to its host's thread (progs.c): let that take it. */
#define KW_IPI_MAIL			28
#define KW_IPI_MASK			(31U << KW_IPI_RESCHEDULE)

#include <asm-generic/irq.h>

#ifndef __ASSEMBLER__
#include <linux/types.h>

struct pt_regs;

/* Run pending timer/host interrupts if irqs are enabled in @regs' context. */
bool wasm_poll_irqs(struct pt_regs *regs);
/* Nanoseconds until the next timer expiry, -1 if none. */
long long wasm_timer_timeout(void);
/* Periodic yield to the host event loop (irq.c, traps.c). */
bool kw_yield_due(u64 now);
u64 kw_yield_now(void);

#ifdef CONFIG_SMP
/* @cpu's word of pending interrupts. */
u32 *kw_irq_word_of(int cpu);
/* Set @bits in @cpu's word and wake it (any context, any CPU). */
void kw_irq_raise(int cpu, u32 bits);
/* smp.c: run the IPIs in @bits (in interrupt context). */
void kw_handle_ipis(u32 bits);
#endif
#endif

#endif /* _ASM_WASM_IRQ_H */
