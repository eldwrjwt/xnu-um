/*
 * display0 for a UHP host: the guest side of OSPrism's Unified Host Protocol (v1-draft rev 4, third_party/uhp).
 *
 *   --display ...,uhp=PATH
 *
 * Exposure and access control (as share= and vnc=): a filesystem AF_UNIX SOCK_SEQPACKET socket only, mode 0600, in a
 * directory that must be ours with mode 0700; a peer with another uid is closed at once (SO_PEERCRED). No TCP. The
 * path must not exist (xnu-um never deletes files). Without uhp= nothing is opened and there is no thread.
 *
 * The host connects to us. It owns the buffers: we ask for three sealed memfds (XRGB8888, no fences), copy what
 * changed into a free one and send PRESENT; the host answers each with RELEASE and PRESENTED. The size is the
 * guest's: another size is answered with CONFIGURE_REJECT(FIXED_SIZE), width cut to a multiple of 8 and height to one
 * of 2. The guest's hardware cursor goes as its own plane when the host has one that is large enough, else display.c
 * draws it into the picture. Not done: clipboard, resize by the host, TICK, fences, DMABUF.
 *
 * Threads. The thread "umdisp-uhp" does the socket, the protocol and the input ring; it sleeps in ppoll until there is
 * an event. A time limit is set in two cases only: the host has not answered our HELLO yet (HELLO_NS, then the place
 * is free for the next one), and accept failed for want of fds or memory (RETRY_NS). The display's own thread calls
 * umdisp_uhp_update when it has a picture: it never waits for the host. With no free buffer, or with messages still
 * queued, nothing is sent and the caller keeps the damage for its next vblank. Pixels are copied with the lock
 * released (`copying`), so input and messages do not wait for a copy; only taking the buffers away does. Memory of the
 * host's files is taken and mapped with the lock released too: how long that takes is up to the host's file, and the
 * display's thread must not wait for it.
 *
 * Damage. A rectangle sent is what changed since the last PRESENT. Each buffer has its own list of 64x64 tiles it
 * lacks (one bit per buffer in `miss`); exactly these are copied when it is filled, so every buffer presented is whole
 * and there is no second copy of the picture on our side.
 *
 * The peer's messages and its input ring are untrusted: a packet is checked as a whole before any of it is acted on,
 * every memfd's kind, seals and size are checked before it is mapped, ring entries are copied once and only the copy
 * is used. Anything wrong ends the connection; the next one starts from nothing. What the peer holds down is released
 * in the guest when it goes away. Of a buffer's file only the picture itself is allocated and mapped, with at most
 * STRIDE_PAD unused bytes a row. Not prevented: see map_rw.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umdisplay.h"
#include "third_party/uhp/uhp_v1.h"
#include "um_falloc.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>

#define NBUF       3u
#define UTILE      64u
#define STRIDE_PAD 4096u            /* unused bytes a row of a buffer may have: their memory is taken too */
#define RING_MAX   65536u           /* input ring entries accepted */
#define RING_BATCH 4096u            /* rounds (an entry each) before the socket is looked at again */
#define HELLO_NS   5000000000ull    /* a host that has not answered our HELLO by then is closed */
#define RETRY_NS   1000000000ull
#define SHM_MAGIC  0x01021994       /* statfs f_type of a memfd (not one of huge pages) */

struct ubuf {
	uint32_t id;                    /* 0: none */
	uint32_t stride;
	uint8_t *map, *px;              /* the mapping, and the plane in it (not its start with pages above 16 KiB) */
	size_t len;
	uint64_t seq;                   /* the PRESENT the host has not released, 0: ours */
	uint64_t last;                  /* the last PRESENT it was sent with */
};

struct txmsg {
	struct txmsg *next;
	uint32_t len;
	int fd;
	uint8_t b[];
};

struct umdisp_uhp {
	pthread_mutex_t lock;           /* all below it, up to the input part */
	pthread_cond_t copied;
	pthread_t thr;
	int lfd, wake;                  /* wake: eventfd that gets the thread out of ppoll */
	int stop;
	uint32_t W, H;                  /* the guest's size, as last told */
	/* connection */
	int cfd;
	int dead;                       /* a send failed or the queue is full: the thread closes it */
	uint64_t due;                   /* the thread's: HELLO_ACK must be there by then, or accept again; 0: no limit */
	int acked, added, visible;
	uint16_t peer_minor, cur_max_w, cur_max_h;
	uint64_t caps;
	struct txmsg *tx, **txend;      /* not sent yet (the socket was full) */
	uint32_t ntx;
	/* configuration: the newest CONFIGURE (serial 0: none to answer), the last serial seen, the one we took; the
	   request running and the set in use */
	uint32_t cfg_serial, cfg_w, cfg_h, cfg_last, answered;
	uint32_t req_id, req_serial, req_w, req_h, nnext;
	struct ubuf next[NBUF], cur[NBUF];
	uint32_t serial, bw, bh;        /* the set in use; serial 0: none */
	uint32_t tw, th;                /* its tiles */
	uint8_t *miss;
	int full;                       /* the next PRESENT must be FULL */
	int copying;                    /* the display's thread writes into cur[] without the lock */
	uint64_t seq;                   /* the last PRESENT sent */
	/* cursor plane, as last sent */
	uint64_t shape;                 /* its identity; 0: the host has none */
	struct uhp_cursor_pos pos;
	/* statistics of this connection */
	uint64_t nfull, nbytes, ndropped;

	/* input: the thread's own, except `in` (in_lock) and in_seq (atomic) */
	pthread_mutex_t in_lock;
	struct umin_dev *in;
	uint64_t in_seq, nin;
	uint8_t *ring;
	size_t ring_len;
	uint32_t ring_cap, ring_tail;
	int ring_ep, ring_more;         /* epoll on the host's eventfd */
	uint32_t keys[8], buttons;
	int64_t px16, py16;             /* the pointer, 16.16 pixels */
};

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void poke(struct umdisp_uhp *u)
{
	const uint64_t one = 1;
	const ssize_t w = write(u->wake, &one, sizeof(one));
	(void)w;                            /* a full count wakes as well */
}

__attribute__((format(printf, 1, 2))) static int bad(const char *fmt, ...)
{
	char s[160];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(s, sizeof(s), fmt, ap);
	va_end(ap);
	fprintf(stderr, "umdisplay: uhp: %s\n", s);
	return -1;
}

/* ---- sending (u->lock held) ---- */

