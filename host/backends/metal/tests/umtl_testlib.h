/*
 * Test helpers for the UMTL decoder: a fake memory-object table and a null engine that checks what it is given.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMTL_TESTLIB_H
#define UMTL_TESTLIB_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../umtl_decode.h"

#define T_MEM_ID   7u
#define T_MEM_SIZE (1u << 20)
#define T_RO_ID    8u          /* read-only object: resolve(write=1) fails */

static uint8_t t_mem[T_MEM_SIZE];

static void *
t_resolve(void *ctx, uint32_t mem, uint64_t off, uint64_t len, int write)
{
	(void)ctx;
	if ((mem != T_MEM_ID && mem != T_RO_ID) || (mem == T_RO_ID && write))
		return NULL;
	if (off > T_MEM_SIZE || len > T_MEM_SIZE - off || len == 0)
		return NULL;
	return t_mem + off;
}

struct t_counts { int created, destroyed, cbs, commits, passes, copies, fills, syncs, libs, fns, psos, sets, draws,
                   cpsos, cpasses, dispatches, links, linked, stitched, graphs, fconsts, fcmax, refused, texsets; };
static struct t_counts tc;

/* Every engine entry re-checks the invariants the decoder promises (the fuzzer relies on these aborts). */
static void
t_check_obj(const struct umtl_obj *o)
{
	if (!o || !o->handle || o->refused)   /* 0.9: a refused texture never reaches the engine again */
		abort();
	if (o->type == UMTL_OBJ_BUFFER && (o->length == 0 || (o->mem && (!o->host || o->host < (void *)t_mem ||
	    (const uint8_t *)o->host + o->length > t_mem + T_MEM_SIZE))))
		abort();
	if (o->type == UMTL_OBJ_TEXTURE && (!o->fmt || !o->width || !o->height || !o->mips))
		abort();
}
static int t_create(void *e, struct umtl_obj *o) { (void)e; t_check_obj(o); tc.created++; return 0; }
/* 0.9: the fake device makes no 8x textures and nothing 93 or 4093 wide (refused, not slot errors: the fuzzer's
   stateful textures reach it); 4091 wide: out of memory (a real engine error, still fatal) */
static int t_tex_create(void *e, struct umtl_obj *o)
{
	t_check_obj(o);
	if (o->samples == 8 || o->width % 1000 == 93) {
		o->refuse_why = o->samples == 8 ? UMTL_REFUSE_SAMPLES : UMTL_REFUSE_SHAPE;
		tc.refused++;
		return -UMTL_DE_NOTSUP;
	}
	if (o->width == 4091)
		return -UMTL_DE_NOMEM;
	return t_create(e, o);
}
static void t_destroy(void *e, struct umtl_obj *o)
{
	(void)e;
	if (!o->refused)                   /* DESTROY of a refused texture reaches the engine (eng NULL): allowed */
		t_check_obj(o);
	tc.destroyed++;
}
static int t_set_tex(void *e, uint32_t st, uint32_t i, struct umtl_obj *t)
{
	(void)e;
	if (st > 2 || i >= UMTL_MAX_TEXSLOT || (t && t->type != UMTL_OBJ_TEXTURE))
		abort();
	if (t)
		t_check_obj(t);
	tc.texsets++;
	return 0;
}
static int t_cb_begin(void *e, uint32_t cb) { (void)e; (void)cb; tc.cbs++; return 0; }
static int t_cb_commit(void *e, uint32_t cb, uint32_t fi, uint64_t v)
{
	(void)e; (void)cb; (void)v;
	if (fi >= UMGPU_FENCE_COUNT)
		abort();
	tc.commits++;
	return 0;
}
static int t_render_begin(void *e, const struct umtl_render_desc *d)
{
	(void)e;
	if (d->ncolor > UMTL_MAX_COLOR || (!d->ncolor && !d->depth.tex && !d->stencil.tex))
		abort();
	for (uint32_t i = 0; i < d->ncolor; i++)
		if (d->color[i].tex)
			t_check_obj(d->color[i].tex);
	if (d->depth.tex)
		t_check_obj(d->depth.tex);
	if (d->stencil.tex)
		t_check_obj(d->stencil.tex);
	tc.passes++;
	return 0;
}
static int t_render_end(void *e) { (void)e; return 0; }
static int t_copy_buffer(void *e, struct umtl_obj *a, uint64_t so, struct umtl_obj *b, uint64_t dof, uint64_t n)
{
	(void)e;
	t_check_obj(a);
	t_check_obj(b);
	if (so + n > a->length || dof + n > b->length || so + n < so)
		abort();
	if (a->host && b->host)
		memmove((uint8_t *)b->host + dof, (const uint8_t *)a->host + so, n);   /* ASan sees any overrun */
	tc.copies++;
	return 0;
}
static int t_copy_tex_buf(void *e, int to_buf, struct umtl_obj *t, uint32_t level, uint32_t slice,
                          const uint32_t org[3], const uint32_t ext[3], struct umtl_obj *b, uint64_t off,
                          uint32_t bpr, uint32_t bpi)
{
	(void)e; (void)to_buf; (void)level; (void)slice; (void)org;
	t_check_obj(t);
	t_check_obj(b);
	if (b->host) {
		uint64_t row = (uint64_t)ext[0] * t->fmt->bytes;
		for (uint32_t z = 0; z < ext[2]; z++)
			for (uint32_t y = 0; y < ext[1]; y++)
				memset((uint8_t *)b->host + off + (uint64_t)z * bpi + (uint64_t)y * bpr, 0x5a, row);
	}
	tc.copies++;
	return 0;
}
static int t_fill(void *e, struct umtl_obj *b, uint64_t off, uint64_t n, uint8_t v)
{
	(void)e;
	t_check_obj(b);
	if (b->host)
		memset((uint8_t *)b->host + off, v, n);
	tc.fills++;
	return 0;
}
static int t_sync(void *e, struct umtl_obj *o) { (void)e; t_check_obj(o); tc.syncs++; return 0; }

