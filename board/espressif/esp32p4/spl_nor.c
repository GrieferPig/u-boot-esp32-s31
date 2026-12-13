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
#include "cache-range.h"
#include "spl_hw.h"

#define P4_MSPI0_BASE		0x5008c000ul
#define P4_MSPI1_BASE		0x5008d000ul
#define P4_PERI_CLK_CTRL00	0x500e6030ul

#define MMU_ITEM_CONTENT	(P4_MSPI0_BASE + 0x37c)
#define MMU_ITEM_INDEX		(P4_MSPI0_BASE + 0x380)
#define MMU_POWER_CTRL		(P4_MSPI0_BASE + 0x384)

/*
 * TRM MSPI / ESP-IDF components/soc/esp32p4/register/hw_ver3/soc/spi_mem_c_reg.h
 * & components/esp_hal_mspi/esp32p4/include/hal/mspi_ll.h.
 */
#define SPI_CMD_OFF		0x00u
#define SPI_ADDR_OFF		0x04u
#define SPI_CTRL_OFF		0x08u
#define SPI_CLOCK_OFF		0x14u
#define SPI_USER_OFF		0x18u
#define SPI_USER1_OFF		0x1cu
#define SPI_USER2_OFF		0x20u
#define SPI_MOSI_DLEN_OFF	0x24u
#define SPI_MISO_DLEN_OFF	0x28u
#define SPI_MISC_OFF		0x34u
#define SPI_CACHE_FCTRL_OFF	0x3cu
#define SPI_W0_OFF		0x58u
#define SPI_TIMING_CALI_OFF	0x180u
#define SPI_DIN_MODE_OFF	0x184u
#define SPI_DIN_NUM_OFF		0x188u

#define SPI_CMD_USR		BIT(18)
#define SPI_CTRL_FDUMMY_RIN	BIT(2)
#define SPI_CTRL_FCMD_QUAD	BIT(8)
#define SPI_CTRL_FASTRD_MODE	BIT(13)
#define SPI_CTRL_FREAD_DUAL	BIT(14)
#define SPI_CTRL_Q_POL		BIT(18)
#define SPI_CTRL_D_POL		BIT(19)
#define SPI_CTRL_FREAD_QUAD	BIT(20)
#define SPI_CTRL_WP_REG		BIT(21)
#define SPI_CTRL_FREAD_DIO	BIT(23)
#define SPI_CTRL_FREAD_QIO	BIT(24)
#define SPI_CTRL_DATA_IE_ON	BIT(31)
#define SPI_CLK_EQU_SYSCLK	BIT(31)

#define SPI_USER_MOSI		BIT(27)
#define SPI_USER_MISO		BIT(28)
#define SPI_USER_DUMMY		BIT(29)
#define SPI_USER_ADDR		BIT(30)
#define SPI_USER_CMD		BIT(31)

#define SPI_FCTRL_AXI_EN	BIT(0)
#define SPI_FCTRL_ADDR_4B	BIT(1)
#define SPI_FCTRL_USR_CMD	BIT(2)
#define SPI_FCTRL_FDIN_DUAL	BIT(3)
#define SPI_FCTRL_FDOUT_DUAL	BIT(4)
#define SPI_FCTRL_FADDR_DUAL	BIT(5)
#define SPI_FCTRL_FDIN_QUAD	BIT(6)
#define SPI_FCTRL_FDOUT_QUAD	BIT(7)
#define SPI_FCTRL_FADDR_QUAD	BIT(8)

#define SPI_CALI_CLK_ENA	BIT(0)
#define SPI_CALI_EN		BIT(1)
#define SPI_CALI_DUMMY_S	2u
#define SPI_CALI_DUMMY_M	(7u << SPI_CALI_DUMMY_S)
#define SPI_CALI_UPDATE		BIT(6)

/* TRM ch.12 Register 12.13 HP_SYS_CLKRST_PERI_CLK_CTRL00_REG[11:0] */
#define P4_FLASH_CLK_MASK	0x00000fffu
#define P4_FLASH_CLK_120M	((3u << 4) | BIT(3) | BIT(2) | 1u)
#define P4_FLASH_CLK_80M	((5u << 4) | BIT(3) | BIT(2) | 1u)

#define P4_FLASH_XIP_BASE	0x40000000ul
#define P4_CALI_WORDS		32u /* 128 bytes = MSPI_TIMING_TEST_DATA_LEN */
#define P4_CALI_ADDR0		(P4_FLASH_XIP_BASE + 0x2000ul)
#define P4_CALI_ADDR1		(P4_FLASH_XIP_BASE + 0x2800ul)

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