static int send_now(int cfd, const void *b, size_t len, int fd)
{
	union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } c;
	struct iovec iov = { (void *)(uintptr_t)b, len };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };
	if (fd >= 0) {
		memset(&c, 0, sizeof(c));
		m.msg_control = c.buf;
		m.msg_controllen = sizeof(c.buf);
		struct cmsghdr *h = CMSG_FIRSTHDR(&m);
		h->cmsg_level = SOL_SOCKET;
		h->cmsg_type = SCM_RIGHTS;
		h->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(h), &fd, sizeof(int));
	}
	ssize_t r;
	do {
		r = sendmsg(cfd, &m, MSG_DONTWAIT | MSG_NOSIGNAL);
	} while (r < 0 && errno == EINTR);
	return r == (ssize_t)len ? 0 : r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 1 : -1;
}

/* one message, its header filled in here; fd (or -1) is ours to close. In order: behind what is queued */
static void send_msg(struct umdisp_uhp *u, void *msg, uint16_t type, uint32_t size, int fd)
{
	*(struct uhp_msg_hdr *)msg = (struct uhp_msg_hdr){ .type = type, .flags = UHP_MSG_F_MUST_UNDERSTAND, .size = size,
	                                                   .fd_count = fd >= 0 };
	int r = u->dead || u->cfd < 0 ? -1 : u->tx ? 1 : send_now(u->cfd, msg, size, fd);
	if (r == 1) {
		struct txmsg *t = u->ntx < UHP_MAX_TX_QUEUE ? malloc(sizeof(*t) + size) : NULL;
		if (t) {
			*t = (struct txmsg){ .len = size, .fd = fd };
			memcpy(t->b, msg, size);
			*u->txend = t;
			u->txend = &t->next;
			u->ntx++;
			poke(u);                /* it waits for POLLOUT */
			return;
		}
		r = -1;
	}
	if (fd >= 0)
		close(fd);
	if (r < 0 && !u->dead) {
		u->dead = 1;
		poke(u);
	}
}

static void tx_pop(struct umdisp_uhp *u)
{
	struct txmsg *t = u->tx;
	u->tx = t->next;
	if (!u->tx)
		u->txend = &u->tx;
	u->ntx--;
	if (t->fd >= 0)
		close(t->fd);
	free(t);
}

static void tx_flush(struct umdisp_uhp *u)
{
	while (u->tx && !u->dead) {
		const int r = send_now(u->cfd, u->tx->b, u->tx->len, u->tx->fd);
		if (r == 1)
			return;
		if (r < 0)
			u->dead = 1;
		else
			tx_pop(u);
	}
}

/* ---- buffers (u->lock held, the thread) ---- */

static void buf_drop(struct umdisp_uhp *u, struct ubuf *b, int tell)
{
	if (!b->id)
		return;
	munmap(b->map, b->len);
	if (tell) {
		struct uhp_unreg_buf m = { .buffer_id = b->id };
		send_msg(u, &m, UHP_MSG_UNREG_BUF, sizeof(m), -1);
	}
	memset(b, 0, sizeof(*b));
}

static void copy_wait(struct umdisp_uhp *u)
{
	while (u->copying)
		pthread_cond_wait(&u->copied, &u->lock);
}

static void next_drop(struct umdisp_uhp *u, int tell)
{
	for (uint32_t i = 0; i < NBUF; i++)
		buf_drop(u, &u->next[i], tell);
	u->nnext = 0;
	u->req_serial = 0;
}

static void cur_drop(struct umdisp_uhp *u, int tell)
{
	copy_wait(u);
	for (uint32_t i = 0; i < NBUF; i++)
		buf_drop(u, &u->cur[i], tell);
	free(u->miss);
	u->miss = NULL;
	u->serial = 0;
}

/* the newest CONFIGURE against the guest's size: refused, or answered with a request for buffers, once */
static void answer(struct umdisp_uhp *u)
{
	const uint32_t w = u->W & ~7u, h = u->H & ~1u;
	if (!u->cfg_serial || !w || !h)
		return;                         /* no CONFIGURE, or the guest has no size yet: there is no time limit */
	if (u->cfg_w != w || u->cfg_h != h) {
		struct uhp_configure_reject m = { .serial = u->cfg_serial, .reason = UHP_CFG_REJECT_FIXED_SIZE, .width = w,
		                                  .height = h };
		u->cfg_serial = 0;              /* the host sends a new one with this size */
		send_msg(u, &m, UHP_MSG_CONFIGURE_REJECT, sizeof(m), -1);
		return;
	}
	if (u->answered == u->cfg_serial)
		return;
	u->answered = u->cfg_serial;
	next_drop(u, 1);
	struct uhp_request_bufs m = { .request_id = ++u->req_id, .serial = u->cfg_serial, .width = w, .height = h,
	                              .count = NBUF, .kinds_mask = 1u << UHP_BUF_MEMFD, .usage = UHP_USAGE_CPU_WRITE,
	                              .format_count = 1, .formats = { { .fourcc = UHP_FOURCC_XRGB8888 } } };
	u->req_serial = u->cfg_serial;
	u->req_w = w;
	u->req_h = h;
	send_msg(u, &m, UHP_MSG_REQUEST_BUFS, sizeof(m), -1);
}

/* ---- the peer's files ---- */

/* a memfd the other side may write too: of the usual kind, sealed against any change of size, not against writing.
   Its size, or -1 */
static int64_t memfd_size(int fd)
{
	struct statfs fs;
	struct stat st;
	const int must = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL, seals = fcntl(fd, F_GET_SEALS);
	if (seals < 0 || (seals & must) != must || (seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) || fstatfs(fd, &fs) ||
	    fs.f_type != SHM_MAGIC || fstat(fd, &st) || !S_ISREG(st.st_mode))
		return -1;
	return st.st_size;
}

static int is_eventfd(int fd)
{
	static const char want[] = "anon_inode:[eventfd]";
	char p[64], t[64];
	snprintf(p, sizeof(p), "/proc/self/fd/%d", fd);
	return readlink(p, t, sizeof(t)) == (ssize_t)sizeof(want) - 1 && !memcmp(t, want, sizeof(want) - 1);
}

/* [off, off + len) of a checked memfd, mapped for writing; off is a multiple of the page size. The memory is taken now,
   so that a full machine is an error here and not a SIGBUS in the middle of a copy. The peer can still give it back
   (FALLOC_FL_PUNCH_HOLE; only F_SEAL_WRITE forbids that, and then we could not write): docs/display.md.
   u->lock is held by the caller and released meanwhile; what the thread alone writes stays as it is */
static uint8_t *map_rw(struct umdisp_uhp *u, int fd, uint64_t off, size_t len)
{
	pthread_mutex_unlock(&u->lock);
	const int e = um_fallocate(fd, 0, off, len, NULL);
	void *p = e ? MAP_FAILED : mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)off);
	if (e)
		bad("no memory for the host's %zu KiB: %s", len >> 10, strerror(e));
	pthread_mutex_lock(&u->lock);
	return p == MAP_FAILED ? NULL : p;
}

/* ---- input (the thread, no u->lock) ---- */

