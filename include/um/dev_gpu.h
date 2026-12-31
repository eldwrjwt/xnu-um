/*
 * xnu-um "gpu0" device protocol: a versioned, Vulkan-level command stream carried in shared
 * guest RAM, executed by the host on any Vulkan 1.3 driver (lavapipe, RADV, ANV, Turnip, ...).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Status: protocol v1.0 — implemented by host/backends/gpu (host-verified on lavapipe, see
 * host/backends/gpu/STATUS.md) and by the drivers/UMGPU kernel skeleton (compile-checked).
 *
 * Model (see research/metal-on-vulkan.md for why):
 *   guest Metal driver bundle (MTLDevice impl, user space)
 *        | translates Metal objects/encoders to the ops below, shaders AIR -> SPIR-V
 *        v
 *   per-process "slot": user command ring + response ring + fence page   (mapped into that task
 *        |                                                                  by the UMGPU user client)
 *   kernel ring (UMGPU kext only): slot open/close, guest-page memory import (physical addresses)
 *        v  ops->dev_notify(dev_id, queue)
 *   host backend: decodes, validates every id/offset, executes on host Vulkan,
 *                 writes timeline values to the fence page, raises the device irq.
 *
 * Both sides compile this header (Linux C11 host, Darwin kernel C/C++, Darwin user space).
 * Everything is little-endian, naturally aligned, fixed-width; no pointers cross the boundary.
 *
 * Shared memory (struct um_dev_info.shm_pa/shm_size, from ops->dev_open("gpu0")):
 *
 *   0                      struct umgpu_shm_header (host fills at open; kernel-only)
 *   kring_offset           kernel ring (struct umgpu_ring_hdr + data)          kernel-only
 *   slot_offset + s*slot_size, s < nslots:  one context slot, UMGPU_SLOT_ALIGN aligned
 *       +0                 struct umgpu_slot_status (fence page; host writes, user maps RO)
 *       +slot_cmd_offset   user command ring (user produces, host consumes)    user RW
 *       +slot_resp_offset  response ring (host produces, user consumes)        user RW
 *   The host (re)initialises a slot's rings and status page while processing K_SLOT_OPEN.
 *
 * Doorbells: dev_notify(dev_id, UMGPU_QUEUE_KERNEL) after writing the kernel ring;
 *            dev_notify(dev_id, UMGPU_QUEUE_SLOT(s)) after writing slot s's command ring
 *            (the kernel forwards user doorbells; user space cannot call hostops).
 * Interrupt: the host ORs bit s into shm_header.irq_slots (and bit 63 for kernel-ring progress)
 *            and raises um_dev_info.irq_line. The kernel atomically exchanges irq_slots with 0 and
 *            wakes waiters of those slots.
 *
 * Security: user rings can only name objects of their own slot and memory the kernel imported
 * into that slot. Guest physical addresses appear ONLY in the kernel ring. The host bounds-checks
 * every id, offset, size and enum value and turns violations into a slot error (never a crash).
 */
#ifndef UM_DEV_GPU_H
#define UM_DEV_GPU_H

#include <stdint.h>

#define UMGPU_DEV_TYPE        0x55475055u   /* um_dev_info.type: 'UPGU' */
#define UMGPU_MAGIC           0x50474d55u   /* "UMGP" */
#define UMGPU_VERSION_MAJOR   1u
#define UMGPU_VERSION_MINOR   1u   /* 1.1: slot classes, fence-page waiters (P-MTL1) */

#define UMGPU_SLOT_ALIGN      16384u        /* Darwin arm64 page: slots are mapped into tasks */
#define UMGPU_MAX_SLOTS       63u           /* bit 63 of irq_slots is the kernel ring */
#define UMGPU_FENCE_COUNT     1024u         /* timeline mirrors per slot */
#define UMGPU_IRQ_KRING_BIT   63u

#define UMGPU_QUEUE_KERNEL    0u
#define UMGPU_QUEUE_SLOT(s)   (1u + (uint32_t)(s))

/* ------------------------------------------------------------------ rings */
/*
 * Single-producer single-consumer byte ring. head/tail are free-running byte counters (wrap at
 * 2^32); size is a power of two >= 4096. Records are 8-byte aligned and never straddle the end:
 * if a record does not fit in the bytes left before the end, the producer writes a UMGPU_OP_PAD
 * record (just the header, size = bytes to the end) and continues at offset 0. Producers publish
 * with a release store of head; consumers publish with a release store of tail.
 * A record is at most size/2 bytes; bulk data travels in memory objects instead.
 */
struct umgpu_ring_hdr {
	volatile uint32_t head;              /* producer */
	uint32_t          _pad0[15];
	volatile uint32_t tail;              /* consumer */
	uint32_t          _pad1[15];
	uint32_t          size;              /* data bytes (power of two) */
	uint32_t          data_offset;       /* from start of this header, 64-byte aligned */
	volatile uint32_t consumer_sleeping; /* hint: consumer wants a doorbell/irq */
	uint32_t          _pad2[13];
};

