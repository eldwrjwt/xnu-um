/*
 * Pipeline description -> binding plan (see umtl_plan.h). Field names are those of the translator's --emit-meta
 * output at the pinned version (metal2vulkan 01f1c20, docs/API.md sections 4-5); an unknown shape is a refusal.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "umtl_plan.h"

#include <stdio.h>
#include <string.h>
#include "umtl_json.h"

#define REFUSE(...) do { snprintf(why, cap, __VA_ARGS__); goto refuse; } while (0)

/* the dynamic states the engine sets at every draw (Vulkan 1.3 core) */
static int plan_dyn_ok(uint32_t d)
{
	switch (d) {
	case 0: case 1: case 3: case 4: case 6: case 7: case 8:   /* viewport .. stencil reference */
	case 1000267000: case 1000267001: case 1000267002:        /* cull mode, front face, topology */
	case 1000267006: case 1000267007: case 1000267008:        /* depth test, write, compare */
	case 1000267010: case 1000267011:                         /* stencil test, op */
	case 1000377002: case 1000377004:                         /* depth bias enable, primitive restart */
		return 1;
	default:
		return 0;
	}
}

static int stage_of(const struct ujs *v)
{
	return ujs_is(v, "Vertex") ? 0 : ujs_is(v, "Fragment") ? 1 : ujs_is(v, "Kernel") ? UP_STAGE_KERNEL : -1;
}

/* a render pipeline's slots and push blocks are its vertex and fragment stages', a compute pipeline's its kernel's */
static int stage_ok(const struct uplan *p, int st)
{
	return st >= 0 && (st == UP_STAGE_KERNEL) == !!p->compute;
}

/* a compute stage's specialization key: UPS_*, or -1 */
static int spec_key(const struct ujs *k)
{
	static const char *const ax[3] = { "X", "Y", "Z" };
	const struct ujs *a;
	for (int i = 0; i < 3; i++) {
		if ((a = ujs_get(k, "LocalSize")) && ujs_is(a, ax[i]))
			return UPS_LOCAL_X + i;
		if ((a = ujs_get(k, "WorkgroupSize")) && ujs_is(a, ax[i]))
			return UPS_WG_X + i;
	}
	return ujs_is(k, "FlatLocalSize") ? UPS_FLAT : ujs_is(k, "DeepThreadgroup") ? UPS_DEEP :
	       ujs_is(k, "MultiRegion") ? UPS_MULTI_REGION : -1;
}

static int is_true(const struct ujs *v)
{
	return v && !(v->type == UJS_BOOL && !v->b);   /* anything but false (a missing fact is not proven false) */
}

/* {"stage": "Vertex", "class": "Buffer" | "Texture" | "Sampler", "index": n}: 0 buffer, 1 texture, 2 sampler, -1 */
static int slot_cls(const struct ujs *v, int *stage, uint32_t *index)
{
	*stage = stage_of(ujs_get(v, "stage"));
	const struct ujs *c = ujs_get(v, "class");
	int cls = ujs_is(c, "Buffer") ? 0 : ujs_is(c, "Texture") ? 1 : ujs_is(c, "Sampler") ? 2 : -1;
	uint32_t lim = cls == 0 ? 31 : cls == 1 ? 31 : 16;   /* UMTL_MAX_VBUF, UMTL_MAX_TEXSLOT, UMTL_MAX_SAMPSLOT */
	if (*stage < 0 || cls < 0 || ujs_u32(ujs_get(v, "index"), index) || *index >= lim)
		return -1;
	return cls;
}

static int slot_ref(const struct ujs *v, int *stage, uint32_t *index)
{
	return slot_cls(v, stage, index) == 0 ? 0 : -1;
}

static struct uplan_rslot *find_res(struct uplan *p, int sampler, int stage, uint32_t index)
{
	for (uint32_t i = 0; i < p->nres; i++)
		if (p->res[i].sampler == sampler && p->res[i].stage == stage && p->res[i].index == index)
			return &p->res[i];
	return NULL;
}

