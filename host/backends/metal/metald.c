/*
 * xnu-um-metald: the host helper that executes guest Metal (UMTL rings) on a host GPU. One per VM, spawned by the
 * launcher with the control socket as fd 3 (metald_proto.h). Engine: vkdirect (umtl_vk.c) for now.
 *
 *   xnu-um-metald            (normal: protocol on fd 3)
 *   xnu-um-metald --probe    (print the device it would use, warm up, exit)
 *
 * The helper maps only what the launcher names: each open slot's window and each imported memory object (one
 * contiguous view per object, built from its RAM memfd segments with MAP_FIXED). It snapshots every ring record
 * before decoding it, and keeps its own ring tail; ring geometry comes from SLOT_OPEN, never from guest memory.
 * Sandbox (runtime/sandbox.c, P-MTL5 answer): um_sandbox_early() first in main, um_sandbox_lock() after the device
 * exists and the warm-up ran, before the CONFIG ACK, so no guest byte is read unlocked. Spawn, rlimits and namespaces
 * are the runtime's (runtime/helper.c).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <malloc.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "metald_proto.h"
#include "umtl_decode.h"
#include "umtl_vk.h"
#include "umtl_xlat.h"
#include "../../runtime/um_helper.h"

#define RING_HDR 256u
#define MAX_SLOTS 63u
#define MAX_MEMS 4096u
#define SPIN_NS 50000ull          /* poll the rings this long after the last work before sleeping */
/* With no slot open for this long, cached pipelines nothing uses are freed (lavapipe keeps tens of MiB of NIR and
   code per big pipeline: CA's generic one is ~57 MiB) and the heap is trimmed. A later app rebuilds them from the
   disk cache (VkPipeline only). */
#ifndef METALD_TEST_OPEN          /* test builds only (-DMETALD_TEST_OPEN=1, xnu-um-metald-open): see do_slot_open */
#define METALD_TEST_OPEN 0
#endif
#ifndef METALD_TEST_REFUSE        /* test builds only (-DMETALD_TEST_REFUSE=1, xnu-um-metald-refuse): the control */
#define METALD_TEST_REFUSE 0      /* thread refuses the first later packet of an import (-EBUSY), as its order guard */
#endif                            /* does; tests/ctlthr.inc.c ctlr */
#if METALD_TEST_OPEN
#define IDLE_EVICT_NS (5ull * 1000000ull)   /* the open vs idle eviction race, looped (tests/ctlthr.inc.c ctl7) */
#else
#define IDLE_EVICT_NS (30ull * 1000000000ull)
#endif
static uint64_t g_idle_since;     /* when the last open slot closed; 0 = a slot is open or nothing to evict */
static uint64_t g_open_report;    /* bit i: slot i opened, its "mem slot open" line not written yet (the main loop does:
                                     mem_report keeps the peaks, main-thread state) */
/* h10: while slots are open (a desktop always has some: WindowServer, Dock, ...), a cached pipeline nothing uses is
   freed once unused for PSO_MAX_AGE_NS, and beyond PSO_MAX_UNREF of them (least recently used first), by a timer of
   the loop (uvk_pso_trim_due), never per draw. Coming back costs its VkPipeline build again (the translation is on
   disk): 5-60 ms on lavapipe. XNU_UM_METALD_PSO_AGE_MS (host operator, tests; forwarded by the launcher) sets the
   age. */
#define PSO_MAX_AGE_NS (60ull * 1000000000ull)
#define PSO_MAX_UNREF  32u
/* h26: and while the unreferenced ones plus the idle VkPipelines are estimated above this (least recently used
   first). XNU_UM_METALD_PSO_CAP_MB (host operator, A/B runs; 0 = no cap) overrides it. */
#ifndef METALD_PSO_CAP_MB_DEFAULT
#define METALD_PSO_CAP_MB_DEFAULT 160u
#endif

static int g_verbose;
static void pipe_wake(const char *why);   /* h26 */
static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	flockfile(stderr);   /* one line, also with the control thread logging */
	fprintf(stderr, "metald: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	funlockfile(stderr);
	va_end(ap);
}

/* Memory evidence (DESIGN.md 5.1): /proc/self/status and smaps_rollup, opened before the sandbox and re-read with
   pread (allowed by the seccomp list), plus glibc's heap counters. -1: not available (then nothing is logged). */
static int g_pst = -1, g_psr = -1;
static long g_data_peak;          /* largest VmData seen at a report (KiB): what RLIMIT_DATA must cover */
static long g_data_now;           /* VmData at the last report (KiB; the fatal-signal line) */
static long g_hwm;                /* VmHWM at the last report (KiB) */
/* h17: the largest anonymous RSS and Pss_Anon seen at a report (KiB). VmHWM counts file pages too, whose residency
   depends on the container's page cache pressure; these are what metald itself holds. */
static long g_anon_peak, g_pss_peak;
/* h19: memfd use, MiB: the GPU window (G.mem_fd) and lavapipe's device-memory memfd (found once, before the lock) */
static int g_lpfd = -1;
static long g_win_peak, g_lp_peak, g_lp_size_peak, g_win_logged, g_lp_logged;

static void memfd_use(int fd, long *size, long *alloc)
{
	struct stat st;
	*size = *alloc = -1;
	if (fd >= 0 && !fstat(fd, &st)) {
		*size = (long)(st.st_size >> 20);
		*alloc = (long)(((uint64_t)st.st_blocks * 512u) >> 20);
	}
}

static void find_lp_fd(void)
{
	char p[48], l[96];
	for (int fd = 0; fd < 4096; fd++) {
		snprintf(p, sizeof(p), "/proc/self/fd/%d", fd);
		ssize_t n = readlink(p, l, sizeof(l) - 1);
		if (n <= 0)
			continue;
		l[n] = 0;
		if (!strncmp(l, "/memfd:allocation fd", 20)) {
			g_lpfd = fd;
			return;
		}
	}
}

static long kv_kib(const char *buf, const char *key)
{
	const char *p = strstr(buf, key);
	return p ? strtol(p + strlen(key), NULL, 10) : -1;
}

static void pso_summary(char *out, size_t cap);

static int memfd_win_fd(void);
static void devmem_suffix(char *out, size_t cap);   /* h22 */
static void mem_report(const char *tag, unsigned slot)
{
	char b[4096], r[2048];
	if (g_pst < 0)
		return;
	ssize_t n = pread(g_pst, b, sizeof(b) - 1, 0);
	if (n <= 0)
		return;
	b[n] = 0;
	ssize_t m = g_psr >= 0 ? pread(g_psr, r, sizeof(r) - 1, 0) : -1;
	r[m > 0 ? m : 0] = 0;
	struct mallinfo2 mi = mallinfo2();
	long data = kv_kib(b, "VmData:");
	g_data_peak = data > g_data_peak ? data : g_data_peak;
	g_data_now = data;
	g_hwm = kv_kib(b, "VmHWM:");
	long an = kv_kib(b, "RssAnon:"), pa = kv_kib(r, "Pss_Anon:");
	g_anon_peak = an > g_anon_peak ? an : g_anon_peak;
	g_pss_peak = pa > g_pss_peak ? pa : g_pss_peak;
	char pc[1024];
	pso_summary(pc, sizeof(pc));
	long ws, wa, ls, la;
	memfd_use(memfd_win_fd(), &ws, &wa);
	memfd_use(g_lpfd, &ls, &la);
	g_win_peak = wa > g_win_peak ? wa : g_win_peak;
	g_lp_peak = la > g_lp_peak ? la : g_lp_peak;
	g_lp_size_peak = ls > g_lp_size_peak ? ls : g_lp_size_peak;
	g_win_logged = wa;
	g_lp_logged = la;
	size_t pl = strlen(pc);
	snprintf(pc + pl, sizeof(pc) - pl, "; memfds: GPU window %ld of %ld MiB allocated (peak seen %ld), lavapipe device "
	         "memory %ld MiB allocated in a %ld MiB file (peaks seen %ld, %ld)", wa, ws, g_win_peak, la, ls, g_lp_peak,
	         g_lp_size_peak);
	pl = strlen(pc);
	devmem_suffix(pc + pl, sizeof(pc) - pl);
	logf_("mem %s %u: RSS %ld MiB (anon %ld, file %ld, shmem %ld), peak %ld MiB; Pss_Anon %ld Pss_Shmem %ld MiB; "
	      "peaks seen: anon %ld Pss_Anon %ld MiB; VmData %ld MiB (peak seen %ld); malloc in use %zu MiB, free in "
	      "arenas %zu MiB, mmapped %zu MiB%s", tag, slot, kv_kib(b, "VmRSS:") >> 10, an >> 10,
	      kv_kib(b, "RssFile:") >> 10, kv_kib(b, "RssShmem:") >> 10, g_hwm >> 10, pa >> 10,
	      kv_kib(r, "Pss_Shmem:") >> 10, g_anon_peak >> 10, g_pss_peak >> 10, data >> 10, g_data_peak >> 10,
	      mi.uordblks >> 20, mi.fordblks >> 20, mi.hblkhd >> 20, pc);
}

/* h15: the pipeline workers' memory gate (uvk_pso_mem_gate): VmData now, KiB (pread: thread-safe) */
static long vmdata_kib(void)
{
	char b[4096];
	ssize_t n = g_pst >= 0 ? pread(g_pst, b, sizeof(b) - 1, 0) : -1;
	if (n <= 0)
		return -1;
	b[n] = 0;
	return kv_kib(b, "VmData:");
}

static long rss_anon_kib(void)
{
	char b[4096];
	ssize_t n = g_pst >= 0 ? pread(g_pst, b, sizeof(b) - 1, 0) : -1;
	if (n <= 0)
		return -1;
	b[n] = 0;
	return kv_kib(b, "RssAnon:");
}

