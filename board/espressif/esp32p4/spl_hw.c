// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Minimal early policy for the ESP32-P4 (rev1.3 and rev3.x) mask-ROM boot contract.
 * Register fields: ESP32-P4 rev1.3 TRM, eFuse, LP_WDT and TIMG chapters.
 */
#include <asm/io.h>
#include <asm/global_data.h>
#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/types.h>
#include "spl_hw.h"
#include <asm/arch-esp32p4/boot-layout.h>
#include <asm/arch-esp32p4/rom.h>

/* start.S puts the early malloc/GD below the fixed stack reservation. */
static_assert(CONFIG_SPL_TEXT_BASE == P4_SPL_BASE, "P4 SPL link/ROM mismatch");
static_assert(P4_SPL_BASE + CONFIG_SPL_MAX_SIZE <= CONFIG_SPL_BSS_START_ADDR,
	      "P4 SPL image would overlap BSS");
static_assert(CONFIG_SPL_BSS_START_ADDR + CONFIG_SPL_BSS_MAX_SIZE <=
	      CONFIG_CUSTOM_SYS_INIT_SP_ADDR - (1u << CONFIG_STACK_SIZE_SHIFT) -
	      CONFIG_SPL_SYS_MALLOC_F_LEN - sizeof(gd_t) - 16,
	      "P4 SPL BSS would overwrite early malloc/GD");
static_assert(CONFIG_CUSTOM_SYS_INIT_SP_ADDR < P4_LOW_SRAM_TOP,
	      "P4 SPL stack would enter reserved ROM/AP SRAM");

#define REG(a) ((void *)(uintptr_t)(a))
#define EFUSE_BASE	P4_EFUSE_BASE
#define LP_WDT		P4_LP_WDT_BASE
#define TIMG0		P4_TIMG0_BASE
#define WDT_KEY		P4_WDT_WKEY
#define RWDT_CFG	P4_RWDT_CFG_OFF
#define RWDT_STAGE0	P4_RWDT_STAGE0_OFF
#define RWDT_FEED	P4_RWDT_FEED_OFF
#define RWDT_LOCK	P4_RWDT_LOCK_OFF
#define SWD_CFG		P4_SWD_CFG_OFF
#define SWD_LOCK	P4_SWD_LOCK_OFF
#define RWDT_EN		BIT(31)
#define RWDT_STAGE_MASK (7u << 28)
#define RWDT_CHIP_RESET (4u << 28)
#define RWDT_FLASHBOOT	BIT(12)
#define SWD_OFF		BIT(30)
#define SWD_AUTO_FEED	BIT(18)

void p4_spl_wdt_feed(void)
{
	writel(WDT_KEY, REG(LP_WDT + RWDT_LOCK));
	writel(BIT(31), REG(LP_WDT + RWDT_FEED));
	writel(0, REG(LP_WDT + RWDT_LOCK));
}

void p4_spl_wdt_finish(void)
{
	writel(WDT_KEY, REG(LP_WDT + RWDT_LOCK));
	clrbits_le32(REG(LP_WDT + RWDT_CFG), RWDT_EN);
	writel(0, REG(LP_WDT + RWDT_LOCK));
}

static void wdt_start(void)
{
	/*
	 * Keep an active reset watchdog while taking ownership from ROM.
	 * 612,000 slow-clock ticks preserve the rev1.3 reference window.
	 */
	writel(WDT_KEY, REG(LP_WDT + RWDT_LOCK));
	writel(612000, REG(LP_WDT + RWDT_STAGE0));
	clrsetbits_le32(REG(LP_WDT + RWDT_CFG), RWDT_STAGE_MASK | RWDT_FLASHBOOT,
			RWDT_EN | RWDT_CHIP_RESET);
	writel(BIT(31), REG(LP_WDT + RWDT_FEED));
	writel(0, REG(LP_WDT + RWDT_LOCK));

	writel(WDT_KEY, REG(TIMG0 + 0x64));
	clrbits_le32(REG(TIMG0 + 0x48), BIT(14));
	setbits_le32(REG(TIMG0 + 0x48), BIT(22));
	writel(0, REG(TIMG0 + 0x64));

	/* Retain the independent super watchdog, with the ROM's auto-feed. */
	writel(WDT_KEY, REG(LP_WDT + SWD_LOCK));
	clrsetbits_le32(REG(LP_WDT + SWD_CFG), SWD_OFF, SWD_AUTO_FEED | BIT(19));
	writel(0, REG(LP_WDT + SWD_LOCK));
}