/* set 1 of the identity domains: binding, VkDescriptorType */
static int bindless_set(const struct ujs *b)
{
	static const uint32_t ty[7] = { 2, 3, 0, 0, 0, 4, 5 };   /* sampled, storage image; 3 samplers; 2 texel buffers */
	if (!b || b->type != UJS_ARR || b->n != 7)
		return -1;
	uint32_t i = 0;
	for (const struct ujs *e = b->child; e; e = e->next, i++) {
		uint32_t bi, t;
		if (ujs_u32(ujs_get(e, "binding"), &bi) || bi != i || ujs_u32(ujs_get(e, "ty"), &t) || t != ty[i] ||
		    !ujs_is(ujs_get(e, "source"), "IdentityArray"))
			return -1;
	}
	return 0;
}

static int tex_type_of(const struct ujs *v)
{
	static const char *const n[] = { "Type1D", "Type1DArray", "Type2D", "Type2DArray", "Type2DMultisample",
	                                 "TypeCube", "TypeCubeArray", "Type3D" };
	for (int i = 0; i < 8; i++)
		if (ujs_is(v, n[i]))
			return i;
	return -1;
}

static struct uplan_slot *find_slot(struct uplan *p, int stage, uint32_t index)
{
	for (uint32_t i = 0; i < p->nslots; i++)
		if (p->slot[i].stage == stage && p->slot[i].index == index)
			return &p->slot[i];
	return NULL;
}

static int empty_array(const struct ujs *v)
{
	return v && v->type == UJS_ARR && v->n == 0;
}

