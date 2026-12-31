/*
 * Host-only end-to-end test of the gpu0 + display0 path:
 *   fake guest RAM (memfd) -> display + gpu shared windows inside it
 *   "kernel": K_SLOT_OPEN, K_MEMORY_IMPORT of non-contiguous guest pages (readback buffer); with
 *             UMGPU_TEST_WINDOW=1 those pages are in a fake P-G8 GPU window (its own memfd) instead of guest RAM
 *   "user":   a recorded command stream (clear + triangle with SPIR-V shaders + copy-out + PRESENT),
 *             written to a file, read back and fed through a small command ring (forces PAD/wrap)
 *   checks:   pixels in guest pages, the fence page, the display's composed frame, a PNG dump,
 *             and error reporting for malformed / privileged records.
 * Usage: test_triangle <out-dir>      (env UMGPU_FORCE_SHADOW=1 exercises the shadow-memory path)
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../host/backends/gpu/umgpu_backend.h"
#include "../../host/backends/display/umdisplay.h"
#include "../../drivers/UMGPU/user/umgpu_enc.h"
#include "tri_vert.h"
#include "tri_frag.h"

#define RAM_SIZE   (96ull << 20)
#define PHYS_BASE  0x80000000ull
#define WIN_BASE   0x1880000000ull  /* fake P-G8 GPU window: own memfd, like the runtime's "xnu-um-gpu" */
#define WIN_SIZE   (4ull << 20)
#define W 64
#define H 64

/* Vulkan enum values used in the stream (numeric, as the protocol specifies) */
#define VKF_B8G8R8A8_UNORM 44
#define VKF_R32G32_SFLOAT 103
#define VK_USAGE_COLOR_ATTACHMENT 0x10
#define VK_USAGE_TRANSFER_SRC 0x1
#define VK_BUF_USAGE_VERTEX 0x80
#define VK_BUF_USAGE_TRANSFER_DST 0x2
#define VK_STAGE_VERTEX 0x1
#define VK_STAGE_FRAGMENT 0x10
#define VK_TOPO_TRIANGLE_LIST 3
#define VK_LOAD_OP_CLEAR 1
#define VK_STORE_OP_STORE 0
#define S2_ALL_COMMANDS 0x10000ull
#define A2_MEMORY_READ 0x8000ull
#define A2_MEMORY_WRITE 0x10000ull

static uint8_t *ram, *win;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void *pa_to_hva(void *ctx, uint64_t pa, uint64_t len)
{
	(void)ctx;
	if (pa >= WIN_BASE && len <= WIN_SIZE && pa - WIN_BASE <= WIN_SIZE - len)
		return win + (pa - WIN_BASE);
	if (pa < PHYS_BASE || len > RAM_SIZE || pa - PHYS_BASE > RAM_SIZE - len)
		return NULL;
	return ram + (pa - PHYS_BASE);
}

static volatile int irqs;
static void raise_irq(void *ctx) { (void)ctx; __atomic_fetch_add(&irqs, 1, __ATOMIC_RELAXED); }

static struct umdisp_dev *disp;
static void present_cb(void *ctx, uint32_t display, uint32_t plane, const void *px, uint32_t w, uint32_t h,
                       uint32_t stride, uint32_t fmt)
{
	(void)ctx; (void)display;
	umdisp_present_external(disp, plane, px, w, h, stride, fmt);
}

static struct umgpu_dev *gpu;
static uint32_t gpu_queue;
static void doorbell(void *ctx) { (void)ctx; umgpu_notify(gpu, gpu_queue); }
static void ring_wait(void *ctx) { (void)ctx; usleep(200); }

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static int wait_u64(volatile uint64_t *p, uint64_t v, uint64_t ms)
{
	uint64_t end = now_ms() + ms;
	while (__atomic_load_n(p, __ATOMIC_ACQUIRE) < v)
		if (now_ms() > end)
			return -1;
		else
			usleep(100);
	return 0;
}

static int wait_u32(volatile uint32_t *p, uint32_t v, uint64_t ms)
{
	uint64_t end = now_ms() + ms;
	while (__atomic_load_n(p, __ATOMIC_ACQUIRE) < v)
		if (now_ms() > end)
			return -1;
		else
			usleep(100);
	return 0;
}

/* kernel ring writer (what drivers/UMGPU does) */
static struct umgpu_ring_prod kprod;
static uint32_t kdone_expect;
static void kring_send(struct umgpu_stream *s)
{
	uint32_t n = 0;
	for (uint32_t off = 0; off < s->len; off += ((struct umgpu_rec_hdr *)(s->buf + off))->size)
		n++;
	gpu_queue = UMGPU_QUEUE_KERNEL;
	umgpu_ring_push_stream(&kprod, s->buf, s->len, doorbell, ring_wait, NULL);
	kdone_expect += n;
}