/* M3 */
static volatile uint8_t t_sink;
static int t_library(void *e, struct umtl_obj *o, const void *p, uint64_t n)
{
	(void)e;
	t_check_obj(o);
	if (o->type != UMTL_OBJ_LIBRARY || !n || n > UMTL_MAX_LIBRARY || (const uint8_t *)p < t_mem ||
	    (const uint8_t *)p + n > t_mem + T_MEM_SIZE)
		abort();
	t_sink = ((const uint8_t *)p)[n - 1];
	tc.libs++;
	return 0;
}
static int t_function(void *e, struct umtl_obj *o)
{
	(void)e;
	t_check_obj(o);
	if (o->type != UMTL_OBJ_FUNCTION || !o->name || !o->name[0] || strlen(o->name) > UMTL_MAX_NAME || !o->lib ||
	    o->lib->type != UMTL_OBJ_LIBRARY || (o->fn_flags & ~(UMTL_FN_SPECIALIZED | UMTL_FN_AS_NAME)) ||
	    !(o->fn_flags & UMTL_FN_AS_NAME) != !o->as_name ||
	    (o->as_name && (!o->as_name[0] || strlen(o->as_name) > UMTL_MAX_NAME)) || o->nfc > UMTL_MAX_FCONST ||
	    (o->nfc && !o->fc))
		abort();
	tc.fns++;
	tc.fconsts += (int)o->nfc;
	if ((int)o->nfc > tc.fcmax)
		tc.fcmax = (int)o->nfc;
	return 0;
}
/* 0.6: the links a create was given: live functions, stages of its kind, lists in range, no repeat */
static void t_check_links(const struct umtl_links *l, int compute)
{
	tc.linked = 0;
	if (!l)
		return;
	if (!l->n || l->n > UMTL_MAX_LINKS)
		abort();
	for (uint32_t i = 0; i < l->n; i++) {
		const struct umtl_link_desc *e = &l->e[i];
		if (!e->fn || e->fn->type != UMTL_OBJ_FUNCTION || e->list > UMTL_LINK_BINARY ||
		    (compute ? e->stage != UMTL_STAGE_COMPUTE : e->stage > UMTL_STAGE_FRAGMENT))
			abort();
		for (uint32_t k = 0; k < i; k++)
			if (l->e[k].fn == e->fn && l->e[k].stage == e->stage && l->e[k].list == e->list)
				abort();
	}
	tc.links++;
	tc.linked = (int)l->n;
}

