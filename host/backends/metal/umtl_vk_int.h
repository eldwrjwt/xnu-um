/*
 * vkdirect engine internals, shared by umtl_vk.c (device, memory, resources, command buffers, M2) and umtl_vk_pso.c
 * (M3: libraries, translated render and (0.5) compute pipelines, encoder state, draws and dispatches). Not an
 * interface: only these two files.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMTL_VK_INT_H
#define UMTL_VK_INT_H

#include <pthread.h>
#include <stdint.h>
#include <time.h>
#include <vulkan/vulkan.h>
#include "umtl_vk.h"

#define DE_NOENT  2
#define DE_IO     5
#define DE_NOMEM 12
#define DE_INVAL 22
#define DE_NOTSUP 45
#define DE_BUDGET 1012   /* h22: uvk only, never on the wire: the device-memory budget is spent */

static inline uint64_t uvki_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ------------------------------------------------------------------ objects */
struct uvk_mem {
	VkDeviceMemory vk;
	uint64_t size;
	uint32_t type;
	int readonly, revoked, refs;     /* refs: the import + every buffer bound to it */
	uint32_t cb_stamp;               /* last command buffer (slot epoch) that used it */
	uint64_t last_sub;               /* h28: timeline value of the last submit whose command buffer used it */
};

struct ebuf {                        /* engine side of a UMTL buffer, or a shared texture's linear backing */
	VkBuffer vk;
	uint64_t delta;                  /* the guest range starts this far into vk */
	uint64_t addr;                   /* device address of vk (0 without bufferDeviceAddress) */
	VkDeviceMemory own;              /* private storage */
	struct uvk_mem *mem;             /* shared/managed storage */
};

struct tkey {                       /* h23: what makes two textures interchangeable (the texture-create inputs) */
	uint32_t mtl, type, w, h, d, mips, layers, samples, usage;
};

struct etex {
	VkImage vk;
	VkDeviceMemory own;
	VkFormat fmt;
	VkImageAspectFlags aspect;
	uint32_t layers;                 /* Vulkan array layers (faces * array length) */
	int inited;                      /* layout GENERAL since */
	struct ebuf lin;                 /* shared/managed: guest linear image; vk == 0 for private */
	VkBufferImageCopy lin_region;    /* whole image <-> lin */
	uint64_t lin_bytes;
	uint32_t up_stamp;               /* epoch of the CB that uploaded it */
	/* direct: a LINEAR image bound to the guest memory itself (no shadow, no uploads or downloads); dmem holds a
	   reference on that memory. Used where the driver can import host memory for such an image and its row pitch is
	   the guest's (uvki_tex_direct) */
	struct uvk_mem *dmem;
	int dirty;                       /* GPU wrote the shadow in the open CB: download at commit */
	/* sampled through set 1 (umtl_vk_pso.c): index in its slot's arrays (0 none), the view there, its word */
	uint32_t bidx, word;
	VkImageView sview;
	/* 0.5: the image has SAMPLED usage (ShaderRead) / STORAGE usage (ShaderWrite, on a format the device stores
	   without a format); stview: the storage view at bidx of binding 1 (level 0, a cube as a 2D array) */
	int sampled, storage;
	VkImageView stview;
	/* h19: render-attachment views, made at the first pass that needs them and destroyed with the texture (no view
	   per pass: vkCreateImageView / vkDestroyImageView take lavapipe's queue lock, held while a submit executes) */
	VkImageView av[4];
	uint32_t avk[4], nav;
	/* h23: made by e_texture_create with its own image and memory: reusable through its slot's pool */
	int poolable;
	struct tkey key;
	uint64_t bytes, t_pooled;
};

struct csmp {                        /* a constexpr sampler of a shader, placed in its slot's sampler arrays */
	uint64_t w[2];                   /* canonical AIR state words */
	uint32_t idx;
	VkSampler vk[3];
};
#define UVK_MAX_CSMP 256u

struct esmp {                        /* a sampler state: one VkSampler per array (plain, comparison, integer) */
	VkSampler vk[3];
	uint32_t bidx, word;
};

