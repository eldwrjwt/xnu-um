/*
 * Fuzzer for the UMTL decoder/validator. Two entry points over the same target:
 *   - LLVMFuzzerTestOneInput: libFuzzer (clang -fsanitize=fuzzer,address,undefined, in the xnu-um-metal image);
 *   - main() when built with -DUMTL_FUZZ_STANDALONE: a structure-aware random driver for images without
 *     compiler-rt (gcc -fsanitize=address,undefined): it builds record streams from mutated valid records plus raw
 *     bytes, so it reaches the deep states (inside a pass, after creates) that pure byte noise rarely does.
 * The null engine (umtl_testlib.h) aborts if it is ever handed an argument that the decoder promised to exclude.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "umtl_testlib.h"

static struct t_counts reach;   /* engine calls reached over the whole run (coverage evidence) */

/* returns the slot's sticky error (0 if every record was accepted) */
static int
run_stream_b(const uint8_t *data, size_t size, uint64_t budget)
{
	struct umtl_slot s;
	if (t_slot(&s, budget))
		return 0;
	static uint8_t rec[UMTL_MAX_RECORD];
	size_t off = 0;
	uint64_t pos = 0;
	while (off + 8 <= size) {
		struct umgpu_rec_hdr h;
		memcpy(&h, data + off, 8);
		uint32_t len = h.size;
		if (len < 8 || len > UMTL_MAX_RECORD || len > size - off)
			len = (uint32_t)(size - off < 8 ? size - off : 8);   /* still feed a (bad) record */
		memcpy(rec, data + off, len);           /* the backend always decodes a private snapshot */
		(void)umtl_exec(&s, rec, len, pos);
		off += len;
		pos += len;
	}
	int err = s.error;
	if (err && getenv("UMTL_FUZZ_VERBOSE"))
		fprintf(stderr, "error %d op 0x%x handle 0x%x detail %u at %llu\n", s.err.err, s.err.op, s.err.handle,
		    s.err.detail, (unsigned long long)s.err.cmd_pos);
	umtl_slot_fini(&s);
	reach.created += tc.created; reach.cbs += tc.cbs; reach.commits += tc.commits; reach.passes += tc.passes;
	reach.copies += tc.copies; reach.fills += tc.fills; reach.syncs += tc.syncs; reach.destroyed += tc.destroyed;
	reach.libs += tc.libs; reach.fns += tc.fns; reach.psos += tc.psos; reach.sets += tc.sets; reach.draws += tc.draws;
	reach.cpsos += tc.cpsos; reach.cpasses += tc.cpasses; reach.dispatches += tc.dispatches; reach.links += tc.links;
	reach.stitched += tc.stitched; reach.graphs += tc.graphs; reach.refused += tc.refused;
	reach.fconsts += tc.fconsts; reach.fcmax = tc.fcmax > reach.fcmax ? tc.fcmax : reach.fcmax;
	return err;
}

static void run_stream(const uint8_t *data, size_t size) { (void)run_stream_b(data, size, 8u << 20); }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	run_stream(data, size);
	return 0;
}

#ifdef UMTL_FUZZ_STANDALONE
static uint64_t rs = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static uint32_t pick(const uint32_t *v, size_t n) { return v[rnd() % n]; }

/* one plausible record of a random op into buf; returns its size */
static uint32_t
gen(uint8_t *buf)
{
	static const uint32_t handles[] = { 1, 2, 3, 10, 11, 4095, 4096, 0, 1 | (1u << 20) };
	static const uint32_t mems[] = { T_MEM_ID, T_RO_ID, 0, 99 };
	static const uint32_t fmts[] = { 80, 70, 125, 252, 260, 1, 0, 9999 };
	static const uint32_t dims[] = { 1, 2, 7, 64, 256, 4096, 16384, 16385, 0 };
	static const uint64_t offs[] = { 0, 4096, 65536, T_MEM_SIZE - 64, T_MEM_SIZE, ~0ull, ~0ull - 4095 };
	union {
		struct umtl_hello he; struct umtl_destroy de; struct umtl_buffer_create bc; struct umtl_texture_create tc;
		struct umtl_cb_begin cb; struct umtl_cb_commit cm; struct umtl_render_begin rb; struct umtl_copy_buffer cp;
		struct umtl_copy_tex_buf ct; struct umtl_fill_buffer fb; struct umgpu_rec_hdr h; uint8_t raw[512];
		struct umtl_compute_pso_create cc; struct umtl_dispatch dp;
	} u;
	memset(&u, 0, sizeof(u));
	uint32_t sz = 8;
	switch (rnd() % 16) {
	case 0: u.h.op = UMTL_OP_HELLO; sz = sizeof(u.he); break;
	case 1: u.h.op = UMTL_OP_DESTROY; u.de.handle = pick(handles, 9); sz = sizeof(u.de); break;
	case 2: u.h.op = UMTL_OP_BUFFER_CREATE; u.bc.handle = pick(handles, 9); u.bc.mem = pick(mems, 4);
		u.bc.offset = offs[rnd() % 7]; u.bc.length = rnd() % 3 ? 1 + rnd() % 65536 : offs[rnd() % 7];
		u.bc.storage = u.bc.mem ? (uint32_t)(rnd() % 2) : 2; sz = sizeof(u.bc); break;
	case 3: u.h.op = UMTL_OP_TEXTURE_CREATE; u.tc.handle = pick(handles, 9); u.tc.type = (uint32_t)(rnd() % 10);
		u.tc.pixel_format = pick(fmts, 8); u.tc.width = pick(dims, 9); u.tc.height = rnd() % 2 ? u.tc.width : pick(dims, 9);
		u.tc.depth = rnd() % 3 ? 1 : pick(dims, 9); u.tc.array_length = rnd() % 3 ? 1 : 6; u.tc.mip_levels = 1 + rnd() % 15;
		u.tc.sample_count = rnd() % 4 ? 1 : 4; u.tc.usage = (uint32_t)(rnd() % 32); u.tc.storage = (uint32_t)(rnd() % 4);
		if (u.tc.storage < 2) { u.tc.mem = pick(mems, 4); u.tc.offset = offs[rnd() % 7]; u.tc.bytes_per_row = u.tc.width * 4 + (uint32_t)(rnd() % 3) * 4; u.tc.bytes_per_image = (uint32_t)rnd(); }
		sz = sizeof(u.tc); break;
	case 4: u.h.op = UMTL_OP_CB_BEGIN; u.cb.cb = (uint32_t)rnd(); u.cb.queue = rnd() % 8 ? 0 : 1; sz = sizeof(u.cb); break;
	case 5: u.h.op = UMTL_OP_CB_COMMIT; u.cm.fence_index = (uint32_t)(rnd() % 1100); u.cm.value = rnd() % 5; sz = sizeof(u.cm); break;
	case 6: u.h.op = UMTL_OP_RENDER_BEGIN; u.rb.ncolor = (uint32_t)(rnd() % 10);
		for (int i = 0; i < 8; i++) { u.rb.color[i].texture = pick(handles, 9); u.rb.color[i].level = (uint16_t)(rnd() % 3);
			u.rb.color[i].slice = (uint16_t)(rnd() % 7); u.rb.color[i].load = (uint8_t)(rnd() % 4); u.rb.color[i].store = (uint8_t)(rnd() % 3); }
		sz = sizeof(u.rb); break;
	case 7: u.h.op = UMTL_OP_RENDER_END; break;
	case 8: u.h.op = UMTL_OP_COPY_BUFFER; u.cp.src = pick(handles, 9); u.cp.dst = pick(handles, 9);
		u.cp.src_offset = offs[rnd() % 7] % 70000; u.cp.dst_offset = rnd() % 70000; u.cp.size = rnd() % 3 ? rnd() % 70000 : ~0ull;
		sz = sizeof(u.cp); break;
	case 9: u.h.op = rnd() % 2 ? UMTL_OP_COPY_TEX_TO_BUF : UMTL_OP_COPY_BUF_TO_TEX; u.ct.texture = pick(handles, 9);
		u.ct.buffer = pick(handles, 9); u.ct.level = (uint32_t)(rnd() % 3); u.ct.x = (uint32_t)(rnd() % 70); u.ct.y = (uint32_t)(rnd() % 70);
		u.ct.w = pick(dims, 9); u.ct.hgt = pick(dims, 9); u.ct.d = 1 + (uint32_t)(rnd() % 2); u.ct.buffer_offset = rnd() % 70000;
		u.ct.bytes_per_row = (uint32_t)(rnd() % 70000); u.ct.bytes_per_image = (uint32_t)rnd(); sz = sizeof(u.ct); break;
	case 10: u.h.op = UMTL_OP_FILL_BUFFER; u.fb.buffer = pick(handles, 9); u.fb.offset = rnd() % 70000; u.fb.size = rnd() % 70000;
		u.fb.value = (uint8_t)rnd(); sz = sizeof(u.fb); break;
	case 11: u.h.op = rnd() % 3 ? (uint16_t)rnd() : rnd() % 2 ? UMTL_OP_PSO_LINKS : UMTL_OP_STITCHED_LIBRARY_CREATE;
		sz = 8 * (uint32_t)(1 + rnd() % (u.h.op == UMTL_OP_STITCHED_LIBRARY_CREATE ? 40 : 8));
		for (uint32_t i = 8; i < sz; i++)
			u.raw[i] = (uint8_t)rnd();
		if (u.h.op == UMTL_OP_PSO_LINKS && sz >= 16) {   /* 0.6: mostly a plausible count, entries random */
			uint32_t n = (sz - 16) / 8 + (rnd() % 4 == 0);
			memcpy(u.raw + 12, &n, 4);
			memcpy(u.raw + 8, &handles[rnd() % 9], 4);
		}
		if (u.h.op == UMTL_OP_STITCHED_LIBRARY_CREATE && sz >= 16) {   /* 0.7: small counts, the rest random */
			uint16_t c[2] = { (uint16_t)(rnd() % 4), (uint16_t)(rnd() % 3) };
			memcpy(u.raw + 12, c, 4);
			memcpy(u.raw + 8, &handles[rnd() % 9], 4);
		}
		break;
	case 12: u.h.op = UMTL_OP_COMPUTE_PSO_CREATE; u.cc.handle = pick(handles, 9); u.cc.function = pick(handles, 9);
		u.cc.max_threads = rnd() % 2 ? 0 : (uint32_t)(rnd() % 1100); sz = sizeof(u.cc); break;
	case 13: u.h.op = rnd() % 2 ? UMTL_OP_COMPUTE_BEGIN : UMTL_OP_COMPUTE_END; break;
	case 14: u.h.op = rnd() % 2 ? UMTL_OP_DISPATCH : UMTL_OP_SET_COMPUTE_PSO; sz = u.h.op == UMTL_OP_DISPATCH ? sizeof(u.dp) : sizeof(u.de);
		if (u.h.op == UMTL_OP_SET_COMPUTE_PSO) { u.de.handle = pick(handles, 9); break; }
		for (int a = 0; a < 3; a++) { u.dp.groups[a] = pick(dims, 9); u.dp.tg[a] = pick(dims, 9); u.dp.grid[a] = rnd() % 2 ? 0 : pick(dims, 9); }
		u.dp.threadgroup_mem = (uint32_t)(rnd() % 40000); break;
	default: u.h.op = UMTL_OP_SYNC_RESOURCE; u.de.handle = pick(handles, 9); sz = sizeof(u.de); break;
	}
	u.h.size = sz;
	if (rnd() % 50 == 0) u.h.size = (uint32_t)(rnd() % 600);       /* framing errors */
	if (rnd() % 30 == 0) u.raw[8 + rnd() % (sz - 8 ? sz - 8 : 1)] ^= (uint8_t)(1u << (rnd() % 8));  /* bit flip */
	memcpy(buf, &u, sz);
	return sz;
}

