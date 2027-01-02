/*
 * xnu-um arm64: user runs inside the server process (bring-up engine).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * User pages are mapped at their Darwin addresses (a64uva.h) from the guest RAM memfd. uthread_run() starts the
 * user code on the calling vCPU thread with a signal frame of its own (rt_sigreturn loads every register at once); the
 * next signal is the next event: SIGSEGV and the other fault signals, SIGSYS for svc, the interrupt kick for a pending
 * line.
 *   - Darwin's thread-specific data pointer lives in TPIDR_EL0 while user code runs, so every handler of the
 *     process goes through um_a64_sig (a64entry.S), which puts the host's thread pointer back first.
 *   - Asynchronous signals are blocked from the check for a pending line until the user code runs, and inside every
 *     handler: a kick is either seen by the check or arrives in user code, and the entry code is never interrupted half
 *     way.
 *   - svc: a seccomp filter on the vCPU thread turns every system call made below UM_KWIN_END or in [IP_END, UVA_TOP)
 *     into SIGSYS. Host code lies at IP_HOST, between the two, or above the top. Without the filter a user svc would be
 *     a Linux system call, so no filter = no user runs. XNU_UM_A64_TEST_NOSVC=1 lifts that for tests under qemu-aarch64
 *     user mode, whose user code has no svc.
 * User and kernel share one Linux address space here: no protection of the kernel from user code yet.
 *
 * Address spaces: each has a table of its pages; one of them at a time, g_cur, is the one mapped. The mapped one
 * changes only while no user code runs, and then every page of the user range goes; the new one's pages come back at
 * their first touch, from its table. So vCPUs run user code of the same address space side by side, those of another
 * wait their turn (in order of arrival) until the running ones come back for an interrupt, a fault or a system call.
 * That is right but slow: it is there to bring up XNU's side. The mode for real use gives each address space a Linux
 * process, as on x86_64.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include "runtime_int.h"
#include "a64inproc.h"
#include "a64text.h"
#include "a64uva.h"

#define DARWIN_EAGAIN 35
#define DARWIN_EBUSY 16
#define MAX_UT 4096u
#define TURN_NS 500000ull               /* an address space others wait for stays mapped this long */

struct a64_rec {
	uint32_t in_user, pad;          /* R_* offsets (a64inproc.h) */
	uint64_t host_tp, user_tp, host_sp;
	struct um_uregs *regs;
	struct um_uevent *ev;
};
_Static_assert(offsetof(struct a64_rec, in_user) == R_IN_USER && offsetof(struct a64_rec, host_tp) == R_HOST_TP &&
               offsetof(struct a64_rec, user_tp) == R_USER_TP && offsetof(struct a64_rec, host_sp) == R_HOST_SP,
               "a64_rec");
_Static_assert(offsetof(ucontext_t, uc_stack.ss_sp) == UC_SS_SP && offsetof(ucontext_t, uc_stack.ss_size) == UC_SS_SIZE,
    "ucontext");

struct a64_frame { siginfo_t info; ucontext_t uc; };    /* struct rt_sigframe */
struct a64_fp { uint32_t magic, size, fpsr, fpcr; __uint128_t v[32]; };
_Static_assert(sizeof(struct a64_frame) <= A64_FRAME_SIZE, "signal frame");

extern void um_a64_enter(struct a64_rec *rec, void *frame);
extern const char um_a64_leave[];
extern void um_a64_sig(int, siginfo_t *, void *);
int um_a64_user_signal(int sig, siginfo_t *si, ucontext_t *uc, struct a64_rec *r);
void *um_arch_uc_rec(void *uc, uint32_t magic);         /* arch.c */

void (*um_a64_prev[_NSIG])(int, siginfo_t *, void *);   /* the handlers um_a64_sig stands in front of */

static __thread struct a64_rec *t_rec;
static sigset_t g_async;                /* everything but the signals an instruction raises */
static int g_nosvc;

static const int g_sync[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGSYS };

/* ---------------- address spaces ---------------- */

