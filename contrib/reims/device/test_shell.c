/* test_shell: reims-shell's picture thread against a fake reims-vgpu library (no GPU, no guest, no slot). `make
 * RV=<dist> test` builds it with reims_shell.c included whole (its main renamed) and the library's functions
 * defined here, against the dist's reims_vgpu.h, and runs it. The picture memory is a memfd laid out as the slot
 * makes it, at fd 5, with eventfds at fds 6 and 7; the test plays the host.
 *
 * Checked:
 *   - the create: the callbacks' whole table where the library takes it (source changes told), the table before
 *     source_changed where it refuses that size (not told);
 *   - told, the start: nothing shown, then the guest's scanout set: REGION published at that notice, and no ask
 *     or draw while the guest writes the scanout in place (the host reads it);
 *   - told: the source is asked once per wake and never while nothing changes; a source change, a looking change
 *     (fd 7) and the refresh grid each wake the thread; frames are drawn by the library straight into the picture
 *     memory at the buffer's offset with a 256-byte-aligned stride, none copied; a frame wider than the last one is
 *     refused with its size and drawn again once;
 *   - a library that refuses the picture memory: one refusal, then every frame drawn into its own and copied;
 *   - a library that tells no source changes: the source is asked on the timer (every 2 to 8 ms while a viewer
 *     looks);
 *   - frames (frames_on): the first frame and a present each named in the ring, drawn into the picture memory; the
 *     host's SHOWN answers the present; no asks while nothing changes;
 *   - the end wakes a thread that sleeps with no timer, and one that it meets anywhere in a pass (2000 starts,
 *     each told a change and ended at once, in both ways).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#define main reims_shell_main
#include "reims_shell.c"
#undef main
#include <sched.h>

struct RvgGraphicsDevice {
	int unused;
};
struct RvgDisplayFrame {
	uint8_t *px;
};

/* ---- the fake library: display 0, a frame of f_w x f_h whose pixels follow pat(f_seed) ---- */
static pthread_mutex_t f_lock = PTHREAD_MUTEX_INITIALIZER;
static struct RvgGraphicsDevice f_dev;
static uint32_t f_shown = RVG_DISPLAY_SHOWS_FRAME, f_w = 800, f_h = 600, f_seed = 1, f_max_cb;
static uint64_t f_count = 1, f_period = 16666667;
static int f_refuse;                      /* frame_into refuses the memory (INVALID_ARGUMENT, 0x0) */
static uint64_t f_creates, f_sources, f_into, f_into_small, f_into_refused, f_at, f_refreshes, f_shown_n,
    f_last_present;
static uint32_t f_last_cb_size;

static uint32_t pat(uint32_t seed, uint32_t x, uint32_t y)
{
	return (seed << 24) ^ (y << 12) ^ x;
}

static void fill_row(uint32_t *row, uint32_t seed, uint32_t w, uint32_t y)
{
	for (uint32_t x = 0; x < w; x++)
		row[x] = pat(seed, x, y);
}

const char *rvg_status_message(RvgStatus status)
{
	return status == RVG_OK ? "ok" : "refused";
}

RvgStatus rvg_graphics_device_create(const RvgGraphicsDeviceConfig *config, RvgGraphicsDevice **device)
{
	f_creates++;
	f_last_cb_size = config->callbacks->struct_size;
	if (f_last_cb_size > f_max_cb)
		return RVG_ERR_INVALID_ARGUMENT;
	*device = &f_dev;
	return RVG_OK;
}

void rvg_graphics_device_release(RvgGraphicsDevice *device)
{
	(void)device;
}

bool rvg_quiesce_for_exit(uint64_t timeout_ms)
{
	(void)timeout_ms;
	return true;
}

void rvg_write_counts(void)
{
}

void *rvg_graphics_device_region(const RvgGraphicsDevice *device, uint64_t *size)
{
	(void)device;
	*size = 0;
	return NULL;
}

uint32_t rvg_graphics_device_mmio_read(RvgGraphicsDevice *device, uint64_t offset)
{
	(void)device;
	(void)offset;
	return 0;
}

void rvg_graphics_device_mmio_write_taking(RvgGraphicsDevice *device, uint64_t offset, uint32_t value)
{
	(void)device;
	(void)offset;
	(void)value;
}

