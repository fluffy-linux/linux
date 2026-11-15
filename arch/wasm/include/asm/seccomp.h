/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * seccomp for the arm64 user ABI (as arch/arm64, without compat): filters
 * see AUDIT_ARCH_AARCH64 and arm64's syscall numbers. SECCOMP_ARCH_NATIVE
 * turns on the per-filter cache of syscalls that are always allowed, so
 * those skip the BPF interpreter (the arch has no BPF JIT).
 */
#ifndef _ASM_WASM_SECCOMP_H
#define _ASM_WASM_SECCOMP_H

#include <asm-generic/seccomp.h>

#define SECCOMP_ARCH_NATIVE		AUDIT_ARCH_AARCH64
#define SECCOMP_ARCH_NATIVE_NR		NR_syscalls
#define SECCOMP_ARCH_NATIVE_NAME	"aarch64"

#endif /* _ASM_WASM_SECCOMP_H */