/* Every record (command or response) starts with this. size includes the header, multiple of 8. */
struct umgpu_rec_hdr {
	uint16_t op;
	uint16_t flags;
	uint32_t size;
};

/* ------------------------------------------------------------------ shared header */
#define UMGPU_CAP_EXTERNAL_HOST_MEMORY (1ull << 0) /* guest pages imported zero-copy (VK_EXT_external_memory_host) */
#define UMGPU_CAP_SHADOW_MEMORY        (1ull << 1) /* guest pages mirrored by copies around each submit */
#define UMGPU_CAP_PUSH_DESCRIPTORS     (1ull << 2)
#define UMGPU_CAP_TIMELINE             (1ull << 3)
#define UMGPU_CAP_DYNAMIC_RENDERING    (1ull << 4)
#define UMGPU_CAP_EXTENDED_DYN_STATE   (1ull << 5)
#define UMGPU_CAP_PRESENT              (1ull << 6) /* UMGPU_OP_PRESENT reaches a display backend */
#define UMGPU_CAP_SHADER_AIR           (1ull << 7) /* planned: host-side AIR -> SPIR-V translation */
#define UMGPU_CAP_BC_TEXTURES          (1ull << 8)
#define UMGPU_CAP_ASTC_TEXTURES        (1ull << 9)
/* prom24: the host answers each kernel record by tag in struct umgpu_ka_area, possibly out of order (see there).
   The kernel uses it only after opting in; a host without the bit, or a kernel that does not opt in, keeps the
   in-order kring_done / kring_status protocol. */
#define UMGPU_CAP_KRING_ASYNC          (1ull << 10)

/* ------------------------------------------------------------------ async kernel answers (prom24)
 * Opt-in: the kernel sees UMGPU_CAP_KRING_ASYNC and stores ka.enable = UMGPU_KA_ENABLE before its first kernel record.
 * The host reads enable once, when it takes the first kernel record after open, and keeps that mode until the device
 * closes (ka.active = 1 says it latched async). A later change of enable is ignored.
 *
 * In async mode:
 *  - every kernel record carries a tag in rec_hdr.flags: nonzero, and not reused by the kernel until it has consumed
 *    that tag's answer. A record with tag 0, or with the tag of a record not yet answered and consumed, is refused and
 *    counted: no answer comes for it (the host cannot tell whose answer it would be).
 *  - each record gets exactly one answer {tag, status} in ka.ans[]: status 0 or -Darwin errno, as kring_status was.
 *    The guarantee behind an answer is that of the synchronous protocol: a release or close is answered only after
 *    the GPU work on its pages has finished and nothing maps them; slot numbers and pages follow the same rules.
 *  - answers come in any order across slots. Within one slot they come in record order (open, imports, releases,
 *    close): the host queues a slot's records behind an unanswered one of the same slot (at most UMGPU_KA_SLOT_QUEUE
 *    per slot), and other slots go on.
 *  - ans[] is a ring of UMGPU_KA_ANSWERS entries: the host writes ans[head % n] and then head (release); the kernel
 *    reads head (acquire), the entries, then stores tail (release). Both count freely and wrap. The host takes a
 *    record from the kernel ring only while (answers in ans[]) + (records taken and not answered) < UMGPU_KA_ANSWERS,
 *    so an answer always has room and none is dropped; the kernel needs no more than UMGPU_KA_ANSWERS tags in flight.
 *    A tail outside [head - n, head] is treated as "nothing consumed" (counted), never as room.
 *  - kring_done counts records taken (not answered); kring_status stays 0. irq_slots bit 63 is raised after answers.
 */
#define UMGPU_KA_ENABLE      0x4b41534eu   /* "KASN" */
#define UMGPU_KA_ANSWERS     24u
#define UMGPU_KA_SLOT_QUEUE  4u            /* records of one slot taken and not answered, the first included */
struct umgpu_ka_answer {
	volatile uint32_t tag;           /* rec_hdr.flags of the record */
	volatile int32_t  status;        /* 0 or -Darwin errno */
};
struct umgpu_ka_area {               /* = shm_header.reserved (256 bytes); 0 in a 1.1 host that lacks the cap */
	volatile uint32_t enable;        /* kernel: UMGPU_KA_ENABLE to opt in */
	volatile uint32_t active;        /* host: 1 once async is latched */
	volatile uint32_t head;          /* host: answers written */
	volatile uint32_t tail;          /* kernel: answers consumed */
	uint32_t nans;                   /* host: UMGPU_KA_ANSWERS */
	uint32_t _pad[11];
	struct umgpu_ka_answer ans[UMGPU_KA_ANSWERS];
};

