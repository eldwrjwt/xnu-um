/*
 * Unit tests for the UMTL decoder/validator (host-only, no Vulkan). Run: make -C host/backends/metal test
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "umtl_testlib.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define REC(r, o) do { memset(&(r), 0, sizeof(r)); (r).h.op = (o); (r).h.size = sizeof(r); } while (0)
#define EXEC(s, r) umtl_exec((s), &(r), sizeof(r), 0)

static void hello(struct umtl_slot *s)
{
	struct umtl_hello r;
	REC(r, UMTL_OP_HELLO);
	CHECK(EXEC(s, r) == 0);
}

static struct umtl_buffer_create buf(uint32_t h, uint32_t mem, uint64_t off, uint64_t len, uint32_t storage)
{
	struct umtl_buffer_create r;
	REC(r, UMTL_OP_BUFFER_CREATE);
	r.handle = h; r.mem = mem; r.offset = off; r.length = len; r.storage = storage;
	return r;
}

static struct umtl_texture_create tex2d(uint32_t h, uint32_t w, uint32_t ht, uint32_t storage)
{
	struct umtl_texture_create r;
	REC(r, UMTL_OP_TEXTURE_CREATE);
	r.handle = h; r.type = UMTL_TEX_2D; r.pixel_format = 80; r.width = w; r.height = ht; r.depth = 1;
	r.mip_levels = 1; r.array_length = 1; r.sample_count = 1; r.usage = UMTL_USAGE_RENDER_TARGET | UMTL_USAGE_SHADER_READ;
	r.storage = storage;
	if (storage != UMTL_STORAGE_PRIVATE) { r.mem = T_MEM_ID; r.offset = 4096; r.bytes_per_row = w * 4; }
	return r;
}

static void test_basics(void)
{
	struct umtl_slot s;
	CHECK(t_slot(&s, 64u << 20) == 0);
	struct umtl_buffer_create b = buf(1, T_MEM_ID, 0, 4096, UMTL_STORAGE_SHARED);
	CHECK(EXEC(&s, b) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_STATE);   /* HELLO first */
	umtl_slot_fini(&s);

	CHECK(t_slot(&s, 64u << 20) == 0);
	struct umtl_hello hv;
	REC(hv, UMTL_OP_HELLO);
	hv.version_major = 99;
	CHECK(EXEC(&s, hv) == -UMTL_DE_NOTSUP && s.err.detail == UMTL_E_VERSION);
	CHECK(EXEC(&s, b) == -UMTL_DE_NOTSUP);                                     /* sticky */
	umtl_slot_fini(&s);

	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, b) == 0 && tc.created == 1);
	struct umtl_buffer_create dup = buf(1, T_MEM_ID, 0, 4096, UMTL_STORAGE_SHARED);
	CHECK(EXEC(&s, dup) == -UMTL_DE_EXIST);
	umtl_slot_fini(&s);
	CHECK(tc.destroyed == 1);
}

static void test_buffers(void)
{
	struct umtl_slot s;
	struct umtl_buffer_create r;
	const struct { uint32_t mem; uint64_t off, len; uint32_t st; int want; } cases[] = {
		{ T_MEM_ID, 0, T_MEM_SIZE, UMTL_STORAGE_SHARED, 0 },
		{ T_MEM_ID, 1, T_MEM_SIZE, UMTL_STORAGE_SHARED, -UMTL_DE_RANGE },          /* past the object */
		{ T_MEM_ID, ~0ull - 10, 4096, UMTL_STORAGE_SHARED, -UMTL_DE_RANGE },       /* offset overflow */
		{ 99, 0, 4096, UMTL_STORAGE_SHARED, -UMTL_DE_RANGE },                      /* unknown object */
		{ T_RO_ID, 0, 4096, UMTL_STORAGE_SHARED, -UMTL_DE_RANGE },                 /* read-only object */
		{ 0, 0, 4096, UMTL_STORAGE_SHARED, -UMTL_DE_INVAL },                       /* shared needs memory */
		{ T_MEM_ID, 0, 4096, UMTL_STORAGE_PRIVATE, -UMTL_DE_INVAL },               /* private has none */
		{ 0, 0, 8u << 20, UMTL_STORAGE_PRIVATE, 0 },
		{ 0, 0, 64u << 20, UMTL_STORAGE_PRIVATE, -UMTL_DE_NOMEM },                 /* over budget */
		{ T_MEM_ID, 0, 0, UMTL_STORAGE_SHARED, -UMTL_DE_INVAL },                   /* empty */
		{ T_MEM_ID, 0, 4096, 7, -UMTL_DE_INVAL },                                  /* bad storage */
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		CHECK(t_slot(&s, 16u << 20) == 0);
		hello(&s);
		r = buf(5, cases[i].mem, cases[i].off, cases[i].len, cases[i].st);
		int rc = EXEC(&s, r);
		if (rc != cases[i].want)
			fprintf(stderr, "buffer case %zu: rc %d want %d\n", i, rc, cases[i].want);
		CHECK(rc == cases[i].want);
		umtl_slot_fini(&s);
	}
	/* handle index 0 and out of range */
	CHECK(t_slot(&s, 16u << 20) == 0);
	hello(&s);
	r = buf(0, T_MEM_ID, 0, 64, UMTL_STORAGE_SHARED);
	CHECK(EXEC(&s, r) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_HANDLE);
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 16u << 20) == 0);
	hello(&s);
	r = buf(4096, T_MEM_ID, 0, 64, UMTL_STORAGE_SHARED);         /* max_objects is 4096 in t_slot */
	CHECK(EXEC(&s, r) == -UMTL_DE_INVAL);
	umtl_slot_fini(&s);
	/* budget is returned on destroy; generation mismatch is a different object */
	CHECK(t_slot(&s, 16u << 20) == 0);
	hello(&s);
	r = buf(3, 0, 0, 12u << 20, UMTL_STORAGE_PRIVATE);
	CHECK(EXEC(&s, r) == 0);
	struct umtl_destroy d;
	REC(d, UMTL_OP_DESTROY);
	d.handle = 3 | (1u << 20);
	CHECK(EXEC(&s, d) == -UMTL_DE_NOENT);
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 16u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, r) == 0);
	d.handle = 3;
	CHECK(EXEC(&s, d) == 0 && s.private_bytes == 0);
	r.handle = 4 | (2u << 20);
	CHECK(EXEC(&s, r) == 0);
	umtl_slot_fini(&s);
}

static void test_textures_and_pass(void)
{
	struct umtl_slot s;
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	struct umtl_texture_create t = tex2d(10, 64, 32, UMTL_STORAGE_SHARED);
	CHECK(EXEC(&s, t) == 0);
	struct umtl_texture_create bad = tex2d(11, 64, 32, UMTL_STORAGE_SHARED);
	bad.bytes_per_row = 64 * 4 - 4;                                  /* row too short */
	CHECK(EXEC(&s, bad) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_DIMS);
	umtl_slot_fini(&s);

	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	const struct { uint32_t type, w, h, d, layers, mips, samples, fmt, storage; int want; } tc_[] = {
		{ UMTL_TEX_2D, 256, 256, 1, 1, 9, 1, 70, UMTL_STORAGE_PRIVATE, 0 },
		{ UMTL_TEX_2D, 256, 256, 1, 1, 10, 1, 70, UMTL_STORAGE_PRIVATE, -UMTL_DE_INVAL },   /* too many mips */
		{ UMTL_TEX_2D, 0, 256, 1, 1, 1, 1, 70, UMTL_STORAGE_PRIVATE, -UMTL_DE_INVAL },
		{ UMTL_TEX_2D, 16385, 4, 1, 1, 1, 1, 70, UMTL_STORAGE_PRIVATE, -UMTL_DE_INVAL },
		{ UMTL_TEX_2D, 64, 64, 1, 1, 1, 1, 12345, UMTL_STORAGE_PRIVATE, -UMTL_DE_INVAL },   /* format */
		{ UMTL_TEX_CUBE, 64, 32, 1, 1, 1, 1, 70, UMTL_STORAGE_PRIVATE, -UMTL_DE_INVAL },    /* cube not square */
		{ UMTL_TEX_2D_MS, 64, 64, 1, 1, 1, 4, 70, UMTL_STORAGE_PRIVATE, 0 },
		{ UMTL_TEX_2D_MS, 64, 64, 1, 1, 1, 3, 70, UMTL_STORAGE_PRIVATE, -UMTL_DE_INVAL },
		{ UMTL_TEX_2D, 64, 64, 1, 1, 1, 4, 70, UMTL_STORAGE_PRIVATE, -UMTL_DE_INVAL },      /* samples on 2D */
		{ UMTL_TEX_3D, 64, 64, 64, 1, 7, 1, 70, UMTL_STORAGE_PRIVATE, 0 },
		{ UMTL_TEX_2D_ARRAY, 64, 64, 2, 4, 1, 1, 70, UMTL_STORAGE_PRIVATE, -UMTL_DE_INVAL }, /* depth on array */
		{ UMTL_TEX_2D, 8192, 8192, 1, 1, 1, 1, 125, UMTL_STORAGE_PRIVATE, -UMTL_DE_NOMEM }, /* 1 GiB > budget */
	};
	for (size_t i = 0; i < sizeof(tc_) / sizeof(tc_[0]); i++) {
		struct umtl_texture_create r;
		REC(r, UMTL_OP_TEXTURE_CREATE);
		r.handle = 100 + (uint32_t)i; r.type = tc_[i].type; r.width = tc_[i].w; r.height = tc_[i].h;
		r.depth = tc_[i].d; r.array_length = tc_[i].layers; r.mip_levels = tc_[i].mips; r.sample_count = tc_[i].samples;
		r.pixel_format = tc_[i].fmt; r.storage = tc_[i].storage; r.usage = UMTL_USAGE_RENDER_TARGET;
		int rc = EXEC(&s, r);
		if (rc != tc_[i].want)
			fprintf(stderr, "texture case %zu: rc %d want %d\n", i, rc, tc_[i].want);
		CHECK(rc == tc_[i].want);
		if (rc) {          /* errors are sticky: restart the slot */
			umtl_slot_fini(&s);
			CHECK(t_slot(&s, 64u << 20) == 0);
			hello(&s);
		}
	}
	umtl_slot_fini(&s);

	/* a full M2 frame: shared target, clear pass, copy to a shared buffer, commit */
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	t = tex2d(10, 64, 32, UMTL_STORAGE_SHARED);
	CHECK(EXEC(&s, t) == 0);
	struct umtl_buffer_create b = buf(11, T_MEM_ID, 65536, 64 * 32 * 4, UMTL_STORAGE_SHARED);
	CHECK(EXEC(&s, b) == 0);
	struct umtl_render_begin rp;
	REC(rp, UMTL_OP_RENDER_BEGIN);
	rp.ncolor = 1; rp.color[0].texture = 10; rp.color[0].load = UMTL_LOAD_CLEAR; rp.color[0].store = UMTL_STORE_STORE;
	rp.color[0].clear[0] = 1.0f; rp.color[0].clear[3] = 1.0f;
	CHECK(EXEC(&s, rp) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_STATE);      /* outside a command buffer */
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, t) == 0 && EXEC(&s, b) == 0);
	struct umtl_cb_begin cb;
	REC(cb, UMTL_OP_CB_BEGIN);
	cb.cb = 1;
	CHECK(EXEC(&s, cb) == 0);
	CHECK(EXEC(&s, rp) == 0);
	struct umgpu_rec_hdr end = { UMTL_OP_RENDER_END, 0, 8 };
	CHECK(umtl_exec(&s, &end, 8, 0) == 0);
	struct umtl_copy_tex_buf cp;
	REC(cp, UMTL_OP_COPY_TEX_TO_BUF);
	cp.texture = 10; cp.buffer = 11; cp.w = 64; cp.hgt = 32; cp.d = 1; cp.bytes_per_row = 256;
	CHECK(EXEC(&s, cp) == 0);
	struct umtl_cb_commit cm;
	REC(cm, UMTL_OP_CB_COMMIT);
	cm.cb = 1; cm.fence_index = 3; cm.value = 1;
	CHECK(EXEC(&s, cm) == 0);
	CHECK(tc.passes == 1 && tc.copies == 1 && tc.commits == 1 && s.st.commits == 1);
	CHECK(EXEC(&s, cb) == 0);
	CHECK(EXEC(&s, cm) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_FENCE);       /* value must increase */
	umtl_slot_fini(&s);

	/* copy regions that do not fit */
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, t) == 0 && EXEC(&s, b) == 0 && EXEC(&s, cb) == 0);
	cp.y = 1;                                                                     /* 32 rows from y=1 */
	CHECK(EXEC(&s, cp) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_RANGE);
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, t) == 0 && EXEC(&s, b) == 0 && EXEC(&s, cb) == 0);
	cp.y = 0; cp.buffer_offset = 4;                                               /* buffer too small */
	CHECK(EXEC(&s, cp) == -UMTL_DE_RANGE);
	umtl_slot_fini(&s);
	/* render target without RENDER_TARGET usage; same attachment twice; M3 op */
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	t.usage = UMTL_USAGE_SHADER_READ;
	CHECK(EXEC(&s, t) == 0 && EXEC(&s, cb) == 0);
	CHECK(EXEC(&s, rp) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_TYPE);
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	t.usage = UMTL_USAGE_RENDER_TARGET;
	CHECK(EXEC(&s, t) == 0 && EXEC(&s, cb) == 0);
	rp.ncolor = 2; rp.color[1] = rp.color[0];
	CHECK(EXEC(&s, rp) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_EXISTS);
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	struct umgpu_rec_hdr m3 = { 0x007b, 0, 8 };   /* reserved (unassigned inside the shader range) */
	CHECK(umtl_exec(&s, &m3, 8, 0) == -UMTL_DE_NOTSUP);
	umtl_slot_fini(&s);
}

