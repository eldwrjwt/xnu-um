/*
 * xnu-um host, arm64: unit test of the in-process user runs (user/skas/arm64/a64inproc.c, a64entry.S), linked with the
 * real arch.c for the signal frame parts and stubs for the rest. A few instructions run as user code at 8 GiB:
 *   - svc arrives as an event with every register as the user code left it, also for x0 = -4 and every x0 whose low
 *     half is -511..-517 (Linux takes -512..-516 for a request to restart the call and changes x0 and pc), with upper
 *     halves as in addresses and 32-bit values; one whose upper half is neither ends the process; the next run goes on
 *     after the svc;
 *   - system calls of the host on the same thread still work once the filter is on;
 *   - read, write and execute faults, brk and an undefined instruction arrive with address, access and number;
 *   - a kick or a pending line ends a run, before it starts and while user code spins; other signals do not end it, and
 *     their handler sees the host's thread-local data;
 *   - the host's thread pointer and fpcr come back;
 *   - two address spaces with different pages at the same addresses, first in turn on one thread, then from two threads
 *     at once: each sees its own data; changes to the one that is not mapped are there when it runs next.
 *   - pages of the file window: read-only mappings show the file, executable ones the changed copy if there is one,
 *     also after a change of rights and in the address space that is not mapped; a copy with any other change is
 *     refused; write is refused.
 * Needs a kernel with seccomp: qemu-aarch64 user mode has none, so there the svc parts are skipped with a message.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include "a64text.h"
#include "inproc.h"
#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- stubs for what the engine and arch.c need from the rest of the runtime ---- */
#define PG 0x10000ul            /* a multiple of every Linux page size */
#define PHYS 0x80000000ull
#define NPG 6
static int g_fd = -1;
static uint8_t *g_ram;
static struct um_cpu_shared g_cpu;
int um_physmem_fd(void) { return g_fd; }
void *um_physmem_map(void) { return g_ram; }
uint64_t um_physmem_base(void) { return PHYS; }
uint64_t um_physmem_size(void) { return NPG * PG; }
struct um_cpu_shared *um_cpu_shared(uint32_t cpu) { (void)cpu; return &g_cpu; }
uint32_t um_cpu_self(void) { return 0; }
int um_sig_irq(void) { return SIGRTMIN + 2; }
void um_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); printf("\n"); }
void um_host_abort(const char *msg) { printf("FAIL um_host_abort: %s\n", msg); fflush(stdout); _exit(1); }

/* file window: one extent, a memfd */
#define DPA 0x4000000000ull
#define DP 16384ul
#define NDP 8
static int g_dfd = -1, g_dlive = 1;
void (*um_dax_gone)(uint64_t pa, uint64_t size);
int um_dax_window(uint64_t *pa, uint64_t *size) { *pa = DPA; *size = 1ull << 30; return 1; }
int um_dax_lookup_range(uint64_t pa, uint64_t len, struct um_dax_ref *r, uint32_t max)
{
	(void)max;
	if (!g_dlive || pa < DPA || pa - DPA >= NDP * DP || len > NDP * DP - (pa - DPA))
		return -1;
	*r = (struct um_dax_ref){ .id = 1, .foff = pa - DPA, .len = len, .fd = g_dfd };
	return 1;
}
int um_dax_lookup(uint64_t pa, uint64_t len, struct um_dax_ref *r)
{
	return um_dax_lookup_range(pa, len, r, 1) == 1 ? 0 : -1;
}

/* slide window: NSL pages of the memory file behind RAM (the real one, with discard, is tested by upt slide) */
#define SPA 0x5000000000ull
#define NSL 4
int um_slide_window(uint64_t *pa, uint64_t *size, uint64_t *off)
{
	*pa = SPA; *size = NSL * DP; *off = NPG * PG; return 1;
}
int um_slide_pa_in_window(uint64_t pa, uint64_t len)
{
	return len && pa >= SPA && len <= NSL * DP && pa - SPA <= NSL * DP - len;
}

int um_safe_write(uint64_t addr, const void *src, size_t len) { (void)addr; (void)src; (void)len; return 0; }
int um_addr_in_image_text(uint64_t pc) { (void)pc; return 0; }
int um_sig_iret(void) { return SIGRTMIN + 4; }
void um_irq_tramp(void) { abort(); }
void um_kfault_tramp(void) { abort(); }
void um_ktrap_tramp(void) { abort(); }
const char um_kfault_ret[4], um_ktrap_ret[4];        /* no kernel fault returns here */
extern const struct um_module __start_um_modules[], __stop_um_modules[];        /* the engine is the only one */

/* ---- user code ---- */
#define UCODE 0x200000000ull                    /* 8 GiB: r-x */
#define UDATA (UCODE + PG)                      /* rw- */
#define UNONE (UCODE + 2 * PG)                  /* not mapped */
enum { I_SVC = 0, I_SPIN = 16, I_LDR = 32, I_STR = 48, I_BRK = 64, I_UND = 80, I_BR = 96 };
static void put(unsigned off, uint32_t a, uint32_t b)
{
	const uint32_t w[2] = { a, b };
	memcpy(g_ram + off, w, sizeof(w));
}

int um_ip_on;
void um_ip_kpages(uint64_t va, uint64_t size) { (void)va; (void)size; }
static struct um_hostops O;
static um_as_t g_as;
static um_uthread_t g_u;
static __thread uint64_t t_mark = 0x1122334455667788ull;
static _Atomic int g_kicks, g_other, g_badtls;
static void on_kick(int s)
{
	(void)s; atomic_fetch_add(&g_kicks, 1); if (t_mark != 0x1122334455667788ull) atomic_store(&g_badtls, 1);
}
static void on_other(int s)
{
	(void)s; atomic_fetch_add(&g_other, 1); if (t_mark != 0x1122334455667788ull) atomic_store(&g_badtls, 1);
}

