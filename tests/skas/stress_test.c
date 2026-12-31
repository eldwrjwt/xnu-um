/*
 * SKAS stress test (x86_64): many Darwin threads in several address spaces, scheduled over several
 * vCPU host threads (threads migrate between vCPUs), page map/unmap churn with physical-page reuse,
 * machine-layer-style deferred host op queues (flushed at user entry, immediately for downgrades while
 * another thread of the AS runs), fork (as_create from the pool + copy), random kicks.
 * Detects in-guest: stale mappings (data survives an unmap without a fault), foreign data (aliasing),
 * leftover mappings in fresh address spaces (fork child reads a page only the parent has); in the
 * driver: wrong-thread registers (r15 / gs_base / rsp identity on every syscall), faults on pages the
 * kernel has mapped. With XNU_UM_SKAS_CHECK set, the engine's shadow-vs-/proc check must stay clean.
 *
 *   stress_test [procs] [threads/proc] [vcpus] [iterations] [precise|heuristic] [zygote|fork] [pool=N] [ptrace]
 *               [expect-detect]      (expect-detect: pass only if a problem IS detected, for fault injection)
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../host/skas/um_skas.h"

#define PHYS_BASE  0x800000000ull
#define PHYS_SIZE  (512ull << 20)
#define TEXT_VA    0x100000000ull
#define PRIV_BASE  0x200000000ull   /* + id * 0x20000: 16 churn pages, counter page at +0x10000 */
#define PRIV_STEP  0x20000ull
#define STACK_BASE 0x300000000ull   /* + id * 0x10000: 4 pages */
#define TSD_BASE   0x400000000ull   /* + id * 0x1000 */
#define PROBE_VA   0x500000000ull
#define PG 4096ull

#define S_MAP    0x2000600
#define S_UNMAP  0x2000601
#define S_CHECK  0x2000602
#define S_FORK   0x2000603
#define S_EXIT   0x2000604
#define S_WAIT   0x2000605
#define S_REPORT 0x2000606
#define S_YIELD  0x2000607

extern const unsigned char sblob_start[], sblob_end[];
__asm__(".section .rodata\n.globl sblob_start\nsblob_start:\n.incbin \"" SBLOB_PATH "\"\n.globl sblob_end\nsblob_end:\n.previous\n");

static struct um_hostops ops;
static uint8_t *physmap;
static __thread uint32_t my_cpu = UINT32_MAX;
static uint32_t cpu_self(void) { return my_cpu; }
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }

/* ---- physical pages: LIFO free list, so a freed page is reused at once (worst case for stale maps) */
static pthread_mutex_t pa_lk = PTHREAD_MUTEX_INITIALIZER;
static uint64_t pa_next = PHYS_BASE, *pa_free;
static size_t pa_nfree;
static uint64_t pa_alloc(void)
{
	pthread_mutex_lock(&pa_lk);
	uint64_t pa;
	if (pa_nfree) pa = pa_free[--pa_nfree];
	else { pa = pa_next; pa_next += PG; if (pa_next > PHYS_BASE + PHYS_SIZE) { fprintf(stderr, "out of physmem\n"); exit(2); } }
	pthread_mutex_unlock(&pa_lk);
	memset(physmap + (pa - PHYS_BASE), 0, PG);
	return pa;
}
static void pa_release(uint64_t pa)
{
	pthread_mutex_lock(&pa_lk);
	pa_free[pa_nfree++] = pa;
	pthread_mutex_unlock(&pa_lk);
}

