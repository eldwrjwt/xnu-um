/*
 * UMTL: the UMMetal wire protocol spoken on UMGPU slots of class UMGPU_SLOT_CLASS_MTL (include/um/dev_gpu.h 1.1).
 * Shared by the guest bundle (producer, drivers/UMMetal/bundle) and the host decoder (host/backends/metal).
 * Design: drivers/UMMetal/DESIGN.md sections 2-5.
 *
 * Transport (unchanged from dev_gpu.h):
 *   - The slot's command ring carries records that start with struct umgpu_rec_hdr {op, flags, size}. size covers the
 *     header, is a multiple of 8 and is at most UMTL_MAX_RECORD. UMGPU_OP_PAD (0) keeps its ring meaning.
 *   - The slot's response ring carries UMTL_RESP_* records (host -> guest).
 *   - Completion: CB_COMMIT names a fence index; the host stores the value into umgpu_slot_status.timeline[index] when
 *     the GPU work finished, and raises the slot irq only while umgpu_slot_status.waiters != 0.
 *   - Doorbell: the guest rings (kUMGPUMethodDoorbell) only when cmd ring consumer_sleeping is set.
 *
 * Objects: the guest chooses every handle (no round trip on creation). handle = (generation << 20) | index,
 * 1 <= index < UMTL_MAX_OBJECTS. A handle is live from its create record until its DESTROY record. Memory is named
 * only as (memory object id, offset, length); memory object ids are those of K_MEMORY_IMPORT / AllocMemory for this
 * slot, never addresses. Every field is validated by the host (host/backends/metal/umtl_decode.c); any violation is
 * a fatal slot error (UMTL_RESP_ERROR + umgpu_slot_status.error), never a host crash.
 *
 * Enum values (pixel formats, texture types, storage, load/store actions, usage) are Metal's public API values so
 * the bundle passes them through unchanged.
 *
 * Status: M2 ops (resources, command buffers, render-pass load/clear/store, blits, stats) implemented on both sides
 * of the decoder. M3 (0.2): libraries, functions, render pipelines (translated on the host, answered by
 * UMTL_RESP_PSO), render-encoder state (pipeline, buffers, inline bytes, viewport, scissor, raster state) and
 * non-indexed draws. 0.3: function constants (FUNCTION_CREATE), samplers (SAMPLER_CREATE), texture and sampler
 * bindings (SET_TEXTURE, SET_SAMPLER) and indexed draws (DRAW_INDEXED). 0.4: depth and stencil attachments (the
 * longer RENDER_BEGIN; the 0.3 size is still accepted) and depth/stencil state (SET_DEPTH_STENCIL). 0.5: compute:
 * COMPUTE_PSO_CREATE (answered by UMTL_RESP_PSO like a render pipeline), compute passes (COMPUTE_BEGIN ..
 * COMPUTE_END, outside render passes) with SET_COMPUTE_PSO, SET_BUFFER / SET_BYTES / SET_TEXTURE / SET_SAMPLER at
 * stage UMTL_STAGE_COMPUTE, and DISPATCH. 0.6: linked functions (MTLLinkedFunctions): PSO_LINKS names the
 * functions a pipeline links, per stage and list, right before its RENDER_PSO_CREATE or COMPUTE_PSO_CREATE. The guest
 * has no reply to HELLO: a 0.6 bundle needs a 0.6 host (the bundle and xnu-um-metald are built from one tree).
 * 0.7: stitched libraries (newLibraryWithStitchedDescriptor:): STITCHED_LIBRARY_CREATE names functions of other
 * libraries and the graphs (MTLFunctionStitchingGraph and Metal's kernel-stitching SPI) the host builds a library of;
 * FUNCTION_CREATE then names a graph's function in it like any library's.
 *
 * Shaders: the guest names a library by its bytes (a metallib, as Metal loads it), a function by its name, and a
 * render pipeline by its Metal descriptor; the host translates on RENDER_PSO_CREATE (AIR -> SPIR-V) and answers
 * with UMTL_RESP_PSO (cookie). A pipeline the host cannot translate is not a slot error: the answer carries the
 * status, and draws through it are skipped and counted (struct umtl_stats.draws_skipped).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMTL_H
#define UMTL_H

#include <stdint.h>
#include "../../../include/um/dev_gpu.h"

#define UMTL_VERSION_MAJOR 0u
#define UMTL_VERSION_MINOR 9u        /* 0.8: UMTL_RESP_FORMATS after HELLO (older hosts send none). 0.9: then
                                        UMTL_RESP_TEXLIMITS; a texture the device cannot make is refused without a slot
                                        error (UMTL_RESP_NOTICE); two more struct umtl_stats counters */

#define UMTL_MAX_RECORD     65536u      /* bytes, header included */
#define UMTL_MAX_OBJECTS    65536u      /* per slot, index space of handles */
#define UMTL_HANDLE_INDEX(h) ((h) & 0xfffffu)
#define UMTL_MAX_COLOR      8u
#define UMTL_MAX_TEX_DIM    16384u
#define UMTL_MAX_TEX_DIM3D  2048u
#define UMTL_MAX_MIPS       15u
#define UMTL_MAX_LAYERS     2048u
#define UMTL_MAX_LIBRARY    (64u << 20) /* bytes of one library */
#define UMTL_MAX_NAME       255u        /* bytes of a function name */
#define UMTL_MAX_VBUF       31u         /* Metal buffer argument table entries per stage */
#define UMTL_MAX_INLINE     4096u       /* setVertexBytes/setFragmentBytes limit (Metal: 4 KiB) */
#define UMTL_MAX_TEXSLOT    31u         /* texture argument table entries per stage (Metal allows more: planned) */
#define UMTL_MAX_SAMPSLOT   16u         /* sampler argument table entries per stage (Metal: 16) */
#define UMTL_MAX_FCONST     256u        /* function constants of one function */
#define UMTL_MAX_FC_NAME    39u         /* bytes of a function constant's name */