/*
 * ESP-IDF components/esp_hw_support/mspi_timing_tuning/port/esp32p4/
 * mspi_timing_tuning_configs.h:
 * MSPI_TIMING_FLASH_CONFIG_TABLE_CORE_CLK_120M_MODULE_CLK_120M_STR_MODE.
 */
struct p4_mspi_timing_param {
	u8 din_mode;
	u8 din_num;
	u8 extra_dummy;
};

static const struct p4_mspi_timing_param p4_flash_120m_table[] = {
	{ 2, 0, 1 }, { 0, 0, 0 }, { 2, 2, 2 }, { 2, 1, 2 },
	{ 2, 0, 2 }, { 0, 0, 1 }, { 2, 2, 3 }, { 2, 1, 3 },
	{ 2, 0, 3 }, { 0, 0, 2 }, { 2, 2, 4 }, { 2, 1, 4 },
};

static void p4_flash_inv_range(u32 start, u32 bytes)
{
	u32 end = ALIGN(start + bytes, P4_L2_LINE_BYTES);
	u32 maps[2] = { P4_SYNC_L1D, P4_SYNC_L2 };
	u32 m, i;

	start = ALIGN_DOWN(start, P4_L2_LINE_BYTES);
	asm volatile("fence iorw,iorw" ::: "memory");
	for (m = 0; m < 2; m++) {
		for (i = 0; i < 1000000u; i++)
			if (!(readl((void *)P4_SYNC_CTRL) & P4_SYNC_BUSY))
				break;
		writel(start, (void *)P4_SYNC_VADDR);
		writel(end - start, (void *)P4_SYNC_BYTES);
		writel(maps[m], (void *)P4_SYNC_MAP);
		writel(P4_SYNC_INVALIDATE, (void *)P4_SYNC_CTRL);
		for (i = 0; i < 1000000u; i++)
			if ((readl((void *)P4_SYNC_CTRL) &
			     (P4_SYNC_BUSY | P4_SYNC_DONE)) == P4_SYNC_DONE)
				break;
	}
	asm volatile("fence iorw,iorw" ::: "memory");
}

static void p4_spi1_wait(void)
{
	u32 guard = 1000000u;

	while (readl((void *)(P4_MSPI1_BASE + SPI_CMD_OFF)) && --guard)
		;
}

static void p4_spi1_cmd(u8 op, u32 user_flags, u32 mosi_bits, u32 miso_bits,
			u32 mosi_word)
{
	void *s1 = (void *)P4_MSPI1_BASE;

	p4_spi1_wait();
	writel(SPI_USER_CMD | user_flags, s1 + SPI_USER_OFF);
	writel(0, s1 + SPI_USER1_OFF);
	writel((7u << 28) | op, s1 + SPI_USER2_OFF);
	writel(0, s1 + SPI_ADDR_OFF);
	writel(mosi_bits ? (mosi_bits - 1u) : 0u, s1 + SPI_MOSI_DLEN_OFF);
	writel(miso_bits ? (miso_bits - 1u) : 0u, s1 + SPI_MISO_DLEN_OFF);
	if (mosi_bits)
		writel(mosi_word, s1 + SPI_W0_OFF);
	asm volatile("fence iorw,iorw" ::: "memory");
	writel(SPI_CMD_USR, s1 + SPI_CMD_OFF);
	p4_spi1_wait();
	asm volatile("fence iorw,iorw" ::: "memory");
}

/*
 * Broadcast din_mode / din_num across DIN0..DIN7 + DINS and latch with
 * SPI_MEM_C_TIMING_CALI_UPDATE (BIT(6)), matching ESP-IDF mspi_ll.h:
 * mspi_timing_ll_set_flash_din_mode / din_num / extra_dummy.
 */
