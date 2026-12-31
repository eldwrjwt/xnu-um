/*
 * vkdirect M3: libraries, render pipelines translated AIR -> SPIR-V by the broker (umtl_xlat.c, metal2vulkan run as
 * a separate executable), the render encoder's state, and draws. 0.5: compute pipelines (one VkPipeline per
 * threadgroup size, specialized from one module) and dispatches.
 *
 * Sharing (DESIGN: perf and memory first-class): library bytes are copied once out of guest memory into a sealed
 * memfd and deduplicated by content across every slot of the VM; translated pipelines are cached per device by
 * (library, full descriptor) and shared by every slot, so WindowServer and each app pay for a SkyLight pipeline
 * once per VM. Buffers are read in place through device addresses (the translator's identity domains): no copy, no
 * descriptor. setVertexBytes/setFragmentBytes data goes to a per-slot arena (Metal copies those too).
 *
 * Safety: the pipeline description (meta JSON) says what each shader touches; a draw whose bound buffers do not
 * cover the bounded windows, whose addresses miss an alignment the shader assumes, that would let a shader write
 * guest memory imported read-only, or whose render pass does not match the pipeline, is skipped and counted
 * (draws_skipped), never run. Unbounded slots carry SlotBounds, which the translated code checks.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>
#include "umtl_vk_int.h"
#include "umtl_plan.h"
#include "umtl_xlat.h"

#define LIB_BUDGET   (256ull << 20)   /* library bytes kept per VM (deduplicated) */
#define PCACHE_MAX   256u             /* cached pipelines per VM */
#define ARENA_CHUNK  (64u << 10)
#define ARENA_MAX    256u             /* chunks per slot: 16 MiB of inline bytes in flight */
#define ARENA_ALIGN  256u
#define ZERO_BYTES   4096u
#define LOPT_MAX     49152u   /* the translator options of a pipeline's linked functions (its request is <= 64 KiB) */
#define FC_STR       160u     /* one constant as the translator's ID:TYPE:VALUE (fc_string: <= 124 bytes) */
/* the pipeline key: both functions' constants ("k=" lines), the links ("L=" lines) and their options, the vertex
   descriptor and the rest */
#define KEY_MAX      (2u * UMTL_MAX_FCONST * (FC_STR + 3u) + LOPT_MAX + UXL_MAX_LINKS * 560u + 16384u)
_Static_assert(UXL_MAX_CONSTS >= 2u * UMTL_MAX_FCONST, "a render pipeline's two functions' constants");
#define PENT_MAX_VAR 32u      /* threadgroup sizes one compute pipeline is specialized for */

struct elib {
	struct elib *next;
	uint64_t id, len, hash;
	int fd;                          /* sealed memfd: what the broker gets */
	const uint8_t *map;
	uint32_t refs;                   /* library objects + cached pipelines */
};

struct pent {
	struct pent *next;
	struct elib *lib;                /* holds a reference: the key names it */
	struct elib *llib[UXL_MAX_LINK_LIBS];   /* 0.6: the other libraries it links from (references; the key names
	                                           them by id, unique while held: libraries are shared by their bytes) */
	uint32_t nllib;
	char *key;
	uint32_t keylen;
	uint32_t refs;                   /* cache + PSO objects + deferred unrefs of in-flight CBs */
	int cached;                      /* in d->pcache */
	uint64_t used_ns;                /* h10, main thread: its last lookup, or when its last user let go */
	uint64_t bytes;                  /* h10: estimate, malloc in use grown across its VkPipeline build */
	int32_t status;                  /* 0, or the PSO's error (-45 refused, -5 translator failure) */
	char msg[224];
	uint64_t xlat_ns;
	struct uplan plan;
	VkPipeline pipe;
	VkPipelineLayout layout;
	VkDescriptorSetLayout dsl[4];
	uint32_t ndsl;
	VkFormat fmt[UMTL_MAX_COLOR];
	uint32_t ncolor;
	VkFormat dfmt, sfmt;             /* depth / stencil attachment formats (UNDEFINED: none) */
	uint32_t npush;
	struct { VkShaderStageFlags stages; uint32_t offset, size; } push[4];
	uint32_t topo_class;             /* 0 point 1 line 2 triangle */
	/* 0.5: a compute pipeline: its module, and one VkPipeline per workgroup size it ran at (specialization
	   constants of the plan; the first made with the pipeline, the others at the dispatch that needs them, never
	   evicted, at most PENT_MAX_VAR; built and read on the main thread once pending is clear) */
	int compute;
	uint32_t max_threads;            /* threads per threadgroup: the plan's maximum, or less if the guest asked */
	VkShaderModule kmod;
	uint32_t nvar;
	struct { uint32_t l[3]; VkPipeline pipe; } var[32];
	int var_full_logged;
	/* asynchronous build: while pending, only the worker touches the fields above key/lib (status .. topo_class);
	   the main thread reads them only after uvk_pso_poll cleared pending (the worker's mutex orders the writes) */
	int pending;
	uint32_t disk;                   /* the translation came from the broker's disk cache */
	struct waiter *waiters;          /* slots waiting for the answer (main thread) */
	/* h15: pipe belongs to vs when set (shared with every pipeline of the same key, vshare below), else to p; dx:
	   the state that is dynamic in pipe (DX_*), set from the values below whenever p is bound */
	struct vshare *vs;
	int shared;                      /* vs was there already: no VkPipeline built for p */
	uint32_t dx;
	VkBool32 ben[UMTL_MAX_COLOR], a2c, discard;
	VkColorBlendEquationEXT beq[UMTL_MAX_COLOR];
	VkColorComponentFlags wmask[UMTL_MAX_COLOR];
	char ids[96];                    /* h16: " k:.. v:.. f:.. m:.." prefixes of the share key and its parts (log) */
	uint32_t pk;                     /* h18: the p: hash of key (log, slow command buffers) */
	char fn[40];                     /* h18: its fragment function (or vertex / kernel) name, shortened */
	int drawn;                       /* h18: used by a draw or dispatch (main thread; vs->drawn when shared) */
	uint32_t stage_bytes;            /* h30: its largest SPIR-V stage (the worker sets it, like status) */
	int room_logged;                 /* h30: a first draw skipped for want of room was logged (main thread) */
	int prewarm;                     /* h16: a prewarm thread's scratch pipeline (only its shared VkPipeline stays) */
	uint64_t t_broker, t_build;      /* h16 log: the broker call (lock wait included), the build_* call alone */
};
#define DX_BLEND   1u               /* color blend enable + equation + write mask (EDS3) */
#define DX_A2C     2u                /* alpha-to-coverage enable (EDS3) */
#define DX_DISCARD 4u                /* rasterizer discard enable (Vulkan 1.3) */

/* h15: one VkPipeline for every render pipeline whose key agrees: SHA-256 over the SPIR-V of both stages, the
   translator's pipeline description (resources, vertex input, formats), the attachment formats and whatever of the
   Metal descriptor is not dynamic on this device (the blend state without dyn_blend, alpha-to-coverage without
   dyn_a2c). Made by the first worker that needs it; another one that needs it meanwhile waits for it (vs_cv).
   Under d->vs_lk; pipe is immutable once ready. */
struct vshare {
	struct vshare *next;
	uint8_t key[32];
	uint32_t refs;                   /* pipelines using it (the builder's included) */
	int ready;                       /* 0: being built */
	VkPipeline pipe;
	/* h16: an entry whose last pipeline went stays, idle, so that the same pipeline made again (the guest frees and
	   recreates its PSOs; the h10 trim frees unused ones) costs no VkPipeline build: at most VS_IDLE_MAX entries and
	   VS_IDLE_BYTES, each for VS_IDLE_AGE_NS, none while builds wait for memory, all when the VM's slots closed */
	uint64_t idle_ns;                /* refs 0: when it became idle */
	uint64_t bytes;                  /* its builder's estimate (pent bytes) */
	int pre;                         /* h16: made by the prewarm thread and not used yet */
	uint64_t build_ns;               /* h16: its VkPipeline build (eviction keeps the expensive ones) */
	int drawn;                       /* h18: used by a submitted draw (main thread) */
};
/* h16: recipes and prewarm (see "recipes and prewarm" below) */
#define PRE_MAX     16u
#define PRE_BYTES   (8u << 20)
#define PRE_MIN_NS  (20ull * 1000000ull)    /* cheaper builds are not worth a recipe (median build ~11 ms) */
#define PRE_SAVE_NS (120ull * 1000000000ull) /* at most one save per 2 minutes while the set changes */
#define PRE_MAGIC   "VKREC002"   /* keep UVK_REC_FORMAT (umtl_vk.h) equal to its digit */
struct rec_hdr { char magic[8]; uint32_t n, md_size, dx, pad; };
struct rec_ent { uint8_t key[32]; uint32_t vs_len, fs_len, meta_len, cost_us; };
struct rent {                        /* one recorded recipe: rec_ent + descriptor + SPIR-V + plan, 8-aligned parts */
	uint8_t key[32];
	uint64_t cost_ns;                /* its VkPipeline build */
	uint8_t *data;
	size_t len;
};
struct prewarm {
	pthread_mutex_t lk;              /* the recording (pipeline workers); started / sched_ok */
	pthread_cond_t cv;
	int started, sched_ok;           /* the thread ran and made itself SCHED_IDLE */
	char name[64];
	struct rent ent[PRE_MAX];        /* this boot's most expensive VkPipelines so far */
	uint32_t nent;
	size_t bytes;
	int dirty;                       /* the set changed since the last save */
	uint32_t saves;
	uint64_t saved_ns;
	uint8_t loaded[PRE_MAX][32];     /* the last boot's (a set equal to it is not saved again) */
	uint32_t max;                    /* recipes recorded (PRE_MAX; tests: XNU_UM_METALD_PRE_MAX) */
	uint32_t nloaded;
	uint8_t *blob;                   /* the last boot's recipes, the thread's until it ends */
	uint64_t blob_len;
	pthread_t thr;
	int thr_on;
	int stop;                        /* atomic */
	uint32_t built, skipped, failed; /* atomic: the thread writes, stats read */
	uint64_t ns;
	int done;
	/* h17: what each build cost and kept (the thread writes them before done; read after done) */
	struct { uint32_t cost_us, us, est_kib; int32_t anon_kib, pss_kib; int rc; } st[PRE_MAX];
	uint32_t nst;
	int detailed;                    /* uvk_pso_prewarm_detail reported it */
};
/* h17: 16 MiB (h16: 96 entries, 48 MiB). What it no longer holds is cheap (median ~11 ms) and is rebuilt. Prewarmed
   entries not used yet are outside the limit (h17b: PRE_IDLE_BYTES bounds them) but count in vs_idle_bytes, so while
   they exceed it no guest entry is kept idle. */
#define VS_IDLE_MAX    32u
#define VS_IDLE_BYTES  (16ull << 20)
#define VS_IDLE_AGE_NS (600ull * 1000000000ull)
/* h17: settle. SETTLE_NS with no new pipeline (login done, an app's burst done): the idle tier goes (the recipes
   stay on disk; they cost nothing resident) and, until a pipeline is made again, a VkPipeline whose last user went
   is destroyed at once, as before h16. Prewarmed entries not used yet stay until PRE_HOLD_NS after the start: a
   pause in the login must not throw away the build that would stall it. */
#define SETTLE_NS   ((uint64_t)UVK_PSO_SETTLE_S * 1000000000ull)
#define PRE_HOLD_NS (300ull * 1000000000ull)
#define PRE_IDLE_BYTES (40ull << 20)         /* h17b: prewarmed entries not used yet (estimate; ~16 recipes) */

struct waiter {
	struct waiter *next;
	struct uvk_slot *s;
	uint32_t cookie, handle;
	int joined;                      /* found the build already running (answered as cached) */
};

/* one translation + build, by value: nothing in it points into a slot's decoder state */
struct xjob {
	struct xjob *next;
	struct pent *p;                  /* holds a reference; NULL: a PREPARE of lib */
	struct elib *lib;                /* PREPARE: holds a reference */
	struct umtl_pso_desc md;         /* vfn/ffn cleared: the names are below */
	char *vfn, *ffn, *vd;
	char *cs;                        /* function constants: ncs NUL-terminated "ID:TYPE:VALUE" strings */
	uint32_t ncs;
	int lib_fd;
	uint64_t lib_len, lib_id;
	uint64_t xlat_ns;                /* the broker round trip */
	uint64_t t_sub;                  /* queued at (the answer reports queue + build time) */
	int compute;                     /* 0.5: vfn is a kernel (md is zero) */
	int stitched;                    /* 0.7: lib is a stitch spec (vfn its graph) */
	uint32_t max_threads;            /* its maxTotalThreadsPerThreadgroup request (0: none) */
	/* 0.6: linked functions: nlink "STAGE:LIST:NAME[=AS]" strings and the library of each (p's own or one of
	   p->llib: p holds them), the translator options (nlopt strings, in pairs) */
	uint32_t nlink, nlopt;
	char *lwhat, *lopt;
	struct elib *llink[UXL_MAX_LINKS];
};

/* h15: PW_THREADS workers (XNU_UM_METAL_WORKERS, 1..PW_MAX_THREADS, default 2) take jobs from one queue, so one
   slot's long build does not hold up the next one: translations still go to the broker one at a time (uxl_translate
   serializes them), the VkPipeline builds and disk-cache answers overlap. Memory: at most nthr builds' transient
   driver state at once. */
#define PW_THREADS     2u
#define PW_MAX_THREADS 4u
#define PW_HEADROOM_KIB (160u << 10)   /* room one more build needs (lavapipe: NIR + LLVM state, tens of MiB) */
struct pworker {
	pthread_t thr[PW_MAX_THREADS];
	uint32_t nthr;
	uint32_t active;                 /* jobs being worked on */
	/* memory gate (uvk_pso_mem_gate): a second job waits while VmData is within PW_HEADROOM of RLIMIT_DATA */
	long (*vmdata_kib)(void);
	uint64_t limit_kib;
	uint64_t gated;                  /* jobs that waited for it */
	pthread_mutex_t lk;
	pthread_cond_t cv;
	struct xjob *todo, **todo_tail, *done;
	int stop, efd;
	uint32_t queued;                 /* jobs not yet answered (bounded) */
};
#define PW_MAX_QUEUED 64u

/* ------------------------------------------------------------------ libraries */
static uint64_t hash64(const uint8_t *p, uint64_t n)
{
	uint64_t h = 0x9e3779b97f4a7c15ull ^ n;
	uint64_t i = 0;
	for (; i + 8 <= n; i += 8) {
		uint64_t w;
		memcpy(&w, p + i, 8);
		h = (h ^ w) * 0x100000001b3ull;
		h ^= h >> 29;
	}
	for (; i < n; i++)
		h = (h ^ p[i]) * 0x100000001b3ull;
	return h ^ (h >> 32);
}

static void lib_unref(struct uvk_dev *d, struct elib *l)
{
	if (!l || --l->refs)
		return;
	for (struct elib **pp = &d->libs; *pp; pp = &(*pp)->next)
		if (*pp == l) {
			*pp = l->next;
			break;
		}
	d->lib_bytes -= l->len;
	munmap((void *)l->map, l->len);
	close(l->fd);
	free(l);
}

static void pcache_trim(struct uvk_dev *d, uint32_t keep);
static void pre_stop(struct uvk_dev *d);
static void pre_free(struct uvk_dev *d);
static void rec_add(struct uvk_dev *d, const struct pent *p, uint64_t cost_ns, const struct umtl_pso_desc *md,
                    const void *vs, uint32_t vs_len, const void *fs, uint32_t fs_len, const char *meta,
                    uint32_t meta_len);
static void rec_save(struct uvk_dev *d, int force);
static void pw_stop(struct uvk_dev *d);

/* with the disk cache: let the worker hash a new library before its first pipeline needs the cache key */
static void lib_prepare(struct uvk_dev *d, struct elib *l);
static int lib_from_bytes(struct uvk_slot *s, const void *bytes, uint64_t len, struct elib **out);

int uvki_library_create(void *e, struct umtl_obj *o, const void *bytes, uint64_t len)
{
	struct uvk_slot *s = e;
	struct uvk_dev *d = s->d;
	o->eng = NULL;
	if (!d->xlat || !d->shader_ok)
		return 0;                    /* nothing could use it: PSO creation reports why */
	if (d->lib_bytes + len > LIB_BUDGET)
		pcache_trim(d, 0);           /* cached pipelines may be all that holds old libraries */
	if (d->lib_bytes + len > LIB_BUDGET) {
		/* not a slot error: the library exists without bytes, its pipelines answer "library not available"
		   (FALLBACK) and the rest of the slot's work goes on */
		static unsigned nlog;
		if (nlog++ < 8)
			fprintf(stderr, "metald: library of %llu bytes not kept: %llu of %llu MiB library bytes in use\n",
			        (unsigned long long)len, (unsigned long long)(d->lib_bytes >> 20),
			        (unsigned long long)(LIB_BUDGET >> 20));
		return 0;
	}
	struct elib *l = NULL;
	int rc = lib_from_bytes(s, bytes, len, &l);
	o->eng = l;
	return rc;
}

/* a sealed copy of bytes, shared with every library of the same bytes (a new one is prepared for the disk cache) */
static int lib_from_bytes(struct uvk_slot *s, const void *bytes, uint64_t len, struct elib **out)
{
	struct uvk_dev *d = s->d;
	int fd = memfd_create("umtl-lib", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0)
		return -DE_NOMEM;
	/* the one copy out of guest memory (the guest may rewrite its bytes at any time; only the copy is used) */
	const uint8_t *src = bytes;
	for (uint64_t done = 0; done < len;) {
		ssize_t w = write(fd, src + done, len - done);
		if (w <= 0) {
			close(fd);
			return -DE_NOMEM;
		}
		done += (uint64_t)w;
	}
	if (s->h.st)
		s->h.st->host_copy_bytes += len;
	if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL)) {
		close(fd);
		return -DE_NOMEM;
	}
	const uint8_t *map = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		close(fd);
		return -DE_NOMEM;
	}
	uint64_t h = hash64(map, len);
	for (struct elib *l = d->libs; l; l = l->next)
		if (l->len == len && l->hash == h && !memcmp(l->map, map, len)) {
			l->refs++;               /* same bytes as a library some slot already has */
			munmap((void *)map, len);
			close(fd);
			*out = l;
			return 0;
		}
	struct elib *l = calloc(1, sizeof(*l));
	if (!l) {
		munmap((void *)map, len);
		close(fd);
		return -DE_NOMEM;
	}
	l->id = ++d->next_lib_id;
	l->len = len;
	l->hash = h;
	l->fd = fd;
	l->map = map;
	l->refs = 1;
	l->next = d->libs;
	d->libs = l;
	d->lib_bytes += len;
	*out = l;
	lib_prepare(d, l);
	return 0;
}

int uvki_function_create(void *e, struct umtl_obj *o)
{
	(void)e;
	o->eng = NULL;                   /* the name lives in o; the translator resolves it at pipeline creation */
	return 0;
}

/* ------------------------------------------------------------------ 0.7 stitched libraries */
/* Per graph: the stitch spec the translator writes its kernel from (metal2vulkan --stitched, src/stitch.rs), kept as
   a library of its text (shared by bytes like any library: the pipeline cache keys on it), and the node functions
   the kernel links, one per NAME[=AS]. No guest bytes: the graphs are the decoder's copy, the functions live. */
struct egraph {
	struct elib *spec;               /* NULL: why */
	char why[224];
	uint32_t nf;                     /* distinct node functions: indices into o->st->fn */
	uint16_t *f;
};
struct estitch {
	uint32_t ngraph;
	struct egraph g[];
};

static void estitch_free(struct uvk_dev *d, struct estitch *es)
{
	if (!es)
		return;
	for (uint32_t i = 0; i < es->ngraph; i++) {
		lib_unref(d, es->g[i].spec);
		free(es->g[i].f);
	}
	free(es);
}

static int same_link_name(const struct umtl_obj *a, const struct umtl_obj *b)
{
	return !strcmp(a->name, b->name) && !a->as_name == !b->as_name && (!a->as_name || !strcmp(a->as_name, b->as_name));
}

/* one translation links one function per NAME[=AS]: two made differently cannot both be */
static int same_function(const struct umtl_obj *a, const struct umtl_obj *b)
{
	return a->lib->eng == b->lib->eng && a->nfc == b->nfc && (!a->nfc || !memcmp(a->fc, b->fc, a->nfc * sizeof(*a->fc))) &&
	       (a->fn_flags & UMTL_FN_SPECIALIZED) == (b->fn_flags & UMTL_FN_SPECIALIZED);
}

static int egraph_make(struct uvk_slot *s, const struct umtl_stitched *st, const struct umtl_sgraph *g,
                       struct egraph *eg)
{
	uint16_t map[UMTL_MAX_STITCH_FNS];
	memset(map, 0xff, sizeof(map));
	if (!(eg->f = calloc(g->nnode, sizeof(*eg->f))))
		return -DE_NOMEM;
	for (uint32_t k = 0; k < g->nnode; k++) {
		const struct umtl_stitch_node *n = &g->node[k];
		if (n->kind == UMTL_SNODE_EARLY_RETURN || map[n->fn] != 0xffff)
			continue;
		const struct umtl_obj *fn = st->fn[n->fn];
		uint32_t j = 0;
		while (j < eg->nf && !same_link_name(st->fn[eg->f[j]], fn))
			j++;
		if (j < eg->nf && !same_function(st->fn[eg->f[j]], fn) && !eg->why[0])
			snprintf(eg->why, sizeof(eg->why), "stitched graph %.40s: node functions %.60s from different "
			         "libraries or with different constants (planned)", g->name, fn->name);
		if (j == eg->nf)
			eg->f[eg->nf++] = n->fn;
		map[n->fn] = (uint16_t)j;
	}
	if (eg->why[0])
		return 0;
	size_t cap = 64 + strlen(g->name) + (size_t)eg->nf * (2 * UMTL_MAX_NAME + 24) + (size_t)g->nnode * 64 +
	             (size_t)g->narg * 24 + (size_t)g->ndep * 8, n = 0;
	char *t = malloc(cap);
	if (!t)
		return -DE_NOMEM;
#define SPUT(...) (n += (size_t)snprintf(t + n, cap - n, __VA_ARGS__))
	SPUT("xnu-um-stitch 1\ngraph %s %s\n", g->name, (g->flags & UMTL_STITCH_KERNEL) ? "kernel" : "visible");
	for (uint32_t i = 0; i < eg->nf; i++) {
		const struct umtl_obj *fn = st->fn[eg->f[i]];
		SPUT("fn %u %s%s%s\n", i, fn->name, fn->as_name ? "=" : "", fn->as_name ? fn->as_name : "");
	}
	static const char *const kn[4] = { "", "call", "return-if", "call-return" };
	for (uint32_t k = 0; k < g->nnode; k++) {
		const struct umtl_stitch_node *nd = &g->node[k];
		if (nd->kind == UMTL_SNODE_EARLY_RETURN)
			SPUT("node %u %s - ", k, kn[nd->kind]);
		else
			SPUT("node %u %s %u ", k, kn[nd->kind], map[nd->fn]);
		for (uint32_t i = 0; i < nd->nargs; i++) {
			const struct umtl_stitch_arg *a = &g->arg[nd->arg0 + i];
			const char *sep = i ? "," : "";
			switch (a->kind) {
			case UMTL_SARG_NODE: SPUT("%sn%u", sep, a->node); break;
			case UMTL_SARG_INPUT: SPUT("%sin%u", sep, a->index); break;
			case UMTL_SARG_BUFFER: SPUT("%sbuf%u", sep, a->index); break;
			case UMTL_SARG_BUFFER_ADDRESS:
				SPUT("%saddr%u+%llu%s", sep, a->index, (unsigned long long)a->offset,
				     (a->flags & UMTL_SARG_DEREF) ? "*" : "");
				break;
			case UMTL_SARG_TEXTURE: SPUT("%stex%u", sep, a->index); break;
			case UMTL_SARG_SAMPLER: SPUT("%ssmp%u", sep, a->index); break;
			case UMTL_SARG_IMAGEBLOCK: SPUT("%sib%u", sep, a->index); break;
			case UMTL_SARG_THREAD_POSITION_IN_GRID: SPUT("%stpig", sep); break;
			default: SPUT("%stptg", sep); break;
			}
		}
		SPUT("%s ", nd->nargs ? "" : "-");
		for (uint32_t i = 0; i < nd->ndeps; i++)
			SPUT("%s%u", i ? "," : "", g->dep[nd->dep0 + i]);
		SPUT("%s\n", nd->ndeps ? "" : "-");
	}
	if (g->output == UMTL_STITCH_NONE)
		SPUT("output none\n");
	else
		SPUT("output %u\n", g->output);
#undef SPUT
	int rc = 0;
	if (n >= cap)                    /* cannot happen (cap bounds every line); refuse rather than truncate */
		snprintf(eg->why, sizeof(eg->why), "stitched graph %.40s: spec too large", g->name);
	else
		rc = lib_from_bytes(s, t, n, &eg->spec);
	free(t);
	return rc;
}

int uvki_stitched_library_create(void *e, struct umtl_obj *o)
{
	struct uvk_slot *s = e;
	struct uvk_dev *d = s->d;
	const struct umtl_stitched *st = o->st;
	o->eng = NULL;
	if (!d->xlat || !d->shader_ok)
		return 0;                    /* PSO creation reports why */
	struct estitch *es = calloc(1, sizeof(*es) + st->ngraph * sizeof(es->g[0]));
	if (!es)
		return -DE_NOMEM;
	es->ngraph = st->ngraph;
	for (uint32_t i = 0; i < st->ngraph; i++) {
		int rc = egraph_make(s, st, &st->g[i], &es->g[i]);
		if (rc) {
			estitch_free(d, es);
			return rc;
		}
	}
	o->eng = es;
	return 0;
}

/* ------------------------------------------------------------------ pipeline cache */
/* h15: a shared VkPipeline: found (*found = 1, ready, referenced) or entered being built by the caller (*found = 0,
   publish or abandon it); NULL: out of memory (build without sharing). Waits while another thread builds it. */
/* h16: pre (the prewarm thread): an entry there already, built or being built, is *found = 2 and NULL (nothing to
   do); a guest pipeline does not wait for one the idle-priority prewarm builds (NULL: it builds its own) */
