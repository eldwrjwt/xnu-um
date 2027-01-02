/*
 * display0 with picture memory (include/um/picture.h, --display pic=1), host only (no guest, no device program): a
 * memfd stands in for guest RAM, a second one, sealed as the PCI slot makes it, is the picture memory, and a thread of
 * this test plays the device. A raw share client plays the viewer.
 *
 *   setup: the guest is told no display is connected; the device's looking flag follows the viewer (0 without one).
 *   whole frames: the fake device publishes uniform frames as fast as it can, by picture.h's rule; every frame the
 *     viewer gets (picture memfd, read-only) is one colour from edge to edge before it ACKs: no torn frame. The
 *     frame's size is the picture's, not the guest mode's, and so is the pointer's range; a size change follows.
 *   cursor: the device's cursor plane reaches the viewer (size, top-left, hot spot, slot offset in the fd).
 *   wake: the device adds 1 to the eventfd after each frame; the viewer gets the frame in a few ms, not at the next
 *     vblank. A device that makes the eventfd blocking and reads it itself does not stop the frames, and the display
 *     still closes.
 *   bad values: an index past the buffers, sizes of 0 and past the maximum, a stride below the width, not a multiple
 *     of 4 or past the buffer, a wrong format, and bad cursor fields are refused: nothing is shown from them, nothing
 *     crashes, and the next good frame shows again, whole. A cursor being written (odd count) is not taken. A
 *     scanout source with no memory BAR, and unknown source values, show nothing.
 *   scanout: with a memory BAR (a third memfd at an offset, as the slot maps it), a scanout source is shown in place:
 *     the viewer gets the BAR's fd and the picture memory's fd, both read-only; frames name the first for the pixels
 *     (at the BAR offset plus the scanout's) and the second for the cursor; a write to the scanout shows without any
 *     frame from the device; a buffer frame shows again from the second fd when the source says so. A scanout that
 *     does not lie wholly in the BAR, or has a bad size, stride or format, shows nothing.
 *   lat=1: pointer inputs with their send time, each read from input0 and answered by a write to the scanout, give
 *     one sample each of input -> shown.
 *   lookms=2 at 10 Hz: a write after an input is shown within a few ms, sent by a look, not torn. At 640x400,
 *     1920x1080 and 3840x2160 the looks go on for the window after an input and then stop, as many as the CPU cost
 *     of one look (a hash of the whole scanout) allows; that cost is printed.
 *   vbphase=10: with the guest's vblanks published at 20 Hz, the host's vblanks follow at 20 Hz, 10 ms after each, and
 *     writes are shown then, also when a message of the viewer comes in between; ref_on 0 or a period out of range
 *     leaves the host at its own 60 Hz.
 *   frames=1: the device names complete frames in its ring (UMPIC_SRC_SURF), read in place, each answered in the done
 *     ring. No viewer: each frame kept at once, the one before FREE and DROPPED. One at a time: every frame shown
 *     whole, SHOWN, then FREE after the next; the time from the device's done to the viewer's present is printed.
 *     Order: as fast as surfaces come back, the frames' numbers only go up, none torn, at most 2 out. Drop: a frame
 *     waiting behind the one being sent is replaced (DROPPED, never seen), a surface still held is refused. Late: a
 *     viewer that holds a frame past 500 ms makes it LATE. A viewer killed while holding a frame: FREE at once, not
 *     LATE; a second viewer gets the frame kept. A frame in the memory BAR. Bad entries (seq, surface, size, stride,
 *     format, offsets with overflow, memory kind) are refused and never shown. A ring written past its size stays in
 *     step. A device that stops, and one that starts again from seq 1. A source that is no longer frames lets every
 *     frame go; a closed display says frames_on 0.
 *
 * Usage: test_pic OUTDIR
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "umdisplay.h"
#include "umshare.h"

static int fails;
#define CHECK(c, ...) do { \
	if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

#define RAM_BASE 0x80000000ull
#define RAM_SIZE (64ull << 20)
#define SHM_OFF  (40ull << 20)
enum { MODE_W = 1024, MODE_H = 768 };   /* the guest's mode: the picture's size must win over it */
/* lookms: the looks' window after an input (display.c LOOK_FOR_NS), and how long the test watches it */
enum { LOOK_FOR_MS = 250, LOOK_WATCH_MS = 350 };
static uint8_t *ram;
static struct umpic_hdr *pic;
static struct umin_shm *ins;
static struct umin_event *inev;

static void *p2h(void *ctx, uint64_t pa, uint64_t len)
{
	(void)ctx;
	return pa >= RAM_BASE && len <= RAM_SIZE && pa - RAM_BASE <= RAM_SIZE - len ? ram + (pa - RAM_BASE) : NULL;
}
static void noirq(void *ctx) { (void)ctx; }

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
	nanosleep(&ts, NULL);
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- the fake device: picture.h's writer side ---- */
static uint64_t dev_seq;
static int dev_efd = -1;         /* the wake eventfd */
static uint32_t dev_hx, dev_hy;  /* the hot spot dev_cursor writes */

static void dev_wake(void)
{
	uint64_t one = 1;
	if (dev_efd >= 0 && write(dev_efd, &one, sizeof(one)) < 0 && errno != EAGAIN)
		perror("test_pic: eventfd");
}