enum umtl_op {
	UMTL_OP_PAD               = 0x0000,  /* = UMGPU_OP_PAD */
	UMTL_OP_NOP               = 0x0001,
	UMTL_OP_HELLO             = 0x0002,  /* struct umtl_hello; first record of a slot */
	UMTL_OP_STATS_QUERY       = 0x0003,  /* struct umtl_stats_query -> UMTL_RESP_STATS */

	UMTL_OP_DESTROY           = 0x0010,  /* struct umtl_destroy */
	UMTL_OP_BUFFER_CREATE     = 0x0011,  /* struct umtl_buffer_create */
	UMTL_OP_TEXTURE_CREATE    = 0x0012,  /* struct umtl_texture_create */
	UMTL_OP_SAMPLER_CREATE    = 0x0013,  /* struct umtl_sampler_create (0.3) */

	UMTL_OP_CB_BEGIN          = 0x0020,  /* struct umtl_cb_begin */
	UMTL_OP_CB_COMMIT         = 0x0021,  /* struct umtl_cb_commit */

	UMTL_OP_RENDER_BEGIN      = 0x0030,  /* struct umtl_render_begin */
	UMTL_OP_RENDER_END        = 0x0031,  /* struct umgpu_rec_hdr only */

	UMTL_OP_COPY_BUFFER       = 0x0040,  /* struct umtl_copy_buffer */
	UMTL_OP_COPY_TEX_TO_BUF   = 0x0041,  /* struct umtl_copy_tex_buf */
	UMTL_OP_COPY_BUF_TO_TEX   = 0x0042,  /* struct umtl_copy_tex_buf */
	UMTL_OP_FILL_BUFFER       = 0x0043,  /* struct umtl_fill_buffer */
	UMTL_OP_SYNC_RESOURCE     = 0x0044,  /* struct umtl_destroy layout: managed resource -> guest memory */

	/* M3 */
	UMTL_OP_LIBRARY_CREATE    = 0x0060,  /* struct umtl_library_create */
	UMTL_OP_FUNCTION_CREATE   = 0x0061,  /* struct umtl_function_create + name + constants */
	UMTL_OP_RENDER_PSO_CREATE = 0x0062,  /* struct umtl_render_pso_create -> UMTL_RESP_PSO */
	UMTL_OP_COMPUTE_PSO_CREATE= 0x0063,  /* struct umtl_compute_pso_create -> UMTL_RESP_PSO (0.5) */
	UMTL_OP_PSO_LINKS         = 0x0064,  /* struct umtl_pso_links + struct umtl_link[n] (0.6) */
	UMTL_OP_STITCHED_LIBRARY_CREATE = 0x0065, /* struct umtl_stitched_library + functions + graphs (0.7) */
	UMTL_OP_SET_RENDER_PSO    = 0x0070,  /* struct umtl_destroy layout (handle); inside a render pass */
	UMTL_OP_SET_BUFFER        = 0x0071,  /* struct umtl_set_buffer */
	UMTL_OP_SET_BYTES         = 0x0072,  /* struct umtl_set_bytes + bytes */
	UMTL_OP_SET_TEXTURE       = 0x0073,  /* struct umtl_set_texture (0.3) */
	UMTL_OP_SET_VIEWPORT      = 0x0074,  /* struct umtl_set_viewport */
	UMTL_OP_DRAW              = 0x0075,  /* struct umtl_draw */
	UMTL_OP_DRAW_INDEXED      = 0x0076,  /* struct umtl_draw_indexed (0.3) */
	UMTL_OP_SET_SCISSOR       = 0x0077,  /* struct umtl_set_scissor */
	UMTL_OP_SET_RASTER        = 0x0078,  /* struct umtl_set_raster */
	UMTL_OP_SET_SAMPLER       = 0x0079,  /* struct umtl_set_sampler (0.3) */
	UMTL_OP_SET_DEPTH_STENCIL = 0x007a,  /* struct umtl_set_depth_stencil (0.4); inside a render pass */
	UMTL_OP_COMPUTE_BEGIN     = 0x0080,  /* struct umgpu_rec_hdr only; not inside a render pass (0.5) */
	UMTL_OP_SET_COMPUTE_PSO   = 0x0081,  /* struct umtl_destroy layout (handle); inside a compute pass */
	UMTL_OP_DISPATCH          = 0x0082,  /* struct umtl_dispatch; inside a compute pass */
	UMTL_OP_COMPUTE_END       = 0x0083,  /* struct umgpu_rec_hdr only */
};

/* Metal public enum values used on the wire */
enum { UMTL_STORAGE_SHARED = 0, UMTL_STORAGE_MANAGED = 1, UMTL_STORAGE_PRIVATE = 2, UMTL_STORAGE_MEMORYLESS = 3 };
enum { UMTL_TEX_1D = 0, UMTL_TEX_1D_ARRAY = 1, UMTL_TEX_2D = 2, UMTL_TEX_2D_ARRAY = 3, UMTL_TEX_2D_MS = 4,
       UMTL_TEX_CUBE = 5, UMTL_TEX_CUBE_ARRAY = 6, UMTL_TEX_3D = 7, UMTL_TEX_2D_MS_ARRAY = 8 };