static struct vshare *vs_acquire(struct uvk_dev *d, const uint8_t key[32], int *found, int pre)
{
	pthread_mutex_lock(&d->vs_lk);
	for (;;) {
		struct vshare *v = d->vshare;
		while (v && memcmp(v->key, key, 32))
			v = v->next;
		if (v && pre) {
			pthread_mutex_unlock(&d->vs_lk);
			*found = 2;
			return NULL;
		}
		if (v && v->ready) {
			if (!v->refs++) {        /* h16: idle, kept: in use again */
				d->nvs_idle--;
				d->vs_idle_bytes -= v->bytes;
				v->idle_ns = 0;
				d->vs_revived++;
			}
			if (v->pre) {
				v->pre = 0;
				d->vs_pre_used++;
			}
			d->vs_shared++;
			pthread_mutex_unlock(&d->vs_lk);
			*found = 1;
			return v;
		}
		if (v && v->pre) {
			pthread_mutex_unlock(&d->vs_lk);
			*found = 0;
			return NULL;
		}
		if (v) {
			pthread_cond_wait(&d->vs_cv, &d->vs_lk);   /* built by another worker: its result, or our turn */
			continue;
		}
		v = calloc(1, sizeof(*v));
		if (v) {
			memcpy(v->key, key, 32);
			v->pre = pre;
			v->refs = 1;
			v->next = d->vshare;
			d->vshare = v;
			d->nvshare++;
		}
		pthread_mutex_unlock(&d->vs_lk);
		*found = 0;
		return v;
	}
}

static void vs_unlink(struct uvk_dev *d, struct vshare *v)
{
	for (struct vshare **pp = &d->vshare; *pp; pp = &(*pp)->next)
		if (*pp == v) {
			*pp = v->next;
			d->nvshare--;
			return;
		}
}

/* the builder: pipe made (VK_NULL_HANDLE: failed, the entry goes and a waiter builds it again) */
static void vs_publish(struct uvk_dev *d, struct vshare *v, VkPipeline pipe)
{
	pthread_mutex_lock(&d->vs_lk);
	if (pipe) {
		v->pipe = pipe;
		v->ready = 1;
		d->vs_built++;
	} else
		vs_unlink(d, v);
	pthread_cond_broadcast(&d->vs_cv);
	pthread_mutex_unlock(&d->vs_lk);
	if (!pipe)
		free(v);
}

/* h16, under vs_lk: unlink idle entries idle since before `before` (0: none for age), then the cheapest to build
   again (build_ns; ties: the oldest) while more than maxn or maxbytes stay idle; the caller destroys the returned list
   outside the lock. h17: a limit (maxn or maxbytes not 0) never takes a prewarmed entry not used yet (the prewarm
   bounds those itself; settle and age take them); 0, 0 (memory gate, no slot open, shutdown) takes everything. */
static struct vshare *vs_idle_take(struct uvk_dev *d, uint32_t maxn, uint64_t maxbytes, uint64_t before)
{
	struct vshare *dead = NULL;
	int keep_pre = maxn || maxbytes;
	for (;;) {
		struct vshare *old = NULL;
		for (struct vshare *v = d->vshare; v && !old; v = v->next)
			if (v->ready && !v->refs && v->idle_ns < before)
				old = v;
		if (!old && (d->nvs_idle > maxn || d->vs_idle_bytes > maxbytes))
			for (struct vshare *v = d->vshare; v; v = v->next)
				if (v->ready && !v->refs && !(keep_pre && v->pre) && (!old || v->build_ns < old->build_ns ||
				                             (v->build_ns == old->build_ns && v->idle_ns < old->idle_ns)))
					old = v;
		if (!old)
			return dead;
		vs_unlink(d, old);
		d->nvs_idle--;
		d->vs_idle_bytes -= old->bytes;
		d->vs_idle_dropped++;
		old->next = dead;
		dead = old;
	}
}

static void vs_destroy_list(struct uvk_dev *d, struct vshare *v)
{
	while (v) {
		struct vshare *n = v->next;
		uvki_DestroyPipeline(d, v->pipe);
		free(v);
		v = n;
	}
}

/* h16: drop kept idle VkPipelines (any thread: no command buffer uses an idle one) */
static void vs_idle_drop(struct uvk_dev *d, uint32_t maxn, uint64_t maxbytes, uint64_t before)
{
	pthread_mutex_lock(&d->vs_lk);
	struct vshare *dead = d->nvs_idle ? vs_idle_take(d, maxn, maxbytes, before) : NULL;
	pthread_mutex_unlock(&d->vs_lk);
	vs_destroy_list(d, dead);
}

/* a pipeline using v is gone (no command buffer uses it any more: every user's in-flight references were released
   first): the last one leaves the VkPipeline idle, kept within the VS_IDLE_* budget (h16; before, destroyed) */
static void vs_unref(struct uvk_dev *d, struct vshare *v)
{
	pthread_mutex_lock(&d->vs_lk);
	struct vshare *dead = NULL;
	if (--v->refs == 0 && !v->pre && __atomic_load_n(&d->vs_settled, __ATOMIC_RELAXED)) {
		vs_unlink(d, v);             /* h17: settled: not kept */
		d->vs_idle_dropped++;
		v->next = NULL;
		dead = v;
	} else if (v->refs == 0) {
		v->idle_ns = uvki_now_ns();
		d->nvs_idle++;
		d->vs_idle_bytes += v->bytes;
		dead = vs_idle_take(d, VS_IDLE_MAX, VS_IDLE_BYTES, 0);
	}
	pthread_mutex_unlock(&d->vs_lk);
	vs_destroy_list(d, dead);
}

/* h17: settle (metald's loop, uvk_pso_settle_due): the idle tier goes, but for prewarmed entries not used yet before
   PRE_HOLD_NS; until a pipeline is made again, none is kept */
uint64_t uvk_pso_settle_due(const struct uvk_dev *d)
{
	if (!d->share_on)
		return 0;
	if (__atomic_load_n(&d->pso_new, __ATOMIC_RELAXED) != d->settle_gen)
		return __atomic_load_n(&d->pso_last_new, __ATOMIC_RELAXED) + SETTLE_NS;
	return d->settle_pre_left ? d->pso_t0 + PRE_HOLD_NS : 0;
}

int uvk_pso_settle(struct uvk_dev *d, uint64_t now, uint64_t *bytes, uint32_t *pre_kept)
{
	uint64_t gen = __atomic_load_n(&d->pso_new, __ATOMIC_RELAXED);
	*bytes = 0;
	*pre_kept = 0;
	if (gen != d->settle_gen && now < __atomic_load_n(&d->pso_last_new, __ATOMIC_RELAXED) + SETTLE_NS)
		return -1;                   /* one was made meanwhile */
	int hold = now < d->pso_t0 + PRE_HOLD_NS;
	struct vshare *dead = NULL;
	uint32_t n = 0, kept = 0;
	pthread_mutex_lock(&d->vs_lk);
	__atomic_store_n(&d->vs_settled, 1, __ATOMIC_RELAXED);
	for (struct vshare **pp = &d->vshare; *pp;) {
		struct vshare *v = *pp;
		if (!v->ready || v->refs || (hold && v->pre)) {
			kept += v->ready && !v->refs;
			pp = &v->next;
			continue;
		}
		*pp = v->next;
		d->nvshare--;
		d->nvs_idle--;
		d->vs_idle_bytes -= v->bytes;
		d->vs_idle_dropped++;
		*bytes += v->bytes;
		n++;
		v->next = dead;
		dead = v;
	}
	pthread_mutex_unlock(&d->vs_lk);
	vs_destroy_list(d, dead);
	d->settle_gen = gen;
	if (__atomic_load_n(&d->pso_new, __ATOMIC_RELAXED) != gen)
		__atomic_store_n(&d->vs_settled, 0, __ATOMIC_RELAXED);   /* a build started meanwhile: not settled */
	d->settle_pre_left = kept;
	d->settles++;
	d->settle_dropped += n;
	*pre_kept = kept;
	return (int)n;
}

static void pent_free(struct uvk_dev *d, struct pent *p)
{
	if (p->vs)
		vs_unref(d, p->vs);
	else if (p->pipe)
		uvki_DestroyPipeline(d, p->pipe);
	for (uint32_t i = 0; i < p->nvar; i++)
		uvki_DestroyPipeline(d, p->var[i].pipe);
	if (p->kmod)
		vkDestroyShaderModule(d->dev, p->kmod, NULL);
	if (p->layout)
		vkDestroyPipelineLayout(d->dev, p->layout, NULL);
	for (uint32_t i = 0; i < p->ndsl; i++)
		if (p->dsl[i])
			vkDestroyDescriptorSetLayout(d->dev, p->dsl[i], NULL);
	lib_unref(d, p->lib);
	for (uint32_t i = 0; i < p->nllib; i++)
		lib_unref(d, p->llib[i]);
	free(p->key);
	free(p);
}

/* a cached pipeline whose last user let go: only the cache holds it now (main thread) */
static void pc_now_unref(struct uvk_dev *d, struct pent *p)
{
	uint64_t now = uvki_now_ns();
	p->used_ns = now;
	d->npc_unref++;
	d->pc_unref_bytes += p->bytes;
	uint64_t due = (d->pc_max_unref && d->npc_unref > d->pc_max_unref) ||
	               (d->pc_cap_bytes && d->pc_unref_bytes > d->pc_cap_bytes) ? now :
	               d->pc_max_age_ns ? now + d->pc_max_age_ns : 0;
	if (due && (!d->pc_due || due < d->pc_due))
		d->pc_due = due;
}

void uvki_pent_unref(struct uvk_dev *d, struct pent *p)
{
	if (!p)
		return;
	if (--p->refs == 0)
		pent_free(d, p);   /* every user is gone, in-flight ones included (their unrefs were deferred) */
	else if (p->refs == 1 && p->cached && !p->pending)
		pc_now_unref(d, p);
}

/* a lookup found p: it is in use again */
static void pc_use(struct uvk_dev *d, struct pent *p)
{
	if (p->refs == 1 && d->npc_unref) {
		d->npc_unref--;
		d->pc_unref_bytes -= d->pc_unref_bytes > p->bytes ? p->bytes : d->pc_unref_bytes;
	}
	p->used_ns = uvki_now_ns();
}

static void pcache_unlink(struct uvk_dev *d, struct pent *p)
{
	for (struct pent **pp = &d->pcache; *pp; pp = &(*pp)->next)
		if (*pp == p) {
			*pp = p->next;
			d->npcache--;
			p->cached = 0;
			if (p->refs == 1 && d->npc_unref) {
				d->npc_unref--;
				d->pc_unref_bytes -= d->pc_unref_bytes > p->bytes ? p->bytes : d->pc_unref_bytes;
			}
			uvki_pent_unref(d, p);
			return;
		}
}

/* drop cached pipelines no PSO object uses (least recently used first) until at most keep remain */
static void pcache_trim(struct uvk_dev *d, uint32_t keep)
{
	while (d->npcache > keep) {
		struct pent *victim = NULL;
		for (struct pent *p = d->pcache; p; p = p->next)
			if (p->refs == 1)
				victim = p;          /* the list is MRU first: the last match is the LRU one */
		if (!victim)
			return;
		pcache_unlink(d, victim);
	}
}

/* drop every cached pipeline no PSO object or in-flight CB holds (metald: after the VM's last slot stayed closed for
   a while); the translations stay in the disk cache, so a later app pays only the VkPipeline build */
uint32_t uvk_pso_evict_unused(struct uvk_dev *d)
{
	uint32_t n0 = d->npcache;
	for (struct pent *p = d->pcache; p; p = p->next)
		if (p->refs == 1)
			d->pc_trimmed_bytes += p->bytes;
	pcache_trim(d, 0);
	vs_idle_drop(d, 0, 0, 0);
	d->pc_trimmed += n0 - d->npcache;
	d->pc_due = 0;
	return n0 - d->npcache;
}

void uvk_pso_trim_policy(struct uvk_dev *d, uint64_t max_age_ns, uint32_t max_unref)
{
	d->pc_max_age_ns = max_age_ns;
	d->pc_max_unref = max_unref;
	d->pc_due = d->npc_unref ? uvki_now_ns() : 0;   /* re-evaluate what is cached under the new limits */
}

uint64_t uvk_pso_trim_due(const struct uvk_dev *d) { return d->pc_due; }

void uvk_pso_cap_policy(struct uvk_dev *d, uint64_t cap_bytes)
{
	d->pc_cap_bytes = cap_bytes;
	if (d->npc_unref)
		d->pc_due = uvki_now_ns();   /* re-evaluate what is cached under the new limit */
}

static uint64_t vs_idle_bytes_now(struct uvk_dev *d)
{
	pthread_mutex_lock(&d->vs_lk);
	uint64_t b = d->vs_idle_bytes;
	pthread_mutex_unlock(&d->vs_lk);
	return b;
}

/* free the unreferenced pipelines unused for pc_max_age_ns, then the least recently used ones beyond pc_max_unref;
   set pc_due to when the oldest one left expires. A walk of at most PCACHE_MAX entries, run when pc_due passed. */
uint32_t uvk_pso_trim(struct uvk_dev *d, uint64_t now)
{
	uint32_t freed = 0, unref = 0;
	uint64_t ubytes = 0;
	for (struct pent **pp = &d->pcache; *pp;) {
		struct pent *p = *pp;
		if (p->refs == 1 && !p->pending && d->pc_max_age_ns && now >= p->used_ns + d->pc_max_age_ns) {
			d->pc_trimmed_bytes += p->bytes;
			freed++;
			pcache_unlink(d, p);     /* *pp is p->next now */
			continue;
		}
		unref += p->refs == 1 && !p->pending;
		ubytes += p->refs == 1 && !p->pending ? p->bytes : 0;
		pp = &p->next;
	}
	d->npc_unref = unref;            /* recounted: the incremental count only schedules the next run */
	d->pc_unref_bytes = ubytes;
	while (d->pc_max_unref && d->npc_unref > d->pc_max_unref) {
		struct pent *victim = NULL;
		for (struct pent *p = d->pcache; p; p = p->next)
			if (p->refs == 1 && !p->pending)
				victim = p;          /* MRU first: the last match is the least recently used */
		if (!victim)
			break;
		d->pc_trimmed_bytes += victim->bytes;
		freed++;
		pcache_unlink(d, victim);
	}
	/* h26: the byte cap: unreferenced ones, least recently used first, while they and the idle VkPipelines are
	   estimated above it; then the idle ones (freeing a pipeline may leave its shared VkPipeline idle) */
	if (d->pc_cap_bytes) {
		uint64_t ib0 = vs_idle_bytes_now(d);
		uint64_t room = d->pc_cap_bytes > ib0 ? d->pc_cap_bytes - ib0 : 0;
		while (d->pc_unref_bytes > room) {
			struct pent *victim = NULL;
			for (struct pent *p = d->pcache; p; p = p->next)
				if (p->refs == 1 && !p->pending)
					victim = p;      /* MRU first: the last match is the least recently used */
			if (!victim)
				break;
			d->pc_trimmed_bytes += victim->bytes;
			d->pc_capped++;
			freed++;
			pcache_unlink(d, victim);   /* keeps npc_unref and pc_unref_bytes */
		}
		uint64_t ib = vs_idle_bytes_now(d);
		if (ib && d->pc_unref_bytes + ib > d->pc_cap_bytes)
			vs_idle_drop(d, VS_IDLE_MAX, d->pc_cap_bytes > d->pc_unref_bytes ?
			             d->pc_cap_bytes - d->pc_unref_bytes : 0, 0);
	}
	d->pc_trimmed += freed;
	if (now > VS_IDLE_AGE_NS)
		vs_idle_drop(d, VS_IDLE_MAX, VS_IDLE_BYTES, now - VS_IDLE_AGE_NS);
	uint64_t due = 0;
	if (d->pc_max_age_ns)
		for (struct pent *p = d->pcache; p; p = p->next)
			if (p->refs == 1 && !p->pending && (!due || p->used_ns + d->pc_max_age_ns < due))
				due = p->used_ns + d->pc_max_age_ns;
	d->pc_due = due;
	return freed;
}

void uvk_pso_stats(const struct uvk_dev *d, uint64_t now, struct uvk_pso_stats *st)
{
	memset(st, 0, sizeof(*st));
	for (const struct pent *p = d->pcache; p; p = p->next) {
		st->entries++;
		if (p->pending) {
			st->pending++;
			continue;
		}
		st->bytes += p->bytes;
		if (p->refs == 1) {
			st->unref++;
			st->unref_bytes += p->bytes;
			if (now > p->used_ns && now - p->used_ns > st->oldest_unref_ns)
				st->oldest_unref_ns = now - p->used_ns;
		}
	}
	st->trimmed = d->pc_trimmed;
	st->trimmed_bytes = d->pc_trimmed_bytes;
	st->capped = d->pc_capped;
	st->cap_bytes = d->pc_cap_bytes;
	st->wakes = d->wakes;
	pthread_mutex_lock((pthread_mutex_t *)&d->vs_lk);
	st->vk_live = d->nvshare;
	st->vk_built = d->vs_built;
	st->vk_shared = d->vs_shared;
	st->vk_idle = d->nvs_idle;
	st->vk_idle_bytes = d->vs_idle_bytes;
	st->vk_revived = d->vs_revived;
	st->vk_idle_dropped = d->vs_idle_dropped;
	st->pre_used = d->vs_pre_used;
	pthread_mutex_unlock((pthread_mutex_t *)&d->vs_lk);
	struct prewarm *r = d->pre;
	if (r) {
		st->pre_loaded = r->nloaded;
		st->pre_built = __atomic_load_n(&r->built, __ATOMIC_RELAXED);
		st->pre_skipped = __atomic_load_n(&r->skipped, __ATOMIC_RELAXED);
		st->pre_failed = __atomic_load_n(&r->failed, __ATOMIC_RELAXED);
		st->pre_done = __atomic_load_n(&r->done, __ATOMIC_ACQUIRE);
		st->pre_ns = __atomic_load_n(&r->ns, __ATOMIC_RELAXED);
		pthread_mutex_lock(&r->lk);
		st->rec_n = r->nent;
		st->rec_saved = (int)r->saves;
		pthread_mutex_unlock(&r->lk);
	}
	st->settles = d->settles;
	st->settled = (uint32_t)__atomic_load_n(&d->vs_settled, __ATOMIC_RELAXED);
	st->settle_dropped = d->settle_dropped;
}

void uvki_dev_m3_fini(struct uvk_dev *d)
{
	pw_stop(d);
	pre_stop(d);
	if (d->bl_dsl)
		vkDestroyDescriptorSetLayout(d->dev, d->bl_dsl, NULL);
	for (int i = 0; i < 3; i++)
		if (d->bl_def[i])
			uvki_DestroySampler(d, d->bl_def[i]);
	d->bl_dsl = VK_NULL_HANDLE;
	if (d->vkpc)
		vkDestroyPipelineCache(d->dev, d->vkpc, NULL);
	d->vkpc = VK_NULL_HANDLE;
	while (d->pcache)
		pcache_unlink(d, d->pcache);
	vs_idle_drop(d, 0, 0, 0);
	pre_free(d);
	/* libraries still referenced here belong to objects of slots that were never closed: free them anyway */
	while (d->libs) {
		struct elib *l = d->libs;
		l->refs = 1;
		lib_unref(d, l);
	}
}

/* ------------------------------------------------------------------ pipeline construction */
static VkBlendFactor blend_factor(uint8_t m) { return (VkBlendFactor)(m == 0 ? 0 : m == 1 ? 1 : m == 2 ? 2 : m == 3 ? 3 :
	m == 4 ? 6 : m == 5 ? 7 : m == 6 ? 4 : m == 7 ? 5 : m == 8 ? 8 : m == 9 ? 9 : m == 10 ? 14 : m == 11 ? 10 :
	m == 12 ? 11 : m == 13 ? 12 : m == 14 ? 13 : m == 15 ? 15 : m == 16 ? 16 : m == 17 ? 17 : 18); }

static VkColorComponentFlags metal_mask(uint8_t m)
{
	if (m & 0x10)
		m = 0xf;                     /* MTL4 "unspecialized": all channels */
	return ((m & 8) ? VK_COLOR_COMPONENT_R_BIT : 0) | ((m & 4) ? VK_COLOR_COMPONENT_G_BIT : 0) |
	       ((m & 2) ? VK_COLOR_COMPONENT_B_BIT : 0) | ((m & 1) ? VK_COLOR_COMPONENT_A_BIT : 0);
}

/* Metal restarts every indexed draw at the all-ones index (0xffff, 0xffffffff), strips and lists alike, and has no
   switch to turn that off (without restart, 0xffff reaches the vertex shader as vertex id 65535); Vulkan lists only
   restart with primitiveTopologyListRestart. Restart does nothing to non-indexed draws. */
static VkBool32 restart_for(const struct uvk_dev *d, VkPrimitiveTopology t)
{
	return t == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || t == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP || d->list_restart;
}

static uint32_t topo_class(uint32_t vk)
{
	return vk == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ? 0 : vk <= VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ? 1 : 2;
}

static int dyn_has(const struct uplan *pl, VkDynamicState st)
{
	for (uint32_t i = 0; i < pl->ndyn; i++)
		if (pl->dyn[i] == (uint32_t)st)
			return 1;
	return 0;
}

#define BFAIL(...) do { snprintf(why, cap, __VA_ARGS__); goto fail; } while (0)

/* the pipeline layout of p->plan (render or compute): push-constant ranges and the fields in them, set 1 */
static int build_layout(struct uvk_dev *d, struct pent *p, char *why, unsigned cap)
{
	const struct uplan *pl = &p->plan;
	int rc = -DE_NOTSUP;
	/* push constants: ranges that overlap must coincide (one push per range then satisfies Vulkan's rules) */
	p->npush = 0;
	for (uint32_t i = 0; i < pl->npush; i++) {
		uint32_t k;
		for (k = 0; k < p->npush; k++) {
			uint32_t a0 = p->push[k].offset, a1 = a0 + p->push[k].size;
			uint32_t b0 = pl->push[i].offset, b1 = b0 + pl->push[i].size;
			if (a0 < b1 && b0 < a1) {
				if (a0 != b0 || a1 != b1)
					BFAIL("partially overlapping push-constant ranges");
				p->push[k].stages |= pl->push[i].stages;
				break;
			}
		}
		if (k == p->npush) {
			p->push[k].stages = pl->push[i].stages;
			p->push[k].offset = pl->push[i].offset;
			p->push[k].size = pl->push[i].size;
			p->npush++;
		}
	}
	if (pl->push_bytes > d->lim.maxPushConstantsSize)
		BFAIL("push constants %u > device limit %u", pl->push_bytes, d->lim.maxPushConstantsSize);
	for (uint32_t i = 0; i < pl->nfields; i++) {
		const struct uplan_field *a = &pl->f[i];
		uint32_t lim = a->in_table ? pl->atab[a->push_stage] : pl->push_bytes;
		if ((a->size != 8 && a->size != 4 && !(a->kind == UPF_DISPATCH_REGION && a->size == 32)) ||
		    a->push_stage > 2 || a->offset + a->size > lim)
			BFAIL("push field %u: size %u at %u", i, a->size, a->offset);
		for (uint32_t j = 0; j < i; j++) {
			const struct uplan_field *b = &pl->f[j];
			if (a->in_table != b->in_table || (a->in_table && a->push_stage != b->push_stage))
				continue;            /* different blocks */
			if (a->offset < b->offset + b->size && b->offset < a->offset + a->size &&
			    (a->offset != b->offset || a->kind != b->kind || a->slot_stage != b->slot_stage ||
			     a->cs_words[0] != b->cs_words[0] || a->cs_words[1] != b->cs_words[1] ||
			     a->slot_index != b->slot_index))
				BFAIL("overlapping push fields");
		}
	}
	/* layout */
	rc = -DE_NOMEM;
	VkDescriptorSetLayoutCreateInfo dli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	if (pl->bindless && !d->bl_dsl)
		BFAIL("textures need set 1 arrays the device could not make (%s)", d->bl_why ? d->bl_why : "?");
	VkDescriptorSetLayout sets[4];
	for (p->ndsl = 0; p->ndsl < pl->nsets; p->ndsl++) {
		if (p->ndsl >= 4)
			BFAIL("descriptor set layout");
		if (pl->bindless && p->ndsl == 1) {
			sets[1] = d->bl_dsl;         /* the device's, shared: not owned by the pipeline */
			p->dsl[1] = VK_NULL_HANDLE;
			continue;
		}
		if (vkCreateDescriptorSetLayout(d->dev, &dli, NULL, &p->dsl[p->ndsl]) != VK_SUCCESS)
			BFAIL("descriptor set layout");
		sets[p->ndsl] = p->dsl[p->ndsl];
	}
	VkPushConstantRange pr[4];
	for (uint32_t i = 0; i < p->npush; i++)
		pr[i] = (VkPushConstantRange){ p->push[i].stages, p->push[i].offset, p->push[i].size };
	VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = p->ndsl,
		.pSetLayouts = sets, .pushConstantRangeCount = p->npush, .pPushConstantRanges = pr };
	if (vkCreatePipelineLayout(d->dev, &pli, NULL, &p->layout) != VK_SUCCESS)
		BFAIL("pipeline layout");
	rc = 0;
fail:
	return rc;
}