/*
 * Stateful generator: keeps a shadow of the slot (live objects, open command buffer and pass, fence values) and
 * emits records that are valid against it, so streams reach commits, passes, copies, fills and syncs. With low
 * probability it applies one boundary mutation (off-by-one on a length/offset/level, wrong handle, stale state):
 * that is where an off-by-one in a range check would be.
 */
#define SH_MAX 24
struct sh {
	uint32_t b[SH_MAX]; uint64_t bl[SH_MAX]; uint32_t bst[SH_MAX]; int nb;
	uint32_t t[SH_MAX], tw[SH_MAX], th[SH_MAX], tm[SH_MAX], tsl[SH_MAX], tst[SH_MAX], tus[SH_MAX], tfmt[SH_MAX]; int nt;
	uint32_t lib[SH_MAX]; int nlib; uint32_t fn[SH_MAX]; int nfn; uint32_t pso[SH_MAX]; int npso;   /* M3 */
	uint32_t cpso[SH_MAX], cmax[SH_MAX]; int ncpso; uint32_t cbound_max; int cpso_bound;               /* 0.5 */
	uint32_t pw, ph; int pso_bound;
	int links_kind; uint32_t links_pso;                                                                  /* 0.6 */
	uint32_t sl[SH_MAX]; int nsl; uint32_t sf[SH_MAX]; int nsf;     /* 0.7: stitched libraries, their functions */
	int in_cb, in_rp, in_cp, dead;
	uint32_t cb, next;
	uint64_t fence[UMGPU_FENCE_COUNT];
};

static uint32_t
sh_handle(struct sh *st)
{
	uint32_t idx = 1 + st->next++ % 4000;
	return idx | ((uint32_t)(rnd() % 4) << 20);
}

static void
sh_drop(uint32_t *v, int *n, uint32_t h)
{
	for (int i = 0; i < *n; i++)
		if (v[i] == h) { v[i] = v[--*n]; return; }
}

static void
sh_forget(struct sh *st, uint32_t h)
{
	sh_drop(st->lib, &st->nlib, h);
	sh_drop(st->fn, &st->nfn, h);
	sh_drop(st->pso, &st->npso, h);
	sh_drop(st->sl, &st->nsl, h);
	sh_drop(st->sf, &st->nsf, h);
	for (int i = 0; i < st->ncpso; i++)
		if (st->cpso[i] == h) { st->ncpso--; st->cpso[i] = st->cpso[st->ncpso]; st->cmax[i] = st->cmax[st->ncpso]; return; }
	for (int i = 0; i < st->nb; i++)
		if (st->b[i] == h) { st->nb--; st->b[i] = st->b[st->nb]; st->bl[i] = st->bl[st->nb]; st->bst[i] = st->bst[st->nb]; return; }
	for (int i = 0; i < st->nt; i++)
		if (st->t[i] == h) {
			st->nt--; st->t[i] = st->t[st->nt]; st->tw[i] = st->tw[st->nt]; st->th[i] = st->th[st->nt];
			st->tm[i] = st->tm[st->nt]; st->tsl[i] = st->tsl[st->nt]; st->tst[i] = st->tst[st->nt];
			st->tus[i] = st->tus[st->nt]; st->tfmt[i] = st->tfmt[st->nt]; return;
		}
}

/* off-by-one nudge, applied to one field when a mutation is due */
static uint64_t nudge(uint64_t v) { switch (rnd() % 4) { case 0: return v + 1; case 1: return v - 1; case 2: return v ^ (1ull << (rnd() % 64)); default: return 0; } }

/* 0.7: a stitched library over live functions: graphs that are DAGs (arguments and dependencies name earlier
   nodes), kernels or visible functions; with mut, one boundary fault */