static void push(struct umdisp_uhp *u, uint16_t type, uint32_t code, int32_t value, int32_t x, int32_t y)
{
	if (!u->in)
		return;
	struct umin_event e = { .type = type, .code = code, .value = value, .x = x, .y = y, .time_ns = mono_ns() };
	umin_push(u->in, &e);
}

static void set_buttons(struct umdisp_uhp *u, uint32_t now)
{
	for (uint32_t i = 0; i < 5; i++)
		if ((now ^ u->buttons) >> i & 1u)
			push(u, UMIN_EV_BUTTON, i, (int32_t)(now >> i & 1u), 0, 0);
	u->buttons = now;
}

static void release_all(struct umdisp_uhp *u)
{
	uint32_t held = u->buttons;
	for (int i = 0; i < 8; i++)
		held |= u->keys[i];
	if (held) {
		push(u, UMIN_EV_RESET, 0, 0, 0, 0);
		push(u, UMIN_EV_SYNC, 0, 0, 0, 0);
	}
	memset(u->keys, 0, sizeof(u->keys));
	u->buttons = 0;
}

static int64_t clamp64(int64_t v, int64_t lo, int64_t hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/* one entry, our copy of it. W, H: the guest's size. 0 taken, -1 invalid */
static int take_event(struct umdisp_uhp *u, const struct uhp_input_event *e, uint32_t W, uint32_t H)
{
	const uint32_t btns = UHP_BTN_LEFT | UHP_BTN_RIGHT | UHP_BTN_MIDDLE | UHP_BTN_BACK | UHP_BTN_FORWARD;
	if (e->flags & ~(UHP_IN_F_COALESCABLE | UHP_IN_F_BATCH_END))
		return -1;
	switch (e->type) {
	case UHP_IN_KEY: {
		const uint32_t k = e->u.key.usage, bit = 1u << (k % 32);
		if (e->u.key.pressed > 1)
			return -1;
		if (e->u.key.page != 7 || k < 4 || k > 231)
			return 0;               /* no such key on the guest's keyboard */
		if (!(u->keys[k / 32] & bit) == !e->u.key.pressed)
			return 0;               /* a repeat, or a key that is up already: the guest repeats keys itself */
		u->keys[k / 32] ^= bit;
		push(u, UMIN_EV_KEY, 0x07u << 16 | k, e->u.key.pressed, 0, 0);
		break;
	}
	case UHP_IN_POINTER_ABS:
	case UHP_IN_POINTER_REL: {
		const int abs = e->type == UHP_IN_POINTER_ABS;
		const uint32_t b = abs ? e->u.ptr_abs.buttons : e->u.ptr_rel.buttons;
		if (b & ~btns)
			return -1;
		if (!W || !H)
			return 0;
		const int64_t x = abs ? e->u.ptr_abs.x_fp16 : u->px16 + e->u.ptr_rel.dx_fp16;
		const int64_t y = abs ? e->u.ptr_abs.y_fp16 : u->py16 + e->u.ptr_rel.dy_fp16;
		u->px16 = clamp64(x, 0, ((int64_t)W << 16) - 1);
		u->py16 = clamp64(y, 0, ((int64_t)H << 16) - 1);
		push(u, UMIN_EV_ABS, 0, 0, (int32_t)(u->px16 >> 16), (int32_t)(u->py16 >> 16));
		set_buttons(u, b);
		break;
	}
	case UHP_IN_SCROLL: {
		const int32_t dx = (int32_t)clamp64(e->u.scroll.dx_120, -12000, 12000);
		const int32_t dy = (int32_t)clamp64(e->u.scroll.dy_120, -12000, 12000);
		if (e->u.scroll.phase > UHP_SCROLL_CANCEL)
			return -1;
		if (!dx && !dy)
			return 0;               /* only the phase of a gesture */
		push(u, UMIN_EV_SCROLL, 0, 0, dx, dy);
		break;
	}
	case UHP_IN_RESET:                  /* then the keys still held follow as KEY events */
		if (e->u.reset.buttons & ~btns)
			return -1;
		release_all(u);
		set_buttons(u, e->u.reset.buttons);
		break;
	default:
		return -1;
	}
	push(u, UMIN_EV_SYNC, 0, 0, 0, 0);
	return 0;
}

static uint32_t *ring_u32(struct umdisp_uhp *u, size_t off)
{
	return (uint32_t *)(void *)(u->ring + off);
}

/* take what is in the ring, then say that we sleep (uhp-v1-core 5.4: store, full fence, look again) */
static int ring_drain(struct umdisp_uhp *u)
{
	uint32_t *const head = ring_u32(u, offsetof(struct uhp_input_shm_hdr, head));
	uint32_t *const tail = ring_u32(u, offsetof(struct uhp_input_shm_hdr, tail));
	uint32_t *const sleeping = ring_u32(u, offsetof(struct uhp_input_shm_hdr, consumer_sleeping));
	int r = 0;
	pthread_mutex_lock(&u->lock);
	const uint32_t W = u->W, H = u->H;
	pthread_mutex_unlock(&u->lock);
	u->ring_more = 0;
	__atomic_store_n(sleeping, 0, __ATOMIC_RELAXED);
	pthread_mutex_lock(&u->in_lock);
	for (uint32_t n = 0;; n++) {
		if (n == RING_BATCH) {          /* the socket gets its turn; sleeping stays 0 */
			__atomic_store_n(tail, u->ring_tail, __ATOMIC_RELEASE);
			u->ring_more = 1;
			break;
		}
		const uint32_t used = __atomic_load_n(head, __ATOMIC_ACQUIRE) - u->ring_tail;
		if (used > u->ring_cap) {
			r = bad("input ring: %u entries in a ring of %u", used, u->ring_cap);
			break;
		}
		if (!used) {
			__atomic_store_n(tail, u->ring_tail, __ATOMIC_RELEASE);
			__atomic_store_n(sleeping, 1, __ATOMIC_RELAXED);
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			if (__atomic_load_n(head, __ATOMIC_ACQUIRE) == u->ring_tail)
				break;
			__atomic_store_n(sleeping, 0, __ATOMIC_RELAXED);
			continue;
		}
		union { struct uhp_input_event e; uint64_t w[8]; } c;
		const uint64_t *s = (const uint64_t *)(const void *)(u->ring + sizeof(struct uhp_input_shm_hdr)) +
		                    (size_t)(u->ring_tail & (u->ring_cap - 1)) * 8;
		for (int i = 0; i < 8; i++)
			c.w[i] = __atomic_load_n(&s[i], __ATOMIC_RELAXED);
		u->ring_tail++;
		if (take_event(u, &c.e, W, H)) {
			r = bad("input ring: bad event of type %u", c.e.type);
			break;
		}
		u->nin++;
		__atomic_store_n(&u->in_seq, c.e.seq, __ATOMIC_RELAXED);
	}
	pthread_mutex_unlock(&u->in_lock);
	return r;
}

/* the ring's memfd and eventfd. The eventfd is looked at through epoll, edge triggered, and never read: one write of
   the host wakes us once, whatever its count or flags (EFD_SEMAPHORE) are. epoll keeps it while the host has it open */
static int ring_open(struct umdisp_uhp *u, int shm, int efd)
{
	const int64_t size = memfd_size(shm);
	const size_t hs = sizeof(struct uhp_input_shm_hdr);
	if (size < (int64_t)hs || size > (int64_t)(hs + (size_t)RING_MAX * 64 + 65536))
		return bad("input ring: a file of %lld bytes", (long long)size);
	uint8_t *p = map_rw(u, shm, 0, (size_t)size);
	if (!p)
		return bad("input ring: cannot be mapped");
	u->ring = p;
	u->ring_len = (size_t)size;
	struct uhp_input_shm_hdr h;
	memcpy(&h, p, 24);                  /* magic .. flags, once */
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	if (h.magic != UHP_INPUT_MAGIC || h.version != UHP_INPUT_VERSION || h.data_offset != hs || h.entry_size != 64 ||
	    h.flags || !h.capacity || h.capacity > RING_MAX || (h.capacity & (h.capacity - 1)) ||
	    (uint64_t)size < hs + (uint64_t)h.capacity * 64)
		return bad("input ring: bad header");   /* conn_end unmaps it */
	u->ring_cap = h.capacity;
	u->ring_tail = 0;
	struct epoll_event ev = { .events = EPOLLIN | EPOLLET };
	u->ring_ep = epoll_create1(EPOLL_CLOEXEC);
	if (u->ring_ep < 0 || epoll_ctl(u->ring_ep, EPOLL_CTL_ADD, efd, &ev))
		return bad("input ring: %s", strerror(errno));
	return 0;
}

/* ---- messages (the thread) ---- */

static uint32_t msg_size(uint32_t type)
{
	switch (type) {                     /* what a host may send */
	case UHP_MSG_HELLO_ACK:      return sizeof(struct uhp_hello);
	case UHP_MSG_DISPLAY_ADD:
	case UHP_MSG_DISPLAY_REMOVE: return sizeof(struct uhp_display_event);
	case UHP_MSG_CONFIGURE:      return sizeof(struct uhp_configure);
	case UHP_MSG_VISIBLE:        return sizeof(struct uhp_visible);
	case UHP_MSG_REG_BUF:        return sizeof(struct uhp_reg_buf);
	case UHP_MSG_BUFS_FAILED:    return sizeof(struct uhp_bufs_failed);
	case UHP_MSG_RELEASE:        return sizeof(struct uhp_release);
	case UHP_MSG_PRESENTED:      return sizeof(struct uhp_presented);
	case UHP_MSG_TICK:           return sizeof(struct uhp_tick);
	default:                     return 0;
	}
}

union umsg {
	struct uhp_msg_hdr hdr;
	struct uhp_hello hello;
	struct uhp_display_event disp;
	struct uhp_configure cfg;
	struct uhp_visible vis;
	struct uhp_reg_buf reg;
	struct uhp_bufs_failed fail;
	struct uhp_release rel;
	struct uhp_presented pres;
	struct uhp_tick tick;
};

/* what can be said of one message (and its fds) by itself; *acked: a HELLO_ACK was seen. 0 or -1 */
static int msg_check(const union umsg *m, const int *fds, int *acked)
{
	const uint32_t t = m->hdr.type, nfd = m->hdr.fd_count;
	if ((t == UHP_MSG_HELLO_ACK) == (*acked != 0))
		return -1;                      /* it comes first, and once */
	switch (t) {
	case UHP_MSG_HELLO_ACK: {
		const struct uhp_hello *h = &m->hello;
		const uint64_t caps = UHP_CAP_MEMFD | UHP_CAP_CURSOR | UHP_CAP_INPUT_RING;
		if (h->major != UHP_VERSION_MAJOR ||
		    h->hello_flags != (UHP_HELLO_F_DRAFT | UHP_DRAFT_REV << UHP_HELLO_DRAFT_REV_SHIFT))
			return bad("the host speaks version %u.%u, flags %#x; this is %u.%u draft %u", h->major, h->minor,
			           h->hello_flags, UHP_VERSION_MAJOR, UHP_VERSION_MINOR, UHP_DRAFT_REV);
		if (!h->session_id || (h->caps & ~caps) || !(h->caps & UHP_CAP_MEMFD) || !h->max_displays || !h->max_layers)
			return -1;
		*acked = 1;
		if (!(h->caps & UHP_CAP_INPUT_RING))
			return nfd ? -1 : 0;
		return nfd == 2 && memfd_size(fds[0]) >= 0 && is_eventfd(fds[1]) ? 0 : -1;
	}
	case UHP_MSG_DISPLAY_ADD:
	case UHP_MSG_DISPLAY_REMOVE:
		return nfd || m->disp.display_id || m->disp.flags ? -1 : 0;
	case UHP_MSG_CONFIGURE:
		return nfd || m->cfg.display_id || !m->cfg.serial || !m->cfg.width || !m->cfg.height ||
		       m->cfg.transform > UHP_TRANSFORM_ROT_270 || m->cfg.reserved ? -1 : 0;
	case UHP_MSG_VISIBLE:
		return nfd || m->vis.display_id || m->vis.visible > 1 ? -1 : 0;
	case UHP_MSG_REG_BUF: {
		const struct uhp_reg_buf *r = &m->reg;
		const struct uhp_plane_desc *p = &r->planes[0];
		if (nfd != 1 || !r->request_id || r->display_id || r->layer_id || !r->serial || !r->buffer_id ||
		    r->kind != UHP_BUF_MEMFD || r->fourcc != UHP_FOURCC_XRGB8888 || !r->width || !r->height ||
		    r->dataspace > UHP_DATASPACE_DISPLAY_P3 || r->modifier || r->plane_count != 1 || r->reserved || p->fd_index)
			return -1;
		const int64_t size = memfd_size(fds[0]);
		if (size < 0 || p->offset > (uint64_t)size || !p->size || p->size > (uint64_t)size - p->offset ||
		    p->offset % UHP_MEMFD_OFFSET_ALIGN || p->stride % 4 || p->stride < (uint64_t)r->width * 4 ||
		    p->stride > (uint64_t)r->width * 4 + STRIDE_PAD || p->stride > p->size / r->height)
			return bad("a buffer with a bad file or plane");
		return 0;
	}
	case UHP_MSG_BUFS_FAILED:
		return nfd || !m->fail.request_id || m->fail.reason > UHP_BUF_FAIL_ALLOC_FAILED ? -1 : 0;
	case UHP_MSG_RELEASE:
		return nfd || !m->rel.buffer_id || m->rel.flags || !m->rel.frame_seq ? -1 : 0;
	case UHP_MSG_PRESENTED:
		return nfd || m->pres.display_id || m->pres.layer_id || m->pres.status > UHP_PRESENT_TIMEOUT_HOST_ERR ||
		       m->pres.time_source > UHP_TIME_SUBMIT_RETURN || !m->pres.frame_seq ? -1 : 0;
	case UHP_MSG_TICK:
		return nfd || m->tick.display_id || m->tick.time_source > UHP_TIME_SUBMIT_RETURN ? -1 : 0;
	}
	return -1;
}

/* the set asked for is complete: it replaces the one in use */
static int set_swap(struct umdisp_uhp *u)
{
	cur_drop(u, 1);
	memcpy(u->cur, u->next, sizeof(u->cur));
	memset(u->next, 0, sizeof(u->next));
	u->nnext = 0;
	u->tw = (u->req_w + UTILE - 1) / UTILE;
	u->th = (u->req_h + UTILE - 1) / UTILE;
	u->miss = malloc((size_t)u->tw * u->th);
	if (!u->miss)
		return -1;
	memset(u->miss, (1 << NBUF) - 1, (size_t)u->tw * u->th);
	u->serial = u->req_serial;
	u->bw = u->req_w;
	u->bh = u->req_h;
	u->req_serial = 0;
	u->full = 1;
	return 0;
}

static int reg_buf(struct umdisp_uhp *u, const struct uhp_reg_buf *r, int fd)
{
	if (r->request_id > u->req_id)
		return -1;
	if (r->request_id != u->req_id || !u->req_serial) {   /* of a request given up since */
		struct uhp_unreg_buf m = { .buffer_id = r->buffer_id };
		send_msg(u, &m, UHP_MSG_UNREG_BUF, sizeof(m), -1);
		return 0;
	}
	if (r->serial != u->req_serial || r->width != u->req_w || r->height != u->req_h)
		return -1;
	for (uint32_t i = 0; i < NBUF; i++)
		if (u->next[i].id == r->buffer_id || u->cur[i].id == r->buffer_id)
			return -1;
	struct ubuf *b = &u->next[u->nnext];
	const struct uhp_plane_desc *p = &r->planes[0];
	const uint64_t in = p->offset % (uint64_t)sysconf(_SC_PAGESIZE);
	b->len = (size_t)(in + (uint64_t)p->stride * r->height);
	b->map = map_rw(u, fd, p->offset - in, b->len);
	if (!b->map)
		return -1;
	b->px = b->map + in;
	b->stride = p->stride;
	b->id = r->buffer_id;
	return ++u->nnext == NBUF ? set_swap(u) : 0;
}

/* one checked message; its fds stay the caller's. 0 or -1: against the state we are in */
static int msg_run(struct umdisp_uhp *u, const union umsg *m, const int *fds)
{
	if (m->hdr.type == UHP_MSG_HELLO_ACK) {
		u->acked = 1;
		u->due = 0;
		u->peer_minor = m->hello.minor;
		u->caps = m->hello.caps;
		u->cur_max_w = m->hello.cursor_max_w;
		u->cur_max_h = m->hello.cursor_max_h;
		if (!(u->caps & UHP_CAP_INPUT_RING))
			return 0;
		if (ring_open(u, fds[0], fds[1]))
			return -1;
		u->ring_more = 1;               /* look at it once: that also says that we sleep */
		return 0;
	}
	if (m->hdr.type != UHP_MSG_DISPLAY_ADD && m->hdr.type != UHP_MSG_TICK && !u->added)
		return m->hdr.type == UHP_MSG_RELEASE || m->hdr.type == UHP_MSG_PRESENTED ? 0 : -1;
	switch (m->hdr.type) {
	case UHP_MSG_DISPLAY_ADD:
		if (u->added)
			return -1;
		u->added = 1;
		return 0;
	case UHP_MSG_DISPLAY_REMOVE:
		u->added = u->visible = 0;
		u->cfg_serial = 0;
		next_drop(u, 1);
		cur_drop(u, 1);
		return 0;
	case UHP_MSG_CONFIGURE:             /* answered when the socket is empty: only the newest counts */
		if (m->cfg.serial <= u->cfg_last)
			return -1;
		u->cfg_serial = u->cfg_last = m->cfg.serial;
		u->cfg_w = m->cfg.width;
		u->cfg_h = m->cfg.height;
		return 0;
	case UHP_MSG_VISIBLE:
		u->visible = (int)m->vis.visible;
		u->full |= u->visible;
		return 0;
	case UHP_MSG_REG_BUF:
		return reg_buf(u, &m->reg, fds[0]);
	case UHP_MSG_BUFS_FAILED:
		if (m->fail.request_id > u->req_id)
			return -1;
		if (m->fail.request_id == u->req_id && u->req_serial) {
			bad("the host has no buffers for %ux%u (reason %u)%s", u->req_w, u->req_h, m->fail.reason,
			    u->serial ? "; the old ones stay in use" : "");
			next_drop(u, 1);
		}
		return 0;
	case UHP_MSG_RELEASE:
		for (uint32_t i = 0; i < NBUF; i++)
			if (u->cur[i].id == m->rel.buffer_id) {
				if (u->cur[i].seq != m->rel.frame_seq)
					return -1;
				u->cur[i].seq = 0;
				return 0;
			}
		return m->rel.frame_seq <= u->seq ? 0 : -1;   /* a buffer given back while the host had it */
	case UHP_MSG_PRESENTED:
		if (m->pres.frame_seq > u->seq)
			return -1;
		if (m->pres.status == UHP_PRESENT_DROPPED || m->pres.status == UHP_PRESENT_TIMEOUT_HOST_ERR) {
			u->ndropped++;
			u->full |= m->pres.frame_seq == u->seq;   /* nothing newer is on its way: the picture again */
		}
		return 0;
	}
	return 0;                           /* TICK: the guest's vblank keeps its own clock */
}

/* one packet: 1 handled, 0 none there, -1 end of the connection */
static int packet(struct umdisp_uhp *u)
{
	static const size_t hs = sizeof(struct uhp_msg_hdr);
	uint64_t buf[UHP_MAX_PACKET_BYTES / 8];
	const uint8_t *b = (const uint8_t *)buf;
	union { char buf[CMSG_SPACE(UHP_MAX_PACKET_FDS * sizeof(int))]; struct cmsghdr align; } c;
	struct iovec iov = { buf, sizeof(buf) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = c.buf, .msg_controllen = sizeof(c.buf) };
	int fds[UHP_MAX_PACKET_FDS], rc = -1, acked = u->acked;
	size_t nfds = 0, want = 0, off, len;
	ssize_t n;
	do {
		n = recvmsg(u->cfd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	} while (n < 0 && errno == EINTR);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
		return 0;
	if (n < 0)
		return -1;
	for (struct cmsghdr *h = CMSG_FIRSTHDR(&mh); h; h = CMSG_NXTHDR(&mh, h)) {
		if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS)
			continue;
		const size_t k = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (size_t i = 0; i < k; i++) {
			int fd;
			memcpy(&fd, CMSG_DATA(h) + i * sizeof(int), sizeof(int));
			if (nfds < UHP_MAX_PACKET_FDS)
				fds[nfds++] = fd;
			else
				close(fd);              /* cannot be: the control buffer has no room for more */
		}
	}
	len = (size_t)n;
	if (!len)
		goto out;                       /* EOF (an empty packet is no message either) */
	if (mh.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) {
		bad("a packet of more than %u bytes or %u fds", UHP_MAX_PACKET_BYTES, UHP_MAX_PACKET_FDS);
		goto out;
	}
	/* first all of it is checked, then it is done */
	for (off = 0; off < len;) {
		union umsg m;
		if (len - off < hs)
			goto malformed;
		memcpy(&m.hdr, b + off, hs);
		const uint32_t size = m.hdr.size, def = msg_size(m.hdr.type);
		if (size < hs || size % 8 || size > len - off || m.hdr.reserved0 || m.hdr.reserved1 ||
		    (m.hdr.flags & ~UHP_MSG_F_MUST_UNDERSTAND) || nfds - want < m.hdr.fd_count)
			goto malformed;
		if (def) {
			const uint16_t minor = acked && !u->acked ? 0 : u->peer_minor;
			if (!(m.hdr.flags & UHP_MSG_F_MUST_UNDERSTAND) || size < def)
				goto malformed;
			memcpy(&m, b + off, def);
			if (size > def && (m.hdr.type == UHP_MSG_HELLO_ACK ? m.hello.minor : minor) <= UHP_VERSION_MINOR)
				goto malformed;
			if (msg_check(&m, fds + want, &acked))
				goto malformed;
		} else if (m.hdr.flags & UHP_MSG_F_MUST_UNDERSTAND) {
			goto malformed;
		}
		want += m.hdr.fd_count;
		off += size;
		continue;
malformed:
		bad("bad message at byte %zu of %zu (type %u)", off, len, len - off < hs ? 0u : m.hdr.type);
		goto out;
	}
	if (want != nfds) {
		bad("%zu fds for messages that have %zu", nfds, want);
		goto out;
	}
	rc = 1;
	pthread_mutex_lock(&u->lock);
	for (off = 0, want = 0; off < len && rc > 0;) {
		union umsg m;
		memcpy(&m.hdr, b + off, hs);
		const uint32_t size = m.hdr.size, def = msg_size(m.hdr.type);
		if (def) {
			memcpy(&m, b + off, def);
			if (msg_run(u, &m, fds + want)) {
				bad("message of type %u does not fit the state", m.hdr.type);
				rc = -1;
			}
		}
		want += m.hdr.fd_count;
		off += size;
	}
	pthread_mutex_unlock(&u->lock);
out:
	for (size_t i = 0; i < nfds; i++)
		close(fds[i]);
	return rc;
}

/* ---- the connection (the thread) ---- */

static void conn_start(struct umdisp_uhp *u)
{
	const int fd = accept4(u->lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
	struct ucred cr;
	socklen_t l = sizeof(cr);
	if (fd < 0) {
		if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED) {
			bad("accept: %s", strerror(errno));
			u->due = mono_ns() + RETRY_NS;   /* the host still waits: do not ask without a pause */
		}
		return;
	}
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) || cr.uid != geteuid()) {
		bad("rejected a host with another uid");
		close(fd);
		return;
	}
	fprintf(stderr, "umdisplay: uhp: host connected (pid %d)\n", (int)cr.pid);
	struct uhp_hello m = { .major = UHP_VERSION_MAJOR, .minor = UHP_VERSION_MINOR,
	                       .hello_flags = UHP_HELLO_F_DRAFT | UHP_DRAFT_REV << UHP_HELLO_DRAFT_REV_SHIFT,
	                       .caps = UHP_CAP_MEMFD | UHP_CAP_CURSOR | UHP_CAP_INPUT_RING, .max_displays = 1,
	                       .max_layers = 1, .cursor_max_w = UMDISP_CURSOR_MAX, .cursor_max_h = UMDISP_CURSOR_MAX };
	u->due = mono_ns() + HELLO_NS;
	pthread_mutex_lock(&u->lock);
	u->cfd = fd;
	send_msg(u, &m, UHP_MSG_HELLO, sizeof(m), -1);
	pthread_mutex_unlock(&u->lock);
}