struct pent;                         /* a translated render pipeline (umtl_vk_pso.c), shared by every slot */
struct elib;                         /* a library's bytes, deduplicated across slots */
struct pworker;                      /* the pipeline worker threads (umtl_vk_pso.c) */
struct vshare;                       /* h15: a VkPipeline render pipelines share (umtl_vk_pso.c) */
struct prewarm;                      /* h16: pipeline recipes and their prewarm thread (umtl_vk_pso.c) */

enum gtype { G_BUF = 1, G_TEX, G_VIEW, G_CB, G_PENT, G_BIDX };
struct garbage {
	uint64_t value;                  /* free once the device timeline reaches it */
	int type;
	union { struct ebuf b; struct etex t; VkImageView view; VkCommandBuffer cb; struct pent *pent;
	        struct { uint32_t sampler, idx; VkImageView view, stview; VkSampler smp[3]; } bi; } u;
	struct uvk_slot *slot;           /* G_CB: whose pool; G_BIDX: whose set 1 */
};

/* h18: what one command buffer did (diagnostics: the slow ones are logged with it) */
#define CBPROF_NP 6u
struct cbprof {
	uint32_t draws, passes, maxw, maxh, fmt0, np, other_draws, dispatches;
	uint32_t firsts;                 /* draws / dispatches that were their VkPipeline's first (JIT at execution) */
	uint32_t jw_pk;                  /* h29: a warmed pipeline whose first draw this is (0: none), its warm-up's */
	uint32_t room_kib;               /* h30: room reserved under RLIMIT_DATA for its large first draws */
	int jw_state;                    /*      state then (umtl_vk.c JW_*) */
	uint64_t verts, px;              /* vertices x instances; target pixels per draw, summed (an upper bound) */
	uint64_t threads;                /* compute: threads dispatched */
	struct { uint32_t pk, draws; uint64_t px; char fn[40]; } p[CBPROF_NP];
};

struct pending {                     /* one submitted command buffer, oldest first */
	uint64_t value, t_submit;
	struct uvk_slot *slot;
	uint32_t fence_index;
	uint64_t fence_value;
	struct cbprof *prof;             /* h18: owned (NULL: none) */
	uint32_t ahead;                  /* h18: command buffers in flight when it was submitted */
};

/* h18: a slow command buffer for metald's log (uvk_slow_take) */
struct slowcb {
	void *ctx;                       /* the slot's hooks ctx */
	uint64_t exec_ns, wall_ns;
	uint32_t ahead;
	struct cbprof prof;
	uint64_t t_done_ns;              /* P-MTLT1: CLOCK_MONOTONIC when it completed */
	uint64_t rq_ns;                  /* P-MTLT1: run-queue delay summed over metald's threads while it ran */
	uint32_t rq_n;                   /* threads sampled (0: no sample) */
};
#define SLOW_MAX 16u
/* h25: a slot's completed command buffers since the last uvk_activity_take (under the device's lk) */
#define ACT_NP 12u
struct slotact {
	uint64_t cbs, same, exec_ns, draws, dispatches, px, threads, passes, firsts, verts;
	uint32_t maxw, maxh, np;
	uint64_t other_exec_ns, other_draws;
	uint64_t sig_last;
	struct { uint32_t pk, cbs, draws; uint64_t px, exec_ns; char fn[40]; } p[ACT_NP];
};
#define SLOW_NS (200ull * 1000000ull)

/* h18: calls that take lavapipe's device->queue.lock, which lvp_queue_submit holds across each submit's execution */
enum { LW_VIEW_NEW, LW_VIEW_DEL, LW_SMP_NEW, LW_PIPE_DEL, LW_N };
struct lwstat { uint64_t n, ns, max_ns, slow; };
struct lwev { uint8_t kind, bg; uint32_t ms, inflight; uint64_t t_end_ns; /* P-MTLT1: when the call returned */ };
#define LWEV_MAX 16u
#define LW_SLOW_NS (50ull * 1000000ull)
extern __thread int uvki_bg;     /* 1 on build and prewarm threads */
void uvki_lw_end(struct uvk_dev *d, int kind, uint64_t t0);