/* h17: Pss_Anon now, KiB (the prewarm's per-recipe measurement; pread: thread-safe) */
static long pss_anon_kib(void)
{
	char r[2048];
	ssize_t m = g_psr >= 0 ? pread(g_psr, r, sizeof(r) - 1, 0) : -1;
	if (m <= 0)
		return -1;
	r[m] = 0;
	return kv_kib(r, "Pss_Anon:");
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

struct hmem {                     /* one imported guest memory object */
	uint32_t id, flags;
	uint64_t size, filled;        /* filled: bytes mapped so far (MTLD_MEMF_MORE) */
	uint8_t *va;
	struct uvk_mem *um;
};

struct ring { struct umgpu_ring_hdr *hdr; uint8_t *data; uint32_t size, tail; };

struct hslot {
	int open;
	uint32_t idx;
	uint8_t *win;
	uint64_t win_len;
	struct umgpu_slot_status *st;
	struct ring cmd, resp;
	uint32_t resp_head;
	int dbfd;
	struct umtl_slot dec;
	struct uvk_slot *eng;
	struct hmem *mem[MAX_MEMS];   /* small table, linear search by id */
	uint32_t nmem;
	/* control thread: guards mem[], nmem and each hmem's filled and um. The control thread inserts and fills
	   (MEM_IMPORT) while the main thread looks up (decode hooks); removal (release, close) runs on the main thread
	   while the control thread waits for it. Never held across a wait for the GPU. */
	pthread_mutex_t mlk;
	uint64_t pos;
	uint64_t notices_dropped;     /* h14: UMTL_RESP_NOTICEs not sent (the ring was more than half full) */
	uint32_t pid;                 /* h25: the guest process that opened it (activity log) */
	uint8_t rec[UMTL_MAX_RECORD];
};

static struct {
	int ctl, mem_fd, irq_efd;
	struct mtld_irq_page *irq;
	uint64_t mem_size;
	uint32_t nslots;
	struct mtld_config cfg;
	struct uvk_dev *dev;
	struct uvk_info info;
	struct uxl *xlat;
	struct hslot *slot[MAX_SLOTS];
	int ep;
	/* h13 (wire 0.8): the RESP_FORMATS record, built once at device init, pushed on every slot after its HELLO */
	uint64_t fmtrec[(sizeof(struct umtl_resp_formats) + UMTL_MAX_FMTS * sizeof(struct umtl_fmt_caps) + 7) / 8];
	uint32_t fmtrec_len;
	/* h14 (wire 0.9): the RESP_TEXLIMITS record, built once, pushed right after the format record (up to 64 formats:
	   the decoder has 52; more and none is sent, the guest then has no limits) */
	uint64_t tlrec[(sizeof(struct umtl_resp_texlimits) + 64 * sizeof(struct umtl_texlimits_fmt) + 7) / 8];
	uint32_t tlrec_len;
} G = { .ctl = MTLD_CTL_FD, .mem_fd = -1, .irq_efd = -1 };

/* G.slot[i]: the control thread publishes a slot it opened (fully built, release) while the main loop reads the table
   (acquire); only the main thread clears an entry (a close, which the control thread forwards and waits for) */
static inline struct hslot *slot_at(uint32_t i) { return __atomic_load_n(&G.slot[i], __ATOMIC_ACQUIRE); }

static void devmem_suffix(char *out, size_t cap)   /* h22: the device-memory budget, for the mem line */
{
	*out = 0;
	if (!G.dev)
		return;
	uint64_t du, dp, db;
	uint32_t dr;
	uvk_devmem_stats(G.dev, &du, &dp, &db, &dr);
	uint64_t tm, tr, tz, rn, rw, rns, cn, cw, cns;
	uvk_texpool_stats(G.dev, &tm, &tr, &tz);
	uvk_release_stats(G.dev, &rn, &rw, &rns);
	uvk_close_stats(G.dev, &cn, &cw, &cns);
	uint32_t jo, jd, jf, js;
	uvk_jw_stats(G.dev, &jo, &jd, &jf, &js);
	snprintf(out, cap, "; device memory %llu of %llu MiB charged (peak %llu), %u refused; textures reused %llu of "
	         "%llu, %llu zeroed; memory releases %llu, %llu waited for GPU work (%.1f ms); slot closes %llu, %llu "
	         "waited for their own GPU work (%.1f ms); first-draw warm-ups %u offered, %u done, %u failed, %u skipped",
	         (unsigned long long)(du >> 20), (unsigned long long)(db >> 20),
	         (unsigned long long)(dp >> 20), dr, (unsigned long long)tr, (unsigned long long)tm,
	         (unsigned long long)tz, (unsigned long long)rn, (unsigned long long)rw, (double)rns / 1e6,
	         (unsigned long long)cn, (unsigned long long)cw, (double)cns / 1e6, jo, jd, jf, js);
}

static int memfd_win_fd(void)
{
	return G.mem_fd;
}
/* the largest record wire 0.8 allows (UMTL_MAX_FMTS entries) fits the smallest response ring slot_open accepts */
_Static_assert(sizeof(G.fmtrec) + sizeof(G.tlrec) <= 4096u, "RESP_FORMATS and RESP_TEXLIMITS fit a 4 KiB ring");
_Static_assert(UMTL_STATS_08_SIZE == offsetof(struct umtl_resp_stats, s.textures_refused), "0.8 RESP_STATS size");

/* ------------------------------------------------------------------ control socket */
static int send_msg(const void *msg, size_t len)
{
	ssize_t n = send(G.ctl, msg, len, MSG_NOSIGNAL);
	return n == (ssize_t)len ? 0 : -1;
}

/* v4: nfds (an ACK carries no fds) names the request's type, so the launcher matches seq, generation and type */
static pthread_mutex_t g_ack_lk = PTHREAD_MUTEX_INITIALIZER;
static void ack(uint16_t rtype, uint32_t seq, int32_t status, const void *payload, uint32_t plen)
{
	uint8_t buf[sizeof(struct mtld_hdr) + 256];
	struct mtld_hdr h = { .type = MTLD_ACK, .nfds = rtype, .size = (uint32_t)sizeof(h) + plen, .seq = seq,
	                      .status = status };
	if (plen > 256)
		plen = 0;
	memcpy(buf, &h, sizeof(h));
	if (plen)
		memcpy(buf + sizeof(h), payload, plen);
	pthread_mutex_lock(&g_ack_lk);   /* P-MTL-KA: the control thread and the main thread both send ACKs */
	const int bad = send_msg(buf, sizeof(h) + plen);
	pthread_mutex_unlock(&g_ack_lk);
	if (bad)
		logf_("ack send failed: %s", strerror(errno));
}

/* P-MTLT1 (measurement only): the kernel's arrival time of the last packet read (SO_TIMESTAMPNS, CLOCK_REALTIME ns;
   0: none came with it) and the main loop's epoll returns (CLOCK_MONOTONIC ns) */
static uint64_t g_rx_rt_ns, g_poll_ns, g_poll_prev_ns;
static int g_poll_blocked;        /* the last epoll_wait slept >= 1 ms: what it returned for came during the sleep */

/* one packet, with up to 4 fds; returns bytes or <= 0 */
static ssize_t recv_msg(void *buf, size_t cap, int *fds, int *nfds)
{
	union { char b[CMSG_SPACE(4 * sizeof(int)) + CMSG_SPACE(sizeof(struct timespec))]; struct cmsghdr align; } cb;
	char *cbuf = cb.b;
	struct iovec iov = { buf, cap };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cb.b) };
	ssize_t n = recvmsg(G.ctl, &mh, MSG_CMSG_CLOEXEC);
	*nfds = 0;
	g_rx_rt_ns = 0;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS &&
		    c->cmsg_len >= CMSG_LEN(sizeof(struct timespec))) {
			struct timespec ts;
			memcpy(&ts, CMSG_DATA(c), sizeof(ts));
			g_rx_rt_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
			continue;
		}
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
			continue;
		int k = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		for (int i = 0; i < k; i++) {
			int fd;
			memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
			if (*nfds < 4)
				fds[(*nfds)++] = fd;
			else
				close(fd);
		}
	}
	if (n > 0 && (mh.msg_flags & (MSG_TRUNC | MSG_CTRUNC)))
		return -1;
	return n;
}

/* ------------------------------------------------------------------ irq and responses */
static void raise_slot_irq(struct hslot *s)
{
	__atomic_fetch_or(&G.irq->pending, 1ull << s->idx, __ATOMIC_SEQ_CST);
	uint64_t one = 1;
	if (write(G.irq_efd, &one, 8) < 0) { /* counter saturated: the launcher is awake anyway */ }
	__atomic_add_fetch(&s->dec.st.irqs, 1, __ATOMIC_RELAXED);
}

/* A copy of a slot's counters for STATS answers (main thread). Other threads add to some of them (the completer:
   completions, gpu_busy_ns; raise_slot_irq: irqs), so every field is read with a relaxed atomic load, not a plain
   struct copy. All fields are uint64_t. */
_Static_assert(sizeof(struct umtl_stats) % sizeof(uint64_t) == 0, "struct umtl_stats is uint64_t fields only");
static void stats_snap(struct umtl_stats *dst, const struct umtl_stats *src)
{
	const uint64_t *f = (const uint64_t *)(const void *)src;
	uint64_t *t = (uint64_t *)(void *)dst;
	for (size_t i = 0; i < sizeof(*src) / sizeof(uint64_t); i++)
		t[i] = __atomic_load_n(&f[i], __ATOMIC_RELAXED);
}

static void resp_put(struct hslot *s, const void *rec, uint32_t len)
{
	struct ring *r = &s->resp;
	uint32_t tail = __atomic_load_n(&r->hdr->tail, __ATOMIC_ACQUIRE);
	uint32_t used = s->resp_head - tail;
	if (used > r->size)
		return;                 /* guest corrupted its tail: stop answering */
	uint32_t off = s->resp_head & (r->size - 1);
	uint32_t pad = off + len > r->size ? r->size - off : 0;
	if (used + pad + len > r->size)
		return;                 /* full: the response is dropped (the status page still has the error) */
	if (pad) {
		struct umgpu_rec_hdr ph = { UMGPU_OP_PAD, 0, pad };
		memcpy(r->data + off, &ph, sizeof(ph));
		s->resp_head += pad;
		off = 0;
	}
	memcpy(r->data + off, rec, len);
	s->resp_head += len;
	__atomic_store_n(&r->hdr->head, s->resp_head, __ATOMIC_RELEASE);
}

/* h14: an unasked notice (UMTL_RESP_NOTICE), best effort: only while the ring stays at most half full, so a guest
   that reads responses only when it waits for one never loses an answer to them */
static void resp_put_soft(struct hslot *s, const void *rec, uint32_t len)
{
	uint32_t used = s->resp_head - __atomic_load_n(&s->resp.hdr->tail, __ATOMIC_ACQUIRE);
	if (used <= s->resp.size && used + len <= s->resp.size / 2)
		resp_put(s, rec, len);
	else
		s->notices_dropped++;
}

static void slot_failed(struct hslot *s)
{
	const struct umtl_resp_error *e = &s->dec.err;
	if (__atomic_load_n(&s->st->error, __ATOMIC_ACQUIRE))
		return;
	s->st->error_op = e->op;
	s->st->error_obj = e->handle;
	__atomic_store_n(&s->st->error, e->err, __ATOMIC_SEQ_CST);
	resp_put(s, e, sizeof(*e));
	if (g_verbose)
		logf_("slot %u error %d op 0x%x handle 0x%x detail %u at %llu", s->idx, e->err, e->op, e->handle, e->detail,
		      (unsigned long long)e->cmd_pos);
	raise_slot_irq(s);
}

/* ------------------------------------------------------------------ engine hooks */
static struct hmem *mem_find(struct hslot *s, uint32_t id)
{
	for (uint32_t i = 0; i < s->nmem; i++)
		if (s->mem[i]->id == id)
			return s->mem[i];
	return NULL;
}

static double mib(uint64_t b) { return (double)b / (1024.0 * 1024.0); }

/* the pipeline cache, for mem_report: entries, the unreferenced ones (what the trim may free) and estimates */
static void pso_summary(char *out, size_t cap)
{
	out[0] = 0;
	if (!G.dev)
		return;
	struct uvk_pso_stats ps;
	uvk_pso_stats(G.dev, now_ns(), &ps);
	snprintf(out, cap, "; pipelines %u cached (%u building, ~%.1f MiB est.), %u unreferenced (~%.1f MiB est., oldest "
	         "%.0f s), %llu trimmed so far (~%.1f MiB est.; %llu by the %llu MiB cap; %llu lavapipe wakes); "
	         "render VkPipelines %u alive, %llu made, %llu pipelines "
	         "shared one (%u kept idle ~%.1f MiB est., %llu revived, %llu dropped); %llu builds waited for memory",
	         ps.entries, ps.pending, mib(ps.bytes), ps.unref, mib(ps.unref_bytes), (double)ps.oldest_unref_ns / 1e9,
	         (unsigned long long)ps.trimmed, mib(ps.trimmed_bytes), (unsigned long long)ps.capped,
	         (unsigned long long)(ps.cap_bytes >> 20), (unsigned long long)ps.wakes, ps.vk_live,
	         (unsigned long long)ps.vk_built,
	         (unsigned long long)ps.vk_shared, ps.vk_idle, mib(ps.vk_idle_bytes), (unsigned long long)ps.vk_revived,
	         (unsigned long long)ps.vk_idle_dropped, (unsigned long long)uvk_pso_gated(G.dev));
	size_t n = strlen(out);
	if (n < cap)
		snprintf(out + n, cap - n, "; prewarm %u of %u recipes built (%u there, %u failed) in %.1f s%s, %llu used; "
		         "recipes recorded %u%s", ps.pre_built, ps.pre_loaded, ps.pre_skipped, ps.pre_failed,
		         (double)ps.pre_ns / 1e9, ps.pre_done ? "" : " (running)", (unsigned long long)ps.pre_used, ps.rec_n,
		         ps.rec_saved ? " (saved)" : "");
	n = strlen(out);
	if (n < cap)
		snprintf(out + n, cap - n, "; settled %u times (%llu idle dropped)%s", ps.settles,
		         (unsigned long long)ps.settle_dropped, ps.settled ? ", settled now" : "");
}

static void *resolve(void *ctx, uint32_t mem, uint64_t off, uint64_t len, int write)
{
	struct hslot *s = ctx;
	pthread_mutex_lock(&s->mlk);
	struct hmem *m = mem_find(s, mem);
	void *p = NULL;
	if (m && m->filled == m->size && !(write && (m->flags & MTLD_MEMF_READONLY)) && off <= m->size &&
	    len <= m->size - off)
		p = m->va + off;
	pthread_mutex_unlock(&s->mlk);
	return p;   /* stays valid: only the main thread (this one) removes */
}

static struct uvk_mem *mem_get(void *ctx, uint32_t id)
{
	struct hslot *s = ctx;
	pthread_mutex_lock(&s->mlk);
	struct hmem *m = mem_find(s, id);
	struct uvk_mem *um = m && m->filled == m->size ? m->um : NULL;
	pthread_mutex_unlock(&s->mlk);
	return um;   /* the caller takes its reference on the main thread, as before */
}

static void log_pso(const struct hslot *s, const struct umtl_resp_pso *rp, const char *how)
{
	/* P-MTLT1: when the answer was taken (CLOCK_MONOTONIC ms) */
	logf_("slot %u pipeline 0x%x at %llu ms: %d%s %.3f ms%s: %s", s->idx, rp->handle,
	      (unsigned long long)(now_ns() / 1000000ull), rp->status,
	      rp->cached == 2 ? " (disk cache)" : rp->cached ? " (cached)" : "", (double)rp->translate_ns / 1e6, how,
	      rp->msg);
}

/* a pipeline the engine built on its worker (main thread, from uvk_pso_poll) */
static void pso_done(void *ctx, const struct umtl_resp_pso *rp)
{
	struct hslot *s = ctx;
	if (!s->open || s->dec.error)
		return;
	resp_put(s, rp, sizeof(*rp));
	if (g_verbose)
		log_pso(s, rp, " async");
	/* a pipeline build (LLVM in lavapipe) leaves most of its transient heap free in glibc's arenas: give it back */
	uint64_t t0 = now_ns();
	malloc_trim(0);
	if (g_verbose)
		logf_("malloc_trim after the build: %.2f ms", (double)(now_ns() - t0) / 1e6);
	mem_report("after pipeline", s->idx);
}

