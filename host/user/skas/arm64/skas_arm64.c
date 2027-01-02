/*
 * xnu-um arm64: address spaces and user threads as guest processes (user/fast/inproc.c). The counterpart on x86_64 is
 * the "inproc" part of user/skas/x86_64/skas_x86_64.c.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * NO ISOLATION: a guest process has the kernel and this host mapped, and arm64 has no memory keys. User code can read
 * and write kernel memory, also by accident.
 *
 * Every address space is one Linux process; its user threads run on host threads that um_skas_ip_thread made in it. Map
 * operations are done by the caller when it runs in that process, else by the process's helper thread. The table of an
 * address space (ent) says which pages the kernel wants there; it and the order of operations are under as->lock. Lock
 * order: as->lock, then klk (inproc.c); as->lock, then the lock of dax.c or a64text.c.
 * An executable mapping of a file page shows its changed copy if there is one (a64text.c), every other mapping the
 * file. Guest RAM, the file window and the slide window are supported; the GPU and native windows, host-owned memory
 * and trim are not.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <linux/futex.h>
#include "iplk.h"
#include "um_falloc.h"
#include "runtime.h"
#include "runtime_int.h"
#include "inproc.h"
#include "inproc_arch.h"
#include "um/hostops_b.h"
#include "um_skas.h"
#include "a64text.h"
#include "a64uva.h"

#define E_PA(e) ((e) & ~(GSIZE - 1))
#define E_HERE 8u                       /* with UM_PROT_*, the low bits of an entry; 0 = no page */
#define DARWIN_EAGAIN 35
#define DARWIN_EBUSY 16
#define DARWIN_ENOTSUP 45
#define MAX_AS 4096u
#define MAX_UT 16384u
#define NBATCH 64u

struct call { uint64_t nr, a[6]; };
#define NR_THREAD (~0ull)
struct as {
	um_as_t h;
	uint64_t no;                    /* 1 = the first one made */
	struct ipp *ip;
	pthread_mutex_t lock;
	uva_tab tab;                    /* of uint64_t: E_PA, E_HERE */
	struct call c[NBATCH];          /* for the helper: c[0 .. n), then seq; it answers with rc and done */
	uint32_t n;
	int rc;
	_Atomic uint32_t seq, done;
	_Atomic uint32_t nrun, closed;  /* threads in uthread_run; no more of them */
	_Atomic uint32_t gone;          /* destroyed for the kernel; the process is still ending */
	struct as *next;                /* reaper */
};
struct ut {
	um_uthread_t h;
	struct as *as;
	_Atomic uint32_t kick;
	_Atomic int inrun;              /* in uthread_run */
	_Atomic int pid, tid;           /* where it ran last */
};
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;     /* the two tables */
static struct as *_Atomic g_as[MAX_AS];
static struct ut g_ut[MAX_UT];
static uint32_t g_as_at = 1, g_ut_at = 1;
static uint64_t g_gen;
static _Atomic uint64_t st_here, st_far, st_made, st_ended, st_ev[4], st_wait;

static long fut(_Atomic uint32_t *w, int op, uint32_t v) { return syscall(SYS_futex, w, op, v, NULL, NULL, 0); }

static struct as *as_get(um_as_t h)
{
	struct as *a = atomic_load(&g_as[h % MAX_AS]);
	return h && a && a->h == h && !atomic_load(&a->gone) ? a : NULL;
}
static struct ut *ut_get(um_uthread_t h)
{
	struct ut *u = &g_ut[h % MAX_UT];
	return h && __atomic_load_n(&u->h, __ATOMIC_ACQUIRE) == h ? u : NULL;
}

