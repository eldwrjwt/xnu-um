/*
 * umtl_chan: the UMGPU MTL slot of one UMMetalDevice in this task. See umtl_chan.h.
 *
 * Shared-memory rules this follows (include/um/dev_gpu.h, drivers/UMMetal/wire/umtl.h):
 *   - command ring: single producer under c->lock; publish head (release), full fence, then ring the doorbell only
 *     if the consumer said it is asleep (consumer_sleeping). The helper polls for a short while after each batch, so
 *     back-to-back command buffers cost no doorbell at all.
 *   - fence page (status, read-only): timeline[0] is the last completed command buffer value. A waiter polls it
 *     briefly, then sleeps in kUMGPUMethodWaitTimeline (the kernel counts waiters, the host raises the slot irq only
 *     while there are any).
 *   - memory is released only after the helper consumed every record pushed before the release (ring drained up to
 *     that point), so no record can name memory the helper has already unmapped. dev36: the free never waits for
 *     that; it notes the ring head, and the release happens at once if the helper is already past it, else on the
 *     channel's reaper thread when it is.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "umtl_chan.h"
#include "../../UMGPU/umgpu_uc.h"
#include "../../UMGPU/user/umgpu_ring.h"

#define UM_MAX_HANDLES     16384u          /* the helper's per-slot object table (metald.c lim.max_objects) */
#define UM_SMALL_MAX       (1u << 20)      /* allocations above this get their own AllocMemory */
#define UM_FREE_CHUNKS_KEEP 2u
#define UM_MBOX            8u              /* responses parked for other waiters */

struct chunk {
	uint64_t va, len, used;
	uint64_t hw;            /* high-water mark: bytes above it are still the kernel's zero fill */
	uint32_t mem;
	uint32_t live;          /* allocations in it */
	uint8_t dedicated, in_use;
};

struct umtl_chan {
	io_connect_t conn;
	uint32_t slot;
	volatile struct umgpu_slot_status *st;
	mach_vm_address_t st_va, rings_va;
	struct umgpu_ring_prod cmd;
	struct umgpu_ring_hdr *resp;
	uint8_t *resp_data;
	uint32_t resp_size;

	os_unfair_lock lock;        /* ring producer, fence values, handles, chunks, counters */
	os_unfair_lock resp_lock;
	uint64_t fence;             /* last value committed */
	uint32_t cb_next;
	uint32_t cookie;
	int dead;                   /* local error (ring protocol), besides st->error */

	/* responses read off the ring by a thread that waited for another cookie (under resp_lock) */
	struct mbox {
		uint16_t op;
		uint32_t cookie;
		union { struct umtl_stats s; struct umtl_resp_pso p; } u;
	} mb[UM_MBOX];
	uint32_t nmb;

	uint16_t gen[UM_MAX_HANDLES];
	uint32_t free_idx[UM_MAX_HANDLES];
	uint32_t nfree, next_idx;

	struct chunk *ch;
	uint32_t nch, capch;
	uint32_t cur_small;         /* chunk index + 1 of the bump chunk, 0 = none */

	struct umtl_gstats gs;

	/* 0.8 UMTL_RESP_FORMATS (under resp_lock): caps by MTLPixelFormat value, fmt_have once the record came */
	uint8_t fcaps[UMTL_FMT_INDEX_MAX];
	int fmt_have;
	int fmt_gave_up;            /* no record within the wait: a pre-0.8 host (atomic) */
	/* 0.9 UMTL_RESP_TEXLIMITS (under resp_lock): tl_idx[mtl] = entry + 1 in tl, 0 none; tl_have once it came */
	uint8_t tl_idx[UMTL_FMT_INDEX_MAX];
	struct umtl_texlimits_fmt tl[UMTL_MAX_FMTS];
	int tl_have;
	int tl_gave_up;             /* formats came, no limits within the wait: a 0.8 host (atomic) */
	uint32_t notices;           /* 0.9 UMTL_RESP_NOTICE records seen */

	/* dev36: releases waiting for the helper to consume the ring up to target (oldest first; under lock) */
	struct pend {
		uint32_t mem, target;
		uint64_t fence;         /* dev36b: the channel's last committed value at the free */
	} *pend;
	uint32_t npend, cappend;
	int reaper;                 /* the reaper thread runs (under lock) */
	int closing;                /* umtl_chan_close asked it to stop (under lock) */
	dispatch_semaphore_t rsem, rdone;
	uint64_t rel_deferred, rel_reaped;
};

static mach_timebase_info_data_t um_tb;

uint64_t
umtl_now_ns(void)
{
	if (!um_tb.denom) {
		mach_timebase_info(&um_tb);
	}
	return mach_absolute_time() * um_tb.numer / um_tb.denom;
}

static void
um_log(const char *what)
{
	syslog(LOG_ERR, "UMMetal: %s", what);
	if (getenv("UMMETAL_LOG")) {
		fprintf(stderr, "UMMetal[%d %s]: %s\n", getpid(), getprogname(), what);
	}
}

/* ------------------------------------------------------------------ open / close */
static kern_return_t
open_mtl_client(io_service_t gpu, io_connect_t *conn)
{
	kern_return_t kr = IOServiceOpen(gpu, mach_task_self(), kUMGPUOpenTypeMTL, conn);
	if (kr != kIOReturnSuccess)
		kr = IOServiceOpen(gpu, mach_task_self(), UMGPU_SLOT_CLASS_MTL, conn);
	return kr;
}

