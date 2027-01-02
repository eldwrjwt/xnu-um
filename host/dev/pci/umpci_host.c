/* xnu-um host: the host half of one generic PCI slot. See umpci_host.h and
 * umpci_wire.h. An access first waits for its turn (ticket order, no deadline: it ends when the holder ends or the slot
 * dies); from the turn on, one absolute deadline (the slot's limit, default UMPCI_ACCESS_LIMIT_MS) covers the send
 * and the answer; EINTR never restarts it. Past it, or on any broken message, the slot is dead: all-ones reads,
 * dropped writes, one log line. The vCPU side never reaps: the slot's reader (standalone) or the helper's supervisor
 * thread (UMPCI_USE_HELPER) does; a vCPU at most sends SIGKILL through the pidfd.
 * Two protocols (opts proto): our own (umpci_wire.h, SEQPACKET on fd 3; the default) and
 * vfio-user (umpci_vfu.c, included at the end: SOCK_STREAM on the device's fd 4), which uses the same turns, limits,
 * death and memory rules and builds the same HELLO for the kernel side.
 * Two transports:
 *   standalone (the unit test): socketpair + posix_spawn, fd 3 the socket, closefrom(4), empty signal mask;
 *   UMPCI_USE_HELPER (the xnu-um host): the runtime's sandboxed spawn (core/helper.c): 0 /dev/null, 1-2 stderr,
 *     3 the socket, nothing else; a short fixed environment; PR_SET_PDEATHSIG(SIGKILL) tied to the supervisor
 *     thread with the parent check; RLIMIT_NOFILE 64, no core; own user+net+ipc+mount namespaces (no network,
 *     required), identity-mapped uid (never root unless the host is).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <linux/falloc.h>
#include <linux/magic.h>
#include <time.h>
#include <unistd.h>
#include "umpci_host.h"
#include <um/picture.h>
#include "um_falloc.h"
#ifdef UMPCI_USE_HELPER
#include "um_helper.h"
#include "umpci_wsl.h"
#endif

extern char **environ;

#ifndef F_SEAL_FUTURE_WRITE
#define F_SEAL_FUTURE_WRITE 0x0010
#endif

/* vfio-user (umpci_vfu.c, included at the end) */
struct umpci_msg;
static int vfu_access(struct umpci_slot *s, struct umpci_msg *m, int wait, uint64_t *val);
static int vfu_begin(struct umpci_slot *s);
static int vfu_handshake(struct umpci_slot *s, const struct umpci_open_opts *o);
static int ram_opts_ok(const struct umpci_slot *s, const struct umpci_open_opts *o);
static void vfu_end(struct umpci_slot *s);

static struct timespec deadline_in(long ms)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	t.tv_nsec += ms * 1000000L;
	t.tv_sec += t.tv_nsec / 1000000000L;
	t.tv_nsec %= 1000000000L;
	return t;
}

static uint64_t mono_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* the mutex by the monotonic deadline dl: 0, or ETIMEDOUT. trylock and short sleeps, so the fast build's shared locks
   (which have no timed lock) and the normal build take the same path; the holder keeps it only for one send */
static int lock_by(pthread_mutex_t *m, const struct timespec *dl)
{
	for (;;) {
		if (pthread_mutex_trylock(m) == 0)
			return 0;
		struct timespec t;
		clock_gettime(CLOCK_MONOTONIC, &t);
		if (t.tv_sec > dl->tv_sec || (t.tv_sec == dl->tv_sec && t.tv_nsec >= dl->tv_nsec))
			return ETIMEDOUT;
		const struct timespec nap = { 0, 20000 };   /* 20 us */
		nanosleep(&nap, NULL);
	}
}

static int ms_left(const struct timespec *dl)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	long long ns = (long long)(dl->tv_sec - t.tv_sec) * 1000000000LL + (dl->tv_nsec - t.tv_nsec);
	return ns <= 0 ? 0 : (int)((ns + 999999) / 1000000);
}

/* Marks the slot dead once and wakes waiters. Never blocks for long: standalone, the shutdown makes the reader thread
 * end, and it kills and reaps the device; with the helper, a SIGKILL through the pidfd (no wait), and the supervisor
 * reaps. Callable from a vCPU. */
/* The one way to mark the slot dead: the first caller (dying) writes dead_why, then sets dead, so whoever sees dead
 * reads a whole reason. 1 for the first caller. */
static int mark_dead(struct umpci_slot *s, const char *why)
{
	if (__atomic_exchange_n(&s->dying, 1, __ATOMIC_SEQ_CST))
		return 0;
	snprintf(s->dead_why, sizeof(s->dead_why), "%s", why);
	__atomic_store_n(&s->dead, 1, __ATOMIC_SEQ_CST);
	return 1;
}

static void slot_die(struct umpci_slot *s, const char *why, uint32_t bar, uint64_t off)
{
	if (!mark_dead(s, why))
		return;
	fprintf(stderr, "umpci: slot dead: %s (bar %u off 0x%llx); reads all-ones, writes dropped\n", why, bar,
	    (unsigned long long)off);
#ifdef UMPCI_USE_HELPER
	struct um_helper *h = __atomic_load_n(&s->helper, __ATOMIC_ACQUIRE);
	if (h)
		(void)um_helper_kill(h);
#else
	if (s->sock >= 0)
		shutdown(s->sock, SHUT_RDWR);
#endif
	if (s->vsock >= 0)
		shutdown(s->vsock, SHUT_RDWR);  /* vfio-user: the reader leaves */
	/* never called with s->lock held; its holder lets go by its own deadline */
	pthread_mutex_lock(&s->lock);
	pthread_cond_broadcast(&s->answered);
	pthread_cond_broadcast(&s->turn);       /* waiters for a turn see dead and leave: no ticket is waited on again */
	pthread_mutex_unlock(&s->lock);
	/* one kick with no vector: the guest's bridge reads the slot's info, finds it gone and ends its device, so
	   the guest driver's waits for the device end too (a dead slot is otherwise seen only at an access) */
	void (*fn)(struct umpci_slot *, uint32_t, void *) = __atomic_load_n(&s->on_msi, __ATOMIC_ACQUIRE);
	if (fn)
		fn(s, UMPCI_VECTOR_GONE, s->on_msi_ctx);
}