static void build_user_stream(struct umgpu_stream *s, uint32_t readback_mem)
{
	struct umgpu_semaphore_create *sem = UMGPU_REC(s, struct umgpu_semaphore_create, UMGPU_OP_SEMAPHORE_CREATE);
	sem->id = 1; sem->fence_index = 0;

	struct umgpu_image_create *ic = UMGPU_REC(s, struct umgpu_image_create, UMGPU_OP_IMAGE_CREATE);
	ic->id = 2; ic->type = 1 /* 2D */; ic->format = VKF_B8G8R8A8_UNORM; ic->width = W; ic->height = H; ic->depth = 1;
	ic->mip_levels = 1; ic->array_layers = 1; ic->samples = 1; ic->usage = VK_USAGE_COLOR_ATTACHMENT | VK_USAGE_TRANSFER_SRC;
	ic->flags = UMGPU_IMAGEF_EXPORTABLE;

	struct umgpu_image_view_create *vc = UMGPU_REC(s, struct umgpu_image_view_create, UMGPU_OP_IMAGE_VIEW_CREATE);
	vc->id = 3; vc->image = 2; vc->view_type = 1 /* 2D */;

	umgpu_enc_shader(s, 4, tri_vert, sizeof(tri_vert));
	umgpu_enc_shader(s, 5, tri_frag, sizeof(tri_frag));

	struct umgpu_pipeline_layout_create *pl = UMGPU_REC(s, struct umgpu_pipeline_layout_create, UMGPU_OP_PIPELINE_LAYOUT_CREATE);
	pl->id = 6; pl->nsets = 0; pl->push_size = 16; pl->push_stages = VK_STAGE_FRAGMENT;

	struct umgpu_graphics_pipeline_create gp;
	memset(&gp, 0, sizeof(gp));
	gp.id = 7; gp.layout = 6; gp.vs.module = 4; gp.fs.module = 5; gp.topology = VK_TOPO_TRIANGLE_LIST; gp.samples = 1;
	gp.ncolor = 1; gp.color_formats[0] = VKF_B8G8R8A8_UNORM; gp.blend[0].write_mask = 0xf;
	struct umgpu_vtx_binding vb = { 0, 8, 0, 1 };
	struct umgpu_vtx_attr va = { 0, 0, VKF_R32G32_SFLOAT, 0 };
	umgpu_enc_graphics_pipeline(s, &gp, "main", "main", &vb, 1, &va, 1);

	struct umgpu_buffer_create *rb = UMGPU_REC(s, struct umgpu_buffer_create, UMGPU_OP_BUFFER_CREATE);
	rb->id = 8; rb->mem = readback_mem; rb->offset = 0; rb->size = W * H * 4; rb->usage = UMGPU_USAGE_BUFFER_DEFAULT;

	struct umgpu_memory_alloc *ma = UMGPU_REC(s, struct umgpu_memory_alloc, UMGPU_OP_MEMORY_ALLOC);
	ma->id = 9; ma->size = 65536;
	struct umgpu_buffer_create *vbuf = UMGPU_REC(s, struct umgpu_buffer_create, UMGPU_OP_BUFFER_CREATE);
	vbuf->id = 10; vbuf->mem = 9; vbuf->size = 4096; vbuf->usage = VK_BUF_USAGE_VERTEX | VK_BUF_USAGE_TRANSFER_DST;

	struct umgpu_command_buffer_create *cc = UMGPU_REC(s, struct umgpu_command_buffer_create, UMGPU_OP_COMMAND_BUFFER_CREATE);
	cc->id = 11;

	struct umgpu_cb_begin *cbb = UMGPU_REC(s, struct umgpu_cb_begin, UMGPU_OP_CB_BEGIN);
	cbb->cb = 11;
	static const float verts[6] = { -0.8f, 0.8f, 0.8f, 0.8f, 0.0f, -0.8f };
	umgpu_enc_update_buffer(s, 10, 0, verts, sizeof(verts));
	struct umgpu_cmd_barrier *b1 = UMGPU_REC(s, struct umgpu_cmd_barrier, UMGPU_OP_CMD_BARRIER);
	b1->src_stages = S2_ALL_COMMANDS; b1->src_access = A2_MEMORY_WRITE; b1->dst_stages = S2_ALL_COMMANDS;
	b1->dst_access = A2_MEMORY_READ | A2_MEMORY_WRITE;

	struct umgpu_cmd_begin_rendering *br = UMGPU_REC(s, struct umgpu_cmd_begin_rendering, UMGPU_OP_CMD_BEGIN_RENDERING);
	br->width = W; br->height = H; br->layers = 1; br->ncolor = 1;
	br->color[0].view = 3; br->color[0].load_op = VK_LOAD_OP_CLEAR; br->color[0].store_op = VK_STORE_OP_STORE;
	br->color[0].clear.f[0] = 0.0f; br->color[0].clear.f[1] = 0.0f; br->color[0].clear.f[2] = 1.0f; br->color[0].clear.f[3] = 1.0f;

	struct umgpu_cmd_bind_pipeline *bp = UMGPU_REC(s, struct umgpu_cmd_bind_pipeline, UMGPU_OP_CMD_BIND_PIPELINE);
	bp->bind_point = 0; bp->pipeline = 7;
	static const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
	umgpu_enc_push_constants(s, 6, VK_STAGE_FRAGMENT, 0, green, sizeof(green));
	struct umgpu_cmd_bind_vertex_buffers *bv = (struct umgpu_cmd_bind_vertex_buffers *)
		umgpu_rec(s, UMGPU_OP_CMD_BIND_VERTEX_BUFFERS, sizeof(*bv) + sizeof(struct umgpu_vbuf));
	bv->first = 0; bv->count = 1; bv->b[0].buffer = 10; bv->b[0].offset = 0;
	struct umgpu_cmd_draw *dr = UMGPU_REC(s, struct umgpu_cmd_draw, UMGPU_OP_CMD_DRAW);
	dr->vertex_count = 3; dr->instance_count = 1;
	UMGPU_REC(s, struct umgpu_rec_hdr, UMGPU_OP_CMD_END_RENDERING);

	struct umgpu_cmd_barrier *b2 = UMGPU_REC(s, struct umgpu_cmd_barrier, UMGPU_OP_CMD_BARRIER);
	*b2 = *b1;
	b2->h.op = UMGPU_OP_CMD_BARRIER;
	struct umgpu_cmd_copy_buffer_image *cp = (struct umgpu_cmd_copy_buffer_image *)
		umgpu_rec(s, UMGPU_OP_CMD_COPY_IMAGE_TO_BUFFER, sizeof(*cp) + sizeof(struct umgpu_buffer_image_copy));
	cp->buffer = 8; cp->image = 2; cp->nregions = 1; cp->r[0].w = W; cp->r[0].h = H; cp->r[0].d = 1;
	struct umgpu_cmd_barrier *b3 = UMGPU_REC(s, struct umgpu_cmd_barrier, UMGPU_OP_CMD_BARRIER);
	b3->src_stages = S2_ALL_COMMANDS; b3->src_access = A2_MEMORY_WRITE;
	b3->dst_stages = 0x4000ull /* HOST */; b3->dst_access = 0x2000ull /* HOST_READ */;
	struct umgpu_cb_end *ce = UMGPU_REC(s, struct umgpu_cb_end, UMGPU_OP_CB_END);
	ce->cb = 11;

	uint32_t cbs[1] = { 11 };
	struct umgpu_sem_op sig = { 1, 0, 1 };
	umgpu_enc_submit(s, cbs, 1, NULL, 0, &sig, 1);

	struct umgpu_present *pr = UMGPU_REC(s, struct umgpu_present, UMGPU_OP_PRESENT);
	pr->image = 2; pr->display = 0; pr->plane = 0;
	pr->wait.sem = 1; pr->wait.value = 1;
	pr->signal.sem = 1; pr->signal.value = 2;

	struct umgpu_resource_export *ex = UMGPU_REC(s, struct umgpu_resource_export, UMGPU_OP_RESOURCE_EXPORT);
	ex->id = 2; ex->cookie = 0x1234;
}

