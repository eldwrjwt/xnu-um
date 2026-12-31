/*
 * UMIOMFB surface kinds (umiomfb_kind.h).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include "umiomfb_half.h"
#include "umiomfb_kind.h"
#include "umiomfb_scanout.h"

int
umiomfb_kind_first(struct umiomfb_kinds *k, uint32_t format, uint32_t planes)
{
	for (uint32_t i = 0; i < k->n && i < UMIOMFB_KINDS; i++) {
		if (k->kind[i].format == format && k->kind[i].planes == planes) {
			return 0;
		}
	}
	if (k->n < UMIOMFB_KINDS) {
		k->kind[k->n].format = format;
		k->kind[k->n].planes = planes;
		k->n++;
		return 1;
	}
	if (!k->full) {
		k->full = 1;
		return 1;
	}
	return 0;
}

void
umiomfb_fourcc_str(uint32_t format, char out[11])
{
	static const char hex[] = "0123456789abcdef";
	int printable = 1;

	for (int i = 0; i < 4; i++) {
		const uint32_t c = (format >> (24 - 8 * i)) & 0xffu;
		if (c < 0x20 || c > 0x7e) {
			printable = 0;
		}
	}
	if (printable) {
		for (int i = 0; i < 4; i++) {
			out[i] = (char)((format >> (24 - 8 * i)) & 0xffu);
		}
		out[4] = '\0';
		return;
	}
	out[0] = '0';
	out[1] = 'x';
	for (int i = 0; i < 8; i++) {
		out[2 + i] = hex[(format >> (28 - 4 * i)) & 0xfu];
	}
	out[10] = '\0';
}

const char *
umiomfb_kind_refusal(uint32_t format, uint32_t planes)
{
	if (planes > 1) {
		return "more than one plane (the scanout shows one plane)";
	}
	if (umiomfb_scanout_format(format) == 0 && format != UMIOMFB_PF_RGHA) {
		return "not 8-bit BGRA or RGBA, nor half-float RGhA (the scanout shows those only)";
	}
	return NULL;
}