static void regs_fill(struct um_uregs *r, uint64_t pc)
{
	memset(r, 0, sizeof(*r));
	for (int i = 0; i < 29; i++)
		r->x[i] = 0xa5a5000000000000ull + (uint64_t)i * 0x10001;
	r->fp = 0xf00f; r->lr = 0x10e10e; r->sp = UDATA + PG - 32; r->pc = pc;
	r->cpsr = 0xa0000000u;          /* N and C */
	r->tpidrro_el0 = 0x5151515151515150ull;
	for (int i = 0; i < 32; i++)
		r->v[i] = ((__uint128_t)(0xbb00u + (unsigned)i) << 64) | (0xcc00u + (unsigned)i);
	r->fpcr = 1u << 22;             /* round up: must not stay in the host */
}

static uint64_t fpcr_now(void) { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
static int64_t run(struct um_uregs *r, struct um_uevent *e)
{
	const void *tp = __builtin_thread_pointer();
	const uint64_t fpcr = fpcr_now();
	memset(e, 0, sizeof(*e));
	const int64_t rc = O.uthread_run(g_u, r, e);
	CHECK(rc == 0, "%lld", (long long)rc);
	CHECK(__builtin_thread_pointer() == tp && t_mark == 0x1122334455667788ull, "host thread pointer");
	CHECK(fpcr_now() == fpcr, "fpcr %llx", (unsigned long long)fpcr_now());
	return rc;
}

/* everything but pc is as in w */
static void same(const struct um_uregs *r, const struct um_uregs *w, const char *what)
{
	for (int i = 0; i < 29; i++)
		CHECK(r->x[i] == w->x[i], "%s: x%d %llx, wanted %llx", what, i, (unsigned long long)r->x[i],
		    (unsigned long long)w->x[i]);
	CHECK(r->fp == w->fp && r->lr == w->lr && r->sp == w->sp, "%s: fp lr sp", what);
	CHECK((r->cpsr >> 28) == (w->cpsr >> 28), "%s: flags %x", what, r->cpsr);
	CHECK(r->tpidrro_el0 == w->tpidrro_el0, "%s: user thread pointer %llx", what, (unsigned long long)r->tpidrro_el0);
	CHECK(memcmp(r->v, w->v, sizeof(r->v)) == 0 && r->fpcr == w->fpcr, "%s: vector registers or fpcr", what);
}

static void test_svc(void)
{
	static const int64_t x0[] = { 0, 1, -1, -4, -511, -512, -513, -514, -515, -516, -517, 0xfdfe, INT64_MIN };
	static const uint64_t up[] = { 0, 1, 0xff, 0x7ffd, 0x7ffe, 0x7fff, 0x8000, 0x7fffffff, 0x80000000, 0xfffffffe,
	    0xffffffff };
	struct um_uregs r, w;
	struct um_uevent e;
	for (unsigned u = 0; u < sizeof(up) / sizeof(up[0]); u++)
		for (int64_t lo = -518; lo <= -510; lo++) {
			const int lost = (lo == -514 || lo == -516) && up[u] >= 0x7ffe && up[u] != 0xffffffff;
			regs_fill(&r, UCODE + I_SVC);
			r.x[0] = up[u] << 32 | (uint32_t)lo;
			r.x[8] = r.x[16] = SYS_exit_group;
			w = r;
			run(&r, &e);
			CHECK(e.kind == (lost ? UM_UEV_DEAD : UM_UEV_SYSCALL), "x0 %llx: kind %u", (unsigned long long)w.x[0], e.kind);
			CHECK(r.pc == UCODE + I_SVC + 4, "x0 %llx: pc %llx", (unsigned long long)w.x[0], (unsigned long long)r.pc);
			if (!lost)
				same(&r, &w, "svc, x0 like a restart code");
		}
	for (unsigned i = 0; i < sizeof(x0) / sizeof(x0[0]); i++) {
		regs_fill(&r, UCODE + I_SVC);
		r.x[0] = (uint64_t)x0[i];
		r.x[8] = SYS_exit_group;        /* a call that got through would end the test at once */
		r.x[16] = SYS_exit_group;
		w = r;
		run(&r, &e);
		CHECK(e.kind == UM_UEV_SYSCALL && e.imm16 == 0x80, "x0 %lld: kind %u imm %x", (long long)x0[i], e.kind, e.imm16);
		CHECK(r.pc == UCODE + I_SVC + 4, "x0 %lld: pc %llx", (long long)x0[i], (unsigned long long)r.pc);
		same(&r, &w, "svc");
		w = r;
		run(&r, &e);                    /* goes on: the brk after the svc */
		CHECK(e.kind == UM_UEV_EXCEPTION && e.host_signo == SIGTRAP && r.pc == UCODE + I_SVC + 4, "after svc: kind %u",
		    e.kind);
		same(&r, &w, "after svc");
	}
	CHECK(getppid() > 0 && syscall(SYS_gettid) == gettid(), "host system calls with the filter on");
	const int n = 20000;
	struct timespec a, b;
	regs_fill(&r, UCODE + I_SVC);
	clock_gettime(CLOCK_MONOTONIC, &a);
	for (int i = 0; i < n; i++) {
		r.pc = UCODE + I_SVC;
		O.uthread_run(g_u, &r, &e);
	}
	clock_gettime(CLOCK_MONOTONIC, &b);
	CHECK(e.kind == UM_UEV_SYSCALL, "kind %u", e.kind);
	printf("svc round trip: %lld ns (only means something on real hardware)\n",
	       (long long)(((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec)) / n));
}

static void test_faults(void)
{
	static const struct { unsigned off; uint64_t va; uint32_t kind, access; int sig; const char *what; } t[] = {
		{ I_LDR, UNONE + 24, UM_UEV_FAULT, UM_PROT_READ, SIGSEGV, "read" },
		{ I_STR, UNONE + 40, UM_UEV_FAULT, UM_PROT_WRITE, SIGSEGV, "write" },
		{ I_STR, UCODE + 0x800, UM_UEV_FAULT, UM_PROT_WRITE, SIGSEGV, "write to code" },
		{ I_BR, UDATA, UM_UEV_FAULT, UM_PROT_EXEC, SIGSEGV, "execute data" },
		{ I_BRK, 0, UM_UEV_EXCEPTION, 0, SIGTRAP, "brk" },
		{ I_UND, 0, UM_UEV_EXCEPTION, 0, SIGILL, "undefined" },
	};
	struct um_uregs r, w;
	struct um_uevent e;
	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		regs_fill(&r, UCODE + t[i].off);
		r.x[1] = t[i].va;
		w = r;
		run(&r, &e);
		CHECK(e.kind == t[i].kind && e.host_signo == t[i].sig, "%s: kind %u signal %d", t[i].what, e.kind, e.host_signo);
		CHECK(e.access == t[i].access, "%s: access %u", t[i].what, e.access);
		if (t[i].kind == UM_UEV_FAULT)
			CHECK(e.addr == t[i].va, "%s: address %llx", t[i].what, (unsigned long long)e.addr);
		CHECK(r.pc == (t[i].off == I_BR ? UDATA : UCODE + t[i].off), "%s: pc %llx", t[i].what, (unsigned long long)r.pc);
		if (t[i].off == I_BRK)
			CHECK(e.imm16 == 0x77, "brk number %x", e.imm16);
		same(&r, &w, t[i].what);
	}
	regs_fill(&r, UCODE + I_STR);           /* a store that works, then the brk after it */
	r.x[1] = UDATA + 64;
	run(&r, &e);
	CHECK(e.kind == UM_UEV_EXCEPTION && *(uint64_t *)(void *)(g_ram + PG + 64) == r.x[2], "store seen through guest RAM");
}