/* the source fields, under their count */
static void dev_src(uint32_t src, uint64_t off, uint32_t w, uint32_t h, uint32_t stride, uint32_t fmt)
{
	uint32_t s = __atomic_load_n(&pic->src_seq, __ATOMIC_RELAXED);
	__atomic_store_n(&pic->src_seq, s + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	pic->src = src; pic->src_off = off; pic->src_w = w; pic->src_h = h; pic->src_stride = stride;
	pic->src_format = fmt;
	__atomic_store_n(&pic->src_seq, s + 2, __ATOMIC_RELEASE);
	dev_wake();
}

/* the guest's vblanks as a device publishes them, under their count */
static void dev_ref(uint32_t on, uint64_t t, uint64_t period)
{
	uint32_t s = __atomic_load_n(&pic->ref_seq, __ATOMIC_RELAXED);
	__atomic_store_n(&pic->ref_seq, s + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	pic->ref_on = on; pic->ref_time_ns = t; pic->ref_period_ns = period;
	__atomic_store_n(&pic->ref_seq, s + 2, __ATOMIC_RELEASE);
}

/* a buffer neither latest nor hold, filled with one colour where the description allows, described, published */
static void dev_publish(uint32_t w, uint32_t h, uint32_t stride, uint32_t fmt, uint32_t colour)
{
	uint32_t L = __atomic_load_n(&pic->latest, __ATOMIC_SEQ_CST), H = __atomic_load_n(&pic->hold, __ATOMIC_SEQ_CST);
	uint32_t t = 0;
	while (t == L || t == H)
		t++;
	uint8_t *b = (uint8_t *)pic + UMPIC_BUF_OFF + (size_t)t * UMPIC_BUF_SIZE;
	if (w && h && w <= UMPIC_MAX_W && stride >= w * 4 && (uint64_t)stride * h <= UMPIC_BUF_SIZE)
		for (uint32_t y = 0; y < h; y++) {
			uint32_t *row = (uint32_t *)(void *)(b + (size_t)y * stride);
			for (uint32_t x = 0; x < w; x++)
				row[x] = colour;
		}
	pic->buf[t] = (struct umpic_buf){ .width = w, .height = h, .stride = stride, .format = fmt, .seq = ++dev_seq };
	__atomic_store_n(&pic->latest, t, __ATOMIC_SEQ_CST);
	dev_wake();
}

/* the guest drawing into its scanout in the memory BAR */
static void fill_region(uint8_t *p, uint32_t w, uint32_t h, uint32_t stride, uint32_t colour)
{
	for (uint32_t y = 0; y < h; y++) {
		uint32_t *row = (uint32_t *)(void *)(p + (size_t)y * stride);
		for (uint32_t x = 0; x < w; x++)
			row[x] = colour;
	}
}

static void dev_cursor(uint32_t show, uint32_t slot, uint32_t w, uint32_t h, int32_t x, int32_t y, uint32_t gen)
{
	uint32_t s = __atomic_load_n(&pic->cur_seq, __ATOMIC_RELAXED);
	__atomic_store_n(&pic->cur_seq, s + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	pic->cur_show = show; pic->cur_slot = slot; pic->cur_w = w; pic->cur_h = h;
	pic->cur_x = x; pic->cur_y = y; pic->cur_gen = gen; pic->cur_hot_x = dev_hx; pic->cur_hot_y = dev_hy;
	__atomic_store_n(&pic->cur_seq, s + 2, __ATOMIC_RELEASE);
}

static volatile int dev_stop;
static uint32_t dev_w = 640, dev_h = 400;
static uint64_t dev_frames;
static int dev_move;   /* 1: the device also moves its cursor on every frame */

static void *dev_main(void *a)
{
	(void)a;
	uint32_t colour = 0x00100000u;
	int32_t cx = 0;
	while (!dev_stop) {
		if (__atomic_load_n(&dev_move, __ATOMIC_RELAXED)) {
			cx = (cx + 1) % 200;
			dev_cursor(1, 0, 16, 16, 100 + cx, 100, 1);
		}
		uint32_t w = __atomic_load_n(&dev_w, __ATOMIC_RELAXED), h = __atomic_load_n(&dev_h, __ATOMIC_RELAXED);
		colour = (colour + 0x00010307u) & 0x00ffffffu;
		dev_publish(w, h, w * 4 + 64, UMPIC_FMT_XRGB8888, colour | 0x00800000u);   /* a stride with a gap */
		dev_frames++;
		struct timespec ts = { 0, 300000 };
		nanosleep(&ts, NULL);
	}
	return NULL;
}

/* a device that reads the wake eventfd itself, blocking */
static int thief_stop;
static uint64_t thief_reads;

static void *thief_main(void *a)
{
	(void)a;
	while (!__atomic_load_n(&thief_stop, __ATOMIC_ACQUIRE)) {
		uint64_t v;
		if (read(dev_efd, &v, sizeof(v)) == (ssize_t)sizeof(v))
			thief_reads++;
	}
	return NULL;
}

/* ---- input0's ring, read as the guest would ---- */
static int next(struct umin_event *e, int ms)
{
	for (int i = 0; i <= ms; i++) {
		uint32_t head = __atomic_load_n(&ins->head, __ATOMIC_ACQUIRE);
		while (head != ins->tail) {
			*e = inev[ins->tail & (ins->nevents - 1)];
			__atomic_store_n(&ins->tail, ins->tail + 1, __ATOMIC_RELEASE);
			if (e->type != UMIN_EV_SYNC)
				return 0;
		}
		msleep(1);
	}
	return -1;
}

/* ---- the raw viewer ---- */
static int vfd = -1, vfd2 = -1;   /* the fds of the HELLO: the first, and the second (UMSHARE_HELLO_FD2) or -1 */
static uint8_t *vbase, *vbase2;
static uint64_t vsize, vsize2;
static int ack_ms;   /* the viewer's ACK delay */
static int no_ack;   /* 1: the viewer reads frames and never ACKs them */

static int raw_connect(const char *sock, struct umshare_hello *hl)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	size_t n = strlen(sock);
	if (n >= sizeof(sa.sun_path))
		return -1;
	memcpy(sa.sun_path, sock, n + 1);
	int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (s < 0 || connect(s, (struct sockaddr *)&sa, sizeof(sa)))
		return -1;
	union { char buf[CMSG_SPACE(2 * sizeof(int))]; struct cmsghdr align; } u;
	struct iovec iov = { hl, sizeof(*hl) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
	struct pollfd pf = { .fd = s, .events = POLLIN };
	if (poll(&pf, 1, 3000) != 1 || recvmsg(s, &mh, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof(*hl)) {
		close(s);
		return -1;
	}
	vfd = vfd2 = -1;
	struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
	if (c && c->cmsg_type == SCM_RIGHTS) {
		const size_t nfd = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		int fds[2] = { -1, -1 };
		memcpy(fds, CMSG_DATA(c), (nfd < 2 ? nfd : 2) * sizeof(int));
		vfd = fds[0];
		vfd2 = fds[1];
	}
	return s;
}

/* maps the HELLO's fds read-only: 0, or -1 when one does not map */
static int raw_map(const struct umshare_hello *hl)
{
	vsize = hl->fd_size;
	vbase = vfd >= 0 ? mmap(NULL, vsize, PROT_READ, MAP_SHARED, vfd, 0) : MAP_FAILED;
	vsize2 = vfd2 >= 0 ? hl->fd2_size : 0;
	vbase2 = vsize2 ? mmap(NULL, vsize2, PROT_READ, MAP_SHARED, vfd2, 0) : NULL;
	return vbase == MAP_FAILED || vbase2 == MAP_FAILED ? -1 : 0;
}

static void raw_unmap(void)
{
	if (vbase && vbase != MAP_FAILED)
		munmap(vbase, vsize);
	if (vbase2 && vbase2 != MAP_FAILED)
		munmap(vbase2, vsize2);
	if (vfd >= 0)
		close(vfd);
	if (vfd2 >= 0)
		close(vfd2);
	vbase = vbase2 = NULL;
	vfd = vfd2 = -1;
}

/* the next frame within ms, checked whole before its ACK: 0 got one, -1 none. *bad: 1 when its pixels are not one
   colour, or it points outside the fd */
static int raw_frame(int s, struct umshare_frame *f, int ms, int *bad, uint32_t *colour)
{
	static union { struct umshare_frame f; uint8_t raw[sizeof(struct umshare_frame) + 64 * 1024]; } m;
	struct pollfd pf = { .fd = s, .events = POLLIN };
	if (poll(&pf, 1, ms) != 1)
		return -1;
	ssize_t n = recv(s, &m, sizeof(m), 0);
	if (n < (ssize_t)sizeof(m.f) || m.f.type != UMSHARE_FRAME)
		return -1;
	*f = m.f;
	*bad = 0;
	*colour = 0;
	const uint8_t *base = f->px_fd == 0 ? vbase : f->px_fd == 1 ? vbase2 : NULL;
	const uint64_t size = f->px_fd == 0 ? vsize : f->px_fd == 1 ? vsize2 : 0;
	if (!base || f->px_off == UMSHARE_NO_PIXELS || f->px_off > size ||
	    (uint64_t)f->stride * f->src_h > size - f->px_off || f->src_w * 4 > f->stride) {
		*bad = 1;
	} else {
		const uint8_t *b = base + f->px_off;
		uint32_t v = *(const uint32_t *)(const void *)b;
		*colour = v;
		for (uint32_t y = 0; y < f->src_h && !*bad; y++) {
			const uint32_t *row = (const uint32_t *)(const void *)(b + (size_t)y * f->stride);
			for (uint32_t x = 0; x < f->src_w; x++)
				if (row[x] != v) {
					*bad = 1;
					break;
				}
		}
	}
	if (no_ack)
		return 0;
	if (ack_ms)
		msleep(ack_ms);
	struct umshare_ack a = { .type = UMSHARE_ACK, .seq = f->seq, .done_ns = now_ns() };
	send(s, &a, sizeof(a), MSG_NOSIGNAL);
	return 0;
}

/* the viewer's SHOWN for its frame seq: its present returned at t */
static void raw_shown(int s, uint64_t seq, uint64_t t)
{
	struct umshare_shown m = { .type = UMSHARE_SHOWN, .seq = seq, .present_ns = t, .period_ns = 16666667ull };
	send(s, &m, sizeof(m), MSG_NOSIGNAL);
}

/* ---- frames (picture.h UMPIC_SRC_SURF): the fake device's side. Its surfaces are in the picture memory's first
   buffer, 1 MiB apart; a frame's colour is 0x00300000 + its seq ---- */
enum { FS_W = 320, FS_H = 200, FS_ST = FS_W * 4 + 64, FS_MAXSEQ = 4096 };
#define FS_K    0xffffffffu                /* bad entries below: a surface that is the device's ... */
#define FS_KOFF (~0ull)                    /* ... and its offset */
static uint64_t fs_seq;                    /* entries written */
static uint32_t fs_done;                   /* done entries read */
static uint64_t fs_owner[UMPIC_NSURF];     /* the frame that has surface k out, 0: the device's */
static uint32_t fd_flags[FS_MAXSEQ];       /* the done flags of each frame, together */
static uint64_t fd_present[FS_MAXSEQ], fd_done_ns[FS_MAXSEQ];
static uint32_t fd_odd;                    /* done entries naming no frame written */

static uint64_t fs_off(uint32_t k)
{
	return UMPIC_BUF_OFF + (uint64_t)k * (1u << 20);
}

static uint32_t fs_colour(uint64_t seq)
{
	return 0x00300000u + (uint32_t)seq;
}

/* one entry as given (the ring slot, then frm_head, release; then the wake) */
static void fs_entry(uint64_t seq, uint32_t surface, uint64_t off, uint32_t w, uint32_t h, uint32_t st, uint32_t fmt,
                     uint32_t mem)
{
	struct umpic_frame *e = &pic->frm[(fs_seq++) % UMPIC_NFRM];
	const uint64_t t = now_ns();
	*e = (struct umpic_frame){ .seq = seq, .off = off, .surface = surface, .width = w, .height = h, .stride = st,
	                           .format = fmt, .mem = mem, .done_ns = t };
	if (seq < FS_MAXSEQ)
		fd_done_ns[seq] = t;
	__atomic_store_n(&pic->frm_head, (uint32_t)fs_seq, __ATOMIC_RELEASE);
	dev_wake();
}

/* the host's done entries since the last call: flags noted, surfaces given back */
static void fs_poll(void)
{
	uint32_t head = __atomic_load_n(&pic->done_head, __ATOMIC_ACQUIRE);
	if (head - fs_done > UMPIC_NDONE)
		fs_done = head - UMPIC_NDONE;
	for (; fs_done != head; fs_done++) {
		const struct umpic_done o = pic->done[fs_done % UMPIC_NDONE];
		if (!o.seq || o.seq > fs_seq || o.seq >= FS_MAXSEQ) {
			fd_odd++;
			continue;
		}
		fd_flags[o.seq] |= o.flags;
		if (o.flags & UMPIC_DONE_SHOWN)
			fd_present[o.seq] = o.present_ns;
		if ((o.flags & (UMPIC_DONE_FREE | UMPIC_DONE_BAD)) && o.surface < UMPIC_NSURF && fs_owner[o.surface] == o.seq)
			fs_owner[o.surface] = 0;
	}
}

/* frames out: surfaces not given back */
static int fs_out(void)
{
	int n = 0;
	for (uint32_t k = 0; k < UMPIC_NSURF; k++)
		n += fs_owner[k] != 0;
	return n;
}

/* a good frame on a surface that is the device's, in its colour: its seq, or 0 with none free */
static uint64_t fs_frame(void)
{
	fs_poll();
	for (uint32_t k = 0; k < UMPIC_NSURF; k++) {
		if (fs_owner[k])
			continue;
		const uint64_t seq = fs_seq + 1;
		fill_region((uint8_t *)pic + fs_off(k), FS_W, FS_H, FS_ST, fs_colour(seq));
		fs_owner[k] = seq;
		fs_entry(seq, k, fs_off(k), FS_W, FS_H, FS_ST, UMPIC_FMT_XRGB8888, UMPIC_MEM_PIC);
		return seq;
	}
	return 0;
}

/* until the frame has all of the flags, within ms */
static int fs_wait(uint64_t seq, uint32_t flags, int ms)
{
	for (int t = 0; t <= ms; t += 2) {
		fs_poll();
		if (seq < FS_MAXSEQ && (fd_flags[seq] & flags) == flags)
			return 1;
		msleep(2);
	}
	return 0;
}

/* the viewer's frames until one in colour want (within ms): 1 got it. *seen_bad: frames torn or outside the fd;
   *seen (or NULL): bit i for each frame base + i (i < 64) seen on the way */
static int fs_view(int s, uint32_t want, int ms, int *seen_bad, uint64_t base, uint64_t *seen,
                   struct umshare_frame *got)
{
	struct umshare_frame f;
	int bad = 0;
	uint32_t col = 0;
	const uint64_t end = now_ns() + (uint64_t)ms * 1000000ull;
	while (now_ns() < end) {
		if (raw_frame(s, &f, 20, &bad, &col) != 0)
			continue;
		*seen_bad += bad;
		const uint64_t q = (uint64_t)(col - 0x00300000u);
		if (seen && q >= base && q - base < 64)
			*seen |= 1ull << (q - base);
		if (col == want) {
			if (got)
				*got = f;
			return 1;
		}
	}
	return 0;
}

/* the eventfd's count read (non-blocking): the wakes the host gave since the last read */
static uint64_t fs_wakes(int efd)
{
	uint64_t v = 0;
	return read(efd, &v, sizeof(v)) == (ssize_t)sizeof(v) ? v : 0;
}

/* the surface frame seq has out, or UMPIC_NSURF */
static uint32_t fs_surface(uint64_t seq)
{
	for (uint32_t k = 0; k < UMPIC_NSURF; k++)
		if (fs_owner[k] == seq)
			return k;
	return UMPIC_NSURF;
}

/* a surface that is the device's, or UMPIC_NSURF */
static uint32_t fs_free(void)
{
	fs_poll();
	return fs_surface(0);
}

/* the viewer takes (and ACKs) every frame until none came for 100 ms: how many torn */
static int fs_drain(int s)
{
	struct umshare_frame f;
	int bad = 0, nbad = 0;
	uint32_t col;
	while (raw_frame(s, &f, 100, &bad, &col) == 0)
		nbad += bad;
	return nbad;
}

static void raw_pointer(int s, int32_t x, int32_t y)
{
	struct umshare_input m = { .type = UMSHARE_INPUT, .kind = UMSHARE_IN_POINTER, .x = x, .y = y };
	send(s, &m, sizeof(m), MSG_NOSIGNAL);
}

/* the same with its send time (UMSHARE_HELLO_INTIME) */
static void raw_pointer_t(int s, int32_t x, int32_t y)
{
	struct umshare_input_t m = { .in = { .type = UMSHARE_INPUT, .kind = UMSHARE_IN_POINTER, .x = x, .y = y },
	                             .send_ns = now_ns() };
	send(s, &m, sizeof(m), MSG_NOSIGNAL);
}

static int cmp_u64(const void *a, const void *b)
{
	const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

/* the host's grid, watched for ms: the median time from one vblank to the next, in ms (-1: fewer than 3). A rate
   is not the grid: a vblank that wakes half a period late leaves out the ones it missed, so a busy CPU lowers the
   rate while the grid stays */
static double vbl_spacing(const struct umdisp_shm *s, int ms)
{
	uint64_t gap[256];
	int n = 0;
	uint64_t c = __atomic_load_n(&s->vblank_count, __ATOMIC_ACQUIRE), tc = 0;
	const uint64_t t0 = now_ns();
	while (now_ns() - t0 < (uint64_t)ms * 1000000ull && n < 256) {
		const uint64_t c2 = __atomic_load_n(&s->vblank_count, __ATOMIC_ACQUIRE);
		if (c2 != c) {
			const uint64_t t = now_ns();
			if (tc && c2 == c + 1)
				gap[n++] = t - tc;
			c = c2;
			tc = t;
		}
		struct timespec ts = { 0, 250000 };
		nanosleep(&ts, NULL);
	}
	if (n < 3)
		return -1;
	qsort(gap, (size_t)n, sizeof(gap[0]), cmp_u64);
	return (double)gap[n / 2] / 1e6;
}

/* frames for ms, the last one kept in *last: how many came */
static int drain(int s, int ms, struct umshare_frame *last, int *nbad)
{
	int n = 0, bad = 0;
	uint32_t col;
	struct umshare_frame f;
	for (int t = 0; t < ms; t += 20) {
		while (raw_frame(s, &f, 20, &bad, &col) == 0) {
			n++;
			*nbad += bad;
			*last = f;
		}
	}
	return n;
}

static uint32_t looking(void)
{
	return __atomic_load_n(&pic->looking, __ATOMIC_ACQUIRE);
}

static int wait_looking(uint32_t want, int ms)
{
	for (int t = 0; t < ms; t += 10) {
		if (looking() == want)
			return 1;
		msleep(10);
	}
	return looking() == want;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: test_pic OUTDIR\n");
		return 2;
	}
	const char *out = argv[1];
	int fd = memfd_create("test-ram", 0);
	if (fd < 0 || ftruncate(fd, (off_t)RAM_SIZE))
		return 2;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	/* the picture memory as the slot makes it (host/dev/pci/umpci_host.c pic_create) */
	int pfd = memfd_create("test-pic", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (ram == MAP_FAILED || pfd < 0 || ftruncate(pfd, (off_t)UMPIC_SIZE) ||
	    fcntl(pfd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL))
		return 2;
	pic = mmap(NULL, UMPIC_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, pfd, 0);
	if (pic == MAP_FAILED)
		return 2;
	*pic = (struct umpic_hdr){ .magic = UMPIC_MAGIC, .version = UMPIC_VERSION, .size = UMPIC_SIZE, .nbuf = UMPIC_NBUF,
		.max_w = UMPIC_MAX_W, .max_h = UMPIC_MAX_H, .cursor_max = UMPIC_CURSOR_MAX, .buf_off = UMPIC_BUF_OFF,
		.buf_size = UMPIC_BUF_SIZE, .cursor_off = UMPIC_CURSOR_OFF, .cursor_size = UMPIC_CURSOR_SIZE,
		.hold = UMPIC_NONE, .latest = UMPIC_NONE };
	dev_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);   /* as the slot makes it: the host reads, the device adds */
	if (dev_efd < 0)
		return 2;
	dev_hx = 3;
	dev_hy = 5;
	dev_src(UMPIC_SRC_BUF, 0, 0, 0, 0, 0);   /* the device shows presented frames (no memory BAR here) */
	char run[256], sock[300], sock2[300];
	mkdir(out, 0755);
	snprintf(run, sizeof(run), "%s/pic-XXXXXX", out);
	if (!mkdtemp(run))
		return 2;
	snprintf(sock, sizeof(sock), "%s/p.sock", run);
	snprintf(sock2, sizeof(sock2), "%s/r.sock", run);

	uint64_t isz = umin_shm_size(256);
	void *ibuf = calloc(1, isz);
	struct umdev_env ie = { .shm = ibuf, .shm_size = isz, .raise_irq = noirq, .ram_fd = -1 };
	struct umin_dev *in = NULL;
	CHECK(umin_create(&ie, 256, 1, &in) == 0, "umin_create");
	if (!in)
		return 1;
	ins = ibuf;
	inev = (struct umin_event *)(void *)((uint8_t *)ibuf + ins->ev_offset);

	struct umdisp_config dc;
	memset(&dc, 0, sizeof(dc));
	dc.nmodes = 1;
	dc.modes[0] = (struct umdisp_mode){ MODE_W, MODE_H, 60000, UMDISP_MODE_PREFERRED };
	dc.vsync_thread = 1;
	dc.share_path = sock;
	dc.input = in;
	dc.pic_map = pic;
	dc.pic_fd = pfd;
	dc.pic_efd = dev_efd;
	uint64_t dsz = umdisp_shm_size(&dc);
	struct umdev_env de = { .shm = ram + SHM_OFF, .shm_size = dsz, .shm_pa = RAM_BASE + SHM_OFF, .pa_to_hva = p2h,
	                        .ram_fd = fd, .ram_phys_base = RAM_BASE, .ram_size = RAM_SIZE, .raise_irq = noirq };
	struct umdisp_dev *d = NULL;
	CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create");
	if (!d)
		return 1;
	struct umdisp_shm *s = (struct umdisp_shm *)(ram + SHM_OFF);

	/* ---------------- setup ---------------- */
	CHECK(s->connected == 0, "the guest framebuffer must be reported disconnected (connected %u)", s->connected);
	CHECK(!(s->host_flags & UMDISP_HOST_RESIZE), "resize must be off with the picture memory");
	msleep(100);
	CHECK(looking() == 0, "looking %u with no viewer", looking());
	struct umshare_hello hl;
	int c1 = raw_connect(sock, &hl);
	CHECK(c1 >= 0 && vfd >= 0, "connect");
	if (c1 < 0 || vfd < 0)
		return 1;
	CHECK(hl.version == UMSHARE_VERSION && hl.fd_size == UMPIC_SIZE && !(hl.flags & UMSHARE_HELLO_FD2) &&
	      hl.fd2_size == 0 && vfd2 < 0, "hello: version %u fd_size %llu flags %#x fd2 %llu, want %u, %llu, one fd",
	      hl.version, (unsigned long long)hl.fd_size, hl.flags, (unsigned long long)hl.fd2_size, UMSHARE_VERSION,
	      (unsigned long long)UMPIC_SIZE);
	CHECK(!(hl.flags & UMSHARE_HELLO_RW) && (fcntl(vfd, F_GETFL) & O_ACCMODE) == O_RDONLY,
	      "the viewer's picture fd must be read-only");
	CHECK(raw_map(&hl) == 0, "mmap the viewer's fd");
	if (vbase == MAP_FAILED)
		return 1;
	CHECK(mmap(NULL, vsize, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, 0) == MAP_FAILED, "the viewer's fd maps writable");
	CHECK(wait_looking(1, 1000), "looking %u with a viewer", looking());
	printf("setup: guest framebuffer disconnected, resize off, viewer fd read-only (%llu MiB), looking follows the "
	       "viewer\n", (unsigned long long)(vsize >> 20));

	/* ---------------- whole frames ---------------- */
	struct umshare_frame f = { 0 };
	int bad = 0, nbad = 0, n = 0;
	uint32_t col = 0;
	CHECK(raw_frame(c1, &f, 300, &bad, &col) != 0, "a frame before the device's first one");
	memset(pic->cursor_off + (uint8_t *)pic, 0xff, UMPIC_CURSOR_SIZE);    /* slot 0: white */
	dev_cursor(1, 0, 16, 16, 100, 100, 1);
	pthread_t dt;
	CHECK(pthread_create(&dt, NULL, dev_main, NULL) == 0, "device thread");
	uint32_t colours = 0, last_col = 0;
	for (int k = 0; k < 3000 && n < 200; k++) {
		if (raw_frame(c1, &f, 50, &bad, &col) != 0)
			continue;
		n++;
		nbad += bad;
		if (bad)
			printf("torn or bad frame %llu: px_off %#llx %ux%u stride %u\n", (unsigned long long)f.seq,
			       (unsigned long long)f.px_off, f.src_w, f.src_h, f.stride);
		colours += col != last_col;
		last_col = col;
	}
	CHECK(n >= 200, "only %d frames in 150 s", n);
	CHECK(nbad == 0, "%d of %d frames torn or outside the fd", nbad, n);
	CHECK(colours > 50, "only %u colour changes in %d frames: the picture does not follow the device", colours, n);
	CHECK(f.width == 640 && f.height == 400 && f.src_w == 640 && f.src_h == 400 && f.stride == 640 * 4 + 64,
	      "frame %ux%u src %ux%u stride %u, want the picture's 640x400, stride 2624", f.width, f.height, f.src_w,
	      f.src_h, f.stride);
	CHECK(f.cursor_enable == 1 && f.cursor_w == 16 && f.cursor_h == 16 && f.cursor_x == 100 && f.cursor_y == 100 &&
	      f.cursor_off == UMPIC_CURSOR_OFF && f.cursor_hot_x == 3 && f.cursor_hot_y == 5, "cursor: on %u %ux%u at "
	      "(%d,%d) hot (%u,%u) off %#llx", f.cursor_enable, f.cursor_w, f.cursor_h, f.cursor_x, f.cursor_y,
	      f.cursor_hot_x, f.cursor_hot_y, (unsigned long long)f.cursor_off);
	CHECK(f.px_fd == 0 && f.cursor_fd == 0, "one fd: px_fd %u cursor_fd %u, want 0 and 0", f.px_fd, f.cursor_fd);
	raw_pointer(c1, 5000, 6000);
	struct umin_event e;
	int r = next(&e, 2000);
	CHECK(r == 0 && e.type == UMIN_EV_ABS && e.x == 639 && e.y == 399, "pointer clamped to the picture: %s (%d,%d)",
	      r ? "nothing" : "", r ? 0 : e.x, r ? 0 : e.y);
	CHECK(ins->abs_width == 640 && ins->abs_height == 400, "input0 range %ux%u, want the picture's 640x400",
	      ins->abs_width, ins->abs_height);
	/* a size change */
	__atomic_store_n(&dev_w, 800, __ATOMIC_RELAXED);
	__atomic_store_n(&dev_h, 500, __ATOMIC_RELAXED);
	int m = 0;
	for (int k = 0; k < 100 && m < 20; k++) {
		if (raw_frame(c1, &f, 50, &bad, &col) != 0)
			continue;
		nbad += bad;
		m += f.src_w == 800;
	}
	CHECK(m >= 20 && f.width == 800 && f.height == 500, "after the size change: frame %ux%u", f.width, f.height);
	raw_pointer(c1, 5000, 6000);
	r = next(&e, 2000);
	CHECK(r == 0 && e.x == 799 && e.y == 499, "pointer after the size change: (%d,%d)", r ? 0 : e.x, r ? 0 : e.y);
	/* a slow viewer (ACK after 20 ms) and a cursor that moves all the time: new buffers must keep coming, not
	   cursor-only frames from the one held */
	ack_ms = 20;
	__atomic_store_n(&dev_move, 1, __ATOMIC_RELAXED);
	int sn = 0, sbad = 0;
	uint32_t scol = 0, slast = 0;
	for (int k = 0; k < 40; k++)
		if (raw_frame(c1, &f, 50, &bad, &col) == 0) {
			sn++;
			sbad += bad;
			scol += col != slast;
			slast = col;
		}
	__atomic_store_n(&dev_move, 0, __ATOMIC_RELAXED);
	ack_ms = 0;
	nbad += sbad;
	CHECK(sn >= 10 && scol * 2 >= (uint32_t)sn, "slow viewer with a moving cursor: %d frames, only %u colour "
	      "changes: the picture froze on the held buffer", sn, scol);
	printf("slow viewer: %d frames, %u colour changes while the cursor moved\n", sn, scol);
	dev_stop = 1;
	pthread_join(dt, NULL);
	CHECK(nbad == 0, "%d torn frames", nbad);
	printf("whole frames: %d frames of %llu published, %u colour changes, none torn; size, stride, cursor and "
	       "pointer range follow the picture, also after a size change\n", n + m, (unsigned long long)dev_frames,
	       colours);

	/* ---------------- wake ---------------- */
	struct umshare_frame lf = { 0 };
	dev_publish(320, 200, 320 * 4, UMPIC_FMT_XRGB8888, 0x00010101u);   /* the size first: a size change waits for
	                                                                      the vblank */
	drain(c1, 300, &lf, &nbad);
	enum { NWAKE = 21 };
	uint64_t wl[NWAKE];
	int nw = 0;
	for (int i = 0; i < NWAKE; i++) {
		msleep(7 + i % 5);                       /* anywhere between two vblanks */
		const uint32_t want = 0x00400000u + (uint32_t)i;
		uint64_t t0 = now_ns();
		dev_publish(320, 200, 320 * 4, UMPIC_FMT_XRGB8888, want);
		for (int k = 0; k < 50; k++)
			if (raw_frame(c1, &f, 20, &bad, &col) == 0 && col == want) {
				wl[nw++] = now_ns() - t0;
				break;
			}
	}
	for (int i = 1; i < nw; i++)                 /* insertion sort: a handful */
		for (int j = i; j > 0 && wl[j - 1] > wl[j]; j--) {
			uint64_t t = wl[j];
			wl[j] = wl[j - 1];
			wl[j - 1] = t;
		}
	CHECK(nw == NWAKE, "wake: only %d of %d frames came", nw, NWAKE);
	CHECK(nw && wl[nw / 2] < 5000000ull, "wake: median publish -> frame %llu us, want under 5 ms (the vblank alone "
	      "gives about 8 ms)", nw ? (unsigned long long)(wl[nw / 2] / 1000) : 0ull);
	if (nw)
		printf("wake: publish -> frame at the viewer: median %llu us, max %llu us (%d frames)\n",
		       (unsigned long long)(wl[nw / 2] / 1000), (unsigned long long)(wl[nw - 1] / 1000), nw);

	/* ---------------- bad values ---------------- */
	drain(c1, 300, &lf, &nbad);
	struct badd { const char *what; uint32_t w, h, stride, fmt; } bd[] = {
		{ "width 0", 0, 100, 400, UMPIC_FMT_XRGB8888 },
		{ "height 0", 100, 0, 400, UMPIC_FMT_XRGB8888 },
		{ "width 3841", 3841, 100, 3841 * 4, UMPIC_FMT_XRGB8888 },
		{ "height 2161", 100, 2161, 400, UMPIC_FMT_XRGB8888 },
		{ "stride below the width", 100, 100, 396, UMPIC_FMT_XRGB8888 },
		{ "stride not a multiple of 4", 100, 100, 402, UMPIC_FMT_XRGB8888 },
		{ "stride past the buffer", 3840, 2160, 3840 * 4 + 4, UMPIC_FMT_XRGB8888 },
		{ "stride huge", 100, 100, 0xfffffff0u, UMPIC_FMT_XRGB8888 },
		{ "format 2", 100, 100, 400, 2 },
		{ "format 0", 100, 100, 400, 0 },
	};
	for (size_t i = 0; i < sizeof(bd) / sizeof(bd[0]); i++) {
		dev_publish(bd[i].w, bd[i].h, bd[i].stride, bd[i].fmt, 0x00ff0000u);
		int got = drain(c1, 200, &lf, &nbad);
		CHECK(got == 0, "%s: %d frames shown from it", bd[i].what, got);
		dev_publish(320, 200, 320 * 4, UMPIC_FMT_XRGB8888, 0x0000ff00u + (uint32_t)i);
		got = 0;
		for (int k = 0; k < 40 && !got; k++)
			if (raw_frame(c1, &f, 50, &bad, &col) == 0 && f.src_w == 320) {
				got = 1;
				CHECK(!bad && col == 0x0000ff00u + (uint32_t)i, "%s: the good frame after it: bad %d colour %#x",
				      bd[i].what, bad, col);
			}
		CHECK(got, "%s: the good frame after it never came", bd[i].what);
	}
	__atomic_store_n(&pic->latest, 7u, __ATOMIC_SEQ_CST);
	CHECK(drain(c1, 200, &lf, &nbad) == 0, "latest 7: frames shown");
	__atomic_store_n(&pic->latest, 0xffffffffu, __ATOMIC_SEQ_CST);
	CHECK(drain(c1, 200, &lf, &nbad) == 0, "latest 0xffffffff: frames shown");
	__atomic_store_n(&pic->latest, UMPIC_NONE, __ATOMIC_SEQ_CST);
	dev_publish(320, 200, 320 * 4, UMPIC_FMT_XRGB8888, 0x00123456u);
	CHECK(drain(c1, 300, &lf, &nbad) >= 1 && lf.src_w == 320, "a good frame after bad indexes");
	printf("bad frames: %zu kinds of description and two indexes refused, each followed by a good frame shown whole\n",
	       sizeof(bd) / sizeof(bd[0]));

	/* bad cursors: each hides the cursor; a good one shows it again */
	struct badc { const char *what; uint32_t show, slot, w, h; int32_t x, y; } bc[] = {
		{ "show 2", 2, 0, 16, 16, 10, 10 },
		{ "slot 2", 1, 2, 16, 16, 10, 10 },
		{ "width 65", 1, 0, 65, 16, 10, 10 },
		{ "height 0", 1, 0, 16, 0, 10, 10 },
		{ "x -65", 1, 0, 16, 16, -65, 10 },
		{ "y far below", 1, 0, 16, 16, 10, 100000 },
	};
	uint32_t gen = 10;
	for (size_t i = 0; i < sizeof(bc) / sizeof(bc[0]); i++) {
		dev_cursor(bc[i].show, bc[i].slot, bc[i].w, bc[i].h, bc[i].x, bc[i].y, ++gen);
		drain(c1, 200, &lf, &nbad);
		CHECK(lf.cursor_enable == 0, "%s: cursor shown (%ux%u at %d,%d)", bc[i].what, lf.cursor_w, lf.cursor_h,
		      lf.cursor_x, lf.cursor_y);
		dev_cursor(1, 1, 8, 8, 20, 30, ++gen);
		drain(c1, 200, &lf, &nbad);
		CHECK(lf.cursor_enable == 1 && lf.cursor_w == 8 && lf.cursor_x == 20 && lf.cursor_y == 30 &&
		      lf.cursor_off == UMPIC_CURSOR_OFF + UMPIC_CURSOR_SIZE, "%s: the good cursor after it: on %u %ux%u at "
		      "(%d,%d) off %#llx", bc[i].what, lf.cursor_enable, lf.cursor_w, lf.cursor_h, lf.cursor_x, lf.cursor_y,
		      (unsigned long long)lf.cursor_off);
	}
	/* a cursor being written: its fields are not taken while the count is odd */
	uint32_t cs = pic->cur_seq;
	__atomic_store_n(&pic->cur_seq, cs + 1, __ATOMIC_RELEASE);
	pic->cur_w = 12;
	pic->cur_x = 300;
	drain(c1, 200, &lf, &nbad);
	CHECK(lf.cursor_w == 8 && lf.cursor_x == 20, "a cursor being written was taken (%ux at %d)", lf.cursor_w,
	      lf.cursor_x);
	__atomic_store_n(&pic->cur_seq, cs + 2, __ATOMIC_RELEASE);
	drain(c1, 200, &lf, &nbad);
	CHECK(lf.cursor_w == 12 && lf.cursor_x == 300, "the cursor once written: %u wide at %d", lf.cursor_w, lf.cursor_x);
	CHECK(nbad == 0, "%d frames torn or outside the fd in the bad-value part", nbad);
	dev_hx = 20;                                 /* outside the 8-wide image: the top-left */
	dev_cursor(1, 1, 8, 8, 20, 30, ++gen);
	drain(c1, 200, &lf, &nbad);
	CHECK(lf.cursor_enable == 1 && lf.cursor_hot_x == 0 && lf.cursor_hot_y == 5, "a hot spot outside the image: "
	      "(%u,%u), want (0,5)", lf.cursor_hot_x, lf.cursor_hot_y);
	dev_hx = 3;
	printf("bad cursors: %zu kinds refused (cursor hidden), a cursor being written not taken, a hot spot outside "
	       "the image taken as its top-left\n", sizeof(bc) / sizeof(bc[0]));

	/* bad sources, here with no memory BAR: each shows nothing, even a good buffer; the buffer source again shows */
	struct bads { const char *what; uint32_t src; } bs[] = {
		{ "none", UMPIC_SRC_NONE },
		{ "a scanout with no memory BAR", UMPIC_SRC_REGION },
		{ "source 3", 3 },
		{ "source 0xffffffff", 0xffffffffu },
	};
	for (size_t i = 0; i < sizeof(bs) / sizeof(bs[0]); i++) {
		dev_src(bs[i].src, 0, 320, 200, 320 * 4, UMPIC_FMT_XRGB8888);
		drain(c1, 100, &lf, &nbad);
		dev_publish(320, 200, 320 * 4, UMPIC_FMT_XRGB8888, 0x00200000u + (uint32_t)i);
		int got = drain(c1, 200, &lf, &nbad);
		CHECK(got == 0, "source %s: %d frames shown", bs[i].what, got);
		dev_src(UMPIC_SRC_BUF, 0, 0, 0, 0, 0);
		got = 0;
		for (int k = 0; k < 40 && !got; k++)
			if (raw_frame(c1, &f, 50, &bad, &col) == 0) {
				got = 1;
				CHECK(!bad && col == 0x00200000u + (uint32_t)i && f.px_fd == 0, "source %s: the buffer after it: "
				      "bad %d colour %#x px_fd %u", bs[i].what, bad, col, f.px_fd);
			}
		CHECK(got, "source %s: no frame once the source is the buffers again", bs[i].what);
	}
	printf("bad sources: %zu refused or empty, each followed by the buffers shown again\n", sizeof(bs) / sizeof(bs[0]));

	/* a device that turns the shared eventfd blocking and reads it itself: the host must never wait on it */
	int fl = fcntl(dev_efd, F_GETFL);
	CHECK(fl >= 0 && fcntl(dev_efd, F_SETFL, fl & ~O_NONBLOCK) == 0, "clear O_NONBLOCK on the eventfd");
	pthread_t tt;
	CHECK(pthread_create(&tt, NULL, thief_main, NULL) == 0, "eventfd reader thread");
	enum { NTHIEF = 50 };
	int tn = 0;
	for (int i = 0; i < NTHIEF; i++) {
		const uint32_t want = 0x00500000u + (uint32_t)i;
		dev_publish(320, 200, 320 * 4, UMPIC_FMT_XRGB8888, want);
		for (int k = 0; k < 25; k++)
			if (raw_frame(c1, &f, 20, &bad, &col) == 0 && col == want) {
				tn++;
				break;
			}
	}
	__atomic_store_n(&thief_stop, 1, __ATOMIC_RELEASE);
	int joined = 0;
	for (int k = 0; k < 500 && !joined; k++) {   /* the host may take a count first: wake until the reader is out */
		dev_wake();
		msleep(10);
		joined = pthread_tryjoin_np(tt, NULL) == 0;
	}
	CHECK(joined, "the eventfd reader thread did not end");
	if (fl >= 0)
		fcntl(dev_efd, F_SETFL, fl);
	CHECK(tn == NTHIEF, "a device reading its own eventfd (blocking): %d of %d frames came", tn, NTHIEF);
	printf("eventfd: made blocking and read by the device meanwhile: %d of %d frames came, %llu counts taken by "
	       "it\n", tn, NTHIEF, (unsigned long long)thief_reads);

	close(c1);
	raw_unmap();
	CHECK(wait_looking(0, 1000), "looking %u after the viewer left", looking());
	alarm(30);                                   /* a display thread stuck in a read never lets destroy return */
	umdisp_destroy(d);
	alarm(0);

	/* ---------------- scanout in the memory BAR ---------------- */
	/* the BAR as the slot has it: a range of a memfd at an offset (umpci_host.c map_memfd) */
	enum { BAR_OFF = 1 << 20, BAR_LEN = 48 << 20, REG_OFF = 4 << 20, RW = 640, RH = 400, RST = 640 * 4 + 256 };
	int bfd = memfd_create("test-bar", MFD_CLOEXEC);
	uint8_t *bar = MAP_FAILED;
	if (bfd >= 0 && ftruncate(bfd, (off_t)(BAR_OFF + BAR_LEN)) == 0)
		bar = mmap(NULL, BAR_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, bfd, BAR_OFF);
	CHECK(bar != MAP_FAILED, "the memory BAR's memfd");
	if (bar == MAP_FAILED)
		return 1;
	*pic = (struct umpic_hdr){ .magic = UMPIC_MAGIC, .version = UMPIC_VERSION, .size = UMPIC_SIZE, .nbuf = UMPIC_NBUF,
		.max_w = UMPIC_MAX_W, .max_h = UMPIC_MAX_H, .cursor_max = UMPIC_CURSOR_MAX, .buf_off = UMPIC_BUF_OFF,
		.buf_size = UMPIC_BUF_SIZE, .cursor_off = UMPIC_CURSOR_OFF, .cursor_size = UMPIC_CURSOR_SIZE,
		.hold = UMPIC_NONE, .latest = UMPIC_NONE };
	memset(pic->cursor_off + (uint8_t *)pic, 0xff, UMPIC_CURSOR_SIZE);
	dev_cursor(1, 0, 16, 16, 50, 60, 1);
	fill_region(bar + REG_OFF, RW, RH, RST, 0x00112233u);
	dev_src(UMPIC_SRC_REGION, REG_OFF, RW, RH, RST, UMPIC_FMT_XRGB8888);
	dc.share_path = sock2;
	dc.pic_bar_fd = bfd;
	dc.pic_bar_off = BAR_OFF;
	dc.pic_bar_len = BAR_LEN;
	dc.lat = 1;                                  /* the input -> shown split, below */
	d = NULL;
	CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create (memory BAR)");
	if (!d)
		return 1;
	c1 = raw_connect(sock2, &hl);
	CHECK(c1 >= 0 && vfd >= 0 && vfd2 >= 0, "connect (memory BAR): two fds");
	if (c1 < 0 || vfd < 0 || vfd2 < 0)
		return 1;
	CHECK((hl.flags & UMSHARE_HELLO_FD2) && !(hl.flags & UMSHARE_HELLO_RW) &&
	      hl.fd_size == (uint64_t)BAR_OFF + BAR_LEN && hl.fd2_size == UMPIC_SIZE, "hello: flags %#x fd_size %llu "
	      "fd2_size %llu, want FD2, %llu and %llu", hl.flags, (unsigned long long)hl.fd_size,
	      (unsigned long long)hl.fd2_size, (unsigned long long)BAR_OFF + BAR_LEN, (unsigned long long)UMPIC_SIZE);
	CHECK((fcntl(vfd, F_GETFL) & O_ACCMODE) == O_RDONLY && (fcntl(vfd2, F_GETFL) & O_ACCMODE) == O_RDONLY,
	      "both of the viewer's fds must be read-only");
	CHECK(raw_map(&hl) == 0, "mmap the viewer's two fds");
	if (vbase == MAP_FAILED || vbase2 == MAP_FAILED)
		return 1;
	CHECK(mmap(NULL, vsize, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, 0) == MAP_FAILED &&
	      mmap(NULL, vsize2, PROT_READ | PROT_WRITE, MAP_SHARED, vfd2, 0) == MAP_FAILED, "a viewer's fd maps writable");
	int rn = 0, rbad = 0;
	f.seq = 0;
	for (int k = 0; k < 40 && !rn; k++)
		if (raw_frame(c1, &f, 50, &bad, &col) == 0 && col == 0x00112233u) {
			rn = 1;
			rbad += bad;
		}
	CHECK(rn && !rbad && f.px_fd == 0 && f.px_off == (uint64_t)BAR_OFF + REG_OFF && f.src_w == RW &&
	      f.src_h == RH && f.stride == RST && f.width == RW && f.height == RH, "scanout: got %d, bad %d, px_fd %u "
	      "px_off %#llx %ux%u stride %u in %ux%u", rn, rbad, f.px_fd, (unsigned long long)f.px_off, f.src_w, f.src_h,
	      f.stride, f.width, f.height);
	CHECK(f.cursor_enable == 1 && f.cursor_fd == 1 && f.cursor_off == UMPIC_CURSOR_OFF && f.cursor_x == 50,
	      "scanout: cursor on %u in fd %u at off %#llx x %d, want the picture memory's slot 0", f.cursor_enable,
	      f.cursor_fd, (unsigned long long)f.cursor_off, f.cursor_x);
	/* the guest draws into its scanout: no frame from the device, the host finds it */
	fill_region(bar + REG_OFF + 100 * RST, RW, 50, RST, 0x00445566u);
	int seen = 0;
	for (int k = 0; k < 40 && !seen; k++)   /* bad here only says the frame is not one colour: it is not */
		if (raw_frame(c1, &f, 50, &bad, &col) == 0 && f.ndamage && f.px_fd == 0 && f.px_off <= vsize &&
		    121 * (uint64_t)f.stride <= vsize - f.px_off && f.src_w > 10) {
			const uint32_t *row = (const uint32_t *)(const void *)(vbase + f.px_off + 120 * (uint64_t)f.stride);
			seen = row[10] == 0x00445566u;
		}
	CHECK(seen, "scanout: a write to it did not show");
	/* lat=1: an input with its send time, taken by the "guest" (the ring read), answered by a write to the scanout:
	   each is one sample of input -> shown */
	CHECK(hl.flags & UMSHARE_HELLO_INTIME, "hello: no INTIME flag (flags %#x)", hl.flags);
	struct umdisp_perf lp0, lp1;
	struct umin_event le0;
	while (next(&le0, 0) == 0)
		;                                        /* events of the parts before */
	umdisp_perf_get(d, &lp0);
	int lgot = 0;
	for (int i = 0; i < 10; i++) {
		raw_pointer_t(c1, 10 + i, 20);
		struct umin_event le;
		int lr = next(&le, 1000);
		CHECK(lr == 0 && le.type == UMIN_EV_ABS && le.x == 10 + i, "lat: input %d did not reach input0", i);
		msleep(5);                               /* the host's 1 ms look at the tail */
		const uint32_t want = 0x00600000u + (uint32_t)i;
		fill_region(bar + REG_OFF, RW, RH, RST, want);
		for (int k = 0; k < 40; k++)
			if (raw_frame(c1, &f, 50, &bad, &col) == 0 && col == want) {
				lgot++;
				break;
			}
	}
	msleep(100);                                 /* the last ACK */
	umdisp_perf_get(d, &lp1);
	CHECK(lgot == 10 && lp1.lat_samples - lp0.lat_samples >= 8, "lat: %d answers shown, %llu samples (want 10 and "
	      "at least 8)", lgot, (unsigned long long)(lp1.lat_samples - lp0.lat_samples));
	printf("lat: %llu samples of input -> shown from %d answers, %llu changes before the input was taken\n",
	       (unsigned long long)(lp1.lat_samples - lp0.lat_samples), lgot,
	       (unsigned long long)(lp1.lat_unrelated - lp0.lat_unrelated));
	/* a buffer published meanwhile is not what is shown */
	fill_region(bar + REG_OFF, RW, RH, RST, 0x00778899u);
	dev_publish(320, 200, 320 * 4, UMPIC_FMT_XRGB8888, 0x00abcdefu);
	drain(c1, 300, &lf, &nbad);
	CHECK(lf.px_fd == 0 && lf.px_off == (uint64_t)BAR_OFF + REG_OFF && lf.src_w == RW, "scanout: with a buffer "
	      "published, frames show px_fd %u px_off %#llx %u wide", lf.px_fd, (unsigned long long)lf.px_off, lf.src_w);
	/* the buffers again, from the second fd */
	dev_src(UMPIC_SRC_BUF, 0, 0, 0, 0, 0);
	rn = 0;
	for (int k = 0; k < 40 && !rn; k++)
		if (raw_frame(c1, &f, 50, &bad, &col) == 0 && f.src_w == 320) {
			rn = 1;
			CHECK(!bad && col == 0x00abcdefu && f.px_fd == 1 && f.px_off >= UMPIC_BUF_OFF, "the buffer source: "
			      "bad %d colour %#x px_fd %u px_off %#llx", bad, col, f.px_fd, (unsigned long long)f.px_off);
		}
	CHECK(rn, "the buffer source after the scanout: no frame");
	printf("scanout: shown in place from the memory BAR's fd (offset %#llx), the guest's writes found by the host, "
	       "the cursor from the picture memory's fd; back to the buffers from the second fd\n",
	       (unsigned long long)BAR_OFF + REG_OFF);

	/* bad scanouts: each shows nothing; the good one again shows */
	struct badr { const char *what; uint64_t off; uint32_t w, h, stride, fmt; } br[] = {
		{ "offset at the BAR's end", BAR_LEN, RW, RH, RST, UMPIC_FMT_XRGB8888 },
		{ "the last row past the BAR", BAR_LEN - (uint64_t)RST * (RH - 1), RW, RH, RST, UMPIC_FMT_XRGB8888 },
		{ "offset huge", UINT64_MAX - 4096, RW, RH, RST, UMPIC_FMT_XRGB8888 },
		{ "offset not a multiple of 4", REG_OFF + 2, RW, RH, RST, UMPIC_FMT_XRGB8888 },
		{ "stride below the width", REG_OFF, RW, RH, RW * 4 - 4, UMPIC_FMT_XRGB8888 },
		{ "stride not a multiple of 4", REG_OFF, RW, RH, RST + 2, UMPIC_FMT_XRGB8888 },
		{ "stride huge", REG_OFF, RW, RH, 0xfffffff0u, UMPIC_FMT_XRGB8888 },
		{ "width 0", REG_OFF, 0, RH, RST, UMPIC_FMT_XRGB8888 },
		{ "width 3841", REG_OFF, 3841, 10, 3841 * 4, UMPIC_FMT_XRGB8888 },
		{ "height 2161", REG_OFF, 16, 2161, 64, UMPIC_FMT_XRGB8888 },
		{ "format 2", REG_OFF, RW, RH, RST, 2 },
	};
	for (size_t i = 0; i < sizeof(br) / sizeof(br[0]); i++) {
		dev_src(UMPIC_SRC_REGION, br[i].off, br[i].w, br[i].h, br[i].stride, br[i].fmt);
		drain(c1, 100, &lf, &nbad);
		const uint32_t want = 0x00300000u + (uint32_t)i;
		fill_region(bar + REG_OFF, RW, RH, RST, want);
		int got = drain(c1, 200, &lf, &nbad);
		CHECK(got == 0, "scanout %s: %d frames shown", br[i].what, got);
		dev_src(UMPIC_SRC_REGION, REG_OFF, RW, RH, RST, UMPIC_FMT_XRGB8888);
		got = 0;
		for (int k = 0; k < 40 && !got; k++)
			if (raw_frame(c1, &f, 50, &bad, &col) == 0 && f.px_fd == 0)
				got = !bad && col == want;
		CHECK(got, "scanout %s: the good scanout after it did not show", br[i].what);
	}
	/* the scanout's last byte is the BAR's last byte: taken */
	const uint64_t end_off = BAR_LEN - (uint64_t)RST * RH;
	fill_region(bar + end_off, RW, RH, RST, 0x00fedcbau);
	dev_src(UMPIC_SRC_REGION, end_off, RW, RH, RST, UMPIC_FMT_XRGB8888);
	rn = 0;
	for (int k = 0; k < 40 && !rn; k++)
		if (raw_frame(c1, &f, 50, &bad, &col) == 0 && f.px_off == BAR_OFF + end_off)
			rn = !bad && col == 0x00fedcbau;
	CHECK(rn, "a scanout ending at the BAR's last byte did not show");
	CHECK(nbad == 0, "%d frames torn or outside the fd in the scanout part", nbad);
	printf("bad scanouts: %zu kinds refused, each followed by the good one shown; one ending at the BAR's end shown\n",
	       sizeof(br) / sizeof(br[0]));

	close(c1);
	raw_unmap();
	CHECK(wait_looking(0, 1000), "looking %u after the viewer left (memory BAR)", looking());
	umdisp_destroy(d);

	/* lookms=2: after an input the scanout is also looked at between the vblanks. At 10 Hz here, a vblank alone
	   takes up to 100 ms; a look finds a whole write within a few ms and sends it once the next look sees it
	   settled. Then the cost of one look (a hash of the whole scanout) at 640x400, 1920x1080 and 3840x2160. */
	char sock3[320];
	snprintf(sock3, sizeof(sock3), "%s/l.sock", run);
	dc.share_path = sock3;
	dc.lat = 0;
	dc.look_ms = 2;
	dc.modes[0].refresh_mhz = 10000;
	fill_region(bar + REG_OFF, RW, RH, RST, 0x00010203u);
	dev_src(UMPIC_SRC_REGION, REG_OFF, RW, RH, RST, UMPIC_FMT_XRGB8888);
	d = NULL;
	CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create (lookms)");
	if (!d)
		return 1;
	c1 = raw_connect(sock3, &hl);
	CHECK(c1 >= 0 && raw_map(&hl) == 0, "connect (lookms)");
	if (c1 < 0 || vbase == MAP_FAILED)
		return 1;
	struct umshare_frame lkf;
	int lkbad = 0;
	drain(c1, 500, &lkf, &lkbad);
	uint64_t lk[8];
	int nlk = 0, lktorn = 0;
	struct umdisp_perf q0, q1;
	umdisp_perf_get(d, &q0);
	for (int i = 0; i < 8; i++) {
		raw_pointer_t(c1, 20 + i, 30);
		msleep(3);
		const uint32_t want = 0x00500000u + (uint32_t)i;
		const uint64_t t0 = now_ns();
		fill_region(bar + REG_OFF, RW, RH, RST, want);
		for (int k = 0; k < 20; k++)
			if (raw_frame(c1, &f, 200, &bad, &col) == 0 && col == want) {
				lk[nlk++] = now_ns() - t0;
				lktorn += bad;
				break;
			}
		msleep(300);                             /* the look window ends */
	}
	umdisp_perf_get(d, &q1);
	qsort(lk, (size_t)nlk, sizeof(lk[0]), cmp_u64);
	const double lkmed = nlk ? (double)lk[nlk / 2] / 1e6 : -1;
	CHECK(nlk == 8 && lkmed >= 0 && lkmed < 25 && q1.look_sent - q0.look_sent >= 6 && !lktorn,
	      "lookms: %d of 8 writes shown, median %.1f ms after the write (want < 25 at 10 Hz), %llu sent by a look "
	      "(want >= 6), %d torn", nlk, lkmed, (unsigned long long)(q1.look_sent - q0.look_sent), lktorn);
	printf("lookms=2 at 10 Hz: %d writes shown, median %.1f ms after the write, %llu of them sent by a look\n", nlk,
	       lkmed, (unsigned long long)(q1.look_sent - q0.look_sent));
	static const struct { uint32_t w, h; } lsz[] = { { RW, RH }, { 1920, 1080 }, { 3840, 2160 } };
	for (size_t i = 0; i < sizeof(lsz) / sizeof(lsz[0]); i++) {
		const uint32_t w = lsz[i].w, h = lsz[i].h, st = w * 4, want = 0x00a0b000u + (uint32_t)i;
		fill_region(bar + REG_OFF, w, h, st, want);
		dev_src(UMPIC_SRC_REGION, REG_OFF, w, h, st, UMPIC_FMT_XRGB8888);
		int seen = 0;
		for (int k = 0; k < 40 && !seen; k++)
			seen = raw_frame(c1, &f, 100, &bad, &col) == 0 && f.src_w == w && f.src_h == h && col == want;
		/* the looks go on for the whole window after the input and then stop. How many fit depends on the CPU (a
		   look hashes the whole scanout): judged are the time of the last look, against the looks' own spacing,
		   and a floor of a third of the looks the cost of one allows (fewer come only when the looks stop or
		   wait; a loaded CPU gives more than half) */
		umdisp_perf_get(d, &q0);
		const uint64_t tin = now_ns();
		raw_pointer_t(c1, 5, 5);
		uint64_t nseen = q0.look_scans, tfirst = 0, tlast = 0;
		while (now_ns() - tin < (uint64_t)LOOK_WATCH_MS * 1000000ull) {
			umdisp_perf_get(d, &q1);
			if (q1.look_scans != nseen) {       /* a look has ended */
				nseen = q1.look_scans;
				tlast = now_ns() - tin;
				tfirst = tfirst ? tfirst : tlast;
			}
			msleep(1);
		}
		umdisp_perf_get(d, &q1);
		const uint64_t nlooks = q1.look_scans - q0.look_scans;
		const double us = nlooks ? (double)(q1.look_cpu_ns - q0.look_cpu_ns) / (double)nlooks / 1e3 : 0;
		const double gap = nlooks > 1 ? (double)(tlast - tfirst) / 1e6 / (double)(nlooks - 1) : 0, end = tlast / 1e6;
		const double nmin = LOOK_FOR_MS / (3 * (us / 1e3 + dc.look_ms));
		CHECK(seen && nlooks >= 3 && (double)nlooks >= nmin && end >= LOOK_FOR_MS - 2 * gap - 10 &&
		      end <= LOOK_FOR_MS + 2 * gap + 50, "lookms %ux%u: shown %d, %llu looks (want >= %.1f, a third of what "
		      "%.0f us each allows), the last ended %.0f ms after the input, %.1f ms apart (want about %d ms, the "
		      "window)", w, h, seen, (unsigned long long)nlooks, nmin, us, end, gap, LOOK_FOR_MS);
		printf("lookms: one look at %ux%u costs %.0f us CPU (%llu looks, the last %.0f ms after the input; %.1f MB "
		       "hashed each)\n", w, h, us, (unsigned long long)nlooks, end, (double)st * h / 1e6);
	}
	close(c1);
	raw_unmap();
	umdisp_destroy(d);

	/* vbphase=10: the device publishes the guest's vblanks, 20 Hz here against the host's 60 Hz mode. The host's
	   vblank then comes 10 ms after each of the guest's, at the guest's rate, so a write is latched 10 ms and a little
	   after a guest vblank, not elsewhere in its 50 ms. Each write is judged by the frame that carries it: the first
	   with damage sent after the write, by its own vblank time. Not by when it arrives: the pixels are read in place,
	   so an older frame still queued (sent before the write, not read yet) shows the new colour too.
	   Values a device must not give (ref_on 0, a 1 ms period) leave the host at its own 60 Hz. */
	char sock4[320];
	snprintf(sock4, sizeof(sock4), "%s/v.sock", run);
	dc.share_path = sock4;
	dc.look_ms = 0;
	dc.vb_phase_ms = 10;
	dc.modes[0].refresh_mhz = 60000;
	const uint64_t VP = 50000000ull, VT = now_ns();
	fill_region(bar + REG_OFF, RW, RH, RST, 0x00020304u);
	dev_src(UMPIC_SRC_REGION, REG_OFF, RW, RH, RST, UMPIC_FMT_XRGB8888);
	dev_ref(1, VT, VP);
	d = NULL;
	CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create (vbphase)");
	if (!d)
		return 1;
	c1 = raw_connect(sock4, &hl);
	CHECK(c1 >= 0 && raw_map(&hl) == 0, "connect (vbphase)");
	if (c1 < 0 || vbase == MAP_FAILED)
		return 1;
	drain(c1, 300, &lkf, &lkbad);
	umdisp_perf_get(d, &q0);
	uint64_t vt0 = now_ns();
	msleep(1000);
	umdisp_perf_get(d, &q1);
	double vhz = (double)(q1.vblanks - q0.vblanks) * 1e9 / (double)(now_ns() - vt0);
	const uint64_t vref = q1.ref_ticks - q0.ref_ticks, vvbl = q1.vblanks - q0.vblanks;
	CHECK(vhz > 17 && vhz < 23 && vref + 2 >= vvbl, "vbphase: %.1f vblanks a second (want 20, the guest's rate), "
	      "%llu of %llu placed by the guest's", vhz, (unsigned long long)vref, (unsigned long long)vvbl);
	int vin = 0, vn = 0;
	double vph[8];
	for (int i = 0; i < 8; i++) {
		msleep(37);                              /* each write at another point of the guest's period */
		const uint32_t want = 0x00600000u + (uint32_t)i;
		const uint64_t tw = now_ns();
		fill_region(bar + REG_OFF, RW, RH, RST, want);
		for (int k = 0; k < 20; k++)
			if (raw_frame(c1, &f, 200, &bad, &col) == 0 && f.ndamage && f.send_ns >= tw && col == want && !bad) {
				const double ph = (double)((f.vblank_ns - VT) % VP) / 1e6;
				vph[vn++] = ph;
				vin += ph >= 9.5 && ph < 20;
				break;
			}
	}
	char vall[8 * 8 + 1] = "";
	for (int i = 0; i < vn; i++)
		snprintf(vall + strlen(vall), sizeof(vall) - strlen(vall), " %.1f", vph[i]);
	CHECK(vn == 8 && vin >= 7, "vbphase: %d of 8 writes shown, %d of them latched 10..20 ms after a guest vblank "
	      "(want >= 7; ms after it:%s)", vn, vin, vall);
	printf("vbphase=10 at a guest's 20 Hz: %.1f vblanks a second; %d of %d writes latched 10..20 ms after a guest "
	       "vblank\n", vhz, vin, vn);
	/* a write, then at once a message of the viewer, after the device published a buffer that is not the picture:
	   the scanout still waits for the vblank vbphase places, not for the message */
	dev_publish(RW, RH, RW * 4, UMPIC_FMT_XRGB8888, 0x00445566u);
	drain(c1, 60, &lkf, &lkbad);
	for (int k = 0; k < 60 && (now_ns() - VT) % VP / 1000000ull != 30; k++)
		msleep(1);
	const uint64_t mw = now_ns();
	fill_region(bar + REG_OFF, RW, RH, RST, 0x00610000u);
	raw_shown(c1, 0, now_ns());                 /* without frames=1 only a message: nothing to act on */
	int mgot = 0;
	for (int k = 0; k < 20 && !mgot; k++)
		mgot = raw_frame(c1, &f, 200, &bad, &col) == 0 && f.ndamage && f.send_ns >= mw && col == 0x00610000u &&
		       !bad;
	const double mph = mgot ? (double)((f.vblank_ns - VT) % VP) / 1e6 : -1;
	CHECK(mgot && mph >= 9.5 && mph < 20, "vbphase: a write %.1f ms after a guest vblank, then a viewer's message: "
	      "the write latched %.1f ms after a guest vblank (want 10..20, the vblank, not the message; -1: not sent)",
	      (double)((mw - VT) % VP) / 1e6, mph);
	static const struct { uint32_t on; uint64_t p; const char *what; } vbad[] = {
		{ 0, 50000000ull, "ref_on 0" }, { 1, 1000000ull, "a 1 ms period" },
	};
	for (size_t i = 0; i < sizeof(vbad) / sizeof(vbad[0]); i++) {
		dev_ref(vbad[i].on, now_ns(), vbad[i].p);
		msleep(150);
		umdisp_perf_get(d, &q0);
		vt0 = now_ns();
		const double vsp = vbl_spacing(s, 500);
		umdisp_perf_get(d, &q1);
		vhz = (double)(q1.vblanks - q0.vblanks) * 1e9 / (double)(now_ns() - vt0);
		CHECK(vsp > 14 && vsp < 20 && q1.ref_ticks == q0.ref_ticks, "vbphase, %s: vblanks %.1f ms apart, %.1f a "
		      "second (want the host's 16.7 ms apart, 60 Hz), %llu placed by the device's values", vbad[i].what, vsp,
		      vhz, (unsigned long long)(q1.ref_ticks - q0.ref_ticks));
	}
	close(c1);
	raw_unmap();
	umdisp_destroy(d);

	/* ---------------- frames=1 ---------------- */
	{
		char sock5[320];
		snprintf(sock5, sizeof(sock5), "%s/f.sock", run);
		dev_ref(0, 0, 0);
		dev_cursor(0, 0, 16, 16, 0, 0, 200);      /* no pointer: every FRAME below is a frame of the device */
		memset(pic->frm, 0, sizeof(pic->frm));
		memset(pic->done, 0, sizeof(pic->done));
		pic->frm_head = pic->done_head = pic->frames_on = 0;
		pic->view_period_ns = 0;
		dev_src(UMPIC_SRC_SURF, 0, 0, 0, 0, 0);
		const int hefd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);   /* fd 7 as the slot makes it */
		CHECK(hefd > 2, "the device's wake eventfd");
		dc.share_path = sock5;
		dc.vb_phase_ms = 0;
		dc.look_ms = 0;
		dc.lat = 0;
		dc.frames = 1;
		dc.pic_hefd = hefd;
		d = NULL;
		CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create (frames)");
		if (!d)
			return 1;
		CHECK(__atomic_load_n(&pic->frames_on, __ATOMIC_ACQUIRE) == 1, "frames_on %u, want 1", pic->frames_on);
		struct umdisp_perf fq0, fq1;
		umdisp_perf_get(d, &fq0);
		int fbad = 0;

		/* no viewer: each frame is kept at once; the one before is FREE and DROPPED (never sent) */
		const uint64_t n1 = fs_frame();
		msleep(30);
		const uint64_t n2 = fs_frame();
		CHECK(fs_wait(n1, UMPIC_DONE_FREE | UMPIC_DONE_DROPPED, 300), "no viewer: frame %llu not FREE and DROPPED "
		      "after the next one (flags %#x)", (unsigned long long)n1, fd_flags[n1]);
		msleep(30);
		const uint64_t n3 = fs_frame();
		CHECK(n3 && fs_wait(n2, UMPIC_DONE_FREE | UMPIC_DONE_DROPPED, 300), "no viewer: frame %llu not FREE and "
		      "DROPPED (flags %#x)", (unsigned long long)n2, fd_flags[n2]);
		msleep(30);
		fs_poll();
		CHECK(fs_out() == 1 && !(fd_flags[n3] & UMPIC_DONE_FREE), "no viewer: %d frames out, want 1 (the last, "
		      "kept)", fs_out());
		CHECK(fs_wakes(hefd) > 0, "no wake of the device (fd 7) after its done entries");
		/* with no share viewer nobody reports a frame shown: the host says SHOWN when it becomes the picture, so
		   the device answers each present (else the guest waits on them for ever) */
		int nv_shown = 0;
		const uint64_t nv[3] = { n1, n2, n3 };
		for (int i = 0; i < 3; i++)
			nv_shown += fs_wait(nv[i], UMPIC_DONE_SHOWN, 300) && fd_present[nv[i]] >= fd_done_ns[nv[i]];
		umdisp_perf_get(d, &fq1);
		CHECK(nv_shown == 3 && fq1.frm_shown_here - fq0.frm_shown_here == 3, "no viewer: %d of 3 frames SHOWN "
		      "(after their done), %llu SHOWN by the host (want 3)", nv_shown,
		      (unsigned long long)(fq1.frm_shown_here - fq0.frm_shown_here));

		/* a viewer: the frame kept comes first, whole, from the picture memory's fd, in place */
		struct umshare_hello hl5;
		int c5 = raw_connect(sock5, &hl5);
		CHECK(c5 >= 0 && raw_map(&hl5) == 0, "connect (frames)");
		if (c5 < 0 || vbase == MAP_FAILED)
			return 1;
		CHECK(hl5.flags & UMSHARE_HELLO_SHOWN, "hello without UMSHARE_HELLO_SHOWN (flags %#x)", hl5.flags);
		struct umshare_frame ff = { 0 };
		const uint32_t k3 = fs_surface(n3);
		CHECK(fs_view(c5, fs_colour(n3), 1000, &fbad, 0, NULL, &ff) && k3 < UMPIC_NSURF && ff.px_fd == 1 &&
		      ff.px_off == fs_off(k3) && ff.src_w == FS_W && ff.src_h == FS_H && ff.stride == FS_ST &&
		      ff.width == FS_W && ff.height == FS_H, "the kept frame to a new viewer: px_fd %u px_off %#llx (want 1, "
		      "%#llx) %ux%u src %ux%u stride %u", ff.px_fd, (unsigned long long)ff.px_off,
		      (unsigned long long)(k3 < UMPIC_NSURF ? fs_off(k3) : 0), ff.width, ff.height, ff.src_w, ff.src_h,
		      ff.stride);

		/* one at a time: each frame is sent, shown (SHOWN at the viewer's present) and FREE after the next one;
		   the time from the device's done to the viewer's present */
		uint64_t dl[64];
		int ndl = 0, one_missed = 0;
		uint64_t q_prev = 0;
		for (int i = 0; i < 40; i++) {
			const uint64_t q = fs_frame();
			if (!q || !fs_view(c5, fs_colour(q), 500, &fbad, 0, NULL, &ff)) {
				one_missed++;
				continue;
			}
			raw_shown(c5, ff.seq, now_ns());
			if (fs_wait(q, UMPIC_DONE_SHOWN, 300) && fd_present[q] >= fd_done_ns[q] && ndl < 64)
				dl[ndl++] = fd_present[q] - fd_done_ns[q];
			if (q_prev && !fs_wait(q_prev, UMPIC_DONE_FREE, 300))
				one_missed++;
			else if (q_prev && (fd_flags[q_prev] & (UMPIC_DONE_DROPPED | UMPIC_DONE_LATE)))
				one_missed++;
			q_prev = q;
		}
		qsort(dl, (size_t)ndl, sizeof(dl[0]), cmp_u64);
		const double dl50 = ndl ? (double)dl[ndl / 2] / 1e6 : -1, dlmax = ndl ? (double)dl[ndl - 1] / 1e6 : -1;
		CHECK(!one_missed && ndl == 40 && !fbad, "one at a time: %d of 40 not shown or not FREE after the next (or "
		      "DROPPED, LATE), %d SHOWN, %d torn", one_missed, ndl, fbad);
		CHECK(ndl && dl50 < 20, "done -> present p50 %.2f ms (want < 20)", dl50);
		printf("frames: one at a time: 40 frames shown whole, each SHOWN, FREE after the next; device done -> viewer "
		       "present returned p50 %.2f ms, max %.2f ms\n", dl50, dlmax);

		/* order: as fast as the surfaces come back; the viewer sees the frames' numbers only go up */
		uint64_t b_prev = 0;
		int b_back = 0, b_n = 0;
		const uint64_t b_end = fs_seq + 300;
		for (int k = 0; k < 20000 && fs_seq < b_end; k++) {
			fs_frame();
			struct umshare_frame bf;
			int bb = 0;
			uint32_t bc = 0;
			if (raw_frame(c5, &bf, 1, &bb, &bc) == 0) {
				const uint64_t q = (uint64_t)(bc - 0x00300000u);
				fbad += bb;
				b_back += q < b_prev;
				b_prev = q;
				b_n++;
			}
		}
		fbad += fs_drain(c5);
		msleep(50);
		fs_poll();
		CHECK(fs_seq >= b_end && b_n >= 50 && !b_back && !fbad && fs_out() <= (int)UMPIC_MAXOUT && !fd_odd,
		      "order: %llu of 300 written, %d shown, %d out of order, %d torn, %d out at the end (want <= %u), %u "
		      "odd done entries", (unsigned long long)(fs_seq + 300 - b_end), b_n, b_back, fbad, fs_out(),
		      UMPIC_MAXOUT, fd_odd);
		printf("frames: order: 300 frames as fast as the surfaces came back, %d shown, in order, none torn\n", b_n);

		/* drop: behind the one being sent (no ACK yet), a frame waiting is replaced by a newer one: DROPPED, never
		   seen; at most 2 out; a surface still held is refused */
		const uint64_t a1 = fs_frame();
		msleep(30);                               /* sent: its FRAME waits in the socket */
		const uint64_t b1 = fs_frame();
		msleep(10);
		const uint64_t c1f = fs_frame();
		const int b1_dropped = fs_wait(b1, UMPIC_DONE_FREE | UMPIC_DONE_DROPPED, 300);
		const uint64_t d1 = fs_frame();
		const int c1_dropped = fs_wait(c1f, UMPIC_DONE_FREE | UMPIC_DONE_DROPPED, 300);
		msleep(20);
		fs_poll();
		const int out_drop = fs_out();
		const uint32_t ka = fs_surface(a1);
		if (ka < UMPIC_NSURF)
			fs_entry(fs_seq + 1, ka, fs_off(ka), FS_W, FS_H, FS_ST, UMPIC_FMT_XRGB8888, UMPIC_MEM_PIC);
		const uint64_t held = fs_seq;
		const int held_bad = fs_wait(held, UMPIC_DONE_BAD, 300);
		CHECK(a1 && b1 && c1f && d1 && b1_dropped && c1_dropped && out_drop == 2 && held_bad &&
		      !(fd_flags[a1] & UMPIC_DONE_FREE), "drop: %llu/%llu/%llu/%llu, the waiting ones DROPPED %d %d, %d out "
		      "(want 2), a held surface refused %d, the one being sent let go %d", (unsigned long long)a1,
		      (unsigned long long)b1, (unsigned long long)c1f, (unsigned long long)d1, b1_dropped, c1_dropped,
		      out_drop, held_bad, !!(fd_flags[a1] & UMPIC_DONE_FREE));
		uint64_t seen = 0;
		const int d1_seen = fs_view(c5, fs_colour(d1), 1000, &fbad, a1, &seen, NULL);
		CHECK(d1_seen && !(seen & (1ull << (b1 - a1))) && !(seen & (1ull << (c1f - a1))) &&
		      fs_wait(a1, UMPIC_DONE_FREE, 300) && !(fd_flags[a1] & (UMPIC_DONE_DROPPED | UMPIC_DONE_LATE)),
		      "drop: the newest %s, the dropped ones seen %d %d, the one sent FREE (flags %#x)",
		      d1_seen ? "shown" : "not shown", !!(seen & (1ull << (b1 - a1))), !!(seen & (1ull << (c1f - a1))),
		      fd_flags[a1]);
		fbad += fs_drain(c5);

		/* late: a viewer that holds a frame past 500 ms; the host goes on, the frame is LATE (may tear) */
		const uint64_t e1 = fs_frame();
		no_ack = 1;
		const int e1_seen = fs_view(c5, fs_colour(e1), 500, &fbad, 0, NULL, NULL);
		no_ack = 0;
		msleep(650);
		const uint64_t e2 = fs_frame();
		CHECK(e1_seen && fs_wait(e1, UMPIC_DONE_FREE | UMPIC_DONE_LATE, 500) &&
		      fs_view(c5, fs_colour(e2), 1000, &fbad, 0, NULL, NULL), "late: frame %llu flags %#x (want FREE and "
		      "LATE), the next one shown after it", (unsigned long long)e1, fd_flags[e1]);
		fbad += fs_drain(c5);

		/* a viewer killed while it holds a frame: the frame is let go of at once (not after 500 ms, not LATE) */
		const uint64_t g1 = fs_frame();
		no_ack = 1;
		const int g1_seen = fs_view(c5, fs_colour(g1), 500, &fbad, 0, NULL, NULL);
		no_ack = 0;
		close(c5);
		raw_unmap();
		const uint64_t tk = now_ns();
		msleep(40);
		const uint64_t g2 = fs_frame();
		const int g1_free = fs_wait(g1, UMPIC_DONE_FREE, 400);
		const double g1_ms = (double)(now_ns() - tk) / 1e6;
		CHECK(g1_seen && g2 && g1_free && g1_ms < 300 && !(fd_flags[g1] & UMPIC_DONE_LATE), "viewer killed: frame "
		      "%llu FREE %d after %.0f ms (want < 300), flags %#x", (unsigned long long)g1, g1_free, g1_ms,
		      fd_flags[g1]);
		/* a second viewer: the frame kept, whole */
		c5 = raw_connect(sock5, &hl5);
		CHECK(c5 >= 0 && raw_map(&hl5) == 0, "connect again (frames)");
		if (c5 < 0 || vbase == MAP_FAILED)
			return 1;
		CHECK(fs_view(c5, fs_colour(g2), 1000, &fbad, 0, NULL, NULL), "a second viewer: the kept frame not shown");

		/* a frame in the memory BAR: read there, the viewer gets the BAR's fd */
		const uint32_t kb = fs_free();
		fill_region(bar + REG_OFF, RW, RH, RST, 0x00700001u);
		if (kb < UMPIC_NSURF) {
			fs_owner[kb] = fs_seq + 1;
			fs_entry(fs_seq + 1, kb, REG_OFF, RW, RH, RST, UMPIC_FMT_XRGB8888, UMPIC_MEM_BAR);
		}
		CHECK(kb < UMPIC_NSURF && fs_view(c5, 0x00700001u, 1000, &fbad, 0, NULL, &ff) && ff.px_fd == 0 &&
		      ff.px_off == (uint64_t)BAR_OFF + REG_OFF && ff.src_w == RW && ff.src_h == RH && ff.stride == RST,
		      "a frame in the BAR: px_fd %u px_off %#llx %ux%u stride %u", ff.px_fd, (unsigned long long)ff.px_off,
		      ff.src_w, ff.src_h, ff.stride);
		CHECK(fs_view(c5, fs_colour(fs_frame()), 1000, &fbad, 0, NULL, NULL), "after the BAR frame, one in the "
		      "picture memory");
		fbad += fs_drain(c5);

		/* bad entries: each refused (BAD), nothing of it shown; the next good frame shows */
		/* FS_K: a surface that is the device's; FS_KOFF: that surface's offset; XR, MP, MB: format and memories */
#define XR UMPIC_FMT_XRGB8888
#define MP UMPIC_MEM_PIC
#define MB UMPIC_MEM_BAR
		static const struct bad_entry {
			const char *what;
			uint64_t dseq, off;
			uint32_t surface, w, h, st, fmt, mem;
		} fbe[] = {
			{ "seq out of order", 5, FS_KOFF, FS_K, FS_W, FS_H, FS_ST, XR, MP },
			{ "surface out of range", 0, FS_KOFF, UMPIC_NSURF, FS_W, FS_H, FS_ST, XR, MP },
			{ "width 0", 0, FS_KOFF, FS_K, 0, FS_H, FS_ST, XR, MP },
			{ "width 3841", 0, FS_KOFF, FS_K, 3841, 10, 3841 * 4, XR, MP },
			{ "height 2161", 0, FS_KOFF, FS_K, 16, 2161, 64, XR, MP },
			{ "stride below the width", 0, FS_KOFF, FS_K, FS_W, FS_H, FS_W * 4 - 4, XR, MP },
			{ "stride not a multiple of 4", 0, FS_KOFF, FS_K, FS_W, FS_H, FS_ST + 2, XR, MP },
			{ "stride huge", 0, FS_KOFF, FS_K, FS_W, FS_H, 0xfffffff0u, XR, MP },
			{ "format 2", 0, FS_KOFF, FS_K, FS_W, FS_H, FS_ST, 2, MP },
			{ "offset in the header", 0, 0, FS_K, FS_W, FS_H, FS_ST, XR, MP },
			{ "offset not a multiple of 4", 0, UMPIC_BUF_OFF + 2, FS_K, FS_W, FS_H, FS_ST, XR, MP },
			{ "the last row past the picture memory", 0, UMPIC_SIZE - (uint64_t)FS_ST * (FS_H - 1), FS_K, FS_W,
			  FS_H, FS_ST, XR, MP },
			{ "offset past the picture memory", 0, UMPIC_SIZE + 4096, FS_K, FS_W, FS_H, FS_ST, XR, MP },
			{ "offset that wraps", 0, 0xfffffffffffff000ull, FS_K, FS_W, FS_H, FS_ST, XR, MP },
			{ "BAR: offset at its end", 0, BAR_LEN, FS_K, RW, RH, RST, XR, MB },
			{ "BAR: the last row past it", 0, BAR_LEN - (uint64_t)RST * (RH - 1), FS_K, RW, RH, RST, XR, MB },
			{ "BAR: offset that wraps", 0, 0xfffffffffffff000ull, FS_K, RW, RH, RST, XR, MB },
			{ "memory kind 2", 0, FS_KOFF, FS_K, FS_W, FS_H, FS_ST, XR, 2 },
		};
#undef XR
#undef MP
#undef MB
		const size_t nfbe = sizeof(fbe) / sizeof(fbe[0]);
		int be_fail = 0;
		for (size_t i = 0; i < nfbe; i++) {
			const uint32_t k = fs_free();
			if (k >= UMPIC_NSURF) {
				be_fail++;
				break;
			}
			const uint32_t want = 0x00800000u + (uint32_t)i;   /* shown only if the entry were taken */
			fill_region((uint8_t *)pic + fs_off(k), FS_W, FS_H, FS_ST, want);
			fill_region(bar + REG_OFF, RW, RH, RST, want);
			const uint64_t seq = fs_seq + 1;
			fs_entry(seq + fbe[i].dseq, fbe[i].surface == FS_K ? k : fbe[i].surface,
			         fbe[i].off == FS_KOFF ? fs_off(k) : fbe[i].off, fbe[i].w, fbe[i].h, fbe[i].st, fbe[i].fmt,
			         fbe[i].mem);
			const int refused = fs_wait(seq, UMPIC_DONE_BAD, 300);
			const int shown = fs_view(c5, want, 60, &fbad, 0, NULL, NULL);
			if (!refused || shown || (fd_flags[seq] & ~UMPIC_DONE_BAD)) {
				be_fail++;
				printf("FAIL bad entry \"%s\": refused %d, shown %d, flags %#x\n", fbe[i].what, refused, shown,
				       fd_flags[seq]);
			}
		}
		CHECK(!be_fail, "%d of %zu bad entries taken or shown", be_fail, nfbe);
		CHECK(fs_view(c5, fs_colour(fs_frame()), 1000, &fbad, 0, NULL, NULL), "after the bad entries, a good frame "
		      "not shown");
		fbad += fs_drain(c5);
		printf("frames: %zu kinds of bad entries refused (BAD), none shown; the next good frame shown\n", nfbe);

		/* the ring written past its size at once (a device that did not wait for done entries): the entries
		   written over are skipped, the ring stays in step, the next good frame shows */
		const uint32_t ko = fs_free();
		const uint64_t o0 = fs_seq;
		if (ko < UMPIC_NSURF) {
			fill_region((uint8_t *)pic + fs_off(ko), FS_W, FS_H, FS_ST, fs_colour(o0 + 3));
			for (uint64_t i = 1; i <= UMPIC_NFRM + 2; i++)
				pic->frm[(o0 + i - 1) % UMPIC_NFRM] = (struct umpic_frame){ .seq = o0 + i, .off = fs_off(ko),
					.surface = ko, .width = FS_W, .height = FS_H, .stride = FS_ST, .format = UMPIC_FMT_XRGB8888,
					.mem = UMPIC_MEM_PIC, .done_ns = now_ns() };
			fs_owner[ko] = o0 + 3;                /* the first one not written over */
			fs_seq = o0 + UMPIC_NFRM + 2;
			__atomic_store_n(&pic->frm_head, (uint32_t)fs_seq, __ATOMIC_RELEASE);
			dev_wake();
		}
		const int ov_shown = ko < UMPIC_NSURF && fs_view(c5, fs_colour(o0 + 3), 1000, &fbad, 0, NULL, NULL);
		int ov_refused = 1;
		for (uint64_t i = 4; i <= UMPIC_NFRM + 2; i++)
			ov_refused &= fs_wait(o0 + i, UMPIC_DONE_BAD, 300);
		CHECK(ov_shown && ov_refused && !(fd_flags[o0 + 1] | fd_flags[o0 + 2]) &&
		      fs_view(c5, fs_colour(fs_frame()), 1000, &fbad, 0, NULL, NULL), "overrun: the first one left shown %d, "
		      "the ones after it (surface held) refused %d, the ones written over answered %#x %#x; then a good frame",
		      ov_shown, ov_refused, fd_flags[o0 + 1], fd_flags[o0 + 2]);
		fbad += fs_drain(c5);

		/* the device stops: the picture stays, nothing is sent; one that starts again writes from seq 1 */
		struct umshare_frame sf;
		int sb = 0;
		uint32_t sc = 0;
		CHECK(raw_frame(c5, &sf, 200, &sb, &sc) != 0, "a frame while the device sends none");
		fs_seq = 0;
		fs_done = __atomic_load_n(&pic->done_head, __ATOMIC_ACQUIRE);
		memset(fs_owner, 0, sizeof(fs_owner));
		memset(fd_flags, 0, sizeof(fd_flags));
		const uint64_t r1 = fs_frame();
		const int r1_seen = fs_view(c5, fs_colour(r1), 1000, &fbad, 0, NULL, NULL);
		const uint64_t r2 = fs_frame();
		const int r2_seen = fs_view(c5, fs_colour(r2), 1000, &fbad, 0, NULL, NULL);
		CHECK(r1 == 1 && r1_seen && r2_seen && fs_wait(r1, UMPIC_DONE_FREE, 300) && !fd_odd, "a device that "
		      "starts again: seq %llu shown %d, the next %d, the first FREE (flags %#x), %u odd done entries",
		      (unsigned long long)r1, r1_seen, r2_seen, fd_flags[r1], fd_odd);

		/* the source is no longer frames: every frame is let go of */
		fbad += fs_drain(c5);
		dev_src(UMPIC_SRC_BUF, 0, 0, 0, 0, 0);
		CHECK(fs_wait(r2, UMPIC_DONE_FREE, 300) && fs_out() == 0, "source changed: %d frames out (want 0)",
		      fs_out());

		/* frames, then the display shows the scanout again: the source goes back to REGION, every frame is let go
		   of, and the viewer sees what is written in the scanout from then on, read at the vblank */
		dev_src(UMPIC_SRC_SURF, 0, 0, 0, 0, 0);
		fs_drain(c5);          /* what the buffer source showed (a stale buffer of the tests before) is not checked */
		int sc_frames = 0;
		uint64_t sc_last = 0;
		for (int i = 0; i < 4; i++) {
			sc_last = fs_frame();
			sc_frames += sc_last && fs_view(c5, fs_colour(sc_last), 1000, &fbad, 0, NULL, NULL);
		}
		fbad += fs_drain(c5);
		struct umdisp_perf sv0, sv1;
		umdisp_perf_get(d, &sv0);
		fill_region(bar + REG_OFF, RW, RH, RST, 0x00a00000u);
		dev_src(UMPIC_SRC_REGION, REG_OFF, RW, RH, RST, UMPIC_FMT_XRGB8888);
		const int sc_free = fs_wait(sc_last, UMPIC_DONE_FREE, 300) && fs_out() == 0;
		int sc_seen = 0;
		for (uint32_t i = 0; i < 3; i++) {
			const uint32_t want = 0x00a00000u + i;
			fill_region(bar + REG_OFF, RW, RH, RST, want);
			for (int k = 0; k < 40; k++) {
				struct umshare_frame rf;
				int rb = 0;
				uint32_t rcol = 0;
				if (raw_frame(c5, &rf, 50, &rb, &rcol) == 0 && rcol == want && rf.px_fd == 0 &&
				    rf.px_off == (uint64_t)BAR_OFF + REG_OFF) {
					fbad += rb;
					sc_seen++;
					break;
				}
			}
		}
		umdisp_perf_get(d, &sv1);
		CHECK(sc_frames == 4 && sc_free && sc_seen == 3 && sv1.vblanks > sv0.vblanks, "back to the scanout: %d of 4 "
		      "frames shown, all let go of %d, %d of 3 scanout writes seen, %llu vblanks", sc_frames, sc_free, sc_seen,
		      (unsigned long long)(sv1.vblanks - sv0.vblanks));
		printf("frames: 4 frames, then the scanout: the frames let go of, 3 scanout writes seen in the memory BAR\n");
		fbad += fs_drain(c5);
		umdisp_perf_get(d, &fq1);
		CHECK(!fbad, "frames: %d torn frames", fbad);
		CHECK(fq1.frm_late - fq0.frm_late == 1, "frames: %llu LATE, want 1 (the late case)",
		      (unsigned long long)(fq1.frm_late - fq0.frm_late));
		printf("frames: %llu taken, %llu sent, %llu SHOWN, %llu dropped, %llu refused, %llu late; host-side done -> "
		       "present avg %.2f ms over %llu\n", (unsigned long long)(fq1.frm_taken - fq0.frm_taken),
		       (unsigned long long)(fq1.frm_sent - fq0.frm_sent), (unsigned long long)(fq1.frm_shown - fq0.frm_shown),
		       (unsigned long long)(fq1.frm_dropped - fq0.frm_dropped),
		       (unsigned long long)(fq1.frm_bad - fq0.frm_bad), (unsigned long long)(fq1.frm_late - fq0.frm_late),
		       fq1.frm_present_n ? (double)fq1.frm_present_sum_ns / (double)fq1.frm_present_n / 1e6 : -1.0,
		       (unsigned long long)fq1.frm_present_n);
		close(c5);
		raw_unmap();
		umdisp_destroy(d);
		CHECK(__atomic_load_n(&pic->frames_on, __ATOMIC_ACQUIRE) == 0, "frames_on %u after the display closed",
		      pic->frames_on);
		close(hefd);
		dc.frames = 0;
		dc.pic_hefd = 0;
	}
	munmap(bar, BAR_LEN);
	close(bfd);
	close(dev_efd);
	umin_destroy(in);
	printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
	return fails ? 1 : 0;
}