/* one bound buffer slot of the open render or compute pass (Metal encoder state) */
struct bindrec {
	uint8_t kind;                    /* 0 unbound, 1 buffer, 2 inline bytes (arena) */
	uint8_t ro;                      /* guest memory the GPU must not write */
	struct umtl_obj *obj;            /* kind 1 (cleared if the buffer is destroyed mid-pass) */
	struct uvk_mem *mem;             /* kind 1 shared/managed: revocation check at commit */
	VkBuffer vk;
	uint64_t vkoff;                  /* binding start within vk (vertex fetch) */
	uint64_t addr;                   /* device address of the binding start */
	uint64_t off, len;               /* bind offset in the Metal buffer; bytes from the binding to its end */
};

struct achunk {                      /* inline-bytes arena chunk: host-visible, device-addressable */
	VkBuffer vk;
	VkDeviceMemory mem;
	uint8_t *map;
	uint64_t addr;
	uint64_t busy;                   /* reusable once the device timeline reaches it */
	uint32_t epoch;                  /* slot epoch of the open CB that last used it */
};

struct uvk_slot {
	struct uvk_dev *d;
	struct uvk_slot_hooks h;
	VkCommandPool pool;
	VkCommandBuffer cur, *free_cb;
	VkCommandBuffer pro;             /* the open CB's prologue (uploads for textures sampled inside a pass), or 0 */
	int gwrite;                      /* the open CB has written guest memory (blit to a buffer, shader-written buffer) */
	uint32_t nfree, capfree, epoch;
	struct etex **dirty;             /* shared textures written by the open CB */
	uint32_t ndirty, capdirty;
	struct uvk_mem **mems;           /* memory objects the open CB uses (revocation check at commit) */
	uint32_t nmems, capmems;
	struct garbage *cbg;             /* garbage released when the open CB completes */
	uint32_t ncbg, capcbg;
	struct etex *tpool;              /* h23: this slot's idle textures, oldest first; main thread */
	uint32_t ntpool, captpool;
	uint64_t tpool_bytes;
	uint64_t last_value;             /* timeline value of the slot's last submit */
	int in_rp;
	struct cbprof prof;              /* h18: the open command buffer's */
	struct slotact act;               /* h25: under d->lk (completion thread adds, main thread takes) */
	/* M3 encoder state of the open render pass (reset at render_begin); index 2: the compute pass's (0.5) */
	struct bindrec bind[3][UMTL_MAX_VBUF];
	struct pent *pso;
	VkPipeline bound_pipe;
	int dyn_dirty;
	const struct pent *dx_pent;      /* h15: whose blend / alpha-to-coverage / discard state is set (NULL: none) */
	VkFormat pass_fmt[UMTL_MAX_COLOR];
	uint32_t pass_ncolor, pass_w, pass_h;
	VkFormat pass_dfmt, pass_sfmt;   /* 0.4: the pass's depth / stencil attachment formats (UNDEFINED: none) */
	struct umtl_set_depth_stencil dss;   /* 0.4: depth/stencil state of the open pass (Metal defaults at begin) */
	VkViewport vp;
	VkRect2D sc;
	uint32_t cull, winding;
	struct achunk *ach;
	uint32_t nach, capach, aoff;
	int acur;                        /* chunk being filled, -1 none */
	VkBuffer zero_vk;                /* ZeroAddress and the nil buffer: 4 KiB of zeros, per slot */
	VkDeviceMemory zero_mem;
	uint64_t zero_addr;
	const char *skip_why;            /* why the last draw was skipped (diagnostics) */
	/* 0.3: texture and sampler slots of the open pass; set 1 (identity arrays), made at the first use */
	struct umtl_obj *tex[3][UMTL_MAX_TEXSLOT], *smp[3][UMTL_MAX_SAMPSLOT];
	VkDescriptorPool bpool;
	VkDescriptorSet bset;
	uint32_t *tfree, ntfree, captfree, tnext;   /* free texture indices; next never used */
	uint32_t *sfree, nsfree, capsfree, snext;
	struct csmp *csmp;               /* constexpr samplers placed in set 1 (kept until the slot closes) */
	uint32_t ncsmp, capcsmp;
	/* the open pass's attachments, to resume it after an upload a sampled texture needs (uvki_pass_break) */
	VkRenderingAttachmentInfo rp_at[UMTL_MAX_COLOR];
	uint32_t rp_nat;
	VkRenderingAttachmentInfo rp_ds[2];   /* depth, stencil (imageView 0: none) */
	VkRect2D rp_area;
	/* 0.5: the open compute pass (reset at compute_begin) */
	int in_cp;
	struct pent *cpso;
};