struct poke { pthread_t self; int tid; };
static void *poker(void *a)
{
	const struct poke *p = a;
	usleep(50000);
	for (int i = 0; i < 20; i++) {
		syscall(SYS_tgkill, getpid(), p->tid, SIGUSR1);
		usleep(2000);
	}
	O.uthread_kick(g_u);
	return NULL;
}

static void test_kicks(void)
{
	struct um_uregs r, w;
	struct um_uevent e;
	regs_fill(&r, UCODE + I_SPIN);
	w = r;
	O.uthread_kick(g_u);
	run(&r, &e);
	CHECK(e.kind == UM_UEV_INTERRUPT && r.pc == UCODE + I_SPIN, "kick before the run: kind %u", e.kind);
	atomic_store((_Atomic uint64_t *)(void *)&g_cpu.pending, 1);
	run(&r, &e);
	CHECK(e.kind == UM_UEV_INTERRUPT, "line pending before the run: kind %u", e.kind);
	atomic_store((_Atomic uint64_t *)(void *)&g_cpu.pending, 0);
	const int k0 = atomic_load(&g_kicks);
	struct poke p = { pthread_self(), gettid() };
	pthread_t th;
	if (pthread_create(&th, NULL, poker, &p)) {
		CHECK(0, "pthread_create");
		return;
	}
	run(&r, &e);
	pthread_join(th, NULL);
	CHECK(e.kind == UM_UEV_INTERRUPT && r.pc == UCODE + I_SPIN, "kick while spinning: kind %u pc %llx", e.kind,
	    (unsigned long long)r.pc);
	CHECK(atomic_load(&g_kicks) == k0 + 1, "kick handler ran %d times", atomic_load(&g_kicks) - k0);
	CHECK(atomic_load(&g_other) > 0, "no other signal arrived");
	CHECK(!atomic_load(&g_badtls), "a handler saw the user's thread pointer");
	same(&r, &w, "kick");
	regs_fill(&r, UCODE + I_BRK);
	run(&r, &e);
	CHECK(e.kind == UM_UEV_EXCEPTION, "the run after a kick: kind %u", e.kind);
	printf("other signals taken inside one run: %d\n", atomic_load(&g_other));
}

/* one instruction of user code in address space "u": the event, and x3 */
static struct um_uevent one(um_uthread_t u, unsigned off, uint64_t x1, uint64_t x2, uint64_t *x3)
{
	struct um_uregs r;
	struct um_uevent e = { 0 };
	regs_fill(&r, UCODE + off);
	r.x[1] = x1;
	r.x[2] = x2;
	int64_t rc;
	do
		rc = O.uthread_run(u, &r, &e);
	while (rc == 0 && e.kind == UM_UEV_INTERRUPT);  /* the other address space's turn */
	CHECK(rc == 0, "%lld", (long long)rc);
	*x3 = r.x[3];
	return e;
}

struct side { um_uthread_t u; uint64_t v; int bad; };
static void *side_main(void *a)
{
	struct side *s = a;
	uint64_t x;
	for (uint64_t i = 1; i <= 400; i++) {
		if (one(s->u, I_STR, UDATA + 128, s->v + i, &x).kind != UM_UEV_EXCEPTION ||
		    one(s->u, I_LDR, UDATA + 128, 0, &x).kind != UM_UEV_EXCEPTION || x != s->v + i)
			s->bad++;
	}
	return NULL;
}

