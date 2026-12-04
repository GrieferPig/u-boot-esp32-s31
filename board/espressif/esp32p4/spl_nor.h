/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef __SPL_NOR_H
#define __SPL_NOR_H

int p4_spl_flash_init(u32 size);

u32 p4_spl_flash_jedec_id(void);
#endif