/* builds p->pipe from SPIR-V and p->plan; the Metal descriptor supplies what the plan does not (blend, formats) */
static int build_pipeline(struct uvk_dev *d, struct pent *p, const struct umtl_pso_desc *md, const uint32_t *vs,
                          uint32_t vs_len, const uint32_t *fs, uint32_t fs_len, const char *meta, uint32_t meta_len,
                          char *why, unsigned cap)
{
	const struct uplan *pl = &p->plan;
	VkShaderModule mod[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
	struct vshare *v = NULL;             /* h15: the shared VkPipeline this build makes for its key */
	int found = 0;
	int rc = -DE_NOTSUP;
	/* color attachments: Metal's formats, trailing unused trimmed; the translator's must agree */
	p->ncolor = 0;
	for (uint32_t i = 0; i < (md ? md->ncolor : pl->ncolor) && i < UMTL_MAX_COLOR; i++) {
		uint32_t mf = md ? md->color[i].pixel_format : 0;
		p->fmt[i] = md ? (mf ? uvki_vkfmt(mf) : VK_FORMAT_UNDEFINED) : (VkFormat)pl->color[i].format;
		if (md && mf && p->fmt[i] == VK_FORMAT_UNDEFINED)
			BFAIL("color attachment %u: pixel format %u not supported", i, mf);
		if (i < pl->ncolor && pl->color[i].format && pl->color[i].format != (uint32_t)p->fmt[i])
			BFAIL("color attachment %u: translator format %u, pipeline %u", i, pl->color[i].format, p->fmt[i]);
		if (p->fmt[i] != VK_FORMAT_UNDEFINED)
			p->ncolor = i + 1;
	}
	for (uint32_t i = p->ncolor; i < pl->ncolor; i++)
		if (pl->color[i].format)
			BFAIL("translator color attachment %u without a pipeline format", i);
	if (md && (md->flags & UMTL_PSO_ALPHA_TO_ONE))
		BFAIL("alphaToOne not implemented");
	/* depth/stencil attachments: Metal's formats; the translator chose the same Vulkan ones (its device profile is
	   this device's, umtl_xlat.c), and their state is dynamic (Metal sets it per encoder, not per pipeline) */
	p->dfmt = md ? (md->depth_format ? uvki_vkfmt(md->depth_format) : VK_FORMAT_UNDEFINED) :
	          (VkFormat)pl->depth_format;
	p->sfmt = md ? (md->stencil_format ? uvki_vkfmt(md->stencil_format) : VK_FORMAT_UNDEFINED) :
	          (VkFormat)pl->stencil_format;
	if (md && ((md->depth_format && !p->dfmt) || (md->stencil_format && !p->sfmt)))
		BFAIL("depth/stencil pixel format %u/%u not supported", md->depth_format, md->stencil_format);
	if ((uint32_t)p->dfmt != pl->depth_format || (uint32_t)p->sfmt != pl->stencil_format)
		BFAIL("depth/stencil: translator formats %u/%u, pipeline %u/%u", pl->depth_format, pl->stencil_format,
		      p->dfmt, p->sfmt);
	if (pl->writes_depth && !p->dfmt)
		BFAIL("fragment depth output without a depth attachment");
	if (p->dfmt || p->sfmt) {
		static const VkDynamicState need[] = { VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
			VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
			VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
			VK_DYNAMIC_STATE_STENCIL_REFERENCE };
		for (unsigned i = 0; i < sizeof(need) / sizeof(need[0]); i++)
			if (!dyn_has(pl, need[i]))
				BFAIL("depth/stencil state %u is not dynamic in the translated pipeline", (unsigned)need[i]);
	}
	rc = build_layout(d, p, why, cap);
	if (rc)
		goto fail;
	rc = -DE_NOTSUP;
	if (pl->nbind > d->lim.maxVertexInputBindings || pl->nattr > d->lim.maxVertexInputAttributes)
		BFAIL("vertex input beyond device limits");
	VkVertexInputBindingDescription vb[31];
	VkVertexInputAttributeDescription va[31];
	for (uint32_t i = 0; i < pl->nbind; i++) {
		if (pl->bind[i].stride > d->lim.maxVertexInputBindingStride || pl->bind[i].binding >= d->lim.maxVertexInputBindings)
			BFAIL("vertex binding %u beyond device limits", i);
		vb[i] = (VkVertexInputBindingDescription){ pl->bind[i].binding, pl->bind[i].stride,
			pl->bind[i].input_rate ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX };
	}
	for (uint32_t i = 0; i < pl->nattr; i++) {
		if (pl->attr[i].offset > d->lim.maxVertexInputAttributeOffset || pl->attr[i].location >= d->lim.maxVertexInputAttributes)
			BFAIL("vertex attribute %u beyond device limits", i);
		va[i] = (VkVertexInputAttributeDescription){ pl->attr[i].location, pl->attr[i].binding,
			(VkFormat)pl->attr[i].format, pl->attr[i].offset };
		VkFormatProperties fp;
		vkGetPhysicalDeviceFormatProperties(d->phys, va[i].format, &fp);
		if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT))
			BFAIL("vertex format %u not supported by the device", pl->attr[i].format);
	}
	/* h12: blending only where the format blends on this device: never for integer formats (Metal ignores blending
	   there, Vulkan forbids it), and not for a float format the device cannot blend; a request dropped is logged
	   once per format */
	int blend_ok[UMTL_MAX_COLOR];
	for (uint32_t i = 0; i < p->ncolor; i++) {
		blend_ok[i] = 0;
		if (p->fmt[i] == VK_FORMAT_UNDEFINED)
			continue;
		struct uvk_fmtp *fe = md ? uvki_fmtp(d, md->color[i].pixel_format) : uvki_fmtp_vk(d, p->fmt[i]);
		VkFormatFeatureFlags ft = fe ? fe->opt : 0;
		if (!fe) {
			VkFormatProperties fp;
			vkGetPhysicalDeviceFormatProperties(d->phys, p->fmt[i], &fp);
			ft = fp.optimalTilingFeatures;
		}
		/* h13: with the Metal format known, the same bits the guest got in RESP_FORMATS (uvki_fmt_caps) */
		const uint8_t caps = md ? uvki_fmt_caps(d, md->color[i].pixel_format) : 0;
		if (md ? !(caps & UMTL_FMT_RENDER) : !(ft & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
			BFAIL("color format %u not renderable on the device", p->fmt[i]);
		blend_ok[i] = md ? (caps & UMTL_FMT_BLEND) != 0 : (ft & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
		if (md && md->color[i].blend && !blend_ok[i] &&
		    (!fe || !(__atomic_fetch_or(&fe->logged, 4u, __ATOMIC_RELAXED) & 4u))) {
			const char *n = uxl_pixel_format_name(md->color[i].pixel_format);
			fprintf(stderr, "metald: pipeline asks for blending on color attachment %u, MTLPixelFormat%s (%u), which "
			        "%s: blending off for it\n", i, n ? n : "?", md->color[i].pixel_format,
			        uvki_fmt_class(md->color[i].pixel_format) ? "is an integer format (Metal ignores blending there)" :
			        "this device cannot blend");
		}
	}
	rc = -DE_NOMEM;
	/* blend: in the pipeline, or (dyn_blend) in p, set when it is bound */
	VkPipelineColorBlendAttachmentState cb[UMTL_MAX_COLOR];
	memset(cb, 0, sizeof(cb));
	for (uint32_t i = 0; i < p->ncolor; i++) {
		VkColorComponentFlags m = md ? metal_mask(md->color[i].write_mask) : 0xf;
		if (i < pl->ncolor)
			m &= pl->color[i].write_mask;
		cb[i].colorWriteMask = m;
		cb[i].srcColorBlendFactor = cb[i].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		if (md && md->color[i].blend && blend_ok[i]) {
			const struct umtl_color_blend *c = &md->color[i];
			if (c->src_rgb >= 15 || c->dst_rgb >= 15 || c->src_alpha >= 15 || c->dst_alpha >= 15)
				BFAIL("dual-source blending not implemented");
			cb[i].blendEnable = VK_TRUE;
			cb[i].srcColorBlendFactor = blend_factor(c->src_rgb);
			cb[i].dstColorBlendFactor = blend_factor(c->dst_rgb);
			cb[i].srcAlphaBlendFactor = blend_factor(c->src_alpha);
			cb[i].dstAlphaBlendFactor = blend_factor(c->dst_alpha);
			cb[i].colorBlendOp = (VkBlendOp)c->rgb_op;       /* MTLBlendOperation 0..4 = VkBlendOp 0..4 */
			cb[i].alphaBlendOp = (VkBlendOp)c->alpha_op;
		}
		p->ben[i] = cb[i].blendEnable;
		p->beq[i] = (VkColorBlendEquationEXT){ cb[i].srcColorBlendFactor, cb[i].dstColorBlendFactor,
			cb[i].colorBlendOp, cb[i].srcAlphaBlendFactor, cb[i].dstAlphaBlendFactor, cb[i].alphaBlendOp };
		p->wmask[i] = m;
	}
	p->a2c = md && (md->flags & UMTL_PSO_ALPHA_TO_COVERAGE);
	p->discard = md && (md->flags & UMTL_PSO_NO_RASTER);
	p->dx = (d->dyn_blend ? DX_BLEND : 0) | (d->dyn_a2c ? DX_A2C : 0) | (d->share_on ? DX_DISCARD : 0);
	/* h15: the shared VkPipeline of this key, if there is one (translated pipelines only: meta is the plan's text) */
	if (d->share_on && meta) {
		struct { uint32_t ncolor, dfmt, sfmt, flags, dx, a2c; VkFormat fmt[UMTL_MAX_COLOR];
		         VkPipelineColorBlendAttachmentState cb[UMTL_MAX_COLOR]; uint8_t sum[3][32]; } k;
		memset(&k, 0, sizeof(k));
		k.ncolor = p->ncolor;
		k.dfmt = (uint32_t)p->dfmt;
		k.sfmt = (uint32_t)p->sfmt;
		k.flags = md ? md->flags & ~(UMTL_PSO_ALPHA_TO_COVERAGE | UMTL_PSO_NO_RASTER) : 0;
		k.dx = p->dx;
		k.a2c = (p->dx & DX_A2C) ? 0 : p->a2c;
		memcpy(k.fmt, p->fmt, sizeof(k.fmt));
		if (!(p->dx & DX_BLEND))
			memcpy(k.cb, cb, sizeof(k.cb));
		uxl_sha256(vs, vs_len, k.sum[0]);
		uxl_sha256(fs, fs ? fs_len : 0, k.sum[1]);
		uxl_sha256(meta, meta_len, k.sum[2]);
		uint8_t key[32];
		uxl_sha256(&k, sizeof(k), key);
		snprintf(p->ids, sizeof(p->ids), " k:%02x%02x%02x%02x v:%02x%02x%02x%02x f:%02x%02x%02x%02x m:%02x%02x%02x%02x",
		         key[0], key[1], key[2], key[3], k.sum[0][0], k.sum[0][1], k.sum[0][2], k.sum[0][3], k.sum[1][0],
		         k.sum[1][1], k.sum[1][2], k.sum[1][3], k.sum[2][0], k.sum[2][1], k.sum[2][2], k.sum[2][3]);
		/* h16 diagnostics: the plan's resources / vertex input / the rest (topology, formats, dynamic states, entries)
		   and the Metal-side formats and flags, to tell which part separates pipelines of the same SPIR-V */
		const uint8_t *pb = (const uint8_t *)pl;
		size_t o_vi = offsetof(struct uplan, nbind), o_ot = offsetof(struct uplan, topology);
		size_t l = strlen(p->ids);
		snprintf(p->ids + l, sizeof(p->ids) - l, " rs:%08x vi:%08x ot:%08x mf:%08x",
		         (uint32_t)hash64(pb, o_vi), (uint32_t)hash64(pb + o_vi, o_ot - o_vi),
		         (uint32_t)hash64(pb + o_ot, sizeof(*pl) - o_ot),
		         (uint32_t)hash64((const uint8_t *)&k, offsetof(__typeof__(k), cb)));
		v = vs_acquire(d, key, &found, p->prewarm);
		if (found == 2)
			return 1;                /* h16, prewarm: there already */
		if (!v && p->prewarm)
			BFAIL("out of memory");
		if (found) {
			p->vs = v;
			p->pipe = v->pipe;
			p->shared = 1;
			p->topo_class = topo_class(pl->topology);
			return 0;
		}
	}
	/* stages */
	VkPipelineShaderStageCreateInfo st[2];
	uint32_t nst = 0;
	const uint32_t *code[2] = { vs, fs };
	uint32_t clen[2] = { vs_len, fs_len };
	for (int i = 0; i < 2; i++) {
		if (i == 1 && !pl->has_frag)
			break;
		VkShaderModuleCreateInfo mi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = clen[i],
		                                .pCode = code[i] };
		if (!code[i] || !clen[i] || vkCreateShaderModule(d->dev, &mi, NULL, &mod[i]) != VK_SUCCESS)
			BFAIL("shader module (%s)", i ? "fragment" : "vertex");
		st[nst++] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, .module = mod[i],
			.pName = pl->entry[i] };
	}
	VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
		.vertexBindingDescriptionCount = pl->nbind, .pVertexBindingDescriptions = vb,
		.vertexAttributeDescriptionCount = pl->nattr, .pVertexAttributeDescriptions = va };
	VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology = (VkPrimitiveTopology)pl->topology,
		.primitiveRestartEnable = !dyn_has(pl, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE) &&
		                          restart_for(d, (VkPrimitiveTopology)pl->topology) };
	VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
		.viewportCount = 1, .scissorCount = 1 };
	VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
		.rasterizerDiscardEnable = p->discard, .polygonMode = VK_POLYGON_MODE_FILL,
		.cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1.0f };
	VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
		.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT, .alphaToCoverageEnable = p->a2c };
	VkPipelineDepthStencilStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
		.depthCompareOp = VK_COMPARE_OP_ALWAYS };
	VkPipelineColorBlendStateCreateInfo cbs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
		.attachmentCount = p->ncolor, .pAttachments = cb };
	VkDynamicState dyn[UP_MAX_DYN + 5];
	uint32_t ndyn = 0;
	for (uint32_t i = 0; i < pl->ndyn; i++)
		dyn[ndyn++] = (VkDynamicState)pl->dyn[i];
	if (p->dx & DX_BLEND) {
		dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT;
		dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT;
		dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT;
	}
	if (p->dx & DX_A2C)
		dyn[ndyn++] = VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT;
	if (p->dx & DX_DISCARD)
		dyn[ndyn++] = VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE;
	VkPipelineDynamicStateCreateInfo dsi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
		.dynamicStateCount = ndyn, .pDynamicStates = dyn };
	VkPipelineRenderingCreateInfo ri = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
		.colorAttachmentCount = p->ncolor, .pColorAttachmentFormats = p->fmt, .depthAttachmentFormat = p->dfmt,
		.stencilAttachmentFormat = p->sfmt };
	VkGraphicsPipelineCreateInfo gi = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
		.stageCount = nst, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
		.pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
		.pColorBlendState = &cbs, .pDynamicState = &dsi, .layout = p->layout };
	VkResult vr = vkCreateGraphicsPipelines(d->dev, d->vkpc, 1, &gi, NULL, &p->pipe);
	if (vr == VK_SUCCESS)
		__atomic_add_fetch(&d->vkpc_built, 1, __ATOMIC_RELAXED);
	if (vr != VK_SUCCESS) {
		p->pipe = VK_NULL_HANDLE;
		BFAIL("vkCreateGraphicsPipelines: %d", (int)vr);
	}
	p->topo_class = topo_class(pl->topology);
	rc = 0;
fail:
	for (int i = 0; i < 2; i++)
		if (mod[i])
			vkDestroyShaderModule(d->dev, mod[i], NULL);
	if (v) {                             /* h15: the one this key's other pipelines share (or, failed, nobody's) */
		vs_publish(d, v, rc ? VK_NULL_HANDLE : p->pipe);
		if (!rc)
			p->vs = v;
	}
	return rc;
}

/* ------------------------------------------------------------------ compute pipelines (0.5) */
/* The translator leaves the threadgroup size to specialization (lower/dispatch.rs: LocalSize, WorkgroupSize,
   FlatLocalSize, DeepThreadgroup as threadgroup_constants() gives them for a size). Every variant is made at
   MultiRegion 1: each region's DispatchRegion states Metal's nominal threadgroup size, so the same VkPipeline runs
   the interior of a grid and (at the size of what is left) its edges. */
#define DEEP_THREADGROUP 64u

static void tg_workgroup(const struct uplan *pl, const uint32_t l[3], uint32_t wg[3])
{
	int deep_key = 0;
	for (uint32_t i = 0; i < pl->nspec; i++)
		deep_key |= pl->spec[i].key == UPS_DEEP;
	if (deep_key && l[2] > DEEP_THREADGROUP) {
		wg[0] = l[0] * l[1] * l[2];
		wg[1] = wg[2] = 1;
	} else {
		memcpy(wg, l, 3 * sizeof(*wg));
	}
}

/* the VkPipeline of p at workgroup size l (made now if new); NULL with *why */
static VkPipeline variant_get(struct uvk_dev *d, struct pent *p, const uint32_t l[3], const char **why)
{
	for (uint32_t i = 0; i < p->nvar; i++)
		if (!memcmp(p->var[i].l, l, sizeof(p->var[i].l)))
			return p->var[i].pipe;
	const struct uplan *pl = &p->plan;
	uint32_t wg[3], n = l[0] * l[1] * l[2];
	tg_workgroup(pl, l, wg);
	if (n > d->lim.maxComputeWorkGroupInvocations || wg[0] > d->lim.maxComputeWorkGroupSize[0] ||
	    wg[1] > d->lim.maxComputeWorkGroupSize[1] || wg[2] > d->lim.maxComputeWorkGroupSize[2]) {
		*why = "threadgroup size beyond the device's workgroup limits";
		return VK_NULL_HANDLE;
	}
	if (p->nvar == PENT_MAX_VAR) {
		if (!p->var_full_logged++)
			fprintf(stderr, "metald: compute pipeline %.40s: %u threadgroup sizes made, %ux%ux%u refused\n",
			        pl->entry[2], PENT_MAX_VAR, l[0], l[1], l[2]);
		*why = "too many threadgroup sizes for one compute pipeline";
		return VK_NULL_HANDLE;
	}
	uint32_t val[UP_MAX_SPEC];
	VkSpecializationMapEntry me[UP_MAX_SPEC];
	for (uint32_t i = 0; i < pl->nspec; i++) {
		uint32_t k = pl->spec[i].key;
		val[i] = k <= UPS_LOCAL_Z ? l[k - UPS_LOCAL_X] : k <= UPS_WG_Z ? wg[k - UPS_WG_X] : k == UPS_FLAT ? n :
		         k == UPS_DEEP ? (uint32_t)(wg[0] != l[0]) : 1u;   /* UPS_MULTI_REGION */
		me[i] = (VkSpecializationMapEntry){ pl->spec[i].id, i * 4u, 4 };
	}
	VkSpecializationInfo si = { pl->nspec, me, pl->nspec * 4u, val };
	VkComputePipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
		           .module = p->kmod, .pName = pl->entry[2], .pSpecializationInfo = pl->nspec ? &si : NULL },
		.layout = p->layout };
	uint64_t t0 = uvki_now_ns();
	VkPipeline pipe;
	if (vkCreateComputePipelines(d->dev, d->vkpc, 1, &ci, NULL, &pipe) != VK_SUCCESS) {
		*why = "vkCreateComputePipelines failed";
		return VK_NULL_HANDLE;
	}
	__atomic_add_fetch(&d->vkpc_built, 1, __ATOMIC_RELAXED);
	if (p->nvar && getenv("METALD_VERBOSE"))
		fprintf(stderr, "metald: compute pipeline %.40s: threadgroup %ux%ux%u made at dispatch (%.2f ms, %u sizes)\n",
		        pl->entry[2], l[0], l[1], l[2], (double)(uvki_now_ns() - t0) / 1e6, p->nvar + 1);
	memcpy(p->var[p->nvar].l, l, sizeof(p->var[p->nvar].l));
	p->var[p->nvar++].pipe = pipe;
	return pipe;
}

/* p's layout, module and first variant (the pipeline worker, or the main thread without one) */
static int build_compute(struct uvk_dev *d, struct pent *p, const uint32_t *code, uint32_t len, uint32_t max_threads,
                         char *why, unsigned cap)
{
	const struct uplan *pl = &p->plan;
	int rc = build_layout(d, p, why, cap);
	if (rc)
		return rc;
	rc = -DE_NOTSUP;
	p->compute = 1;
	p->max_threads = max_threads && max_threads < pl->max_threads ? max_threads : pl->max_threads;
	if (p->max_threads > d->lim.maxComputeWorkGroupInvocations)
		p->max_threads = d->lim.maxComputeWorkGroupInvocations;
	if (pl->static_tg_mem > d->lim.maxComputeSharedMemorySize)
		BFAIL("threadgroup memory %u > device limit %u", pl->static_tg_mem, d->lim.maxComputeSharedMemorySize);
	VkShaderModuleCreateInfo mi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = len,
	                                .pCode = code };
	if (!code || !len || vkCreateShaderModule(d->dev, &mi, NULL, &p->kmod) != VK_SUCCESS) {
		p->kmod = VK_NULL_HANDLE;
		BFAIL("shader module (kernel)");
	}
	/* the first variant: one SIMD group wide (the size most kernels are dispatched at), or the constraint's */
	uint32_t l[3] = { pl->exec_width < p->max_threads ? pl->exec_width : p->max_threads, 1, 1 };
	if (pl->local_multiple && l[0] % pl->local_multiple)
		l[0] = pl->local_multiple;
	const char *vw = NULL;
	if (l[0] > p->max_threads || !variant_get(d, p, l, &vw))
		BFAIL("kernel at threadgroup %ux1x1: %s", l[0], vw ? vw : "beyond its maximum");
	rc = 0;
fail:
	return rc;
}

static const char *step_name(uint32_t f)
{
	static const char *const n[] = { "Constant", "PerVertex", "PerInstance", "PerPatch", "PerPatchControlPoint" };
	return f < 5 ? n[f] : NULL;
}

/* the translator's --vertex-descriptor JSON for a Metal vertex descriptor (keys: buffer / attribute indices) */
static int vertex_desc_json(const struct umtl_pso_desc *md, char *out, size_t cap, char *why, unsigned wcap)
{
	size_t n = 0;
#define PUT(...) do { int k_ = snprintf(out + n, cap - n, __VA_ARGS__); if (k_ < 0 || (size_t)k_ >= cap - n) \
	{ snprintf(why, wcap, "vertex descriptor too large"); return -1; } n += (size_t)k_; } while (0)
	PUT("{\"layouts\":{");
	for (uint32_t i = 0; i < md->nlayouts; i++)
		PUT("%s\"%u\":{\"stride\":%u,\"step_function\":\"%s\",\"step_rate\":%u}", i ? "," : "", md->layout[i].index,
		    md->layout[i].stride, step_name(md->layout[i].step_function), md->layout[i].step_rate);
	PUT("},\"attributes\":{");
	for (uint32_t i = 0; i < md->nattrs; i++) {
		const char *fn = uxl_vertex_format_name(md->attr[i].format);
		if (!fn) {
			snprintf(why, wcap, "vertex format %u has no translator name", md->attr[i].format);
			return -1;
		}
		PUT("%s\"%u\":{\"format\":\"%s\",\"offset\":%u,\"buffer_index\":%u}", i ? "," : "", md->attr[i].index, fn,
		    md->attr[i].offset, md->attr[i].buffer_index);
	}
	PUT("}}");
#undef PUT
	return 0;
}

/* translate (broker) and build: the worker thread, or the main thread without one. Writes only p's build fields. */
/* h30: room under RLIMIT_DATA before a build. A stage of at least PW_BIG_STAGE_BYTES needs PW_BIG_ROOM_KIB (CA's
   generic fragment variant: VmData +255 MiB cold, aborts with 435 MiB of headroom, jwlim), any other build
   PW_SMALL_ROOM_KIB (a pipeline adds about 5 MiB, g38; h30b: 160 MiB refused small builds at VmData 643 of 800
   in g43). VmData is pessimistic (arena space freed by earlier builds counts as used, though the next build
   reuses some of it): a refusal is the last resort, after the idle VkPipelines went and the other builds finished
   (at most PW_ROOM_WAIT_MS). 0: build; -DE_NOMEM: refused, msg says why. */
#define PW_BIG_STAGE_BYTES (256u << 10)
#define PW_BIG_ROOM_KIB    (288u << 10)
#define PW_SMALL_ROOM_KIB  (48u << 10)
#define PW_ROOM_WAIT_MS    30000u
#define ROOM_RESV_NS       (60ull * 1000000000ull)
static int room_ok(const struct pworker *w, uint64_t need_kib, long *v)
{
	*v = w->vmdata_kib();
	return *v < 0 || (uint64_t)*v + need_kib <= w->limit_kib;
}

static int build_room(struct uvk_dev *d, uint32_t stage_bytes, char *msg, size_t cap)
{
	struct pworker *w = d->pw;
	if (!w || !w->vmdata_kib || !w->limit_kib)
		return 0;
	uint64_t need = stage_bytes >= PW_BIG_STAGE_BYTES ? PW_BIG_ROOM_KIB : PW_SMALL_ROOM_KIB;
	need += __atomic_load_n(&d->room_resv_kib, __ATOMIC_RELAXED);
	long v;
	if (room_ok(w, need, &v))
		return 0;
	vs_idle_drop(d, 0, 0, 0);
	if (room_ok(w, need, &v))
		return 0;
	int self = 0;                    /* a worker thread counts itself in w->active, the inline path does not */
	for (uint32_t i = 0; i < w->nthr; i++)
		self |= pthread_equal(pthread_self(), w->thr[i]);
	struct timespec dl;
	clock_gettime(CLOCK_REALTIME, &dl);
	dl.tv_sec += PW_ROOM_WAIT_MS / 1000u;
	int ok = 0;
	pthread_mutex_lock(&w->lk);
	while (!w->stop && !(ok = room_ok(w, need, &v)) && w->active > (uint32_t)self)
		if (pthread_cond_timedwait(&w->cv, &w->lk, &dl) == ETIMEDOUT) {
			ok = room_ok(w, need, &v);
			break;
		}
	pthread_mutex_unlock(&w->lk);
	if (ok)
		return 0;
	uint64_t n = __atomic_add_fetch(&d->room_refused, 1, __ATOMIC_RELAXED);
	snprintf(msg, cap, "refused: building it needs %llu MiB under RLIMIT_DATA %llu MiB, VmData %ld MiB "
	         "(metald stays up; h30)", (unsigned long long)(need >> 10), (unsigned long long)(w->limit_kib >> 10),
	         v >> 10);
	if (n <= 8 || n % 64 == 0)
		fprintf(stderr, "metald: pipeline build %s (refusal %llu)\n", msg, (unsigned long long)n);
	return -DE_NOMEM;
}

/* h30, main thread: the first draw of a large fragment stage compiles its variant in the driver when the command
   buffer runs (most of the +255 MiB): room for it, or the draw is skipped (and tried again at the next one) */
static int draw_room(struct uvk_dev *d, struct pent *p, struct cbprof *c)
{
	struct pworker *w = d->pw;
	if (!w || !w->vmdata_kib || !w->limit_kib)
		return 1;
	uint64_t now = uvki_now_ns();
	if (__atomic_load_n(&d->room_resv_kib, __ATOMIC_RELAXED) &&
	    now - __atomic_load_n(&d->room_resv_ns, __ATOMIC_RELAXED) > ROOM_RESV_NS)
		__atomic_store_n(&d->room_resv_kib, 0, __ATOMIC_RELAXED);   /* a lost release heals */
	uint64_t need = PW_BIG_ROOM_KIB + __atomic_load_n(&d->room_resv_kib, __ATOMIC_RELAXED);
	long v;
	int ok = room_ok(w, need, &v);
	if (!ok) {
		vs_idle_drop(d, 0, 0, 0);
		ok = room_ok(w, need, &v);
	}
	if (ok) {
		__atomic_add_fetch(&d->room_resv_kib, PW_BIG_ROOM_KIB, __ATOMIC_RELAXED);
		__atomic_store_n(&d->room_resv_ns, now, __ATOMIC_RELAXED);
		c->room_kib += PW_BIG_ROOM_KIB;
		return 1;
	}
	uint64_t n = __atomic_add_fetch(&d->room_skipped, 1, __ATOMIC_RELAXED);
	if (!p->room_logged || n % 256 == 0) {
		p->room_logged = 1;
		fprintf(stderr, "metald: first draw of p:%08x %.40s (%u KiB stage) skipped: it needs %llu MiB under "
		        "RLIMIT_DATA %llu MiB, VmData %ld MiB (metald stays up; h30; skip %llu)\n", p->pk, p->fn,
		        p->stage_bytes >> 10, (unsigned long long)(need >> 10), (unsigned long long)(w->limit_kib >> 10),
		        v >> 10, (unsigned long long)n);
	}
	return 0;
}