struct umgpu_shm_header {
	uint32_t magic;                  /* UMGPU_MAGIC */
	uint16_t version_major, version_minor;
	uint32_t header_size;            /* sizeof(struct umgpu_shm_header) as the host built it */
	uint32_t nslots;
	uint32_t slot_size;              /* multiple of UMGPU_SLOT_ALIGN */
	uint32_t slot_offset;            /* first slot, multiple of UMGPU_SLOT_ALIGN */
	uint32_t kring_offset;           /* kernel ring header */
	uint32_t slot_cmd_offset;        /* command ring header, from the start of a slot */
	uint32_t slot_resp_offset;       /* response ring header, from the start of a slot */
	uint32_t slot_user_size;         /* bytes of a slot the UMGPU user client maps (== slot_size) */
	uint64_t caps;                   /* UMGPU_CAP_* */
	volatile uint64_t irq_slots;     /* host ORs bits, kernel exchanges with 0 */
	volatile uint32_t kring_done;    /* number of kernel records fully processed */
	volatile int32_t  kring_status;  /* last kernel-ring error (-Darwin errno) or 0 */
	volatile uint32_t device_lost;   /* nonzero after an unrecoverable host error */
	uint32_t _pad1;
	/* host device description (informational, Metal device properties come from here) */
	uint32_t vk_api_version, vk_vendor_id, vk_device_id, vk_driver_version;
	uint64_t device_local_bytes;     /* for MTLDevice.recommendedMaxWorkingSetSize */
	uint32_t max_image_dim_2d, max_image_dim_3d, max_image_layers, max_push_constants;
	uint32_t max_bound_sets, max_per_stage_buffers, max_per_stage_images, max_per_stage_samplers;
	uint32_t min_ubo_align, min_ssbo_align, min_texel_buffer_align, timestamp_period_ps;
	uint32_t max_compute_wg_invocations, max_compute_wg_size[3];
	uint32_t subgroup_size, _pad2;
	char     device_name[64];
	union {
		uint64_t reserved[32];
		struct umgpu_ka_area ka;     /* UMGPU_CAP_KRING_ASYNC */
	};
};
#if defined(__cplusplus)
static_assert(sizeof(struct umgpu_ka_area) == 32 * sizeof(uint64_t), "umgpu_ka_area must fill reserved[]");
#else
_Static_assert(sizeof(struct umgpu_ka_area) == 32 * sizeof(uint64_t), "umgpu_ka_area must fill reserved[]");
#endif

/* Per-slot fence page (first UMGPU_SLOT_ALIGN bytes of a slot). Host writes, user reads. */
struct umgpu_slot_status {
	volatile uint32_t open;          /* 1 between K_SLOT_OPEN and K_SLOT_CLOSE */
	volatile int32_t  error;         /* first fatal error of this slot (-Darwin errno), sticky */
	volatile uint32_t error_op;      /* op that failed */
	volatile uint32_t error_obj;     /* object id involved */
	volatile uint64_t cmd_done;      /* bytes of the command ring fully executed or queued */
	volatile uint64_t submits_done;  /* number of SUBMIT ops whose GPU work completed */
	/* 1.1, guest-kernel-written: threads sleeping in kUMGPUMethodWaitTimeline on this slot. The host ORs the slot's
	   irq_slots bit for timeline progress only while it is nonzero (errors always raise it), so a guest that only
	   polls the fence page takes no interrupts. Ordering: the kernel increments it (seq_cst), then re-reads
	   timeline[]; the host stores timeline[] (seq_cst), then reads waiters. 1.0 hosts ignore it. */
	volatile uint32_t waiters;
	uint32_t _pad0;
	uint64_t _pad[3];
	volatile uint64_t timeline[UMGPU_FENCE_COUNT]; /* completed value of semaphores (by fence_index) */
};

/* ------------------------------------------------------------------ objects */
/* Object ids are per slot, chosen by the creator, one namespace across all object types.
   User-created ids are in [1, UMGPU_USER_ID_MAX]; ids above that are created by the kernel
   (imported guest memory) and are only referenced, never created, by user rings. */
#define UMGPU_USER_ID_MAX     0x00ffffffu
#define UMGPU_KERNEL_ID_BASE  0x01000000u
#define UMGPU_MAX_ID          0x01ffffffu

/* Enumerated values that are not listed below (formats, layouts, blend factors, compare ops,
   stage and access masks, descriptor types, ...) use the numeric VkXxx values of the Vulkan 1.3
   specification. They are stable ABI and avoid a translation table on the host. */

/* ------------------------------------------------------------------ opcodes */
enum umgpu_op {
	UMGPU_OP_PAD                 = 0x0000, /* filler to the end of the ring, skip */
	UMGPU_OP_NOP                 = 0x0001,

	/* ---- kernel ring only (privileged) ---- */
	UMGPU_OP_K_SLOT_OPEN         = 0x0010,
	UMGPU_OP_K_SLOT_CLOSE        = 0x0011,
	UMGPU_OP_K_MEMORY_IMPORT     = 0x0012, /* guest pages -> memory object in a slot */
	UMGPU_OP_K_MEMORY_RELEASE    = 0x0013,