/* ---------------- operations in the process */
static int do_call(struct as *a, const struct call *c)
{
	if (c->nr == NR_THREAD)
		return um_ip_thread(a->ip, (void (*)(void *))(uintptr_t)c->a[0], (void *)(uintptr_t)c->a[1]);
	if (!uva_ok(c->a[0], c->a[1]))
		return EFAULT;                  /* never over the kernel or this host */
	return syscall((long)c->nr, c->a[0], c->a[1], c->a[2], c->a[3], c->a[4], c->a[5]) == -1 ? errno : 0;
}
static int do_calls(struct as *a, const struct call *c, uint32_t n)
{
	int e = 0;
	for (uint32_t i = 0; i < n && !e; i++)
		e = do_call(a, &c[i]);
	return e;
}
/* a->c[0 .. n) in the process of a; a->lock held. 0 or a Linux errno */
static int run_calls(struct as *a, uint32_t n)
{
	if (um_ip_self == a->ip) {
		atomic_fetch_add_explicit(&st_here, 1, memory_order_relaxed);
		return do_calls(a, a->c, n);
	}
	atomic_fetch_add_explicit(&st_far, 1, memory_order_relaxed);
	a->n = n;
	const uint32_t s = atomic_load(&a->seq) + 1;
	atomic_store(&a->seq, s);
	um_ip_bell(a->ip);
	for (uint32_t d; (d = atomic_load(&a->done)) != s;)
		fut(&a->done, FUTEX_WAIT, d);
	return a->rc;
}
/* the first thread of a guest process */
static void helper(void *v)
{
	struct as *a = v;
	uint32_t last = 0;
	for (;;) {
		const uint32_t b = um_ip_bell_seq(a->ip);
		if (um_ip_asked(a->ip))         /* the address space is over; the process is cleaned for the next one */
			return;
		um_ip_serve(a->ip);
		const uint32_t s = atomic_load(&a->seq);
		if (s == last) {
			um_ip_wait_bell(a->ip, b);
			continue;
		}
		a->rc = do_calls(a, a->c, a->n);
		last = s;
		atomic_store(&a->done, s);
		fut(&a->done, FUTEX_WAKE, INT32_MAX);
	}
}

/* ---------------- maps */
struct plan { struct as *a; uint32_t n; };
static void flush(struct plan *p)
{
	const int e = p->n ? run_calls(p->a, p->n) : 0;
	p->n = 0;
	if (e) {                                /* the table and the process no longer agree */
		char m[120];
		snprintf(m, sizeof(m), "arm64 guest process %d: a map operation failed: %s", um_ip_pid(p->a->ip), strerror(e));
		um_host_abort(m);
	}
}
static void add(struct plan *p, long nr, uint64_t va, uint64_t size, uint64_t pr, uint64_t fl, int fd, uint64_t off)
{
	p->a->c[p->n++] = (struct call){ (uint64_t)nr, { va, size, pr, fl, (uint64_t)(int64_t)fd, off } };
	if (p->n == NBATCH)
		flush(p);
}
static uint64_t *ent_of(struct as *a, uint64_t va, int make) { return uva_ent(a->tab, va, sizeof(uint64_t), make); }
static uint64_t prot_of(uint64_t p)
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
/* the slide window (mem/mem.c): shared cache pages whose pointers the kernel has moved. They lie in the memory file
   behind RAM, at an offset of their own, and every program that uses the cache sees the same page: never writable, XNU
   copies it first. */