void uvki_room_ran(struct uvk_dev *d, const struct cbprof *c, uint64_t exec_ns)
{
	struct pworker *w = d->pw;
	long v = w && w->vmdata_kib ? w->vmdata_kib() : -1;
	fprintf(stderr, "metald: a command buffer with %u large first draw(s) ran in %.0f ms: VmData %ld MiB after it "
	        "(RLIMIT_DATA %llu MiB, %llu MiB reserved with it; h30)\n", c->room_kib / PW_BIG_ROOM_KIB,
	        (double)exec_ns / 1e6, v >> 10, (unsigned long long)(w ? w->limit_kib >> 10 : 0),
	        (unsigned long long)(c->room_kib >> 10));
}

void uvki_room_release(struct uvk_dev *d, uint32_t kib)
{
	uint64_t cur = __atomic_load_n(&d->room_resv_kib, __ATOMIC_RELAXED);
	while (!__atomic_compare_exchange_n(&d->room_resv_kib, &cur, cur > kib ? cur - kib : 0, 0, __ATOMIC_RELAXED,
	                                    __ATOMIC_RELAXED))
		;
}

static void pent_make(struct uvk_dev *d, struct xjob *j)
{
	struct pent *p = j->p;
	struct uxl_link lk[UXL_MAX_LINKS];
	for (uint32_t i = 0, at = 0; i < j->nlink; i++) {
		const struct elib *l = j->llink[i];   /* immutable fields; p holds the library */
		lk[i] = (struct uxl_link){ j->lwhat + at, l->fd, l->len, l->id };
		at += (uint32_t)strlen(j->lwhat + at) + 1;
	}
	struct uxl_req rq = { .lib_fd = j->lib_fd, .lib_len = j->lib_len, .lib_id = j->lib_id, .vfn = j->vfn,
		.ffn = j->ffn, .ncolor = j->md.ncolor, .depth_fmt = j->md.depth_format, .stencil_fmt = j->md.stencil_format,
		.vertex_desc_json = j->vd, .consts = j->cs, .nconsts = j->ncs, .links = lk, .nlinks = j->nlink,
		.link_opts = j->lopt, .nlink_opts = j->nlopt, .stitched = j->stitched };
	for (uint32_t i = 0; i < j->md.ncolor; i++)
		rq.color_fmt[i] = j->md.color[i].pixel_format;
	struct uxl_out out;
	uint64_t t0 = uvki_now_ns();
	/* h17: a pipeline is being made: not settled (uvk_pso_settle_due counts from the last one's end) */
	__atomic_add_fetch(&d->pso_new, 1, __ATOMIC_RELAXED);
	__atomic_store_n(&d->vs_settled, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&d->pso_last_new, t0, __ATOMIC_RELAXED);
	uint32_t q_ahead = __atomic_load_n(&d->npend, __ATOMIC_RELAXED);   /* h18 (racy read: diagnostics) */
	int rc = uxl_translate(d->xlat, &rq, &out);
	p->t_broker = uvki_now_ns() - t0;
	j->xlat_ns = out.ns;
	p->disk = out.disk_hit;
	if (rc) {
		p->status = rc == -45 ? -DE_NOTSUP : -DE_IO;
		snprintf(p->msg, sizeof(p->msg), "%s", out.msg[0] ? out.msg : "translation failed");
	} else if (uplan_parse(out.meta, out.meta_len, &p->plan, p->msg, sizeof(p->msg))) {
		p->status = -DE_NOTSUP;
	} else if (p->plan.compute != j->compute) {
		p->status = -DE_INVAL;   /* Metal: the function's type does not match the pipeline */
		snprintf(p->msg, sizeof(p->msg), "%s is %s function", j->vfn, p->plan.compute ? "a kernel, not a vertex" :
		         "not a kernel");
	} else if ((p->stage_bytes = j->compute ? out.vert_len : out.frag_len > out.vert_len ? out.frag_len :
	                             out.vert_len), build_room(d, p->stage_bytes, p->msg, sizeof(p->msg))) {
		p->status = -DE_NOMEM;   /* h30 */
	} else {
		/* what the build keeps (the driver's shaders, NIR, code bookkeeping) as a malloc delta: an estimate, other
		   threads allocate meanwhile and the driver's JIT code is mmapped, not malloc'ed */
		struct mallinfo2 m0 = mallinfo2();
		long vm0 = p->stage_bytes >= PW_BIG_STAGE_BYTES && d->pw && d->pw->vmdata_kib ? d->pw->vmdata_kib() : -1;
		uint64_t tb = uvki_now_ns();
		if (j->compute ? build_compute(d, p, (const uint32_t *)(void *)out.vert, out.vert_len, j->max_threads,
		                               p->msg, sizeof(p->msg)) :
		    build_pipeline(d, p, &j->md, (const uint32_t *)(void *)out.vert, out.vert_len,
		                   (const uint32_t *)(void *)out.frag, out.frag_len, out.meta, out.meta_len, p->msg,
		                   sizeof(p->msg)))
			p->status = -DE_NOTSUP;
		tb = uvki_now_ns() - tb;
		p->t_build = tb;
		if (vm0 >= 0)   /* h30 */
			fprintf(stderr, "metald: large stage build %.40s (%u KiB): %.0f ms, VmData %ld -> %ld MiB (h30)\n", p->fn,
			        p->stage_bytes >> 10, (double)tb / 1e6, vm0 >> 10, d->pw->vmdata_kib() >> 10);
		struct mallinfo2 m1 = mallinfo2();
		size_t u0 = m0.uordblks + m0.hblkhd, u1 = m1.uordblks + m1.hblkhd;
		p->bytes = u1 > u0 ? u1 - u0 : 0;
		uint64_t cost = tb;
		if (p->vs) {                 /* h16: what keeping it idle costs and saves (p's reference: not idle now) */
			pthread_mutex_lock(&d->vs_lk);
			if (!p->shared) {
				p->vs->bytes = p->bytes;
				p->vs->build_ns = tb;
			}
			cost = p->vs->build_ns;
			pthread_mutex_unlock(&d->vs_lk);
		}
		if (!p->status && !j->compute)   /* h16: one of this boot's most expensive VkPipelines: its recipe */
			rec_add(d, p, cost, &j->md, out.vert, out.vert_len, out.frag, out.frag_len, out.meta, out.meta_len);
		if (!p->status && !j->compute && d->jw && out.frag)   /* h29: a large fragment stage: warm its first draw */
			uvki_jw_offer(d, (uint32_t)hash64((const uint8_t *)p->key, p->keylen), p->ids, &j->md, out.vert,
			              out.vert_len, out.frag, out.frag_len, out.meta, out.meta_len);
	}
	uxl_out_free(&out);
	p->xlat_ns = uvki_now_ns() - t0;
	__atomic_store_n(&d->pso_last_new, t0 + p->xlat_ns, __ATOMIC_RELAXED);
	if (!p->status)
		snprintf(p->msg, sizeof(p->msg), "ok (%s %.2f ms, VkPipeline %.2f ms%s) p:%08x%s br:%.1f bd:%.1f q:%u",
		         out.disk_hit == 2 ? "seed" : out.disk_hit ? "disk cache" : "translation", (double)j->xlat_ns / 1e6,
		         (double)(p->xlat_ns - j->xlat_ns) / 1e6, p->shared ? " shared" : "",
		         (uint32_t)hash64((const uint8_t *)p->key, p->keylen), p->ids, (double)p->t_broker / 1e6,
		         (double)p->t_build / 1e6, q_ahead);
}

static void xjob_free(struct xjob *j)
{
	free(j->vfn);
	free(j->ffn);
	free(j->vd);
	free(j->cs);
	free(j->lwhat);
	free(j->lopt);
	free(j);
}

static void fill_resp(const struct pent *p, struct umtl_resp_pso *rp, uint32_t cached)
{
	rp->status = p->status;
	rp->cached = cached;
	rp->translate_ns = cached == 1 ? 0 : p->xlat_ns;
	memcpy(rp->msg, p->msg, sizeof(rp->msg));
	if (!p->status && !rp->msg[0])
		snprintf(rp->msg, sizeof(rp->msg), "ok");
}

/* main thread: a build finished (worker or inline). Translator crashes are not cached: a later attempt may work. */
static void pent_finish(struct uvk_dev *d, struct xjob *j, struct uvk_slot *by)
{
	struct pent *p = j->p;
	p->pending = 0;
	if (by && by->h.st) {
		by->h.st->xlat_count++;
		by->h.st->xlat_ns += j->xlat_ns;
	}
	if ((p->status == -DE_IO || p->status == -DE_NOMEM) && p->cached)   /* h30b: a refusal for want of room too */
		pcache_unlink(d, p);
	while (p->waiters) {
		struct waiter *w = p->waiters;
		p->waiters = w->next;
		struct umtl_resp_pso rp;
		memset(&rp, 0, sizeof(rp));
		rp.h.op = UMTL_RESP_PSO;
		rp.h.size = sizeof(rp);
		rp.cookie = w->cookie;
		rp.handle = w->handle;
		fill_resp(p, &rp, w->joined ? 1 : p->disk ? 2 : 0);
		if (j->t_sub) {
			size_t ml = strnlen(rp.msg, sizeof(rp.msg));
			snprintf(rp.msg + ml, sizeof(rp.msg) - ml, "; answered %.2f ms after the request",
			         (double)(uvki_now_ns() - j->t_sub) / 1e6);
		}
		w->s->h.pso_done(w->s->h.ctx, &rp);
		free(w);
	}
}

static void *pw_main(void *arg)
{
	uvki_bg = 1;
	struct uvk_dev *d = arg;
	struct pworker *w = d->pw;
	pthread_mutex_lock(&w->lk);
	for (;;) {
		while (!w->todo && !w->stop)
			pthread_cond_wait(&w->cv, &w->lk);
		if (w->stop)
			break;
		struct xjob *j = w->todo;
		w->todo = j->next;
		if (!w->todo)
			w->todo_tail = &w->todo;
		/* h15: with another build running, start only with room under RLIMIT_DATA for this one too */
		int waited = 0, dropped = 0;
		while (w->active && w->vmdata_kib && !w->stop) {
			long v = w->vmdata_kib();
			if (v < 0 || (uint64_t)v + PW_HEADROOM_KIB <= w->limit_kib)
				break;
			if (!dropped) {          /* h16: the kept idle VkPipelines go first */
				dropped = 1;
				pthread_mutex_unlock(&w->lk);
				vs_idle_drop(d, 0, 0, 0);
				pthread_mutex_lock(&w->lk);
				continue;
			}
			waited = 1;
			pthread_cond_wait(&w->cv, &w->lk);
		}
		w->gated += (uint64_t)waited;
		w->active++;
		pthread_mutex_unlock(&w->lk);
		if (j->p)
			pent_make(d, j);
		else
			uxl_prepare(d->xlat, j->lib_fd, j->lib_len, j->lib_id);
		pthread_mutex_lock(&w->lk);
		w->active--;
		pthread_cond_broadcast(&w->cv);   /* a gated worker may go on */
		j->next = w->done;
		w->done = j;
		uint64_t one = 1;
		if (write(w->efd, &one, 8) < 0) { /* counter saturated: the main thread is awake anyway */ }
	}
	pthread_mutex_unlock(&w->lk);
	return NULL;
}

int uvk_pso_async_start(struct uvk_dev *d)
{
	if (d->pw)
		return 0;
	struct pworker *w = calloc(1, sizeof(*w));
	if (!w)
		return -DE_NOMEM;
	w->todo_tail = &w->todo;
	w->efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	pthread_mutex_init(&w->lk, NULL);
	pthread_cond_init(&w->cv, NULL);
	d->pw = w;
	if (!d->pso_t0)
		d->pso_t0 = uvki_now_ns();   /* h17: PRE_HOLD_NS counts from here */
	uint32_t want = PW_THREADS;
	const char *e = getenv("XNU_UM_METAL_WORKERS");
	if (e && e[0] >= '1' && e[0] <= '0' + (int)PW_MAX_THREADS && !e[1])
		want = (uint32_t)(e[0] - '0');
	if (w->efd >= 0)
		while (w->nthr < want && !pthread_create(&w->thr[w->nthr], NULL, pw_main, d))
			w->nthr++;
	if (!w->nthr) {
		if (w->efd >= 0)
			close(w->efd);
		pthread_mutex_destroy(&w->lk);
		pthread_cond_destroy(&w->cv);
		free(w);
		d->pw = NULL;
		return -DE_NOMEM;
	}
	return 0;
}

uint32_t uvk_pso_workers(const struct uvk_dev *d) { return d->pw ? d->pw->nthr : 0; }

void uvk_pso_mem_gate(struct uvk_dev *d, long (*vmdata_kib)(void), uint64_t limit_kib)
{
	struct pworker *w = d->pw;
	if (!w)
		return;
	pthread_mutex_lock(&w->lk);
	w->vmdata_kib = vmdata_kib;
	w->limit_kib = limit_kib;
	pthread_mutex_unlock(&w->lk);
}

uint64_t uvk_pso_gated(struct uvk_dev *d)
{
	struct pworker *w = d->pw;
	if (!w)
		return 0;
	pthread_mutex_lock(&w->lk);
	uint64_t g = w->gated;
	pthread_mutex_unlock(&w->lk);
	return g;
}

const char *uvk_pso_share_mode(const struct uvk_dev *d)
{
	if (!d->share_on)
		return "off (XNU_UM_METAL_SHARE=0): one VkPipeline per pipeline";
	return d->dyn_blend ? (d->dyn_a2c ? "on: blend, write masks, alpha-to-coverage and rasterizer discard dynamic" :
	                       "on: blend, write masks and rasterizer discard dynamic") :
	       d->dyn_a2c ? "on: alpha-to-coverage and rasterizer discard dynamic (blend in the key)" :
	                    "on: rasterizer discard dynamic (blend in the key: no extended_dynamic_state3)";
}

int uvk_pso_fd(struct uvk_dev *d) { return d->pw ? d->pw->efd : -1; }

static void lib_prepare(struct uvk_dev *d, struct elib *l)
{
	struct pworker *w = d->pw;
	if (!w || !uxl_cache_on(d->xlat) || w->queued >= PW_MAX_QUEUED)
		return;
	struct xjob *j = calloc(1, sizeof(*j));
	if (!j)
		return;
	j->lib = l;
	l->refs++;
	j->lib_fd = l->fd;
	j->lib_len = l->len;
	j->lib_id = l->id;
	w->queued++;
	pthread_mutex_lock(&w->lk);
	*w->todo_tail = j;
	w->todo_tail = &j->next;
	pthread_cond_signal(&w->cv);
	pthread_mutex_unlock(&w->lk);
}

/* ------------------------------------------------------------------ h16: recipes and prewarm */
/* A CPU device keeps no driver pipeline cache (uvk_pso_cache_load), so a boot's first VkPipelines are built from
   scratch even when every translation is on disk. A few builds are most of the time (boots 101-103: the 5 most
   expensive of ~200 took 60% of it, up to 2.7 s each; the median is ~11 ms). The recipes are what build_pipeline
   needs for this boot's PRE_MAX most expensive shared VkPipelines (>= PRE_MIN_NS): the Metal descriptor (pointers
   cleared: only formats, blend state and flags are read), both stages' SPIR-V and the translator's plan, saved most
   expensive first as one blob in the broker's disk cache (at most every PRE_SAVE_NS while the set changes, and at
   shutdown). The next metald builds them at SCHED_IDLE and leaves them idle (the VS_IDLE budget, whose eviction
   keeps the expensive ones) for the pipelines that need them; a guest pipeline never waits for one it builds. Disk
   cache only: no file of its own. */
static size_t r8(size_t n) { return (n + 7u) & ~(size_t)7u; }

/* force: at shutdown (else only when PRE_SAVE_NS passed since the last save); not when the set equals the loaded one */
static void rec_save(struct uvk_dev *d, int force)
{
	struct prewarm *r = d->pre;
	if (!r)
		return;
	uint64_t now = uvki_now_ns();
	pthread_mutex_lock(&r->lk);
	if (!r->dirty || !r->nent || (!force && now - r->saved_ns < PRE_SAVE_NS)) {
		pthread_mutex_unlock(&r->lk);
		return;
	}
	r->dirty = 0;
	r->saved_ns = now;
	uint32_t same = r->nent == r->nloaded;
	for (uint32_t i = 0; same && i < r->nent; i++) {
		uint32_t k = 0;
		while (k < r->nloaded && memcmp(r->loaded[k], r->ent[i].key, 32))
			k++;
		same = k < r->nloaded;
	}
	uint8_t *b = same ? NULL : malloc(sizeof(struct rec_hdr) + r->bytes);
	size_t n = 0;
	if (b) {
		/* most expensive first: the prewarm builds them in this order */
		uint32_t ord[PRE_MAX], m = r->nent;
		for (uint32_t i = 0; i < m; i++)
			ord[i] = i;
		for (uint32_t i = 1; i < m; i++)
			for (uint32_t k = i; k > 0 && r->ent[ord[k]].cost_ns > r->ent[ord[k - 1]].cost_ns; k--) {
				uint32_t t = ord[k];
				ord[k] = ord[k - 1];
				ord[k - 1] = t;
			}
		struct rec_hdr h = { .n = m, .md_size = (uint32_t)sizeof(struct umtl_pso_desc), .dx = 0 };
		memcpy(h.magic, PRE_MAGIC, 8);
		memcpy(b, &h, sizeof(h));
		n = sizeof(h);
		for (uint32_t i = 0; i < m; i++) {
			memcpy(b + n, r->ent[ord[i]].data, r->ent[ord[i]].len);
			n += r->ent[ord[i]].len;
		}
		r->saves++;
	}
	pthread_mutex_unlock(&r->lk);
	if (b)
		uxl_blob_put(d->xlat, r->name, b, n);
	free(b);
}

/* a worker: p (render) has a shared VkPipeline whose build took cost_ns (built now, or earlier and found); keep its
   recipe if it is among this boot's PRE_MAX most expensive so far (a cheaper one makes room) */
static void rec_add(struct uvk_dev *d, const struct pent *p, uint64_t cost_ns, const struct umtl_pso_desc *md,
                    const void *vs, uint32_t vs_len, const void *fs, uint32_t fs_len, const char *meta,
                    uint32_t meta_len)
{
	struct prewarm *r = d->pre;
	if (!r || !p->vs || !meta || cost_ns < PRE_MIN_NS)
		return;
	size_t need = sizeof(struct rec_ent) + r8(sizeof(*md)) + r8(vs_len) + r8(fs ? fs_len : 0) + r8(meta_len);
	pthread_mutex_lock(&r->lk);
	uint32_t at = r->nent, low = 0;
	for (uint32_t i = 0; i < r->nent; i++) {
		if (!memcmp(r->ent[i].key, p->vs->key, 32)) {
			if (cost_ns > r->ent[i].cost_ns)
				r->ent[i].cost_ns = cost_ns;
			goto out;
		}
		if (r->ent[i].cost_ns < r->ent[low].cost_ns)
			low = i;
	}
	if (r->nent == r->max) {
		if (cost_ns <= r->ent[low].cost_ns)
			goto out;
		at = low;                    /* replaces the cheapest */
	}
	size_t freed = at < r->nent ? r->ent[at].len : 0;
	if (r->bytes - freed + need > PRE_BYTES)
		goto out;
	uint8_t *o = calloc(1, need);
	if (!o)
		goto out;
	if (at < r->nent)
		free(r->ent[at].data);
	else
		r->nent++;
	r->bytes = r->bytes - freed + need;
	r->ent[at] = (struct rent){ .cost_ns = cost_ns, .data = o, .len = need };
	memcpy(r->ent[at].key, p->vs->key, 32);
	r->dirty = 1;
	uint64_t us = cost_ns / 1000u;
	struct rec_ent e = { .vs_len = vs_len, .fs_len = fs ? fs_len : 0, .meta_len = meta_len,
	                     .cost_us = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us };
	memcpy(e.key, p->vs->key, 32);
	memcpy(o, &e, sizeof(e));
	o += sizeof(e);
	struct umtl_pso_desc m = *md;
	m.vfn = m.ffn = NULL;
	m.links = NULL;
	memcpy(o, &m, sizeof(m));
	o += r8(sizeof(m));
	memcpy(o, vs, vs_len);
	o += r8(vs_len);
	if (fs && fs_len)
		memcpy(o, fs, fs_len);
	o += r8(fs ? fs_len : 0);
	memcpy(o, meta, meta_len);
out:
	pthread_mutex_unlock(&r->lk);
	rec_save(d, 0);
}

/* one recipe: a scratch pipeline whose shared VkPipeline stays, idle; 0 built, 1 there already, else failed */
static int pre_build(struct uvk_dev *d, const struct umtl_pso_desc *md, const uint32_t *vs, uint32_t vs_len,
                     const uint32_t *fs, uint32_t fs_len, const char *meta, uint32_t meta_len, uint64_t rcost,
                     uint64_t *est, uint64_t *ns)
{
	struct pent *p = calloc(1, sizeof(*p));
	if (!p)
		return -DE_NOMEM;
	p->prewarm = 1;
	int rc = uplan_parse(meta, meta_len, &p->plan, p->msg, sizeof(p->msg)) ? -DE_NOTSUP : 0;
	if (!rc && p->plan.compute)
		rc = -DE_INVAL;
	struct mallinfo2 m0 = mallinfo2();
	uint64_t tb = uvki_now_ns();
	if (!rc)
		rc = build_pipeline(d, p, md, vs, vs_len, fs_len ? fs : NULL, fs_len, meta, meta_len, p->msg,
		                    sizeof(p->msg));
	tb = uvki_now_ns() - tb;
	struct mallinfo2 m1 = mallinfo2();
	size_t u0 = m0.uordblks + m0.hblkhd, u1 = m1.uordblks + m1.hblkhd;
	*est = u1 > u0 ? u1 - u0 : 0;
	*ns = tb;
	if (!rc && p->vs) {
		pthread_mutex_lock(&d->vs_lk);
		p->vs->bytes = u1 > u0 ? u1 - u0 : 0;
		p->vs->build_ns = rcost > tb ? rcost : tb;   /* at idle priority it may take longer than it did */
		pthread_mutex_unlock(&d->vs_lk);
		vs_unref(d, p->vs);          /* idle now, kept for the pipeline that needs it */
	} else if (!rc && p->pipe)
		uvki_DestroyPipeline(d, p->pipe);
	if (p->layout)
		vkDestroyPipelineLayout(d->dev, p->layout, NULL);   /* the VkPipeline does not need it after creation */
	for (uint32_t i = 0; i < p->ndsl; i++)
		if (p->dsl[i])
			vkDestroyDescriptorSetLayout(d->dev, p->dsl[i], NULL);
	free(p);
	return rc;
}