#define MAX_AS 256u
struct ent { uint64_t pap, epoch; };    /* pa | UM_PROT_*; epoch: 0 = no page, g_epoch = mapped now, else not mapped */
#define E_PROT(e) ((uint32_t)((e)->pap & (GSIZE - 1)))
#define E_PA(e) ((e)->pap & ~(GSIZE - 1))
struct as { um_as_t h; uva_tab tab; }; /* of struct ent */
/* a user thread; tid: the vCPU thread running it */
struct ut { um_uthread_t h; struct as *as; struct ut *next; _Atomic int tid; _Atomic int kick; };

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_turn = PTHREAD_COND_INITIALIZER;
_Static_assert((UM_PROT_READ | UM_PROT_WRITE | UM_PROT_EXEC) == 7, "the low bits of struct ent");
static struct as g_asv[MAX_AS];
static uint64_t g_as_gen;
static struct as *g_cur;                /* the address space that is mapped */
static uint64_t g_epoch = 2;            /* counts changes of g_cur */
static uint32_t g_nuser;                /* vCPUs running user code of g_cur */
static uint64_t g_head, g_tail;         /* tickets of the vCPUs that wait for their turn */
static struct ut *g_runs;               /* the g_nuser user threads that run */
static uint64_t g_until;                /* CLOCK_MONOTONIC ns: from here on a waiting vCPU stops them */

static struct as *as_get(um_as_t h)
{
	struct as *a = &g_asv[h % MAX_AS];
	return h != 0 && a->h == h ? a : NULL;
}

static struct as *range_ok(um_as_t as, uint64_t va, uint64_t size)
{
	struct as *a = as_get(as);
	return a && !((va | size) & (GSIZE - 1)) && uva_ok(va, size) ? a : NULL;
}

static struct ent *ent_of(struct as *a, uint64_t va, int make) { return uva_ent(a->tab, va, sizeof(struct ent), make); }

static int prot_of(uint32_t p)
{
	return ((p & UM_PROT_READ) ? PROT_READ : 0) | ((p & UM_PROT_WRITE) ? PROT_WRITE : 0) |
	    ((p & UM_PROT_EXEC) ? PROT_EXEC : 0);
}

static int in_ram(uint64_t pa, uint64_t size)
{
	return pa >= um_physmem_base() && pa - um_physmem_base() <= um_physmem_size() &&
	    size <= um_physmem_size() - (pa - um_physmem_base());
}

static int in_dax(uint64_t pa, uint64_t size)
{
	uint64_t base, len;
	return um_dax_window(&base, &len) && pa >= base && pa - base <= len && size <= len - (pa - base);
}

/* a change of the mappings has begun and did not get to its end: the table and the process no longer agree, and the
   program may still see a page that the kernel gives to somebody else */
static void must(int64_t r, const char *what)
{
	char m[120];
	if (!r)
		return;
	snprintf(m, sizeof(m), "a64 user runs: %s failed: %lld", what, (long long)r);
	um_host_abort(m);
}

/* every page of [pa, pa + size) of the file window has a file */
static int file_there(uint64_t pa, uint64_t size)
{
	struct um_dax_ref x;
	for (uint64_t o = 0; o < size; o += x.len)
		if (um_dax_lookup_range(pa + o, size - o, &x, 1) == -1 || !x.len)
			return 0;
	return 1;
}

/* pages of the file window (mem/dax.c): the host file itself, one mapping per extent; never writable. With execute, a
   page that has a changed copy (a64text.c) shows the copy: every way to an executable mapping comes through here. */
static int64_t map_file(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	if (prot & UM_PROT_WRITE)
		return um_err(EACCES);
	while (size) {
		struct um_dax_ref x;
		if (um_dax_lookup_range(pa, size, &x, 1) == -1 || !x.len)
			return -UM_DARWIN_EINVAL;
		int fd = x.fd;
		uint64_t off = x.foff, n = x.len;
		if (prot & UM_PROT_EXEC)
			n = um_a64_text_run(pa, n, &fd, &off);
		if (mmap((void *)(uintptr_t)va, n, prot_of(prot), MAP_SHARED | MAP_FIXED, fd, (off_t)off) == MAP_FAILED)
			return um_err(errno);
		va += n;
		pa += n;
		size -= n;
	}
	return 0;
}

