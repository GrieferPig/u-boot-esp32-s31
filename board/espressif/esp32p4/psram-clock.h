/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef P4_PSRAM_CLOCK_H
#define P4_PSRAM_CLOCK_H

struct p4_psram_clock {
	unsigned short cpll_mhz, mpll_mhz, psram_mhz;
	unsigned char rd_latency, wr_latency, mr_dummy, rd_dummy;
};

static inline struct p4_psram_clock
p4_psram_clock_for_revision(unsigned int rev, int performance)
{
	const unsigned int cpll_mhz = rev >= 300 ? 400 : 360;

	/*
	 * ESP-IDF CPU/MEM profiles are 360/180 on v1.3 and 400/200 on v3.x.
	 * Do not promote v3.0 (MSPI-749/750/751) or unknown revisions.
	 * PCN202600801 explicitly qualifies 250 MHz for v3.2.
	 */
	if (performance) {
		switch (rev) {
		case 103:
		case 301:
			return (struct p4_psram_clock){ cpll_mhz, 400, 200, 4, 1, 12, 26 };
		case 302:
			return (struct p4_psram_clock){ cpll_mhz, 500, 250, 6, 3, 16, 34 };
		}
	}

	return (struct p4_psram_clock){ cpll_mhz, 320, 80, 2, 2, 8, 18 };
}

/* SPI_MEM_S_CACHE_SCTRL dummy fields contain the count minus one. */
static inline unsigned int p4_psram_cache_format(const struct p4_psram_clock *c)
{
	const unsigned int mask = (0x3fu << 6) | (0x3fu << 22);

	return (0x01f7c479u & ~mask) | ((c->rd_dummy - 1u) << 6) |
		((c->mr_dummy - 1u) << 22);
}
#endif
