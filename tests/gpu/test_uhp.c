/*
 * UHP host connection (host/dev/display/uhp.c, --display uhp=PATH), host only (no guest): a memfd stands in for guest
 * RAM, display0 and input0 run as in the host program, and the test plays both the guest (it draws and takes input
 * events) and a small UHP host. What is checked:
 *
 *   policy: socket mode 0600, a directory that is not private or a path in use refused, nothing without uhp=
 *   start: HELLO first, another size refused with ours (8/2), late buffers, no frame before VISIBLE, then a FULL one
 *   damage: every buffer presented is whole, also one that missed frames; the damage covers what changed
 *   no free buffer: nothing is sent; once one comes back the kept damage goes out with no new change in the guest
 *   VISIBLE 0/1 and DROPPED: the whole picture again; a new CONFIGURE: new buffers, the old ones given back
 *   cursor: an own plane, moved without a frame; drawn into the picture for a host without one
 *   input: keys, pointer, buttons, wheel, RESET; released when the host goes; also before the first frame
 *   a host that does not read: the guest's vblanks go on
 *   files: a picture far into a file costs only its own memory, rows too long are refused, and the vblanks go on while
 *   the memory is being taken; an eventfd that stays readable, no fds left, a silent host: the thread sleeps, and the
 *   silent host's place is free for the next one after 5 s
 *   bad packets, files and ring values: the connection ends, the next one works, no fd is left
 *
 * Usage: test_uhp OUTDIR                         the checks
 *        test_uhp OUTDIR --probe SOCKET SECONDS  a guest for OSPrism's uhp-ref-host --color-probe: blue, green, red on
 *                                                each Space that comes out of input0, and a cursor that moves
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "umdisplay.h"
#include "third_party/uhp/uhp_v1.h"

static int fails;
#define CHECK(c, ...) do { \
	if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

#define RAM_BASE 0x80000000ull
#define RAM_SIZE (64ull << 20)
#define SHM_OFF  (16ull << 20)
#define IN_OFF   (1ull << 20)
enum { NB = 3, W = 640, H = 400, W2 = 804, H2 = 601, NEV = 1024 };

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
	nanosleep(&ts, NULL);
}

/* ---- the guest ---- */
static uint8_t *ram;
static int ram_fd;
static struct umdisp_shm *S;
static struct umin_shm *I;
static struct umdisp_dev *D;
static struct umin_dev *IN;
static uint32_t *fb, spx;

static void *p2h(void *ctx, uint64_t pa, uint64_t len)
{
	(void)ctx;
	return pa >= RAM_BASE && len <= RAM_SIZE && pa - RAM_BASE <= RAM_SIZE - len ? ram + (pa - RAM_BASE) : NULL;
}
static void noirq(void *ctx) { (void)ctx; }

static int guest_open(const char *sock, uint32_t mhz)
{
	struct umdev_env ie = { .shm = ram + IN_OFF, .shm_size = umin_shm_size(NEV), .shm_pa = RAM_BASE + IN_OFF,
	                        .pa_to_hva = p2h, .ram_fd = ram_fd, .ram_phys_base = RAM_BASE, .ram_size = RAM_SIZE,
	                        .raise_irq = noirq };
	struct umdisp_config c;
	memset(&c, 0, sizeof(c));
	c.nmodes = 2;
	c.modes[0] = (struct umdisp_mode){ W, H, mhz, UMDISP_MODE_PREFERRED };
	c.modes[1] = (struct umdisp_mode){ W2, H2, mhz, 0 };
	c.vsync_thread = 1;
	c.uhp_path = sock;
	struct umdev_env de = ie;
	de.shm = ram + SHM_OFF;
	de.shm_pa = RAM_BASE + SHM_OFF;
	de.shm_size = umdisp_shm_size(&c);
	if (umin_create(&ie, NEV, 1, &IN))
		return -1;
	c.input = IN;
	I = (struct umin_shm *)(void *)(ram + IN_OFF);
	S = (struct umdisp_shm *)(void *)(ram + SHM_OFF);
	if (umdisp_create(&de, &c, &D))
		return -1;
	fb = (uint32_t *)(void *)((uint8_t *)S + S->fb_offset);
	spx = S->planes[0].stride / 4;
	return 0;
}

static void guest_close(void)
{
	umdisp_destroy(D);
	umin_destroy(IN);
	D = NULL;
	IN = NULL;
}

/* the guest draws while the host reads, as a real one does: not a race to report (-fsanitize=thread) */
#define DRAWS __attribute__((no_sanitize_thread))

DRAWS static void fill(int x0, int y0, int w, int h, uint32_t v)
{
	for (int y = y0; y < y0 + h; y++)
		for (int x = x0; x < x0 + w; x++)
			__atomic_store_n(&fb[(size_t)y * spx + (size_t)x], v, __ATOMIC_RELAXED);
	umdisp_notify(D, UMDISP_QUEUE_FRAMEDONE);   /* as the guest's driver does */
}

/* the whole screen, every pixel another colour (k) or one colour (0) */
DRAWS static void paint(int n, uint32_t v, uint32_t k)
{
	for (int i = 0; i < n; i++)
		fb[i] = v + (uint32_t)i * k;
}

DRAWS static void cursor_set(int on, int x, int y, int size, uint32_t v)
{
	uint32_t *img = (uint32_t *)(void *)((uint8_t *)S + S->cursor_offset);
	struct umdisp_plane *c = &S->planes[UMDISP_PLANE_CURSOR];
	for (int i = 0; i < size * (int)UMDISP_CURSOR_MAX && v; i++)
		img[i] = v;
	c->width = c->height = (uint32_t)size;
	c->hot_x = 3; c->hot_y = 2;
	c->x = x; c->y = y;
	c->format = UMDISP_FMT_ARGB8888;
	c->enable = (uint32_t)on;
	__atomic_fetch_add(&c->req_gen, 1, __ATOMIC_RELEASE);
}

/* the next event of input0 that is not a SYNC, waited for; type 0xffff: none came */
static struct umin_event ev_next(int ms)
{
	const struct umin_event *ring = (const struct umin_event *)(const void *)(ram + IN_OFF + I->ev_offset);
	for (const uint64_t t0 = now_ns(); now_ns() - t0 < (uint64_t)ms * 1000000ull; msleep(1))
		while (__atomic_load_n(&I->head, __ATOMIC_ACQUIRE) != I->tail) {
			const struct umin_event e = ring[I->tail % NEV];
			__atomic_store_n(&I->tail, I->tail + 1, __ATOMIC_RELEASE);
			if (e.type != UMIN_EV_SYNC)
				return e;
		}
	return (struct umin_event){ .type = 0xffff };
}
#define EV(t, c, v, X, Y) do { const struct umin_event e_ = ev_next(1000); \
	CHECK(e_.type == (t) && e_.code == (uint32_t)(c) && e_.value == (v) && e_.x == (X) && e_.y == (Y), \
	      "event type %u code %#x value %d at %d,%d", e_.type, e_.code, e_.value, e_.x, e_.y); } while (0)