/* the slide window (mem/mem.c): shared cache pages whose pointers the kernel has moved. They lie in the memory file
   behind RAM, at an offset of their own, and every program that uses the cache sees the same page: never writable, XNU
   copies it first. */
static int in_slide(uint64_t pa, uint64_t size) { return um_slide_pa_in_window(pa, size); }

static uint64_t mem_off(uint64_t pa)
{
	uint64_t base, len, off;
	return um_slide_window(&base, &len, &off) && in_slide(pa, GSIZE) ? off + (pa - base) : um_phys_fdoff(pa);
}

/* host mappings of the user range; g_lock held */
static int64_t map_pages(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	const int slide = in_slide(pa, size);
	if (slide && (prot & UM_PROT_WRITE))
		return um_err(EACCES);
	if (!slide && !in_ram(pa, size))
		return map_file(va, pa, size, prot);
	for (uint64_t n; size; va += n, pa += n, size -= n) {
		int fd = um_physmem_fd();
		uint64_t off = mem_off(pa);
		n = prot & UM_PROT_EXEC ? um_a64_text_run(pa, size, &fd, &off) : size;
		if (mmap((void *)(uintptr_t)va, n, prot_of(prot), MAP_SHARED | MAP_FIXED, fd, (off_t)off) == MAP_FAILED)
			return um_err(errno);
	}
	return 0;
}

