// SPDX-License-Identifier: GPL-2.0+
/*
 * ESP32-P4 SPI NOR read path for the SPL.
 *
 * Mirrors the ESP32-S31 port: bring the caches up, program the flash MMU for
 * 64 KiB pages, map the first pages of flash into the XIP window at
 * 0x40000000 and read the image with ordinary loads.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include "spl_hw.h"
#include <asm/arch-esp32p4/boot-layout.h>
#include "mspi-mmu.h"

#define P4_MSPI0_BASE		0x5008c000ul
#define P4_MSPI1_BASE		0x5008d000ul
#define P4_CLKRST_BASE		0x500e6000ul

#define MMU_ITEM_CONTENT	(P4_MSPI0_BASE + 0x37c)
#define MMU_ITEM_INDEX		(P4_MSPI0_BASE + 0x380)
#define MMU_POWER_CTRL		(P4_MSPI0_BASE + 0x384)

#define MMU_PAGE_SIZE_MASK	(3u << 2)
/* The reference boot leaves 0x04 here (bit 2), not 0x10 (bit 4). */
#define MMU_PAGE_SIZE_64K	BIT(2)

/* Cache clock force-on bits, as the S31 port uses. */
#define CACHE_CTRL0_REG		(P4_CLKRST_BASE + 0x38)
#define CACHE_CTRL0_FORCE_ON	((1u << 1) | (1u << 4) | (1u << 7) | (1u << 10))

#define P4_MMU_PAGE_SIZE	0x10000u
#define P4_FLASH_VADDR		0x40000000u
#define P4_MMU_ENTRY_COUNT	1024u
#define P4_MMU_FLASH_VALID	BIT(12)

/* PSRAM side of the MMU (MSPI2). */
#define P4_PSRAM_MSPI_BASE	0x5008e000ul
#define P4_MMU_S_ITEM_CONTENT	(P4_PSRAM_MSPI_BASE + 0x37c)
#define P4_MMU_S_ITEM_INDEX	(P4_PSRAM_MSPI_BASE + 0x380)
#define P4_MMU_S_POWER_CTRL	(P4_PSRAM_MSPI_BASE + 0x384)
#define P4_MMU_PSRAM_VALID	BIT(11)
#define P4_MMU_ACCESS_PSRAM	BIT(10)

/* Mask ROM helpers (P4 addresses). */
#define ROM_CACHE_INIT		0x4fc003dcu
#define ROM_CACHE_INVALIDATE_ALL	0x4fc00404u
#define ROM_CACHE_DIS_IC0		0x4fc004d0u
#define ROM_CACHE_DIS_IC1		0x4fc004e0u
#define ROM_CACHE_DIS_DC		0x4fc004f0u
#define ROM_CACHE_EN_IC0		0x4fc004d4u
#define ROM_CACHE_EN_IC1		0x4fc004e4u
#define ROM_CACHE_EN_DC			0x4fc004f4u
#define ROM_CACHE_EN_L2			0x4fc00504u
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

/*
 * SPI_MEM_C_* in the ESP32-P4 hw_ver1 and hw_ver3 register maps. The
 * SPI1 command engine shares the flash pins with the cache engine.
 */
#define MSPI_CMD                0x00
#define MSPI_CTRL               0x08
#define MSPI_USER               0x18
#define MSPI_USER1              0x1c
#define MSPI_USER2              0x20
#define MSPI_MOSI_DLEN          0x24
#define MSPI_MISO_DLEN          0x28
#define MSPI_W0                 0x58
#define MSPI_CMD_USR            BIT(18)
#define MSPI_CTRL_WP_HIGH       BIT(21)
#define MSPI_USER_MISO          BIT(28)
#define MSPI_USER_DUMMY         BIT(29)
#define MSPI_USER_COMMAND       BIT(31)
#define MSPI_USER1_DUMMY_MASK   GENMASK(5, 0)
#define MSPI_USER2_CMD_LEN(n)   (((n) - 1) << 28)
#define NOR_RDID                0x9f

