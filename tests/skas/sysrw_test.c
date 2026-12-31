/*
 * B5 stage 1: the syscall rewrite on the real engine (stub, seccomp filter, ring), with our own guest code.
 *   sysrw_test storm [t=N] [n=CALLS] [spin=ns] [sspin=ns] [cpus=a,b,..]   random registers, results, restarts, new states and kicks
 *   sysrw_test bench [t=N] [ms=N] [spin=ns] [sspin=ns] [place=sib|core|same|free] [cpus=a,b,c,d] [work=ns] [user=ns] [hog=N]
 * XNU_UM_SYSRW=1 patches the sites; without it the same program takes the SIGSYS path.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../../host/skas/um_skas.h"
#include "../../host/skas/x86_64/stub_layout.h"

#define PHYS_BASE 0x800000000ull
#define PHYS_SIZE (16ull << 20)
#define PG        4096ull
#define TEXT_VA   0x100000000ull
#define SITE_VA   0x7ff800010000ull     /* where a system library would be */
#define TRAMP_VA  0x7ff7fff00000ull
#define AREA_VA   0x200000000ull
#define STACK_VA  0x700000000000ull
#define MAXT 16
static struct um_hostops ops;
static __thread uint32_t my_cpu;
static uint32_t cpu_self(void) { return my_cpu; }
static int nospin;                       /* SYSRW_TEST_NOSPIN=1: runs as a B2 kernel half's (nthreads) */
/* only in hosts with B2 user halves */
extern int64_t um_skas_uthread_run_nospin(um_uthread_t t, struct um_uregs *regs, struct um_uevent *ev) __attribute__((weak));
static int64_t urun(um_uthread_t t, struct um_uregs *u, struct um_uevent *e)
{
	return nospin && um_skas_uthread_run_nospin ? um_skas_uthread_run_nospin(t, u, e) : ops.uthread_run(t, u, e);
}
static uint64_t ns_of(clockid_t c) { struct timespec t; clock_gettime(c, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
#define now() ns_of(CLOCK_MONOTONIC)
static inline uint64_t tsc(void) { return __builtin_ia32_rdtsc(); }
struct area { uint64_t in[32], out[32], r200, site, count, hang, user, lat; uint8_t pad[0x300 - 0x230]; uint8_t pat[64], z5[64], z21[64]; uint64_t k3; };
_Static_assert(__builtin_offsetof(struct area, site) == 0x208 && __builtin_offsetof(struct area, k3) == 0x3c0, "layout");
enum { R8, R9, R10, R11, R12, R13, R14, R15, RDI, RSI, RBP, RBX, RDX, RCX, RAX, RFL, RSP, CANARY };
#define FLM 0x8d5ull
static uint64_t site_va[4], site_sysc[4], site_first[4];   /* site_first: the instruction that a patch replaces */
static const uint32_t site_nr[4] = { 0x2000014, 0x100001f, 0x2000003, 0x100002f };   /* unix, mach, unix, mach */
static int rw_on, nthr = 1, bad, hogs;
static uint64_t ncalls = 1000000, run_ms = 1000, work_ns, user_ns, spin_ns, sspin_ns;
static double tpn;
static const char *place = "free";
static int cpus[64], ncpus;
static _Atomic int stop, go;
struct thr {
	pthread_t p; int id; um_uthread_t t; struct area *a; pid_t tid;
	_Atomic uint64_t acks; _Atomic int done, armed;
	uint64_t n, kicks, intr, slow, restart, again, hangs, fail, calls, vcpu_ns, stub_ns, wall_ns;
	uint32_t h[64 * 16];
} T[MAXT];
static um_as_t as;

static uint64_t rnd(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }
static void pin(pid_t tid, int c)
{
	cpu_set_t m; CPU_ZERO(&m);
	if (c >= 0) CPU_SET(c, &m); else for (int i = 0; i < ncpus; i++) CPU_SET(cpus[i], &m);
	if (sched_setaffinity(tid, sizeof m, &m)) perror("affinity");
}
static uint64_t stub_cpu(pid_t tid)
{
	char p[96]; unsigned long long r = 0; snprintf(p, sizeof p, "/proc/%d/task/%d/schedstat", (int)um_skas_as_pid(as), (int)tid);
	FILE *f = fopen(p, "r"); if (f) { if (fscanf(f, "%llu", &r) != 1) r = 0; fclose(f); } return r;
}
static void err(struct thr *t, const char *w, uint64_t got, uint64_t want)
{
	if (t->fail++ < 10) printf("FAIL t%d call %lu: %s %#lx want %#lx\n", t->id, (unsigned long)t->n, w, (unsigned long)got, (unsigned long)want);
}
static void start_regs(struct thr *t, struct um_uregs *u, uint64_t entry)
{
	memset(u, 0, sizeof *u);
	u->rip = TEXT_VA + entry; u->rsp = STACK_VA + (uint64_t)t->id * 0x10000 + 0x8000 - 64; u->rflags = 0x202;
	u->gs_base = AREA_VA + (uint64_t)t->id * PG;
}

static void *kicker(void *v)
{
	struct thr *t = v; uint64_t s = 0x9e3779b97f4a7c15ull * (unsigned)(t->id + 7);
	while (!atomic_load(&t->done)) {
		const uint64_t e = tsc() + rnd(&s) % (rnd(&s) % 8 ? 12000 : 200000);
		if (atomic_exchange(&t->armed, 0) == 0) while (tsc() < e && !atomic_load(&t->armed)) __builtin_ia32_pause();
		else for (uint64_t q = tsc() + rnd(&s) % 9000; tsc() < q; ) __builtin_ia32_pause();
		const uint64_t a = atomic_load(&t->acks), t0 = now();
		ops.uthread_kick(t->t); t->kicks++;
		while (atomic_load(&t->acks) == a && !atomic_load(&t->done))     /* every kick must end a run */
			if (now() - t0 > 3000000000ull) { printf("FAIL t%d: LOST KICK (kick %lu)\n", t->id, (unsigned long)t->kicks); fflush(stdout); _exit(3); }
	}
	return NULL;
}

/* q -> zmm5, zmm21 and k3 of the image in u (complete, from an earlier interrupt event) */
static void put_vec(struct um_uregs *u, const uint8_t *q)
{
	static uint32_t o[8];
	if (!o[2]) for (uint32_t i = 5; i <= 8; i++) { uint32_t a, b, c, d; const uint32_t k = i == 8 ? 2 : i; __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(0xd), "2"(k)); __atomic_store_n(&o[k], b, __ATOMIC_RELEASE); }
	uint8_t *x = (uint8_t *)u->xsave;
	memcpy(x + 160 + 80, q, 16); memcpy(x + o[2] + 80, q + 16, 16); memcpy(x + o[6] + 160, q + 32, 32);
	memcpy(x + o[7] + 320, q, 64); memcpy(x + o[5] + 24, q, 8);
	*(uint64_t *)(void *)(x + 512) |= 0xe6;
}
static _Atomic uint64_t nvec, nkeep, nsync, nshort;
/* 0: the image holds q where put_vec puts it */
static int cmp_vec(const struct um_uregs *u, const uint8_t *q)
{
	static __thread struct um_uregs r; r.xsave_size = u->xsave_size; memcpy(r.xsave, u->xsave, u->xsave_size); put_vec(&r, q);
	return memcmp(r.xsave, u->xsave, u->xsave_size);
}
static void *storm(void *v)
{
	static __thread struct um_uregs img; uint8_t want[64]; int newv = 0;
	struct thr *t = v; struct area *a = t->a; struct um_uregs u; struct um_uevent ev; pthread_t k;
	uint64_t s = 0xdeadbeefcafef00dull * (unsigned)(t->id * 2 + 1), in[32], exp[32]; int have = 0, cur = 0, replay = 0;
	my_cpu = nospin ? UINT32_MAX : (uint32_t)t->id;
	for (int i = 0; i < 64; i++) a->pat[i] = (uint8_t)rnd(&s);
	if (getenv("SYSRW_TEST_BADVEC") && t->id == 0) printf("control: vector states are damaged on purpose\n");
#define NEWIN() do { cur = (int)(rnd(&s) & 3); for (int i = 0; i < 15; i++) in[i] = rnd(&s); in[RFL] = 0x202 | (rnd(&s) & FLM); \
	memcpy(a->in, in, sizeof in); a->site = site_va[cur]; } while (0)
	NEWIN(); start_regs(t, &u, 0);
	const uint64_t rsp = u.rsp;
	pthread_create(&k, NULL, kicker, t);
	while (t->n < ncalls && t->fail < 10) {
		memset(&ev, 0, sizeof ev);
		if (urun(t->t, &u, &ev)) { err(t, "uthread_run", 1, 0); break; }
		if (ev.kind == UM_UEV_INTERRUPT) { t->intr++; a->hang = 0; atomic_fetch_add(&t->acks, 1);
			if (u.xsave_size) { img.xsave_size = u.xsave_size; memcpy(img.xsave, u.xsave, u.xsave_size); if (rnd(&s) & 1) { u.xsave_size = 0; atomic_fetch_add(&nkeep, 1); } }
			continue; }
		if (ev.kind != UM_UEV_SYSCALL) { err(t, "event kind", ev.kind, UM_UEV_SYSCALL); printf("  rip %#lx addr %#lx sig %d\n", (unsigned long)u.rip, (unsigned long)ev.addr, ev.host_signo); break; }
		const uint64_t c = site_sysc[cur];
		/* what the kernel sees must be what the program had in its registers */
		if (u.rip != c + 2) err(t, "rip", u.rip, c + 2);
		if (ev.addr != c) err(t, "addr", ev.addr, c);
		if (u.rax != site_nr[cur]) err(t, "rax", u.rax, site_nr[cur]);
#define CK(f, i) if (u.f != in[i]) err(t, "kernel sees " #f, u.f, in[i])
		CK(r8, R8); CK(r9, R9); CK(r12, R12); CK(r13, R13); CK(r14, R14); CK(r15, R15); CK(rdi, RDI); CK(rsi, RSI); CK(rbp, RBP); CK(rbx, RBX); CK(rdx, RDX);
		if (u.r10 != in[RCX]) err(t, "r10", u.r10, in[RCX]);
		if (u.rcx != c + 2) err(t, "rcx", u.rcx, c + 2);
		if ((u.rflags & FLM) != (in[RFL] & FLM) || (u.rflags & 0x200) == 0) err(t, "rflags", u.rflags, in[RFL]);
		if (u.r11 != (u.rflags & ~0x10000ull)) err(t, "r11", u.r11, u.rflags);
		if (u.rsp != rsp - 8) err(t, "rsp", u.rsp, rsp - 8);
		if (u.fs_base) err(t, "fs base", u.fs_base, 0);
		if (u.gs_base != AREA_VA + (uint64_t)t->id * PG) err(t, "gs base", u.gs_base, 0);
		if (have && !replay) {           /* what the program saw after the call before this one */
			for (int i = 0; i < 18; i++) if (i != RFL && a->out[i] != exp[i]) { char w[32]; snprintf(w, sizeof w, "program sees out[%d]", i); err(t, w, a->out[i], exp[i]); }
			if ((a->out[RFL] & (FLM | 0x600)) != (exp[RFL] & (FLM | 0x600))) err(t, "program sees flags", a->out[RFL], exp[RFL]);
			if (memcmp(a->z5, newv ? want : a->pat, 64) || memcmp(a->z21, newv ? want : a->pat, 64) || memcmp(&a->k3, newv ? want : a->pat, 8)) err(t, "vector state", 0, 0);
		}
		const uint64_t r = rnd(&s) & 127;
		if ((rnd(&s) & 15) == 0) {       /* XNU asks for the live vector state of the stopped thread, sometimes twice */
			for (int k = 1 + (int)(rnd(&s) & 1); k > 0; k--) {
				static __thread struct um_uregs q; q.flags = 1; const int rc = (int)ops.uthread_run(t->t, &q, &ev);
				if (rc || cmp_vec(&q, newv ? want : a->pat)) err(t, "vector state fetched", (uint64_t)rc, 0);
				else { img.xsave_size = q.xsave_size; memcpy(img.xsave, q.xsave, q.xsave_size); }
				atomic_fetch_add(&nsync, 1);
			}
		}
		if (r < 6 && replay < 4) {      /* restart: the PC goes back onto the syscall / the second instruction / the first one */
			u.rip = r < 3 ? c : r < 5 ? c - 3 - 2 * (uint64_t)(cur & 1) : site_va[cur];
			if (r < 3) u.rax = site_nr[cur];
			else if (r < 5 && !(cur & 1)) { u.rax = site_nr[cur]; }      /* unix form: at mov %rcx,%r10 */
			if (u.rip != c && !(cur & 1 && r < 5)) u.rcx = in[RCX];
			replay++; t->restart++;
			continue;
		}
		if (work_ns) for (uint64_t e = tsc() + (uint64_t)((double)(rnd(&s) % (2 * work_ns)) * tpn); tsc() < e; ) __builtin_ia32_pause();
		replay = 0;
		u.rax = rnd(&s); u.rdx = rnd(&s); u.rflags = (u.rflags & ~1ull) | (rnd(&s) & 1);
		if (r == 6) { u.rbx = rnd(&s); u.r14 = rnd(&s); t->slow++; }              /* a new state, as thread_set_state gives */
		if (r == 7) { u.r11 = rnd(&s); u.r10 = rnd(&s); u.rcx = rnd(&s); t->slow++; }
		/* the program loads its pattern once: a new vector state stays until the next one */
		if (r >= 8 && r < 14 && img.xsave_size) {      /* a new vector state; half of them with new registers */
			for (int i = 0; i < 64; i++) want[i] = (uint8_t)rnd(&s);
			u.xsave_size = img.xsave_size; memcpy(u.xsave, img.xsave, img.xsave_size); put_vec(&u, want); if (getenv("SYSRW_TEST_BADVEC")) ((uint8_t *)u.xsave)[160 + 80] ^= 1; newv = 1; atomic_fetch_add(&nvec, 1);
			if (r & 2 && u.xsave_size > 2688) { u.xsave_size = 2688; *(uint64_t *)(void *)((uint8_t *)u.xsave + 512) &= ~0x200ull; atomic_fetch_add(&nshort, 1); }
			if (r & 1) { u.r15 = rnd(&s); u.rbp = rnd(&s); }
		}
		exp[R8] = u.r8; exp[R9] = u.r9; exp[R10] = u.r10; exp[R11] = u.r11; exp[R12] = u.r12; exp[R13] = u.r13; exp[R14] = u.r14; exp[R15] = u.r15;
		exp[RDI] = u.rdi; exp[RSI] = u.rsi; exp[RBP] = u.rbp; exp[RBX] = u.rbx; exp[RDX] = u.rdx; exp[RCX] = u.rcx; exp[RAX] = u.rax; exp[RFL] = u.rflags;
		exp[RSP] = rsp; exp[CANARY] = 0x5a5a5a5a;
		have = 1; t->n++;
		NEWIN();
		if ((rnd(&s) & 15) == 0) { a->hang = 1; t->hangs++; atomic_store(&t->armed, 1); }
	}
	atomic_store(&t->done, 1); pthread_join(k, NULL);
	return NULL;
}

