/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_FUTEX_H
#define _ASM_WASM_FUTEX_H

#include <asm/prog.h>
/* A WebAssembly program's memory has no pages by which others could find it. */
#define arch_futex_all_private(mm)	(kw_prog(mm) != 0)

#ifndef CONFIG_SMP
/* One CPU and no preemption: get_user() and put_user(), which also reach a WebAssembly program's memory. */
#include <asm-generic/futex.h>
#else

#include <linux/futex.h>
#include <linux/uaccess.h>
#include <asm/errno.h>

/*
 * Read-modify-write of a user word through its kernel address
 * (kw_user_addr(), valid until the next poll point). On SMP user code on
 * other CPUs updates the same word with exclusives (LDXR/STXR; kwemu's
 * atomics are wasm atomics on the same memory), so these are wasm atomics
 * too, fully ordered as arm64's LDAXR/STLXR loops with a DMB. A WebAssembly
 * program's memory has an atomic compare and exchange of its own (asm/prog.h).
 */
static inline int kw_prog_futex_cmpxchg(u32 *uval, u32 __user *uaddr, u32 oldval, u32 newval)
{
#ifdef CONFIG_BINFMT_WASM
	s64 was = wasm_prog_swap(kw_prog(current->mm), uaddr, oldval, newval);

	if (was < 0)
		return -EFAULT;
	*uval = was;
#endif
	return 0;
}

static inline int kw_prog_futex_op(int op, u32 oparg, int *oval, u32 __user *uaddr)
{
	u32 old, new, was;

	if (raw_copy_from_user(&old, uaddr, sizeof(old)))
		return -EFAULT;
	for (;; old = was) {
		switch (op) {
		case FUTEX_OP_SET:
			new = oparg;
			break;
		case FUTEX_OP_ADD:
			new = old + oparg;
			break;
		case FUTEX_OP_OR:
			new = old | oparg;
			break;
		case FUTEX_OP_ANDN:
			new = old & ~oparg;
			break;
		case FUTEX_OP_XOR:
			new = old ^ oparg;
			break;
		default:
			return -ENOSYS;
		}
		if (kw_prog_futex_cmpxchg(&was, uaddr, old, new))
			return -EFAULT;
		if (was == old)
			break;
	}
	*oval = old;
	return 0;
}

static inline int futex_atomic_cmpxchg_inatomic(u32 *uval, u32 __user *uaddr,
						u32 oldval, u32 newval)
{
	u32 *p;

	if (!access_ok(uaddr, sizeof(u32)))
		return -EFAULT;
	if (kw_prog(current->mm))
		return kw_prog_futex_cmpxchg(uval, uaddr, oldval, newval);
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
	if (kw_prog(current->mm))
		return kw_prog_futex_op(op, oparg, oval, uaddr);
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

#endif /* CONFIG_SMP */
#endif /* _ASM_WASM_FUTEX_H */