enum { UMTL_LOAD_DONTCARE = 0, UMTL_LOAD_LOAD = 1, UMTL_LOAD_CLEAR = 2 };
enum { UMTL_STORE_DONTCARE = 0, UMTL_STORE_STORE = 1 };
enum { UMTL_USAGE_SHADER_READ = 1, UMTL_USAGE_SHADER_WRITE = 2, UMTL_USAGE_RENDER_TARGET = 4,
       UMTL_USAGE_PIXEL_FORMAT_VIEW = 0x10 };

struct umtl_hello {
	struct umgpu_rec_hdr h;
	uint16_t version_major, version_minor;
	uint32_t flags;
};

struct umtl_stats_query { struct umgpu_rec_hdr h; uint32_t cookie; uint32_t _pad; };

struct umtl_destroy { struct umgpu_rec_hdr h; uint32_t handle; uint32_t _pad; };

struct umtl_buffer_create {
	struct umgpu_rec_hdr h;
	uint32_t handle;
	uint32_t mem;                  /* memory object; 0 = host-private (storage must be PRIVATE) */
	uint64_t offset;               /* in mem */
	uint64_t length;
	uint32_t storage;              /* UMTL_STORAGE_* */
	uint32_t _pad;
};

struct umtl_texture_create {
	struct umgpu_rec_hdr h;
	uint32_t handle;
	uint32_t mem;                  /* 0 = host-private (PRIVATE / MEMORYLESS) */
	uint64_t offset;               /* in mem: linear image, rows of bytes_per_row, images of bytes_per_image */
	uint32_t bytes_per_row, bytes_per_image;
	uint32_t type;                 /* UMTL_TEX_* */
	uint32_t pixel_format;         /* MTLPixelFormat */
	uint32_t width, height, depth;
	uint32_t mip_levels, array_length, sample_count;
	uint32_t usage;                /* MTLTextureUsage */
	uint32_t storage;              /* UMTL_STORAGE_* */
};

struct umtl_cb_begin { struct umgpu_rec_hdr h; uint32_t cb; uint32_t queue; };
struct umtl_cb_commit {
	struct umgpu_rec_hdr h;
	uint32_t cb;
	uint32_t fence_index;          /* < UMGPU_FENCE_COUNT */
	uint64_t value;                /* stored into timeline[fence_index] on completion; must increase per index */
};

struct umtl_color_att {
	uint32_t texture;              /* 0 = unused */
	uint16_t level, slice;         /* slice: array layer, cube face, or depth plane */
	uint8_t  load, store;          /* UMTL_LOAD_*, UMTL_STORE_* */
	uint16_t _pad;
	float    clear[4];             /* MTLClearColor (double on the API side; float on the wire) */
};
/* 0.4: a depth or stencil attachment (texture 0: none, every other field 0). Depth: a format with depth (kind 1 or 3),
   stencil: one with stencil (2 or 3); both may name the same combined texture (then the same level and slice). */
struct umtl_ds_att {
	uint32_t texture;
	uint16_t level, slice;
	uint8_t  load, store;          /* UMTL_LOAD_*, UMTL_STORE_* */
	uint16_t _pad;
	float    clear_depth;          /* depth: [0, 1]; stencil: 0 */
	uint32_t clear_stencil;        /* stencil: <= 255; depth: 0 */
	uint32_t _pad2;
};
struct umtl_render_begin {
	struct umgpu_rec_hdr h;
	uint32_t ncolor;               /* <= UMTL_MAX_COLOR; 0.4: may be 0 with a depth or stencil attachment */
	uint32_t _pad;
	struct umtl_color_att color[UMTL_MAX_COLOR];   /* only the first ncolor are read */
	struct umtl_ds_att depth, stencil;             /* 0.4 (a 0.3 record ends before them: none) */
};
#define UMTL_RENDER_BEGIN_03_SIZE 240u

/* 0.4: Metal's depth/stencil state (MTLDepthStencilState) and reference values for the following draws of the pass.
   Values are Metal's: MTLCompareFunction (0 never .. 7 always), MTLStencilOperation (0 keep .. 7 decrement wrap).
   Until the first one, a pass draws with Metal's defaults (compare always, no depth write, stencil keep/always). */
struct umtl_stencil_face {
	uint8_t compare, fail, depth_fail, pass;   /* stencilCompareFunction, stencilFailure-, depthFailure-, depthStencilPass- */
	uint8_t read_mask, write_mask;
	uint8_t enabled;                           /* 0: Metal's default descriptor (compare always, keep) */
	uint8_t _pad;
};
struct umtl_set_depth_stencil {
	struct umgpu_rec_hdr h;
	uint8_t  depth_compare;        /* MTLCompareFunction */
	uint8_t  depth_write;          /* 0 / 1 */
	uint8_t  _p[2];
	uint32_t ref_front, ref_back;  /* stencil reference values, <= 255 */
	uint32_t _pad;
	struct umtl_stencil_face front, back;
};

struct umtl_copy_buffer {
	struct umgpu_rec_hdr h;
	uint32_t src, dst;
	uint64_t src_offset, dst_offset, size;
};