	/* ---- user ring: object management ---- */
	UMGPU_OP_DESTROY             = 0x0020,
	UMGPU_OP_MEMORY_ALLOC        = 0x0021, /* host-only device memory (MTLStorageModePrivate) */
	UMGPU_OP_BUFFER_CREATE       = 0x0022,
	UMGPU_OP_IMAGE_CREATE        = 0x0023,
	UMGPU_OP_IMAGE_VIEW_CREATE   = 0x0024,
	UMGPU_OP_SAMPLER_CREATE      = 0x0025,
	UMGPU_OP_SHADER_MODULE_CREATE= 0x0026,
	UMGPU_OP_SET_LAYOUT_CREATE   = 0x0027,
	UMGPU_OP_PIPELINE_LAYOUT_CREATE = 0x0028,
	UMGPU_OP_GRAPHICS_PIPELINE_CREATE = 0x0029,
	UMGPU_OP_COMPUTE_PIPELINE_CREATE  = 0x002a,
	UMGPU_OP_SEMAPHORE_CREATE    = 0x002b, /* timeline semaphore mirrored into the fence page */
	UMGPU_OP_COMMAND_BUFFER_CREATE = 0x002c,
	UMGPU_OP_RESOURCE_EXPORT     = 0x002d, /* image -> global token (IOSurface / display sharing) */
	UMGPU_OP_RESOURCE_IMPORT     = 0x002e,

	/* ---- user ring: execution ---- */
	UMGPU_OP_CB_BEGIN            = 0x0040, /* following UMGPU_OP_CMD_* go into this command buffer */
	UMGPU_OP_CB_END              = 0x0041,
	UMGPU_OP_SUBMIT              = 0x0042, /* command buffers are one-time: re-record (CB_BEGIN) before resubmitting;
	                                          ESTALE if a resource was DESTROYed/released after its CB_BEGIN */
	UMGPU_OP_PRESENT             = 0x0043, /* image -> display plane, after a timeline wait */
	UMGPU_OP_EXEC_STREAM         = 0x0044, /* execute records stored in a memory object */
	UMGPU_OP_SEMAPHORE_SIGNAL    = 0x0045, /* host-side signal (MTLSharedEvent.signaledValue = v) */
	UMGPU_OP_MEMORY_FLUSH        = 0x0046, /* shadow memory: guest -> host for a range */
	UMGPU_OP_MEMORY_INVALIDATE   = 0x0047, /* shadow memory: host -> guest for a range (after waits) */
	UMGPU_OP_QUERY_FORMAT        = 0x0048, /* -> UMGPU_RESP_FORMAT */

	/* ---- user ring: recorded into the current command buffer ---- */
	UMGPU_OP_CMD_BEGIN_RENDERING = 0x0100,
	UMGPU_OP_CMD_END_RENDERING   = 0x0101,
	UMGPU_OP_CMD_BIND_PIPELINE   = 0x0102,
	UMGPU_OP_CMD_SET_VIEWPORT    = 0x0103,
	UMGPU_OP_CMD_SET_SCISSOR     = 0x0104,
	UMGPU_OP_CMD_SET_RASTER      = 0x0105,
	UMGPU_OP_CMD_SET_DEPTH_STENCIL = 0x0106,
	UMGPU_OP_CMD_SET_BLEND_CONSTANTS = 0x0107,
	UMGPU_OP_CMD_BIND_VERTEX_BUFFERS = 0x0108,
	UMGPU_OP_CMD_BIND_INDEX_BUFFER = 0x0109,
	UMGPU_OP_CMD_PUSH_CONSTANTS  = 0x010a,
	UMGPU_OP_CMD_PUSH_DESCRIPTORS= 0x010b,
	UMGPU_OP_CMD_DRAW            = 0x010c,
	UMGPU_OP_CMD_DRAW_INDEXED    = 0x010d,
	UMGPU_OP_CMD_DRAW_INDIRECT   = 0x010e,
	UMGPU_OP_CMD_DRAW_INDEXED_INDIRECT = 0x010f,
	UMGPU_OP_CMD_DISPATCH        = 0x0110,
	UMGPU_OP_CMD_DISPATCH_INDIRECT = 0x0111,
	UMGPU_OP_CMD_COPY_BUFFER     = 0x0112,
	UMGPU_OP_CMD_COPY_BUFFER_TO_IMAGE = 0x0113,
	UMGPU_OP_CMD_COPY_IMAGE_TO_BUFFER = 0x0114,
	UMGPU_OP_CMD_COPY_IMAGE      = 0x0115,
	UMGPU_OP_CMD_BLIT_IMAGE      = 0x0116,
	UMGPU_OP_CMD_FILL_BUFFER     = 0x0117,
	UMGPU_OP_CMD_UPDATE_BUFFER   = 0x0118,
	UMGPU_OP_CMD_CLEAR_COLOR_IMAGE = 0x0119,
	UMGPU_OP_CMD_BARRIER         = 0x011a,
	UMGPU_OP_CMD_GENERATE_MIPMAPS= 0x011b, /* MTLBlitCommandEncoder generateMipmapsForTexture */
	UMGPU_OP_CMD_MAX             = 0x01ff,
};

/* ---- responses (response ring, host -> user) ---- */
enum umgpu_resp {
	UMGPU_RESP_PAD       = 0x0000,
	UMGPU_RESP_ERROR     = 0x0001, /* struct umgpu_resp_error */
	UMGPU_RESP_EXPORT    = 0x0002, /* struct umgpu_resp_export */
	UMGPU_RESP_FORMAT    = 0x0003, /* struct umgpu_resp_format */
};

