/*
 * UMTL decoder and validator. See umtl_decode.h and drivers/UMMetal/wire/umtl.h.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "umtl_decode.h"

#include <stdlib.h>
#include <string.h>

/* Metal pixel formats accepted on the wire (MTLPixelFormat public values). kind: 0 color, 1 depth, 2 stencil, 3 ds */
static const struct umtl_pixfmt fmts[] = {
	{ 1, 1, 0, 0 },     /* A8Unorm */
	{ 10, 1, 0, 1 },    /* R8Unorm */
	{ 11, 1, 0, 1 },    /* R8Unorm_sRGB (h12) */
	{ 12, 1, 0, 1 },    /* R8Snorm (h12) */
	{ 13, 1, 0, 1 },    /* R8Uint */
	{ 14, 1, 0, 1 },    /* R8Sint (h12) */
	{ 20, 2, 0, 1 },    /* R16Unorm (h12) */
	{ 22, 2, 0, 1 },    /* R16Snorm (h12) */
	{ 23, 2, 0, 1 },    /* R16Uint (h12) */
	{ 24, 2, 0, 1 },    /* R16Sint (h12) */
	{ 25, 2, 0, 1 },    /* R16Float */
	{ 30, 2, 0, 1 },    /* RG8Unorm */
	{ 31, 2, 0, 1 },    /* RG8Unorm_sRGB (h12) */
	{ 32, 2, 0, 1 },    /* RG8Snorm (h12) */
	{ 33, 2, 0, 1 },    /* RG8Uint (h12) */
	{ 34, 2, 0, 1 },    /* RG8Sint (h12) */
	{ 53, 4, 0, 1 },    /* R32Uint */
	{ 54, 4, 0, 1 },    /* R32Sint (h12) */
	{ 55, 4, 0, 1 },    /* R32Float */
	{ 60, 4, 0, 1 },    /* RG16Unorm (h12) */
	{ 62, 4, 0, 1 },    /* RG16Snorm (h12) */
	{ 63, 4, 0, 1 },    /* RG16Uint (h12) */
	{ 64, 4, 0, 1 },    /* RG16Sint (h12) */
	{ 65, 4, 0, 1 },    /* RG16Float */
	{ 70, 4, 0, 1 },    /* RGBA8Unorm */
	{ 71, 4, 0, 1 },    /* RGBA8Unorm_sRGB */
	{ 72, 4, 0, 1 },    /* RGBA8Snorm (h12) */
	{ 73, 4, 0, 1 },    /* RGBA8Uint (h12) */
	{ 74, 4, 0, 1 },    /* RGBA8Sint (h12) */
	{ 80, 4, 0, 1 },    /* BGRA8Unorm */
	{ 81, 4, 0, 1 },    /* BGRA8Unorm_sRGB */
	{ 90, 4, 0, 1 },    /* RGB10A2Unorm */
	{ 91, 4, 0, 1 },    /* RGB10A2Uint (h12) */
	{ 92, 4, 0, 1 },    /* RG11B10Float (h12) */
	{ 93, 4, 0, 0 },    /* RGB9E5Float (h12), sampled only */
	{ 94, 4, 0, 1 },    /* BGR10A2Unorm */
	{ 103, 8, 0, 1 },   /* RG32Uint (h12) */
	{ 104, 8, 0, 1 },   /* RG32Sint (h12) */
	{ 105, 8, 0, 1 },   /* RG32Float */
	{ 110, 8, 0, 1 },   /* RGBA16Unorm (h12) */
	{ 112, 8, 0, 1 },   /* RGBA16Snorm (h12) */
	{ 113, 8, 0, 1 },   /* RGBA16Uint (h12) */
	{ 114, 8, 0, 1 },   /* RGBA16Sint (h12) */
	{ 115, 8, 0, 1 },   /* RGBA16Float */
	{ 123, 16, 0, 1 },  /* RGBA32Uint (h12) */
	{ 124, 16, 0, 1 },  /* RGBA32Sint (h12) */
	{ 125, 16, 0, 1 },  /* RGBA32Float */
	{ 250, 2, 1, 1 },   /* Depth16Unorm */
	{ 252, 4, 1, 1 },   /* Depth32Float */
	{ 253, 1, 2, 1 },   /* Stencil8 */
	{ 255, 4, 3, 1 },   /* Depth24Unorm_Stencil8 (the host may keep it as D32S8: private storage only) */
	{ 260, 8, 3, 1 },   /* Depth32Float_Stencil8 */
};

const struct umtl_pixfmt *
umtl_pixfmt(uint32_t mtl)
{
	for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++)
		if (fmts[i].mtl == mtl)
			return &fmts[i];
	return NULL;
}

static int
fail(struct umtl_slot *s, uint32_t op, uint32_t handle, uint32_t detail, int err, uint64_t pos)
{
	if (!s->error) {
		s->error = -err;
		memset(&s->err, 0, sizeof(s->err));
		s->err.h.op = UMTL_RESP_ERROR;
		s->err.h.size = sizeof(s->err);
		s->err.err = -err;
		s->err.op = op;
		s->err.handle = handle;
		s->err.detail = detail;
		s->err.cmd_pos = pos;
	}
	return -err;
}

int
umtl_slot_init(struct umtl_slot *s, const struct umtl_limits *lim, const struct umtl_mem_ops *mem,
               const struct umtl_engine_ops *eng, void *eng_ctx)
{
	memset(s, 0, sizeof(*s));
	s->lim = *lim;
	if (s->lim.max_objects == 0 || s->lim.max_objects > UMTL_MAX_OBJECTS)
		s->lim.max_objects = UMTL_MAX_OBJECTS;
	s->mem = *mem;
	s->eng = eng;
	s->eng_ctx = eng_ctx;
	s->obj = calloc(s->lim.max_objects, sizeof(*s->obj));
	s->fence_last = calloc(UMGPU_FENCE_COUNT, sizeof(*s->fence_last));
	if (!s->obj || !s->fence_last) {
		free(s->obj);
		free(s->fence_last);
		s->obj = NULL;
		s->fence_last = NULL;
		return -UMTL_DE_NOMEM;
	}
	return 0;
}

/* engine destroy + free; a library still named by functions, or a function still named by stitched libraries
   (0.7), waits for the last one */
static void
obj_free(struct umtl_slot *s, struct umtl_obj *o)
{
	if ((o->type == UMTL_OBJ_LIBRARY || o->type == UMTL_OBJ_FUNCTION) && o->refs) {
		o->dead = 1;
		return;
	}
	if (s->eng && s->eng->destroy)
		s->eng->destroy(s->eng_ctx, o);
	struct umtl_obj *lib = o->lib;
	struct umtl_stitched *st = o->st;
	free(o->name);
	free(o->as_name);
	free(o->fc);
	free(o);
	if (st) {                        /* one allocation; its functions' references go with it */
		for (uint32_t i = 0; i < st->nfn; i++)
			if (--st->fn[i]->refs == 0 && st->fn[i]->dead)
				obj_free(s, st->fn[i]);
		free(st);
	}
	if (lib && --lib->refs == 0 && lib->dead)
		obj_free(s, lib);
}

void
umtl_slot_fini(struct umtl_slot *s)
{
	if (s->obj) {
		/* functions first, so their libraries go with the last reference */
		for (int pass = 0; pass < 2; pass++)
			for (uint32_t i = 0; i < s->lim.max_objects; i++) {
				struct umtl_obj *o = s->obj[i];
				if (o && (pass || o->type != UMTL_OBJ_LIBRARY)) {
					s->obj[i] = NULL;
					obj_free(s, o);
				}
			}
	}
	free(s->obj);
	free(s->fence_last);
	s->obj = NULL;
	s->fence_last = NULL;
}

struct umtl_obj *
umtl_lookup(struct umtl_slot *s, uint32_t handle, int type)
{
	uint32_t i = UMTL_HANDLE_INDEX(handle);
	if (i == 0 || i >= s->lim.max_objects)
		return NULL;
	struct umtl_obj *o = s->obj[i];
	if (!o || o->handle != handle || (type != UMTL_OBJ_NONE && o->type != type))
		return NULL;
	return o;
}

/* a + b <= lim, without overflow */
static int
fits(uint64_t off, uint64_t len, uint64_t lim)
{
	return off <= lim && len <= lim - off;
}

static uint32_t
mipdim(uint32_t d, uint32_t level)
{
	d >>= level;
	return d ? d : 1;
}

static uint32_t
slices(const struct umtl_obj *t)
{
	uint32_t faces = (t->tex_type == UMTL_TEX_CUBE || t->tex_type == UMTL_TEX_CUBE_ARRAY) ? 6 : 1;
	return t->layers * faces;
}

static int
new_obj(struct umtl_slot *s, uint32_t handle, struct umtl_obj **out)
{
	uint32_t i = UMTL_HANDLE_INDEX(handle);
	if (i == 0 || i >= s->lim.max_objects)
		return UMTL_E_HANDLE;
	if (s->obj[i])
		return UMTL_E_EXISTS;
	struct umtl_obj *o = calloc(1, sizeof(*o));
	if (!o)
		return UMTL_E_LIMIT;
	o->handle = handle;
	*out = o;
	return 0;
}

#define NEED(T) do { if (len != sizeof(T)) return fail(s, op, 0, UMTL_E_SIZE, UMTL_DE_INVAL, pos); } while (0)