static int64_t map_none(uint64_t va, uint64_t size)
{
	void *p = mmap((void *)(uintptr_t)va, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
	return p == MAP_FAILED ? um_err(errno) : 0;
}

/* every user page goes */
static int64_t map_none_all(void)
{
	int64_t r = 0;
	for (int i = 0; i < 2 && r == 0; i++)
		r = map_none(uva_part[i].lo, uva_part[i].hi - uva_part[i].lo);
	return r;
}

static int64_t as_map(struct as *a, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	/* guest RAM, the file window and the slide window; the GPU window is not wired here yet */
	if ((pa & (GSIZE - 1)) || !(in_ram(pa, size) || in_dax(pa, size) || in_slide(pa, size)))
		return -UM_DARWIN_EINVAL;
	if ((prot & UM_PROT_WRITE) && !in_ram(pa, size))        /* now, not at the next change to this address space */
		return um_err(EACCES);
	if (in_dax(pa, size) && !file_there(pa, size))
		return -UM_DARWIN_EINVAL;
	for (uint64_t o = 0; o < size; o += GSIZE)
		if (!ent_of(a, va + o, 1))
			return -UM_DARWIN_ENOMEM;
	if (a == g_cur)
		must(map_pages(va, pa, size, prot), "a map");
	for (uint64_t o = 0; o < size; o += GSIZE)
		*ent_of(a, va + o, 0) = (struct ent){ (pa + o) | (prot & 7), a == g_cur ? g_epoch : g_epoch - 1 };
	return 0;
}

static int64_t as_unmap(struct as *a, uint64_t va, uint64_t size)
{
	for (uint64_t v = va; v < va + size;) {
		struct ent *e = ent_of(a, v, 0);
		if (e)
			e->epoch = 0;
		v = e ? v + GSIZE : uva_skip(a->tab, v);
	}
	if (a == g_cur)
		must(map_none(va, size), "an unmap");
	return 0;
}

/* pages that are not there stay so */
static int64_t as_protect(struct as *a, uint64_t va, uint64_t size, uint32_t prot)
{
	for (uint64_t v = va; v < va + size;) {
		struct ent *e = ent_of(a, v, 0);
		if (e && e->epoch) {
			const int file = !in_ram(E_PA(e), GSIZE);
			if (file && (prot & UM_PROT_WRITE))
				return um_err(EACCES);
			if (a == g_cur && e->epoch == g_epoch) {
				if (((E_PROT(e) ^ prot) & UM_PROT_EXEC) && (file || um_a64_text_has(E_PA(e)))) {
					/* original <-> changed copy */
					if (in_dax(E_PA(e), GSIZE) && !file_there(E_PA(e), GSIZE))
						return um_err(EACCES);
					must(map_pages(v, E_PA(e), GSIZE, prot), "a protect");
				} else if (mprotect((void *)(uintptr_t)v, GSIZE, prot_of(prot))) {
					must(um_err(errno), "a protect");
				}
			}
			e->pap = E_PA(e) | (prot & 7);
		}
		v = e ? v + GSIZE : uva_skip(a->tab, v);
	}
	return 0;
}

static int64_t as_op(um_as_t as, const struct um_as_op *o)
{
	struct as *a = range_ok(as, o->va, o->size);
	/* Below 4 GiB nothing is mapped on the host: every arm64 program has a zero page of 4 GiB. XNU itself has one page
	   there, the arguments of the first exec, which only its own copies touch, and those use the physical page. */
	if (as_get(as) && o->size && !((o->va | o->size) & (GSIZE - 1)) && o->va < UVA_LO && o->size <= UVA_LO - o->va)
		return 0;
	if (!a)
		return -UM_DARWIN_EINVAL;
	switch (o->op & UM_AS_OP_MASK) {
	case 1: return as_map(a, o->va, o->pa, o->size, o->prot);
	case 2: return as_unmap(a, o->va, o->size);
	case 3: return as_protect(a, o->va, o->size, o->prot);
	default: return -UM_DARWIN_EINVAL;
	}
}

static int64_t as_batch(um_as_t as, const struct um_as_op *o, uint32_t n)
{
	int64_t r = 0;
	pthread_mutex_lock(&g_lock);
	for (uint32_t i = 0; i < n && r == 0; i++)
		r = as_op(as, &o[i]);
	pthread_mutex_unlock(&g_lock);
	return r;
}

static int64_t op_map(um_as_t as, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	const struct um_as_op o = { .op = 1, .va = va, .pa = pa, .size = size, .prot = prot };
	return as_batch(as, &o, 1);
}

static int64_t op_unmap(um_as_t as, uint64_t va, uint64_t size)
{
	const struct um_as_op o = { .op = 2, .va = va, .size = size };
	return as_batch(as, &o, 1);
}

static int64_t op_protect(um_as_t as, uint64_t va, uint64_t size, uint32_t prot)
{
	const struct um_as_op o = { .op = 3, .va = va, .size = size, .prot = prot };
	return as_batch(as, &o, 1);
}

static uint64_t mono_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/* First in the queue, and another address space is mapped and runs: wait; when its time is over, end its runs with the
   signal of a kick (UM_UEV_INTERRUPT: XNU looks for work and lets the thread go on, behind those who wait). A signal
   can come too early for a run that is just starting, so this repeats until all have ended. g_lock held: none of them
   can leave the list meanwhile. */
static void turn_wait_runs(void)
{
	const struct timespec t = { .tv_sec = (time_t)(g_until / 1000000000u), .tv_nsec = (long)(g_until % 1000000000u) };
	if (pthread_cond_clockwait(&g_turn, &g_lock, CLOCK_MONOTONIC, &t) != ETIMEDOUT || g_nuser == 0)
		return;
	for (const struct ut *u = g_runs; u; u = u->next)
		syscall(SYS_tgkill, getpid(), atomic_load(&u->tid), um_sig_irq());
	g_until = mono_ns() + TURN_NS;
}

/* wait until the address space of u may be the mapped one, make it that, and count u as running */
static void turn_take(struct ut *u)
{
	struct as *a = u->as;
	pthread_mutex_lock(&g_lock);
	if (g_cur != a || g_head != g_tail) {
		const uint64_t t = g_tail++;
		while (g_head != t || (g_cur != a && g_nuser)) {
			if (g_head != t)
				pthread_cond_wait(&g_turn, &g_lock);
			else
				turn_wait_runs();
		}
		if (g_cur != a) {
			must(map_none_all(), "a change of the address space");
			g_cur = a;
			g_epoch++;
			g_until = mono_ns() + TURN_NS;
		}
		g_head++;
		pthread_cond_broadcast(&g_turn);
	}
	g_nuser++;
	u->next = g_runs;
	g_runs = u;
	pthread_mutex_unlock(&g_lock);
}

static void turn_end(struct ut *u)
{
	struct ut **p = &g_runs;
	pthread_mutex_lock(&g_lock);
	while (*p != u)
		p = &(*p)->next;
	*p = u->next;
	if (--g_nuser == 0 && g_head != g_tail)
		pthread_cond_broadcast(&g_turn);
	pthread_mutex_unlock(&g_lock);
}

/* a fault of user code at va. F_FILLED: the page is in the table and was not mapped since the last change of g_cur; it
   is now */
enum { F_ABSENT, F_PRESENT, F_FILLED };
static int fill(uint64_t va)
{
	int r = F_ABSENT;
	if (!uva_ok(va, 1))
		return F_ABSENT;
	pthread_mutex_lock(&g_lock);
	struct ent *e = ent_of(g_cur, va, 0);
	if (e && e->epoch == g_epoch)
		r = F_PRESENT;
	else if (e && e->epoch) {
		if (map_pages(va & ~(GSIZE - 1), E_PA(e), GSIZE, E_PROT(e)))
			um_host_abort("a64 user runs: cannot map a user page");
		e->epoch = g_epoch;
		r = F_FILLED;
	}
	pthread_mutex_unlock(&g_lock);
	return r;
}

/* a signal nobody handles, or SIGSYS from kernel code: not a user event */
static void unhandled(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si;
	um_arch_dump(uc);
	um_host_abort("a64 user runs: unexpected signal outside user code");
}

/* put um_a64_sig in front of every handler; the ones installed at boot are all in place at the first as_create */
static int wrap_signals(void)
{
	static int done;
	if (done)
		return 0;
	sigfillset(&g_async);
	for (unsigned i = 0; i < sizeof(g_sync) / sizeof(g_sync[0]); i++)
		sigdelset(&g_async, g_sync[i]);
	for (int s = 1; s < _NSIG; s++) {
		struct sigaction a;
		if (sigaction(s, NULL, &a))
			continue;               /* the C library's own */
		const int sync = !sigismember(&g_async, s);
		if (a.sa_handler == SIG_DFL || a.sa_handler == SIG_IGN) {
			if (!sync)
				continue;       /* no code of ours runs */
			a.sa_sigaction = unhandled;
			a.sa_flags = s == SIGSYS ? SA_RESTART : 0;      /* install_filter */
		}
		um_a64_prev[s] = a.sa_sigaction;
		a.sa_sigaction = um_a64_sig;
		a.sa_flags |= SA_SIGINFO | SA_ONSTACK | (sync ? SA_NODEFER : 0);
		a.sa_mask = g_async;
		if (sigaction(s, &a, NULL))
			return errno;
	}
	done = 1;
	return 0;
}

static int64_t as_create(um_as_t *out)
{
	static int reserved;
	int64_t r = -DARWIN_EAGAIN;
	pthread_mutex_lock(&g_lock);
	if (!reserved) {
		int e = wrap_signals(), n = 0;
		for (; !e && n < 2; n++) {      /* fails if anything lies there */
			void *const at = (void *)(uintptr_t)uva_part[n].lo;
			const size_t len = uva_part[n].hi - uva_part[n].lo;
			void *p = mmap(at, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
			if (p == at)
				continue;
			e = p == MAP_FAILED ? errno : EEXIST;
			if (p != MAP_FAILED)
				munmap(p, len);
			break;
		}
		reserved = !e;
		if (e) {
			um_log("a64 user runs: cannot reserve the user range: %s", strerror(e));
			while (n-- > 0)
				munmap((void *)(uintptr_t)uva_part[n].lo, uva_part[n].hi - uva_part[n].lo);
		}
	}
	for (unsigned i = 1; reserved && r && i < MAX_AS; i++) {
		struct as *a = &g_asv[i];
		if (a->h)
			continue;
		a->tab = uva_tab_new();
		if (!a->tab)
			break;
		*out = a->h = ++g_as_gen * MAX_AS + i;
		r = 0;
	}
	pthread_mutex_unlock(&g_lock);
	return r;
}

static int64_t as_destroy(um_as_t as)
{
	int64_t r = 0;
	pthread_mutex_lock(&g_lock);
	struct as *a = as_get(as);
	if (!a)
		r = -UM_DARWIN_EINVAL;
	else if (a == g_cur && g_nuser)
		r = -DARWIN_EBUSY;
	else {
		if (a == g_cur) {
			must(map_none_all(), "the end of an address space");
			g_cur = NULL;
			g_epoch++;
		}
		uva_tab_free(a->tab);
		*a = (struct as){ 0 };
	}
	pthread_mutex_unlock(&g_lock);
	return r;
}

/* ---------------- user threads ---------------- */

static struct ut g_ut[MAX_UT];
static uint64_t g_ut_gen;

static struct ut *ut_get(um_uthread_t h)
{
	struct ut *u = &g_ut[h % MAX_UT];
	return h != 0 && u->h == h ? u : NULL;
}

static int64_t uthread_create(um_as_t as, um_uthread_t *out)
{
	int64_t r = -DARWIN_EAGAIN;
	pthread_mutex_lock(&g_lock);
	struct as *a = as_get(as);
	if (!a)
		r = -UM_DARWIN_EINVAL;
	else
		for (uint64_t i = 1; i < MAX_UT; i++)
			if (g_ut[i].h == 0) {
				g_ut[i].as = a;
				atomic_store(&g_ut[i].kick, 0);
				atomic_store(&g_ut[i].tid, 0);
				*out = g_ut[i].h = ++g_ut_gen * MAX_UT + i;
				r = 0;
				break;
			}
	pthread_mutex_unlock(&g_lock);
	return r;
}

static int64_t uthread_destroy(um_uthread_t h)
{
	pthread_mutex_lock(&g_lock);
	struct ut *u = ut_get(h);
	const int64_t r = !u ? -UM_DARWIN_EINVAL : atomic_load(&u->tid) ? -DARWIN_EBUSY : 0;
	if (r == 0)
		u->h = 0;
	pthread_mutex_unlock(&g_lock);
	return r;
}

static void uthread_kick(um_uthread_t h)
{
	struct ut *u = ut_get(h);
	if (!u)
		return;
	atomic_store(&u->kick, 1);
	const int tid = atomic_load(&u->tid);
	if (tid)
		syscall(SYS_tgkill, getpid(), tid, um_sig_irq());
}

/*
 * svc below UM_KWIN_END or in the upper user part -> SIGSYS. When Linux then delivers the signal it takes an x0 whose
 * low half is -512..-516 for its own "restart this call": it moves the pc back, and for -514 and -516 (the others are
 * spared by SA_RESTART) it also writes
 * -EINTR over x0. So for these two the filter passes on what is lost, in the 16 bits it has: bit 15 = -516, bits 0-14 =
 * the upper half of x0, X0_ONES for all ones. That is exact for every user address and every 32-bit value,
 * sign-extended or not.
 * X0_KEPT: x0 is untouched. X0_LOST: an upper half that does not fit; the process is ended rather than run on with a
 * guess.
 */
#define X0_ONES 0x7fffu
#define X0_KEPT 0x7ffeu
#define X0_LOST 0xfffeu
static int install_filter(void)
{
	struct sock_filter f[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(UVA_TOP >> 32), 3, 0),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(IP_END >> 32), 3, 0),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(UM_KWIN_END >> 32), 1, 0),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(UVA_LO >> 32), 1, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0])),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)-514, 2, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)-516, 6, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | X0_KEPT),
		/* -514 */
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0]) + 4),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0xffffffffu, 9, 0),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, X0_KEPT, 9, 0),
		BPF_STMT(BPF_ALU | BPF_OR | BPF_K, SECCOMP_RET_TRAP),
		BPF_STMT(BPF_RET | BPF_A, 0),
		/* -516 */
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0]) + 4),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0xffffffffu, 3, 0),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, X0_KEPT, 4, 0),
		BPF_STMT(BPF_ALU | BPF_OR | BPF_K, SECCOMP_RET_TRAP | 0x8000u),
		BPF_STMT(BPF_RET | BPF_A, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | 0x8000u | X0_ONES),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | X0_ONES),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | X0_LOST),
	};
	const struct sock_fprog p = { sizeof(f) / sizeof(f[0]), f };
	_Static_assert(((UM_KWIN_END | UVA_LO | IP_END | UVA_TOP) & 0xffffffff) == 0, "the filter compares high words");
	return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &p) ? errno : 0;
}

