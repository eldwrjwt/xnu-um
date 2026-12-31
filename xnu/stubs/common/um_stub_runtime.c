/*
 * xnu-um temporary stub runtime: console + "UM-STUB" panic used by generated stubs.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Freestanding: does not depend on any XNU state, so a stub hit before XNU's console exists still prints.
 * um_host/um_boot are weak so the machine layer (xnu/machine/um) can own the definitions.
 */
#include "../um_stubs.h"

__attribute__((weak)) const struct um_hostops *um_host;
__attribute__((weak)) const struct um_boot_info *um_boot;

static uint64_t
um_strlen(const char *s)
{
	uint64_t n = 0;
	while (s[n]) {
		n++;
	}
	return n;
}

void
um_puts(const char *s)
{
	if (um_host && um_host->console_write) {
		um_host->console_write(s, um_strlen(s));
	}
}

void
um_put_hex(uint64_t v)
{
	char b[19];
	b[0] = '0';
	b[1] = 'x';
	for (int i = 0; i < 16; i++) {
		b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 0xf];
	}
	b[18] = 0;
	um_puts(b);
}

__attribute__((noreturn)) void
um_stub_hit(const char *name)
{
	char msg[256];
	const char *pfx = "UM-STUB: ";
	uint64_t n = 0;
	for (const char *p = pfx; *p && n < sizeof(msg) - 2; p++) {
		msg[n++] = *p;
	}
	for (const char *p = name; *p && n < sizeof(msg) - 2; p++) {
		msg[n++] = *p;
	}
	msg[n++] = '\n';
	msg[n] = 0;
	um_puts(msg);
	if (um_host && um_host->host_abort) {
		um_host->host_abort(msg);
	}
	__builtin_trap();
}