static void test_framing(void)
{
	struct umtl_slot s;
	CHECK(t_slot(&s, 1u << 20) == 0);
	hello(&s);
	uint8_t raw[16] = { 0 };
	struct umgpu_rec_hdr h = { UMTL_OP_NOP, 0, 16 };
	memcpy(raw, &h, 8);
	CHECK(umtl_exec(&s, raw, 8, 0) == -UMTL_DE_INVAL);          /* size field != record length */
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 1u << 20) == 0);
	hello(&s);
	h.size = 12;
	memcpy(raw, &h, 8);
	CHECK(umtl_exec(&s, raw, 12, 0) == -UMTL_DE_INVAL);         /* not a multiple of 8 */
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 1u << 20) == 0);
	hello(&s);
	struct umtl_destroy d;
	REC(d, UMTL_OP_DESTROY);
	d.h.size = 24;
	uint8_t big[24] = { 0 };
	memcpy(big, &d, sizeof(d));
	CHECK(umtl_exec(&s, big, 24, 0) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_SIZE);   /* exact sizes only */
	CHECK(s.err.h.op == UMTL_RESP_ERROR && s.err.op == UMTL_OP_DESTROY);
	umtl_slot_fini(&s);
}

/* variable-size record: head + payload, padded to 8 */
static uint32_t varrec(uint8_t *out, const void *head, uint32_t hl, const void *pay, uint32_t pl)
{
	uint32_t n = (hl + pl + 7) & ~7u;
	memset(out, 0, n);
	memcpy(out, head, hl);
	memcpy(out + hl, pay, pl);
	((struct umgpu_rec_hdr *)(void *)out)->size = n;
	return n;
}

static uint32_t fnrec(uint8_t *out, uint32_t h, uint32_t lib, const char *name)
{
	struct umtl_function_create f;
	REC(f, UMTL_OP_FUNCTION_CREATE);
	f.handle = h; f.library = lib; f.name_len = (uint32_t)strlen(name);
	return varrec(out, &f, sizeof(f), name, f.name_len);
}

static void test_m3(void)
{
	struct umtl_slot s;
	static uint8_t r[8192];
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	struct umtl_library_create l;
	REC(l, UMTL_OP_LIBRARY_CREATE);
	l.handle = 1; l.mem = T_MEM_ID; l.offset = 0; l.length = 0;
	CHECK(EXEC(&s, l) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_RANGE);   /* empty library */
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	l.length = T_MEM_SIZE + 1;
	CHECK(EXEC(&s, l) == -UMTL_DE_RANGE && s.err.detail == UMTL_E_MEM);     /* past the memory object */
	umtl_slot_fini(&s);

	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	l.length = 65536;
	CHECK(EXEC(&s, l) == 0 && tc.libs == 1);
	uint32_t n = fnrec(r, 2, 1, "SimpleColorVertex");
	CHECK(umtl_exec(&s, r, n, 0) == 0 && tc.fns == 1);
	n = fnrec(r, 3, 1, "SimpleColorFragment");
	CHECK(umtl_exec(&s, r, n, 0) == 0 && tc.fns == 2);
	n = fnrec(r, 4, 1, "bad");
	CHECK(umtl_exec(&s, r, n, 0) == 0);
	struct umtl_render_pso_create p;
	REC(p, UMTL_OP_RENDER_PSO_CREATE);
	p.handle = 5; p.cookie = 77; p.vertex_fn = 2; p.fragment_fn = 3; p.ncolor = 1; p.sample_count = 1;
	p.color[0].pixel_format = 80; p.color[0].write_mask = 0xf;
	p.flags = UMTL_PSO_VERTEX_DESC; p.nlayouts = 1; p.nattrs = 2;
	p.layout[0] = (struct umtl_vtx_layout){ 0, 32, 1, 1 };
	p.attr[0] = (struct umtl_vtx_attr){ 1, 29, 16, 0 };
	p.attr[1] = (struct umtl_vtx_attr){ 0, 31, 0, 0 };   /* out of order: the decoder sorts */
	CHECK(EXEC(&s, p) == UMTL_EXEC_RESP_PSO && s.pso_resp.cookie == 77 && s.pso_resp.status == 0 &&
	      s.pso_resp.h.op == UMTL_RESP_PSO && s.pso_resp.h.size == sizeof(struct umtl_resp_pso));
	p.handle = 6; p.vertex_fn = 4;
	CHECK(EXEC(&s, p) == UMTL_EXEC_RESP_PSO && s.pso_resp.status == -45 && !strcmp(s.pso_resp.msg, "refused"));
	/* the library goes away while its functions live: the functions keep it */
	struct umtl_destroy d;
	REC(d, UMTL_OP_DESTROY);
	d.handle = 1;
	CHECK(EXEC(&s, d) == 0);
	int destroyed = tc.destroyed;
	d.handle = 2;
	CHECK(EXEC(&s, d) == 0 && tc.destroyed == destroyed + 1);
	struct umtl_buffer_create vb = buf(10, T_MEM_ID, 0, 4096, UMTL_STORAGE_SHARED);
	struct umtl_texture_create t = tex2d(11, 64, 64, UMTL_STORAGE_PRIVATE);
	struct umtl_cb_begin cb;
	REC(cb, UMTL_OP_CB_BEGIN);
	cb.cb = 1;
	CHECK(EXEC(&s, vb) == 0 && EXEC(&s, t) == 0);
	struct umtl_set_buffer sb;
	REC(sb, UMTL_OP_SET_BUFFER);
	sb.buffer = 10;
	CHECK(EXEC(&s, sb) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_STATE);   /* outside a render pass */
	umtl_slot_fini(&s);
	CHECK(tc.destroyed >= 8);

	/* a full pass */
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, l) == 0);
	n = fnrec(r, 2, 1, "v");
	CHECK(umtl_exec(&s, r, n, 0) == 0);
	p.handle = 5; p.vertex_fn = 2; p.fragment_fn = 0;
	CHECK(EXEC(&s, p) == UMTL_EXEC_RESP_PSO && s.pso_resp.status == 0);
	CHECK(EXEC(&s, vb) == 0 && EXEC(&s, t) == 0 && EXEC(&s, cb) == 0);
	CHECK(EXEC(&s, p) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_STATE);    /* no PSO inside a command buffer */
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, l) == 0 && umtl_exec(&s, r, n, 0) == 0);
	CHECK(EXEC(&s, p) == UMTL_EXEC_RESP_PSO);
	CHECK(EXEC(&s, vb) == 0 && EXEC(&s, t) == 0 && EXEC(&s, cb) == 0);
	struct umtl_render_begin rp;
	REC(rp, UMTL_OP_RENDER_BEGIN);
	rp.ncolor = 1; rp.color[0].texture = 11; rp.color[0].load = UMTL_LOAD_CLEAR; rp.color[0].store = UMTL_STORE_STORE;
	CHECK(EXEC(&s, rp) == 0);
	struct umtl_draw dr;
	REC(dr, UMTL_OP_DRAW);
	dr.primitive = UMTL_PRIM_TRIANGLE; dr.vertex_count = 3; dr.instance_count = 1;
	struct umtl_destroy sp;
	REC(sp, UMTL_OP_SET_RENDER_PSO);
	sp.handle = 5;
	CHECK(EXEC(&s, sp) == 0);
	sb.stage = UMTL_STAGE_VERTEX; sb.index = 0; sb.buffer = 10; sb.offset = 4096;
	CHECK(EXEC(&s, sb) == 0);                                                  /* offset == length is legal */
	struct umtl_set_bytes sy;
	REC(sy, UMTL_OP_SET_BYTES);
	sy.index = 1; sy.length = 64;
	float m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	uint32_t yn = varrec(r, &sy, sizeof(sy), m, sizeof(m));
	CHECK(umtl_exec(&s, r, yn, 0) == 0 && s.st.inline_bytes == 64);
	struct umtl_set_viewport vp;
	REC(vp, UMTL_OP_SET_VIEWPORT);
	vp.w = 64; vp.hgt = 64; vp.zfar = 1;
	CHECK(EXEC(&s, vp) == 0);
	struct umtl_set_scissor sc;
	REC(sc, UMTL_OP_SET_SCISSOR);
	sc.w = 64; sc.hgt = 64;
	CHECK(EXEC(&s, sc) == 0);
	struct umtl_set_raster ra;
	REC(ra, UMTL_OP_SET_RASTER);
	ra.cull = 2; ra.winding = 1;
	CHECK(EXEC(&s, ra) == 0);
	CHECK(EXEC(&s, dr) == 0 && tc.draws == 1 && s.st.draws == 1);
	dr.instance_count = 0;
	CHECK(EXEC(&s, dr) == 0 && tc.draws == 1 && s.st.draws == 2);            /* empty draw: counted, not run */
	/* 0.3: textures, samplers, indexed draws */
	struct umtl_texture_create st = tex2d(12, 16, 16, UMTL_STORAGE_PRIVATE);
	CHECK(EXEC(&s, st) == 0);
	struct umtl_sampler_create smp;
	REC(smp, UMTL_OP_SAMPLER_CREATE);
	smp.handle = 13; smp.max_anisotropy = 1; smp.lod_max = 1000.0f; smp.min_filter = 1; smp.normalized = 1;
	CHECK(EXEC(&s, smp) == 0);
	struct umtl_set_texture stx;
	REC(stx, UMTL_OP_SET_TEXTURE);
	stx.stage = UMTL_STAGE_FRAGMENT; stx.index = 0; stx.object = 12;
	CHECK(EXEC(&s, stx) == 0);
	stx.object = 0;
	CHECK(EXEC(&s, stx) == 0);                                                /* unbind */
	struct umtl_set_sampler ssm;
	REC(ssm, UMTL_OP_SET_SAMPLER);
	ssm.stage = UMTL_STAGE_FRAGMENT; ssm.index = 15; ssm.object = 13;
	CHECK(EXEC(&s, ssm) == 0);
	struct umtl_draw_indexed di;
	REC(di, UMTL_OP_DRAW_INDEXED);
	di.primitive = UMTL_PRIM_TRIANGLE; di.index_type = 0; di.index_buffer = 10; di.index_count = 2048;
	di.instance_count = 1; di.base_vertex = -4;
	CHECK(EXEC(&s, di) == 0 && s.st.draws == 3);                             /* 2048 u16 = the whole buffer */
	di.index_offset = 2;
	CHECK(EXEC(&s, di) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_RANGE);    /* one index past the end */
	umtl_slot_fini(&s);
	/* bad bindings and samplers */
	for (int k = 0; k < 6; k++) {
		CHECK(t_slot(&s, 64u << 20) == 0);
		hello(&s);
		CHECK(EXEC(&s, l) == 0 && umtl_exec(&s, r, fnrec(r, 2, 1, "v"), 0) == 0);
		CHECK(EXEC(&s, p) == UMTL_EXEC_RESP_PSO && EXEC(&s, vb) == 0 && EXEC(&s, t) == 0 && EXEC(&s, st) == 0);
		struct umtl_sampler_create b = smp;
		struct umtl_set_texture x = stx;
		x.object = 12;
		int rc;
		switch (k) {
		case 0: b.mip_filter = 3; rc = EXEC(&s, b); break;
		case 1: b.lod_min = 2; b.lod_max = 1; rc = EXEC(&s, b); break;
		case 2: b.max_anisotropy = 0; rc = EXEC(&s, b); break;
		case 3: CHECK(EXEC(&s, cb) == 0 && EXEC(&s, rp) == 0); x.index = UMTL_MAX_TEXSLOT; rc = EXEC(&s, x); break;
		case 4: CHECK(EXEC(&s, cb) == 0 && EXEC(&s, rp) == 0); x.object = 10; rc = EXEC(&s, x); break;  /* a buffer */
		default: rc = EXEC(&s, x); break;                                       /* outside a pass */
		}
		CHECK(rc < 0);
		umtl_slot_fini(&s);
	}
	/* function constants: valid, a bad type, a nonzero unused byte, a duplicate, a bad name */
	for (int k = 0; k < 5; k++) {
		CHECK(t_slot(&s, 64u << 20) == 0);
		hello(&s);
		CHECK(EXEC(&s, l) == 0);
		struct umtl_function_create f;
		REC(f, UMTL_OP_FUNCTION_CREATE);
		f.handle = 2; f.library = 1; f.name_len = 1; f.nconst = 2;
		struct umtl_fconst fc[2];
		memset(fc, 0, sizeof(fc));
		fc[0].index = 32; fc[0].type = 49; fc[0].value[0] = 1;                  /* UChar */
		fc[1].index = UMTL_FC_NAMED; fc[1].type = 6; fc[1].name_len = 4;        /* Float4 by name */
		memcpy(fc[1].name, "fc_x", 4);
		if (k == 1) fc[0].type = 2;
		if (k == 2) fc[0].value[1] = 1;
		if (k == 3) fc[1] = fc[0];
		if (k == 4) fc[1].name[0] = '9';
		uint8_t pay[8 + sizeof(fc)];
		memset(pay, 0, sizeof(pay));
		pay[0] = 'v';
		memcpy(pay + 8, fc, sizeof(fc));
		memcpy(r, &f, sizeof(f));
		memcpy(r + sizeof(f), pay, sizeof(pay));
		uint32_t fl = (uint32_t)(sizeof(f) + sizeof(pay));
		((struct umgpu_rec_hdr *)(void *)r)->size = fl;
		int rc = umtl_exec(&s, r, fl, 0);
		CHECK(k == 0 ? rc == 0 : rc == -UMTL_DE_INVAL);
		if (k == 0) {
			struct umtl_obj *o = umtl_lookup(&s, 2, UMTL_OBJ_FUNCTION);
			CHECK(o && o->nfc == 2 && o->fc && !strcmp(o->fc[1].name, "fc_x"));
		}
		umtl_slot_fini(&s);
	}
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, l) == 0 && umtl_exec(&s, r, fnrec(r, 2, 1, "v"), 0) == 0 && EXEC(&s, p) == UMTL_EXEC_RESP_PSO);
	CHECK(EXEC(&s, vb) == 0 && EXEC(&s, t) == 0 && EXEC(&s, cb) == 0 && EXEC(&s, rp) == 0 && EXEC(&s, sp) == 0);
	sc.x = 1; sc.w = 64; sc.hgt = 64;
	CHECK(EXEC(&s, sc) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_RANGE);    /* scissor past the target */
	umtl_slot_fini(&s);

	/* draw with no pipeline; pipeline destroyed while bound; bad names and records */
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, l) == 0 && umtl_exec(&s, r, fnrec(r, 2, 1, "v"), 0) == 0 && EXEC(&s, p) == UMTL_EXEC_RESP_PSO);
	CHECK(EXEC(&s, t) == 0 && EXEC(&s, cb) == 0 && EXEC(&s, rp) == 0 && EXEC(&s, sp) == 0);
	d.handle = 5;
	dr.instance_count = 1;
	CHECK(EXEC(&s, d) == 0);
	CHECK(EXEC(&s, dr) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_STATE);
	umtl_slot_fini(&s);
	const char *bad[] = { "a b", "-x", "q\"z", "\x7f" };
	for (int i = 0; i < 4; i++) {
		CHECK(t_slot(&s, 64u << 20) == 0);
		hello(&s);
		CHECK(EXEC(&s, l) == 0);
		CHECK(umtl_exec(&s, r, fnrec(r, 2, 1, bad[i]), 0) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_RANGE);
		umtl_slot_fini(&s);
	}
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, l) == 0);
	n = fnrec(r, 2, 1, "abc");
	((struct umgpu_rec_hdr *)(void *)r)->size = n + 8;                       /* name_len does not match the size */
	CHECK(umtl_exec(&s, r, n + 8, 0) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_SIZE);
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, l) == 0 && umtl_exec(&s, r, fnrec(r, 2, 1, "v"), 0) == 0);
	p.attr[1].index = 1;                                                       /* duplicate attribute index */
	CHECK(EXEC(&s, p) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_RANGE);
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, l) == 0 && umtl_exec(&s, r, fnrec(r, 2, 1, "v"), 0) == 0);
	p.attr[1].index = 0;
	p.color[1].pixel_format = 80;                                              /* past ncolor */
	CHECK(EXEC(&s, p) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_RANGE);
	umtl_slot_fini(&s);
}