struct umtl_copy_tex_buf {
	struct umgpu_rec_hdr h;
	uint32_t texture, buffer;
	uint32_t level, slice;
	uint32_t x, y, z, w, hgt, d;   /* region in texels */
	uint64_t buffer_offset;
	uint32_t bytes_per_row, bytes_per_image;
};

struct umtl_fill_buffer {
	struct umgpu_rec_hdr h;
	uint32_t buffer;
	uint8_t  value, _pad[3];
	uint64_t offset, size;
};

/* ---- M3: shaders and draws */
enum { UMTL_STAGE_VERTEX = 0, UMTL_STAGE_FRAGMENT = 1, UMTL_STAGE_COMPUTE = 2 };   /* COMPUTE: 0.5, compute passes */
/* MTLPrimitiveType */
enum { UMTL_PRIM_POINT = 0, UMTL_PRIM_LINE = 1, UMTL_PRIM_LINE_STRIP = 2, UMTL_PRIM_TRIANGLE = 3,
       UMTL_PRIM_TRIANGLE_STRIP = 4 };

/* The library's bytes are read (copied by the host) when the record executes; the guest may reuse the memory once
   umgpu_slot_status.cmd_done has passed the record. */
struct umtl_library_create {
	struct umgpu_rec_hdr h;
	uint32_t handle;
	uint32_t mem;                  /* memory object holding the metallib (never 0) */
	uint64_t offset, length;       /* 0 < length <= UMTL_MAX_LIBRARY */
};

struct umtl_function_create {
	struct umgpu_rec_hdr h;
	uint32_t handle;
	uint32_t library;
	uint32_t name_len;             /* 1..UMTL_MAX_NAME; the name follows, not NUL terminated, padded to 8 */
	uint16_t nconst;               /* <= UMTL_MAX_FCONST struct umtl_fconst follow the padded name (0.3) */
	uint16_t flags;                /* UMTL_FN_* (0.6; 0 before) */
	/* char name[name_len]; padding to 8; struct umtl_fconst fc[nconst];
	   with UMTL_FN_AS_NAME: uint32_t as_len (1..UMTL_MAX_NAME), uint32_t 0, char as[as_len], padding to 8 */
};
/* 0.6 FUNCTION_CREATE flags. SPECIALIZED: made by newFunctionWithName:constantValues: or newFunctionWithDescriptor:
   (a constant without a value is then undefined, not unresolved, when the function is linked). AS_NAME: the
   descriptor's specializedName, the name the function answers and links under (a linked function's visible
   references resolve against it). */
#define UMTL_FN_SPECIALIZED 0x1u
#define UMTL_FN_AS_NAME     0x2u

/* One value of the function's MTLFunctionConstantValues (newFunctionWithName:constantValues:error:). At most one
   entry per index and per name. */
#define UMTL_FC_NAMED 0xffffu
struct umtl_fconst {
	uint16_t index;                /* the constant's index, or UMTL_FC_NAMED: name it */
	uint8_t  type;                 /* MTLDataType of a scalar or vector: umtl_fc_size(type) != 0 */
	uint8_t  name_len;             /* UMTL_FC_NAMED: 1..UMTL_MAX_FC_NAME, [A-Za-z_][A-Za-z0-9_]*; else 0 */
	uint32_t _pad;
	uint8_t  value[32];            /* little-endian components; bytes past umtl_fc_size(type) are 0 */
	char     name[40];             /* NUL padded */
};

/* bytes of a function constant of MTLDataType t (scalars and vectors only), 0 if not representable */
static inline uint32_t
umtl_fc_size(uint32_t t)
{
	static const struct { uint8_t base, width; } k[] = {
		{ 3, 4 }, { 16, 2 }, { 29, 4 }, { 33, 4 }, { 37, 2 }, { 41, 2 }, { 45, 1 }, { 49, 1 }, { 53, 1 },
		{ 81, 8 }, { 85, 8 }, { 121, 2 },
	};   /* Float, Half, Int, UInt, Short, UShort, Char, UChar, Bool, Long, ULong, BFloat; each then 2, 3, 4 lanes */
	for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
		if (t >= k[i].base && t < k[i].base + 4u) {
			return (t - k[i].base + 1u) * k[i].width;
		}
	}
	return 0;
}

/* MTLSamplerDescriptor (Metal enum values) */
struct umtl_sampler_create {
	struct umgpu_rec_hdr h;
	uint32_t handle;
	uint8_t  min_filter, mag_filter;   /* MTLSamplerMinMagFilter: 0 nearest, 1 linear */
	uint8_t  mip_filter;           /* MTLSamplerMipFilter: 0 not mipmapped, 1 nearest, 2 linear */
	uint8_t  max_anisotropy;       /* 1..16 */
	uint8_t  s_address, t_address, r_address;   /* MTLSamplerAddressMode 0..5 */
	uint8_t  border_color;         /* MTLSamplerBorderColor 0..2 */
	uint8_t  compare;              /* MTLCompareFunction 0..7 (0 never = no comparison) */
	uint8_t  normalized;           /* normalizedCoordinates */
	uint8_t  lod_average, _pad;
	float    lod_min, lod_max;     /* 0 <= lod_min <= lod_max */
};

