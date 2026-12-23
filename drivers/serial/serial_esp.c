// SPDX-License-Identifier: GPL-2.0
/*
 * ESP SoC Uart Driver
 *
 * Copyright (C) 2025 Espressif Systems (Shanghai) CO LTD
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <clk.h>
#include <debug_uart.h>
#include <dm.h>
#include <errno.h>
#include <fdtdec.h>
#include <log.h>
#include <watchdog.h>
#include <asm/global_data.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/compiler.h>
#include <serial.h>
#include <linux/err.h>
#include <asm/esp32_uart_reg.h>
DECLARE_GLOBAL_DATA_PTR;

/**
 * The UART_REG_UPDATE_REG register offset is far from the uart base
 * we do not list it in the "struct uart_reg"
 */
#define UART_UPDATE_OFF		0x98

struct uart_esp {
	union {
		u32 txfifo;
		u32 rxfifo;
	};
	u32 int_raw;
	u32 int_st;
	u32 int_en;
	u32 int_clr;
	u32 div;
	u32 rx_filt;
	u32 status;
	u32 sync;
};

struct esp_uart_plat {
	unsigned long clock;
	unsigned long base;
	struct uart_esp *regs;
	bool usb_jtag;
	bool usb_jtag_s31;
};

/*
 * ESP USB Serial/JTAG endpoint registers (S31 TRM USB Serial/JTAG and the
 * matching P4 controller).  The peripheral is powered and enumerated by the
 * boot ROM; a polled driver only needs to move bytes through OUT/IN EP1.
 */
#define USB_JTAG_EP1_REG		0x00
#define USB_JTAG_EP1_CONF_REG		0x04
#define USB_JTAG_WR_DONE		BIT(0)
#define USB_JTAG_IN_EP_DATA_FREE	BIT(1)
#define USB_JTAG_OUT_EP_DATA_AVAIL	BIT(2)
#define USB_JTAG_INT_RAW_REG		0x08
#define USB_JTAG_SOF_INT_RAW		BIT(1)
#define USB_JTAG_S31_SRAM_CLK		0x48
#define USB_JTAG_S31_SRAM_CLK_EN	BIT(1)

static int _usb_jtag_putc(struct esp_uart_plat *plat, const unsigned char c)
{
	u32 guard = 4000;

	/*
	 * No host SOF means the USB cable is unplugged or the port is not
	 * enumerated.  Console output is best effort at this stage: drop it
	 * instead of stalling the boot firmware on an idle endpoint.
	 */
	while (!(readl((void *)(plat->base + USB_JTAG_EP1_CONF_REG)) &
		 USB_JTAG_IN_EP_DATA_FREE)) {
		if (!(readl((void *)(plat->base + USB_JTAG_INT_RAW_REG)) &
		      USB_JTAG_SOF_INT_RAW))
			return 0;
		if (!guard--)
			return 0;
	}
	writel(c, (void *)(plat->base + USB_JTAG_EP1_REG));
	writel(USB_JTAG_WR_DONE,
	       (void *)(plat->base + USB_JTAG_EP1_CONF_REG));
	return 0;
}

/* Set up the baud rate in gd struct */
static void _esp_serial_setbrg(struct uart_esp *regs,
			       unsigned long clock, unsigned long baud)
{
	unsigned long div_value = (clock << 4) / baud;
	unsigned long div = ((div_value >> 4) & UART_CLKDIV_M);
	unsigned long div_frag = (div_value & UART_CLKDIV_FRAG_V) << UART_CLKDIV_FRAG_S;

	writel(div | div_frag, &regs->div);
	writel(1, (void *)((uintptr_t)regs + UART_UPDATE_OFF));
	while (readl((void *)((uintptr_t)regs + UART_UPDATE_OFF)) & 1)
		;
}

static void _esp_serial_init(struct uart_esp *regs)
{
	u32 sync;

	// wait tx idle first
	while ((readl(&regs->status) >> UART_TXFIFO_CNT_S) & UART_TXFIFO_CNT_M)
		;
	// set rst fifo
	sync = readl(&regs->sync);
	sync |= (UART_TXFIFO_RST | UART_RXFIFO_RST);
	writel(sync, &regs->sync);
	// write update to valid the rst
	writel(1, (void *)((uintptr_t)regs + UART_UPDATE_OFF));
	while (readl((void *)((uintptr_t)regs + UART_UPDATE_OFF)) & 1)
		;
	// clr rst fifo
	sync &= ~(UART_TXFIFO_RST | UART_RXFIFO_RST);
	writel(sync, &regs->sync);
	// write update to valid the rst clr
	writel(1, (void *)((uintptr_t)regs + UART_UPDATE_OFF));
	while (readl((void *)((uintptr_t)regs + UART_UPDATE_OFF)) & 1)
		;
}

static int _esp_serial_putc(struct uart_esp *regs, const char c)
{
	if (((readl(&regs->status) & UART_TXFIFO_CNT_M) >> UART_TXFIFO_CNT_S) >= 128)
		return -EAGAIN;

	writel(c, &regs->txfifo);

	return 0;
}