static struct a64_rec *thread_setup(void)
{
	if (t_rec)
		return t_rec;
	const size_t len = A64_FRAME_SIZE + A64_REC_SIZE + A64_ALT_SIZE;
	uint8_t *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED)
		return NULL;
	struct a64_rec *r = (struct a64_rec *)(void *)(m + A64_FRAME_SIZE);
	const stack_t s = { .ss_sp = (uint8_t *)r + A64_REC_SIZE, .ss_size = A64_ALT_SIZE };
	int e = g_nosvc ? 0 : install_filter();
	if (e)
		um_log("a64 user runs: no system call filter: %s", strerror(e));
	else if (sigaltstack(&s, NULL)) {
		e = errno;
		um_log("a64 user runs: sigaltstack: %s", strerror(e));
	}
	if (e) {
		munmap(m, len);
		return NULL;
	}
	r->host_tp = (uint64_t)(uintptr_t)__builtin_thread_pointer();
	return t_rec = r;
}

static int64_t uthread_run(um_uthread_t h, struct um_uregs *regs, struct um_uevent *ev)
{
	struct ut *u = ut_get(h);
	int none = 0;
	if (!u)
		return -UM_DARWIN_EINVAL;
	struct a64_rec *r = thread_setup();
	if (!r)
		return -UM_DARWIN_ENOMEM;
	if (!atomic_compare_exchange_strong(&u->tid, &none, (int)syscall(SYS_gettid)))
		return -DARWIN_EBUSY;
	turn_take(u);
	sigset_t old;
	pthread_sigmask(SIG_BLOCK, &g_async, &old);
	if (atomic_exchange(&u->kick, 0) || __atomic_load_n(&um_cpu_shared(um_cpu_self())->pending, __ATOMIC_SEQ_CST)) {
		ev->kind = UM_UEV_INTERRUPT;
		goto out;
	}
	struct a64_frame *f = (struct a64_frame *)(void *)((uint8_t *)r - A64_FRAME_SIZE);
	mcontext_t *m = &f->uc.uc_mcontext;
	memset(f, 0, offsetof(struct a64_frame, uc.uc_mcontext.__reserved) + sizeof(struct a64_fp) + 16);
	f->uc.uc_sigmask = old;
	f->uc.uc_stack.ss_sp = (uint8_t *)r + A64_REC_SIZE;
	f->uc.uc_stack.ss_size = A64_ALT_SIZE;
	memcpy(m->regs, regs->x, sizeof(regs->x));
	m->regs[29] = regs->fp;
	m->regs[30] = regs->lr;
	m->sp = regs->sp;
	m->pc = regs->pc;
	m->pstate = regs->cpsr;
	struct a64_fp *fp = (struct a64_fp *)(void *)m->__reserved;
	fp->magic = 0x46508001u;        /* FPSIMD_MAGIC; the zero record after it ends the list */
	fp->size = sizeof(*fp);
	fp->fpsr = regs->fpsr;
	fp->fpcr = regs->fpcr;
	memcpy(fp->v, regs->v, sizeof(fp->v));
	r->regs = regs;
	r->ev = ev;
	r->user_tp = regs->tpidrro_el0;
	um_a64_enter(r, f);
	if (ev->kind == UM_UEV_INTERRUPT)
		atomic_store(&u->kick, 0);      /* this is the kick's event; without this the next run would end at once too */
out:
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	turn_end(u);
	atomic_store(&u->tid, 0);
	return 0;
}