static kern_return_t
open_render_connection(io_service_t accel, io_connect_t *conn, const char **why)
{
	char cls[128] = "?";
	IOObjectGetClass(accel, cls);
	/* The display pipe owns the Metal registry ID. Its family also defines client type 1,
	   so sending the legacy MTL open to the pipe could open an unrelated family client. */
	int display_pipe = strcmp(cls, "UMIAF2Probe") == 0;
	if (!display_pipe && open_mtl_client(accel, conn) == kIOReturnSuccess)
		return kIOReturnSuccess;

	/* xnu-um exposes one render device, gpu0. Look it up on each retry so a late
	   publication can recover. Use ordinary IOServiceOpen with the calling task. */
	io_service_t gpu = IOServiceGetMatchingService(0, IOServiceMatching("UMGPUAccelerator"));
	if (!gpu) {
		*why = "UMGPUAccelerator is unavailable";
		return -1;
	}
	kern_return_t kr = open_mtl_client(gpu, conn);
	if (!display_pipe || kr != kIOReturnSuccess) {
		char message[192];
		snprintf(message, sizeof(message), "IOServiceOpen(port %#x class %s): render service %#x, MTL = %#x",
		    accel, cls, gpu, kr);
		um_log(message);
	}
	IOObjectRelease(gpu);
	if (kr != kIOReturnSuccess)
		*why = "cannot open the UMGPU Metal client";
	return kr;
}

struct umtl_chan *
umtl_chan_open(io_service_t accel, const char **why)
{
	const char *dummy;
	if (!why) {
		why = &dummy;
	}
	struct umtl_chan *c = calloc(1, sizeof(*c));
	if (!c) {
		*why = "out of memory";
		return NULL;
	}
	c->lock = OS_UNFAIR_LOCK_INIT;
	c->resp_lock = OS_UNFAIR_LOCK_INIT;
	c->next_idx = 1;
	kern_return_t kr = open_render_connection(accel, &c->conn, why);
	if (kr != kIOReturnSuccess) {
		free(c);
		return NULL;
	}
	uint64_t info[7] = { 0 };
	uint32_t n = 7;
	kr = IOConnectCallScalarMethod(c->conn, kUMGPUMethodGetInfo, NULL, 0, info, &n);
	if (kr != kIOReturnSuccess || n != 7 || info[6] != UMGPU_SLOT_CLASS_MTL || info[3] <= info[2] || info[2] >= info[1]) {
		*why = "GetInfo failed or not an MTL slot";
		goto fail;
	}
	c->slot = (uint32_t)info[0];
	/* one line per process: maps metald's "slot N" log lines to the guest process */
	syslog(LOG_NOTICE, "UMMetal: slot %u opened by pid %d (%s)", c->slot, getpid(), getprogname());
	uint64_t cmd_off = info[2], resp_off = info[3], slot_size = info[1];
	mach_vm_size_t sz = 0;
	if (IOConnectMapMemory64(c->conn, kUMGPUMemStatus, mach_task_self(), &c->st_va, &sz, kIOMapAnywhere) ||
	    sz < sizeof(struct umgpu_slot_status)) {
		*why = "cannot map the fence page";
		goto fail;
	}
	c->st = (volatile struct umgpu_slot_status *)(uintptr_t)c->st_va;
	sz = 0;
	if (IOConnectMapMemory64(c->conn, kUMGPUMemRings, mach_task_self(), &c->rings_va, &sz, kIOMapAnywhere) ||
	    sz < slot_size - cmd_off) {
		*why = "cannot map the rings";
		goto fail;
	}
	if (!c->st->open || c->st->error) {
		*why = "slot not open";
		goto fail;
	}
	struct umgpu_ring_hdr *ch = (struct umgpu_ring_hdr *)(uintptr_t)c->rings_va;
	struct umgpu_ring_hdr *rh = (struct umgpu_ring_hdr *)(uintptr_t)(c->rings_va + (resp_off - cmd_off));
	uint32_t cs = ch->size, rs = rh->size;
	if (!cs || (cs & (cs - 1)) || ch->data_offset < sizeof(*ch) || ch->data_offset + (uint64_t)cs > resp_off - cmd_off ||
	    !rs || (rs & (rs - 1)) || rh->data_offset < sizeof(*rh) ||
	    (resp_off - cmd_off) + rh->data_offset + (uint64_t)rs > sz) {
		*why = "bad ring geometry";
		goto fail;
	}
	umgpu_ring_prod_init(&c->cmd, ch);
	c->resp = rh;
	c->resp_data = (uint8_t *)rh + rh->data_offset;
	c->resp_size = rs;
	struct umtl_hello h = { { UMTL_OP_HELLO, 0, sizeof(h) }, UMTL_VERSION_MAJOR, UMTL_VERSION_MINOR, 0 };
	if (umtl_chan_push(c, &h, sizeof(h))) {
		*why = "HELLO failed";
		goto fail;
	}
	return c;
fail:
	if (c->rings_va) {
		IOConnectUnmapMemory64(c->conn, kUMGPUMemRings, mach_task_self(), c->rings_va);
	}
	if (c->st_va) {
		IOConnectUnmapMemory64(c->conn, kUMGPUMemStatus, mach_task_self(), c->st_va);
	}
	IOServiceClose(c->conn);
	free(c);
	return NULL;
}

/* The slot close releases everything the host holds for it (objects, memory, the helper's slot state). */
void
umtl_chan_close(struct umtl_chan *c)
{
	if (!c) {
		return;
	}
	os_unfair_lock_lock(&c->lock);
	c->closing = 1;
	int r = c->reaper;
	os_unfair_lock_unlock(&c->lock);
	if (r) {   /* dev36: the reaper stops at its next poll; what is pending goes with the slot */
		dispatch_semaphore_signal(c->rsem);
		dispatch_semaphore_wait(c->rdone, DISPATCH_TIME_FOREVER);
	}
	free(c->pend);
	IOConnectUnmapMemory64(c->conn, kUMGPUMemRings, mach_task_self(), c->rings_va);
	IOConnectUnmapMemory64(c->conn, kUMGPUMemStatus, mach_task_self(), c->st_va);
	IOServiceClose(c->conn);   /* unmaps AllocMemory chunks after the host released them */
	free(c->ch);
	free(c);
}

int
umtl_chan_error(struct umtl_chan *c)
{
	int e = c->st->error;
	return e ? e : c->dead;
}

uint32_t
umtl_chan_slot(struct umtl_chan *c)
{
	return c->slot;
}