static void *pre_main(void *arg)
{
	uvki_bg = 1;
	struct uvk_dev *d = arg;
	struct prewarm *r = d->pre;
	struct sched_param sp = { .sched_priority = 0 };
	int ok = !sched_setscheduler(0, SCHED_IDLE, &sp);   /* this thread only (Linux) */
	pthread_mutex_lock(&r->lk);
	r->sched_ok = ok;
	r->started = 1;
	pthread_cond_broadcast(&r->cv);
	pthread_mutex_unlock(&r->lk);
	if (!ok)
		return NULL;
	uint64_t t0 = uvki_now_ns();
	const struct rec_hdr *h = (const void *)r->blob;
	const uint8_t *o = r->blob + sizeof(*h), *end = r->blob + r->blob_len;
	for (uint32_t i = 0; i < h->n && !__atomic_load_n(&r->stop, __ATOMIC_RELAXED); i++) {
		struct rec_ent e;
		if ((size_t)(end - o) < sizeof(e))
			break;
		memcpy(&e, o, sizeof(e));
		size_t need = sizeof(e) + r8(sizeof(struct umtl_pso_desc)) + r8(e.vs_len) + r8(e.fs_len) + r8(e.meta_len);
		if (need > (size_t)(end - o) || !e.vs_len || !e.meta_len)
			break;
		/* room: under the gate's headroom, and (h17b) while the prewarmed entries not used yet stay within
		   PRE_IDLE_BYTES, a budget of their own: boot ab1-h17 showed the recorded 1-2.3 s builds take 3-35 ms here
		   (their cost in the login was waiting, not compiling), so all recipes are worth building, and the guest uses
		   them early in the login (all 5 there) */
		struct pworker *w = d->pw;
		long vk = w && w->vmdata_kib ? w->vmdata_kib() : -1;
		uint64_t pb = 0;
		pthread_mutex_lock(&d->vs_lk);
		for (const struct vshare *v = d->vshare; v; v = v->next)
			if (v->ready && !v->refs && v->pre)
				pb += v->bytes;
		pthread_mutex_unlock(&d->vs_lk);
		if ((vk >= 0 && w->limit_kib && (uint64_t)vk + PW_HEADROOM_KIB > w->limit_kib) || pb > PRE_IDLE_BYTES)
			break;
		const uint8_t *q = o + sizeof(e);
		struct umtl_pso_desc md;
		memcpy(&md, q, sizeof(md));
		q += r8(sizeof(md));
		const uint32_t *vs = (const void *)q;
		q += r8(e.vs_len);
		const uint32_t *fs = (const void *)q;
		q += r8(e.fs_len);
		/* h17: what it keeps, measured: anonymous RSS and Pss_Anon before and after. An upper bound: the build's
		   freed transient heap is not trimmed here (malloc_trim locks every arena, not at idle priority) and other
		   threads allocate meanwhile (the guest's builds have mostly not started yet). Settling measures the drop. */
		long a0 = d->anon_kib ? d->anon_kib() : -1, s0 = d->pss_anon_kib ? d->pss_anon_kib() : -1;
		uint64_t est = 0, bns = 0;
		int rc = pre_build(d, &md, vs, e.vs_len, fs, e.fs_len, (const char *)q, e.meta_len,
		                   (uint64_t)e.cost_us * 1000u, &est, &bns);
		long a1 = d->anon_kib ? d->anon_kib() : -1, s1 = d->pss_anon_kib ? d->pss_anon_kib() : -1;
		if (r->nst < PRE_MAX) {
			r->st[r->nst].cost_us = e.cost_us;
			r->st[r->nst].us = (uint32_t)(bns / 1000u);
			r->st[r->nst].est_kib = (uint32_t)(est >> 10);
			r->st[r->nst].anon_kib = a0 >= 0 && a1 >= 0 ? (int32_t)(a1 - a0) : INT32_MIN;
			r->st[r->nst].pss_kib = s0 >= 0 && s1 >= 0 ? (int32_t)(s1 - s0) : INT32_MIN;
			r->st[r->nst].rc = rc;
			r->nst++;
		}
		__atomic_add_fetch(rc == 0 ? &r->built : rc == 1 ? &r->skipped : &r->failed, 1, __ATOMIC_RELAXED);
		o += need;
	}
	__atomic_store_n(&r->ns, uvki_now_ns() - t0, __ATOMIC_RELAXED);
	__atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

int uvk_pso_prewarm_start(struct uvk_dev *d)
{
	if (d->pre || !d->xlat || !uxl_cache_on(d->xlat) || !d->share_on || !d->shader_ok)
		return -DE_NOTSUP;
	struct prewarm *r = calloc(1, sizeof(*r));
	if (!r)
		return -DE_NOMEM;
	pthread_mutex_init(&r->lk, NULL);
	pthread_cond_init(&r->cv, NULL);
	r->max = PRE_MAX;
	const char *e = getenv("XNU_UM_METALD_PRE_MAX");   /* tests: save after fewer (the launcher does not pass it) */
	if (e && e[0] >= '1' && e[0] <= '9' && !e[1])
		r->max = (uint32_t)(e[0] - '0');
	VkPhysicalDeviceProperties pr;
	vkGetPhysicalDeviceProperties(d->phys, &pr);
	/* the share key covers what is dynamic (dx): a recipe of another mode only builds what nobody finds */
	snprintf(r->name, sizeof(r->name), "vkrec-1-%08x-%08x-%08x-%u%u", pr.vendorID, pr.deviceID, pr.driverVersion,
	         (unsigned)d->dyn_blend, (unsigned)d->dyn_a2c);
	d->pre = r;
	if (!d->pso_t0)
		d->pso_t0 = uvki_now_ns();
	uint8_t *b = NULL;
	uint64_t n = 0;
	if (uxl_blob_get(d->xlat, r->name, &b, &n) || n < sizeof(struct rec_hdr))
		goto none;
	const struct rec_hdr *h = (const void *)b;
	if (memcmp(h->magic, PRE_MAGIC, 8) || h->md_size != sizeof(struct umtl_pso_desc) || !h->n || h->n > PRE_MAX)
		goto none;
	/* the keys, for the recording's comparison */
	const uint8_t *o = b + sizeof(*h);
	for (uint32_t i = 0; i < h->n && (uint64_t)(o - b) + sizeof(struct rec_ent) <= n; i++) {
		struct rec_ent e;
		memcpy(&e, o, sizeof(e));
		memcpy(r->loaded[r->nloaded++], e.key, 32);
		o += sizeof(e) + r8(sizeof(struct umtl_pso_desc)) + r8(e.vs_len) + r8(e.fs_len) + r8(e.meta_len);
	}
	r->blob = b;
	r->blob_len = n;
	/* the thread makes itself SCHED_IDLE (glibc's attributes take only OTHER / FIFO / RR) and says so before the
	   sandbox is locked: wait for it; without SCHED_IDLE it does nothing */
	r->thr_on = !pthread_create(&r->thr, NULL, pre_main, d);
	if (r->thr_on) {
		pthread_mutex_lock(&r->lk);
		while (!r->started)
			pthread_cond_wait(&r->cv, &r->lk);
		int ok = r->sched_ok;
		pthread_mutex_unlock(&r->lk);
		if (ok)
			return 0;
		pthread_join(r->thr, NULL);
		r->thr_on = 0;
	}
	r->blob = NULL;
	free(b);
	r->done = 1;
	return 2;                        /* no idle-priority thread: no prewarm (recording still on) */
none:
	free(b);
	r->done = 1;
	return 1;
}

void uvk_pso_mem_probe(struct uvk_dev *d, long (*anon_kib)(void), long (*pss_anon_kib)(void))
{
	d->anon_kib = anon_kib;
	d->pss_anon_kib = pss_anon_kib;
}

/* h17: per recipe: its recorded cost, the build here (idle priority), the malloc estimate, and the anonymous RSS and
   Pss_Anon it added (upper bounds: see pre_main) */
int uvk_pso_prewarm_detail(struct uvk_dev *d, char *out, size_t cap)
{
	struct prewarm *r = d->pre;
	if (!r || r->detailed || !__atomic_load_n(&r->done, __ATOMIC_ACQUIRE) || !r->nst || !cap)
		return 0;
	r->detailed = 1;
	size_t at = 0;
	out[0] = 0;
	for (uint32_t i = 0; i < r->nst && at + 1 < cap; i++) {
		int n = snprintf(out + at, cap - at, "%s#%u %.0f/%.0f ms ", i ? "; " : "", i + 1,
		                 r->st[i].cost_us / 1e3, r->st[i].us / 1e3);
		if (n < 0 || (size_t)n >= cap - at)
			break;
		at += (size_t)n;
		if (r->st[i].rc)
			n = snprintf(out + at, cap - at, "%s", r->st[i].rc == 1 ? "there" : "failed");
		else
			n = snprintf(out + at, cap - at, "est %.1f anon %+.1f pss %+.1f", r->st[i].est_kib / 1024.0,
			             r->st[i].anon_kib == INT32_MIN ? 0.0 : r->st[i].anon_kib / 1024.0,
			             r->st[i].pss_kib == INT32_MIN ? 0.0 : r->st[i].pss_kib / 1024.0);
		if (n < 0 || (size_t)n >= cap - at)
			break;
		at += (size_t)n;
	}
	return 1;
}

static void pre_stop(struct uvk_dev *d)
{
	struct prewarm *r = d->pre;
	if (!r)
		return;
	if (r->thr_on) {
		__atomic_store_n(&r->stop, 1, __ATOMIC_RELAXED);
		pthread_join(r->thr, NULL);
		r->thr_on = 0;
	}
	free(r->blob);
	r->blob = NULL;
}

static void pre_free(struct uvk_dev *d)
{
	struct prewarm *r = d->pre;
	if (!r)
		return;
	pre_stop(d);
	pthread_mutex_destroy(&r->lk);
	pthread_cond_destroy(&r->cv);
	for (uint32_t i = 0; i < r->nent; i++)
		free(r->ent[i].data);
	free(r);
	d->pre = NULL;
}

int uvk_pso_cache_load(struct uvk_dev *d)
{
	if (d->vkpc)
		return 0;
	VkPhysicalDeviceProperties pr;
	vkGetPhysicalDeviceProperties(d->phys, &pr);
	/* a CPU device (lavapipe): its pipeline cache saved no build time (M3, measured) and keeps every pipeline's
	   shaders in helper memory for the VM's lifetime; go without one */
	if (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
		return 0;
	int n = snprintf(d->vkpc_name, sizeof(d->vkpc_name), "vkpc-%08x-%08x-%08x-", pr.vendorID, pr.deviceID,
	                 pr.driverVersion);
	for (unsigned i = 0; i < VK_UUID_SIZE && n > 0 && (size_t)n + 3 <= sizeof(d->vkpc_name); i++)
		n += snprintf(d->vkpc_name + n, sizeof(d->vkpc_name) - (size_t)n, "%02x", pr.pipelineCacheUUID[i]);
	uint8_t *data = NULL;
	uint64_t len = 0;
	if (uxl_cache_on(d->xlat) && uxl_blob_get(d->xlat, d->vkpc_name, &data, &len))
		len = 0;
	VkPipelineCacheCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
	                                 .initialDataSize = (size_t)len, .pInitialData = data };
	if (vkCreatePipelineCache(d->dev, &ci, NULL, &d->vkpc) != VK_SUCCESS) {
		len = 0;                     /* data the driver refuses: start empty */
		ci.initialDataSize = 0;
		ci.pInitialData = NULL;
		if (vkCreatePipelineCache(d->dev, &ci, NULL, &d->vkpc) != VK_SUCCESS)
			d->vkpc = VK_NULL_HANDLE;
	}
	free(data);
	__atomic_store_n(&d->vkpc_built, 0, __ATOMIC_RELAXED);
	return (int)(len > INT32_MAX ? INT32_MAX : len);
}

void uvk_pso_cache_save(struct uvk_dev *d)
{
	rec_save(d, 1);                  /* h16: this boot's recipes, if they changed */
	/* the warm-up pipeline is always built: more than it means something new */
	if (!d->vkpc || !uxl_cache_on(d->xlat) || __atomic_load_n(&d->vkpc_built, __ATOMIC_RELAXED) <= 1)
		return;
	size_t n = 0;
	if (vkGetPipelineCacheData(d->dev, d->vkpc, &n, NULL) != VK_SUCCESS || !n || n > (64u << 20))
		return;
	uint8_t *data = malloc(n);
	if (data && vkGetPipelineCacheData(d->dev, d->vkpc, &n, data) == VK_SUCCESS)
		uxl_blob_put(d->xlat, d->vkpc_name, data, n);
	free(data);
}

/* the slot whose request started the build, if it still waits (for the translation counters) */
static struct uvk_slot *creator(const struct pent *p)
{
	for (const struct waiter *w = p->waiters; w; w = w->next)
		if (!w->joined)
			return w->s;
	return NULL;
}

void uvk_pso_poll(struct uvk_dev *d)
{
	struct pworker *w = d->pw;
	if (!w)
		return;
	uint64_t c;
	if (read(w->efd, &c, 8) < 0) { /* nothing new: the list below is still checked */ }
	pthread_mutex_lock(&w->lk);
	struct xjob *done = w->done;
	w->done = NULL;
	pthread_mutex_unlock(&w->lk);
	while (done) {
		struct xjob *j = done;
		done = j->next;
		w->queued--;
		if (j->p) {
			pent_finish(d, j, creator(j->p));
			uvki_pent_unref(d, j->p);
		} else {
			lib_unref(d, j->lib);
		}
		xjob_free(j);
	}
}

/* stop the worker; builds still queued are dropped (their slots are gone: every slot closes before the device) */
static void pw_stop(struct uvk_dev *d)
{
	struct pworker *w = d->pw;
	if (!w)
		return;
	pthread_mutex_lock(&w->lk);
	w->stop = 1;
	pthread_cond_broadcast(&w->cv);
	pthread_mutex_unlock(&w->lk);
	for (uint32_t i = 0; i < w->nthr; i++)
		pthread_join(w->thr[i], NULL);
	struct xjob *lists[2] = { w->todo, w->done };
	for (int i = 0; i < 2; i++)
		while (lists[i]) {
			struct xjob *j = lists[i];
			lists[i] = j->next;
			if (!j->p) {
				lib_unref(d, j->lib);
				xjob_free(j);
				continue;
			}
			if (i == 0) {
				j->p->status = -DE_IO;
				snprintf(j->p->msg, sizeof(j->p->msg), "helper shutting down");
			}
			while (j->p->waiters) {      /* nobody to answer any more */
				struct waiter *wt = j->p->waiters;
				j->p->waiters = wt->next;
				free(wt);
			}
			pent_finish(d, j, NULL);
			uvki_pent_unref(d, j->p);
			xjob_free(j);
		}
	close(w->efd);
	pthread_mutex_destroy(&w->lk);
	pthread_cond_destroy(&w->cv);
	free(w);
	d->pw = NULL;
}

/* a slot goes away: it waits for nothing any more */
static void drop_waiters(struct uvk_slot *s)
{
	for (struct pent *p = s->d->pcache; p; p = p->next)
		for (struct waiter **pw = &p->waiters; *pw;)
			if ((*pw)->s == s) {
				struct waiter *w = *pw;
				*pw = w->next;
				free(w);
			} else {
				pw = &(*pw)->next;
			}
}

/* ------------------------------------------------------------------ function constants */
/* the translator's --constant ID:TYPE:VALUE: ID the index or the name, TYPE the MTLDataType name without its prefix,
   VALUE the components as 0x raw bits (no float formatting on the way) */
static int fc_string(const struct umtl_fconst *f, char *out, size_t cap)
{
	static const struct { uint8_t base; const char *name; } k[] = {
		{ 3, "Float" }, { 16, "Half" }, { 29, "Int" }, { 33, "UInt" }, { 37, "Short" }, { 41, "UShort" },
		{ 45, "Char" }, { 49, "UChar" }, { 53, "Bool" }, { 81, "Long" }, { 85, "ULong" }, { 121, "BFloat" },
	};
	const char *base = NULL;
	uint32_t lanes = 0;
	for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++)
		if (f->type >= k[i].base && f->type < k[i].base + 4u) {
			base = k[i].name;
			lanes = f->type - k[i].base + 1u;
		}
	uint32_t size = umtl_fc_size(f->type);
	if (!base || !lanes || size > sizeof(f->value))
		return -1;
	uint32_t w = size / lanes;
	int n = f->index == UMTL_FC_NAMED ? snprintf(out, cap, "%.*s:", (int)f->name_len, f->name) :
	        snprintf(out, cap, "%u:", f->index);
	if (lanes > 1)
		n += snprintf(out + n, cap - (size_t)n, "%s%u:", base, lanes);
	else
		n += snprintf(out + n, cap - (size_t)n, "%s:", base);
	for (uint32_t c = 0; c < lanes && n > 0 && (size_t)n < cap; c++) {
		uint64_t v = 0;
		memcpy(&v, f->value + c * w, w);            /* little-endian host (x86_64, aarch64) */
		if (!strcmp(base, "Bool"))
			v = v != 0;                             /* Metal's true is 1 */
		n += snprintf(out + n, cap - (size_t)n, "%s0x%llx", c ? "," : "", (unsigned long long)v);
	}
	return n > 0 && (size_t)n < cap ? n : -1;
}

/* both functions' constants as one NUL-separated list (the translator takes one set for the pipeline): the vertex
   function's, then the fragment function's not already given. The same constant with two values is refused. */
static int fc_collect(const struct umtl_obj *fn[2], char *out, size_t cap, uint32_t *nout, size_t *lout, char *why,
                      size_t wcap)
{
	size_t len = 0;
	uint32_t n = 0;
	char one[FC_STR];
	for (int st = 0; st < 2; st++) {
		if (!fn[st])
			continue;
		for (uint32_t i = 0; i < fn[st]->nfc; i++) {
			int l = fc_string(&fn[st]->fc[i], one, sizeof(one));
			if (l < 0) {
				snprintf(why, wcap, "function constant %u of %s: type %u not representable", i, fn[st]->name,
				         fn[st]->fc[i].type);
				return -1;
			}
			const char *id_end = strchr(one, ':');
			size_t idl = (size_t)(id_end - one) + 1;
			int dup = 0;
			for (size_t at = 0; at < len; at += strlen(out + at) + 1)
				if (!strncmp(out + at, one, idl)) {
					if (strcmp(out + at, one)) {
						snprintf(why, wcap, "function constant %.*s differs between the vertex and fragment "
						         "functions (one value per pipeline)", (int)(idl - 1), one);
						return -1;
					}
					dup = 1;
				}
			if (dup)
				continue;
			if (len + (size_t)l + 1 > cap) {
				snprintf(why, wcap, "too many function constants");
				return -1;
			}
			memcpy(out + len, one, (size_t)l + 1);
			len += (size_t)l + 1;
			n++;
		}
	}
	*nout = n;
	*lout = len;
	return 0;
}

/* ------------------------------------------------------------------ linked functions (0.6) */
/* a pipeline's MTLLinkedFunctions as translator requests ("STAGE:LIST:NAME[=AS]" and the library of each), their
   options (--link-constant with each function's constants, --link-specialized) and their part of the pipeline key */
struct lset {
	uint32_t n, nopt, ndl;
	struct elib *lib[UXL_MAX_LINKS];
	struct elib *dl[UXL_MAX_LINK_LIBS];   /* the distinct libraries other than the pipeline's */
	size_t wlen, olen;
	char what[UXL_MAX_LINKS * 544];
	char opt[LOPT_MAX];
};

static int lopt_add(struct lset *ls, const char *opt, const char *spec, const char *val)
{
	size_t a = strlen(opt) + 1, b = strlen(spec) + (val ? 1 + strlen(val) : 0) + 1;
	if (ls->olen + a + b > sizeof(ls->opt) || ls->n + (ls->nopt + 2) / 2 > UXL_MAX_LINK_ARGS)
		return -1;
	memcpy(ls->opt + ls->olen, opt, a);
	ls->olen += a;
	snprintf(ls->opt + ls->olen, b, "%s%s%s", spec, val ? ":" : "", val ? val : "");
	ls->olen += b;
	ls->nopt += 2;
	return 0;
}

/* 0 or -1 with why (a refusal); appends to key at *kl */
static int links_prep(const struct umtl_links *L, const struct elib *own, struct lset *ls, char *key, int *kl,
                      size_t kcap, char *why, size_t wcap)
{
	static const char *const stn[3] = { "vertex", "fragment", "kernel" }, *const lsn[2] = { "functions", "private" };
#define KPUT(...) do { int k_ = snprintf(key + *kl, kcap - (size_t)*kl, __VA_ARGS__); \
	if (k_ < 0 || (size_t)k_ >= kcap - (size_t)*kl) return snprintf(why, wcap, "pipeline descriptor too large"), -1; \
	*kl += k_; } while (0)
	if (*kl < 0 || (size_t)*kl >= kcap)
		return snprintf(why, wcap, "pipeline descriptor too large"), -1;
	memset(ls, 0, offsetof(struct lset, what));
	ls->wlen = ls->olen = 0;
	uint64_t bytes = 0;
	for (uint32_t i = 0; i < L->n; i++) {
		const struct umtl_link_desc *e = &L->e[i];
		const struct umtl_obj *fn = e->fn;
		if (e->list == UMTL_LINK_BINARY) {
			snprintf(why, wcap, "binary linked functions planned");
			return -1;
		}
		if (fn->lib && fn->lib->st) {
			snprintf(why, wcap, "linked function %.80s of a stitched library planned", fn->name);
			return -1;
		}
		struct elib *lib = fn->lib ? fn->lib->eng : NULL;
		if (!lib) {
			snprintf(why, wcap, "library of linked function %s not available", fn->name);
			return -1;
		}
		/* the translator's --link splits at ':' and its NAME at '=' */
		if (strpbrk(fn->name, ":=") || (fn->as_name && strpbrk(fn->as_name, ":="))) {
			snprintf(why, wcap, "linked function %.80s: name not representable to the translator", fn->name);
			return -1;
		}
		char spec[2 * UMTL_MAX_NAME + 2];
		snprintf(spec, sizeof(spec), "%s%s%s", fn->name, fn->as_name ? "=" : "", fn->as_name ? fn->as_name : "");
		int w = snprintf(ls->what + ls->wlen, sizeof(ls->what) - ls->wlen, "%s:%s:%s", stn[e->stage], lsn[e->list],
		                 spec);
		if (w <= 0 || (size_t)w >= sizeof(ls->what) - ls->wlen)
			return snprintf(why, wcap, "linked functions too long"), -1;
		ls->wlen += (size_t)w + 1;
		ls->lib[ls->n++] = lib;
		if (lib != own) {
			uint32_t k = 0;
			while (k < ls->ndl && ls->dl[k] != lib)
				k++;
			if (k == ls->ndl) {
				bytes += lib->len;
				if (ls->ndl == UXL_MAX_LINK_LIBS || bytes > UXL_LINK_BYTES) {
					snprintf(why, wcap, "linked functions from more than %u other libraries or %llu MiB",
					         UXL_MAX_LINK_LIBS, (unsigned long long)(UXL_LINK_BYTES >> 20));
					return -1;
				}
				ls->dl[ls->ndl++] = lib;
			}
		}
		KPUT("L=%s@%llu\n", ls->what + ls->wlen - (size_t)w - 1, (unsigned long long)(lib == own ? 0 : lib->id));
		/* the translator takes one set of constants per NAME[=AS] (in any stage): a function named twice must be
		   made the same way both times */
		int again = 0;
		for (uint32_t k = 0; k < i && !again; k++) {
			const struct umtl_obj *g = L->e[k].fn;
			if (strcmp(g->name, fn->name) || !g->as_name != !fn->as_name || (g->as_name && strcmp(g->as_name, fn->as_name)))
				continue;
			if (g->nfc != fn->nfc || (g->nfc && memcmp(g->fc, fn->fc, g->nfc * sizeof(*g->fc))) ||
			    (g->fn_flags & UMTL_FN_SPECIALIZED) != (fn->fn_flags & UMTL_FN_SPECIALIZED)) {
				snprintf(why, wcap, "linked function %.80s twice with different constants", spec);
				return -1;
			}
			again = 1;
		}
		if (again)
			continue;
		char one[FC_STR];
		for (uint32_t c = 0; c < fn->nfc; c++) {
			if (fc_string(&fn->fc[c], one, sizeof(one)) < 0) {
				snprintf(why, wcap, "function constant %u of linked %s: type %u not representable", c, fn->name,
				         fn->fc[c].type);
				return -1;
			}
			if (lopt_add(ls, "--link-constant", spec, one))
				return snprintf(why, wcap, "linked function constants too large"), -1;
			KPUT("lk=%s:%s\n", spec, one);
		}
		if ((fn->fn_flags & UMTL_FN_SPECIALIZED) && lopt_add(ls, "--link-specialized", spec, NULL))
			return snprintf(why, wcap, "linked function constants too large"), -1;
		KPUT("ls=%u\n", fn->fn_flags & UMTL_FN_SPECIALIZED);
	}
#undef KPUT
	return 0;
}

static int add_waiter(struct pent *p, struct uvk_slot *s, const struct umtl_resp_pso *rp, int joined)
{
	struct waiter *w = calloc(1, sizeof(*w));
	if (!w)
		return -DE_NOMEM;
	w->s = s;
	w->cookie = rp->cookie;
	w->handle = rp->handle;
	w->joined = joined;
	w->next = p->waiters;
	p->waiters = w;
	return 0;
}

static char *dupstr(const char *z)
{
	return z ? strdup(z) : NULL;
}

/* the cached pipeline of (lv, key), or a new build of it (asynchronous with the worker): o->eng holds a reference.
   md NULL: a compute pipeline over the kernel vfn */
static int pso_request(struct uvk_slot *s, struct umtl_obj *o, struct umtl_resp_pso *rp, struct elib *lv,
                       const char *key, size_t kl, const struct umtl_pso_desc *md, const char *vfn, const char *ffn,
                       const char *vd, const char *cs, size_t cs_len, uint32_t ncs, uint32_t max_threads,
                       const struct lset *ls, int stitched)
{
	struct uvk_dev *d = s->d;
	struct pent *p = NULL, **pp;
	for (pp = &d->pcache; *pp; pp = &(*pp)->next)
		if ((*pp)->lib == lv && (*pp)->keylen == (uint32_t)kl && !memcmp((*pp)->key, key, kl)) {
			p = *pp;
			*pp = p->next;           /* move to the front (MRU) */
			p->next = d->pcache;
			d->pcache = p;
			break;
		}
	int async = d->pw && s->h.pso_done;
	if (p && p->pending) {
		/* another slot's request is being built: answer this one when it finishes. Without a pso_done hook this
		   slot cannot wait: it is refused (only test harnesses lack the hook) */
		if (!s->h.pso_done) {
			snprintf(rp->msg, sizeof(rp->msg), "pipeline is being built for another slot");
			return 0;
		}
		if (add_waiter(p, s, rp, 1))
			return -DE_NOMEM;
		pc_use(d, p);
		p->refs++;
		o->eng = p;
		rp->status = UMTL_PSO_DEFERRED;
		return 0;
	}
	if (p) {
		pc_use(d, p);
		p->refs++;
		o->eng = p;
		fill_resp(p, rp, 1);
		return 0;
	}
	if (async && d->pw->queued >= PW_MAX_QUEUED) {
		snprintf(rp->msg, sizeof(rp->msg), "too many pipelines being built (%u)", PW_MAX_QUEUED);
		return 0;
	}
	struct xjob *j = calloc(1, sizeof(*j));
	p = calloc(1, sizeof(*p));
	if (!j || !p || !(p->key = malloc(kl)) || !(j->vfn = dupstr(vfn)) || (ffn && !(j->ffn = dupstr(ffn))) ||
	    (vd[0] && !(j->vd = dupstr(vd))) || (cs_len && !(j->cs = malloc(cs_len))) ||
	    (ls && ls->n && !(j->lwhat = malloc(ls->wlen))) || (ls && ls->olen && !(j->lopt = malloc(ls->olen)))) {
		if (j)
			xjob_free(j);
		if (p)
			free(p->key);
		free(p);
		return -DE_NOMEM;
	}
	memcpy(p->key, key, kl);
	p->keylen = (uint32_t)kl;
	p->pk = (uint32_t)hash64((const uint8_t *)p->key, p->keylen);
	snprintf(p->fn, sizeof(p->fn), "%s", ffn && *ffn ? ffn : vfn);
	if (cs_len)
		memcpy(j->cs, cs, cs_len);
	j->ncs = ncs;
	p->lib = lv;
	lv->refs++;
	if (ls) {
		for (uint32_t i = 0; i < ls->ndl; i++)
			(p->llib[i] = ls->dl[i])->refs++;
		p->nllib = ls->ndl;
		memcpy(j->llink, ls->lib, ls->n * sizeof(ls->lib[0]));
		j->nlink = ls->n;
		if (ls->n)
			memcpy(j->lwhat, ls->what, ls->wlen);
		if (ls->olen)
			memcpy(j->lopt, ls->opt, ls->olen);
		j->nlopt = ls->nopt;
	}
	j->p = p;
	if (md) {
		j->md = *md;
		j->md.vfn = j->md.ffn = NULL;
		j->md.links = NULL;
	} else {
		j->compute = 1;              /* a kernel: no render state (md stays zero) */
		j->max_threads = max_threads;
	}
	j->stitched = stitched;
	j->lib_fd = lv->fd;
	j->lib_len = lv->len;
	j->lib_id = lv->id;
	/* in the cache from the start, so concurrent requests join this build */
	p->refs = 2;                     /* the cache + the build */
	p->cached = 1;
	p->pending = 1;
	p->used_ns = uvki_now_ns();
	p->next = d->pcache;
	d->pcache = p;
	d->npcache++;
	pcache_trim(d, PCACHE_MAX);
	p->refs++;                       /* this PSO object */
	o->eng = p;
	if (async) {
		if (add_waiter(p, s, rp, 0)) {
			/* nobody to answer: finish it as failed right here (the object holds its reference) */
			p->status = -DE_IO;              /* not cached: pent_finish unlinks it */
			snprintf(p->msg, sizeof(p->msg), "out of memory");
			pent_finish(d, j, NULL);
			uvki_pent_unref(d, p);
			xjob_free(j);
			fill_resp(p, rp, 0);
			return 0;
		}
		struct pworker *w = d->pw;
		w->queued++;
		j->t_sub = uvki_now_ns();
		pthread_mutex_lock(&w->lk);
		*w->todo_tail = j;
		w->todo_tail = &j->next;
		pthread_cond_signal(&w->cv);
		pthread_mutex_unlock(&w->lk);
		rp->status = UMTL_PSO_DEFERRED;
		return 0;
	}
	pent_make(d, j);
	pent_finish(d, j, s);
	fill_resp(p, rp, p->disk ? 2 : 0);
	uvki_pent_unref(d, p);           /* the build's reference */
	xjob_free(j);
	return 0;
}


