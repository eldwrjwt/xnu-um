/*
 * UMTL decoder and validator (host side of drivers/UMMetal/wire/umtl.h).
 * Pure C11, no Vulkan, no I/O: it checks every record against the slot's object table, state machine, limits and
 * the memory-object resolver, and only then calls the engine with resolved, typed arguments. The engine (Vulkan
 * direct, metal2vulkan, Indium) never sees raw wire data. Fuzzed (tests/fuzz_umtl.c) with a null engine.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMTL_DECODE_H
#define UMTL_DECODE_H

#include <stddef.h>
#include <stdint.h>
#include "../../../drivers/UMMetal/wire/umtl.h"

enum umtl_obj_type { UMTL_OBJ_NONE = 0, UMTL_OBJ_BUFFER, UMTL_OBJ_TEXTURE, UMTL_OBJ_LIBRARY, UMTL_OBJ_FUNCTION,
                     UMTL_OBJ_RENDER_PSO, UMTL_OBJ_SAMPLER, UMTL_OBJ_COMPUTE_PSO };

struct umtl_pixfmt { uint32_t mtl; uint16_t bytes; uint8_t kind; uint8_t renderable; };  /* kind: 0 color 1 depth 2 stencil 3 ds */
const struct umtl_pixfmt *umtl_pixfmt(uint32_t mtl);

struct umtl_obj {
	uint32_t handle;               /* full handle (generation checked) */
	uint8_t  type;                 /* enum umtl_obj_type */
	uint8_t  storage;
	uint8_t  refused;              /* 0.9: a texture the engine refused (UMTL_RESP_NOTICE): no engine object, eng NULL */
	uint8_t  refuse_why;           /* UMTL_REFUSE_*, set by the engine with its -UMTL_DE_NOTSUP */
	uint32_t mem;                  /* 0 = host-private */
	uint64_t offset, length;       /* guest-memory range (length 0 for private) */
	void    *host;                 /* resolved guest memory (NULL for private), valid until DESTROY */
	/* textures */
	uint32_t tex_type, width, height, depth, mips, layers, samples, usage, bytes_per_row;
	uint64_t bytes_per_image;
	const struct umtl_pixfmt *fmt;
	/* functions: name (NUL terminated, validated) and library */
	char *name;
	struct umtl_obj *lib;          /* holds a reference (lib->refs) */
	struct umtl_fconst *fc;        /* functions: validated constants (names NUL terminated), sorted as received */
	uint32_t nfc;
	uint32_t fn_flags;             /* functions: UMTL_FN_* (0.6) */
	char *as_name;                 /* functions: the specializedName with UMTL_FN_AS_NAME (NUL terminated), else NULL */
	struct umtl_sampler_create smp;   /* samplers: the validated descriptor */
	uint32_t max_threads;          /* compute pipelines: maxTotalThreadsPerThreadgroup asked for (0: the device's) */
	uint32_t refs;                 /* libraries: functions naming it; functions (0.7): stitched libraries naming
	                                  them; freed when DESTROYed and unreferenced */
	int dead;                      /* DESTROYed, still referenced */
	struct umtl_stitched *st;      /* 0.7: a library made by STITCHED_LIBRARY_CREATE (its graphs), else NULL */
	void *eng;                     /* engine object */
};

/* 0.7: STITCHED_LIBRARY_CREATE, validated (umtl.h's checks): each graph's nodes, arguments and dependencies as
   received, every index in range, no cycle; the library's functions are the graphs' names (unique). */
