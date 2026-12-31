/*
 * The binding plan of one translated render pipeline: what the translator's pipeline description (--emit-meta JSON)
 * says the runtime must bind, push and set, reduced to the subset the vkdirect engine implements. Anything outside
 * that subset is refused with a reason (the guest gets the pipeline's error, never a wrong draw).
 *
 * Implemented (M3): buffer slots read through device addresses (PushField SlotGuestBase, biased by 2^31 as the
 * translator's identity domains define it), SlotBounds, ZeroAddress; fixed-function vertex input with static
 * strides; empty descriptor sets; push constants; the dynamic states listed in plan_dyn_ok().
 * Implemented (0.3): sampled texture and sampler slots through set 1's identity arrays (docs/RESOURCE-ID.md: the
 * slot's gpuResourceID pushed as its SlotGuestBase), the tail word.
 * Implemented (0.3, CA): texel reads of sampled slots (the image; `rows` lowering not requested), parameter blocks
 * (PushField::ArgumentTableAddress + fields placed in the block), constexpr samplers' indices (ConstexprSampler).
 * Implemented (0.5): compute pipelines ("kind": "compute", one "comp" stage, slots of stage Kernel): the threadgroup
 * size specialization keys (LocalSize, WorkgroupSize, FlatLocalSize, DeepThreadgroup) and MultiRegion, the
 * DispatchRegion push field (32 bytes), written storage textures of stage Kernel (set 1 binding 1, the image),
 * TextureIntegerChannels, the dispatch facts (ThreadsPerThreadgroup, LocalSizeLimits, LocalSizeConstraint,
 * DispatchGrid, IndirectGroupCount).
 * Refused for now: written/storage textures of render stages, argument buffers, tessellation, pulled vertex
 * attributes, threadgroup memory arguments, bicubic and min/max-reduction constexpr samplers, texel rows,
 * resources reached through anything but the bound slots (reads/writes_unbound_resources, reaches_unbound_handles),
 * indirect command buffers, imageblocks, emulated simdgroups, every other runtime fact.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMTL_PLAN_H
#define UMTL_PLAN_H

#include <stdint.h>

#define UP_MAX_FIELDS 64
#define UP_MAX_SLOTS  62               /* 31 buffer slots per stage */
#define UP_MAX_DYN    32

enum { UPF_SLOT_BASE = 1, UPF_SLOT_BOUNDS, UPF_ZERO_ADDRESS, UPF_TEX_ID, UPF_SMP_ID, UPF_ATAB_ADDR, UPF_CSAMPLER,
       UPF_DISPATCH_REGION, UPF_TEX_INTCH };
#define UP_STAGE_KERNEL 2              /* slot and push stage of a compute pipeline (UMTL_STAGE_COMPUTE) */
/* the specialization keys of a compute stage (the translator's threadgroup_constants and MultiRegion) */
enum { UPS_LOCAL_X, UPS_LOCAL_Y, UPS_LOCAL_Z, UPS_WG_X, UPS_WG_Y, UPS_WG_Z, UPS_FLAT, UPS_DEEP, UPS_MULTI_REGION,
       UPS_NKEYS };
#define UP_MAX_SPEC 16
#define UP_MAX_ATAB 4096u             /* bytes of one stage's parameter block (argument table) */
#define UP_MAX_TEX 32                  /* texture + sampler slots of one pipeline */

struct uplan_field {
	uint8_t kind;                  /* UPF_* */
	uint8_t push_stage;            /* 0 vertex, 1 fragment, 2 kernel: whose push range holds it */
	uint8_t slot_stage;            /* the Metal slot's stage (SLOT_*) */
	uint8_t in_table;              /* 1: in push_stage's parameter block (argument table), else in the push block */
	uint32_t slot_index;
	uint32_t offset, size;         /* in the push-constant block, or in the parameter block */
	uint64_t cs_words[2];          /* UPF_CSAMPLER: the constexpr sampler's canonical AIR state words */
};

struct uplan_slot {                /* a statically used buffer slot */
	uint8_t stage, write, bounded, _pad;
	uint32_t index;
	uint32_t win_start, win_len;   /* Bounded window: the shader may touch [bind + start, bind + start + len) */
	uint32_t align;                /* AddressAlignment dependency (0: none) */
};

struct uplan_rslot {               /* a statically used texture or sampler slot */
	uint8_t stage, sampler;        /* sampler: 1 for a sampler slot */
	uint8_t tex_type;              /* textures: the MTLTextureType the shader declares (UMTL_TEX_*) */
	uint8_t integer;               /* textures: sampled_type Int/UInt (integer format expected) */
	uint8_t read, write, storage;  /* textures: access.sample or access.read; access.write; the storage image */
	uint8_t _pad;
	uint32_t index;
};

struct uplan {
	uint32_t nsets;                /* descriptor sets the layout declares: empty ones, and set 1 if bindless */
	int bindless;                  /* set 1 is the identity layout of docs/RESOURCE-ID.md "The arrays" */
	uint32_t nres;
	struct uplan_rslot res[UP_MAX_TEX];
	uint32_t npush;
	struct { uint32_t stages, offset, size; } push[4];   /* VkPushConstantRange */
	uint32_t push_bytes;           /* end of the highest range */
	uint32_t atab[3];              /* parameter block bytes per stage (0: none) */
	uint32_t nfields;
	struct uplan_field f[UP_MAX_FIELDS];
	uint32_t nslots;
	struct uplan_slot slot[UP_MAX_SLOTS];
	uint32_t nbind;
	struct { uint32_t binding, buffer_index, input_rate, divisor, stride; } bind[31];
	uint32_t nattr;
	struct { uint32_t location, binding, format, offset; } attr[31];
	uint32_t topology;             /* VkPrimitiveTopology */
	uint32_t ncolor;
	struct { uint32_t format, write_mask; } color[8];   /* VkFormat, VkColorComponentFlags */
	uint32_t ndyn;
	uint32_t dyn[UP_MAX_DYN];      /* VkDynamicState */
	uint32_t samples;
	uint32_t depth_format, stencil_format;   /* VkFormat the translator chose (0: no such attachment) */
	int writes_depth;              /* the fragment stage writes depth (needs a depth attachment) */
	int has_frag;
	char entry[3][32];             /* vertex, fragment, kernel entry points */
	/* 0.5: compute pipelines */
	int compute;                   /* "kind": "compute": entry[2], no vertex input or graphics state */
	uint32_t nspec;
	struct { uint32_t id, key; } spec[UP_MAX_SPEC];   /* key UPS_* */
	uint32_t local_multiple;       /* LocalSizeConstraint: every local size's thread count a multiple (0: none) */
	uint32_t max_threads;          /* metal_info.max_total_threads_per_threadgroup (1..1024) */
	uint32_t exec_width;           /* metal_info.thread_execution_width */
	uint32_t static_tg_mem;        /* metal_info.static_threadgroup_memory_length (bytes) */
	int writes_memory;             /* interface.writes_memory */
};

/* 0, or -45 with *why (static text or written into why_buf) */
int uplan_parse(const char *json, uint32_t len, struct uplan *p, char *why_buf, unsigned why_cap);

#endif