static void conn_end(struct umdisp_uhp *u)
{
	pthread_mutex_lock(&u->lock);
	u->dead = 1;                        /* nothing more is sent, also by a copy that is running */
	next_drop(u, 0);
	cur_drop(u, 0);
	while (u->tx)
		tx_pop(u);
	fprintf(stderr, "umdisplay: uhp: host gone: %llu frames (%llu full, %llu dropped by it), %llu KiB copied, %llu "
	        "input events\n", (unsigned long long)u->seq, (unsigned long long)u->nfull,
	        (unsigned long long)u->ndropped, (unsigned long long)u->nbytes >> 10, (unsigned long long)u->nin);
	close(u->cfd);
	u->cfd = -1;
	u->due = 0;
	u->dead = u->acked = u->added = u->visible = u->full = 0;
	u->peer_minor = 0;
	u->caps = 0;
	u->cfg_serial = u->cfg_last = u->answered = u->req_id = 0;
	u->seq = u->shape = u->nfull = u->nbytes = u->ndropped = 0;
	memset(&u->pos, 0, sizeof(u->pos));
	pthread_mutex_unlock(&u->lock);
	pthread_mutex_lock(&u->in_lock);
	release_all(u);
	pthread_mutex_unlock(&u->in_lock);
	if (u->ring)
		munmap(u->ring, u->ring_len);
	u->ring = NULL;
	if (u->ring_ep >= 0)
		close(u->ring_ep);
	u->ring_ep = -1;
	u->ring_more = 0;
	u->nin = 0;
	__atomic_store_n(&u->in_seq, 0, __ATOMIC_RELAXED);
}

