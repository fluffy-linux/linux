# SPDX-License-Identifier: GPL-2.0-only

KBUILD_DEFCONFIG := kw_defconfig

# User mode is arm64.
UTS_MACHINE := aarch64

KCFLAGS += -nostdlib -fno-builtin
KCFLAGS += -march=wasm64
KAFLAGS += -march=wasm64
KBUILD_LDFLAGS += -mwasm64

# An SMP kernel (CONFIG_SMP) always links against a shared memory.
ifeq ($(CONFIG_SMP),y)
KW_SHARED_MEMORY := 1
endif

# Experimental (SMP groundwork; the kernel stays UP): KW_ATOMICS=1 builds
# with the wasm atomics feature, so the __atomic_* builtins behind
# atomic.h, cmpxchg.h and barrier.h become real atomic instructions.
# KW_SHARED_MEMORY=1 (implies KW_ATOMICS=1) also links vmlinux against a
# shared imported memory: every data segment becomes passive and
# __wasm_init_memory (the start function) initialises them once. kwemu
# (KWEMU=) must be built with atomics too (zig build -Dkwemu-atomics=true).
ifeq ($(KW_SHARED_MEMORY),1)
KW_ATOMICS := 1
LDFLAGS_vmlinux += --shared-memory
endif
ifeq ($(KW_ATOMICS),1)
KCFLAGS += -matomics -mbulk-memory
KAFLAGS += -matomics -mbulk-memory
endif

# The module exports only what the host reads (unkernel's js/core): the
# entry points and the function table, which kwemu's JIT fills, and the
# addresses of wasm_host_irqs, linux_banner, _end and kw_prof. The rest
# depends on the build: what WebAssembly programs call (BINFMT_WASM), the
# other CPUs' entry points (SMP), the flag that
# guards the data segments of a shared memory, and the counters of a kwemu
# built with stats. kw_abi_version is for the build tools, which read the
# number it returns from the module.
LDFLAGS_vmlinux += --export-table
LDFLAGS_vmlinux += --export=_start --export=ret_from_fork --export=kw_resume
LDFLAGS_vmlinux += --export=wasm_host_irqs --export=linux_banner
LDFLAGS_vmlinux += --export=_end --export=kw_prof
LDFLAGS_vmlinux += --export-if-defined=kw_prog_syscall
LDFLAGS_vmlinux += --export-if-defined=kw_prog_poll
LDFLAGS_vmlinux += --export-if-defined=kw_prog_yield
LDFLAGS_vmlinux += --export-if-defined=kw_prog_fault
LDFLAGS_vmlinux += --export-if-defined=kw_prog_registers
LDFLAGS_vmlinux += --export-if-defined=kw_prog_cpus
LDFLAGS_vmlinux += --export-if-defined=kw_prog_clock
LDFLAGS_vmlinux += --export-if-defined=kw_secondary_entry
LDFLAGS_vmlinux += --export-if-defined=kw_secondary_resume
LDFLAGS_vmlinux += --export-if-defined=__wasm_init_memory_flag
LDFLAGS_vmlinux += --export-if-defined=kw_abi_version
LDFLAGS_vmlinux += --export-if-defined=kw_debug_stats
LDFLAGS_vmlinux += --export-if-defined=kw_debug_cpu_of_jit_buf

core-y += arch/wasm/kernel/
core-y += arch/wasm/mm/
libs-y += arch/wasm/lib/

# Prebuilt guest CPU emulator (wasm64 static library or relocatable object
# from unkernel's `zig build`: zig-out/lib/libkwemu.a or kwemu.o).
ifneq ($(KWEMU),)
libs-y += $(KWEMU)
endif

define archhelp
	echo  '* vmlinux        - Standard Wasm kernel (KWEMU=/path/libkwemu.a)'
endef