/*
 * A signal that hit user code; our thread pointer is back, asynchronous signals are blocked. 1 = go on with the user
 * code, 0 = the run is over: registers and event are stored, and the signal frame now returns to um_a64_leave.
 */
int um_a64_user_signal(int sig, siginfo_t *si, ucontext_t *uc, struct a64_rec *r)
{
	mcontext_t *m = &uc->uc_mcontext;
	struct um_uregs *g = r->regs;
	struct um_uevent *ev = r->ev;
	const int f = sig == SIGSEGV ? fill((uint64_t)(uintptr_t)si->si_addr) : F_PRESENT;

	if (f == F_FILLED)
		return 1;
	if (sigismember(&g_async, sig)) {
		um_a64_prev[sig](sig, si, uc);  /* the kick handler also has its own bookkeeping (cpu.c) */
		if (sig != um_sig_irq())
			return 1;
		ev->kind = UM_UEV_INTERRUPT;
	} else if (sig == SIGSYS) {
		const uint32_t d = (uint32_t)si->si_errno & 0xffff, up = d & 0x7fff;    /* install_filter */
		if (d != X0_KEPT && d != X0_LOST)
			m->regs[0] = (uint64_t)(up == X0_ONES ? 0xffffffffu : up) << 32 | (uint32_t)(d & 0x8000 ? -516 : -514);
		m->pc = (uint64_t)(uintptr_t)si->si_call_addr;
		ev->kind = UM_UEV_SYSCALL;
		if (d == X0_LOST) {
			um_log("a64 user runs: Linux overwrote x0 of a system call at %#llx and its value cannot be told: "
			       "ending the process",
			       (unsigned long long)m->pc - 4);
			ev->kind = UM_UEV_DEAD;
		}
		ev->imm16 = 0x80;       /* not read: another thread may take the page away; Darwin uses no other */
	} else {
		const uint64_t *esr = um_arch_uc_rec(uc, 0x45535201u);  /* ESR_MAGIC */
		ev->esr = esr ? esr[1] : 0;
		ev->addr = (uint64_t)(uintptr_t)si->si_addr;
		ev->host_signo = sig;
		ev->host_code = si->si_code;
		if (sig == SIGSEGV) {
			ev->kind = UM_UEV_FAULT;
			ev->access = um_arch_fault_access(uc, si);
			/* the empty parts of the user range are mapped without access: for Linux a permission fault, here a missing page */
			ev->not_present = f == F_ABSENT;
			if (ev->not_present && (ev->esr & 0x3c) == 0x0c)
				ev->esr = (ev->esr & ~0x3full) | 0x07;
		} else {
			ev->kind = UM_UEV_EXCEPTION;
			if (sig == SIGTRAP)
				ev->imm16 = a64_brk_number(m->pc);
		}
	}
	memcpy(g->x, m->regs, sizeof(g->x));
	g->fp = m->regs[29];
	g->lr = m->regs[30];
	g->sp = m->sp;
	g->pc = m->pc;
	g->cpsr = (uint32_t)m->pstate;
	g->tpidrro_el0 = r->user_tp;
	const struct a64_fp *fp = um_arch_uc_rec(uc, 0x46508001u);
	if (!fp)
		um_host_abort("a64 user runs: signal frame without vector registers");
	g->fpsr = fp->fpsr;
	g->fpcr = fp->fpcr;
	memcpy(g->v, fp->v, sizeof(g->v));

	m->sp = r->host_sp;
	m->pc = (uint64_t)(uintptr_t)um_a64_leave;
	m->pstate = 0;
	r->in_user = 0;
	return 0;
}

extern int um_ip_on;            /* inproc.h: guest processes, skas_arm64.c then */
static void a64_install(struct um_hostops *ops)
{
	if (um_ip_on)
		return;
	const char *t = getenv("XNU_UM_A64_TEST_NOSVC");
	g_nosvc = t && *t == '1';
	if (g_nosvc)
		um_log("a64 user runs: TEST MODE, user svc not trapped");
	ops->as_create = as_create;
	ops->as_destroy = as_destroy;
	ops->as_map = op_map;
	ops->as_unmap = op_unmap;
	ops->as_protect = op_protect;
	ops->as_batch = as_batch;
	ops->uthread_create = uthread_create;
	ops->uthread_destroy = uthread_destroy;
	ops->uthread_run = uthread_run;
	ops->uthread_kick = uthread_kick;
	um_a64_text_init(ops);
}
UM_HOST_MODULE(a64inproc, 100, a64_install);