static void *uhp_main(void *arg)
{
	struct umdisp_uhp *u = arg;
	pthread_setname_np(pthread_self(), "umdisp-uhp");
	for (;;) {
		pthread_mutex_lock(&u->lock);
		const int stop = u->stop, dead = u->dead, out = u->tx != NULL;
		pthread_mutex_unlock(&u->lock);
		if (stop || dead) {
			if (u->cfd >= 0)
				conn_end(u);
			if (stop)
				return NULL;
			continue;
		}
		struct timespec ts = { 0 };
		if (u->due) {
			const uint64_t t = mono_ns(), left = u->due > t ? u->due - t : 0;
			if (!left && u->cfd >= 0) {
				bad("no HELLO_ACK in %u s", (unsigned)(HELLO_NS / 1000000000u));
				conn_end(u);
				continue;
			}
			if (!left)
				u->due = 0;
			ts = (struct timespec){ (time_t)(left / 1000000000u), (long)(left % 1000000000u) };
		}
		/* fd -1: not looked at */
		const int sock = u->cfd >= 0 ? u->cfd : u->due ? -1 : u->lfd;
		struct pollfd pf[3] = { { .fd = u->wake, .events = POLLIN },
		                        { .fd = sock, .events = (short)(POLLIN | (out ? POLLOUT : 0)) },
		                        { .fd = u->ring_ep, .events = POLLIN } };
		uint64_t v;
		if (ppoll(pf, 3, u->ring_more || u->due ? &ts : NULL, NULL) < 0)
			continue;
		if (pf[0].revents && read(u->wake, &v, sizeof(v)) < 0 && errno != EAGAIN)
			bad("wake: %s", strerror(errno));
		if (u->cfd < 0) {
			if (pf[1].revents)
				conn_start(u);
			continue;
		}
		int end = 0;
		if (pf[2].revents) {
			struct epoll_event ev;
			end = epoll_wait(u->ring_ep, &ev, 1, 0) < 0 && errno != EINTR;
		}
		if (!end && u->ring && (pf[2].revents || u->ring_more))
			end = ring_drain(u) != 0;
		if (!end && pf[1].revents) {
			int r = 1;
			for (int i = 0; i < 64 && r > 0; i++)
				r = packet(u);
			end = r < 0;
		}
		pthread_mutex_lock(&u->lock);
		if (end) {
			u->dead = 1;
		} else {
			tx_flush(u);
			answer(u);
		}
		pthread_mutex_unlock(&u->lock);
	}
}