/* 0.4: depth/stencil attachments and state */
static struct umtl_texture_create dstex(uint32_t h, uint32_t fmt, uint32_t usage)
{
	struct umtl_texture_create r;
	REC(r, UMTL_OP_TEXTURE_CREATE);
	r.handle = h; r.type = UMTL_TEX_2D; r.pixel_format = fmt; r.width = 64; r.height = 32; r.depth = 1;
	r.mip_levels = 1; r.array_length = 1; r.sample_count = 1; r.usage = usage; r.storage = UMTL_STORAGE_PRIVATE;
	return r;
}

static void ds_slot(struct umtl_slot *s)
{
	CHECK(t_slot(s, 64u << 20) == 0);
	hello(s);
	struct umtl_texture_create c = tex2d(10, 64, 32, UMTL_STORAGE_PRIVATE), d32 = dstex(20, 252, UMTL_USAGE_RENDER_TARGET),
		s8 = dstex(21, 253, UMTL_USAGE_RENDER_TARGET), ds = dstex(22, 260, UMTL_USAGE_RENDER_TARGET),
		d24 = dstex(23, 255, UMTL_USAGE_RENDER_TARGET), d16 = dstex(24, 250, UMTL_USAGE_RENDER_TARGET),
		ro = dstex(25, 252, UMTL_USAGE_SHADER_READ);
	struct umtl_cb_begin cb;
	REC(cb, UMTL_OP_CB_BEGIN);
	cb.cb = 1;
	CHECK(EXEC(s, c) == 0 && EXEC(s, d32) == 0 && EXEC(s, s8) == 0 && EXEC(s, ds) == 0 && EXEC(s, d24) == 0 &&
	      EXEC(s, d16) == 0 && EXEC(s, ro) == 0 && EXEC(s, cb) == 0);
}

static void test_depth_stencil(void)
{
	struct umtl_slot s;
	struct umtl_render_begin rp;
	struct umgpu_rec_hdr end = { UMTL_OP_RENDER_END, 0, 8 };
	REC(rp, UMTL_OP_RENDER_BEGIN);
	rp.ncolor = 1; rp.color[0].texture = 10; rp.color[0].load = UMTL_LOAD_CLEAR; rp.color[0].store = UMTL_STORE_STORE;
	/* a 0.3 record (no depth/stencil fields) still works */
	ds_slot(&s);
	rp.h.size = UMTL_RENDER_BEGIN_03_SIZE;
	CHECK(umtl_exec(&s, &rp, UMTL_RENDER_BEGIN_03_SIZE, 0) == 0 && umtl_exec(&s, &end, 8, 0) == 0);
	rp.h.size = UMTL_RENDER_BEGIN_03_SIZE + 8;
	CHECK(umtl_exec(&s, &rp, UMTL_RENDER_BEGIN_03_SIZE + 8, 0) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_SIZE);
	rp.h.size = sizeof(rp);
	umtl_slot_fini(&s);
	/* valid: depth only; combined D32S8 for both; depth-only pass without color; D24S8, D16 */
	const struct { uint32_t ncolor, dtex, stex; uint16_t slvl; float cd; uint32_t cs; int want; uint32_t det; } c[] = {
		{ 1, 20, 0, 0, 1.0f, 0, 0, 0 },
		{ 1, 22, 22, 0, 0.5f, 255, 0, 0 },
		{ 0, 20, 0, 0, 1.0f, 0, 0, 0 },
		{ 0, 0, 21, 0, 0.0f, 7, 0, 0 },
		{ 1, 23, 23, 0, 1.0f, 1, 0, 0 },
		{ 1, 24, 0, 0, 0.0f, 0, 0, 0 },
		{ 1, 20, 21, 0, 1.0f, 0, 0, 0 },                                     /* separate: accepted (engine choice) */
		{ 0, 0, 0, 0, 0.0f, 0, -UMTL_DE_INVAL, UMTL_E_RANGE },               /* nothing to render to */
		{ 1, 21, 0, 0, 1.0f, 0, -UMTL_DE_INVAL, UMTL_E_TYPE },               /* stencil-only as depth */
		{ 1, 0, 20, 0, 0.0f, 0, -UMTL_DE_INVAL, UMTL_E_TYPE },               /* depth-only as stencil */
		{ 1, 10, 0, 0, 1.0f, 0, -UMTL_DE_INVAL, UMTL_E_TYPE },               /* color as depth */
		{ 1, 25, 0, 0, 1.0f, 0, -UMTL_DE_INVAL, UMTL_E_TYPE },               /* not a render target */
		{ 1, 20, 0, 0, 1.5f, 0, -UMTL_DE_INVAL, UMTL_E_RANGE },              /* clear depth > 1 */
		{ 1, 22, 22, 0, 1.0f, 256, -UMTL_DE_INVAL, UMTL_E_RANGE },           /* clear stencil > 255 */
		{ 1, 22, 22, 1, 1.0f, 0, -UMTL_DE_INVAL, UMTL_E_RANGE },             /* level beyond the texture */
		{ 1, 99, 0, 0, 1.0f, 0, -UMTL_DE_NOENT, UMTL_E_HANDLE },
	};
	for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		ds_slot(&s);
		struct umtl_render_begin r = rp;
		r.ncolor = c[i].ncolor;
		if (c[i].dtex) {
			r.depth.texture = c[i].dtex; r.depth.load = UMTL_LOAD_CLEAR; r.depth.clear_depth = c[i].cd;
		}
		if (c[i].stex) {
			r.stencil.texture = c[i].stex; r.stencil.load = UMTL_LOAD_CLEAR; r.stencil.clear_stencil = c[i].cs;
			r.stencil.level = c[i].slvl;
		}
		int rc = EXEC(&s, r);
		if (rc != c[i].want || (rc && s.err.detail != c[i].det))
			fprintf(stderr, "depth/stencil case %zu: rc %d detail %u, want %d %u\n", i, rc, s.err.detail, c[i].want,
			        c[i].det);
		CHECK(rc == c[i].want && (!rc || s.err.detail == c[i].det));
		umtl_slot_fini(&s);
	}
	/* NaN clear depth; stray fields on an unused attachment */
	ds_slot(&s);
	struct umtl_render_begin r = rp;
	r.depth.texture = 20;
	r.depth.clear_depth = 0.0f / 0.0f;
	CHECK(EXEC(&s, r) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_RANGE);
	umtl_slot_fini(&s);
	ds_slot(&s);
	r = rp;
	r.stencil.load = UMTL_LOAD_CLEAR;
	CHECK(EXEC(&s, r) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_STATE);
	umtl_slot_fini(&s);
	/* SET_DEPTH_STENCIL: only inside a pass; enums checked */
	struct umtl_set_depth_stencil st;
	REC(st, UMTL_OP_SET_DEPTH_STENCIL);
	st.depth_compare = 1; st.depth_write = 1; st.ref_front = 3; st.ref_back = 4;
	st.front.compare = 3; st.front.pass = 2; st.front.read_mask = 0xff; st.front.write_mask = 0xf; st.front.enabled = 1;
	ds_slot(&s);
	CHECK(EXEC(&s, st) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_STATE);
	umtl_slot_fini(&s);
	for (int k = 0; k < 6; k++) {
		ds_slot(&s);
		r = rp;
		r.depth.texture = 22; r.stencil.texture = 22;
		CHECK(EXEC(&s, r) == 0);
		struct umtl_set_depth_stencil b = st;
		if (k == 1) b.depth_compare = 8;
		if (k == 2) b.ref_back = 256;
		if (k == 3) b.back.fail = 8;
		if (k == 4) b.front.enabled = 2;
		if (k == 5) b._pad = 1;
		int rc = EXEC(&s, b);
		CHECK(k == 0 ? rc == 0 : rc == -UMTL_DE_INVAL && s.err.detail == UMTL_E_ENUM);
		if (!k)
			CHECK(umtl_exec(&s, &end, 8, 0) == 0);
		umtl_slot_fini(&s);
	}
}

