/*
 * P-EX1: the GPU exit summary line (umgpu_exit_summary), through the real glue (host/backends/gpu/gpu_module.c) and
 * the real exit-report table (host/runtime/exitrep.c); the other runtime calls are stubs here. Each case runs in a
 * child process (the exit reports run once per process) with stderr in a memfd:
 *   halt:  install, open the device, two VK slots, imports; the exit reports run (platform halt): one line, then
 *          the device close prints nothing more;
 *   close: the device close prints the line ("device close"); a later exit report prints nothing;
 *   stuck: d->lock held by another thread (a stuck slot): the summary still prints at once.
 * Usage: test_exitsum      (needs a Vulkan ICD, e.g. lavapipe; exit 77 = skipped)
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "runtime/runtime.h"
#include "../../host/backends/gpu/umgpu_internal.h"
#include "../../host/backends/display/umdisplay.h"
#include "../../drivers/UMGPU/user/umgpu_enc.h"

void um_exit_reports_run(void);   /* runtime_int.h */

#define RAM_SIZE  (64ull << 20)
#define PHYS_BASE 0x80000000ull
#define LEN 16384ull

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- runtime stubs for gpu_module.c ---- */
int um_verbose;
static struct um_dev_backend g_be;
static int g_nbe;
const char *um_opt_get(const char *name, unsigned idx)
{
	return !strcmp(name, "gpu") && idx == 0 ? "prewarm=0,window=0" : NULL;
}
int um_opt_kv(const char *s, const char *key, char *buf, size_t len)
{
	size_t kl = strlen(key);
	while (s && *s) {
		const char *e = strchr(s, ',');
		size_t l = e ? (size_t)(e - s) : strlen(s);
		if (l > kl && !strncmp(s, key, kl) && s[kl] == '=') {
			size_t vl = l - kl - 1 < len ? l - kl - 1 : len - 1;
			memcpy(buf, s + kl + 1, vl);
			buf[vl] = 0;
			return 1;
		}
		s = e ? e + 1 : NULL;
	}
	return 0;
}
int um_dev_register(const struct um_dev_backend *be) { g_be = *be; g_nbe++; return 0; }
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("xnu-um: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}
struct umdisp_dev *umdisp_module_device(void) { return NULL; }
void umdisp_present_external(struct umdisp_dev *d, uint32_t plane, const void *pixels, uint32_t w, uint32_t h,
                             uint32_t stride, uint32_t fmt)
{
	(void)d; (void)plane; (void)pixels; (void)w; (void)h; (void)stride; (void)fmt;
}

static uint8_t *ram;
static int ram_fd = -1;
static void *pa_to_hva(void *ctx, uint64_t pa, uint64_t len)
{
	(void)ctx;
	if (pa < PHYS_BASE || len > RAM_SIZE || pa - PHYS_BASE > RAM_SIZE - len)
		return NULL;
	return ram + (pa - PHYS_BASE);
}
static void raise_irq(void *ctx) { (void)ctx; }
void umdev_env_from_info(struct umdev_env *e, const struct um_dev_info *info)
{
	memset(e, 0, sizeof(*e));
	e->shm = ram + (info->shm_pa - PHYS_BASE); e->shm_size = info->shm_size; e->shm_pa = info->shm_pa;
	e->pa_to_hva = pa_to_hva; e->ram_fd = ram_fd; e->ram_phys_base = PHYS_BASE; e->ram_size = RAM_SIZE;
	e->raise_irq = raise_irq; e->gpu_fd = -1;
}

/* ---- kernel ring ---- */
static struct umgpu_dev *gpu;   /* the "stuck" case only (umgpu_create directly) */
static struct umgpu_shm_header *hdr;
static struct umgpu_ring_prod kprod;
static uint32_t ksent;
static void doorbell(void *ctx)
{
	(void)ctx;
	if (gpu)
		umgpu_notify(gpu, UMGPU_QUEUE_KERNEL);
	else
		g_be.notify(g_be.ctx, UMGPU_QUEUE_KERNEL);
}
static void ring_wait(void *ctx) { (void)ctx; usleep(200); }
static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
static int ksend(struct umgpu_stream s)
{
	__atomic_store_n(&hdr->kring_status, 0, __ATOMIC_RELEASE);
	umgpu_ring_push_stream(&kprod, s.buf, s.len, doorbell, ring_wait, NULL);
	umgpu_stream_free(&s);
	uint32_t seq = ++ksent;
	uint64_t end = now_ms() + 5000;
	while ((int32_t)(__atomic_load_n(&hdr->kring_done, __ATOMIC_ACQUIRE) - seq) < 0) {
		if (now_ms() > end)
			return -1000;
		usleep(100);
	}
	return __atomic_load_n(&hdr->kring_status, __ATOMIC_ACQUIRE);
}
static struct umgpu_stream rec_open(uint32_t slot)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_slot_open *r = UMGPU_REC(&s, struct umgpu_k_slot_open, UMGPU_OP_K_SLOT_OPEN);
	r->slot = slot; r->pid = 4242; r->slot_class = UMGPU_SLOT_CLASS_VK;
	return s;
}
static struct umgpu_stream rec_close(uint32_t slot)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_slot_close *r = UMGPU_REC(&s, struct umgpu_k_slot_close, UMGPU_OP_K_SLOT_CLOSE);
	r->slot = slot;
	return s;
}
static struct umgpu_stream rec_import(uint32_t slot, uint32_t n)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_memory_import *r = (struct umgpu_k_memory_import *)
		umgpu_rec(&s, UMGPU_OP_K_MEMORY_IMPORT, sizeof(*r) + sizeof(struct umgpu_seg));
	r->slot = slot; r->id = UMGPU_KERNEL_ID_BASE + n; r->size = LEN; r->flags = UMGPU_MEMF_COHERENT; r->nsegs = 1;
	r->segs[0] = (struct umgpu_seg){ PHYS_BASE + (32ull << 20) + n * LEN, LEN };
	return s;
}
static struct umgpu_stream rec_release(uint32_t slot, uint32_t n)
{
	struct umgpu_stream s = { 0 };
	struct umgpu_k_memory_release *r = UMGPU_REC(&s, struct umgpu_k_memory_release, UMGPU_OP_K_MEMORY_RELEASE);
	r->slot = slot; r->id = UMGPU_KERNEL_ID_BASE + n;
	return s;
}