/* ------------------------------------------------------------------ kernel ring payloads */
/* slot classes (1.1): what speaks on the slot's command ring. VK = the dev_gpu.h op stream below, decoded by the
   gpu backend. MTL = the UMMetal wire protocol (drivers/UMMetal/wire/umtl.h); the gpu backend does not decode it and
   hands the slot's doorbells and memory objects to the metal backend (P-MTL2). 1.0 records carry 0 = VK. */
#define UMGPU_SLOT_CLASS_VK  0u
#define UMGPU_SLOT_CLASS_MTL 1u
struct umgpu_k_slot_open  { struct umgpu_rec_hdr h; uint32_t slot; uint32_t pid; uint32_t flags; uint32_t slot_class; };
struct umgpu_k_slot_close { struct umgpu_rec_hdr h; uint32_t slot; uint32_t _pad; };

#define UMGPU_MEMF_COHERENT 1u  /* Metal Shared: CPU writes visible to the GPU without explicit flush */
#define UMGPU_MEMF_READONLY 2u  /* GPU must not write (host maps PROT_READ when it can) */
struct umgpu_seg { uint64_t pa; uint64_t len; };  /* guest-physical range, page aligned */
struct umgpu_k_memory_import {
	struct umgpu_rec_hdr h;
	uint32_t slot;
	uint32_t id;                   /* >= UMGPU_KERNEL_ID_BASE */
	uint64_t size;                 /* sum of seg lengths */
	uint32_t flags;                /* UMGPU_MEMF_* */
	uint32_t nsegs;
	struct umgpu_seg segs[];       /* nsegs */
};
/* The host acknowledges (kring_done) only after all GPU work submitted before it has completed, so the kernel may
   unwire/free the pages as soon as kring_done covers this record. Buffers, images and views of the slot bound to the
   memory are destroyed with it (later use -> ENOENT); images bound to guest memory cannot be RESOURCE_EXPORTed. */
struct umgpu_k_memory_release { struct umgpu_rec_hdr h; uint32_t slot; uint32_t id; };

/* ------------------------------------------------------------------ user ring payloads */
struct umgpu_destroy { struct umgpu_rec_hdr h; uint32_t id; uint32_t _pad; };

struct umgpu_memory_alloc {
	struct umgpu_rec_hdr h;
	uint32_t id; uint32_t flags;
	uint64_t size;
};

#define UMGPU_USAGE_BUFFER_DEFAULT 0x1ffu /* all VkBufferUsageFlags bits 0..8 */
struct umgpu_buffer_create {
	struct umgpu_rec_hdr h;
	uint32_t id;
	uint32_t mem;                  /* memory object (imported or allocated) */
	uint64_t offset, size;
	uint32_t usage;                /* VkBufferUsageFlags */
	uint32_t _pad;
};

#define UMGPU_IMAGEF_EXPORTABLE 1u     /* may be RESOURCE_EXPORTed (IOSurface / display) */
#define UMGPU_IMAGEF_CUBE       2u
#define UMGPU_IMAGEF_LINEAR     4u     /* VK_IMAGE_TILING_LINEAR (required when mem is guest pages read by the CPU) */
#define UMGPU_IMAGEF_MUTABLE_FORMAT 8u /* MTLTextureUsagePixelFormatView */
struct umgpu_image_create {
	struct umgpu_rec_hdr h;
	uint32_t id;
	uint32_t mem;                  /* 0 = host allocates dedicated device-local memory */
	uint64_t offset;               /* in mem */
	uint32_t type;                 /* VkImageType */
	uint32_t format;               /* VkFormat */
	uint32_t width, height, depth;
	uint32_t mip_levels, array_layers, samples;
	uint32_t usage;                /* VkImageUsageFlags */
	uint32_t flags;                /* UMGPU_IMAGEF_* */
	uint32_t row_pitch;            /* LINEAR images in guest memory: bytes per row, 0 = tight */
	uint32_t _pad;
};

struct umgpu_image_view_create {
	struct umgpu_rec_hdr h;
	uint32_t id, image;
	uint32_t view_type;            /* VkImageViewType */
	uint32_t format;               /* VkFormat, 0 = image format */
	uint32_t swizzle[4];           /* VkComponentSwizzle r,g,b,a */
	uint32_t aspect;               /* VkImageAspectFlags, 0 = derived from format */
	uint32_t base_mip, mip_count, base_layer, layer_count;
	uint32_t _pad;
};

struct umgpu_sampler_create {
	struct umgpu_rec_hdr h;
	uint32_t id;
	uint32_t mag_filter, min_filter, mipmap_mode;          /* VkFilter, VkFilter, VkSamplerMipmapMode */
	uint32_t address_u, address_v, address_w;               /* VkSamplerAddressMode */
	uint32_t compare_enable, compare_op;
	uint32_t max_anisotropy;                                /* 1 = off */
	uint32_t border_color;                                  /* VkBorderColor */
	uint32_t unnormalized;
	float    mip_lod_bias, min_lod, max_lod;
	uint32_t _pad;
};