static int read_file(const char *path, struct umgpu_stream *s)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return -1;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	s->buf = malloc((size_t)n);
	s->len = s->cap = (uint32_t)n;
	int ok = s->buf && fread(s->buf, 1, (size_t)n, f) == (size_t)n;
	fclose(f);
	return ok ? 0 : -1;
}

/* read and return all responses */
static int drain_resp(struct umgpu_ring_hdr *rh, struct umgpu_resp_error *last_err, struct umgpu_resp_export *exp)
{
	uint8_t *data = (uint8_t *)rh + rh->data_offset;
	int n = 0;
	for (;;) {
		uint32_t tail = rh->tail, head = __atomic_load_n(&rh->head, __ATOMIC_ACQUIRE);
		if (tail == head)
			break;
		struct umgpu_rec_hdr *h = (struct umgpu_rec_hdr *)(data + (tail & (rh->size - 1)));
		if (h->op == UMGPU_RESP_ERROR && last_err)
			memcpy(last_err, h, sizeof(*last_err));
		if (h->op == UMGPU_RESP_EXPORT && exp)
			memcpy(exp, h, sizeof(*exp));
		if (h->op != UMGPU_RESP_PAD)
			n++;
		__atomic_store_n(&rh->tail, tail + h->size, __ATOMIC_RELEASE);
	}
	return n;
}

