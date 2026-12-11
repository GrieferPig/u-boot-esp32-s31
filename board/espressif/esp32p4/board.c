// SPDX-License-Identifier: GPL-2.0+
/*
 * ESP32-P4 board support (M-mode, no OpenSBI).
 *
 * Two phases share this file:
 *  - SPL: runs from internal SRAM, brings PSRAM up and loads U-Boot proper.
 *  - U-Boot proper: runs from internal SRAM and boots the kernel
 *    directly from mapped SPI NOR.
 */

#include <asm/io.h>
#include <asm/sections.h>
#include <init.h>
#include <errno.h>
#include <spl.h>
#include <stdio.h>
#include <watchdog.h>
#include <linux/libfdt.h>
#include <linux/sizes.h>
#include <asm/global_data.h>
#include <asm/arch-esp32p4/boot-layout.h>
#include <asm/arch-esp32p4/rom.h>
#include "psram-handoff.h"
#include "spl_hw.h"

DECLARE_GLOBAL_DATA_PTR;

#define P4_SRAM_TOP		P4_LOW_SRAM_TOP
#define P4_SRAM_MID_BASE	P4_PROPER_BASE
#define P4_SRAM_MID_TOP	P4_LOW_SRAM_TOP

#if defined(CONFIG_SPL_BUILD)
#define P4DBG(s)	p4_spl_early_puts(s)
#else
#define P4DBG(s)	do { } while (0)
#endif

int dram_init(void)
{
	if (!IS_ENABLED(CONFIG_SPL_BUILD)) {
		gd->ram_base = P4_SRAM_MID_BASE;
		gd->ram_size = P4_SRAM_MID_TOP - P4_SRAM_MID_BASE;
	} else {
		gd->ram_base = P4_EXT_RAM_BASE;
		gd->ram_size = SZ_32M;
	}
	return 0;
}

int dram_init_banksize(void)
{
	gd->bd->bi_dram[0].start = gd->ram_base;
	gd->bd->bi_dram[0].size = gd->ram_size;

#if !defined(CONFIG_SPL_BUILD)
	/*
	 * U-Boot itself lives in SRAM, but the kernel's memory - and therefore
	 * the only place a bootm FDT relocation or kernel payload can be placed -
	 * is PSRAM. Report that as a second bank so boot_relocate_fdt() has real
	 * memory to target.
	 */
	gd->bd->bi_dram[1].start = P4_EXT_RAM_BASE;
	gd->bd->bi_dram[1].size = p4_ext_size();
	if (!gd->bd->bi_dram[1].size)
		return -EINVAL;
#endif
	return 0;
}

#if !defined(CONFIG_SPL_BUILD)
void flush_dcache_all(void)
{
	p4_rom_cache_writeback_all(P4_CACHE_L1_DATA);
	p4_rom_cache_writeback_all(P4_CACHE_L2);
}

void *board_fdt_blob_setup(int *err)
{
	void *fdt = (void *)(uintptr_t)gd->arch.firmware_fdt_addr;

	*err = 0;

	/*
	 * The SPL may hand over without a device tree (a1 = 0); in that case use
	 * the DT appended to this binary (CONFIG_OF_SEPARATE).
	 */
	if (!fdt || fdt_check_header(fdt) != 0)
		return (void *)_end;

	return fdt;
}
#endif

/*
 * Keep SPL allocations in internal SRAM. Proper's runtime stack and
 * control FDT use PSRAM below the separate Linux DTB reservation.
 */
phys_addr_t board_get_usable_ram_top(phys_size_t total_size)
{
	P4DBG("P4SPL:ram-top\n");

	if (spl_phase() == PHASE_SPL)
		return P4_SRAM_TOP;

	return P4_RUNTIME_TOP;
}

void p4_systimer_enable(void);

void p4_watchdogs_off(void)
{
#if defined(CONFIG_SPL_BUILD)
	p4_spl_wdt_feed();
#endif
	/* SPL leaves the super watchdog on auto-feed for U-Boot proper. */
}

int board_init(void)
{
	p4_watchdogs_off();
	p4_systimer_enable();
	P4DBG("P4SPL:board-init\n");
	return 0;
}

#if !defined(CONFIG_SPL_BUILD)
void hw_watchdog_reset(void)
{
	void *wdt = (void *)(uintptr_t)P4_LP_WDT_BASE;

	writel(P4_WDT_WKEY, wdt + P4_RWDT_LOCK_OFF);
	writel(1, wdt + P4_RWDT_FEED_OFF);
	writel(0, wdt + P4_RWDT_LOCK_OFF);

	/* TIMG WDT feed register accepts any value. */
	writel(1, (void *)(uintptr_t)(P4_TIMG0_BASE + P4_TIMG_WDT_FEED_OFF));
	writel(1, (void *)(uintptr_t)(P4_TIMG1_BASE + P4_TIMG_WDT_FEED_OFF));
}

void hw_watchdog_init(void)
{
	p4_watchdogs_off();
}
#endif

int board_late_init(void)
{
	u32 rev = p4_ext_chip_rev();

	puts("P4_UBOOT: native M-mode bootloader active\n");
	printf("P4_UBOOT: PSRAM %u MiB, chip rev v%u.%u from SPL\n",
	       p4_ext_size() >> 20, rev / 100, rev % 100);
	return 0;
}
