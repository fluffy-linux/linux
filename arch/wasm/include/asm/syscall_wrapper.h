/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Syscall wrappers: every syscall gets a uniform (const struct pt_regs *)
 * entry point, so the table can be called through one Wasm function type.
 * Based on arch/riscv/include/asm/syscall_wrapper.h; the registers are
 * arm64's (arguments in x0..x5).
 */

#ifndef __ASM_SYSCALL_WRAPPER_H
#define __ASM_SYSCALL_WRAPPER_H

#include <asm/ptrace.h>

asmlinkage long __wasm_sys_ni_syscall(const struct pt_regs *);

#define __SYSCALL_SE_DEFINEx(x, prefix, name, ...)					\
	static long __se_##prefix##name(__MAP(x,__SC_LONG,__VA_ARGS__));		\
	static long __se_##prefix##name(__MAP(x,__SC_LONG,__VA_ARGS__))

#define SC_WASM_REGS_TO_ARGS(nargs, ...)						\
	__MAP(nargs,__SC_ARGS								\
	      ,,regs->orig_x0,,regs->user.x[1],,regs->user.x[2]			\
	      ,,regs->user.x[3],,regs->user.x[4],,regs->user.x[5],,regs->user.x[6])

#define __SYSCALL_DEFINEx(x, name, ...)						\
	asmlinkage long __wasm_sys##name(const struct pt_regs *regs);		\
	ALLOW_ERROR_INJECTION(__wasm_sys##name, ERRNO);				\
	static inline long __do_sys##name(__MAP(x,__SC_DECL,__VA_ARGS__));	\
	__SYSCALL_SE_DEFINEx(x, sys, name, __VA_ARGS__)				\
	{									\
		long ret = __do_sys##name(__MAP(x,__SC_CAST,__VA_ARGS__));	\
		__MAP(x,__SC_TEST,__VA_ARGS__);					\
		__PROTECT(x, ret,__MAP(x,__SC_ARGS,__VA_ARGS__));		\
		return ret;							\
	}									\
	asmlinkage long __wasm_sys##name(const struct pt_regs *regs)		\
	{									\
		return __se_sys##name(SC_WASM_REGS_TO_ARGS(x,__VA_ARGS__));	\
	}									\
	static inline long __do_sys##name(__MAP(x,__SC_DECL,__VA_ARGS__))

#define SYSCALL_DEFINE0(sname)							\
	SYSCALL_METADATA(_##sname, 0);						\
	asmlinkage long __wasm_sys_##sname(const struct pt_regs *__unused);	\
	ALLOW_ERROR_INJECTION(__wasm_sys_##sname, ERRNO);			\
	asmlinkage long __wasm_sys_##sname(const struct pt_regs *__unused)

#define COND_SYSCALL(name)							\
	asmlinkage long __weak __wasm_sys_##name(const struct pt_regs *regs);	\
	asmlinkage long __weak __wasm_sys_##name(const struct pt_regs *regs)	\
	{									\
		return sys_ni_syscall();					\
	}

#endif /* __ASM_SYSCALL_WRAPPER_H */