/* 0.5: compute pipelines, compute passes, stage-2 bindings and dispatches */
static struct umtl_compute_pso_create cpso(uint32_t h, uint32_t fn, uint32_t max_threads)
{
	struct umtl_compute_pso_create r;
	REC(r, UMTL_OP_COMPUTE_PSO_CREATE);
	r.handle = h; r.cookie = 100 + h; r.function = fn; r.max_threads = max_threads;
	return r;
}

static struct umtl_dispatch disp(uint32_t gx, uint32_t gy, uint32_t gz, uint32_t tx, uint32_t ty, uint32_t tz)
{
	struct umtl_dispatch r;
	REC(r, UMTL_OP_DISPATCH);
	r.groups[0] = gx; r.groups[1] = gy; r.groups[2] = gz; r.tg[0] = tx; r.tg[1] = ty; r.tg[2] = tz;
	return r;
}

/* a slot with library 1, kernels 2 ("k") and 3 ("bad"), compute pipelines 5 (device limit) and 6 (64 threads),
   render pipeline 7, shared buffer 8, texture 9; pass >= 0: an open command buffer; pass 1: inside a compute pass
   with 5 bound */
static void c_slot(struct umtl_slot *s, int pass)
{
	static uint8_t r[512];
	CHECK(t_slot(s, 64u << 20) == 0);
	hello(s);
	struct umtl_library_create l;
	REC(l, UMTL_OP_LIBRARY_CREATE);
	l.handle = 1; l.mem = T_MEM_ID; l.length = 65536;
	CHECK(EXEC(s, l) == 0);
	uint32_t n = fnrec(r, 2, 1, "k");
	CHECK(umtl_exec(s, r, n, 0) == 0);
	n = fnrec(r, 3, 1, "bad");
	CHECK(umtl_exec(s, r, n, 0) == 0);
	struct umtl_compute_pso_create c5 = cpso(5, 2, 0), c6 = cpso(6, 2, 64);
	CHECK(EXEC(s, c5) == UMTL_EXEC_RESP_PSO && s->pso_resp.cookie == 105 && s->pso_resp.status == 0 &&
	      s->pso_resp.handle == 5);
	CHECK(EXEC(s, c6) == UMTL_EXEC_RESP_PSO && s->pso_resp.status == 0);
	struct umtl_render_pso_create p;
	REC(p, UMTL_OP_RENDER_PSO_CREATE);
	p.handle = 7; p.cookie = 7; p.vertex_fn = 2; p.ncolor = 1; p.sample_count = 1; p.color[0].pixel_format = 80;
	p.color[0].write_mask = 0xf;
	CHECK(EXEC(s, p) == UMTL_EXEC_RESP_PSO);
	struct umtl_buffer_create b = buf(8, T_MEM_ID, 0, 4096, UMTL_STORAGE_SHARED);
	struct umtl_texture_create t = tex2d(9, 16, 16, UMTL_STORAGE_PRIVATE);
	struct umtl_cb_begin cb;
	REC(cb, UMTL_OP_CB_BEGIN);
	cb.cb = 1;
	CHECK(EXEC(s, b) == 0 && EXEC(s, t) == 0);
	if (pass >= 0)
		CHECK(EXEC(s, cb) == 0);
	if (pass > 0) {
		struct umgpu_rec_hdr beg = { UMTL_OP_COMPUTE_BEGIN, 0, 8 };
		struct umtl_destroy sp;
		REC(sp, UMTL_OP_SET_COMPUTE_PSO);
		sp.handle = 5;
		CHECK(umtl_exec(s, &beg, 8, 0) == 0 && EXEC(s, sp) == 0 && s->in_compute && s->cur_cpso);
	}
}

/* in a fresh slot (see c_slot), one record must fail with detail */
#define C_FAIL(pass, rec, len, det) do { struct umtl_slot s_; c_slot(&s_, (pass)); \
	CHECK(umtl_exec(&s_, (rec), (len), 0) < 0 && s_.err.detail == (det)); umtl_slot_fini(&s_); } while (0)
#define C_OK(pass, rec, len) do { struct umtl_slot s_; c_slot(&s_, (pass)); \
	CHECK(umtl_exec(&s_, (rec), (len), 0) == 0); umtl_slot_fini(&s_); } while (0)