/* One device message after HELLO. 0 to go on, -1 once the slot is dead. */
static int handle_msg(struct umpci_slot *s, const struct umpci_msg *m)
{
	if (m->type == UMPCI_MSI) {
		uint32_t nv = s->hello.msix_vectors ? s->hello.msix_vectors : 1;
		if (m->vector >= nv) {
			slot_die(s, "MSI vector out of range", 0, m->vector);
			return -1;
		}
		__atomic_fetch_add(&s->msi_messages, 1, __ATOMIC_RELAXED);
		/* bit first, then the kick, and only when the mask was empty: a nonempty mask has its
		   interrupt on the way and the taker's exchange collects this bit too; a bit set after that exchange finds
		   the mask empty and kicks again */
		const uint64_t old = __atomic_fetch_or(&s->pending, 1ull << m->vector, __ATOMIC_SEQ_CST);
		void (*fn)(struct umpci_slot *, uint32_t, void *) = __atomic_load_n(&s->on_msi, __ATOMIC_ACQUIRE);
		if (old == 0 && fn)
			fn(s, m->vector, s->on_msi_ctx);
		return 0;
	}
	if (m->type == UMPCI_READ_ANSWER || m->type == UMPCI_WRITE_ACK) {
		pthread_mutex_lock(&s->lock);
		if (m->seq == s->want_seq) {
			s->answer_val = m->val;
			s->have_answer = 1;
			pthread_cond_signal(&s->answered);
		}
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	slot_die(s, "unexpected message", 0, m->type);
	return -1;
}

/* The whole HELLO checked before anything is used: known flag bits only; each BAR 0 (no flags) or
 * a power of two of at least 4 KiB; exactly one of TRAP and MEMORY; WAIT only on a trapped BAR; a 64-bit BAR leaves
 * the next one empty; every trapped BAR, aligned to its size, fits UMPCI_MEM32_SPAN; a memory BAR is the memfd's
 * BAR, at most UMPCI_MEMORY_MAX, and there is one if memfd_bar names one. 1 = good. */
static int hello_ok(const struct umpci_hello *h)
{
	const uint32_t known = UMPCI_BAR_TRAP | UMPCI_BAR_MEMORY | UMPCI_BAR_PREF | UMPCI_BAR_64 | UMPCI_BAR_WAIT;
	uint64_t cur = 0;
	int nmem = 0;

	if (h->version != UMPCI_WIRE_VERSION || h->msix_vectors > UMPCI_MAX_VECTORS || h->memfd_bar > UMPCI_BARS)
		return 0;
	for (uint32_t b = 0; b < UMPCI_BARS; b++) {
		const uint64_t sz = h->bar_size[b];
		const uint32_t fl = h->bar_flags[b];
		if (sz == 0) {
			if (fl != 0)
				return 0;
			continue;
		}
		if ((fl & ~known) || sz < 4096 || (sz & (sz - 1)) || !(fl & UMPCI_BAR_TRAP) == !(fl & UMPCI_BAR_MEMORY))
			return 0;
		if ((fl & UMPCI_BAR_WAIT) && !(fl & UMPCI_BAR_TRAP))
			return 0;
		if ((fl & UMPCI_BAR_64) && (b + 1 >= UMPCI_BARS || h->bar_size[b + 1] || h->bar_flags[b + 1]))
			return 0;
		if (fl & UMPCI_BAR_TRAP) {
			if (sz > UMPCI_MEM32_SPAN)
				return 0;
			cur = ((cur + sz - 1) & ~(sz - 1)) + sz;
			if (cur > UMPCI_MEM32_SPAN)
				return 0;
		} else {
			if (sz > UMPCI_MEMORY_MAX || b != h->memfd_bar)
				return 0;
			nmem++;
		}
		if (fl & UMPCI_BAR_64)
			b++;
	}
	return h->memfd_bar == UMPCI_BARS || nmem == 1;
}

/* HELLO: checked whole (hello_ok); the memfd (if the device names a memory BAR) must be sealed against shrinking
 * (else a device ftruncate would SIGBUS the host's mapping) and is then mapped shared. The caller keeps and closes
 * memfd. 0 or -errno. */
static int take_hello(struct umpci_slot *s, const struct umpci_msg *m, int memfd)
{
	if (m->type != UMPCI_HELLO)
		return -EPROTO;
	s->hello = m->u.hello;
	if (!hello_ok(&s->hello)) {
		fprintf(stderr, "umpci: HELLO refused (a BAR size, flag or count out of the rules)\n");
		return -EPROTO;
	}
	if (s->gpu && s->hello.vendor == DUMMY_VENDOR && s->hello.device == DUMMY_DEVICE) {
		fprintf(stderr, "umpci: HELLO refused (gpu=1 is for the real GPU device only, not the dummy device)\n");
		return -EPROTO;
	}
	if (s->hello.memfd_bar < UMPCI_BARS) {
		struct stat st;
		uint64_t len = s->hello.bar_size[s->hello.memfd_bar];
		const int seals = memfd >= 0 ? fcntl(memfd, F_GET_SEALS) : -1;
		const int need = F_SEAL_SHRINK | F_SEAL_SEAL, bad = F_SEAL_WRITE | F_SEAL_FUTURE_WRITE;
		struct statfs sf;
		/* seals first (a size read before them could change), then the file system, then the size */
		if (seals < 0 || (seals & need) != need || (seals & bad)) {
			fprintf(stderr, "umpci: HELLO refused (memfd missing, or its seals are not SHRINK+SEAL without WRITE "
			    "and FUTURE_WRITE)\n");
			return -EPROTO;
		}
		if (fstatfs(memfd, &sf) != 0 || sf.f_type != TMPFS_MAGIC) {
			fprintf(stderr, "umpci: HELLO refused (memfd not on tmpfs)\n");
			return -EPROTO;
		}
		if (fstat(memfd, &st) != 0 || (uint64_t)st.st_size < len) {
			fprintf(stderr, "umpci: HELLO refused (memfd smaller than its BAR)\n");
			return -EPROTO;
		}
		const int own = fcntl(memfd, F_DUPFD_CLOEXEC, 3);
		if (own < 0)
			return -errno;
		void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, own, 0);
		if (p == MAP_FAILED) {
			const int e = errno;
			close(own);
			return -e;
		}
		s->memfd = own;
		s->memfd_map = p;
		s->memfd_len = len;
	}
	return 0;
}

#if defined(__x86_64__)
#define UMPCI_GUEST_PAGE 4096ull
#else
#define UMPCI_GUEST_PAGE 16384ull
#endif
/* vfio-user's mappable region (the seal rule, as HELLO's): a memfd sealed F_SEAL_SHRINK and F_SEAL_SEAL (so no
 * seal can be added later), WRITE and FUTURE_WRITE refused, on tmpfs, offset and size guest-page multiples within the
 * file; mapped shared, then the seals read again. The host keeps its own copy of the fd.
 * 0 mapped; -EPROTO refused (the device is refused). */