/* ---- the UHP host ---- */
union msg {
	struct uhp_msg_hdr hdr;
	struct uhp_hello hello;
	struct uhp_display_event disp;
	struct uhp_configure cfg;
	struct uhp_configure_reject rej;
	struct uhp_visible vis;
	struct uhp_request_bufs req;
	struct uhp_reg_buf reg;
	struct uhp_bufs_failed fail;
	struct uhp_unreg_buf unreg;
	struct uhp_present pres;
	struct uhp_release rel;
	struct uhp_presented shown;
	struct uhp_cursor_shape shape;
	struct uhp_cursor_pos pos;
	uint8_t raw[UHP_MAX_PACKET_BYTES + 64];
};
struct hbuf { uint32_t id, serial, w, h; uint8_t *px; uint64_t seq; int unreg; };
static struct host {
	int fd, rx_fd, efd;
	uint32_t bw, bh, next_id, pad;
	struct hbuf b[64];
	int nb;
	uint32_t shadow[W2 * H2];
	uint8_t *ring;
	uint32_t ring_head;
	uint64_t ev_seq;
	union msg m;                            /* the last message received */
	struct uhp_present last;                /* the last PRESENT */
	uint64_t held;                          /* frames not released yet (auto: all but the newest are) */
	int npres, nfull, nunreg, nshape, npos;
	uint32_t cur[64 * 64];
	struct uhp_cursor_shape shape;
	struct uhp_cursor_pos pos;
} h;
static const char *g_sock;
static int g_sem;                               /* the ring's eventfd: a semaphore with a large count */
static _Atomic int g_slow;                      /* ms that taking memory lasts */

/* instead of libc's: um_falloc.h calls it for the host's files */
int fallocate(int fd, int mode, off_t off, off_t len)
{
	if (g_slow)
		msleep(g_slow);
	return (int)syscall(SYS_fallocate, fd, mode, off, len);
}

static int nfds_open(void)
{
	int n = 0;
	DIR *d = opendir("/proc/self/fd");
	while (d && readdir(d))
		n++;
	if (d)
		closedir(d);
	return n;
}

static void tx_raw(const void *b, size_t len, const int *fds, int nfd)
{
	union { char buf[CMSG_SPACE(32 * sizeof(int))]; struct cmsghdr align; } c;
	struct iovec iov = { (void *)(uintptr_t)b, len };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1 };
	memset(&c, 0, sizeof(c));
	if (nfd) {
		mh.msg_control = c.buf;
		mh.msg_controllen = CMSG_SPACE((size_t)nfd * sizeof(int));
		struct cmsghdr *k = CMSG_FIRSTHDR(&mh);
		k->cmsg_level = SOL_SOCKET;
		k->cmsg_type = SCM_RIGHTS;
		k->cmsg_len = CMSG_LEN((size_t)nfd * sizeof(int));
		memcpy(CMSG_DATA(k), fds, (size_t)nfd * sizeof(int));
	}
	const ssize_t r = sendmsg(h.fd, &mh, MSG_NOSIGNAL);
	(void)r;                                /* the other side may have closed: the test sees that when it reads */
}

static void hdr(void *m, uint16_t type, uint32_t size, uint16_t nfd)
{
	*(struct uhp_msg_hdr *)m = (struct uhp_msg_hdr){ .type = type, .flags = UHP_MSG_F_MUST_UNDERSTAND, .size = size,
	                                                 .fd_count = nfd };
}
#define TX(m, type, fds, nfd) do { hdr(&(m), type, sizeof(m), nfd); tx_raw(&(m), sizeof(m), fds, nfd); } while (0)

static int sealed(uint64_t size, int seals)
{
	const int fd = memfd_create("test-uhp", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0 || ftruncate(fd, (off_t)size) || fcntl(fd, F_ADD_SEALS, seals))
		exit(2);
	return fd;
}
#define SEALS (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)

/* one message: its type, 0 after ms without one, -1 on EOF. An fd that came with it is in h.rx_fd */
static int rx(int ms)
{
	union { char buf[CMSG_SPACE(4 * sizeof(int))]; struct cmsghdr align; } c;
	struct iovec iov = { &h.m, sizeof(h.m) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = c.buf, .msg_controllen = sizeof(c.buf) };
	struct pollfd p = { .fd = h.fd, .events = POLLIN };
	if (h.rx_fd >= 0)
		close(h.rx_fd);
	h.rx_fd = -1;
	if (poll(&p, 1, ms) <= 0)
		return 0;
	const ssize_t n = recvmsg(h.fd, &mh, MSG_CMSG_CLOEXEC);
	if (n <= 0)
		return -1;
	struct cmsghdr *k = CMSG_FIRSTHDR(&mh);
	if (k)
		memcpy(&h.rx_fd, CMSG_DATA(k), sizeof(int));
	CHECK(h.m.hdr.size == (uint32_t)n && h.m.hdr.flags == UHP_MSG_F_MUST_UNDERSTAND && !h.m.hdr.reserved0 &&
	      !h.m.hdr.reserved1 && h.m.hdr.fd_count == (k != NULL), "header of a message of type %u", h.m.hdr.type);
	return h.m.hdr.type;
}

static struct hbuf *buf_by(uint32_t id)
{
	for (int i = 0; i < h.nb; i++)
		if (h.b[i].id == id)
			return &h.b[i];
	return NULL;
}

static void release(struct hbuf *b, int status)
{
	struct { struct uhp_release r; struct uhp_presented p; } m;
	memset(&m, 0, sizeof(m));
	hdr(&m.r, UHP_MSG_RELEASE, sizeof(m.r), 0);
	m.r.buffer_id = b->id;
	m.r.frame_seq = m.p.frame_seq = b->seq;
	hdr(&m.p, UHP_MSG_PRESENTED, sizeof(m.p), 0);
	m.p.status = (uint32_t)status;
	m.p.time_source = UHP_TIME_SUBMIT_RETURN;
	m.p.present_ns = now_ns();
	tx_raw(&m, sizeof(m), NULL, 0);
	b->seq = 0;
}

/* a PRESENT, checked and taken into the shadow picture */
static void on_present(const struct uhp_present *p)
{
	struct hbuf *b = buf_by(p->buffer_id);
	h.npres++;
	h.nfull += p->flags == UHP_PRESENT_F_FULL;
	CHECK(b && !b->seq && !b->unreg && b->serial == p->serial, "PRESENT of buffer %u", p->buffer_id);
	CHECK(p->frame_seq == h.last.frame_seq + 1 && !p->target_ns && !(p->flags & ~UHP_PRESENT_F_FULL) &&
	      p->damage_count <= UHP_MAX_DAMAGE_RECTS && (p->flags || p->damage_count), "PRESENT %llu: flags %#x, %u rects",
	      (unsigned long long)p->frame_seq, p->flags, p->damage_count);
	h.last = *p;
	if (!b)
		return;
	b->seq = p->frame_seq;
	const uint32_t stride = b->w * 4 + h.pad;
	struct uhp_rect all = { 0, 0, (int32_t)b->w, (int32_t)b->h };
	for (uint32_t i = 0; i < (p->flags ? 1 : p->damage_count); i++) {
		const struct uhp_rect r = p->flags ? all : p->damage[i];
		const int ok = r.x >= 0 && r.y >= 0 && r.w > 0 && r.h > 0 && r.x + r.w <= all.w && r.y + r.h <= all.h;
		CHECK(ok, "damage %d,%d %dx%d", r.x, r.y, r.w, r.h);
		for (int y = r.y; ok && y < r.y + r.h; y++)
			memcpy(&h.shadow[(uint32_t)y * b->w + (uint32_t)r.x], b->px + (size_t)y * stride + (size_t)r.x * 4,
			       (size_t)r.w * 4);
	}
}