struct umtl_color_blend {          /* MTLRenderPipelineColorAttachmentDescriptor */
	uint32_t pixel_format;         /* MTLPixelFormat, 0 = Invalid (attachment unused) */
	uint8_t  write_mask;           /* MTLColorWriteMask (Metal bit order: alpha = 1 .. red = 8) */
	uint8_t  blend;                /* blendingEnabled */
	uint8_t  rgb_op, alpha_op;     /* MTLBlendOperation */
	uint8_t  src_rgb, dst_rgb, src_alpha, dst_alpha;   /* MTLBlendFactor */
};
struct umtl_vtx_layout { uint32_t index, stride, step_function, step_rate; };   /* MTLVertexBufferLayoutDescriptor */
struct umtl_vtx_attr   { uint32_t index, format, offset, buffer_index; };       /* MTLVertexAttributeDescriptor */

#define UMTL_PSO_ALPHA_TO_COVERAGE 1u
#define UMTL_PSO_ALPHA_TO_ONE      2u
#define UMTL_PSO_NO_RASTER         4u  /* rasterizationEnabled = NO (refused by the host today) */
#define UMTL_PSO_VERTEX_DESC       8u  /* the descriptor has a vertexDescriptor (layouts/attributes below) */
struct umtl_render_pso_create {
	struct umgpu_rec_hdr h;
	uint32_t handle;
	uint32_t cookie;               /* echoed in UMTL_RESP_PSO */
	uint32_t vertex_fn, fragment_fn;   /* function handles; fragment_fn 0 = none */
	uint32_t ncolor;               /* attachments described (<= UMTL_MAX_COLOR) */
	uint32_t depth_format, stencil_format;   /* MTLPixelFormat, 0 = none */
	uint32_t sample_count;         /* 1 (MSAA: planned) */
	uint32_t topology_class;       /* MTLPrimitiveTopologyClass (0 unspecified) */
	uint32_t flags;                /* UMTL_PSO_* */
	uint32_t nlayouts, nattrs;     /* <= UMTL_MAX_VBUF each; only with UMTL_PSO_VERTEX_DESC */
	struct umtl_color_blend color[UMTL_MAX_COLOR];
	struct umtl_vtx_layout layout[UMTL_MAX_VBUF];
	struct umtl_vtx_attr attr[UMTL_MAX_VBUF];
};

/* 0.5: a compute pipeline over a kernel function (MTLComputePipelineDescriptor / newComputePipelineStateWithFunction:).
   The threadgroup size is a dispatch argument in Metal; the host specializes the pipeline per size it sees. */
struct umtl_compute_pso_create {
	struct umgpu_rec_hdr h;
	uint32_t handle;
	uint32_t cookie;               /* echoed in UMTL_RESP_PSO */
	uint32_t function;             /* a kernel function handle */
	uint32_t max_threads;          /* maxTotalThreadsPerThreadgroup asked for (0 = the device limit) */
	uint32_t flags;                /* 0 (threadGroupSizeIsMultipleOfThreadExecutionWidth and others: ignored) */
	uint32_t _pad;
};

/* 0.6: the linked functions of the pipeline whose create record comes next (MTLLinkedFunctions of
   vertexLinkedFunctions / fragmentLinkedFunctions / a compute descriptor's linkedFunctions). The record directly
   precedes the RENDER_PSO_CREATE or COMPUTE_PSO_CREATE with handle == pso; anything else in between, a second
   PSO_LINKS, or a create of another handle is a slot error. Each entry names a live function handle (any library of
   the slot, its constants as made), a stage (UMTL_STAGE_*: VERTEX/FRAGMENT for render, COMPUTE for compute) and the
   list it is in. A function appears at most once per stage and list. BINARY (binaryFunctions) is answered as a
   pipeline refusal (planned), never a slot error. */
#define UMTL_MAX_LINKS 64u
enum { UMTL_LINK_FUNCTIONS = 0, UMTL_LINK_PRIVATE = 1, UMTL_LINK_BINARY = 2 };
struct umtl_link {
	uint32_t fn;                   /* function handle */
	uint8_t stage;                 /* UMTL_STAGE_* */
	uint8_t list;                  /* UMTL_LINK_* */
	uint16_t _pad;                 /* 0 */
};
struct umtl_pso_links {
	struct umgpu_rec_hdr h;        /* size = sizeof(struct umtl_pso_links) + n * sizeof(struct umtl_link) */
	uint32_t pso;                  /* the handle of the pipeline about to be created */
	uint32_t n;                    /* 1..UMTL_MAX_LINKS */
	/* struct umtl_link e[n]; */
};

/* 0.7: a stitched library (MTLStitchedLibraryDescriptor): handle (a library handle), nfn live function handles of
   other libraries of the slot (descriptor.functions, as made: constants, specialized name), then ngraph graphs
   (descriptor.functionGraphs), each struct umtl_stitch_graph:
     name (name_len bytes), struct umtl_stitch_node[nnode] (12 bytes each), struct umtl_stitch_arg[narg] (16 bytes
     each), uint16_t dep[ndep], each part padded to 8; size covers all of it.
   A node calls fn[node.fn] on its arguments arg[arg0 .. arg0 + nargs) (MTLFunctionStitchingFunctionNode) or is an
   early return (MTLFunctionStitchingEarlyReturnNode: its one argument, a node, is the condition: true returns);
   CALL_EARLY_RETURN (MTLFunctionStitchingFunctionNodeSPI.isEarlyReturn) returns when the call answers true. Its
   control dependencies are dep[dep0 .. dep0 + ndeps), node indices. Graph checks (the host's): node and dep indices
   below nnode, no cycle through arguments and dependencies, fn below nfn, output below nnode, and every node
   function's library a non-stitched one. The library's functions are the graphs' names (unique); a graph is a
   kernel (UMTL_STITCH_KERNEL: MTLFunctionStitchingAttributeKernel, or any THREAD_POSITION argument) or a visible
   function. What the host cannot build is a pipeline refusal, never a slot error. */