/* ---- the display's side ---- */

int umdisp_uhp_connected(struct umdisp_uhp *u)
{
	if (!u)
		return 0;
	pthread_mutex_lock(&u->lock);
	const int r = u->visible && u->serial && !u->dead;
	pthread_mutex_unlock(&u->lock);
	return r;
}

void umdisp_uhp_size(struct umdisp_uhp *u, uint32_t W, uint32_t H)
{
	if (!u)
		return;
	pthread_mutex_lock(&u->lock);
	u->W = W;
	u->H = H;
	pthread_mutex_unlock(&u->lock);
	poke(u);                            /* a CONFIGURE may wait for it, or no longer fit */
}

int umdisp_uhp_plane(struct umdisp_uhp *u, uint32_t cw, uint32_t ch)
{
	pthread_mutex_lock(&u->lock);
	const int r = (u->caps & UHP_CAP_CURSOR) && cw <= u->cur_max_w && ch <= u->cur_max_h;
	pthread_mutex_unlock(&u->lock);
	return r;
}

/* a cursor image in a new sealed memfd: w x h, no padding. -1 on failure. No F_SEAL_WRITE, which the protocol leaves
   to us: Linux up to 6.6 refuses MAP_SHARED of a file that has it, also for reading */
static int shape_fd(const struct umdisp_vnc_src *s)
{
	uint32_t img[UMDISP_CURSOR_MAX * UMDISP_CURSOR_MAX];
	const size_t len = (size_t)s->cw * s->ch * 4;
	const int fd = memfd_create("umdisp-cursor", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0)
		return -1;
	for (uint32_t y = 0; y < s->ch; y++)
		memcpy(img + (size_t)y * s->cw, s->cur + (size_t)y * s->cstride, (size_t)s->cw * 4);
	if (write(fd, img, len) != (ssize_t)len ||
	    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)) {
		close(fd);
		return -1;
	}
	return fd;
}