/* h12: a Metal pixel format on this device */
#define UVK_NFMT 64u
struct uvk_fmtp {
	uint32_t mtl;
	VkFormat vk;
	VkFormatFeatureFlags opt;        /* optimalTilingFeatures (linear-tiled images are checked when made) */
	uint32_t logged;                 /* once-only log bits (atomic): what was refused or dropped for it */
};

struct uvk_dev {
	VkInstance inst;
	VkPhysicalDevice phys;
	VkDevice dev;
	VkQueue q;
	uint32_t qfam;
	VkPhysicalDeviceMemoryProperties mp;
	VkPhysicalDeviceLimits lim;
	PFN_vkGetMemoryHostPointerPropertiesEXT getHostPtrProps;
	uint64_t host_align, buf_align;
	VkBufferUsageFlags buf_usage;
	int bda;                         /* bufferDeviceAddress enabled: buffers carry device addresses */
	int list_restart;                /* primitiveTopologyListRestart enabled: indexed lists restart too */
	int shader_ok;                   /* every runtime-floor feature the translated SPIR-V may need is enabled */
	int aniso;                       /* samplerAnisotropy enabled */
	const char *shader_why;          /* else: the first missing one */
	VkSemaphore tl;
	uint64_t submitted;              /* main thread */
	pthread_mutex_t lk;
	pthread_cond_t cv;
	struct pending *pend;            /* ring of pending submits */
	uint32_t npend, cappend, head;
	uint64_t t_last_done;            /* h18: completer: when the previous command buffer completed */
	struct slowcb slow[SLOW_MAX];    /* h18: under lk */
	uint32_t nslow, slow_lost;
	pthread_mutex_t dm_lk;           /* h22: device-memory budget: charged VkDeviceMemory -> size (open addressing) */
	struct dmrec { uint64_t h, size; } *dm;
	uint32_t ndm, capdm, dm_refused;
	uint64_t dm_budget, dm_used, dm_peak;
	uint64_t tp_made, tp_reused;     /* h23: textures made by e_texture_create / of them taken from a pool */
	uint64_t tp_zeroed;              /* h27: private textures cleared to 0 before their first read */
	uint64_t rel_n, rel_waited, rel_wait_ns;   /* h28: memory releases, those that waited for GPU work, the time */
	uint64_t close_n, close_waited, close_wait_ns;   /* P-MTL-KA: slot closes, those that waited for their own GPU work */
	int rel_wide;                    /* h28: XNU_UM_METALD_REL_WIDE=1 (test builds): wait for all submitted work */
	struct jw *jw;                   /* h29: the first-draw warm-up (NULL: off) */
	struct uvk_dev *charge;          /* h29: the device whose memory budget this one's allocations charge (a
	                                    private device: the VM's); NULL: its own */
#if UMTL_TEST_LIVE
	int64_t live_smp, live_view;     /* test builds: VkSamplers and VkImageViews alive (uvk_live_counts) */
#endif
	pthread_mutex_t lw_lk;           /* h18: queue-lock call timing, [kind + LW_N * bg] */
	struct lwstat lw[2 * LW_N];
	struct lwev lwev[LWEV_MAX];
	uint32_t nlwev, lwev_lost;
	uint64_t lw_logged;
	uint64_t processed;              /* every pending <= this had complete() called */
	int stop;
	pthread_t thr;
	int collect_efd;
	struct garbage *g;
	uint32_t ng, capg;
	/* M3 */
	struct uxl *xlat;                /* shader translation broker (NULL: pipelines are refused) */
	struct elib *libs;
	uint64_t lib_bytes, next_lib_id;
	struct pent *pcache;             /* translated pipelines, most recently used first */
	uint32_t npcache;
	/* h10: cached pipelines only the cache holds ("unreferenced": no PSO object, no in-flight CB) are freed once
	   unused for pc_max_age_ns, and beyond pc_max_unref of them, by uvk_pso_trim from metald's loop */
	uint32_t npc_unref;              /* how many (kept on every 1 <-> 2 reference change; recounted by the trim) */
	uint32_t pc_max_unref;           /* 0: no limit */
	uint64_t pc_max_age_ns;          /* 0: no age limit */
	uint64_t pc_due;                 /* when uvk_pso_trim has something to do (0: nothing can expire) */
	uint64_t pc_trimmed, pc_trimmed_bytes;   /* freed by the trim and the idle eviction, and their estimates */
	/* h26: byte cap on the unreferenced ones plus the idle VkPipelines (estimates; 0: none), what it freed, and
	   the unreferenced ones' estimate (kept with npc_unref; recounted by the trim) */
	uint64_t pc_cap_bytes, pc_capped, pc_unref_bytes;
	/* h26: lavapipe frees a used VkPipeline at its next queue submit: VkPipelines destroyed so far (any thread),
	   how many the last wake covered, the wake's fence (main thread) */
	uint32_t pipe_del, pipe_del_woken, wake_n;
	int wake_on, wake_pending;
	VkFence wake_fence;
	uint64_t wakes;
	struct pworker *pw;              /* asynchronous pipeline builds (NULL: inline) */
	/* h30: room under RLIMIT_DATA reserved by recorded, not yet completed first draws of large fragment stages
	   (atomic: the main thread adds, the completion thread subtracts; expires ROOM_RESV_NS after the last add);
	   builds refused and first draws skipped for want of room */
	uint64_t room_resv_kib, room_resv_ns, room_refused, room_skipped;
	/* h15: Metal pipelines whose translation and fixed-function state agree share one VkPipeline (umtl_vk_pso.c
	   vshare): with dyn_blend the blend state and write masks are dynamic (EDS3), with dyn_a2c alpha-to-coverage,
	   rasterizer discard always (1.3). share_on 0 (XNU_UM_METAL_SHARE=0): every pipeline its own, as before h15 */
	int share_on, dyn_blend, dyn_a2c;
	PFN_vkCmdSetColorBlendEnableEXT setBlendEnable;
	PFN_vkCmdSetColorBlendEquationEXT setBlendEquation;
	PFN_vkCmdSetColorWriteMaskEXT setWriteMask;
	PFN_vkCmdSetAlphaToCoverageEnableEXT setA2C;
	pthread_mutex_t vs_lk;           /* the shared table (pipeline workers and the main thread) */
	pthread_cond_t vs_cv;            /* a shared pipeline finished building */
	struct vshare *vshare;
	uint32_t nvshare;
	uint64_t vs_built, vs_shared;    /* VkPipelines made for render pipelines / render pipelines that found one */
	uint32_t nvs_idle;               /* h16: entries no pipeline uses, kept for a pipeline made again */
	uint64_t vs_idle_bytes, vs_revived, vs_idle_dropped;
	uint64_t vs_pre_used;            /* h16: prewarmed VkPipelines a pipeline found */
	struct prewarm *pre;             /* h16: recipes of this boot's first pipelines, prewarm of the last boot's */
	/* h17: settle (umtl_vk_pso.c SETTLE_NS): pipelines started (atomic: workers add), when the last one ended, the
	   count the last settle saw, settled (no idle tier until the next pipeline; atomic), prewarmed entries it kept */
	uint64_t pso_new, pso_last_new, settle_gen, pso_t0;
	int vs_settled;
	uint32_t settle_pre_left, settles;
	uint64_t settle_dropped;
	long (*anon_kib)(void), (*pss_anon_kib)(void);   /* h17: metald's /proc readers (the prewarm's measurement) */
	VkPipelineCache vkpc;            /* the driver's cache, persisted through the broker (uvk_pso_cache_*) */
	char vkpc_name[96];
	uint32_t vkpc_built;             /* pipelines built since the load (atomic: the worker adds) */
	/* set 1 layout (docs/RESOURCE-ID.md "The arrays", smaller arrays: UVK_BL_TEX / UVK_BL_SMP), made at device
	   creation, read-only after; NULL: textured pipelines are refused (bl_why) */
	VkDescriptorSetLayout bl_dsl;
	VkSampler bl_def[3];             /* element 0 of the sampler arrays: nearest, clamp to edge, every level */
	const char *bl_why;
	/* 0.5: written textures: storage images written and read without a format, update-after-bind arrays of them
	   (storage_ok; then binding 1 holds UVK_BL_TEX elements, else 1 and no texture gets STORAGE usage) */
	int storage_ok;
	uint32_t bl_scount;
	/* h12: every Metal pixel format's Vulkan format and its optimal-tiling features, queried once at device creation
	   (uvki_fmt_init); read-only after, except the once-only log bits */
	struct uvk_fmtp fmtp[UVK_NFMT];
	uint32_t nfmtp;
};

