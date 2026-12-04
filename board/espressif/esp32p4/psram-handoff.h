/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ESP32P4_PSRAM_HANDOFF_H
#define ESP32P4_PSRAM_HANDOFF_H

#include <linux/compiler.h>
#include <asm/arch-esp32p4/boot-layout.h>

#define P4_EXT_RAM_BASE 0x48000000u
#define P4_EXT_PAGE 0x10000u
#define P4_EXT_MIN (16u << 20) /* retained DTB and Linux fixed image ABI */
#define P4_EXT_MAX (64u << 20) /* 1024 pages; aperture ends at 0x4c000000 */
#define P4_EXT_HANDOFF (P4_LOW_SRAM_TOP + 0x40u) /* SPL to U-Boot proper */
#define P4_EXT_MAGIC 0x5034524du

/* SPL and U-Boot proper share the validation record until Linux starts. */
#define P4_FIT_HANDOFF (P4_LOW_SRAM_TOP + 0x80u)
#define P4_FIT_MAGIC_XIP 0x50344658u
/* TRM ch.9 System and Memory - MSPI maps NOR into the CPU instruction window. */
#define P4_FLASH_WIN 0x40000000u
/* Shared S31/P4 boot prefix; the FIT resides in the U-Boot slot. */
#define P4_FIT_OFF 0x00e000u
#define P4_FIT_UBOOT_OFF 0x00f000u
#define P4_FIT_DTB_OFF 0x05e000u
#define P4_FIT_IMAGE_OFF 0x400000u
#define P4_FLASH_MAPPED_SIZE 0x1000000u
#define P4_FIT_ROOTFS_MIN 0x500000u
#define P4_FIT_ROOTFS_MAX 0xf00000u
#define P4_FIT_IMAGE (P4_FLASH_WIN + P4_FIT_IMAGE_OFF)
#define P4_FIT_DTB (P4_FLASH_WIN + P4_FIT_DTB_OFF)
#define P4_FIT_IMAGE_FLASH_LIMIT (P4_FIT_ROOTFS_MAX - P4_FIT_IMAGE_OFF)
#define P4_FIT_DTB_LIMIT 0x00010000u
#define P4_FIT_HASH_SIZE 32u

struct p4_fit_handoff {
	unsigned int magic;
	unsigned int image_len;
	unsigned int dtb_len;
	unsigned char image_hash[P4_FIT_HASH_SIZE];
	unsigned char dtb_hash[P4_FIT_HASH_SIZE];
	unsigned int flash_jedec_id;
	unsigned int flash_jedec_id_inv;
};

static __always_inline int p4_ext_valid_size(unsigned int size)
{
	return size >= P4_EXT_MIN && size <= P4_EXT_MAX &&
	       !(size & (size - 1));
}

static __always_inline int p4_valid_chip_rev(unsigned int rev)
{
	return rev == 103u || (rev >= 300u && rev < 400u);
}

static inline unsigned int p4_ext_pmpaddr(unsigned int size)
{
	return (P4_EXT_RAM_BASE >> 2) | ((size >> 3) - 1);
}

static __always_inline unsigned int p4_ext_size(void)
{
	const unsigned int *record = (const void *)P4_EXT_HANDOFF;
	unsigned int size;

	if (READ_ONCE(record[0]) != P4_EXT_MAGIC)
		return 0;
	asm volatile("fence r,r" ::: "memory");
	size = READ_ONCE(record[1]);
	return READ_ONCE(record[2]) == ~size && p4_ext_valid_size(size) ? size : 0;
}

static __always_inline unsigned int p4_ext_chip_rev(void)
{
	const unsigned int *record = (const void *)P4_EXT_HANDOFF;
	unsigned int rev;

	if (READ_ONCE(record[0]) != P4_EXT_MAGIC)
		return 0;
	asm volatile("fence r,r" ::: "memory");
	rev = READ_ONCE(record[3]);
	return READ_ONCE(record[4]) == ~rev && p4_valid_chip_rev(rev) ? rev : 0;
}

#endif