#define UMGPU_SHADER_SPIRV 1u
#define UMGPU_SHADER_AIR   2u          /* planned (UMGPU_CAP_SHADER_AIR): AIR/metallib, host translates */
struct umgpu_shader_module_create {
	struct umgpu_rec_hdr h;
	uint32_t id;
	uint32_t format;               /* UMGPU_SHADER_* */
	uint32_t code_size;            /* bytes */
	uint32_t src_mem;              /* 0 = code follows inline, else memory object holding it */
	uint64_t src_offset;
	/* uint8_t code[code_size] when src_mem == 0, padded to 8 */
};

struct umgpu_set_binding { uint32_t binding, type, count, stages; };  /* VkDescriptorType, VkShaderStageFlags */
#define UMGPU_SETF_PUSH 1u             /* VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT */
struct umgpu_set_layout_create {
	struct umgpu_rec_hdr h;
	uint32_t id, flags, nbindings, _pad;
	struct umgpu_set_binding bindings[];
};

#define UMGPU_MAX_SETS 4u
struct umgpu_pipeline_layout_create {
	struct umgpu_rec_hdr h;
	uint32_t id;
	uint32_t nsets;
	uint32_t sets[UMGPU_MAX_SETS];
	uint32_t push_size, push_stages;
};

struct umgpu_spec_entry { uint32_t constant_id, offset, size, _pad; };
/* A shader stage reference with optional specialization data:
   followed (in the pipeline record's trailing data) by its entry name and spec entries/data,
   located by the *_off fields, which are byte offsets from the start of the record. */
struct umgpu_stage {
	uint32_t module;               /* 0 = stage absent */
	uint32_t name_off, name_len;   /* entry point, not NUL terminated */
	uint32_t nspec, spec_off;      /* struct umgpu_spec_entry[nspec] */
	uint32_t spec_data_off, spec_data_size;
	uint32_t _pad;
};

struct umgpu_vtx_binding { uint32_t binding, stride, input_rate, divisor; };   /* VkVertexInputRate */
struct umgpu_vtx_attr    { uint32_t location, binding, format, offset; };      /* VkFormat */

#define UMGPU_MAX_COLOR 8u
struct umgpu_blend {
	uint32_t enable;
	uint32_t src_color, dst_color, color_op;   /* VkBlendFactor/VkBlendOp */
	uint32_t src_alpha, dst_alpha, alpha_op;
	uint32_t write_mask;                       /* VkColorComponentFlags */
};

/*
 * Graphics pipeline. Encoder-level Metal state is dynamic (Vulkan 1.3 core dynamic state):
 * viewport, scissor, cull mode, front face, primitive topology (within topology_class),
 * depth bias, depth test/write/compare, stencil test/ops/masks/reference, blend constants.
 */
struct umgpu_graphics_pipeline_create {
	struct umgpu_rec_hdr h;
	uint32_t id, layout;
	struct umgpu_stage vs, fs;
	uint32_t topology;             /* VkPrimitiveTopology (class matters; exact value is dynamic) */
	uint32_t primitive_restart;
	uint32_t polygon_mode;         /* VkPolygonMode (MTLTriangleFillMode) */
	uint32_t depth_clamp;          /* MTLDepthClipModeClamp */
	uint32_t raster_discard;
	uint32_t samples;              /* 1,2,4,8 */
	uint32_t alpha_to_coverage, alpha_to_one;
	uint32_t ncolor;
	uint32_t color_formats[UMGPU_MAX_COLOR];   /* VkFormat, 0 = unused attachment */
	struct umgpu_blend blend[UMGPU_MAX_COLOR];
	uint32_t depth_format, stencil_format;     /* VkFormat or 0 */
	uint32_t nvtx_bindings, vtx_bindings_off;  /* struct umgpu_vtx_binding[] */
	uint32_t nvtx_attrs, vtx_attrs_off;        /* struct umgpu_vtx_attr[] */
	/* trailing data: names, spec entries/data, vertex input arrays */
};

struct umgpu_compute_pipeline_create {
	struct umgpu_rec_hdr h;
	uint32_t id, layout;
	struct umgpu_stage cs;
	/* trailing data */
};

struct umgpu_semaphore_create {
	struct umgpu_rec_hdr h;
	uint32_t id;
	uint32_t fence_index;          /* < UMGPU_FENCE_COUNT: where the completed value is mirrored */
	uint64_t initial_value;
};

struct umgpu_command_buffer_create { struct umgpu_rec_hdr h; uint32_t id; uint32_t _pad; };

struct umgpu_resource_export { struct umgpu_rec_hdr h; uint32_t id; uint32_t cookie; };
struct umgpu_resource_import {
	struct umgpu_rec_hdr h;
	uint32_t id; uint32_t _pad;
	uint64_t token;                /* from UMGPU_RESP_EXPORT of any slot */
};

struct umgpu_cb_begin { struct umgpu_rec_hdr h; uint32_t cb; uint32_t flags; };
struct umgpu_cb_end   { struct umgpu_rec_hdr h; uint32_t cb; uint32_t _pad; };

