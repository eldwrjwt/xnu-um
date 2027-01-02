/*
 * umview --window and the share v3 input messages, host only (no guest): a memfd stands in for guest RAM, display0
 * runs its vsync thread with share= and an input0 ring, and the test plays the viewer.
 *
 *   protocol (no SDL needed): a raw client checks the HELLO, sends every kind of INPUT message and finds the events in
 *     input0's ring (the pointer clamped to the mode); a key held at disconnect is released; each malformed message
 *     (short, unknown type, oversized, a field out of range) closes the connection and pushes nothing; a v2 client
 *     that only ACKs stays connected.
 *   window (needs libSDL2-2.0.so.0; SDL_VIDEODRIVER=dummy): umview --window --verify checks each frame's picture
 *     against guest memory, for a framebuffer plane and for a v2 segment list; an --events script makes the round trip
 *     SDL event -> INPUT message -> input0 (focus loss and a key held at close released); a second viewer reconnects;
 *     --lag drags a window the test draws and moves as macOS does (a pixel less at the first move of a press, held at
 *     the screen's edges) and finds it in each presented frame; next to the edge a leg is lost without --lag-box and
 *     both arrive with it; it stops after its 12 px test at a picture that does not follow the drag.
 *     Without SDL the window part is skipped (one line).
 *
 * Usage: test_window OUTDIR UMVIEW
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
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
enum { W = 640, H = 400 };
static uint8_t *ram;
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

static void fill(uint32_t *fb, uint32_t stride_px, int x0, int y0, int w, int h, uint32_t v)
{
	for (int y = y0; y < y0 + h; y++)
		for (int x = x0; x < x0 + w; x++)
			fb[(size_t)y * stride_px + x] = v;
}

/* ---- input0's ring, read as the guest would ---- */
static int pop(struct umin_event *e, int ms)
{
	for (int i = 0; i <= ms; i++) {
		uint32_t head = __atomic_load_n(&ins->head, __ATOMIC_ACQUIRE);
		if (head != ins->tail) {
			*e = inev[ins->tail & (ins->nevents - 1)];
			__atomic_store_n(&ins->tail, ins->tail + 1, __ATOMIC_RELEASE);
			return 0;
		}
		msleep(1);
	}
	return -1;
}

/* the next event that is not a SYNC */
static int next(struct umin_event *e, int ms)
{
	while (pop(e, ms) == 0)
		if (e->type != UMIN_EV_SYNC)
			return 0;
	return -1;
}

static void expect(uint16_t type, uint32_t code, int32_t value, int32_t x, int32_t y, const char *what)
{
	struct umin_event e;
	int r = next(&e, 3000);
	CHECK(r == 0 && e.type == type && e.code == code && e.value == value && e.x == x && e.y == y,
	      "%s: want type %u code %#x value %d (%d,%d), got %s type %u code %#x value %d (%d,%d)", what, type, code,
	      value, x, y, r ? "nothing" : "", r ? 0 : e.type, r ? 0 : e.code, r ? 0 : e.value, r ? 0 : e.x, r ? 0 : e.y);
}

static void expect_none(int ms, const char *what)
{
	struct umin_event e;
	int r = next(&e, ms);
	CHECK(r != 0, "%s: unexpected event type %u code %#x value %d", what, r ? 0 : e.type, r ? 0 : e.code,
	      r ? 0 : e.value);
}

