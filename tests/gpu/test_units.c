/*
 * Pure-logic unit tests: ring producer PAD/wrap rules, object table, input ring overflow, input scripts, PNG writer,
 * EDID.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../host/backends/gpu/umgpu_internal.h"
#include "../../host/backends/display/umdisplay.h"
#include "../../drivers/UMGPU/user/umgpu_enc.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* reference consumer written from the dev_gpu.h rules */
static int consume(struct umgpu_ring_hdr *h, uint8_t *data, uint32_t *ops, int max)
{
	int n = 0;
	while (h->tail != h->head && n < max) {
		uint32_t off = h->tail & (h->size - 1);
		struct umgpu_rec_hdr *r = (struct umgpu_rec_hdr *)(data + off);
		if (r->size < 8 || (r->size & 7) || r->size > h->size - off)
			return -1;
		if (r->op != UMGPU_OP_PAD)
			ops[n++] = r->op | (r->size << 16);
		h->tail += r->size;
	}
	return n;
}

static void noop(void *c) { (void)c; }
static uint8_t ringmem[256 + 4096];
static void drain(void *c)
{
	uint32_t ops[64];
	struct umgpu_ring_hdr *h = (struct umgpu_ring_hdr *)ringmem;
	int n = consume(h, ringmem + h->data_offset, ops, 64);
	*(int *)c += n;
}

static void test_ring(void)
{
	struct umgpu_ring_hdr *h = (struct umgpu_ring_hdr *)ringmem;
	memset(ringmem, 0, sizeof(ringmem));
	h->size = 4096;
	h->data_offset = 256;
	h->head = h->tail = 0xfffff000u;   /* counters near 2^32: exercise wrap of the free-running indices */
	struct umgpu_ring_prod p;
	umgpu_ring_prod_init(&p, h);
	struct umgpu_stream s = { 0 };
	for (int i = 0; i < 300; i++) {
		uint32_t sz = 8 + (uint32_t)(i * 40) % 1000;
		struct umgpu_rec_hdr *r = umgpu_rec(&s, UMGPU_OP_NOP, sz);
		(void)r;
	}
	int consumed = 0;
	CHECK(umgpu_ring_push_stream(&p, s.buf, s.len, noop, drain, &consumed) == 0, "push");
	drain(&consumed);
	CHECK(consumed == 300, "consumed %d records, want 300", consumed);
	CHECK(h->head == h->tail, "ring drained");
	/* too-large record is rejected */
	struct umgpu_stream big = { 0 };
	umgpu_rec(&big, UMGPU_OP_NOP, 4096);
	CHECK(umgpu_ring_push_stream(&p, big.buf, big.len, noop, drain, &consumed) == -1, "oversized rejected");
	umgpu_stream_free(&s);
	umgpu_stream_free(&big);
}

static void test_objtab(void)
{
	struct objtab t = { 0 };
	enum { N = 5000 };
	for (uint32_t i = 1; i <= N; i++) {
		struct obj *o = calloc(1, sizeof(*o));
		o->id = i * 7919u;
		CHECK(objtab_put(&t, o) == 0, "put %u", i);
	}
	struct obj dup = { .id = 7919u };
	CHECK(objtab_put(&t, &dup) == -DE_EXIST, "duplicate rejected");
	for (uint32_t i = 1; i <= N; i += 2)
		free(objtab_del(&t, i * 7919u));
	int ok = 1;
	for (uint32_t i = 1; i <= N; i++) {
		struct obj *o = objtab_get(&t, i * 7919u);
		if ((i & 1) ? o != NULL : (o == NULL || o->id != i * 7919u))
			ok = 0;
	}
	CHECK(ok && t.n == N / 2, "lookup after delete (n=%u)", t.n);
	CHECK(objtab_get(&t, 0) == NULL && objtab_get(&t, 1) == NULL, "missing ids");
	for (uint32_t i = 0; i < t.cap; i++)
		if (t.v[i] && t.v[i] != (struct obj *)1)
			free(t.v[i]);
	free(t.v);
}