static uint32_t
gen_stitched(struct sh *st, uint8_t *raw, int mut)
{
	static const char *const gn[] = { "g0", "ci_kernel_0", "a_longer_graph_name" };
	struct umtl_stitched_library r = { { UMTL_OP_STITCHED_LIBRARY_CREATE, 0, 0 }, sh_handle(st), 0, 0 };
	uint32_t nfn = 1 + (uint32_t)(rnd() % (uint64_t)(st->nfn < 6 ? st->nfn : 6)), ng = 1 + (uint32_t)(rnd() % 3);
	int start = (int)(rnd() % (uint64_t)st->nfn);
	r.nfn = (uint16_t)nfn; r.ngraph = (uint16_t)ng;
	uint32_t at = sizeof(r), g0 = 0;
	for (uint32_t i = 0; i < nfn; i++)
		memcpy(raw + at + 4 * i, &st->fn[(start + (int)i) % st->nfn], 4);
	at += (4 * nfn + 7) & ~7u;
	for (uint32_t gi = 0; gi < ng; gi++) {
		struct umtl_stitch_node nd[6];
		struct umtl_stitch_arg ar[12];
		uint16_t dp[6];
		memset(nd, 0, sizeof(nd));
		memset(ar, 0, sizeof(ar));
		uint32_t nn = 1 + (uint32_t)(rnd() % 6), na = 0, ndp = 0, kernel = rnd() % 2;
		for (uint32_t k = 0; k < nn; k++) {
			nd[k].arg0 = (uint16_t)na; nd[k].dep0 = (uint16_t)ndp;
			if (k && rnd() % 5 == 0) {           /* early return on an earlier node */
				nd[k].fn = UMTL_STITCH_NONE; nd[k].kind = UMTL_SNODE_EARLY_RETURN; nd[k].nargs = 1;
				ar[na].kind = UMTL_SARG_NODE; ar[na++].node = (uint16_t)(rnd() % k);
			} else {
				nd[k].fn = (uint16_t)(rnd() % nfn);
				nd[k].kind = rnd() % 8 ? UMTL_SNODE_CALL : UMTL_SNODE_CALL_EARLY_RETURN;
				nd[k].nargs = (uint8_t)(rnd() % 3);
				for (uint32_t i = 0; i < nd[k].nargs; i++, na++) {
					uint32_t kd = 1 + (uint32_t)(rnd() % (kernel ? 9 : 7));
					if (kd == UMTL_SARG_NODE && !k)
						kd = UMTL_SARG_BUFFER;
					ar[na].kind = (uint8_t)kd;
					switch (kd) {
					case UMTL_SARG_NODE: ar[na].node = (uint16_t)(rnd() % k); break;
					case UMTL_SARG_INPUT: ar[na].index = (uint32_t)(rnd() % 8); break;
					case UMTL_SARG_BUFFER: case UMTL_SARG_IMAGEBLOCK: ar[na].index = (uint32_t)(rnd() % UMTL_MAX_VBUF); break;
					case UMTL_SARG_BUFFER_ADDRESS:
						ar[na].index = (uint32_t)(rnd() % UMTL_MAX_VBUF); ar[na].offset = 16 * (rnd() % 64);
						ar[na].flags = (uint8_t)(rnd() % 2); break;
					case UMTL_SARG_TEXTURE: ar[na].index = (uint32_t)(rnd() % UMTL_MAX_TEXSLOT); break;
					case UMTL_SARG_SAMPLER: ar[na].index = (uint32_t)(rnd() % UMTL_MAX_SAMPSLOT); break;
					default: break;               /* thread positions */
					}
				}
			}
			if (k && rnd() % 3 == 0) {
				nd[k].ndeps = 1;
				dp[ndp++] = (uint16_t)(rnd() % k);
			}
		}
		const char *nm = gn[gi];
		struct umtl_stitch_graph gh = { 0, (uint16_t)nn, (uint16_t)na, (uint16_t)ndp,
		                                (uint16_t)(rnd() % 4 ? rnd() % nn : UMTL_STITCH_NONE),
		                                (uint16_t)((kernel ? UMTL_STITCH_KERNEL : 0) | (rnd() % 4 ? 0 : UMTL_STITCH_INLINE)),
		                                (uint16_t)strlen(nm) };
		uint32_t b = at;
		if (!gi) g0 = b;
		at += sizeof(gh);
		memcpy(raw + at, nm, gh.name_len); at += (gh.name_len + 7u) & ~7u;
		memcpy(raw + at, nd, nn * sizeof(nd[0])); at += (nn * (uint32_t)sizeof(nd[0]) + 7) & ~7u;
		memcpy(raw + at, ar, na * sizeof(ar[0])); at += na * (uint32_t)sizeof(ar[0]);
		memcpy(raw + at, dp, ndp * 2u); at += (ndp * 2u + 7) & ~7u;
		gh.size = at - b;
		memcpy(raw + b, &gh, sizeof(gh));
	}
	r.h.size = at;
	if (mut) {
		struct umtl_stitch_graph *g = (struct umtl_stitch_graph *)(void *)(raw + g0);
		struct umtl_stitch_node *n0 = (struct umtl_stitch_node *)(void *)(raw + g0 + sizeof(*g) + ((g->name_len + 7u) & ~7u));
		switch (rnd() % 8) {
		case 0: r.nfn = (uint16_t)nudge(r.nfn); break;
		case 1: r.ngraph = (uint16_t)nudge(r.ngraph); break;
		case 2: g->size = (uint32_t)nudge(g->size); break;
		case 3: n0->fn = (uint16_t)nfn; break;                     /* past the functions */
		case 4: g->output = g->nnode; break;
		case 5: n0->ndeps = 1; n0->dep0 = 0; if (!g->ndep) g->ndep = 1; break;   /* maybe a self-dependency */
		case 6: { uint32_t f = (uint32_t)nudge(st->fn[start]); memcpy(raw + sizeof(r), &f, 4); break; }
		default: n0->kind = (uint8_t)nudge(n0->kind); break;
		}
	} else {
		st->sl[st->nsl++] = r.handle;
	}
	memcpy(raw, &r, sizeof(r));
	return at;
}