static int t_pso(void *e, struct umtl_obj *o, const struct umtl_pso_desc *d, struct umtl_resp_pso *r)
{
	(void)e;
	t_check_obj(o);
	if (!d->vfn || d->vfn->type != UMTL_OBJ_FUNCTION || (d->ffn && d->ffn->type != UMTL_OBJ_FUNCTION) ||
	    d->ncolor > UMTL_MAX_COLOR || d->nlayouts > UMTL_MAX_VBUF || d->nattrs > UMTL_MAX_VBUF || !r)
		abort();
	for (uint32_t i = 1; i < d->nattrs; i++)
		if (d->attr[i].index <= d->attr[i - 1].index)
			abort();
	t_check_links(d->links, 0);
	r->status = strcmp(d->vfn->name, "bad") ? 0 : -45;
	if (r->status)
		strcpy(r->msg, "refused");
	tc.psos++;
	return 0;
}
static int t_set_pso(void *e, struct umtl_obj *o)
{
	(void)e;
	t_check_obj(o);
	if (o->type != UMTL_OBJ_RENDER_PSO)
		abort();
	tc.sets++;
	return 0;
}
static int t_set_buffer(void *e, uint32_t st, uint32_t i, struct umtl_obj *b, uint64_t off)
{
	(void)e;
	if (st > 2 || i >= UMTL_MAX_VBUF || (b && (b->type != UMTL_OBJ_BUFFER || off > b->length)) || (!b && off))
		abort();
	tc.sets++;
	return 0;
}
static int t_set_bytes(void *e, uint32_t st, uint32_t i, const void *p, uint32_t n)
{
	(void)e;
	if (st > 2 || i >= UMTL_MAX_VBUF || !n || n > UMTL_MAX_INLINE)
		abort();
	t_sink = ((const uint8_t *)p)[n - 1];   /* ASan: the bytes are inside the record */
	tc.sets++;
	return 0;
}
static int t_set_vp(void *e, const float v[6]) { (void)e; (void)v; tc.sets++; return 0; }
static int t_set_sc(void *e, const uint32_t r[4]) { (void)e; (void)r; tc.sets++; return 0; }
static int t_set_ra(void *e, uint32_t c, uint32_t w, uint32_t f)
{
	(void)e;
	if (c > 2 || w > 1 || f)
		abort();
	tc.sets++;
	return 0;
}
static int t_draw(void *e, const struct umtl_draw_desc *d)
{
	(void)e;
	if (!d->vertex_count || !d->instance_count || d->primitive > UMTL_PRIM_TRIANGLE_STRIP)
		abort();
	tc.draws++;
	return 0;
}

/* 0.5: compute */
static int t_in_compute;
static int t_cpso(void *e, struct umtl_obj *o, const struct umtl_compute_desc *d, struct umtl_resp_pso *r)
{
	(void)e;
	t_check_obj(o);
	if (o->type != UMTL_OBJ_COMPUTE_PSO || !d->fn || d->fn->type != UMTL_OBJ_FUNCTION || d->max_threads > 1024 || !r)
		abort();
	t_check_links(d->links, 1);
	r->status = strcmp(d->fn->name, "bad") ? 0 : -45;
	if (r->status)
		strcpy(r->msg, "refused");
	tc.cpsos++;
	return 0;
}
static int t_cbegin(void *e) { (void)e; if (t_in_compute) abort(); t_in_compute = 1; tc.cpasses++; return 0; }
static int t_cend(void *e) { (void)e; if (!t_in_compute) abort(); t_in_compute = 0; return 0; }
static int t_set_cpso(void *e, struct umtl_obj *o)
{
	(void)e;
	t_check_obj(o);
	if (o->type != UMTL_OBJ_COMPUTE_PSO || !t_in_compute)
		abort();
	tc.sets++;
	return 0;
}
static int t_dispatch(void *e, const struct umtl_dispatch_desc *d)
{
	(void)e;
	if (!t_in_compute || d->threadgroup_mem > UMTL_MAX_TG_MEM)
		abort();
	uint64_t ng = 1, nt = 1;
	int grid = d->grid[0] || d->grid[1] || d->grid[2];
	for (int a = 0; a < 3; a++) {
		if (!d->groups[a] || !d->tg[a] || d->tg[a] > UMTL_MAX_TG_THREADS)
			abort();
		if (grid && (!d->grid[a] || d->groups[a] != (d->grid[a] + (uint64_t)d->tg[a] - 1) / d->tg[a]))
			abort();
		ng *= d->groups[a];
		nt *= d->tg[a];
	}
	if (ng > UMTL_MAX_DISPATCH_GROUPS || nt > UMTL_MAX_TG_THREADS)
		abort();
	tc.dispatches++;
	return 0;
}