void rvg_graphics_device_doorbell_write(RvgGraphicsDevice *device, uint64_t offset, uint32_t value)
{
	(void)device;
	(void)offset;
	(void)value;
}

void rvg_graphics_device_reset(RvgGraphicsDevice *device)
{
	(void)device;
}

RvgDisplayCoord rvg_graphics_device_cursor_position(const RvgGraphicsDevice *device, uint32_t display)
{
	(void)device;
	(void)display;
	return (RvgDisplayCoord){ 0, 0 };
}

RvgStatus rvg_graphics_device_display_source(RvgGraphicsDevice *device, uint32_t display, RvgDisplaySource *out)
{
	if (device != &f_dev || display != 0 || !out || out->struct_size != sizeof(*out))
		return RVG_ERR_INVALID_ARGUMENT;
	pthread_mutex_lock(&f_lock);
	f_sources++;
	out->shown = f_shown;
	const int scan = f_shown == RVG_DISPLAY_SHOWS_SCANOUT;   /* the scanout: 1280x800 at 1 MiB in BAR2 */
	out->offset = scan ? 1u << 20 : 0;
	out->width = scan ? 1280 : 0;
	out->height = scan ? 800 : 0;
	out->stride = scan ? 1280 * 4 : 0;
	out->count = f_count;
	pthread_mutex_unlock(&f_lock);
	return RVG_OK;
}

RvgStatus rvg_graphics_device_display_refresh(RvgGraphicsDevice *device, uint32_t display, RvgDisplayRefresh *out)
{
	if (device != &f_dev || display != 0 || !out || out->struct_size != sizeof(*out))
		return RVG_ERR_INVALID_ARGUMENT;
	pthread_mutex_lock(&f_lock);
	f_refreshes++;
	out->vblank_on = 1;
	out->count = 1;
	out->host_time_ns = clock_ns(CLOCK_MONOTONIC_RAW);
	out->period_ns = f_period;
	pthread_mutex_unlock(&f_lock);
	return RVG_OK;
}

RvgStatus rvg_graphics_device_display_shown(RvgGraphicsDevice *device, uint32_t display, uint64_t present,
    uint64_t shown_ns)
{
	(void)shown_ns;
	if (device != &f_dev || display != 0)
		return RVG_ERR_INVALID_ARGUMENT;
	pthread_mutex_lock(&f_lock);
	f_shown_n++;
	f_last_present = present;
	pthread_mutex_unlock(&f_lock);
	return RVG_OK;
}

RvgStatus rvg_graphics_device_display_frame_at(RvgGraphicsDevice *device, uint32_t display, uint64_t *count,
    RvgDisplayFrame **frame, uint8_t **pixels, uint32_t *width, uint32_t *height)
{
	if (device != &f_dev || display != 0 || !count || !frame || !pixels || !width || !height)
		return RVG_ERR_INVALID_ARGUMENT;
	pthread_mutex_lock(&f_lock);
	*frame = NULL;
	*pixels = NULL;
	*width = *height = 0;
	if (*count == 0 || *count != f_count) {
		RvgDisplayFrame *f = malloc(sizeof(*f));
		uint8_t *px = malloc((size_t)f_w * f_h * 4);
		if (f && px) {
			for (uint32_t y = 0; y < f_h; y++)
				fill_row((uint32_t *)(void *)(px + (size_t)y * f_w * 4), f_seed, f_w, y);
			f->px = px;
			*frame = f;
			*pixels = px;
			*width = f_w;
			*height = f_h;
			f_at++;
		} else {
			free(f);
			free(px);
		}
		*count = f_count;
	}
	pthread_mutex_unlock(&f_lock);
	return RVG_OK;
}

void rvg_display_frame_release(RvgDisplayFrame *frame)
{
	if (frame) {
		free(frame->px);
		free(frame);
	}
}