static int ram_init(void)
{
	ram_fd = memfd_create("xnu-um-ram", 0);
	if (ram_fd < 0 || ftruncate(ram_fd, (off_t)RAM_SIZE))
		return -1;
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, ram_fd, 0);
	return ram == MAP_FAILED ? -1 : 0;
}

/* install the real gpu module (linker section um_modules) and open gpu0 as the runtime would */
extern const struct um_module __start_um_modules[], __stop_um_modules[];
static int glue_open(void)
{
	for (const struct um_module *m = __start_um_modules; m < __stop_um_modules; m++)
		if (!strcmp(m->name, "gpu"))
			m->install(NULL);
	if (g_nbe != 1 || !g_be.open)
		return -1;
	struct um_dev_info info;
	memset(&info, 0, sizeof(info));
	info.shm_pa = PHYS_BASE; info.shm_size = g_be.shm_size; info.irq_line = 4;
	if (g_be.open(g_be.ctx, &info))
		return 77;
	hdr = (struct umgpu_shm_header *)ram;
	umgpu_ring_prod_init(&kprod, (uint8_t *)hdr + hdr->kring_offset);
	ksent = hdr->kring_done;
	return 0;
}

static int case_halt(void)
{
	int r = glue_open();
	if (r)
		return r;
	int ok = ksend(rec_open(1)) == 0 && ksend(rec_open(2)) == 0 && ksend(rec_import(1, 1)) == 0 &&
	         ksend(rec_import(2, 2)) == 0 && ksend(rec_import(1, 3)) == 0 && ksend(rec_release(1, 3)) == 0 &&
	         ksend(rec_release(1, 9)) != 0;   /* unknown id: answered -ENOENT, nothing released */
	if (!ok)
		return 3;
	fputs("TEST platform halt\n", stderr);
	um_exit_reports_run();
	um_exit_reports_run();   /* once per process */
	fputs("TEST device close\n", stderr);
	g_be.close(g_be.ctx);
	fputs("TEST end\n", stderr);
	return 0;
}

static int case_close(void)
{
	int r = glue_open();
	if (r)
		return r;
	if (ksend(rec_open(1)) || ksend(rec_import(1, 1)) || ksend(rec_open(3)) || ksend(rec_import(3, 2)) ||
	    ksend(rec_close(3)))
		return 3;
	fputs("TEST device close\n", stderr);
	g_be.close(g_be.ctx);
	fputs("TEST platform halt\n", stderr);
	um_exit_reports_run();   /* the device is gone: nothing */
	fputs("TEST end\n", stderr);
	return 0;
}

