/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Espressif RISC-V (ESP32-P4 / ESP32-S31) UART register definitions.
 *
 * Copyright (C) 2026, Espressif Systems (Shanghai) CO LTD
 */

#ifndef __ESP32_UART_REG_H
#define __ESP32_UART_REG_H

#include <linux/bitops.h>

#define UART_RXFIFO_RD_BYTE_M	0x000000ffU

#define UART_RXFIFO_CNT_M	0xffU
#define UART_TXFIFO_CNT_S	16
#define UART_TXFIFO_CNT_M	(0xffU << UART_TXFIFO_CNT_S)

#define UART_CLKDIV_S		0
#define UART_CLKDIV_M		0xfffU
#define UART_CLKDIV_FRAG_V	0xfU
#define UART_CLKDIV_FRAG_S	20
#define UART_CLKDIV_FRAG_M	(UART_CLKDIV_FRAG_V << UART_CLKDIV_FRAG_S)

#define UART_RXFIFO_RST		BIT(22)
#define UART_TXFIFO_RST		BIT(23)

#endif /* __ESP32_UART_REG_H */