#define UVK_BL_TEX 2048u             /* texture elements per slot (index 0: the null descriptor) */
#define UVK_BL_SMP 512u              /* sampler elements per slot (index 0: the default sampler) */

#define GROW(arr, n, cap) do { if ((n) == (cap)) { uint32_t nc_ = (cap) ? (cap) * 2 : 16; \
	void *p_ = realloc((arr), nc_ * sizeof(*(arr))); if (!p_) abort(); (arr) = p_; (cap) = nc_; } } while (0)

/* umtl_vk.c */
int  uvki_memtype(struct uvk_dev *d, uint32_t bits, VkMemoryPropertyFlags want);
/* allocate memory for mr (preferring props), with the device-address flag when the device has it */
int  uvki_alloc(struct uvk_dev *d, const VkMemoryRequirements *mr, VkMemoryPropertyFlags props, int addressable,
                VkDeviceMemory *out);
uint64_t uvki_buffer_address(struct uvk_dev *d, VkBuffer b);
/* h22: driver memory charged to the device-memory budget: 0, -DE_NOMEM, or -DE_BUDGET (nothing allocated). Free
   every VkDeviceMemory with uvki_FreeMemory (uncharged ones, imports, pass straight through). Any thread. */
int  uvki_AllocateMemory(struct uvk_dev *d, const VkMemoryAllocateInfo *ai, VkDeviceMemory *out);
void uvki_FreeMemory(struct uvk_dev *d, VkDeviceMemory m);
void uvki_defer(struct uvk_slot *s, struct garbage g);
int  uvki_use_mem(struct uvk_slot *s, struct uvk_mem *m);
void uvki_barrier(VkCommandBuffer cb);
int  uvki_buf_use(struct uvk_slot *s, struct umtl_obj *o, struct ebuf **out);
VkFormat uvki_vkfmt(uint32_t mtl);
void uvki_set_d24s8(VkFormat f);     /* what Depth24Unorm_Stencil8 is on this device (at device creation) */
/* h12: numeric class of a Metal colour format: 1 unsigned integer, 2 signed integer, 0 otherwise (float, norm) */
int  uvki_fmt_class(uint32_t mtl);
void uvki_fmt_init(struct uvk_dev *d);   /* h12: the format feature table, at device creation */
/* h12: the device's features for a Metal format (NULL: not one this host maps); by Vulkan format for pipelines */
struct uvk_fmtp *uvki_fmtp(struct uvk_dev *d, uint32_t mtl);
struct uvk_fmtp *uvki_fmtp_vk(struct uvk_dev *d, VkFormat f);
uint8_t uvki_fmt_caps(struct uvk_dev *d, uint32_t mtl);   /* h13: UMTL_FMT_* bits, the refusals' one rule */
void uvki_free_ebuf(struct uvk_dev *d, struct ebuf *b);

