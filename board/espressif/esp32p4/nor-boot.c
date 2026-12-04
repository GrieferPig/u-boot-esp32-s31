// SPDX-License-Identifier: GPL-2.0+
/*
 * Standard Boot method for the ESP32-P4 fixed-slot NOR XIP image.
 */

#include <linux/bitops.h>
#include <bootdev.h>
#include <bootflow.h>
#include <bootmeth.h>
#include <dm.h>
#include <env.h>
#include <stdio.h>
#include <linux/errno.h>
#include <linux/libfdt.h>
#include <linux/string.h>
#include <u-boot/sha256.h>

#include "cache-range.h"
#include "psram-handoff.h"

/* The device tree may be edited before entering Linux. The kernel stays in NOR. */
#define P4_DTB_KERN		0x48f00000u
#define P4_DTB_KERN_BYTES	P4_FIT_DTB_LIMIT

static const struct p4_fit_handoff *p4_get_fit(void)
{
	const struct p4_fit_handoff *fit = (void *)P4_FIT_HANDOFF;

	if (!p4_ext_size() || READ_ONCE(fit->magic) != P4_FIT_MAGIC_XIP)
		return NULL;
	asm volatile("fence r,r" ::: "memory");
	if (fit->image_len < 64 || fit->image_len > P4_FIT_IMAGE_FLASH_LIMIT ||
	    fit->dtb_len < sizeof(struct fdt_header) ||
	    fit->dtb_len > P4_FIT_DTB_LIMIT)
		return NULL;
	return fit;
}

static void p4_sha256(const void *data, u32 size, u8 *digest)
{
	sha256_context ctx;
	const u8 *p = data;

	sha256_starts(&ctx);
	while (size) {
		u32 n = min_t(u32, size, 0x4000u);

		sha256_update(&ctx, p, n);
		size -= n;
		p += n;
	}
	sha256_finish(&ctx, digest);
}

static bool p4_fit_sha_ok(const void *data, u32 size, const u8 *expected)
{
	u8 actual[SHA256_SUM_LEN];

	p4_sha256(data, size, actual);
	return !memcmp(expected, actual, sizeof(actual));
}

/*
 * Relocate any HP SRAM DMA pool / dma-ranges entry that overlaps the active
 * revision's 256 KiB L2 cache window:
 *   - rev3.x (>= 300): shift 0x8ff00000..0x8ff3ffff (0x4ff00000..) by +0x80000
 *   - rev1.3 (< 300):  shift 0x8ff80000..0x8ffbffff (0x4ff80000..) by -0x80000
 * Universal addresses in 0x8ff40000..0x8ff7ffff remain untouched on both.
 */
static u32 p4_relocate_sram_addr(u32 addr, u32 rev)
{
	if (rev >= 300u) {
		if ((addr >= 0x8ff00000u && addr < 0x8ff40000u) ||
		    (addr >= 0x4ff00000u && addr < 0x4ff40000u))
			return addr + 0x00080000u;
	} else {
		if ((addr >= 0x8ff80000u && addr < 0x8ffc0000u) ||
		    (addr >= 0x4ff80000u && addr < 0x4ffc0000u))
			return addr - 0x00080000u;
	}
	return addr;
}

static int p4_fixup_dma_sram(void *fdt, u32 rev)
{
	int rmem, node, soc, len, i, ret;

	rmem = fdt_path_offset(fdt, "/reserved-memory");
	if (rmem >= 0 && fdt_address_cells(fdt, rmem) == 1 &&
	    fdt_size_cells(fdt, rmem) == 1) {
		fdt_for_each_subnode(node, fdt, rmem) {
			const fdt32_t *reg;
			fdt32_t out[2];
			u32 base, shifted;

			if (fdt_node_check_compatible(fdt, node, "shared-dma-pool"))
				continue;
			reg = fdt_getprop(fdt, node, "reg", &len);
			if (!reg || len != sizeof(out))
				continue;
			base = fdt32_to_cpu(reg[0]);
			shifted = p4_relocate_sram_addr(base, rev);
			if (shifted != base) {
				out[0] = cpu_to_fdt32(shifted);
				out[1] = reg[1];
				ret = fdt_setprop(fdt, node, "reg", out, sizeof(out));
				if (ret)
					return ret;
			}
		}
	}

	soc = fdt_path_offset(fdt, "/soc");
	if (soc >= 0 && fdt_address_cells(fdt, soc) == 1 &&
	    fdt_size_cells(fdt, soc) == 1) {
		const fdt32_t *ranges = fdt_getprop(fdt, soc, "dma-ranges", &len);
		if (ranges && len > 0 && (len % 12) == 0 && len <= 120) {
			fdt32_t out[30];
			int count = len / 4;
			bool changed = false;

			for (i = 0; i < count; i += 3) {
				u32 c = fdt32_to_cpu(ranges[i]);
				u32 p = fdt32_to_cpu(ranges[i + 1]);
				u32 nc = p4_relocate_sram_addr(c, rev);
				u32 np = p4_relocate_sram_addr(p, rev);

				out[i] = cpu_to_fdt32(nc);
				out[i + 1] = cpu_to_fdt32(np);
				out[i + 2] = ranges[i + 2];
				if (nc != c || np != p)
					changed = true;
			}
			if (changed) {
				ret = fdt_setprop(fdt, soc, "dma-ranges", out, len);
				if (ret)
					return ret;
			}
		}
	}
	return 0;
}