/*
 * Preserve any ROM-owned PMP entry. Do not make the old SPL's four
 * project-owned mappings immutable: Linux runs in trusted M-mode, and
 * needs those entries for U-mode address-space switches. PMP defaults to
 * deny for unmatched U-mode accesses; keep the independent PMA as before.
 *
 * ESP32-P4 TRM, Physical Memory Protection: L locks both pmpXcfg and the
 * corresponding pmpaddr until reset. The addresses below describe NAPOT
 * entries, not TOR bounds. Unexpected firmware permissions fail closed.
 */
static int protect_regions(u32 chip_rev)
{
	u32 p0, p1, p2, p3, boot0 = 0, boot3 = 0;
	u32 a0, a1, a2, a15;
	const u32 rom_allow0 = 0x009d9b9b, want1 = 0x001d000f;
	const u32 want2 = 0x1f000000, rom_allow3 = 0x9b000000;
	/*
	 * With a 256 KiB L2 cache, non-cache HP SRAM (covering both our
	 * 0x4ff40000..0x4ff80000 bootloader and the revision's ROM data) is
	 * 0x4ff00000..0x4ff80000 on rev1.3 and 0x4ff40000..0x4ffc0000 on rev3.x.
	 */
	const u32 sram_lo = chip_rev >= 300u ? 0x4ff40000u : 0x4ff00000u;
	const u32 sram_hi = chip_rev >= 300u ? 0x4ffc0000u : 0x4ff80000u;

	asm volatile("csrr %0, pmpcfg0; csrr %1, pmpcfg1; "
		     "csrr %2, pmpcfg2; csrr %3, pmpcfg3"
		     : "=r"(p0), "=r"(p1), "=r"(p2), "=r"(p3));
	/*
	 * ROM may leave these entries configured but never an unrelated PMP
	 * owner. Unexpected permission words must not be silently erased.
	 */
	if ((p0 & ~rom_allow0) || (p1 & ~want1) ||
	    (p2 & ~want2) || (p3 & ~rom_allow3))
		return -1;

	asm volatile("csrr %0, pmpaddr0; csrr %1, pmpaddr1; "
		     "csrr %2, pmpaddr2; csrr %3, pmpaddr15"
		     : "=r"(a0), "=r"(a1), "=r"(a2), "=r"(a15));
	if (p0 & BIT(7)) {
		if (a0 != 0x09ffffffu || (p0 & 0xffu) != (rom_allow0 & 0xffu))
			return -1;
		boot0 |= p0 & 0xffu;
	}
	if (p0 & BIT(15)) {
		if (a1 != 0x0ffc3fffu || (p0 & 0xff00u) != (rom_allow0 & 0xff00u))
			return -1;
		boot0 |= p0 & 0xff00u;
	}
	if (p0 & BIT(23)) {
		if (a2 != 0x13f03fffu || (p0 & 0xff0000u) != (rom_allow0 & 0xff0000u))
			return -1;
		boot0 |= p0 & 0xff0000u;
	}
	if (p3 & BIT(31)) {
		if (a15 != 0x1401ffffu || p3 != rom_allow3)
			return -1;
		boot3 = p3;
	}

#define PMP_ADDR(csr, addr) asm volatile("csrw " #csr ", %0" :: "r"(addr))
	PMP_ADDR(pmpaddr3, sram_lo >> 2); /* lower limit of non-cache SRAM */
	PMP_ADDR(pmpaddr4, sram_hi >> 2); /* TOR RWX non-cache HP SRAM */
	PMP_ADDR(pmpaddr6, 0x107fffffu); /* RX flash mapping */
	PMP_ADDR(pmpaddr11, 0x14042fffu); /* RWX LP SRAM */
#undef PMP_ADDR
	asm volatile("csrw pmpcfg0, %0; csrw pmpcfg1, %1; "
		     "csrw pmpcfg2, %2; csrw pmpcfg3, %3; fence"
		     :: "r"(boot0), "r"(want1), "r"(want2), "r"(boot3)
		     : "memory");
	asm volatile("csrr %0, pmpcfg0; csrr %1, pmpcfg1; "
		     "csrr %2, pmpcfg2; csrr %3, pmpcfg3"
		     : "=r"(p0), "=r"(p1), "=r"(p2), "=r"(p3));
	return p0 != boot0 || p1 != want1 || p2 != want2 || p3 != boot3;
}

