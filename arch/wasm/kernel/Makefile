# SPDX-License-Identifier: GPL-2.0-only

extra-y += vmlinux.lds

obj-$(CONFIG_BINFMT_WASM) += binfmt_wasm.o prog.o
obj-y += cpu.o
obj-y += entry.o
obj-y += head.o
obj-y += irq.o
obj-y += irqflags.o
obj-$(CONFIG_KW_PARK) += park.o
obj-y += process.o
obj-y += prof.o
obj-y += ptrace.o
obj-y += random.o
obj-y += reboot.o
obj-y += setup.o
obj-$(CONFIG_SMP) += smp.o wait.o
ifeq ($(CONFIG_SMP),y)
obj-$(CONFIG_BINFMT_WASM) += progs.o
endif
obj-y += signal.o
obj-y += sync.o
obj-y += sys.o
obj-y += syscall_table.o
obj-y += time.o
obj-y += traps.o
obj-y += wasi.o

# The kwemu guest CPU: linked from the unkernel Zig build when KWEMU= is
# given (path to libkwemu.a or kwemu.o), otherwise a stub that cannot run
# user code.
ifeq ($(KWEMU),)
obj-y += kwemu_stub.o
endif