/*
 * TRM ch.9 System and Memory — the FDT uses the cached external RAM window.
 * Keep the hashed FIT input intact and open the tree in the separate 64 KiB
 * Linux reservation at the runtime stack's upper bound. Publish the
 * finalized tree before entering Linux.
 */
static int p4_prep_dtb(const struct p4_fit_handoff *fit)
{
	const void *src = (void *)P4_FIT_DTB;
	void *fdt = (void *)P4_DTB_KERN;
	u32 size = p4_ext_size(), rev = p4_ext_chip_rev(), final;
	int chosen, mem, ret;
	const char *bootargs = env_get("bootargs");
	fdt32_t reg[2], rev_be, flash_id_be;

	if (!size || !rev) {
		puts("p4: missing SPL RAM/revision handoff\n");
		return -EINVAL;
	}
	if (!p4_fit_sha_ok(src, fit->dtb_len, fit->dtb_hash) ||
	    fdt_check_full(src, fit->dtb_len)) {
		puts("p4: FIT DTB in NOR invalid\n");
		return -EINVAL;
	}

	ret = fdt_open_into(src, fdt, P4_DTB_KERN_BYTES);
	if (ret) {
		printf("p4: cannot open DTB in %u-byte handoff: %s\n",
		       P4_DTB_KERN_BYTES, fdt_strerror(ret));
		return -EINVAL;
	}
	mem = fdt_path_offset(fdt, "/memory@48000000");
	reg[0] = cpu_to_fdt32(P4_EXT_RAM_BASE);
	reg[1] = cpu_to_fdt32(size);
	if (mem < 0 || fdt_address_cells(fdt, 0) != 1 ||
	    fdt_size_cells(fdt, 0) != 1 ||
	    fdt_setprop(fdt, mem, "reg", reg, sizeof(reg))) {
		puts("p4: invalid DTB memory node\n");
		return -EINVAL;
	}

	chosen = fdt_path_offset(fdt, "/chosen");
	rev_be = cpu_to_fdt32(rev);
	flash_id_be = cpu_to_fdt32(fit->flash_jedec_id);
	if (chosen < 0 ||
	    fdt_setprop(fdt, chosen, "espressif,chip-revision", &rev_be, sizeof(rev_be)) ||
	    (fit->flash_jedec_id &&
	     fit->flash_jedec_id_inv == ~fit->flash_jedec_id &&
	     fdt_setprop(fdt, chosen, "espressif,flash-jedec-id",
			 &flash_id_be, sizeof(flash_id_be))) ||
	    (bootargs && fdt_setprop_string(fdt, chosen, "bootargs", bootargs)) ||
	    p4_fixup_dma_sram(fdt, rev) ||
	    fdt_pack(fdt)) {
		puts("p4: DTB fixup/pack failed\n");
		return -EINVAL;
	}
	final = fdt_totalsize(fdt);
	if (final < sizeof(struct fdt_header) || final > P4_DTB_KERN_BYTES ||
	    fdt_check_full(fdt, final))
		return -EINVAL;
	if (p4_cache_republish(P4_DTB_KERN, final)) {
		puts("p4: final cached DTB sync failed\n");
		return -EIO;
	}
	printf("P4 DTB-CACHED: %u bytes published, mem %08x/%08x, rev v%u.%u\n",
	       final, P4_EXT_RAM_BASE, size, rev / 100, rev % 100);
	return 0;
}

static int p4_boot_nor(struct udevice *dev, struct bootflow *bflow)
{
	void (*kernel)(u32 hart, void *dtb) = (void *)P4_FIT_IMAGE;
	const struct p4_fit_handoff *fit = p4_get_fit();

	if (!fit || !p4_fit_sha_ok((const void *)P4_FIT_IMAGE, fit->image_len,
				   fit->image_hash)) {
		puts("ESP32-P4 NOR: missing or invalid NOR XIP kernel\n");
		return -EIO;
	}
	if (p4_prep_dtb(fit))
		return -EIO;

	printf("ESP32-P4 NOR: NOR XIP kernel %08x fdt %08x, jumping\n",
	       P4_FIT_IMAGE, P4_DTB_KERN);
	asm volatile("csrci mstatus,8; fence rw,rw; fence.i" ::: "memory");
	kernel(0, (void *)P4_DTB_KERN);
	return -EIO;
}

static int p4_nor_check(struct udevice *dev, struct bootflow_iter *iter)
{
	return bootflow_iter_check_system(iter);
}

static int p4_nor_read_bootflow(struct udevice *dev, struct bootflow *bflow)
{
	if (!p4_get_fit())
		return -ENOENT;

	bflow->state = BOOTFLOWST_READY;
	return 0;
}

static int p4_nor_bind(struct udevice *dev)
{
	struct bootmeth_uc_plat *plat = dev_get_uclass_plat(dev);

	plat->desc = "ESP32-P4 mapped SPI NOR FIT";
	plat->flags = BOOTMETHF_GLOBAL;
	return 0;
}

static struct bootmeth_ops p4_nor_ops = {
	.check = p4_nor_check,
	.read_bootflow = p4_nor_read_bootflow,
	.boot = p4_boot_nor,
};

static const struct udevice_id p4_nor_ids[] = {
	{ .compatible = "espressif,esp32p4-nor-bootmeth" },
	{ }
};

U_BOOT_DRIVER(bootmeth_esp32p4_nor) = {
	.name = "bootmeth_esp32p4_nor",
	.id = UCLASS_BOOTMETH,
	.of_match = p4_nor_ids,
	.ops = &p4_nor_ops,
	.bind = p4_nor_bind,
};