/* ---- per-process "pmap": vpn -> pa/prot (linear probing, backward-shift delete) + deferred host queue */
struct pte { uint64_t vpn, pa; uint32_t prot, used; };
#define PT_CAP 1024u
struct proc {
	um_as_t as;
	pthread_mutex_t lk;
	struct pte pt[PT_CAP];
	uint32_t ptn;
	struct um_as_op q[64];
	uint32_t qn;
	int nrun, nthreads;
	int is_child;
};
static uint32_t ph(uint64_t vpn) { return (uint32_t)(vpn * 0x9e3779b97f4a7c15ull >> 40) & (PT_CAP - 1); }
static struct pte *pt_get(struct proc *p, uint64_t va)
{
	uint64_t vpn = va / PG;
	for (uint32_t i = ph(vpn);; i = (i + 1) & (PT_CAP - 1)) {
		if (!p->pt[i].used) return NULL;
		if (p->pt[i].vpn == vpn) return &p->pt[i];
	}
}
static void pt_put(struct proc *p, uint64_t va, uint64_t pa, uint32_t prot)
{
	uint64_t vpn = va / PG;
	uint32_t i = ph(vpn);
	while (p->pt[i].used && p->pt[i].vpn != vpn) i = (i + 1) & (PT_CAP - 1);
	if (!p->pt[i].used) { p->ptn++; if (p->ptn > PT_CAP * 3 / 4) { fprintf(stderr, "pt full\n"); exit(2); } }
	p->pt[i] = (struct pte){ vpn, pa, prot, 1 };
}
static void pt_del(struct proc *p, uint64_t va)
{
	uint64_t vpn = va / PG;
	uint32_t i = ph(vpn);
	while (p->pt[i].used && p->pt[i].vpn != vpn) i = (i + 1) & (PT_CAP - 1);
	if (!p->pt[i].used) return;
	p->ptn--;
	for (uint32_t j = i;;) {
		j = (j + 1) & (PT_CAP - 1);
		if (!p->pt[j].used) break;
		uint32_t k = ph(p->pt[j].vpn);
		if (i <= j ? (i < k && k <= j) : (i < k || k <= j)) continue;
		p->pt[i] = p->pt[j];
		i = j;
	}
	p->pt[i].used = 0;
}

static _Atomic uint64_t n_batch_err;
static void q_flush(struct proc *p)
{
	if (!p->qn) return;
	if (ops.as_batch(p->as, p->q, p->qn) < 0) atomic_fetch_add(&n_batch_err, 1);
	p->qn = 0;
}
static void q_push(struct proc *p, uint32_t op, uint64_t va, uint64_t pa, uint32_t prot)
{
	struct um_as_op *l = p->qn ? &p->q[p->qn - 1] : NULL;  /* coalesce like the machine layer's umq */
	if (l && l->op == op && l->prot == prot && l->va + l->size == va && (op != 1 || l->pa + l->size == pa)) l->size += PG;
	else p->q[p->qn++] = (struct um_as_op){ op, prot, va, pa, PG };
	if (p->qn == 64 || (op != 1 && p->nrun > 0)) q_flush(p);  /* downgrade while another vCPU runs p */
}

/* ---- Darwin threads */
struct dthr {
	struct proc *p;
	um_uthread_t ut;
	struct um_uregs r;
	uint32_t id;
	uint64_t stk_lo, stk_hi, tsd;
	struct dthr *parent;           /* fork child: the forking thread */
	_Atomic int child_alive;
	struct dthr *next;             /* run queue */
	int live;
};

static pthread_mutex_t rq_lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rq_cv = PTHREAD_COND_INITIALIZER;
static struct dthr *rq_head, *rq_tail;
static int threads_left;           /* original threads still alive */
static void rq_push(struct dthr *t)
{
	pthread_mutex_lock(&rq_lk);
	t->next = NULL;
	if (rq_tail) rq_tail->next = t; else rq_head = t;
	rq_tail = t;
	pthread_cond_signal(&rq_cv);
	pthread_mutex_unlock(&rq_lk);
}
static struct dthr *rq_pop(void)
{
	pthread_mutex_lock(&rq_lk);
	while (!rq_head && threads_left > 0) pthread_cond_wait(&rq_cv, &rq_lk);
	struct dthr *t = rq_head;
	if (t) { rq_head = t->next; if (!rq_head) rq_tail = NULL; }
	pthread_mutex_unlock(&rq_lk);
	return t;
}

/* live threads for the kicker (uthread_kick needs a live handle) */
static pthread_mutex_t live_lk = PTHREAD_MUTEX_INITIALIZER;
static struct dthr *live[8192];
static int nlive;
static void live_add(struct dthr *t) { pthread_mutex_lock(&live_lk); live[nlive++] = t; t->live = 1; pthread_mutex_unlock(&live_lk); }
static void live_del_destroy(struct dthr *t)
{
	pthread_mutex_lock(&live_lk);
	for (int i = 0; i < nlive; i++) if (live[i] == t) { live[i] = live[--nlive]; break; }
	t->live = 0;
	ops.uthread_destroy(t->ut);
	pthread_mutex_unlock(&live_lk);
}

