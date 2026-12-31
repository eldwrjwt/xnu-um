/*
 * UMGPU host backend internals.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMGPU_INTERNAL_H
#define UMGPU_INTERNAL_H

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "umgpu_backend.h"
#include "umgpu_vk.h"

/* Darwin errno values (the protocol reports Darwin errnos) */
#define DE_PERM    1
#define DE_NOENT   2
#define DE_IO      5
#define DE_2BIG    7
#define DE_NOMEM   12
#define DE_BUSY    16
#define DE_EXIST   17
#define DE_INVAL   22
#define DE_NODEV   19
#define DE_NOSPC   28
#define DE_NOTSUP  45
#define DE_STALE   70

enum otype {
	OT_NONE = 0, OT_MEM, OT_BUF, OT_IMG, OT_VIEW, OT_SAMPLER, OT_SHADER, OT_SETL, OT_PLAYOUT,
	OT_PIPE, OT_SEM, OT_CB,
};

enum mem_kind { MEM_DEVICE = 0, MEM_GUEST_IMPORT = 1, MEM_GUEST_SHADOW = 2 };

struct mem {
	int refs;               /* table entry + every buffer/image bound to it */
	VkDeviceMemory vk;
	uint64_t size;
	uint32_t kind, flags, type_index;
	/* guest pages */
	uint32_t nsegs;
	struct umgpu_seg *segs;
	uint8_t *hva;           /* contiguous host view (import), or NULL */
	void *remap; size_t remap_len;  /* our own contiguous remap of the segs */
	uint8_t *shadow;        /* mapped VkDeviceMemory (shadow) */
	int shadow_coherent;
	/* slot->rec_seq when a command being recorded last resolved a buffer, image or view bound to it (get()):
	   K_MEMORY_RELEASE asks with it whether a held batch may use this memory (held_uses_mem) */
	uint64_t use_seq;
};

struct img {
	int refs;
	VkImage vk;
	VkDeviceMemory own;     /* private allocation, or */
	struct mem *mem;        /* bound slot memory (holds a mem reference) */
	VkFormat format;
	VkImageType type;
	uint32_t w, h, d, mips, layers, flags;
	VkImageAspectFlags aspect;
	struct umgpu_dev *dev;
};

struct obj {
	uint32_t id;
	uint16_t type;
	uint16_t slot;
	union {
		struct mem *mem;
		struct { VkBuffer vk; uint64_t size; struct mem *mem; } buf;
		struct img *img;
		struct { VkImageView vk; struct img *img; } view;
		VkSampler sampler;
		VkShaderModule shader;
		VkDescriptorSetLayout setl;
		VkPipelineLayout playout;
		struct { VkPipeline vk; VkPipelineBindPoint bp; VkPrimitiveTopology topo; uint32_t restart, discard; } pipe;
		/* sig_max: highest value a batch already given to the queue signals (the queue will reach it) */
		struct { VkSemaphore vk; uint32_t fence_index; uint64_t sig_max; } sem;
		/* begin_seq: slot->rec_seq taken at its CB_BEGIN */
		struct { VkCommandBuffer vk; int recording, executable; uint64_t busy_until, gen, begin_seq; } cb;
	} u;
};

struct objtab {
	struct obj **v;   /* open addressing, NULL = empty, TOMB = deleted */
	uint32_t cap, n, used;
};

struct ring_view {
	struct umgpu_ring_hdr *hdr;
	uint8_t *data;
	uint32_t size;          /* host copy, never re-read from shared memory */
};