static void test_compute(void)
{
	struct umtl_slot s;
	static uint8_t big[64];
	struct umgpu_rec_hdr beg = { UMTL_OP_COMPUTE_BEGIN, 0, 8 }, end = { UMTL_OP_COMPUTE_END, 0, 8 },
		rend = { UMTL_OP_RENDER_END, 0, 8 };

	/* the happy path: create, pass, bind, bytes, dispatchThreadgroups and dispatchThreads, end, commit */
	c_slot(&s, 1);
	CHECK(tc.cpsos == 2 && tc.cpasses == 1);
	struct umtl_set_buffer sb;
	REC(sb, UMTL_OP_SET_BUFFER);
	sb.stage = UMTL_STAGE_COMPUTE; sb.index = 0; sb.buffer = 8; sb.offset = 16;
	CHECK(EXEC(&s, sb) == 0);
	struct { struct umtl_set_bytes h; uint8_t b[8]; } sy;
	memset(&sy, 0, sizeof(sy));
	sy.h.h.op = UMTL_OP_SET_BYTES; sy.h.h.size = sizeof(sy); sy.h.stage = UMTL_STAGE_COMPUTE; sy.h.index = 1; sy.h.length = 8;
	CHECK(umtl_exec(&s, &sy, sizeof(sy), 0) == 0);
	struct umtl_set_texture st;
	REC(st, UMTL_OP_SET_TEXTURE);
	st.stage = UMTL_STAGE_COMPUTE; st.index = 0; st.object = 9;
	CHECK(EXEC(&s, st) == 0);
	struct umtl_dispatch d = disp(4, 1, 1, 64, 1, 1);
	uint64_t draws = s.st.draws;
	CHECK(EXEC(&s, d) == 0 && tc.dispatches == 1 && s.st.draws == draws + 1);
	d = disp(4, 2, 1, 64, 4, 1);
	d.grid[0] = 250; d.grid[1] = 5; d.grid[2] = 1;   /* ragged: ceil(250/64) = 4, ceil(5/4) = 2 */
	CHECK(EXEC(&s, d) == 0 && tc.dispatches == 2);
	d = disp(1, 1, 1, 1024, 1, 1);                   /* the device limit when the pipeline asked for none */
	d.threadgroup_mem = UMTL_MAX_TG_MEM;
	CHECK(EXEC(&s, d) == 0);
	d = disp(1u << 15, 1u << 15, 1, 1, 1, 1);        /* 2^30 groups: the bound itself */
	CHECK(EXEC(&s, d) == 0);
	CHECK(umtl_exec(&s, &end, 8, 0) == 0 && !s.in_compute && !s.cur_cpso);
	/* a second pass starts with no pipeline bound */
	CHECK(umtl_exec(&s, &beg, 8, 0) == 0);
	d = disp(1, 1, 1, 1, 1, 1);
	CHECK(EXEC(&s, d) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_STATE);
	umtl_slot_fini(&s);

	/* a refused kernel is the answer's status, never a slot error */
	c_slot(&s, -1);
	struct umtl_compute_pso_create c = cpso(10, 3, 0);
	CHECK(EXEC(&s, c) == UMTL_EXEC_RESP_PSO && s.pso_resp.status == -45 && !strcmp(s.pso_resp.msg, "refused") &&
	      !s.error);
	umtl_slot_fini(&s);

	/* sizes */
	struct umtl_compute_pso_create cc = cpso(10, 2, 0);
	cc.h.size = sizeof(cc) - 8;
	C_FAIL(-1, &cc, sizeof(cc) - 8, UMTL_E_SIZE);
	memset(big, 0, sizeof(big));
	((struct umgpu_rec_hdr *)big)->op = UMTL_OP_COMPUTE_BEGIN; ((struct umgpu_rec_hdr *)big)->size = 16;
	C_FAIL(0, big, 16, UMTL_E_SIZE);
	((struct umgpu_rec_hdr *)big)->op = UMTL_OP_COMPUTE_END;
	C_FAIL(1, big, 16, UMTL_E_SIZE);
	((struct umgpu_rec_hdr *)big)->op = UMTL_OP_SET_COMPUTE_PSO; ((struct umgpu_rec_hdr *)big)->size = 8;
	C_FAIL(1, big, 8, UMTL_E_SIZE);
	d = disp(1, 1, 1, 1, 1, 1);
	d.h.size = sizeof(d) + 8;
	memcpy(big, &d, sizeof(d));
	C_FAIL(1, big, sizeof(d) + 8, UMTL_E_SIZE);
	d.h.size = sizeof(d) - 8;
	C_FAIL(1, &d, sizeof(d) - 8, UMTL_E_SIZE);

	/* states */
	cc = cpso(10, 2, 0);
	C_FAIL(1, &cc, sizeof(cc), UMTL_E_STATE);                  /* a device object: not inside a command buffer */
	C_FAIL(1, &beg, 8, UMTL_E_STATE);                          /* nested compute pass */
	C_FAIL(0, &end, 8, UMTL_E_STATE);                          /* no pass */
	{
		struct umtl_slot s2;                               /* no command buffer */
		CHECK(t_slot(&s2, 1u << 20) == 0);
		hello(&s2);
		CHECK(umtl_exec(&s2, &beg, 8, 0) == -UMTL_DE_INVAL && s2.err.detail == UMTL_E_STATE);
		umtl_slot_fini(&s2);
		/* inside a render pass */
		c_slot(&s2, 0);
		struct umtl_render_begin rp;
		REC(rp, UMTL_OP_RENDER_BEGIN);
		rp.ncolor = 1; rp.color[0].texture = 9; rp.color[0].load = UMTL_LOAD_CLEAR; rp.color[0].store = UMTL_STORE_STORE;
		CHECK(EXEC(&s2, rp) == 0);
		st.stage = UMTL_STAGE_COMPUTE;                     /* stage 2 outside a compute pass */
		CHECK(EXEC(&s2, st) == -UMTL_DE_INVAL && s2.err.detail == UMTL_E_STATE);
		umtl_slot_fini(&s2);
		c_slot(&s2, 0);
		CHECK(EXEC(&s2, rp) == 0 && umtl_exec(&s2, &beg, 8, 0) == -UMTL_DE_INVAL && s2.err.detail == UMTL_E_STATE);
		umtl_slot_fini(&s2);
		c_slot(&s2, 0);
		CHECK(EXEC(&s2, rp) == 0 && umtl_exec(&s2, &rend, 8, 0) == 0 && umtl_exec(&s2, &beg, 8, 0) == 0);
		CHECK(umtl_exec(&s2, &end, 8, 0) == 0 && umtl_exec(&s2, &end, 8, 0) == -UMTL_DE_INVAL);
		umtl_slot_fini(&s2);
		/* a render pass inside a compute pass */
		c_slot(&s2, 1);
		CHECK(EXEC(&s2, rp) == -UMTL_DE_INVAL && s2.err.detail == UMTL_E_STATE);
		umtl_slot_fini(&s2);
	}
	struct umtl_destroy sp;
	REC(sp, UMTL_OP_SET_COMPUTE_PSO);
	sp.handle = 5;
	C_FAIL(0, &sp, sizeof(sp), UMTL_E_STATE);                  /* outside a pass */
	d = disp(1, 1, 1, 1, 1, 1);
	C_FAIL(0, &d, sizeof(d), UMTL_E_STATE);
	sb.stage = UMTL_STAGE_COMPUTE;
	C_FAIL(0, &sb, sizeof(sb), UMTL_E_STATE);                  /* stage 2 outside a compute pass */
	sb.stage = UMTL_STAGE_VERTEX;
	C_FAIL(1, &sb, sizeof(sb), UMTL_E_STATE);                  /* stage 0 inside a compute pass */
	sb.stage = UMTL_STAGE_FRAGMENT;
	C_FAIL(1, &sb, sizeof(sb), UMTL_E_STATE);
	sb.stage = 3;
	C_FAIL(1, &sb, sizeof(sb), UMTL_E_RANGE);
	sy.h.stage = UMTL_STAGE_VERTEX;
	C_FAIL(1, &sy, sizeof(sy), UMTL_E_STATE);
	st.stage = UMTL_STAGE_FRAGMENT;
	C_FAIL(1, &st, sizeof(st), UMTL_E_STATE);
	st.stage = UMTL_STAGE_COMPUTE;
	C_OK(1, &st, sizeof(st));
	struct umtl_set_viewport vp;
	REC(vp, UMTL_OP_SET_VIEWPORT);
	vp.w = 16; vp.hgt = 16; vp.zfar = 1;
	C_FAIL(1, &vp, sizeof(vp), UMTL_E_STATE);                  /* render state inside a compute pass */
	struct umtl_fill_buffer fb;
	REC(fb, UMTL_OP_FILL_BUFFER);
	fb.buffer = 8; fb.size = 16;
	C_OK(0, &fb, sizeof(fb));
	C_FAIL(1, &fb, sizeof(fb), UMTL_E_STATE);                  /* blits inside a compute pass */
	struct umtl_copy_buffer cpb;
	REC(cpb, UMTL_OP_COPY_BUFFER);
	cpb.src = 8; cpb.dst = 8; cpb.dst_offset = 64; cpb.size = 16;
	C_FAIL(1, &cpb, sizeof(cpb), UMTL_E_STATE);
	struct umtl_cb_commit cm;
	REC(cm, UMTL_OP_CB_COMMIT);
	cm.cb = 1; cm.value = 1;
	C_FAIL(1, &cm, sizeof(cm), UMTL_E_STATE);                  /* commit with the pass open */
	struct umtl_draw dr;
	REC(dr, UMTL_OP_DRAW);
	dr.vertex_count = 3; dr.instance_count = 1;
	C_FAIL(1, &dr, sizeof(dr), UMTL_E_STATE);

	/* bad fields */
	cc = cpso(10, 2, 0);
	cc.flags = 1;
	C_FAIL(-1, &cc, sizeof(cc), UMTL_E_RANGE);
	cc.flags = 0; cc._pad = 1;
	C_FAIL(-1, &cc, sizeof(cc), UMTL_E_RANGE);
	cc._pad = 0; cc.max_threads = 1025;
	C_FAIL(-1, &cc, sizeof(cc), UMTL_E_RANGE);
	cc.max_threads = 0; cc.function = 7;                       /* a render pipeline is not a function */
	C_FAIL(-1, &cc, sizeof(cc), UMTL_E_HANDLE);
	cc.function = 99;
	C_FAIL(-1, &cc, sizeof(cc), UMTL_E_HANDLE);
	cc = cpso(5, 2, 0);                                        /* the handle is taken */
	C_FAIL(-1, &cc, sizeof(cc), UMTL_E_EXISTS);
	sp.handle = 7;                                             /* a render pipeline */
	C_FAIL(1, &sp, sizeof(sp), UMTL_E_HANDLE);
	sp.handle = 2;
	C_FAIL(1, &sp, sizeof(sp), UMTL_E_HANDLE);
	sp.handle = 5; sp._pad = 1;
	C_FAIL(1, &sp, sizeof(sp), UMTL_E_HANDLE);
	sp._pad = 0;
	{
		struct umtl_slot s2;                               /* SET_RENDER_PSO does not take a compute pipeline */
		c_slot(&s2, 0);
		struct umtl_render_begin rp;
		REC(rp, UMTL_OP_RENDER_BEGIN);
		rp.ncolor = 1; rp.color[0].texture = 9; rp.color[0].load = UMTL_LOAD_CLEAR; rp.color[0].store = UMTL_STORE_STORE;
		struct umtl_destroy srp;
		REC(srp, UMTL_OP_SET_RENDER_PSO);
		srp.handle = 5;
		CHECK(EXEC(&s2, rp) == 0 && EXEC(&s2, srp) == -UMTL_DE_NOENT && s2.err.detail == UMTL_E_HANDLE);
		umtl_slot_fini(&s2);
		/* destroying the bound pipeline unbinds it (the engine defers the free) */
		c_slot(&s2, 1);
		struct umtl_destroy de;
		REC(de, UMTL_OP_DESTROY);
		de.handle = 5;
		CHECK(EXEC(&s2, de) == 0 && !s2.cur_cpso);
		d = disp(1, 1, 1, 1, 1, 1);
		CHECK(EXEC(&s2, d) == -UMTL_DE_INVAL && s2.err.detail == UMTL_E_STATE);
		umtl_slot_fini(&s2);
		/* a pipeline that asked for 64 threads */
		c_slot(&s2, 1);
		sp.handle = 6;
		d = disp(1, 1, 1, 64, 1, 1);
		CHECK(EXEC(&s2, sp) == 0 && EXEC(&s2, d) == 0);
		d = disp(1, 1, 1, 8, 9, 1);
		CHECK(EXEC(&s2, d) == -UMTL_DE_INVAL && s2.err.detail == UMTL_E_LIMIT);
		umtl_slot_fini(&s2);
	}
	static const uint32_t bad[][10] = {        /* groups[3], tg[3], grid[3], threadgroup_mem; detail in the comment */
		{ 0, 1, 1, 1, 1, 1, 0, 0, 0, 0 },                 /* RANGE: zero groups */
		{ 1, 1, 0, 1, 1, 1, 0, 0, 0, 0 },
		{ 1, 1, 1, 0, 1, 1, 0, 0, 0, 0 },                 /* zero threads */
		{ 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 },
		{ 1, 1, 1, 1025, 1, 1, 0, 0, 0, 0 },              /* an axis past 1024 */
		{ 4, 1, 1, 64, 1, 1, 256, 1, 0, 0 },              /* grid partly zero */
		{ 4, 1, 1, 64, 1, 1, 0, 0, 1, 0 },
		{ 3, 1, 1, 64, 1, 1, 256, 1, 1, 0 },              /* groups != ceil(grid / tg) */
		{ 5, 1, 1, 64, 1, 1, 256, 1, 1, 0 },
		{ 4, 1, 1, 64, 1, 1, 193, 1, 2, 0 },              /* ceil(193/64) = 4 ok, but z: ceil(2/1) = 2 != 1 */
		{ 1, 1, 1, 1, 1, 1, 0xffffffffu, 1, 1, 0 },
	};
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		d = disp(bad[i][0], bad[i][1], bad[i][2], bad[i][3], bad[i][4], bad[i][5]);
		d.grid[0] = bad[i][6]; d.grid[1] = bad[i][7]; d.grid[2] = bad[i][8]; d.threadgroup_mem = bad[i][9];
		C_FAIL(1, &d, sizeof(d), UMTL_E_RANGE);
	}
	static const uint32_t lim[][10] = {
		{ 1, 1, 1, 32, 32, 2, 0, 0, 0, 0 },               /* LIMIT: 2048 threads */
		{ 1, 1, 1, 1024, 1024, 1024, 0, 0, 0, 0 },        /* 2^30 threads: no overflow */
		{ 1, 1, 1, 1, 1, 1, 0, 0, 0, UMTL_MAX_TG_MEM + 1 },
		{ 1u << 15, 1u << 15, 2, 1, 1, 1, 0, 0, 0, 0 },   /* 2^31 groups */
		{ 0xffffffffu, 0xffffffffu, 0xffffffffu, 1, 1, 1, 0, 0, 0, 0 },
	};
	for (unsigned i = 0; i < sizeof(lim) / sizeof(lim[0]); i++) {
		d = disp(lim[i][0], lim[i][1], lim[i][2], lim[i][3], lim[i][4], lim[i][5]);
		d.grid[0] = lim[i][6]; d.grid[1] = lim[i][7]; d.grid[2] = lim[i][8]; d.threadgroup_mem = lim[i][9];
		C_FAIL(1, &d, sizeof(d), UMTL_E_LIMIT);
	}
	/* dispatchThreads at the 32-bit edge: ceil(0xffffffff / 1024) groups, no overflow */
	d = disp(4194304, 1, 1, 1024, 1, 1);
	d.grid[0] = 0xffffffffu; d.grid[1] = 1; d.grid[2] = 1;
	C_OK(1, &d, sizeof(d));
}