RvgStatus rvg_graphics_device_display_frame_into(RvgGraphicsDevice *device, uint32_t display, uint64_t *count,
    int32_t fd, uint64_t offset, uint32_t stride, uint64_t size, uint32_t *width, uint32_t *height)
{
	if (width)
		*width = 0;
	if (height)
		*height = 0;
	if (device != &f_dev || display != 0 || !count || fd < 0 || (offset & 3) || (stride & 3) || !width || !height)
		return RVG_ERR_INVALID_ARGUMENT;
	RvgStatus st = RVG_OK;
	pthread_mutex_lock(&f_lock);
	if (*count != 0 && *count == f_count) {
		/* the host's frame still: nothing written */
	} else if (f_refuse) {
		f_into_refused++;
		st = RVG_ERR_INVALID_ARGUMENT;
	} else if (stride < f_w * 4 || size < (uint64_t)stride * f_h) {
		f_into_small++;
		*width = f_w;
		*height = f_h;
		st = RVG_ERR_INVALID_ARGUMENT;
	} else {
		uint32_t *row = malloc((size_t)f_w * 4);
		for (uint32_t y = 0; row && y < f_h; y++) {
			fill_row(row, f_seed, f_w, y);
			if (pwrite(fd, row, (size_t)f_w * 4, (off_t)(offset + (uint64_t)y * stride)) != (ssize_t)f_w * 4)
				st = RVG_ERR_GPU;
		}
		if (!row)
			st = RVG_ERR_GPU;
		free(row);
		if (st == RVG_OK) {
			*count = f_count;
			*width = f_w;
			*height = f_h;
			f_into++;
		}
	}
	pthread_mutex_unlock(&f_lock);
	return st;
}

/* ---- the test ---- */
static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint64_t get(const uint64_t *v)
{
	pthread_mutex_lock(&f_lock);
	const uint64_t r = *v;
	pthread_mutex_unlock(&f_lock);
	return r;
}

static void msleep(unsigned ms)
{
	const struct timespec t = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
	nanosleep(&t, NULL);
}

/* the display's next frame: count, seed (and size), under the fake's lock */
static void next_frame(uint64_t count, uint32_t seed, uint32_t w, uint32_t h)
{
	pthread_mutex_lock(&f_lock);
	f_count = count;
	f_seed = seed;
	f_w = w;
	f_h = h;
	pthread_mutex_unlock(&f_lock);
}

static void move_fd(int fd, int to)
{
	if (fd >= 0 && fd != to) {
		dup2(fd, to);
		close(fd);
	}
}

static void host_wake(void)   /* the host's fd 7 */
{
	const uint64_t one = 1;
	if (write(UMPIC_HEVFD, &one, sizeof(one)) != (ssize_t)sizeof(one))
		perror("test_shell: fd 7");
}

/* the pixels at off, rows st apart, are pat(seed) at a few places of a w x h frame */
static int pixels_are(uint64_t off, uint32_t st, uint32_t seed, uint32_t w, uint32_t h)
{
	const uint32_t xs[3] = { 0, w / 2, w - 1 }, ys[3] = { 0, h / 2, h - 1 };
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 3; j++) {
			uint32_t v;
			memcpy(&v, (uint8_t *)g_pic + off + (uint64_t)ys[j] * st + (uint64_t)xs[i] * 4, 4);
			if (v != pat(seed, xs[i], ys[j]))
				return 0;
		}
	return 1;
}

/* the newest published buffer holds frame seq's pixels of seed, within ms */
static int wait_buf(uint64_t seq, uint32_t seed, unsigned ms)
{
	for (unsigned i = 0; i <= ms; i++) {
		const uint32_t L = __atomic_load_n(&g_pic->latest, __ATOMIC_SEQ_CST);
		if (L < UMPIC_NBUF && g_pic->buf[L].seq >= seq)
			return pixels_are(UMPIC_BUF_OFF + (uint64_t)L * UMPIC_BUF_SIZE, g_pic->buf[L].stride, seed,
			    g_pic->buf[L].width, g_pic->buf[L].height);
		msleep(1);
	}
	return 0;
}

static pthread_t g_t;

static void thread_start(void)
{
	__atomic_store_n(&g_done, 0, __ATOMIC_RELEASE);
	if (pthread_create(&g_t, NULL, pic_thread, NULL) != 0) {
		fprintf(stderr, "test_shell: pthread_create failed\n");
		exit(1);
	}
}

/* the end, as main does it: the thread, asleep with no timer, is woken and returns */
static void thread_stop(const char *what)
{
	__atomic_store_n(&g_done, 1, __ATOMIC_RELEASE);
	efd_add(g_wake_efd);
	struct timespec dl;
	clock_gettime(CLOCK_REALTIME, &dl);
	dl.tv_sec += 2;
	const int r = pthread_timedjoin_np(g_t, NULL, &dl);
	CHECK(r == 0, "%s: the picture thread did not end within 2 s of the end's wake", what);
	if (r != 0)
		exit(1);
}