#define UMTL_MAX_STITCH_FNS    256u
#define UMTL_MAX_STITCH_GRAPHS 64u
#define UMTL_MAX_STITCH_NODES  256u    /* per graph; args and deps likewise at most 4 * nodes */
struct umtl_stitched_library {
	struct umgpu_rec_hdr h;        /* size: everything below, a multiple of 8 */
	uint32_t handle;
	uint16_t nfn, ngraph;          /* 1..UMTL_MAX_STITCH_FNS, 1..UMTL_MAX_STITCH_GRAPHS */
	/* uint32_t fn[nfn], padded to 8; then the graphs */
};
enum { UMTL_STITCH_KERNEL = 1u << 0, UMTL_STITCH_INLINE = 1u << 1 };   /* graph flags (attributes) */
struct umtl_stitch_graph {
	uint32_t size;                 /* bytes of this graph, header included, a multiple of 8 */
	uint16_t nnode, narg, ndep;    /* nnode >= 1 */
	uint16_t output;               /* the output node (outputNode), or UMTL_STITCH_NONE */
	uint16_t flags;                /* UMTL_STITCH_* */
	uint16_t name_len;             /* 1..UMTL_MAX_NAME */
};
#define UMTL_STITCH_NONE 0xffffu
enum { UMTL_SNODE_CALL = 1, UMTL_SNODE_EARLY_RETURN = 2, UMTL_SNODE_CALL_EARLY_RETURN = 3 };
struct umtl_stitch_node {
	uint16_t fn;                   /* CALL*: index into fn[]; EARLY_RETURN: UMTL_STITCH_NONE */
	uint8_t kind;                  /* UMTL_SNODE_* */
	uint8_t nargs;
	uint16_t arg0, ndeps, dep0;
	uint16_t _pad;                 /* 0 */
};
enum {
	UMTL_SARG_NODE = 1,            /* the value of node `node` */
	UMTL_SARG_INPUT,               /* MTLFunctionStitchingInputNode: argument `index` of the stitched function */
	UMTL_SARG_BUFFER,              /* MTLFunctionStitchingInputBuffer: [[buffer(index)]] */
	UMTL_SARG_BUFFER_ADDRESS,      /* MTLFunctionStitchingInputBufferAddress: [[buffer(index)]] + offset, loaded
	                                  as the parameter's type with UMTL_SARG_DEREF, else the address */
	UMTL_SARG_TEXTURE,             /* MTLFunctionStitchingInputTexture: [[texture(index)]] */
	UMTL_SARG_SAMPLER,             /* MTLFunctionStitchingInputSampler: [[sampler(index)]] */
	UMTL_SARG_IMAGEBLOCK,          /* MTLFunctionStitchingInputImageblock: index */
	UMTL_SARG_THREAD_POSITION_IN_GRID,         /* MTLFunctionStitchingBuiltinThreadPositionInGrid */
	UMTL_SARG_THREAD_POSITION_IN_THREADGROUP,  /* MTLFunctionStitchingBuiltinThreadPositionInThreadgroup */
};
#define UMTL_SARG_DEREF 1u
struct umtl_stitch_arg {
	uint8_t kind;                  /* UMTL_SARG_* */
	uint8_t flags;                 /* UMTL_SARG_DEREF (BUFFER_ADDRESS only) */
	uint16_t node;                 /* NODE: the node; else 0 */
	uint32_t index;                /* INPUT: argumentIndex; BUFFER..IMAGEBLOCK: bindIndex; else 0 */
	uint64_t offset;               /* BUFFER_ADDRESS: byteOffset; else 0 */
};

/* 0.5: dispatchThreadgroups:threadsPerThreadgroup: (grid 0,0,0) or dispatchThreads:threadsPerThreadgroup: (grid =
   threads per grid; groups = ceil(grid / tg), and threads past grid do not run). Every count >= 1 except grid;
   tg[0] * tg[1] * tg[2] <= the pipeline's maximum; threadgroup_mem: setThreadgroupMemoryLength total (bytes). */
struct umtl_dispatch {
	struct umgpu_rec_hdr h;
	uint32_t groups[3];
	uint32_t tg[3];
	uint32_t grid[3];
	uint32_t threadgroup_mem;
};

struct umtl_set_buffer {
	struct umgpu_rec_hdr h;
	uint32_t stage;                /* UMTL_STAGE_* */
	uint32_t index;                /* < UMTL_MAX_VBUF */
	uint32_t buffer;               /* 0 = unbind */
	uint32_t _pad;
	uint64_t offset;               /* <= buffer length */
};

struct umtl_set_texture {         /* also SET_SAMPLER: index < UMTL_MAX_SAMPSLOT, object a sampler */
	struct umgpu_rec_hdr h;
	uint32_t stage;                /* UMTL_STAGE_* */
	uint32_t index;                /* < UMTL_MAX_TEXSLOT */
	uint32_t object;               /* texture (sampler) handle, 0 = unbind */
	uint32_t _pad;
};
#define umtl_set_sampler umtl_set_texture

struct umtl_set_bytes {
	struct umgpu_rec_hdr h;
	uint32_t stage, index;
	uint32_t length;               /* 1..UMTL_MAX_INLINE; the bytes follow, padded to 8 */
	uint32_t _pad;
};