static _Atomic uint64_t totals[8], n_id_bad, n_spurious, n_unexpected, n_forks, n_faults, n_syscalls, n_interrupts,
	n_double_map, n_kicks;
static int nvcpu, stop_kicker;

static void proc_release(struct proc *p)
{
	ops.as_destroy(p->as);
	for (uint32_t i = 0; i < PT_CAP; i++)
		if (p->pt[i].used && !(p->pt[i].prot & UM_PROT_EXEC)) pa_release(p->pt[i].pa);  /* text is shared */
	pthread_mutex_destroy(&p->lk);
	free(p);
}

static int in_demand(uint64_t va)
{
	if (va / PG == PROBE_VA / PG) return 1;
	return va >= PRIV_BASE && va < PRIV_BASE + 0x8000ull * PRIV_STEP && (va - PRIV_BASE) % PRIV_STEP < 0x10000;
}

static void do_fork(struct dthr *t)
{
	struct proc *p = t->p, *c = calloc(1, sizeof(*c));
	pthread_mutex_init(&c->lk, NULL);
	c->is_child = 1;
	if (ops.as_create(&c->as)) { atomic_fetch_add(&n_unexpected, 1); free(c); t->r.rax = 78; t->r.rflags |= 1; return; }
	pthread_mutex_lock(&p->lk);
	for (uint32_t i = 0; i < PT_CAP; i++) {
		struct pte *e = &p->pt[i];
		if (!e->used || e->vpn == PROBE_VA / PG) continue;   /* the probe page is the parent's only */
		uint64_t pa = e->pa;
		if (!(e->prot & UM_PROT_EXEC)) {
			pa = pa_alloc();
			memcpy(physmap + (pa - PHYS_BASE), physmap + (e->pa - PHYS_BASE), PG);
		}
		pt_put(c, e->vpn * PG, pa, e->prot);
		q_push(c, 1, e->vpn * PG, pa, e->prot);
	}
	pthread_mutex_unlock(&p->lk);
	struct dthr *ct = calloc(1, sizeof(*ct));
	*ct = (struct dthr){ .p = c, .id = t->id | 0x8000, .stk_lo = t->stk_lo, .stk_hi = t->stk_hi, .tsd = t->tsd, .parent = t };
	ct->r = t->r;
	ct->r.rax = 0;
	ct->r.xsave_size = 0;
	if (ops.uthread_create(c->as, &ct->ut)) { atomic_fetch_add(&n_unexpected, 1); return; }
	c->nthreads = 1;
	atomic_store(&t->child_alive, 1);
	atomic_fetch_add(&n_forks, 1);
	live_add(ct);
	t->r.rax = 1;
	rq_push(ct);
}

/* returns 1 if the thread is gone */
static int thread_exit(struct dthr *t)
{
	struct proc *p = t->p;
	live_del_destroy(t);
	pthread_mutex_lock(&p->lk);
	int last = --p->nthreads == 0;
	pthread_mutex_unlock(&p->lk);
	if (last) proc_release(p);
	if (t->parent) {
		atomic_store(&t->parent->child_alive, 0);
	} else {
		pthread_mutex_lock(&rq_lk);
		threads_left--;
		pthread_cond_broadcast(&rq_cv);
		pthread_mutex_unlock(&rq_lk);
	}
	free(t);
	return 1;
}