static int px_same(const uint8_t *p, uint32_t stride)
{
	for (uint32_t y = 0; y < h.bh; y++)
		for (uint32_t x = 0; x < h.bw; x++)
			if ((((const uint32_t *)(const void *)(p + (size_t)y * stride))[x] ^ fb[y * spx + x]) & 0xffffff)
				return 0;
	return 1;
}
static int shadow_same(void) { return px_same((const uint8_t *)h.shadow, h.bw * 4); }
static int last_whole(void)
{
	const struct hbuf *b = buf_by(h.last.buffer_id);
	return b && px_same(b->px, h.bw * 4 + h.pad);
}

/* read messages for ms, or until one of the type comes. Frames are kept as a compositor does: the newest is held, the
   one before released (hold 0), or none is (hold 1) */
static int pump(int type, int ms, int hold)
{
	const uint64_t end = now_ns() + (uint64_t)ms * 1000000ull;
	for (uint64_t t; (t = now_ns()) < end;) {
		const int r = rx((int)((end - t) / 1000000ull) + 1);
		if (r < 0)
			return -1;
		if (r == UHP_MSG_PRESENT) {
			struct hbuf *prev = h.last.buffer_id ? buf_by(h.last.buffer_id) : NULL;
			on_present(&h.m.pres);
			if (prev && prev->seq && !hold && prev->id != h.last.buffer_id)
				release(prev, UHP_PRESENT_SHOWN);
		} else if (r == UHP_MSG_UNREG_BUF) {
			struct hbuf *b = buf_by(h.m.unreg.buffer_id);
			CHECK(b && !b->unreg, "UNREG_BUF %u", h.m.unreg.buffer_id);
			if (b)
				b->unreg = 1;
			h.nunreg++;
		} else if (r == UHP_MSG_CURSOR_SHAPE) {
			h.nshape++;
			h.shape = h.m.shape;
			if (h.rx_fd >= 0) {
				const size_t len = (size_t)h.shape.size;
				const int s = fcntl(h.rx_fd, F_GET_SEALS);
				void *p = len && len <= sizeof(h.cur) ? mmap(NULL, len, PROT_READ, MAP_PRIVATE, h.rx_fd, 0) : MAP_FAILED;
				CHECK((s & SEALS) == SEALS && p != MAP_FAILED, "cursor memfd: seals %#x, %zu bytes", s, len);
				if (p != MAP_FAILED) {
					memcpy(h.cur, p, len);
					munmap(p, len);
				}
			}
		} else if (r == UHP_MSG_CURSOR_POS) {
			h.npos++;
			h.pos = h.m.pos;
		}
		if (r && r == type)
			return r;
	}
	return 0;
}

/* until the host's picture is the guest's */
static int settle(int hold)
{
	for (int i = 0; i < 100; i++) {
		if (h.npres && shadow_same())
			return 1;
		pump(0, 10, hold);
	}
	return 0;
}

static void host_connect(void)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", g_sock);
	memset(&h, 0, sizeof(h));
	h.rx_fd = h.efd = -1;
	h.next_id = 1;
	h.fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (h.fd < 0 || connect(h.fd, (struct sockaddr *)&sa, sizeof(sa))) {
		perror("connect");
		exit(2);
	}
	CHECK(rx(2000) == UHP_MSG_HELLO, "the first message is HELLO");
	CHECK(h.m.hello.hello_flags == (UHP_HELLO_F_DRAFT | UHP_DRAFT_REV << 16) && !h.m.hello.session_id &&
	      h.m.hello.caps == (UHP_CAP_MEMFD | UHP_CAP_CURSOR | UHP_CAP_INPUT_RING), "HELLO: flags %#x caps %#llx",
	      h.m.hello.hello_flags, (unsigned long long)h.m.hello.caps);
}

static void host_ack(uint64_t caps)
{
	static uint64_t session;
	struct uhp_hello a = { .major = UHP_VERSION_MAJOR, .hello_flags = UHP_HELLO_F_DRAFT | UHP_DRAFT_REV << 16,
	                       .session_id = ++session, .caps = caps, .max_displays = 1, .max_layers = 1,
	                       .cursor_max_w = 128, .cursor_max_h = 128 };
	int fds[2] = { -1, -1 }, n = 0;
	if (caps & UHP_CAP_INPUT_RING) {
		const int sem = g_sem;
		const size_t len = sizeof(struct uhp_input_shm_hdr) + 64 * 64;
		fds[0] = sealed(len, SEALS);
		fds[1] = h.efd = eventfd(sem ? 1u << 30 : 0, EFD_CLOEXEC | (sem ? EFD_SEMAPHORE : 0));
		h.ring = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
		*(struct uhp_input_shm_hdr *)(void *)h.ring = (struct uhp_input_shm_hdr){ .magic = UHP_INPUT_MAGIC,
			.version = UHP_INPUT_VERSION, .data_offset = 192, .entry_size = 64, .capacity = 64 };
		n = 2;
	}
	TX(a, UHP_MSG_HELLO_ACK, fds, n);
	if (n)
		close(fds[0]);
	struct uhp_display_event d = { .display_id = 0 };
	TX(d, UHP_MSG_DISPLAY_ADD, NULL, 0);
}

static void host_close(void)
{
	close(h.fd);
	if (h.rx_fd >= 0)
		close(h.rx_fd);
	if (h.efd >= 0)
		close(h.efd);
	if (h.ring)
		munmap(h.ring, sizeof(struct uhp_input_shm_hdr) + 64 * 64);
	for (int i = 0; i < h.nb; i++)
		munmap(h.b[i].px, (size_t)(h.b[i].w * 4 + 64) * h.b[i].h);
}

static void configure(uint32_t serial, uint32_t w, uint32_t hh)
{
	struct uhp_configure c = { .serial = serial, .width = w, .height = hh, .dpi = 96, .refresh_mhz = 60000 };
	TX(c, UHP_MSG_CONFIGURE, NULL, 0);
}
static void visible(uint32_t on)
{
	struct uhp_visible v = { .visible = on };
	TX(v, UHP_MSG_VISIBLE, NULL, 0);
}