static void complete(void *ctx, uint32_t fence_index, uint64_t value)
{
	struct hslot *s = ctx;
	if (!value) {   /* device lost */
		__atomic_store_n(&s->st->error, -5, __ATOMIC_SEQ_CST);
		raise_slot_irq(s);
		return;
	}
	__atomic_store_n(&s->st->timeline[fence_index], value, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&s->st->waiters, __ATOMIC_SEQ_CST))
		raise_slot_irq(s);
}

/* ------------------------------------------------------------------ rings */
/* next record into s->rec; returns its size, 0 if empty, -1 if the ring is malformed */
static int ring_take(struct hslot *s, uint32_t *consumed)
{
	struct ring *r = &s->cmd;
	for (;;) {
		uint32_t head = __atomic_load_n(&r->hdr->head, __ATOMIC_ACQUIRE);
		uint32_t avail = head - r->tail;
		if (avail == 0)
			return 0;
		if (avail > r->size || avail < 8 || (r->tail & 7))
			return -1;
		uint32_t off = r->tail & (r->size - 1);
		struct umgpu_rec_hdr h;
		memcpy(&h, r->data + off, sizeof(h));
		if (h.size < 8 || (h.size & 7) || h.size > avail || h.size > r->size - off)
			return -1;
		if (h.op == UMGPU_OP_PAD) {
			r->tail += h.size;
			*consumed += h.size;
			continue;
		}
		if (h.size > UMTL_MAX_RECORD)
			return -1;
		memcpy(s->rec, r->data + off, h.size);     /* snapshot: the guest may rewrite the ring meanwhile */
		((struct umgpu_rec_hdr *)(void *)s->rec)->size = h.size;
		return (int)h.size;
	}
}

static int process_slot(struct hslot *s)
{
	if (!s->open || s->dec.error)
		return 0;
	int work = 0, n;
	uint32_t pad = 0;
	while ((n = ring_take(s, &pad)) > 0) {
		work = 1;
		const int had_hello = s->dec.hello;
		int rc = umtl_exec(&s->dec, s->rec, (uint32_t)n, s->pos + pad);
		/* h13: HELLO accepted: the format record first, before anything answered for later records (the ring is empty
		   then: HELLO is the slot's first answered record, so resp_put cannot drop it) */
		if (!had_hello && s->dec.hello && G.fmtrec_len) {
			resp_put(s, G.fmtrec, G.fmtrec_len);
			if (G.tlrec_len)    /* h14 (0.9): the texture limits, right after it */
				resp_put(s, G.tlrec, G.tlrec_len);
		}
		s->cmd.tail += (uint32_t)n;
		s->pos += pad + (uint32_t)n;
		pad = 0;
		if (rc == UMTL_EXEC_RESP_STATS) {
			struct umtl_resp_stats rs;
			memset(&rs, 0, sizeof(rs));
			rs.h.op = UMTL_RESP_STATS;
			/* h14: a guest older than 0.9 checks the record's 0.8 size: it gets that, without the new counters */
			rs.h.size = s->dec.minor >= 9 ? (uint32_t)sizeof(rs) : (uint32_t)UMTL_STATS_08_SIZE;
			memcpy(&rs.cookie, s->rec + 8, 4);
			stats_snap(&rs.s, &s->dec.st);
			resp_put(s, &rs, rs.h.size);
		} else if (rc == UMTL_EXEC_RESP_NOTICE) {
			resp_put_soft(s, &s->dec.notice, sizeof(s->dec.notice));
		} else if (rc == UMTL_EXEC_RESP_PSO) {
			resp_put(s, &s->dec.pso_resp, sizeof(s->dec.pso_resp));
			if (g_verbose)
				log_pso(s, &s->dec.pso_resp, "");
		} else if (rc < 0) {
			slot_failed(s);
			break;
		}
	}
	s->pos += pad;
	s->cmd.tail += pad;
	if (n < 0 && !s->dec.error) {
		s->dec.err.h.op = UMTL_RESP_ERROR;
		s->dec.err.h.size = sizeof(s->dec.err);
		s->dec.err.err = -22;
		s->dec.err.detail = UMTL_E_SIZE;
		s->dec.err.cmd_pos = s->pos;
		s->dec.error = -22;
		slot_failed(s);
	}
	__atomic_store_n(&s->cmd.hdr->tail, s->cmd.tail, __ATOMIC_RELEASE);
	__atomic_store_n(&s->st->cmd_done, s->pos, __ATOMIC_RELEASE);
	return work;
}

static int any_pending(void)
{
	for (uint32_t i = 0; i < G.nslots; i++) {
		struct hslot *s = slot_at(i);
		if (s && s->open && !s->dec.error &&
		    __atomic_load_n(&s->cmd.hdr->head, __ATOMIC_SEQ_CST) != s->cmd.tail)
			return 1;
	}
	return 0;
}

static void set_sleeping(int v)
{
	for (uint32_t i = 0; i < G.nslots; i++) {
		struct hslot *s = slot_at(i);
		if (s && s->open)
			__atomic_store_n(&s->cmd.hdr->consumer_sleeping, (uint32_t)v, __ATOMIC_SEQ_CST);
	}
}

/* ------------------------------------------------------------------ requests */
static int seg_ok(const struct mtld_seg *g)
{
	return !(g->off & 4095) && !(g->len & 4095) && g->len && g->off < G.mem_size &&
	       g->len <= G.mem_size - g->off;
}

static int do_slot_open(const struct mtld_slot_open *m, int fd)
{
	if (m->slot >= G.nslots || slot_at(m->slot) || fd < 0)
		return -22;
	struct mtld_seg w = { m->off, m->len };
	uint64_t need_c = (uint64_t)m->cmd_off + RING_HDR + m->cmd_size, need_r = (uint64_t)m->resp_off + RING_HDR + m->resp_size;
	if (!seg_ok(&w) || m->cmd_size < 4096 || (m->cmd_size & (m->cmd_size - 1)) || m->resp_size < 4096 ||
	    (m->resp_size & (m->resp_size - 1)) || need_c > m->len || need_r > m->len ||
	    m->cmd_off < sizeof(struct umgpu_slot_status) || m->resp_off < sizeof(struct umgpu_slot_status) ||
	    (m->cmd_off & 63) || (m->resp_off & 63))
		return -22;
	int tstep = -1;   /* the test hook's step for this open; -1: none (always, outside the test build) */
#if METALD_TEST_OPEN
	static unsigned topen_n;   /* slot 5's opens in turn: 0 calloc, 1 mmap, 2 engine, 3 decoder fail; 4 ok; 5 slow */
	if (m->slot == 5)
		tstep = (int)(topen_n++ % 6);
#endif
	struct hslot *s = tstep == 0 ? NULL : calloc(1, sizeof(*s));
	if (!s)
		return -12;
	pthread_mutex_init(&s->mlk, NULL);   /* default attributes: cannot fail; a slot never freed with it held */
	s->win = tstep == 1 ? MAP_FAILED : mmap(NULL, m->len, PROT_READ | PROT_WRITE, MAP_SHARED, G.mem_fd, (off_t)m->off);
	if (s->win == MAP_FAILED) {
		pthread_mutex_destroy(&s->mlk);
		free(s);
		return -12;
	}
	s->idx = m->slot;
	s->win_len = m->len;
	s->st = (struct umgpu_slot_status *)(void *)s->win;
	s->cmd.hdr = (struct umgpu_ring_hdr *)(void *)(s->win + m->cmd_off);
	s->cmd.data = s->win + m->cmd_off + RING_HDR;
	s->cmd.size = m->cmd_size;
	s->cmd.tail = __atomic_load_n(&s->cmd.hdr->tail, __ATOMIC_ACQUIRE);
	s->resp.hdr = (struct umgpu_ring_hdr *)(void *)(s->win + m->resp_off);
	s->resp.data = s->win + m->resp_off + RING_HDR;
	s->resp.size = m->resp_size;
	s->resp_head = __atomic_load_n(&s->resp.hdr->head, __ATOMIC_ACQUIRE);
	s->pos = s->cmd.tail;
	s->dbfd = fd;
	struct uvk_slot_hooks h = { .mem_get = mem_get, .complete = complete, .pso_done = pso_done, .ctx = s,
	                            .st = &s->dec.st };
	s->eng = uvk_slot_create(G.dev, &h);
	if (tstep == 2) {   /* as if the engine's last create step failed: what it made goes again */
		uvk_slot_discard(s->eng);
		s->eng = NULL;
	}
	struct umtl_limits lim = { .max_objects = 16384, .max_private_bytes = G.cfg.slot_budget };
	struct umtl_mem_ops mo = { resolve, s };
	if (!s->eng || tstep == 3 || umtl_slot_init(&s->dec, &lim, &mo, &uvk_engine_ops, s->eng)) {
		uvk_slot_discard(s->eng);   /* never ran anything: no wait for the device's work (control thread) */
		munmap(s->win, m->len);
		pthread_mutex_destroy(&s->mlk);
		free(s);
		return -12;
	}
	s->open = 1;
	s->pid = m->pid;
	if (tstep == 5)
		usleep(600 * 1000);   /* an open still in progress: the launcher's shutdown or loss meanwhile (ctl8) */
	/* no idle eviction from now on (the main loop's compare-exchange fails); one already running frees only
	   pipelines nothing uses, and this slot has none */
	__atomic_store_n(&g_idle_since, 0, __ATOMIC_RELAXED);
	/* the guest rings only while this is set (umtl.h); the main loop may be asleep in epoll_wait now (the open came
	   on the control thread), so the first batch rings, and the loop clears it when it wakes (set_sleeping). seq_cst:
	   the loop's own sleep hint (set_sleeping 1, then any_pending re-reads the heads) is seq_cst stores then loads,
	   and the guest stores head, fences seq_cst, then reads this (umtl_chan.c) */
	__atomic_store_n(&s->cmd.hdr->consumer_sleeping, 1u, __ATOMIC_SEQ_CST);
	/* published fully built, then its doorbell: the main loop never sees it half made (it reads G.slot with
	   acquire); the guest gets the slot only with the ACK, after this */
	__atomic_store_n(&G.slot[m->slot], s, __ATOMIC_RELEASE);
	struct epoll_event ev = { .events = EPOLLIN, .data.u64 = 100 + m->slot };
	epoll_ctl(G.ep, EPOLL_CTL_ADD, fd, &ev);
	if (g_verbose)
		logf_("slot %u open (pid %u), cmd %u resp %u", m->slot, m->pid, m->cmd_size, m->resp_size);
	__atomic_or_fetch(&g_open_report, 1ull << m->slot, __ATOMIC_RELAXED);   /* its mem line: the main loop writes it */
	return 0;
}

/* Out of the table first (under mlk), then the GPU wait and the unmap without it. Main thread (release, close), or the
   control thread for an object its own import made and never published (um NULL, so no GPU wait). */
static void mem_drop(struct hslot *s, struct hmem *m)
{
	pthread_mutex_lock(&s->mlk);
	for (uint32_t i = 0; i < s->nmem; i++)
		if (s->mem[i] == m) {
			s->mem[i] = s->mem[--s->nmem];
			break;
		}
	pthread_mutex_unlock(&s->mlk);
	if (m->um)
		uvk_mem_release(G.dev, m->um);   /* waits for GPU work that may use it */
	if (m->va)
		munmap(m->va, m->size);
	free(m);
}

static int do_slot_close(uint32_t slot)
{
	struct hslot *s = slot < G.nslots ? slot_at(slot) : NULL;
	if (!s)
		return -2;
	epoll_ctl(G.ep, EPOLL_CTL_DEL, s->dbfd, NULL);
	if (g_verbose && s->dec.st.draws_skipped)
		logf_("slot %u: %llu of %llu draws skipped, last: %s", s->idx, (unsigned long long)s->dec.st.draws_skipped,
		      (unsigned long long)s->dec.st.draws, uvk_slot_skip_why(s->eng) ? uvk_slot_skip_why(s->eng) : "?");
	if (s->dec.st.textures_refused)   /* h14: once per slot (each format's reason was logged when first refused) */
		logf_("slot %u: %llu textures refused, %llu records naming them dropped, %llu notices not sent (ring full)",
		      s->idx, (unsigned long long)s->dec.st.textures_refused, (unsigned long long)s->dec.st.ops_dropped,
		      (unsigned long long)s->notices_dropped);
	umtl_slot_fini(&s->dec);
	uvk_slot_destroy(s->eng);            /* every completion of the slot has been written after this */
	while (s->nmem)
		mem_drop(s, s->mem[0]);
	munmap(s->win, s->win_len);
	close(s->dbfd);
	__atomic_store_n(&G.slot[slot], NULL, __ATOMIC_RELEASE);   /* main thread only */
	pthread_mutex_destroy(&s->mlk);
	free(s);
	struct rusage ru;
	if (!getrusage(RUSAGE_SELF, &ru))   /* the memory budget's evidence (DESIGN.md 5.1): the peak so far */
		logf_("slot %u closed; helper CPU user %.3f s sys %.3f s (all threads, llvmpipe's too)", slot,
		      ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6, ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6);
	/* not ru_maxrss: Linux keeps it across execve, so it starts at the VM process's RSS at the fork (the guest RAM
	   it had touched), not at the helper's own; VmHWM (mem_report) is the helper's peak */
	malloc_trim(0);
	mem_report("slot closed", slot);
	pipe_wake("slot closed");
	int any = 0;
	for (uint32_t i = 0; i < G.nslots; i++)
		any |= slot_at(i) != NULL;
	if (!any)
		__atomic_store_n(&g_idle_since, now_ns(), __ATOMIC_RELAXED);
	return 0;
}

