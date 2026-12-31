/*
 * Host-generated EDID 1.4 base block for display0 (include/um/dev_display.h edid[]): what IODisplay/AppleDisplay
 * and CoreDisplay read through UMFramebuffer::getDDCBlock(). Digital DisplayPort-style input, sRGB, the preferred
 * mode as the first (native) detailed timing, a second mode as another detailed timing, standard timings for the
 * rest, monitor range limits and a monitor name. Timings come from umdisp_mode_timing(), like the driver's.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <string.h>
#include "umdisplay.h"

/* PNP manufacturer id "XUM" (3 x 5 bits, 'A' = 1), product 0x0001 */
#define EDID_MFG(a, b, c) ((uint16_t)((((a) - '@') << 10) | (((b) - '@') << 5) | ((c) - '@')))

static void dtd(uint8_t *d, const struct umdisp_mode *m, uint32_t w_mm, uint32_t h_mm)
{
	struct umdisp_timing t;
	umdisp_mode_timing(m, &t);
	uint32_t pc = (uint32_t)((t.pixel_clock_hz + 5000) / 10000);   /* 10 kHz units */
	if (pc > 0xffff) pc = 0xffff;
	d[0] = (uint8_t)pc;
	d[1] = (uint8_t)(pc >> 8);
	d[2] = (uint8_t)t.hactive;
	d[3] = (uint8_t)t.hblank;
	d[4] = (uint8_t)(((t.hactive >> 8) & 0xf) << 4 | ((t.hblank >> 8) & 0xf));
	d[5] = (uint8_t)t.vactive;
	d[6] = (uint8_t)t.vblank;
	d[7] = (uint8_t)(((t.vactive >> 8) & 0xf) << 4 | ((t.vblank >> 8) & 0xf));
	d[8] = (uint8_t)t.hsync_off;
	d[9] = (uint8_t)t.hsync_width;
	d[10] = (uint8_t)((t.vsync_off & 0xf) << 4 | (t.vsync_width & 0xf));
	d[11] = (uint8_t)(((t.hsync_off >> 8) & 3) << 6 | ((t.hsync_width >> 8) & 3) << 4 |
	                  ((t.vsync_off >> 4) & 3) << 2 | ((t.vsync_width >> 4) & 3));
	d[12] = (uint8_t)w_mm;
	d[13] = (uint8_t)h_mm;
	d[14] = (uint8_t)(((w_mm >> 8) & 0xf) << 4 | ((h_mm >> 8) & 0xf));
	d[15] = d[16] = 0;              /* no border */
	d[17] = 0x1e;                   /* non-interlaced, digital separate sync, +hsync +vsync */
}

static void text_desc(uint8_t *d, uint8_t tag, const char *s)
{
	memset(d, 0, 5);
	d[3] = tag;
	size_t n = strlen(s);
	if (n > 13) n = 13;
	memcpy(d + 5, s, n);
	if (n < 13) {
		d[5 + n] = 0x0a;
		memset(d + 6 + n, 0x20, 12 - n);
	}
}

/* standard timing for a mode, or 0 if it has none (aspect not 16:10/4:3/5:4/16:9, width not 256..2288) */
static uint16_t std_timing(const struct umdisp_mode *m)
{
	uint32_t w = m->width, h = m->height, r = (m->refresh_mhz + 500) / 1000;
	uint32_t asp;
	if (w % 8 || w < 256 || w > 2288 || r < 60 || r > 123) return 0;
	if (h * 16 == w * 10) asp = 0;
	else if (h * 4 == w * 3) asp = 1;
	else if (h * 5 == w * 4) asp = 2;
	else if (h * 16 == w * 9) asp = 3;
	else return 0;
	return (uint16_t)((w / 8 - 31) | (asp << 6 | (r - 60)) << 8);
}

