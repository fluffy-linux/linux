/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/random.h>
#include <linux/string.h>
#include <asm/random.h>
#include <asm/wasi.h>

/* In the kernel image: below 4 GiB, as WASI needs (asm/wasi.h). */
static u8 rng_seed[32] __initdata;

void __init setup_boot_rng(void)
{
	int err = wasi_random_get(wasi_ptr(rng_seed), sizeof(rng_seed));

	if (WARN_ON(err))
		return;
	add_bootloader_randomness(rng_seed, sizeof(rng_seed));
	memzero_explicit(rng_seed, sizeof(rng_seed));
}