static int map_memfd(struct umpci_slot *s, int memfd, uint64_t len, uint64_t off)
{
	const int bad = F_SEAL_WRITE | F_SEAL_FUTURE_WRITE, need = F_SEAL_SHRINK | F_SEAL_SEAL;
	int seals = fcntl(memfd, F_GET_SEALS);
	struct statfs sf;
	struct stat st;

	if (seals < 0 || (seals & need) != need || (seals & bad)) {
		fprintf(stderr, "umpci: memory BAR refused (its fd is not a memfd sealed SHRINK+SEAL without WRITE or "
		    "FUTURE_WRITE)\n");
		return -EPROTO;
	}
	if (fstatfs(memfd, &sf) != 0 || sf.f_type != TMPFS_MAGIC) {
		fprintf(stderr, "umpci: memory BAR refused (memfd not on tmpfs)\n");
		return -EPROTO;
	}
	if ((off | len) & (UMPCI_GUEST_PAGE - 1) || fstat(memfd, &st) != 0 || off > (uint64_t)st.st_size ||
	    len > (uint64_t)st.st_size - off) {
		fprintf(stderr, "umpci: memory BAR refused (offset or size not page multiples within the file)\n");
		return -EPROTO;
	}
	const int own = fcntl(memfd, F_DUPFD_CLOEXEC, 3);
	if (own < 0)
		return -EPROTO;
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, own, (off_t)off);
	seals = p == MAP_FAILED ? -1 : fcntl(own, F_GET_SEALS);
	if (p == MAP_FAILED || seals < 0 || (seals & bad)) {
		fprintf(stderr, "umpci: memory BAR refused (%s)\n", p == MAP_FAILED ? "mapping it failed" :
		    "sealed against writing right after our map");
		if (p != MAP_FAILED)
			munmap(p, len);
		close(own);
		return -EPROTO;
	}
	s->memfd = own;
	s->memfd_map = p;
	s->memfd_len = len;
	s->memfd_off = off;
	return 0;
}

static void slot_init(struct umpci_slot *s)
{

	memset(s, 0, sizeof(*s));
	s->sock = -1;
	s->memfd = -1;
	s->vsock = -1;
	s->vwake = -1;
	s->pic_fd = -1;
	s->pic_efd = -1;
	s->pic_hefd = -1;
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->vsend_lock, NULL);
	/* no clock attribute: every timed wait names CLOCK_MONOTONIC itself (pthread_cond_clockwait), which the fast
	   build's shared-futex locks (user/fast/ipsync.h) also honour; their timedwait would take a realtime deadline */
	pthread_cond_init(&s->answered, NULL);
	pthread_cond_init(&s->turn, NULL);
	pthread_cond_init(&s->hello_cv, NULL);
}

uint64_t umpci_mem_kib(const struct umpci_slot *s)
{
	struct stat st;

	if (s->memfd < 0 || fstat(s->memfd, &st) != 0)
		return 0;
	return (uint64_t)st.st_blocks / 2;     /* 512-byte blocks */
}

/* After the device has ended (exited and reaped), on the reader or supervisor thread, never on a vCPU: empties
 * the whole memfd, its size now (no GROW seal is required, so it may be larger than the BAR). Every mapping, the
 * guest's included, then reads zeros; nothing is unmapped, nothing gets SIGBUS. Once. */
static void punch_memfd(struct umpci_slot *s)
{
	struct stat st;

	if (s->memfd < 0 || s->punched || __atomic_load_n(&s->host_exit, __ATOMIC_ACQUIRE))
		return;
	s->kib_at_death = umpci_mem_kib(s);
	s->size_at_death = fstat(s->memfd, &st) == 0 ? (uint64_t)st.st_size : 0;
	int perr = 0;
	if (s->size_at_death > 0)
		perr = um_fpunch(s->memfd, 0, s->size_at_death);
	if (perr != 0)
		fprintf(stderr, "umpci: PCI device gone, but emptying BAR2 failed (%d): its old data is still readable\n", perr);
	else if (__atomic_load_n(&s->bar2_offered, __ATOMIC_ACQUIRE))
		fprintf(stderr, "PCI device gone, BAR2 now zero\n");   /* once (punched below) */
	s->kib_after_punch = umpci_mem_kib(s);
	__atomic_store_n(&s->punched, 1, __ATOMIC_RELEASE);
	fprintf(stderr, "umpci: device ended; its memory emptied: %llu KiB touched before, %llu KiB after%s\n",
	    (unsigned long long)s->kib_at_death, (unsigned long long)s->kib_after_punch,
	    s->size_at_death > s->memfd_len ? " (the device grew its file past the BAR)" : "");
}

static void unmap_memfd(struct umpci_slot *s)
{
	if (s->memfd_map)
		munmap(s->memfd_map, s->memfd_len);
	s->memfd_map = NULL;
	if (s->memfd >= 0)
		close(s->memfd);
	s->memfd = -1;
}

/* pic=1: the picture memory (picture.h): a memfd of UMPIC_SIZE, sealed GROW, SHRINK and SEAL (its size never changes,
   so no mapping of it can fault past its end), mapped RW shared, the header's host part written. Pages are allocated
   only where the device writes; and the eventfd the device wakes the display with. 0 or -errno */
static int fd_high(int fd)
{
	if (fd < 0 || fd >= 10)   /* above the numbers the standalone spawn dup2s into (3..7), so none overwrites it */
		return fd < 0 ? -errno : fd;
	const int hi = fcntl(fd, F_DUPFD_CLOEXEC, 10);
	const int e = errno;
	close(fd);
	return hi < 0 ? -e : hi;
}