static int case_stuck(void)
{
	struct umgpu_config gc;
	memset(&gc, 0, sizeof(gc));
	gc.nslots = 4; gc.cmd_ring_size = 4096; gc.resp_ring_size = 4096;
	struct umdev_env ge;
	struct um_dev_info info;
	memset(&info, 0, sizeof(info));
	info.shm_pa = PHYS_BASE; info.shm_size = umgpu_shm_size(&gc);
	umdev_env_from_info(&ge, &info);
	const char *why = "";
	if (umgpu_create(&ge, &gc, &gpu, &why))
		return 77;
	hdr = (struct umgpu_shm_header *)ram;
	umgpu_ring_prod_init(&kprod, (uint8_t *)hdr + hdr->kring_offset);
	ksent = hdr->kring_done;
	if (ksend(rec_open(1)) || ksend(rec_import(1, 1)))
		return 3;
	pthread_mutex_lock(&gpu->lock);   /* as a slot stuck inside the worker would hold it */
	alarm(10);                         /* a summary that took the lock would hang here */
	uint64_t t0 = now_ms();
	fputs("TEST platform halt\n", stderr);
	umgpu_exit_summary(gpu, "platform halt");
	fprintf(stderr, "TEST took %llu ms\n", (unsigned long long)(now_ms() - t0));
	alarm(0);
	pthread_mutex_unlock(&gpu->lock);
	fputs("TEST device close\n", stderr);
	umgpu_destroy(gpu);
	fputs("TEST end\n", stderr);
	return 0;
}

/* run fn in a child with stderr in a memfd; returns its exit code, the captured text in out */
static int run_case(int (*fn)(void), char *out, size_t cap)
{
	int mfd = memfd_create("stderr", 0);
	if (mfd < 0)
		return -1;
	pid_t p = fork();
	if (p == 0) {
		dup2(mfd, 2);
		setvbuf(stderr, NULL, _IONBF, 0);
		_exit(ram_init() ? 2 : fn());
	}
	int ws = 0;
	waitpid(p, &ws, 0);
	ssize_t n = pread(mfd, out, cap - 1, 0);
	out[n > 0 ? n : 0] = 0;
	close(mfd);
	return WIFEXITED(ws) ? WEXITSTATUS(ws) : 128 + WTERMSIG(ws);
}

static int count(const char *s, const char *needle)
{
	int n = 0;
	for (const char *p = s; (p = strstr(p, needle)); p += strlen(needle))
		n++;
	return n;
}
/* the summary line must come after marker `after` and before marker `before` */
static int between(const char *s, const char *line, const char *after, const char *before)
{
	const char *a = strstr(s, after), *l = strstr(s, line), *b = strstr(s, before);
	return a && l && b && a < l && l < b;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	static char out[1 << 16];
	int rc = run_case(case_halt, out, sizeof(out));
	if (rc == 77) {
		printf("SKIP: no Vulkan device\n");
		return 77;
	}
	CHECK(rc == 0, "halt case exit %d:\n%s", rc, out);
	CHECK(count(out, "umgpu: exit summary") == 1, "halt: one summary line:\n%s", out);
	const char *want = "umgpu: exit summary (platform halt): held=0 dropped=0 timed_out=0 failed=0 open_slots=2 "
	                   "live_imports=2\n";
	CHECK(between(out, want, "TEST platform halt", "TEST device close"), "halt: line at the exit report:\n%s", out);
	printf("halt: %s", strstr(out, "umgpu: exit summary") ? strstr(out, "umgpu: exit summary") : "(none)\n");

	rc = run_case(case_close, out, sizeof(out));
	CHECK(rc == 0, "close case exit %d:\n%s", rc, out);
	CHECK(count(out, "umgpu: exit summary") == 1, "close: one summary line:\n%s", out);
	want = "umgpu: exit summary (device close): held=0 dropped=0 timed_out=0 failed=0 open_slots=1 live_imports=1\n";
	CHECK(between(out, want, "TEST device close", "TEST platform halt"), "close: line at the device close:\n%s", out);
	printf("close: %s", strstr(out, "umgpu: exit summary") ? strstr(out, "umgpu: exit summary") : "(none)\n");

	rc = run_case(case_stuck, out, sizeof(out));
	CHECK(rc == 0, "stuck case exit %d (14 = SIGALRM: the summary waited for the lock):\n%s", rc, out);
	CHECK(count(out, "umgpu: exit summary") == 1, "stuck: one summary line:\n%s", out);
	want = "umgpu: exit summary (platform halt): held=0 dropped=0 timed_out=0 failed=0 open_slots=1 live_imports=1\n";
	CHECK(between(out, want, "TEST platform halt", "TEST took"), "stuck: line with the lock held:\n%s", out);
	printf("stuck: %s", strstr(out, "TEST took") ? strstr(out, "TEST took") : "(none)\n");

	printf("%s (%d failures)\n", fails ? "FAILED" : "PASSED", fails);
	return fails ? 1 : 0;
}