struct umtl_set_viewport { struct umgpu_rec_hdr h; float x, y, w, hgt, znear, zfar; };   /* MTLViewport */
struct umtl_set_scissor  { struct umgpu_rec_hdr h; uint32_t x, y, w, hgt; };             /* MTLScissorRect */
struct umtl_set_raster {
	struct umgpu_rec_hdr h;
	uint32_t cull;                 /* MTLCullMode: 0 none, 1 front, 2 back */
	uint32_t winding;              /* MTLWinding: 0 clockwise, 1 counter-clockwise */
	uint32_t fill;                 /* MTLTriangleFillMode: 0 fill (1 lines: planned) */
	uint32_t _pad;
};

struct umtl_draw {
	struct umgpu_rec_hdr h;
	uint32_t primitive;            /* UMTL_PRIM_* */
	uint32_t vertex_start, vertex_count;
	uint32_t instance_count, base_instance;
	uint32_t _pad;
};

struct umtl_draw_indexed {
	struct umgpu_rec_hdr h;
	uint32_t primitive;            /* UMTL_PRIM_* */
	uint32_t index_type;           /* MTLIndexType: 0 UInt16, 1 UInt32 */
	uint32_t index_buffer;         /* buffer handle */
	uint32_t index_count;
	uint64_t index_offset;         /* bytes, a multiple of the index size; the indices fit in the buffer */
	uint32_t instance_count;
	int32_t  base_vertex;
	uint32_t base_instance;
	uint32_t _pad;
};

/* ---- responses */
enum umtl_resp {
	UMTL_RESP_PAD   = 0x0000,
	UMTL_RESP_ERROR = 0x0001,      /* struct umtl_resp_error */
	UMTL_RESP_STATS = 0x0002,      /* struct umtl_resp_stats */
	UMTL_RESP_PSO   = 0x0003,      /* struct umtl_resp_pso */
	UMTL_RESP_FORMATS = 0x0004,    /* struct umtl_resp_formats (0.8) */
	UMTL_RESP_TEXLIMITS = 0x0005,  /* struct umtl_resp_texlimits (0.9) */
	UMTL_RESP_NOTICE = 0x0006,     /* struct umtl_resp_notice (0.9) */
};

/* 0.8: what the device can do with each pixel format the host knows, sent once, unasked, right after the host
   accepts HELLO (before it answers any later record). The guest refuses a texture locally (nil) where the host would
   refuse it with a fatal slot error: a format without UMTL_FMT_COPY at all, ShaderRead usage without UMTL_FMT_SAMPLE,
   RenderTarget usage without UMTL_FMT_RENDER (depth/stencil: the depth-stencil attachment feature). Blending on a
   format without UMTL_FMT_BLEND and ShaderWrite without UMTL_FMT_STORAGE are not refused: the host switches blending
   off (logged) and leaves the image without storage use. Guests older than 0.8 skip the record (unknown op). A host
   older than 0.8 sends none: the guest then keeps its built-in table minus the formats Vulkan does not require to be
   sampleable (R8Unorm_sRGB, RG8Unorm_sRGB). */
enum { UMTL_FMT_COPY = 1, UMTL_FMT_SAMPLE = 2, UMTL_FMT_RENDER = 4, UMTL_FMT_BLEND = 8, UMTL_FMT_STORAGE = 16 };
#define UMTL_MAX_FMTS 128u
struct umtl_fmt_caps { uint16_t mtl; uint8_t caps; uint8_t _pad; };
struct umtl_resp_formats {
	struct umgpu_rec_hdr h;        /* size: 16 + 4 * count, padded to 8 */
	uint32_t count;                /* 1..UMTL_MAX_FMTS entries follow, sorted by mtl, no repeats */
	uint32_t _pad;
	/* struct umtl_fmt_caps f[count]; */
};

/* 0.9: the largest texture of each format the device makes, sent once, unasked, right after UMTL_RESP_FORMATS, for
   the same formats in the same order. Advisory: the guest refuses beyond it (nil) and answers
   supportsTextureSampleCount from the 2D sample mask; a texture the host still cannot make is refused without a slot
   error (UMTL_RESP_NOTICE). Per format and shape (UMTL_TL_*): what vkGetPhysicalDeviceImageFormatProperties says for
   optimal tiling, use TRANSFER_SRC|DST, plus SAMPLED with UMTL_FMT_SAMPLE and the format's attachment use with
   UMTL_FMT_RENDER, no storage, flags 0 (cube: CUBE_COMPATIBLE), capped at the wire limits (UMTL_MAX_TEX_DIM,
   UMTL_MAX_TEX_DIM3D, UMTL_MAX_MIPS, UMTL_MAX_LAYERS). layers: array layers (cube: cubes, not faces). samples: bit n
   set = 2^n samples (1 = single sampled only). All zero: the device makes no texture of that shape. Array and
   multisample types use the entry of their base shape (1D, 2D, cube). Sizes: 16 + 44 * count, padded to 8. */
enum { UMTL_TL_1D = 0, UMTL_TL_2D = 1, UMTL_TL_CUBE = 2, UMTL_TL_3D = 3, UMTL_TL_N = 4 };
struct umtl_tex_limit { uint16_t width, height, depth, layers; uint8_t mips, samples; };   /* 10 bytes */
struct umtl_texlimits_fmt { uint16_t mtl; struct umtl_tex_limit t[UMTL_TL_N]; uint16_t _pad; };   /* 44 bytes */
struct umtl_resp_texlimits {
	struct umgpu_rec_hdr h;
	uint32_t count;                /* = the RESP_FORMATS count; entries in its order */
	uint32_t _pad;
	/* struct umtl_texlimits_fmt f[count]; */
};