static void *bench(void *v)
{
	struct thr *t = v; struct area *a = t->a; struct um_uregs u; struct um_uevent ev;
	my_cpu = nospin ? UINT32_MAX : (uint32_t)t->id; const pid_t me = (pid_t)syscall(SYS_gettid);
	/* cpus = a,b,c,d with (a,c) and (b,d) SMT siblings. Threads fill the pairs in order and wrap around */
	const int i = t->id; int vc = -1, sc = -1;
	if (!strcmp(place, "sib")) { const int g[4][2] = { { 0, 2 }, { 1, 3 }, { 2, 0 }, { 3, 1 } }; vc = cpus[g[i & 3][0]]; sc = cpus[g[i & 3][1]]; }
	else if (!strcmp(place, "core")) { const int g[4][2] = { { 0, 1 }, { 2, 3 }, { 1, 0 }, { 3, 2 } }; vc = cpus[g[i & 3][0]]; sc = cpus[g[i & 3][1]]; }
	else if (!strcmp(place, "same")) { vc = sc = cpus[i % ncpus]; }
	pin(me, vc); if (strcmp(place, "same")) pin(t->tid, sc);        /* "same" = COLOC: the engine pins the stub itself */
	else pin(t->tid, sc);
	a->site = site_va[0]; a->user = (uint64_t)((double)user_ns * tpn); start_regs(t, &u, 16);
	const uint64_t w = (uint64_t)((double)work_ns * tpn); uint64_t n = 0, c0 = 0, s0 = 0, t0 = 0;
	while (!atomic_load(&go)) usleep(100);
	for (;;) {
		if (n == 500) { c0 = ns_of(CLOCK_THREAD_CPUTIME_ID); s0 = stub_cpu(t->tid); t0 = now(); }
		if (urun(t->t, &u, &ev) || ev.kind == UM_UEV_DEAD) { t->fail++; break; }
		if (ev.kind != UM_UEV_SYSCALL) { if (ev.kind != UM_UEV_INTERRUPT) { t->fail++; break; } continue; }
		const uint64_t x = tsc();
		if (++n > 501) { const uint64_t l = (uint64_t)((double)a->lat / tpn) + 1; const int b = 63 - __builtin_clzll(l); t->h[b * 16 + (b >= 4 ? (l >> (b - 4)) & 15 : (l << (4 - b)) & 15)]++; }
		if (w) while (tsc() - x < w) __builtin_ia32_pause();
		u.rax = 4242;
		if (n > 1000 && atomic_load_explicit(&stop, memory_order_relaxed)) break;
	}
	t->calls = n > 500 ? n - 500 : 0; t->vcpu_ns = ns_of(CLOCK_THREAD_CPUTIME_ID) - c0; t->stub_ns = stub_cpu(t->tid) - s0; t->wall_ns = now() - t0;
	return NULL;
}
static double pct(const uint32_t *h, double q)
{
	uint64_t n = 0, c = 0; for (int i = 0; i < 1024; i++) n += h[i];
	for (int i = 0; i < 1024; i++) if ((c += h[i]) >= (uint64_t)(q * (double)n) && c) { const int b = i / 16; return ((double)(1ull << b) * (1 + (i % 16 + 0.5) / 16)) / 1e3; }
	return 0;
}