static int pic_create(struct umpci_slot *s)
{
	const int fd = fd_high(memfd_create("xnu-um-pic", MFD_CLOEXEC | MFD_ALLOW_SEALING));
	if (fd < 0)
		return fd;
	const int efd = fd_high(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
	if (efd < 0) {
		close(fd);
		return efd;
	}
	const int hefd = fd_high(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));   /* the host wakes the device (frames) */
	if (hefd < 0) {
		close(fd);
		close(efd);
		return hefd;
	}
	void *m = MAP_FAILED;
	int rc = 0;
	if (ftruncate(fd, (off_t)UMPIC_SIZE) != 0 || fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) != 0)
		rc = -errno;
	if (rc == 0 && (m = mmap(NULL, UMPIC_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED)
		rc = -errno;
	if (rc != 0) {
		close(fd);
		close(efd);
		close(hefd);
		return rc;
	}
	struct umpic_hdr *h = m;
	*h = (struct umpic_hdr){ .magic = UMPIC_MAGIC, .version = UMPIC_VERSION, .size = UMPIC_SIZE, .nbuf = UMPIC_NBUF,
		.max_w = UMPIC_MAX_W, .max_h = UMPIC_MAX_H, .cursor_max = UMPIC_CURSOR_MAX, .buf_off = UMPIC_BUF_OFF,
		.buf_size = UMPIC_BUF_SIZE, .cursor_off = UMPIC_CURSOR_OFF, .cursor_size = UMPIC_CURSOR_SIZE,
		.hold = UMPIC_NONE, .latest = UMPIC_NONE };
	s->pic_fd = fd;
	s->pic_efd = efd;
	s->pic_hefd = hefd;
	s->pic_map = m;
	return 0;
}

static void pic_drop(struct umpci_slot *s)
{
	if (s->pic_map)
		munmap(s->pic_map, UMPIC_SIZE);
	if (s->pic_fd >= 0)
		close(s->pic_fd);
	if (s->pic_efd >= 0)
		close(s->pic_efd);
	if (s->pic_hefd >= 0)
		close(s->pic_hefd);
	s->pic_map = NULL;
	s->pic_fd = -1;
	s->pic_efd = -1;
	s->pic_hefd = -1;
}

#ifdef UMPCI_USE_HELPER
/* ---------------- transport: the runtime's sandboxed helper spawn ---------------- */
static void h_on_msg(void *ctx, const void *buf, size_t len, const int *fds, int nfds)
{
	struct umpci_slot *s = ctx;
	struct umpci_msg m;

	if (s->dead)
		return;
	if (len != sizeof(m)) {
		slot_die(s, "short or long message", 0, len);
		return;
	}
	memcpy(&m, buf, sizeof(m));
	if (!s->have_hello) {
		const int rc = take_hello(s, &m, nfds > 0 ? fds[0] : -1);  /* the helper closes fds after us */
		pthread_mutex_lock(&s->lock);
		s->hello_rc = rc;
		s->have_hello = 1;
		pthread_cond_broadcast(&s->hello_cv);
		pthread_mutex_unlock(&s->lock);
		return;
	}
	(void)handle_msg(s, &m);
}

static void h_on_exit(void *ctx, int wstatus)
{
	struct umpci_slot *s = ctx;

	(void)wstatus;
	slot_die(s, "device exited", 0, 0);    /* nothing if the host closed it first */
	punch_memfd(s);                         /* dead, killed, reaped: now (in this order) */
	pthread_mutex_lock(&s->lock);
	if (!s->have_hello) {
		s->hello_rc = -ECHILD;
		s->have_hello = 1;
		pthread_cond_broadcast(&s->hello_cv);
	}
	pthread_mutex_unlock(&s->lock);
}

/* /dev/dri/renderD<N>: a character device, DRM major 226, minor N >= 128 (never card<N>: KMS). 0 and the resolved path. */
static int render_ok(const char *p, char *out, size_t n)
{
	char real[PATH_MAX];
	struct stat st;
	unsigned v;
	char tail;

	if (!realpath(p, real) || sscanf(real, "/dev/dri/renderD%u%c", &v, &tail) != 1 || stat(real, &st) != 0 ||
	    !S_ISCHR(st.st_mode) || major(st.st_rdev) != 226 || minor(st.st_rdev) < 128 || minor(st.st_rdev) != v)
		return -ENODEV;
	snprintf(out, n, "%s", real);
	return 0;
}

static int render_pick(char *out, size_t n)
{
	DIR *d = opendir("/dev/dri");
	unsigned best = ~0u;
	struct dirent *e;

	if (!d)
		return -ENOENT;
	while ((e = readdir(d))) {
		char p[300], t[PATH_MAX];
		unsigned v;
		char tail;
		snprintf(p, sizeof(p), "/dev/dri/%s", e->d_name);
		if (sscanf(e->d_name, "renderD%u%c", &v, &tail) == 1 && v < best && render_ok(p, t, sizeof(t)) == 0) {
			best = v;
			snprintf(out, n, "%s", t);
		}
	}
	closedir(d);
	return best == ~0u ? -ENOENT : 0;
}

/* the minimal root's read-only entries (narrow: no /usr/bin, /usr/local, /usr/src, other /usr/share) */
#if defined(__x86_64__)
#define UMPCI_LIBARCH "x86_64-linux-gnu"
#else
#define UMPCI_LIBARCH "aarch64-linux-gnu"
#endif
static const char *const g_root_ro[] = {
	"/usr/lib64", "/usr/lib/" UMPCI_LIBARCH, "/lib64", "/lib/" UMPCI_LIBARCH,
#if !defined(__x86_64__)
	"/lib/ld-linux-aarch64.so.1",
#endif
	"/etc/ld.so.cache", "/usr/share/vulkan/icd.d", "/usr/share/drirc.d", NULL,
};
static const char *const g_root_links[] = { "/lib", NULL };

/* wsl=1: 1 when path is a character device (the helper binds it only as one, too) */
static int wsl_is_chr(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISCHR(st.st_mode);
}

int umpci_slot_open(struct umpci_slot *s, char *const argv[])
{
	return umpci_slot_open_opts(s, argv, NULL);
}

int umpci_slot_open_opts(struct umpci_slot *s, char *const argv[], const struct umpci_open_opts *o)
{
	/* the device's whole environment (the helper adds HOME=/nonexistent and MESA_SHADER_CACHE_DISABLE=1) */
	static const char *const env[] = { "PATH=/usr/bin:/bin", "LANG=C", NULL };
	static const char *const env_wsl[] = { "PATH=/usr/bin:/bin", "LANG=C", UMPCI_WSL_LDPATH, NULL };
	struct um_helper *h = NULL;
	const char *why = NULL;
	char render[PATH_MAX];
	const char *devs[UM_HELPER_ROOT_MAX_DEV + 1] = { NULL };
	int nd = 0;

	slot_init(s);
	s->gpu = o && o->gpu;
	s->proto = o && o->proto == UMPCI_PROTO_VFU ? UMPCI_PROTO_VFU : UMPCI_PROTO_OURS;
	if (o && o->ram_len && !ram_opts_ok(s, o))
		return -EINVAL;
	if (s->gpu) {
		struct stat st;
		if (o->render) {
			if (render_ok(o->render, render, sizeof(render)) != 0) {
				fprintf(stderr, "umpci: render=%s is not a render node /dev/dri/renderD<N> (major 226, minor >= 128): "
				    "device not started\n", o->render);
				return -ENODEV;
			}
			devs[nd++] = render;
		} else if (render_pick(render, sizeof(render)) == 0) {
			devs[nd++] = render;
		}
		const int udma = stat("/dev/udmabuf", &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 10;
		if (udma)
			devs[nd++] = "/dev/udmabuf";
		fprintf(stderr, "umpci: gpu=1: render node %s, udmabuf %s, RLIMIT_NOFILE 4096\n",
		    nd > udma ? render : "none (software Vulkan only)", udma ? "/dev/udmabuf" : "none on this host");
	}
	const int wsl = s->gpu && o->wsl;
	/* gpu=1 with a render node: that one GPU's sysfs entries, read-only, so libdrm/Mesa find the
	   device: /sys/dev/char/226:<N> (a symlink), the PCI device directory it resolves to, /sys/class/drm/renderD<N>
	   (a symlink). Nothing else under /sys. */
	const char *ro[UM_HELPER_ROOT_MAX_RO + 1];
	char sys_char[64], sys_class[64], sys_dev[PATH_MAX];
	int nr = 0;
	for (const char *const *p = g_root_ro; *p && nr < UM_HELPER_ROOT_MAX_RO - 3 - UMPCI_WSL_RO; p++)
		ro[nr++] = *p;
	/* wsl=1: /dev/dxg (required) and WSL2's two library folders (umpci_wsl.h); without it nothing is added */
	const int wr = umpci_wsl_root(wsl, wsl_is_chr, ro, &nr, UM_HELPER_ROOT_MAX_RO - 3, devs, &nd,
	    UM_HELPER_ROOT_MAX_DEV);
	if (wr != 0) {
		fprintf(stderr, wr == -ENODEV ? "umpci: wsl=1: no character device " UMPCI_WSL_DXG ": device not started\n" :
		    "umpci: wsl=1: the root has no room for it: device not started\n");
		return wr;
	}
	if (wsl)
		fprintf(stderr, "umpci: wsl=1: " UMPCI_WSL_DXG ", " UMPCI_WSL_LIB " and " UMPCI_WSL_DRIVERS " read-only, "
		    UMPCI_WSL_LDPATH "\n");
	unsigned rn;
	if (s->gpu && nd > 0 && devs[0] != NULL && sscanf(devs[0], "/dev/dri/renderD%u", &rn) == 1) {
		char lk[96];
		snprintf(sys_char, sizeof(sys_char), "/sys/dev/char/226:%u", rn);
		snprintf(sys_class, sizeof(sys_class), "/sys/class/drm/renderD%u", rn);
		snprintf(lk, sizeof(lk), "%s/device", sys_char);
		const int pci = realpath(lk, sys_dev) != NULL && strncmp(sys_dev, "/sys/devices/", 13) == 0;
		ro[nr++] = sys_char;
		if (pci)
			ro[nr++] = sys_dev;
		ro[nr++] = sys_class;
		fprintf(stderr, "umpci: gpu=1: sysfs read-only: %s, %s, %s\n", sys_char, pci ? sys_dev : "(no PCI device dir)",
		    sys_class);
	}
	ro[nr] = NULL;
	const struct um_helper_root root = { .ro = ro, .dev = devs, .links = g_root_links,
		.rw_dir = o ? o->cache : NULL, .rw_at = o && o->cache ? "/cache" : NULL, .ro_dir = o ? o->drv : NULL };
	struct um_helper_cfg c = {
		.name = "xnu-um-pcidev", .path = argv[0], .argv = (const char *const *)argv + 1, .env = wsl ? env_wsl : env,
		.pass_host_env = 0, .watch_fd = -1, .rlimit_nofile = s->gpu ? 4096 : 64, .oom_score_adj = 500,
		.require_ns = 1, .root = &root, .on_msg = h_on_msg, .on_exit = h_on_exit, .ctx = s,
	};
	int sv[2] = { -1, -1 }, dfd[4] = { -1, -1, -1, -1 };
	if (s->proto == UMPCI_PROTO_VFU) {
		/* vfio-user: a stream socketpair, the device's end as its fd 4; fd 3 (the helper's control socket) unused;
		   pic=1: the picture memfd as its fd 5, the eventfds as its fds 6 (it wakes the host) and 7 (the host, it) */
		if (o && o->pic) {
			const int pr = pic_create(s);
			if (pr != 0) {
				fprintf(stderr, "umpci: pic=1: the picture memory could not be made (%d): device not started\n", pr);
				return pr;
			}
		}
		if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
			const int e = -errno;
			pic_drop(s);
			return e;
		}
		dfd[0] = sv[1];
		dfd[1] = s->pic_fd;
		dfd[2] = s->pic_efd;
		dfd[3] = s->pic_hefd;
		c.fds = dfd;
		c.nfds = s->pic_fd >= 0 ? 4 : 1;
		c.on_msg = NULL;                /* nothing on the control socket */
	}
	int rc = um_helper_spawn(&c, &h, &why);
	if (sv[1] >= 0)
		close(sv[1]);
	if (rc != 0) {
		if (sv[0] >= 0)
			close(sv[0]);
		pic_drop(s);
		fprintf(stderr, "umpci: device not started: %s (%d)\n", why ? why : "?", rc);
		return rc;
	}
	__atomic_store_n(&s->helper, h, __ATOMIC_RELEASE);
	s->pid = um_helper_pid(h);
	if (s->proto == UMPCI_PROTO_VFU) {
		s->vsock = sv[0];
		rc = vfu_begin(s);
		if (rc == 0)
			rc = vfu_handshake(s, o);
	} else {
		struct timespec dl = deadline_in(2000);
		pthread_mutex_lock(&s->lock);
		while (!s->have_hello)
			if (pthread_cond_clockwait(&s->hello_cv, &s->lock, CLOCK_MONOTONIC, &dl) == ETIMEDOUT)
				break;
		rc = s->have_hello ? s->hello_rc : -ETIMEDOUT;
		pthread_mutex_unlock(&s->lock);
	}
	if (rc == 0 && __atomic_load_n(&s->dead, __ATOMIC_SEQ_CST))
		rc = -EPROTO;                   /* died right after a good HELLO: a failed open, no slot */
	if (rc != 0) {
		(void)mark_dead(s, "no valid HELLO");
		__atomic_store_n(&s->helper, NULL, __ATOMIC_RELEASE);
		um_helper_stop(h);              /* kills, joins the supervisor; on_exit ran */
		s->pid = 0;
		vfu_end(s);
		unmap_memfd(s);
		pic_drop(s);                    /* no slot: nobody has the picture */
	}
	return rc;
}

static int send_by(struct umpci_slot *s, const struct umpci_msg *m, const struct timespec *dl)
{
	struct um_helper *h = __atomic_load_n(&s->helper, __ATOMIC_ACQUIRE);

	/* guest stores before this access are visible to the device before it sees the message (x86-TSO already; arm64
	 * needs the fence) */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	for (;;) {
		const int r = h ? um_helper_send(h, m, sizeof(*m), NULL, 0) : -EPIPE;
		if (r == 0)
			return 0;
		if (r != -EAGAIN && r != -EINTR)
			return -1;
		if (ms_left(dl) == 0)
			return -1;
		struct timespec t = { 0, 20000 };
		nanosleep(&t, NULL);
	}
}

void umpci_slot_close(struct umpci_slot *s)
{
	struct um_helper *h = __atomic_load_n(&s->helper, __ATOMIC_ACQUIRE);

	if (!h)
		return;
	/* marked first, so the device's exit after BYE is no death to log */
	if (mark_dead(s, "closed by the host") && s->proto == UMPCI_PROTO_OURS) {
		struct umpci_msg m = { .type = UMPCI_BYE };
		struct timespec dl = deadline_in(UMPCI_ACCESS_LIMIT_MS);
		(void)send_by(s, &m, &dl);
	}
	if (s->vsock >= 0)
		shutdown(s->vsock, SHUT_RDWR);  /* vfio-user: the end of the stream is the device's signal to leave */
	__atomic_store_n(&s->helper, NULL, __ATOMIC_RELEASE);
	um_helper_stop(h);                      /* SIGKILL if still alive, join the supervisor (it reaps) */
	s->pid = 0;
	vfu_end(s);
	unmap_memfd(s);
}

int umpci_slot_end_at_exit(struct umpci_slot *s, uint32_t wait_ms)
{
	struct um_helper *h = __atomic_load_n(&s->helper, __ATOMIC_ACQUIRE);

	if (!h)
		return -1;
	if (__atomic_load_n(&s->punched, __ATOMIC_ACQUIRE))
		return 2;
	const pid_t pid = um_helper_pid(h);
	__atomic_store_n(&s->host_exit, 1, __ATOMIC_RELEASE);   /* before the device can end: no emptying at exit */
	/* marked first, so the device's exit after BYE is no death to log and the vfio-user reader leaves quietly */
	if (mark_dead(s, "host exit") && s->proto == UMPCI_PROTO_OURS) {
		struct umpci_msg m = { .type = UMPCI_BYE };
		struct timespec dl = deadline_in(UMPCI_ACCESS_LIMIT_MS);
		(void)send_by(s, &m, &dl);
	}
	if (s->vsock >= 0)
		shutdown(s->vsock, SHUT_RDWR);  /* vfio-user: the end of the stream is the device's signal to leave */
	for (uint32_t i = 0; i <= wait_ms; i++) {
		if (pid <= 0 || (kill(pid, 0) != 0 && errno == ESRCH))
			return 1;               /* gone and reaped by the supervisor */
		if (i < wait_ms)
			usleep(1000);
	}
	return 0;
}

#else
/* ---------------- transport: standalone socketpair (unit test) ---------------- */
static void *reader_main(void *arg)
{
	struct umpci_slot *s = arg;

	for (;;) {
		struct umpci_msg m;
		ssize_t n = recv(s->sock, &m, sizeof(m), 0);

		if (n < 0 && errno == EINTR)
			continue;
		if (s->dead)
			break;
		if (n != (ssize_t)sizeof(m)) {
			slot_die(s, n == 0 ? "device closed its socket" : "short or failed message", 0, 0);
			break;
		}
		if (handle_msg(s, &m) != 0)
			break;
	}
	/* the device is ended here, off the vCPUs */
	if (s->pid > 0) {
		kill(s->pid, SIGKILL);
		waitpid(s->pid, NULL, 0);
		s->pid = 0;
	}
	punch_memfd(s);                         /* dead, killed, reaped: now (in this order) */
	return NULL;
}

static int recv_hello(struct umpci_slot *s)
{
	struct umpci_msg m;
	struct iovec iov = { .iov_base = &m, .iov_len = sizeof(m) };
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
	struct pollfd p = { .fd = s->sock, .events = POLLIN };
	int memfd = -1, rc;

	if (poll(&p, 1, 2000) != 1)
		return -ETIMEDOUT;
	if (recvmsg(s->sock, &mh, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof(m))
		return -EPROTO;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c))
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
			memcpy(&memfd, CMSG_DATA(c), sizeof(int));
	rc = take_hello(s, &m, memfd);
	if (memfd >= 0)
		close(memfd);
	return rc;
}

