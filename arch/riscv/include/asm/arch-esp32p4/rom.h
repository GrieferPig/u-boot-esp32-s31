/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * ESP32-P4 mask ROM cache helpers and early hardware register bases.
 */

#ifndef __ESP32P4_ROM_H
#define __ESP32P4_ROM_H

#include <linux/types.h>

#define P4_ROM_CACHE_WB_ADDR	0x4fc003f4u
#define P4_ROM_CACHE_WB_ALL	0x4fc00414u
#define P4_CACHE_L1_DATA	0x10u
#define P4_CACHE_L2		0x20u

static inline int p4_rom_cache_writeback_addr(u32 level, u32 addr, u32 size)
{
	return ((int (*)(u32, u32, u32))(uintptr_t)P4_ROM_CACHE_WB_ADDR)(level, addr, size);
}

static inline int p4_rom_cache_writeback_all(u32 level)
{
	return ((int (*)(u32))(uintptr_t)P4_ROM_CACHE_WB_ALL)(level);
}

#define P4_EFUSE_BASE		0x5012d000u
#define P4_LP_WDT_BASE		0x50116000u
#define P4_TIMG0_BASE		0x500c2000u
#define P4_TIMG1_BASE		0x500c3000u
#define P4_WDT_WKEY		0x50d83aa1u

#define P4_RWDT_CFG_OFF		0x00u
#define P4_RWDT_STAGE0_OFF	0x04u
#define P4_RWDT_FEED_OFF	0x14u
#define P4_RWDT_LOCK_OFF	0x18u
#define P4_SWD_CFG_OFF		0x1cu
#define P4_SWD_LOCK_OFF		0x20u
#define P4_TIMG_WDT_FEED_OFF	0x60u

#endif /* __ESP32P4_ROM_H */
