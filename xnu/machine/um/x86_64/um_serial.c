/*
 * xnu-um x86_64 serial console: replaces pexpert/i386/pe_serial.c (legacy/LPSS/PCIe UART probing with
 * in/out and MMIO) with the host console. kprintf (serial=N / debug & DB_KPRT) goes through
 * pal_serial_putc -> serial_putc -> hostops console_write; serial_getc polls console_read.
 * The console tty (../um_tty.c, /dev/console) writes its line-discipline output with um_console_out().
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: pexpert
 *
 * Symbols kept from pe_serial.o: serial_init, serial_putc, serial_putc_options, serial_getc,
 * lpss_uart_enable.
 *
 * Output modes (boot-arg um_console_tty):
 *  - 0 (default; the host's stdout is a log file or a pipe): every '\r' is dropped, from kernel printf (whose
 *    console path adds one next to each '\n', as for a real UART) and from tty output (ONLCR), so the log has
 *    plain '\n' line ends. Full-screen programs and line editors do not render correctly in this mode.
 *  - 1 (the host's stdout is a terminal in raw mode; tools/run-macos.sh SHELL=1 under docker -t): tty output
 *    reaches the host byte for byte (zsh's ZLE redraws with '\r', curses with escape sequences), and kernel
 *    printf keeps its '\r' so its lines start at column 0.
 *  - 2: as 1, and kernel printf / kprintf is not shown (an interactive console without boot noise such as
 *    "Process[N] crashed: ..."), except while a panic or the debugger runs. The kernel's messages stay in the
 *    message buffer (dmesg).
 */
#include <machine/machine_routines.h>
#include <pexpert/protos.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include "../um_private.h"

int serial_init(void);
void serial_putc(char c);
int serial_getc(void);
void um_console_out(const char *buf, unsigned long len);
int um_console_winsize(unsigned short *rows, unsigned short *cols);

static int um_console_tty = -1;         /* -1 = boot-args not read yet */

static int
um_console_mode(void)
{
	if (__improbable(um_console_tty < 0)) {
		int v = 0;

		if (!PE_state.initialized) {
			return 0;               /* too early for boot-args: log mode, ask again later */
		}
		(void)PE_parse_boot_argn("um_console_tty", &v, sizeof(v));
		um_console_tty = (v < 0 || v > 2) ? 1 : v;
	}
	return um_console_tty;
}

int
serial_init(void)
{
	(void)um_console_mode();
	return um_ops != NULL && um_ops->console_write != NULL;
}

void
serial_putc(char c)
{
	if (um_ops == NULL) {
		return;
	}
	int m = um_console_mode();

	if (c == '\r' && m == 0) {
		return;
	}
	if (m == 2 && !panic_active() && kernel_debugger_entry_count == 0) {
		return;
	}
	um_ops->console_write(&c, 1);
}

void
serial_putc_options(char c, __unused bool poll)
{
	serial_putc(c);
}

/* console tty output (um_tty.c kmoutput), bytes as the line discipline produced them */
void
um_console_out(const char *buf, unsigned long len)
{
	if (um_ops == NULL || len == 0) {
		return;
	}
	if (um_console_mode()) {
		um_ops->console_write(buf, len);
		return;
	}
	/* log mode: drop '\r', write the runs in between */
	unsigned long s = 0;
	for (unsigned long i = 0; i < len; i++) {
		if (buf[i] == '\r') {
			if (i > s) {
				um_ops->console_write(buf + s, i - s);
			}
			s = i + 1;
		}
	}
	if (len > s) {
		um_ops->console_write(buf + s, len - s);
	}
}

/*
 * P-T2: the host terminal's size (hostops v6 console_winsize). 0 and *rows/*cols set, or -1 when the host has no
 * terminal or no entry (a v5 host: ops->version < 6, or the slot is NULL).
 */
int
um_console_winsize(unsigned short *rows, unsigned short *cols)
{
	int64_t (*f)(void);
	int64_t v;

	if (um_ops == NULL || (f = um_hostop_v6(console_winsize)) == NULL) {
		return -1;
	}
	v = f();
	if (v < 0 || ((v >> 16) & 0xffff) == 0 || (v & 0xffff) == 0) {
		return -1;
	}
	*rows = (unsigned short)((v >> 16) & 0xffff);
	*cols = (unsigned short)(v & 0xffff);
	return 0;
}

int
serial_getc(void)
{
	char c;

	if (um_ops != NULL && um_ops->console_read != NULL && um_ops->console_read(&c, 1) == 1) {
		return (unsigned char)c;
	}
	return -1;
}

void
lpss_uart_enable(__unused boolean_t on_off)
{
}