static int in_slide(uint64_t pa, uint64_t size) { return um_slide_pa_in_window(pa, size); }
static uint64_t mem_off(uint64_t pa)
{
	uint64_t base, len, off;
	return um_slide_window(&base, &len, &off) && in_slide(pa, GSIZE) ? off + (pa - base) : um_phys_fdoff(pa);
}
/* host mappings of [pa, pa + size) at va; every page is in guest RAM, in the slide window or in a file extent */
static void show(struct plan *p, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	const int mem = in_ram(pa, size) || in_slide(pa, size);
	while (size) {
		struct um_dax_ref x;
		uint64_t n = size, off;
		int fd;
		if (mem) {
			off = mem_off(pa);
			fd = um_physmem_fd();
		} else {
			if (um_dax_lookup_range(pa, size, &x, 1) == -1)
				um_host_abort("arm64 guest process: a file extent went away while it was mapped");
			fd = x.fd;
			off = x.foff;
			n = x.len;
		}
		if (n > size)
			n = size;
		if (prot & UM_PROT_EXEC)
			n = um_a64_text_run(pa, n, &fd, &off);
		add(p, SYS_mmap, va, n, prot_of(prot), MAP_SHARED | MAP_FIXED, fd, off);
		va += n;
		pa += n;
		size -= n;
	}
}
static int64_t as_map(struct plan *p, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	const int ram = in_ram(pa, size), file = in_dax(pa, size);
	if ((pa & (GSIZE - 1)) || !(ram || file || in_slide(pa, size)))
		return -UM_DARWIN_EINVAL;
	if (!ram && (prot & UM_PROT_WRITE))
		return um_err(EACCES);
	struct um_dax_ref x;
	/* before anything changes: the window has a file everywhere
	   here */
	for (uint64_t o = 0; file && o < size; o += x.len)
		if (um_dax_lookup_range(pa + o, size - o, &x, 1) == -1)
			return -UM_DARWIN_EINVAL;
	for (uint64_t o = 0; o < size; o += GSIZE)
		if (!ent_of(p->a, va + o, 1))
			return -UM_DARWIN_ENOMEM;
	for (uint64_t o = 0; o < size; o += GSIZE)
		*ent_of(p->a, va + o, 0) = (pa + o) | (prot & 7) | E_HERE;
	show(p, va, pa, size, prot);
	return 0;
}
static void as_unmap(struct plan *p, uint64_t va, uint64_t size)
{
	for (uint64_t v = va; v < va + size;) {
		uint64_t *e = ent_of(p->a, v, 0);
		if (e)
			*e = 0;
		v = e ? v + GSIZE : uva_skip(p->a->tab, v);
	}
	add(p, SYS_munmap, va, size, 0, 0, 0, 0);
}
/* pages that are not there stay so. A file page that becomes executable, or stops being so, is mapped again: the two
   kinds of mapping can show different pages. */