/* 0.6: FUNCTION_CREATE with flags (and the specializedName after the constants) */
static uint32_t fnrec_as(uint8_t *out, uint32_t h, uint32_t lib, const char *name, uint16_t flags, const char *as,
                         uint32_t as_len_field, uint32_t zero_word)
{
	struct umtl_function_create f;
	REC(f, UMTL_OP_FUNCTION_CREATE);
	f.handle = h; f.library = lib; f.name_len = (uint32_t)strlen(name); f.flags = flags;
	uint32_t at = (uint32_t)((sizeof(f) + f.name_len + 7) & ~7u), n = at;
	memset(out, 0, 1024);
	memcpy(out, &f, sizeof(f));
	memcpy(out + sizeof(f), name, f.name_len);
	if (as) {
		uint32_t al = (uint32_t)strlen(as);
		memcpy(out + at, &as_len_field, 4);
		memcpy(out + at + 4, &zero_word, 4);
		memcpy(out + at + 8, as, al);
		n = at + ((8 + al + 7) & ~7u);
	}
	((struct umgpu_rec_hdr *)(void *)out)->size = n;
	return n;
}

/* 0.6: PSO_LINKS of pso with n entries (fn, stage, list) */
static uint32_t linksrec(uint8_t *out, uint32_t pso, uint32_t n, const uint32_t (*e)[3])
{
	struct umtl_pso_links r;
	REC(r, UMTL_OP_PSO_LINKS);
	r.pso = pso; r.n = n;
	uint32_t len = (uint32_t)(sizeof(r) + n * sizeof(struct umtl_link));
	r.h.size = len;
	memcpy(out, &r, sizeof(r));
	for (uint32_t i = 0; i < n; i++) {
		struct umtl_link l = { e[i][0], (uint8_t)e[i][1], (uint8_t)e[i][2], 0 };
		memcpy(out + sizeof(r) + i * sizeof(l), &l, sizeof(l));
	}
	return len;
}

/* a slot with library 1, functions 2 "v", 3 "f", 4 "lk_a" (specialized, as "custom_fn"), 5 "lk_b" */
static void l_slot(struct umtl_slot *s)
{
	static uint8_t r[1024];
	CHECK(t_slot(s, 64u << 20) == 0);
	hello(s);
	struct umtl_library_create l;
	REC(l, UMTL_OP_LIBRARY_CREATE);
	l.handle = 1; l.mem = T_MEM_ID; l.length = 65536;
	CHECK(EXEC(s, l) == 0);
	uint32_t n = fnrec(r, 2, 1, "v");
	CHECK(umtl_exec(s, r, n, 0) == 0);
	n = fnrec(r, 3, 1, "f");
	CHECK(umtl_exec(s, r, n, 0) == 0);
	n = fnrec_as(r, 4, 1, "lk_a", UMTL_FN_SPECIALIZED | UMTL_FN_AS_NAME, "custom_fn", 9, 0);
	CHECK(umtl_exec(s, r, n, 0) == 0);
	n = fnrec(r, 5, 1, "lk_b");
	CHECK(umtl_exec(s, r, n, 0) == 0);
}

static struct umtl_render_pso_create l_pso(uint32_t h)
{
	struct umtl_render_pso_create p;
	REC(p, UMTL_OP_RENDER_PSO_CREATE);
	p.handle = h; p.cookie = h; p.vertex_fn = 2; p.fragment_fn = 3; p.ncolor = 1; p.sample_count = 1;
	p.color[0].pixel_format = 80; p.color[0].write_mask = 0xf;
	return p;
}

static void test_links(void)
{
	struct umtl_slot s;
	static uint8_t r[1024];
	const uint32_t F = UMTL_LINK_FUNCTIONS, P = UMTL_LINK_PRIVATE, B = UMTL_LINK_BINARY;
	const uint32_t VS = UMTL_STAGE_VERTEX, FS = UMTL_STAGE_FRAGMENT, CS = UMTL_STAGE_COMPUTE;

	/* function flags: the specialized name is kept; SPECIALIZED alone has no tail */
	l_slot(&s);
	struct umtl_obj *f4 = umtl_lookup(&s, 4, UMTL_OBJ_FUNCTION);
	CHECK(f4 && f4->as_name && !strcmp(f4->as_name, "custom_fn") &&
	      f4->fn_flags == (UMTL_FN_SPECIALIZED | UMTL_FN_AS_NAME));
	uint32_t n = fnrec_as(r, 6, 1, "sp", UMTL_FN_SPECIALIZED, NULL, 0, 0);
	CHECK(umtl_exec(&s, r, n, 0) == 0 && umtl_lookup(&s, 6, UMTL_OBJ_FUNCTION)->as_name == NULL);
	/* render: links in both stages and lists (binary is the engine's refusal, not the decoder's) */
	const uint32_t ok3[4][3] = { { 4, FS, F }, { 5, FS, P }, { 4, VS, F }, { 5, FS, B } };
	n = linksrec(r, 10, 4, ok3);
	CHECK(umtl_exec(&s, r, n, 0) == 0 && s.links.n == 4);
	struct umtl_render_pso_create p = l_pso(10);
	CHECK(EXEC(&s, p) == UMTL_EXEC_RESP_PSO && tc.links == 1 && tc.linked == 4 && s.links.n == 0);
	p = l_pso(11);
	CHECK(EXEC(&s, p) == UMTL_EXEC_RESP_PSO && tc.links == 1 && tc.linked == 0);   /* no links: none passed */
	/* compute */
	const uint32_t okc[1][3] = { { 4, CS, F } };
	n = linksrec(r, 12, 1, okc);
	struct umtl_compute_pso_create c = cpso(12, 2, 0);
	CHECK(umtl_exec(&s, r, n, 0) == 0 && EXEC(&s, c) == UMTL_EXEC_RESP_PSO && tc.links == 2 && tc.linked == 1);
	/* the functions may go once the pipeline exists */
	struct umtl_destroy de;
	REC(de, UMTL_OP_DESTROY);
	de.handle = 4;
	CHECK(EXEC(&s, de) == 0 && !s.error);
	umtl_slot_fini(&s);

	/* function flags: refused */
	for (int k = 0; k < 6; k++) {
		l_slot(&s);
		uint32_t det = UMTL_E_SIZE;
		switch (k) {
		case 0: n = fnrec_as(r, 6, 1, "x", 4, NULL, 0, 0); det = UMTL_E_RANGE; break;          /* unknown flag */
		case 1: n = fnrec_as(r, 6, 1, "x", UMTL_FN_AS_NAME, NULL, 0, 0); break;                /* no tail */
		case 2: n = fnrec_as(r, 6, 1, "x", UMTL_FN_AS_NAME, "y", 0, 0); break;                 /* as_len 0 */
		case 3: n = fnrec_as(r, 6, 1, "x", UMTL_FN_AS_NAME, "yy", 9, 0); break;                /* as_len past it */
		case 4: n = fnrec_as(r, 6, 1, "x", UMTL_FN_AS_NAME, "y", 1, 7); det = UMTL_E_RANGE; break;   /* word 2 */
		default: n = fnrec_as(r, 6, 1, "x", UMTL_FN_AS_NAME, "a\"b", 3, 0); det = UMTL_E_RANGE; break;
		}
		CHECK(umtl_exec(&s, r, n, 0) == -UMTL_DE_INVAL && s.err.detail == det);
		umtl_slot_fini(&s);
	}
	/* links: refused (each in a fresh slot) */
	struct umtl_cb_begin cb;
	REC(cb, UMTL_OP_CB_BEGIN);
	cb.cb = 1;
	for (int k = 0; k < 14; k++) {
		l_slot(&s);
		const uint32_t one[1][3] = { { 4, FS, F } };
		uint32_t det = UMTL_E_STATE;
		int rc;
		n = linksrec(r, 10, 1, one);
		p = l_pso(10);
		switch (k) {
		case 0: {   /* anything between the links and their create */
			struct umgpu_rec_hdr nop = { UMTL_OP_NOP, 0, 8 };
			CHECK(umtl_exec(&s, r, n, 0) == 0);
			rc = umtl_exec(&s, &nop, 8, 0);
			break;
		}
		case 1: CHECK(umtl_exec(&s, r, n, 0) == 0); rc = umtl_exec(&s, r, n, 0); break;      /* links twice */
		case 2: CHECK(umtl_exec(&s, r, n, 0) == 0); p.handle = 13; rc = EXEC(&s, p); break;  /* another pipeline */
		case 3: {   /* a compute stage in a render pipeline */
			const uint32_t e[1][3] = { { 4, CS, F } };
			n = linksrec(r, 10, 1, e);
			CHECK(umtl_exec(&s, r, n, 0) == 0);
			rc = EXEC(&s, p);
			det = UMTL_E_RANGE;
			break;
		}
		case 4: {   /* a fragment stage in a compute pipeline */
			CHECK(umtl_exec(&s, r, n, 0) == 0);
			struct umtl_compute_pso_create cc = cpso(10, 2, 0);
			rc = EXEC(&s, cc);
			det = UMTL_E_RANGE;
			break;
		}
		case 5: {   /* a function twice in one stage and list */
			const uint32_t e[2][3] = { { 4, FS, F }, { 4, FS, F } };
			n = linksrec(r, 10, 2, e);
			rc = umtl_exec(&s, r, n, 0);
			det = UMTL_E_EXISTS;
			break;
		}
		case 6: case 7: case 8: {   /* stage, list, pad out of range */
			const uint32_t e[1][3] = { { 4, k == 6 ? 3u : FS, k == 7 ? 3u : F } };
			n = linksrec(r, 10, 1, e);
			if (k == 8)
				r[sizeof(struct umtl_pso_links) + 6] = 1;
			rc = umtl_exec(&s, r, n, 0);
			det = UMTL_E_RANGE;
			break;
		}
		case 9: {   /* not a function */
			const uint32_t e[1][3] = { { 1, FS, F } };
			n = linksrec(r, 10, 1, e);
			rc = umtl_exec(&s, r, n, 0);
			det = UMTL_E_HANDLE;
			break;
		}
		case 10: ((struct umtl_pso_links *)(void *)r)->n = 2; rc = umtl_exec(&s, r, n, 0); det = UMTL_E_SIZE; break;
		case 11: ((struct umtl_pso_links *)(void *)r)->n = 0; rc = umtl_exec(&s, r, 16, 0); det = UMTL_E_SIZE; break;
		case 12: {   /* more than UMTL_MAX_LINKS */
			static uint32_t e[UMTL_MAX_LINKS + 1][3];
			for (uint32_t i = 0; i <= UMTL_MAX_LINKS; i++) {
				e[i][0] = 4; e[i][1] = FS; e[i][2] = F;
			}
			n = linksrec(r, 10, UMTL_MAX_LINKS + 1, (const uint32_t (*)[3])e);
			rc = umtl_exec(&s, r, n, 0);
			det = UMTL_E_SIZE;
			break;
		}
		default: CHECK(EXEC(&s, cb) == 0); rc = umtl_exec(&s, r, n, 0); break;               /* in a command buffer */
		}
		CHECK(rc < 0 && s.err.detail == det);
		if (rc >= 0 || s.err.detail != det)
			fprintf(stderr, "  links case %d: rc %d detail %u\n", k, rc, s.err.detail);
		umtl_slot_fini(&s);
	}
	/* UMTL_MAX_LINKS distinct entries fit */
	l_slot(&s);
	static uint8_t big[1024];
	for (uint32_t h = 10; h < 10 + UMTL_MAX_LINKS; h++) {
		n = fnrec(big, h, 1, "m");
		CHECK(umtl_exec(&s, big, n, 0) == 0);
	}
	static uint32_t e[UMTL_MAX_LINKS][3];
	for (uint32_t i = 0; i < UMTL_MAX_LINKS; i++) {
		e[i][0] = 10 + i; e[i][1] = i & 1 ? VS : FS; e[i][2] = i % 3 == 0 ? P : F;
	}
	n = linksrec(big, 200, UMTL_MAX_LINKS, (const uint32_t (*)[3])e);
	p = l_pso(200);
	CHECK(umtl_exec(&s, big, n, 0) == 0 && EXEC(&s, p) == UMTL_EXEC_RESP_PSO && tc.linked == (int)UMTL_MAX_LINKS);
	umtl_slot_fini(&s);
}