int uvki_render_pso_create(void *e, struct umtl_obj *o, const struct umtl_pso_desc *md, struct umtl_resp_pso *rp)
{
	struct uvk_slot *s = e;
	struct uvk_dev *d = s->d;
	o->eng = NULL;
	rp->status = -DE_NOTSUP;
	if (!d->xlat) {
		snprintf(rp->msg, sizeof(rp->msg), "no shader translator on the host (xnu-um-metald m2v directory)");
		return 0;
	}
	if (!d->shader_ok) {
		snprintf(rp->msg, sizeof(rp->msg), "host GPU lacks %s (shader runtime floor)", d->shader_why);
		return 0;
	}
	if ((md->vfn->lib && md->vfn->lib->st) || (md->ffn && md->ffn->lib && md->ffn->lib->st)) {
		snprintf(rp->msg, sizeof(rp->msg), "stitched function in a render pipeline planned");
		return 0;
	}
	struct elib *lv = md->vfn->lib ? md->vfn->lib->eng : NULL;
	struct elib *lf = md->ffn ? (md->ffn->lib ? md->ffn->lib->eng : NULL) : lv;
	if (!lv || !lf) {
		snprintf(rp->msg, sizeof(rp->msg), "library not available");
		return 0;
	}
	if (lv != lf) {
		snprintf(rp->msg, sizeof(rp->msg), "vertex and fragment functions from different libraries not implemented");
		return 0;
	}
	static char vd[8192], key[KEY_MAX], cs[2 * UMTL_MAX_FCONST * FC_STR];
	vd[0] = 0;
	if ((md->flags & UMTL_PSO_VERTEX_DESC) && vertex_desc_json(md, vd, sizeof(vd), rp->msg, sizeof(rp->msg)))
		return 0;
	const struct umtl_obj *fns[2] = { md->vfn, md->ffn };
	uint32_t ncs = 0;
	size_t cs_len = 0;
	if (fc_collect(fns, cs, sizeof(cs), &ncs, &cs_len, rp->msg, sizeof(rp->msg)))
		return 0;
	/* the cache key: everything that shapes the translation or the VkPipeline */
	int kl = snprintf(key, sizeof(key), "v=%s\nf=%s\nn=%u d=%u s=%u c=%u fl=%u\nvd=%s\n", md->vfn->name,
	                  md->ffn ? md->ffn->name : "", md->ncolor, md->depth_format, md->stencil_format,
	                  md->topology_class, md->flags, vd);
	for (uint32_t i = 0; i < md->ncolor && kl > 0 && (size_t)kl < sizeof(key); i++) {
		const struct umtl_color_blend *c = &md->color[i];
		kl += snprintf(key + kl, sizeof(key) - (size_t)kl, "%u:%u,%u,%u,%u,%u,%u,%u,%u,%u\n", i, c->pixel_format,
		               c->write_mask, c->blend, c->rgb_op, c->alpha_op, c->src_rgb, c->dst_rgb, c->src_alpha,
		               c->dst_alpha);
	}
	for (size_t at = 0; at < cs_len && kl > 0 && (size_t)kl < sizeof(key); at += strlen(cs + at) + 1)
		kl += snprintf(key + kl, sizeof(key) - (size_t)kl, "k=%s\n", cs + at);
	if (kl <= 0 || (size_t)kl >= sizeof(key)) {
		snprintf(rp->msg, sizeof(rp->msg), "pipeline descriptor too large");
		return 0;
	}
	static struct lset ls;
	if (md->links && links_prep(md->links, lv, &ls, key, &kl, sizeof(key), rp->msg, sizeof(rp->msg)))
		return 0;
	return pso_request(s, o, rp, lv, key, (size_t)kl, md, md->vfn->name, md->ffn ? md->ffn->name : NULL, vd, cs, cs_len,
	                   ncs, 0, md->links ? &ls : NULL, 0);
}

/* 0.7: a compute pipeline over a stitched graph: the translator builds the kernel from the graph's spec (the
   pipeline's library), linking every node function (private, by NAME[=AS], with its constants) and the pipeline's
   own linked functions; key "k=" + name, the request, "stitched" and the links. Whatever cannot be built is the
   pipeline's refusal. */
static int stitched_pso_create(struct uvk_slot *s, struct umtl_obj *o, const struct umtl_compute_desc *cd,
                               struct umtl_resp_pso *rp)
{
	const struct umtl_obj *fn = cd->fn;
	const struct umtl_stitched *st = fn->lib->st;
	const struct estitch *es = fn->lib->eng;
	if (!es) {
		snprintf(rp->msg, sizeof(rp->msg), "library not available");
		return 0;
	}
	uint32_t gi = 0;
	while (gi < st->ngraph && strcmp(st->g[gi].name, fn->name))
		gi++;
	if (gi == st->ngraph) {
		snprintf(rp->msg, sizeof(rp->msg), "no graph %.80s in the stitched library", fn->name);
		return 0;
	}
	if (!(st->g[gi].flags & UMTL_STITCH_KERNEL)) {
		rp->status = -DE_INVAL;      /* Metal: the function's type does not match the pipeline */
		snprintf(rp->msg, sizeof(rp->msg), "%.80s is a stitched visible function, not a kernel", fn->name);
		return 0;
	}
	if (fn->nfc || fn->as_name || (fn->fn_flags & UMTL_FN_SPECIALIZED)) {
		snprintf(rp->msg, sizeof(rp->msg), "function constants of stitched function %.80s not implemented", fn->name);
		return 0;
	}
	const struct egraph *eg = &es->g[gi];
	if (!eg->spec) {
		snprintf(rp->msg, sizeof(rp->msg), "%s", eg->why[0] ? eg->why : "library not available");
		return 0;
	}
	uint32_t extra = cd->links ? cd->links->n : 0;
	if (eg->nf + extra > UMTL_MAX_LINKS || eg->nf + extra > UXL_MAX_LINKS) {
		snprintf(rp->msg, sizeof(rp->msg), "stitched graph %.80s: %u node and %u linked functions, more than %u",
		         fn->name, eg->nf, extra, UXL_MAX_LINKS < UMTL_MAX_LINKS ? UXL_MAX_LINKS : UMTL_MAX_LINKS);
		return 0;
	}
	static struct umtl_links L;
	L.pso = o->handle;
	L.n = 0;
	for (uint32_t i = 0; i < eg->nf; i++)
		L.e[L.n++] = (struct umtl_link_desc){ st->fn[eg->f[i]], UMTL_STAGE_COMPUTE, UMTL_LINK_PRIVATE };
	for (uint32_t i = 0; i < extra; i++)
		L.e[L.n++] = cd->links->e[i];
	static char key[KEY_MAX];
	int kl = snprintf(key, sizeof(key), "k=%s\nmt=%u\nstitched\n", fn->name, cd->max_threads);
	static struct lset ls;
	if (links_prep(&L, eg->spec, &ls, key, &kl, sizeof(key), rp->msg, sizeof(rp->msg)))
		return 0;
	return pso_request(s, o, rp, eg->spec, key, (size_t)kl, NULL, fn->name, NULL, "", NULL, 0, 0, cd->max_threads,
	                   &ls, 1);
}

/* 0.5: a compute pipeline: the kernel's translation (one module), shared like render pipelines; key "k=" + name, the
   threads-per-threadgroup request and the function constants */
int uvki_compute_pso_create(void *e, struct umtl_obj *o, const struct umtl_compute_desc *cd, struct umtl_resp_pso *rp)
{
	struct uvk_slot *s = e;
	struct uvk_dev *d = s->d;
	o->eng = NULL;
	rp->status = -DE_NOTSUP;
	if (!d->xlat) {
		snprintf(rp->msg, sizeof(rp->msg), "no shader translator on the host (xnu-um-metald m2v directory)");
		return 0;
	}
	if (!d->shader_ok) {
		snprintf(rp->msg, sizeof(rp->msg), "host GPU lacks %s (shader runtime floor)", d->shader_why);
		return 0;
	}
	if (cd->fn->lib && cd->fn->lib->st)
		return stitched_pso_create(s, o, cd, rp);
	struct elib *lv = cd->fn->lib ? cd->fn->lib->eng : NULL;
	if (!lv) {
		snprintf(rp->msg, sizeof(rp->msg), "library not available");
		return 0;
	}
	static char key[KEY_MAX], cs[UMTL_MAX_FCONST * FC_STR];
	const struct umtl_obj *fns[2] = { cd->fn, NULL };
	uint32_t ncs = 0;
	size_t cs_len = 0;
	if (fc_collect(fns, cs, sizeof(cs), &ncs, &cs_len, rp->msg, sizeof(rp->msg)))
		return 0;
	int kl = snprintf(key, sizeof(key), "k=%s\nmt=%u\n", cd->fn->name, cd->max_threads);
	for (size_t at = 0; at < cs_len && kl > 0 && (size_t)kl < sizeof(key); at += strlen(cs + at) + 1)
		kl += snprintf(key + kl, sizeof(key) - (size_t)kl, "k=%s\n", cs + at);
	if (kl <= 0 || (size_t)kl >= sizeof(key)) {
		snprintf(rp->msg, sizeof(rp->msg), "pipeline descriptor too large");
		return 0;
	}
	static struct lset ls;
	if (cd->links && links_prep(cd->links, lv, &ls, key, &kl, sizeof(key), rp->msg, sizeof(rp->msg)))
		return 0;
	return pso_request(s, o, rp, lv, key, (size_t)kl, NULL, cd->fn->name, NULL, "", cs, cs_len, ncs,
	                   cd->max_threads, cd->links ? &ls : NULL, 0);
}

void uvki_destroy_m3(struct uvk_slot *s, struct umtl_obj *o)
{
	if (o->type == UMTL_OBJ_LIBRARY && o->st) {
		estitch_free(s->d, o->eng);  /* 0.7: the specs (cached pipelines hold their own references) */
	} else if (o->type == UMTL_OBJ_LIBRARY) {
		lib_unref(s->d, o->eng);     /* GPU work never reads library bytes: no deferral */
	} else if ((o->type == UMTL_OBJ_RENDER_PSO || o->type == UMTL_OBJ_COMPUTE_PSO) && o->eng) {
		if (s->pso == o->eng)
			s->pso = NULL;
		if (s->cpso == o->eng)
			s->cpso = NULL;
		struct garbage g = { .type = G_PENT, .u.pent = o->eng };
		uvki_defer(s, g);            /* the open CB (or submitted work) may still use the VkPipeline */
	}
	o->eng = NULL;
}

/* ------------------------------------------------------------------ slot state */
static int host_buffer(struct uvk_dev *d, uint64_t size, VkBuffer *vk, VkDeviceMemory *mem, void **map, uint64_t *addr)
{
	VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = d->buf_usage };
	if (vkCreateBuffer(d->dev, &bci, NULL, vk) != VK_SUCCESS)
		return -DE_NOMEM;
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(d->dev, *vk, &mr);
	if (uvki_alloc(d, &mr, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1, mem)) {
		vkDestroyBuffer(d->dev, *vk, NULL);
		return -DE_NOMEM;
	}
	if (vkBindBufferMemory(d->dev, *vk, *mem, 0) != VK_SUCCESS ||
	    vkMapMemory(d->dev, *mem, 0, VK_WHOLE_SIZE, 0, map) != VK_SUCCESS) {
		vkDestroyBuffer(d->dev, *vk, NULL);
		uvki_FreeMemory(d, *mem);
		return -DE_NOMEM;
	}
	*addr = uvki_buffer_address(d, *vk);
	return 0;
}

int uvki_slot_m3_init(struct uvk_slot *s)
{
	s->acur = -1;
	if (!s->d->bda)
		return 0;
	void *map;
	if (host_buffer(s->d, ZERO_BYTES, &s->zero_vk, &s->zero_mem, &map, &s->zero_addr))
		return -DE_NOMEM;
	memset(map, 0, ZERO_BYTES);
	return 0;
}

void uvki_slot_m3_fini(struct uvk_slot *s)
{
	struct uvk_dev *d = s->d;
	drop_waiters(s);
	for (uint32_t i = 0; i < s->nach; i++) {
		vkDestroyBuffer(d->dev, s->ach[i].vk, NULL);
		uvki_FreeMemory(d, s->ach[i].mem);
	}
	free(s->ach);
	if (s->bpool)
		vkDestroyDescriptorPool(d->dev, s->bpool, NULL);   /* frees bset */
	for (uint32_t i = 0; i < s->ncsmp; i++)   /* the CBs that used them retired: the slot is closing */
		for (int k = 0; k < 3; k++)
			uvki_DestroySampler(d, s->csmp[i].vk[k]);
	free(s->csmp);
	free(s->tfree);
	free(s->sfree);
	if (s->zero_vk) {
		vkDestroyBuffer(d->dev, s->zero_vk, NULL);
		uvki_FreeMemory(d, s->zero_mem);
	}
}

void uvki_arena_retire(struct uvk_slot *s, uint64_t value)
{
	for (uint32_t i = 0; i < s->nach; i++)
		if (s->ach[i].epoch == s->epoch)
			s->ach[i].busy = value;
	s->acur = -1;
}

void uvki_unbind(struct uvk_slot *s, struct umtl_obj *buf)
{
	for (unsigned st = 0; st < 3; st++)
		for (unsigned i = 0; i < UMTL_MAX_VBUF; i++)
			if (s->bind[st][i].kind == 1 && s->bind[st][i].obj == buf)
				memset(&s->bind[st][i], 0, sizeof(s->bind[st][i]));
}

void uvki_pass_begin(struct uvk_slot *s, const VkFormat *fmt, uint32_t ncolor, VkFormat dfmt, VkFormat sfmt,
                     uint32_t w, uint32_t h)
{
	memset(s->bind, 0, sizeof(s->bind));
	memset(s->tex, 0, sizeof(s->tex));
	memset(s->smp, 0, sizeof(s->smp));
	memset(s->pass_fmt, 0, sizeof(s->pass_fmt));
	memcpy(s->pass_fmt, fmt, ncolor * sizeof(*fmt));
	s->pass_ncolor = ncolor;
	s->pass_dfmt = dfmt;
	s->pass_sfmt = sfmt;
	/* Metal's default depth/stencil state: compare always, no depth write, stencil faces always/keep, masks 0xff */
	memset(&s->dss, 0, sizeof(s->dss));
	s->dss.depth_compare = 7;
	s->pass_w = w;
	s->pass_h = h;
	s->prof.passes++;                /* h18 */
	if ((uint64_t)w * h > (uint64_t)s->prof.maxw * s->prof.maxh) {
		s->prof.maxw = w;
		s->prof.maxh = h;
		s->prof.fmt0 = ncolor ? (uint32_t)fmt[0] : 0;
	}
	s->pso = NULL;
	s->bound_pipe = VK_NULL_HANDLE;
	s->dyn_dirty = 1;
	/* Metal defaults: the whole target, depth 0..1, no culling, clockwise front faces */
	s->vp = (VkViewport){ 0.0f, (float)h, (float)w, -(float)h, 0.0f, 1.0f };
	s->sc = (VkRect2D){ { 0, 0 }, { w, h } };
	s->cull = 0;
	s->winding = 0;
}

/* ------------------------------------------------------------------ encoder state */
int uvki_set_render_pso(void *e, struct umtl_obj *pso)
{
	struct uvk_slot *s = e;
	s->pso = pso->eng;
	return 0;
}

int uvki_set_buffer(void *e, uint32_t stage, uint32_t index, struct umtl_obj *buf, uint64_t off)
{
	struct uvk_slot *s = e;
	struct bindrec *b = &s->bind[stage][index];
	memset(b, 0, sizeof(*b));
	if (!buf)
		return 0;
	struct ebuf *eb = buf->eng;
	if (!eb)
		return -DE_NOENT;
	b->kind = 1;
	b->obj = buf;
	b->mem = eb->mem;
	b->ro = eb->mem && eb->mem->readonly;
	b->vk = eb->vk;
	b->vkoff = eb->delta + off;
	b->addr = eb->addr ? eb->addr + eb->delta + off : 0;
	b->off = off;
	b->len = buf->length - off;
	return 0;
}

/* n bytes of the slot's inline arena (host-visible, device-addressable), ARENA_ALIGN aligned, alive until the CB
   that uses them retires */
static int arena_alloc(struct uvk_slot *s, uint32_t n, struct achunk **out, uint32_t *off)
{
	struct uvk_dev *d = s->d;
	uint32_t need = (n + ARENA_ALIGN - 1) & ~(ARENA_ALIGN - 1);
	if (need > ARENA_CHUNK)
		return -DE_INVAL;
	if (s->acur < 0 || s->aoff + need > ARENA_CHUNK) {
		uint64_t done = 0;
		vkGetSemaphoreCounterValue(d->dev, d->tl, &done);
		s->acur = -1;
		for (uint32_t i = 0; i < s->nach && s->acur < 0; i++)
			if (s->ach[i].epoch != s->epoch && s->ach[i].busy <= done)
				s->acur = (int)i;
		if (s->acur < 0) {
			if (s->nach == ARENA_MAX)
				return -DE_NOMEM;    /* > 16 MiB of setBytes data in flight */
			GROW(s->ach, s->nach, s->capach);
			struct achunk *c = &s->ach[s->nach];
			memset(c, 0, sizeof(*c));
			void *map;
			if (host_buffer(d, ARENA_CHUNK, &c->vk, &c->mem, &map, &c->addr))
				return -DE_NOMEM;
			c->map = map;
			s->acur = (int)s->nach++;
		}
		s->ach[s->acur].epoch = s->epoch;
		s->aoff = 0;
	}
	*out = &s->ach[s->acur];
	*off = s->aoff;
	s->aoff += need;
	return 0;
}

int uvki_set_bytes(void *e, uint32_t stage, uint32_t index, const void *src, uint32_t n)
{
	struct uvk_slot *s = e;
	struct achunk *c;
	uint32_t off;
	int rc = arena_alloc(s, n, &c, &off);
	if (rc)
		return rc;
	memcpy(c->map + off, src, n);
	struct bindrec *b = &s->bind[stage][index];
	memset(b, 0, sizeof(*b));
	b->kind = 2;
	b->vk = c->vk;
	b->vkoff = off;
	b->addr = c->addr ? c->addr + off : 0;
	b->len = n;
	return 0;
}

int uvki_set_viewport(void *e, const float v[6])
{
	struct uvk_slot *s = e;
	float zn = v[4] < 0 ? 0 : v[4] > 1 ? 1 : v[4], zf = v[5] < 0 ? 0 : v[5] > 1 ? 1 : v[5];
	s->vp = (VkViewport){ v[0], v[1] + v[3], v[2], -v[3], zn, zf };   /* Metal y-down: negative Vulkan height */
	s->dyn_dirty = 1;
	return 0;
}

int uvki_set_scissor(void *e, const uint32_t r[4])
{
	struct uvk_slot *s = e;
	s->sc = (VkRect2D){ { (int32_t)r[0], (int32_t)r[1] }, { r[2], r[3] } };
	s->dyn_dirty = 1;
	return 0;
}

int uvki_set_raster(void *e, uint32_t cull, uint32_t winding, uint32_t fill)
{
	struct uvk_slot *s = e;
	(void)fill;                      /* the decoder accepts MTLTriangleFillModeFill only */
	s->cull = cull;
	s->winding = winding;
	s->dyn_dirty = 1;
	return 0;
}

const char *uvk_slot_skip_why(struct uvk_slot *s) { return s->skip_why; }

int uvki_set_depth_stencil(void *e, const struct umtl_set_depth_stencil *r)
{
	struct uvk_slot *s = e;
	s->dss = *r;
	s->dyn_dirty = 1;
	return 0;
}

/* ------------------------------------------------------------------ draw */
static int skip(struct uvk_slot *s, const char *why)
{
	s->skip_why = why;
	if (s->h.st)
		s->h.st->draws_skipped++;
	return 0;
}

static void set_dynamic(struct uvk_slot *s, const struct uplan *pl, VkPrimitiveTopology topo)
{
	VkCommandBuffer cb = s->cur;
	const VkBool32 hd = s->pass_dfmt != VK_FORMAT_UNDEFINED, hs = s->pass_sfmt != VK_FORMAT_UNDEFINED;
	const struct umtl_stencil_face *fc[2] = { &s->dss.front, &s->dss.back };
	for (uint32_t i = 0; i < pl->ndyn; i++) {
		switch (pl->dyn[i]) {
		case VK_DYNAMIC_STATE_VIEWPORT: vkCmdSetViewport(cb, 0, 1, &s->vp); break;
		case VK_DYNAMIC_STATE_SCISSOR: vkCmdSetScissor(cb, 0, 1, &s->sc); break;
		case VK_DYNAMIC_STATE_DEPTH_BIAS: vkCmdSetDepthBias(cb, 0.0f, 0.0f, 0.0f); break;
		case VK_DYNAMIC_STATE_BLEND_CONSTANTS: { const float k[4] = { 0, 0, 0, 0 }; vkCmdSetBlendConstants(cb, k); break; }
		case VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK:
			vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_BIT, fc[0]->enabled ? fc[0]->read_mask : 0xff);
			vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_BACK_BIT, fc[1]->enabled ? fc[1]->read_mask : 0xff);
			break;
		case VK_DYNAMIC_STATE_STENCIL_WRITE_MASK:
			vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_BIT, fc[0]->enabled ? fc[0]->write_mask : 0xff);
			vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_BACK_BIT, fc[1]->enabled ? fc[1]->write_mask : 0xff);
			break;
		case VK_DYNAMIC_STATE_STENCIL_REFERENCE:
			vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_BIT, s->dss.ref_front);
			vkCmdSetStencilReference(cb, VK_STENCIL_FACE_BACK_BIT, s->dss.ref_back);
			break;
		case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE: vkCmdSetDepthBiasEnable(cb, VK_FALSE); break;
		case VK_DYNAMIC_STATE_CULL_MODE:
			vkCmdSetCullMode(cb, s->cull == 1 ? VK_CULL_MODE_FRONT_BIT : s->cull == 2 ? VK_CULL_MODE_BACK_BIT :
			                 VK_CULL_MODE_NONE);
			break;
		case VK_DYNAMIC_STATE_FRONT_FACE:   /* the translator's convention: Metal winding = Vulkan face of that name */
			vkCmdSetFrontFace(cb, s->winding ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
			break;
		case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY: vkCmdSetPrimitiveTopology(cb, topo); break;
		case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE: vkCmdSetPrimitiveRestartEnable(cb, restart_for(s->d, topo)); break;
		/* Metal tests depth whenever the pass has a depth attachment (compare always + no write: a no-op) and
		   stencil whenever it has a stencil one; MTLCompareFunction / MTLStencilOperation = VkCompareOp / VkStencilOp */
		case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE: vkCmdSetDepthTestEnable(cb, hd); break;
		case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE: vkCmdSetDepthWriteEnable(cb, hd && s->dss.depth_write); break;
		case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP:
			vkCmdSetDepthCompareOp(cb, hd ? (VkCompareOp)s->dss.depth_compare : VK_COMPARE_OP_ALWAYS);
			break;
		case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE: vkCmdSetStencilTestEnable(cb, hs); break;
		case VK_DYNAMIC_STATE_STENCIL_OP:
			for (int k = 0; k < 2; k++) {
				const struct umtl_stencil_face *f = fc[k];
				vkCmdSetStencilOp(cb, k ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT,
				                  f->enabled ? (VkStencilOp)f->fail : VK_STENCIL_OP_KEEP,
				                  f->enabled ? (VkStencilOp)f->pass : VK_STENCIL_OP_KEEP,
				                  f->enabled ? (VkStencilOp)f->depth_fail : VK_STENCIL_OP_KEEP,
				                  f->enabled ? (VkCompareOp)f->compare : VK_COMPARE_OP_ALWAYS);
			}
			break;
		default: break;                /* uplan_parse admits only the states above */
		}
	}
}

/* everything a draw needs but the draw command itself; 1: skipped (counted), 0: recorded up to the draw, <0 error */
static int bset_ensure(struct uvk_slot *s);   /* set 1 of the slot (below) */
static int csampler_index(struct uvk_slot *s, const struct uplan_field *f);

/* 0.5: integer_channels_word() (metal2vulkan metal/format): byte c 32 - bits of channel c of an integer format
   narrower than 32 bits, else 0. The integer formats umtl_pixfmt has: R8Uint, R32Uint */
static uint32_t tex_intch(uint32_t mtl)
{
	return mtl == 13 ? 0x18181818u : 0;
}

/* what a draw's or a dispatch's shaders read: the bound slots checked, the push block and parameter blocks filled
   (a dispatch's DispatchRegion left to it), the guest memory recorded; 1: skipped (counted), 0: ready, <0 error */
struct pargs {
	uint8_t push[256];
	int region_off;                  /* DispatchRegion's offset in push (-1: none) */
	uint32_t nwritten;
	struct umtl_obj *written[UP_MAX_TEX];   /* textures a kernel writes */
};

