/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _ASM_WASM_IO_H
#define _ASM_WASM_IO_H

/* asm-generic/io.h defines this as NULL which leads to compiler warnings. */
#define PCI_IOBASE ((void __iomem *)sizeof(long))

/* No MMIO devices; "I/O memory" is just memory. */
static inline void __iomem *ioremap(phys_addr_t addr, size_t size)
{
	return (void __iomem *)(unsigned long)addr;
}
#define ioremap ioremap

static inline void iounmap(volatile void __iomem *addr)
{
}
#define iounmap iounmap

#include <asm-generic/io.h>

#endif /* _ASM_WASM_IO_H */