static void test_input(void)
{
	static uint8_t mem[256 + 8 * sizeof(struct umin_event)];
	struct umdev_env env = { mem, sizeof(mem), 0, NULL, -1, 0, 0, NULL, NULL, NULL, -1, 0, 0, NULL };
	struct umin_dev *in;
	CHECK(umin_create(&env, 8, 1, &in) == 0, "umin_create");
	struct umin_shm *s = (struct umin_shm *)mem;
	struct umin_event ev = { .type = UMIN_EV_KEY, .code = (7u << 16) | 4u, .value = 1 };
	int okc = 0;
	for (int i = 0; i < 10; i++)
		okc += umin_push(in, &ev) == 0;
	CHECK(okc == 8 && s->dropped == 2 && s->head == 8, "overflow: ok=%d dropped=%u head=%u", okc, s->dropped, s->head);
	struct umin_event *e = (struct umin_event *)(mem + s->ev_offset);
	CHECK(e[3].code == ((7u << 16) | 4u) && e[3].value == 1, "event content");
	s->tail = 8;
	CHECK(umin_push(in, &ev) == 0 && s->head == 9, "after consume");
	umin_destroy(in);
}

/* inscript.c: script -> events, and the dev_input.h v1.1 abs range */
static void test_inscript(const char *dir)
{
	static uint8_t mem[256 + 64 * sizeof(struct umin_event)];
	struct umdev_env env = { mem, sizeof(mem), 0, NULL, -1, 0, 0, NULL, NULL, NULL, -1, 0, 0, NULL };
	struct umin_dev *in;
	CHECK(umin_create(&env, 64, 1, &in) == 0, "umin_create 64");
	struct umin_shm *s = (struct umin_shm *)mem;
	umin_set_abs_range(in, 1920, 1080);
	CHECK(s->abs_width == 1920 && s->abs_height == 1080 && s->version == 0x00010001u, "abs range / version 1.1");
	char path[4200];
	snprintf(path, sizeof(path), "%.4096s/input.script", dir);
	FILE *f = fopen(path, "w");
	CHECK(f != NULL, "write %s", path);
	if (!f)
		return;
	fputs("# comment\nkey 0x04 1\nkey 4 0\ntype Hi!\n  abs 640 400\nclick 0\nscroll 0 120\nwait 1\nbogus 1\n", f);
	fclose(f);
	unsigned n = 0;
	int r = umin_script_run(in, path, NULL, &n);
	struct umin_event *e = (struct umin_event *)(mem + s->ev_offset);
	/* key(2) + key(2) + "Hi!"(8 + 4 + 8) + abs(2) + click(4) + scroll(2) = 32 events, each command SYNC-terminated */
	CHECK(r == 0 && n == 7 && s->head == 32, "script: rc %d, %u commands, %u events", r, n, s->head);
	CHECK(e[0].type == UMIN_EV_KEY && e[0].code == 0x70004u && e[0].value == 1 && e[1].type == UMIN_EV_SYNC, "key down");
	CHECK(e[4].code == 0x700e1u && e[4].value == 1 && e[6].code == 0x7000bu && e[6].value == 1, "type: shift + h");
	CHECK(e[16].code == 0x700e1u && e[18].code == 0x7001eu && e[18].value == 1, "type: '!' = shift + 1");
	CHECK(e[24].type == UMIN_EV_ABS && e[24].x == 640 && e[24].y == 400, "abs");
	CHECK(e[26].type == UMIN_EV_BUTTON && e[26].value == 1 && e[28].value == 0, "click");
	CHECK(e[30].type == UMIN_EV_SCROLL && e[30].y == 120 && e[31].type == UMIN_EV_SYNC, "scroll");
	CHECK(umin_script_run(in, "/nonexistent/xnu-um.script", NULL, NULL) < 0, "missing script");
	umin_destroy(in);
}