struct umgpu_sem_op { uint32_t sem; uint32_t _pad; uint64_t value; };
struct umgpu_submit {
	struct umgpu_rec_hdr h;
	uint32_t queue;                /* 0 = the universal queue (only one in v1) */
	uint32_t ncb, nwait, nsignal;
	/* uint32_t cbs[ncb], padded to 8; struct umgpu_sem_op waits[nwait]; signals[nsignal] */
};

struct umgpu_present {
	struct umgpu_rec_hdr h;
	uint32_t image;
	uint32_t display;              /* display device index (0 = "display0") */
	uint32_t plane;                /* UMDISP_PLANE_PRIMARY */
	uint32_t flags;
	struct umgpu_sem_op wait;      /* sem 0 = no wait */
	struct umgpu_sem_op signal;    /* signalled when the image may be reused; sem 0 = none */
};

struct umgpu_exec_stream {
	struct umgpu_rec_hdr h;
	uint32_t mem; uint32_t _pad;
	uint64_t offset, size;         /* records inside must not contain EXEC_STREAM or PAD */
};

struct umgpu_semaphore_signal { struct umgpu_rec_hdr h; uint32_t sem; uint32_t _pad; uint64_t value; };
struct umgpu_memory_range     { struct umgpu_rec_hdr h; uint32_t mem; uint32_t _pad; uint64_t offset, size; };
struct umgpu_query_format     { struct umgpu_rec_hdr h; uint32_t format; uint32_t cookie; };

/* ---- recorded commands ---- */
struct umgpu_attachment {
	uint32_t view;                 /* 0 = unused */
	uint32_t resolve_view;         /* 0 = none */
	uint32_t resolve_mode;         /* VkResolveModeFlagBits */
	uint32_t load_op, store_op;    /* VkAttachmentLoadOp / VkAttachmentStoreOp */
	uint32_t _pad;
	union { float f[4]; int32_t i[4]; uint32_t u[4]; } clear;  /* depth: f[0], stencil: u[0] */
};
struct umgpu_cmd_begin_rendering {
	struct umgpu_rec_hdr h;
	int32_t  x, y;
	uint32_t width, height;
	uint32_t layers, ncolor;
	struct umgpu_attachment color[UMGPU_MAX_COLOR];
	struct umgpu_attachment depth, stencil;
};

struct umgpu_cmd_bind_pipeline { struct umgpu_rec_hdr h; uint32_t bind_point; uint32_t pipeline; }; /* VkPipelineBindPoint */

struct umgpu_viewport { float x, y, w, h, min_depth, max_depth; };
struct umgpu_cmd_set_viewport { struct umgpu_rec_hdr h; uint32_t first, count; struct umgpu_viewport vp[]; };
struct umgpu_rect { int32_t x, y; uint32_t w, h; };
struct umgpu_cmd_set_scissor  { struct umgpu_rec_hdr h; uint32_t first, count; struct umgpu_rect r[]; };

struct umgpu_cmd_set_raster {
	struct umgpu_rec_hdr h;
	uint32_t cull_mode, front_face, topology;   /* VkCullModeFlags, VkFrontFace, VkPrimitiveTopology */
	uint32_t depth_bias_enable;
	float    depth_bias_constant, depth_bias_clamp, depth_bias_slope;
	uint32_t _pad;
};

struct umgpu_stencil_face { uint32_t fail_op, pass_op, depth_fail_op, compare_op, compare_mask, write_mask, reference, _pad; };
struct umgpu_cmd_set_depth_stencil {
	struct umgpu_rec_hdr h;
	uint32_t depth_test, depth_write, depth_compare, stencil_test;
	struct umgpu_stencil_face front, back;
};

struct umgpu_cmd_set_blend_constants { struct umgpu_rec_hdr h; float c[4]; };

struct umgpu_vbuf { uint32_t buffer; uint32_t _pad; uint64_t offset; };
struct umgpu_cmd_bind_vertex_buffers { struct umgpu_rec_hdr h; uint32_t first, count; struct umgpu_vbuf b[]; };
struct umgpu_cmd_bind_index_buffer { struct umgpu_rec_hdr h; uint32_t buffer; uint32_t index_type; uint64_t offset; }; /* VkIndexType */

struct umgpu_cmd_push_constants {
	struct umgpu_rec_hdr h;
	uint32_t layout, stages, offset, size;
	/* uint8_t data[size], padded to 8 */
};

struct umgpu_desc_write {
	uint32_t binding, array_element, type;     /* VkDescriptorType */
	uint32_t object;                           /* buffer, image view or sampler id */
	uint32_t sampler;                          /* combined image sampler: sampler id */
	uint32_t _pad;
	uint64_t offset, range;                    /* buffers (range 0 = VK_WHOLE_SIZE) */
};
struct umgpu_cmd_push_descriptors {
	struct umgpu_rec_hdr h;
	uint32_t bind_point, layout, set, nwrites;
	struct umgpu_desc_write w[];
};