static int _esp_serial_getc(struct uart_esp *regs)
{
	int ch;
	int cnt = (readl(&regs->status) & UART_RXFIFO_CNT_M);

	if (!cnt)
		return -EAGAIN;
	ch = readl(&regs->rxfifo) & UART_RXFIFO_RD_BYTE_M;
	return ch;
}

static int esp_serial_setbrg(struct udevice *dev, int baudrate)
{
	int ret;
	struct clk clk;
	struct esp_uart_plat *plat = dev_get_plat(dev);
	u32 clock = 0;

	ret = clk_get_by_index(dev, 0, &clk);
	if (IS_ERR_VALUE(ret)) {
		debug("ESP UART failed to get clock\n");
		ret = dev_read_u32(dev, "clock-frequency", &clock);
		if (IS_ERR_VALUE(ret)) {
			debug("ESP UART clock not defined\n");
			return 0;
		}
	} else {
		clock = clk_get_rate(&clk);
		if (IS_ERR_VALUE(clock)) {
			debug("ESP UART clock get rate failed\n");
			return 0;
		}
	}
	plat->clock = clock;
	if (!plat->usb_jtag)
		_esp_serial_setbrg(plat->regs, plat->clock, baudrate);

	return 0;
}

static int esp_serial_probe(struct udevice *dev)
{
	struct esp_uart_plat *plat = dev_get_plat(dev);

	/* No need to reinitialize the UART after relocation */
	if (gd->flags & GD_FLG_RELOC)
		return 0;

	if (plat->usb_jtag) {
		/* S31 gates the peripheral USB SRAM clock in the controller. */
		if (plat->usb_jtag_s31)
			writel(readl((void *)(plat->base + USB_JTAG_S31_SRAM_CLK)) |
			       USB_JTAG_S31_SRAM_CLK_EN,
			       (void *)(plat->base + USB_JTAG_S31_SRAM_CLK));
		return 0;
	}

	_esp_serial_init(plat->regs);

	return 0;
}

static int _usb_jtag_getc(struct esp_uart_plat *plat)
{
	if (!(readl((void *)(plat->base + USB_JTAG_EP1_CONF_REG)) &
	      USB_JTAG_OUT_EP_DATA_AVAIL))
		return -EAGAIN;

	return readl((void *)(plat->base + USB_JTAG_EP1_REG)) & 0xff;
}

static int esp_serial_getc(struct udevice *dev)
{
	int c;
	struct esp_uart_plat *plat = dev_get_plat(dev);
	struct uart_esp *regs = plat->regs;

	while ((c = plat->usb_jtag ? _usb_jtag_getc(plat) :
		_esp_serial_getc(regs)) == -EAGAIN)
		;

	return c;
}

static int esp_serial_putc(struct udevice *dev, const char ch)
{
	int rc;
	struct esp_uart_plat *plat = dev_get_plat(dev);

	if (plat->usb_jtag)
		return _usb_jtag_putc(plat, (unsigned char)ch);

	while ((rc = _esp_serial_putc(plat->regs, ch)) == -EAGAIN)
		;

	return rc;
}

static int esp_serial_pending(struct udevice *dev, bool input)
{
	struct esp_uart_plat *plat = dev_get_plat(dev);
	struct uart_esp *regs = plat->regs;

	schedule();

	if (plat->usb_jtag) {
		u32 conf = readl((void *)(plat->base + USB_JTAG_EP1_CONF_REG));
		if (input)
			return !!(conf & USB_JTAG_OUT_EP_DATA_AVAIL);
		return !(conf & USB_JTAG_IN_EP_DATA_FREE);
	}

	if (input)
		return (readl(&regs->status) & UART_RXFIFO_CNT_M);
	else
		return (readl(&regs->status) & UART_TXFIFO_CNT_M);

	return 0;
}

static int esp_serial_of_to_plat(struct udevice *dev)
{
	struct esp_uart_plat *plat = dev_get_plat(dev);

	plat->base = (uintptr_t)dev_read_addr(dev);
	plat->regs = (struct uart_esp *)(uintptr_t)dev_read_addr(dev);
	if (IS_ERR(plat->regs))
		return PTR_ERR(plat->regs);

	plat->usb_jtag = device_is_compatible(dev,
		"espressif,esp32s31-usb-serial-jtag") ||
		device_is_compatible(dev, "espressif,esp32p4-usb-serial-jtag");
	plat->usb_jtag_s31 = device_is_compatible(dev,
		"espressif,esp32s31-usb-serial-jtag");

	return 0;
}

static const struct dm_serial_ops esp_serial_ops = {
	.putc = esp_serial_putc,
	.getc = esp_serial_getc,
	.pending = esp_serial_pending,
	.setbrg = esp_serial_setbrg,
};

static const struct udevice_id esp_serial_ids[] = {
	{ .compatible = "esp,uart0" },
	{ .compatible = "espressif,esp32s31-usb-serial-jtag" },
	{ .compatible = "espressif,esp32p4-usb-serial-jtag" },
	{ }
};

U_BOOT_DRIVER(serial_esp) = {
	.name	= "serial_esp",
	.id	= UCLASS_SERIAL,
	.of_match = esp_serial_ids,
	.of_to_plat = esp_serial_of_to_plat,
	.plat_auto	= sizeof(struct esp_uart_plat),
	.probe = esp_serial_probe,
	.ops	= &esp_serial_ops,
};