struct umtl_sgraph {
	char *name;                    /* NUL terminated, validated like a function name */
	uint32_t nnode, narg, ndep;
	uint32_t output;               /* < nnode, or UMTL_STITCH_NONE */
	uint32_t flags;                /* UMTL_STITCH_*; KERNEL also set when an argument is a thread position */
	const struct umtl_stitch_node *node;   /* [nnode]: fn < nfn (CALL*), arg0 + nargs <= narg, dep0 + ndeps <= ndep */
	const struct umtl_stitch_arg *arg;     /* [narg] */
	const uint16_t *dep;                   /* [ndep], each < nnode */
};
struct umtl_stitched {
	uint32_t nfn, ngraph;
	struct umtl_obj **fn;          /* [nfn] functions of libraries that are not stitched; each holds a reference */
	struct umtl_sgraph *g;         /* [ngraph] */
};

/* 0.6: PSO_LINKS, validated: live functions, stages and lists in range, no function twice in one stage and list
   (the stages match the pipeline kind: checked when its create record comes) */
struct umtl_link_desc { struct umtl_obj *fn; uint32_t stage, list; };
struct umtl_links { uint32_t pso, n; struct umtl_link_desc e[UMTL_MAX_LINKS]; };

/* RENDER_PSO_CREATE, validated: functions resolved, enums in range, vertex descriptor sorted by index */
struct umtl_pso_desc {
	struct umtl_obj *vfn, *ffn;    /* ffn may be NULL */
	const struct umtl_links *links;   /* 0.6: NULL without a PSO_LINKS; stages VERTEX / FRAGMENT */
	uint32_t ncolor, depth_format, stencil_format, sample_count, topology_class, flags;
	struct umtl_color_blend color[UMTL_MAX_COLOR];
	uint32_t nlayouts, nattrs;
	struct umtl_vtx_layout layout[UMTL_MAX_VBUF];
	struct umtl_vtx_attr attr[UMTL_MAX_VBUF];
};

/* 0.5: COMPUTE_PSO_CREATE, validated: the function resolved */
struct umtl_compute_desc {
	struct umtl_obj *fn;
	uint32_t max_threads;          /* 0: the device limit; else <= 1024 */
	const struct umtl_links *links;   /* 0.6: NULL without a PSO_LINKS; stage COMPUTE */
};

/* 0.5: DISPATCH, validated: groups and tg >= 1 on every axis, tg[0] * tg[1] * tg[2] <= 1024 (and <= the pipeline's
   max_threads when it asked for one), at most UMTL_MAX_DISPATCH_GROUPS threadgroups in all; grid all 0
   (dispatchThreadgroups) or all >= 1 with groups == ceil(grid / tg) per axis (dispatchThreads) */
#define UMTL_MAX_DISPATCH_GROUPS (1ull << 30)
#define UMTL_MAX_TG_THREADS      1024u
#define UMTL_MAX_TG_MEM          32768u
struct umtl_dispatch_desc { uint32_t groups[3], tg[3], grid[3], threadgroup_mem; };

struct umtl_draw_desc { uint32_t primitive, vertex_start, vertex_count, instance_count, base_instance; };
struct umtl_draw_indexed_desc {
	uint32_t primitive, index_type, index_count, instance_count, base_instance;
	int32_t base_vertex;
	struct umtl_obj *ibuf;         /* the indices lie inside it */
	uint64_t index_offset;
};

struct umtl_render_desc {
	uint32_t ncolor, width, height;
	struct { struct umtl_obj *tex; uint32_t level, slice, load, store; float clear[4]; } color[UMTL_MAX_COLOR];
	/* 0.4 (tex NULL: none). depth.tex == stencil.tex: one combined attachment (same level and slice) */
	struct { struct umtl_obj *tex; uint32_t level, slice, load, store; float clear_depth; uint32_t clear_stencil; }
		depth, stencil;
};