/* ---- a raw viewer ---- */
static int raw_connect(const char *sock, struct umshare_hello *hl)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sock);
	int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (s < 0 || connect(s, (struct sockaddr *)&sa, sizeof(sa)))
		return -1;
	union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
	struct iovec iov = { hl, sizeof(*hl) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
	struct pollfd pf = { .fd = s, .events = POLLIN };
	if (poll(&pf, 1, 3000) != 1 || recvmsg(s, &mh, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof(*hl)) {
		close(s);
		return -1;
	}
	struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
	if (c && c->cmsg_type == SCM_RIGHTS) {
		int fd;
		memcpy(&fd, CMSG_DATA(c), sizeof(int));
		close(fd);
	}
	return s;
}

/* waits for a frame; 0 got one (ACKed when ack) */
static int raw_frame(int s, int ack, int ms)
{
	static union { struct umshare_frame f; uint8_t raw[sizeof(struct umshare_frame) + 64 * 1024]; } m;
	struct pollfd pf = { .fd = s, .events = POLLIN };
	if (poll(&pf, 1, ms) != 1)
		return -1;
	ssize_t n = recv(s, &m, sizeof(m), 0);
	if (n < (ssize_t)sizeof(m.f) || m.f.type != UMSHARE_FRAME)
		return -1;
	if (ack) {
		struct umshare_ack a = { .type = UMSHARE_ACK, .seq = m.f.seq };
		send(s, &a, sizeof(a), MSG_NOSIGNAL);
	}
	return 0;
}

static void raw_in(int s, uint32_t kind, uint32_t code, int32_t value, int32_t x, int32_t y)
{
	struct umshare_input m = { .type = UMSHARE_INPUT, .kind = kind, .code = code, .value = value, .x = x, .y = y };
	send(s, &m, sizeof(m), MSG_NOSIGNAL);
}

/* 1: xnu-um closed the connection within ms (frames on the way are read and dropped) */
static int raw_closed(int s, int ms)
{
	uint8_t buf[sizeof(struct umshare_frame) + 64 * 1024];
	for (int t = 0; t < ms; t += 10) {
		struct pollfd pf = { .fd = s, .events = POLLIN };
		if (poll(&pf, 1, 10) != 1)
			continue;
		ssize_t n = recv(s, buf, sizeof(buf), MSG_DONTWAIT);
		if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
			return 1;
	}
	return 0;
}

/* ---- umview --window as a child ---- */
static pid_t spawn(const char *out, char *const argv[])
{
	pid_t pid = fork();
	if (pid == 0) {
		if (!freopen(out, "w", stdout) || dup2(STDOUT_FILENO, STDERR_FILENO) < 0)
			_exit(126);
		setenv("SDL_VIDEODRIVER", "dummy", 1);
		setenv("SDL_AUDIODRIVER", "dummy", 1);
		execv(argv[0], argv);
		_exit(127);
	}
	return pid;
}

/* waits for the child, changing a box every 30 ms so frames keep coming; its exit status or -1 */
static int wait_toggling(pid_t pid, uint32_t *fb, uint32_t spx, int ms)
{
	for (int t = 0; t < ms; t += 30) {
		int st = 0;
		pid_t r = waitpid(pid, &st, WNOHANG);
		if (r == pid)
			return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
		fill(fb, spx, 600, 360, 16, 16, (uint32_t)t * 7u);
		msleep(30);
	}
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	return -1;
}

static int file_has(const char *path, const char *text)
{
	char line[512];
	int found = 0;
	FILE *f = fopen(path, "r");
	while (f && !found && fgets(line, sizeof(line), f))
		found = strstr(line, text) != NULL;
	if (f)
		fclose(f);
	return found;
}

/* after a write: a frame sent after f0 is ACKed and no frame came for 150 ms. The host may find one write over several
   vblanks, band by band (display.c, idle backoff), so one write can take several frames; the next write must not
   race the viewer's check of them. At most 5 s. */
static void wait_quiet(struct umdisp_dev *d, uint64_t f0)
{
	struct umdisp_perf p;
	uint64_t last = UINT64_MAX;
	int still = 0;
	for (int k = 0; k < 1000 && still < 30; k++) {
		umdisp_perf_get(d, &p);
		if (p.share_frames > f0 && p.lat_n == p.share_frames && p.share_frames == last)
			still++;
		else
			still = 0;
		last = p.share_frames;
		msleep(5);
	}
}

/* --lag: a window as the "guest" draws it, its grab point at gx, gy (an uneven pattern, so each place is one) */
enum { LW0 = -120, LW1 = 120, LH0 = -20, LH1 = 80 };
static void lag_window(uint32_t *fb, uint32_t spx, int32_t gx, int32_t gy, int on)
{
	for (int32_t y = LH0; y < LH1; y++)
		for (int32_t x = LW0; x < LW1; x++) {
			const int32_t sx = gx + x, sy = gy + y;
			if (sx < 0 || sy < 0 || sx >= W || sy >= H)
				continue;
			const uint32_t u = (uint32_t)(x - LW0), v = (uint32_t)(y - LH0);
			fb[(size_t)sy * spx + (uint32_t)sx] = on ? ((u * 7u + v * 13u) & 0xffu) << 16 | (u & 0xffu) << 8 |
			                                           ((u ^ v) * 5u & 0xffu) : 0x00203040u;
		}
}

static int32_t clamp32(int32_t v, int32_t lo, int32_t hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/* --lag: plays the guest until the viewer exits: while the left button is down the window moves as the pointer
   moves (with follow; else it stays, as a picture that is not a window), each key press draws a box. As macOS does,
   the first move of a press moves the window a pixel less, and the window is held at the screen's edges. The
   viewer's exit status, or -1 */
static int lag_guest(pid_t pid, uint32_t *fb, uint32_t spx, int32_t gx, int32_t gy, int ms, int follow)
{
	int32_t px = gx, py = gy;
	int down = 0, keys = 0, first = 0;
	lag_window(fb, spx, gx, gy, 1);
	for (int t = 0; t < ms; t++) {
		int st = 0;
		if (waitpid(pid, &st, WNOHANG) == pid)
			return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
		struct umin_event e;
		if (pop(&e, 0))
			continue;                            /* pop waited 1 ms */
		if (e.type == UMIN_EV_ABS) {
			int32_t dx = e.x - px, dy = e.y - py;
			px = e.x;
			py = e.y;
			if (!follow || !down || (!dx && !dy))
				continue;
			if (first && dx)
				dx -= dx > 0 ? 1 : -1;
			first = 0;
			const int32_t nx = clamp32(gx + dx, -LW0, W - LW1), ny = clamp32(gy + dy, -LH0, H - LH1);
			if (nx != gx || ny != gy) {
				lag_window(fb, spx, gx, gy, 0);
				gx = nx;
				gy = ny;
				lag_window(fb, spx, gx, gy, 1);
			}
		} else if (e.type == UMIN_EV_BUTTON && e.code == 0) {
			down = e.value;
			first = down;
		} else if (e.type == UMIN_EV_KEY && e.value == 1 && keys < 40) {
			fill(fb, spx, 4 + (keys % 40) * 14, H - 12, 10, 10, 0x00f0f0f0u);
			keys++;
		}
	}
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	return -1;
}

/* the number after key in the line of path that holds line_key; -1 when not there */
static double line_num(const char *path, const char *line_key, const char *key)
{
	char line[1024];
	double v = -1;
	FILE *f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f))
		if (strstr(line, line_key)) {
			const char *p = strstr(line, key);
			if (p && sscanf(p + strlen(key), "%lf", &v) != 1)
				v = -1;
			break;
		}
	if (f)
		fclose(f);
	return v;
}