/* the buffers for a request: each behind 16 KiB of something else, rows with 64 bytes of padding */
static void give(const struct uhp_request_bufs *q)
{
	h.bw = q->width;
	h.bh = q->height;
	h.pad = 64;
	const uint64_t stride = q->width * 4 + h.pad, size = stride * q->height;
	for (uint32_t i = 0; i < q->count; i++) {
		int fd = sealed(16384 + size, SEALS);
		struct hbuf *b = &h.b[h.nb++];
		*b = (struct hbuf){ .id = h.next_id++, .serial = q->serial, .w = q->width, .h = q->height };
		b->px = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 16384);
		struct uhp_reg_buf r = { .request_id = q->request_id, .serial = q->serial, .buffer_id = b->id,
		                         .kind = UHP_BUF_MEMFD, .fourcc = UHP_FOURCC_XRGB8888, .width = q->width,
		                         .height = q->height, .plane_count = 1,
		                         .planes = { { .stride = (uint32_t)stride, .offset = 16384, .size = size } } };
		TX(r, UHP_MSG_REG_BUF, &fd, 1);
		close(fd);
	}
}

/* connected and showing, the first frame taken */
static void host_up(uint64_t caps)
{
	host_connect();
	host_ack(caps);
	configure(1, W, H);
	visible(1);
	CHECK(pump(UHP_MSG_REQUEST_BUFS, 2000, 0) == UHP_MSG_REQUEST_BUFS, "REQUEST_BUFS");
	give(&h.m.req);
	CHECK(pump(UHP_MSG_PRESENT, 2000, 0) == UHP_MSG_PRESENT && h.nfull == 1, "the first frame is FULL");
	CHECK(settle(0), "the picture");
}

