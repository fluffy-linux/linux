/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * CRC32 (little endian) and CRC32C eight bytes at a time ("slicing by
 * 8"): wasm has no carry-less multiply or CRC instruction, and the base
 * loop's one table lookup per byte, with each step waiting on the last,
 * runs at about 400 MB/s in V8 against 1.8 GB/s for this. ext4's
 * metadata checksums and jbd2's block tags spend most of their time here.
 * The tables (8 KiB per polynomial) are built by an early initcall, which
 * runs before smp_init() and so before any other CPU starts: the flag
 * needs no barrier. Until then, and for crc32_be(), the base loop.
 */

#include <linux/init.h>
#include <linux/unaligned.h>

static u32 crc32_le_s8[8][256] __ro_after_init;
static u32 crc32c_s8[8][256] __ro_after_init;
static bool crc32_s8_ready __ro_after_init;

#define crc32_be_arch crc32_be_base /* not implemented on this arch */

static void __init crc32_s8_fill(u32 (*t)[256], const u32 *base)
{
	int i, j;

	for (i = 0; i < 256; i++)
		t[0][i] = base[i];
	for (j = 1; j < 8; j++)
		for (i = 0; i < 256; i++)
			t[j][i] = (t[j - 1][i] >> 8) ^ base[t[j - 1][i] & 255];
}

static inline u32 crc32_s8(u32 (*t)[256], u32 crc, const u8 *p, size_t len)
{
	while (len >= 8) {
		u32 a = get_unaligned_le32(p) ^ crc;
		u32 b = get_unaligned_le32(p + 4);

		crc = t[7][a & 255] ^ t[6][(a >> 8) & 255] ^
		      t[5][(a >> 16) & 255] ^ t[4][a >> 24] ^
		      t[3][b & 255] ^ t[2][(b >> 8) & 255] ^
		      t[1][(b >> 16) & 255] ^ t[0][b >> 24];
		p += 8;
		len -= 8;
	}
	while (len--)
		crc = (crc >> 8) ^ t[0][(crc & 255) ^ *p++];
	return crc;
}

static inline u32 crc32_le_arch(u32 crc, const u8 *p, size_t len)
{
	if (len < 16 || !crc32_s8_ready)
		return crc32_le_base(crc, p, len);
	return crc32_s8(crc32_le_s8, crc, p, len);
}

static inline u32 crc32c_arch(u32 crc, const u8 *p, size_t len)
{
	if (len < 16 || !crc32_s8_ready)
		return crc32c_base(crc, p, len);
	return crc32_s8(crc32c_s8, crc, p, len);
}

static int __init crc32_s8_init(void)
{
	crc32_s8_fill(crc32_le_s8, crc32table_le);
	crc32_s8_fill(crc32c_s8, crc32ctable_le);
	crc32_s8_ready = true;
	return 0;
}
early_initcall(crc32_s8_init);

static inline u32 crc32_optimizations_arch(void)
{
	return CRC32_LE_OPTIMIZATION | CRC32C_OPTIMIZATION;
}