size_t umdisp_edid_build(uint8_t out[128], const struct umdisp_mode *modes, uint32_t nmodes, uint32_t pref,
                         uint32_t w_mm, uint32_t h_mm, const char *name)
{
	memset(out, 0, 128);
	if (!nmodes || pref >= nmodes)
		return 0;
	static const uint8_t hdr[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	memcpy(out, hdr, 8);
	uint16_t mfg = EDID_MFG('X', 'U', 'M');
	out[8] = (uint8_t)(mfg >> 8);   /* big-endian */
	out[9] = (uint8_t)mfg;
	out[10] = 0x01;                 /* product code 0x0001, little-endian */
	out[11] = 0x00;
	out[12] = 0x01;                 /* serial 1 */
	out[16] = 1;                    /* week 1 */
	out[17] = 2026 - 1990;
	out[18] = 1;                    /* EDID 1.4 */
	out[19] = 4;
	out[20] = 0xa5;                 /* digital, 8 bits per primary, DisplayPort */
	out[21] = (uint8_t)((w_mm + 5) / 10);   /* cm */
	out[22] = (uint8_t)((h_mm + 5) / 10);
	out[23] = 120;                  /* gamma 2.2 */
	out[24] = 0x06;                 /* RGB 4:4:4, sRGB default, preferred timing is native */
	static const uint8_t srgb[10] = { 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54 };
	memcpy(out + 25, srgb, 10);
	/* standard timings: every other mode that has one; unused slots 01 01 */
	unsigned ns = 0;
	for (unsigned i = 0; i < 8; i++) { out[38 + 2 * i] = 1; out[39 + 2 * i] = 1; }
	for (uint32_t i = 0; i < nmodes && ns < 8; i++) {
		uint16_t st = i == pref ? 0 : std_timing(&modes[i]);
		if (st) { out[38 + 2 * ns] = (uint8_t)st; out[39 + 2 * ns] = (uint8_t)(st >> 8); ns++; }
	}
	/* descriptors: preferred DTD, second DTD (first non-preferred mode) or dummy, range limits, name */
	dtd(out + 54, &modes[pref], w_mm, h_mm);
	uint32_t second = pref == 0 ? 1 : 0;
	if (second < nmodes)
		dtd(out + 72, &modes[second], w_mm, h_mm);
	else
		out[72 + 3] = 0x10;         /* dummy descriptor */
	uint8_t *r = out + 90;
	uint32_t vmin = 1000, vmax = 0, hmin = 1000, hmax = 0, pmax = 0;
	for (uint32_t i = 0; i < nmodes; i++) {
		struct umdisp_timing t;
		umdisp_mode_timing(&modes[i], &t);
		uint32_t v = (modes[i].refresh_mhz + 500) / 1000;
		uint32_t hk = (uint32_t)(t.pixel_clock_hz / (t.hactive + t.hblank) / 1000);
		uint32_t pm = (uint32_t)((t.pixel_clock_hz + 9999999) / 10000000);
		if (v < vmin) vmin = v;
		if (v > vmax) vmax = v;
		if (hk < hmin) hmin = hk;
		if (hk + 1 > hmax) hmax = hk + 1;
		if (pm > pmax) pmax = pm;
	}
	r[3] = 0xfd;
	r[5] = (uint8_t)(vmin > 1 ? vmin - 1 : 1);
	r[6] = (uint8_t)(vmax + 1 > 255 ? 255 : vmax + 1);
	r[7] = (uint8_t)(hmin > 1 ? hmin - 1 : 1);
	r[8] = (uint8_t)(hmax > 255 ? 255 : hmax);
	r[9] = (uint8_t)(pmax > 255 ? 255 : pmax);
	r[10] = 0x00;                   /* default GTF */
	r[11] = 0x0a;
	memset(r + 12, 0x20, 6);
	text_desc(out + 108, 0xfc, name && *name ? name : "xnu-um");
	out[126] = 0;                   /* no extension blocks */
	uint8_t sum = 0;
	for (int i = 0; i < 127; i++) sum = (uint8_t)(sum + out[i]);
	out[127] = (uint8_t)(0x100 - sum);
	return 128;
}