/* the cursor plane, when it changed (u->lock held, nothing queued). plane 0: display.c draws it */
static void cursor_send(struct umdisp_uhp *u, const struct umdisp_vnc_src *s, int plane)
{
	if (!(u->caps & UHP_CAP_CURSOR))
		return;
	const int on = plane && s->cursor_on && s->cw && s->ch && s->cw <= UMDISP_CURSOR_MAX && s->ch <= UMDISP_CURSOR_MAX;
	if (on && s->cur_hash != u->shape) {
		const int fd = shape_fd(s);
		if (fd < 0)
			return;                     /* again at the next vblank */
		struct uhp_cursor_shape m = { .flags = UHP_CURSOR_F_HAS_MEMFD, .width = s->cw, .height = s->ch,
		                              .hot_x = s->hx, .hot_y = s->hy, .stride = s->cw * 4,
		                              .format = UHP_FOURCC_ARGB8888, .size = (uint64_t)s->cw * s->ch * 4 };
		send_msg(u, &m, UHP_MSG_CURSOR_SHAPE, sizeof(m), fd);
		u->shape = s->cur_hash;
	} else if (!plane && u->shape) {
		struct uhp_cursor_shape m = { .width = 0 };
		send_msg(u, &m, UHP_MSG_CURSOR_SHAPE, sizeof(m), -1);
		u->shape = 0;
	}
	if (!on && !u->pos.visible)
		return;
	struct uhp_cursor_pos m = u->pos;
	memset(&m.hdr, 0, sizeof(m.hdr));
	m.serial = u->serial;
	m.visible = (uint32_t)on;
	if (on) {
		m.x_fp16 = (int32_t)(clamp64((int64_t)s->cx + s->hx, -32768, 32767) * 65536);
		m.y_fp16 = (int32_t)(clamp64((int64_t)s->cy + s->hy, -32768, 32767) * 65536);
	}
	if (memcmp(&m, &u->pos, sizeof(m))) {
		u->pos = m;
		send_msg(u, &m, UHP_MSG_CURSOR_POS, sizeof(m), -1);
	}
}

static uint32_t min32(uint32_t a, uint32_t b)
{
	return a < b ? a : b;
}