static int do_mem_import(const struct mtld_mem_import *m, uint32_t len)
{
	struct hslot *s = m->slot < G.nslots ? slot_at(m->slot) : NULL;
	if (!s || len < sizeof(*m) || m->nsegs > MTLD_MAX_SEGS || len < sizeof(*m) + m->nsegs * sizeof(struct mtld_seg))
		return -22;
	/* control thread (or the main thread without it). Nothing else changes this slot's table meanwhile: open, close
	   and release are serialized with it, so h stays ours between the locked steps. The main thread sees h only
	   once filled == size, set together with um (lookups treat an object still filling as absent). */
	pthread_mutex_lock(&s->mlk);
	struct hmem *h = mem_find(s, m->id);
	if (h && h->filled == h->size) {
		pthread_mutex_unlock(&s->mlk);
		return -17;
	}
	uint64_t filled = h ? h->filled : 0;
	int full = s->nmem == MAX_MEMS;
	pthread_mutex_unlock(&s->mlk);
	if (!h) {
		if (full || !m->size || (m->size & 4095) || m->size > G.mem_size)
			return -22;
		h = calloc(1, sizeof(*h));
		if (!h)
			return -12;
		h->id = m->id;
		h->flags = m->flags & (MTLD_MEMF_COHERENT | MTLD_MEMF_READONLY);
		h->size = m->size;
		h->va = mmap(NULL, m->size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (h->va == MAP_FAILED) {
			free(h);
			return -12;
		}
		pthread_mutex_lock(&s->mlk);
		s->mem[s->nmem++] = h;
		pthread_mutex_unlock(&s->mlk);
	}
	int prot = PROT_READ | ((h->flags & MTLD_MEMF_READONLY) ? 0 : PROT_WRITE);
	for (uint32_t i = 0; i < m->nsegs; i++) {
		const struct mtld_seg *g = &m->segs[i];
		if (!seg_ok(g) || g->len > h->size - filled ||
		    mmap(h->va + filled, g->len, prot, MAP_SHARED | MAP_FIXED, G.mem_fd, (off_t)g->off) == MAP_FAILED) {
			mem_drop(s, h);
			return -22;
		}
		filled += g->len;
	}
	if (m->flags & MTLD_MEMF_MORE) {
		pthread_mutex_lock(&s->mlk);
		h->filled = filled;   /* as before, also when MORE came with the last bytes (-22; the object stays) */
		pthread_mutex_unlock(&s->mlk);
		return filled < h->size ? 0 : -22;
	}
	if (filled != h->size) {
		mem_drop(s, h);
		return -22;
	}
	struct uvk_mem *um = NULL;
	int rc = uvk_mem_import(G.dev, h->va, h->size, !!(h->flags & MTLD_MEMF_READONLY), &um);
	if (rc) {
		mem_drop(s, h);
		return rc;
	}
	pthread_mutex_lock(&s->mlk);
	h->um = um;
	h->filled = filled;
	pthread_mutex_unlock(&s->mlk);
	return 0;
}

static int do_mem_release(const struct mtld_mem_release *m)
{
	struct hslot *s = m->slot < G.nslots ? slot_at(m->slot) : NULL;
	struct hmem *h = NULL;
	if (s) {
		pthread_mutex_lock(&s->mlk);
		h = mem_find(s, m->id);
		pthread_mutex_unlock(&s->mlk);
	}
	if (!h)
		return -2;
	mem_drop(s, h);
	return 0;
}

static void do_stats(struct mtld_stats_reply *out)
{
	struct mtld_stats_reply r;
	memset(&r, 0, sizeof(r));
	for (uint32_t i = 0; i < G.nslots; i++) {
		struct hslot *s = slot_at(i);
		if (!s)
			continue;
		struct umtl_stats snap;
		stats_snap(&snap, &s->dec.st);
		const struct umtl_stats *t = &snap;
		r.doorbells += t->doorbells; r.wakeups_idle += t->wakeups_idle; r.records += t->records;
		r.record_bytes += t->record_bytes; r.commits += t->commits; r.completions += t->completions;
		r.host_copy_bytes += t->host_copy_bytes; r.gpu_copy_bytes += t->gpu_copy_bytes;
		r.gpu_busy_ns += t->gpu_busy_ns; r.gpu_wait_ns += t->gpu_wait_ns; r.irqs += t->irqs;
		r.draws += t->draws; r.draws_skipped += t->draws_skipped; r.inline_bytes += t->inline_bytes;
		r.xlat_ns += t->xlat_ns; r.xlat_count += t->xlat_count;
		r.mapped_bytes += s->win_len;
		pthread_mutex_lock(&s->mlk);
		for (uint32_t k = 0; k < s->nmem; k++)
			r.mapped_bytes += s->mem[k]->filled;
		pthread_mutex_unlock(&s->mlk);
	}
	mem_report("stats", 0);
#if UMTL_TEST_LIVE
	if (G.dev) {   /* test builds: what is alive after collecting (tests compare it with the start) */
		int64_t ls = 0, lv = 0;
		uint32_t lg = 0;
		if (!uvk_live_counts(G.dev, &ls, &lv, &lg))
			fprintf(stderr, "metald: live (test build): samplers %lld views %lld garbage %u\n", (long long)ls,
			        (long long)lv, lg);
	}
#endif
	r.rss_bytes = g_hwm > 0 ? (uint64_t)g_hwm * 1024 : 0;   /* the helper's own peak RSS (VmHWM), 0 = unknown */
	*out = r;
}

/* h24: llvmpipe's disk cache (edit19.py). The base's manifest: lines "sha256 <64 hex> <file>" for llvmpipe.foz
   and llvmpipe_idx.foz (the other lines are the operator's record: boot, host, mesa). 0 or why not. */
static const char *mesa_file_ok(int dfd, const char *name, const char *want, long long *bytes)
{
	int fd = openat(dfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	struct stat st;
	if (fd < 0)
		return "missing";
	const char *why = NULL;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode))
		why = "not a regular file";
	else if ((st.st_mode & 0222) || (st.st_uid != getuid() && st.st_uid != 0))
		why = "writable or foreign";
	else if (!st.st_size || st.st_size > (256ll << 20))
		why = "empty or over 256 MiB";
	if (!why && want) {
		void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
		if (p == MAP_FAILED) {
			why = "unreadable";
		} else {
			uint8_t h[32];
			char hex[65];
			uxl_sha256(p, (size_t)st.st_size, h);
			munmap(p, (size_t)st.st_size);
			for (int i = 0; i < 32; i++)
				snprintf(hex + 2 * i, 3, "%02x", h[i]);
			if (strcmp(hex, want))
				why = "sha256 mismatch";
		}
	}
	if (bytes)
		*bytes = why ? 0 : (long long)st.st_size;
	close(fd);
	return why;
}

/* tier 2 in <cache_dir>/llvmpipe; the base from <seed>/mesa when it checks out. Returns the mesa dir fd Mesa opens
   the base through (close it once the device exists), or -1. *manifest_uuid: the manifest's "mesa" word. */
static int g_seed_cpus;   /* the base manifest's "cpus N" (0: none) */

/* CPUs in this process's affinity mask (what llvmpipe's cache id hashes); -1: unknown */
static int cpus_allowed(void)
{
	FILE *f = fopen("/proc/self/status", "r");
	char l[1024];
	int n = -1;
	while (f && fgets(l, sizeof(l), f))
		if (!strncmp(l, "Cpus_allowed:", 13)) {
			n = 0;
			for (const char *p = l + 13; *p; p++) {
				int v = *p >= '0' && *p <= '9' ? *p - '0' : *p >= 'a' && *p <= 'f' ? *p - 'a' + 10 : -1;
				for (; v > 0; v >>= 1)
					n += v & 1;
			}
		}
	if (f)
		fclose(f);
	return n;
}