/* ------------------------------------------------------------------ command ring */
static void
doorbell_if_asleep(struct umtl_chan *c)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);   /* head store before the consumer_sleeping load (Dekker with host) */
	if (c->cmd.hdr->consumer_sleeping) {
		IOConnectCallScalarMethod(c->conn, kUMGPUMethodDoorbell, NULL, 0, NULL, NULL);
		c->gs.doorbells++;
	} else {
		c->gs.doorbells_skipped++;
	}
}

/* Sleep for poll i of a wait on the helper: a few yields, then 50 us doubling every 16 polls up to 2 ms. A wait that
   lasts as long as a host shader translation (100 ms - 2 s) then costs a few hundred wakeups rather than thousands
   (P-PERF16: iconservicesagent's CPU after login was mostly these polls; each wakeup is a guest kernel round trip). */
static void
poll_sleep(unsigned i)
{
	if (i < 16) {
		usleep(0);
		return;
	}
	unsigned sh = (i - 16) / 16;
	usleep(sh >= 6 ? 2000 : 50u << sh);
}

/* Called with c->lock held. Writes whole records, publishing and waiting when the ring is full. */
static int
push_locked(struct umtl_chan *c, const uint8_t *buf, uint32_t len, uint32_t *head)
{
	uint32_t off = 0;
	while (off < len) {
		struct umgpu_rec_hdr h;
		if (len - off < sizeof(h)) {
			return -22;
		}
		memcpy(&h, buf + off, sizeof(h));
		if (h.size < sizeof(h) || (h.size & 7) || h.size > len - off || h.size > UMTL_MAX_RECORD) {
			return -22;
		}
		int r = umgpu_ring_write(&c->cmd, head, buf + off, h.size);
		if (r < 0) {
			return -22;
		}
		if (r == 0) {   /* full: let the helper catch up */
			umgpu_ring_publish(&c->cmd, *head);
			doorbell_if_asleep(c);
			c->gs.ring_full_waits++;
			uint64_t t0 = umtl_now_ns();
			for (unsigned spins = 0; umgpu_ring_free(&c->cmd) < h.size + 4096u &&
			    umtl_now_ns() - t0 < 10000000000ull; spins++) {
				if (c->st->error) {
					return c->st->error;
				}
				poll_sleep(spins);
			}
			continue;
		}
		off += h.size;
		c->gs.records++;
	}
	return 0;
}

static int
push_segments(struct umtl_chan *c, const void *const *seg, const uint32_t *slen, int nseg)
{
	int rc = umtl_chan_error(c);
	if (rc) {
		return rc;
	}
	uint32_t head = c->cmd.hdr->head;
	uint32_t total = 0;
	for (int i = 0; i < nseg && !rc; i++) {
		rc = push_locked(c, seg[i], slen[i], &head);
		total += slen[i];
	}
	if (rc) {
		c->dead = rc < 0 ? rc : -5;
		um_log("command ring push failed; the slot is unusable from now on");
		return c->dead;
	}
	umgpu_ring_publish(&c->cmd, head);
	doorbell_if_asleep(c);
	c->gs.pushes++;
	c->gs.ring_bytes += total;
	return 0;
}

int
umtl_chan_push(struct umtl_chan *c, const void *recs, uint32_t len)
{
	const void *s[1] = { recs };
	os_unfair_lock_lock(&c->lock);
	int rc = push_segments(c, s, &len, 1);
	os_unfair_lock_unlock(&c->lock);
	return rc;
}

int
umtl_chan_commit(struct umtl_chan *c, const void *recs, uint32_t len, uint64_t *value)
{
	os_unfair_lock_lock(&c->lock);
	uint32_t cb = ++c->cb_next;
	struct umtl_cb_begin b = { { UMTL_OP_CB_BEGIN, 0, sizeof(b) }, cb, 0 };
	struct umtl_cb_commit e = { { UMTL_OP_CB_COMMIT, 0, sizeof(e) }, cb, 0, c->fence + 1 };
	const void *s[3] = { &b, recs, &e };
	uint32_t l[3] = { sizeof(b), len, sizeof(e) };
	int rc = push_segments(c, s, l, 3);
	if (!rc) {
		c->fence++;
		c->gs.commits++;
	}
	*value = c->fence;
	os_unfair_lock_unlock(&c->lock);
	return rc;
}

/* Wait until the helper consumed everything pushed so far (memory release ordering, see the top). */
static int drain(struct umtl_chan *c);
int
umtl_chan_sync(struct umtl_chan *c)
{
	return drain(c);
}