/* 0.7: a stitched library record. Graphs are built from these; sg_off[] are the graphs' offsets in the record */
struct sg {
	const char *name;
	uint16_t nnode, narg, ndep, output, flags;
	const struct umtl_stitch_node *node;
	const struct umtl_stitch_arg *arg;
	const uint16_t *dep;
};
static uint32_t sg_off[4];

static uint32_t stitchrec(uint8_t *out, uint32_t h, uint32_t nfn, const uint32_t *fn, uint32_t ng, const struct sg *g)
{
	struct umtl_stitched_library r;
	REC(r, UMTL_OP_STITCHED_LIBRARY_CREATE);
	r.handle = h; r.nfn = (uint16_t)nfn; r.ngraph = (uint16_t)ng;
	memset(out, 0, 8192);
	uint32_t at = sizeof(r);
	memcpy(out + at, fn, 4u * nfn);
	at += (4u * nfn + 7) & ~7u;
	for (uint32_t i = 0; i < ng; i++) {
		struct umtl_stitch_graph gh = { 0, g[i].nnode, g[i].narg, g[i].ndep, g[i].output, g[i].flags,
		                                (uint16_t)strlen(g[i].name) };
		uint32_t b = at;
		sg_off[i] = b;
		at += sizeof(gh);
		memcpy(out + at, g[i].name, gh.name_len);
		at += (gh.name_len + 7u) & ~7u;
		memcpy(out + at, g[i].node, gh.nnode * sizeof(*g[i].node));
		at += (gh.nnode * (uint32_t)sizeof(*g[i].node) + 7) & ~7u;
		memcpy(out + at, g[i].arg, gh.narg * sizeof(*g[i].arg));
		at += gh.narg * (uint32_t)sizeof(*g[i].arg);
		if (gh.ndep)
			memcpy(out + at, g[i].dep, gh.ndep * 2u);
		at += (gh.ndep * 2u + 7) & ~7u;
		gh.size = at - b;
		memcpy(out + b, &gh, sizeof(gh));
	}
	r.h.size = at;
	memcpy(out, &r, sizeof(r));
	return at;
}

static void test_stitched(void)
{
	struct umtl_slot s;
	static uint8_t r[8192], r2[1024];
	enum { NODE = UMTL_SARG_NODE, ADDR = UMTL_SARG_BUFFER_ADDRESS, TEX = UMTL_SARG_TEXTURE,
	       SMP = UMTL_SARG_SAMPLER, TPIG = UMTL_SARG_THREAD_POSITION_IN_GRID };
	const uint16_t NONE = UMTL_STITCH_NONE;
	/* a CI-style kernel: early_out(b0+64, gid); return if so; read(tex0, s0, n0) after it; write(tex1, n2, gid) */
	const struct umtl_stitch_node kn[4] = {
		{ 0, UMTL_SNODE_CALL, 2, 0, 0, 0, 0 }, { NONE, UMTL_SNODE_EARLY_RETURN, 1, 2, 0, 0, 0 },
		{ 1, UMTL_SNODE_CALL, 3, 3, 1, 0, 0 }, { 2, UMTL_SNODE_CALL, 3, 6, 0, 0, 0 },
	};
	const struct umtl_stitch_arg ka[9] = {
		{ ADDR, UMTL_SARG_DEREF, 0, 0, 64 }, { TPIG, 0, 0, 0, 0 }, { NODE, 0, 0, 0, 0 },
		{ TEX, 0, 0, 0, 0 }, { SMP, 0, 0, 0, 0 }, { NODE, 0, 0, 0, 0 },
		{ TEX, 0, 0, 1, 0 }, { NODE, 0, 2, 0, 0 }, { TPIG, 0, 0, 0, 0 },
	};
	const uint16_t kd[1] = { 1 };
	/* a visible function: fn0(input 0) */
	const struct umtl_stitch_node vn[1] = { { 0, UMTL_SNODE_CALL, 1, 0, 0, 0, 0 } };
	const struct umtl_stitch_arg va[1] = { { UMTL_SARG_INPUT, 0, 0, 0, 0 } };
	const uint32_t fns[3] = { 2, 3, 5 };
	struct sg g[2] = {
		{ "ci_kernel", 4, 9, 1, 3, UMTL_STITCH_KERNEL, kn, ka, kd },
		{ "ci_visible", 1, 1, 0, 0, 0, vn, va, NULL },
	};

	/* accepted: the graphs reach the engine; the library's functions are the graphs */
	l_slot(&s);
	uint32_t n = stitchrec(r, 10, 3, fns, 2, g);
	CHECK(umtl_exec(&s, r, n, 0) == 0 && tc.stitched == 1 && tc.graphs == 2);
	struct umtl_obj *sl = umtl_lookup(&s, 10, UMTL_OBJ_LIBRARY);
	CHECK(sl && sl->st && sl->st->nfn == 3 && sl->st->ngraph == 2 && !strcmp(sl->st->g[1].name, "ci_visible") &&
	      sl->st->g[0].arg[0].offset == 64 && sl->st->g[0].dep[0] == 1 && sl->st->fn[2]->handle == 5);
	n = fnrec(r2, 11, 10, "ci_kernel");
	CHECK(umtl_exec(&s, r2, n, 0) == 0);
	struct umtl_compute_pso_create c = cpso(12, 11, 0);
	CHECK(EXEC(&s, c) == UMTL_EXEC_RESP_PSO);
	/* a function the stitched library names outlives its handle; the library outlives its function's */
	struct umtl_destroy de;
	REC(de, UMTL_OP_DESTROY);
	de.handle = 2;
	CHECK(EXEC(&s, de) == 0 && !umtl_lookup(&s, 2, UMTL_OBJ_FUNCTION) && sl->st->fn[0]->dead);
	de.handle = 1;
	CHECK(EXEC(&s, de) == 0 && !s.error);
	de.handle = 10;
	CHECK(EXEC(&s, de) == 0 && !s.error && !umtl_lookup(&s, 10, UMTL_OBJ_LIBRARY));
	/* a second stitched library over the same functions; the handle is free again */
	const uint32_t fns2[2] = { 3, 5 };
	struct sg g1 = { "again", 1, 1, 0, NONE, 0, vn, va, NULL };
	n = stitchrec(r, 10, 2, fns2, 1, &g1);
	CHECK(umtl_exec(&s, r, n, 0) == 0 && tc.stitched == 2);
	de.handle = 11;
	CHECK(EXEC(&s, de) == 0 && !s.error);
	umtl_slot_fini(&s);           /* everything left goes, held functions included (ASan: no leak) */

	/* refused: each in a fresh slot */
	for (int k = 0; k < 27; k++) {
		l_slot(&s);
		struct umtl_stitch_node xn[4];
		struct umtl_stitch_arg xa[9];
		uint16_t xd[1] = { 1 };
		memcpy(xn, kn, sizeof(xn));
		memcpy(xa, ka, sizeof(xa));
		struct sg x[2] = { { "ci_kernel", 4, 9, 1, 3, UMTL_STITCH_KERNEL, xn, xa, xd }, g[1] };
		uint32_t xf[3] = { 2, 3, 5 }, nf = 3, ng = 2, det = UMTL_E_RANGE, h = 10;
		int de_err = UMTL_DE_INVAL, extra = 0;
		switch (k) {
		case 0: nf = 0; det = UMTL_E_SIZE; break;
		case 1: ng = 0; det = UMTL_E_SIZE; break;
		case 2: xf[1] = 99; det = UMTL_E_HANDLE; de_err = UMTL_DE_NOENT; break;        /* no such function */
		case 3: xf[1] = 1; det = UMTL_E_HANDLE; de_err = UMTL_DE_NOENT; break;         /* a library */
		case 4: break;                                    /* fn padding, poked below */
		case 5: xn[3].fn = 3; break;                      /* fn past nfn */
		case 6: xn[0].kind = 9; det = UMTL_E_ENUM; break;
		case 7: xa[4].kind = 0; det = UMTL_E_ENUM; break;
		case 8: xa[4].kind = 10; det = UMTL_E_ENUM; break;
		case 9: xd[0] = 2; break;                         /* n2 depends on itself */
		case 10: xa[2].node = 2; break;                   /* n1 <- n2 <- n1 (by dependency) */
		case 11: x[1].name = "ci_kernel"; det = UMTL_E_EXISTS; de_err = UMTL_DE_EXIST; break;
		case 12: x[0].output = 4; break;
		case 13: x[0].flags = 0; break;                   /* thread position in a visible function */
		case 14: x[0].flags = 4; break;
		case 15: det = UMTL_E_SIZE; break;                /* graph size, poked below */
		case 16: extra = 8; det = UMTL_E_SIZE; break;      /* bytes past the last graph */
		case 17: xa[3].index = UMTL_MAX_TEXSLOT; break;
		case 18: xa[3].offset = 8; break;                 /* offset on a texture */
		case 19: xa[3].flags = UMTL_SARG_DEREF; break;
		case 20: xa[0].offset = 1ull << 32; break;
		case 21: break;                                   /* name padding, poked below */
		case 22: h = 1; det = UMTL_E_EXISTS; de_err = UMTL_DE_EXIST; break;
		case 23: xn[1].fn = 0; break;                     /* an early return calls nothing */
		case 24: xa[2].kind = TEX; break;                 /* an early return's condition is a node */
		case 25: xn[3].nargs = 4; break;                  /* past narg */
		default: x[0].nnode = 0; det = UMTL_E_SIZE; break;
		}
		n = stitchrec(r, h, nf ? nf : 1, xf, ng ? ng : 1, x);
		struct umtl_stitched_library *hd = (struct umtl_stitched_library *)(void *)r;
		hd->nfn = (uint16_t)nf; hd->ngraph = (uint16_t)ng;
		if (k == 4)
			r[sizeof(*hd) + 12] = 1;
		if (k == 15)
			((struct umtl_stitch_graph *)(void *)(r + sg_off[0]))->size += 8;
		if (k == 21)
			r[sg_off[0] + sizeof(struct umtl_stitch_graph) + 9 + 2] = 'x';
		n += (uint32_t)extra;
		hd->h.size = n;
		CHECK(umtl_exec(&s, r, n, 0) == -de_err && s.err.detail == det && tc.stitched == 0);
		if (s.err.detail != det)
			fprintf(stderr, "  stitched refusal %d: detail %u\n", k, s.err.detail);
		umtl_slot_fini(&s);
	}
	/* a node function of a stitched library: refused (planned) */
	l_slot(&s);
	n = stitchrec(r, 10, 3, fns, 2, g);
	CHECK(umtl_exec(&s, r, n, 0) == 0);
	n = fnrec(r2, 11, 10, "ci_visible");
	CHECK(umtl_exec(&s, r2, n, 0) == 0);
	const uint32_t fns3[1] = { 11 };
	n = stitchrec(r, 20, 1, fns3, 1, &g1);
	CHECK(umtl_exec(&s, r, n, 0) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_TYPE);
	umtl_slot_fini(&s);
	/* shorter than its header */
	l_slot(&s);
	struct umgpu_rec_hdr sh = { UMTL_OP_STITCHED_LIBRARY_CREATE, 0, 8 };
	CHECK(umtl_exec(&s, &sh, 8, 0) == -UMTL_DE_INVAL && s.err.detail == UMTL_E_SIZE);
	umtl_slot_fini(&s);
}

/* h8: UMTL_MAX_FCONST constants (256: VideoToolbox sends 241 indexed): n indexed UInt constants, some by name, and
   optionally a specialized name after them */