static int llvmpipe_cache_setup(int seed_fd, char *manifest_uuid, size_t ucap)
{
	char mdir[300];
	manifest_uuid[0] = 0;
	if (!G.cfg.cache_dir[0] || snprintf(mdir, sizeof(mdir), "%s/llvmpipe", G.cfg.cache_dir) >= (int)sizeof(mdir) ||
	    (mkdir(mdir, 0700) && errno != EEXIST)) {
		logf_("llvmpipe disk cache off: no VM cache dir");
		return -1;
	}
	unsetenv("MESA_SHADER_CACHE_DISABLE");
	setenv("MESA_SHADER_CACHE_DIR", mdir, 1);
	setenv("MESA_DISK_CACHE_SINGLE_FILE", "1", 1);
	unsetenv("MESA_DISK_CACHE_READ_ONLY_FOZ_DBS");
	const char *why = NULL;
	int mfd = seed_fd >= 0 ? openat(seed_fd, "mesa", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
	struct stat st;
	long long b1 = 0, b2 = 0;
	if (seed_fd < 0)
		why = "no seed dir";
	else if (mfd < 0)
		why = "no mesa/ in the seed dir";
	else if (fstat(mfd, &st) || (st.st_mode & 0222) || (st.st_uid != getuid() && st.st_uid != 0))
		why = "mesa/ writable or foreign";
	char want1[65] = "", want2[65] = "";
	if (!why) {
		char man[4096];
		int fd = openat(mfd, "manifest", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
		ssize_t n = fd >= 0 ? read(fd, man, sizeof(man) - 1) : -1;
		if (fd >= 0 && (fstat(fd, &st) || (st.st_mode & 0222) || (st.st_uid != getuid() && st.st_uid != 0)))
			n = -1;
		if (fd >= 0)
			close(fd);
		if (n <= 0) {
			why = "no readable manifest";
		} else {
			man[n] = 0;
			for (char *l = strtok(man, "\n"); l; l = strtok(NULL, "\n")) {
				char a[16], h[80], f[80];
				if (sscanf(l, "%15s %79s %79s", a, h, f) == 3 && !strcmp(a, "sha256") && strlen(h) == 64) {
					if (!strcmp(f, "llvmpipe.foz"))
						memcpy(want1, h, 65);
					else if (!strcmp(f, "llvmpipe_idx.foz"))
						memcpy(want2, h, 65);
				} else if (sscanf(l, "%15s %79s", a, h) == 2 && !strcmp(a, "mesa")) {
					snprintf(manifest_uuid, ucap, "%s", h);
				} else if (sscanf(l, "%15s %79s", a, h) == 2 && !strcmp(a, "cpus")) {
					g_seed_cpus = atoi(h);
				}
			}
			if (!want1[0] || !want2[0])
				why = "manifest names no sha256 for llvmpipe{,_idx}.foz";
		}
	}
	const char *w1 = why ? NULL : mesa_file_ok(mfd, "llvmpipe.foz", want1, &b1);
	const char *w2 = why || w1 ? NULL : mesa_file_ok(mfd, "llvmpipe_idx.foz", want2, &b2);
	if (!why && (w1 || w2))
		why = w1 ? w1 : w2;
	if (why) {
		if (mfd >= 0)
			close(mfd);
		if (seed_fd >= 0)
			logf_("llvmpipe disk cache in %s (single file), without the base: %s%s", mdir, why,
			      w1 ? " (llvmpipe.foz)" : w2 ? " (llvmpipe_idx.foz)" : "");
		else if (g_verbose)
			logf_("llvmpipe disk cache in %s (single file), no base", mdir);
		return -1;
	}
	char ro[400];
	snprintf(ro, sizeof(ro), "../../../../../../../../../../../../../../../../../../../../../../../../../../../../../../../../../../../../../../../../proc/self/fd/%d/llvmpipe", mfd);
	setenv("MESA_DISK_CACHE_READ_ONLY_FOZ_DBS", ro, 1);
	logf_("llvmpipe disk cache in %s (single file), base verified (%lld + %lld KiB, sha256 as in its manifest)",
	      mdir, b1 / 1024, b2 / 1024);
	int nc = cpus_allowed();
	if (g_seed_cpus <= 0)
		logf_("llvmpipe base: its manifest names no cpus (a base made under another cpuset size would only miss, "
		      "silently); this metald has %d", nc);
	else if (nc != g_seed_cpus)
		logf_("seed tier-2 id mismatch: cpus=%d (the base was made with %d; llvmpipe's cache id hashes the CPU count): "
		      "its entries only miss", nc, g_seed_cpus);
	return mfd;
}

static void closefds(int *fds, int n)
{
	for (int i = 0; i < n; i++)
		close(fds[i]);
}

static const char *ctl_name(uint32_t type)
{
	static const char *const nm[] = { [MTLD_SLOT_OPEN] = "SLOT_OPEN", [MTLD_SLOT_CLOSE] = "SLOT_CLOSE",
	                                  [MTLD_MEM_IMPORT] = "MEM_IMPORT", [MTLD_MEM_RELEASE] = "MEM_RELEASE",
	                                  [MTLD_STATS] = "STATS", [MTLD_SHUTDOWN] = "SHUTDOWN" };
	return type < sizeof(nm) / sizeof(nm[0]) && nm[type] ? nm[type] : "?";
}

static long ctl_slot(const struct mtld_hdr *h, const uint8_t *buf, size_t n)
{
	if ((h->type == MTLD_SLOT_OPEN || h->type == MTLD_SLOT_CLOSE || h->type == MTLD_MEM_IMPORT ||
	     h->type == MTLD_MEM_RELEASE) && n >= sizeof(*h) + 4) {
		uint32_t v;
		memcpy(&v, buf + sizeof(*h), 4);
		return v;
	}
	return -1;
}

static uint64_t since_rt(uint64_t rt0)   /* ns from a CLOCK_REALTIME stamp to now; 0 without one */
{
	if (!rt0)
		return 0;
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	uint64_t rt = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
	return rt > rt0 ? rt - rt0 : 0;
}

/* P-MTLT1 (measurement only): one line when a control message is read >= 1000 ms late. Late is measured from the
   kernel's arrival stamp when the socket gives one. Else (main thread only) an upper bound: when the epoll_wait that
   reported it slept, it came during that sleep (from that return); otherwise after the previous epoll return. */
static void ctl_late(const struct mtld_hdr *h, const uint8_t *buf, size_t n, uint64_t rx, int on_ctl_thread)
{
	uint64_t t = now_ns();
	uint64_t since_poll = 0;
	if (!on_ctl_thread) {
		uint64_t from = g_poll_blocked ? g_poll_ns : g_poll_prev_ns;
		since_poll = from && t > from ? t - from : 0;
	}
	uint64_t since_rx = since_rt(rx);
	uint64_t late = rx ? since_rx : since_poll;
	if (late < 1000000000ull)
		return;
	char rxs[64] = "no arrival stamp", pg[80] = "read on the control thread";
	if (rx)
		snprintf(rxs, sizeof(rxs), "%llu ms after it arrived", (unsigned long long)(since_rx / 1000000ull));
	if (!on_ctl_thread)
		snprintf(pg, sizeof(pg), "%llu ms by the main loop's poll gap (estimate)",
		         (unsigned long long)(since_poll / 1000000ull));
	logf_("control message read late at %llu ms (CLOCK_MONOTONIC): %s (type %u, seq %u), slot %ld: %s; %s",
	      (unsigned long long)(t / 1000000ull), ctl_name(h->type), h->type, h->seq, ctl_slot(h, buf, n), rxs, pg);
}

/* P-MTLT1 (measurement only): one line when a control message is answered >= 1000 ms after it arrived; main_ns: how
   long the main thread worked on it (forwarded), -1 = answered on the control thread, -2 = no control thread */
static void ctl_answered(const struct mtld_hdr *h, const uint8_t *buf, size_t n, uint64_t rx, int64_t main_ns)
{
	uint64_t since_rx = since_rt(rx);
	if (since_rx < 1000000000ull)
		return;
	char how[96] = "on the control thread";
	if (main_ns >= 0)
		snprintf(how, sizeof(how), "forwarded to the main thread, which took %llu ms for it",
		         (unsigned long long)((uint64_t)main_ns / 1000000ull));
	else if (main_ns == -2)
		snprintf(how, sizeof(how), "on the main thread (no control thread)");
	logf_("control message answered late at %llu ms (CLOCK_MONOTONIC): %s (type %u, seq %u), slot %ld: %llu ms after "
	      "it arrived, %s", (unsigned long long)(now_ns() / 1000000ull), ctl_name(h->type), h->type, h->seq,
	      ctl_slot(h, buf, n), (unsigned long long)(since_rx / 1000000ull), how);
}

/* One control message (header already read into *h). Fills *rc and, for STATS, *sr (*has_sr = 1); the caller sends
   the ACK. Returns 1 when metald must leave its loop after that ACK (SHUTDOWN). Closes the fds it does not keep. */
static int ctl_exec(const struct mtld_hdr *h, const uint8_t *buf, ssize_t n, int *fds, int nfds, int32_t *rc_out,
                    struct mtld_stats_reply *sr, int *has_sr)
{
	*has_sr = 0;
	if (h->size != (uint32_t)n || h->nfds != (uint32_t)nfds) {
		closefds(fds, nfds);
		*rc_out = -22;
		return 0;
	}
	int rc = -22;
	switch (h->type) {
	case MTLD_SLOT_OPEN:
		if (n == sizeof(struct mtld_slot_open) && nfds == 1) {
			rc = do_slot_open((const void *)buf, fds[0]);
			if (rc)
				close(fds[0]);
			nfds = 0;
		}
		break;
	case MTLD_SLOT_CLOSE:
		if (n == sizeof(struct mtld_slot_close))
			rc = do_slot_close(((const struct mtld_slot_close *)(const void *)buf)->slot);
		break;
	case MTLD_MEM_IMPORT:
		rc = do_mem_import((const void *)buf, (uint32_t)n);
		break;
	case MTLD_MEM_RELEASE:
		if (n == sizeof(struct mtld_mem_release))
			rc = do_mem_release((const void *)buf);
		break;
	case MTLD_STATS:
		closefds(fds, nfds);
		do_stats(sr);
		*has_sr = 1;
		*rc_out = 0;
		return 0;
	case MTLD_SHUTDOWN:
		closefds(fds, nfds);
		for (uint32_t i = 0; i < G.nslots; i++)
			if (slot_at(i))
				do_slot_close(i);
		uvk_pso_cache_save(G.dev);   /* the driver's compiled pipelines, for the next boot (disk cache only) */
		*rc_out = 0;
		return 1;
	default:
		break;
	}
	closefds(fds, nfds);
	*rc_out = rc;
	return 0;
}

/* no control thread: the main loop reads the socket itself (as before the control thread). Returns 1 to exit */
static int handle_ctl(void)
{
	static uint8_t buf[MTLD_MAX_MSG];
	int fds[4], nfds;
	ssize_t n = recv_msg(buf, sizeof(buf), fds, &nfds);
	uint64_t rx = g_rx_rt_ns;
	if (n <= 0)
		return 1;   /* launcher gone */
	struct mtld_hdr h;
	if ((size_t)n < sizeof(h)) {
		closefds(fds, nfds);
		return 1;
	}
	memcpy(&h, buf, sizeof(h));
	ctl_late(&h, buf, (size_t)n, rx, 0);
	int32_t rc;
	struct mtld_stats_reply sr;
	int has_sr, ex = ctl_exec(&h, buf, n, fds, nfds, &rc, &sr, &has_sr);
	ack(h.type, h.seq, rc, has_sr ? &sr : NULL, has_sr ? (uint32_t)sizeof(sr) : 0);
	ctl_answered(&h, buf, (size_t)n, rx, -2);
	return ex;
}

/* ------------------------------------------------------------------ control thread
   Answers MEM_IMPORT and SLOT_OPEN itself while the main thread may wait on lavapipe's queue lock (a long command
   buffer: the import was late, P-MTLT1; a new program's open waited behind another's buffer, fl1 b). Neither takes the
   queue lock: an import maps and imports host memory, an open maps the window, makes a command pool and a host buffer
   (uvk_slot_create) and publishes the slot fully built (slot_at). Every other message goes to the main thread (an
   eventfd in its epoll): close, release and SHUTDOWN wait for GPU work and destroy objects whose calls take the lock,
   and the slot's decoder is the main thread's.
   P-MTL-KA (prom24): the launcher may have several requests in flight. Forwarded messages wait in a bounded queue
   (FWD_MAX, in arrival order) and the control thread goes on reading, so an open or import is never held up by a slow
   close. The main thread runs the queue in order and sends each one's ACK itself (ack() takes g_ack_lk: two writers).
   Order kept: a slot's close and releases run in arrival order; an open of a slot whose close is still queued, and an
   import into such a slot or of an id whose release is queued, are refused (-EBUSY: the kernel does not reuse a slot or
   an id before its answer, so this only guards against a broken peer). Queue full: STATS (and anything not a close,
   release or SHUTDOWN) is refused at once (-EBUSY); a close, release or SHUTDOWN is never dropped: the control thread
   stops reading until there is room (the launcher sends at most MTLD_ASYNC_MAX + MTLD_SYNC_MAX = 20, so it never
   waits). SHUTDOWN is the last message read: the control thread ends after queueing it. */
#define FWD_MAX 20
#define FWD_MSG 64                    /* close, release, stats and shutdown packets are smaller */
struct fwd {
	uint8_t buf[FWD_MSG];
	ssize_t n;
	int fds[4], nfds;
	uint64_t rx;
	uint16_t type;
	uint32_t slot, id;                /* close, release: the order guard */
};
static struct {
	int on, efd;
	pthread_t th;
	pthread_mutex_t lk;
	pthread_cond_t cv;
	int go;                           /* the main loop listens to efd */
	int gone;                         /* the launcher's end closed: the main loop leaves */
	struct fwd q[FWD_MAX];            /* ring: q[head % FWD_MAX] is the oldest (being run while busy) */
	uint32_t head, count;
	uint64_t forwarded, imports, opens, refused, waited;   /* counts, for the exit line */
	uint32_t peak;
} C = { .efd = -1, .lk = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

#ifndef METALD_TEST_CTL_FAIL      /* test builds only: 1 = eventfd fails, 2 = pthread_create fails */
#define METALD_TEST_CTL_FAIL 0
#endif

static void ctl_wake_main(void)
{
	uint64_t one = 1;
	if (write(C.efd, &one, sizeof(one)) != (ssize_t)sizeof(one)) {
		/* only an overflowing counter fails, and the main loop then has a wakeup pending anyway */
	}
}

/* C.lk held: a queued close of slot, or (id != ~0u) a queued release of (slot, id) */
static int fwd_names(uint32_t slot, uint32_t id)
{
	for (uint32_t i = 0; i < C.count; i++) {
		const struct fwd *f = &C.q[(C.head + i) % FWD_MAX];
		if (f->slot != slot)
			continue;
		if (f->type == MTLD_SLOT_CLOSE || (id != ~0u && f->type == MTLD_MEM_RELEASE && f->id == id))
			return 1;
	}
	return 0;
}

/* 1: refused by the order guard (an open or import naming a slot or id still queued for close or release) */
static int ctl_order_refuse(const struct mtld_hdr *h, const uint8_t *buf, ssize_t n)
{
	uint32_t slot = ~0u, id = ~0u;
	if (h->type == MTLD_SLOT_OPEN && n == sizeof(struct mtld_slot_open)) {
		slot = ((const struct mtld_slot_open *)(const void *)buf)->slot;
	} else if (h->type == MTLD_MEM_IMPORT && (size_t)n >= sizeof(struct mtld_mem_import)) {
		const struct mtld_mem_import *m = (const void *)buf;
		slot = m->slot;
		id = m->id;
	} else {
		return 0;
	}
	pthread_mutex_lock(&C.lk);
	const int r = fwd_names(slot, id);
	pthread_mutex_unlock(&C.lk);
#if METALD_TEST_REFUSE
	static int fired;   /* this thread only */
	if (!r && !fired && id != ~0u) {
		struct hslot *s = slot < G.nslots ? slot_at(slot) : NULL;
		int partial = 0;
		if (s) {
			pthread_mutex_lock(&s->mlk);
			const struct hmem *m = mem_find(s, id);
			partial = m && m->filled < m->size;
			pthread_mutex_unlock(&s->mlk);
		}
		if (partial) {
			fired = 1;
			fprintf(stderr, "metald: test hook: import %#x on slot %u: a later packet refused\n", id, slot);
			return 1;
		}
	}
#endif
	return r;
}

/* the control thread: queue one forwarded message. 0 queued; -EBUSY refused (queue full, not a close, release or
   SHUTDOWN; or larger than FWD_MSG): the caller ACKs it and closes its fds */
static int ctl_enqueue(const struct mtld_hdr *h, const uint8_t *buf, ssize_t n, const int *fds, int nfds, uint64_t rx)
{
	const int must = h->type == MTLD_SLOT_CLOSE || h->type == MTLD_MEM_RELEASE || h->type == MTLD_SHUTDOWN;
	if (n > FWD_MSG || nfds > 4)
		return -EBUSY;
	pthread_mutex_lock(&C.lk);
	if (C.count == FWD_MAX && !must) {
		C.refused++;
		pthread_mutex_unlock(&C.lk);
		return -EBUSY;
	}
	if (C.count == FWD_MAX)
		C.waited++;
	while (C.count == FWD_MAX && !C.gone)   /* never dropped: stop reading until the main thread frees one */
		pthread_cond_wait(&C.cv, &C.lk);
	struct fwd *f = &C.q[(C.head + C.count) % FWD_MAX];
	memcpy(f->buf, buf, (size_t)n);
	f->n = n;
	f->nfds = nfds;
	for (int i = 0; i < nfds; i++)
		f->fds[i] = fds[i];
	f->rx = rx;
	f->type = h->type;
	f->slot = ~0u;
	f->id = ~0u;
	if (h->type == MTLD_SLOT_CLOSE && n == sizeof(struct mtld_slot_close)) {
		f->slot = ((const struct mtld_slot_close *)(const void *)buf)->slot;
	} else if (h->type == MTLD_MEM_RELEASE && n == sizeof(struct mtld_mem_release)) {
		const struct mtld_mem_release *r = (const void *)buf;
		f->slot = r->slot;
		f->id = r->id;
	}
	C.count++;
	if (C.count > C.peak)
		C.peak = C.count;
	C.forwarded++;
	pthread_mutex_unlock(&C.lk);
	ctl_wake_main();
	return 0;
}

static void *ctl_thread(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&C.lk);
	while (!C.go)
		pthread_cond_wait(&C.cv, &C.lk);
	pthread_mutex_unlock(&C.lk);
	static uint8_t buf[MTLD_MAX_MSG];
	for (;;) {
		int fds[4], nfds;
		ssize_t n = recv_msg(buf, sizeof(buf), fds, &nfds);
		uint64_t rx = g_rx_rt_ns;     /* recv_msg's state: only this thread reads the socket now */
		struct mtld_hdr h;
		if (n <= 0 || (size_t)n < sizeof(h)) {
			if (n > 0)
				closefds(fds, nfds);
			pthread_mutex_lock(&C.lk);
			C.gone = 1;
			pthread_cond_broadcast(&C.cv);
			pthread_mutex_unlock(&C.lk);
			ctl_wake_main();
			return NULL;
		}
		memcpy(&h, buf, sizeof(h));
		ctl_late(&h, buf, (size_t)n, rx, 1);
		if (h.type == MTLD_MEM_IMPORT || h.type == MTLD_SLOT_OPEN) {
			int32_t rc;
			struct mtld_stats_reply sr;
			int has_sr;
			if (ctl_order_refuse(&h, buf, n)) {
				closefds(fds, nfds);
				rc = -EBUSY;
				has_sr = 0;
			} else {
				ctl_exec(&h, buf, n, fds, nfds, &rc, &sr, &has_sr);
			}
			if (h.type == MTLD_MEM_IMPORT)
				C.imports++;   /* this thread only */
			else
				C.opens++;
			ack(h.type, h.seq, rc, NULL, 0);
			ctl_answered(&h, buf, (size_t)n, rx, -1);
			continue;
		}
		if (ctl_enqueue(&h, buf, n, fds, nfds, rx)) {
			closefds(fds, nfds);
			ack(h.type, h.seq, -EBUSY, NULL, 0);
			ctl_answered(&h, buf, (size_t)n, rx, -1);
			continue;
		}
		if (h.type == MTLD_SHUTDOWN)
			return NULL;   /* the last message: the main thread ACKs it and metald exits */
	}
}

/* main thread: the efd fired. Runs the oldest queued message and sends its ACK; another wakeup follows while more
   are queued (slot work runs in between). Returns 1 to leave the loop (launcher gone, SHUTDOWN) */
static int ctl_serve(void)
{
	uint64_t c;
	if (read(C.efd, &c, sizeof(c)) != (ssize_t)sizeof(c)) {
		/* nonblocking: nothing counted (a spurious wakeup); the queue decides */
	}
	pthread_mutex_lock(&C.lk);
	const int gone = C.gone, have = C.count != 0;
	struct fwd *f = &C.q[C.head % FWD_MAX];   /* stays in the queue while it runs: the order guard sees it */
	pthread_mutex_unlock(&C.lk);
	if (!have)
		return gone;
	struct mtld_hdr h;
	memcpy(&h, f->buf, sizeof(h));
	const uint64_t t0 = now_ns();
	int32_t rc;
	struct mtld_stats_reply sr;
	int has_sr;
	const int ex = ctl_exec(&h, f->buf, f->n, f->fds, f->nfds, &rc, &sr, &has_sr);
	const uint64_t main_ns = now_ns() - t0;
	/* out of the queue before its ACK: a launcher that reuses the slot or id after the ACK must not meet the order
	   guard. The entry may be refilled once popped: its packet is copied first */
	uint8_t pkt[FWD_MSG];
	const size_t pn = (size_t)f->n;
	const uint64_t prx = f->rx;
	memcpy(pkt, f->buf, pn);
	pthread_mutex_lock(&C.lk);
	C.head++;
	C.count--;
	const int more = C.count != 0;
	pthread_cond_broadcast(&C.cv);
	pthread_mutex_unlock(&C.lk);
	ack(h.type, h.seq, rc, has_sr ? &sr : NULL, has_sr ? (uint32_t)sizeof(sr) : 0);
	ctl_answered(&h, pkt, pn, prx, (int64_t)main_ns);
	if (more && !ex)
		ctl_wake_main();
	return ex || (gone && !more);
}

/* before the sandbox lock; the thread waits for the main loop (ctl_go). On failure metald stays single-threaded */
static void ctl_start(void)
{
	const char *why = NULL;
	int err = 0;
	C.efd = METALD_TEST_CTL_FAIL == 1 ? (errno = EMFILE, -1) : eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (C.efd < 0) {
		why = "eventfd";
		err = errno;
	} else {
		pthread_attr_t a;
		pthread_attr_init(&a);
		pthread_attr_setstacksize(&a, 512u << 10);
		err = METALD_TEST_CTL_FAIL == 2 ? EAGAIN : pthread_create(&C.th, &a, ctl_thread, NULL);
		pthread_attr_destroy(&a);
		if (err) {
			why = "pthread_create";
			close(C.efd);
			C.efd = -1;
		}
	}
	if (why) {
		logf_("control thread: not started (%s: %s%s); control messages are read and answered on the main thread, "
		      "as before", why, strerror(err), METALD_TEST_CTL_FAIL ? ", test build" : "");
		return;
	}
	C.on = 1;
	logf_("control thread: on; memory imports and slot opens are answered there, the other control messages go to "
	      "the main thread in order (queue of %d)", FWD_MAX);
}

static void ctl_go(void)
{
	pthread_mutex_lock(&C.lk);
	C.go = 1;
	pthread_cond_broadcast(&C.cv);
	pthread_mutex_unlock(&C.lk);
}

/* ------------------------------------------------------------------ startup */
static uint64_t g_t_main;         /* main() entered (CLOCK_MONOTONIC) */

static double ms_(uint64_t a, uint64_t b) { return b > a ? (double)(b - a) / 1e6 : 0.0; }

static int handshake(void)
{
	struct mtld_hello he;
	memset(&he, 0, sizeof(he));
	he.h.type = MTLD_HELLO;
	he.h.size = sizeof(he);
	he.version = MTLD_VERSION;
	he.pid = (uint32_t)getpid();
	strcpy(he.engine, "vkdirect+metal2vulkan");
	if (send_msg(&he, sizeof(he)))
		return -1;
	uint8_t buf[MTLD_MAX_MSG];
	int fds[4], nfds;
	ssize_t n = recv_msg(buf, sizeof(buf), fds, &nfds);
	uint64_t t_cfg = now_ns();
	struct mtld_hdr h;
	/* h10: with MTLD_CFG_SEED a fourth fd, the read-only translation seed directory */
	struct mtld_config cf;
	if (n == (ssize_t)sizeof(cf))
		memcpy(&cf, buf, sizeof(cf));
	if (n != (ssize_t)sizeof(struct mtld_config) || nfds != ((cf.flags & MTLD_CFG_SEED) ? 4 : 3)) {
		closefds(fds, nfds);
		logf_("bad CONFIG (%zd bytes, %d fds)", n, nfds);
		return -1;
	}
	memcpy(&h, buf, sizeof(h));
	memcpy(&G.cfg, buf, sizeof(G.cfg));
	int seed_fd = nfds == 4 ? fds[3] : -1;
	G.mem_fd = fds[0];
	G.irq_efd = fds[1];
	G.irq = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fds[2], 0);
	close(fds[2]);
	G.mem_size = G.cfg.mem_size;
	G.nslots = G.cfg.nslots > MAX_SLOTS ? MAX_SLOTS : G.cfg.nslots;
	if (h.type != MTLD_CONFIG || G.irq == MAP_FAILED || !G.cfg.slot_budget) {
		ack(MTLD_CONFIG, h.seq, -22, NULL, 0);
		return -1;
	}
	G.cfg.device_match[sizeof(G.cfg.device_match) - 1] = 0;
	G.cfg.xlat_dir[sizeof(G.cfg.xlat_dir) - 1] = 0;
	G.cfg.cache_dir[sizeof(G.cfg.cache_dir) - 1] = 0;
	const char *why = NULL;
	/* the translation broker forks first: metald is still single-threaded (no Vulkan yet) and unlocked. The seed fd
	   goes to the broker only (its fork keeps a copy); metald itself closes it right after */
	uint64_t t_broker = now_ns();
	if (G.cfg.xlat_dir[0]) {
		int xr = uxl_start(G.cfg.xlat_dir, G.cfg.cache_dir, seed_fd, &G.xlat, &why);
		if (xr)
			logf_("shader translator unavailable: %s (%d) in %s; render pipelines will be refused",
			      why ? why : "?", xr, G.cfg.xlat_dir);
		else if (g_verbose || seed_fd >= 0 || (G.cfg.cache_dir[0] && strcmp(uxl_info(G.xlat), "disk cache on")))
			logf_("shader translator broker started (%s; %s)", G.cfg.xlat_dir,
			      uxl_info(G.xlat)[0] ? uxl_info(G.xlat) : "no disk cache");
	}
	char base_uuid[80];
	int mesa_fd = llvmpipe_cache_setup(seed_fd, base_uuid, sizeof(base_uuid));   /* h24 */
	if (seed_fd >= 0)
		close(seed_fd);
	uint64_t t_dev = now_ns();
	int rc = uvk_create(G.cfg.device_match, !!(G.cfg.flags & MTLD_CFG_VALIDATE), &G.dev, &G.info, &why);
	find_lp_fd();   /* h19: before um_sandbox_lock */
	/* h29: the first-draw warm-up's private device: made now, while the llvmpipe base is open (its disk cache then
	   has the base too) and before the sandbox; LP_NUM_THREADS=0 for it: it rasterizes nothing */
	if (!rc && G.cfg.cache_dir[0] && G.xlat && uxl_cache_on(G.xlat) && G.info.cpu) {
		long kib = 0;   /* off unless asked for: the warm-up's address space counts against RLIMIT_DATA (g37, g38) */
		const char *jk = getenv("XNU_UM_METALD_JITWARM_KIB");
		if (jk && *jk) {
			char *end;
			long v = strtol(jk, &end, 10);
			if (!*end && v >= 0 && v <= 65536)
				kib = v;
		}
		if (kib) {
			const char *jwhy = NULL;
			int had = getenv("LP_NUM_THREADS") != NULL;
			if (!had)
				setenv("LP_NUM_THREADS", "0", 1);
			int jr = uvk_jw_start(G.dev, G.cfg.device_match, (uint32_t)kib << 10, 5000, &jwhy);
			if (!had && jr != 1)   /* still being made: the thread may read it yet */
				unsetenv("LP_NUM_THREADS");
			if (jr == 0)
				logf_("first-draw warm-up: on (private device, idle priority) for fragment stages of at least %ld KiB",
				      kib);
			else
				logf_("first-draw warm-up: %s (%s)", jr == 1 ? "on once made" : "off", jwhy ? jwhy : "?");
		} else {
			logf_("first-draw warm-up: off (XNU_UM_METALD_JITWARM_KIB unset or 0)");
		}
	}
	if (mesa_fd >= 0) {   /* Mesa opened the base while the device was made */
		close(mesa_fd);
		unsetenv("MESA_DISK_CACHE_READ_ONLY_FOZ_DBS");
		char u[33];
		for (int i = 0; i < 16; i++)
			snprintf(u + 2 * i, 3, "%02x", G.info.cache_uuid[i]);
		if (!rc && base_uuid[0] && strcmp(base_uuid, u))
			logf_("llvmpipe base was made by another Mesa (%s, this one %s): its entries only miss", base_uuid, u);
	}
	uint64_t t_created = now_ns(), t_warm = t_created;
	if (!rc) {
		uvk_set_xlat(G.dev, G.xlat);
		uvk_devmem_budget(G.dev, G.cfg.mem_budget ? G.cfg.mem_budget : 512ull << 20);   /* h22; 0: an old host */
		G.fmtrec_len = uvk_fmt_record(G.dev, G.fmtrec, (uint32_t)sizeof(G.fmtrec));
		G.tlrec_len = G.fmtrec_len ? uvk_texlimits_record(G.dev, G.tlrec, (uint32_t)sizeof(G.tlrec)) : 0;
		int pc = uvk_pso_cache_load(G.dev);
		if (g_verbose && G.xlat && uxl_cache_on(G.xlat))
			logf_("driver pipeline cache: %d bytes loaded", pc);
		t_warm = now_ns();
		rc = uvk_warmup(G.dev);
	}
	uint64_t t_worker = now_ns();
	/* the pipeline worker: a thread, so before the sandbox (seccomp TSYNC covers it); without it pipelines are built
	   inline and a new one stalls every slot for the translation */
	if (!rc && G.xlat && uvk_pso_async_start(G.dev))
		logf_("pipeline worker did not start: pipelines are built inline");
	if (!rc && G.xlat) {
		struct rlimit rl;
		uint64_t lim = 0;
		if (!getrlimit(RLIMIT_DATA, &rl) && rl.rlim_cur != RLIM_INFINITY && g_pst >= 0) {
			lim = (uint64_t)rl.rlim_cur >> 10;
			uvk_pso_mem_gate(G.dev, vmdata_kib, lim);
		}
		logf_("pipeline workers: %u (a second build waits within 160 MiB of RLIMIT_DATA %llu MiB); shared "
		      "VkPipelines %s", uvk_pso_workers(G.dev), (unsigned long long)(lim >> 10), uvk_pso_share_mode(G.dev));
		/* h16: the last boot's first VkPipelines, at idle priority (a thread: before the sandbox) */
		uvk_pso_mem_probe(G.dev, rss_anon_kib, pss_anon_kib);
		int pw = uvk_pso_prewarm_start(G.dev);
		logf_("pipeline prewarm: %s", pw == 0 ? "started" : pw == 1 ? "no recipes (recording this boot's)" :
		      pw == 2 ? "no idle-priority thread (recording this boot's)" : "off (no disk cache or no sharing)");
	}
	if (rc) {
		logf_("engine init failed: %s (%d)", why ? why : "warm-up", rc);
		ack(MTLD_CONFIG, h.seq, rc, NULL, 0);
		return -1;
	}
	uint64_t age = PSO_MAX_AGE_NS;
	const char *am = getenv("XNU_UM_METALD_PSO_AGE_MS");
	if (am && *am) {
		char *end;
		unsigned long long v = strtoull(am, &end, 10);
		if (!*end && v >= 100 && v <= 86400000ull)
			age = v * 1000000ull;
	}
	uvk_pso_trim_policy(G.dev, age, PSO_MAX_UNREF);
	uint64_t cap_mb = METALD_PSO_CAP_MB_DEFAULT;
	const char *cm = getenv("XNU_UM_METALD_PSO_CAP_MB");
	if (cm && *cm) {
		char *end;
		unsigned long long v = strtoull(cm, &end, 10);
		if (!*end && (v == 0 || (v >= 16 && v <= 65536)))
			cap_mb = v;
	}
	uvk_pso_cap_policy(G.dev, cap_mb << 20);
	const char *wk = getenv("XNU_UM_METALD_PIPE_WAKE");
	int wake = !(wk && !strcmp(wk, "0"));
	uvk_pipe_wake_policy(G.dev, wake);
	logf_("memory: unused pipelines capped at %llu MiB est.%s; lavapipe woken after trims: %s",
	      (unsigned long long)cap_mb, cap_mb ? "" : " (no cap)", wake ? "on" : "off");
	{   /* P-MTLT1 (measurement only): arrival stamps on control packets; run-queue files of the threads alive now */
		int one = 1;
		int ts_ok = setsockopt(G.ctl, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof(one)) == 0;
		ctl_start();                 /* before the sandbox lock, and before the run-queue files: it is sampled too */
#if UMTL_RQ_SAMPLE
		int rq = uvk_rq_open();
		logf_("timing lines (P-MTLT1): control arrival stamps %s; run-queue delay sampled on %d of %d threads "
		      "(schedstat, unreliable on this host; measurement build)", ts_ok ? "on" : "off", rq, uvk_rq_threads());
#else
		logf_("timing lines (P-MTLT1): control arrival stamps %s; run-queue delay not sampled (measurement builds "
		      "only)", ts_ok ? "on" : "off");
#endif
	}
	uint64_t t_lock = now_ns();
	struct um_sandbox_cfg sb = { .drm_fd = -1, .allow_exec = 1, .trap_unknown = getenv("METALD_SANDBOX_TRAP") != NULL };
	const char *what = NULL;
	rc = um_sandbox_lock(&sb, &what);
	if (rc) {
		logf_("sandbox lock failed at %s (%d)", what ? what : "?", rc);
		ack(MTLD_CONFIG, h.seq, rc, NULL, 0);
		return -1;
	}
	uint64_t t_ready = now_ns();
	/* h10: startup cost from main() (the exec and dynamic loading before it are the launcher's total minus this) */
	logf_("ready in %.1f ms from main: CONFIG received at %.1f, broker start %.1f, Vulkan device init %.1f, driver cache "
	      "load %.1f, warm-up pipeline and draw %.1f, worker %.1f, sandbox lock %.1f; unused pipelines freed after "
	      "%.0f s, at most %u unreferenced kept", ms_(g_t_main, t_ready), ms_(g_t_main, t_cfg), ms_(t_broker, t_dev),
	      ms_(t_dev, t_created), ms_(t_created, t_warm), ms_(t_warm, t_worker), ms_(t_worker, t_lock),
	      ms_(t_lock, t_ready), (double)age / 1e9, PSO_MAX_UNREF);
	mem_report("after warm-up", 0);
	struct mtld_ready r;
	memset(&r, 0, sizeof(r));
	memcpy(r.device_name, G.info.name, sizeof(r.device_name));
	r.vendor_id = G.info.vendor_id;
	r.device_id = G.info.device_id;
	r.device_local_bytes = G.info.device_local_bytes;
	const char *sw = NULL;
	if (G.xlat && uvk_shader_status(G.dev, &sw))
		r.caps |= MTLD_CAP_SHADERS;
	else if (G.xlat)
		logf_("render pipelines off: the device lacks %s", sw ? sw : "?");
	ack(MTLD_CONFIG, h.seq, 0, &r, sizeof(r));
	if (g_verbose)
		logf_("ready: %s, %u slots, budget %llu MiB/slot", G.info.name, G.nslots,
		      (unsigned long long)(G.cfg.slot_budget >> 20));
	return 0;
}

/* h26: VkPipelines were destroyed: let lavapipe free them now (uvk_pipe_wake), not at the guest's next command
   buffer; the loop gives the heap back once that ran (pipe_woken) */
static size_t g_wake_mal;
static long g_wake_anon;
static const char *g_wake_why;
static void pipe_wake(const char *why)
{
	struct mallinfo2 m = mallinfo2();
	if (!uvk_pipe_wake(G.dev))
		return;
	g_wake_mal = m.uordblks + m.hblkhd;
	g_wake_anon = rss_anon_kib();
	g_wake_why = why;
}

static void pipe_woken(void)
{
	uint32_t n = 0;
	if (!uvk_pipe_wake_done(G.dev, &n))
		return;
	uint64_t t0 = now_ns();
	malloc_trim(0);
	uint64_t t1 = now_ns();
	struct mallinfo2 m = mallinfo2();
	size_t u = m.uordblks + m.hblkhd;
	long a = rss_anon_kib();
	logf_("lavapipe freed the %u VkPipelines destroyed (%s): malloc in use -%.1f MiB, anon RSS -%.1f MiB since the "
	      "trim (malloc_trim %.2f ms)", n, g_wake_why ? g_wake_why : "?", mib(g_wake_mal > u ? g_wake_mal - u : 0),
	      g_wake_anon >= 0 && a >= 0 && g_wake_anon > a ? (double)(g_wake_anon - a) / 1024.0 : 0.0, ms_(t0, t1));
	mem_report("woken", 0);
}

/* h10: free unreferenced pipelines past their age or beyond the cap (uvk_pso_trim), give the heap back, and say what
   that returned: malloc in use and anonymous RSS before and after */
static void pso_trim(uint64_t t)
{
	struct mallinfo2 m0 = mallinfo2();
	long a0 = rss_anon_kib();
	uint64_t b0 = 0;
	struct uvk_pso_stats ps;
	uvk_pso_stats(G.dev, t, &ps);
	b0 = ps.trimmed_bytes;
	uint32_t n = uvk_pso_trim(G.dev, t);
	if (!n) {
		pipe_wake("idle VkPipelines aged out");   /* the trim may have dropped idle ones only */
		return;
	}
	struct mallinfo2 m1 = mallinfo2();
	uint64_t t0 = now_ns();
	malloc_trim(0);
	uint64_t t1 = now_ns();
	long a1 = rss_anon_kib();
	uvk_pso_stats(G.dev, t1, &ps);
	size_t u0 = m0.uordblks + m0.hblkhd, u1 = m1.uordblks + m1.hblkhd;
	logf_("pipeline trim: %u unused cached pipelines freed (~%.1f MiB est.), malloc in use -%.1f MiB, anon RSS "
	      "-%.1f MiB (malloc_trim %.2f ms); %u cached, %u unreferenced left", n, mib(ps.trimmed_bytes - b0),
	      mib(u0 > u1 ? u0 - u1 : 0), a0 >= 0 && a1 >= 0 && a0 > a1 ? (double)(a0 - a1) / 1024.0 : 0.0,
	      ms_(t0, t1), ps.entries, ps.unref);
	if (g_verbose)
		mem_report("trim", 0);
	pipe_wake("trim");
}

/* h17: SETTLE_NS with no new pipeline (umtl_vk_pso.c): the idle VkPipelines go, the heap is trimmed, and what that
   returned is logged (the measured cost of the idle tier) */
static void pso_settle(uint64_t t)
{
	long a0 = rss_anon_kib(), s0 = pss_anon_kib();
	uint64_t est = 0;
	uint32_t kept = 0;
	int n = uvk_pso_settle(G.dev, t, &est, &kept);
	if (n < 0)
		return;                      /* a pipeline was made meanwhile */
	uint64_t t0 = now_ns();
	if (n)
		malloc_trim(0);
	uint64_t t1 = now_ns();
	long a1 = rss_anon_kib(), s1 = pss_anon_kib();
	double da = a0 >= 0 && a1 >= 0 && a0 > a1 ? (double)(a0 - a1) / 1024.0 : 0.0;
	double ds = s0 >= 0 && s1 >= 0 && s0 > s1 ? (double)(s0 - s1) / 1024.0 : 0.0;
	logf_("pipelines settled (%.0f s after start, none new for %u s): %d idle VkPipelines dropped (~%.1f MiB est.), "
	      "%u prewarmed kept; anon RSS -%.1f MiB, Pss_Anon -%.1f MiB (malloc_trim %.2f ms)",
	      (double)(t - g_t_main) / 1e9, UVK_PSO_SETTLE_S, n, mib(est), kept, da, ds, ms_(t0, t1));
	mem_report("settled", 0);
	if (n)
		pipe_wake("settle");
}

static void loop(void)
{
	G.ep = epoll_create1(EPOLL_CLOEXEC);
	struct epoll_event ev = { .events = EPOLLIN, .data.u64 = 1 };
	if (C.on) {                       /* the control thread reads the socket; forwarded messages come on efd */
		ev.data.u64 = 4;
		epoll_ctl(G.ep, EPOLL_CTL_ADD, C.efd, &ev);
		ctl_go();
	} else {
		epoll_ctl(G.ep, EPOLL_CTL_ADD, G.ctl, &ev);
	}
	ev.data.u64 = 2;
	epoll_ctl(G.ep, EPOLL_CTL_ADD, uvk_collect_fd(G.dev), &ev);
	if (uvk_pso_fd(G.dev) >= 0) {
		ev.data.u64 = 3;
		epoll_ctl(G.ep, EPOLL_CTL_ADD, uvk_pso_fd(G.dev), &ev);
	}
	uint64_t last_work = now_ns();
	for (;;) {
		int work = 0;
		for (uint32_t i = 0; i < G.nslots; i++)
			if (slot_at(i))
				work |= process_slot(slot_at(i));
		uint64_t t = now_ns();
		if (work)
			last_work = t;
		int tmo = 0, slept = 0;
		if (!work && t - last_work >= SPIN_NS) {
			set_sleeping(1);
			slept = 1;
			tmo = any_pending() ? 0 : -1;   /* recheck after publishing the hint (pairs with the guest's head store) */
			const uint64_t idle = __atomic_load_n(&g_idle_since, __ATOMIC_RELAXED);
			if (tmo < 0 && idle) {
				uint64_t due = idle + IDLE_EVICT_NS;
				tmo = due > t ? (int)((due - t) / 1000000ull) + 1 : 0;
			}
			uint64_t pd = uvk_pso_trim_due(G.dev), sd = uvk_pso_settle_due(G.dev);
			if (sd && (!pd || sd < pd))
				pd = sd;
			if (tmo != 0 && pd) {
				int pt = pd > t ? (int)((pd - t) / 1000000ull) + 1 : 0;
				tmo = tmo < 0 || pt < tmo ? pt : tmo;
			}
			if (uvk_pipe_wake_pending(G.dev) && (tmo < 0 || tmo > 5))
				tmo = 5;               /* h26: give the heap back soon after lavapipe freed the VkPipelines */
		}
		uint64_t idle = __atomic_load_n(&g_idle_since, __ATOMIC_RELAXED);
		/* the control thread clears it when it opens a slot: then no eviction (the compare-exchange fails) */
		if (idle && t - idle >= IDLE_EVICT_NS &&
		    __atomic_compare_exchange_n(&g_idle_since, &idle, 0, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
			uint32_t ev = uvk_pso_evict_unused(G.dev);
			uvk_collect(G.dev);
			malloc_trim(0);
			logf_("idle %llu s with no slot open: %u cached pipelines freed", IDLE_EVICT_NS / 1000000000ull, ev);
			mem_report("idle", 0);
			pipe_wake("idle eviction");
		}
		uint64_t pdue = uvk_pso_trim_due(G.dev);
		if (pdue && t >= pdue)
			pso_trim(t);
		for (uint64_t orep = __atomic_exchange_n(&g_open_report, 0, __ATOMIC_RELAXED); orep; orep &= orep - 1)
			mem_report("slot open", (unsigned)__builtin_ctzll(orep));
		if (uvk_pipe_wake_pending(G.dev))
			pipe_woken();
		uint64_t sdue = uvk_pso_settle_due(G.dev);
		if (sdue && t >= sdue)
			pso_settle(t);
		static char pre_detail[1536];
		static char slow[1024];   /* h18: command buffers that ran >= 200 ms on the queue */
		void *sctx = NULL;
		while (uvk_slow_take(G.dev, &sctx, slow, sizeof(slow))) {
			int idx = -1;
			for (uint32_t i = 0; i < G.nslots; i++)
				if (slot_at(i) && (void *)slot_at(i) == sctx)
					idx = (int)i;
			logf_("slow command buffer, slot %d: %s", idx, slow);
		}
		{   /* h25: per-slot activity, every >= 10 s with work */
			static uint64_t act_last, cpu_main_last, cpu_all_last;
			if (!act_last) {
				act_last = t;
				struct timespec ts;
				clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
				cpu_main_last = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
				clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
				cpu_all_last = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
			}
			if (t - act_last >= 10ull * 1000000000ull) {
				static char al[2048];
				double win = (t - act_last) / 1e9;
				int any = 0;
				for (uint32_t i = 0; i < G.nslots; i++)
					if (slot_at(i) && slot_at(i)->eng && uvk_activity_take(slot_at(i)->eng, al, sizeof(al))) {
						logf_("activity %.1f s, slot %u (pid %u): %s", win, i, slot_at(i)->pid, al);
						any = 1;
					}
				struct timespec ts;
				clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
				uint64_t cm = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
				clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
				uint64_t ca = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
				if (any)
					logf_("activity %.1f s: metald CPU %.0f ms/s main thread, %.0f ms/s all threads", win,
					      (cm - cpu_main_last) / 1e6 / win, (ca - cpu_all_last) / 1e6 / win);
				act_last = t;
				cpu_main_last = cm;
				cpu_all_last = ca;
			}
		}
		static char lwl[1024];   /* h18: lavapipe queue-lock waits */
		while (uvk_lw_event(G.dev, lwl, sizeof(lwl)))
			logf_("queue lock wait: %s", lwl);
		int jwn = 0;
		while (uvk_jw_event(G.dev, lwl, sizeof(lwl))) {   /* h29 */
			logf_("%s", lwl);
			jwn++;
		}
		if (jwn) {   /* a warm-up's transient heap (LLVM) back to the system, as after a pipeline build */
			malloc_trim(0);
			mem_report("after first-draw warm-up", 0);
		}
		static uint64_t lw_last;
		if (t - lw_last >= 20ull * 1000000000ull && uvk_lw_summary(G.dev, lwl, sizeof(lwl))) {
			lw_last = t;
			logf_("queue-lock calls so far: %s", lwl);
		}
		if (uvk_pso_prewarm_detail(G.dev, pre_detail, sizeof(pre_detail)))
			logf_("pipeline prewarm per recipe (recorded/here ms; MiB: malloc estimate, anon RSS and Pss_Anon added, "
			      "upper bounds): %s", pre_detail);
		{                                 /* h19: memfd growth while idle too, every 5 s */
			static uint64_t mf_last;
			if (t - mf_last >= 5000000000ull) {
				mf_last = t;
				long ws, wa, ls, la;
				memfd_use(G.mem_fd, &ws, &wa);
				memfd_use(g_lpfd, &ls, &la);
				if (wa >= g_win_logged + 32 || la >= g_lp_logged + 32)
					mem_report("memfd growth", 0);
			}
			if (tmo < 0 || tmo > 5000)
				tmo = 5000;
		}
		struct epoll_event evs[16];
		uint64_t t_enter = now_ns();
		int n = epoll_wait(G.ep, evs, 16, tmo);
		g_poll_prev_ns = g_poll_ns;     /* P-MTLT1 */
		g_poll_ns = now_ns();
		g_poll_blocked = g_poll_ns - t_enter >= 1000000ull;
		if (slept) {
			set_sleeping(0);
			last_work = now_ns();           /* spin again after a wakeup */
		}
		for (int k = 0; k < n; k++) {
			uint64_t id = evs[k].data.u64;
			if (id == 1) {
				if (handle_ctl())
					return;
			} else if (id == 4) {
				if (ctl_serve())
					return;
			} else if (id == 2) {
				uvk_collect(G.dev);
			} else if (id == 3) {
				uvk_pso_poll(G.dev);
			} else if (id >= 100 && id - 100 < G.nslots && slot_at(id - 100)) {
				struct hslot *s = slot_at(id - 100);
				uint64_t c;
				if (read(s->dbfd, &c, 8) == 8) {
					if (__atomic_load_n(&s->cmd.hdr->head, __ATOMIC_ACQUIRE) != s->cmd.tail)
						s->dec.st.doorbells++;
					else
						s->dec.st.wakeups_idle++;
				}
			}
		}
	}
}

#if defined(__SANITIZE_ADDRESS__)
/* sanitizer builds only: LeakSanitizer cannot run in the sandbox (non-dumpable, no ptrace) and the runtime scrubs the
   environment, so the option is compiled in */
const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_leaks=0"; }
#endif

/* fatal signals: one line and a backtrace on stderr (the VM console), then the default action as before */
static char g_altstk[64 << 10];

static void fatal_sig(int sig, siginfo_t *si, void *uc)
{
	(void)uc;
	char b[200];
	int n = snprintf(b, sizeof(b), "metald: fatal signal %d (code %d) at address %p; VmData at the last report %ld "
	                 "MiB (largest %ld MiB); backtrace:\n", sig, si ? si->si_code : 0, si ? si->si_addr : NULL,
	                 g_data_now >> 10, g_data_peak >> 10);
	if (n > 0 && write(2, b, (size_t)n) < 0)
		n = 0;   /* nothing more to say: still raise below */
	void *f[48];
	int k = backtrace(f, 48);
	backtrace_symbols_fd(f, k, 2);
	raise(sig);   /* the default action now (SA_RESETHAND): the exit status names the signal, as without the handler */
}

static void fatal_sig_init(void)
{
	void *f[2];
	backtrace(f, 2);   /* loads libgcc_s now, not in a handler after the sandbox lock */
	stack_t ss = { .ss_sp = g_altstk, .ss_size = sizeof(g_altstk) };
	sigaltstack(&ss, NULL);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = fatal_sig;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
	sigemptyset(&sa.sa_mask);
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		sigaction(sigs[i], &sa, NULL);
}

#define METALD_ARENA_DEFAULT 0   /* M_ARENA_MAX without XNU_UM_METALD_MALLOC_ARENA_MAX (0: glibc's own) */
static int g_arena_max = -1;   /* what was set (-1: glibc's own), logged after the handshake */

static void arena_init(void)
{
	int v = METALD_ARENA_DEFAULT;
	const char *e = getenv("XNU_UM_METALD_MALLOC_ARENA_MAX");
	if (e && *e) {
		char *end;
		long l = strtol(e, &end, 10);
		if (!*end && l >= 0 && l <= 64)
			v = (int)l;
	}
	if (v > 0 && mallopt(M_ARENA_MAX, v) == 1)
		g_arena_max = v;
}

int main(int argc, char **argv)
{
	arena_init();   /* before any thread: arenas are made on first use per thread */
	fatal_sig_init();
	g_verbose = getenv("METALD_VERBOSE") != NULL;
	/* what run-macos pairs a layer's bundle and seeds on, instead of this binary's sha. Change a value only with a
	   real compatibility change; the leading 1 is this line's format */
	if (argc > 1 && !strcmp(argv[1], "--compat")) {
		printf("xnu-um-metald-compat 1 mtld=%u umtl=%u.%u guest_umtl_min=0.8 guest_umtl_max=%u.%u seedpack=%u "
		       "xlcache=%u vkrec=%u mesabase=1\n", MTLD_VERSION, UMTL_VERSION_MAJOR, UMTL_VERSION_MINOR, UMTL_VERSION_MAJOR,
		       UMTL_VERSION_MINOR, UXL_PACK_VERSION, UXL_CACHE_FORMAT, UVK_REC_FORMAT);
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "--probe")) {
		const char *why = NULL;
		struct uvk_info info;
		int rc = uvk_create(argc > 2 ? argv[2] : NULL, 0, &G.dev, &info, &why);
		if (rc) {
			printf("metald probe: no device: %s\n", why);
			return 1;
		}
		rc = uvk_warmup(G.dev);
		printf("metald probe: %s vendor %#x device %#x, device-local %llu MiB, warm-up %s\n", info.name,
		       info.vendor_id, info.device_id, (unsigned long long)(info.device_local_bytes >> 20),
		       rc ? "FAILED" : "ok");
		printf("metald probe: pipeline cache uuid ");
		for (int i = 0; i < 16; i++)
			printf("%02x", info.cache_uuid[i]);
		printf(" driver version %#x\n", info.driver_version);
		uvk_destroy(G.dev);
		return rc ? 1 : 0;
	}
	if (argc > 2 && !strcmp(argv[1], "--jitwarm-test")) {   /* h29: host check, never under the runtime */
		FILE *f = fopen(argv[2], "rb");
		size_t cap = 64u << 20, n = 0;
		uint8_t *blob = malloc(cap);
		if (f && blob)
			n = fread(blob, 1, cap, f);
		if (f)
			fclose(f);
		if (!n) {
			printf("jitwarm-test: cannot read %s\n", argv[2]);
			return 1;
		}
		uint64_t bl;   /* the disk cache's blob container: M2VB0001, length, the blob, its sha256 */
		if (n > 16 && !memcmp(blob, "M2VB0001", 8) && (memcpy(&bl, blob + 8, 8), bl <= n - 16)) {
			memmove(blob, blob + 16, bl);
			n = bl;
		}
		int cold = argc > 3 && !strcmp(argv[3], "cold");
		const char *why = NULL;
		struct uvk_info info;
		if (uvk_create(NULL, 0, &G.dev, &info, &why)) {
			printf("jitwarm-test: no device: %s\n", why);
			return 1;
		}
		uvk_devmem_budget(G.dev, 512ull << 20);
		if (!cold) {
			setenv("LP_NUM_THREADS", "0", 1);
			int jr = uvk_jw_start(G.dev, NULL, 1, 60000, &why);
			unsetenv("LP_NUM_THREADS");
			if (jr) {
				printf("jitwarm-test: no private device (%d): %s\n", jr, why ? why : "?");
				return 1;
			}
		}
		int trc = uvk_jw_selftest(G.dev, blob, n, cold);
		uint64_t du, dp, db;
		uint32_t dr;
		uvk_devmem_stats(G.dev, &du, &dp, &db, &dr);
		printf("jitwarm-test: device memory charged now %llu KiB, peak %llu KiB, %u refused\n",
		       (unsigned long long)(du >> 10), (unsigned long long)(dp >> 10), dr);
		uvk_destroy(G.dev);
		free(blob);
		return trc;
	}
	int rc = um_sandbox_early();
	if (rc) {
		logf_("not started by the xnu-um runtime (um_sandbox_early %d)", rc);
		return 1;
	}
	g_t_main = now_ns();
	g_pst = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
	g_psr = open("/proc/self/smaps_rollup", O_RDONLY | O_CLOEXEC);
	mem_report("start", 0);
	if (g_arena_max > 0)
		logf_("malloc: at most %d arenas (M_ARENA_MAX)", g_arena_max);
	else
		logf_("malloc: glibc's default arenas");
	if (handshake())
		return 1;
	loop();
	if (C.on) {                       /* it has sent its last ACK or seen the launcher go: nothing of it runs on */
		pthread_join(C.th, NULL);
		logf_("control thread: %llu memory imports and %llu slot opens answered there, %llu messages forwarded to the "
		      "main thread (at most %u queued; %llu refused, %llu waits for room)", (unsigned long long)C.imports,
		      (unsigned long long)C.opens, (unsigned long long)C.forwarded, C.peak, (unsigned long long)C.refused,
		      (unsigned long long)C.waited);
	}
	uvk_destroy(G.dev);
	return 0;   /* the broker sees its socket close (and has PDEATHSIG): no kill/wait under the sandbox */
}