/* umtl_vk_pso.c */
int  uvki_library_create(void *e, struct umtl_obj *o, const void *bytes, uint64_t len);
int  uvki_function_create(void *e, struct umtl_obj *o);
int  uvki_stitched_library_create(void *e, struct umtl_obj *o);   /* 0.7 */
int  uvki_render_pso_create(void *e, struct umtl_obj *o, const struct umtl_pso_desc *d, struct umtl_resp_pso *resp);
int  uvki_set_render_pso(void *e, struct umtl_obj *pso);
int  uvki_set_buffer(void *e, uint32_t stage, uint32_t index, struct umtl_obj *buf, uint64_t off);
int  uvki_set_bytes(void *e, uint32_t stage, uint32_t index, const void *p, uint32_t n);
int  uvki_set_viewport(void *e, const float v[6]);
int  uvki_set_scissor(void *e, const uint32_t r[4]);
int  uvki_set_raster(void *e, uint32_t cull, uint32_t winding, uint32_t fill);
int  uvki_draw(void *e, const struct umtl_draw_desc *d);
void uvki_destroy_m3(struct uvk_slot *s, struct umtl_obj *o);       /* library / function / pipeline objects */
void uvki_unbind(struct uvk_slot *s, struct umtl_obj *buf);         /* a buffer dies: drop it from the bind table */
void uvki_pass_begin(struct uvk_slot *s, const VkFormat *fmt, uint32_t ncolor, VkFormat dfmt, VkFormat sfmt,
                     uint32_t w, uint32_t h);