static int handle(struct dthr *t, struct um_uevent *ev)
{
	struct um_uregs *r = &t->r;
	struct proc *p = t->p;
	switch (ev->kind) {
	case UM_UEV_SYSCALL: {
		atomic_fetch_add(&n_syscalls, 1);
		r->rflags &= ~1ull;
		if (r->r15 != t->id || r->gs_base != t->tsd || r->rsp < t->stk_lo || r->rsp >= t->stk_hi) {
			if (atomic_fetch_add(&n_id_bad, 1) < 10)
				printf("IDENTITY: thread %#x got r15=%#lx gs_base=%#lx rsp=%#lx\n", t->id, (unsigned long)r->r15,
				       (unsigned long)r->gs_base, (unsigned long)r->rsp);
		}
		uint64_t va = r->rdi & ~(PG - 1);
		switch (r->rax) {
		case S_MAP:
			pthread_mutex_lock(&p->lk);
			if (pt_get(p, va)) atomic_fetch_add(&n_double_map, 1);
			else { uint64_t pa = pa_alloc(); pt_put(p, va, pa, 3); q_push(p, 1, va, pa, 3); }
			pthread_mutex_unlock(&p->lk);
			r->rax = 0;
			break;
		case S_UNMAP: {
			pthread_mutex_lock(&p->lk);
			struct pte *e = pt_get(p, va);
			if (e) { uint64_t pa = e->pa; pt_del(p, va); q_push(p, 2, va, 0, 0); pa_release(pa); }
			pthread_mutex_unlock(&p->lk);
			r->rax = 0;
			break;
		}
		case S_CHECK:
			if (r->rdi != t->id) atomic_fetch_add(&n_id_bad, 1);
			r->rax = 0;
			break;
		case S_FORK:
			do_fork(t);
			break;
		case S_WAIT:
			r->rax = (uint64_t)atomic_load(&t->child_alive);
			break;
		case S_REPORT:
			if (r->rdi < 8) atomic_fetch_add(&totals[r->rdi], r->rsi);
			r->rax = 0;
			break;
		case S_YIELD:
			r->rax = 0;
			break;
		case S_EXIT:
			return thread_exit(t);
		default:
			printf("unexpected syscall %#lx from thread %#x\n", (unsigned long)r->rax, t->id);
			atomic_fetch_add(&n_unexpected, 1);
			r->rax = 78; r->rflags |= 1;
		}
		return 0;
	}
	case UM_UEV_FAULT: {
		atomic_fetch_add(&n_faults, 1);
		uint64_t va = ev->addr & ~(PG - 1);
		pthread_mutex_lock(&p->lk);
		struct pte *e = pt_get(p, va);
		if (e) {
			/* the kernel has this page mapped: the host lost the mapping (or a permission race) */
			if (atomic_fetch_add(&n_spurious, 1) < 10)
				printf("SPURIOUS fault: thread %#x addr %#lx (kernel has pa %#lx prot %u)\n", t->id,
				       (unsigned long)ev->addr, (unsigned long)e->pa, e->prot);
			q_push(p, 1, va, e->pa, e->prot);
		} else if (in_demand(va)) {
			uint64_t pa = pa_alloc();
			pt_put(p, va, pa, 3);
			q_push(p, 1, va, pa, 3);
		} else {
			printf("UNEXPECTED fault: thread %#x addr %#lx rip %#lx\n", t->id, (unsigned long)ev->addr, (unsigned long)r->rip);
			atomic_fetch_add(&n_unexpected, 1);
			pthread_mutex_unlock(&p->lk);
			return thread_exit(t);
		}
		pthread_mutex_unlock(&p->lk);
		return 0;
	}
	case UM_UEV_INTERRUPT:
		atomic_fetch_add(&n_interrupts, 1);
		return 0;
	default:
		printf("thread %#x: event %u signo %d code %d addr %#lx rip %#lx\n", t->id, ev->kind, ev->host_signo, ev->host_code,
		       (unsigned long)ev->addr, (unsigned long)r->rip);
		atomic_fetch_add(&n_unexpected, 1);
		return thread_exit(t);
	}
}

static void *vcpu_main(void *arg)
{
	my_cpu = (uint32_t)(uintptr_t)arg;
	for (;;) {
		struct dthr *t = rq_pop();
		if (!t) return NULL;
		struct proc *p = t->p;
		struct um_uevent ev;
		pthread_mutex_lock(&p->lk);
		p->nrun++;
		q_flush(p);           /* um_pmap_user_enter: the queue reaches the host before any user code runs */
		pthread_mutex_unlock(&p->lk);
		t->r.xsave_size = 0;  /* keep FP state, as the machine layer does */
		int64_t rc = ops.uthread_run(t->ut, &t->r, &ev);
		pthread_mutex_lock(&p->lk);
		p->nrun--;
		pthread_mutex_unlock(&p->lk);
		if (rc) { printf("uthread_run rc %ld\n", (long)rc); atomic_fetch_add(&n_unexpected, 1); thread_exit(t); continue; }
		if (!handle(t, &ev)) rq_push(t);
	}
}