int umpci_slot_open(struct umpci_slot *s, char *const argv[])
{
	return umpci_slot_open_opts(s, argv, NULL);
}

/* standalone (unit test): no minimal root and no device nodes; gpu only marks the slot (the HELLO check) */
int umpci_slot_open_opts(struct umpci_slot *s, char *const argv[], const struct umpci_open_opts *o)
{
	int sv[2], rc;
	posix_spawn_file_actions_t fa;

	slot_init(s);
	s->gpu = o && o->gpu;
	s->proto = o && o->proto == UMPCI_PROTO_VFU ? UMPCI_PROTO_VFU : UMPCI_PROTO_OURS;
	if (o && o->ram_len && !ram_opts_ok(s, o))
		return -EINVAL;
	const int vfu = s->proto == UMPCI_PROTO_VFU;
	/* vfio-user: a stream socket as the device's fd 4, /dev/null as its fd 3 (as the helper's unused control socket);
	   pic=1: the picture memfd as its fd 5 */
	if (vfu && o->pic && (rc = pic_create(s)) != 0)
		return rc;
	if (socketpair(AF_UNIX, (vfu ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_CLOEXEC, 0, sv) != 0) {
		rc = -errno;
		pic_drop(s);
		return rc;
	}
	/* the device gets fds 0-2 and its socket as 3, nothing else: every other fd of the host (the guest RAM memfd
	   among them, which is not close-on-exec) is closed in the child; signal mask empty, every handler default */
	posix_spawnattr_t at;
	sigset_t none, all;
	sigemptyset(&none);
	sigfillset(&all);
	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
	posix_spawnattr_setsigmask(&at, &none);
	posix_spawnattr_setsigdefault(&at, &all);
	posix_spawn_file_actions_init(&fa);
	if (vfu) {
		posix_spawn_file_actions_adddup2(&fa, sv[1], 4);
		posix_spawn_file_actions_addopen(&fa, 3, "/dev/null", O_RDONLY, 0);
		if (s->pic_fd >= 0) {
			posix_spawn_file_actions_adddup2(&fa, s->pic_fd, UMPIC_FD);
			posix_spawn_file_actions_adddup2(&fa, s->pic_efd, UMPIC_EVFD);
			posix_spawn_file_actions_adddup2(&fa, s->pic_hefd, UMPIC_HEVFD);
		}
		posix_spawn_file_actions_addclosefrom_np(&fa, s->pic_fd >= 0 ? UMPIC_HEVFD + 1 : 5);
	} else {
		posix_spawn_file_actions_adddup2(&fa, sv[1], 3);
		posix_spawn_file_actions_addclosefrom_np(&fa, 4);
	}
	rc = posix_spawn(&s->pid, argv[0], &fa, &at, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	close(sv[1]);
	if (vfu)
		s->vsock = sv[0];
	else
		s->sock = sv[0];
	if (rc != 0) {
		close(sv[0]);
		s->sock = -1;
		s->vsock = -1;
		s->pid = 0;
		pic_drop(s);
		return -rc;
	}
	if (vfu) {
		/* the reader ends the device and reaps it whenever the slot dies */
		rc = vfu_begin(s);
		if (rc == 0)
			rc = vfu_handshake(s, o);
		if (rc == 0 && !__atomic_load_n(&s->dead, __ATOMIC_SEQ_CST))
			return 0;
		(void)mark_dead(s, "no valid start");
		if (!s->vreader_on && s->pid > 0) {
			kill(s->pid, SIGKILL);
			waitpid(s->pid, NULL, 0);
			s->pid = 0;
		}
		vfu_end(s);                     /* shutdown: the reader kills, reaps, empties, leaves */
		unmap_memfd(s);
		pic_drop(s);
		return rc ? rc : -EPROTO;
	}
	rc = recv_hello(s);
	if (rc == 0)
		rc = -pthread_create(&s->reader, NULL, reader_main, s);
	if (rc == 0) {
		/* a message right behind the HELLO may already have killed it: then a failed open, no slot */
		if (!__atomic_load_n(&s->dead, __ATOMIC_SEQ_CST))
			return 0;
		pthread_join(s->reader, NULL);  /* the reader ended on dead and reaped the device */
		close(s->sock);
		s->sock = -1;
		unmap_memfd(s);
		return -EPROTO;
	}
	if (rc != 0) {
		kill(s->pid, SIGKILL);
		waitpid(s->pid, NULL, 0);
		close(s->sock);
		s->sock = -1;
		s->pid = 0;
		unmap_memfd(s);
	}
	return rc;
}

/* Sends one message by the deadline: MSG_DONTWAIT, and on EAGAIN a wait for room. 0, or -1 (deadline or error). */
static int send_by(struct umpci_slot *s, const struct umpci_msg *m, const struct timespec *dl)
{
	/* guest stores before this access are visible to the device before it sees the message (x86-TSO already; arm64
	 * needs the fence) */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	for (;;) {
		ssize_t n = send(s->sock, m, sizeof(*m), MSG_DONTWAIT | MSG_NOSIGNAL);
		if (n == (ssize_t)sizeof(*m))
			return 0;
		if (n >= 0 || (errno != EAGAIN && errno != EINTR))
			return -1;
		struct pollfd p = { .fd = s->sock, .events = POLLOUT };
		int left = ms_left(dl);
		if (left == 0)
			return -1;
		(void)poll(&p, 1, left);
	}
}

void umpci_slot_close(struct umpci_slot *s)
{
	if (s->proto == UMPCI_PROTO_VFU) {
		if (s->vsock < 0)
			return;
		(void)mark_dead(s, "closed by the host");
		vfu_end(s);                     /* shutdown: the reader kills and reaps the device, then leaves */
		unmap_memfd(s);
		return;
	}
	if (s->sock < 0)
		return;
	/* marked first, so the device's exit after BYE is no death to log */
	if (mark_dead(s, "closed by the host")) {
		struct umpci_msg m = { .type = UMPCI_BYE };
		struct timespec dl = deadline_in(UMPCI_ACCESS_LIMIT_MS);
		(void)send_by(s, &m, &dl);
		shutdown(s->sock, SHUT_RDWR);
	}
	pthread_join(s->reader, NULL);  /* the reader kills and reaps the device */
	close(s->sock);
	s->sock = -1;
	unmap_memfd(s);
}
#endif

#ifdef UMPCI_LAT
/* latency-measurement builds only (umpci_lat.c): the calling thread's last access, split in two */
__thread uint64_t umpci_lat_turn_ns, umpci_lat_io_ns;
#endif

static uint64_t ones(uint32_t size)
{
	return size >= 8 ? ~0ull : (1ull << (8 * size)) - 1;
}

/* The turn: taken in ticket order, no deadline for the wait (the holder ends by answer, limit or death and passes
   the turn on in all three, and a dead slot wakes every waiter, who then leaves without sending). `lock` is held only
   briefly by anyone. 0 with the turn and *t0 (entry) and *t1 (turn taken), or -1 (dead: no turn). */
static int turn_take(struct umpci_slot *s, uint64_t *t0, uint64_t *t1)
{
	*t0 = mono_ns();
	pthread_mutex_lock(&s->lock);
	const uint64_t my = s->ticket_next++;
	while (s->ticket_serving != my && !s->dead)
		pthread_cond_wait(&s->turn, &s->lock);
	if (s->dead) {
		pthread_mutex_unlock(&s->lock);
		return -1;
	}
	pthread_mutex_unlock(&s->lock);
	*t1 = mono_ns();
	return 0;
}

/* Ends the turn: why != NULL kills the slot first (wakes every waiter, so the next ticket never sends to a device that
   just failed); then the next ticket's turn, in every case. */
static void turn_give(struct umpci_slot *s, const char *why, uint32_t bar, uint64_t off, uint64_t t0, uint64_t t1)
{
	const uint64_t t2 = mono_ns(), turn_ns = t1 - t0, answer_ns = t2 - t1;
#ifdef UMPCI_LAT
	umpci_lat_turn_ns = turn_ns;
	umpci_lat_io_ns = answer_ns;
#endif
	if (why)
		slot_die(s, why, bar, off);
	pthread_mutex_lock(&s->lock);
	if (turn_ns > s->max_turn_ns)
		s->max_turn_ns = turn_ns;
	if (answer_ns > s->max_answer_ns)
		s->max_answer_ns = answer_ns;
	s->ticket_serving++;
	pthread_cond_broadcast(&s->turn);
	pthread_mutex_unlock(&s->lock);
}

/* One access. wait = 1: until the answer (READ_ANSWER or WRITE_ACK); 0: posted. Returns 0 and *val, or -1 (dead). */
static int access_slot(struct umpci_slot *s, struct umpci_msg *m, int wait, uint64_t *val)
{
	const char *why = NULL;
	uint64_t t0, t1;

	if (s->proto == UMPCI_PROTO_VFU)
		return vfu_access(s, m, wait, val);
	if (s->dead || turn_take(s, &t0, &t1) != 0)
		return -1;
	/* from the turn on: the limit for send and answer */
	const struct timespec dl = deadline_in(s->limit_ms ? s->limit_ms : UMPCI_ACCESS_LIMIT_MS);
	pthread_mutex_lock(&s->lock);
	m->seq = ++s->next_seq;
	if (wait) {
		s->want_seq = m->seq;
		s->have_answer = 0;
	}
	pthread_mutex_unlock(&s->lock);
	if (send_by(s, m, &dl) != 0) {
		why = s->dead ? s->dead_why : "send not done by the deadline";
	} else if (wait) {
		pthread_mutex_lock(&s->lock);
		while (!s->have_answer && !s->dead)
			if (pthread_cond_clockwait(&s->answered, &s->lock, CLOCK_MONOTONIC, &dl) == ETIMEDOUT)
				break;
		if (s->dead)
			why = s->dead_why;
		else if (!s->have_answer)
			why = "no answer by the deadline";
		else if (val)
			*val = s->answer_val;
		s->want_seq = 0;
		pthread_mutex_unlock(&s->lock);
	}
	turn_give(s, why, m->bar, m->off, t0, t1);
	return why ? -1 : 0;
}

uint64_t umpci_read(struct umpci_slot *s, uint32_t bar, uint64_t off, uint32_t size)
{
	struct umpci_msg m = { .type = UMPCI_READ, .bar = bar, .off = off, .size = size };
	uint64_t v = 0;

	if (access_slot(s, &m, 1, &v) != 0)
		return ones(size);
	return v & ones(size);
}

void umpci_write(struct umpci_slot *s, uint32_t bar, uint64_t off, uint32_t size, uint64_t val)
{
	struct umpci_msg m = { .type = UMPCI_WRITE, .bar = bar, .off = off, .size = size, .val = val };
	int wait = bar < UMPCI_BARS && (s->hello.bar_flags[bar] & UMPCI_BAR_WAIT);

	(void)access_slot(s, &m, wait, NULL);
}

int64_t umpci_mmio(struct umpci_slot *s, uint32_t bar, uint64_t off, uint32_t size, uint64_t *val, int write)
{
	if (write) {
		struct umpci_msg m = { .type = UMPCI_WRITE, .bar = bar, .off = off, .size = size, .val = *val };
		const int wait = bar < UMPCI_BARS && (s->hello.bar_flags[bar] & UMPCI_BAR_WAIT);
		return access_slot(s, &m, wait, NULL) != 0 ? -UMPCI_ENXIO : 0;
	}
	struct umpci_msg m = { .type = UMPCI_READ, .bar = bar, .off = off, .size = size };
	uint64_t v = 0;
	if (access_slot(s, &m, 1, &v) != 0) {
		*val = ones(size);
		return -UMPCI_ENXIO;
	}
	*val = v & ones(size);
	return 0;
}

int umpci_limit_ok(uint32_t ncpus, uint32_t limit_ms)
{
	return limit_ms >= 1 && limit_ms <= UMPCI_TURNS_MAX_MS && ncpus >= 1 &&
	    (uint64_t)ncpus * limit_ms <= UMPCI_TURNS_MAX_MS;
}

uint64_t umpci_msi_take(struct umpci_slot *s)
{
	const uint64_t bits = __atomic_exchange_n(&s->pending, 0, __ATOMIC_SEQ_CST);
	return __atomic_load_n(&s->dead, __ATOMIC_SEQ_CST) ? 0 : bits;   /* dead: nothing, so the taker looks why */
}

_Static_assert(UMPCI_BAR_TRAP == UM_PCI_BAR_TRAP && UMPCI_BAR_MEMORY == UM_PCI_BAR_MEMORY &&
    UMPCI_BAR_PREF == UM_PCI_BAR_PREF && UMPCI_BAR_64 == UM_PCI_BAR_64 && UMPCI_BAR_WAIT == UM_PCI_BAR_WAIT &&
    UMPCI_BARS == UM_PCI_BARS && UMPCI_MAX_VECTORS == UM_PCI_MAX_VECTORS, "wire and hostops flags agree");

void umpci_info_build(const struct umpci_slot *s, uint64_t mem32_base, uint64_t mem32_len, uint64_t pref_base,
    uint64_t pref_len, uint64_t memfd_pa, uint32_t irq_line, struct um_pci_slot_info *out)
{
	memset(out, 0, sizeof(*out));
	out->size = sizeof(*out);
	out->mem32_base = mem32_base;
	out->mem32_len = mem32_len;
	out->pref_base = pref_base;
	out->pref_len = pref_len;
	if (s->memfd_map != NULL) {
		out->memfd_pa = memfd_pa;
		out->memfd_len = s->memfd_len;
	}
	out->irq_line = irq_line;
	out->vectors = s->hello.msix_vectors;
	out->vendor = s->hello.vendor;
	out->device = s->hello.device;
	out->class_rev = s->hello.class_rev;
	for (uint32_t b = 0; b < UMPCI_BARS; b++) {
		out->bar_size[b] = s->hello.bar_size[b];
		out->bar_flags[b] = s->hello.bar_flags[b];
	}
}

int64_t umpci_info_copy(const struct um_pci_slot_info *src, struct um_pci_slot_info *out)
{
	const uint32_t in = out->size;
	const uint32_t n = in < sizeof(*src) ? in : (uint32_t)sizeof(*src);

	if (in < 144)
		return -EINVAL;         /* Darwin EINVAL is 22 too */
	memcpy(out, src, n);
	out->size = n;
	return 0;
}

#include "umpci_vfu.c"
