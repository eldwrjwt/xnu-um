/*
 * Dependency-free PNG writer (stored/uncompressed deflate blocks) for headless frame dumps. Streams: pixels are
 * read in place (e.g. straight from guest VRAM) one row at a time; no frame-sized buffer.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "umdisplay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t crc_table[256];
static int crc_ready;

static void crc_init(void)
{
	for (uint32_t n = 0; n < 256; n++) {
		uint32_t c = n;
		for (int k = 0; k < 8; k++)
			c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
		crc_table[n] = c;
	}
	crc_ready = 1;
}

static uint32_t crc_update(uint32_t crc, const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++)
		crc = crc_table[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
	return crc;
}

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static int write_chunk(FILE *f, const char type[4], const uint8_t *data, uint32_t len)
{
	uint8_t hdr[8];
	put32(hdr, len);
	memcpy(hdr + 4, type, 4);
	uint32_t crc = crc_update(0xffffffffu, (const uint8_t *)type, 4);
	crc = crc_update(crc, data, len) ^ 0xffffffffu;
	uint8_t tail[4];
	put32(tail, crc);
	if (fwrite(hdr, 1, 8, f) != 8) return -1;
	if (len && fwrite(data, 1, len, f) != len) return -1;
	return fwrite(tail, 1, 4, f) == 4 ? 0 : -1;
}

/* streaming zlib "stored" encoder inside one IDAT chunk: CRC and Adler-32 are updated as bytes go out */
struct pngw {
	FILE *f;
	uint32_t crc, a, b;
	uint64_t raw_left;        /* uncompressed bytes still to come */
	uint32_t blk_left;        /* bytes left in the current stored block */
	uint64_t out;             /* bytes written */
	int err;
};

static void emit(struct pngw *w, const uint8_t *p, size_t n)
{
	w->crc = crc_update(w->crc, p, n);
	if (fwrite(p, 1, n, w->f) != n)
		w->err = 1;
	w->out += n;
}

static void adler(struct pngw *w, const uint8_t *p, size_t n)
{
	uint32_t a = w->a, b = w->b;
	while (n) {
		size_t k = n < 5552 ? n : 5552;   /* zlib NMAX: no overflow before the modulo */
		n -= k;
		while (k--) {
			a += *p++;
			b += a;
		}
		a %= 65521u;
		b %= 65521u;
	}
	w->a = a;
	w->b = b;
}

static void feed(struct pngw *w, const uint8_t *p, size_t n)
{
	while (n) {
		if (!w->blk_left) {
			uint32_t bn = w->raw_left > 65535 ? 65535 : (uint32_t)w->raw_left;
			uint8_t h[5] = { w->raw_left == bn ? 1 : 0, (uint8_t)bn, (uint8_t)(bn >> 8), (uint8_t)~bn, (uint8_t)(~bn >> 8) };
			emit(w, h, 5);
			w->blk_left = bn;
		}
		size_t k = n < w->blk_left ? n : w->blk_left;
		emit(w, p, k);
		adler(w, p, k);
		w->blk_left -= (uint32_t)k;
		w->raw_left -= k;
		p += k;
		n -= k;
	}
}

int umdisp_write_png_rows(const char *path, uint32_t w, uint32_t h, void (*row)(void *ctx, uint32_t y, uint8_t *rgb),
                          void *ctx, uint64_t *out_bytes)
{
	if (!crc_ready)
		crc_init();
	if (!w || !h || w > 16384 || h > 16384)
		return -1;
	uint64_t raw_row = 1 + (uint64_t)w * 3, raw_len = raw_row * h;
	uint64_t nblocks = (raw_len + 65534) / 65535;
	uint64_t z_len = 2 + raw_len + nblocks * 5 + 4;
	if (z_len > 0x7fffffffu)
		return -1;
	uint8_t *line = malloc(raw_row);          /* the only buffer: one converted row */
	FILE *f = line ? fopen(path, "wb") : NULL;
	if (!f) {
		free(line);
		return -1;
	}
	static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	uint8_t ihdr[13];
	put32(ihdr, w); put32(ihdr + 4, h);
	ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
	int rc = (fwrite(sig, 1, 8, f) == 8 && write_chunk(f, "IHDR", ihdr, 13) == 0) ? 0 : -1;
	struct pngw pw = { .f = f, .a = 1, .raw_left = raw_len };
	if (rc == 0) {
		uint8_t hdr[8];
		put32(hdr, (uint32_t)z_len);
		memcpy(hdr + 4, "IDAT", 4);
		if (fwrite(hdr, 1, 8, f) != 8)
			rc = -1;
		pw.crc = crc_update(0xffffffffu, (const uint8_t *)"IDAT", 4);
		static const uint8_t zh[2] = { 0x78, 0x01 };
		emit(&pw, zh, 2);
		for (uint32_t y = 0; y < h && !pw.err; y++) {
			line[0] = 0;   /* filter: none */
			row(ctx, y, line + 1);
			feed(&pw, line, raw_row);
		}
		uint8_t ad[4];
		put32(ad, (pw.b << 16) | pw.a);
		emit(&pw, ad, 4);
		uint8_t tail[4];
		put32(tail, pw.crc ^ 0xffffffffu);
		if (pw.err || fwrite(tail, 1, 4, f) != 4 || write_chunk(f, "IEND", NULL, 0) != 0)
			rc = -1;
	}
	if (fclose(f) != 0)
		rc = -1;
	free(line);
	if (out_bytes)
		*out_bytes = pw.out + 8 + 25 + 12 + 12;
	return rc;
}

struct flat_src { const uint8_t *px; uint32_t w, stride, fmt; };

static void flat_row(void *ctx, uint32_t y, uint8_t *dst)
{
	const struct flat_src *s = ctx;
	const uint8_t *src = s->px + (size_t)y * s->stride;
	for (uint32_t x = 0; x < s->w; x++, src += 4, dst += 3) {
		if (s->fmt == UMDISP_FMT_XBGR8888) {
			dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2];
		} else if (s->fmt == UMDISP_FMT_XRGB2101010) {
			uint32_t v = (uint32_t)src[0] | (uint32_t)src[1] << 8 | (uint32_t)src[2] << 16 | (uint32_t)src[3] << 24;
			dst[0] = (uint8_t)((v >> 22) & 0xff); dst[1] = (uint8_t)((v >> 12) & 0xff); dst[2] = (uint8_t)((v >> 2) & 0xff);
		} else { /* XRGB/ARGB: bytes B,G,R,X */
			dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0];
		}
	}
}

/* pixels: 32-bit little-endian words, layout given by fmt (enum umdisp_format). Writes RGB8, reading pixels in place. */
int umdisp_write_png(const char *path, const void *pixels, uint32_t w, uint32_t h, uint32_t stride,
                     uint32_t fmt)
{
	struct flat_src s = { pixels, w, stride, fmt };
	return umdisp_write_png_rows(path, w, h, flat_row, &s, NULL);
}