static int exit_status(pid_t pid)
{
	int st = 0;
	if (waitpid(pid, &st, 0) != pid)
		return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: test_window OUTDIR UMVIEW\n");
		return 2;
	}
	const char *out = argv[1], *umview = argv[2];
	int fd = memfd_create("test-ram", 0);
	if (fd < 0 || ftruncate(fd, (off_t)RAM_SIZE))
		return 2;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ram == MAP_FAILED)
		return 2;
	char run[256], sock[300];
	mkdir(out, 0755);
	snprintf(run, sizeof(run), "%s/window-XXXXXX", out);
	if (!mkdtemp(run))
		return 2;
	snprintf(sock, sizeof(sock), "%s/w.sock", run);

	/* input0: its ring in a buffer of its own */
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
	dc.modes[0] = (struct umdisp_mode){ W, H, 60000, UMDISP_MODE_PREFERRED };
	dc.vsync_thread = 1;
	dc.share_path = sock;
	dc.input = in;
	uint64_t dsz = umdisp_shm_size(&dc);
	struct umdev_env de = { .shm = ram + SHM_OFF, .shm_size = dsz, .shm_pa = RAM_BASE + SHM_OFF, .pa_to_hva = p2h,
	                        .ram_fd = fd, .ram_phys_base = RAM_BASE, .ram_size = RAM_SIZE, .raise_irq = noirq };
	struct umdisp_dev *d = NULL;
	CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create");
	if (!d)
		return 1;
	struct umdisp_shm *s = (struct umdisp_shm *)(ram + SHM_OFF);
	uint32_t *fb = (uint32_t *)(void *)((uint8_t *)s + s->fb_offset);
	uint32_t spx = s->planes[0].stride / 4;
	fill(fb, spx, 0, 0, W, H, 0x00203040);
	uint32_t *cur = (uint32_t *)(void *)((uint8_t *)s + s->cursor_offset);
	for (int y = 0; y < 16; y++)
		for (int x = 0; x < 16; x++)
			cur[y * UMDISP_CURSOR_MAX + x] = 0xffffffffu;
	struct umdisp_plane *c = &s->planes[UMDISP_PLANE_CURSOR];
	c->width = 16; c->height = 16; c->x = 100; c->y = 100; c->format = UMDISP_FMT_ARGB8888; c->enable = 1;
	__atomic_fetch_add(&c->req_gen, 1, __ATOMIC_RELEASE);

	/* ---------------- protocol, raw client ---------------- */
	struct umshare_hello hl;
	int c1 = raw_connect(sock, &hl);
	CHECK(c1 >= 0, "connect");
	if (c1 < 0)
		return 1;
	CHECK(hl.magic == UMSHARE_MAGIC && hl.version == UMSHARE_VERSION && (hl.flags & UMSHARE_HELLO_INPUT) &&
	      !(hl.flags & UMSHARE_HELLO_FD2) && hl.fd2_size == 0,
	      "hello: magic %#x version %u flags %#x fd2 %llu (want version %u, the input flag, one fd)", hl.magic,
	      hl.version, hl.flags, (unsigned long long)hl.fd2_size, UMSHARE_VERSION);
	CHECK(raw_frame(c1, 1, 3000) == 0, "first frame");   /* the host knows the mode from here on */
	raw_in(c1, UMSHARE_IN_KEY, 4, 1, 0, 0);
	expect(UMIN_EV_KEY, 0x70004, 1, 0, 0, "key a down");
	raw_in(c1, UMSHARE_IN_POINTER, 0, 0, 100, 50);
	expect(UMIN_EV_ABS, 0, 0, 100, 50, "pointer");
	raw_in(c1, UMSHARE_IN_POINTER, 0, 0, 5000, 6000);
	expect(UMIN_EV_ABS, 0, 0, W - 1, H - 1, "pointer clamped to the mode");
	raw_in(c1, UMSHARE_IN_BUTTON, 1, 1, 0, 0);
	expect(UMIN_EV_BUTTON, 1, 1, 0, 0, "right button down");
	raw_in(c1, UMSHARE_IN_BUTTON, 1, 0, 0, 0);
	expect(UMIN_EV_BUTTON, 1, 0, 0, 0, "right button up");
	raw_in(c1, UMSHARE_IN_WHEEL, 0, 0, 0, -240);
	expect(UMIN_EV_SCROLL, 0, 0, 0, -240, "wheel");
	raw_in(c1, UMSHARE_IN_KEY, 4, 0, 0, 0);
	expect(UMIN_EV_KEY, 0x70004, 0, 0, 0, "key a up");
	raw_in(c1, UMSHARE_IN_RELEASE_ALL, 0, 0, 0, 0);
	expect_none(200, "release all with nothing held");
	raw_in(c1, UMSHARE_IN_KEY, 0xe1, 1, 0, 0);
	expect(UMIN_EV_KEY, 0x700e1, 1, 0, 0, "shift down");
	raw_in(c1, UMSHARE_IN_RELEASE_ALL, 0, 0, 0, 0);
	expect(UMIN_EV_RESET, 0, 0, 0, 0, "release all (focus lost)");
	/* a key held when the viewer goes away */
	raw_in(c1, UMSHARE_IN_KEY, 0x2c, 1, 0, 0);
	expect(UMIN_EV_KEY, 0x7002c, 1, 0, 0, "space down");
	close(c1);
	expect(UMIN_EV_RESET, 0, 0, 0, 0, "released at disconnect");
	printf("protocol: hello v2 + input flag, key/pointer/button/wheel/release-all taken, pointer clamped, held key "
	       "released at disconnect\n");

	/* malformed messages: each closes the connection and pushes nothing */
	struct bad { const char *what; size_t len; struct umshare_input m; } bad[] = {
		{ "short (8 bytes)", 8, { UMSHARE_INPUT, UMSHARE_IN_KEY, 4, 1, 0, 0 } },
		{ "unknown type", sizeof(struct umshare_input), { 9, UMSHARE_IN_KEY, 4, 1, 0, 0 } },
		{ "oversized (100 bytes)", 100, { UMSHARE_INPUT, UMSHARE_IN_KEY, 4, 1, 0, 0 } },
		{ "ACK size, input type", sizeof(struct umshare_ack), { UMSHARE_INPUT, UMSHARE_IN_KEY, 4, 1, 0, 0 } },
		{ "empty message", 0, { 0, 0, 0, 0, 0, 0 } },
		{ "kind 0", sizeof(struct umshare_input), { UMSHARE_INPUT, 0, 0, 0, 0, 0 } },
		{ "kind 6", sizeof(struct umshare_input), { UMSHARE_INPUT, 6, 0, 0, 0, 0 } },
		{ "key usage 3", sizeof(struct umshare_input), { UMSHARE_INPUT, UMSHARE_IN_KEY, 3, 1, 0, 0 } },
		{ "key usage 232", sizeof(struct umshare_input), { UMSHARE_INPUT, UMSHARE_IN_KEY, 232, 1, 0, 0 } },
		{ "key value 2", sizeof(struct umshare_input), { UMSHARE_INPUT, UMSHARE_IN_KEY, 4, 2, 0, 0 } },
		{ "key with x", sizeof(struct umshare_input), { UMSHARE_INPUT, UMSHARE_IN_KEY, 4, 1, 1, 0 } },
		{ "pointer x -1", sizeof(struct umshare_input), { UMSHARE_INPUT, UMSHARE_IN_POINTER, 0, 0, -1, 0 } },
		{ "pointer y 16384", sizeof(struct umshare_input), { UMSHARE_INPUT, UMSHARE_IN_POINTER, 0, 0, 0, 16384 } },
		{ "pointer with code", sizeof(struct umshare_input), { UMSHARE_INPUT, UMSHARE_IN_POINTER, 1, 0, 5, 5 } },
		{ "button 5", sizeof(struct umshare_input), { UMSHARE_INPUT, UMSHARE_IN_BUTTON, 5, 1, 0, 0 } },
		{ "button value -1", sizeof(struct umshare_input), { UMSHARE_INPUT, UMSHARE_IN_BUTTON, 0, -1, 0, 0 } },
		{ "wheel 12001", sizeof(struct umshare_input), { UMSHARE_INPUT, UMSHARE_IN_WHEEL, 0, 0, 0, 12001 } },
		{ "wheel with value", sizeof(struct umshare_input), { UMSHARE_INPUT, UMSHARE_IN_WHEEL, 0, 1, 0, 120 } },
		{ "release all with code", sizeof(struct umshare_input),
		  { UMSHARE_INPUT, UMSHARE_IN_RELEASE_ALL, 1, 0, 0, 0 } },
	};
	int nclosed = 0;
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		int cb = raw_connect(sock, &hl);
		CHECK(cb >= 0, "connect (%s)", bad[i].what);
		if (cb < 0)
			continue;
		uint8_t buf[128];
		memset(buf, 0, sizeof(buf));
		memcpy(buf, &bad[i].m, sizeof(bad[i].m));
		send(cb, buf, bad[i].len, MSG_NOSIGNAL);
		int closed = raw_closed(cb, 2000);
		CHECK(closed, "a malformed message (%s) must close the connection", bad[i].what);
		nclosed += closed;
		close(cb);
		expect_none(50, bad[i].what);
	}
	printf("protocol: %d of %zu malformed messages closed the connection, none reached input0\n", nclosed,
	       sizeof(bad) / sizeof(bad[0]));

	/* a viewer that sends no input, only ACKs, stays connected */
	int c2 = raw_connect(sock, &hl);
	CHECK(c2 >= 0, "connect (a client that only ACKs)");
	int got = 0;
	for (int i = 0; c2 >= 0 && i < 5; i++) {
		fill(fb, spx, 10 + i * 20, 10, 8, 8, 0x00ff00ffu);
		got += raw_frame(c2, 1, 1000) == 0;
	}
	CHECK(got >= 3 && c2 >= 0 && !raw_closed(c2, 300), "a v2 client that only ACKs stays connected (%d frames)", got);
	if (c2 >= 0)
		close(c2);
	expect_none(200, "v2 client");

	/* ---------------- the window (SDL) ---------------- */
	void *sdl = dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
	if (!sdl) {
		printf("test_window: SKIP the window part: no libSDL2-2.0.so.0 here\n");
	} else {
		dlclose(sdl);
		char vout[320];
		struct umdisp_perf p;

		/* input round trip: SDL events -> INPUT -> input0; focus loss, and a key held at close */
		char script[320];
		snprintf(script, sizeof(script), "%s/events.txt", run);
		FILE *sf = fopen(script, "w");
		if (sf) {
			fputs("motion 10 20\nkey 4 1\nkey 4 0\nbutton 1 1\nbutton 1 0\nbutton 3 1\nbutton 3 0\nwheel 0 1\n"
			      "key 5 1\nfocuslost\nkey 225 1\nclose\n", sf);
			fclose(sf);
		}
		snprintf(vout, sizeof(vout), "%s/umview-events.txt", run);
		char *a2[] = { (char *)umview, "--window", "--quiet", "--events", script, "--frames", "100000", sock, NULL };
		pid_t v2 = spawn(vout, a2);
		int rc2 = wait_toggling(v2, fb, spx, 20000);
		CHECK(rc2 == 0, "umview --window --events exit status %d (see %s)", rc2, vout);
		expect(UMIN_EV_ABS, 0, 0, 10, 20, "window: motion");
		expect(UMIN_EV_KEY, 0x70004, 1, 0, 0, "window: key a down");
		expect(UMIN_EV_KEY, 0x70004, 0, 0, 0, "window: key a up");
		expect(UMIN_EV_BUTTON, 0, 1, 0, 0, "window: left down");
		expect(UMIN_EV_BUTTON, 0, 0, 0, 0, "window: left up");
		expect(UMIN_EV_BUTTON, 1, 1, 0, 0, "window: right down");
		expect(UMIN_EV_BUTTON, 1, 0, 0, 0, "window: right up");
		expect(UMIN_EV_SCROLL, 0, 0, 0, 120, "window: wheel");
		expect(UMIN_EV_KEY, 0x70005, 1, 0, 0, "window: key b down");
		expect(UMIN_EV_RESET, 0, 0, 0, 0, "window: focus lost releases");
		expect(UMIN_EV_KEY, 0x700e1, 1, 0, 0, "window: shift down");
		expect(UMIN_EV_RESET, 0, 0, 0, 0, "window: closed with shift held, released");
		CHECK(file_has(vout, "window closed"), "umview says the window closed and the guest goes on (see %s)", vout);
		CHECK(file_has(vout, "umview: input->changed frame: ") && file_has(vout, " frames passed over"),
		      "umview prints input->changed frame and the frames passed over (see %s)", vout);
		printf("window: input round trip SDL -> INPUT -> input0, focus loss and close released what was held\n");

		/* a new viewer connects after the closed one: the guest went on */
		snprintf(vout, sizeof(vout), "%s/umview-again.txt", run);
		char *a3[] = { (char *)umview, "--window", "--quiet", "--frames", "3", sock, NULL };
		int rc3 = wait_toggling(spawn(vout, a3), fb, spx, 20000);
		CHECK(rc3 == 0, "a second umview --window exit status %d (see %s)", rc3, vout);

		/* --lag: the window dragged there and back is found in each presented frame; the keys are answered */
		struct umin_event le;
		while (next(&le, 0) == 0)
			;                                    /* the events of the parts before */
		snprintf(vout, sizeof(vout), "%s/umview-lag.txt", run);
		char *a5[] = { (char *)umview, "--window", "--quiet", "--lag", "200,100", sock, NULL };
		int rc5 = lag_guest(spawn(vout, a5), fb, spx, 200, 100, 60000, 1);
		const double lag50 = line_num(vout, "umview: lag: drag", "lag p50 ");
		const double lagpl = line_num(vout, "umview: lag: drag", "16.7 ms), ");
		CHECK(rc5 == 0 && file_has(vout, "2 of 2 drags arrived") && file_has(vout, "keys: 20 of 20 answered") &&
		      lag50 >= 0 && lag50 < 100 && lagpl > 30, "umview --lag: exit %d, lag p50 %.1f ms, %.1f places/s; want "
		      "both drags, all 20 keys, p50 < 100 ms and > 30 places/s (see %s)", rc5, lag50, lagpl, vout);
		fill(fb, spx, 0, 0, W, H, 0x00203040);
		printf("window: --lag found the dragged window in the presented frames, lag p50 %.1f ms, %.1f places/s\n",
		       lag50, lagpl);
		CHECK(file_has(vout, "it moved 11 pixels for the 12 pixel move"), "umview --lag finds the window's move of "
		      "11 pixels at its 12 pixel test (see %s)", vout);
		printf("window: --lag takes the window's own move at its test (11 pixels for 12)\n");
		/* --lag near the screen's edge: the default drag, +300,+200 from 300,100, pushes the window into the right
		   edge, which holds it, so neither leg arrives: the first does not follow the pointer, and the second takes
		   its points' pixels where a third of them lie off the screen. With the window's box the drag keeps it
		   inside and both arrive */
		while (next(&le, 0) == 0)
			;
		snprintf(vout, sizeof(vout), "%s/umview-lag-edge.txt", run);
		char *a7[] = { (char *)umview, "--window", "--quiet", "--lag", "300,100", sock, NULL };
		int rc7 = lag_guest(spawn(vout, a7), fb, spx, 300, 100, 60000, 1);
		CHECK(rc7 == 0 && file_has(vout, "by +300,+200 and back") && file_has(vout, "0 of 2 drags arrived"),
		      "umview --lag next to the edge without a box: exit %d; want the drag +300,+200 and 0 of 2 drags (see "
		      "%s)", rc7, vout);
		fill(fb, spx, 0, 0, W, H, 0x00203040);
		while (next(&le, 0) == 0)
			;
		snprintf(vout, sizeof(vout), "%s/umview-lag-box-right.txt", run);
		char *a9[] = { (char *)umview, "--window", "--quiet", "--lag", "300,100", "--lag-box", "180,80,419,179", sock,
		               NULL };
		int rc9 = lag_guest(spawn(vout, a9), fb, spx, 300, 100, 60000, 1);
		CHECK(rc9 == 0 && file_has(vout, "by +188,+188 and back") && file_has(vout, "2 of 2 drags arrived"),
		      "umview --lag --lag-box at the same point: exit %d; want the drag +188,+188 and both drags (see %s)",
		      rc9, vout);
		fill(fb, spx, 0, 0, W, H, 0x00203040);
		while (next(&le, 0) == 0)
			;
		snprintf(vout, sizeof(vout), "%s/umview-lag-box.txt", run);
		char *a8[] = { (char *)umview, "--window", "--quiet", "--lag", "440,100", "--lag-box", "320,80,559,179", sock,
		               NULL };
		int rc8 = lag_guest(spawn(vout, a8), fb, spx, 440, 100, 60000, 1);
		CHECK(rc8 == 0 && file_has(vout, "by -288,+188 and back") && file_has(vout, "2 of 2 drags arrived") &&
		      file_has(vout, "keys: 20 of 20 answered"), "umview --lag --lag-box next to the edge: exit %d; want the "
		      "drag -288,+188, both drags and all 20 keys (see %s)", rc8, vout);
		fill(fb, spx, 0, 0, W, H, 0x00203040);
		printf("window: --lag next to the screen's edge loses a leg; with --lag-box the drag keeps the window inside "
		       "and both legs arrive\n");
		/* --lag at a picture that does not follow a drag: it stops after the nudge, with the reason, exit 1 */
		while (next(&le, 0) == 0)
			;
		snprintf(vout, sizeof(vout), "%s/umview-lag-still.txt", run);
		char *a6[] = { (char *)umview, "--window", "--quiet", "--lag", "200,100", sock, NULL };
		int rc6 = lag_guest(spawn(vout, a6), fb, spx, 200, 100, 30000, 0);
		CHECK(rc6 == 1 && file_has(vout, "umview: lag: stopped: nothing at 200,100 follows a 12 px drag") &&
		      !file_has(vout, "umview: lag: drag"), "umview --lag at a still picture: exit %d; want 1 and the "
		      "\"stopped\" line (see %s)", rc6, vout);
		fill(fb, spx, 0, 0, W, H, 0x00203040);
		printf("window: --lag at a picture that does not follow stops after the 12 px test, exit 1\n");
		umdisp_destroy(d);

		/* frames, each checked against guest memory by readback. The viewer runs until display0 closes, and each
		   write waits until the display is quiet, so no check races a write. */
		enum { STEPS = 12 };
		char sock3[320];
		snprintf(sock3, sizeof(sock3), "%s/w3.sock", run);
		dc.share_path = sock3;
		d = NULL;
		CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create (frames)");
		if (!d)
			return 1;
		snprintf(vout, sizeof(vout), "%s/umview-window.txt", run);
		char *a1[] = { (char *)umview, "--window", "--verify", "--quiet", sock3, NULL };
		umdisp_perf_get(d, &p);
		pid_t v1 = spawn(vout, a1);
		wait_quiet(d, p.share_frames);
		for (int i = 0; i < STEPS; i++) {
			umdisp_perf_get(d, &p);
			fill(fb, spx, 20 + i * 40, 40 + (i % 5) * 60, 64, 48, 0x00ff0000u | (uint32_t)(i * 20) << 8);
			wait_quiet(d, p.share_frames);
		}
		umdisp_perf_get(d, &p);
		uint64_t nfr = p.share_frames;
		umdisp_destroy(d);   /* the viewer sees the connection close, checks its last frame and exits */
		d = NULL;
		int rc1 = exit_status(v1);
		CHECK(rc1 == 0, "umview --window --verify exit status %d (see %s)", rc1, vout);
		CHECK(file_has(vout, "last frame matches guest memory"), "window picture = guest memory (see %s)", vout);
		CHECK(file_has(vout, "texture upload"), "window summary line (see %s)", vout);
		CHECK(nfr >= STEPS + 1, "frames %llu for %d writes", (unsigned long long)nfr, STEPS);
		printf("window: %llu frames for %d writes shown and checked against guest memory\n", (unsigned long long)nfr,
		       STEPS);

		/* v2 segment list: a PAGES primary from 3 out-of-order RAM pieces; a list change mid-run */
		char sock2[320];
		snprintf(sock2, sizeof(sock2), "%s/w2.sock", run);
		dc.share_path = sock2;
		CHECK(umdisp_create(&de, &dc, &d) == 0, "umdisp_create (pages)");
		if (!d)
			return 1;
		const uint64_t pg = 4096, A = RAM_BASE + (12ull << 20), B = RAM_BASE + (8ull << 20),
		               C = RAM_BASE + (10ull << 20);
		struct umdisp_seg *sgt = (struct umdisp_seg *)(void *)((uint8_t *)s + s->sg_offset);
		sgt[0] = (struct umdisp_seg){ A, 100 * pg };
		sgt[1] = (struct umdisp_seg){ B, 100 * pg };
		sgt[2] = (struct umdisp_seg){ C, 50 * pg };   /* 250 pages = W * H * 4 */
		uint32_t *pc[3] = { p2h(NULL, A, 100 * pg), p2h(NULL, B, 100 * pg), p2h(NULL, C, 50 * pg) };
		const uint32_t per_piece = 100 * 1024;
#define PIX(i) (pc[(i) / per_piece][(i) % per_piece])
		for (uint32_t i = 0; i < (uint32_t)(W * H); i++)
			PIX(i) = 0x00102030u + i;
		c->enable = 0;
		__atomic_fetch_add(&c->req_gen, 1, __ATOMIC_RELEASE);
		struct umdisp_plane *pr = &s->planes[0];
		pr->src_kind = UMDISP_SRC_PAGES; pr->src = 0; pr->sg_count = 3;
		pr->width = W; pr->height = H; pr->stride = W * 4; pr->format = UMDISP_FMT_XRGB8888; pr->enable = 1;
		__atomic_fetch_add(&pr->req_gen, 1, __ATOMIC_RELEASE);
		enum { MOVES = 4 };
		snprintf(vout, sizeof(vout), "%s/umview-pages.txt", run);
		char *a4[] = { (char *)umview, "--window", "--verify", "--quiet", sock2, NULL };
		umdisp_perf_get(d, &p);
		pid_t v4 = spawn(vout, a4);
		wait_quiet(d, p.share_frames);
		for (int m = 0; m <= MOVES; m++) {
			umdisp_perf_get(d, &p);
			if (m < MOVES) {
				for (uint32_t y = 0; y < 32; y++)   /* a 64x32 box, crossing piece boundaries for m >= 2 */
					for (uint32_t x = 0; x < 64; x++)
						PIX((uint32_t)(40 + m * 80 + y) * W + 100 + x) = 0x00ff0000u | (uint32_t)m << 8;
			} else {
				sgt[1] = (struct umdisp_seg){ B + 100 * pg, 100 * pg };   /* a new list: piece 1 elsewhere */
				__atomic_fetch_add(&pr->req_gen, 1, __ATOMIC_RELEASE);
			}
			wait_quiet(d, p.share_frames);
		}
#undef PIX
		umdisp_destroy(d);
		d = NULL;
		int rc4 = exit_status(v4);
		CHECK(rc4 == 0, "umview --window (pages) exit status %d (see %s)", rc4, vout);
		CHECK(file_has(vout, "last frame matches guest memory"), "window picture (pages) = guest memory (see %s)",
		      vout);
		CHECK(file_has(vout, "2 views built"), "the viewer built 2 segment views (see %s)", vout);
		printf("window: v2 segment list shown and checked, list change followed\n");
	}
	if (d)
		umdisp_destroy(d);
	umin_destroy(in);
	free(ibuf);
	printf("%s\n", fails ? "test_window: FAILED" : "test_window: ok");
	return fails ? 1 : 0;
}