static void ev_send(struct uhp_input_event e)
{
	struct uhp_input_shm_hdr *r = (struct uhp_input_shm_hdr *)(void *)h.ring;
	e.seq = ++h.ev_seq;
	e.time_ns = now_ns();
	((struct uhp_input_event *)(void *)(h.ring + 192))[h.ring_head++ % 64] = e;
	__atomic_store_n(&r->head, h.ring_head, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	const uint64_t one = 1;
	if (__atomic_load_n(&r->consumer_sleeping, __ATOMIC_ACQUIRE) && write(h.efd, &one, 8) != 8)
		exit(2);
}
static void key(uint16_t usage, uint8_t down)
{
	ev_send((struct uhp_input_event){ .type = UHP_IN_KEY, .u.key = { 7, usage, down, 0, 0 } });
}
static void ptr(int type, double x, double y, uint32_t buttons)
{
	ev_send((struct uhp_input_event){ .type = (uint16_t)type,
	                                  .u.ptr_abs = { (int32_t)(x * 65536), (int32_t)(y * 65536), buttons } });
}

/* ---- the checks ---- */
#define CAPS (UHP_CAP_MEMFD | UHP_CAP_CURSOR | UHP_CAP_INPUT_RING)

static void t_policy(const char *run)
{
	char dir[300], p[400];
	struct umdisp_uhp *u = NULL;
	struct stat st;
	snprintf(dir, sizeof(dir), "%s/open", run);
	snprintf(p, sizeof(p), "%s/s", dir);
	CHECK(umdisp_uhp_open(p, &u) == -2, "a missing directory is refused");
	mkdir(dir, 0755);
	chmod(dir, 0755);
	CHECK(umdisp_uhp_open(p, &u) == -1, "a directory others can enter is refused");
	CHECK(stat(p, &st), "and no socket is made there");
	CHECK(umdisp_uhp_open(g_sock, &u) < 0, "a path in use is refused");
	CHECK(!stat(g_sock, &st) && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600, "socket mode %o", st.st_mode);
}

static void t_start(void)
{
	host_connect();
	host_ack(CAPS);
	key(0x04, 1);                           /* before any frame */
	EV(UMIN_EV_KEY, 0x70004, 1, 0, 0);
	key(0x04, 0);
	EV(UMIN_EV_KEY, 0x70004, 0, 0, 0);
	configure(1, 1280, 720);
	CHECK(pump(UHP_MSG_CONFIGURE_REJECT, 1000, 0) == UHP_MSG_CONFIGURE_REJECT && h.m.rej.serial == 1 &&
	      h.m.rej.reason == UHP_CFG_REJECT_FIXED_SIZE && h.m.rej.width == W && h.m.rej.height == H,
	      "another size is refused with ours: %ux%u", h.m.rej.width, h.m.rej.height);
	configure(2, W, H);
	CHECK(pump(UHP_MSG_REQUEST_BUFS, 1000, 0) == UHP_MSG_REQUEST_BUFS, "REQUEST_BUFS");
	const struct uhp_request_bufs q = h.m.req;
	CHECK(q.serial == 2 && q.count == 3 && q.kinds_mask == 1u << UHP_BUF_MEMFD && q.usage == UHP_USAGE_CPU_WRITE &&
	      q.format_count == 1 && q.formats[0].fourcc == UHP_FOURCC_XRGB8888 && q.width == W && q.height == H,
	      "its fields");
	CHECK(!pump(0, 200, 0) && !h.npres, "nothing while the host takes its time");
	give(&q);
	pump(0, 100, 0);
	CHECK(!h.npres, "no frame while not visible");
	visible(1);
	CHECK(pump(UHP_MSG_PRESENT, 1000, 0) == UHP_MSG_PRESENT && h.nfull == 1, "VISIBLE: a FULL frame");
	CHECK(settle(0) && last_whole(), "the picture");
	host_close();
}

static void t_damage(void)
{
	host_up(CAPS);
	pump(0, 50, 0);
	const int full0 = h.nfull;
	srand(1);
	int whole = 0, got = 0;
	for (int i = 0; i < 60; i++) {
		const int x = rand() % (W - 90), y = rand() % (H - 90);
		const int n0 = h.npres;
		fill(x, y, 1 + rand() % 90, 1 + rand() % 90, (uint32_t)rand() & 0xffffff);
		const int ok = settle(0);
		whole += last_whole();
		got += ok && h.npres > n0;
	}
	CHECK(got == 60 && whole == 60 && h.nfull == full0, "60 changes: %d shown, %d buffers whole, %d FULL", got, whole,
	      h.nfull - full0);
	for (int i = 0; i < 40; i++)            /* more places than a PRESENT has rectangles */
		fill((i * 7 % 10) * 64 + 5, (i % 6) * 64 + 5, 3, 3, 0xff00ffu - (uint32_t)i * 999);
	CHECK(settle(0) && last_whole() && h.nfull == full0, "40 small changes");

	/* no free buffer */
	struct hbuf *b0 = buf_by(h.last.buffer_id);
	release(b0, UHP_PRESENT_SHOWN);
	h.last.buffer_id = 0;
	for (int i = 0; i < 3; i++) {
		fill(10 + i * 100, 10, 50, 50, 0x123456u + (uint32_t)i);
		CHECK(pump(UHP_MSG_PRESENT, 1000, 1) == UHP_MSG_PRESENT, "frame %d of 3 held", i);
		pump(0, 30, 1);                 /* a look and a vblank may each send a part */
	}
	const int n0 = h.npres;
	fill(300, 300, 40, 40, 0xabcdef);
	pump(0, 150, 1);
	int held = 0;
	struct hbuf *old = NULL;
	for (int i = 0; i < h.nb; i++)
		if (h.b[i].seq) {
			held++;
			old = !old || h.b[i].seq < old->seq ? &h.b[i] : old;
		}
	CHECK(held == 3 && h.npres == n0 && !shadow_same(), "%d held: nothing is sent", held);
	release(old, UHP_PRESENT_SHOWN);
	CHECK(pump(UHP_MSG_PRESENT, 500, 1) == UHP_MSG_PRESENT && shadow_same() && last_whole() && h.nfull == full0,
	      "one released: the kept damage comes with no new change");
	for (int i = 0; i < h.nb; i++)
		if (h.b[i].seq && h.b[i].id != h.last.buffer_id)
			release(&h.b[i], UHP_PRESENT_SHOWN);

	/* hidden, dropped */
	visible(0);
	pump(0, 50, 0);
	const int n1 = h.npres;
	fill(0, 0, W, 20, 0x777777);
	pump(0, 100, 0);
	CHECK(h.npres == n1, "hidden: no frames");
	visible(1);
	CHECK(pump(UHP_MSG_PRESENT, 500, 0) == UHP_MSG_PRESENT && h.last.flags && shadow_same(), "visible: a FULL frame");
	pump(0, 50, 0);
	visible(0);
	visible(1);
	CHECK(pump(UHP_MSG_PRESENT, 500, 0) == UHP_MSG_PRESENT && h.last.flags, "visible again, no change: a FULL frame");
	pump(0, 50, 0);
	release(buf_by(h.last.buffer_id), UHP_PRESENT_DROPPED);
	CHECK(pump(UHP_MSG_PRESENT, 500, 0) == UHP_MSG_PRESENT && h.last.flags, "DROPPED, nothing newer: the picture again");
	const int n2 = h.npres;
	pump(0, 100, 0);
	CHECK(h.npres == n2, "and then nothing without a change");

	/* new configurations: the newest counts */
	configure(5, W, H);
	CHECK(pump(UHP_MSG_REQUEST_BUFS, 500, 0) == UHP_MSG_REQUEST_BUFS && h.m.req.serial == 5, "request for serial 5");
	const struct uhp_request_bufs q5 = h.m.req;
	fill(20, 200, 30, 30, 0x00ff00);
	CHECK(settle(0) && h.last.serial == 1, "the old buffers work until the new ones are there");
	configure(6, W, H);
	CHECK(pump(UHP_MSG_REQUEST_BUFS, 500, 0) == UHP_MSG_REQUEST_BUFS && h.m.req.serial == 6, "request for serial 6");
	const struct uhp_request_bufs q6 = h.m.req;
	give(&q5);                              /* late, for a serial passed over */
	struct uhp_bufs_failed f = { .request_id = q6.request_id, .reason = UHP_BUF_FAIL_ALLOC_FAILED };
	pump(0, 50, 0);
	CHECK(h.nunreg == 3, "the late ones are given back: %d", h.nunreg);
	TX(f, UHP_MSG_BUFS_FAILED, NULL, 0);
	fill(20, 240, 30, 30, 0x0000ff);
	CHECK(settle(0) && h.last.serial == 1, "no new buffers: the old ones go on");
	configure(7, W, H);
	CHECK(pump(UHP_MSG_REQUEST_BUFS, 500, 0) == UHP_MSG_REQUEST_BUFS && h.m.req.serial == 7, "request for serial 7");
	give(&h.m.req);
	CHECK(pump(UHP_MSG_PRESENT, 500, 0) == UHP_MSG_PRESENT && h.last.serial == 7 && h.last.flags && last_whole() &&
	      h.nunreg == 6, "new buffers: a FULL frame, the old ones given back (%d)", h.nunreg);

	/* the guest sets another mode: 804x601 is shown as 800x600 */
	struct umdisp_plane *p = &S->planes[0];
	paint(W2 * H2, 0x404040, 0);
	S->cur_mode = 1;
	p->width = W2; p->height = H2; p->stride = W2 * 4;
	spx = W2;
	__atomic_fetch_add(&S->mode_gen, 1, __ATOMIC_RELEASE);
	__atomic_fetch_add(&p->req_gen, 1, __ATOMIC_RELEASE);
	CHECK(pump(UHP_MSG_CONFIGURE_REJECT, 500, 0) == UHP_MSG_CONFIGURE_REJECT && h.m.rej.serial == 7 &&
	      h.m.rej.width == 800 && h.m.rej.height == 600, "a mode of the guest: %ux%u", h.m.rej.width, h.m.rej.height);
	configure(8, 800, 600);
	CHECK(pump(UHP_MSG_REQUEST_BUFS, 500, 0) == UHP_MSG_REQUEST_BUFS && h.m.req.width == 800, "its buffers");
	give(&h.m.req);
	CHECK(pump(UHP_MSG_PRESENT, 500, 0) == UHP_MSG_PRESENT && h.last.flags && settle(0), "its picture");
	fill(790, 590, 14, 11, 0xff8000);
	CHECK(settle(0) && last_whole(), "a change at the edge that is cut");
	const int n3 = h.npres;
	fill(801, 100, 3, 100, 0xffffff);       /* columns the host does not have, in a tile it has */
	pump(0, 100, 0);
	CHECK(h.npres <= n3 + 2 && shadow_same(), "the columns cut off");
	S->cur_mode = 0;
	p->width = W; p->height = H; p->stride = W * 4;
	spx = W;
	__atomic_fetch_add(&S->mode_gen, 1, __ATOMIC_RELEASE);
	__atomic_fetch_add(&p->req_gen, 1, __ATOMIC_RELEASE);
	CHECK(pump(UHP_MSG_CONFIGURE_REJECT, 500, 0) == UHP_MSG_CONFIGURE_REJECT && h.m.rej.width == W, "and back");
	host_close();
	paint(W * H, 0x203040, 0);
}

static void t_cursor(void)
{
	host_up(CAPS);
	pump(0, 50, 0);
	int n0 = h.npres;
	cursor_set(1, 100, 50, 16, 0x80402010);
	CHECK(pump(UHP_MSG_CURSOR_POS, 500, 0) == UHP_MSG_CURSOR_POS && h.nshape == 1 && h.shape.width == 16 &&
	      h.shape.height == 16 && h.shape.hot_x == 3 && h.shape.hot_y == 2 && h.shape.format == UHP_FOURCC_ARGB8888 &&
	      h.cur[0] == 0x80402010 && h.cur[255] == 0x80402010, "the cursor's image");
	CHECK(h.pos.visible && h.pos.x_fp16 == 100 << 16 && h.pos.y_fp16 == 50 << 16 && h.pos.serial == 1,
	      "its hot spot at %d,%d", h.pos.x_fp16 >> 16, h.pos.y_fp16 >> 16);
	cursor_set(1, 1, 1, 16, 0);             /* the image's corner is outside the screen */
	CHECK(pump(UHP_MSG_CURSOR_POS, 500, 0) == UHP_MSG_CURSOR_POS && h.nshape == 1 && h.pos.x_fp16 == 1 << 16, "moved");
	cursor_set(1, 1, 1, 24, 0xffffffff);
	CHECK(pump(UHP_MSG_CURSOR_SHAPE, 500, 0) == UHP_MSG_CURSOR_SHAPE && h.shape.width == 24, "another image");
	cursor_set(0, 1, 1, 24, 0);
	CHECK(pump(UHP_MSG_CURSOR_POS, 500, 0) == UHP_MSG_CURSOR_POS && !h.pos.visible, "hidden");
	CHECK(h.npres == n0, "no frame for the cursor");
	host_close();

	/* a host without a cursor: it is in the picture, and gone from its old place when it moves */
	host_up(UHP_CAP_MEMFD);
	const uint32_t under = fb[0];
	cursor_set(1, 100, 50, 16, 0xffffffff);
	for (int i = 0; i < 50 && h.shadow[52 * W + 100] != 0xffffff; i++)
		pump(0, 10, 0);
	CHECK((h.shadow[52 * W + 100] & 0xffffff) == 0xffffff && !h.nshape && !h.npos, "drawn in");
	cursor_set(1, 400, 300, 16, 0);
	for (int i = 0; i < 50 && (h.shadow[302 * W + 400] & 0xffffff) != 0xffffff; i++)
		pump(0, 10, 0);
	CHECK((h.shadow[302 * W + 400] & 0xffffff) == 0xffffff && h.shadow[52 * W + 100] == under, "moved in the picture");
	cursor_set(0, 400, 300, 16, 0);
	CHECK(settle(0) && last_whole(), "and gone");
	host_close();
}

static void t_input(void)
{
	host_up(CAPS);
	key(0x2c, 1);
	key(0x2c, 1);                           /* a repeat is not passed on */
	key(0x2c, 0);
	EV(UMIN_EV_KEY, 0x7002c, 1, 0, 0);
	EV(UMIN_EV_KEY, 0x7002c, 0, 0, 0);
	ptr(UHP_IN_POINTER_ABS, 100.5, 50.25, 0);
	EV(UMIN_EV_ABS, 0, 0, 100, 50);
	ptr(UHP_IN_POINTER_ABS, 5000, -7, UHP_BTN_LEFT | UHP_BTN_MIDDLE);
	EV(UMIN_EV_ABS, 0, 0, W - 1, 0);
	EV(UMIN_EV_BUTTON, 0, 1, 0, 0);
	EV(UMIN_EV_BUTTON, 2, 1, 0, 0);
	ptr(UHP_IN_POINTER_REL, -9, 30.5, UHP_BTN_LEFT);
	EV(UMIN_EV_ABS, 0, 0, W - 10, 30);
	EV(UMIN_EV_BUTTON, 2, 0, 0, 0);
	ev_send((struct uhp_input_event){ .type = UHP_IN_SCROLL, .u.scroll = { .dx_120 = -60, .dy_120 = 240 } });
	EV(UMIN_EV_SCROLL, 0, 0, -60, 240);
	key(0xe1, 1);
	EV(UMIN_EV_KEY, 0x700e1, 1, 0, 0);
	ev_send((struct uhp_input_event){ .type = UHP_IN_RESET, .u.reset = { .buttons = UHP_BTN_RIGHT } });
	EV(UMIN_EV_RESET, 0, 0, 0, 0);
	EV(UMIN_EV_BUTTON, 1, 1, 0, 0);
	for (int i = 0; i < 300; i++) {         /* round the ring, four at a time */
		key((uint16_t)(4 + i % 20), 1);
		key((uint16_t)(4 + i % 20), 0);
		EV(UMIN_EV_KEY, 0x70004 + i % 20, 1, 0, 0);
		EV(UMIN_EV_KEY, 0x70004 + i % 20, 0, 0, 0);
	}
	fill(0, 0, 8, 8, 0x999999);
	CHECK(pump(UHP_MSG_PRESENT, 500, 0) == UHP_MSG_PRESENT && h.last.input_seq == h.ev_seq, "input_seq %llu of %llu",
	      (unsigned long long)h.last.input_seq, (unsigned long long)h.ev_seq);
	key(0x05, 1);
	EV(UMIN_EV_KEY, 0x70005, 1, 0, 0);
	host_close();
	EV(UMIN_EV_RESET, 0, 0, 0, 0);
}

static void t_stuck(void)
{
	host_up(CAPS);
	cursor_set(1, 50, 50, 16, 0xffffffff);
	const uint64_t v0 = __atomic_load_n(&S->vblank_count, __ATOMIC_ACQUIRE);
	for (int i = 0; i < 2500; i++) {        /* 2.5 s: more positions than the socket holds */
		cursor_set(1, 50 + i % 500, 50, 16, 0);
		if (i % 100 == 0)
			fill(0, 300, 64, 64, (uint32_t)i * 77);
		msleep(1);
	}
	const uint64_t v = __atomic_load_n(&S->vblank_count, __ATOMIC_ACQUIRE) - v0;
	CHECK(v > 400, "the host does not read: %llu vblanks in 2.5 s", (unsigned long long)v);
	cursor_set(1, 333, 44, 16, 0);
	CHECK(settle(0), "then it reads: the picture");
	pump(0, 100, 0);
	CHECK(h.pos.x_fp16 == 333 << 16 && h.pos.y_fp16 == 44 << 16, "and the cursor's last place (%d positions)", h.npos);
	cursor_set(0, 0, 0, 16, 0);
	host_close();
}

/* CPU time of the thread umdisp-uhp so far, ms. The file stays open: also readable with no fds left */
static double uhp_cpu(void)
{
	static int fd = -1;
	char p[300], b[64] = "";
	DIR *d = fd < 0 ? opendir("/proc/self/task") : NULL;
	for (struct dirent *e; d && fd < 0 && (e = readdir(d));) {
		snprintf(p, sizeof(p), "/proc/self/task/%s/comm", e->d_name);
		const int c = open(p, O_RDONLY | O_CLOEXEC);
		const ssize_t n = c < 0 ? 0 : read(c, b, sizeof(b) - 1);
		if (c >= 0)
			close(c);
		if (n > 0 && !strncmp(b, "umdisp-uhp", 10)) {
			snprintf(p, sizeof(p), "/proc/self/task/%s/schedstat", e->d_name);
			fd = open(p, O_RDONLY | O_CLOEXEC);
		}
	}
	if (d)
		closedir(d);
	const ssize_t n = pread(fd, b, sizeof(b) - 1, 0);
	CHECK(n > 0, "the thread's schedstat");
	return n > 0 ? strtod(b, NULL) / 1e6 : 0;
}

static int raw_connect(void)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", g_sock);
	const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	return connect(fd, (struct sockaddr *)&sa, sizeof(sa)) ? -1 : fd;
}