static int args_prep(struct uvk_slot *s, const struct uplan *pl, struct pargs *a)
{
	/* what the shaders touch: bound, in bounds, aligned, writable where written */
	for (uint32_t i = 0; i < pl->nslots; i++) {
		const struct uplan_slot *u = &pl->slot[i];
		const struct bindrec *b = &s->bind[u->stage][u->index];
		if (u->bounded && (!b->kind || (uint64_t)u->win_start + u->win_len > b->len))
			return 1 + skip(s, "bound buffer smaller than the shader's window");
		if (b->kind && u->align && (b->addr % u->align))
			return 1 + skip(s, "buffer offset misaligned for the shader");
		if (b->kind && u->write && b->ro)
			return 1 + skip(s, "shader writes a read-only buffer");
		if (b->kind && u->write)
			s->gwrite = 1;   /* later uploads stay in order with this draw (uvki_tex_sample_prep) */
		if (b->kind && !b->addr)
			return 1 + skip(s, "buffer without a device address");
	}
	/* textures: the shader's view type must be the bound texture's (Metal's rule; else Vulkan's is undefined); a
	   kernel's reads need ShaderRead, its writes ShaderWrite and the storage image (0.5) */
	for (uint32_t i = 0; i < pl->nres; i++) {
		const struct uplan_rslot *r = &pl->res[i];
		if (r->sampler)
			continue;
		struct umtl_obj *t = s->tex[r->stage][r->index];
		if (t && t->tex_type != r->tex_type && !(r->tex_type == UMTL_TEX_2D && t->tex_type == UMTL_TEX_2D_ARRAY &&
		    t->layers == 1))
			return 1 + skip(s, "bound texture's type is not the shader's");
		if (!t)
			continue;
		const struct etex *et = t->eng;
		if (r->read && !r->storage && (!(t->usage & UMTL_USAGE_SHADER_READ) || !et->sampled))
			return 1 + skip(s, "texture read without ShaderRead usage");
		if ((r->write || r->storage) && (!(t->usage & UMTL_USAGE_SHADER_WRITE) || !et->storage))
			return 1 + skip(s, "texture written without ShaderWrite usage (or not storable on the host)");
		if (r->write && a->nwritten < UP_MAX_TEX)
			a->written[a->nwritten++] = t;
	}
	/* push block, and each stage's parameter block (argument table) in the arena */
	uint8_t *push = a->push;
	memset(push, 0, sizeof(a->push));
	uint8_t *tab[3] = { NULL, NULL, NULL };
	uint64_t tab_addr[3] = { 0, 0, 0 };
	a->region_off = -1;
	for (int st = 0; st < 3; st++) {
		if (!pl->atab[st])
			continue;
		struct achunk *c;
		uint32_t off;
		int rc = arena_alloc(s, pl->atab[st], &c, &off);
		if (rc)
			return rc == -DE_NOMEM ? rc : 1 + skip(s, "argument table larger than an arena chunk");
		if (!c->addr)
			return 1 + skip(s, "argument table without a device address");
		tab[st] = c->map + off;
		tab_addr[st] = c->addr + off;
		memset(tab[st], 0, pl->atab[st]);
	}
	for (uint32_t i = 0; i < pl->nfields; i++) {
		const struct uplan_field *f = &pl->f[i];
		const struct bindrec *b = &s->bind[f->slot_stage][f->slot_index];
		uint64_t v = 0;
		switch (f->kind) {
		case UPF_ATAB_ADDR:
			v = tab_addr[f->push_stage];
			break;
		case UPF_CSAMPLER: {
			int idx = csampler_index(s, f);
			if (idx == -DE_NOTSUP)
				return 1 + skip(s, "constexpr sampler state not implemented (bicubic or min/max reduction)");
			if (idx == -DE_NOMEM)
				return 1 + skip(s, "out of sampler elements for constexpr samplers");
			if (idx < 0)
				return idx;
			v = (uint32_t)idx;
			break;
		}
		case UPF_SLOT_BASE:
			v = (b->kind ? b->addr : s->zero_addr) - (1ull << 31);   /* address_word(): the translator's bias */
			break;
		case UPF_SLOT_BOUNDS: {
			uint64_t lo = b->kind == 1 ? b->off : 0, len = b->kind == 1 ? b->obj->length : b->kind == 2 ? b->len : 0;
			if (lo > UINT32_MAX || len > UINT32_MAX)
				return 1 + skip(s, "buffer beyond 4 GiB on a bounds-checked slot");
			v = lo | (len << 32);
			break;
		}
		case UPF_ZERO_ADDRESS:
			v = s->zero_addr;
			break;
		case UPF_TEX_ID: {
			const struct umtl_obj *t = s->tex[f->slot_stage][f->slot_index];
			const struct etex *et = t ? t->eng : NULL;
			v = et && et->bidx ? et->bidx | (uint64_t)et->word << 32 : 0;   /* nil: element 0, the null image */
			break;
		}
		case UPF_SMP_ID: {
			const struct umtl_obj *m = s->smp[f->slot_stage][f->slot_index];
			const struct esmp *em = m ? m->eng : NULL;
			v = em && em->bidx ? em->bidx | (uint64_t)em->word << 32 : 0;   /* nil: the default sampler */
			break;
		}
		case UPF_TEX_INTCH: {            /* 0.5: integer_channels_word() of the bound storage texture */
			const struct umtl_obj *t = s->tex[f->slot_stage][f->slot_index];
			v = t ? tex_intch(t->fmt->mtl) : 0;
			break;
		}
		case UPF_DISPATCH_REGION:        /* 0.5: per region, at the dispatch */
			a->region_off = (int)f->offset;
			continue;
		}
		if (f->in_table)
			memcpy(tab[f->push_stage] + f->offset, &v, f->size);
		else
			memcpy(push + f->offset, &v, f->size);
	}
	for (uint32_t i = 0; i < pl->nslots; i++) {
		const struct bindrec *b = &s->bind[pl->slot[i].stage][pl->slot[i].index];
		if (b->kind == 1) {
			int rc = uvki_use_mem(s, b->mem);
			if (rc)
				return rc;
		}
	}
	return 0;
}

/* h18: a draw went into the open command buffer: its profile (per pipeline, the first CBPROF_NP) */
static void prof_add(struct uvk_slot *s, struct pent *p, uint64_t px)
{
	struct cbprof *c = &s->prof;
	int *drawn = p->vs ? &p->vs->drawn : &p->drawn;
	if (!*drawn) {
		*drawn = 1;
		c->firsts++;
		if (s->d->jw)
			uvki_jw_first(s->d, p->pk, c);   /* h29 */
	}
	uint32_t i = 0;
	while (i < c->np && c->p[i].pk != p->pk)
		i++;
	if (i == c->np) {
		if (c->np == CBPROF_NP) {
			c->other_draws++;
			return;
		}
		c->np++;
		c->p[i].pk = p->pk;
		c->p[i].draws = 0;
		c->p[i].px = 0;
		snprintf(c->p[i].fn, sizeof(c->p[i].fn), "%s", p->fn);
	}
	c->p[i].draws++;
	c->p[i].px += px;
}

static void prof_draw(struct uvk_slot *s, uint64_t verts)
{
	uint64_t px = (uint64_t)s->pass_w * s->pass_h;
	s->prof.draws++;
	s->prof.verts += verts;
	s->prof.px += px;
	prof_add(s, s->pso, px);
}

int uvk_slow_take(struct uvk_dev *d, void **ctx, char *out, size_t cap)
{
	struct slowcb w;
	uint32_t lost;
	pthread_mutex_lock(&d->lk);
	if (!d->nslow) {
		pthread_mutex_unlock(&d->lk);
		return 0;
	}
	w = d->slow[0];
	memmove(&d->slow[0], &d->slow[1], (d->nslow - 1) * sizeof(d->slow[0]));
	d->nslow--;
	lost = d->slow_lost;
	d->slow_lost = 0;
	pthread_mutex_unlock(&d->lk);
	*ctx = w.ctx;
	const struct cbprof *c = &w.prof;
	char rq[160];
#if UMTL_RQ_SAMPLE
	if (w.rq_n)
		snprintf(rq, sizeof(rq), "run-queue delay %.0f ms summed over %u metald threads while it ran (schedstat, "
		         "unreliable on this host)", w.rq_ns / 1e6, w.rq_n);
	else
#endif
		snprintf(rq, sizeof(rq), "run-queue delay not sampled");
	int n = snprintf(out, cap, "done at %llu ms, started at %llu ms (CLOCK_MONOTONIC); %s; exec %.0f ms (submit to "
	                 "done %.0f ms, %u ahead): %u passes, largest %ux%u fmt %u, "
	                 "%u draws, %llu vertices, %.1f Mpx targeted, %u dispatches, %.1f M threads; pipelines (Mpx or M "
	                 "threads; %u first uses):", (unsigned long long)(w.t_done_ns / 1000000ull),
	                 (unsigned long long)((w.t_done_ns - w.exec_ns) / 1000000ull), rq, w.exec_ns / 1e6,
	                 w.wall_ns / 1e6, w.ahead, c->passes, c->maxw,
	                 c->maxh, c->fmt0, c->draws, (unsigned long long)c->verts, c->px / 1e6, c->dispatches,
	                 c->threads / 1e6, c->firsts);
	for (uint32_t i = 0; i < c->np && n > 0 && (size_t)n < cap; i++)
		n += snprintf(out + n, cap - (size_t)n, " p:%08x %s x%u %.1f Mpx;", c->p[i].pk, c->p[i].fn,
		              c->p[i].draws, c->p[i].px / 1e6);
	if (n > 0 && (size_t)n < cap && (c->other_draws || lost))
		snprintf(out + n, cap - (size_t)n, " +%u draws of other pipelines%s", c->other_draws,
		         lost ? "; earlier slow command buffers not logged" : "");
	return 1;
}

static int draw_prep(struct uvk_slot *s, uint32_t primitive)
{
	struct uvk_dev *d = s->d;
	struct pent *p = s->pso;
	struct umtl_draw_desc dd0 = { primitive, 0, 0, 0, 0 }, *dd = &dd0;
	if (p && p->pending)
		return 1 + skip(s, "pipeline still being built");
	if (!p || p->status || !p->pipe)
		return 1 + skip(s, "pipeline failed to build");
	if (p->stage_bytes >= PW_BIG_STAGE_BYTES && !(p->vs ? p->vs->drawn : p->drawn) && !draw_room(d, p, &s->prof))
		return 1 + skip(s, "first draw of a large shader without room under RLIMIT_DATA (h30)");
	const struct uplan *pl = &p->plan;
	if (s->pass_ncolor != p->ncolor || memcmp(s->pass_fmt, p->fmt, p->ncolor * sizeof(VkFormat)))
		return 1 + skip(s, "render pass attachments do not match the pipeline");
	if (s->pass_dfmt != p->dfmt || s->pass_sfmt != p->sfmt)
		return 1 + skip(s, "render pass depth/stencil attachments do not match the pipeline");
	static const VkPrimitiveTopology prim[5] = { VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
		VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
	VkPrimitiveTopology topo = prim[dd->primitive];
	if (dyn_has(pl, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY) ? topo_class(topo) != p->topo_class : topo != pl->topology)
		return 1 + skip(s, "primitive type outside the pipeline's topology class");
	/* viewport within the device's limits (Metal leaves an out-of-range viewport undefined) */
	if (!(s->vp.width > 0.0f) || s->vp.width > (float)d->lim.maxViewportDimensions[0] ||
	    -s->vp.height > (float)d->lim.maxViewportDimensions[1] || s->vp.height == 0.0f ||
	    s->vp.x < d->lim.viewportBoundsRange[0] || s->vp.x + s->vp.width > d->lim.viewportBoundsRange[1] ||
	    s->vp.y + s->vp.height < d->lim.viewportBoundsRange[0] || s->vp.y > d->lim.viewportBoundsRange[1])
		return 1 + skip(s, "viewport outside the device limits");
	struct pargs args, *a = &args;
	a->nwritten = 0;
	int rc = args_prep(s, pl, a);
	if (rc)
		return rc;
	uint8_t *push = a->push;
	VkBuffer vbuf[31];
	VkDeviceSize voff[31];
	for (uint32_t i = 0; i < pl->nbind; i++) {
		const struct bindrec *b = &s->bind[UMTL_STAGE_VERTEX][pl->bind[i].buffer_index];
		if (!b->kind)
			return 1 + skip(s, "vertex buffer not bound");
		vbuf[i] = b->vk;
		voff[i] = b->vkoff;
	}
	for (uint32_t i = 0; i < pl->nbind; i++) {
		const struct bindrec *b = &s->bind[UMTL_STAGE_VERTEX][pl->bind[i].buffer_index];
		if (b->kind == 1) {
			int rc = uvki_use_mem(s, b->mem);
			if (rc)
				return rc;
		}
	}
	/* record */
	VkCommandBuffer cb = s->cur;
	if (s->bound_pipe != p->pipe) {
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipe);
		s->bound_pipe = p->pipe;
		s->dyn_dirty = 1;
	}
	const int dirty = s->dyn_dirty;
	if (s->dyn_dirty || dyn_has(pl, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY)) {
		set_dynamic(s, pl, topo);
		s->dyn_dirty = 0;
	}
	/* h15: what the pipeline's VkPipeline (perhaps shared) leaves to us: whenever another pipeline was bound, or
	   the pass (and with it the command buffer state) began again */
	if (p->dx && (dirty || s->dx_pent != p)) {
		if ((p->dx & DX_BLEND) && p->ncolor) {
			d->setBlendEnable(cb, 0, p->ncolor, p->ben);
			d->setBlendEquation(cb, 0, p->ncolor, p->beq);
			d->setWriteMask(cb, 0, p->ncolor, p->wmask);
		}
		if (p->dx & DX_A2C)
			d->setA2C(cb, p->a2c);
		if (p->dx & DX_DISCARD)
			vkCmdSetRasterizerDiscardEnable(cb, p->discard);
		s->dx_pent = p;
	}
	for (uint32_t i = 0; i < pl->nbind; i++)
		vkCmdBindVertexBuffers(cb, pl->bind[i].binding, 1, &vbuf[i], &voff[i]);
	if (pl->bindless) {
		int rc = s->bset ? 0 : bset_ensure(s);
		if (rc)
			return rc;
		vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 1, 1, &s->bset, 0, NULL);
	}
	for (uint32_t i = 0; i < p->npush; i++)
		vkCmdPushConstants(cb, p->layout, p->push[i].stages, p->push[i].offset, p->push[i].size,
		                   push + p->push[i].offset);
	return 0;
}

int uvki_draw(void *e, const struct umtl_draw_desc *dd)
{
	struct uvk_slot *s = e;
	int rc = draw_prep(s, dd->primitive);
	if (rc)
		return rc < 0 ? rc : 0;
	vkCmdDraw(s->cur, dd->vertex_count, dd->instance_count, dd->vertex_start, dd->base_instance);
	prof_draw(s, (uint64_t)dd->vertex_count * dd->instance_count);
	return 0;
}

int uvki_draw_indexed(void *e, const struct umtl_draw_indexed_desc *dd)
{
	struct uvk_slot *s = e;
	struct ebuf *ib;
	int rc = uvki_buf_use(s, dd->ibuf, &ib);
	if (rc)
		return rc;
	rc = draw_prep(s, dd->primitive);
	if (rc)
		return rc < 0 ? rc : 0;
	vkCmdBindIndexBuffer(s->cur, ib->vk, ib->delta + dd->index_offset,
	                     dd->index_type ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
	vkCmdDrawIndexed(s->cur, dd->index_count, dd->instance_count, 0, dd->base_vertex, dd->base_instance);
	prof_draw(s, (uint64_t)dd->index_count * dd->instance_count);
	return 0;
}


/* ------------------------------------------------------------------ dispatch (0.5) */
void uvki_cpass_begin(struct uvk_slot *s)
{
	memset(s->bind[UMTL_STAGE_COMPUTE], 0, sizeof(s->bind[UMTL_STAGE_COMPUTE]));
	memset(s->tex[UMTL_STAGE_COMPUTE], 0, sizeof(s->tex[UMTL_STAGE_COMPUTE]));
	memset(s->smp[UMTL_STAGE_COMPUTE], 0, sizeof(s->smp[UMTL_STAGE_COMPUTE]));
	s->cpso = NULL;
	s->in_cp = 1;
}

int uvki_set_compute_pso(void *e, struct umtl_obj *pso)
{
	struct uvk_slot *s = e;
	s->cpso = pso->eng;
	return 0;
}

/* Metal's grid as regions the pipeline's variants run: per axis the whole threadgroups (at the call's size) and,
   for dispatchThreads, the threads left past them (one threadgroup at the size of what is left: Metal's partial
   threadgroup, whose threads_per_threadgroup is the remainder); each region's DispatchRegion states its first
   threadgroup, Metal's nominal size and threads per grid. Group counts past the device's are split the same way. */
struct axis_piece { uint32_t base, count, local; };

int uvki_dispatch(void *e, const struct umtl_dispatch_desc *dd)
{
	struct uvk_slot *s = e;
	struct uvk_dev *d = s->d;
	struct pent *p = s->cpso;
	if (p && p->pending)
		return skip(s, "pipeline still being built");
	if (!p || p->status || !p->compute || !p->nvar)
		return skip(s, "pipeline failed to build");
	const struct uplan *pl = &p->plan;
	uint32_t n = dd->tg[0] * dd->tg[1] * dd->tg[2];   /* <= 1024 each, <= 1024 in all (the decoder) */
	if (n > p->max_threads)
		return skip(s, "threadgroup larger than the pipeline's maxTotalThreadsPerThreadgroup");
	if (pl->static_tg_mem + (uint64_t)dd->threadgroup_mem > d->lim.maxComputeSharedMemorySize)
		return skip(s, "threadgroup memory beyond the device limit");
	int grid = dd->grid[0] || dd->grid[1] || dd->grid[2];
	struct axis_piece pc[3][2];
	uint32_t npc[3], threads[3];
	for (int a = 0; a < 3; a++) {
		uint32_t full = grid ? dd->grid[a] / dd->tg[a] : dd->groups[a], rem = grid ? dd->grid[a] % dd->tg[a] : 0;
		threads[a] = grid ? dd->grid[a] : dd->groups[a] * dd->tg[a];   /* wraps as Metal's uint does */
		npc[a] = 0;
		if (full)
			pc[a][npc[a]++] = (struct axis_piece){ 0, full, dd->tg[a] };
		if (rem)
			pc[a][npc[a]++] = (struct axis_piece){ full, 1, rem };
	}
	/* every region's VkPipeline first (a region refused refuses the whole dispatch: nothing recorded) */
	VkPipeline pipes[8];
	uint32_t nreg = 0;
	for (uint32_t z = 0; z < npc[2]; z++)
		for (uint32_t y = 0; y < npc[1]; y++)
			for (uint32_t x = 0; x < npc[0]; x++, nreg++) {
				uint32_t l[3] = { pc[0][x].local, pc[1][y].local, pc[2][z].local };
				if (pl->local_multiple && (l[0] * l[1] * l[2]) % pl->local_multiple)
					return skip(s, "threadgroup not a multiple of the kernel's subgroup requirement");
				const char *why = NULL;
				if (!(pipes[nreg] = variant_get(d, p, l, &why)))
					return skip(s, why);
			}
	if (!pl->writes_memory)
		return 0;                    /* provably no effect a program can observe (interface.writes_memory) */
	struct pargs args, *a = &args;
	a->nwritten = 0;
	int rc = args_prep(s, pl, a);
	if (rc)
		return rc < 0 ? rc : 0;
	VkCommandBuffer cb = s->cur;
	if (pl->bindless) {
		rc = s->bset ? 0 : bset_ensure(s);
		if (rc)
			return rc;
	}
	uint32_t word[8] = { 0, 0, 0, (dd->tg[0] - 1) | (dd->tg[1] - 1) << 10 | (dd->tg[2] - 1) << 20,
	                     threads[0], threads[1], threads[2], 0 };
	nreg = 0;
	uint64_t gthreads = 0;
	for (uint32_t z = 0; z < npc[2]; z++)
		for (uint32_t y = 0; y < npc[1]; y++)
			for (uint32_t x = 0; x < npc[0]; x++, nreg++) {
				const struct axis_piece *r[3] = { &pc[0][x], &pc[1][y], &pc[2][z] };
				vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[nreg]);
				if (pl->bindless)
					vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 1, 1, &s->bset, 0, NULL);
				uint32_t step[3];
				for (int k = 0; k < 3; k++)
					step[k] = d->lim.maxComputeWorkGroupCount[k] ? d->lim.maxComputeWorkGroupCount[k] : 65535;
				for (uint32_t oz = 0; oz < r[2]->count; oz += step[2])
					for (uint32_t oy = 0; oy < r[1]->count; oy += step[1])
						for (uint32_t ox = 0; ox < r[0]->count; ox += step[0]) {
							uint32_t o3[3] = { ox, oy, oz }, cnt[3];
							for (int k = 0; k < 3; k++) {
								cnt[k] = r[k]->count - o3[k] < step[k] ? r[k]->count - o3[k] : step[k];
								word[k] = r[k]->base + o3[k];
							}
							if (a->region_off >= 0)
								memcpy(a->push + a->region_off, word, sizeof(word));
							for (uint32_t i = 0; i < p->npush; i++)
								vkCmdPushConstants(cb, p->layout, p->push[i].stages, p->push[i].offset,
								                   p->push[i].size, a->push + p->push[i].offset);
							vkCmdDispatch(cb, cnt[0], cnt[1], cnt[2]);
							gthreads += (uint64_t)cnt[0] * cnt[1] * cnt[2] * dd->tg[0] * dd->tg[1] * dd->tg[2];
						}
			}
	s->prof.dispatches++;            /* h18 */
	s->prof.threads += gthreads;
	prof_add(s, p, gthreads);
	/* Metal's serial dispatch: what it wrote is visible to the next command, whatever it is */
	uvki_barrier(cb);
	for (uint32_t i = 0; i < a->nwritten; i++) {
		struct etex *t = a->written[i]->eng;
		if (t->dmem)
			s->gwrite = 1;           /* guest memory itself */
		uvki_tex_wrote(s, a->written[i]);
	}
	return 0;
}

/* ------------------------------------------------------------------ textures and samplers: set 1 */
/* The identity arrays of docs/RESOURCE-ID.md: binding 0 sampled images, 1 storage images, 2/3/4 samplers (plain,
   comparison, integer), 5/6 texel buffers. The shaders declare them unsized, so this layout holds fewer elements
   than the translator's 65,536 / 4,000 (memory: one set per slot), and only what is implemented has room: texel
   buffers get one element (no slot reaches them; uplan_parse refuses such slots), storage images (0.5: written
   textures of kernels) as many as sampled ones where the device has them (d->bl_scount), at the same index as the
   texture's sampled element. Each slot has its own set and index space: one guest process can never name another's
   textures. */
static const VkDescriptorType bl_type[7] = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
	VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLER,
	VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER };
static uint32_t bl_count(const struct uvk_dev *d, uint32_t i)
{
	static const uint32_t n[7] = { UVK_BL_TEX, 1, UVK_BL_SMP, UVK_BL_SMP, UVK_BL_SMP, 1, 1 };
	return i == 1 ? d->bl_scount : n[i];
}

int uvki_bindless_init(struct uvk_dev *d)
{
	VkDescriptorSetLayoutBinding b[7];
	VkDescriptorBindingFlags fl[7];
	for (uint32_t i = 0; i < 7; i++) {
		b[i] = (VkDescriptorSetLayoutBinding){ i, bl_type[i], bl_count(d, i), VK_SHADER_STAGE_ALL, NULL };
		fl[i] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT |
		        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
	}
	VkDescriptorSetLayoutBindingFlagsCreateInfo bf = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = 7,
		.pBindingFlags = fl };
	VkDescriptorSetLayoutCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &bf,
		.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, .bindingCount = 7, .pBindings = b };
	/* the default samplers (element 0): nearest, clamped to the edge, every level; the comparison one NEVER */
	VkSamplerCreateInfo sc = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
		.minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
		.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
		.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = VK_LOD_CLAMP_NONE };
	for (int i = 0; i < 3; i++) {
		sc.compareEnable = i == 1;
		sc.compareOp = VK_COMPARE_OP_NEVER;
		if (uvki_CreateSampler(d, &sc, &d->bl_def[i]) != VK_SUCCESS) {
			d->bl_why = "default sampler";
			return -DE_NOMEM;
		}
	}
	if (vkCreateDescriptorSetLayout(d->dev, &ci, NULL, &d->bl_dsl) != VK_SUCCESS) {
		d->bl_dsl = VK_NULL_HANDLE;
		d->bl_why = "set 1 layout (update-after-bind arrays)";
		return -DE_NOTSUP;
	}
	return 0;
}

static void bl_write_image(struct uvk_slot *s, uint32_t idx, VkImageView v)
{
	VkDescriptorImageInfo ii = { VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL };
	VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->bset, .dstBinding = 0,
		.dstArrayElement = idx, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
		.pImageInfo = &ii };
	vkUpdateDescriptorSets(s->d->dev, 1, &w, 0, NULL);
}

/* 0.5: binding 1 (storage images), element idx: v, or the null descriptor */
static void bl_write_storage(struct uvk_slot *s, uint32_t idx, VkImageView v)
{
	if (idx >= s->d->bl_scount)
		return;
	VkDescriptorImageInfo ii = { VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL };
	VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->bset, .dstBinding = 1,
		.dstArrayElement = idx, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
		.pImageInfo = &ii };
	vkUpdateDescriptorSets(s->d->dev, 1, &w, 0, NULL);
}

static void bl_write_samplers(struct uvk_slot *s, uint32_t idx, const VkSampler vk[3])
{
	VkDescriptorImageInfo ii[3];
	VkWriteDescriptorSet w[3];
	for (uint32_t i = 0; i < 3; i++) {
		ii[i] = (VkDescriptorImageInfo){ vk[i], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
		w[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->bset,
			.dstBinding = 2 + i, .dstArrayElement = idx, .descriptorCount = 1,
			.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &ii[i] };
	}
	vkUpdateDescriptorSets(s->d->dev, 3, w, 0, NULL);
}

static int bset_ensure(struct uvk_slot *s)
{
	struct uvk_dev *d = s->d;
	if (s->bset)
		return 0;
	if (!d->bl_dsl)
		return -DE_NOTSUP;
	VkDescriptorPoolSize ps[7];
	for (uint32_t i = 0; i < 7; i++)
		ps[i] = (VkDescriptorPoolSize){ bl_type[i], bl_count(d, i) };
	VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = 1, .poolSizeCount = 7, .pPoolSizes = ps };
	if (vkCreateDescriptorPool(d->dev, &pci, NULL, &s->bpool) != VK_SUCCESS) {
		s->bpool = VK_NULL_HANDLE;
		return -DE_NOMEM;
	}
	VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		.descriptorPool = s->bpool, .descriptorSetCount = 1, .pSetLayouts = &d->bl_dsl };
	if (vkAllocateDescriptorSets(d->dev, &ai, &s->bset) != VK_SUCCESS) {
		vkDestroyDescriptorPool(d->dev, s->bpool, NULL);
		s->bpool = VK_NULL_HANDLE;
		s->bset = VK_NULL_HANDLE;
		return -DE_NOMEM;
	}
	bl_write_image(s, 0, VK_NULL_HANDLE);          /* nil: the null descriptor (nullDescriptor, the floor) */
	bl_write_storage(s, 0, VK_NULL_HANDLE);
	bl_write_samplers(s, 0, d->bl_def);
	s->tnext = s->snext = 1;
	return 0;
}

static uint32_t idx_get(uint32_t *fl, uint32_t *nf, uint32_t *next, uint32_t max)
{
	if (*nf)
		return fl[--*nf];
	return *next < max ? (*next)++ : 0;
}

static void idx_put(uint32_t **fl, uint32_t *nf, uint32_t *cap, uint32_t idx)
{
	GROW(*fl, *nf, *cap);
	(*fl)[(*nf)++] = idx;
}

/* docs/RESOURCE-ID.md "The texture word": the pixel format, no-alpha, and per border color which channels read 1
   (bit 3c + b; b 0 transparent black, 1 opaque black, 2 opaque white). Channels of the formats umtl_pixfmt has. */
static uint32_t tex_word(uint32_t mtl)
{
	uint32_t ch;                     /* present channels: bit c (0 r, 1 g, 2 b, 3 a) */
	switch (mtl) {
	case 1: ch = 8; break;                                      /* A8Unorm */
	case 10: case 13: case 25: case 53: case 55: ch = 1; break; /* R */
	case 30: case 65: case 105: ch = 3; break;                  /* RG */
	case 252: case 253: case 260: ch = 7; break;                /* depth/stencil read as r, g, b; alpha 1 */
	default: ch = 15; break;                                    /* RGBA / BGRA */
	}
	uint32_t w = mtl << 16;
	if (!(ch & 8))
		w |= 1u << 12;
	for (uint32_t c = 0; c < 4; c++)
		for (uint32_t b = 0; b < 3; b++) {
			int one = (ch & (1u << c)) ? (b == 2 || (b == 1 && c == 3)) : c == 3;   /* missing alpha reads 1 */
			if (one)
				w |= 1u << (3 * c + b);
		}
	return w;
}

