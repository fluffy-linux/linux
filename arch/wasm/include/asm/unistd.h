/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_WASM_UNISTD_H
#define _ASM_WASM_UNISTD_H

/* Same set of wants as arm64 (no compat): user mode sees the arm64 syscall ABI. */
#define __ARCH_WANT_SYS_CLONE
#define __ARCH_WANT_NEW_STAT

#include <uapi/asm/unistd.h>

#define NR_syscalls (__NR_syscalls)

#endif /* _ASM_WASM_UNISTD_H */