/* 0.9: a record the host did not carry out, without a slot error. Sent unasked, best effort (only while the response
   ring is at most half full); older guests skip it. TEXTURE_CREATE refused (reason UMTL_REFUSE_*): the handle exists,
   as a texture without contents; every later use of it is dropped and counted (struct umtl_stats.ops_dropped), never
   a slot error: copies to or from it, binding it (the slot stays unbound), a render pass with it as an attachment
   (the whole pass, its draws included, up to RENDER_END), a draw or dispatch while it is bound. DESTROY frees it. */
enum { UMTL_REFUSE_FORMAT = 1,     /* no texture of this format (no UMTL_FMT_COPY) */
       UMTL_REFUSE_USAGE = 2,      /* ShaderRead without UMTL_FMT_SAMPLE, RenderTarget without UMTL_FMT_RENDER */
       UMTL_REFUSE_SHAPE = 3,      /* type, extent, mips or layers beyond what the device makes */
       UMTL_REFUSE_SAMPLES = 4,    /* sample count the device does not make */
       UMTL_REFUSE_LAYOUT = 5,     /* shared/managed: offset or rows not usable for the device's copies */
       UMTL_REFUSE_MEMORY = 6 };   /* h22: the host's device-memory budget (mtld_config.mem_budget) is spent */
struct umtl_resp_notice {
	struct umgpu_rec_hdr h;
	uint32_t op, handle;           /* the record (UMTL_OP_TEXTURE_CREATE) and its handle */
	uint32_t reason, _pad;         /* UMTL_REFUSE_* */
	uint64_t cmd_pos;              /* ring byte position of the record */
};

/* status 0: the pipeline is ready. Otherwise -Darwin errno (ENOTSUP: the translator refused; EINVAL: the functions
   do not exist or do not match) and msg says why (NUL terminated). The handle stays valid either way. */
struct umtl_resp_pso {
	struct umgpu_rec_hdr h;
	uint32_t cookie, handle;
	int32_t  status;
	uint32_t cached;               /* 0 translated now, 1 the host had it in memory, 2 the host's per-VM disk cache
	                                  had the translation (the VkPipeline was built now) */
	uint64_t translate_ns;         /* host time spent translating and building */
	char     msg[224];
};

struct umtl_resp_error {
	struct umgpu_rec_hdr h;
	int32_t  err;                  /* -Darwin errno */
	uint32_t op, handle, detail;   /* detail: which check failed (UMTL_E_*) */
	uint64_t cmd_pos;              /* ring byte position of the failing record */
};

/* Host-side counters of one slot (what the user asked to see: per-frame doorbells, waits, copies). */
struct umtl_stats {
	uint64_t doorbells;            /* doorbell callbacks that found work */
	uint64_t wakeups_idle;         /* doorbell callbacks that found the ring empty */
	uint64_t records, record_bytes;
	uint64_t commits;              /* command buffers committed */
	uint64_t completions;          /* timeline values stored */
	uint64_t host_copy_bytes;      /* CPU memcpy by the host between guest memory and host memory */
	uint64_t gpu_copy_bytes;       /* transfer-queue copies the host added (shadow sync of linear guest textures) */
	uint64_t gpu_busy_ns;          /* sum of submit -> completion */
	uint64_t gpu_wait_ns;          /* host time blocked waiting for the GPU (0 when completion is asynchronous) */
	uint64_t irqs;                 /* slot irqs raised */
	uint64_t draws;                /* draws recorded */
	uint64_t draws_skipped;        /* draws through a pipeline that failed to build, or out of a buffer's bounds */
	uint64_t inline_bytes;         /* setVertexBytes/setFragmentBytes copied into host staging (Metal copies too) */
	uint64_t xlat_ns;              /* host time translating shaders (cache misses) */
	uint64_t xlat_count;           /* translations run (cache misses) */
	uint64_t pass_breaks;          /* render passes ended and resumed to upload a sampled texture's guest contents */
	/* 0.9: only to a guest whose HELLO said minor >= 9 (an older one gets the record without them, its old size) */
	uint64_t textures_refused;     /* TEXTURE_CREATEs refused without a slot error (UMTL_RESP_NOTICE) */
	uint64_t ops_dropped;          /* records naming a refused texture, dropped: copies, binds, passes, draws */
};
#define UMTL_STATS_08_SIZE (sizeof(struct umgpu_rec_hdr) + 8 + 17 * 8)   /* struct umtl_resp_stats before 0.9 */
struct umtl_resp_stats { struct umgpu_rec_hdr h; uint32_t cookie; uint32_t _pad; struct umtl_stats s; };

/* detail codes of UMTL_RESP_ERROR */
enum {
	UMTL_E_SIZE = 1, UMTL_E_OP, UMTL_E_STATE, UMTL_E_HANDLE, UMTL_E_TYPE, UMTL_E_EXISTS, UMTL_E_ENUM, UMTL_E_DIMS,
	UMTL_E_MEM, UMTL_E_RANGE, UMTL_E_FENCE, UMTL_E_LIMIT, UMTL_E_ENGINE, UMTL_E_VERSION,
};

#endif