struct slot {
	uint32_t idx;
	int open;
	struct umgpu_slot_status *st;
	struct ring_view cmd, resp;
	struct objtab tab;
	VkCommandPool pool;
	struct obj *cur_cb;     /* recording target */
	uint64_t destroy_gen;   /* bumped when a resource leaves the table: older recordings may reference it */
	uint8_t *rec;           /* private copy of the record being decoded */
	uint64_t pos;           /* byte position of the current record */
	uint32_t resp_dropped;
	uint32_t cls;           /* UMGPU_SLOT_CLASS_* (dev_gpu.h 1.1) */
	int lost_reported;      /* d->lost: DEVICE_LOST posted to this slot once, its commands are drained unexecuted */
	uint64_t rec_seq;       /* bumped at each CB_BEGIN (cb.begin_seq, mem.use_seq) */
	/* Held work (umgpu_core.c, "held work"). A SUBMIT or PRESENT whose wait neither the semaphore's counter nor a batch
	   already queued covers is not given to the queue: every batch waits for the one before it (submit_batch), so one
	   such batch would stop every client. It waits here, resolved at SUBMIT time, in ring order. While anything is
	   held, later SUBMIT/PRESENTs and the deferred entries of DESTROYs queue behind it; a MEMORY_INVALIDATE of a shadow
	   copy that held work may use stops the ring (process_slot, held_inval_waits). Semaphores are per slot (created
	   into s->tab, resolved through get(s)), so only this slot's SEMAPHORE_SIGNAL and the completer (progress, a
	   present's signal) can release it. All under d->lock, changed only by the worker. */
	struct held *held, **held_tail;
	uint32_t nheld;         /* held batches (SUBMIT/PRESENT) */
	uint32_t ndefer;        /* held destroy entries */
	uint64_t held_bytes;
	int ring_stalled;       /* the ring stopped at a record that waits for the FIFO (invalidate, full FIFO) */
	int failed;             /* a full FIFO or a timed-out close: later records drained with one error, until reopened */
	/* kernel imports answered 0 and not yet released with an answer of 0; zero again once the slot closes (a release
	   answered -DE_IO stays counted until then, as the driver keeps those pages wired). Changed under d->lock with
	   atomic stores, read without it by umgpu_exit_summary; open likewise. */
	uint32_t nimports;
	/* prom24 async kernel records of this slot, taken and not answered, in record order; the head is the one running
	   (umgpu_core.c, "async kernel records"). Worker only, under d->lock. */
	struct kreq *kq_head, **kq_tail;
	uint32_t kq_n;
};

/* prom24: a kernel record taken in async mode and not yet answered (d->kq[], at most UMGPU_KA_ANSWERS) */
enum { KQ_FREE, KQ_QUEUED, KQ_STARTING, KQ_STARTED, KQ_DONE };
struct kreq {
	struct kreq *next;      /* slot FIFO */
	uint8_t *rec;           /* a copy while it waits in the FIFO behind another (malloc), else NULL */
	uint32_t n;             /* record bytes */
	uint32_t slot;          /* < nslots when in a FIFO, else UINT32_MAX */
	uint16_t tag, op;
	int state;              /* KQ_*; STARTING..DONE also changed by umgpu_kreq_done */
	int rc;                 /* KQ_DONE: the hook's result */
	int async;              /* started through a *_start hook */
	int inq;                /* linked in its slot's FIFO */
	uint32_t id;            /* release: the memory id (0 if the record is too short to have one) */
	int parked;             /* its start returned -DE_BUSY (metal's table full): retried after the next done */
	uint64_t cookie;        /* unique per device, never 0 */
	uint32_t nimports;      /* async close: the slot's imports before it, restored if it fails */
	uint64_t bell, taken, hs, he, bytes;   /* slow-record line */
};

/* one held entry: a resolved batch, or a destroy's deferred entry ordered behind the batches before it */
enum { HE_SUBMIT, HE_PRESENT, HE_DEFER };
struct held_sem { struct obj *o; uint64_t v; };
struct held {
	struct held *next;
	int kind;
	uint32_t ncb, nwait, nsig;
	struct obj **cbo;       /* HE_SUBMIT: command buffers (busy_until = UMGPU_CB_HELD while held) */
	struct held_sem *w, *sg;   /* waits; signals (HE_PRESENT: the host-side signal after the present, nsig 0/1) */
	struct obj *img;        /* HE_PRESENT: the image; its staging buffer is built only at release (no memory held) */
	uint32_t display, plane;
	struct deferred *df;    /* HE_DEFER: the destroy */
	uint64_t bytes;
};
#define UMGPU_CB_HELD     UINT64_MAX   /* busy_until of a command buffer in a held batch: CB_BEGIN refuses it */
#define UMGPU_HELD_MAX    1024u        /* held batches per slot */
#define UMGPU_HELD_BYTES  (1u << 20)   /* bytes of held entries per slot */
#define UMGPU_DEFER_MAX   65536u       /* held destroy entries per slot */
/* present staging buffers in flight: a drain that releases many held presents at once stops above this and goes on
   as they complete (held_kick) */
#define UMGPU_STAGING_BUDGET (128ull << 20)
/* A progress wait of the worker (close, release, invalidate) gives up after this long without any batch completing
   (not in total: a queue of long but legal command buffers keeps moving). 3x the longest real command buffer seen
   (6.6 s, starved p20d-q host). The driver stops waiting for a kernel record after 5 s and parks or leaks its slot
   (drivers/UMGPU kernelSubmit), so a later host answer is safe. */
#define UMGPU_WAIT_LIMIT_NS (20ull * 1000000000ull)

enum deferred_kind { DF_FREE_CB, DF_DESTROY_OBJ, DF_PRESENT, DF_SHADOW_OUT, DF_FREE_STAGING };

