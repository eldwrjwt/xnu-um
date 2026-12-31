/*
 * P-MTL-CTMO: requests the metal helper does not acknowledge (slot close, memory release, import, slot open, stats),
 * driven through the gpu backend's MTL hooks (umtl_gpuhook.c) on the real launcher and a real xnu-um-metald. The
 * helper is stopped with SIGSTOP, so it never answers; nothing in metald changes.
 *   test_ctmo <rounds>            new code (built with -DMTLD_TEST_HOOKS=1, and usually short timeouts via -D)
 *   test_ctmo-old                 the live code (-DCTMO_OLD): shows the close, release and import answers it gives
 * Needs: XNU_UM_METALD_PATH, XNU_UM_M2V_DIR; root (CAP_SYS_PTRACE) to read the non-dumpable helper's maps.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "runtime/runtime.h"
#include "runtime/um_helper.h"
#include "backends/gpu/umgpu_backend.h"
#include "backends/metal/umtl_launch.h"

#ifndef MTLD_ACK_TIMEOUT_MS
#define MTLD_ACK_TIMEOUT_MS 30000
#endif
#ifndef MTLD_REAP_MS
#define MTLD_REAP_MS 10000
#endif

#define WIN_PA     0x100000000ull
#define RAM_SIZE   (64ull << 20)
#define SLOT_BASE  (1ull << 20)
#define SLOT_STR   (1ull << 20)       /* slot s window at SLOT_BASE + s * SLOT_STR */
#define CMD_OFF    16384u
#define CMD_SIZE   (256u * 1024)
#define RESP_OFF   (CMD_OFF + 16384u + CMD_SIZE)
#define RESP_SIZE  (64u * 1024)
#define WIN_LEN    (RESP_OFF + 16384u + RESP_SIZE)
#define IMP_BASE   (16ull << 20)      /* imports: IMP_BASE + n * 2 MiB, 2 MiB each */
#define DE_IO 5

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the runtime and gpu backend symbols umtl_gpuhook.c uses */
int um_verbose;
static int respawns, deaths;
/* P-MTL-KA: the gpu core's completion entry; these cases use only the synchronous hooks, so it never runs */
static int kreq_dones;
void umgpu_kreq_done(struct umgpu_dev *d, uint64_t cookie, int rc)
{
	(void)d; (void)cookie; (void)rc;
	__atomic_add_fetch(&kreq_dones, 1, __ATOMIC_SEQ_CST);
}
void um_log(const char *fmt, ...)
{
	char b[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (strstr(b, "respawned"))
		__atomic_add_fetch(&respawns, 1, __ATOMIC_SEQ_CST);
	if (strstr(b, "exited"))
		__atomic_add_fetch(&deaths, 1, __ATOMIC_SEQ_CST);
	fprintf(stderr, "xnu-um: %s\n", b);
}
uint32_t um_ncpus(void) { return 2; }
static int gfd = -1;
static uint8_t *gwin;
int um_gpu_window(uint64_t *pa, uint64_t *size, int *memfd)
{
	*pa = WIN_PA;
	*size = RAM_SIZE;
	*memfd = gfd;
	return 1;
}
void umgpu_slots_irq(struct umgpu_dev *d, uint64_t slot_bits) { (void)d; (void)slot_bits; }

#if !defined(CTMO_OLD) && MTLD_TEST_HOOKS
struct mtld_launcher *umtl_gpuhook_test_launcher(void);
void mtld_test_withhold_exit(struct mtld_launcher *L, int on);
int mtld_test_deliver_exit(struct mtld_launcher *L);
#endif
const struct umgpu_mtl_ops *umtl_gpu_hooks(void **ctx);

static const struct umgpu_mtl_ops *ops;
static void *octx;
static int devdummy;
static struct umdev_env env;

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static __attribute__((unused)) struct umgpu_slot_status *slot_st(uint32_t s) { return (void *)(gwin + SLOT_BASE + s * SLOT_STR); }

static int open_slot(uint32_t s)
{
	uint8_t *w = gwin + SLOT_BASE + s * SLOT_STR;
	memset(w, 0, WIN_LEN);
	struct umgpu_ring_hdr *cmd = (void *)(w + CMD_OFF), *resp = (void *)(w + RESP_OFF);
	cmd->size = CMD_SIZE;
	cmd->data_offset = 256;
	resp->size = RESP_SIZE;
	resp->data_offset = 256;
	struct umgpu_mtl_slot_info si = { .slot = s, .pid = 4242, .dev = (struct umgpu_dev *)&devdummy, .env = &env,
		.st = (void *)w, .pa = WIN_PA + SLOT_BASE + s * SLOT_STR, .len = WIN_LEN, .cmd_off = CMD_OFF,
		.resp_off = RESP_OFF, .cmd_size = CMD_SIZE, .resp_size = RESP_SIZE };
	int rc = ops->slot_open(octx, &si);
	if (!rc)
		slot_st(s)->open = 1;
	return rc;
}

static int import(uint32_t s, uint32_t id, uint32_t n)
{
	uint8_t buf[sizeof(struct umgpu_k_memory_import) + sizeof(struct umgpu_seg)];
	struct umgpu_k_memory_import *r = (void *)buf;
	memset(buf, 0, sizeof(buf));
	r->h.op = UMGPU_OP_K_MEMORY_IMPORT;
	r->h.size = sizeof(buf);
	r->slot = s;
	r->id = id;
	r->size = 2u << 20;
	r->flags = UMGPU_MEMF_COHERENT;
	r->nsegs = 1;
	r->segs[0].pa = WIN_PA + IMP_BASE + (uint64_t)n * (2u << 20);
	r->segs[0].len = 2u << 20;
	return ops->mem_import(octx, s, r);
}

static int close_slot(uint32_t s)
{
#ifdef CTMO_OLD
	ops->slot_close(octx, s);   /* void in the live code: the gpu backend then answers the kernel 0 */
	return 0;
#else
	return ops->slot_close(octx, s);
#endif
}

static pid_t helper_pid(void)
{
	for (int i = 0; i < UM_HELPER_LIVE_MAX; i++) {
		pid_t p;
		char name[64];
		if (um_helper_live(i, &p, name, sizeof(name)) && strstr(name, "metald"))
			return p;
	}
	return -1;
}

static int alive(pid_t p) { return p > 0 && kill(p, 0) == 0; }

/* 1: every thread of p is in the stopped state (T or t in /proc/p/task/N/stat) */
static int all_stopped(pid_t p)
{
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/task", (int)p);
	DIR *d = opendir(path);
	if (!d)
		return 0;
	int n = 0, ok = 1;
	struct dirent *de;
	while (ok && (de = readdir(d))) {
		if (de->d_name[0] < '0' || de->d_name[0] > '9')
			continue;
		char sp[96], buf[512];
		snprintf(sp, sizeof(sp), "/proc/%d/task/%.16s/stat", (int)p, de->d_name);
		FILE *f = fopen(sp, "r");
		if (!f)
			continue;   /* a thread that just exited */
		const size_t len = fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
		buf[len] = 0;
		const char *e = strrchr(buf, ')');   /* comm may hold spaces: the state follows the last ')' */
		ok = e && e[1] == ' ' && (e[2] == 'T' || e[2] == 't');
		n++;
	}
	closedir(d);
	return ok && n > 0;
}

/* SIGSTOP p and wait (up to 2 s) until all its threads have stopped: kill() returns when the signal is queued, and
   the group stop reaches the other threads later, so a thread may still answer a request sent right after it (the
   control thread answers imports and opens at once) */
static void stop_helper(pid_t p)
{
	kill(p, SIGSTOP);
	const uint64_t t = now_ms() + 2000;
	while (!all_stopped(p) && now_ms() < t)
		usleep(1000);
	CHECK(all_stopped(p), "helper %d: not every thread stopped 2 s after SIGSTOP", (int)p);
}

/* 1: a mapping of the helper covers file offset off of the GPU memfd; 0: none does; -1: maps unreadable (gone, or
   no privilege) */
static int maps_off(pid_t p, uint64_t off)
{
	char path[64], line[512];
	snprintf(path, sizeof(path), "/proc/%d/maps", (int)p);
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	int found = 0, any = 0;
	while (fgets(line, sizeof(line), f)) {
		any = 1;
		unsigned long long a, b, o;
		if (strstr(line, "memfd:xnu-um-gpu") && sscanf(line, "%llx-%llx %*s %llx", &a, &b, &o) == 3 && off >= o &&
		    off - o < b - a)
			found = 1;
	}
	fclose(f);
	return any ? found : -1;
}

static __attribute__((unused)) int wait_respawn(int before, int ms)
{
	uint64_t t = now_ms() + (uint64_t)ms;
	while (__atomic_load_n(&respawns, __ATOMIC_SEQ_CST) == before && now_ms() < t)
		usleep(20000);
	return __atomic_load_n(&respawns, __ATOMIC_SEQ_CST) != before;
}

/* process counters of this (the VM's) process */
struct pc { long fds, threads, anon_kb, data_kb; };
static __attribute__((unused)) void pcount(struct pc *c)
{
	memset(c, 0, sizeof(*c));
	DIR *d = opendir("/proc/self/fd");
	if (d) {
		while (readdir(d))
			c->fds++;
		closedir(d);
	}
	FILE *f = fopen("/proc/self/status", "r");
	char line[256];
	while (f && fgets(line, sizeof(line), f)) {
		sscanf(line, "Threads: %ld", &c->threads);
		sscanf(line, "RssAnon: %ld", &c->anon_kb);
		sscanf(line, "VmData: %ld", &c->data_kb);
	}
	if (f)
		fclose(f);
}

static const uint64_t T = MTLD_ACK_TIMEOUT_MS, RP = MTLD_REAP_MS;

#ifdef CTMO_OLD
/* the live code: what the kernel is told while the helper is alive (stopped) and still maps the pages */
static void old_case(int kind)
{
	static const char *const nm[] = { "slot close", "memory release", "memory import" };
	CHECK(open_slot(0) == 0, "open");
	if (kind != 2)
		CHECK(import(0, 0x80000010u, 0) == 0, "import");
	pid_t p = helper_pid();
	stop_helper(p);
	uint64_t t0 = now_ms();
	int rc = kind == 0 ? close_slot(0) : kind == 1 ? ops->mem_release(octx, 0, 0x80000010u) : import(0, 0x80000011u, 1);
	uint64_t dt = now_ms() - t0;
	/* close, release: what it maps when the kernel gets the answer (it is still stopped). import: the kernel got an
	   error and frees the pages; what the helper maps once it carries on with what it was sent */
	if (kind == 2) {
		kill(p, SIGCONT);
		usleep(1000000);
	}
	int ms = maps_off(p, SLOT_BASE), mi = maps_off(p, IMP_BASE + (kind == 2 ? (2u << 20) : 0));
	kill(p, SIGCONT);
	printf("old %s: answered after %llu ms: %s; helper pid %d %s; it maps the slot window: %d, the import: %d\n",
	       nm[kind], (unsigned long long)dt,
	       kind == 0 ? "0 to the kernel (h_slot_close is void, umgpu_core slot_close returns 0 for MTL slots)" :
	       rc == 0 ? "0" : rc == -DE_IO ? "-EIO" : "other", (int)p, alive(p) ? "alive" : "gone", ms, mi);
	CHECK(alive(p), "old: helper still alive");
	if (kind == 0)
		CHECK(ms == 1 && mi == 1, "old close: the helper still maps the slot window and the import after the 0");
	if (kind == 2)
		CHECK(rc != 0 && mi == 1, "old import: an error to the kernel (which then frees the pages) while the helper "
		      "maps them");
	kill(p, SIGKILL);
	usleep(300000);
	ops->device_gone(octx);
}
#else
static void growth(const char *what, int round, struct pc *base)
{
	struct pc c;
	pcount(&c);
	if (round == 1) {
		*base = c;
	} else {
		printf("%s round %d: fds %ld (round 1: %ld), threads %ld (%ld), RssAnon %ld KiB (%ld), VmData %ld KiB (%ld)\n",
		       what, round, c.fds, base->fds, c.threads, base->threads, c.anon_kb, base->anon_kb, c.data_kb,
		       base->data_kb);
		CHECK(c.fds == base->fds, "%s: fds %ld -> %ld", what, base->fds, c.fds);
		CHECK(c.threads == base->threads, "%s: threads %ld -> %ld", what, base->threads, c.threads);
		CHECK(c.anon_kb - base->anon_kb <= 1024, "%s: RssAnon %ld -> %ld KiB", what, base->anon_kb, c.anon_kb);
	}
}

/* kind 0 close, 1 release, 2 import: the helper stopped, the request times out, the helper is killed and reaped */
static void tmo_round(int kind, int round, int verbose)
{
	static const char *const nm[] = { "close", "release", "import" };
	int r0 = __atomic_load_n(&respawns, __ATOMIC_SEQ_CST);
	CHECK(open_slot(0) == 0, "open 0");
	CHECK(open_slot(1) == 0, "open 1");
	if (kind != 2)
		CHECK(import(0, 0x80000010u, 0) == 0, "import");
	pid_t p = helper_pid();
	CHECK(p > 0 && alive(p), "helper pid");
	stop_helper(p);
	uint64_t t0 = now_ms();
	int rc = kind == 0 ? close_slot(0) : kind == 1 ? ops->mem_release(octx, 0, 0x80000010u) : import(0, 0x80000011u, 1);
	uint64_t dt = now_ms() - t0;
	const int want = kind == 2 ? -DE_IO : 0;
	CHECK(rc == want, "%s: rc %d, expected %d", nm[kind], rc, want);
	CHECK(dt + 50 >= T && dt < T + RP + 2000, "%s: answered after %llu ms (timeout %llu)", nm[kind],
	      (unsigned long long)dt, (unsigned long long)T);
	CHECK(!alive(p) && maps_off(p, SLOT_BASE) == -1, "%s: the helper is reaped before the answer", nm[kind]);
	/* on_dead runs on the supervisor thread right after the reap that woke this answer: the other slot fails soon */
	for (int w = 0; w < 200 && slot_st(1)->error == 0; w++)
		usleep(10000);
	CHECK(slot_st(1)->error == -DE_IO, "%s: the other slot failed with EIO (%d)", nm[kind], slot_st(1)->error);
	t0 = now_ms();
	int rcs[2] = { kind == 0 ? 0 : close_slot(0), close_slot(1) };
	uint64_t dt2 = now_ms() - t0;
	CHECK(rcs[0] == 0 && rcs[1] == 0 && dt2 < 500, "%s: closes of the reaped generation: %d %d in %llu ms", nm[kind],
	      rcs[0], rcs[1], (unsigned long long)dt2);
	CHECK(wait_respawn(r0, 15000), "%s: respawned", nm[kind]);
	CHECK(open_slot(2) == 0 && close_slot(2) == 0, "%s: a slot on the new generation", nm[kind]);
	if (verbose)
		printf("%s timeout: answer %d after %llu ms, helper %d reaped, other slot EIO, reaped closes in %llu ms, "
		       "respawned\n", nm[kind], rc, (unsigned long long)dt, (int)p, (unsigned long long)dt2);
	ops->device_gone(octx);
	(void)round;
}

#if MTLD_TEST_HOOKS
/* the backstop: the kill happens, but on_exit_cb is withheld, as if the reap never came */
static void wedge_close(void)
{
	int r0 = __atomic_load_n(&respawns, __ATOMIC_SEQ_CST);
	CHECK(open_slot(0) == 0 && open_slot(1) == 0, "wedge: opens");
	CHECK(import(0, 0x80000020u, 0) == 0, "wedge: import");
	struct mtld_launcher *L = umtl_gpuhook_test_launcher();
	if (!L) {
		CHECK(0, "no launcher");
		return;
	}
	const uint32_t g0 = mtld_generation(L);
	mtld_test_withhold_exit(L, 1);
	pid_t p = helper_pid();
	stop_helper(p);
	uint64_t t0 = now_ms();
	int rc = close_slot(0);
	uint64_t dt = now_ms() - t0;
	CHECK(rc == -DE_IO, "wedge: close answered %d (want -EIO: the kernel keeps the pages)", rc);
	CHECK(dt + 50 >= T + RP && dt < T + RP + 2000, "wedge: close after %llu ms", (unsigned long long)dt);
	/* the watcher answers the held close, then runs on_dead (outside its lock): the other slot fails right after */
	for (int w = 0; w < 50 && slot_st(1)->error == 0; w++)
		usleep(10000);
	CHECK(slot_st(1)->error == -DE_IO, "wedge: the other slot failed at once (%d)", slot_st(1)->error);
	t0 = now_ms();
	int ro = open_slot(2), ri = import(1, 0x80000021u, 1), rr = ops->mem_release(octx, 0, 0x80000020u),
	    rc2 = close_slot(0), rc1 = close_slot(1);
	uint64_t dt2 = now_ms() - t0;
	CHECK(ro != 0, "wedge: a new slot open is refused (%d)", ro);
	CHECK(ri == -DE_IO, "wedge: an import is refused (%d)", ri);
	CHECK(rr == -DE_IO, "wedge: a release keeps the pages (%d)", rr);
	CHECK(rc2 == -DE_IO && rc1 == -DE_IO, "wedge: closes stay held (%d %d)", rc2, rc1);
	CHECK(dt2 < 500, "wedge: refusals take %llu ms (nothing sent)", (unsigned long long)dt2);
	sleep(3);
	CHECK(__atomic_load_n(&respawns, __ATOMIC_SEQ_CST) == r0 && mtld_generation(L) == g0,
	      "wedge: no respawn before the reap");
	printf("wedge: close -EIO after %llu ms; open %d, import %d, release %d, closes %d %d in %llu ms; no respawn in "
	       "3 s (generation %u)\n", (unsigned long long)dt, ro, ri, rr, rc2, rc1, (unsigned long long)dt2, g0);
	CHECK(mtld_test_deliver_exit(L) == 1, "wedge: the withheld exit");
	t0 = now_ms();
	rc2 = close_slot(0);
	rc1 = close_slot(1);
	CHECK(rc2 == 0 && rc1 == 0, "wedge: closes after the reap (%d %d)", rc2, rc1);
	CHECK(wait_respawn(r0, 15000), "wedge: respawned after the reap");
	CHECK(open_slot(2) == 0 && close_slot(2) == 0, "wedge: a slot on the new generation");
	printf("wedge: after the reap: closes 0 0 in %llu ms, respawned, new slot ok\n",
	       (unsigned long long)(now_ms() - t0));
	ops->device_gone(octx);
}

/* backstop for an import and a slot open that reached the helper: the kernel is told success, so it keeps them */
static void wedge_import_open(void)
{
	int r0 = __atomic_load_n(&respawns, __ATOMIC_SEQ_CST);
	CHECK(open_slot(0) == 0, "wedge2: open");
	struct mtld_launcher *L = umtl_gpuhook_test_launcher();
	if (!L) {
		CHECK(0, "no launcher");
		return;
	}
	mtld_test_withhold_exit(L, 1);
	pid_t p = helper_pid();
	stop_helper(p);
	int ri = import(0, 0x80000030u, 0);
	CHECK(ri == 0, "wedge2: an import that reached a wedged helper answers 0 (kept): %d", ri);
	/* on_dead runs on the watcher right after it answered the import (RQ_MAPPED): the slot fails soon after */
	for (int w = 0; w < 200 && slot_st(0)->error == 0; w++)
		usleep(10000);
	CHECK(slot_st(0)->error == -DE_IO, "wedge2: its slot failed (%d)", slot_st(0)->error);
	CHECK(mtld_test_deliver_exit(L) == 1, "wedge2: the withheld exit");
	CHECK(ops->mem_release(octx, 0, 0x80000030u) == 0 && close_slot(0) == 0, "wedge2: release and close after the reap");
	CHECK(wait_respawn(r0, 15000), "wedge2: respawned");
	/* the open */
	L = umtl_gpuhook_test_launcher();
	r0 = __atomic_load_n(&respawns, __ATOMIC_SEQ_CST);
	mtld_test_withhold_exit(L, 1);
	p = helper_pid();
	stop_helper(p);
	int ro = open_slot(3);
	CHECK(ro == 0 && slot_st(3)->error == -DE_IO, "wedge2: an open that reached a wedged helper is held open and failed "
	      "(%d, error %d)", ro, slot_st(3)->error);
	CHECK(close_slot(3) == -DE_IO, "wedge2: its close is held");
	CHECK(mtld_test_deliver_exit(L) == 1 && close_slot(3) == 0, "wedge2: its close after the reap");
	CHECK(wait_respawn(r0, 15000), "wedge2: respawned again");
	printf("wedge2: import 0 (kept) and open held+failed while wedged; both released after the reap\n");
	ops->device_gone(octx);
}

/* stats: no kill, an error, counted; the late ACK is ignored */
static void stats_case(void)
{
	CHECK(open_slot(0) == 0, "stats: open");
	struct mtld_launcher *L = umtl_gpuhook_test_launcher();
	if (!L) {
		CHECK(0, "no launcher");
		return;
	}
	pid_t p = helper_pid();
	stop_helper(p);
	struct mtld_stats_reply r;
	uint64_t t0 = now_ms();
	int rc = mtld_stats(L, &r);
	uint64_t dt = now_ms() - t0;
	CHECK(rc == -ETIMEDOUT && dt + 50 >= T, "stats: %d after %llu ms", rc, (unsigned long long)dt);
	CHECK(alive(p), "stats: the helper is not killed");
	kill(p, SIGCONT);
	CHECK(mtld_stats(L, &r) == 0, "stats: the next one is answered");
	CHECK(close_slot(0) == 0, "stats: close");
	printf("stats: -ETIMEDOUT after %llu ms, helper alive, next stats ok\n", (unsigned long long)dt);
	ops->device_gone(octx);
}
#endif /* MTLD_TEST_HOOKS */
#endif

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	gfd = memfd_create("xnu-um-gpu", MFD_CLOEXEC);
	if (gfd < 0 || ftruncate(gfd, (off_t)RAM_SIZE))
		return 2;
	gwin = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, gfd, 0);
	if (gwin == MAP_FAILED)
		return 2;
	env.ram_fd = -1;   /* the hooks only copy it; the helper gets the GPU window memfd (um_gpu_window) */
	ops = umtl_gpu_hooks(&octx);
	printf("test_ctmo: ACK timeout %llu ms, reap bound %llu ms%s\n", (unsigned long long)T, (unsigned long long)RP,
#ifdef CTMO_OLD
	       " (live code)"
#else
	       ""
#endif
	);
#ifdef CTMO_OLD
	/* one kind per process: the live hooks never start a second helper after a device_gone (dead stays set) */
	old_case(argc > 1 ? atoi(argv[1]) % 3 : 0);
#else
	int rounds = argc > 1 ? atoi(argv[1]) : 1;
	const char *only = argc > 2 ? argv[2] : "all";
	static const char *const nm[] = { "close", "release", "import" };
	for (int k = 0; k < 3; k++) {
		if (strcmp(only, "all") && strcmp(only, nm[k]))
			continue;
		struct pc base;
		for (int i = 1; i <= rounds; i++) {
			tmo_round(k, i, i == 1);
			if (i == 1 || i == rounds)
				growth(nm[k], i, &base);
		}
	}
#if MTLD_TEST_HOOKS
	if (!strcmp(only, "all") || !strcmp(only, "wedge")) {
		wedge_close();
		wedge_import_open();
	}
	if (!strcmp(only, "all") || !strcmp(only, "stats"))
		stats_case();
#endif
#endif
	CHECK(__atomic_load_n(&kreq_dones, __ATOMIC_SEQ_CST) == 0, "umgpu_kreq_done ran %d times for synchronous hooks",
	      kreq_dones);
	printf("test_ctmo: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
