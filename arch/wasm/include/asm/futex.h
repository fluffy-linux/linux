/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_FUTEX_H
#define _ASM_WASM_FUTEX_H

#include <linux/futex.h>
#include <linux/uaccess.h>
#include <asm/errno.h>

/*
 * Read-modify-write of a user word through its kernel address
 * (kw_user_addr(), valid until the next poll point). On SMP user code on
 * other CPUs updates the same word with exclusives (LDXR/STXR; kwemu's
 * atomics are wasm atomics on the same memory), so these are wasm atomics
 * too, fully ordered as arm64's LDAXR/STLXR loops with a DMB. Without wasm atomics
 * (UP) the compiler makes them plain loads and stores, which suffices:
 * one CPU, no preemption, and user code only runs inside kw_run().
 */
static inline int futex_atomic_cmpxchg_inatomic(u32 *uval, u32 __user *uaddr,
						u32 oldval, u32 newval)
{
	u32 *p;

	if (!access_ok(uaddr, sizeof(u32)))
		return -EFAULT;
	p = kw_user_addr(uaddr, sizeof(u32), true);
	if (!p)
		return -EFAULT;

	*uval = oldval;
	__atomic_compare_exchange_n(p, uval, newval, false, __ATOMIC_SEQ_CST,
				    __ATOMIC_SEQ_CST);
	return 0;
}

static inline int arch_futex_atomic_op_inuser(int op, u32 oparg, int *oval,
					      u32 __user *uaddr)
{
	u32 *p, old;

	if (!access_ok(uaddr, sizeof(u32)))
		return -EFAULT;
	p = kw_user_addr(uaddr, sizeof(u32), true);
	if (!p)
		return -EFAULT;

	switch (op) {
	case FUTEX_OP_SET:
		old = __atomic_exchange_n(p, oparg, __ATOMIC_SEQ_CST);
		break;
	case FUTEX_OP_ADD:
		old = __atomic_fetch_add(p, oparg, __ATOMIC_SEQ_CST);
		break;
	case FUTEX_OP_OR:
		old = __atomic_fetch_or(p, oparg, __ATOMIC_SEQ_CST);
		break;
	case FUTEX_OP_ANDN:
		old = __atomic_fetch_and(p, ~oparg, __ATOMIC_SEQ_CST);
		break;
	case FUTEX_OP_XOR:
		old = __atomic_fetch_xor(p, oparg, __ATOMIC_SEQ_CST);
		break;
	default:
		return -ENOSYS;
	}
	*oval = old;
	return 0;
}

#endif /* _ASM_WASM_FUTEX_H */