static void *kicker(void *arg)
{
	(void)arg;
	unsigned seed = 4242;
	while (!__atomic_load_n(&stop_kicker, __ATOMIC_RELAXED)) {
		struct timespec ts = { 0, 30000 + (long)(rand_r(&seed) % 270) * 1000 };
		nanosleep(&ts, NULL);
		if (rand_r(&seed) & 1) {
			um_skas_kick_cpu((uint32_t)(rand_r(&seed) % (unsigned)nvcpu));
		} else {
			pthread_mutex_lock(&live_lk);
			if (nlive) ops.uthread_kick(live[rand_r(&seed) % (unsigned)nlive]->ut);
			pthread_mutex_unlock(&live_lk);
		}
		atomic_fetch_add(&n_kicks, 1);
	}
	return NULL;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	int nproc = argc > 1 ? atoi(argv[1]) : 4, nthr = argc > 2 ? atoi(argv[2]) : 8;
	nvcpu = argc > 3 ? atoi(argv[3]) : 4;
	long iters = argc > 4 ? atol(argv[4]) : 1000;
	int expect_detect = 0;
	struct um_skas_config cfg = { .size = sizeof(cfg), .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self };
	for (int i = 5; i < argc; i++) {
		if (!strcmp(argv[i], "heuristic")) cfg.fault_mode = UM_SKAS_FAULT_HEURISTIC;
		else if (!strcmp(argv[i], "fork")) cfg.spawn_mode = UM_SKAS_SPAWN_FORK;
		else if (!strncmp(argv[i], "pool=", 5)) cfg.pool = atoi(argv[i] + 5);
		else if (!strcmp(argv[i], "expect-detect")) expect_detect = 1;
		else if (!strcmp(argv[i], "ptrace")) cfg.mm_mode = UM_SKAS_MM_PTRACE;
	}
	if (nproc * nthr >= 0x8000 || nvcpu < 1 || nvcpu > 64) { fprintf(stderr, "bad sizes\n"); return 2; }
	int fd = memfd_create("physmem", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, PHYS_SIZE) < 0) { perror("memfd"); return 2; }
	physmap = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	pa_free = malloc(PHYS_SIZE / PG * sizeof(uint64_t));
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof(ops);
	if (um_skas_install(&ops, fd, &cfg)) { printf("install failed\n"); return 1; }
	struct um_skas_info si;
	um_skas_get_info(&si);
	printf("stress_test: %d procs x %d threads on %d vCPUs, %ld iterations/thread, fault=%s mm=%s spawn=%s pool=%u check=%#x\n",
	       nproc, nthr, nvcpu, iters, cfg.fault_mode ? "heuristic" : "precise", cfg.mm_mode ? "ptrace" : "mailbox",
	       si.spawn_mode ? "fork" : "zygote",
	       si.pool_want, si.check_mode);

	size_t bl = (size_t)(sblob_end - sblob_start);
	uint64_t text_pa = pa_alloc();
	if (bl > PG) { fprintf(stderr, "blob too big\n"); return 2; }
	memcpy(physmap + (text_pa - PHYS_BASE), sblob_start, bl);
	threads_left = nproc * nthr;
	for (int pi = 0; pi < nproc; pi++) {
		struct proc *p = calloc(1, sizeof(*p));
		pthread_mutex_init(&p->lk, NULL);
		if (ops.as_create(&p->as)) { printf("as_create failed\n"); return 1; }
		pthread_mutex_lock(&p->lk);
		pt_put(p, TEXT_VA, text_pa, UM_PROT_READ | UM_PROT_EXEC);
		q_push(p, 1, TEXT_VA, text_pa, UM_PROT_READ | UM_PROT_EXEC);
		uint64_t ppa = pa_alloc();
		*(uint64_t *)(physmap + (ppa - PHYS_BASE)) = 0x50524f4245505242ull;  /* probe magic */
		pt_put(p, PROBE_VA, ppa, 1);
		q_push(p, 1, PROBE_VA, ppa, 1);
		p->nthreads = nthr;
		for (int k = 0; k < nthr; k++) {
			struct dthr *t = calloc(1, sizeof(*t));
			t->p = p;
			t->id = (uint32_t)(pi * nthr + k + 1);
			t->stk_lo = STACK_BASE + t->id * 0x10000ull;
			t->stk_hi = t->stk_lo + 4 * PG;
			t->tsd = TSD_BASE + t->id * PG;
			for (uint64_t a = t->stk_lo; a < t->stk_hi; a += PG) { uint64_t pa = pa_alloc(); pt_put(p, a, pa, 3); q_push(p, 1, a, pa, 3); }
			uint64_t tpa = pa_alloc();
			*(uint64_t *)(physmap + (tpa - PHYS_BASE)) = t->id;
			pt_put(p, t->tsd, tpa, 1);
			q_push(p, 1, t->tsd, tpa, 1);
			uint64_t cva = PRIV_BASE + t->id * PRIV_STEP + 0x10000, cpa = pa_alloc();
			pt_put(p, cva, cpa, 3);
			q_push(p, 1, cva, cpa, 3);
			if (ops.uthread_create(p->as, &t->ut)) { printf("uthread_create failed\n"); return 1; }
			t->r.rip = TEXT_VA; t->r.rsp = t->stk_hi - 64; t->r.rflags = 0x202; t->r.gs_base = t->tsd;
			t->r.rdi = t->id; t->r.rsi = (uint64_t)iters; t->r.r14 = PRIV_BASE + t->id * PRIV_STEP;
			live_add(t);
			rq_push(t);
		}
		q_flush(p);
		pthread_mutex_unlock(&p->lk);
	}
	uint64_t t0 = now();
	pthread_t kt, vt[64];
	pthread_create(&kt, NULL, kicker, NULL);
	for (int i = 0; i < nvcpu; i++) pthread_create(&vt[i], NULL, vcpu_main, (void *)(uintptr_t)i);
	for (int i = 0; i < nvcpu; i++) pthread_join(vt[i], NULL);
	__atomic_store_n(&stop_kicker, 1, __ATOMIC_RELAXED);
	pthread_join(kt, NULL);
	double secs = (now() - t0) / 1e9;
	for (int i = 0; i < 5000; i++) { um_skas_get_info(&si); if (!si.teardown_pending && si.pool_ready >= si.pool_want) break; usleep(1000); }
	um_skas_get_info(&si);

	printf("events: %lu syscalls, %lu faults, %lu interrupts (%lu kicks sent), %lu forks, in %.1f s\n",
	       (unsigned long)n_syscalls, (unsigned long)n_faults, (unsigned long)n_interrupts, (unsigned long)n_kicks,
	       (unsigned long)n_forks, secs);
	printf("in-guest: stale %lu, foreign data %lu, stack %lu, fork-child probe leftover %lu, own-page corruption %lu, TSD %lu\n",
	       (unsigned long)totals[1], (unsigned long)totals[2], (unsigned long)totals[3], (unsigned long)totals[4],
	       (unsigned long)totals[5], (unsigned long)totals[6]);
	printf("driver: identity mismatches %lu, faults on kernel-mapped pages %lu, double maps %lu, as_batch errors %lu, unexpected %lu\n",
	       (unsigned long)n_id_bad, (unsigned long)n_spurious, (unsigned long)n_double_map, (unsigned long)n_batch_err,
	       (unsigned long)n_unexpected);
	printf("engine: stale-handle calls %lu, concurrent uthread_run refused %lu\n", (unsigned long)si.stale_handles,
	       (unsigned long)si.busy_runs);
	printf("engine: run mode %s, queued as ops %lu (sent with a resume %lu, applied on their own %lu)\n",
	       si.run_mode == UM_SKAS_RUN_RING ? "ring" : "ptrace", (unsigned long)si.defer_ops,
	       (unsigned long)si.defer_chains, (unsigned long)si.defer_flushes);
	if (si.check_mode)
		printf("engine check: %lu /proc comparisons, %lu mismatches, %lu natively executed unmapped instructions\n",
		       (unsigned long)si.check_runs, (unsigned long)si.check_mismatches, (unsigned long)si.check_exec_bad);
	uint64_t problems = totals[1] + totals[2] + totals[3] + totals[4] + totals[5] + totals[6] + n_id_bad + n_spurious +
			    n_double_map + si.check_mismatches + si.check_exec_bad;
	int ok = n_unexpected == 0 && n_batch_err == 0 && si.stale_handles == 0 && si.busy_runs == 0 && (expect_detect ? problems > 0 : problems == 0);
	if (!expect_detect && n_forks < (uint64_t)(nproc * nthr) * (uint64_t)(iters / 64)) ok = 0;
	printf("RESULT %s%s\n", ok ? "OK" : "FAIL", expect_detect ? " (expect-detect: a problem must be found)" : "");
	return ok ? 0 : 1;
}