/* user code that never stops must not keep another address space waiting: nobody but the engine ends its runs here */
struct spin { um_uthread_t u; _Atomic int stop, runs, bad, both; };
static void *spin_main(void *a)
{
	struct spin *s = a;
	struct um_uregs r, w;
	struct um_uevent e;
	regs_fill(&r, UCODE + I_SPIN);
	w = r;
	while (!atomic_load(&s->stop)) {
		const int64_t rc = O.uthread_run(s->u, &r, &e);
		/* after a switch both threads miss the code page; the second one finds it mapped, and XNU has nothing to do */
		const int both = e.kind == UM_UEV_FAULT && !e.not_present && e.addr == UCODE + I_SPIN;
		atomic_fetch_add(&s->both, both);
		if (rc || (e.kind != UM_UEV_INTERRUPT && !both) || memcmp(&r.x, &w.x, sizeof(r.x)) || r.pc != w.pc || r.sp != w.sp)
			atomic_fetch_add(&s->bad, 1);
		atomic_fetch_add(&s->runs, 1);
	}
	return NULL;
}

static void test_turns(um_uthread_t other)
{
	struct spin s[2] = { { .u = g_u }, { 0 } };
	pthread_t t[2];
	struct timespec a, b;
	uint64_t x;
	CHECK(O.uthread_create(g_as, &s[1].u) == 0, "uthread_create");
	for (int i = 0; i < 2; i++)
		CHECK(pthread_create(&t[i], NULL, spin_main, &s[i]) == 0, "pthread_create");
	usleep(20000);
	clock_gettime(CLOCK_MONOTONIC, &a);
	int bad = 0;
	for (int i = 0; i < 200; i++)
		bad += one(other, I_LDR, UDATA + 128, 0, &x).kind != UM_UEV_EXCEPTION;
	clock_gettime(CLOCK_MONOTONIC, &b);
	for (int i = 0; i < 2; i++) {
		atomic_store(&s[i].stop, 1);
		O.uthread_kick(s[i].u);
	}
	for (int i = 0; i < 2; i++)
		pthread_join(t[i], NULL);
	const double ms = (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6;
	CHECK(bad == 0 && atomic_load(&s[0].bad) == 0 && atomic_load(&s[1].bad) == 0, "%d %d %d wrong", bad,
	    atomic_load(&s[0].bad), atomic_load(&s[1].bad));
	CHECK(ms < 2000, "200 runs beside two spinning threads took %.0f ms", ms);
	printf("200 runs beside two threads that never stop: %.1f ms, these ran %d and %d times, %d of them "
	       "ended by a page the other one had just mapped\n", ms, atomic_load(&s[0].runs), atomic_load(&s[1].runs),
	       atomic_load(&s[0].both) + atomic_load(&s[1].both));
	CHECK(O.uthread_destroy(s[1].u) == 0, "destroy");
}

static void test_two(void)
{
	const uint32_t rw = UM_PROT_READ | UM_PROT_WRITE;
	um_as_t b = 0;
	um_uthread_t ub = 0;
	uint64_t x;
	struct um_uevent e;
	CHECK(O.as_create(&b) == 0 && b != g_as, "second address space");
	CHECK(O.as_map(b, UCODE, PHYS, PG, UM_PROT_READ | UM_PROT_EXEC) == 0 && O.as_map(b, UDATA, PHYS + 4 * PG, PG, rw) == 0,
	    "map");
	CHECK(O.uthread_create(b, &ub) == 0, "uthread_create");
	for (int i = 0; i < 3; i++) {
		e = one(g_u, I_STR, UDATA + 8, 100 + (uint64_t)i, &x);
		CHECK(e.kind == UM_UEV_EXCEPTION, "kind %u", e.kind);
		e = one(ub, I_STR, UDATA + 8, 200 + (uint64_t)i, &x);
		CHECK(e.kind == UM_UEV_EXCEPTION, "kind %u", e.kind);
		e = one(g_u, I_LDR, UDATA + 8, 0, &x);
		CHECK(e.kind == UM_UEV_EXCEPTION && x == 100 + (uint64_t)i, "first: kind %u, %llu", e.kind, (unsigned long long)x);
		e = one(ub, I_LDR, UDATA + 8, 0, &x);
		CHECK(e.kind == UM_UEV_EXCEPTION && x == 200 + (uint64_t)i, "second: kind %u, %llu", e.kind, (unsigned long long)x);
	}
	CHECK(*(uint64_t *)(void *)(g_ram + PG + 8) == 102 && *(uint64_t *)(void *)(g_ram + 4 * PG + 8) == 202, "guest RAM");
	/* b is mapped now; change g_as, which is not */
	CHECK(O.as_protect(g_as, UDATA, PG, UM_PROT_READ) == 0, "protect");
	CHECK(O.as_map(g_as, UNONE, PHYS + 5 * PG, PG, rw) == 0, "map");
	e = one(ub, I_STR, UDATA + 8, 1, &x);
	CHECK(e.kind == UM_UEV_EXCEPTION, "the other one's protection reached this one: kind %u", e.kind);
	e = one(ub, I_LDR, UNONE, 0, &x);
	CHECK(e.kind == UM_UEV_FAULT && e.not_present, "the other one's page reached this one: kind %u", e.kind);
	e = one(g_u, I_STR, UDATA + 8, 1, &x);
	CHECK(e.kind == UM_UEV_FAULT && e.access == UM_PROT_WRITE && !e.not_present, "read-only: kind %u", e.kind);
	e = one(g_u, I_STR, UNONE, 7, &x);
	CHECK(e.kind == UM_UEV_EXCEPTION, "new page: kind %u", e.kind);
	/* g_as is mapped now */
	CHECK(O.as_protect(g_as, UDATA, PG, rw) == 0 && O.as_unmap(g_as, UNONE, PG) == 0 && O.as_unmap(b, UDATA, PG) == 0,
	    "change");
	e = one(g_u, I_STR, UDATA + 8, 1, &x);
	CHECK(e.kind == UM_UEV_EXCEPTION, "writable again: kind %u", e.kind);
	e = one(g_u, I_LDR, UNONE, 0, &x);
	CHECK(e.kind == UM_UEV_FAULT && e.not_present, "gone: kind %u", e.kind);
	e = one(ub, I_LDR, UDATA, 0, &x);
	CHECK(e.kind == UM_UEV_FAULT && e.not_present, "gone while not mapped: kind %u", e.kind);
	CHECK(O.as_map(b, UDATA, PHYS + 4 * PG, PG, rw) == 0, "map again");
	/* both at once */
	struct side s[2] = { { g_u, 1000000, 0 }, { ub, 2000000, 0 } };
	pthread_t t[2];
	for (int i = 0; i < 2; i++)
		CHECK(pthread_create(&t[i], NULL, side_main, &s[i]) == 0, "pthread_create");
	for (int i = 0; i < 2; i++)
		pthread_join(t[i], NULL);
	CHECK(s[0].bad == 0 && s[1].bad == 0, "%d %d wrong", s[0].bad, s[1].bad);
	test_turns(ub);
	CHECK(O.uthread_destroy(ub) == 0 && O.as_destroy(b) == 0, "destroy");
	CHECK(O.as_destroy(b) < 0 && O.as_map(b, UDATA, PHYS, PG, rw) < 0, "a handle that is gone");
}

/* what a program sees at va: ldr x3, [x1] */
static uint64_t peek(uint64_t va)
{
	struct um_uregs r;
	struct um_uevent e;
	regs_fill(&r, UCODE + I_LDR);
	r.x[1] = va;
	run(&r, &e);
	return e.kind == UM_UEV_EXCEPTION ? r.x[3] : ~0ull;
}

static void test_text(void)
{
	enum { RRO = 0xd53bd060u, RW = 0xd53bd040u, RET = 0xd65f03c0u };
	const uint64_t U = UCODE + 0x1000000, o = RRO | (uint64_t)RET << 32, c = RW | (uint64_t)RET << 32;
	static uint32_t pg[DP / 4];
	int64_t e;

	g_dfd = memfd_create("a64file", 0);
	CHECK(g_dfd >= 0 && ftruncate(g_dfd, NDP * DP) == 0, "file");
	for (unsigned i = 0; i < NDP; i++)
		CHECK(pwrite(g_dfd, &o, 8, (off_t)(i * DP + 64)) == 8, "file page");
	memset(pg, 0, sizeof(pg));
	memcpy((uint8_t *)pg + 64, &c, 8);
	CHECK(O.text_copy(DPA + 2 * DP, pg) == 0 && O.text_copy(DPA + 5 * DP, pg) == 0 && um_a64_text_count() == 2,
	    "two copies");
	CHECK(O.text_copy(DPA + 2 * DP, pg) == 0 && um_a64_text_count() == 2, "the same again");
	pg[100] = 0xd503201fu;                  /* a change the table does not make */
	e = O.text_copy(DPA + 3 * DP, pg);
	CHECK(e == -1 /* EPERM */ && um_a64_text_count() == 2, "any other change is refused: %lld", (long long)e);
	pg[100] = 0;
	CHECK(O.text_copy(DPA + 1, pg) < 0 && O.text_copy(DPA + NDP * DP, pg) < 0 && um_a64_text_count() == 2,
	    "not a page of a file");

	CHECK(O.as_map(g_as, U, DPA, NDP * DP, UM_PROT_READ) == 0, "map r");
	for (unsigned i = 0; i < NDP; i++)
		CHECK(peek(U + i * DP + 64) == o, "r: page %u", i);
	CHECK(O.as_protect(g_as, U, NDP * DP, UM_PROT_READ | UM_PROT_EXEC) == 0, "to rx");
	for (unsigned i = 0; i < NDP; i++)
		CHECK(peek(U + i * DP + 64) == (i == 2 || i == 5 ? c : o), "rx: page %u", i);
	CHECK(O.as_protect(g_as, U, NDP * DP, UM_PROT_READ) == 0 && peek(U + 2 * DP + 64) == o, "back to r");
	CHECK(O.as_protect(g_as, U, NDP * DP, UM_PROT_READ | UM_PROT_WRITE) < 0, "no write");
	CHECK(O.as_unmap(g_as, U, NDP * DP) == 0 && O.as_map(g_as, U, DPA, NDP * DP, UM_PROT_READ | UM_PROT_EXEC) == 0,
	    "map rx");
	for (unsigned i = 0; i < NDP; i++)
		CHECK(peek(U + i * DP + 64) == (i == 2 || i == 5 ? c : o), "map rx: page %u", i);
	CHECK(O.as_map(g_as, U + NDP * DP, DPA, DP, UM_PROT_READ | UM_PROT_WRITE | UM_PROT_EXEC) < 0, "map with write");

	um_as_t a2;                             /* mapped while another one is current, seen at its first touch */
	um_uthread_t u2, u1 = g_u;
	CHECK(O.as_create(&a2) == 0 && O.as_map(a2, UCODE, PHYS, PG, UM_PROT_READ | UM_PROT_EXEC) == 0 &&
	      O.as_map(a2, U, DPA, NDP * DP, UM_PROT_READ) == 0 && O.as_protect(a2, U + 2 * DP, DP,
	      UM_PROT_READ | UM_PROT_EXEC) == 0 &&
	      O.uthread_create(a2, &u2) == 0, "second address space");
	g_u = u2;
	CHECK(peek(U + 2 * DP + 64) == c && peek(U + 5 * DP + 64) == o && peek(U + 64) == o,
	    "second address space: r and rx pages");
	g_u = u1;
	CHECK(O.uthread_destroy(u2) == 0 && O.as_destroy(a2) == 0, "destroy second");

	/* the program runs the changed word: x0 = its thread pointer */
	struct um_uregs r;
	struct um_uevent ev;
	const uint32_t brk = 0xd4200ee0u;
	CHECK(pwrite(g_dfd, &brk, 4, (off_t)(6 * DP + 68)) == 4, "file page");
	pg[17] = brk;
	CHECK(O.text_copy(DPA + 6 * DP, pg) == 0 && O.as_map(g_as, U + 6 * DP, DPA + 6 * DP, DP,
	    UM_PROT_READ | UM_PROT_EXEC) == 0, "third copy");
	regs_fill(&r, U + 6 * DP + 64);
	r.tpidrro_el0 = 0x7654321000ull;
	run(&r, &ev);
	CHECK(ev.kind == UM_UEV_EXCEPTION && r.x[0] == 0x7654321000ull && r.pc == U + 6 * DP + 68, "runs: x0 %llx",
	    (unsigned long long)r.x[0]);

	/* a second reader of the page that XNU did not accept: the copy still fits the file and stays */
	CHECK(O.text_copy(0, NULL) == 3 && O.text_copy(DPA + 5 * DP, NULL) == 0 && O.text_copy(DPA + 1 * DP, NULL) == 0 &&
	      O.as_map(g_as, U + 5 * DP, DPA + 5 * DP, DP, UM_PROT_READ | UM_PROT_EXEC) == 0 && peek(U + 5 * DP + 64) == c,
	      "kept");
	/* the file changes in place: the old copy is not used for new mappings; a page without a change has none */
	const uint64_t z = 0x1111111122222222ull;
	CHECK(pwrite(g_dfd, &z, 8, (off_t)(5 * DP + 64)) == 8 && O.text_copy(DPA + 5 * DP, NULL) == 0, "drop");
	CHECK(O.as_map(g_as, U + 5 * DP, DPA + 5 * DP, DP, UM_PROT_READ | UM_PROT_EXEC) == 0 && peek(U + 5 * DP + 64) == z,
	    "the file again");
	CHECK(O.as_unmap(g_as, U, NDP * DP) == 0, "unmap");
	um_dax_gone(DPA + NDP * DP, DP);
	CHECK(um_a64_text_count() == 3, "another extent: %u", um_a64_text_count());
	um_dax_gone(DPA, NDP * DP);
	CHECK(um_a64_text_count() == 0, "extent gone: %u", um_a64_text_count());
	pg[17] = RET;
	for (unsigned i = 0; i < 1000; i++) {   /* slots are used again: no growth, right content */
		if (O.text_copy(DPA + (i % 5) * DP, pg)) {
			CHECK(0, "round %u", i);
			break;
		}
		if (i % 5 == 4)
			um_dax_gone(DPA, NDP * DP);
	}
	CHECK(um_a64_text_count() == 0 && O.text_copy(DPA, pg) == 0 &&
	    O.as_map(g_as, U, DPA, DP, UM_PROT_READ | UM_PROT_EXEC) == 0 &&
	      peek(U + 64) == c && O.as_unmap(g_as, U, DP) == 0, "after 1,000 rounds");
	um_dax_gone(DPA, NDP * DP);
	g_dlive = 0;
	CHECK(O.text_copy(DPA, pg) < 0 && O.as_map(g_as, U, DPA, DP, UM_PROT_READ) < 0, "no extent");
	g_dlive = 1;
}

static void test_slide(void)
{
	const uint64_t U = UCODE + 0x2000000;
	uint64_t v;
	int64_t e;
	for (uint64_t i = 0; i < NSL; i++) {
		v = 0x51de0000 + i;
		CHECK(pwrite(g_fd, &v, 8, (off_t)(NPG * PG + i * DP)) == 8, "slide page");
	}
	e = O.as_map(g_as, U, SPA, NSL * DP, UM_PROT_READ);
	CHECK(e == 0, "map slide pages: %lld", (long long)e);
	if (e)
		return;
	CHECK(O.as_map(g_as, U + NSL * DP, PHYS + 5 * PG, DP, UM_PROT_READ) == 0 &&
	    O.as_map(g_as, U + (NSL + 1) * DP, DPA + 7 * DP, DP, UM_PROT_READ) == 0, "RAM and file page beside them");
	*(uint64_t *)(void *)(g_ram + 5 * PG) = 0x4a4a;
	v = 0xf11e;
	CHECK(pwrite(g_dfd, &v, 8, (off_t)(7 * DP)) == 8, "file page");
	um_as_t a2;
	um_uthread_t u2, u1 = g_u;
	CHECK(O.as_create(&a2) == 0 && O.as_map(a2, UCODE, PHYS, PG, UM_PROT_READ | UM_PROT_EXEC) == 0 &&
	    O.as_map(a2, U, SPA + DP, DP, UM_PROT_READ) == 0 &&
	      O.uthread_create(a2, &u2) == 0, "second address space");
	for (int k = 0; k < 3; k++) {           /* each turn maps everything again */
		g_u = u1;
		for (uint64_t i = 0; i < NSL; i++)
			CHECK(peek(U + i * DP) == 0x51de0000 + i, "turn %d, slide page %llu", k, (unsigned long long)i);
		CHECK(peek(U + NSL * DP) == 0x4a4a && peek(U + (NSL + 1) * DP) == 0xf11e, "RAM and file page");
		g_u = u2;
		CHECK(peek(U) == 0x51de0001, "second address space");
		CHECK(O.as_protect(g_as, U, NSL * DP, UM_PROT_READ | (k & 1 ? 0 : UM_PROT_EXEC)) == 0, "execute on and off");
	}
	g_u = u1;
	const int64_t w = O.as_map(g_as, U + 8 * DP, SPA, DP, UM_PROT_READ | UM_PROT_WRITE),
	    p = O.as_protect(g_as, U, DP, UM_PROT_READ | UM_PROT_WRITE),
		x = O.as_map(g_as, U + 8 * DP, SPA + (NSL - 1) * DP, 2 * DP, UM_PROT_READ),
		    y = O.as_map(g_as, U + 8 * DP, SPA - DP, 2 * DP, UM_PROT_READ);
	CHECK(w == -13 && p == -13 && x == -22 && y == -22, "refused: %lld %lld %lld %lld", (long long)w, (long long)p,
	    (long long)x, (long long)y);
	CHECK(peek(U + 8 * DP) == ~0ull && peek(U) == 0x51de0000, "nothing changed");
	CHECK(O.uthread_destroy(u2) == 0 && O.as_destroy(a2) == 0 && O.as_unmap(g_as, U, 9 * DP) == 0 && peek(U) == ~0ull,
	    "end");
}

/* user memory on both sides of the kernel */
static struct um_uevent at_pc(um_uthread_t u, uint64_t pc, uint64_t x1, struct um_uregs *r)
{
	struct um_uevent e = { 0 };
	regs_fill(r, pc);
	r->x[0] = 42;
	r->x[1] = x1;
	r->x[8] = r->x[16] = SYS_exit_group;    /* a call that gets through ends the test */
	do
		CHECK(O.uthread_run(u, r, &e) == 0, "run");
	while (e.kind == UM_UEV_INTERRUPT);
	return e;
}
static void refused(uint64_t va, uint64_t n)
{
	const int64_t m = O.as_map(g_as, va, PHYS + 5 * PG, n, UM_PROT_READ), u = O.as_unmap(g_as, va, n),
	    p = O.as_protect(g_as, va, n, UM_PROT_READ);
	CHECK(m == -22 && u == -22 && p == -22, "%#llx + %#llx: %lld %lld %lld", (unsigned long long)va, (unsigned long long)n,
	    (long long)m, (long long)u, (long long)p);
}
static int in_upper(int *others)                /* Linux mappings in [IP_END, 2^47); those with access or a file */
{
	FILE *f = fopen("/proc/self/maps", "r");
	char l[600], pr[8];
	unsigned long a, b, off, ino;
	int n = 0;
	*others = 0;
	while (f && fgets(l, sizeof(l), f))
		if (sscanf(l, "%lx-%lx %7s %lx %*s %lu", &a, &b, pr, &off, &ino) == 5 && b > IP_END && a < 1ul << 47) {
			n++;
			*others += pr[0] != '-' || ino != 0;
		}
	if (f)
		fclose(f);
	return n;
}
static void test_upper(int filter)
{
	const uint64_t top = 1ull << 47, mid = 0x600000000000ull, lo = 4ull << 30;
	const uint64_t at[] = { lo, UM_KWIN_BASE - DP, IP_END, IP_END + DP, mid, 0x7ffffdffc000ull, top - DP };
	struct um_uregs r;
	struct um_uevent e;
	uint64_t x;
	int other;
	const int n0 = in_upper(&other);
	CHECK(n0 == 1 && other == 0, "the reserved upper part: %d mappings, %d not ours", n0, other);
	for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		const uint64_t va = at[i];
		e = one(g_u, I_LDR, va, 0, &x);
		CHECK(e.kind == UM_UEV_FAULT && e.not_present && e.addr == va, "%#llx empty: kind %u", (unsigned long long)va,
		    e.kind);
		CHECK(O.as_map(g_as, va, PHYS + 5 * PG, DP, UM_PROT_READ | UM_PROT_WRITE) == 0, "map %#llx", (unsigned long long)va);
		e = one(g_u, I_STR, va + DP - 8, 1000 + i, &x);
		CHECK(e.kind == UM_UEV_EXCEPTION && *(uint64_t *)(void *)(g_ram + 5 * PG + DP - 8) == 1000 + i,
		    "store %#llx: kind %u", (unsigned long long)va, e.kind);
		e = one(g_u, I_LDR, va + DP - 8, 0, &x);
		CHECK(e.kind == UM_UEV_EXCEPTION && x == 1000 + i, "load %#llx", (unsigned long long)va);
		CHECK(O.as_protect(g_as, va, DP, UM_PROT_READ) == 0, "protect");
		e = one(g_u, I_STR, va, 1, &x);
		CHECK(e.kind == UM_UEV_FAULT && !e.not_present && e.access == UM_PROT_WRITE, "read-only %#llx: kind %u",
		    (unsigned long long)va, e.kind);
		CHECK(O.as_unmap(g_as, va, DP) == 0, "unmap");
		e = one(g_u, I_LDR, va, 0, &x);
		CHECK(e.kind == UM_UEV_FAULT && e.not_present, "unmapped %#llx: kind %u", (unsigned long long)va, e.kind);
		CHECK(O.as_map(g_as, va, PHYS, DP, UM_PROT_READ | UM_PROT_EXEC) == 0, "map code");
		if (filter) {
			e = at_pc(g_u, va + I_SVC, 0, &r);
			CHECK(e.kind == UM_UEV_SYSCALL && r.pc == va + I_SVC + 4 && r.x[0] == 42, "svc at %#llx: kind %u",
			    (unsigned long long)va, e.kind);
		}
		e = at_pc(g_u, va + I_BRK, 0, &r);
		CHECK(e.kind == UM_UEV_EXCEPTION && r.pc == va + I_BRK, "brk at %#llx: kind %u", (unsigned long long)va, e.kind);
		CHECK(O.as_unmap(g_as, va, DP) == 0, "unmap code");
	}
	refused(UM_KWIN_BASE, DP);
	refused(IP_END - DP, DP);
	refused(IP_HOST, DP);
	refused(top, DP);
	refused(UM_KWIN_BASE - DP, 2 * DP);
	refused(IP_END - DP, 2 * DP);
	refused(UM_KWIN_BASE - DP, IP_END - UM_KWIN_BASE + 2 * DP);
	refused(lo, top - lo);
	refused(top - DP, 2 * DP);
	refused(top - DP, 0 - DP);
	refused(IP_END, 0 - DP);
	refused(IP_END, 0);
	CHECK(O.as_map(g_as, lo - DP, PHYS, DP, UM_PROT_READ) == 0, "below 4 GiB: left out, as before");
	e = one(g_u, I_LDR, top, 0, &x);
	CHECK(e.kind == UM_UEV_FAULT, "at the top: kind %u", e.kind);
	/* two programs with their own page at the same high address, in turn; then the memory is given back */
	size_t h0 = 0;
	for (int k = 0; k < 60; k++) {
		if (k == 5)
			h0 = mallinfo2().uordblks;
		um_as_t b = 0;
		um_uthread_t ub = 0;
		CHECK(O.as_create(&b) == 0 && O.uthread_create(b, &ub) == 0 &&
		    O.as_map(b, UCODE, PHYS, PG, UM_PROT_READ | UM_PROT_EXEC) == 0 &&
		      O.as_map(b, mid, PHYS + 4 * PG, DP, UM_PROT_READ | UM_PROT_WRITE) == 0 &&
		      O.as_map(b, top - DP, PHYS + 4 * PG, DP, UM_PROT_READ) == 0 &&
		      O.as_map(g_as, mid, PHYS + 5 * PG, DP, UM_PROT_READ | UM_PROT_WRITE) == 0, "two address spaces");
		for (uint64_t i = 1; i < 5; i++) {
			one(g_u, I_STR, mid, 100 + i, &x);
			one(ub, I_STR, mid, 200 + i, &x);
			one(g_u, I_LDR, mid, 0, &x);
			CHECK(x == 100 + i, "first: %llu", (unsigned long long)x);
			one(ub, I_LDR, top - DP, 0, &x);
			CHECK(x == 200 + i, "second: %llu", (unsigned long long)x);
			e = one(g_u, I_LDR, top - DP, 0, &x);
			CHECK(e.kind == UM_UEV_FAULT && e.not_present, "the other one's page: kind %u", e.kind);
		}
		CHECK(O.as_unmap(g_as, mid, DP) == 0 && O.uthread_destroy(ub) == 0 && O.as_destroy(b) == 0, "end");
	}
	const size_t h1 = mallinfo2().uordblks;
	one(g_u, I_LDR, UDATA, 0, &x);
	CHECK(O.as_unmap(g_as, IP_END, top - IP_END) == 0, "unmap the whole part");
	const int n1 = in_upper(&other);
	CHECK(h1 == h0 && n1 == 1 && other == 0, "given back: heap %zu then %zu, %d mappings, %d not ours", h0, h1, n1, other);
	printf("upper user part: heap after 5 address spaces %zu, after 60 %zu bytes; %d reserved mapping\n", h0, h1, n1);
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	const int filter = prctl(PR_GET_SECCOMP, 0, 0, 0, 0) >= 0;
	if (!filter)
		setenv("XNU_UM_A64_TEST_NOSVC", "1", 1);
	g_fd = memfd_create("a64test", 0);
	if (g_fd < 0 || ftruncate(g_fd, NPG * PG + NSL * DP) ||
	    (g_ram = mmap(NULL, NPG * PG, PROT_READ | PROT_WRITE, MAP_SHARED, g_fd, 0)) == MAP_FAILED) {
		perror("guest RAM");
		return 1;
	}
	put(I_SVC, 0xd4001001u, 0xd4200ee0u);   /* svc #0x80; brk #0x77 */
	put(I_SPIN, 0x14000000u, 0);            /* b . */
	put(I_LDR, 0xf9400023u, 0xd4200ee0u);   /* ldr x3, [x1]; brk */
	put(I_STR, 0xf9000022u, 0xd4200ee0u);   /* str x2, [x1]; brk */
	put(I_BRK, 0xd4200ee0u, 0);
	put(I_UND, 0, 0);                       /* udf #0 */
	put(I_BR, 0xd61f0020u, 0);              /* br x1 */
	__builtin___clear_cache((char *)g_ram, (char *)g_ram + PG);

	struct sigaction sa = { .sa_handler = on_kick, .sa_flags = SA_RESTART };
	sigaction(um_sig_irq(), &sa, NULL);
	sa.sa_handler = on_other;
	sigaction(SIGUSR1, &sa, NULL);

	CHECK(__stop_um_modules - __start_um_modules == 1, "modules");
	__start_um_modules[0].install(&O);
	int other;
	const int n0 = in_upper(&other);
	CHECK(n0 == 0, "Linux has %d mappings in the upper user part", n0);
	int64_t rc = O.as_create(&g_as);
	CHECK(rc == 0, "as_create %lld", (long long)rc);
	rc = O.as_map(g_as, UCODE, PHYS, PG, UM_PROT_READ | UM_PROT_EXEC);
	CHECK(rc == 0, "map code %lld", (long long)rc);
	rc = O.as_map(g_as, UDATA, PHYS + PG, PG, UM_PROT_READ | UM_PROT_WRITE);
	CHECK(rc == 0, "map data %lld", (long long)rc);
	rc = O.uthread_create(g_as, &g_u);
	CHECK(rc == 0, "uthread_create %lld", (long long)rc);
	if (g_fail == 0) {
		test_faults();
		test_kicks();
		test_two();
		test_text();
		test_slide();
		test_upper(filter);
		if (filter)
			test_svc();
		else
			printf("SKIP svc: no seccomp here (qemu-aarch64 user mode); run this in a real or emulated kernel\n");
		CHECK(O.uthread_destroy(g_u) == 0 && O.as_destroy(g_as) == 0, "destroy");
	}
	printf("test-a64inproc: %d checks, %d failed%s\n", g_checks, g_fail, filter ? "" : ", svc skipped");
	return g_fail != 0;
}