static uint32_t
gen_valid(struct sh *st, uint8_t *buf)
{
	static const uint32_t cfmts[] = { 10, 25, 30, 55, 65, 70, 71, 80, 81, 90, 94, 105, 115, 125, 1, 252 };
	union {
		struct umtl_destroy de; struct umtl_buffer_create bc; struct umtl_texture_create tc;
		struct umtl_cb_begin cb; struct umtl_cb_commit cm; struct umtl_render_begin rb; struct umtl_copy_buffer cp;
		struct umtl_copy_tex_buf ct; struct umtl_fill_buffer fb; struct umgpu_rec_hdr h;
		struct umtl_library_create lc; struct umtl_function_create fc; struct umtl_render_pso_create pc;
		struct umtl_set_buffer sb; struct umtl_set_bytes sy; struct umtl_set_viewport vp; struct umtl_set_scissor sc;
		struct umtl_set_raster ra; struct umtl_draw dr; struct umtl_compute_pso_create cc; struct umtl_dispatch dp;
		uint8_t raw[1280];
	} u;
	memset(&u, 0, sizeof(u));
	static uint8_t big[UMTL_MAX_RECORD];
	const uint8_t *src = (const uint8_t *)&u;
	int mut = rnd() % 48 == 0;
	if (mut)
		st->dead = 1;            /* the shadow may now disagree; the decoder's sticky error ends the stream */
	uint32_t sz = 8;
	unsigned c = (unsigned)(rnd() % 24);
	if (st->links_kind)
		c = st->links_kind == 1 ? 17 : 19;   /* 0.6: the create the PSO_LINKS just sent names */
	else if (st->in_cp)
		c = rnd() % 8 ? 201 + (unsigned)(rnd() % 4) : 200;   /* 201..204: compute state and dispatches, then COMPUTE_END */
	else if (st->in_rp)
		c = rnd() % 8 ? 101 + (unsigned)(rnd() % 7) : 100;   /* 101..107 */   /* encoder state and draws, then RENDER_END */
	else if (!st->in_cb && ((c >= 6 && c < 15) || c == 20))
		c = 4;                   /* most work needs an open command buffer */
	switch (c) {
	case 0: case 1: {            /* buffer create */
		u.h.op = UMTL_OP_BUFFER_CREATE; u.bc.handle = sh_handle(st); u.bc.storage = (uint32_t)(rnd() % 3);
		u.bc.length = 1 + rnd() % (u.bc.storage == UMTL_STORAGE_PRIVATE ? 16384 : 65536);
		if (u.bc.storage != UMTL_STORAGE_PRIVATE) {
			u.bc.mem = T_MEM_ID; u.bc.offset = rnd() % (T_MEM_SIZE - u.bc.length + 1);
		}
		if (mut) { if (rnd() % 2) u.bc.length = T_MEM_SIZE - u.bc.offset + 1; else u.bc.offset = nudge(u.bc.offset); }
		if (st->nb < SH_MAX && !mut) { st->b[st->nb] = u.bc.handle; st->bl[st->nb] = u.bc.length; st->bst[st->nb++] = u.bc.storage; }
		sz = sizeof(u.bc); break;
	}
	case 2: {                    /* texture create */
		u.h.op = UMTL_OP_TEXTURE_CREATE; u.tc.handle = sh_handle(st);
		unsigned k = (unsigned)(rnd() % 4);
		u.tc.type = k == 0 ? UMTL_TEX_2D_ARRAY : k == 1 ? UMTL_TEX_CUBE : k == 2 ? UMTL_TEX_3D : UMTL_TEX_2D;
		u.tc.pixel_format = cfmts[rnd() % 16];
		const struct umtl_pixfmt *f = umtl_pixfmt(u.tc.pixel_format);
		u.tc.width = 1 + (uint32_t)(rnd() % 96); u.tc.height = u.tc.type == UMTL_TEX_CUBE ? u.tc.width : 1 + (uint32_t)(rnd() % 96);
		u.tc.depth = u.tc.type == UMTL_TEX_3D ? 1 + (uint32_t)(rnd() % 8) : 1;
		u.tc.array_length = u.tc.type == UMTL_TEX_2D_ARRAY ? 1 + (uint32_t)(rnd() % 4) : 1;
		u.tc.sample_count = 1; u.tc.usage = UMTL_USAGE_SHADER_READ | (rnd() % 4 ? UMTL_USAGE_RENDER_TARGET : 0);
		u.tc.storage = (uint32_t)(rnd() % 3);
		uint64_t images = (uint64_t)u.tc.depth * u.tc.array_length * (u.tc.type == UMTL_TEX_CUBE ? 6 : 1);
		if (images * (u.tc.width * f->bytes + 2u * f->bytes) * u.tc.height + f->bytes > T_MEM_SIZE)
			u.tc.storage = UMTL_STORAGE_PRIVATE;   /* linear image would not fit the fake guest memory */
		uint32_t big = u.tc.width > u.tc.height ? u.tc.width : u.tc.height, maxmip = 1;
		while ((big >> maxmip) && maxmip < UMTL_MAX_MIPS)
			maxmip++;
		u.tc.mip_levels = u.tc.storage == UMTL_STORAGE_PRIVATE ? 1 + (uint32_t)(rnd() % maxmip) : 1;
		if (u.tc.storage != UMTL_STORAGE_PRIVATE) {
			u.tc.mem = T_MEM_ID; u.tc.bytes_per_row = u.tc.width * f->bytes + (uint32_t)(rnd() % 3) * f->bytes;
			u.tc.bytes_per_image = u.tc.bytes_per_row * u.tc.height + (uint32_t)(rnd() % 2) * f->bytes;
			uint64_t need = (images - 1) * u.tc.bytes_per_image + (uint64_t)u.tc.bytes_per_row * (u.tc.height - 1) +
			    (uint64_t)u.tc.width * f->bytes;
			u.tc.offset = rnd() % (T_MEM_SIZE - need + 1);
			if (mut) { if (rnd() % 2) u.tc.offset = T_MEM_SIZE - need + 1; else u.tc.bytes_per_row = (uint32_t)nudge(u.tc.bytes_per_row); }
		} else if (mut) {
			if (rnd() % 2) u.tc.mip_levels = maxmip + 1; else u.tc.width = (uint32_t)nudge(u.tc.width);
		}
		if (st->nt < SH_MAX && !mut) {
			int i = st->nt++;
			st->t[i] = u.tc.handle; st->tw[i] = u.tc.width; st->th[i] = u.tc.height; st->tm[i] = u.tc.mip_levels;
			st->tsl[i] = u.tc.type == UMTL_TEX_3D ? 1 : (uint32_t)images; st->tst[i] = u.tc.storage; st->tus[i] = u.tc.usage;
			st->tfmt[i] = u.tc.pixel_format;
		}
		sz = sizeof(u.tc); break;
	}
	case 3: {                    /* destroy (also while the command buffer is open: engine defers the free) */
		u.h.op = UMTL_OP_DESTROY; sz = sizeof(u.de);
		int n = st->nb + st->nt + st->nlib + st->nfn + (st->in_cb ? 0 : st->npso + st->ncpso);
		if ((st->nsl || st->nsf) && rnd() % 4 == 0) {   /* 0.7: a stitched library or one of its functions */
			u.de.handle = st->nsl && (!st->nsf || rnd() % 2) ? st->sl[rnd() % (uint64_t)st->nsl] : st->sf[rnd() % (uint64_t)st->nsf];
			if (mut) u.de.handle = (uint32_t)nudge(u.de.handle); else sh_forget(st, u.de.handle);
			break;
		}
		if (!n) { u.h.op = UMTL_OP_NOP; sz = 8; break; }
		int i = (int)(rnd() % (uint64_t)n);
		u.de.handle = i < st->nb ? st->b[i] : (i -= st->nb) < st->nt ? st->t[i] : (i -= st->nt) < st->nlib ? st->lib[i] :
		              (i -= st->nlib) < st->nfn ? st->fn[i] : (i -= st->nfn) < st->npso ? st->pso[i] : st->cpso[i - st->npso];
		if (mut) u.de.handle = (uint32_t)nudge(u.de.handle); else sh_forget(st, u.de.handle);
		break;
	}
	case 4: case 5:              /* begin or commit */
		if (!st->in_cb) {
			u.h.op = UMTL_OP_CB_BEGIN; u.cb.cb = ++st->cb; sz = sizeof(u.cb); st->in_cb = !mut;
			if (mut) u.cb.queue = 1;
		} else {
			u.h.op = UMTL_OP_CB_COMMIT; u.cm.cb = st->cb; u.cm.fence_index = (uint32_t)(rnd() % 8 ? rnd() % 4 : rnd() % UMGPU_FENCE_COUNT);
			u.cm.value = st->fence[u.cm.fence_index] + 1 + rnd() % 3;
			if (mut) { if (rnd() % 2) u.cm.value = st->fence[u.cm.fence_index]; else u.cm.fence_index = UMGPU_FENCE_COUNT; }
			else st->fence[u.cm.fence_index] = u.cm.value;
			st->in_cb = 0; sz = sizeof(u.cm);
		}
		break;
	case 6: case 7: {            /* render pass over render-target textures of equal level size */
		u.h.op = UMTL_OP_RENDER_BEGIN; sz = sizeof(u.rb);
		int first = -1;
		uint32_t W = 0, H = 0, n = 0;
		for (int k = 0; k < 2 * st->nt && n < 1 + rnd() % UMTL_MAX_COLOR; k++) {
			int i = (int)(rnd() % (uint64_t)st->nt);
			const struct umtl_pixfmt *f = umtl_pixfmt(st->tfmt[i]);
			if (!(st->tus[i] & UMTL_USAGE_RENDER_TARGET) || f->kind || !f->renderable)
				continue;
			uint32_t lv = (uint32_t)(rnd() % st->tm[i]), w = st->tw[i] >> lv, h = st->th[i] >> lv, sl = (uint32_t)(rnd() % st->tsl[i]);
			w = w ? w : 1; h = h ? h : 1;
			if (first >= 0 && (w != W || h != H))
				continue;
			int dup = 0;
			for (uint32_t j = 0; j < n; j++)
				dup |= u.rb.color[j].texture == st->t[i] && u.rb.color[j].level == lv && u.rb.color[j].slice == sl;
			if (dup)
				continue;
			if (first < 0) { first = i; W = w; H = h; }
			struct umtl_color_att *a = &u.rb.color[n++];
			a->texture = st->t[i]; a->level = (uint16_t)lv; a->slice = (uint16_t)sl;
			a->load = (uint8_t)(rnd() % 3); a->store = (uint8_t)(rnd() % 2);
			for (int q = 0; q < 4; q++)
				a->clear[q] = (float)(rnd() % 1000) / 999.0f;
		}
		if (!n) { u.h.op = UMTL_OP_NOP; sz = 8; break; }
		u.rb.ncolor = n;
		st->pw = W; st->ph = H; st->pso_bound = 0;
		if (mut) {
			switch (rnd() % 4) {
			case 0: u.rb.color[0].level = (uint16_t)st->tm[first]; break;
			case 1: u.rb.color[0].slice = (uint16_t)st->tsl[first]; break;
			case 2: u.rb.ncolor = UMTL_MAX_COLOR + 1; break;
			default: { uint32_t nan = 0x7fc00000u; memcpy(&u.rb.color[0].clear[1], &nan, 4); } break;
			}
		} else
			st->in_rp = 1;
		break;
	}
	case 8: case 9: {            /* buffer to buffer */
		if (!st->nb) { u.h.op = UMTL_OP_NOP; sz = 8; break; }
		int a = (int)(rnd() % (uint64_t)st->nb), b = (int)(rnd() % (uint64_t)st->nb);
		u.h.op = UMTL_OP_COPY_BUFFER; u.cp.src = st->b[a]; u.cp.dst = st->b[b];
		uint64_t m = st->bl[a] < st->bl[b] ? st->bl[a] : st->bl[b];
		u.cp.size = 1 + rnd() % m; u.cp.src_offset = rnd() % (st->bl[a] - u.cp.size + 1);
		u.cp.dst_offset = rnd() % (st->bl[b] - u.cp.size + 1);
		if (mut) { if (rnd() % 2) u.cp.size = st->bl[a] - u.cp.src_offset + 1; else u.cp.dst_offset = nudge(st->bl[b] - u.cp.size); }
		sz = sizeof(u.cp); break;
	}
	case 10: case 11: {          /* texture <-> buffer, a region of one level/slice */
		if (!st->nb || !st->nt) { u.h.op = UMTL_OP_NOP; sz = 8; break; }
		int i = (int)(rnd() % (uint64_t)st->nt), bi = (int)(rnd() % (uint64_t)st->nb);
		const struct umtl_pixfmt *f = umtl_pixfmt(st->tfmt[i]);
		u.h.op = rnd() % 2 ? UMTL_OP_COPY_TEX_TO_BUF : UMTL_OP_COPY_BUF_TO_TEX; u.ct.texture = st->t[i]; u.ct.buffer = st->b[bi];
		u.ct.level = (uint32_t)(rnd() % st->tm[i]); u.ct.slice = (uint32_t)(rnd() % st->tsl[i]);
		uint32_t lw = st->tw[i] >> u.ct.level, lh = st->th[i] >> u.ct.level;
		lw = lw ? lw : 1; lh = lh ? lh : 1;
		u.ct.w = 1 + (uint32_t)(rnd() % lw); u.ct.hgt = 1 + (uint32_t)(rnd() % lh); u.ct.d = 1;
		u.ct.x = (uint32_t)(rnd() % (lw - u.ct.w + 1)); u.ct.y = (uint32_t)(rnd() % (lh - u.ct.hgt + 1));
		u.ct.bytes_per_row = u.ct.w * f->bytes + (uint32_t)(rnd() % 2) * f->bytes;
		uint64_t span = (uint64_t)(u.ct.hgt - 1) * u.ct.bytes_per_row + (uint64_t)u.ct.w * f->bytes;
		if (span > st->bl[bi]) { u.ct.hgt = 1; u.ct.w = 1; u.ct.x = 0; u.ct.y = 0; span = f->bytes; u.ct.bytes_per_row = f->bytes; }
		if (span > st->bl[bi]) { u.h.op = UMTL_OP_NOP; sz = 8; break; }
		u.ct.buffer_offset = rnd() % (st->bl[bi] - span + 1);
		if (mut) {
			switch (rnd() % 4) {
			case 0: u.ct.x = lw - u.ct.w + 1; break;
			case 1: u.ct.buffer_offset = st->bl[bi] - span + 1; break;
			case 2: u.ct.level = st->tm[i]; break;
			default: u.ct.bytes_per_row = u.ct.w * f->bytes - 1; break;
			}
		}
		sz = sizeof(u.ct); break;
	}
	case 12: case 13: {          /* fill */
		if (!st->nb) { u.h.op = UMTL_OP_NOP; sz = 8; break; }
		int i = (int)(rnd() % (uint64_t)st->nb);
		u.h.op = UMTL_OP_FILL_BUFFER; u.fb.buffer = st->b[i]; u.fb.size = 1 + rnd() % st->bl[i];
		u.fb.offset = rnd() % (st->bl[i] - u.fb.size + 1); u.fb.value = (uint8_t)rnd();
		if (mut) u.fb.size = st->bl[i] - u.fb.offset + 1;
		sz = sizeof(u.fb); break;
	}
	case 14: {                   /* sync a managed resource */
		int i, n = 0;
		for (i = 0; i < st->nb && n < 1; i++)
			if (st->bst[i] == UMTL_STORAGE_MANAGED) { u.de.handle = st->b[i]; n++; }
		for (i = 0; i < st->nt && n < 1; i++)
			if (st->tst[i] == UMTL_STORAGE_MANAGED) { u.de.handle = st->t[i]; n++; }
		if (!n) { u.h.op = UMTL_OP_NOP; sz = 8; break; }
		u.h.op = UMTL_OP_SYNC_RESOURCE; sz = sizeof(u.de);
		if (mut) u.de.handle = (uint32_t)nudge(u.de.handle);
		break;
	}
	case 100:
		u.h.op = UMTL_OP_RENDER_END; st->in_rp = 0;
		if (mut) sz = 16;
		break;
	case 15: {                   /* library over guest memory */
		if (st->nlib == SH_MAX) { u.h.op = UMTL_OP_NOP; break; }
		u.h.op = UMTL_OP_LIBRARY_CREATE; sz = sizeof(u.lc);
		u.lc.handle = sh_handle(st); u.lc.mem = rnd() % 2 ? T_MEM_ID : T_RO_ID;
		u.lc.offset = rnd() % (T_MEM_SIZE / 2); u.lc.length = 1 + rnd() % (T_MEM_SIZE / 2);
		if (mut) switch (rnd() % 3) { case 0: u.lc.length = 0; break; case 1: u.lc.offset = T_MEM_SIZE - u.lc.length + 1; break;
		         default: u.lc.mem = 0; }
		else st->lib[st->nlib++] = u.lc.handle;
		break;
	}
	case 16: {                   /* function of a library (built in big: up to UMTL_MAX_FCONST constants) */
		if (!st->nlib || st->nfn == SH_MAX) { u.h.op = UMTL_OP_NOP; break; }
		static const char *const names[] = { "SimpleColorVertex", "SimpleColorFragment", "bad", "v_main", "x" };
		static const uint8_t fct[] = { 33, 3, 53, 49, 6, 85, 16, 31 };   /* UInt Float Bool UChar Float4 ULong Half Int3 */
		const char *nm = names[rnd() % 5];
		uint32_t nl = (uint32_t)strlen(nm);
		/* h8: mostly none, sometimes a few, now and then up to the maximum (VideoToolbox sends 241) */
		uint32_t nc = rnd() % 4 ? 0 : rnd() % 8 ? 1 + (uint32_t)(rnd() % 4) : 1 + (uint32_t)(rnd() % UMTL_MAX_FCONST);
		if (mut && rnd() % 4 == 0)
			nc = UMTL_MAX_FCONST + 1;
		struct umtl_function_create fc;
		memset(&fc, 0, sizeof(fc));
		sz = (uint32_t)((sizeof(fc) + nl + 7) & ~7u);
		memset(big, 0, sz + nc * sizeof(struct umtl_fconst) + 64);
		fc.h.op = UMTL_OP_FUNCTION_CREATE; fc.handle = sh_handle(st); fc.library = st->lib[rnd() % (uint64_t)st->nlib];
		fc.name_len = nl;
		fc.nconst = (uint16_t)nc;
		memcpy(big + sizeof(fc), nm, nl);
		uint32_t base = (uint32_t)(rnd() % 1000);
		for (uint32_t i = 0; i < nc; i++, sz += (uint32_t)sizeof(struct umtl_fconst)) {
			struct umtl_fconst c;
			memset(&c, 0, sizeof(c));
			c.type = fct[rnd() % sizeof(fct)];
			uint32_t vs = umtl_fc_size(c.type);
			for (uint32_t b = 0; b < vs; b++)
				c.value[b] = (uint8_t)rnd();
			if (c.type == 53)
				c.value[0] &= 1;
			if (rnd() % 16 == 0) {
				c.index = UMTL_FC_NAMED;
				c.name_len = (uint8_t)snprintf(c.name, sizeof(c.name), "k%u_%u", base, i);
			} else {
				c.index = (uint16_t)(base + i);   /* distinct; below UMTL_FC_NAMED */
			}
			memcpy(big + sz, &c, sizeof(c));
		}
		fc.flags = (uint16_t)(rnd() % 4);   /* 0.6: SPECIALIZED, AS_NAME (its name after the constants) */
		if (fc.flags & UMTL_FN_AS_NAME) {
			static const char *const as[] = { "custom_fn", "f", "a_very_long_specialized_name_0123456789" };
			const char *a = as[rnd() % 3];
			uint32_t al = (uint32_t)strlen(a);
			memcpy(big + sz, &al, 4);
			memcpy(big + sz + 8, a, al);
			sz += (8 + al + 7) & ~7u;
		}
		uint8_t *c0 = big + ((sizeof(fc) + nl + 7) & ~7u);   /* the first constant, if any */
		if (mut) switch (rnd() % 9) { case 0: big[sizeof(fc)] = ' '; break; case 1: fc.name_len = nl + 9; break;
		         case 2: big[sizeof(fc)] = '-'; break; case 3: fc.flags |= 4; break;
		         case 4: fc.flags ^= UMTL_FN_AS_NAME; break;
		         case 5: if (nc > 1) memcpy(c0 + sizeof(struct umtl_fconst), c0, sizeof(struct umtl_fconst)); break;
		         case 6: if (nc) c0[2] = 2; break;                 /* no such type */
		         case 7: fc.nconst = (uint16_t)nudge(fc.nconst); break;
		         default: fc.library = (uint32_t)nudge(fc.library); }
		else st->fn[st->nfn++] = fc.handle;
		fc.h.size = sz;
		memcpy(big, &fc, sizeof(fc));
		src = big;
		break;
	}
	case 17: case 18: {          /* render pipeline (never inside a command buffer) */
		if (!st->nfn || st->in_cb || st->npso == SH_MAX) { u.h.op = UMTL_OP_NOP; break; }
		static const uint32_t pf[] = { 80, 70, 81, 115, 0 };
		u.h.op = UMTL_OP_RENDER_PSO_CREATE; sz = sizeof(u.pc);
		u.pc.handle = st->links_kind ? st->links_pso : sh_handle(st); u.pc.cookie = (uint32_t)rnd();
		st->links_kind = 0;
		u.pc.vertex_fn = st->fn[rnd() % (uint64_t)st->nfn];
		u.pc.fragment_fn = rnd() % 4 ? st->fn[rnd() % (uint64_t)st->nfn] : 0;
		u.pc.ncolor = (uint32_t)(rnd() % (UMTL_MAX_COLOR + 1));
		for (uint32_t i = 0; i < u.pc.ncolor; i++) {
			struct umtl_color_blend *cbl = &u.pc.color[i];
			cbl->pixel_format = pf[rnd() % 5]; cbl->write_mask = (uint8_t)(rnd() % 0x20); cbl->blend = (uint8_t)(rnd() % 2);
			cbl->rgb_op = (uint8_t)(rnd() % 5); cbl->alpha_op = (uint8_t)(rnd() % 5);
			cbl->src_rgb = (uint8_t)(rnd() % 19); cbl->dst_rgb = (uint8_t)(rnd() % 19);
			cbl->src_alpha = (uint8_t)(rnd() % 19); cbl->dst_alpha = (uint8_t)(rnd() % 19);
		}
		u.pc.sample_count = 1; u.pc.topology_class = (uint32_t)(rnd() % 4);
		u.pc.flags = (uint32_t)(rnd() % 16);
		if (u.pc.flags & UMTL_PSO_VERTEX_DESC) {
			u.pc.nlayouts = (uint32_t)(rnd() % 4); u.pc.nattrs = (uint32_t)(rnd() % 6);
			for (uint32_t i = 0; i < u.pc.nlayouts; i++)
				u.pc.layout[i] = (struct umtl_vtx_layout){ i * 3 % UMTL_MAX_VBUF, 4 * (uint32_t)(rnd() % 64),
				                                           (uint32_t)(rnd() % 5), (uint32_t)(rnd() % 3) };
			for (uint32_t i = 0; i < u.pc.nattrs; i++) {
				uint32_t f = 1 + (uint32_t)(rnd() % 55);
				if (f == 43 || f == 44) f = 31;
				u.pc.attr[i] = (struct umtl_vtx_attr){ i, f, 4 * (uint32_t)(rnd() % 32), (uint32_t)(rnd() % UMTL_MAX_VBUF) };
			}
		}
		if (mut) switch (rnd() % 6) {
			case 0: u.pc.sample_count = 4; break;
			case 1: u.pc.ncolor = UMTL_MAX_COLOR + 1; break;
			case 2: u.pc.color[UMTL_MAX_COLOR - 1].write_mask = 1; u.pc.ncolor = 1; break;
			case 3: u.pc.flags |= UMTL_PSO_VERTEX_DESC; u.pc.nattrs = 2; u.pc.attr[1] = u.pc.attr[0]; u.pc.attr[0].format = 31; break;
			case 4: u.pc.depth_format = 80; break;
			default: u.pc.vertex_fn = (uint32_t)nudge(u.pc.vertex_fn);
		}
		else st->pso[st->npso++] = u.pc.handle;
		break;
	}
	case 19: {                   /* compute pipeline (never inside a command buffer) */
		if (!st->nfn || st->in_cb || st->ncpso == SH_MAX) { u.h.op = UMTL_OP_NOP; break; }
		static const uint32_t mt[] = { 0, 0, 1, 32, 64, 256, 1000, 1024 };
		u.h.op = UMTL_OP_COMPUTE_PSO_CREATE; sz = sizeof(u.cc);
		u.cc.handle = st->links_kind ? st->links_pso : sh_handle(st);
		st->links_kind = 0;
		u.cc.cookie = (uint32_t)rnd(); u.cc.function = st->fn[rnd() % (uint64_t)st->nfn];
		if (st->nsf && rnd() % 3 == 0)   /* 0.7: a stitched graph */
			u.cc.function = st->sf[rnd() % (uint64_t)st->nsf];
		u.cc.max_threads = pick(mt, 8);
		if (mut) switch (rnd() % 4) { case 0: u.cc.max_threads = 1025; break; case 1: u.cc.flags = 1; break;
		         case 2: u.cc._pad = 1; break; default: u.cc.function = (uint32_t)nudge(u.cc.function); }
		else { st->cpso[st->ncpso] = u.cc.handle; st->cmax[st->ncpso++] = u.cc.max_threads ? u.cc.max_threads : 1024; }
		break;
	}
	case 21: {                   /* 0.6: linked functions, then (next record) the create they name */
		if (!st->nfn || st->in_cb || st->npso == SH_MAX || st->ncpso == SH_MAX) { u.h.op = UMTL_OP_NOP; break; }
		int compute = (int)(rnd() % 2);
		uint32_t n = 1 + (uint32_t)(rnd() % (uint64_t)(st->nfn < 8 ? st->nfn : 8));
		int start = (int)(rnd() % (uint64_t)st->nfn);
		u.h.op = UMTL_OP_PSO_LINKS; sz = (uint32_t)(sizeof(struct umtl_pso_links) + n * sizeof(struct umtl_link));
		struct umtl_pso_links pl = { u.h, sh_handle(st), n };
		memcpy(u.raw, &pl, sizeof(pl));
		for (uint32_t i = 0; i < n; i++) {   /* distinct functions: never one twice in a stage and list */
			struct umtl_link l = { st->fn[(start + (int)i) % st->nfn],
			                       (uint8_t)(compute ? UMTL_STAGE_COMPUTE : rnd() % 2), (uint8_t)(rnd() % 3), 0 };
			memcpy(u.raw + sizeof(pl) + i * sizeof(l), &l, sizeof(l));
		}
		if (mut) switch (rnd() % 5) {
			case 0: u.raw[sizeof(pl) + 4] = compute ? UMTL_STAGE_FRAGMENT : UMTL_STAGE_COMPUTE; break;   /* wrong kind */
			case 1: u.raw[sizeof(pl) + 5] = 3; break;
			case 2: { uint32_t z = 0; memcpy(u.raw + 12, &z, 4); break; }
			case 3: if (n > 1) memcpy(u.raw + sizeof(pl) + 8, u.raw + sizeof(pl), 8); else u.raw[sizeof(pl) + 6] = 1; break;
			default: { uint32_t f = (uint32_t)nudge(st->fn[start]); memcpy(u.raw + sizeof(pl), &f, 4); }
		}
		st->links_kind = 1 + compute;
		st->links_pso = pl.pso;
		break;
	}
	case 22:                     /* 0.7: stitched library over live functions */
		if (!st->nfn || st->nsl == SH_MAX) { u.h.op = UMTL_OP_NOP; break; }
		sz = gen_stitched(st, u.raw, mut);
		break;
	case 23: {                   /* 0.7: a function of a stitched library (a graph's name, or not: the pipeline says) */
		if (!st->nsl || st->nsf == SH_MAX) { u.h.op = UMTL_OP_NOP; break; }
		static const char *const gn[] = { "g0", "ci_kernel_0", "a_longer_graph_name", "nope" };
		const char *nm = gn[rnd() % 4];
		uint32_t nl = (uint32_t)strlen(nm);
		sz = (uint32_t)((sizeof(u.fc) + nl + 7) & ~7u);
		u.fc.h.op = UMTL_OP_FUNCTION_CREATE; u.fc.handle = sh_handle(st); u.fc.library = st->sl[rnd() % (uint64_t)st->nsl];
		u.fc.name_len = nl;
		memcpy(u.raw + sizeof(u.fc), nm, nl);
		if (mut) u.fc.library = (uint32_t)nudge(u.fc.library); else st->sf[st->nsf++] = u.fc.handle;
		break;
	}
	case 20:                     /* compute pass */
		u.h.op = UMTL_OP_COMPUTE_BEGIN;
		if (mut) sz = 16; else { st->in_cp = 1; st->cpso_bound = 0; }
		break;
	case 200:
		u.h.op = UMTL_OP_COMPUTE_END; st->in_cp = 0;
		if (mut) sz = 16;
		break;
	case 201:                    /* bind a compute pipeline */
		if (!st->ncpso) { u.h.op = UMTL_OP_NOP; break; }
		{
			int i = (int)(rnd() % (uint64_t)st->ncpso);
			u.h.op = UMTL_OP_SET_COMPUTE_PSO; sz = sizeof(u.de); u.de.handle = st->cpso[i];
			if (mut) u.de.handle = rnd() % 2 && st->npso ? st->pso[0] : (uint32_t)nudge(u.de.handle);
			else { st->cpso_bound = 1; st->cbound_max = st->cmax[i]; }
		}
		break;
	case 202:                    /* stage-2 buffer or bytes */
		if (rnd() % 2) {
			u.h.op = UMTL_OP_SET_BUFFER; sz = sizeof(u.sb);
			u.sb.stage = UMTL_STAGE_COMPUTE; u.sb.index = (uint32_t)(rnd() % UMTL_MAX_VBUF);
			if (st->nb && rnd() % 4) {
				int i = (int)(rnd() % (uint64_t)st->nb);
				u.sb.buffer = st->b[i]; u.sb.offset = rnd() % (st->bl[i] + 1);
			}
			if (mut) u.sb.stage = (uint32_t)(rnd() % 2);
		} else {
			uint32_t n = 1 + (uint32_t)(rnd() % 64);
			u.sy.h.op = UMTL_OP_SET_BYTES; u.sy.stage = UMTL_STAGE_COMPUTE; u.sy.index = (uint32_t)(rnd() % UMTL_MAX_VBUF);
			u.sy.length = n; sz = (uint32_t)((sizeof(u.sy) + n + 7) & ~7u);
			for (uint32_t i = 0; i < n; i++) u.raw[sizeof(u.sy) + i] = (uint8_t)rnd();
			if (mut) u.sy.stage = 3;
		}
		break;
	case 203: case 204: {        /* dispatch: threadgroups or threads, inside the bound pipeline's maximum */
		if (!st->cpso_bound) { u.h.op = UMTL_OP_NOP; break; }
		u.h.op = UMTL_OP_DISPATCH; sz = sizeof(u.dp);
		uint32_t left = st->cbound_max;
		int threads = rnd() % 2;
		for (int a = 0; a < 3; a++) {
			u.dp.tg[a] = 1 + (uint32_t)(rnd() % (left < 64 ? left : 64));
			left /= u.dp.tg[a];
			if (!left) left = 1;
			if (threads) {
				u.dp.grid[a] = 1 + (uint32_t)(rnd() % (a ? 64 : 3000));   /* <= 2^30 groups in all */
				u.dp.groups[a] = (u.dp.grid[a] + u.dp.tg[a] - 1) / u.dp.tg[a];
			} else
				u.dp.groups[a] = 1 + (uint32_t)(rnd() % (a ? 64 : 600));
		}
		u.dp.threadgroup_mem = (uint32_t)(rnd() % 4 ? rnd() % 4096 : rnd() % (UMTL_MAX_TG_MEM + 1));
		if (mut) switch (rnd() % 5) { case 0: u.dp.tg[0] = st->cbound_max + 1; break; case 1: u.dp.groups[1] = 0; break;
		         case 2: u.dp.threadgroup_mem = UMTL_MAX_TG_MEM + 1; break;
		         case 3: u.dp.grid[2] = u.dp.grid[2] ? 0 : 1; break; default: u.dp.groups[0] += 1; }
		break;
	}
	case 101:                    /* bind a pipeline */
		if (!st->npso) { u.h.op = UMTL_OP_NOP; break; }
		u.h.op = UMTL_OP_SET_RENDER_PSO; sz = sizeof(u.de); u.de.handle = st->pso[rnd() % (uint64_t)st->npso];
		if (mut) u.de.handle = (uint32_t)nudge(u.de.handle); else st->pso_bound = 1;
		break;
	case 102:                    /* bind a buffer (or unbind) */
		u.h.op = UMTL_OP_SET_BUFFER; sz = sizeof(u.sb);
		u.sb.stage = (uint32_t)(rnd() % 2); u.sb.index = (uint32_t)(rnd() % UMTL_MAX_VBUF);
		if (st->nb && rnd() % 4) {
			int i = (int)(rnd() % (uint64_t)st->nb);
			u.sb.buffer = st->b[i]; u.sb.offset = rnd() % (st->bl[i] + 1);
			if (mut) u.sb.offset = st->bl[i] + 1;
		} else if (mut)
			u.sb.offset = 4;
		break;
	case 103: {                  /* inline bytes */
		uint32_t n = 1 + (uint32_t)(rnd() % 256);
		if (rnd() % 16 == 0) n = UMTL_MAX_INLINE - (uint32_t)(rnd() % 8);
		if (n > sizeof(u.raw) - sizeof(u.sy)) n = (uint32_t)(sizeof(u.raw) - sizeof(u.sy));
		u.sy.h.op = UMTL_OP_SET_BYTES; u.sy.stage = (uint32_t)(rnd() % 2); u.sy.index = (uint32_t)(rnd() % UMTL_MAX_VBUF);
		u.sy.length = n; sz = (uint32_t)((sizeof(u.sy) + n + 7) & ~7u);
		for (uint32_t i = 0; i < n; i++) u.raw[sizeof(u.sy) + i] = (uint8_t)rnd();
		if (mut) { if (rnd() % 2) u.sy.length = 0; else u.sy.length = n + 8; }
		break;
	}
	case 104:                    /* viewport */
		u.h.op = UMTL_OP_SET_VIEWPORT; sz = sizeof(u.vp);
		u.vp.x = (float)(rnd() % 100) - 50; u.vp.y = (float)(rnd() % 100) - 50;
		u.vp.w = (float)(rnd() % 5000); u.vp.hgt = (float)(rnd() % 5000) - 100; u.vp.znear = 0; u.vp.zfar = 1;
		if (mut) { uint32_t nan = 0x7fc00000u; memcpy(&u.vp.w, &nan, 4); }
		break;
	case 105:                    /* scissor inside the target */
		u.h.op = UMTL_OP_SET_SCISSOR; sz = sizeof(u.sc);
		u.sc.x = (uint32_t)(rnd() % st->pw); u.sc.y = (uint32_t)(rnd() % st->ph);
		u.sc.w = (uint32_t)(rnd() % (st->pw - u.sc.x + 1)); u.sc.hgt = (uint32_t)(rnd() % (st->ph - u.sc.y + 1));
		if (mut) u.sc.w = st->pw - u.sc.x + 1;
		break;
	case 106:                    /* raster state */
		u.h.op = UMTL_OP_SET_RASTER; sz = sizeof(u.ra);
		u.ra.cull = (uint32_t)(rnd() % 3); u.ra.winding = (uint32_t)(rnd() % 2);
		if (mut) u.ra.fill = 1;
		break;
	case 107:                    /* draw */
		if (!st->pso_bound) { u.h.op = UMTL_OP_NOP; break; }
		u.h.op = UMTL_OP_DRAW; sz = sizeof(u.dr);
		u.dr.primitive = (uint32_t)(rnd() % 5); u.dr.vertex_start = (uint32_t)(rnd() % 1000);
		u.dr.vertex_count = (uint32_t)(rnd() % 10000); u.dr.instance_count = (uint32_t)(rnd() % 4);
		u.dr.base_instance = (uint32_t)(rnd() % 4);
		if (mut) switch (rnd() % 3) { case 0: u.dr.primitive = 5; break; case 1: u.dr.vertex_count = (1u << 28) + 1; break;
		         default: u.dr.vertex_start = UINT32_MAX; u.dr.vertex_count = 2; }
		break;
	default: {                   /* stats query or nop */
		struct umtl_stats_query q; memset(&q, 0, sizeof(q)); q.h.op = UMTL_OP_STATS_QUERY; q.cookie = (uint32_t)rnd();
		memcpy(&u, &q, sizeof(q)); sz = sizeof(q); break;
	}
	}
	if (src == (const uint8_t *)&u)
		u.h.size = sz;
	memcpy(buf, src, sz);
	return sz;
}