static int
drain(struct umtl_chan *c)
{
	os_unfair_lock_lock(&c->lock);
	uint32_t target = c->cmd.hdr->head;
	os_unfair_lock_unlock(&c->lock);
	uint64_t t0 = umtl_now_ns();
	for (unsigned i = 0; (int32_t)(__atomic_load_n(&c->cmd.hdr->tail, __ATOMIC_ACQUIRE) - target) < 0; i++) {
		if (umtl_chan_error(c)) {
			return umtl_chan_error(c);
		}
		if (i == 32) {
			IOConnectCallScalarMethod(c->conn, kUMGPUMethodDoorbell, NULL, 0, NULL, NULL);
		}
		poll_sleep(i);
		if (umtl_now_ns() - t0 > 10000000000ull) {
			return -60;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ fences */
int
umtl_chan_done(struct umtl_chan *c, uint64_t value)
{
	return __atomic_load_n(&c->st->timeline[0], __ATOMIC_ACQUIRE) >= value;
}

uint64_t
umtl_chan_last_value(struct umtl_chan *c)
{
	os_unfair_lock_lock(&c->lock);
	uint64_t v = c->fence;
	os_unfair_lock_unlock(&c->lock);
	return v;
}

int
umtl_chan_wait(struct umtl_chan *c, uint64_t value, uint64_t timeout_ns)
{
	if (umtl_chan_done(c, value)) {
		return 0;
	}
	uint64_t t0 = umtl_now_ns(), calls = 0;
	int rc = 0;
	/* short poll first, then sleep in the kernel (UMMETAL_SPIN_NS overrides the poll window, for measurements) */
	static uint64_t spin_ns = ~0ull;
	if (spin_ns == ~0ull) {
		const char *e = getenv("UMMETAL_SPIN_NS");
		uint64_t v = 0;
		for (; e && *e >= '0' && *e <= '9'; e++) {
			v = v * 10 + (uint64_t)(*e - '0');
		}
		spin_ns = e ? v : 30000;
	}
	while (!umtl_chan_done(c, value) && umtl_now_ns() - t0 < spin_ns) {
		if ((rc = umtl_chan_error(c))) {
			break;
		}
	}
	while (!rc && !umtl_chan_done(c, value)) {
		if ((rc = umtl_chan_error(c))) {
			break;
		}
		uint64_t now = umtl_now_ns();
		if (timeout_ns && now - t0 >= timeout_ns) {
			rc = -60;   /* ETIMEDOUT */
			break;
		}
		uint64_t step = 100000000ull;   /* 100 ms slices: re-check errors */
		if (timeout_ns && timeout_ns - (now - t0) < step) {
			step = timeout_ns - (now - t0);
		}
		uint64_t in[3] = { 0, value, step };
		calls++;
		kern_return_t kr = IOConnectCallScalarMethod(c->conn, kUMGPUMethodWaitTimeline, in, 3, NULL, NULL);
		if (kr != kIOReturnSuccess && kr != kIOReturnTimeout) {
			rc = -5;
			break;
		}
	}
	uint64_t dt = umtl_now_ns() - t0;
	os_unfair_lock_lock(&c->lock);
	c->gs.waits++;
	c->gs.wait_calls += calls;
	c->gs.wait_ns += dt;
	if (dt > c->gs.wait_ns_max) {
		c->gs.wait_ns_max = dt;
	}
	os_unfair_lock_unlock(&c->lock);
	return rc;
}

/* ------------------------------------------------------------------ handles */
uint32_t
umtl_chan_handle_new(struct umtl_chan *c)
{
	uint32_t h = 0;
	os_unfair_lock_lock(&c->lock);
	uint32_t i = 0;
	if (c->nfree) {
		i = c->free_idx[--c->nfree];
	} else if (c->next_idx < UM_MAX_HANDLES) {
		i = c->next_idx++;
	}
	if (i) {
		h = ((uint32_t)(c->gen[i] & 0xfff) << 20) | i;
	}
	os_unfair_lock_unlock(&c->lock);
	if (!h) {
		um_log("out of object handles (16383 live objects)");
	}
	return h;
}

void
umtl_chan_handle_destroy(struct umtl_chan *c, uint32_t handle)
{
	uint32_t i = UMTL_HANDLE_INDEX(handle);
	if (!i || i >= UM_MAX_HANDLES) {
		return;
	}
	struct umtl_destroy d = { { UMTL_OP_DESTROY, 0, sizeof(d) }, handle, 0 };
	umtl_chan_push(c, &d, sizeof(d));
	os_unfair_lock_lock(&c->lock);
	c->gen[i]++;
	c->free_idx[c->nfree++] = i;   /* the DESTROY is on the ring before any create that reuses i */
	os_unfair_lock_unlock(&c->lock);
}

/* ------------------------------------------------------------------ memory */
static int
alloc_chunk(struct umtl_chan *c, uint64_t len, int dedicated, uint32_t *out)
{
	uint64_t in[2] = { len, UMGPU_MEMF_COHERENT }, o[3] = { 0, 0, 0 };
	uint32_t n = 3;
	kern_return_t kr = IOConnectCallScalarMethod(c->conn, kUMGPUMethodAllocMemory, in, 2, o, &n);
	if (kr != kIOReturnSuccess || !o[0] || !o[1] || o[1] > 0xffffffffull) {
		um_log("AllocMemory failed");
		return -12;
	}
	uint32_t i;
	for (i = 0; i < c->nch && c->ch[i].in_use; i++) {
	}
	if (i == c->capch) {
		uint32_t cap = c->capch ? 2 * c->capch : 64;
		struct chunk *nc = realloc(c->ch, cap * sizeof(*nc));
		if (!nc) {
			return -12;   /* the chunk stays allocated until the slot closes */
		}
		memset(nc + c->capch, 0, (cap - c->capch) * sizeof(*nc));
		c->ch = nc;
		c->capch = cap;
	}
	if (i == c->nch) {
		c->nch++;
	}
	c->ch[i] = (struct chunk){ .va = o[0], .len = len, .mem = (uint32_t)o[1], .dedicated = (uint8_t)dedicated,
		.in_use = 1 };
	c->gs.mem_chunks++;
	c->gs.mem_bytes += len;
	*out = i;
	return 0;
}

static int mem_alloc_once(struct umtl_chan *c, uint64_t len, uint64_t align, struct umtl_alloc *a);
static void reap_all(struct umtl_chan *c);

int
umtl_chan_mem_alloc(struct umtl_chan *c, uint64_t len, uint64_t align, struct umtl_alloc *a)
{
	int rc = mem_alloc_once(c, len, align, a);
	if (rc == -12) {
		os_unfair_lock_lock(&c->lock);
		uint32_t n = c->npend;
		os_unfair_lock_unlock(&c->lock);
		if (n) {   /* dev36: memory freed but not yet released may be what the kernel lacks */
			reap_all(c);
			rc = mem_alloc_once(c, len, align, a);
		}
	}
	return rc;
}

static int
mem_alloc_once(struct umtl_chan *c, uint64_t len, uint64_t align, struct umtl_alloc *a)
{
	memset(a, 0, sizeof(*a));
	if (!len || len > (1ull << 34) || !align || (align & (align - 1)) || align > 4096) {
		return -22;
	}
	int rc = 0;
	uint32_t i = 0;
	uint64_t off = 0;
	os_unfair_lock_lock(&c->lock);
	if (len > UM_SMALL_MAX) {
		uint64_t clen = (len + kUMGPUAllocChunk - 1) & ~(uint64_t)(kUMGPUAllocChunk - 1);
		rc = alloc_chunk(c, clen, 1, &i);
	} else {
		/* bump allocation in 2 MiB chunks; a chunk whose allocations are all freed is reset and reused */
		struct chunk *k = c->cur_small ? &c->ch[c->cur_small - 1] : NULL;
		off = k ? (k->used + align - 1) & ~(align - 1) : 0;
		if (!k || off + len > k->len) {
			k = NULL;
			for (uint32_t j = 0; j < c->nch; j++) {
				if (c->ch[j].in_use && !c->ch[j].dedicated && !c->ch[j].live && c->ch[j].len >= len) {
					k = &c->ch[j];
					k->used = 0;
					i = j;
					break;
				}
			}
			if (!k && !(rc = alloc_chunk(c, kUMGPUAllocChunk, 0, &i))) {
				k = &c->ch[i];
			}
			if (k) {
				c->cur_small = i + 1;
				off = 0;
			}
		} else {
			i = c->cur_small - 1;
		}
	}
	if (!rc) {
		struct chunk *k = &c->ch[i];
		k->used = off + len;
		k->live++;
		a->va = (void *)(uintptr_t)(k->va + off);
		a->mem = k->mem;
		a->off = off;
		a->len = len;
		a->chunk = i + 1;
		if (off < k->hw) {   /* reused space: clear it (Metal buffers start zeroed in practice) */
			memset(a->va, 0, (off + len < k->hw ? off + len : k->hw) - off);
		}
		if (off + len > k->hw) {
			k->hw = off + len;
		}
	}
	os_unfair_lock_unlock(&c->lock);
	return rc;
}

static void
release_now(struct umtl_chan *c, uint32_t mem)
{
	uint64_t in[1] = { mem };
	IOConnectCallScalarMethod(c->conn, kUMGPUMethodReleaseMemory, in, 1, NULL, NULL);
}

/* the helper consumed every record pushed before ring position target */
static int
consumed(struct umtl_chan *c, uint32_t target)
{
	return (int32_t)(__atomic_load_n(&c->cmd.hdr->tail, __ATOMIC_ACQUIRE) - target) >= 0;
}

/* Take the oldest pending release if the helper is past it (removed under lock: one taker releases it). */
static int
take_consumed(struct umtl_chan *c, uint32_t *mem)
{
	int got = 0;
	os_unfair_lock_lock(&c->lock);
	if (c->npend && consumed(c, c->pend[0].target) && umtl_chan_done(c, c->pend[0].fence)) {
		*mem = c->pend[0].mem;
		memmove(&c->pend[0], &c->pend[1], (c->npend - 1) * sizeof(c->pend[0]));
		c->npend--;
		c->rel_reaped++;
		got = 1;
	}
	os_unfair_lock_unlock(&c->lock);
	return got;
}

/* Wait (on this thread) until everything pending is consumed, and release it. A dead slot keeps it. */
static void
reap_all(struct umtl_chan *c)
{
	if (drain(c)) {
		return;
	}
	os_unfair_lock_lock(&c->lock);
	uint64_t f = c->npend ? c->pend[c->npend - 1].fence : 0;
	os_unfair_lock_unlock(&c->lock);
	if (f && umtl_chan_wait(c, f, 10000000000ull)) {
		return;
	}
	uint32_t mem;
	while (take_consumed(c, &mem)) {
		release_now(c, mem);
	}
}

static void *
reaper_main(void *arg)
{
	struct umtl_chan *c = arg;
	for (;;) {
		dispatch_semaphore_wait(c->rsem, DISPATCH_TIME_FOREVER);
		for (unsigned i = 0;;) {
			os_unfair_lock_lock(&c->lock);
			int stop = c->closing;
			uint32_t n = c->npend;
			os_unfair_lock_unlock(&c->lock);
			if (stop) {
				dispatch_semaphore_signal(c->rdone);
				return NULL;
			}
			if (!n || umtl_chan_error(c)) {
				break;   /* nothing left, or a dead slot: the slot close releases what is pending */
			}
			uint32_t mem;
			if (take_consumed(c, &mem)) {
				release_now(c, mem);
				i = 0;
				continue;
			}
			os_unfair_lock_lock(&c->lock);
			uint64_t wf = c->npend && consumed(c, c->pend[0].target) ? c->pend[0].fence : 0;
			os_unfair_lock_unlock(&c->lock);
			if (wf) {   /* dev36b: consumed, its command buffers still running: sleep on the timeline */
				umtl_chan_wait(c, wf, 2000000ull);
				i = 0;
				continue;
			}
			if (i == 32) {
				IOConnectCallScalarMethod(c->conn, kUMGPUMethodDoorbell, NULL, 0, NULL, NULL);
			}
			poll_sleep(i < 200 ? i++ : i);   /* up to 2 ms between looks, as drain() */
		}
	}
}

/* dev36: release mem once the helper consumed the ring up to now, without waiting for it here */
static void
release_mem(struct umtl_chan *c, uint32_t mem)
{
	int start = 0, wake = 0, now = 0;
	os_unfair_lock_lock(&c->lock);
	uint32_t target = c->cmd.hdr->head;
	uint64_t fence = c->fence;
	if (!c->npend && consumed(c, target) && umtl_chan_done(c, fence)) {
		now = 1;   /* the helper is past every record naming it and the GPU finished what was committed */
	} else if (c->npend == c->cappend && !c->closing) {
		uint32_t cap = c->cappend ? 2 * c->cappend : 32;
		struct pend *n = realloc(c->pend, cap * sizeof(*n));
		if (n) {
			c->pend = n;
			c->cappend = cap;
		}
	}
	if (!now && c->npend < c->cappend) {
		c->pend[c->npend++] = (struct pend){ mem, target, fence };
		c->rel_deferred++;
		if (!c->reaper) {
			c->reaper = start = 1;
			c->rsem = dispatch_semaphore_create(0);
			c->rdone = dispatch_semaphore_create(0);
		}
		wake = 1;
	} else if (!now) {
		now = -1;   /* no room to note it: wait here, as before dev36 */
	}
	os_unfair_lock_unlock(&c->lock);
	if (start) {
		pthread_t t;
		if (pthread_create(&t, NULL, reaper_main, c) == 0) {
			pthread_detach(t);
		} else {
			um_log("cannot start the memory reaper: releases wait for the ring");
			os_unfair_lock_lock(&c->lock);
			c->reaper = 0;
			os_unfair_lock_unlock(&c->lock);
			reap_all(c);
			return;
		}
	}
	if (wake) {
		dispatch_semaphore_signal(c->rsem);
	} else if (now > 0) {
		release_now(c, mem);
	} else if (!drain(c)) {
		release_now(c, mem);
	}
}

void
umtl_chan_mem_free(struct umtl_chan *c, struct umtl_alloc *a)
{
	if (!a->mem) {
		return;
	}
	uint32_t rel = 0;
	os_unfair_lock_lock(&c->lock);
	if (!a->chunk) {
		rel = a->mem;
		c->gs.mem_imports--;
	} else if (a->chunk <= c->nch) {
		struct chunk *k = &c->ch[a->chunk - 1];
		if (k->live) {
			k->live--;
		}
		if (!k->live) {
			uint32_t idle = 0;
			for (uint32_t j = 0; j < c->nch; j++) {
				idle += c->ch[j].in_use && !c->ch[j].dedicated && !c->ch[j].live;
			}
			if (k->dedicated || (idle > UM_FREE_CHUNKS_KEEP && c->cur_small != a->chunk)) {
				rel = k->mem;
				c->gs.mem_chunks--;
				c->gs.mem_bytes -= k->len;
				if (c->cur_small == a->chunk) {
					c->cur_small = 0;
				}
				memset(k, 0, sizeof(*k));
			} else if (c->cur_small == a->chunk) {
				k->used = 0;
			}
		}
	}
	os_unfair_lock_unlock(&c->lock);
	memset(a, 0, sizeof(*a));
	if (rel) {
		release_mem(c, rel);
	}
}

int
umtl_chan_mem_import(struct umtl_chan *c, void *va, uint64_t len, int readonly, struct umtl_alloc *a)
{
	memset(a, 0, sizeof(*a));
	if (!va || ((uintptr_t)va & 4095) || !len || (len & 4095)) {
		return -22;
	}
	uint64_t in[3] = { (uint64_t)(uintptr_t)va, len, UMGPU_MEMF_COHERENT | (readonly ? UMGPU_MEMF_READONLY : 0) };
	uint64_t o[1] = { 0 };
	uint32_t n = 1;
	kern_return_t kr = IOConnectCallScalarMethod(c->conn, kUMGPUMethodImportMemory, in, 3, o, &n);
	if (kr != kIOReturnSuccess || !o[0] || o[0] > 0xffffffffull) {
		return -12;
	}
	a->va = va;
	a->mem = (uint32_t)o[0];
	a->len = len;
	os_unfair_lock_lock(&c->lock);
	c->gs.mem_imports++;
	os_unfair_lock_unlock(&c->lock);
	return 0;
}

int
umtl_chan_mem_import_surface(struct umtl_chan *c, uint32_t surface_id, int readonly, struct umtl_alloc *a,
    uint64_t *copied)
{
	memset(a, 0, sizeof(*a));
	*copied = 0;
	if (!surface_id) {
		return -22;
	}
	uint64_t in[2] = { surface_id, UMGPU_MEMF_COHERENT | (readonly ? UMGPU_MEMF_READONLY : 0) };
	uint64_t o[4] = { 0, 0, 0, 0 };
	uint32_t n = 4;
	kern_return_t kr = IOConnectCallScalarMethod(c->conn, kUMGPUMethodImportIOSurface, in, 2, o, &n);
	if (kr != kIOReturnSuccess || n < 2 || !o[0] || o[0] > 0xffffffffull || !o[1]) {
		return -12;
	}
	a->mem = (uint32_t)o[0];
	a->len = o[1];
	*copied = n >= 4 ? o[3] : 0;
	os_unfair_lock_lock(&c->lock);
	c->gs.mem_imports++;
	os_unfair_lock_unlock(&c->lock);
	return 0;
}

int64_t
umtl_chan_surface_sync(struct umtl_chan *c, uint32_t mem, uint64_t off, uint64_t len, int dir)
{
	uint64_t in[4] = { mem, off, len, (uint64_t)dir };
	uint64_t o[1] = { 0 };
	uint32_t n = 1;
	kern_return_t kr = IOConnectCallScalarMethod(c->conn, kUMGPUMethodSyncIOSurface, in, 4, o, &n);
	if (kr != kIOReturnSuccess) {
		return -5;
	}
	if (o[0]) {
		umtl_chan_count_cpu_copy(c, o[0]);   /* a kernel copy, counted with the driver's own */
	}
	return (int64_t)o[0];
}

/* ------------------------------------------------------------------ responses */
static int
resp_match(uint16_t op, uint32_t cookie, uint16_t rop, uint32_t rcookie)
{
	return op == rop && cookie == rcookie;
}

/* Take the response (op, cookie) into out: from the parked ones, else off the ring, parking the other STATS and PSO
   answers it passes (they belong to other threads' cookies). 1 found, 0 not yet, -errno ring protocol error.
   Called with resp_lock held. */
static int
resp_take(struct umtl_chan *c, uint16_t op, uint32_t cookie, void *out, uint32_t size)
{
	for (uint32_t i = 0; i < c->nmb; i++) {
		if (resp_match(op, cookie, c->mb[i].op, c->mb[i].cookie)) {
			memcpy(out, &c->mb[i].u, size);
			c->mb[i] = c->mb[--c->nmb];
			return 1;
		}
	}
	for (;;) {
		uint32_t tail = c->resp->tail;
		uint32_t head = __atomic_load_n(&c->resp->head, __ATOMIC_ACQUIRE);
		if (head == tail) {
			return 0;
		}
		uint32_t avail = head - tail, off = tail & (c->resp_size - 1);
		struct umgpu_rec_hdr h;
		if (avail < sizeof(h) || avail > c->resp_size || (tail & 7)) {
			return -5;
		}
		memcpy(&h, c->resp_data + off, sizeof(h));
		if (h.size < sizeof(h) || (h.size & 7) || h.size > avail || h.size > c->resp_size - off) {
			return -5;
		}
		struct mbox m;
		int have = 0;
		if (h.op == UMTL_RESP_STATS && (h.size == sizeof(struct umtl_resp_stats) || h.size == UMTL_STATS_08_SIZE)) {
			struct umtl_resp_stats r;   /* a 0.8 host's is shorter: its two 0.9 counters read 0 */
			memset(&r, 0, sizeof(r));
			memcpy(&r, c->resp_data + off, h.size);
			m.op = UMTL_RESP_STATS;
			m.cookie = r.cookie;
			m.u.s = r.s;
			have = 1;
		} else if (h.op == UMTL_RESP_PSO && h.size == sizeof(struct umtl_resp_pso)) {
			memcpy(&m.u.p, c->resp_data + off, sizeof(m.u.p));
			m.u.p.msg[sizeof(m.u.p.msg) - 1] = 0;
			m.op = UMTL_RESP_PSO;
			m.cookie = m.u.p.cookie;
			have = 1;
		} else if (h.op == UMTL_RESP_FORMATS && h.size >= sizeof(struct umtl_resp_formats) && !c->fmt_have) {
			struct umtl_resp_formats r;
			memcpy(&r, c->resp_data + off, sizeof(r));
			if (r.count >= 1 && r.count <= UMTL_MAX_FMTS &&
			    h.size >= sizeof(r) + (uint64_t)r.count * sizeof(struct umtl_fmt_caps)) {
				for (uint32_t i = 0; i < r.count; i++) {
					struct umtl_fmt_caps f;
					memcpy(&f, c->resp_data + off + sizeof(r) + i * sizeof(f), sizeof(f));
					if (f.mtl < UMTL_FMT_INDEX_MAX) {
						c->fcaps[f.mtl] = f.caps;
					}
				}
				c->fmt_have = 1;
			} else {
				um_log("host sent a malformed pixel-format record: ignored (built-in table kept)");
			}
		} else if (h.op == UMTL_RESP_TEXLIMITS && h.size >= sizeof(struct umtl_resp_texlimits) && !c->tl_have) {
			struct umtl_resp_texlimits r;
			memcpy(&r, c->resp_data + off, sizeof(r));
			if (r.count >= 1 && r.count <= UMTL_MAX_FMTS &&
			    h.size >= sizeof(r) + (uint64_t)r.count * sizeof(struct umtl_texlimits_fmt)) {
				for (uint32_t i = 0; i < r.count; i++) {
					memcpy(&c->tl[i], c->resp_data + off + sizeof(r) + i * sizeof(c->tl[i]), sizeof(c->tl[i]));
					if (c->tl[i].mtl < UMTL_FMT_INDEX_MAX) {
						c->tl_idx[c->tl[i].mtl] = (uint8_t)(i + 1);
					}
				}
				c->tl_have = 1;
			} else {
				um_log("host sent a malformed texture-limits record: ignored");
			}
		} else if (h.op == UMTL_RESP_NOTICE && h.size >= sizeof(struct umtl_resp_notice)) {
			struct umtl_resp_notice n;
			memcpy(&n, c->resp_data + off, sizeof(n));
			if (c->notices++ < 16) {
				static const char *const why[6] = { "?", "format", "usage", "shape", "sample count", "memory layout" };
				char msg[192];
				snprintf(msg, sizeof(msg), "host refused texture %#x (%s; no slot error): its uses are dropped "
				    "(record op %#x at ring byte %llu)", n.handle, why[n.reason < 6 ? n.reason : 0], n.op,
				    (unsigned long long)n.cmd_pos);
				um_log(msg);
			}
		} else if (h.op == UMTL_RESP_ERROR && h.size >= sizeof(struct umtl_resp_error)) {
			struct umtl_resp_error e;
			memcpy(&e, c->resp_data + off, sizeof(e));
			char msg[160];
			snprintf(msg, sizeof(msg), "host reported slot error %d: op %#x handle %#x detail %u at ring byte %llu",
			    e.err, e.op, e.handle, e.detail, (unsigned long long)e.cmd_pos);
			um_log(msg);
		}
		__atomic_store_n(&c->resp->tail, tail + h.size, __ATOMIC_RELEASE);
		if (!have) {
			continue;
		}
		if (resp_match(op, cookie, m.op, m.cookie)) {
			memcpy(out, &m.u, size);
			return 1;
		}
		if (c->nmb == UM_MBOX) {
			um_log("response mailbox full: dropped the oldest parked response");
			memmove(&c->mb[0], &c->mb[1], (UM_MBOX - 1) * sizeof(c->mb[0]));
			c->nmb--;
		}
		c->mb[c->nmb++] = m;
	}
}

/* Poll for the response: the host answers within its processing of the record (no interrupt for responses).
   poll_sleep: a 20 ms translation costs ~50 wakeups, a 1 s one ~540. */
static int
resp_wait(struct umtl_chan *c, uint16_t op, uint32_t cookie, void *out, uint32_t size, uint64_t timeout_ns)
{
	uint64_t t0 = umtl_now_ns();
	for (unsigned i = 0;; i++) {
		os_unfair_lock_lock(&c->resp_lock);
		int rc = resp_take(c, op, cookie, out, size);
		os_unfair_lock_unlock(&c->resp_lock);
		if (rc) {
			return rc > 0 ? 0 : rc;
		}
		if ((rc = umtl_chan_error(c))) {
			return rc;
		}
		if (umtl_now_ns() - t0 > timeout_ns) {
			return -60;
		}
		poll_sleep(i);
	}
}

/* 0.8: the device's caps for pixel format mtl (UMTL_FMT_*): 1 and *caps when the host sent its format record, 0 when
   it sent none (a host older than 0.8). The first call waits for the record (the host sends it on accepting HELLO,
   the slot's first record), at most 250 ms; after that the answer is fixed for the channel. */
int
umtl_chan_fmt_caps(struct umtl_chan *c, uint32_t mtl, uint8_t *caps)
{
	static const uint64_t wait_ns = 250000000ull;
	*caps = 0;
	os_unfair_lock_lock(&c->resp_lock);
	int have = c->fmt_have;
	os_unfair_lock_unlock(&c->resp_lock);
	if (!have && !__atomic_load_n(&c->fmt_gave_up, __ATOMIC_ACQUIRE)) {
		uint64_t t0 = umtl_now_ns();
		for (unsigned i = 0;; i++) {
			uint8_t dummy[8];
			os_unfair_lock_lock(&c->resp_lock);
			int rc = resp_take(c, 0xffff, 0, dummy, 0);   /* matches nothing: reads the ring, parks answers */
			have = c->fmt_have;
			os_unfair_lock_unlock(&c->resp_lock);
			if (have || rc < 0 || umtl_chan_error(c) || umtl_now_ns() - t0 > wait_ns) {
				break;
			}
			poll_sleep(i);
		}
		if (!have) {
			__atomic_store_n(&c->fmt_gave_up, 1, __ATOMIC_RELEASE);
			um_log("host sent no pixel-format record (older than wire 0.8): built-in format table");
		}
	}
	if (!have) {
		return 0;
	}
	*caps = mtl < UMTL_FMT_INDEX_MAX ? c->fcaps[mtl] : 0;
	return 1;
}

/* 0.9: the device's largest texture of format mtl and shape tl (UMTL_TL_*): 1 and *out when the host sent its
   texture-limits record (an all-zero *out: no texture of that shape), 0 when it sent none (older than 0.9). The host
   sends it right after the format record; the first call waits for it at most 50 ms more, then it is fixed. */
int
umtl_chan_tex_limit(struct umtl_chan *c, uint32_t mtl, uint32_t tl, struct umtl_tex_limit *out)
{
	static const uint64_t wait_ns = 50000000ull;
	memset(out, 0, sizeof(*out));
	uint8_t caps;
	if (tl >= UMTL_TL_N || !umtl_chan_fmt_caps(c, mtl, &caps)) {
		return 0;   /* no format record: no limits record either */
	}
	os_unfair_lock_lock(&c->resp_lock);
	int have = c->tl_have;
	os_unfair_lock_unlock(&c->resp_lock);
	if (!have && !__atomic_load_n(&c->tl_gave_up, __ATOMIC_ACQUIRE)) {
		uint64_t t0 = umtl_now_ns();
		for (unsigned i = 0;; i++) {
			uint8_t dummy[8];
			os_unfair_lock_lock(&c->resp_lock);
			int rc = resp_take(c, 0xffff, 0, dummy, 0);
			have = c->tl_have;
			os_unfair_lock_unlock(&c->resp_lock);
			if (have || rc < 0 || umtl_chan_error(c) || umtl_now_ns() - t0 > wait_ns) {
				break;
			}
			poll_sleep(i);
		}
		if (!have) {
			__atomic_store_n(&c->tl_gave_up, 1, __ATOMIC_RELEASE);
			um_log("host sent no texture-limits record (older than wire 0.9): built-in limits");
		}
	}
	if (!have) {
		return 0;
	}
	uint8_t ix = mtl < UMTL_FMT_INDEX_MAX ? c->tl_idx[mtl] : 0;
	if (ix) {
		*out = c->tl[ix - 1].t[tl];
	}
	return 1;
}

uint32_t
umtl_chan_cookie(struct umtl_chan *c)
{
	os_unfair_lock_lock(&c->lock);
	uint32_t cookie = ++c->cookie;
	os_unfair_lock_unlock(&c->lock);
	return cookie;
}

int
umtl_chan_pso_wait(struct umtl_chan *c, uint32_t cookie, struct umtl_resp_pso *out, uint64_t timeout_ns)
{
	memset(out, 0, sizeof(*out));
	return resp_wait(c, UMTL_RESP_PSO, cookie, out, sizeof(*out), timeout_ns);
}

int
umtl_chan_host_stats(struct umtl_chan *c, struct umtl_stats *out)
{
	memset(out, 0, sizeof(*out));
	uint32_t cookie = umtl_chan_cookie(c);
	struct umtl_stats_query q = { { UMTL_OP_STATS_QUERY, 0, sizeof(q) }, cookie, 0 };
	int rc = umtl_chan_push(c, &q, sizeof(q));
	return rc ? rc : resp_wait(c, UMTL_RESP_STATS, cookie, out, sizeof(*out), 2000000000ull);
}

void
umtl_chan_guest_stats(struct umtl_chan *c, struct umtl_gstats *out)
{
	os_unfair_lock_lock(&c->lock);
	*out = c->gs;
	os_unfair_lock_unlock(&c->lock);
}

void
umtl_chan_rel_stats(struct umtl_chan *c, uint64_t out[3])
{
	os_unfair_lock_lock(&c->lock);
	out[0] = c->rel_deferred;
	out[1] = c->rel_reaped;
	out[2] = c->npend;
	os_unfair_lock_unlock(&c->lock);
}

void
umtl_chan_count_cpu_copy(struct umtl_chan *c, uint64_t bytes)
{
	os_unfair_lock_lock(&c->lock);
	c->gs.cpu_copy_bytes += bytes;
	os_unfair_lock_unlock(&c->lock);
}

void
umtl_chan_count_present(struct umtl_chan *c)
{
	os_unfair_lock_lock(&c->lock);
	c->gs.presents++;
	os_unfair_lock_unlock(&c->lock);
}