static void t_files(void)
{
	/* three pictures 1 GiB into one file */
	const uint64_t at = 1ull << 30, size = ((uint64_t)W * 4 + 64) * H, step = (size + 16383) & ~16383ull;
	host_up(CAPS);
	configure(2, W, H);
	CHECK(pump(UHP_MSG_REQUEST_BUFS, 500, 0) == UHP_MSG_REQUEST_BUFS, "REQUEST_BUFS");
	const struct uhp_request_bufs q = h.m.req;
	const int fd = sealed(at + NB * step, SEALS);
	g_slow = 200;
	const uint64_t v0 = __atomic_load_n(&S->vblank_count, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < NB; i++) {
		struct hbuf *b = &h.b[h.nb++];
		*b = (struct hbuf){ .id = 50 + i, .serial = 2, .w = W, .h = H };
		b->px = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, (off_t)(at + i * step));
		struct uhp_reg_buf g = { .request_id = q.request_id, .serial = 2, .buffer_id = b->id, .kind = UHP_BUF_MEMFD,
		                         .fourcc = UHP_FOURCC_XRGB8888, .width = W, .height = H, .plane_count = 1,
		                         .planes = { { .stride = W * 4 + 64, .offset = at + i * step, .size = size } } };
		TX(g, UHP_MSG_REG_BUF, &fd, 1);
	}
	msleep(500);                            /* the second of three: each takes 200 ms */
	const uint64_t v = __atomic_load_n(&S->vblank_count, __ATOMIC_ACQUIRE) - v0;
	CHECK(v > 90, "%llu vblanks in 500 ms (240 Hz) while memory is taken", (unsigned long long)v);
	CHECK(pump(UHP_MSG_PRESENT, 1000, 0) == UHP_MSG_PRESENT && h.last.serial == 2 && last_whole(), "the picture in them");
	g_slow = 0;
	struct stat st;
	CHECK(h.nunreg == 3 && !fstat(fd, &st) && (uint64_t)st.st_blocks * 512 <= NB * step,
	      "three pictures 1 GiB into a file: %lld KiB of memory", (long long)st.st_blocks / 2);
	close(fd);
	host_close();

	/* an eventfd that stays readable */
	g_sem = 1;
	host_up(CAPS);
	g_sem = 0;
	key(0x04, 1);
	key(0x04, 0);
	EV(UMIN_EV_KEY, 0x70004, 1, 0, 0);
	EV(UMIN_EV_KEY, 0x70004, 0, 0, 0);
	pump(0, 50, 0);
	double c = uhp_cpu();
	pump(0, 500, 0);
	c = uhp_cpu() - c;
	CHECK(c < 50, "a semaphore as eventfd: %.1f ms of CPU in 500 ms", c);
	host_close();
	msleep(50);

	/* no fd left for a host that connects */
	struct rlimit l, l0;
	getrlimit(RLIMIT_NOFILE, &l0);
	l = l0;
	l.rlim_cur = 3;
	int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", g_sock);
	c = uhp_cpu();
	setrlimit(RLIMIT_NOFILE, &l);
	CHECK(!connect(s, (struct sockaddr *)&sa, sizeof(sa)), "connect");
	msleep(500);
	setrlimit(RLIMIT_NOFILE, &l0);
	c = uhp_cpu() - c;
	CHECK(c < 50, "no fds left: %.1f ms of CPU in 500 ms", c);
	struct pollfd p = { .fd = s, .events = POLLIN };
	CHECK(poll(&p, 1, 2000) == 1 && (p.revents & POLLIN), "then the host gets its HELLO");

	/* it says nothing; the next one waits for its place */
	const uint64_t t0 = now_ns();
	const int s2 = raw_connect();
	const struct timeval lim = { .tv_sec = 8 };
	union msg m;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &lim, sizeof(lim));
	CHECK(s2 >= 0 && recv(s, &m, sizeof(m), 0) > 0 && !recv(s, &m, sizeof(m), 0), "a silent host is closed");
	const double t = (double)(now_ns() - t0) / 1e9;
	CHECK(t > 3.5 && t < 6, "after %.1f s", t);
	p.fd = s2;
	CHECK(poll(&p, 1, 1000) == 1 && (p.revents & POLLIN), "the next one has its place");
	close(s);
	close(s2);
}