/*
 * ESP-IDF P4 rom.ld and rom.eco5.ld, esp_rom_spiflash_legacy_data_t:
 * the ROM stores an SRAM pointer to a 24-byte flash descriptor followed
 * by dummy_len_plus[]. Use element 1 for the SPI1 receive timing.
 */
#define ROM_FLASH_DATA_PTR_V1   0x4ff3ffe8ul
#define ROM_FLASH_DATA_PTR_V3   0x4ffbffe8ul
#define ROM_FLASH_SPI1_DUMMY    25u
#define ROM_FLASH_DATA_SRAM     0x4ff00000ul
#define ROM_FLASH_DATA_END      0x4ffc0000ul

static bool mspi1_wait_user(void *spi)
{
	unsigned int i;

	for (i = 0; i < 100000; i++)
		if (!(readl(spi + MSPI_CMD) & MSPI_CMD_USR))
			return true;

	return false;
}

/*
 * Issue standard 1-1-1 RDID at the ROM's flash timing, before touching
 * the PSRAM clocks or installing any SPL XIP mappings. As in ESP-IDF's
 * bootloader_flash_execute_command_common(), discard the inherited SPI1
 * read mode, drive WP high and apply the ROM's receive compensation.
 */
u32 p4_spl_flash_jedec_id(void)
{
	void *spi = (void *)P4_MSPI1_BASE;
	ulong ptr_reg = p4_spl_chip_rev() >= 300u ? ROM_FLASH_DATA_PTR_V3 :
						   ROM_FLASH_DATA_PTR_V1;
	u32 legacy = readl((void *)ptr_reg);
	u32 ctrl, user, user1, user2, mosi, miso, fifo, flags, raw;
	u8 dummy;

	if (!IS_ALIGNED(legacy, sizeof(u32)) ||
	    legacy < ROM_FLASH_DATA_SRAM ||
	    legacy >= ROM_FLASH_DATA_END - ROM_FLASH_SPI1_DUMMY)
		return 0;

	dummy = readb((void *)(ulong)(legacy + ROM_FLASH_SPI1_DUMMY));
	if (dummy > MSPI_USER1_DUMMY_MASK + 1 || !mspi1_wait_user(spi))
		return 0;

	ctrl = readl(spi + MSPI_CTRL);
	user = readl(spi + MSPI_USER);
	user1 = readl(spi + MSPI_USER1);
	user2 = readl(spi + MSPI_USER2);
	mosi = readl(spi + MSPI_MOSI_DLEN);
	miso = readl(spi + MSPI_MISO_DLEN);
	fifo = readl(spi + MSPI_W0);

	writel(MSPI_CTRL_WP_HIGH, spi + MSPI_CTRL);
	flags = MSPI_USER_COMMAND | MSPI_USER_MISO;
	if (dummy) {
		flags |= MSPI_USER_DUMMY;
		writel((user1 & ~MSPI_USER1_DUMMY_MASK) | (dummy - 1),
		       spi + MSPI_USER1);
	}
	writel(flags, spi + MSPI_USER); /* no address or MOSI phase */
	writel(MSPI_USER2_CMD_LEN(8) | NOR_RDID, spi + MSPI_USER2);
	writel(0, spi + MSPI_MOSI_DLEN);
	writel(23, spi + MSPI_MISO_DLEN);
	writel(0, spi + MSPI_W0);
	writel(MSPI_CMD_USR, spi + MSPI_CMD);
	/* A stuck engine cannot be restored safely. SPL stops on failure. */
	if (!mspi1_wait_user(spi))
		return 0;

	raw = readl(spi + MSPI_W0);
	writel(fifo, spi + MSPI_W0);
	writel(miso, spi + MSPI_MISO_DLEN);
	writel(mosi, spi + MSPI_MOSI_DLEN);
	writel(user2, spi + MSPI_USER2);
	writel(user1, spi + MSPI_USER1);
	writel(user, spi + MSPI_USER);
	writel(ctrl, spi + MSPI_CTRL);

	return ((raw & 0xff) << 16) | (raw & 0xff00) |
	       ((raw >> 16) & 0xff);
}