struct umgpu_cmd_draw { struct umgpu_rec_hdr h; uint32_t vertex_count, instance_count, first_vertex, first_instance; };
struct umgpu_cmd_draw_indexed {
	struct umgpu_rec_hdr h;
	uint32_t index_count, instance_count, first_index;
	int32_t  vertex_offset;
	uint32_t first_instance, _pad;
};
struct umgpu_cmd_draw_indirect {
	struct umgpu_rec_hdr h;
	uint32_t buffer, draw_count;
	uint64_t offset;
	uint32_t stride, _pad;
};
struct umgpu_cmd_dispatch { struct umgpu_rec_hdr h; uint32_t x, y, z, _pad; };
struct umgpu_cmd_dispatch_indirect { struct umgpu_rec_hdr h; uint32_t buffer, _pad; uint64_t offset; };

struct umgpu_buffer_copy { uint64_t src_offset, dst_offset, size; };
struct umgpu_cmd_copy_buffer { struct umgpu_rec_hdr h; uint32_t src, dst, nregions, _pad; struct umgpu_buffer_copy r[]; };

struct umgpu_image_sub { uint32_t aspect, mip, base_layer, layer_count; };
struct umgpu_buffer_image_copy {
	uint64_t buffer_offset;
	uint32_t row_length, image_height;          /* texels, 0 = tight */
	struct umgpu_image_sub sub;
	int32_t  x, y, z;
	uint32_t w, h, d;
};
struct umgpu_cmd_copy_buffer_image {          /* COPY_BUFFER_TO_IMAGE and COPY_IMAGE_TO_BUFFER */
	struct umgpu_rec_hdr h;
	uint32_t buffer, image, nregions, _pad;
	struct umgpu_buffer_image_copy r[];
};
struct umgpu_image_copy {
	struct umgpu_image_sub src_sub; int32_t src_x, src_y, src_z;
	struct umgpu_image_sub dst_sub; int32_t dst_x, dst_y, dst_z;
	uint32_t w, h, d, _pad;
};
struct umgpu_cmd_copy_image { struct umgpu_rec_hdr h; uint32_t src, dst, nregions, _pad; struct umgpu_image_copy r[]; };
struct umgpu_image_blit {
	struct umgpu_image_sub src_sub; int32_t src0[3], src1[3];
	struct umgpu_image_sub dst_sub; int32_t dst0[3], dst1[3];
};
struct umgpu_cmd_blit_image { struct umgpu_rec_hdr h; uint32_t src, dst, filter, nregions; struct umgpu_image_blit r[]; };
struct umgpu_cmd_fill_buffer { struct umgpu_rec_hdr h; uint32_t buffer; uint32_t data; uint64_t offset, size; };
struct umgpu_cmd_update_buffer {
	struct umgpu_rec_hdr h;
	uint32_t buffer; uint32_t size;            /* <= 65536, multiple of 4 */
	uint64_t offset;
	/* uint8_t data[size] padded to 8 */
};
struct umgpu_cmd_clear_color_image {
	struct umgpu_rec_hdr h;
	uint32_t image; uint32_t base_mip, mip_count, base_layer, layer_count, _pad;
	union { float f[4]; int32_t i[4]; uint32_t u[4]; } color;
};
/*
 * Global memory dependency (VkMemoryBarrier2, stage/access are VkPipelineStageFlags2 /
 * VkAccessFlags2). There are no image layouts in the protocol: the host keeps every image in
 * VK_IMAGE_LAYOUT_GENERAL (Metal has no layouts either) and handles transitions itself.
 */
struct umgpu_cmd_barrier {
	struct umgpu_rec_hdr h;
	uint64_t src_stages, src_access, dst_stages, dst_access;
};
struct umgpu_cmd_generate_mipmaps { struct umgpu_rec_hdr h; uint32_t image; uint32_t _pad; };

/* ---- responses ---- */
struct umgpu_resp_error {
	struct umgpu_rec_hdr h;
	int32_t  err;                  /* -Darwin errno (EINVAL, ENOENT, ENOMEM, ENOTSUP, EIO, ESTALE) */
	int32_t  vk_result;            /* VkResult if the host Vulkan call failed, else 0 */
	uint32_t op, obj;
	uint64_t cmd_pos;              /* ring byte position of the failing record */
};
struct umgpu_resp_export { struct umgpu_rec_hdr h; uint32_t id, cookie; uint64_t token; };
#define UMGPU_FMT_SAMPLED      1u
#define UMGPU_FMT_STORAGE      2u
#define UMGPU_FMT_COLOR        4u
#define UMGPU_FMT_BLEND        8u
#define UMGPU_FMT_DEPTH        16u
#define UMGPU_FMT_FILTER       32u
#define UMGPU_FMT_MSAA         64u
struct umgpu_resp_format { struct umgpu_rec_hdr h; uint32_t format, cookie, features, _pad; };

/* ------------------------------------------------------------------ helpers (both sides) */
static inline uint32_t umgpu_align8(uint32_t n) { return (n + 7u) & ~7u; }

#endif /* UM_DEV_GPU_H */
