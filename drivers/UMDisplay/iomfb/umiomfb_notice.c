/*
 * UMIOMFB notices (umiomfb_notice.h).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include "umiomfb_notice.h"

int
umiomfb_notice_parse(const uint64_t *in, uint32_t n, struct umiomfb_notice_req *r)
{
	if (in == 0 || r == 0 || n < 3 || in[2] >= UMIOMFB_NT_COUNT) {
		return -1;
	}
	r->callout = in[0];
	r->refcon = in[1];
	r->type = (uint32_t)in[2];
	r->on = in[0] != 0;
	return 0;
}

uint32_t
umiomfb_notice_halves(const uint64_t *v, uint32_t nv, uint64_t *out)
{
	for (uint32_t i = 0; i < nv; i++) {
		out[2 * i] = v[i] & 0xffffffffu;
		out[2 * i + 1] = v[i] >> 32;
	}
	return 2 * nv;
}

int
umiomfb_notice_served(uint32_t type)
{
	return type == UMIOMFB_NT_VSYNC;
}

int
umiomfb_notice_on_ok(uint32_t type)
{
	return type == UMIOMFB_NT_VSYNC || type == UMIOMFB_NT_HOTPLUG || type == UMIOMFB_NT_POWER ||
	    type == UMIOMFB_NT_NEEDSWAP || type == UMIOMFB_NT_DCPRESET;
}