extern const char um_sysrw_entry[], um_sysrw_slow[], um_sysrw_kick[], um_sysrw_end[];
/* reuse: a thread is destroyed while parked in the trampoline (or in a frame, or in user code after a kick); the next one gets its
   slot. It must start with clean registers and vector state, and its calls must work. */
static int reuse(void)
{
	struct thr *t = &T[0]; struct area *a = t->a; struct um_uregs u; struct um_uevent ev; uint64_t s = 77; int prev = -1;
	uint64_t parked[3] = { 0, 0, 0 }, same = 0; pid_t old = t->tid; static const uint8_t z[64];
	for (t->n = 0; t->n < ncalls && t->fail < 10; t->n++) {
		start_regs(t, &u, 21); memset(a->z5, 0xee, 64); memset(a->z21, 0xee, 64); a->k3 = ~0ull; a->site = site_va[t->n & 3]; a->hang = 0;
		if (urun(t->t, &u, &ev) || ev.kind != UM_UEV_SYSCALL) { err(t, "first event", ev.kind, UM_UEV_SYSCALL); break; }
		if (u.r8 | u.r9 | u.r10 | u.r12 | u.r13 | u.r14 | u.r15 | u.rdi | u.rsi | u.rbp | u.rbx | u.rdx) err(t, "a register of the last thread", 1, 0);
		/* (the first thread of all inherits the engine's registers at its clone, rewrite or not: XNU always sends a new thread's state) */
		if (t->n && (memcmp(a->z5, z, 64) || memcmp(a->z21, z, 64) || a->k3)) err(t, "vector state of the last thread", (uint64_t)prev, 0);
		if (u.rip != site_sysc[t->n & 3] + 2 || u.fs_base) err(t, "rip", u.rip, site_sysc[t->n & 3] + 2);
		/* now dirty everything and stop somewhere */
		start_regs(t, &u, 0); for (int i = 0; i < 15; i++) a->in[i] = rnd(&s) | 1; a->in[RFL] = 0x202; for (int i = 0; i < 64; i++) a->pat[i] = (uint8_t)(rnd(&s) | 1);
		if (urun(t->t, &u, &ev) || ev.kind != UM_UEV_SYSCALL) { err(t, "second event", ev.kind, UM_UEV_SYSCALL); break; }
		const int how = (int)(rnd(&s) % 3); parked[how]++;
		if (how) { u.rax = 1; a->hang = how == 2; if (how == 1) u.rbx ^= 1; ops.uthread_kick(t->t);
			if (urun(t->t, &u, &ev) || ev.kind != UM_UEV_INTERRUPT) { err(t, "kicked event", ev.kind, UM_UEV_INTERRUPT); break; } }
		prev = how; ops.uthread_destroy(t->t);
		if (ops.uthread_create(as, &t->t)) { err(t, "uthread_create", 1, 0); break; }
		t->tid = um_skas_uthread_tid(t->t); same += t->tid == old; old = t->tid;
	}
	printf("reuse %s rewrite=%d: %lu threads in turn (%lu on the thread of the one before), parked at the call %lu, kicked with a new state %lu, kicked %lu, failures %lu\n", t->fail ? "FAILED" : "ok", rw_on,
		(unsigned long)t->n, (unsigned long)same, (unsigned long)parked[0], (unsigned long)parked[1], (unsigned long)parked[2], (unsigned long)t->fail);
	return t->fail != 0;
}
/* forge: user code jumps into every byte of the trampoline body and the shared post / wait code with own, a sibling's and bad slots.
   The task may break itself. The host must get an event within 1 s of a kick, or report the task dead, and a second task must stay well. */