int uplan_parse(const char *json, uint32_t len, struct uplan *p, char *why, unsigned cap)
{
	memset(p, 0, sizeof(*p));
	struct ujs_doc doc;
	const char *err;
	if (ujs_parse(json, len, &doc, &err)) {
		snprintf(why, cap, "pipeline description unreadable: %s", err);
		return -45;
	}
	const struct ujs *m = doc.root, *v, *e;
	if (ujs_is(ujs_get(m, "kind"), "compute"))
		p->compute = 1;
	else if (!ujs_is(ujs_get(m, "kind"), "render"))
		REFUSE("not a render or compute pipeline");
	/* stages */
	v = ujs_get(m, "stages");
	if (!v || v->type != UJS_ARR || v->n < 1 || v->n > (p->compute ? 1u : 2u))
		REFUSE("unexpected stages");
	for (e = v->child; e; e = e->next) {
		const struct ujs *sk = ujs_get(e, "stage");
		int st = p->compute ? (ujs_is(sk, "comp") ? UP_STAGE_KERNEL : -1) :
		         ujs_is(sk, "vert") ? 0 : ujs_is(sk, "frag") ? 1 : -1;
		const struct ujs *ep = ujs_get(e, "entry_point"), *sp = ujs_get(e, "specialization"), *x;
		if (st < 0)
			REFUSE("stage kind not implemented (tessellation, mesh or tile)");
		if (!ep || ep->type != UJS_STR || strlen(ep->s) >= sizeof(p->entry[0]) || !ep->s[0])
			REFUSE("bad entry point");
		x = ujs_get(sp, "constants");
		if (!p->compute && !empty_array(x))
			REFUSE("specialization constants not implemented");
		if (p->compute) {
			if (!x || x->type != UJS_ARR || x->n > UP_MAX_SPEC)
				REFUSE("unexpected specialization constants");
			unsigned seen = 0;
			for (const struct ujs *c = x->child; c; c = c->next) {
				uint32_t id, sz;
				int key = spec_key(ujs_get(c, "key"));
				if (key < 0) {
					const struct ujs *kk = ujs_get(c, "key");
					REFUSE("specialization key %.48s not implemented", kk && kk->type == UJS_STR ? kk->s :
					       kk && kk->type == UJS_OBJ && kk->child ? kk->child->key : "?");
				}
				if (ujs_u32(ujs_get(c, "id"), &id) || id > 4095 || ujs_u32(ujs_get(c, "size"), &sz) || sz != 4 ||
				    (seen & (1u << key)))
					REFUSE("bad specialization constant");
				for (uint32_t k = 0; k < p->nspec; k++)
					if (p->spec[k].id == id)
						REFUSE("duplicate specialization constant id");
				seen |= 1u << key;
				p->spec[p->nspec].id = id;
				p->spec[p->nspec].key = (uint32_t)key;
				p->nspec++;
			}
			if ((seen & 7u) != 7u)
				REFUSE("kernel without its LocalSize constants");
		}
		v = ujs_get(e, "required_subgroup_size");
		if (v && v->type != UJS_NULL)
			REFUSE("required subgroup size not implemented");
		snprintf(p->entry[st], sizeof(p->entry[st]), "%s", ep->s);
		if (st == 1)
			p->has_frag = 1;
	}
	if (!p->compute && !p->entry[0][0])
		REFUSE("no vertex stage");
	if (p->compute) {
		const struct ujs *mi = ujs_get(m, "metal_info");
		if (ujs_u32(ujs_get(mi, "max_total_threads_per_threadgroup"), &p->max_threads) || !p->max_threads ||
		    p->max_threads > 1024 || ujs_u32(ujs_get(mi, "thread_execution_width"), &p->exec_width) ||
		    !p->exec_width || p->exec_width > 1024 ||
		    ujs_u32(ujs_get(mi, "static_threadgroup_memory_length"), &p->static_tg_mem) || p->static_tg_mem > 32768)
			REFUSE("bad metal_info");
		if (is_true(ujs_get(mi, "support_indirect_command_buffers")))
			REFUSE("indirect command buffer support not implemented");
		if ((v = ujs_get(m, "variant_bits")) && !(v->type == UJS_NUM && v->is_int && v->i == 0))
			REFUSE("kernel variant not implemented");
	}
	/* layout: descriptor sets must be empty for now; push-constant ranges */
	const struct ujs *lay = ujs_get(m, "layout");
	v = ujs_get(lay, "sets");
	if (!v || v->type != UJS_ARR || v->n > 4)
		REFUSE("unexpected descriptor sets");
	uint32_t si = 0;
	for (e = v->child; e; e = e->next, si++) {
		uint32_t sn;
		if (ujs_u32(ujs_get(e, "set"), &sn) || sn != si)
			REFUSE("unexpected descriptor set numbering");
		if (empty_array(ujs_get(e, "bindings")))
			continue;
		if (si != 1 || bindless_set(ujs_get(e, "bindings")))
			REFUSE("descriptor bindings other than set 1's identity arrays (argument buffers) not implemented");
		p->bindless = 1;
	}
	p->nsets = v->n;
	v = ujs_get(lay, "push_constants");
	if (!v || v->type != UJS_ARR || v->n > 4)
		REFUSE("unexpected push constants");
	for (e = v->child; e; e = e->next) {
		uint32_t st, off, sz;
		if (ujs_u32(ujs_get(e, "stages"), &st) || ujs_u32(ujs_get(e, "offset"), &off) ||
		    ujs_u32(ujs_get(e, "size"), &sz) || !sz || (p->compute ? st != 0x20u : (st & ~0x11u) || !st) ||
		    off > 256 || sz > 256 - off ||
		    (off % 4) || (sz % 4))
			REFUSE("bad push-constant range");
		p->push[p->npush].stages = st;
		p->push[p->npush].offset = off;
		p->push[p->npush].size = sz;
		p->npush++;
		if (off + sz > p->push_bytes)
			p->push_bytes = off + sz;
	}
	/* interface: buffer slots and push fields */
	const struct ujs *itf = ujs_get(m, "interface");
	if (!itf)
		REFUSE("no interface");
	if (!empty_array(ujs_get(itf, "threadgroup")) || !empty_array(ujs_get(itf, "stage_in")))
		REFUSE("threadgroup memory / stage-in not implemented");
	if (p->compute) {
		/* resources reached past the bound slots would need useResource/useHeap residency and hazards the
		   engine does not track; an indirect command buffer needs its encoder */
		const char *must_false[] = { "reaches_command_buffers", "reads_unbound_resources", "writes_unbound_resources",
		                             "reaches_unbound_handles", "unbound_storage_textures" };
		for (unsigned i = 0; i < sizeof(must_false) / sizeof(must_false[0]); i++)
			if (is_true(ujs_get(itf, must_false[i])))
				REFUSE("%s not implemented", must_false[i]);
		p->writes_memory = is_true(ujs_get(itf, "writes_memory"));
	}
	v = ujs_get(itf, "slots");
	if (!v || v->type != UJS_ARR || v->n > UP_MAX_SLOTS)
		REFUSE("unexpected slots");
	for (e = v->child; e; e = e->next) {
		const struct ujs *ref = ujs_at(e, 0), *what = ujs_at(e, 1);
		int st, cls;
		uint32_t idx;
		if (!ref || !what || (cls = slot_cls(ref, &st, &idx)) < 0 || !stage_ok(p, st))
			REFUSE("unexpected slot");
		if (cls) {
			if (!p->bindless)
				REFUSE("texture or sampler slot without set 1");
			if (p->nres == UP_MAX_TEX || find_res(p, cls == 2, st, idx))
				REFUSE("too many or duplicate texture/sampler slots");
			struct uplan_rslot *r = &p->res[p->nres];
			r->stage = (uint8_t)st;
			r->index = idx;
			r->sampler = cls == 2;
			if (cls == 1) {
				const struct ujs *t = ujs_get(what, "Texture"), *acc = ujs_get(t, "access"), *x;
				int tt = tex_type_of(ujs_get(t, "texture_type"));
				if (!t || tt < 0 || tt == 4)
					REFUSE("texture slot type not implemented (multisample, buffer)");
				/* reads (fetch) go through the sampled image as samples do; `rows` only says the slot could
				   lower as texel rows, which this runtime does not request (no TextureRows fields) */
				r->write = (uint8_t)is_true(ujs_get(acc, "write"));
				r->storage = (uint8_t)is_true(ujs_get(t, "storage"));
				r->read = (uint8_t)(is_true(ujs_get(acc, "sample")) || is_true(ujs_get(acc, "read")));
				if ((r->write || r->storage) && !p->compute)
					REFUSE("written or storage texture slots not implemented yet");
				if (r->write && !r->storage)
					REFUSE("written texture slot without its storage image");
				r->tex_type = (uint8_t)tt;
				x = ujs_get(t, "sampled_type");
				r->integer = ujs_is(x, "Int") || ujs_is(x, "UInt") || ujs_is(x, "Uint");
			} else if (!ujs_get(what, "Sampler")) {
				REFUSE("bad sampler slot");
			}
			p->nres++;
			continue;
		}
		const struct ujs *b = ujs_get(what, "Buffer");
		if (!b || !ujs_is(ujs_get(b, "form"), "Psb") || !ujs_is(ujs_get(b, "kind"), "Buffer"))
			REFUSE("buffer slot form not implemented");
		if (find_slot(p, st, idx))
			REFUSE("duplicate slot");
		struct uplan_slot *s = &p->slot[p->nslots++];
		s->stage = (uint8_t)st;
		s->index = idx;
		const struct ujs *acc = ujs_get(b, "access"), *w = ujs_get(acc, "write");
		s->write = w && w->type == UJS_BOOL && w->b;
		const struct ujs *win = ujs_get(b, "window"), *bd = ujs_get(win, "Bounded");
		if (bd) {
			if (ujs_u32(ujs_get(bd, "start"), &s->win_start) || ujs_u32(ujs_get(bd, "len"), &s->win_len) ||
			    s->win_start > (1u << 30) || s->win_len > (1u << 30))
				REFUSE("bad buffer window");
			s->bounded = 1;
		}
	}
	v = ujs_get(itf, "push");
	if (!v || v->type != UJS_ARR || v->n > 2)
		REFUSE("unexpected push layout");
	for (e = v->child; e; e = e->next) {
		int pst = stage_of(ujs_get(e, "stage"));
		uint32_t ats;
		const struct ujs *tw = ujs_get(e, "tail_word"), *fl = ujs_get(e, "fields");
		if (!stage_ok(p, pst) || ujs_u32(ujs_get(e, "argument_table_size"), &ats) || ats % 16 || ats > UP_MAX_ATAB ||
		    p->atab[pst])
			REFUSE("bad or too large argument table");
		p->atab[pst] = ats;
		if (tw && tw->type != UJS_NULL) {
			uint32_t two;   /* the tail word: pushed zero, as every byte the engine does not set */
			if (ujs_u32(tw, &two) || two % 4 || two + 4 > p->push_bytes)
				REFUSE("bad tail word");
		}
		if (!fl || fl->type != UJS_ARR)
			REFUSE("unexpected push fields");
		for (const struct ujs *f = fl->child; f; f = f->next) {
			if (p->nfields == UP_MAX_FIELDS)
				REFUSE("too many push fields");
			struct uplan_field *pf = &p->f[p->nfields];
			memset(pf, 0, sizeof(*pf));
			const struct ujs *fd = ujs_get(f, "field"), *lc = ujs_get(f, "loc"), *loc = ujs_get(lc, "Push");
			if (!loc && (loc = ujs_get(lc, "ArgumentTable")))
				pf->in_table = 1;
			uint32_t lim = pf->in_table ? p->atab[pst] : p->push_bytes;
			int region = ujs_is(fd, "DispatchRegion");   /* two uvec4, in the push block */
			if (!loc || ujs_u32(ujs_get(loc, "offset"), &pf->offset) || ujs_u32(ujs_get(f, "size"), &pf->size) ||
			    pf->offset > lim || (region ? pf->size != 32 || pf->in_table : pf->size != 4 && pf->size != 8) ||
			    pf->offset % (region ? 16 : pf->size) || pf->offset + pf->size > lim)
				REFUSE("push field outside its block");
			pf->push_stage = (uint8_t)pst;
			int st;
			const struct ujs *sr;
			if ((sr = ujs_get(fd, "SlotGuestBase"))) {
				int cls = slot_cls(sr, &st, &pf->slot_index);
				if (cls < 0 || pf->size != 8)
					REFUSE("bad SlotGuestBase");
				pf->kind = cls == 0 ? UPF_SLOT_BASE : cls == 1 ? UPF_TEX_ID : UPF_SMP_ID;
				if (cls && !find_res(p, cls == 2, st, pf->slot_index))
					REFUSE("push field of an unused texture/sampler slot");
			} else if (ujs_is(fd, "TailWord")) {
				continue;    /* zero, like the bytes nobody sets (not counted as a field) */
			} else if ((sr = ujs_get(fd, "SlotBounds"))) {
				if (slot_ref(sr, &st, &pf->slot_index) || pf->size != 8)
					REFUSE("bad SlotBounds");
				pf->kind = UPF_SLOT_BOUNDS;
			} else if (ujs_is(fd, "ArgumentTableAddress")) {
				if (pf->size != 8 || pf->in_table || !p->atab[pst])
					REFUSE("bad ArgumentTableAddress");
				pf->kind = UPF_ATAB_ADDR;
				st = 0;
			} else if ((sr = ujs_get(fd, "ConstexprSampler"))) {
				const struct ujs *w = ujs_get(ujs_get(sr, "sampler"), "Constexpr"), *w0 = ujs_at(w, 0), *w1 = ujs_at(w, 1);
				if (pf->size != 4 || !w || w->n != 2 || !w0 || !w1 || w0->type != UJS_NUM || !w0->is_int ||
				    w0->i < 0 || w1->type != UJS_NUM || !w1->is_int || w1->i < 0)
					REFUSE("bad or non-constexpr ConstexprSampler");
				pf->kind = UPF_CSAMPLER;
				pf->cs_words[0] = (uint64_t)w0->i;
				pf->cs_words[1] = (uint64_t)w1->i;
				st = 0;
			} else if (region) {
				if (!p->compute)
					REFUSE("DispatchRegion outside a kernel");
				pf->kind = UPF_DISPATCH_REGION;
				st = 0;
			} else if ((sr = ujs_get(fd, "TextureIntegerChannels"))) {
				if (slot_cls(sr, &st, &pf->slot_index) != 1 || pf->size != 4 || !find_res(p, 0, st, pf->slot_index))
					REFUSE("bad TextureIntegerChannels");
				pf->kind = UPF_TEX_INTCH;
			} else if (ujs_is(fd, "ZeroAddress")) {
				if (pf->size != 8)
					REFUSE("bad ZeroAddress");
				pf->kind = UPF_ZERO_ADDRESS;
				st = 0;
			} else {
				const char *nm = fd && fd->type == UJS_STR ? fd->s : fd && fd->type == UJS_OBJ && fd->child ?
				                 fd->child->key : "?";
				REFUSE("push field %.48s not implemented", nm);
			}
			if ((pf->kind == UPF_SLOT_BASE || pf->kind == UPF_SLOT_BOUNDS) && !find_slot(p, st, pf->slot_index))
				REFUSE("push field of an unused slot");
			pf->slot_stage = (uint8_t)st;
			p->nfields++;
		}
	}
	/* every slot reachable at a variable offset must be checked by SlotBounds, else its window must be bounded */
	for (uint32_t i = 0; i < p->nslots; i++) {
		int checked = 0;
		for (uint32_t k = 0; k < p->nfields; k++)
			if (p->f[k].kind == UPF_SLOT_BOUNDS && p->f[k].slot_stage == p->slot[i].stage &&
			    p->f[k].slot_index == p->slot[i].index)
				checked = 1;
		if (!p->slot[i].bounded && !checked)
			REFUSE("unbounded buffer slot without bounds");
	}
	/* dependencies the runtime must check */
	v = ujs_get(m, "dependencies");
	if (!v || v->type != UJS_ARR)
		REFUSE("no dependencies");
	for (e = v->child; e; e = e->next) {
		const struct ujs *fact = ujs_get(e, "fact"), *x;
		int st;
		uint32_t idx, al;
		if (p->compute && fact && fact->type == UJS_STR) {
			/* the dispatch facts: the threadgroup size is specialized per dispatch, checked against the
			   device's limits there, the grid's regions selected (DispatchRegion, MultiRegion); no indirect
			   dispatch exists in the wire */
			static const char *const ok[] = { "ThreadsPerThreadgroup", "LocalSizeLimits", "DispatchGrid",
			                                  "IndirectGroupCount" };
			unsigned i = 0;
			while (i < 4 && strcmp(fact->s, ok[i]))
				i++;
			if (i == 4)
				REFUSE("runtime dependency %.48s not implemented", fact->s);
		} else if (p->compute && (x = ujs_get(fact, "LocalSizeConstraint"))) {
			uint32_t mul;
			if (ujs_u32(ujs_get(x, "multiple"), &mul) || !mul || mul > 1024 || p->local_multiple)
				REFUSE("bad LocalSizeConstraint");
			p->local_multiple = mul;
		} else if ((x = ujs_get(fact, "DeviceAddresses"))) {
			if (slot_ref(ujs_get(x, "slot"), &st, &idx) || !stage_ok(p, st))
				REFUSE("bad dependency");
		} else if ((x = ujs_get(fact, "AddressAlignment"))) {
			struct uplan_slot *s;
			if (slot_ref(ujs_get(x, "slot"), &st, &idx) || ujs_u32(ujs_get(x, "align"), &al) || !al ||
			    (al & (al - 1)) || al > 4096 || !(s = find_slot(p, st, idx)))
				REFUSE("bad alignment dependency");
			s->align = al;
		} else {
			const char *nm = fact && fact->type == UJS_OBJ && fact->child ? fact->child->key :
			                 fact && fact->type == UJS_STR ? fact->s : "?";
			REFUSE("runtime dependency %.48s not implemented", nm);
		}
	}
	if (p->compute) {
		if (ujs_get(m, "vertex_input") || ujs_get(m, "graphics"))
			REFUSE("graphics state in a compute pipeline");
		ujs_free(&doc);
		return 0;
	}
	/* vertex input */
	const struct ujs *vi = ujs_get(m, "vertex_input");
	if (!vi || !empty_array(ujs_get(vi, "pulled")))
		REFUSE("pulled vertex attributes not implemented");
	v = ujs_get(vi, "bindings");
	if (!v || v->type != UJS_ARR || v->n > 31)
		REFUSE("bad vertex bindings");
	for (e = v->child; e; e = e->next) {
		uint32_t *b = &p->bind[p->nbind].binding;
		const struct ujs *stv = ujs_get(e, "stride");
		if (ujs_u32(ujs_get(e, "binding"), &b[0]) || ujs_u32(ujs_get(e, "buffer_index"), &b[1]) ||
		    ujs_u32(ujs_get(e, "input_rate"), &b[2]) || ujs_u32(ujs_get(e, "divisor"), &b[3]) ||
		    ujs_u32(ujs_get(stv, "Static"), &b[4]) || b[0] > 31 || b[1] > 30 || b[2] > 1 || b[3] != 1 ||
		    b[4] > 65536)
			REFUSE("vertex binding not implemented (dynamic stride or divisor)");
		p->nbind++;
	}
	v = ujs_get(vi, "attributes");
	if (!v || v->type != UJS_ARR || v->n > 31)
		REFUSE("bad vertex attributes");
	for (e = v->child; e; e = e->next) {
		uint32_t *a = &p->attr[p->nattr].location;
		if (ujs_u32(ujs_get(e, "location"), &a[0]) || ujs_u32(ujs_get(e, "binding"), &a[1]) ||
		    ujs_u32(ujs_get(e, "format"), &a[2]) || ujs_u32(ujs_get(e, "offset"), &a[3]) || a[0] > 31 ||
		    a[3] > 65536 || !a[2] || a[2] > 200)
			REFUSE("bad vertex attribute");
		int found = 0;
		for (uint32_t k = 0; k < p->nbind; k++)
			found |= p->bind[k].binding == a[1];
		if (!found)
			REFUSE("vertex attribute without binding");
		p->nattr++;
	}
	/* fixed-function state */
	const struct ujs *g = ujs_get(m, "graphics");
	if (!g || ujs_u32(ujs_get(g, "topology"), &p->topology) || p->topology > 10 ||
	    ujs_u32(ujs_get(g, "rasterization_samples"), &p->samples) || p->samples != 1)
		REFUSE("bad graphics state");
	const char *dsf[2] = { "depth_format", "stencil_format" };
	for (unsigned i = 0; i < 2; i++) {
		uint32_t *out = i ? &p->stencil_format : &p->depth_format;
		v = ujs_get(g, dsf[i]);
		if (v && v->type != UJS_NULL && (ujs_u32(v, out) || *out < 124 || *out > 130))   /* VK_FORMAT_D16 .. D32S8 */
			REFUSE("bad %s", dsf[i]);
	}
	v = ujs_get(g, "writes_depth");
	if (v && v->type == UJS_BOOL && v->b) {
		if (!p->depth_format)
			REFUSE("writes_depth without a depth attachment");
		p->writes_depth = 1;
	}
	const char *must_null[] = { "tessellation", "sample_mask", "logic_op", "line_band" };
	for (unsigned i = 0; i < sizeof(must_null) / sizeof(must_null[0]); i++) {
		v = ujs_get(g, must_null[i]);
		if (v && v->type != UJS_NULL)
			REFUSE("%s not implemented yet", must_null[i]);
	}
	const char *must_false[] = { "alpha_to_coverage", "alpha_to_one", "rasterizer_discard", "declares_layer",
	                             "writes_viewport_index", "fragment_writes_memory",
	                             "vertex_writes_memory" };
	for (unsigned i = 0; i < sizeof(must_false) / sizeof(must_false[0]); i++) {
		v = ujs_get(g, must_false[i]);
		if (v && !(v->type == UJS_BOOL && !v->b))
			REFUSE("%s not implemented yet", must_false[i]);
	}
	v = ujs_get(g, "color_attachments");
	if (!v || v->type != UJS_ARR || v->n > 8)
		REFUSE("bad color attachments");
	for (e = v->child; e; e = e->next) {
		const struct ujs *bl = ujs_get(e, "blend");
		if (ujs_u32(ujs_get(e, "format"), &p->color[p->ncolor].format) ||
		    ujs_u32(ujs_get(e, "write_mask"), &p->color[p->ncolor].write_mask) || p->color[p->ncolor].write_mask > 15)
			REFUSE("bad color attachment");
		(void)bl;   /* blending comes from the Metal descriptor (the engine maps it); the translator's state agrees */
		p->ncolor++;
	}
	v = ujs_get(g, "dynamic_states");
	if (!v || v->type != UJS_ARR || v->n > UP_MAX_DYN)
		REFUSE("bad dynamic states");
	for (e = v->child; e; e = e->next) {
		uint32_t d;
		if (ujs_u32(e, &d) || !plan_dyn_ok(d))
			REFUSE("dynamic state %lld not implemented", e->type == UJS_NUM ? (long long)e->i : -1ll);
		p->dyn[p->ndyn++] = d;
	}
	ujs_free(&doc);
	return 0;
refuse:
	ujs_free(&doc);
	return -45;
}