/* drain responses, keeping the first and the last error */
static int drain_errors(struct umgpu_ring_hdr *rh, struct umgpu_resp_error *first, struct umgpu_resp_error *last)
{
	uint8_t *data = (uint8_t *)rh + rh->data_offset;
	int n = 0;
	for (;;) {
		uint32_t tail = rh->tail, head = __atomic_load_n(&rh->head, __ATOMIC_ACQUIRE);
		if (tail == head)
			break;
		struct umgpu_rec_hdr *h = (struct umgpu_rec_hdr *)(data + (tail & (rh->size - 1)));
		if (h->op == UMGPU_RESP_ERROR) {
			if (n++ == 0)
				memcpy(first, h, sizeof(*first));
			memcpy(last, h, sizeof(*last));
		}
		__atomic_store_n(&rh->tail, tail + h->size, __ATOMIC_RELEASE);
	}
	return n;
}

int main(int argc, char **argv)
{
	const char *out = argc > 1 ? argv[1] : "/tmp/xnu-um-gpu/out";
	char path[4096];
	setvbuf(stdout, NULL, _IONBF, 0);

	int fd = memfd_create("xnu-um-ram", 0);
	if (fd < 0 || ftruncate(fd, (off_t)RAM_SIZE)) {
		perror("memfd");
		return 2;
	}
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ram == MAP_FAILED)
		return 2;
	int wfd = memfd_create("xnu-um-gpu", 0);
	if (wfd < 0 || ftruncate(wfd, (off_t)WIN_SIZE)) {
		perror("memfd");
		return 2;
	}
	win = mmap(NULL, WIN_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, wfd, 0);
	if (win == MAP_FAILED)
		return 2;
	const int in_window = getenv("UMGPU_TEST_WINDOW") && atoi(getenv("UMGPU_TEST_WINDOW"));

	/* display0 at RAM+0, gpu0 at RAM+48 MiB, readback pages at RAM+80 MiB (or window+64 KiB) */
	struct umdisp_config dc;
	memset(&dc, 0, sizeof(dc));
	dc.nmodes = 1;
	dc.modes[0] = (struct umdisp_mode){ W, H, 60000, UMDISP_MODE_PREFERRED };
	dc.png_dir = out;
	uint64_t dsz = umdisp_shm_size(&dc);
	struct umdev_env de = { ram, dsz, PHYS_BASE, pa_to_hva, fd, PHYS_BASE, RAM_SIZE, raise_irq, NULL, NULL,
	                        wfd, WIN_BASE, WIN_SIZE, NULL };
	CHECK(umdisp_create(&de, &dc, &disp) == 0, "umdisp_create");

	struct umgpu_config gc;
	memset(&gc, 0, sizeof(gc));
	gc.nslots = 4;
	gc.cmd_ring_size = 4096;     /* small: forces PAD records and wrap-around */
	gc.resp_ring_size = 4096;
	gc.present = present_cb;
	gc.verbose = getenv("UMGPU_VERBOSE") != NULL;
	uint64_t gsz = umgpu_shm_size(&gc);
	uint64_t goff = 48ull << 20;
	struct umdev_env ge = { ram + goff, gsz, PHYS_BASE + goff, pa_to_hva, fd, PHYS_BASE, RAM_SIZE, raise_irq, NULL, NULL,
	                        wfd, WIN_BASE, WIN_SIZE, NULL };
	const char *why = "";
	int rc = umgpu_create(&ge, &gc, &gpu, &why);
	if (rc) {
		printf("SKIP: umgpu_create failed: %s\n", why);
		return 77;
	}
	struct umgpu_shm_header *hdr = (struct umgpu_shm_header *)(ram + goff);
	printf("gpu: %s api %u.%u caps %#llx shm %llu bytes slot_size %u%s\n", hdr->device_name,
	       hdr->vk_api_version >> 22, (hdr->vk_api_version >> 12) & 0x3ff, (unsigned long long)hdr->caps,
	       (unsigned long long)gsz, hdr->slot_size, getenv("UMGPU_FORCE_SHADOW") ? " (forced shadow)" : "");
	CHECK(hdr->magic == UMGPU_MAGIC && hdr->version_major == UMGPU_VERSION_MAJOR, "header");
	umgpu_ring_prod_init(&kprod, (uint8_t *)hdr + hdr->kring_offset);

	/* ---- kernel: open slot 1, import readback pages (two 8 KiB pieces, out of order) ---- */
	const uint32_t slot = 1;
	const uint64_t rb_pa = in_window ? WIN_BASE + 65536 : PHYS_BASE + (80ull << 20);
	uint8_t *rb = pa_to_hva(NULL, rb_pa, 32768);
	printf("readback pages at pa %#llx (%s)\n", (unsigned long long)rb_pa, in_window ? "GPU window memfd" : "guest RAM");
	const uint32_t mem_id = UMGPU_KERNEL_ID_BASE + 1;
	memset(rb, 0xcd, 32768);
	struct umgpu_stream ks = { 0 };
	struct umgpu_k_slot_open *so = UMGPU_REC(&ks, struct umgpu_k_slot_open, UMGPU_OP_K_SLOT_OPEN);
	so->slot = slot; so->pid = 4242;
	struct umgpu_k_memory_import *mi = (struct umgpu_k_memory_import *)
		umgpu_rec(&ks, UMGPU_OP_K_MEMORY_IMPORT, sizeof(*mi) + 2 * sizeof(struct umgpu_seg));
	mi->slot = slot; mi->id = mem_id; mi->size = 16384; mi->flags = UMGPU_MEMF_COHERENT; mi->nsegs = 2;
	mi->segs[0] = (struct umgpu_seg){ rb_pa + 16384, 8192 };
	mi->segs[1] = (struct umgpu_seg){ rb_pa, 8192 };
	kring_send(&ks);
	CHECK(wait_u32(&hdr->kring_done, kdone_expect, 5000) == 0, "kernel ring not processed");
	CHECK(hdr->kring_status == 0, "kernel ring status %d", hdr->kring_status);

	uint8_t *sbase = (uint8_t *)hdr + hdr->slot_offset + (uint64_t)slot * hdr->slot_size;
	struct umgpu_slot_status *st = (struct umgpu_slot_status *)sbase;
	CHECK(st->open == 1, "slot open");

	/* ---- user: record the stream to a file, read it back, feed it through the ring ---- */
	struct umgpu_stream us = { 0 };
	build_user_stream(&us, mem_id);
	snprintf(path, sizeof(path), "%s/triangle.umgs", out);
	FILE *f = fopen(path, "wb");
	CHECK(f && fwrite(us.buf, 1, us.len, f) == us.len, "write %s", path);
	if (f)
		fclose(f);
	struct umgpu_stream replay = { 0 };
	CHECK(read_file(path, &replay) == 0 && replay.len == us.len, "read back %s", path);
	printf("recorded stream: %u bytes -> %s\n", replay.len, path);

	struct umgpu_ring_prod up;
	umgpu_ring_prod_init(&up, sbase + hdr->slot_cmd_offset);
	gpu_queue = UMGPU_QUEUE_SLOT(slot);
	/* 3000 bytes of NOPs first so that the 3+ KiB stream must wrap the 4 KiB ring */
	struct umgpu_stream nops = { 0 };
	for (int i = 0; i < 3; i++)
		umgpu_rec(&nops, UMGPU_OP_NOP, 1000);
	CHECK(umgpu_ring_push_stream(&up, nops.buf, nops.len, doorbell, ring_wait, NULL) == 0, "push nops");
	uint64_t t0 = now_ms();
	CHECK(umgpu_ring_push_stream(&up, replay.buf, replay.len, doorbell, ring_wait, NULL) == 0, "push stream");
	CHECK(wait_u64(&st->timeline[0], 2, 10000) == 0, "timeline[0] reached %llu, want 2 (error %d op %#x obj %u)",
	      (unsigned long long)st->timeline[0], st->error, st->error_op, st->error_obj);
	umgpu_idle(gpu, 5000000000ull);
	printf("stream executed in %llu ms, cmd_done=%llu bytes (ring %u bytes), submits_done=%llu, irqs=%d\n",
	       (unsigned long long)(now_ms() - t0), (unsigned long long)st->cmd_done, up.size,
	       (unsigned long long)st->submits_done, irqs);
	CHECK(st->error == 0, "slot error %d op %#x obj %u", st->error, st->error_op, st->error_obj);
	CHECK(st->cmd_done > nops.len + replay.len, "ring wrapped with PAD (cmd_done %llu > nops %u + stream %u)",
	      (unsigned long long)st->cmd_done, nops.len, replay.len);
	umgpu_stream_free(&nops);

	struct umgpu_resp_export ex = { 0 };
	struct umgpu_resp_error er = { 0 };
	struct umgpu_ring_hdr *resp = (struct umgpu_ring_hdr *)(sbase + hdr->slot_resp_offset);
	drain_resp(resp, &er, &ex);
	CHECK(ex.h.op == UMGPU_RESP_EXPORT && ex.cookie == 0x1234 && ex.token != 0, "export response");

	/* ---- pixels in guest pages: logical offset o lives in seg (o < 8192 ? +16384 : -8192) ---- */
	uint8_t img[W * H * 4];
	memcpy(img, rb + 16384, 8192);
	memcpy(img + 8192, rb, 8192);
	int green = 0, blue = 0, other = 0;
	for (int i = 0; i < W * H; i++) {
		const uint8_t *p = img + i * 4; /* B G R A */
		if (p[0] == 0 && p[1] == 255 && p[2] == 0 && p[3] == 255) green++;
		else if (p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255) blue++;
		else other++;
	}
	const uint8_t *c = img + (32 * W + 32) * 4, *k = img + (2 * W + 2) * 4;
	printf("readback: center BGRA=%u,%u,%u,%u corner BGRA=%u,%u,%u,%u green=%d blue=%d other=%d\n",
	       c[0], c[1], c[2], c[3], k[0], k[1], k[2], k[3], green, blue, other);
	CHECK(c[0] == 0 && c[1] == 255 && c[2] == 0, "center pixel is not the triangle color");
	CHECK(k[0] == 255 && k[1] == 0 && k[2] == 0, "corner pixel is not the clear color");
	/* triangle area: 0.5 * (1.6*32) * (1.6*32) = 1310.7 px, edges may round either way */
	CHECK(green > 1200 && green < 1420 && green + blue == W * H, "coverage green=%d blue=%d", green, blue);

	/* ---- display: compose the GPU-presented frame, dump PNG ---- */
	umdisp_tick(disp);
	uint32_t fw, fh;
	const uint32_t *fr = umdisp_last_frame(disp, &fw, &fh);
	CHECK(fr && fw == W && fh == H, "display frame");
	if (fr) {
		printf("display: %ux%u frame center XRGB=%#08x corner=%#08x, pngs written=%llu\n", fw, fh,
		       fr[32 * W + 32], fr[2 * W + 2], (unsigned long long)umdisp_frames_written(disp));
		CHECK(fr[32 * W + 32] == 0x0000ff00u && fr[2 * W + 2] == 0x000000ffu, "display pixels");
	}
	CHECK(umdisp_frames_written(disp) >= 1, "png written");

	/* ---- dumb-framebuffer path: guest writes fb0 directly (what UMFramebuffer/WindowServer do) ---- */
	struct umdisp_shm *ds = (struct umdisp_shm *)ram;
	uint32_t *fb0 = (uint32_t *)(ram + ds->fb_offset);
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++)
			fb0[y * (ds->planes[0].stride / 4) + x] = (x < W / 2) ? 0x00ff0000u : 0x00ffffffu;
	ds->planes[0].req_gen++;            /* a guest flip: drops the GPU override */
	ds->irq_mask = UMDISP_IRQ_VSYNC | UMDISP_IRQ_FLIP;
	int irq_before = irqs;
	umdisp_tick(disp);
	fr = umdisp_last_frame(disp, &fw, &fh);
	CHECK(fr[5] == 0x00ff0000u && fr[W - 5] == 0x00ffffffu, "fb0 scanout %#x %#x", fr[5], fr[W - 5]);
	/* a plain full-screen XRGB8888 fb is scanned out in place: the frame IS guest VRAM, no host copy */
	uint64_t ncomp = 0, nzc = 0;
	umdisp_stats(disp, &ncomp, &nzc);
	printf("display: fb0 scanout %s (frame %p, fb0 %p), composed %llu, zero-copy %llu\n",
	       (const void *)fr == (const void *)fb0 ? "zero-copy" : "COPIED", (const void *)fr, (void *)fb0,
	       (unsigned long long)ncomp, (unsigned long long)nzc);
	CHECK((const void *)fr == (const void *)fb0 && nzc >= 1, "fb0 scanout is zero-copy");
	CHECK(ds->planes[0].done_gen == ds->planes[0].req_gen && (ds->irq_status & UMDISP_IRQ_FLIP), "flip latched");
	CHECK(irqs > irq_before, "display irq raised");
	CHECK(umdisp_frames_written(disp) >= 2, "second png written");

	/* ---- PAGES primary from 3 out-of-order segments, one in the GPU window: one remapped view, no copy ---- */
	{
		struct umdisp_seg *sgt = (struct umdisp_seg *)(ram + ds->sg_offset);
		const uint64_t pa0 = PHYS_BASE + (84ull << 20), paw = WIN_BASE + (256u << 10);
		sgt[0] = (struct umdisp_seg){ pa0 + 8192, 8192 };   /* image bytes [0, 8K) */
		sgt[1] = (struct umdisp_seg){ paw, 4096 };          /* [8K, 12K): GPU window memfd */
		sgt[2] = (struct umdisp_seg){ pa0, 4096 };          /* [12K, 16K) */
		uint32_t *part[3] = { pa_to_hva(NULL, sgt[0].pa, 8192), pa_to_hva(NULL, paw, 4096), pa_to_hva(NULL, pa0, 4096) };
		const uint32_t first[3] = { 0, 2048, 3072 }, count[3] = { 2048, 1024, 1024 };
		for (int k = 0; k < 3; k++)
			for (uint32_t i = 0; i < count[k]; i++)
				part[k][i] = 0x00a00000u | (first[k] + i);
		struct umdisp_perf pf0, pf1;
		umdisp_perf_get(disp, &pf0);
		ds->planes[0].src_kind = UMDISP_SRC_PAGES;
		ds->planes[0].src = 0;
		ds->planes[0].sg_count = 3;
		ds->planes[0].stride = W * 4;
		ds->planes[0].format = UMDISP_FMT_XRGB8888;
		ds->planes[0].req_gen++;
		umdisp_tick(disp);
		fr = umdisp_last_frame(disp, &fw, &fh);
		int bad = 0;
		for (int i = 0; fr && i < W * H; i++)
			bad += fr[i] != (0x00a00000u | (uint32_t)i);
		part[1][5] = 0x00123456u;                           /* live: a guest write shows without a new list */
		ds->planes[0].req_gen++;
		umdisp_tick(disp);
		const uint32_t *fr2 = umdisp_last_frame(disp, &fw, &fh);
		umdisp_perf_get(disp, &pf1);
		uint64_t nc2 = 0, nz2 = 0;
		umdisp_stats(disp, &nc2, &nz2);
		printf("display: PAGES primary (3 segments, 1 in the GPU window): %d mismatches, live write %s, remaps %llu "
		       "reused %llu, copied %llu B, zero-copy frames +%llu\n", bad, fr2 && fr2[2048 + 5] == 0x00123456u ? "seen" : "MISSING",
		       (unsigned long long)(pf1.pages_remaps - pf0.pages_remaps),
		       (unsigned long long)(pf1.pages_remap_hits - pf0.pages_remap_hits),
		       (unsigned long long)(pf1.copy_bytes - pf0.copy_bytes), (unsigned long long)(nz2 - nzc));
		CHECK(fr && bad == 0, "PAGES pixels (%d mismatches)", bad);
		CHECK(fr2 && fr2[2048 + 5] == 0x00123456u, "PAGES view is live");
		CHECK(pf1.pages_remaps - pf0.pages_remaps == 1 && pf1.pages_remap_hits - pf0.pages_remap_hits >= 1,
		      "one remap, then reuse");
		CHECK(pf1.copy_bytes == pf0.copy_bytes && nz2 - nzc >= 2, "PAGES scanout without a copy");
		/* a new list (swap the two RAM pieces' roles): rebuilt */
		sgt[2] = (struct umdisp_seg){ pa0 + 4096, 4096 };
		ds->planes[0].req_gen++;
		umdisp_tick(disp);
		umdisp_perf_get(disp, &pf1);
		CHECK(pf1.pages_remaps - pf0.pages_remaps == 2, "remap rebuilt after a list change");
		ds->planes[0].src_kind = UMDISP_SRC_FB;
		ds->planes[0].src = 0;
		ds->planes[0].req_gen++;
		umdisp_tick(disp);
	}

	/* ---- error paths ---- */
	struct umgpu_stream bad = { 0 };
	struct umgpu_buffer_create *bb = UMGPU_REC(&bad, struct umgpu_buffer_create, UMGPU_OP_BUFFER_CREATE);
	bb->id = 100; bb->mem = 0x777; bb->size = 16;                       /* unknown memory */
	struct umgpu_k_memory_import *km = UMGPU_REC(&bad, struct umgpu_k_memory_import, UMGPU_OP_K_MEMORY_IMPORT);
	km->slot = slot; km->id = UMGPU_KERNEL_ID_BASE + 9; km->nsegs = 0;    /* privileged op on a user ring */
	struct umgpu_cmd_draw *dd = UMGPU_REC(&bad, struct umgpu_cmd_draw, UMGPU_OP_CMD_DRAW); /* no command buffer */
	dd->vertex_count = 3;
	uint64_t before = st->cmd_done;
	CHECK(umgpu_ring_push_stream(&up, bad.buf, bad.len, doorbell, ring_wait, NULL) == 0, "push bad");
	CHECK(wait_u64(&st->cmd_done, before + bad.len, 5000) == 0, "bad stream consumed");
	umgpu_idle(gpu, 2000000000ull);
	int nresp = drain_resp(resp, &er, NULL);
	printf("error path: %d responses, last err=%d op=%#x, sticky slot error=%d op=%#x obj=%#x\n", nresp, er.err,
	       er.op, st->error, st->error_op, st->error_obj);
	CHECK(nresp == 3 && st->error == -2 /* first: ENOENT */ && st->error_obj == 0x777, "errors reported");
	CHECK(er.op == UMGPU_OP_CMD_DRAW && er.err == -22, "last error EINVAL for draw outside cb");

	/* ---- object lifetime: one-time command buffers, K_MEMORY_RELEASE revokes bound objects ---- */
	struct umgpu_stream lt = { 0 };
	uint32_t cb11 = 11;
	umgpu_enc_submit(&lt, &cb11, 1, NULL, 0, NULL, 0);                    /* already submitted -> EINVAL */
	before = st->cmd_done;
	gpu_queue = UMGPU_QUEUE_SLOT(slot);
	CHECK(umgpu_ring_push_stream(&up, lt.buf, lt.len, doorbell, ring_wait, NULL) == 0, "push resubmit");
	CHECK(wait_u64(&st->cmd_done, before + lt.len, 5000) == 0, "resubmit consumed");
	memset(&er, 0, sizeof(er));
	drain_resp(resp, &er, NULL);
	CHECK(er.op == UMGPU_OP_SUBMIT && er.err == -22 && er.obj == 11, "resubmit of a one-time cb rejected");

	struct umgpu_stream kr = { 0 };
	struct umgpu_k_memory_release *rl = UMGPU_REC(&kr, struct umgpu_k_memory_release, UMGPU_OP_K_MEMORY_RELEASE);
	rl->slot = slot; rl->id = mem_id;
	kring_send(&kr);
	CHECK(wait_u32(&hdr->kring_done, kdone_expect, 5000) == 0 && hdr->kring_status == 0, "memory release");
	kring_send(&kr);                                                       /* second release: gone */
	CHECK(wait_u32(&hdr->kring_done, kdone_expect, 5000) == 0 && hdr->kring_status == -2, "double release ENOENT");

	struct umgpu_stream rv = { 0 };
	struct umgpu_destroy *dz = UMGPU_REC(&rv, struct umgpu_destroy, UMGPU_OP_DESTROY);
	dz->id = 8;                                     /* readback buffer was bound to the released memory */
	struct umgpu_cb_begin *b2 = UMGPU_REC(&rv, struct umgpu_cb_begin, UMGPU_OP_CB_BEGIN);
	b2->cb = 11;
	struct umgpu_cb_end *e2 = UMGPU_REC(&rv, struct umgpu_cb_end, UMGPU_OP_CB_END);
	e2->cb = 11;
	struct umgpu_destroy *dv = UMGPU_REC(&rv, struct umgpu_destroy, UMGPU_OP_DESTROY);
	dv->id = 10;                                    /* vertex buffer: destroyed after cb 11 was recorded */
	umgpu_enc_submit(&rv, &cb11, 1, NULL, 0, NULL, 0);
	before = st->cmd_done;
	gpu_queue = UMGPU_QUEUE_SLOT(slot);
	CHECK(umgpu_ring_push_stream(&up, rv.buf, rv.len, doorbell, ring_wait, NULL) == 0, "push revoke checks");
	CHECK(wait_u64(&st->cmd_done, before + rv.len, 5000) == 0, "revoke checks consumed");
	struct umgpu_resp_error first = { 0 };
	umgpu_idle(gpu, 2000000000ull);
	int nr = drain_errors(resp, &first, &er);   /* first: ENOENT on 8, last: ESTALE on the submit */
	printf("lifetime: resubmit err=-22, release ok, %d errors: revoked buffer err=%d obj=%u, stale submit err=%d obj=%u\n",
	       nr, first.err, first.obj, er.err, er.obj);
	CHECK(first.op == UMGPU_OP_DESTROY && first.err == -2 && first.obj == 8, "buffer revoked with its memory");
	CHECK(er.op == UMGPU_OP_SUBMIT && er.err == -70 && er.obj == 11, "stale cb rejected with ESTALE");
	umgpu_stream_free(&lt); umgpu_stream_free(&kr); umgpu_stream_free(&rv);

	/* ---- kernel close ---- */
	struct umgpu_stream kc = { 0 };
	struct umgpu_k_slot_close *sc = UMGPU_REC(&kc, struct umgpu_k_slot_close, UMGPU_OP_K_SLOT_CLOSE);
	sc->slot = slot;
	kring_send(&kc);
	CHECK(wait_u32(&hdr->kring_done, kdone_expect, 5000) == 0 && st->open == 0, "slot close");

	umgpu_destroy(gpu);
	umdisp_destroy(disp);
	umgpu_stream_free(&ks); umgpu_stream_free(&us); umgpu_stream_free(&replay); umgpu_stream_free(&bad);
	umgpu_stream_free(&kc);
	printf("%s (%d failures)\n", fails ? "FAILED" : "PASSED", fails);
	return fails ? 1 : 0;
}