int  uvki_set_depth_stencil(void *e, const struct umtl_set_depth_stencil *r);   /* 0.4 */
void uvki_arena_retire(struct uvk_slot *s, uint64_t value);         /* at commit/abandon of the open CB */
int  uvki_slot_m3_init(struct uvk_slot *s);
void uvki_slot_m3_fini(struct uvk_slot *s);                         /* after every submit of the slot completed */
void uvki_pent_unref(struct uvk_dev *d, struct pent *p);
void uvki_dev_m3_fini(struct uvk_dev *d);                           /* stops the pipeline worker, drops the pipeline
                                                                       cache and libraries */
int  uvki_warm_pipeline(struct uvk_slot *s);                         /* in a pass: one built-in pipeline draw */
/* h29: the first-draw warm-up. uvki_jw_draw (in a pass of s): md's pipeline built from its translation and drawn
   once, every buffer slot reading buf, 0x0 scissor; 0 drawn, 1 refused or skipped (why), <0 engine error */
int  uvki_jw_draw(struct uvk_slot *s, const struct umtl_pso_desc *md, const uint32_t *vs, uint32_t vs_len,
                  const uint32_t *fs, uint32_t fs_len, const char *meta, uint32_t meta_len, uint32_t pk,
                  struct umtl_obj *buf, uint64_t *build_ns, char *why, size_t cap);
int  uvki_host_buffer(struct uvk_dev *d, uint64_t size, VkBuffer *vk, VkDeviceMemory *mem, void **map,
                      uint64_t *addr);
int  uvki_pso_mem_room(struct uvk_dev *d, uint64_t extra_kib, long *vm_kib, uint64_t *lim_kib);   /* 1: a build fits under the workers' memory gate */
/* a translated render pipeline was made (pipeline worker): warm it if its fragment stage is large */
void uvki_jw_offer(struct uvk_dev *d, uint32_t pk, const char *ids, const struct umtl_pso_desc *md, const void *vs,
                   uint32_t vs_len, const void *fs, uint32_t fs_len, const char *meta, uint32_t meta_len);
void uvki_jw_first(struct uvk_dev *d, uint32_t pk, struct cbprof *c);   /* main thread: pk's first draw, in c */
void uvki_jw_real(struct uvk_dev *d, const struct cbprof *c, uint64_t exec_ns);   /* completion thread */
void uvki_room_release(struct uvk_dev *d, uint32_t kib);   /* h30: a command buffer's reservation (any thread) */
void uvki_room_ran(struct uvk_dev *d, const struct cbprof *c, uint64_t exec_ns);   /* h30 log, completion thread */
/* the recipe with the largest fragment stage of a VKREC blob (its index, -1: none); pointers into blob */
int  uvki_rec_largest(const uint8_t *blob, size_t len, struct umtl_pso_desc *md, const uint8_t **vs,
                      uint32_t *vs_len, const uint8_t **fs, uint32_t *fs_len, const char **meta,
                      uint32_t *meta_len);