int umdisp_uhp_update(struct umdisp_uhp *u, const struct umdisp_vnc_src *s, const struct umdisp_rect *r, uint32_t n,
                      int full, int plane, uint64_t *copied)
{
	int sent = 0;
	pthread_mutex_lock(&u->lock);
	/* the size changed (the new buffers are being asked for), or the socket is full: all stays for the next vblank */
	if (!u->visible || !u->serial || u->dead || u->tx || u->bw != (s->W & ~7u) || u->bh != (s->H & ~1u))
		goto out;
	cursor_send(u, s, plane);
	full |= u->full;
	if ((!n && !full) || u->tx || u->dead)
		goto out;
	/* of the free buffers the one sent last: it lacks the least */
	struct ubuf *b = NULL;
	for (uint32_t i = 0; i < NBUF; i++)
		if (!u->cur[i].seq && (!b || u->cur[i].last > b->last))
			b = &u->cur[i];
	if (!b)
		goto out;
	struct uhp_present m = { .serial = u->serial, .buffer_id = b->id, .frame_seq = u->seq + 1 };
	const uint8_t all = (1u << NBUF) - 1, bit = (uint8_t)(1u << (b - u->cur));
	const uint32_t bw = u->bw, bh = u->bh, ntx = u->tw, nty = u->th;
	if (full) {
		m.flags = UHP_PRESENT_F_FULL;
		memset(u->miss, all, (size_t)ntx * nty);
	}
	int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = 0, y1 = 0;
	for (uint32_t i = 0; i < n && !full; i++) {
		const struct umdisp_rect c = { (int32_t)clamp64(r[i].x0, 0, bw), (int32_t)clamp64(r[i].y0, 0, bh),
		                               (int32_t)clamp64(r[i].x1, 0, bw), (int32_t)clamp64(r[i].y1, 0, bh) };
		if (c.x0 >= c.x1 || c.y0 >= c.y1)
			continue;                   /* in the columns cut off */
		for (uint32_t ty = (uint32_t)c.y0 / UTILE; ty <= (uint32_t)(c.y1 - 1) / UTILE; ty++)
			for (uint32_t tx = (uint32_t)c.x0 / UTILE; tx <= (uint32_t)(c.x1 - 1) / UTILE; tx++)
				u->miss[ty * ntx + tx] |= all;
		if (m.damage_count < UHP_MAX_DAMAGE_RECTS)
			m.damage[m.damage_count] = (struct uhp_rect){ c.x0, c.y0, c.x1 - c.x0, c.y1 - c.y0 };
		m.damage_count++;
		x0 = c.x0 < x0 ? c.x0 : x0;
		y0 = c.y0 < y0 ? c.y0 : y0;
		x1 = c.x1 > x1 ? c.x1 : x1;
		y1 = c.y1 > y1 ? c.y1 : y1;
	}
	if (!full && !m.damage_count) {
		sent = 1;                       /* nothing the host would see */
		goto out;
	}
	if (m.damage_count > UHP_MAX_DAMAGE_RECTS) {   /* more than the message holds: the box around them */
		memset(m.damage, 0, sizeof(m.damage));
		m.damage[0] = (struct uhp_rect){ x0, y0, x1 - x0, y1 - y0 };
		m.damage_count = 1;
	}
	/* fill it, without the lock: the buffer is ours and stays (copy_wait), miss is this thread's until then */
	u->copying = 1;
	u->full = 0;                        /* set again meanwhile (VISIBLE, DROPPED): that is for the next one */
	pthread_mutex_unlock(&u->lock);
	uint64_t nb = 0;
	for (uint32_t ty = 0; ty < nty; ty++) {
		const uint32_t ya = ty * UTILE, yb = min32(ya + UTILE, bh);
		for (uint32_t tx = 0; tx < ntx; tx++) {
			if (!(u->miss[ty * ntx + tx] & bit))
				continue;
			const uint32_t xa = tx * UTILE;
			for (; tx < ntx && (u->miss[ty * ntx + tx] & bit); tx++)
				u->miss[ty * ntx + tx] &= (uint8_t)~bit;
			const uint32_t xb = min32(tx * UTILE, bw);
			for (uint32_t y = ya; y < yb; y++)
				s->row(s->ctx, y, xa, xb - xa, (uint32_t *)(void *)(b->px + (size_t)y * b->stride + (size_t)xa * 4));
			nb += (uint64_t)(xb - xa) * (yb - ya) * 4;
		}
	}
	*copied += nb;
	pthread_mutex_lock(&u->lock);
	u->copying = 0;
	pthread_cond_signal(&u->copied);
	u->nbytes += nb;
	if (!u->dead) {
		m.input_seq = __atomic_load_n(&u->in_seq, __ATOMIC_RELAXED);
		b->seq = b->last = u->seq = m.frame_seq;
		u->nfull += full != 0;
		send_msg(u, &m, UHP_MSG_PRESENT, sizeof(m), -1);
		sent = 1;
	}
out:
	pthread_mutex_unlock(&u->lock);
	return sent;
}

void umdisp_uhp_set_input(struct umdisp_uhp *u, struct umin_dev *in)
{
	if (!u)
		return;
	pthread_mutex_lock(&u->in_lock);
	u->in = in;
	pthread_mutex_unlock(&u->in_lock);
}

/* the directory is the access gate, as for share= and vnc=: ours, 0700 */
static int dir_ok(const char *path)
{
	char dir[sizeof(((struct sockaddr_un *)0)->sun_path)];
	struct stat st;
	snprintf(dir, sizeof(dir), "%s", path);
	char *sl = strrchr(dir, '/');
	if (sl)
		sl[sl == dir] = 0;
	else
		snprintf(dir, sizeof(dir), ".");
	if (stat(dir, &st) || !S_ISDIR(st.st_mode)) {
		bad("socket directory %s is missing", dir);
		return -ENOENT;
	}
	if (st.st_uid != geteuid() || (st.st_mode & 077)) {
		bad("socket directory %s must be owned by uid %u with mode 0700 (is uid %u, %03o)", dir, (unsigned)geteuid(),
		    (unsigned)st.st_uid, (unsigned)(st.st_mode & 0777));
		return -EPERM;
	}
	return 0;
}

int umdisp_uhp_open(const char *path, struct umdisp_uhp **out)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	if (!path || !*path || strlen(path) >= sizeof(sa.sun_path))
		return -EINVAL;
	int err = dir_ok(path);
	if (err)
		return err;
	struct umdisp_uhp *u = calloc(1, sizeof(*u));
	if (!u)
		return -ENOMEM;
	memcpy(sa.sun_path, path, strlen(path) + 1);
	u->cfd = u->ring_ep = -1;
	u->txend = &u->tx;
	pthread_mutex_init(&u->lock, NULL);
	pthread_mutex_init(&u->in_lock, NULL);
	pthread_cond_init(&u->copied, NULL);
	u->wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	u->lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (u->wake < 0 || u->lfd < 0 || bind(u->lfd, (struct sockaddr *)&sa, sizeof(sa)) || chmod(path, 0600) ||
	    listen(u->lfd, 1))
		err = -errno;
	else
		err = -pthread_create(&u->thr, NULL, uhp_main, u);
	if (!err) {
		*out = u;
		return 0;
	}
	if (u->wake >= 0)
		close(u->wake);
	if (u->lfd >= 0)
		close(u->lfd);
	free(u);
	return err;
}

void umdisp_uhp_close(struct umdisp_uhp *u)
{
	if (!u)
		return;
	pthread_mutex_lock(&u->lock);
	u->stop = 1;
	pthread_mutex_unlock(&u->lock);
	poke(u);
	pthread_join(u->thr, NULL);
	close(u->lfd);
	close(u->wake);
	pthread_cond_destroy(&u->copied);
	pthread_mutex_destroy(&u->in_lock);
	pthread_mutex_destroy(&u->lock);
	free(u);
}