/* every case on its own connection, up and showing: the display must end it */
static int bad_case(int k)
{
	static uint8_t big[UHP_MAX_PACKET_BYTES + 64];
	struct uhp_visible v = { .visible = 1 };
	struct uhp_input_shm_hdr *r = (struct uhp_input_shm_hdr *)(void *)h.ring;
	struct hbuf *b = buf_by(h.last.buffer_id);
	int fds[20];
	const uint64_t size = (uint64_t)W * 4 * H;
	struct uhp_reg_buf g = { .request_id = 2, .serial = 2, .buffer_id = 90, .kind = UHP_BUF_MEMFD,
	                         .fourcc = UHP_FOURCC_XRGB8888, .width = W, .height = H, .plane_count = 1,
	                         .planes = { { .stride = W * 4, .size = size } } };
	hdr(&v, UHP_MSG_VISIBLE, sizeof(v), 0);
	if ((k >= 20 && k < 38) || k == 39) {                /* buffers that must not be taken */
		configure(2, W, H);
		pump(UHP_MSG_REQUEST_BUFS, 500, 0);
		int seals = SEALS, nfd = 1;
		uint64_t len = size;
		switch (k) {
		case 20: seals = F_SEAL_SHRINK | F_SEAL_SEAL; break;
		case 21: seals = SEALS | F_SEAL_WRITE; break;
		case 22: seals = SEALS | F_SEAL_FUTURE_WRITE; break;
		case 23: len = size - 4096; break;
		case 24: g.planes[0].stride = W * 4 - 4; break;
		case 25: g.planes[0].stride = 0xfffffffc; break;
		case 26: g.planes[0].offset = ~0ull - 16383; break;
		case 27: g.planes[0].offset = 4096; len = size + 4096; break;
		case 28: g.planes[0].fd_index = 1; break;
		case 29: g.width = W + 8; g.planes[0].stride = (W + 8) * 4; len = g.planes[0].size = (W + 8) * 4 * H; break;
		case 30: g.fourcc = UHP_FOURCC_XBGR8888; break;
		case 31: g.buffer_id = h.b[0].id; break;
		case 32: g.request_id = 99; break;
		case 33: nfd = 0; break;
		case 34: nfd = 2; break;
		case 35: g.reserved = 1; break;
		case 36: g.planes[0].size = 0; break;
		case 37: g.height = 0; break;
		case 39: g.planes[0].stride += 4100; len = g.planes[0].size = (uint64_t)g.planes[0].stride * H; break;
		}
		fds[0] = sealed(len, seals);
		fds[1] = eventfd(0, EFD_CLOEXEC);
		hdr(&g, UHP_MSG_REG_BUF, sizeof(g), nfd == 2 ? 2 : 1);
		tx_raw(&g, sizeof(g), fds, nfd);
		close(fds[0]);
		close(fds[1]);
		return 1;
	}
	switch (k) {
	case 0: v.hdr.type = 999; break;                         /* unknown, must be understood */
	case 1: v.hdr.flags = 0; break;
	case 2: v.hdr.flags = 3; break;
	case 3: v.hdr.reserved1 = 1; break;
	case 4: v.hdr.size = 16; break;
	case 5: v.hdr.size = 32; break;                          /* more than the packet */
	case 6: v.hdr.fd_count = 1; break;                       /* none came */
	case 7: v.visible = 2; break;
	case 8: v.display_id = 1; break;
	case 9: v.hdr.type = UHP_MSG_PRESENT; break;             /* not a host's message */
	case 10: tx_raw(&v, sizeof(v) - 1, NULL, 0); return 1;
	case 38: tx_raw(&v, sizeof(v), &h.efd, 1); return 1;     /* an fd no message has */
	case 11: memset(big, 0, sizeof(big)); tx_raw(big, sizeof(big), NULL, 0); return 1;
	case 12:                                                 /* fds nobody asked for, more than a packet may have */
		for (int i = 0; i < 20; i++)
			fds[i] = h.efd;
		tx_raw(&v, sizeof(v), fds, 20);
		return 1;
	case 13: b->seq += 1; release(b, 0); return 1;           /* not the frame it holds */
	case 14: b->seq = 1000; b->id = 77; release(b, 0); return 1;
	case 15: configure(1, W, H); return 1;                   /* a serial again */
	case 16: host_ack(UHP_CAP_MEMFD); return 1;              /* twice */
	case 17: {
		const uint64_t one = 1;
		__atomic_store_n(&r->head, 1000, __ATOMIC_RELEASE);
		if (write(h.efd, &one, 8) != 8)
			exit(2);
		return 1;
	}
	case 18: ev_send((struct uhp_input_event){ .type = 77 }); return 1;
	case 19: {                                               /* a good message, then a bad one: neither is done */
		struct uhp_visible two[2] = { { .visible = 0 }, { .visible = 9 } };
		hdr(&two[0], UHP_MSG_VISIBLE, sizeof(two[0]), 0);
		hdr(&two[1], UHP_MSG_VISIBLE, sizeof(two[1]), 0);
		tx_raw(two, sizeof(two), NULL, 0);
		return 1;
	}
	case 40: return 0;
	}
	tx_raw(&v, sizeof(v), NULL, 0);
	return 1;
}

