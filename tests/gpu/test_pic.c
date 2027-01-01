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
 *   lookms=2 at 10 Hz: a write after an input is shown within a few ms, sent by a look, not torn; the CPU cost of one
 *     look (a hash of the whole scanout) at 640x400, 1920x1080 and 3840x2160 is printed.
 *   vbphase=10: with the guest's vblanks published at 20 Hz, the host's vblanks follow at 20 Hz, 10 ms after each, and
 *     writes are shown then; ref_on 0 or a period out of range leaves the host at its own 60 Hz.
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
	if (ack_ms)
		msleep(ack_ms);
	struct umshare_ack a = { .type = UMSHARE_ACK, .seq = f->seq, .done_ns = now_ns() };
	send(s, &a, sizeof(a), MSG_NOSIGNAL);
	return 0;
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
		umdisp_perf_get(d, &q0);
		raw_pointer_t(c1, 5, 5);
		msleep(300);
		umdisp_perf_get(d, &q1);
		const uint64_t nlooks = q1.look_scans - q0.look_scans;
		const double us = nlooks ? (double)(q1.look_cpu_ns - q0.look_cpu_ns) / (double)nlooks / 1e3 : 0;
		CHECK(seen && nlooks >= 20, "lookms %ux%u: shown %d, %llu looks in 300 ms (want >= 20)", w, h, seen,
		      (unsigned long long)nlooks);
		printf("lookms: one look at %ux%u costs %.0f us CPU (%llu looks; %.1f MB hashed each)\n", w, h, us,
		       (unsigned long long)nlooks, (double)st * h / 1e6);
	}
	close(c1);
	raw_unmap();
	umdisp_destroy(d);

	/* vbphase=10: the device publishes the guest's vblanks, 20 Hz here against the host's 60 Hz mode. The host's
	   vblank then comes 10 ms after each of the guest's, at the guest's rate, so a write is shown 10 ms and a little
	   after a guest vblank, not elsewhere in its 50 ms. Values a device must not give (ref_on 0, a 1 ms period)
	   leave the host at its own 60 Hz. */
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
		fill_region(bar + REG_OFF, RW, RH, RST, want);
		for (int k = 0; k < 20; k++)
			if (raw_frame(c1, &f, 200, &bad, &col) == 0 && col == want && !bad) {
				const double ph = (double)((now_ns() - VT) % VP) / 1e6;
				vph[vn++] = ph;
				vin += ph >= 9.5 && ph < 20;
				break;
			}
	}
	CHECK(vn == 8 && vin >= 7, "vbphase: %d of 8 writes shown, %d of them 10..20 ms after a guest vblank (want >= 7;"
	      " first %.1f, last %.1f ms)", vn, vin, vn ? vph[0] : -1, vn ? vph[vn - 1] : -1);
	printf("vbphase=10 at a guest's 20 Hz: %.1f vblanks a second; %d of %d writes shown 10..20 ms after a guest "
	       "vblank\n", vhz, vin, vn);
	static const struct { uint32_t on; uint64_t p; const char *what; } vbad[] = {
		{ 0, 50000000ull, "ref_on 0" }, { 1, 1000000ull, "a 1 ms period" },
	};
	for (size_t i = 0; i < sizeof(vbad) / sizeof(vbad[0]); i++) {
		dev_ref(vbad[i].on, now_ns(), vbad[i].p);
		msleep(150);
		umdisp_perf_get(d, &q0);
		vt0 = now_ns();
		msleep(500);
		umdisp_perf_get(d, &q1);
		vhz = (double)(q1.vblanks - q0.vblanks) * 1e9 / (double)(now_ns() - vt0);
		CHECK(vhz > 50 && vhz < 70 && q1.ref_ticks == q0.ref_ticks, "vbphase, %s: %.1f vblanks a second (want the "
		      "host's 60), %llu placed by the device's values", vbad[i].what, vhz,
		      (unsigned long long)(q1.ref_ticks - q0.ref_ticks));
	}
	close(c1);
	raw_unmap();
	umdisp_destroy(d);
	munmap(bar, BAR_LEN);
	close(bfd);
	close(dev_efd);
	umin_destroy(in);
	printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
	return fails ? 1 : 0;
}