/*
 * PMA excludes the SoC address gaps while leaving the contiguous flash,
 * PSRAM, ROM and HP SRAM windows cacheable, and keeps slots 2 and 8
 * unlocked OFF (pma_cfgn.LOCK=0, ATTRIBUTE[27]=1, TYPE=0) so Linux can
 * use them for PMAC gap / RO offload on 16-PMP parts without any nearby
 * TOR dependency.
 *
 * TRM ch.2 High-Performance CPU §2.10.2.5 — pma_cfgn (A[31:30], LOCK[29],
 * ATTRIBUTE[27:24], R[4]/W[3]/X[2], TYPE[0]) / pma_addrn. Apply on the boot
 * hart only; CPU1 retains mask-ROM PMA attributes with slots 0..14 OFF.
 */
static void memory_attributes(void)
{
	const u32 guard = BIT(29) | BIT(0);
	const u32 off = guard;
	const u32 tor = 0x40000000u | guard;
	const u32 napot = 0xc0000000u | guard;
	const u32 rwx = BIT(4) | BIT(3) | BIT(2);

#define PMA(cfgreg, areg, address, cfg) \
	asm volatile("csrw " #areg ", %0; csrw " #cfgreg ", %1" \
		     :: "r"(address), "r"(cfg) : "memory")
	PMA(0xbc0, 0xbd0, 0x03ffffffu, napot);	/* address prefix gap */
	PMA(0xbc1, 0xbd1, 0x0c01ffffu, napot);	/* 0x30000000..0x30100000 gap */
	PMA(0xbc2, 0xbd2, 0x00000000u, BIT(27)); /* spare unlocked OFF slot 2 */
	PMA(0xbc3, 0xbd3, 0x0c040800u, off);
	PMA(0xbc4, 0xbd4, 0x0ffc0000u, tor);
	PMA(0xbc5, 0xbd5, 0x0ffc8000u, off);
	PMA(0xbc6, 0xbd6, 0x10000000u, tor);	/* SPI flash lower bound */
	PMA(0xbc7, 0xbd7, 0x117fffffu, napot);
	PMA(0xbc8, 0xbd8, 0x00000000u, BIT(27)); /* spare unlocked OFF slot 8 */
	PMA(0xbc9, 0xbd9, 0x13f03fffu, napot | rwx); /* ROM: 0x4fc00000..0x4fc20000 */
	PMA(0xbca, 0xbda, 0x13fc0000u, off);	/* SRAM lower bound */
	PMA(0xbcb, 0xbdb, 0x13ff0000u, tor | rwx); /* SRAM: 0x4ff00000..0x4ffc0000 */
	PMA(0xbcc, 0xbdc, 0x137fffffu, napot);	/* guard: 0x4c000000..0x50000000 */
	PMA(0xbcd, 0xbdd, 0x11ffffffu, napot | rwx);
	PMA(0xbce, 0xbde, 0x23ff0000u, off);	/* end of uncached SRAM */
	PMA(0xbcf, 0xbdf, 0x3fffffffu, tor);
#undef PMA
	asm volatile("fence rw,rw; fence.i" ::: "memory");
}

/*
 * TRM ch.4 eFuse Controller — EFUSE_RD_MAC_SYS_2_REG (EFUSE_BASE + 0x4c):
 * wafer_version_major = {bit 23, bits [5:4]}, wafer_version_minor = bits [3:0].
 */
u32 p4_spl_chip_rev(void)
{
	u32 rev = readl(REG(EFUSE_BASE + 0x4c));
	u32 major = (((rev >> 23) & 1u) << 2) | ((rev >> 4) & 3u);
	u32 minor = rev & 0xfu;

	return major * 100u + minor;
}

int p4_spl_hw_init(void)
{
	u32 chip_rev = p4_spl_chip_rev();
	u32 crypt = (readl(REG(EFUSE_BASE + 0x34)) >> 18) & 7;

	/*
	 * An unsigned development FIT must not replace a protected boot flow.
	 * The ROM already loaded the SPL; these are read-only checks.
	 */
	if ((readl(REG(EFUSE_BASE + 0x38)) & BIT(20)) ||
	    ((crypt ^ (crypt >> 1) ^ (crypt >> 2)) & 1))
		return -1;
	if (chip_rev != 103u && (chip_rev < 300u || chip_rev >= 400u))
		return -2;
	wdt_start();
	/* Route mode-1 brownout to the hardware reset, not a soft handler. */
	clrbits_le32(REG(0x5011301cu), BIT(1));
	setbits_le32(REG(0x50113004u), BIT(31));
	if (protect_regions(chip_rev))
		return -3;
	memory_attributes();
	return 0;
}