static void t_bad(void)
{
	int k = 0;
	for (;; k++) {
		host_up(CAPS);
		const int more = bad_case(k);
		if (more)
			CHECK(pump(0, 1000, 0) == -1, "bad case %d: the connection goes on", k);
		host_close();
		if (!more)
			break;
	}
	/* a HELLO_ACK that does not fit */
	for (int i = 0; i < 6; i++) {
		struct uhp_hello a = { .major = UHP_VERSION_MAJOR, .hello_flags = UHP_HELLO_F_DRAFT | UHP_DRAFT_REV << 16,
		                       .session_id = 5, .caps = UHP_CAP_MEMFD, .max_displays = 1, .max_layers = 1 };
		int fds[2] = { sealed(4096, SEALS), sealed(4096, SEALS) }, n = 0;
		host_connect();
		switch (i) {
		case 0: a.hello_flags = UHP_HELLO_F_DRAFT | 3u << 16; break;
		case 1: a.session_id = 0; break;
		case 2: a.caps = UHP_CAP_CURSOR; break;
		case 3: a.caps |= UHP_CAP_DMABUF; break;             /* we did not offer it */
		case 4: a.caps |= UHP_CAP_INPUT_RING; n = 2; break;  /* the second is not an eventfd */
		case 5: a.caps |= UHP_CAP_INPUT_RING; n = 2; close(fds[1]); fds[1] = eventfd(0, EFD_CLOEXEC); break;   /* zeros */
		}
		TX(a, UHP_MSG_HELLO_ACK, fds, n);
		close(fds[0]);
		close(fds[1]);
		CHECK(pump(0, 1000, 0) == -1, "bad HELLO_ACK %d: the connection goes on", i);
		host_close();
	}
	/* an unknown message that need not be understood is passed over, its fd closed */
	host_up(CAPS);
	struct uhp_visible v = { .visible = 7 };
	int fd = eventfd(0, EFD_CLOEXEC);
	hdr(&v, 999, sizeof(v), 1);
	v.hdr.flags = 0;
	tx_raw(&v, sizeof(v), &fd, 1);
	close(fd);
	fill(9, 9, 9, 9, 0x31415);
	CHECK(pump(0, 50, 0) == 0 && settle(0), "an unknown message is passed over");
	host_close();
	printf("bad packets, files and ring values: %d + 6 cases\n", k);
}

/* the guest of uhp-ref-host --color-probe */
static int probe(const char *sock, int seconds)
{
	static const uint32_t col[3] = { 0x2040f0, 0x20f040, 0xf03020 };
	if (guest_open(sock, 60000))
		return 2;
	fill(0, 0, W, H, col[0]);
	unsigned phase = 0, n = 0;
	for (const uint64_t t0 = now_ns(); now_ns() - t0 < (uint64_t)seconds * 1000000000ull; n++) {
		const struct umin_event e = ev_next(16);
		if (e.type == UMIN_EV_KEY && e.code == 0x7002c && e.value)
			fill(0, 0, W, H, col[++phase % 3]);
		cursor_set(1, 20 + (int)(n % 200), 20, 16, n ? 0 : 0xffffffff);
	}
	printf("probe: %u colour changes\n", phase);
	guest_close();
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 2)
		return 2;
	ram_fd = memfd_create("test-ram", MFD_CLOEXEC);
	if (ram_fd < 0 || ftruncate(ram_fd, (off_t)RAM_SIZE))
		return 2;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, ram_fd, 0);
	if (ram == MAP_FAILED)
		return 2;
	if (argc == 5 && !strcmp(argv[2], "--probe"))
		return probe(argv[3], atoi(argv[4]));
	char run[256], sock[300];
	mkdir(argv[1], 0755);
	snprintf(run, sizeof(run), "%s/uhp-XXXXXX", argv[1]);   /* the display never unlinks its socket */
	if (!mkdtemp(run))
		return 2;
	snprintf(sock, sizeof(sock), "%s/s.sock", run);
	g_sock = sock;
	if (guest_open(sock, 240000))
		return 2;
	paint(W * H, 0x203040, 7);
	t_policy(run);
	t_start();
	msleep(50);
	uhp_cpu();                              /* opens its file */
	const int fds0 = nfds_open();
	t_damage();
	t_cursor();
	t_input();
	t_stuck();
	t_files();
	t_bad();
	msleep(50);
	CHECK(nfds_open() == fds0, "fds: %d, %d before", nfds_open(), fds0);
	host_up(CAPS);                          /* closed with a host connected */
	guest_close();
	CHECK(pump(0, 1000, 0) == -1, "the display's end closes the connection");
	host_close();
	printf("test_uhp: %s\n", fails ? "FAILED" : "ok");
	return fails != 0;
}