static void p4_mspi_apply_timing(u8 din_mode, u8 din_num, u8 extra_dummy)
{
	void *s0 = (void *)P4_MSPI0_BASE;
	void *s1 = (void *)P4_MSPI1_BASE;
	u32 mode_reg = 0, num_reg = 0, cali0, cali1, i;

	for (i = 0; i < 9u; i++) {
		mode_reg |= ((u32)(din_mode & 0x7u)) << (i * 3u);
		num_reg |= ((u32)(din_num & 0x3u)) << (i * 2u);
	}
	writel(mode_reg, s0 + SPI_DIN_MODE_OFF);
	setbits_le32(s0 + SPI_TIMING_CALI_OFF, SPI_CALI_UPDATE);

	writel(num_reg, s0 + SPI_DIN_NUM_OFF);
	setbits_le32(s0 + SPI_TIMING_CALI_OFF, SPI_CALI_UPDATE);

	cali0 = readl(s0 + SPI_TIMING_CALI_OFF) &
		~(SPI_CALI_EN | SPI_CALI_DUMMY_M | SPI_CALI_UPDATE);
	cali0 |= SPI_CALI_CLK_ENA;
	if (extra_dummy)
		cali0 |= SPI_CALI_EN |
			 (((u32)extra_dummy << SPI_CALI_DUMMY_S) & SPI_CALI_DUMMY_M);
	writel(cali0 | SPI_CALI_UPDATE, s0 + SPI_TIMING_CALI_OFF);

	cali1 = readl(s1 + SPI_TIMING_CALI_OFF) &
		~(SPI_CALI_EN | SPI_CALI_DUMMY_M);
	if (extra_dummy)
		cali1 |= SPI_CALI_EN |
			 (((u32)extra_dummy << SPI_CALI_DUMMY_S) & SPI_CALI_DUMMY_M);
	writel(cali1, s1 + SPI_TIMING_CALI_OFF);
	setbits_le32(s0 + SPI_TIMING_CALI_OFF, SPI_CALI_UPDATE);
	asm volatile("fence iorw,iorw" ::: "memory");
}

static bool p4_flash_verify_pattern(const u32 *ref0, const u32 *ref1)
{
	const volatile u32 *p0 = (const volatile u32 *)P4_CALI_ADDR0;
	const volatile u32 *p1 = (const volatile u32 *)P4_CALI_ADDR1;
	u32 rep, i;

	for (rep = 0; rep < 4u; rep++) {
		p4_flash_inv_range(P4_CALI_ADDR0, P4_CALI_WORDS * 4u);
		for (i = 0; i < P4_CALI_WORDS; i++)
			if (p0[i] != ref0[i])
				return false;
		p4_flash_inv_range(P4_CALI_ADDR1, P4_CALI_WORDS * 4u);
		for (i = 0; i < P4_CALI_WORDS; i++)
			if (p1[i] != ref1[i])
				return false;
	}
	return true;
}

static bool p4_spl_flash_try_enter_qpi(void *s1, u32 s1_misc, u32 s1_fctrl)
{
	u32 jedec;

	/* Probe JEDEC ID in slow 1-1-1 mode via SPI1. */
	writel((s1_misc | BIT(1)) & ~(BIT(0) | BIT(10)), s1 + SPI_MISC_OFF);
	writel(SPI_CTRL_Q_POL | SPI_CTRL_D_POL | SPI_CTRL_WP_REG, s1 + SPI_CTRL_OFF);
	writel((7u << 16) | (3u << 8) | 7u, s1 + SPI_CLOCK_OFF);
	writel(s1_fctrl & ~(SPI_FCTRL_ADDR_4B | SPI_FCTRL_FDIN_QUAD |
			    SPI_FCTRL_FDOUT_QUAD | SPI_FCTRL_FADDR_QUAD),
	       s1 + SPI_CACHE_FCTRL_OFF);
	p4_spi1_cmd(0x9fu, SPI_USER_MISO, 0, 24u, 0);
	jedec = readl(s1 + SPI_W0_OFF) & 0x00ffffffu;

	/*
	 * Attempt QPI (4-4-4) entry via 38h when supported; verify by
	 * checking that 1-1-1 9Fh no longer returns jedec.
	 */
	p4_spi1_cmd(0x38u, 0, 0, 0, 0);
	p4_spi1_cmd(0x9fu, SPI_USER_MISO, 0, 24u, 0);
	if ((readl(s1 + SPI_W0_OFF) & 0x00ffffffu) == jedec)
		return false;

	/* Set 8 dummy clocks for up to 133 MHz via C0h (P[5:4]=10b -> 0x20). */
	writel(SPI_CTRL_FCMD_QUAD | SPI_CTRL_Q_POL | SPI_CTRL_D_POL |
	       SPI_CTRL_WP_REG, s1 + SPI_CTRL_OFF);
	writel((s1_fctrl & ~SPI_FCTRL_ADDR_4B) | SPI_FCTRL_FDOUT_QUAD,
	       s1 + SPI_CACHE_FCTRL_OFF);
	p4_spi1_cmd(0xc0u, SPI_USER_MOSI, 8u, 0, 0x20u);
	return true;
}

