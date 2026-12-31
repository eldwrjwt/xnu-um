/*
 * xnu-um arm64 wrapper TU: unmodified xnu-12377.121.6 pexpert/arm/pe_serial.c with the paravirtual prelude
 * (um_pv_a64.h). Replaces pe_serial.o. Its serial_init() probes the device tree for an Apple UART, dockchannel
 * or PL011; here it is renamed and serial_init() registers one serial device instead: the host console
 * (ops->console_write / console_read). kprintf, the panic path and serial_getc reach the host through the stock
 * gPESF chain (uart_putc_options -> transmit_data). '\r' is dropped (the host's stdout is a log or a pipe; same
 * as x86_64 um_serial.c mode 0).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: pexpert
 */
#include "um_pv_a64.h"
#define serial_init um_stock_serial_init
#include "../../../src/pexpert/arm/pe_serial.c"
#undef serial_init
#include "../um_private.h"

int serial_init(void);

static int um_a64_serial_peek = -1;     /* one byte of console input read ahead by receive_ready */

static void
um_a64_serial_hw_init(void)
{
}

static unsigned int
um_a64_serial_tx_ready(void)
{
	return 1;
}

static void
um_a64_serial_tx(uint8_t c)
{
	if (c != '\r') {
		um_ops->console_write((const char *)&c, 1);
	}
}

static unsigned int
um_a64_serial_rx_ready(void)
{
	if (um_a64_serial_peek < 0) {
		char c;
		if (um_ops->console_read(&c, 1) == 1) {
			um_a64_serial_peek = (uint8_t)c;
		}
	}
	return um_a64_serial_peek >= 0;
}

static uint8_t
um_a64_serial_rx(void)
{
	int c = um_a64_serial_peek;

	um_a64_serial_peek = -1;
	return c < 0 ? 0 : (uint8_t)c;
}

static struct pe_serial_functions um_a64_serial_fns = {
	.init = um_a64_serial_hw_init,
	.transmit_ready = um_a64_serial_tx_ready,
	.transmit_data = um_a64_serial_tx,
	.receive_ready = um_a64_serial_rx_ready,
	.receive_data = um_a64_serial_rx,
	.has_irq = false,
	.device = SERIAL_PL011_UART,
};

int
serial_init(void)
{
	if (!uart_initted) {
		register_serial_functions(&um_a64_serial_fns);
		uart_initted = true;
	}
	serial_do_transmit = 1;
	return 1;
}