/* 0.3 */
int  uvki_bindless_init(struct uvk_dev *d);                         /* at device creation (single-threaded) */
int  uvki_sampler_create(void *e, struct umtl_obj *o);
int  uvki_set_texture(void *e, uint32_t stage, uint32_t index, struct umtl_obj *tex);
int  uvki_set_sampler(void *e, uint32_t stage, uint32_t index, struct umtl_obj *smp);
int  uvki_draw_indexed(void *e, const struct umtl_draw_indexed_desc *d);
void uvki_res_destroy(struct uvk_slot *s, struct umtl_obj *o);       /* texture/sampler dies: unbind, free index */
void uvki_bidx_free(struct uvk_dev *d, struct garbage *g);          /* G_BIDX */
/* umtl_vk.c: a texture about to be sampled in the open pass: its layout and contents, ending and resuming the
   pass (attachments loaded) when that needs commands outside it */
int  uvki_tex_sample_prep(struct uvk_slot *s, struct umtl_obj *o);
void uvki_tex_wrote(struct uvk_slot *s, struct umtl_obj *o);        /* the open CB wrote it (shadow: download) */
/* 0.5: compute (umtl_vk_pso.c) */
int  uvki_compute_pso_create(void *e, struct umtl_obj *o, const struct umtl_compute_desc *d, struct umtl_resp_pso *rp);
int  uvki_set_compute_pso(void *e, struct umtl_obj *pso);
void uvki_cpass_begin(struct uvk_slot *s);                          /* compute pass encoder state: Metal defaults */
int  uvki_dispatch(void *e, const struct umtl_dispatch_desc *d);

/* h18: the queue-lock calls, timed (umtl_vk.c uvki_lw_end) */
static inline VkResult uvki_CreateImageView(struct uvk_dev *d, const VkImageViewCreateInfo *ci, VkImageView *v)
{
	uint64_t t0 = uvki_now_ns();
	VkResult r = vkCreateImageView(d->dev, ci, NULL, v);
	uvki_lw_end(d, LW_VIEW_NEW, t0);
#if UMTL_TEST_LIVE
	if (r == VK_SUCCESS)
		__atomic_add_fetch(&d->live_view, 1, __ATOMIC_RELAXED);
#endif
	return r;
}
static inline void uvki_DestroyImageView(struct uvk_dev *d, VkImageView v)
{
	uint64_t t0 = uvki_now_ns();
	vkDestroyImageView(d->dev, v, NULL);
	uvki_lw_end(d, LW_VIEW_DEL, t0);
#if UMTL_TEST_LIVE
	if (v)
		__atomic_sub_fetch(&d->live_view, 1, __ATOMIC_RELAXED);
#endif
}
static inline VkResult uvki_CreateSampler(struct uvk_dev *d, const VkSamplerCreateInfo *ci, VkSampler *sm)
{
	uint64_t t0 = uvki_now_ns();
	VkResult r = vkCreateSampler(d->dev, ci, NULL, sm);
	uvki_lw_end(d, LW_SMP_NEW, t0);
#if UMTL_TEST_LIVE
	if (r == VK_SUCCESS)
		__atomic_add_fetch(&d->live_smp, 1, __ATOMIC_RELAXED);
#endif
	return r;
}
static inline void uvki_DestroySampler(struct uvk_dev *d, VkSampler sm)   /* not timed: no queue lock seen */
{
	vkDestroySampler(d->dev, sm, NULL);
#if UMTL_TEST_LIVE
	if (sm)
		__atomic_sub_fetch(&d->live_smp, 1, __ATOMIC_RELAXED);
#endif
}
static inline void uvki_DestroyPipeline(struct uvk_dev *d, VkPipeline p)
{
	uint64_t t0 = uvki_now_ns();
	vkDestroyPipeline(d->dev, p, NULL);
	uvki_lw_end(d, LW_PIPE_DEL, t0);
	__atomic_add_fetch(&d->pipe_del, 1, __ATOMIC_RELAXED);   /* h26: for uvk_pipe_wake */
}

#endif
