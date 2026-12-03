// SPDX-License-Identifier: GPL-2.0+
/*
 * ESP32-P4 SPI NOR read path for the SPL.
 *
 * Mirrors the ESP32-S31 port: bring the caches up, program the flash MMU for
 * 64 KiB pages, map the first pages of flash into the XIP window at
 * 0x40000000 and read the image with ordinary loads.
 */

#include <linux/kernel.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include "mspi-mmu.h"

#define P4_MSPI0_BASE		0x5008c000ul

#define MMU_ITEM_CONTENT	(P4_MSPI0_BASE + 0x37c)
#define MMU_ITEM_INDEX		(P4_MSPI0_BASE + 0x380)
#define MMU_POWER_CTRL		(P4_MSPI0_BASE + 0x384)

#define MMU_PAGE_SIZE_MASK	(3u << 2)
/* The reference boot leaves 0x04 here (bit 2), not 0x10 (bit 4). */
#define MMU_PAGE_SIZE_64K	BIT(2)

#define P4_MMU_PAGE_SIZE	0x10000u
#define P4_MMU_ENTRY_COUNT	1024u
#define P4_MMU_FLASH_VALID	BIT(12)

/* Mask ROM helpers (P4 addresses). */
#define ROM_CACHE_INIT		0x4fc003dcu
#define ROM_CACHE_INVALIDATE_ALL	0x4fc00404u
/*
 * Mask-ROM Cache_Set_L2_Cache_Mode(size_idx, ways, line_idx).
 * TRM ch.9 / ESP-IDF cache_reg.h + rom/cache.h: 256 KiB L2 leaves
 * 0x4ff40000..0x4ff80000 as non-cache HP SRAM on both rev1.3 and rev3.x.
 */
#define ROM_CACHE_SET_L2_MODE		0x4fc003d4u
#define P4_L2_SIZE_256K			10u
#define P4_L2_WAYS			8u
#define P4_L2_LINE_128B			4u
#define P4_CACHE_MAP_L2			BIT(5)

typedef void (*rom_void_fn)(void);
typedef void (*rom_flags_fn)(u32 flags);

static void mmu_write_entry(u32 entry, u32 content)
{
	esp_mspi_mmu_write((void *)MMU_ITEM_INDEX, (void *)MMU_ITEM_CONTENT,
			   entry, content);
}

void p4_spl_cache_init(void)
{
	u32 i;

	/*
	 * Cache geometry and flash table come from the mask ROM API;
	 * use this before any cached PSRAM access.
	 */
	((rom_void_fn)ROM_CACHE_INIT)();
	/* The stack is live. Do not globally invalidate the shared L1 D-cache. */
	clrsetbits_le32((void *)MMU_POWER_CTRL, MMU_PAGE_SIZE_MASK,
			MMU_PAGE_SIZE_64K);
	((void (*)(u32, u32, u32))ROM_CACHE_SET_L2_MODE)(P4_L2_SIZE_256K,
				P4_L2_WAYS, P4_L2_LINE_128B);
	((rom_flags_fn)ROM_CACHE_INVALIDATE_ALL)(P4_CACHE_MAP_L2);
	for (i = 0; i < P4_MMU_ENTRY_COUNT; i++)
		mmu_write_entry(i, 0);
}

int p4_spl_flash_init(u32 size)
{
	u32 pages = DIV_ROUND_UP(size, P4_MMU_PAGE_SIZE);
	u32 i;

	if (pages > P4_MMU_ENTRY_COUNT)
		return -1;
	for (i = 0; i < pages; i++)
		mmu_write_entry(i, i | P4_MMU_FLASH_VALID);
	return 0;
}