int
main(int argc, char **argv)
{
	long iters = argc > 1 ? atol(argv[1]) : 200000;
	if (argc > 2)
		rs = strtoull(argv[2], NULL, 0) | 1;
	static uint8_t stream[1 << 18];
	static struct sh st;
	long recs = 0, stateful = 0, valid = 0;
	for (long it = 0; it < iters; it++) {
		size_t n = 0;
		int mode = (int)(rnd() % 4);   /* 0: random records; 1-3: stateful */
		if (mode == 0 ? rnd() % 4 != 0 : 1) {
			struct umtl_hello he = { { UMTL_OP_HELLO, 0, sizeof(he) }, UMTL_VERSION_MAJOR, 0, 0 };
			memcpy(stream, &he, sizeof(he));
			n = sizeof(he);
		}
		if (mode) {
			memset(&st, 0, sizeof(st));
			stateful++;
			int k = 1 + (int)(rnd() % 160);
			for (int i = 0; i < k && !st.dead && n + UMTL_MAX_RECORD < sizeof(stream); i++, recs++)
				n += gen_valid(&st, stream + n);
		} else {
			int k = 1 + (int)(rnd() % 40);
			for (int i = 0; i < k && n + 1536 < sizeof(stream); i++, recs++)
				n += gen(stream + n);
		}
		if (!mode) {
			run_stream(stream, n);
			continue;
		}
		/* oracle: an unmutated stateful stream is valid, so the decoder must accept every record of it */
		int err = run_stream_b(stream, n, 1ull << 34);
		if (!st.dead && err) {
			fprintf(stderr, "fuzz_umtl: valid stream %ld rejected (error %d); rerun with UMTL_FUZZ_VERBOSE=1\n", it, err);
			abort();
		}
		valid += !st.dead;
	}
	printf("fuzz_umtl: %ld streams (%ld stateful, %ld valid and all accepted), %ld records, no crash; engine reached: %d creates, %d destroys, "
	    "%d cb, %d commits, %d passes, %d copies, %d fills, %d syncs; M3: %d libraries, %d functions, %d pipelines, "
	    "%d state sets, %d draws; 0.5: %d compute pipelines, %d compute passes, %d dispatches; 0.6: %d linked "
	    "pipelines; 0.7: %d stitched libraries, %d graphs; function constants %d (at most %d in one function); 0.9: %d "
	    "textures refused\n", iters, stateful, valid,
	    recs, reach.created, reach.destroyed, reach.cbs, reach.commits, reach.passes, reach.copies, reach.fills,
	    reach.syncs, reach.libs, reach.fns, reach.psos, reach.sets, reach.draws, reach.cpsos, reach.cpasses,
	    reach.dispatches, reach.links, reach.stitched, reach.graphs, reach.fconsts, reach.fcmax, reach.refused);
	return 0;
}
#endif