struct deferred {
	struct deferred *next;
	uint64_t at;            /* progress value after which it runs */
	int kind;
	uint32_t slot;
	struct obj *obj;
	VkCommandBuffer cb;
	VkCommandPool pool;
	VkBuffer buf;
	VkDeviceMemory bmem;
	void *map;
	uint32_t w, h, stride, fmt, display, plane;
	VkSemaphore signal_sem;
	uint64_t signal_value;
	uint64_t staging;       /* DF_PRESENT / DF_FREE_STAGING: bytes counted in d->staging_bytes */
};

struct export_ent { uint64_t token; struct img *img; };

struct umgpu_dev {
	struct umdev_env env;
	struct umgpu_config cfg;
	struct umgpu_shm_header *hdr;
	struct ring_view kring;
	struct slot *slots;
	uint32_t nslots;

	struct umgpu_vk vk;
	VkInstance inst;
	VkPhysicalDevice pdev;
	VkDevice dev;
	VkQueue queue;
	uint32_t qfam;
	VkPhysicalDeviceProperties props;
	VkPhysicalDeviceMemoryProperties memprops;
	VkDeviceSize host_ptr_align;
	int has_host_import, has_push_desc;
	VkCommandPool internal_pool;
	VkSemaphore progress;
	uint64_t progress_submitted;   /* last value signalled by a submitted batch */
	uint64_t progress_done;        /* last value observed complete */

	pthread_mutex_t lock;          /* objects, slots, deferred list, vk queue */
	pthread_cond_t work_cv, done_cv;
	pthread_t worker, completer;
	_Atomic uint64_t pending;      /* bit 0 = kernel ring, bit 1+s = slot s */
	_Atomic int stop;
	int busy;                      /* worker is processing */
	struct deferred *deferred, **deferred_tail;

	struct export_ent *exports;
	uint32_t nexports, cap_exports;
	uint64_t next_token;
	/* slot closes / K_MEMORY_RELEASEs answered -DE_IO (their wait failed, or the device is lost): the kernel keeps
	   (or leaks) the pages instead of reusing them; logged at 1, 2, 4, ... */
	_Atomic uint64_t wait_failures;
	/* lock, sticky, host-private (hdr->device_lost is guest-writable shared memory, so it is only reported there):
	   set by a failed progress wait (device lost, or out of memory after the retries), a DEVICE_LOST submit, or the
	   completer. From then on VK-class close and K_MEMORY_RELEASE answer -DE_IO whatever their wait returns, VK slot
	   opens and imports are refused (-DE_IO: the leak stays bounded by what was imported at the loss), the completer
	   stops polling and umgpu_idle no longer waits for work that cannot finish. */
	int lost;
	uint64_t leaked_objs;   /* lock: host objects kept, not destroyed, because the GPU may still use them */
	/* stalled: a progress wait hit UMGPU_WAIT_LIMIT_NS with the counter at stall_at. Until the completer sees the
	   counter move, further waits fail at once (not 20 s per record on the only worker) and VK opens and imports are
	   refused (-DE_IO), so what a stall keeps stays bounded. Not sticky, unlike lost. */
	_Atomic int stalled;
	_Atomic uint64_t stall_at;
	_Atomic uint64_t wait_timeouts;   /* waits that hit the limit (each answered -DE_IO, objects kept) */
	/* changed under the lock with atomic adds, so umgpu_exit_summary can read them without it */
	uint64_t held_total, held_dropped, slots_failed;
	int summary_done;   /* umgpu_exit_summary printed its line (atomic exchange: once per device) */
	/* P-MTLT1: CLOCK_MONOTONIC ns of the earliest kernel-ring doorbell the worker has not taken yet (0: none).
	   Set by umgpu_notify (compare-exchange from 0), taken by process_kring (exchange to 0). Measurement only. */
	_Atomic uint64_t kbell_ns;
	uint64_t staging_bytes;   /* lock: present staging buffers not yet freed */
	/* prom24 async kernel answers (dev_gpu.h umgpu_ka_area). All under d->lock. ka_cap: the host offers it (host copy;
	   hdr->caps is guest-writable). ka_mode is latched at the first kernel record. ka_head is the host's copy of
	   ka.head (never re-read), ka_tail_seen the last valid ka.tail. */
	int ka_cap, ka_latched, ka_mode, ka_posted;
	uint32_t ka_head, ka_tail_seen, ka_bad_tail_val;
	uint32_t kq_inflight;     /* entries of kq[] not KQ_FREE */
	uint32_t ka_done_ready;   /* entries in KQ_DONE the worker has not finished */
	uint64_t ka_next_cookie;
	struct kreq kq[UMGPU_KA_ANSWERS];
	/* counters (atomic adds, read lock-free by the destroy line) */
	uint64_t ka_answers, ka_queued, ka_bad_tags, ka_bad_cookies, ka_bad_tail, ka_slot_full, ka_abandoned, ka_busy;
	uint32_t ka_parked;       /* lock: slot heads parked on -DE_BUSY */
};