/* Engine interface: called only with validated arguments. Return 0 or -Darwin errno (fails the slot). */
struct umtl_engine_ops {
	int  (*buffer_create)(void *e, struct umtl_obj *o);
	int  (*texture_create)(void *e, struct umtl_obj *o);
	void (*destroy)(void *e, struct umtl_obj *o);
	int  (*cb_begin)(void *e, uint32_t cb);
	int  (*cb_commit)(void *e, uint32_t cb, uint32_t fence_index, uint64_t value);
	int  (*render_begin)(void *e, const struct umtl_render_desc *d);
	int  (*render_end)(void *e);
	int  (*copy_buffer)(void *e, struct umtl_obj *src, uint64_t so, struct umtl_obj *dst, uint64_t dof, uint64_t n);
	int  (*copy_tex_buf)(void *e, int to_buffer, struct umtl_obj *tex, uint32_t level, uint32_t slice,
	                     const uint32_t org[3], const uint32_t ext[3], struct umtl_obj *buf, uint64_t off,
	                     uint32_t bpr, uint32_t bpi);
	int  (*fill_buffer)(void *e, struct umtl_obj *buf, uint64_t off, uint64_t n, uint8_t v);
	int  (*sync_resource)(void *e, struct umtl_obj *o);
	/* M3. library_create: bytes point into guest memory, which the guest may change at any time: copy them once and
	   use only the copy (counted as host_copy_bytes by the engine). render_pso_create fills
	   *resp (status, msg, cached, translate_ns); its return value is a slot error only for engine failures. */
	int  (*library_create)(void *e, struct umtl_obj *o, const void *bytes, uint64_t len);
	int  (*function_create)(void *e, struct umtl_obj *o);
	int  (*render_pso_create)(void *e, struct umtl_obj *o, const struct umtl_pso_desc *d, struct umtl_resp_pso *resp);
	int  (*set_render_pso)(void *e, struct umtl_obj *pso);
	int  (*set_buffer)(void *e, uint32_t stage, uint32_t index, struct umtl_obj *buf, uint64_t off);  /* buf NULL: unbind */
	int  (*set_bytes)(void *e, uint32_t stage, uint32_t index, const void *p, uint32_t n);
	int  (*set_viewport)(void *e, const float v[6]);
	int  (*set_scissor)(void *e, const uint32_t r[4]);
	int  (*set_raster)(void *e, uint32_t cull, uint32_t winding, uint32_t fill);
	int  (*draw)(void *e, const struct umtl_draw_desc *d);
	/* 0.3 */
	int  (*sampler_create)(void *e, struct umtl_obj *o);                                  /* o->smp */
	int  (*set_texture)(void *e, uint32_t stage, uint32_t index, struct umtl_obj *tex);   /* tex NULL: unbind */
	int  (*set_sampler)(void *e, uint32_t stage, uint32_t index, struct umtl_obj *smp);   /* smp NULL: unbind */
	int  (*draw_indexed)(void *e, const struct umtl_draw_indexed_desc *d);
	/* 0.4 */
	int  (*set_depth_stencil)(void *e, const struct umtl_set_depth_stencil *r);         /* validated record */
	/* 0.5: compute. compute_pso_create answers like render_pso_create (*resp, UMTL_PSO_DEFERRED allowed). The binding
	   ops above take stage UMTL_STAGE_COMPUTE between compute_begin and compute_end only (vertex/fragment stages
	   only inside render passes). */
	int  (*compute_pso_create)(void *e, struct umtl_obj *o, const struct umtl_compute_desc *d,
	                           struct umtl_resp_pso *resp);
	int  (*compute_begin)(void *e);
	int  (*compute_end)(void *e);
	int  (*set_compute_pso)(void *e, struct umtl_obj *pso);
	int  (*dispatch)(void *e, const struct umtl_dispatch_desc *d);
	/* 0.7: a stitched library (o->st validated); like library_create, no bytes. A graph the engine cannot build is
	   its pipelines' refusal, not an error here. */
	int  (*stitched_library_create)(void *e, struct umtl_obj *o);
};

/* Memory-object resolver (runtime-validated table, P-MTL2 review): host pointer for [off, off+len) of memory object
   mem of this slot, or NULL if mem is unknown, released, or the range does not fit (overflow-safe). write: the GPU
   will write it (NULL if the object is read-only). */