static void p4_spl_flash_enable_120m_qpi(void)
{
	void *s0 = (void *)P4_MSPI0_BASE;
	void *s1 = (void *)P4_MSPI1_BASE;
	u32 ref0[P4_CALI_WORDS], ref1[P4_CALI_WORDS];
	u32 s0_ctrl, s0_clk, s0_user, s0_user1, s0_user2, s0_fctrl;
	u32 s1_misc, s1_ctrl, s1_clk, s1_fctrl;
	u32 pass_mask = 0;
	u32 best_len = 0, best_end = 0, cur_len = 0, best_id;
	bool qpi_active = false;
	u32 i;

	/* 1. Capture known-good 80 MHz QIO reference data before switching. */
	p4_flash_inv_range(P4_CALI_ADDR0, P4_CALI_WORDS * 4u);
	p4_flash_inv_range(P4_CALI_ADDR1, P4_CALI_WORDS * 4u);
	for (i = 0; i < P4_CALI_WORDS; i++) {
		ref0[i] = readl((void *)(P4_CALI_ADDR0 + i * 4u));
		ref1[i] = readl((void *)(P4_CALI_ADDR1 + i * 4u));
	}

	/* Save SPI0/SPI1 state for safe fallback to 80 MHz QIO if needed. */
	s0_ctrl  = readl(s0 + SPI_CTRL_OFF);
	s0_clk   = readl(s0 + SPI_CLOCK_OFF);
	s0_user  = readl(s0 + SPI_USER_OFF);
	s0_user1 = readl(s0 + SPI_USER1_OFF);
	s0_user2 = readl(s0 + SPI_USER2_OFF);
	s0_fctrl = readl(s0 + SPI_CACHE_FCTRL_OFF);

	s1_misc  = readl(s1 + SPI_MISC_OFF);
	s1_ctrl  = readl(s1 + SPI_CTRL_OFF);
	s1_clk   = readl(s1 + SPI_CLOCK_OFF);
	s1_fctrl = readl(s1 + SPI_CACHE_FCTRL_OFF);

	qpi_active = p4_spl_flash_try_enter_qpi(s1, s1_misc, s1_fctrl);

	/* Restore SPI1 misc/ctrl/fctrl; set FDUMMY_RIN per IDF. */
	writel(s1_misc, s1 + SPI_MISC_OFF);
	writel(s1_fctrl, s1 + SPI_CACHE_FCTRL_OFF);
	if (qpi_active) {
		writel((s1_ctrl & ~(SPI_CTRL_FREAD_QIO | SPI_CTRL_FREAD_QUAD |
				    SPI_CTRL_FREAD_DIO | SPI_CTRL_FREAD_DUAL)) |
		       SPI_CTRL_FCMD_QUAD | SPI_CTRL_FDUMMY_RIN | SPI_CTRL_FASTRD_MODE,
		       s1 + SPI_CTRL_OFF);
		/* Configure MSPI0 XIP for QPI 0Bh Fast Read (4-4-4) + 8 dummy. */
		writel((s0_ctrl & ~(SPI_CTRL_FREAD_QIO | SPI_CTRL_FREAD_QUAD |
				    SPI_CTRL_FREAD_DIO | SPI_CTRL_FREAD_DUAL)) |
		       SPI_CTRL_FCMD_QUAD | SPI_CTRL_FDUMMY_RIN | SPI_CTRL_FASTRD_MODE |
		       SPI_CTRL_Q_POL | SPI_CTRL_D_POL | SPI_CTRL_WP_REG |
		       SPI_CTRL_DATA_IE_ON,
		       s0 + SPI_CTRL_OFF);
		writel((s0_fctrl & ~(SPI_FCTRL_ADDR_4B | SPI_FCTRL_FDIN_DUAL |
				     SPI_FCTRL_FDOUT_DUAL | SPI_FCTRL_FADDR_DUAL)) |
		       SPI_FCTRL_AXI_EN | SPI_FCTRL_USR_CMD |
		       SPI_FCTRL_FDIN_QUAD | SPI_FCTRL_FADDR_QUAD,
		       s0 + SPI_CACHE_FCTRL_OFF);
		writel(s0_user | SPI_USER_DUMMY, s0 + SPI_USER_OFF);
		writel((23u << 26) | (1u << 6) | 7u, s0 + SPI_USER1_OFF);
		writel((7u << 28) | 0x0bu, s0 + SPI_USER2_OFF);
	} else {
		/* Flash stayed in 1-4-4 QIO (e.g. GD25Q256E without 4-4-4 QPI). */
		writel(s1_ctrl | SPI_CTRL_FDUMMY_RIN, s1 + SPI_CTRL_OFF);
		writel(s0_ctrl | SPI_CTRL_FDUMMY_RIN | SPI_CTRL_DATA_IE_ON,
		       s0 + SPI_CTRL_OFF);
	}

	/*
	 * 4. Switch flash core clock to SPLL 480 MHz / 4 = 120 MHz,
	 * CLK_EQU_SYSCLK=1, and power on MSPI0 timing adjust clock.
	 */
	clrsetbits_le32((void *)P4_PERI_CLK_CTRL00, P4_FLASH_CLK_MASK,
			P4_FLASH_CLK_120M);
	writel(SPI_CLK_EQU_SYSCLK, s0 + SPI_CLOCK_OFF);
	writel(SPI_CLK_EQU_SYSCLK, s1 + SPI_CLOCK_OFF);
	setbits_le32(s0 + SPI_TIMING_CALI_OFF, SPI_CALI_CLK_ENA);
	asm volatile("fence iorw,iorw" ::: "memory");

	/*
	 * 5. Sweep IDF's 12-point 120 MHz STR table and pick the midpoint of
	 * the longest consecutive passing window (>= 3 points).
	 */
	for (i = 0; i < ARRAY_SIZE(p4_flash_120m_table); i++) {
		p4_mspi_apply_timing(p4_flash_120m_table[i].din_mode,
				     p4_flash_120m_table[i].din_num,
				     p4_flash_120m_table[i].extra_dummy);
		if (p4_flash_verify_pattern(ref0, ref1)) {
			pass_mask |= BIT(i);
			cur_len++;
			if (cur_len > best_len) {
				best_len = cur_len;
				best_end = i;
			}
		} else {
			cur_len = 0;
		}
	}

	if (best_len >= 3u) {
		best_id = best_end - best_len / 2u;
		p4_mspi_apply_timing(p4_flash_120m_table[best_id].din_mode,
				     p4_flash_120m_table[best_id].din_num,
				     p4_flash_120m_table[best_id].extra_dummy);
		((rom_flags_fn)ROM_CACHE_INVALIDATE_ALL)(P4_CACHE_MAP_L2);
		p4_spl_early_puts(qpi_active ?
				  "P4SPL: flash 120MHz QPI tuned id=" :
				  "P4SPL: flash 120MHz QIO tuned id=");
		p4_spl_early_hex(best_id);
		p4_spl_early_puts(" win=");
		p4_spl_early_hex(best_len);
		p4_spl_early_puts(" mask=");
		p4_spl_early_hex(pass_mask);
		p4_spl_early_puts("\n");
		return;
	}

	/* Fallback: exit QPI if active and restore 80 MHz QIO. */
	p4_mspi_apply_timing(0, 0, 0);
	clrsetbits_le32((void *)P4_PERI_CLK_CTRL00, P4_FLASH_CLK_MASK,
			P4_FLASH_CLK_80M);
	if (qpi_active) {
		writel((s1_misc | BIT(1)) & ~(BIT(0) | BIT(10)), s1 + SPI_MISC_OFF);
		writel(SPI_CTRL_FCMD_QUAD | SPI_CTRL_Q_POL | SPI_CTRL_D_POL |
		       SPI_CTRL_WP_REG, s1 + SPI_CTRL_OFF);
		writel((7u << 16) | (3u << 8) | 7u, s1 + SPI_CLOCK_OFF);
		p4_spi1_cmd(0xffu, 0, 0, 0, 0);
	}

	writel(s1_misc, s1 + SPI_MISC_OFF);
	writel(s1_ctrl, s1 + SPI_CTRL_OFF);
	writel(s1_clk, s1 + SPI_CLOCK_OFF);
	writel(s1_fctrl, s1 + SPI_CACHE_FCTRL_OFF);

	writel(s0_ctrl, s0 + SPI_CTRL_OFF);
	writel(s0_clk, s0 + SPI_CLOCK_OFF);
	writel(s0_user, s0 + SPI_USER_OFF);
	writel(s0_user1, s0 + SPI_USER1_OFF);
	writel(s0_user2, s0 + SPI_USER2_OFF);
	writel(s0_fctrl, s0 + SPI_CACHE_FCTRL_OFF);
	((rom_flags_fn)ROM_CACHE_INVALIDATE_ALL)(P4_CACHE_MAP_L2);

	p4_spl_early_puts("P4SPL: flash 120MHz tuning failed, fallback 80MHz QIO mask=");
	p4_spl_early_hex(pass_mask);
	p4_spl_early_puts("\n");
}

int p4_spl_flash_init(u32 size)
{
	u32 pages = DIV_ROUND_UP(size, P4_MMU_PAGE_SIZE);
	u32 i;

	if (pages > P4_MMU_ENTRY_COUNT)
		return -1;
	for (i = 0; i < pages; i++)
		mmu_write_entry(i, i | P4_MMU_FLASH_VALID);
	p4_spl_flash_enable_120m_qpi();
	return 0;
}