static int
buffer_create(struct umtl_slot *s, const struct umtl_buffer_create *r, uint64_t pos)
{
	const uint32_t op = r->h.op;
	if (r->_pad || r->storage > UMTL_STORAGE_PRIVATE)
		return fail(s, op, r->handle, UMTL_E_ENUM, UMTL_DE_INVAL, pos);
	if (r->length == 0 || r->length > (1ull << 34))
		return fail(s, op, r->handle, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
	int priv = r->storage == UMTL_STORAGE_PRIVATE;
	if (priv != (r->mem == 0) || (priv && r->offset))
		return fail(s, op, r->handle, UMTL_E_MEM, UMTL_DE_INVAL, pos);
	if (priv && !fits(s->private_bytes, r->length, s->lim.max_private_bytes))
		return fail(s, op, r->handle, UMTL_E_LIMIT, UMTL_DE_NOMEM, pos);
	void *host = NULL;
	if (!priv && !(host = s->mem.resolve(s->mem.ctx, r->mem, r->offset, r->length, 1)))
		return fail(s, op, r->handle, UMTL_E_MEM, UMTL_DE_RANGE, pos);
	struct umtl_obj *o = NULL;
	int d = new_obj(s, r->handle, &o);
	if (d)
		return fail(s, op, r->handle, (uint32_t)d, d == UMTL_E_EXISTS ? UMTL_DE_EXIST : UMTL_DE_INVAL, pos);
	o->type = UMTL_OBJ_BUFFER;
	o->storage = (uint8_t)r->storage;
	o->mem = r->mem;
	o->offset = r->offset;
	o->length = r->length;
	o->host = host;
	int rc = s->eng->buffer_create ? s->eng->buffer_create(s->eng_ctx, o) : 0;
	if (rc) {
		free(o);
		return fail(s, op, r->handle, UMTL_E_ENGINE, -rc, pos);
	}
	if (priv)
		s->private_bytes += r->length;
	s->obj[UMTL_HANDLE_INDEX(r->handle)] = o;
	s->nobj++;
	return 0;
}

static int
texture_create(struct umtl_slot *s, const struct umtl_texture_create *r, uint64_t pos)
{
	const uint32_t op = r->h.op;
	const uint32_t h = r->handle;
	const struct umtl_pixfmt *f = umtl_pixfmt(r->pixel_format);
	if (!f || r->type > UMTL_TEX_2D_MS_ARRAY || r->storage > UMTL_STORAGE_MEMORYLESS ||
	    (r->usage & ~(uint32_t)(UMTL_USAGE_SHADER_READ | UMTL_USAGE_SHADER_WRITE | UMTL_USAGE_RENDER_TARGET |
	                            UMTL_USAGE_PIXEL_FORMAT_VIEW)))
		return fail(s, op, h, UMTL_E_ENUM, UMTL_DE_INVAL, pos);
	uint32_t w = r->width, ht = r->height, dp = r->depth, layers = r->array_length, smp = r->sample_count;
	uint32_t t = r->type;
	int is3d = t == UMTL_TEX_3D, is1d = t == UMTL_TEX_1D || t == UMTL_TEX_1D_ARRAY;
	int arr = t == UMTL_TEX_1D_ARRAY || t == UMTL_TEX_2D_ARRAY || t == UMTL_TEX_CUBE_ARRAY || t == UMTL_TEX_2D_MS_ARRAY;
	int ms = t == UMTL_TEX_2D_MS || t == UMTL_TEX_2D_MS_ARRAY;
	int cube = t == UMTL_TEX_CUBE || t == UMTL_TEX_CUBE_ARRAY;
	uint32_t maxd = is3d ? UMTL_MAX_TEX_DIM3D : UMTL_MAX_TEX_DIM;
	if (w == 0 || ht == 0 || dp == 0 || layers == 0 || w > maxd || ht > maxd || dp > UMTL_MAX_TEX_DIM3D ||
	    layers > UMTL_MAX_LAYERS || (is1d && ht != 1) || (!is3d && dp != 1) || (!arr && layers != 1) ||
	    (cube && w != ht) || (ms ? (smp != 2 && smp != 4 && smp != 8) : smp != 1))
		return fail(s, op, h, UMTL_E_DIMS, UMTL_DE_INVAL, pos);
	uint32_t big = w > ht ? w : ht;
	if (is3d && dp > big)
		big = dp;
	uint32_t maxmip = 1;
	while ((big >> maxmip) && maxmip < UMTL_MAX_MIPS)
		maxmip++;
	if (r->mip_levels == 0 || r->mip_levels > maxmip || (ms && r->mip_levels != 1))
		return fail(s, op, h, UMTL_E_DIMS, UMTL_DE_INVAL, pos);
	int priv = r->storage == UMTL_STORAGE_PRIVATE || r->storage == UMTL_STORAGE_MEMORYLESS;
	if (priv != (r->mem == 0) || (ms && !priv))
		return fail(s, op, h, UMTL_E_MEM, UMTL_DE_INVAL, pos);
	uint64_t faces = cube ? 6 : 1, images = (uint64_t)dp * layers * faces;
	uint64_t bpi = r->bytes_per_image, need = 0;
	void *host = NULL;
	if (!priv) {
		/* linear guest image: one mip level, rows of bytes_per_row, images of bytes_per_image */
		uint64_t row = (uint64_t)w * f->bytes;
		if (r->mip_levels != 1 || r->bytes_per_row < row || r->bytes_per_row % f->bytes)
			return fail(s, op, h, UMTL_E_DIMS, UMTL_DE_INVAL, pos);
		uint64_t img = (uint64_t)r->bytes_per_row * (ht - 1) + row;
		if (images > 1 && bpi < (uint64_t)r->bytes_per_row * ht)
			return fail(s, op, h, UMTL_E_DIMS, UMTL_DE_INVAL, pos);
		need = (images - 1) * bpi + img;
		if (!(host = s->mem.resolve(s->mem.ctx, r->mem, r->offset, need, 1)))
			return fail(s, op, h, UMTL_E_MEM, UMTL_DE_RANGE, pos);
	} else {
		if (r->offset || r->bytes_per_row || r->bytes_per_image)
			return fail(s, op, h, UMTL_E_MEM, UMTL_DE_INVAL, pos);
		/* budget: full mip chain bound (4/3 of level 0), times samples */
		need = (uint64_t)w * ht * images * f->bytes * smp;
		need += need / 3;
		if (r->storage == UMTL_STORAGE_PRIVATE && !fits(s->private_bytes, need, s->lim.max_private_bytes))
			return fail(s, op, h, UMTL_E_LIMIT, UMTL_DE_NOMEM, pos);
	}
	struct umtl_obj *o = NULL;
	int d = new_obj(s, h, &o);
	if (d)
		return fail(s, op, h, (uint32_t)d, d == UMTL_E_EXISTS ? UMTL_DE_EXIST : UMTL_DE_INVAL, pos);
	o->type = UMTL_OBJ_TEXTURE;
	o->storage = (uint8_t)r->storage;
	o->mem = r->mem;
	o->offset = r->offset;
	o->length = priv ? 0 : need;
	o->host = host;
	o->tex_type = t;
	o->width = w;
	o->height = ht;
	o->depth = dp;
	o->mips = r->mip_levels;
	o->layers = layers;
	o->samples = smp;
	o->usage = r->usage;
	o->bytes_per_row = r->bytes_per_row;
	o->bytes_per_image = images > 1 ? bpi : (uint64_t)r->bytes_per_row * ht;
	o->fmt = f;
	int rc = s->eng->texture_create ? s->eng->texture_create(s->eng_ctx, o) : 0;
	if (rc == -UMTL_DE_NOTSUP) {
		/* 0.9: the device cannot make it (format, usage, shape, samples, layout): not a slot error. The handle is a
		   refused texture without an engine object; its uses are dropped and counted (UMTL_RESP_NOTICE) */
		o->eng = NULL;
		o->refused = 1;
		o->length = priv ? 0 : o->length;
		s->obj[UMTL_HANDLE_INDEX(h)] = o;
		s->nobj++;
		s->st.textures_refused++;
		memset(&s->notice, 0, sizeof(s->notice));
		s->notice.h.op = UMTL_RESP_NOTICE;
		s->notice.h.size = sizeof(s->notice);
		s->notice.op = op;
		s->notice.handle = h;
		s->notice.reason = o->refuse_why ? o->refuse_why : UMTL_REFUSE_SHAPE;
		s->notice.cmd_pos = pos;
		return UMTL_EXEC_RESP_NOTICE;
	}
	if (rc) {
		free(o);
		return fail(s, op, h, UMTL_E_ENGINE, -rc, pos);
	}
	if (r->storage == UMTL_STORAGE_PRIVATE)
		s->private_bytes += need;
	o->length = priv ? need : o->length;   /* private: remembered for the budget on destroy */
	s->obj[UMTL_HANDLE_INDEX(h)] = o;
	s->nobj++;
	return 0;
}

/* 0.4: one depth (kind_bit 1) or stencil (2) attachment of a pass */
static int
ds_att(struct umtl_slot *s, uint32_t op, const struct umtl_ds_att *a, uint32_t kind_bit, struct umtl_render_desc *d,
       uint32_t *used, uint64_t pos)
{
	if (!a->texture) {
		if (a->level || a->slice || a->load || a->store || a->_pad || a->clear_depth != 0.0f || a->clear_stencil ||
		    a->_pad2)
			return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		return 0;
	}
	struct umtl_obj *t = umtl_lookup(s, a->texture, UMTL_OBJ_TEXTURE);
	if (!t)
		return fail(s, op, a->texture, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
	if (!(t->fmt->kind & kind_bit) || !(t->usage & UMTL_USAGE_RENDER_TARGET) || t->tex_type == UMTL_TEX_3D)
		return fail(s, op, a->texture, UMTL_E_TYPE, UMTL_DE_INVAL, pos);
	int depth = kind_bit == 1;
	if (a->level >= t->mips || a->slice >= slices(t) || a->load > UMTL_LOAD_CLEAR || a->store > UMTL_STORE_STORE ||
	    a->_pad || a->_pad2 || !(a->clear_depth >= 0.0f && a->clear_depth <= 1.0f) ||   /* NaN fails too */
	    (depth ? a->clear_stencil != 0 : (a->clear_stencil > 255 || a->clear_depth != 0.0f)))
		return fail(s, op, a->texture, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
	uint32_t w = mipdim(t->width, a->level), h = mipdim(t->height, a->level);
	if (*used && (w != d->width || h != d->height))
		return fail(s, op, a->texture, UMTL_E_DIMS, UMTL_DE_INVAL, pos);
	if (!depth && d->depth.tex == t && (d->depth.level != a->level || d->depth.slice != a->slice))
		return fail(s, op, a->texture, UMTL_E_STATE, UMTL_DE_INVAL, pos);
	d->width = w;
	d->height = h;
	(*used)++;
	if (depth) {
		d->depth.tex = t;
		d->depth.level = a->level;
		d->depth.slice = a->slice;
		d->depth.load = a->load;
		d->depth.store = a->store;
		d->depth.clear_depth = a->clear_depth;
	} else {
		d->stencil.tex = t;
		d->stencil.level = a->level;
		d->stencil.slice = a->slice;
		d->stencil.load = a->load;
		d->stencil.store = a->store;
		d->stencil.clear_stencil = a->clear_stencil;
	}
	return 0;
}

static int
render_begin(struct umtl_slot *s, const struct umtl_render_begin *r, uint64_t pos)
{
	const uint32_t op = r->h.op;
	if (!s->in_cb || s->in_render || s->in_compute)
		return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
	if (r->ncolor > UMTL_MAX_COLOR || r->_pad || (r->ncolor == 0 && !r->depth.texture && !r->stencil.texture))
		return fail(s, op, 0, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
	struct umtl_render_desc d;
	memset(&d, 0, sizeof(d));
	d.ncolor = r->ncolor;
	uint32_t used = 0;
	for (uint32_t i = 0; i < r->ncolor; i++) {
		const struct umtl_color_att *a = &r->color[i];
		if (!a->texture) {
			if (a->level || a->slice || a->load || a->store)
				return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
			continue;
		}
		struct umtl_obj *t = umtl_lookup(s, a->texture, UMTL_OBJ_TEXTURE);
		if (!t)
			return fail(s, op, a->texture, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
		if (t->fmt->kind != 0 || !t->fmt->renderable || !(t->usage & UMTL_USAGE_RENDER_TARGET))
			return fail(s, op, a->texture, UMTL_E_TYPE, UMTL_DE_INVAL, pos);
		uint32_t nsl = t->tex_type == UMTL_TEX_3D ? mipdim(t->depth, a->level) : slices(t);
		if (a->level >= t->mips || a->slice >= nsl || a->load > UMTL_LOAD_CLEAR || a->store > UMTL_STORE_STORE ||
		    a->_pad)
			return fail(s, op, a->texture, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		uint32_t w = mipdim(t->width, a->level), h = mipdim(t->height, a->level);
		if (used && (w != d.width || h != d.height))
			return fail(s, op, a->texture, UMTL_E_DIMS, UMTL_DE_INVAL, pos);
		for (uint32_t j = 0; j < i; j++)
			if (d.color[j].tex == t && d.color[j].level == a->level && d.color[j].slice == a->slice)
				return fail(s, op, a->texture, UMTL_E_EXISTS, UMTL_DE_INVAL, pos);
		for (int c = 0; c < 4; c++)
			if (a->clear[c] != a->clear[c])   /* NaN: refuse rather than pass it to the driver */
				return fail(s, op, a->texture, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		d.width = w;
		d.height = h;
		used++;
		d.color[i].tex = t;
		d.color[i].level = a->level;
		d.color[i].slice = a->slice;
		d.color[i].load = a->load;
		d.color[i].store = a->store;
		memcpy(d.color[i].clear, a->clear, sizeof(a->clear));
	}
	if (ds_att(s, op, &r->depth, 1, &d, &used, pos) || ds_att(s, op, &r->stencil, 2, &d, &used, pos))
		return s->error;
	if (!used)
		return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
	/* 0.9: a refused attachment: the pass is validated as usual, but nothing of it reaches the engine */
	int skip = (d.depth.tex && d.depth.tex->refused) || (d.stencil.tex && d.stencil.tex->refused);
	for (uint32_t i = 0; i < d.ncolor; i++)
		skip |= d.color[i].tex && d.color[i].tex->refused;
	int rc = !skip && s->eng->render_begin ? s->eng->render_begin(s->eng_ctx, &d) : 0;
	if (rc)
		return fail(s, op, 0, UMTL_E_ENGINE, -rc, pos);
	if (skip)
		s->st.ops_dropped++;
	s->pass_skip = skip;
	s->rbound[UMTL_STAGE_VERTEX] = s->rbound[UMTL_STAGE_FRAGMENT] = 0;   /* bindings are per pass */
	s->in_render = 1;
	s->cur_pso = NULL;   /* encoder state is per pass (the engine resets its own) */
	s->vp_w = d.width;
	s->vp_h = d.height;
	return 0;
}

static int
copy_tex_buf(struct umtl_slot *s, const struct umtl_copy_tex_buf *r, uint64_t pos)
{
	const uint32_t op = r->h.op;
	if (!s->in_cb || s->in_render || s->in_compute)
		return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
	struct umtl_obj *t = umtl_lookup(s, r->texture, UMTL_OBJ_TEXTURE);
	struct umtl_obj *b = umtl_lookup(s, r->buffer, UMTL_OBJ_BUFFER);
	if (!t || !b)
		return fail(s, op, t ? r->buffer : r->texture, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
	if (t->samples != 1 || t->fmt->kind == 3)
		return fail(s, op, r->texture, UMTL_E_TYPE, UMTL_DE_NOTSUP, pos);
	uint32_t lw = mipdim(t->width, r->level), lh = mipdim(t->height, r->level);
	uint32_t ld = t->tex_type == UMTL_TEX_3D ? mipdim(t->depth, r->level) : 1;
	if (r->level >= t->mips || r->slice >= slices(t) || r->w == 0 || r->hgt == 0 || r->d == 0 ||
	    !fits(r->x, r->w, lw) || !fits(r->y, r->hgt, lh) || !fits(r->z, r->d, ld))
		return fail(s, op, r->texture, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
	uint64_t row = (uint64_t)r->w * t->fmt->bytes;
	if (r->bytes_per_row < row || (r->d > 1 && r->bytes_per_image < (uint64_t)r->bytes_per_row * r->hgt))
		return fail(s, op, r->texture, UMTL_E_DIMS, UMTL_DE_INVAL, pos);
	uint64_t span = (uint64_t)(r->d - 1) * r->bytes_per_image + (uint64_t)(r->hgt - 1) * r->bytes_per_row + row;
	if (!fits(r->buffer_offset, span, b->length))
		return fail(s, op, r->buffer, UMTL_E_RANGE, UMTL_DE_RANGE, pos);
	if (t->refused) {                /* 0.9: validated, then dropped */
		s->st.ops_dropped++;
		return 0;
	}
	const uint32_t org[3] = { r->x, r->y, r->z }, ext[3] = { r->w, r->hgt, r->d };
	int rc = s->eng->copy_tex_buf ? s->eng->copy_tex_buf(s->eng_ctx, op == UMTL_OP_COPY_TEX_TO_BUF, t, r->level,
	    r->slice, org, ext, b, r->buffer_offset, r->bytes_per_row, r->d > 1 ? r->bytes_per_image : 0) : 0;
	return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
}

/* ------------------------------------------------------------------ M3 */
static int
insert(struct umtl_slot *s, struct umtl_obj *o)
{
	s->obj[UMTL_HANDLE_INDEX(o->handle)] = o;
	s->nobj++;
	return 0;
}

static int
library_create(struct umtl_slot *s, const struct umtl_library_create *r, uint64_t pos)
{
	const uint32_t op = r->h.op;
	if (!r->mem || r->length == 0 || r->length > UMTL_MAX_LIBRARY)
		return fail(s, op, r->handle, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
	const void *host = s->mem.resolve(s->mem.ctx, r->mem, r->offset, r->length, 0);
	if (!host)
		return fail(s, op, r->handle, UMTL_E_MEM, UMTL_DE_RANGE, pos);
	struct umtl_obj *o = NULL;
	int d = new_obj(s, r->handle, &o);
	if (d)
		return fail(s, op, r->handle, (uint32_t)d, d == UMTL_E_EXISTS ? UMTL_DE_EXIST : UMTL_DE_INVAL, pos);
	o->type = UMTL_OBJ_LIBRARY;
	o->length = r->length;
	int rc = s->eng->library_create ? s->eng->library_create(s->eng_ctx, o, host, r->length) : 0;
	if (rc) {
		free(o);
		return fail(s, op, r->handle, UMTL_E_ENGINE, -rc, pos);
	}
	return insert(s, o);
}

/* Metal function names are C++ identifiers in practice; refuse anything that is not printable ASCII without
   spaces (the name reaches a command line and log lines) */
static int
name_ok(const char *n, uint32_t len)
{
	if (n[0] == '-')
		return 0;
	for (uint32_t i = 0; i < len; i++)
		if ((unsigned char)n[i] <= 0x20 || (unsigned char)n[i] >= 0x7f || n[i] == '"' || n[i] == '\\')
			return 0;
	return 1;
}

/* function constants: known scalar/vector types, unused value bytes zero, identifier names, no duplicates */
static int
fconst_ok(const struct umtl_fconst *fc, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		const struct umtl_fconst *f = &fc[i];
		uint32_t sz = umtl_fc_size(f->type);
		if (!sz || f->_pad)
			return 0;
		for (uint32_t k = sz; k < sizeof(f->value); k++)
			if (f->value[k])
				return 0;
		if (f->index == UMTL_FC_NAMED) {
			if (!f->name_len || f->name_len > UMTL_MAX_FC_NAME || (f->name[0] >= '0' && f->name[0] <= '9'))
				return 0;
			for (uint32_t k = 0; k < sizeof(f->name); k++) {
				char c = f->name[k];
				int idc = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
				if (k < f->name_len ? !idc : c != 0)
					return 0;
			}
		} else if (f->name_len) {
			return 0;
		} else {
			for (uint32_t k = 0; k < sizeof(f->name); k++)
				if (f->name[k])
					return 0;
		}
		for (uint32_t j = 0; j < i; j++)
			if (fc[j].index == f->index && (f->index != UMTL_FC_NAMED || !strcmp(fc[j].name, f->name)))
				return 0;
	}
	return 1;
}

/* the largest FUNCTION_CREATE (name, every constant, a specialized name) is one record */
_Static_assert(sizeof(struct umtl_function_create) + UMTL_MAX_NAME + 7u + UMTL_MAX_FCONST * sizeof(struct umtl_fconst) +
               8u + UMTL_MAX_NAME + 7u <= UMTL_MAX_RECORD, "FUNCTION_CREATE fits a record");

static int
function_create(struct umtl_slot *s, const uint8_t *rec, uint32_t len, uint64_t pos)
{
	struct umtl_function_create r;
	memcpy(&r, rec, sizeof(r));
	const uint32_t op = r.h.op;
	const uint32_t at = (sizeof(r) + r.name_len + 7) & ~7u;
	/* 0.6: with UMTL_FN_AS_NAME, {as_len, 0} and the name after the constants */
	const uint32_t fc_end = at + r.nconst * (uint32_t)sizeof(struct umtl_fconst);
	uint32_t as_len = 0, as_zero = 0;
	if ((r.flags & UMTL_FN_AS_NAME) && r.name_len && r.name_len <= UMTL_MAX_NAME && r.nconst <= UMTL_MAX_FCONST &&
	    len >= fc_end + 8) {
		memcpy(&as_len, rec + fc_end, 4);
		memcpy(&as_zero, rec + fc_end + 4, 4);
	}
	if (r.name_len == 0 || r.name_len > UMTL_MAX_NAME || r.nconst > UMTL_MAX_FCONST ||
	    ((r.flags & UMTL_FN_AS_NAME) ? as_len == 0 || as_len > UMTL_MAX_NAME ||
	                                   len != fc_end + ((8 + as_len + 7) & ~7u) : len != fc_end))
		return fail(s, op, r.handle, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
	if ((r.flags & ~(UMTL_FN_SPECIALIZED | UMTL_FN_AS_NAME)) || as_zero)
		return fail(s, op, r.handle, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
	struct umtl_fconst *fc = NULL;
	if (r.nconst) {
		fc = malloc(r.nconst * sizeof(*fc));
		if (!fc)
			return fail(s, op, r.handle, UMTL_E_LIMIT, UMTL_DE_NOMEM, pos);
		memcpy(fc, rec + at, r.nconst * sizeof(*fc));
		if (!fconst_ok(fc, r.nconst)) {
			free(fc);
			return fail(s, op, r.handle, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		}
	}
#define FC_FAIL(...) do { free(fc); return fail(__VA_ARGS__); } while (0)
	const char *name = (const char *)rec + sizeof(r), *as = (const char *)rec + fc_end + 8;
	if (!name_ok(name, r.name_len) || (as_len && !name_ok(as, as_len)))
		FC_FAIL(s, op, r.handle, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
	struct umtl_obj *lib = umtl_lookup(s, r.library, UMTL_OBJ_LIBRARY);
	if (!lib)
		FC_FAIL(s, op, r.library, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
	struct umtl_obj *o = NULL;
	int d = new_obj(s, r.handle, &o);
	if (d)
		FC_FAIL(s, op, r.handle, (uint32_t)d, d == UMTL_E_EXISTS ? UMTL_DE_EXIST : UMTL_DE_INVAL, pos);
	o->type = UMTL_OBJ_FUNCTION;
	o->name = malloc(r.name_len + 1);
	o->as_name = as_len ? malloc(as_len + 1) : NULL;
	if (!o->name || (as_len && !o->as_name)) {
		free(o->name);
		free(o->as_name);
		free(o);
		FC_FAIL(s, op, r.handle, UMTL_E_LIMIT, UMTL_DE_NOMEM, pos);
	}
	memcpy(o->name, name, r.name_len);
	o->name[r.name_len] = 0;
	if (as_len) {
		memcpy(o->as_name, as, as_len);
		o->as_name[as_len] = 0;
	}
	o->fn_flags = r.flags;
	o->lib = lib;
	o->fc = fc;
	o->nfc = r.nconst;
	int rc = s->eng->function_create ? s->eng->function_create(s->eng_ctx, o) : 0;
	if (rc) {
		free(o->name);
		free(o->as_name);
		free(o);
		FC_FAIL(s, op, r.handle, UMTL_E_ENGINE, -rc, pos);
	}
#undef FC_FAIL
	lib->refs++;
	return insert(s, o);
}

/* 0.6: the linked functions of the pipeline created next (kept in s->links until its create record) */
static int
pso_links(struct umtl_slot *s, const uint8_t *rec, uint32_t len, uint64_t pos)
{
	struct umtl_pso_links r;
	memcpy(&r, rec, sizeof(r));
	const uint32_t op = r.h.op;
	if (r.n == 0 || r.n > UMTL_MAX_LINKS || len != sizeof(r) + r.n * (uint32_t)sizeof(struct umtl_link))
		return fail(s, op, r.pso, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
	if (s->in_cb)                    /* it belongs to a pipeline creation: never inside a command buffer */
		return fail(s, op, r.pso, UMTL_E_STATE, UMTL_DE_INVAL, pos);
	struct umtl_links *L = &s->links;
	for (uint32_t i = 0; i < r.n; i++) {
		struct umtl_link e;
		memcpy(&e, rec + sizeof(r) + i * sizeof(e), sizeof(e));
		struct umtl_obj *fn = umtl_lookup(s, e.fn, UMTL_OBJ_FUNCTION);
		if (!fn)
			return fail(s, op, e.fn, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
		if (e.stage > UMTL_STAGE_COMPUTE || e.list > UMTL_LINK_BINARY || e._pad)
			return fail(s, op, e.fn, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		for (uint32_t k = 0; k < i; k++)
			if (L->e[k].fn == fn && L->e[k].stage == e.stage && L->e[k].list == e.list)
				return fail(s, op, e.fn, UMTL_E_EXISTS, UMTL_DE_EXIST, pos);
		L->e[i] = (struct umtl_link_desc){ fn, e.stage, e.list };
	}
	L->pso = r.pso;
	L->n = r.n;
	return 0;
}

/* ------------------------------------------------------------------ 0.7 stitched libraries */
static uint32_t
pad8(uint32_t n)
{
	return (n + 7u) & ~7u;
}

static int
zeros(const uint8_t *p, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		if (p[i])
			return 0;
	return 1;
}

/* one graph's nodes, arguments and dependencies (UMTL_E_* detail, 0 if valid) */
static uint32_t
sgraph_check(const struct umtl_sgraph *g, uint32_t nfn)
{
	for (uint32_t k = 0; k < g->nnode; k++) {
		const struct umtl_stitch_node *n = &g->node[k];
		if (n->_pad || (uint32_t)n->arg0 + n->nargs > g->narg || (uint32_t)n->dep0 + n->ndeps > g->ndep)
			return UMTL_E_RANGE;
		if (n->kind == UMTL_SNODE_EARLY_RETURN) {
			if (n->fn != UMTL_STITCH_NONE || n->nargs != 1 || g->arg[n->arg0].kind != UMTL_SARG_NODE)
				return UMTL_E_RANGE;
		} else if (n->kind != UMTL_SNODE_CALL && n->kind != UMTL_SNODE_CALL_EARLY_RETURN) {
			return UMTL_E_ENUM;
		} else if (n->fn >= nfn) {
			return UMTL_E_RANGE;
		}
	}
	for (uint32_t i = 0; i < g->narg; i++) {
		const struct umtl_stitch_arg *a = &g->arg[i];
		uint32_t lim;
		switch (a->kind) {
		case UMTL_SARG_NODE:
			if (a->node >= g->nnode || a->index || a->offset || a->flags)
				return UMTL_E_RANGE;
			continue;
		case UMTL_SARG_THREAD_POSITION_IN_GRID:
		case UMTL_SARG_THREAD_POSITION_IN_THREADGROUP:
			if (a->node || a->index || a->offset || a->flags || !(g->flags & UMTL_STITCH_KERNEL))
				return UMTL_E_RANGE;
			continue;
		case UMTL_SARG_INPUT: lim = 4u * UMTL_MAX_STITCH_NODES; break;
		case UMTL_SARG_BUFFER:
		case UMTL_SARG_BUFFER_ADDRESS: lim = UMTL_MAX_VBUF; break;
		case UMTL_SARG_TEXTURE: lim = UMTL_MAX_TEXSLOT; break;
		case UMTL_SARG_SAMPLER: lim = UMTL_MAX_SAMPSLOT; break;
		case UMTL_SARG_IMAGEBLOCK: lim = UMTL_MAX_VBUF; break;
		default: return UMTL_E_ENUM;
		}
		int addr = a->kind == UMTL_SARG_BUFFER_ADDRESS;
		if (a->node || a->index >= lim || (addr ? a->offset > 0xffffffffull || (a->flags & ~UMTL_SARG_DEREF) :
		                                           a->offset || a->flags))
			return UMTL_E_RANGE;
	}
	for (uint32_t i = 0; i < g->ndep; i++)
		if (g->dep[i] >= g->nnode)
			return UMTL_E_RANGE;
	/* no cycle through arguments and dependencies: settle nodes whose predecessors are settled until none is left */
	uint8_t done[UMTL_MAX_STITCH_NODES] = { 0 };
	for (uint32_t left = g->nnode; left;) {
		uint32_t settled = 0;
		for (uint32_t k = 0; k < g->nnode; k++) {
			const struct umtl_stitch_node *n = &g->node[k];
			int ready = !done[k];
			for (uint32_t i = 0; ready && i < n->nargs; i++) {
				const struct umtl_stitch_arg *a = &g->arg[n->arg0 + i];
				ready = a->kind != UMTL_SARG_NODE || done[a->node];
			}
			for (uint32_t i = 0; ready && i < n->ndeps; i++)
				ready = done[g->dep[n->dep0 + i]];
			if (ready) {
				done[k] = 1;
				settled++;
			}
		}
		if (!settled)
			return UMTL_E_RANGE;
		left -= settled;
	}
	return 0;
}

static int
stitched_library_create(struct umtl_slot *s, const uint8_t *rec, uint32_t len, uint64_t pos)
{
	struct umtl_stitched_library r;
	memcpy(&r, rec, sizeof(r));
	const uint32_t op = r.h.op, h = r.handle;
	const uint32_t fn_end = (uint32_t)sizeof(r) + pad8(r.nfn * 4u);
	if (r.nfn == 0 || r.nfn > UMTL_MAX_STITCH_FNS || r.ngraph == 0 || r.ngraph > UMTL_MAX_STITCH_GRAPHS ||
	    len < fn_end)
		return fail(s, op, h, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
	/* one allocation: the descriptor, its function and graph tables, a copy of the record (node, argument and
	   dependency tables point into it) and the names */
	const size_t a_fn = sizeof(struct umtl_stitched), a_g = a_fn + r.nfn * sizeof(struct umtl_obj *),
	             a_rec = a_g + r.ngraph * sizeof(struct umtl_sgraph), a_names = a_rec + pad8(len),
	             total = a_names + (size_t)r.ngraph * (UMTL_MAX_NAME + 1);
	uint8_t *blk = calloc(1, total);
	if (!blk)
		return fail(s, op, h, UMTL_E_LIMIT, UMTL_DE_NOMEM, pos);
	struct umtl_stitched *st = (struct umtl_stitched *)blk;
	st->fn = (struct umtl_obj **)(blk + a_fn);
	st->g = (struct umtl_sgraph *)(blk + a_g);
	uint8_t *cp = blk + a_rec;
	char *names = (char *)blk + a_names;
	memcpy(cp, rec, len);
	uint32_t detail = 0, bad = h;
	int err = UMTL_DE_INVAL;
	for (uint32_t i = 0; i < r.nfn && !detail; i++) {
		uint32_t fh;
		memcpy(&fh, cp + sizeof(r) + 4u * i, 4);
		struct umtl_obj *f = umtl_lookup(s, fh, UMTL_OBJ_FUNCTION);
		if (!f) {
			detail = UMTL_E_HANDLE, err = UMTL_DE_NOENT, bad = fh;
		} else if (f->lib->st) {     /* a node function of a stitched library: planned */
			detail = UMTL_E_TYPE, bad = fh;
		}
		st->fn[i] = f;
	}
	if (!detail && !zeros(cp + sizeof(r) + 4u * r.nfn, fn_end - (uint32_t)sizeof(r) - 4u * r.nfn))
		detail = UMTL_E_RANGE;
	uint32_t at = fn_end;
	for (uint32_t gi = 0; gi < r.ngraph && !detail; gi++) {
		struct umtl_stitch_graph gh;
		if (len - at < sizeof(gh)) {
			detail = UMTL_E_SIZE;
			break;
		}
		memcpy(&gh, cp + at, sizeof(gh));
		if (gh.nnode == 0 || gh.nnode > UMTL_MAX_STITCH_NODES || gh.narg > 4u * gh.nnode ||
		    gh.ndep > 4u * gh.nnode || gh.name_len == 0 || gh.name_len > UMTL_MAX_NAME) {
			detail = UMTL_E_SIZE;
			break;
		}
		const uint32_t o_name = at + (uint32_t)sizeof(gh), o_node = o_name + pad8(gh.name_len),
		               o_arg = o_node + pad8(gh.nnode * (uint32_t)sizeof(struct umtl_stitch_node)),
		               o_dep = o_arg + gh.narg * (uint32_t)sizeof(struct umtl_stitch_arg),
		               end = o_dep + pad8(gh.ndep * 2u);
		if (gh.size != end - at || end > len) {
			detail = UMTL_E_SIZE;
			break;
		}
		if (!zeros(cp + o_name + gh.name_len, o_node - o_name - gh.name_len) ||
		    !zeros(cp + o_node + gh.nnode * (uint32_t)sizeof(struct umtl_stitch_node),
		           o_arg - o_node - gh.nnode * (uint32_t)sizeof(struct umtl_stitch_node)) ||
		    !zeros(cp + o_dep + gh.ndep * 2u, end - o_dep - gh.ndep * 2u) ||
		    (gh.flags & ~(uint32_t)(UMTL_STITCH_KERNEL | UMTL_STITCH_INLINE)) ||
		    (gh.output != UMTL_STITCH_NONE && gh.output >= gh.nnode) ||
		    !name_ok((const char *)cp + o_name, gh.name_len)) {
			detail = UMTL_E_RANGE;
			break;
		}
		struct umtl_sgraph *g = &st->g[gi];
		g->name = names + gi * (UMTL_MAX_NAME + 1);
		memcpy(g->name, cp + o_name, gh.name_len);
		for (uint32_t k = 0; k < gi && !detail; k++)
			if (!strcmp(st->g[k].name, g->name))
				detail = UMTL_E_EXISTS, err = UMTL_DE_EXIST;
		g->nnode = gh.nnode;
		g->narg = gh.narg;
		g->ndep = gh.ndep;
		g->output = gh.output;
		g->flags = gh.flags;
		g->node = (const struct umtl_stitch_node *)(const void *)(cp + o_node);
		g->arg = (const struct umtl_stitch_arg *)(const void *)(cp + o_arg);
		g->dep = (const uint16_t *)(const void *)(cp + o_dep);
		if (!detail)
			detail = sgraph_check(g, r.nfn);
		at = end;
	}
	if (!detail && at != len)
		detail = UMTL_E_SIZE;
	struct umtl_obj *o = NULL;
	if (!detail) {
		int d = new_obj(s, h, &o);
		if (d)
			detail = (uint32_t)d, err = d == UMTL_E_EXISTS ? UMTL_DE_EXIST : UMTL_DE_INVAL;
	}
	if (detail) {
		free(blk);
		return fail(s, op, bad, detail, err, pos);
	}
	st->nfn = r.nfn;
	st->ngraph = r.ngraph;
	o->type = UMTL_OBJ_LIBRARY;
	o->st = st;
	int rc = s->eng->stitched_library_create ? s->eng->stitched_library_create(s->eng_ctx, o) : 0;
	if (rc) {
		free(blk);
		free(o);
		return fail(s, op, h, UMTL_E_ENGINE, -rc, pos);
	}
	for (uint32_t i = 0; i < st->nfn; i++)
		st->fn[i]->refs++;
	return insert(s, o);
}

/* the waiting PSO_LINKS of a create record, its stages checked against the pipeline kind; 0 or -1. The create
   clears s->links.n once the engine has seen it (a failure fails the slot: nothing reads it after that). */
static int
take_links(struct umtl_slot *s, int compute, const struct umtl_links **lk)
{
	*lk = NULL;
	if (!s->links.n)
		return 0;
	for (uint32_t i = 0; i < s->links.n; i++)
		if (compute ? s->links.e[i].stage != UMTL_STAGE_COMPUTE : s->links.e[i].stage == UMTL_STAGE_COMPUTE)
			return -1;
	*lk = &s->links;
	return 0;
}

/* the answer every pipeline creation gives (UMTL_RESP_PSO), refused until the engine says otherwise */
static struct umtl_resp_pso *
pso_resp_init(struct umtl_slot *s, uint32_t cookie, uint32_t handle)
{
	struct umtl_resp_pso *rp = &s->pso_resp;
	memset(rp, 0, sizeof(*rp));
	rp->h.op = UMTL_RESP_PSO;
	rp->h.size = sizeof(*rp);
	rp->cookie = cookie;
	rp->handle = handle;
	rp->status = -UMTL_DE_NOTSUP;
	return rp;
}

static int
pso_create(struct umtl_slot *s, const struct umtl_render_pso_create *r, uint64_t pos)
{
	const uint32_t op = r->h.op, h = r->handle;
	struct umtl_pso_desc d;
	memset(&d, 0, sizeof(d));
	if (take_links(s, 0, &d.links))
		return fail(s, op, h, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
	d.vfn = umtl_lookup(s, r->vertex_fn, UMTL_OBJ_FUNCTION);
	d.ffn = r->fragment_fn ? umtl_lookup(s, r->fragment_fn, UMTL_OBJ_FUNCTION) : NULL;
	if (!d.vfn || (r->fragment_fn && !d.ffn))
		return fail(s, op, d.vfn ? r->fragment_fn : r->vertex_fn, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
	if (r->ncolor > UMTL_MAX_COLOR || r->sample_count != 1 || r->topology_class > 3 ||
	    (r->flags & ~(UMTL_PSO_ALPHA_TO_COVERAGE | UMTL_PSO_ALPHA_TO_ONE | UMTL_PSO_NO_RASTER | UMTL_PSO_VERTEX_DESC)) ||
	    r->nlayouts > UMTL_MAX_VBUF || r->nattrs > UMTL_MAX_VBUF ||
	    (!(r->flags & UMTL_PSO_VERTEX_DESC) && (r->nlayouts || r->nattrs)))
		return fail(s, op, h, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
	const struct umtl_pixfmt *f;
	if ((r->depth_format && (!(f = umtl_pixfmt(r->depth_format)) || !(f->kind & 1))) ||
	    (r->stencil_format && (!(f = umtl_pixfmt(r->stencil_format)) || !(f->kind & 2))))
		return fail(s, op, h, UMTL_E_ENUM, UMTL_DE_INVAL, pos);
	for (uint32_t i = 0; i < UMTL_MAX_COLOR; i++) {
		const struct umtl_color_blend *c = &r->color[i];
		if (i >= r->ncolor) {
			static const struct umtl_color_blend zero;
			if (memcmp(c, &zero, sizeof(zero)))
				return fail(s, op, h, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
			continue;
		}
		if (c->pixel_format && (!(f = umtl_pixfmt(c->pixel_format)) || f->kind != 0))
			return fail(s, op, h, UMTL_E_ENUM, UMTL_DE_INVAL, pos);
		/* MTLBlendOperation 0..4, MTLBlendFactor 0..18, MTLColorWriteMask 5 bits (0x10: MTL4 "unspecialized") */
		if (c->blend > 1 || c->rgb_op > 4 || c->alpha_op > 4 || c->src_rgb > 18 || c->dst_rgb > 18 ||
		    c->src_alpha > 18 || c->dst_alpha > 18 || c->write_mask > 0x1f)
			return fail(s, op, h, UMTL_E_ENUM, UMTL_DE_INVAL, pos);
		d.color[i] = *c;
	}
	/* vertex descriptor: indices unique and in range, sorted into d */
	uint32_t seen = 0;
	for (uint32_t i = 0; i < r->nlayouts; i++) {
		const struct umtl_vtx_layout *l = &r->layout[i];
		if (l->index >= UMTL_MAX_VBUF || (seen & (1u << l->index)) || l->step_function > 4 || l->stride > 65536 ||
		    (l->stride % 4) || l->step_rate > (1u << 20))
			return fail(s, op, h, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		seen |= 1u << l->index;
	}
	for (uint32_t k = 0, n = 0; k < UMTL_MAX_VBUF; k++)
		for (uint32_t i = 0; i < r->nlayouts; i++)
			if (r->layout[i].index == k)
				d.layout[n++] = r->layout[i];
	seen = 0;
	for (uint32_t i = 0; i < r->nattrs; i++) {
		const struct umtl_vtx_attr *a = &r->attr[i];
		/* MTLVertexFormat: 1..55 except the unassigned 43 and 44 */
		if (a->index >= UMTL_MAX_VBUF || (seen & (1u << a->index)) || a->format == 0 || a->format > 55 ||
		    a->format == 43 || a->format == 44 || a->buffer_index >= UMTL_MAX_VBUF || a->offset > 65536)
			return fail(s, op, h, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		seen |= 1u << a->index;
	}
	for (uint32_t k = 0, n = 0; k < UMTL_MAX_VBUF; k++)
		for (uint32_t i = 0; i < r->nattrs; i++)
			if (r->attr[i].index == k)
				d.attr[n++] = r->attr[i];
	d.ncolor = r->ncolor;
	d.depth_format = r->depth_format;
	d.stencil_format = r->stencil_format;
	d.sample_count = r->sample_count;
	d.topology_class = r->topology_class;
	d.flags = r->flags;
	d.nlayouts = r->nlayouts;
	d.nattrs = r->nattrs;
	struct umtl_obj *o = NULL;
	int e = new_obj(s, h, &o);
	if (e)
		return fail(s, op, h, (uint32_t)e, e == UMTL_E_EXISTS ? UMTL_DE_EXIST : UMTL_DE_INVAL, pos);
	o->type = UMTL_OBJ_RENDER_PSO;
	struct umtl_resp_pso *rp = pso_resp_init(s, r->cookie, h);
	int rc = 0;
	if (s->eng->render_pso_create)
		rc = s->eng->render_pso_create(s->eng_ctx, o, &d, rp);
	else
		strcpy(rp->msg, "no shader engine");
	s->links.n = 0;                  /* the engine took what it needs from the links */
	rp->msg[sizeof(rp->msg) - 1] = 0;
	if (rc) {
		if (s->eng->destroy)
			s->eng->destroy(s->eng_ctx, o);
		free(o);
		return fail(s, op, h, UMTL_E_ENGINE, -rc, pos);
	}
	insert(s, o);
	return rp->status == UMTL_PSO_DEFERRED ? 0 : UMTL_EXEC_RESP_PSO;
}

/* 0.5: a compute pipeline over a kernel function; answered like a render pipeline (a translator refusal is the
   answer's status, never a slot error) */
static int
compute_pso_create(struct umtl_slot *s, const struct umtl_compute_pso_create *r, uint64_t pos)
{
	const uint32_t op = r->h.op, h = r->handle;
	struct umtl_compute_desc d = { umtl_lookup(s, r->function, UMTL_OBJ_FUNCTION), r->max_threads, NULL };
	if (take_links(s, 1, &d.links))
		return fail(s, op, h, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
	if (!d.fn)
		return fail(s, op, r->function, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
	if (r->flags || r->_pad || r->max_threads > UMTL_MAX_TG_THREADS)
		return fail(s, op, h, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
	struct umtl_obj *o = NULL;
	int e = new_obj(s, h, &o);
	if (e)
		return fail(s, op, h, (uint32_t)e, e == UMTL_E_EXISTS ? UMTL_DE_EXIST : UMTL_DE_INVAL, pos);
	o->type = UMTL_OBJ_COMPUTE_PSO;
	o->max_threads = r->max_threads;
	struct umtl_resp_pso *rp = pso_resp_init(s, r->cookie, h);
	int rc = 0;
	if (s->eng->compute_pso_create)
		rc = s->eng->compute_pso_create(s->eng_ctx, o, &d, rp);
	else
		strcpy(rp->msg, "no shader engine");
	s->links.n = 0;
	rp->msg[sizeof(rp->msg) - 1] = 0;
	if (rc) {
		if (s->eng->destroy)
			s->eng->destroy(s->eng_ctx, o);
		free(o);
		return fail(s, op, h, UMTL_E_ENGINE, -rc, pos);
	}
	insert(s, o);
	return rp->status == UMTL_PSO_DEFERRED ? 0 : UMTL_EXEC_RESP_PSO;
}

/* 0.5: dispatchThreadgroups (grid 0, 0, 0) or dispatchThreads; see struct umtl_dispatch_desc */
static int
dispatch(struct umtl_slot *s, const struct umtl_dispatch *r, uint64_t pos)
{
	const uint32_t op = r->h.op;
	if (!s->in_compute || !s->cur_cpso)
		return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
	uint64_t groups = 1, threads = 1;
	int grid = r->grid[0] || r->grid[1] || r->grid[2];
	for (int a = 0; a < 3; a++) {
		if (!r->groups[a] || !r->tg[a] || r->tg[a] > UMTL_MAX_TG_THREADS || (grid && !r->grid[a]) ||
		    (grid && r->groups[a] != r->grid[a] / r->tg[a] + (r->grid[a] % r->tg[a] != 0)))
			return fail(s, op, 0, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		groups *= r->groups[a];   /* each factor < 2^32: no overflow before the bound below fails */
		threads *= r->tg[a];
		if (groups > UMTL_MAX_DISPATCH_GROUPS)
			return fail(s, op, 0, UMTL_E_LIMIT, UMTL_DE_INVAL, pos);
	}
	uint32_t maxt = s->cur_cpso->max_threads ? s->cur_cpso->max_threads : UMTL_MAX_TG_THREADS;
	if (threads > maxt || r->threadgroup_mem > UMTL_MAX_TG_MEM)
		return fail(s, op, 0, UMTL_E_LIMIT, UMTL_DE_INVAL, pos);
	s->st.draws++;   /* dispatches count as draws (struct umtl_stats has no field of their own) */
	if (s->rbound[UMTL_STAGE_COMPUTE]) {   /* 0.9: a refused texture is bound */
		s->st.ops_dropped++;
		return 0;
	}
	struct umtl_dispatch_desc d;
	memcpy(d.groups, r->groups, sizeof(d.groups));
	memcpy(d.tg, r->tg, sizeof(d.tg));
	memcpy(d.grid, r->grid, sizeof(d.grid));
	d.threadgroup_mem = r->threadgroup_mem;
	int rc = s->eng->dispatch ? s->eng->dispatch(s->eng_ctx, &d) : 0;
	return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
}

/* 0.9: inside a render pass that names a refused texture nothing reaches the engine */
#define SKIPPING(s) ((s)->in_render && (s)->pass_skip)

/* 0.9: a draw of a skipped pass, or with a refused texture bound to a render stage: dropped (validated, counted) */
static int
draw_dropped(struct umtl_slot *s)
{
	if (!s->pass_skip && !s->rbound[UMTL_STAGE_VERTEX] && !s->rbound[UMTL_STAGE_FRAGMENT])
		return 0;
	s->st.ops_dropped++;
	return 1;
}

static int
in_pass(struct umtl_slot *s, uint32_t op, uint64_t pos)
{
	return s->in_render ? 0 : fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
}

/* a binding op's stage: vertex/fragment inside a render pass, compute inside a compute pass (0.5) */
static int
in_stage(struct umtl_slot *s, uint32_t op, uint32_t stage, uint64_t pos)
{
	int ok = stage == UMTL_STAGE_COMPUTE ? s->in_compute : stage <= UMTL_STAGE_FRAGMENT && s->in_render;
	return ok ? 0 : fail(s, op, 0, stage > UMTL_STAGE_COMPUTE ? UMTL_E_RANGE : UMTL_E_STATE, UMTL_DE_INVAL, pos);
}

static int
finite6(const float *v, int n)
{
	for (int i = 0; i < n; i++)
		if (v[i] != v[i] || v[i] > 1e9f || v[i] < -1e9f)
			return 0;
	return 1;
}

int
umtl_exec(struct umtl_slot *s, const void *rec, uint32_t len, uint64_t pos)
{
	struct umgpu_rec_hdr hd;
	if (len < sizeof(hd))
		return fail(s, 0, 0, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
	memcpy(&hd, rec, sizeof(hd));
	const uint32_t op = hd.op;
	if (s->error)
		return s->error;
	if (hd.size != len || (len & 7) || len > UMTL_MAX_RECORD || hd.flags)
		return fail(s, op, 0, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
	s->st.records++;
	s->st.record_bytes += len;
	if (!s->hello && op != UMTL_OP_HELLO && op != UMTL_OP_NOP)
		return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
	if (s->links.n) {                /* 0.6: only the create record PSO_LINKS named may come next */
		uint32_t h = 0;
		if (len >= 12)
			memcpy(&h, (const uint8_t *)rec + 8, 4);
		if ((op != UMTL_OP_RENDER_PSO_CREATE && op != UMTL_OP_COMPUTE_PSO_CREATE) || h != s->links.pso) {
			s->links.n = 0;
			return fail(s, op, h, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		}
	}
	/* fixed-size records: copy into an aligned local before reading fields */
	union {
		struct umtl_hello hello;
		struct umtl_stats_query sq;
		struct umtl_destroy de;
		struct umtl_buffer_create bc;
		struct umtl_texture_create tc;
		struct umtl_cb_begin cbb;
		struct umtl_cb_commit cbc;
		struct umtl_render_begin rb;
		struct umtl_copy_buffer cpb;
		struct umtl_copy_tex_buf ctb;
		struct umtl_fill_buffer fb;
		struct umtl_library_create lc;
		struct umtl_render_pso_create pc;
		struct umtl_set_buffer sb;
		struct umtl_set_bytes sy;
		struct umtl_set_viewport vp;
		struct umtl_set_scissor sc;
		struct umtl_set_raster ra;
		struct umtl_draw dr;
		struct umtl_draw_indexed di;
		struct umtl_set_texture st;
		struct umtl_sampler_create smp;
		struct umtl_set_depth_stencil dss;
		struct umtl_compute_pso_create cc;
		struct umtl_dispatch dp;
	} u;
	if (len <= sizeof(u))
		memcpy(&u, rec, len);
	else
		memcpy(&u, rec, sizeof(u));   /* variable-size records: the fixed head (their size is checked per op) */
	switch (op) {
	case UMTL_OP_NOP:
		return 0;
	case UMTL_OP_HELLO:
		NEED(struct umtl_hello);
		if (s->hello || u.hello.version_major != UMTL_VERSION_MAJOR || u.hello.flags)
			return fail(s, op, 0, UMTL_E_VERSION, UMTL_DE_NOTSUP, pos);
		s->hello = 1;
		s->minor = u.hello.version_minor;
		return 0;
	case UMTL_OP_STATS_QUERY:
		NEED(struct umtl_stats_query);
		return UMTL_EXEC_RESP_STATS;   /* caller answers with UMTL_RESP_STATS (cookie in the record) */
	case UMTL_OP_DESTROY: {
		NEED(struct umtl_destroy);
		struct umtl_obj *o = umtl_lookup(s, u.de.handle, UMTL_OBJ_NONE);
		if (!o || u.de._pad)
			return fail(s, op, u.de.handle, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
		if (o == s->cur_pso)
			s->cur_pso = NULL;
		if (o == s->cur_cpso)
			s->cur_cpso = NULL;
		if (o->storage == UMTL_STORAGE_PRIVATE && (o->type == UMTL_OBJ_BUFFER || o->type == UMTL_OBJ_TEXTURE))
			s->private_bytes -= o->length <= s->private_bytes ? o->length : s->private_bytes;
		s->obj[UMTL_HANDLE_INDEX(o->handle)] = NULL;
		s->nobj--;
		obj_free(s, o);   /* the engine defers the free past in-flight GPU work */
		return 0;
	}
	case UMTL_OP_BUFFER_CREATE:
		NEED(struct umtl_buffer_create);
		return buffer_create(s, &u.bc, pos);
	case UMTL_OP_TEXTURE_CREATE:
		NEED(struct umtl_texture_create);
		return texture_create(s, &u.tc, pos);
	case UMTL_OP_CB_BEGIN: {
		NEED(struct umtl_cb_begin);
		if (s->in_cb || u.cbb.queue != 0)
			return fail(s, op, u.cbb.cb, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		int rc = s->eng->cb_begin ? s->eng->cb_begin(s->eng_ctx, u.cbb.cb) : 0;
		if (rc)
			return fail(s, op, u.cbb.cb, UMTL_E_ENGINE, -rc, pos);
		s->in_cb = 1;
		s->cur_cb = u.cbb.cb;
		return 0;
	}
	case UMTL_OP_CB_COMMIT: {
		NEED(struct umtl_cb_commit);
		if (!s->in_cb || s->in_render || s->in_compute || u.cbc.cb != s->cur_cb)
			return fail(s, op, u.cbc.cb, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		if (u.cbc.fence_index >= UMGPU_FENCE_COUNT || u.cbc.value <= s->fence_last[u.cbc.fence_index])
			return fail(s, op, u.cbc.cb, UMTL_E_FENCE, UMTL_DE_INVAL, pos);
		int rc = s->eng->cb_commit ? s->eng->cb_commit(s->eng_ctx, u.cbc.cb, u.cbc.fence_index, u.cbc.value) : 0;
		if (rc)
			return fail(s, op, u.cbc.cb, UMTL_E_ENGINE, -rc, pos);
		s->fence_last[u.cbc.fence_index] = u.cbc.value;
		s->in_cb = 0;
		s->st.commits++;
		return 0;
	}
	case UMTL_OP_RENDER_BEGIN:
		if (len == UMTL_RENDER_BEGIN_03_SIZE) {
			memset(&u.rb.depth, 0, sizeof(u.rb.depth));
			memset(&u.rb.stencil, 0, sizeof(u.rb.stencil));
		} else {
			NEED(struct umtl_render_begin);
		}
		return render_begin(s, &u.rb, pos);
	case UMTL_OP_RENDER_END: {
		if (len != sizeof(struct umgpu_rec_hdr))
			return fail(s, op, 0, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
		if (!s->in_render)
			return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		int rc = !s->pass_skip && s->eng->render_end ? s->eng->render_end(s->eng_ctx) : 0;
		s->in_render = 0;
		s->pass_skip = 0;
		s->rbound[UMTL_STAGE_VERTEX] = s->rbound[UMTL_STAGE_FRAGMENT] = 0;
		s->cur_pso = NULL;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_COPY_BUFFER: {
		NEED(struct umtl_copy_buffer);
		if (!s->in_cb || s->in_render || s->in_compute)
			return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		struct umtl_obj *a = umtl_lookup(s, u.cpb.src, UMTL_OBJ_BUFFER), *b = umtl_lookup(s, u.cpb.dst, UMTL_OBJ_BUFFER);
		if (!a || !b)
			return fail(s, op, a ? u.cpb.dst : u.cpb.src, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
		if (u.cpb.size == 0 || !fits(u.cpb.src_offset, u.cpb.size, a->length) ||
		    !fits(u.cpb.dst_offset, u.cpb.size, b->length))
			return fail(s, op, 0, UMTL_E_RANGE, UMTL_DE_RANGE, pos);
		int rc = s->eng->copy_buffer ? s->eng->copy_buffer(s->eng_ctx, a, u.cpb.src_offset, b, u.cpb.dst_offset,
		                                                   u.cpb.size) : 0;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_COPY_TEX_TO_BUF:
	case UMTL_OP_COPY_BUF_TO_TEX:
		NEED(struct umtl_copy_tex_buf);
		return copy_tex_buf(s, &u.ctb, pos);
	case UMTL_OP_FILL_BUFFER: {
		NEED(struct umtl_fill_buffer);
		if (!s->in_cb || s->in_render || s->in_compute)
			return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		struct umtl_obj *b = umtl_lookup(s, u.fb.buffer, UMTL_OBJ_BUFFER);
		if (!b)
			return fail(s, op, u.fb.buffer, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
		if (u.fb.size == 0 || !fits(u.fb.offset, u.fb.size, b->length))
			return fail(s, op, u.fb.buffer, UMTL_E_RANGE, UMTL_DE_RANGE, pos);
		int rc = s->eng->fill_buffer ? s->eng->fill_buffer(s->eng_ctx, b, u.fb.offset, u.fb.size, u.fb.value) : 0;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_SYNC_RESOURCE: {
		NEED(struct umtl_destroy);
		struct umtl_obj *o = umtl_lookup(s, u.de.handle, UMTL_OBJ_NONE);
		if (!o || !s->in_cb || s->in_render || s->in_compute)
			return fail(s, op, u.de.handle, o ? UMTL_E_STATE : UMTL_E_HANDLE, UMTL_DE_INVAL, pos);
		if (o->storage != UMTL_STORAGE_MANAGED)
			return fail(s, op, u.de.handle, UMTL_E_TYPE, UMTL_DE_INVAL, pos);
		if (o->refused) {
			s->st.ops_dropped++;
			return 0;
		}
		int rc = s->eng->sync_resource ? s->eng->sync_resource(s->eng_ctx, o) : 0;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_LIBRARY_CREATE:
		NEED(struct umtl_library_create);
		return library_create(s, &u.lc, pos);
	case UMTL_OP_FUNCTION_CREATE:
		if (len < sizeof(struct umtl_function_create))
			return fail(s, op, 0, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
		return function_create(s, rec, len, pos);
	case UMTL_OP_PSO_LINKS:
		if (len < sizeof(struct umtl_pso_links))
			return fail(s, op, 0, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
		return pso_links(s, rec, len, pos);
	case UMTL_OP_STITCHED_LIBRARY_CREATE:
		if (len < sizeof(struct umtl_stitched_library))
			return fail(s, op, 0, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
		return stitched_library_create(s, rec, len, pos);
	case UMTL_OP_RENDER_PSO_CREATE:
		NEED(struct umtl_render_pso_create);
		if (s->in_cb)   /* pipelines are device objects: never inside a command buffer */
			return fail(s, op, u.pc.handle, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		return pso_create(s, &u.pc, pos);
	case UMTL_OP_COMPUTE_PSO_CREATE:
		NEED(struct umtl_compute_pso_create);
		if (s->in_cb)   /* a device object, as render pipelines */
			return fail(s, op, u.cc.handle, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		return compute_pso_create(s, &u.cc, pos);
	case UMTL_OP_COMPUTE_BEGIN: {
		if (len != sizeof(struct umgpu_rec_hdr))
			return fail(s, op, 0, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
		if (!s->in_cb || s->in_render || s->in_compute)
			return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		int rc = s->eng->compute_begin ? s->eng->compute_begin(s->eng_ctx) : 0;
		if (rc)
			return fail(s, op, 0, UMTL_E_ENGINE, -rc, pos);
		s->rbound[UMTL_STAGE_COMPUTE] = 0;
		s->in_compute = 1;
		s->cur_cpso = NULL;   /* encoder state is per pass */
		return 0;
	}
	case UMTL_OP_COMPUTE_END: {
		if (len != sizeof(struct umgpu_rec_hdr))
			return fail(s, op, 0, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
		if (!s->in_compute)
			return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		int rc = s->eng->compute_end ? s->eng->compute_end(s->eng_ctx) : 0;
		s->rbound[UMTL_STAGE_COMPUTE] = 0;
		s->in_compute = 0;
		s->cur_cpso = NULL;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_SET_COMPUTE_PSO: {
		NEED(struct umtl_destroy);
		if (!s->in_compute)
			return fail(s, op, u.de.handle, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		struct umtl_obj *o = umtl_lookup(s, u.de.handle, UMTL_OBJ_COMPUTE_PSO);
		if (!o || u.de._pad)
			return fail(s, op, u.de.handle, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
		int rc = s->eng->set_compute_pso ? s->eng->set_compute_pso(s->eng_ctx, o) : 0;
		if (rc)
			return fail(s, op, u.de.handle, UMTL_E_ENGINE, -rc, pos);
		s->cur_cpso = o;
		return 0;
	}
	case UMTL_OP_DISPATCH:
		NEED(struct umtl_dispatch);
		return dispatch(s, &u.dp, pos);
	case UMTL_OP_SET_RENDER_PSO: {
		NEED(struct umtl_destroy);
		if (in_pass(s, op, pos))
			return s->error;
		struct umtl_obj *o = umtl_lookup(s, u.de.handle, UMTL_OBJ_RENDER_PSO);
		if (!o || u.de._pad)
			return fail(s, op, u.de.handle, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
		int rc = !SKIPPING(s) && s->eng->set_render_pso ? s->eng->set_render_pso(s->eng_ctx, o) : 0;
		if (rc)
			return fail(s, op, u.de.handle, UMTL_E_ENGINE, -rc, pos);
		s->cur_pso = o;
		return 0;
	}
	case UMTL_OP_SET_BUFFER: {
		NEED(struct umtl_set_buffer);
		if (in_stage(s, op, u.sb.stage, pos))
			return s->error;
		if (u.sb.index >= UMTL_MAX_VBUF || u.sb._pad)
			return fail(s, op, 0, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		struct umtl_obj *b = NULL;
		if (u.sb.buffer) {
			b = umtl_lookup(s, u.sb.buffer, UMTL_OBJ_BUFFER);
			if (!b)
				return fail(s, op, u.sb.buffer, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
			if (u.sb.offset > b->length)
				return fail(s, op, u.sb.buffer, UMTL_E_RANGE, UMTL_DE_RANGE, pos);
		} else if (u.sb.offset) {
			return fail(s, op, 0, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		}
		int rc = !SKIPPING(s) && s->eng->set_buffer ?
		         s->eng->set_buffer(s->eng_ctx, u.sb.stage, u.sb.index, b, u.sb.offset) : 0;
		return rc ? fail(s, op, u.sb.buffer, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_SET_BYTES: {
		if (len < sizeof(struct umtl_set_bytes))
			return fail(s, op, 0, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
		if (in_stage(s, op, u.sy.stage, pos))
			return s->error;
		if (u.sy.index >= UMTL_MAX_VBUF || u.sy._pad || u.sy.length == 0 ||
		    u.sy.length > UMTL_MAX_INLINE || len != ((sizeof(u.sy) + u.sy.length + 7) & ~7u))
			return fail(s, op, 0, UMTL_E_SIZE, UMTL_DE_INVAL, pos);
		int rc = !SKIPPING(s) && s->eng->set_bytes ? s->eng->set_bytes(s->eng_ctx, u.sy.stage, u.sy.index,
		                                               (const uint8_t *)rec + sizeof(u.sy), u.sy.length) : 0;
		if (!rc)
			s->st.inline_bytes += u.sy.length;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_SET_VIEWPORT: {
		NEED(struct umtl_set_viewport);
		if (in_pass(s, op, pos))
			return s->error;
		const float v[6] = { u.vp.x, u.vp.y, u.vp.w, u.vp.hgt, u.vp.znear, u.vp.zfar };
		if (!finite6(v, 6))
			return fail(s, op, 0, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		int rc = !SKIPPING(s) && s->eng->set_viewport ? s->eng->set_viewport(s->eng_ctx, v) : 0;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_SET_SCISSOR: {
		NEED(struct umtl_set_scissor);
		if (in_pass(s, op, pos))
			return s->error;
		/* Metal: the rectangle must lie inside the render target */
		if (!fits(u.sc.x, u.sc.w, s->vp_w) || !fits(u.sc.y, u.sc.hgt, s->vp_h))
			return fail(s, op, 0, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		const uint32_t r4[4] = { u.sc.x, u.sc.y, u.sc.w, u.sc.hgt };
		int rc = !SKIPPING(s) && s->eng->set_scissor ? s->eng->set_scissor(s->eng_ctx, r4) : 0;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_SET_DEPTH_STENCIL: {
		NEED(struct umtl_set_depth_stencil);
		if (in_pass(s, op, pos))
			return s->error;
		const struct umtl_stencil_face *fc[2] = { &u.dss.front, &u.dss.back };
		int bad = u.dss.depth_compare > 7 || u.dss.depth_write > 1 || u.dss._p[0] || u.dss._p[1] ||
		          u.dss.ref_front > 255 || u.dss.ref_back > 255 || u.dss._pad;
		for (int i = 0; i < 2; i++)
			bad |= fc[i]->compare > 7 || fc[i]->fail > 7 || fc[i]->depth_fail > 7 || fc[i]->pass > 7 ||
			       fc[i]->enabled > 1 || fc[i]->_pad;
		if (bad)
			return fail(s, op, 0, UMTL_E_ENUM, UMTL_DE_INVAL, pos);
		int rc = !SKIPPING(s) && s->eng->set_depth_stencil ? s->eng->set_depth_stencil(s->eng_ctx, &u.dss) : 0;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_SET_RASTER: {
		NEED(struct umtl_set_raster);
		if (in_pass(s, op, pos))
			return s->error;
		if (u.ra.cull > 2 || u.ra.winding > 1 || u.ra.fill > 0 || u.ra._pad)
			return fail(s, op, 0, UMTL_E_ENUM, UMTL_DE_INVAL, pos);
		int rc = !SKIPPING(s) && s->eng->set_raster ?
		         s->eng->set_raster(s->eng_ctx, u.ra.cull, u.ra.winding, u.ra.fill) : 0;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_DRAW: {
		NEED(struct umtl_draw);
		if (in_pass(s, op, pos))
			return s->error;
		if (!s->cur_pso)
			return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		if (u.dr.primitive > UMTL_PRIM_TRIANGLE_STRIP || u.dr._pad || u.dr.vertex_count > (1u << 28) ||
		    u.dr.instance_count > (1u << 24) || !fits(u.dr.vertex_start, u.dr.vertex_count, UINT32_MAX) ||
		    !fits(u.dr.base_instance, u.dr.instance_count, UINT32_MAX))
			return fail(s, op, 0, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		s->st.draws++;
		if (!u.dr.vertex_count || !u.dr.instance_count)
			return 0;   /* Metal draws nothing */
		if (draw_dropped(s))
			return 0;
		struct umtl_draw_desc dd = { u.dr.primitive, u.dr.vertex_start, u.dr.vertex_count, u.dr.instance_count,
		                             u.dr.base_instance };
		int rc = s->eng->draw ? s->eng->draw(s->eng_ctx, &dd) : 0;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_SAMPLER_CREATE: {
		NEED(struct umtl_sampler_create);
		const struct umtl_sampler_create *r = &u.smp;
		if (r->min_filter > 1 || r->mag_filter > 1 || r->mip_filter > 2 || !r->max_anisotropy ||
		    r->max_anisotropy > 16 || r->s_address > 5 || r->t_address > 5 || r->r_address > 5 ||
		    r->border_color > 2 || r->compare > 7 || r->normalized > 1 || r->lod_average > 1 || r->_pad ||
		    !(r->lod_min >= 0.0f) || !(r->lod_max >= r->lod_min) || !(r->lod_max <= 1000.0f))
			return fail(s, op, r->handle, UMTL_E_ENUM, UMTL_DE_INVAL, pos);
		struct umtl_obj *o = NULL;
		int d = new_obj(s, r->handle, &o);
		if (d)
			return fail(s, op, r->handle, (uint32_t)d, d == UMTL_E_EXISTS ? UMTL_DE_EXIST : UMTL_DE_INVAL, pos);
		o->type = UMTL_OBJ_SAMPLER;
		o->smp = *r;
		int rc = s->eng->sampler_create ? s->eng->sampler_create(s->eng_ctx, o) : 0;
		if (rc) {
			free(o);
			return fail(s, op, r->handle, UMTL_E_ENGINE, -rc, pos);
		}
		return insert(s, o);
	}
	case UMTL_OP_SET_TEXTURE:
	case UMTL_OP_SET_SAMPLER: {
		NEED(struct umtl_set_texture);
		if (in_stage(s, op, u.st.stage, pos))
			return s->error;
		int tex = op == UMTL_OP_SET_TEXTURE;
		if (u.st.index >= (tex ? UMTL_MAX_TEXSLOT : UMTL_MAX_SAMPSLOT) ||
		    u.st._pad)
			return fail(s, op, 0, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		struct umtl_obj *o = NULL;
		if (u.st.object && !(o = umtl_lookup(s, u.st.object, tex ? UMTL_OBJ_TEXTURE : UMTL_OBJ_SAMPLER)))
			return fail(s, op, u.st.object, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
		if (tex) {                   /* 0.9: a refused texture binds as nothing; draws/dispatches while it is bound drop */
			uint32_t bit = 1u << u.st.index;
			s->rbound[u.st.stage] = o && o->refused ? s->rbound[u.st.stage] | bit : s->rbound[u.st.stage] & ~bit;
			if (o && o->refused) {
				s->st.ops_dropped++;
				o = NULL;
			}
		}
		int rc = SKIPPING(s) ? 0 :
		         tex ? (s->eng->set_texture ? s->eng->set_texture(s->eng_ctx, u.st.stage, u.st.index, o) : 0) :
		               (s->eng->set_sampler ? s->eng->set_sampler(s->eng_ctx, u.st.stage, u.st.index, o) : 0);
		return rc ? fail(s, op, u.st.object, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	case UMTL_OP_DRAW_INDEXED: {
		NEED(struct umtl_draw_indexed);
		if (in_pass(s, op, pos))
			return s->error;
		if (!s->cur_pso)
			return fail(s, op, 0, UMTL_E_STATE, UMTL_DE_INVAL, pos);
		const struct umtl_draw_indexed *r = &u.di;
		struct umtl_obj *ib = umtl_lookup(s, r->index_buffer, UMTL_OBJ_BUFFER);
		if (!ib)
			return fail(s, op, r->index_buffer, UMTL_E_HANDLE, UMTL_DE_NOENT, pos);
		uint64_t isz = r->index_type ? 4 : 2;
		if (r->primitive > UMTL_PRIM_TRIANGLE_STRIP || r->index_type > 1 || r->_pad || r->index_count > (1u << 28) ||
		    r->instance_count > (1u << 24) || (r->index_offset % isz) || r->index_offset > ib->length ||
		    r->index_count > (ib->length - r->index_offset) / isz ||
		    !fits(r->base_instance, r->instance_count, UINT32_MAX))
			return fail(s, op, r->index_buffer, UMTL_E_RANGE, UMTL_DE_INVAL, pos);
		s->st.draws++;
		if (!r->index_count || !r->instance_count)
			return 0;
		if (draw_dropped(s))
			return 0;
		struct umtl_draw_indexed_desc dd = { r->primitive, r->index_type, r->index_count, r->instance_count,
		                                     r->base_instance, r->base_vertex, ib, r->index_offset };
		int rc = s->eng->draw_indexed ? s->eng->draw_indexed(s->eng_ctx, &dd) : 0;
		return rc ? fail(s, op, 0, UMTL_E_ENGINE, -rc, pos) : 0;
	}
	default:
		if (op >= UMTL_OP_LIBRARY_CREATE && op <= UMTL_OP_COMPUTE_END)
			return fail(s, op, 0, UMTL_E_OP, UMTL_DE_NOTSUP, pos);   /* reserved, planned */
		return fail(s, op, 0, UMTL_E_OP, UMTL_DE_INVAL, pos);
	}
}