static void test_png(const char *path)
{
	uint32_t px[16 * 8];
	for (int i = 0; i < 16 * 8; i++)
		px[i] = (i % 16 < 8) ? 0x00ff0000u : 0x000000ffu;
	CHECK(umdisp_write_png(path, px, 16, 8, 64, UMDISP_FMT_XRGB8888) == 0, "png write");
}

/* EDID: decoded here field by field, independently of edid.c's encoder */
static void test_edid(void)
{
	static const struct umdisp_mode m[] = {
		{ 1280, 800, 60000, UMDISP_MODE_PREFERRED }, { 1920, 1080, 60000, 0 }, { 1024, 768, 60000, 0 },
	};
	uint8_t e[128];
	CHECK(umdisp_edid_build(e, m, 3, 0, 295, 184, "xnu-um") == 128, "edid size");
	static const uint8_t hdr[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	CHECK(!memcmp(e, hdr, 8), "edid header");
	uint8_t sum = 0;
	for (int i = 0; i < 128; i++) sum = (uint8_t)(sum + e[i]);
	CHECK(sum == 0, "edid checksum");
	CHECK(e[18] == 1 && e[19] == 4, "edid version 1.4");
	uint16_t mfg = (uint16_t)(e[8] << 8 | e[9]);
	char id[4] = { (char)('@' + ((mfg >> 10) & 31)), (char)('@' + ((mfg >> 5) & 31)), (char)('@' + (mfg & 31)), 0 };
	CHECK(!strcmp(id, "XUM"), "edid manufacturer");
	/* descriptor 0: the preferred mode, with the driver's timing */
	const uint8_t *d = e + 54;
	unsigned pc = d[0] | d[1] << 8, ha = d[2] | (d[4] >> 4) << 8, hb = d[3] | (d[4] & 15) << 8;
	unsigned va = d[5] | (d[7] >> 4) << 8, vb = d[6] | (d[7] & 15) << 8;
	struct umdisp_timing t;
	umdisp_mode_timing(&m[0], &t);
	CHECK(ha == 1280 && va == 800 && hb == t.hblank && vb == t.vblank, "edid dtd0 geometry");
	CHECK(pc == (unsigned)((t.pixel_clock_hz + 5000) / 10000), "edid dtd0 pixel clock");
	d = e + 72;
	pc = d[0] | d[1] << 8;
	CHECK((d[2] | (d[4] >> 4) << 8) == 1920 && (d[5] | (d[7] >> 4) << 8) == 1080 && pc == 13853, "edid dtd1 1920x1080 138.53 MHz");
	CHECK(e[90 + 3] == 0xfd && e[108 + 3] == 0xfc && !memcmp(e + 113, "xnu-um\n", 7), "edid range + name descriptors");
	/* standard timings for the non-preferred modes: 1920x1080 (16:9) @60 = 0xd1 0xc0, 1024x768 (4:3) @60 = 0x61 0x40 */
	CHECK(e[38] == 0xd1 && e[39] == 0xc0 && e[40] == 0x61 && e[41] == 0x40 && e[42] == 0x01 && e[43] == 0x01,
	      "edid standard timings 1920x1080, 1024x768");
	CHECK(umdisp_edid_build(e, m, 0, 0, 1, 1, NULL) == 0, "edid without modes");
}

int main(int argc, char **argv)
{
	test_ring();
	test_objtab();
	test_input();
	const char *png = argc > 1 ? argv[1] : "unit.png";
	char dir[4096];
	snprintf(dir, sizeof(dir), "%s", png);
	char *sl = strrchr(dir, '/');
	if (sl)
		*sl = 0;
	else
		snprintf(dir, sizeof(dir), ".");
	test_inscript(dir);
	test_png(png);
	test_edid();
	printf("%s (%d failures)\n", fails ? "FAILED" : "PASSED", fails);
	return fails ? 1 : 0;
}