static uint32_t fcrec(uint8_t *out, uint32_t h, uint32_t n, uint32_t nnamed, const char *as)
{
	struct umtl_function_create f;
	REC(f, UMTL_OP_FUNCTION_CREATE);
	f.handle = h; f.library = 1; f.name_len = 7; f.nconst = (uint16_t)n;
	f.flags = as ? UMTL_FN_AS_NAME : 0;
	uint32_t at = (uint32_t)sizeof(f) + 8;
	memset(out, 0, UMTL_MAX_RECORD);
	memcpy(out + sizeof(f), "vt_xfer", 7);
	for (uint32_t i = 0; i < n; i++) {
		struct umtl_fconst c;
		memset(&c, 0, sizeof(c));
		c.type = 33;                                    /* UInt */
		memcpy(c.value, &i, 4);
		if (i < nnamed) {
			c.index = UMTL_FC_NAMED;
			c.name_len = (uint8_t)snprintf(c.name, sizeof(c.name), "fc_%u", i);
		} else {
			c.index = (uint16_t)(1000 + i);
		}
		memcpy(out + at, &c, sizeof(c));
		at += (uint32_t)sizeof(c);
	}
	if (as) {
		uint32_t al = (uint32_t)strlen(as);
		memcpy(out + at, &al, 4);
		memcpy(out + at + 8, as, al);
		at += (8 + al + 7) & ~7u;
	}
	memcpy(out, &f, sizeof(f));
	((struct umgpu_rec_hdr *)(void *)out)->size = at;
	return at;
}

static void test_fconst_max(void)
{
	struct umtl_slot s;
	static uint8_t r[UMTL_MAX_RECORD];
	struct umtl_library_create l;
	REC(l, UMTL_OP_LIBRARY_CREATE);
	l.handle = 1; l.mem = T_MEM_ID; l.length = 65536;
	for (int k = 0; k < 7; k++) {
		CHECK(t_slot(&s, 64u << 20) == 0);
		hello(&s);
		CHECK(EXEC(&s, l) == 0);
		uint32_t n = 0, det = 0;
		switch (k) {
		case 0: n = fcrec(r, 2, 241, 0, NULL); break;                                   /* VideoToolbox's count */
		case 1: n = fcrec(r, 2, UMTL_MAX_FCONST, 16, NULL); break;                      /* the maximum, some named */
		case 2: n = fcrec(r, 2, UMTL_MAX_FCONST, 0, "a_specialized_name"); break;      /* and a specialized name */
		case 3: n = fcrec(r, 2, UMTL_MAX_FCONST + 1, 0, NULL); det = UMTL_E_SIZE; break;
		case 4: n = fcrec(r, 2, UMTL_MAX_FCONST + 1, 0, "x"); det = UMTL_E_SIZE; break;
		case 5:                                                                         /* nconst says 255, 256 sent */
			n = fcrec(r, 2, UMTL_MAX_FCONST, 0, NULL);
			((struct umtl_function_create *)(void *)r)->nconst = UMTL_MAX_FCONST - 1;
			det = UMTL_E_SIZE;
			break;
		default:                                                                        /* the last one repeats one */
			n = fcrec(r, 2, UMTL_MAX_FCONST, 0, NULL);
			memcpy(r + sizeof(struct umtl_function_create) + 8 + (UMTL_MAX_FCONST - 1) * sizeof(struct umtl_fconst),
			       r + sizeof(struct umtl_function_create) + 8, sizeof(struct umtl_fconst));
			det = UMTL_E_RANGE;
			break;
		}
		CHECK(n <= UMTL_MAX_RECORD);
		int rc = umtl_exec(&s, r, n, 0);
		if (!det) {
			struct umtl_obj *o = umtl_lookup(&s, 2, UMTL_OBJ_FUNCTION);
			uint32_t want = k == 0 ? 241 : UMTL_MAX_FCONST, last = want - 1;
			CHECK(rc == 0 && o && o->nfc == want && !memcmp(o->fc[last].value, &last, 4) &&
			      (k != 1 || !strcmp(o->fc[15].name, "fc_15")) && (k != 2 || !strcmp(o->as_name, "a_specialized_name")));
		} else {
			CHECK(rc == -UMTL_DE_INVAL && s.err.detail == det);
		}
		umtl_slot_fini(&s);
	}
}


/* 0.9: a texture the engine refuses (-UMTL_DE_NOTSUP) is not a slot error: a NOTICE, and every later use of it is
   dropped and counted (the fake engine aborts if it is handed one); other engine errors stay fatal */
static void test_refused(void)
{
	struct umtl_slot s;
	c_slot(&s, 0);
	struct umtl_texture_create t30 = tex2d(30, 16, 16, UMTL_STORAGE_PRIVATE), t31 = tex2d(31, 4093, 4,
		UMTL_STORAGE_PRIVATE);
	t30.type = UMTL_TEX_2D_MS; t30.sample_count = 8; t30.usage = UMTL_USAGE_RENDER_TARGET;
	int created = tc.created;
	CHECK(EXEC(&s, t30) == UMTL_EXEC_RESP_NOTICE && !s.error && s.notice.h.op == UMTL_RESP_NOTICE &&
	      s.notice.h.size == sizeof(struct umtl_resp_notice) && s.notice.handle == 30 &&
	      s.notice.op == UMTL_OP_TEXTURE_CREATE && s.notice.reason == UMTL_REFUSE_SAMPLES);
	CHECK(EXEC(&s, t31) == UMTL_EXEC_RESP_NOTICE && s.notice.reason == UMTL_REFUSE_SHAPE && !s.error);
	CHECK(s.st.textures_refused == 2 && tc.created == created && tc.refused == 2);
	CHECK(EXEC(&s, t31) == -UMTL_DE_EXIST && s.err.detail == UMTL_E_EXISTS);   /* the handle is taken */
	umtl_slot_fini(&s);

	c_slot(&s, 0);
	t31.handle = 31;
	CHECK(EXEC(&s, t30) == UMTL_EXEC_RESP_NOTICE && EXEC(&s, t31) == UMTL_EXEC_RESP_NOTICE);
	/* copies: validated, then dropped */
	struct umtl_copy_tex_buf ct;
	REC(ct, UMTL_OP_COPY_TEX_TO_BUF);
	ct.texture = 31; ct.buffer = 8; ct.w = 16; ct.hgt = 1; ct.d = 1; ct.bytes_per_row = 64;
	int copies = tc.copies;
	CHECK(EXEC(&s, ct) == 0 && tc.copies == copies && s.st.ops_dropped == 1);
	ct.h.op = UMTL_OP_COPY_BUF_TO_TEX;
	CHECK(EXEC(&s, ct) == 0 && s.st.ops_dropped == 2);
	ct.w = 4094;                                     /* still validated: past the texture */
	struct umtl_slot s2;
	c_slot(&s2, 0);
	CHECK(EXEC(&s2, t31) == UMTL_EXEC_RESP_NOTICE && EXEC(&s2, ct) == -UMTL_DE_INVAL && s2.err.detail == UMTL_E_RANGE);
	umtl_slot_fini(&s2);
	/* a pass on the refused attachment: skipped whole (its state and draws), the next pass is normal */
	struct umtl_render_begin rb;
	REC(rb, UMTL_OP_RENDER_BEGIN);
	rb.ncolor = 1;
	rb.color[0].texture = 30; rb.color[0].load = UMTL_LOAD_CLEAR; rb.color[0].store = UMTL_STORE_STORE;
	struct umtl_destroy sp;
	REC(sp, UMTL_OP_SET_RENDER_PSO);
	sp.handle = 7;
	struct umtl_set_viewport vp;
	REC(vp, UMTL_OP_SET_VIEWPORT);
	vp.w = 16; vp.hgt = 16; vp.zfar = 1;
	struct umtl_draw dr;
	REC(dr, UMTL_OP_DRAW);
	dr.vertex_count = 3; dr.instance_count = 1;
	struct umgpu_rec_hdr re = { UMTL_OP_RENDER_END, 0, 8 };
	int passes = tc.passes, draws = tc.draws, sets = tc.sets;
	CHECK(EXEC(&s, rb) == 0 && s.in_render && s.pass_skip && tc.passes == passes);
	CHECK(EXEC(&s, sp) == 0 && EXEC(&s, vp) == 0 && EXEC(&s, dr) == 0 && tc.draws == draws && tc.sets == sets);
	CHECK(umtl_exec(&s, &re, 8, 0) == 0 && !s.in_render && !s.pass_skip && s.st.ops_dropped == 4);
	/* a draw with a refused texture bound: dropped; unbound again: drawn */
	rb.color[0].texture = 9;
	struct umtl_set_texture stx;
	REC(stx, UMTL_OP_SET_TEXTURE);
	stx.stage = UMTL_STAGE_FRAGMENT; stx.index = 3; stx.object = 31;
	int texsets = tc.texsets;
	CHECK(EXEC(&s, rb) == 0 && tc.passes == passes + 1 && EXEC(&s, sp) == 0);
	CHECK(EXEC(&s, stx) == 0 && tc.texsets == texsets + 1 && s.st.ops_dropped == 5);   /* bound as nothing */
	CHECK(EXEC(&s, dr) == 0 && tc.draws == draws && s.st.ops_dropped == 6);
	stx.object = 9;
	CHECK(EXEC(&s, stx) == 0 && EXEC(&s, dr) == 0 && tc.draws == draws + 1 && s.st.ops_dropped == 6);
	stx.object = 31;
	CHECK(EXEC(&s, stx) == 0 && umtl_exec(&s, &re, 8, 0) == 0);
	CHECK(EXEC(&s, rb) == 0 && EXEC(&s, sp) == 0 && EXEC(&s, dr) == 0 && tc.draws == draws + 2);   /* per pass */
	CHECK(umtl_exec(&s, &re, 8, 0) == 0);
	/* a dispatch with one bound: dropped */
	struct umgpu_rec_hdr cbeg = { UMTL_OP_COMPUTE_BEGIN, 0, 8 }, cend = { UMTL_OP_COMPUTE_END, 0, 8 };
	struct umtl_destroy scp;
	REC(scp, UMTL_OP_SET_COMPUTE_PSO);
	scp.handle = 5;
	struct umtl_dispatch d = disp(1, 1, 1, 1, 1, 1);
	stx.stage = UMTL_STAGE_COMPUTE; stx.index = 0; stx.object = 31;
	int disps = tc.dispatches;
	uint64_t dropped = s.st.ops_dropped;
	CHECK(umtl_exec(&s, &cbeg, 8, 0) == 0 && EXEC(&s, scp) == 0 && EXEC(&s, stx) == 0 && EXEC(&s, d) == 0);
	CHECK(tc.dispatches == disps && s.st.ops_dropped == dropped + 2);
	stx.object = 0;
	CHECK(EXEC(&s, stx) == 0 && EXEC(&s, d) == 0 && tc.dispatches == disps + 1 && umtl_exec(&s, &cend, 8, 0) == 0);
	/* DESTROY frees it; the handle is free again */
	struct umtl_destroy de;
	REC(de, UMTL_OP_DESTROY);
	de.handle = 31;
	CHECK(EXEC(&s, de) == 0 && EXEC(&s, de) == -UMTL_DE_NOENT);
	umtl_slot_fini(&s);
	CHECK(t_slot(&s, 64u << 20) == 0);
	hello(&s);
	CHECK(EXEC(&s, t31) == UMTL_EXEC_RESP_NOTICE && EXEC(&s, de) == 0 && !s.error);
	/* another engine error stays a slot error */
	struct umtl_texture_create t32 = tex2d(32, 4091, 4, UMTL_STORAGE_PRIVATE);
	CHECK(EXEC(&s, t32) == -UMTL_DE_NOMEM && s.err.detail == UMTL_E_ENGINE && s.error);
	umtl_slot_fini(&s);
}

int main(void)
{
	test_basics();
	test_buffers();
	test_textures_and_pass();
	test_framing();
	test_m3();
	test_depth_stencil();
	test_compute();
	test_links();
	test_stitched();
	test_fconst_max();
	test_refused();
	printf("test_umtl_decode: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
