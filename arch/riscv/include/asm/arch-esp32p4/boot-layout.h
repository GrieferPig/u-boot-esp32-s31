/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef __ESP32P4_BOOT_LAYOUT_H
#define __ESP32P4_BOOT_LAYOUT_H

/*
 * TRM ch.9 System and Memory and ESP-IDF cache_reg.h:
 * HP SRAM spans 0x4ff00000..0x4ffc0000 (768 KiB). With a 256 KiB L2 cache:
 *   - rev1.3 (<= ECO4): L2 occupies 0x4ff80000..0x4ffc0000; non-cache SRAM is
 *     0x4ff00000..0x4ff80000 (ROM stack/static data at 0x4ff3afc0..0x4ff40000).
 *   - rev3.x (> ECO4):  L2 occupies 0x4ff00000..0x4ff40000; non-cache SRAM is
 *     0x4ff40000..0x4ffc0000 (ROM stack/static data at 0x4ffbafc0..0x4ffc0000).
 * The middle 256 KiB (0x4ff40000..0x4ff80000) is non-cache, non-ROM-stack HP
 * SRAM on every ESP32-P4 silicon revision.
 */
#define P4_SRAM_OFFSET		0x00040000u
#define P4_PROPER_BASE		(0x4ff00000u + P4_SRAM_OFFSET)
#define P4_SPL_BASE		(0x4ff2b000u + P4_SRAM_OFFSET)
#define P4_PROPER_SLOT		(P4_SPL_BASE - P4_PROPER_BASE)
#define P4_LOW_SRAM_TOP		(0x4ff3c000u + P4_SRAM_OFFSET)
#define P4_PHYS_SRAM_END	(0x4ff40000u + P4_SRAM_OFFSET)
#define P4_RUNTIME_FDT		0x48e10000u
#define P4_RUNTIME_MALLOC	0x48e20000u
#define P4_RUNTIME_MALLOC_END	0x48e60000u
#define P4_RUNTIME_TOP		0x48f00000u
#define P4_L2_LINE_BYTES	128u

#endif