struct umtl_mem_ops {
	void *(*resolve)(void *ctx, uint32_t mem, uint64_t off, uint64_t len, int write);
	void *ctx;
};

struct umtl_limits {
	uint32_t max_objects;          /* <= UMTL_MAX_OBJECTS */
	uint64_t max_private_bytes;    /* device-memory budget of the slot (RLIMIT_DATA does not cover it) */
};

struct umtl_slot {
	struct umtl_limits lim;
	struct umtl_mem_ops mem;
	const struct umtl_engine_ops *eng;
	void *eng_ctx;
	struct umtl_obj **obj;         /* [lim.max_objects], NULL = free */
	uint32_t nobj;
	uint64_t private_bytes;
	int hello, in_cb, in_render, in_compute;
	uint32_t cur_cb;
	struct umtl_obj *cur_pso;      /* render pass state: the bound pipeline (cleared at RENDER_BEGIN and on DESTROY) */
	struct umtl_obj *cur_cpso;     /* compute pass state: the bound compute pipeline (cleared at COMPUTE_BEGIN) */
	uint32_t vp_w, vp_h;           /* render area of the open pass */
	struct umtl_resp_pso pso_resp; /* filled when umtl_exec returns UMTL_EXEC_RESP_PSO */
	struct umtl_links links;       /* 0.6: a PSO_LINKS waiting for its create record (links.n 0: none) */
	uint64_t *fence_last;          /* [UMGPU_FENCE_COUNT] last committed value per fence index */
	int32_t  error;                /* sticky first error (-Darwin errno), 0 = healthy */
	struct umtl_resp_error err;    /* filled with the first error */
	struct umtl_stats st;
	/* 0.9 */
	uint32_t minor;                /* the guest's HELLO version_minor */
	int pass_skip;                 /* the open render pass names a refused texture: nothing of it reaches the engine */
	uint32_t rbound[3];            /* per UMTL_STAGE_*: texture slots bound to a refused texture (bit = index) */
	struct umtl_resp_notice notice;   /* filled when umtl_exec returns UMTL_EXEC_RESP_NOTICE */
};

int  umtl_slot_init(struct umtl_slot *s, const struct umtl_limits *lim, const struct umtl_mem_ops *mem,
                    const struct umtl_engine_ops *eng, void *eng_ctx);
void umtl_slot_fini(struct umtl_slot *s);   /* destroys every live object through the engine */
/* One record, already copied out of guest memory (rec is private). pos = its ring byte position.
   Returns 0, UMTL_EXEC_RESP_STATS / UMTL_EXEC_RESP_PSO (the caller answers on the response ring: STATS with the
   record's cookie, PSO with s->pso_resp), or -Darwin errno; after an error the slot refuses everything (s->error). */
/* render_pso_create may set resp->status to UMTL_PSO_DEFERRED: the object exists, the engine answers later through
   its own path (asynchronous translation); umtl_exec then returns 0 and the caller sends nothing now */
#define UMTL_PSO_DEFERRED    1
#define UMTL_EXEC_RESP_STATS 1
#define UMTL_EXEC_RESP_PSO   2
/* 0.9: a TEXTURE_CREATE the engine refused with -UMTL_DE_NOTSUP (setting o->refuse_why): not a slot error; the
   caller sends s->notice. The handle is a refused texture: every later use is dropped (st.ops_dropped) */
#define UMTL_EXEC_RESP_NOTICE 3
int  umtl_exec(struct umtl_slot *s, const void *rec, uint32_t len, uint64_t pos);
struct umtl_obj *umtl_lookup(struct umtl_slot *s, uint32_t handle, int type);

#define UMTL_DE_NOENT   2
#define UMTL_DE_NOMEM  12
#define UMTL_DE_EXIST  17
#define UMTL_DE_INVAL  22
#define UMTL_DE_RANGE  34
#define UMTL_DE_NOTSUP 45

#endif