/* a texture's set-1 element, made at its first binding (textures never sampled cost nothing) */
static int tex_index(struct uvk_slot *s, struct umtl_obj *o)
{
	struct etex *t = o->eng;
	if (t->bidx)
		return 0;
	int rc = bset_ensure(s);
	if (rc)
		return rc;
	static const VkImageViewType vt[8] = { VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_2D,
		VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY,
		VK_IMAGE_VIEW_TYPE_3D };
	VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->vk,
		.viewType = vt[o->tex_type < 8 ? o->tex_type : 2], .format = t->fmt,
		.subresourceRange = { t->aspect & VK_IMAGE_ASPECT_STENCIL_BIT && t->aspect != VK_IMAGE_ASPECT_STENCIL_BIT ?
		                      VK_IMAGE_ASPECT_DEPTH_BIT : t->aspect, 0, VK_REMAINING_MIP_LEVELS, 0,
		                      VK_REMAINING_ARRAY_LAYERS } };
	if (o->fmt->mtl == 1)                /* A8Unorm, held as R8: alpha is the stored red, color 0 */
		vci.components = (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
		                                       VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R };
	uint32_t idx = idx_get(s->tfree, &s->ntfree, &s->tnext, UVK_BL_TEX);
	if (!idx)
		return -DE_NOMEM;                /* more sampled textures alive in one process than the arrays hold */
	if (t->sampled && !t->sview && uvki_CreateImageView(s->d, &vci, &t->sview) != VK_SUCCESS) {   /* h23: a pooled one has it */
		idx_put(&s->tfree, &s->ntfree, &s->captfree, idx);
		t->sview = VK_NULL_HANDLE;
		return -DE_NOMEM;
	}
	if (t->storage && !t->stview) {
		/* 0.5: the storage element at the same index (docs/RESOURCE-ID.md): level 0 (a kernel's other levels need
		   TextureLevelBase fields, refused by uplan_parse), a cube as the 2D array of its faces */
		VkImageViewCreateInfo sci = vci;
		sci.components = (VkComponentMapping){ 0 };
		sci.subresourceRange.levelCount = 1;
		if (o->tex_type == UMTL_TEX_CUBE || o->tex_type == UMTL_TEX_CUBE_ARRAY)
			sci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
		if (uvki_CreateImageView(s->d, &sci, &t->stview) != VK_SUCCESS) {
			if (t->sview)
				uvki_DestroyImageView(s->d, t->sview);
			idx_put(&s->tfree, &s->ntfree, &s->captfree, idx);
			t->sview = t->stview = VK_NULL_HANDLE;
			return -DE_NOMEM;
		}
	}
	bl_write_image(s, idx, t->sview);
	bl_write_storage(s, idx, t->stview);
	t->bidx = idx;
	t->word = tex_word(o->fmt->mtl);
	return 0;
}

int uvki_set_texture(void *e, uint32_t stage, uint32_t index, struct umtl_obj *tex)
{
	struct uvk_slot *s = e;
	s->tex[stage][index] = NULL;
	if (!tex)
		return 0;
	const struct etex *et = tex->eng;
	int readable = (tex->usage & UMTL_USAGE_SHADER_READ) && et && et->sampled;
	int writable = stage == UMTL_STAGE_COMPUTE && (tex->usage & UMTL_USAGE_SHADER_WRITE) && et && et->storage;
	if ((!readable && !writable) || tex->samples > 1) {
		s->skip_why = "texture without ShaderRead (or, to a kernel, ShaderWrite) usage, or multisampled: reads as nil";
		return 0;
	}
	int rc = tex_index(s, tex);
	if (!rc)
		rc = uvki_tex_sample_prep(s, tex);   /* layout and guest contents before the next draw reads it */
	if (rc)
		return rc == -DE_NOMEM ? 0 : rc;     /* out of elements: nil (and the draw reads zeros) rather than a dead slot */
	s->tex[stage][index] = tex;
	return 0;
}

int uvki_set_sampler(void *e, uint32_t stage, uint32_t index, struct umtl_obj *smp)
{
	struct uvk_slot *s = e;
	s->smp[stage][index] = smp;
	return 0;
}

static VkSamplerAddressMode addr_mode(uint8_t m)
{
	switch (m) {
	case 1: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
	case 2: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
	case 3: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
	case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;   /* ClampToZero: transparent black border */
	case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
	default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	}
}

/* the level a nearest mip filter reads at clamp c (docs/RESOURCE-ID.md "The sampler word") */
static uint32_t clamp_level(float c)
{
	if (!(c > 0))
		return 0;
	if (c >= 15)
		return 15;
	uint32_t q64 = (uint32_t)(c * 64.0f), L = q64 / 64, q = q64 % 64;
	uint32_t lv = q > 32 ? L + 1 : L;
	return lv > 15 ? 15 : lv;
}

int uvki_sampler_create(void *e, struct umtl_obj *o)
{
	struct uvk_slot *s = e;
	struct uvk_dev *d = s->d;
	const struct umtl_sampler_create *m = &o->smp;
	struct esmp *sm = calloc(1, sizeof(*sm));
	if (!sm)
		return -DE_NOMEM;
	int rc = bset_ensure(s);
	uint32_t idx = rc ? 0 : idx_get(s->sfree, &s->nsfree, &s->snext, UVK_BL_SMP);
	if (!idx) {
		free(sm);
		return rc ? rc : -DE_NOMEM;
	}
	VkBorderColor bc = m->s_address == 4 || m->t_address == 4 || m->r_address == 4 || m->border_color == 0 ?
	                   VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK : m->border_color == 1 ?
	                   VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
	VkSamplerCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
		.magFilter = m->mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
		.minFilter = m->min_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
		.mipmapMode = m->mip_filter == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
		.addressModeU = addr_mode(m->s_address), .addressModeV = addr_mode(m->t_address),
		.addressModeW = addr_mode(m->r_address), .borderColor = bc,
		.minLod = m->lod_min, .maxLod = m->mip_filter == 0 ? 0.25f : m->lod_max,   /* not mipmapped: level 0 */
		.unnormalizedCoordinates = VK_FALSE };   /* pixel coordinates: the shader scales (the word says so) */
	if (m->max_anisotropy > 1 && m->mip_filter) {
		ci.anisotropyEnable = VK_TRUE;
		ci.maxAnisotropy = (float)m->max_anisotropy < d->lim.maxSamplerAnisotropy ? (float)m->max_anisotropy :
		                   d->lim.maxSamplerAnisotropy;
	}
	int ok = uvki_CreateSampler(d, &ci, &sm->vk[0]) == VK_SUCCESS;
	ci.compareEnable = VK_TRUE;
	ci.compareOp = (VkCompareOp)m->compare;   /* MTLCompareFunction and VkCompareOp share their order */
	ok = ok && uvki_CreateSampler(d, &ci, &sm->vk[1]) == VK_SUCCESS;
	ci.compareEnable = VK_FALSE;
	ci.magFilter = ci.minFilter = VK_FILTER_NEAREST;   /* integer textures: every filter nearest */
	ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	ci.anisotropyEnable = VK_FALSE;
	ok = ok && uvki_CreateSampler(d, &ci, &sm->vk[2]) == VK_SUCCESS;
	if (!ok) {
		for (int i = 0; i < 3; i++)
			if (sm->vk[i])
				uvki_DestroySampler(d, sm->vk[i]);
		idx_put(&s->sfree, &s->nsfree, &s->capsfree, idx);
		free(sm);
		return -DE_NOMEM;
	}
	bl_write_samplers(s, idx, sm->vk);
	sm->bidx = idx;
	sm->word = (m->normalized ? 0 : 1u) | (uint32_t)m->min_filter << 1 | (uint32_t)m->mag_filter << 2 |
	           (uint32_t)m->mip_filter << 3 | (uint32_t)m->s_address << 5 | (uint32_t)m->t_address << 8 |
	           (uint32_t)m->r_address << 11 | (uint32_t)m->border_color << 14 | (uint32_t)m->compare << 16 |
	           (m->max_anisotropy > 1 ? 1u << 21 : 0) | clamp_level(m->lod_min) << 22 |
	           (15u - clamp_level(m->lod_max)) << 26;
	o->eng = sm;
	return 0;
}

static float half_to_float(uint16_t h)
{
	uint32_t sign = (uint32_t)(h & 0x8000u) << 16, e = (h >> 10) & 0x1fu, m = h & 0x3ffu, bits;
	if (e == 0x1f) {
		bits = sign | 0x7f800000u | (m << 13);
	} else if (e) {
		bits = sign | ((e + 112u) << 23) | (m << 13);
	} else if (m) {                                  /* subnormal half: normalize */
		uint32_t sh = 0;
		while (!(m & 0x400u)) {
			m <<= 1;
			sh++;
		}
		bits = sign | ((113u - sh) << 23) | ((m & 0x3ffu) << 13);
	} else {
		bits = sign;
	}
	float f;
	memcpy(&f, &bits, 4);
	return f;
}

/* a constexpr sampler's VkSamplerCreateInfo from its AIR state words (metal2vulkan-air abi/sampler.rs
   SamplerState::from_words); -1: a state this runtime does not implement (bicubic, min/max reduction) */
static int csampler_info(struct uvk_dev *d, const uint64_t w[2], VkSamplerCreateInfo *ci, uint32_t *cmp)
{
	uint64_t x = w[0];
	if ((x >> 60) || (w[1] >> 16))
		return -1;
	unsigned border = (x >> 56) & 3, red = (x >> 58) & 3, mag = (x >> 9) & 3, min = (x >> 11) & 3,
	         mip = (x >> 13) & 3, c = (x >> 16) & 0xf, an = ((x >> 20) & 0xf) + 1;
	if (border > 2 || red || mag > 1 || min > 1 || mip > 2 || c > 8)
		return -1;
	static const VkBorderColor bc[3] = { VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
		VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE };
	VkSamplerAddressMode am[3];
	for (int i = 0; i < 3; i++) {
		switch ((x >> (3 * i)) & 7) {
		case 0: am[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; break;   /* zero, or the border color */
		case 1: am[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
		case 2: am[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT; break;
		case 3: am[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
		default: return -1;
		}
	}
	/* AIR codes: 0 none, 1 less, 2 less_equal, 3 greater, 4 greater_equal, 5 equal, 6 not_equal, 7 always, 8 never */
	static const VkCompareOp co[9] = { VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_LESS_OR_EQUAL,
		VK_COMPARE_OP_GREATER, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_NOT_EQUAL,
		VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_NEVER };
	float lmin = half_to_float((uint16_t)(x >> 24)), lmax = half_to_float((uint16_t)(x >> 40)),
	      bias = half_to_float((uint16_t)w[1]);
	if (!(lmin >= 0))
		lmin = 0;
	if (!(lmax >= lmin))
		lmax = lmin;
	if (bias > d->lim.maxSamplerLodBias)
		bias = d->lim.maxSamplerLodBias;
	if (bias < -d->lim.maxSamplerLodBias)
		bias = -d->lim.maxSamplerLodBias;
	*ci = (VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
		.magFilter = mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST, .minFilter = min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
		.mipmapMode = mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
		.addressModeU = am[0], .addressModeV = am[1], .addressModeW = am[2], .mipLodBias = bias,
		.minLod = lmin, .maxLod = mip ? lmax : (lmin < 0.25f ? 0.25f : lmin), .borderColor = bc[border] };
	if (an > 1 && mip && d->aniso) {
		ci->anisotropyEnable = VK_TRUE;
		ci->maxAnisotropy = (float)an < d->lim.maxSamplerAnisotropy ? (float)an : d->lim.maxSamplerAnisotropy;
	}
	*cmp = co[c];
	return 0;
}

/* the element of the slot's sampler arrays holding the constexpr sampler f names (made at its first draw) */
static int csampler_index(struct uvk_slot *s, const struct uplan_field *f)
{
	struct uvk_dev *d = s->d;
	for (uint32_t i = 0; i < s->ncsmp; i++)
		if (s->csmp[i].w[0] == f->cs_words[0] && s->csmp[i].w[1] == f->cs_words[1])
			return (int)s->csmp[i].idx;
	VkSamplerCreateInfo ci;
	uint32_t cmp;
	if (csampler_info(d, f->cs_words, &ci, &cmp))
		return -DE_NOTSUP;
	int rc = bset_ensure(s);
	if (rc)
		return rc;
	if (s->ncsmp == UVK_MAX_CSMP)
		return -DE_NOMEM;
	uint32_t idx = idx_get(s->sfree, &s->nsfree, &s->snext, UVK_BL_SMP);
	if (!idx)
		return -DE_NOMEM;
	struct csmp c = { { f->cs_words[0], f->cs_words[1] }, idx, { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE } };
	int ok = uvki_CreateSampler(d, &ci, &c.vk[0]) == VK_SUCCESS;
	ci.compareEnable = VK_TRUE;
	ci.compareOp = (VkCompareOp)cmp;
	ok = ok && uvki_CreateSampler(d, &ci, &c.vk[1]) == VK_SUCCESS;
	ci.compareEnable = VK_FALSE;
	ci.magFilter = ci.minFilter = VK_FILTER_NEAREST;
	ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	ci.anisotropyEnable = VK_FALSE;
	ok = ok && uvki_CreateSampler(d, &ci, &c.vk[2]) == VK_SUCCESS;
	if (ok && s->ncsmp == s->capcsmp) {
		uint32_t nc = s->capcsmp ? 2 * s->capcsmp : 8;
		struct csmp *n = realloc(s->csmp, nc * sizeof(*n));
		if (n) {
			s->csmp = n;
			s->capcsmp = nc;
		} else {
			ok = 0;
		}
	}
	if (!ok) {
		for (int i = 0; i < 3; i++)
			if (c.vk[i])
				uvki_DestroySampler(d, c.vk[i]);
		idx_put(&s->sfree, &s->nsfree, &s->capsfree, idx);
		return -DE_NOMEM;
	}
	bl_write_samplers(s, idx, c.vk);
	s->csmp[s->ncsmp++] = c;
	return (int)idx;
}

void uvki_res_destroy(struct uvk_slot *s, struct umtl_obj *o)
{
	int smp = o->type == UMTL_OBJ_SAMPLER;
	for (unsigned st = 0; st < 3; st++) {
		if (smp) {
			for (unsigned i = 0; i < UMTL_MAX_SAMPSLOT; i++)
				if (s->smp[st][i] == o)
					s->smp[st][i] = NULL;
		} else {
			for (unsigned i = 0; i < UMTL_MAX_TEXSLOT; i++)
				if (s->tex[st][i] == o)
					s->tex[st][i] = NULL;
		}
	}
	struct garbage g = { .type = G_BIDX, .slot = s };
	g.u.bi.sampler = (uint32_t)smp;
	if (smp) {
		struct esmp *sm = o->eng;
		g.u.bi.idx = sm->bidx;
		memcpy(g.u.bi.smp, sm->vk, sizeof(sm->vk));
	} else {
		struct etex *t = o->eng;
		if (!t->bidx)
			return;
		g.u.bi.idx = t->bidx;
		if (!t->poolable) {   /* h23: a poolable texture keeps its views (into its slot's pool, or destroyed with it) */
			g.u.bi.view = t->sview;
			g.u.bi.stview = t->stview;
			t->sview = t->stview = VK_NULL_HANDLE;
		}
		t->bidx = 0;
	}
	uvki_defer(s, g);   /* in-flight work may still read the element: vacate it once that work retired */
}

/* The element goes back to its slot's set 1 and index list; the samplers or views are destroyed. s == NULL: the slot
   closed while this waited for a later submit of another slot (uvk_slot_destroy, P-MTL-KA per-slot close wait). Its
   set 1 (the slot's descriptor pool) and index lists went with it, so only the device objects are left to destroy:
   nothing of the slot leaks and nothing touches the freed slot (k1: SIGSEGV here on ed50abae) */
void uvki_bidx_free(struct uvk_dev *d, struct garbage *g)
{
	struct uvk_slot *s = g->slot;
	if (g->u.bi.sampler) {
		if (s && s->bset)
			bl_write_samplers(s, g->u.bi.idx, d->bl_def);
		for (int i = 0; i < 3; i++)
			uvki_DestroySampler(d, g->u.bi.smp[i]);
		if (s)
			idx_put(&s->sfree, &s->nsfree, &s->capsfree, g->u.bi.idx);
	} else {
		if (s && s->bset) {
			bl_write_image(s, g->u.bi.idx, VK_NULL_HANDLE);
			bl_write_storage(s, g->u.bi.idx, VK_NULL_HANDLE);
		}
		if (g->u.bi.view)
			uvki_DestroyImageView(d, g->u.bi.view);
		if (g->u.bi.stview)
			uvki_DestroyImageView(d, g->u.bi.stview);
		if (s)
			idx_put(&s->tfree, &s->ntfree, &s->captfree, g->u.bi.idx);
	}
}

/* ------------------------------------------------------------------ warm-up pipeline */
/* SPIR-V 1.0, assembled with spirv-as and checked with spirv-val --target-env vulkan1.3 (scratch/metal/warm.*):
   vertex: gl_Position = (0, 0, 0, 1), gl_PointSize = 1; fragment: out[0] = (0, 1, 0, 1) */
static const uint32_t warm_vs[] = {
	0x07230203u, 0x00010000u, 0x00070000u, 0x0000000eu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0003000eu,
	0x00000000u, 0x00000001u, 0x0007000fu, 0x00000000u, 0x00000001u, 0x6e69616du, 0x00000000u, 0x00000002u,
	0x00000003u, 0x00040047u, 0x00000002u, 0x0000000bu, 0x00000000u, 0x00040047u, 0x00000003u, 0x0000000bu,
	0x00000001u, 0x00020013u, 0x00000004u, 0x00030021u, 0x00000005u, 0x00000004u, 0x00030016u, 0x00000006u,
	0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00040020u, 0x00000008u, 0x00000003u,
	0x00000007u, 0x00040020u, 0x00000009u, 0x00000003u, 0x00000006u, 0x0004003bu, 0x00000008u, 0x00000002u,
	0x00000003u, 0x0004003bu, 0x00000009u, 0x00000003u, 0x00000003u, 0x0004002bu, 0x00000006u, 0x0000000au,
	0x00000000u, 0x0004002bu, 0x00000006u, 0x0000000bu, 0x3f800000u, 0x0007002cu, 0x00000007u, 0x0000000cu,
	0x0000000au, 0x0000000au, 0x0000000au, 0x0000000bu, 0x00050036u, 0x00000004u, 0x00000001u, 0x00000000u,
	0x00000005u, 0x000200f8u, 0x0000000du, 0x0003003eu, 0x00000002u, 0x0000000cu, 0x0003003eu, 0x00000003u,
	0x0000000bu, 0x000100fdu, 0x00010038u,
};
static const uint32_t warm_fs[] = {
	0x07230203u, 0x00010000u, 0x00070000u, 0x0000000cu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0003000eu,
	0x00000000u, 0x00000001u, 0x0006000fu, 0x00000004u, 0x00000001u, 0x6e69616du, 0x00000000u, 0x00000002u,
	0x00030010u, 0x00000001u, 0x00000007u, 0x00040047u, 0x00000002u, 0x0000001eu, 0x00000000u, 0x00020013u,
	0x00000003u, 0x00030021u, 0x00000004u, 0x00000003u, 0x00030016u, 0x00000005u, 0x00000020u, 0x00040017u,
	0x00000006u, 0x00000005u, 0x00000004u, 0x00040020u, 0x00000007u, 0x00000003u, 0x00000006u, 0x0004003bu,
	0x00000007u, 0x00000002u, 0x00000003u, 0x0004002bu, 0x00000005u, 0x00000008u, 0x00000000u, 0x0004002bu,
	0x00000005u, 0x00000009u, 0x3f800000u, 0x0007002cu, 0x00000006u, 0x0000000au, 0x00000008u, 0x00000009u,
	0x00000008u, 0x00000009u, 0x00050036u, 0x00000003u, 0x00000001u, 0x00000000u, 0x00000004u, 0x000200f8u,
	0x0000000bu, 0x0003003eu, 0x00000002u, 0x0000000au, 0x000100fdu, 0x00010038u,
};

/* inside the warm-up's render pass (one B8G8R8A8 attachment): build the built-in pipeline the way translated ones
   are built and draw one point, so the driver's shader compiler and JIT run before the sandbox is locked */
int uvki_warm_pipeline(struct uvk_slot *s)
{
	struct uvk_dev *d = s->d;
	struct pent *p = calloc(1, sizeof(*p));
	if (!p)
		return -DE_NOMEM;
	p->refs = 1;
	struct uplan *pl = &p->plan;
	pl->topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
	pl->ncolor = 1;
	pl->color[0].format = VK_FORMAT_B8G8R8A8_UNORM;
	pl->color[0].write_mask = 0xf;
	pl->ndyn = 2;
	pl->dyn[0] = VK_DYNAMIC_STATE_VIEWPORT;
	pl->dyn[1] = VK_DYNAMIC_STATE_SCISSOR;
	pl->samples = 1;
	pl->has_frag = 1;
	strcpy(pl->entry[0], "main");
	strcpy(pl->entry[1], "main");
	char why[224];
	int rc = build_pipeline(d, p, NULL, warm_vs, sizeof(warm_vs), warm_fs, sizeof(warm_fs), NULL, 0, why, sizeof(why));
	if (!rc) {
		s->pso = p;
		struct umtl_draw_desc dd = { UMTL_PRIM_POINT, 0, 1, 1, 0 };
		uint64_t skipped = s->h.st ? s->h.st->draws_skipped : 0;
		rc = uvki_draw(s, &dd);
		if (!rc && s->h.st && s->h.st->draws_skipped != skipped)
			rc = -DE_IO;
		if (!rc && !s->h.st && s->skip_why)
			rc = -DE_IO;
		s->pso = NULL;
	}
	struct garbage g = { .type = G_PENT, .u.pent = p };
	uvki_defer(s, g);
	return rc;
}

/* ------------------------------------------------------------------ h29: first-draw warm-up (umtl_vk.c) */
int uvki_host_buffer(struct uvk_dev *d, uint64_t size, VkBuffer *vk, VkDeviceMemory *mem, void **map, uint64_t *addr)
{
	return host_buffer(d, size, vk, mem, map, addr);
}

int uvki_pso_mem_room(struct uvk_dev *d, uint64_t extra_kib, long *vm_kib, uint64_t *lim_kib)
{
	struct pworker *w = d->pw;
	long vk = w && w->vmdata_kib ? w->vmdata_kib() : -1;
	*vm_kib = vk;
	*lim_kib = w ? w->limit_kib : 0;
	return !(vk >= 0 && w->limit_kib && (uint64_t)vk + PW_HEADROOM_KIB + extra_kib > w->limit_kib);
}

/* inside s's pass: md's pipeline built the way the guest's was (its translation, this device) and drawn once:
   every buffer slot and vertex buffer reads buf (dummy memory of this device), no texture is bound (the null
   image), samplers are the default, and the scissor is 0x0, so no fragment runs: the driver makes the draw's
   fragment variant when it validates the draw */
int uvki_jw_draw(struct uvk_slot *s, const struct umtl_pso_desc *md, const uint32_t *vs, uint32_t vs_len,
                 const uint32_t *fs, uint32_t fs_len, const char *meta, uint32_t meta_len, uint32_t pk,
                 struct umtl_obj *buf, uint64_t *build_ns, char *why, size_t cap)
{
	struct uvk_dev *d = s->d;
	*build_ns = 0;
	struct pent *p = calloc(1, sizeof(*p));
	if (!p) {
		snprintf(why, cap, "out of memory");
		return -DE_NOMEM;
	}
	p->refs = 1;
	p->pk = pk;
	snprintf(p->fn, sizeof(p->fn), "first-draw warm-up");
	int rc = 0;
	if (uplan_parse(meta, meta_len, &p->plan, p->msg, sizeof(p->msg))) {
		snprintf(why, cap, "plan: %s", p->msg);
		rc = 1;
	} else if (p->plan.compute || !p->plan.has_frag) {
		snprintf(why, cap, "not a render pipeline with a fragment stage");
		rc = 1;
	}
	const struct uplan *pl = &p->plan;
	if (!rc) {
		uint64_t t0 = uvki_now_ns();
		if (build_pipeline(d, p, md, vs, vs_len, fs, fs_len, meta, meta_len, p->msg, sizeof(p->msg))) {
			snprintf(why, cap, "VkPipeline: %s", p->msg);
			rc = 1;
		}
		*build_ns = uvki_now_ns() - t0;
	}
	if (!rc && pl->topology > VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) {   /* = UMTL_PRIM_* 0..4 */
		snprintf(why, cap, "topology %u", pl->topology);
		rc = 1;
	}
	for (uint32_t i = 0; i < pl->nslots && !rc; i++) {
		const struct uplan_slot *u = &pl->slot[i];
		if (u->bounded && (uint64_t)u->win_start + u->win_len > buf->length) {
			snprintf(why, cap, "buffer window of %u bytes larger than the dummy buffer", u->win_len);
			rc = 1;
		} else {
			rc = uvki_set_buffer(s, u->stage, u->index, buf, 0);
		}
	}
	for (uint32_t i = 0; i < pl->nbind && !rc; i++)
		rc = uvki_set_buffer(s, UMTL_STAGE_VERTEX, pl->bind[i].buffer_index, buf, 0);
	if (!rc) {
		const uint32_t none[4] = { 0, 0, 0, 0 };
		uvki_set_scissor(s, none);
		s->pso = p;
		s->skip_why = NULL;
		struct umtl_draw_desc dd = { pl->topology, 0, 3, 1, 0 };
		rc = uvki_draw(s, &dd);
		if (!rc && s->skip_why) {
			snprintf(why, cap, "draw skipped: %s", s->skip_why);
			rc = 1;
		}
		s->pso = NULL;
	}
	struct garbage g = { .type = G_PENT, .u.pent = p };
	uvki_defer(s, g);
	return rc;
}

int uvki_rec_largest(const uint8_t *blob, size_t len, struct umtl_pso_desc *md, const uint8_t **vs,
                     uint32_t *vs_len, const uint8_t **fs, uint32_t *fs_len, const char **meta, uint32_t *meta_len)
{
	struct rec_hdr h;
	*fs_len = 0;
	if (len < sizeof(h))
		return -1;
	memcpy(&h, blob, sizeof(h));
	if (memcmp(h.magic, PRE_MAGIC, 8) || h.md_size != sizeof(struct umtl_pso_desc) || !h.n || h.n > PRE_MAX)
		return -1;
	const uint8_t *o = blob + sizeof(h), *end = blob + len;
	int best = -1;
	for (uint32_t i = 0; i < h.n; i++) {
		struct rec_ent e;
		if ((size_t)(end - o) < sizeof(e))
			break;
		memcpy(&e, o, sizeof(e));
		size_t need = sizeof(e) + r8(sizeof(struct umtl_pso_desc)) + r8(e.vs_len) + r8(e.fs_len) + r8(e.meta_len);
		if (need > (size_t)(end - o) || !e.vs_len || !e.meta_len)
			break;
		if (e.fs_len > *fs_len) {
			const uint8_t *q = o + sizeof(e);
			memcpy(md, q, sizeof(*md));
			q += r8(sizeof(*md));
			*vs = q;
			*vs_len = e.vs_len;
			q += r8(e.vs_len);
			*fs = q;
			*fs_len = e.fs_len;
			q += r8(e.fs_len);
			*meta = (const char *)q;
			*meta_len = e.meta_len;
			best = (int)i;
		}
		o += need;
	}
	return best;
}