/* the end at any point of a pass: start the thread, tell a change, end at once, n times. The thread's lines go to
   /dev/null meanwhile (frames prints one at each start); a thread that misses the end's wake fails within 2 s */
static void stress(const char *what, int n)
{
	fflush(stderr);
	const int keep = dup(2), null = open("/dev/null", O_WRONLY | O_CLOEXEC);
	if (keep < 0 || null < 0 || dup2(null, 2) < 0) {
		fprintf(stderr, "test_shell: stress: no /dev/null for the lines\n");
		exit(1);
	}
	int stuck = -1;
	for (int i = 0; i < n && stuck < 0; i++) {
		__atomic_store_n(&g_done, 0, __ATOMIC_RELEASE);
		if (pthread_create(&g_t, NULL, pic_thread, NULL) != 0) {
			stuck = i;
			break;
		}
		cb_source_changed(NULL, 0, 0);
		if (i & 1)
			sched_yield();                  /* the end before the first pass, or during one */
		__atomic_store_n(&g_done, 1, __ATOMIC_RELEASE);
		efd_add(g_wake_efd);
		struct timespec dl;
		clock_gettime(CLOCK_REALTIME, &dl);
		dl.tv_sec += 2;
		if (pthread_timedjoin_np(g_t, NULL, &dl) != 0)
			stuck = i;
	}
	fflush(stderr);
	dup2(keep, 2);
	close(keep);
	close(null);
	CHECK(stuck < 0, "%s: the picture thread missed the end's wake at start %d of %d", what, stuck, n);
	if (stuck >= 0)
		exit(1);
}