/* 0.7: a stitched library as the decoder promises it: live functions of other libraries (held), graphs whose
   every index is in range and whose names are unique */
static int t_stitched(void *e, struct umtl_obj *o)
{
	(void)e;
	t_check_obj(o);
	const struct umtl_stitched *st = o->st;
	if (o->type != UMTL_OBJ_LIBRARY || !st || !st->nfn || st->nfn > UMTL_MAX_STITCH_FNS || !st->ngraph ||
	    st->ngraph > UMTL_MAX_STITCH_GRAPHS)
		abort();
	for (uint32_t i = 0; i < st->nfn; i++)
		if (!st->fn[i] || st->fn[i]->type != UMTL_OBJ_FUNCTION || !st->fn[i]->lib || st->fn[i]->lib->st)
			abort();
	for (uint32_t gi = 0; gi < st->ngraph; gi++) {
		const struct umtl_sgraph *g = &st->g[gi];
		if (!g->name || !g->name[0] || strlen(g->name) > UMTL_MAX_NAME || !g->nnode ||
		    g->nnode > UMTL_MAX_STITCH_NODES || (g->output != UMTL_STITCH_NONE && g->output >= g->nnode))
			abort();
		for (uint32_t k = 0; k < gi; k++)
			if (!strcmp(st->g[k].name, g->name))
				abort();
		for (uint32_t k = 0; k < g->nnode; k++) {
			const struct umtl_stitch_node *n = &g->node[k];
			if ((uint32_t)n->arg0 + n->nargs > g->narg || (uint32_t)n->dep0 + n->ndeps > g->ndep ||
			    (n->kind == UMTL_SNODE_EARLY_RETURN ? n->fn != UMTL_STITCH_NONE : n->fn >= st->nfn))
				abort();
			for (uint32_t i = 0; i < n->ndeps; i++)
				if (g->dep[n->dep0 + i] >= g->nnode)
					abort();
		}
		for (uint32_t i = 0; i < g->narg; i++)
			if (g->arg[i].kind < UMTL_SARG_NODE || g->arg[i].kind > UMTL_SARG_THREAD_POSITION_IN_THREADGROUP ||
			    (g->arg[i].kind == UMTL_SARG_NODE && g->arg[i].node >= g->nnode))
				abort();
		tc.graphs++;
	}
	tc.stitched++;
	return 0;
}

static const struct umtl_engine_ops t_engine = {
	.buffer_create = t_create, .texture_create = t_tex_create, .set_texture = t_set_tex, .destroy = t_destroy, .cb_begin = t_cb_begin,
	.cb_commit = t_cb_commit, .render_begin = t_render_begin, .render_end = t_render_end,
	.copy_buffer = t_copy_buffer, .copy_tex_buf = t_copy_tex_buf, .fill_buffer = t_fill, .sync_resource = t_sync,
	.library_create = t_library, .function_create = t_function, .render_pso_create = t_pso,
	.set_render_pso = t_set_pso, .set_buffer = t_set_buffer, .set_bytes = t_set_bytes, .set_viewport = t_set_vp,
	.set_scissor = t_set_sc, .set_raster = t_set_ra, .draw = t_draw,
	.compute_pso_create = t_cpso, .compute_begin = t_cbegin, .compute_end = t_cend, .set_compute_pso = t_set_cpso,
	.dispatch = t_dispatch, .stitched_library_create = t_stitched,
};

static int
t_slot(struct umtl_slot *s, uint64_t budget)
{
	struct umtl_limits lim = { .max_objects = 4096, .max_private_bytes = budget };
	struct umtl_mem_ops mem = { t_resolve, NULL };
	memset(&tc, 0, sizeof(tc));
	t_in_compute = 0;
	return umtl_slot_init(s, &lim, &mem, &t_engine, NULL);
}

#endif