static int64_t as_protect(struct plan *p, uint64_t va, uint64_t size, uint32_t prot)
{
	uint64_t s = 0;                         /* start of a run of pages that only change their rights */
	for (uint64_t v = va; v < va + size;) {
		uint64_t *e = ent_of(p->a, v, 0);
		const int c = e && *e && (*e & 7) != (prot & 7);
		if (c && (prot & UM_PROT_WRITE) && !in_ram(E_PA(*e), GSIZE)) {
			if (s)
				add(p, SYS_mprotect, s, v - s, prot_of(prot), 0, 0, 0);
			return um_err(EACCES);
		}
		const int again = c && ((*e ^ prot) & UM_PROT_EXEC) && (!in_ram(E_PA(*e), GSIZE) || um_a64_text_has(E_PA(*e)));
		struct um_dax_ref x;
		/* before this page changes: show() needs its file */
		if (again && in_dax(E_PA(*e), GSIZE) && um_dax_lookup_range(E_PA(*e), GSIZE, &x, 1) == -1) {
			if (s)
				add(p, SYS_mprotect, s, v - s, prot_of(prot), 0, 0, 0);
			return um_err(EACCES);
		}
		if (c)
			*e = E_PA(*e) | (prot & 7) | E_HERE;
		if (again)
			show(p, v, E_PA(*e), GSIZE, prot);
		if (c && !again) {
			s = s ? s : v;
		} else if (s) {
			add(p, SYS_mprotect, s, v - s, prot_of(prot), 0, 0, 0);
			s = 0;
		}
		v = e ? v + GSIZE : uva_skip(p->a->tab, v);
	}
	if (s)
		add(p, SYS_mprotect, s, va + size - s, prot_of(prot), 0, 0, 0);
	return 0;
}
static int64_t as_batch(um_as_t h, const struct um_as_op *o, uint32_t n)
{
	struct as *a = as_get(h);
	int64_t r = 0;
	if (!a)
		return -UM_DARWIN_EINVAL;
	/* o may lie in kernel memory this process has not mapped yet: such a fault takes klk, after as->lock */
	pthread_mutex_lock(&a->lock);
	struct plan p = { a, 0 };
	for (uint32_t i = 0; i < n && r == 0; i++) {
		struct um_as_op x = o[i];
		if (!x.size || ((x.va | x.size) & (GSIZE - 1))) {
			r = -UM_DARWIN_EINVAL;
			break;
		}
		/* below 4 GiB XNU has the arguments of the first exec only, and uses the physical page: that part is left out */
		if (x.va < UVA_LO) {
			const uint64_t d = UVA_LO - x.va;
			if (x.size <= d)
				continue;
			x.va += d;
			x.pa += d;
			x.size -= d;
		}
		if (!uva_ok(x.va, x.size)) {
			r = -UM_DARWIN_EINVAL;
			break;
		}
		if ((x.op & UM_AS_OP_MASK) == 1)
			r = as_map(&p, x.va, x.pa, x.size, x.prot);
		else if ((x.op & UM_AS_OP_MASK) == 2)
			as_unmap(&p, x.va, x.size);
		else if ((x.op & UM_AS_OP_MASK) == 3)
			r = as_protect(&p, x.va, x.size, x.prot);
		else
			r = -UM_DARWIN_EINVAL;
	}
	flush(&p);
	pthread_mutex_unlock(&a->lock);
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

/* ---------------- make and end. Two threads of the server: Linux lets only the parent make and wait for the
   processes */
static struct { pthread_mutex_t lk; pthread_cond_t cv, back; struct as *want; long pid; int busy, ready; } SP =
	{ .lk = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .back = PTHREAD_COND_INITIALIZER };
static struct { pthread_mutex_t lk; pthread_cond_t cv; struct as *head; } RP =
    { .lk = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static void *spawner(void *v)
{
	(void)v;
	pthread_mutex_lock(&SP.lk);
	for (;;) {
		while (!SP.want)
			pthread_cond_wait(&SP.cv, &SP.lk);
		struct as *a = SP.want;
		SP.want = NULL;
		pthread_mutex_unlock(&SP.lk);
		const long pid = um_ip_spawn(a->ip, helper, a);
		pthread_mutex_lock(&SP.lk);
		SP.pid = pid;
		SP.ready = 1;
		pthread_cond_broadcast(&SP.back);
	}
	return NULL;
}
static long spawn(struct as *a)
{
	pthread_mutex_lock(&SP.lk);
	while (SP.busy)
		pthread_cond_wait(&SP.back, &SP.lk);
	SP.busy = 1;
	SP.ready = 0;
	SP.want = a;
	pthread_cond_signal(&SP.cv);
	while (!SP.ready)
		pthread_cond_wait(&SP.back, &SP.lk);
	const long pid = SP.pid;
	SP.busy = 0;
	pthread_cond_broadcast(&SP.back);
	pthread_mutex_unlock(&SP.lk);
	return pid;
}
static void as_free(struct as *a)
{
	uva_tab_free(a->tab);
	pthread_mutex_destroy(&a->lock);
	free(a);
}
static void reap(struct as *a)                  /* only a thread of the server can wait for a process */
{
	pthread_mutex_lock(&RP.lk);
	a->next = RP.head;
	RP.head = a;
	pthread_cond_signal(&RP.cv);
	pthread_mutex_unlock(&RP.lk);
}
static void *reaper(void *v)
{
	(void)v;
	for (;;) {
		pthread_mutex_lock(&RP.lk);
		while (!RP.head)
			pthread_cond_wait(&RP.cv, &RP.lk);
		struct as *a = RP.head;
		RP.head = a->next;
		pthread_mutex_unlock(&RP.lk);
		um_ip_finish(a->ip);            /* waits until no thread of it is in the kernel */
		um_ip_reuse_drain();
		if (a->h)
			atomic_store(&g_as[a->h % MAX_AS], NULL);
		as_free(a);
		atomic_fetch_add(&st_ended, 1);
	}
	return NULL;
}

int64_t um_skas_ip_as_create(um_as_t *out) { return um_skas_ip_as_create2(out, 0); }
int64_t um_skas_ip_as_create2(um_as_t *out, uint32_t flags)
{
	um_ip_reuse_set((flags & UM_IP_AS_REUSE) != 0);
	struct as *a = calloc(1, sizeof(*a));
	if (!a || !(a->tab = uva_tab_new())) {
		free(a);
		return -UM_DARWIN_ENOMEM;
	}
	pthread_mutex_init(&a->lock, NULL);
	a->ip = um_ip_new(a, !(flags & UM_IP_AS_REUSE) || (flags & UM_IP_AS_FRESH));
	if (!a->ip) {
		as_free(a);
		return -DARWIN_EAGAIN;
	}
	const long pid = spawn(a);
	if (pid < 0) {                          /* um_ip_spawn has given the process slot back */
		um_log("arm64 guest process: cannot make one: %s", strerror((int)-pid));
		as_free(a);
		return um_err((int)-pid);
	}
	pthread_mutex_lock(&a->lock);
	(void)run_calls(a, 0);                  /* returns once the process has its address space ready */
	pthread_mutex_unlock(&a->lock);
	uint32_t i;
	pthread_mutex_lock(&g_lock);
	for (i = 1; i < MAX_AS && g_as[g_as_at]; i++)
		g_as_at = g_as_at + 1 < MAX_AS ? g_as_at + 1 : 1;
	if (i < MAX_AS) {
		a->h = ++g_gen * MAX_AS + g_as_at;
		a->no = atomic_fetch_add(&st_made, 1) + 1;
		g_as[g_as_at] = a;
		g_as_at = g_as_at + 1 < MAX_AS ? g_as_at + 1 : 1;
	}
	pthread_mutex_unlock(&g_lock);
	if (i == MAX_AS) {
		reap(a);
		return -DARWIN_EAGAIN;
	}
	*out = a->h;
	return 0;
}

/* When this returns, no thread of the address space can run user code again. The kernel stops them first, so normally
   there is nothing to wait for; one that is still in user mode after 10 s stops the VM, because the kernel is about to
   use the memory again. Rule for the kernel: no map operation and no um_skas_ip_thread on this address space runs at
   the same time or comes later. */
static int64_t as_destroy(um_as_t h)
{
	struct as *a = as_get(h);
	if (!a)
		return -UM_DARWIN_EINVAL;
	atomic_store(&a->closed, 1);            /* then nrun; uthread_run writes nrun, then reads closed */
	const uint64_t t0 = um_now_ns();
	if (atomic_load(&a->nrun))
		atomic_fetch_add(&st_wait, 1);
	while (atomic_load(&a->nrun)) {
		const struct timespec t = { 0, 100000 };
		if (um_now_ns() - t0 > 10000000000ull)
			um_host_abort("arm64 guest process: a thread of a destroyed address space is still in user mode");
		nanosleep(&t, NULL);
	}
	atomic_store(&a->gone, 1);
	reap(a);
	return 0;
}
int um_skas_ip_as_own(um_as_t h)
{
	struct as *a = as_get(h);
	return a && um_ip_own(a->ip);
}
int um_skas_ip_self(um_as_t h)
{
	struct as *a = as_get(h);
	return a && um_ip_self == a->ip;
}
int um_skas_ip_thread(um_as_t h, void (UM_HCALL *fn)(void *), void *arg)
{
	struct as *a = as_get(h);
	if (!a)
		return EINVAL;
	pthread_mutex_lock(&a->lock);
	a->c[0] = (struct call){ NR_THREAD, { (uint64_t)(uintptr_t)fn, (uint64_t)(uintptr_t)arg } };
	const int e = run_calls(a, 1);
	pthread_mutex_unlock(&a->lock);
	return e;
}

/* ---------------- user threads */
static int64_t uthread_create(um_as_t as, um_uthread_t *out)
{
	struct as *a = as_get(as);
	int64_t r = -DARWIN_EAGAIN;
	if (!a)
		return -UM_DARWIN_EINVAL;
	pthread_mutex_lock(&g_lock);
	for (uint32_t i = 1; i < MAX_UT && r; i++) {
		struct ut *u = &g_ut[g_ut_at];
		if (!u->h) {
			u->as = a;
			atomic_store(&u->kick, 0);
			atomic_store(&u->inrun, 0);
			atomic_store(&u->pid, 0);
			atomic_store(&u->tid, 0);
			*out = ++g_gen * MAX_UT + g_ut_at;
			__atomic_store_n(&u->h, *out, __ATOMIC_RELEASE);
			r = 0;
		}
		g_ut_at = g_ut_at + 1 < MAX_UT ? g_ut_at + 1 : 1;
	}
	pthread_mutex_unlock(&g_lock);
	return r;
}
static int64_t uthread_destroy(um_uthread_t h)
{
	pthread_mutex_lock(&g_lock);
	struct ut *u = ut_get(h);
	const int64_t r = !u ? -UM_DARWIN_EINVAL : atomic_load(&u->inrun) ? -DARWIN_EBUSY : 0;
	if (r == 0)
		__atomic_store_n(&u->h, 0, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&g_lock);
	return r;
}
/* The flag first, then the signal: um_ip_enter looks at the flag with the signal blocked. A signal that comes too late
   or finds the thread in the kernel does nothing. Only numbers are used, nothing of the address space, which may be on
   its way out. */
static void uthread_kick(um_uthread_t h)
{
	struct ut *u = ut_get(h);
	if (!u)
		return;
	atomic_store(&u->kick, 1);
	if (atomic_load(&u->inrun))
		syscall(SYS_tgkill, atomic_load(&u->pid), atomic_load(&u->tid), SIGURG);
}

static void event(struct ipthr *h, struct um_uevent *ev)
{
	const uint64_t esr = h->g[0];           /* ia_regs_out; 0: Linux gave none */
	ev->host_signo = h->sig;
	ev->host_code = h->si.si_code;
	ev->esr = esr;
	if (h->sig == SIGSYS) {
		ev->kind = UM_UEV_SYSCALL;
		ev->imm16 = 0x80;               /* not read: another thread may take the page away; Darwin uses no other */
		ev->esr = 0;
	} else if (h->sig == SIGSEGV) {
		const uint32_t x = ia_esr_access(esr);
		ev->kind = UM_UEV_FAULT;
		ev->addr = (uint64_t)(uintptr_t)h->si.si_addr;
		ev->access = x & IA_EXEC ? UM_PROT_EXEC : x & IA_WRITE ? UM_PROT_WRITE : UM_PROT_READ;
		ev->not_present = !(x & IA_THERE);
	} else {
		ev->kind = UM_UEV_EXCEPTION;
		ev->addr = (uint64_t)(uintptr_t)h->si.si_addr;
		if (h->sig == SIGTRAP)
			ev->imm16 = a64_brk_number(h->u->pc);
	}
	atomic_fetch_add_explicit(&st_ev[ev->kind == UM_UEV_SYSCALL ? 0 : ev->kind == UM_UEV_FAULT ? 1 : 2], 1,
	    memory_order_relaxed);
}
static __thread int t_tid;
static int64_t uthread_run(um_uthread_t uh, struct um_uregs *r, struct um_uevent *ev)
{
	struct ut *u = ut_get(uh);
	struct ipthr *h = um_ip_thr;
	int z = 0;
	if (!u)
		return -UM_DARWIN_EINVAL;
	struct as *a = u->as;
	if (!h || um_ip_self != a->ip)
		um_host_abort("arm64 guest process: uthread_run outside the thread's own process");
	memset(ev, 0, sizeof(*ev));
	atomic_fetch_add(&a->nrun, 1);
	if (atomic_load(&a->closed) || !atomic_compare_exchange_strong(&u->inrun, &z, 1)) {
		atomic_fetch_sub(&a->nrun, 1);
		return -DARWIN_EBUSY;
	}
	if (!t_tid)
		t_tid = (int)syscall(SYS_gettid);
	atomic_store(&u->pid, um_ip_pid(a->ip));
	atomic_store(&u->tid, t_tid);           /* a kick before this finds an old number or 0; its flag is seen below */
	h->u = r;
	h->kickp = &u->kick;
	for (;;) {
		um_ip_out();
		const int k = um_ip_enter(h, r, NULL, 0);
		um_ip_in();
		if (k == 0 && h->sig != SIGURG) {
			event(h, ev);
			break;
		}
		if (atomic_exchange(&u->kick, 0)) {
			ev->kind = UM_UEV_INTERRUPT;
			atomic_fetch_add_explicit(&st_ev[3], 1, memory_order_relaxed);
			break;
		}
	}
	atomic_store(&u->inrun, 0);
	/* the last use of a: this thread counts in the process's live threads, so a stays until it
	   ends */
	atomic_fetch_sub(&a->nrun, 1);
	return 0;
}

void um_skas_ip_stats(uint64_t o[9]);
void um_skas_ip_stats(uint64_t o[9])
{
	memset(o, 0, 9 * sizeof(o[0]));
	o[0] = atomic_load(&st_here);
	o[2] = atomic_load(&st_far);
	o[5] = atomic_load(&st_ev[1]);
	o[6] = atomic_load(&st_ev[0]);
	o[7] = atomic_load(&st_ev[2]) + atomic_load(&st_ev[3]);
}
void um_skas_ip_tstat(void);
void um_skas_ip_tstat(void) { }
void um_skas_ip_down_stat(void);
void um_skas_ip_down_stat(void)
{
	um_log("arm64 guest processes: %llu made, %llu ended, %llu waited for user mode",
	    (unsigned long long)atomic_load(&st_made),
	       (unsigned long long)atomic_load(&st_ended), (unsigned long long)atomic_load(&st_wait));
}

/* once, at the halt or after a crash; no lock, no stdio */
void um_ip_last_line(void);
void um_ip_last_line(void)
{
	static _Atomic int said;
	char b[512];
	if (!um_ip_on || atomic_exchange(&said, 1))
		return;
	int n =
	    snprintf(b, sizeof(b), "xnu-um: arm64 guest processes: %llu made, %llu ended, %llu waited for user mode; left:",
	    (unsigned long long)atomic_load(&st_made),
	                 (unsigned long long)atomic_load(&st_ended), (unsigned long long)atomic_load(&st_wait));
	/* the reaper may free one meanwhile: small blocks stay readable, and only numbers are read */
	for (uint32_t i = 1, k = 0; i < MAX_AS && k < 8; i++) {
		const struct as *a = atomic_load(&g_as[i]);
		if (a && ++k)
			n += snprintf(b + n, sizeof(b) - (size_t)n, " no. %llu%s", (unsigned long long)a->no,
			    atomic_load(&a->gone) ? " (ending)" : "");
	}
	n += snprintf(b + n, sizeof(b) - (size_t)n, "\n");
	(void)!write(2, b, (size_t)n);
}

/* free-page reporting: the kernel holds these pages free. The holes are made in the RAM file itself, so every mapping
   of the range, in every guest process, reads zero afterwards; the next touch gets a new zero page. */
static int64_t phys_discard(uint64_t pa, uint64_t size)
{
	if (!size || (pa | size) & (GSIZE - 1) || !in_ram(pa, size))
		return -UM_DARWIN_EINVAL;
	const int e = UM_IP_LK(LK_PUNCH, 0, um_fpunch(um_physmem_fd(), um_phys_fdoff(pa), size));
	return e ? um_err(e) : 0;
}

/* The kernel-window fault handler found no room for one more mapping. This engine gives no mappings back, so the answer
   is no and the fault is fatal. */
int um_skas_ip_room(void *as) { (void)as; return 0; }

static int64_t no_create(um_as_t *out) { (void)out; return -DARWIN_ENOTSUP; }
static void install(struct um_hostops *ops)
{
	pthread_t t;
	if (!um_ip_on)
		return;
	if (pthread_create(&t, NULL, spawner, NULL) || pthread_detach(t) || pthread_create(&t, NULL, reaper, NULL) ||
	    pthread_detach(t))
		um_host_abort("arm64 guest processes: cannot make a thread");
	ops->as_create = no_create;             /* the kernel makes them with ip_as_create */
	ops->as_destroy = as_destroy;
	ops->as_map = op_map;
	ops->as_unmap = op_unmap;
	ops->as_protect = op_protect;
	ops->as_batch = as_batch;
	ops->uthread_create = uthread_create;
	ops->uthread_destroy = uthread_destroy;
	ops->uthread_run = uthread_run;
	ops->uthread_kick = uthread_kick;
	ops->phys_discard = phys_discard;
	um_a64_text_init(ops);
	um_slots_set_urun_b(uthread_run);
	um_exit_report_register(um_ip_last_line);
}
UM_HOST_MODULE(skas_arm64, 110, install);
