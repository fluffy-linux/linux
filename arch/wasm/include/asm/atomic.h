/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_ATOMIC_H
#define _ASM_WASM_ATOMIC_H

#include <linux/compiler.h>
#include <asm/cmpxchg.h>
#include <asm/rwonce.h>

/*
 * atomic_read() and atomic_set() are relaxed, so they are READ_ONCE() and
 * WRITE_ONCE(), which SMP relies on being single-copy atomic anyway. With
 * wasm atomics a seq_cst store would be an xchg on x86 hosts (about 4 ns
 * in V8, against 0.2 for a plain store).
 */
#define arch_atomic_read(v)			READ_ONCE((v)->counter)
#define arch_atomic_set(v, i)			WRITE_ONCE((v)->counter, (i))

#define arch_atomic_cmpxchg(v, old, new)	arch_cmpxchg(&((v)->counter), old, new)
#define arch_atomic_xchg(v, new)		arch_xchg(&((v)->counter), new)

#define arch_atomic_fetch_add(i, v)		__atomic_fetch_add(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic_fetch_add_relaxed(i, v)	__atomic_fetch_add(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic_add_return(i, v)		__atomic_add_fetch(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic_add_return_relaxed(i, v)	__atomic_add_fetch(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic_add				arch_atomic_add_return

#define arch_atomic_fetch_sub(i, v)		__atomic_fetch_sub(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic_fetch_sub_relaxed(i, v)	__atomic_fetch_sub(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic_sub_return(i, v)		__atomic_sub_fetch(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic_sub_return_relaxed(i, v)	__atomic_sub_fetch(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic_sub				arch_atomic_sub_return

#define arch_atomic_fetch_and(i, v)		__atomic_fetch_and(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic_fetch_and_relaxed(i, v)	__atomic_fetch_and(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic_and(i, v)			__atomic_and_fetch(&((v)->counter), (i), __ATOMIC_SEQ_CST)

#define arch_atomic_fetch_or(i, v)		__atomic_fetch_or(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic_fetch_or_relaxed(i, v)	__atomic_fetch_or(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic_or(i, v)			__atomic_or_fetch(&((v)->counter), (i), __ATOMIC_SEQ_CST)

#define arch_atomic_fetch_xor(i, v)		__atomic_fetch_xor(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic_fetch_xor_relaxed(i, v)	__atomic_fetch_xor(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic_xor(i, v)			__atomic_xor_fetch(&((v)->counter), (i), __ATOMIC_SEQ_CST)

/*
 * Every Wasm RMW is seq_cst, so also acquire and release: the _acquire and
 * _release forms made from _relaxed ones (linux/atomic/atomic-arch-fallback.h)
 * need no fence of their own.
 */
#define __atomic_acquire_fence()		barrier()
#define __atomic_release_fence()		barrier()

#define ATOMIC64_INIT(i) { (i) }

#define arch_atomic64_read(v)			READ_ONCE((v)->counter)
#define arch_atomic64_set(v, i)			WRITE_ONCE((v)->counter, (i))

#define arch_atomic64_cmpxchg(v, old, new)	arch_cmpxchg(&((v)->counter), old, new)
#define arch_atomic64_xchg(v, new)		arch_xchg(&((v)->counter), new)

#define arch_atomic64_fetch_add(i, v)		__atomic_fetch_add(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic64_fetch_add_relaxed(i, v)	__atomic_fetch_add(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic64_add_return(i, v)		__atomic_add_fetch(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic64_add_return_relaxed(i, v)	__atomic_add_fetch(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic64_add			arch_atomic64_add_return

#define arch_atomic64_fetch_sub(i, v)		__atomic_fetch_sub(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic64_fetch_sub_relaxed(i, v)	__atomic_fetch_sub(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic64_sub_return(i, v)		__atomic_sub_fetch(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic64_sub_return_relaxed(i, v)	__atomic_sub_fetch(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic64_sub			arch_atomic64_sub_return

#define arch_atomic64_fetch_and(i, v)		__atomic_fetch_and(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic64_fetch_and_relaxed(i, v)	__atomic_fetch_and(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic64_and(i, v)			__atomic_and_fetch(&((v)->counter), (i), __ATOMIC_SEQ_CST)

#define arch_atomic64_fetch_or(i, v)		__atomic_fetch_or(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic64_fetch_or_relaxed(i, v)	__atomic_fetch_or(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic64_or(i, v)			__atomic_or_fetch(&((v)->counter), (i), __ATOMIC_SEQ_CST)

#define arch_atomic64_fetch_xor(i, v)		__atomic_fetch_xor(&((v)->counter), (i), __ATOMIC_SEQ_CST)
#define arch_atomic64_fetch_xor_relaxed(i, v)	__atomic_fetch_xor(&((v)->counter), (i), __ATOMIC_RELAXED)
#define arch_atomic64_xor(i, v)			__atomic_xor_fetch(&((v)->counter), (i), __ATOMIC_SEQ_CST)

#endif /* _ASM_WASM_ATOMIC_H */