/* core */
int  umgpu_vk_load(struct umgpu_vk *vk);
int  umgpu_vk_init(struct umgpu_dev *d, const char **why);
void umgpu_vk_fini(struct umgpu_dev *d);
int  umgpu_find_memtype(struct umgpu_dev *d, uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid);

struct obj *objtab_get(struct objtab *t, uint32_t id);
int  objtab_put(struct objtab *t, struct obj *o);
struct obj *objtab_del(struct objtab *t, uint32_t id);

void mark_lost(struct umgpu_dev *d);   /* d->lock held: sets d->lost and hdr->device_lost */
/* d->lock not held: wait_progress until progress reaches want, giving up with VK_TIMEOUT after UMGPU_WAIT_LIMIT_NS
   without the counter moving; while stalled, VK_TIMEOUT at once unless want is already reached */
VkResult wait_progress_limited(struct umgpu_dev *d, uint64_t want);
/* d->lock held: the slot fails (full FIFO, timed-out close): one error to the client, its held work dropped, its
   later records drained unexecuted until it is reopened */
void slot_fail(struct umgpu_dev *d, struct slot *s, int err, int vkres);

/* held work (umgpu_core.c), d->lock held, worker thread */
int  held_covered(struct umgpu_dev *d, const struct held_sem *w, uint32_t n);
int  held_push(struct umgpu_dev *d, struct slot *s, struct held *e);   /* 0, or -DE_NOMEM: the slot failed, e not taken */
void held_defer(struct umgpu_dev *d, struct slot *s, struct deferred *df);
void held_drain(struct umgpu_dev *d, struct slot *s);
uint32_t held_drop(struct umgpu_dev *d, struct slot *s);   /* returns the batches dropped */
int  held_full(const struct slot *s, int kind);   /* kind: HE_DEFER, or a batch (HE_SUBMIT/HE_PRESENT) */
int  held_uses_mem(const struct slot *s, const struct mem *m);   /* may held work of s use m (use stamps)? */
int  held_inval_waits(struct slot *s, uint32_t id);   /* must an invalidate of memory id wait for held work? */
void held_kick(struct umgpu_dev *d);   /* completer: wake the worker for every slot with held work */
/* exec: give a held entry to the queue (errors go to the slot); stream_has_invalidate: an EXEC_STREAM record whose
   records include a MEMORY_INVALIDATE that must wait for held work */
void release_submit(struct umgpu_dev *d, struct slot *s, struct held *e);
void release_present(struct umgpu_dev *d, struct slot *s, struct held *e);
uint64_t present_staging_bytes(const struct held *e);
int  stream_has_invalidate(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h);
/* waits until progress reaches want (out of memory retried); d->lock not held */
VkResult wait_progress(struct umgpu_dev *d, uint64_t want, uint64_t timeout_ns);
void slot_error(struct umgpu_dev *d, struct slot *s, int err, int vkres, uint32_t op, uint32_t obj);
int  resp_post(struct slot *s, const void *rec, uint32_t size);
void defer(struct umgpu_dev *d, struct deferred *df);
int  submit_batch(struct umgpu_dev *d, struct slot *s, const VkCommandBuffer *cbs, uint32_t ncb,
                  const VkSemaphoreSubmitInfo *waits, uint32_t nwait,
                  const VkSemaphoreSubmitInfo *signals, uint32_t nsignal, uint64_t *value_out);
int  guest_copy_in(struct umgpu_dev *d, struct mem *m, uint64_t off, void *dst, uint64_t len);
int  guest_copy_out(struct umgpu_dev *d, struct mem *m, uint64_t off, const void *src, uint64_t len);
void destroy_obj(struct umgpu_dev *d, struct obj *o);
void mirror_fences(struct umgpu_dev *d);
void img_unref(struct img *im);
void mem_unref(struct umgpu_dev *d, struct mem *m);
int  memory_check(struct umgpu_dev *d, const struct umgpu_k_memory_import *r, uint32_t rsize);
int  memory_import(struct umgpu_dev *d, struct slot *s, const struct umgpu_k_memory_import *r, uint32_t rsize);

/* exec */
void exec_record(struct umgpu_dev *d, struct slot *s, const struct umgpu_rec_hdr *h, int in_stream);

#endif