static _Atomic int fdone;
static void *fkick(void *v) { struct thr *t = v; while (!atomic_load(&fdone)) { usleep(300); ops.uthread_kick(t->t); } return NULL; }
#define RINGVA (STUB_BASE + STUB_RING_OFF)
#define SLOTSZ ((uint64_t)RING_SLOT_SIZE)
static int forge(uint64_t entry)
{
	struct um_uregs u; struct um_uevent ev; uint64_t s = 99, kinds[8] = { 0 }, dead = 0, worst = 0;
	struct thr *t = &T[0]; struct area *a = t->a; um_as_t vict; um_uthread_t vt; int64_t r = 0;
	const uint64_t len = (uint64_t)(um_sysrw_end - um_sysrw_entry);
	um_uthread_t sib; r |= ops.as_create(&vict); r |= ops.as_map(vict, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC); r |= ops.as_map(vict, SITE_VA, PHYS_BASE + PG, 2 * PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(vict, TRAMP_VA, PHYS_BASE + 3 * PG, PG, UM_PROT_READ | UM_PROT_EXEC); r |= ops.as_map(vict, AREA_VA, PHYS_BASE + 40 * PG, PG, UM_PROT_READ | UM_PROT_WRITE);
	r |= ops.as_map(vict, STACK_VA, PHYS_BASE + 200 * PG, 8 * PG, UM_PROT_READ | UM_PROT_WRITE); r |= ops.uthread_create(vict, &vt); if (r) return 2;
	struct um_uregs vu; struct um_uevent ve; struct thr V = { .id = 0 }; start_regs(&V, &vu, 0); struct area *va = (struct area *)((uint8_t *)a + 24 * PG);
	va->site = site_va[0]; va->in[RFL] = 0x202; uint64_t vcalls = 0;
	pthread_t k; pthread_create(&k, NULL, fkick, t);
	for (t->n = 0; t->n < ncalls && t->fail < 10; t->n++) {
		start_regs(t, &u, 26); u.rflags |= rnd(&s) & 0x8d5;
		/* own slot and the sibling's: the fs base XNU never sees is read by a call that leaves through the frame */
		static const int64_t off[] = { 0, 1, -1, 8 }; const uint64_t q = rnd(&s) % 6;
		const uint64_t sl[6] = { 0, RINGVA, RINGVA + SLOTSZ, RINGVA + 2 * SLOTSZ + (uint64_t)off[rnd(&s) & 3], rnd(&s), AREA_VA };
		a->in[20] = sl[q]; a->in[RBX] = sl[1 + rnd(&s) % 5]; a->in[R11] = sl[1 + rnd(&s) % 5]; a->in[R12] = rnd(&s) & 1 ? 0 : rnd(&s) & 7;
		a->in[RCX] = rnd(&s) & 1 ? TRAMP_VA + 48 + 32 * (rnd(&s) & 3) : rnd(&s) & 1 ? AREA_VA : rnd(&s); a->in[0] = TEXT_VA + 26; a->in[1] = site_nr[0];
		a->in[21] = rnd(&s) & 3 ? entry + rnd(&s) % len : TRAMP_VA + 32 + 32 * (rnd(&s) & 3);
		int n = 0; const int runs = 1 + (int)(rnd(&s) % 4);
		for (; n < runs; n++) {
			const uint64_t t0 = now(); memset(&ev, 0, sizeof ev);
			const int64_t rc = urun(t->t, &u, &ev); const uint64_t dt = now() - t0; if (dt > worst) worst = dt;
			if (rc || ev.kind == UM_UEV_DEAD) { dead++; break; }
			if (dt > 1000000000ull) err(t, "ns until the event", dt, 1000000000);
			kinds[ev.kind & 7]++; if (ev.kind == UM_UEV_SYSCALL) u.rax = 7;
			if (ev.kind == UM_UEV_FAULT || ev.kind == UM_UEV_EXCEPTION) break;
		}
		if (n < runs && (ev.kind == UM_UEV_DEAD || !ev.kind)) {      /* as XNU does: that task is over; a new one */
			atomic_store(&fdone, 1); pthread_join(k, NULL); atomic_store(&fdone, 0);
			ops.as_destroy(as); r = ops.as_create(&as); r |= ops.as_map(as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC); r |= ops.as_map(as, SITE_VA, PHYS_BASE + PG, 2 * PG, UM_PROT_READ | UM_PROT_EXEC);
			r |= ops.as_map(as, TRAMP_VA, PHYS_BASE + 3 * PG, PG, UM_PROT_READ | UM_PROT_EXEC); r |= ops.as_map(as, AREA_VA, PHYS_BASE + 16 * PG, PG, UM_PROT_READ | UM_PROT_WRITE);
			r |= ops.as_map(as, STACK_VA, PHYS_BASE + 64 * PG, 8 * PG, UM_PROT_READ | UM_PROT_WRITE); r |= ops.uthread_create(as, &t->t); r |= ops.uthread_create(as, &sib);
			if (r) { err(t, "new task", (uint64_t)r, 0); break; }
			pthread_create(&k, NULL, fkick, t);
		}
		if (urun(vt, &vu, &ve) || ve.kind != UM_UEV_SYSCALL || vu.rip != site_sysc[0] + 2) { err(t, "the other task", ve.kind, UM_UEV_SYSCALL); break; }
		vu.rax = 1; vcalls++;
	}
	atomic_store(&fdone, 1); pthread_join(k, NULL); ops.as_destroy(vict);
	printf("forge %s: %lu jumps: syscalls %lu, faults %lu, exceptions %lu, kicks %lu, task ended %lu; longest wait for an event %.1f ms; other task's calls %lu, failures %lu\n", t->fail ? "FAILED" : "ok",
		(unsigned long)t->n, (unsigned long)kinds[1], (unsigned long)kinds[2], (unsigned long)kinds[3], (unsigned long)kinds[4], (unsigned long)dead, (double)worst / 1e6, (unsigned long)vcalls, (unsigned long)t->fail);
	return t->fail != 0;
}

int main(int argc, char **argv)
{
	struct um_skas_config cfg = { .size = sizeof cfg, .phys_base = PHYS_BASE, .phys_size = PHYS_SIZE, .cpu_self = cpu_self, .run_mode = UM_SKAS_RUN_RING };
	const char *e = getenv("XNU_UM_SYSRW"), *mode = argc > 1 ? argv[1] : ""; rw_on = e && *e == '1'; { const char *ns = getenv("SYSRW_TEST_NOSPIN"); nospin = ns && *ns == '1'; }
	setvbuf(stdout, NULL, _IOLBF, 0); spin_ns = sspin_ns = 5000;
	for (int i = 2; i < argc; i++) {
		char *x = strchr(argv[i], '='); if (!x) return 2; const uint64_t v = strtoull(++x, NULL, 0);
#define O(s) !strncmp(argv[i], s "=", sizeof s)
		if (O("t")) nthr = (int)v; else if (O("n")) ncalls = v; else if (O("spin")) spin_ns = v; else if (O("sspin")) sspin_ns = v;
		else if (O("ms")) run_ms = v; else if (O("work")) work_ns = v; else if (O("user")) user_ns = v; else if (O("hog")) hogs = (int)v; else if (O("place")) place = x;
		else if (O("cpus")) { for (char *q = x; *q; ) { cpus[ncpus++] = (int)strtol(q, &q, 10); if (*q == ',') q++; } } else return 2;
	}
	if (nthr < 1 || nthr > MAXT) return 2;
	if (!ncpus) { cpu_set_t m; sched_getaffinity(0, sizeof m, &m); for (int i = 0; i < 64; i++) if (CPU_ISSET(i, &m)) cpus[ncpus++] = i; }
	if (!strcmp(mode, "bench") && ncpus < 4) return 2;
	pin(0, -1);
	{ const uint64_t a = now(), b = tsc(); usleep(50000); tpn = (double)(tsc() - b) / (double)(now() - a); }
	cfg.spin_ns = (uint32_t)spin_ns; cfg.stub_spin_ns = (uint32_t)sspin_ns;
	int mfd = memfd_create("physmem", MFD_CLOEXEC); if (mfd < 0 || ftruncate(mfd, PHYS_SIZE)) return 2;
	uint8_t *pm = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0); if (pm == MAP_FAILED) return 2;
	int f = open(BLOB, O_RDONLY); if (f < 0 || read(f, pm, PG) <= 0) { perror(BLOB); return 2; }
	uint8_t *sp = pm + PG;
	for (int i = 0; i < 4; i++) {
		uint8_t *p = sp + 64 * i + (i == 2 ? PG - 10 - 128 : 0); const uint64_t va = SITE_VA + (uint64_t)(p - sp);   /* site 2 ends at the page's last byte but one */
		site_va[i] = va;
		if (i & 1) { memcpy(p, "\x49\x89\xca\xb8", 4); memcpy(p + 4, &site_nr[i], 4); } else { p[0] = 0xb8; memcpy(p + 1, &site_nr[i], 4); memcpy(p + 5, "\x49\x89\xca", 3); }
		p[8] = 0x0f; p[9] = 0x05; if (i != 2) p[10] = 0xc3; else { sp[PG] = 0xc3; }
		site_sysc[i] = va + 8; site_first[i] = va + (i & 1 ? 3 : 0);
	}
	ops.version = UM_HOSTOPS_VERSION; ops.size = sizeof ops;
	if (um_skas_install(&ops, mfd, &cfg)) { fprintf(stderr, "install\n"); return 2; }
	if (rw_on) {
		static const uint8_t r10set[4] = { 0, 1, 0, 1 };
		if (um_skas_sysrw_build(pm + 3 * PG, PG, TRAMP_VA, site_sysc, site_nr, r10set, 4)) { fprintf(stderr, "sysrw_build\n"); return 2; }
		for (int i = 0; i < 4; i++) {
			uint8_t *p = sp + (site_first[i] - SITE_VA); const int32_t d = (int32_t)((int64_t)(TRAMP_VA + 32 * (uint64_t)(i + 1)) - (int64_t)(site_first[i] + 5));
			p[0] = 0xe9; memcpy(p + 1, &d, 4);
		}
	}
	int64_t r = ops.as_create(&as);
	r |= ops.as_map(as, TEXT_VA, PHYS_BASE, PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, SITE_VA, PHYS_BASE + PG, 2 * PG, UM_PROT_READ | UM_PROT_EXEC);
	r |= ops.as_map(as, TRAMP_VA, PHYS_BASE + 3 * PG, PG, UM_PROT_READ | UM_PROT_EXEC);
	for (int i = 0; i < nthr; i++) {
		T[i].id = i; T[i].a = (struct area *)(pm + (16 + (uint64_t)i) * PG);
		r |= ops.as_map(as, AREA_VA + (uint64_t)i * PG, PHYS_BASE + (16 + (uint64_t)i) * PG, PG, UM_PROT_READ | UM_PROT_WRITE);
		r |= ops.as_map(as, STACK_VA + (uint64_t)i * 0x10000, PHYS_BASE + (64 + 8 * (uint64_t)i) * PG, 8 * PG, UM_PROT_READ | UM_PROT_WRITE);
		r |= ops.uthread_create(as, &T[i].t);
		if (!r) T[i].tid = um_skas_uthread_tid(T[i].t);
	}
	if (r) { fprintf(stderr, "setup %lld\n", (long long)r); return 2; }
	if (!strcmp(mode, "reuse")) return reuse();
	if (!strcmp(mode, "forge")) { uint64_t e; memcpy(&e, pm + 3 * PG, 8); return rw_on ? forge(e) : 2; }
	const int st = !strcmp(mode, "storm");
	pid_t hp[64];
	for (int i = 0; i < hogs && i < 64; i++) if ((hp[i] = fork()) == 0) { prctl(PR_SET_PDEATHSIG, SIGKILL); for (;;) __builtin_ia32_pause(); }
	const uint64_t t0 = now();
	for (int i = 0; i < nthr; i++) pthread_create(&T[i].p, NULL, st ? storm : bench, &T[i]);
	atomic_store(&go, 1);
	if (!st) { usleep((useconds_t)(run_ms * 1000)); atomic_store(&stop, 1); }
	struct thr S; memset(&S, 0, sizeof S); double rate = 0;
	for (int i = 0; i < nthr; i++) {
		pthread_join(T[i].p, NULL);
		S.n += T[i].n; S.kicks += T[i].kicks; S.intr += T[i].intr; S.slow += T[i].slow; S.restart += T[i].restart; S.hangs += T[i].hangs; S.fail += T[i].fail;
		S.calls += T[i].calls; S.vcpu_ns += T[i].vcpu_ns; S.stub_ns += T[i].stub_ns; for (int k = 0; k < 1024; k++) S.h[k] += T[i].h[k];
		if (T[i].wall_ns) rate += (double)T[i].calls / (double)T[i].wall_ns * 1e6;
	}
	for (int i = 0; i < hogs && i < 64; i++) { kill(hp[i], SIGKILL); waitpid(hp[i], NULL, 0); }
	if (st) printf("storm %s rewrite=%d threads %d spin %lu/%lu: %lu calls, %lu restarts, %lu new states, %lu kicks (%lu interrupts), %lu hangs ended by a kick, %.1f s, failures %lu\n", S.fail ? "FAILED" : "ok",
		rw_on, nthr, (unsigned long)spin_ns, (unsigned long)sspin_ns, (unsigned long)S.n, (unsigned long)S.restart, (unsigned long)S.slow, (unsigned long)S.kicks, (unsigned long)S.intr, (unsigned long)S.hangs, (double)(now() - t0) / 1e9, (unsigned long)S.fail);
	else if (S.calls) printf("bench,%d,%s,%d,%lu,%lu,%lu,%lu,%d,%.1f,%.3f,%.3f,%.3f,%.3f,%.3f,%lu\n", rw_on, place, nthr, (unsigned long)spin_ns, (unsigned long)sspin_ns, (unsigned long)work_ns, (unsigned long)user_ns, hogs,
		rate, (double)S.vcpu_ns / (double)S.calls / 1e3, (double)S.stub_ns / (double)S.calls / 1e3, pct(S.h, .5), pct(S.h, .99), pct(S.h, .999), (unsigned long)S.fail);
	if (st && getenv("XNU_UM_SYSRW")) {
		extern void um_skas_sysrw_counts(uint64_t c[5]);
		uint64_t c[5]; um_skas_sysrw_counts(c);
		const int ok = c[1] > ncalls / 100 && c[3] && c[4] * 100 < c[3];
		printf("%s: new states %lu without a frame, %lu with one; vector state fetched %lu, by a frame %lu\n", ok ? "fast paths used" : "FAST PATHS NOT USED",
		       (unsigned long)c[1], (unsigned long)c[2], (unsigned long)c[3], (unsigned long)c[4]);
	}
	if (st) printf("  vector state fetched %lu times, %lu states of a smaller size\n", (unsigned long)atomic_load(&nsync), (unsigned long)atomic_load(&nshort));
	if (st) printf("  new vector states %lu, runs continued with \"keep\" after an interrupt %lu\n", (unsigned long)atomic_load(&nvec), (unsigned long)atomic_load(&nkeep));
	bad = S.fail != 0;
	ops.as_destroy(as);
	return bad;
}