int main(void)
{
	/* the picture memory as the slot makes it: fd 5, fd 6 (wakes the host), fd 7 (wakes the device) */
	const int m = memfd_create("test-pic", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (m < 0 || ftruncate(m, UMPIC_SIZE) != 0 || fcntl(m, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)) {
		perror("test_shell: memfd");
		return 1;
	}
	move_fd(m, UMPIC_FD);
	move_fd(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), UMPIC_EVFD);
	move_fd(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), UMPIC_HEVFD);
	struct umpic_hdr *h = mmap(NULL, UMPIC_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, UMPIC_FD, 0);
	if (h == MAP_FAILED) {
		perror("test_shell: mmap");
		return 1;
	}
	h->magic = UMPIC_MAGIC;
	h->version = UMPIC_VERSION;
	h->size = UMPIC_SIZE;
	h->nbuf = UMPIC_NBUF;
	h->max_w = UMPIC_MAX_W;
	h->max_h = UMPIC_MAX_H;
	h->cursor_max = UMPIC_CURSOR_MAX;
	h->buf_off = UMPIC_BUF_OFF;
	h->buf_size = UMPIC_BUF_SIZE;
	h->cursor_off = UMPIC_CURSOR_OFF;
	h->cursor_size = UMPIC_CURSOR_SIZE;
	h->latest = h->hold = UMPIC_NONE;
	h->looking = 1;
	pic_open();
	CHECK(g_pic != NULL && g_pic_fd == UMPIC_FD && g_wake_efd >= 0 && g_pic_hefd == UMPIC_HEVFD,
	      "pic_open: picture %p, fd %d, wake %d, fd 7 %d", (void *)g_pic, g_pic_fd, g_wake_efd, g_pic_hefd);
	if (!g_pic || g_wake_efd < 0)
		return 1;

	/* the create: the whole table, and the table before source_changed for a library that refuses it */
	RvgGraphicsCallbacks cb = { .struct_size = sizeof(cb), .raise_interrupt = cb_raise, .refresh = cb_refresh,
		.presented = cb_presented, .source_changed = cb_source_changed };
	const RvgGraphicsDeviceConfig cfg = { .struct_size = sizeof(cfg), .callbacks = &cb, .display_count = 1 };
	f_max_cb = RVG_GRAPHICS_CALLBACKS_SIZE_BEFORE_SOURCE_CHANGED;
	CHECK(dev_create(&cfg, &cb) == RVG_OK && f_creates == 2 && !g_told &&
	      f_last_cb_size == RVG_GRAPHICS_CALLBACKS_SIZE_BEFORE_SOURCE_CHANGED,
	      "older library: %llu creates, told %d, table %u", (unsigned long long)f_creates, g_told, f_last_cb_size);
	cb.struct_size = sizeof(cb);
	f_max_cb = sizeof(cb);
	f_creates = 0;
	CHECK(dev_create(&cfg, &cb) == RVG_OK && f_creates == 1 && g_told && f_last_cb_size == sizeof(cb),
	      "library with source_changed: %llu creates, told %d, table %u", (unsigned long long)f_creates, g_told,
	      f_last_cb_size);
	CHECK(g_dev == &f_dev, "the device");
	g_region_size = 1ull << 30;

	/* told, the start: nothing shown yet (NONE published), then the guest sets its scanout: REGION published at the
	   change's notice; its writes into the scanout afterwards are the host's to read in place, with no ask */
	pthread_mutex_lock(&f_lock);
	f_shown = RVG_DISPLAY_SHOWS_NOTHING;
	pthread_mutex_unlock(&f_lock);
	thread_start();
	int none = 0;
	for (int i = 0; i < 200 && !none; i++, msleep(1))
		none = __atomic_load_n(&g_pic->src_seq, __ATOMIC_ACQUIRE) >= 2 &&
		       __atomic_load_n(&g_pic->src, __ATOMIC_ACQUIRE) == UMPIC_SRC_NONE;
	CHECK(none, "start: source %u (seq %u), want NONE published", g_pic->src, g_pic->src_seq);
	pthread_mutex_lock(&f_lock);
	f_shown = RVG_DISPLAY_SHOWS_SCANOUT;
	f_count = 50;
	pthread_mutex_unlock(&f_lock);
	cb_source_changed(NULL, 0, 50);
	int region = 0;
	for (int i = 0; i < 100 && !region; i++, msleep(1))
		region = __atomic_load_n(&g_pic->src, __ATOMIC_ACQUIRE) == UMPIC_SRC_REGION;
	CHECK(region && g_pic->src_off == (1u << 20) && g_pic->src_w == 1280 && g_pic->src_h == 800 &&
	      g_pic->src_stride == 5120, "start: the scanout's notice published source %u at %llu %ux%u stride %u, "
	      "want REGION at 1048576 1280x800 stride 5120", g_pic->src, (unsigned long long)g_pic->src_off,
	      g_pic->src_w, g_pic->src_h, g_pic->src_stride);
	msleep(40);
	const uint64_t sc0 = get(&f_sources);
	msleep(200);                                  /* the guest writes its scanout: nothing is told */
	CHECK(get(&f_sources) == sc0 && get(&f_into) == 0 && get(&f_at) == 0, "start: %llu asks, %llu draws with "
	      "the scanout shown and unchanged (want 0, 0)", (unsigned long long)(get(&f_sources) - sc0),
	      (unsigned long long)(get(&f_into) + get(&f_at)));
	thread_stop("start");
	pthread_mutex_lock(&f_lock);
	f_shown = RVG_DISPLAY_SHOWS_FRAME;
	f_count = 1;
	pthread_mutex_unlock(&f_lock);

	/* told, presented frames (BUF): the first drawn into the picture memory; the mode's 640 is narrower */
	g_into_w = 640;
	thread_start();
	CHECK(wait_buf(1, 1, 500), "told: the first frame not drawn into the picture memory");
	const uint32_t L = __atomic_load_n(&g_pic->latest, __ATOMIC_SEQ_CST);
	CHECK(L < UMPIC_NBUF && g_pic->buf[L].width == 800 && g_pic->buf[L].height == 600 &&
	      g_pic->buf[L].stride == 3328, "told: buffer %u %ux%u stride %u, want 800x600 stride 3328", L,
	      L < UMPIC_NBUF ? g_pic->buf[L].width : 0, L < UMPIC_NBUF ? g_pic->buf[L].height : 0,
	      L < UMPIC_NBUF ? g_pic->buf[L].stride : 0);
	CHECK(get(&f_into_small) == 1 && get(&f_into) == 1 && get(&f_at) == 0,
	      "told: %llu refused as too small (want 1), %llu drawn in (want 1), %llu frame_at (want 0)",
	      (unsigned long long)get(&f_into_small), (unsigned long long)get(&f_into), (unsigned long long)get(&f_at));
	CHECK(__atomic_load_n(&g_pic->src, __ATOMIC_ACQUIRE) == UMPIC_SRC_BUF, "told: source %u, want BUF",
	      g_pic->src);
	msleep(40);
	uint64_t s0 = get(&f_sources);
	msleep(200);
	CHECK(get(&f_sources) == s0, "told: %llu asks in 200 ms with nothing changed, want 0",
	      (unsigned long long)(get(&f_sources) - s0));

	/* a source change: asked and drawn at once (the 16 ms distance from the last frame has passed) */
	next_frame(2, 2, 800, 600);
	cb_source_changed(NULL, 0, 2);
	CHECK(wait_buf(2, 2, 100), "told: a source change drew no new frame within 100 ms");
	msleep(40);
	CHECK(get(&f_sources) - s0 <= 3, "told: %llu asks for one source change", (unsigned long long)(get(&f_sources) -
	      s0));

	/* the refresh grid: a new period is published after the refresh callback's wake */
	pthread_mutex_lock(&f_lock);
	f_period = 8333333;
	pthread_mutex_unlock(&f_lock);
	cb_refresh(NULL, 0, 1, clock_ns(CLOCK_MONOTONIC_RAW), 8333333, true);
	int ref_ok = 0;
	for (int i = 0; i < 100 && !ref_ok; i++, msleep(1))
		ref_ok = __atomic_load_n(&g_pic->ref_period_ns, __ATOMIC_ACQUIRE) == 8333333;
	CHECK(ref_ok, "told: refresh period %llu after the callback, want 8333333",
	      (unsigned long long)g_pic->ref_period_ns);

	/* looking off, a change: nothing drawn; looking on through fd 7: the display as it is, drawn */
	__atomic_store_n(&g_pic->looking, 0u, __ATOMIC_RELEASE);
	host_wake();
	msleep(20);
	const uint64_t into0 = get(&f_into);
	next_frame(3, 3, 800, 600);
	cb_source_changed(NULL, 0, 3);
	msleep(40);
	CHECK(get(&f_into) == into0, "told: %llu frames drawn with no viewer, want 0",
	      (unsigned long long)(get(&f_into) - into0));
	__atomic_store_n(&g_pic->looking, 1u, __ATOMIC_RELEASE);
	host_wake();
	CHECK(wait_buf(3, 3, 100), "told: a viewer again (fd 7) drew no frame within 100 ms");

	/* a wider frame: refused with its size, drawn again once with its stride */
	next_frame(4, 4, 1000, 500);
	cb_source_changed(NULL, 0, 4);
	CHECK(wait_buf(4, 4, 100), "told: the wider frame not drawn");
	const uint32_t L4 = __atomic_load_n(&g_pic->latest, __ATOMIC_SEQ_CST);
	CHECK(L4 < UMPIC_NBUF && g_pic->buf[L4].width == 1000 && g_pic->buf[L4].stride == 4096 &&
	      get(&f_into_small) == 2, "told: wider frame %u wide, stride %u (want 1000, 4096), %llu refused as too "
	      "small (want 2)", L4 < UMPIC_NBUF ? g_pic->buf[L4].width : 0, L4 < UMPIC_NBUF ? g_pic->buf[L4].stride : 0,
	      (unsigned long long)get(&f_into_small));
	CHECK(get(&f_at) == 0, "told: %llu frame_at with display_frame_into working, want 0",
	      (unsigned long long)get(&f_at));

	/* the library refuses the picture memory: once, then each frame drawn into its own and copied */
	pthread_mutex_lock(&f_lock);
	f_refuse = 1;
	pthread_mutex_unlock(&f_lock);
	next_frame(5, 5, 800, 600);
	cb_source_changed(NULL, 0, 5);
	CHECK(wait_buf(5, 5, 100), "refused: no frame copied after the refusal");
	next_frame(6, 6, 800, 600);
	msleep(20);
	cb_source_changed(NULL, 0, 6);
	CHECK(wait_buf(6, 6, 100), "refused: the next frame not copied");
	CHECK(get(&f_into_refused) == 1 && g_into_off && get(&f_at) == 2 && g_pic_cpu == 2,
	      "refused: %llu refusals (want 1), off %d, %llu frame_at (want 2), %llu copied (want 2)",
	      (unsigned long long)get(&f_into_refused), g_into_off, (unsigned long long)get(&f_at),
	      (unsigned long long)g_pic_cpu);
	thread_stop("told");
	next_frame(100, 9, 64, 64);
	stress("told, stress", 2000);

	/* a library that tells no source changes: asked on the timer while a viewer looks */
	g_told = 0;
	thread_start();
	msleep(50);
	s0 = get(&f_sources);
	msleep(200);
	const uint64_t asks = get(&f_sources) - s0;
	CHECK(asks >= 20, "not told: %llu asks in 200 ms, want every 2 to 8 ms", (unsigned long long)asks);
	thread_stop("not told");

	/* frames: the first frame, then a present, named in the ring and drawn into the picture memory */
	g_told = 1;
	g_into_off = 0;
	pthread_mutex_lock(&f_lock);
	f_refuse = 0;
	pthread_mutex_unlock(&f_lock);
	g_into_w = 800;
	const uint64_t at0 = get(&f_at);
	next_frame(7, 7, 800, 600);
	g_pic->frm_head = 0;
	g_pic->done_head = 0;
	__atomic_store_n(&g_pic->frames_on, 1u, __ATOMIC_RELEASE);
	thread_start();
	int got = 0;
	for (int i = 0; i < 500 && !got; i++, msleep(1))
		got = __atomic_load_n(&g_pic->frm_head, __ATOMIC_ACQUIRE) >= 1;
	CHECK(got, "frames: the viewer's first frame not named in the ring");
	const struct umpic_frame e1 = g_pic->frm[0];
	CHECK(got && e1.seq == 1 && e1.mem == UMPIC_MEM_PIC && e1.surface < UMPIC_NBUF && e1.width == 800 &&
	      e1.height == 600 && e1.stride == 3328 && e1.off == UMPIC_BUF_OFF + (uint64_t)e1.surface * UMPIC_BUF_SIZE &&
	      pixels_are(e1.off, e1.stride, 7, 800, 600), "frames: entry 1 seq %llu mem %u surface %u %ux%u stride %u",
	      (unsigned long long)e1.seq, e1.mem, e1.surface, e1.width, e1.height, e1.stride);
	next_frame(8, 8, 800, 600);
	const RvgPresented pr = { .struct_size = sizeof(pr), .display = 0, .present = 8, .iosurface_id = 1,
		.shown_ns = clock_ns(CLOCK_MONOTONIC_RAW) };
	cb_presented(NULL, &pr);
	got = 0;
	for (int i = 0; i < 100 && !got; i++, msleep(1))
		got = __atomic_load_n(&g_pic->frm_head, __ATOMIC_ACQUIRE) >= 2;
	const struct umpic_frame e2 = g_pic->frm[1];
	CHECK(got && e2.seq == 2 && e2.surface != e1.surface && pixels_are(e2.off, e2.stride, 8, 800, 600),
	      "frames: the present not named in the ring within 100 ms (head %u)", g_pic->frm_head);
	/* the host showed it and let go of it */
	g_pic->done[0] = (struct umpic_done){ .seq = 2, .surface = e2.surface, .flags = UMPIC_DONE_SHOWN |
		UMPIC_DONE_FREE, .present_ns = clock_ns(CLOCK_MONOTONIC) };
	__atomic_store_n(&g_pic->done_head, 1u, __ATOMIC_RELEASE);
	host_wake();
	int answered = 0;
	for (int i = 0; i < 100 && !answered; i++, msleep(1))
		answered = get(&f_last_present) == 8;
	CHECK(answered, "frames: the host's SHOWN did not answer present 8 within 100 ms (last %llu)",
	      (unsigned long long)get(&f_last_present));
	msleep(40);
	s0 = get(&f_sources);
	msleep(200);
	CHECK(get(&f_sources) == s0, "frames: %llu asks in 200 ms with nothing changed, want 0",
	      (unsigned long long)(get(&f_sources) - s0));
	CHECK(get(&f_at) == at0, "frames: %llu frame_at with display_frame_into working, want 0",
	      (unsigned long long)(get(&f_at) - at0));
	thread_stop("frames");
	next_frame(200, 10, 64, 64);
	stress("frames, stress", 2000);

	fprintf(stderr, "test_shell: %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
	return failures ? 1 : 0;
}
