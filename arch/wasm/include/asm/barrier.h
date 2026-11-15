/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_BARRIER_H
#define _ASM_WASM_BARRIER_H

/*
 * Inspired by:
 * https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2020/p0124r7.html
 */
#define __mb()	__atomic_thread_fence(__ATOMIC_SEQ_CST)
#define __rmb()	__atomic_thread_fence(__ATOMIC_ACQ_REL)
#define __wmb()	__atomic_thread_fence(__ATOMIC_ACQ_REL)

#if defined(CONFIG_SMP) && !defined(__ASSEMBLER__)
/*
 * Wasm atomic loads and stores are seq_cst, so they are acquire and release
 * by themselves (on x86-64 a plain mov and an xchg, on arm64 ldar and stlr),
 * without the atomic.fence that asm-generic adds.
 *
 * smp_mb__before_atomic() and smp_mb__after_atomic() stay asm-generic's full
 * fences, although a Wasm RMW is seq_cst: that orders it among the atomic
 * accesses, not the plain ones around it. On x86-64 every RMW is a full
 * barrier, but on arm64 a compare-and-swap that fails is only an acquire
 * (__wake_q_add() relies on the barrier then), and without LSE engines emit
 * ldaxr/stlxr, which lets a later load pass an earlier store. The _acquire
 * and _release RMWs need no fence (asm/atomic.h).
 */
#define __smp_load_acquire(p)						\
({									\
	typeof(p) ___p = (p);						\
	__unqual_scalar_typeof(*___p) ___v;				\
	compiletime_assert_atomic_type(*___p);				\
	___v = __atomic_load_n(						\
		(const volatile __unqual_scalar_typeof(*___p) *)___p,	\
		__ATOMIC_SEQ_CST);					\
	(typeof(*___p))___v;						\
})

#define __smp_store_release(p, v)					\
do {									\
	typeof(p) ___p = (p);						\
	compiletime_assert_atomic_type(*___p);				\
	__atomic_store_n(						\
		(volatile __unqual_scalar_typeof(*___p) *)___p,		\
		(__unqual_scalar_typeof(*___p))(v),			\
		__ATOMIC_SEQ_CST);					\
} while (0)

/*
 * SMP: a spin until another CPU changes memory (try_to_wake_up() waiting
 * for a task to leave the other CPU, qrwlock, csd waits) steps through
 * wait.c, which spins for kw_spin_us= and then blocks the host thread for
 * up to kw_spin_sleep_us= at a time: the CPU it waits for may be a
 * descheduled host thread.
 */
struct kw_spin {
	unsigned long long t0;
	unsigned int n;
};
void kw_spin_step(struct kw_spin *s);

#define smp_cond_load_relaxed(ptr, cond_expr) ({		\
	typeof(ptr) __PTR = (ptr);				\
	__unqual_scalar_typeof(*ptr) VAL;			\
	struct kw_spin __kws = { 0, 0 };			\
	for (;;) {						\
		VAL = READ_ONCE(*__PTR);			\
		if (cond_expr)					\
			break;					\
		kw_spin_step(&__kws);				\
	}							\
	(typeof(*ptr))VAL;					\
})
#endif

#include <asm-generic/barrier.h>

#endif /* _ASM_WASM_BARRIER_H */
