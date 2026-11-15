/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/delay.h>
#include <linux/export.h>
#include <asm/wasm.h>

void calibrate_delay(void)
{
	/* Wasm convention: lpj = nanoseconds per jiffy */
	loops_per_jiffy = 1000000000 / HZ;
}

void __delay(unsigned long ns)
{
	unsigned long long end = wasm_cpu_clock_get_monotonic() + ns;

	while (wasm_cpu_clock_get_monotonic() < end)
		barrier();
}
EXPORT_SYMBOL(__delay);
