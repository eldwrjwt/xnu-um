/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * st.c: start, threads, workqueue threads, locks, signals and fork of a static x86_64 program for XNU. See st.h.
 * No table of pointers may be used and no symbol of another file be read before st_move has run. */
#include "st.h"

#include <errno.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#define HIDDEN __attribute__((visibility("hidden")))
#define ROUND(x, n) (((x) + (n) - 1) & ~(uint64_t)((n) - 1))

HIDDEN int a64r_call(uint64_t nr, const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending);

/* ---- one thread ----
 * gs points to tsd, as in Apple's libpthread: slot 0 the thread itself, 1 the address of errno, 2 the reply port, 3 the thread's port (the kernel writes it),
 * 4 its scheduling class. tsd must not be the first member: an offset of 0 means "none" to the kernel. */
enum { SLOTS = 32, TLS = 36 * 1024, KPAGE = 4096, GPAGE = 16384, WQ_STACK = 512 * 1024 };
enum kind { MAIN = 1, OWN, QUEUE };
struct st_thread {
	enum kind kind;
	int err;
	uint64_t base, size;		/* what ends with the thread */
	bool used;			/* a workqueue thread that has been in g_up */
	uint64_t tsd[SLOTS] __attribute__((aligned(64)));
	unsigned char tls[TLS] __attribute__((aligned(64)));
};
_Static_assert(sizeof(struct st_thread) <= 64 * 1024, "MAX_PTHREAD_SIZE");
_Static_assert(offsetof(struct st_thread, tsd) != 0, "0 means no offset");

static struct st_thread g_main __attribute__((aligned(4096)));
static _Atomic int g_count = 1;		/* threads of ours, the kernel's workqueue threads included */
static uint32_t g_task;
HIDDEN struct st_facts st_facts;

static struct st_thread *self(void)
{
	struct st_thread *t;
	__asm__("movq %%gs:0, %0" : "=r"(t));
	return t;
}

/* ---- calls ---- */

static const volatile uint32_t g_none;

static bool raw(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t r[2])
{
	const uint64_t v[8] = { a, b, c, d, e, f };
	int k;
	do		/* 2: the signal handler (run.c) pushed us out before the kernel was entered, nothing has happened. As if the signal had come a moment earlier */
		k = a64r_call(nr, v, r, &g_none);
	while (k == 2);
	return k;
}

int st_sys(uint32_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t r[2])
{
	uint64_t own[2];
	if (!r)
		r = own;
	return raw(0x2000000 | nr, a, b, c, d, e, f, r) ? (int)r[0] : 0;
}

uint64_t st_trap(uint32_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
	uint64_t r[2];
	raw(0x1000000 | nr, a, b, c, d, 0, 0, r);
	return r[0];
}

void st_write(const char *s, size_t n)
{
	uint64_t r[2];
	while (n) {
		int e = st_sys(4, 2, (uint64_t)s, n, 0, 0, 0, r);
		if (e == EINTR)
			continue;
		if (e || !r[0])
			return;
		s += r[0];
		n -= r[0];
	}
}

void st_end(int code)
{
	for (;;)
		st_sys(1, (uint64_t)code, 0, 0, 0, 0, 0, NULL);
}

void st_die(const char *what, long number)
{
	char d[24];
	int i = sizeof d;
	const bool minus = number < 0;
	unsigned long v = minus ? 0ul - (unsigned long)number : (unsigned long)number;
	d[--i] = '\n';
	do
		d[--i] = (char)('0' + v % 10);
	while (v /= 10);
	if (minus)
		d[--i] = '-';
	uint64_t r[2] = { 1, 0 };
	if (st_sys(327, 0, 0, 0, 0, 0, 0, r) || (int)r[0]) {	/* issetugid: descriptor 2 is its caller's, who may read no more (run.c, g_quiet) */
		st_write("a64run: stopped\n", 16);
		st_end(99);
	}
	st_write("a64run (static): ", 17);
	st_write(what, strlen(what));
	st_write(" ", 1);
	st_write(d + i, sizeof d - (size_t)i);
	st_end(99);
}

/* ---- what the compiler asks for ---- */

void *memcpy(void *restrict to, const void *restrict from, size_t n)
{
	void *t = to;
	__asm__ volatile("rep movsb" : "+D"(t), "+S"(from), "+c"(n) : : "memory");
	return to;
}

void *memset(void *to, int c, size_t n)
{
	void *t = to;
	__asm__ volatile("rep stosb" : "+D"(t), "+c"(n) : "a"(c) : "memory");
	return to;
}

size_t strlen(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	return n;
}

/* -femulated-tls: a variable gets the same place in every thread's tls the first time anybody asks for it. No memory is asked for and no lock taken, so a signal
 * handler may be that first one. Only variables that begin as zero: fresh stacks are zero. */
struct emu {
	size_t size, align;
	_Atomic uintptr_t at;
	const unsigned char *begin;	/* NULL, or size bytes: clang writes them for a null pointer as well */
};
HIDDEN void *__emutls_get_address(struct emu *v);
void *__emutls_get_address(struct emu *v)
{
	static _Atomic uintptr_t used = 64;
	uintptr_t at = atomic_load_explicit(&v->at, memory_order_relaxed), none = 0;
	if (!at) {
		const size_t align = v->align < 16 ? 16 : v->align;
		bool zero = true;
		for (size_t i = 0; v->begin && i < v->size; i++)
			zero = zero && !v->begin[i];
		if (!zero || align > 64)
			st_die("a thread's own variable that does not begin as zero, or needs a larger alignment:", (long)align);
		at = ROUND(atomic_fetch_add(&used, ROUND(v->size, 16) + align), align);
		if (at + v->size > TLS)
			st_die("no room for a thread's own variable of size", (long)v->size);
		if (!atomic_compare_exchange_strong(&v->at, &none, at))
			at = none;	/* somebody was faster; our place stays empty */
	}
	return self()->tls + at;
}

int *__error(void) { return &self()->err; }

static int fail(int e)
{
	if (!e)
		return 0;
	*__error() = e;
	return -1;
}

/* ---- Mach ---- */

uint32_t st_port(void) { return (uint32_t)self()->tsd[3]; }
uint32_t st_task(void) { return g_task; }

/* As mig_get_reply_port (libsyscall, mig_reply_port.c): a port of the reply kind. The kernel's own objects answer platform programs on no other
 * (ipc_policy.c). The child of fork makes its own: fork() empties the slot. */
uint32_t st_reply_port(void)
{
	struct st_thread *t = self();
	if (!t->tsd[2]) {
		const struct { uint32_t flags, limit; uint64_t rest[2]; } o = { .flags = 0x1000 };	/* mach_port_options_t, MPO_REPLY_PORT */
		uint32_t name = 0;
		const uint32_t k = (uint32_t)st_trap(24, g_task, (uint64_t)&o, 0, (uint64_t)&name);	/* mach_port_construct */
		if (k || !name)
			st_die("no reply port, error", (long)k);
		t->tsd[2] = name;
	}
	return (uint32_t)t->tsd[2];
}

int st_thread_resume(uint32_t port)
{
	struct {
		uint32_t bits, size, remote, local, voucher;
		int32_t id;
		uint8_t ndr[8];
		int32_t ret;
		uint32_t trailer[8];
	} m;
	uint64_t r[2];
	const uint32_t reply = st_reply_port(), bits = 19 | 21 << 8;	/* COPY_SEND, MAKE_SEND_ONCE */
	memset(&m, 0, sizeof m);
	m = (__typeof__(m)){ .bits = bits, .size = 24, .remote = port, .local = reply, .id = 3606 };	/* thread_act.defs: thread_resume, the 7th from 3600 */
	/* mach_msg2: send and receive, a kernel object */
	const uint64_t a[8] = { (uint64_t)&m, 0x200000003, (uint64_t)24 << 32 | bits, (uint64_t)reply << 32 | port, (uint64_t)3606 << 32, (uint64_t)reply << 32,
		sizeof m, 0 };
	while (a64r_call(0x1000000 | 47, a, r, &g_none) == 2 || (uint32_t)r[0] == 0x10000007)
		;		/* 2: as in raw. MACH_SEND_INTERRUPTED: nothing was sent */
	if ((uint32_t)r[0])
		return (int)r[0];
	return m.id == 3706 && m.size == 36 ? m.ret : -1;
}

/* ---- locks on the kernel's ulock ---- */

enum { UL_WAIT = 1, UL_OWNED = 2, UL_ALL = 0x100, UL_PLAIN = 0x1000000 };	/* COMPARE_AND_WAIT, UNFAIR_LOCK, WAKE_ALL, NO_ERRNO: the answer is 0 or -error */

static void ul_wait(uint32_t op, _Atomic uint32_t *p, uint32_t v)
{
	uint64_t r[2];
	const int c = st_sys(515, op | UL_PLAIN, (uint64_t)p, v, 0, 0, 0, r);
	const int e = c ? c : -(int)r[0];		/* c: the call itself was refused */
	if (e > 0 && e != EINTR && e != EFAULT)		/* both: look again */
		st_die("a lock can not be waited for, error", e);
}

static void ul_wake(uint32_t op, _Atomic uint32_t *p)
{
	uint64_t r[2];
	int e;
	do {
		e = st_sys(516, op | UL_PLAIN, (uint64_t)p, 0, 0, 0, 0, r);
		if (!e)
			e = -(int)r[0];
	} while (e == EINTR);
	if (e > 0 && e != ENOENT)			/* nobody waits any more */
		st_die("a lock's waiters can not be woken, error", e);
}

/* A mutex is one word: 0, or the port of its owner; bit 0 of it, set in every port's name, is taken away as soon as somebody waits. The kernel knows the owner
 * that way and lends it a waiter's priority. */
static _Atomic uint32_t *word(void *p) { return (_Atomic uint32_t *)((char *)p + 8); }	/* after __sig */

int pthread_mutex_lock(pthread_mutex_t *m)
{
	_Atomic uint32_t *p = word(m);
	uint32_t me = st_port(), v = 0;
	if (atomic_compare_exchange_strong_explicit(p, &v, me, memory_order_acquire, memory_order_relaxed))
		return 0;
	for (;;) {
		v = atomic_load_explicit(p, memory_order_relaxed);
		if (!v) {	/* there may be more waiters: keep saying so */
			if (atomic_compare_exchange_weak_explicit(p, &v, me & ~1u, memory_order_acquire, memory_order_relaxed))
				return 0;
			continue;
		}
		if ((v | 1) == me)
			st_die("a thread waits for a lock it has itself:", (long)me);
		if (v & 1 && !atomic_compare_exchange_weak_explicit(p, &v, v & ~1u, memory_order_relaxed, memory_order_relaxed))
			continue;
		ul_wait(UL_OWNED, p, v & ~1u);
	}
}

int pthread_mutex_unlock(pthread_mutex_t *m)
{
	const uint32_t me = st_port(), v = atomic_exchange_explicit(word(m), 0, memory_order_release);
	if (v == me)
		return 0;
	if ((v | 1) != me)
		st_die("a lock is given back by a thread that does not have it:", (long)v);
	ul_wake(UL_OWNED, word(m));
	return 0;
}

/* Readers and writers. One word: a writer has it, a writer waits (new readers stay out, so that it gets its turn), somebody sleeps, and the number of readers.
 * No thread may enter twice. */
#define RW_HELD 0x80000000u
#define RW_WANT 0x40000000u
#define RW_SLEEP 0x20000000u

int pthread_rwlock_rdlock(pthread_rwlock_t *l)
{
	_Atomic uint32_t *p = word(l);
	uint32_t s = atomic_load_explicit(p, memory_order_relaxed);
	for (;;) {
		if (!(s & (RW_HELD | RW_WANT))) {
			if (atomic_compare_exchange_weak_explicit(p, &s, s + 1, memory_order_acquire, memory_order_relaxed))
				return 0;
		} else if (s & RW_SLEEP || atomic_compare_exchange_weak_explicit(p, &s, s | RW_SLEEP, memory_order_relaxed, memory_order_relaxed)) {
			ul_wait(UL_WAIT, p, s | RW_SLEEP);
			s = atomic_load_explicit(p, memory_order_relaxed);
		}
	}
}

int pthread_rwlock_wrlock(pthread_rwlock_t *l)
{
	const uint32_t want = RW_WANT | RW_SLEEP;
	_Atomic uint32_t *p = word(l);
	uint32_t s = atomic_load_explicit(p, memory_order_relaxed);
	for (;;) {
		if (!(s & ~want)) {	/* free. Sleepers stay noted; another waiting writer says so again when it is woken */
			if (atomic_compare_exchange_weak_explicit(p, &s, RW_HELD | (s & RW_SLEEP), memory_order_acquire, memory_order_relaxed))
				return 0;
		} else if ((s & want) == want || atomic_compare_exchange_weak_explicit(p, &s, s | want, memory_order_relaxed, memory_order_relaxed)) {
			ul_wait(UL_WAIT, p, s | want);
			s = atomic_load_explicit(p, memory_order_relaxed);
		}
	}
}

int pthread_rwlock_unlock(pthread_rwlock_t *l)
{
	_Atomic uint32_t *p = word(l);
	uint32_t s = atomic_load_explicit(p, memory_order_relaxed), n;
	if (s & RW_HELD) {
		s = atomic_exchange_explicit(p, 0, memory_order_release);
	} else {
		do {
			if (!(s & ~(RW_WANT | RW_SLEEP)))
				st_die("a readers' lock is given back that nobody has:", (long)s);
			n = s - 1;
			if (!(n & ~(RW_WANT | RW_SLEEP)))
				n &= ~RW_SLEEP;
		} while (!atomic_compare_exchange_weak_explicit(p, &s, n, memory_order_release, memory_order_relaxed));
		if (n & ~(RW_WANT | RW_SLEEP))
			return 0;	/* not the last one */
	}
	if (s & RW_SLEEP)
		ul_wake(UL_WAIT | UL_ALL, p);
	return 0;
}

/* ---- signals ---- */

/* The kernel jumps here with rdi = handler, esi = form, edx = signal, rcx = siginfo, r8 = ucontext, r9 = token, and rsp as after a call. */
HIDDEN void st_tramp(void);
__asm__(".text\n .globl _st_tramp\n .private_extern _st_tramp\n_st_tramp:\n"
	" pushq %r8\n pushq %r9\n subq $8, %rsp\n"
	" movq %rdi, %rax\n movl %edx, %edi\n movq %rcx, %rsi\n movq %r8, %rdx\n call *%rax\n"
	" addq $8, %rsp\n popq %rdx\n popq %rdi\n movl $30, %esi\n movl $0x20000b8, %eax\n syscall\n ud2\n");	/* sigreturn(ucontext, 30, token) */

int sigaction(int sig, const struct sigaction *restrict act, struct sigaction *restrict old)
{
	struct { void *handler; void (*tramp)(void); uint32_t mask; int flags; } k;	/* struct __sigaction */
	if (act) {
		k.handler = (void *)act->sa_sigaction;
		k.tramp = st_tramp;
		k.mask = act->sa_mask;
		k.flags = act->sa_flags | 0x400;	/* SA_VALIDATE_SIGRETURN_FROM_SIGTRAMP: sigreturn wants the token */
	}
	return fail(st_sys(46, (uint64_t)sig, act ? (uint64_t)&k : 0, (uint64_t)old, 0, 0, 0, NULL));
}

int sigaltstack(const stack_t *restrict s, stack_t *restrict old) { return fail(st_sys(53, (uint64_t)s, (uint64_t)old, 0, 0, 0, 0, NULL)); }
int pthread_sigmask(int how, const sigset_t *restrict s, sigset_t *restrict old) { return st_sys(329, (uint64_t)how, (uint64_t)s, (uint64_t)old, 0, 0, 0, NULL); }
int pthread_kill(pthread_t t, int sig) { return st_sys(328, (uint32_t)((struct st_thread *)t)->tsd[3], (uint64_t)sig, 0, 0, 0, 0, NULL); }
pthread_t pthread_self(void) { return (pthread_t)self(); }

/* ---- threads ---- */

static void set_up(struct st_thread *t, uint32_t port)
{
	t->tsd[0] = (uint64_t)t;
	t->tsd[1] = (uint64_t)&t->err;
	t->tsd[3] = port;
}

/* The kernel frees the stack we stand on, the thread's data and its port, all in the last call. */
void pthread_exit(void *value)
{
	struct st_thread *t = self();
	const sigset_t all = ~(sigset_t)0;
	(void)value;
	pthread_sigmask(SIG_SETMASK, &all, NULL);
	if (t->tsd[2])
		st_trap(19, g_task, (uint32_t)t->tsd[2], 1, (uint64_t)-1);	/* mach_port_mod_refs: the receive right */
	if (atomic_fetch_sub(&g_count, 1) == 1)
		st_end(0);	/* the last one ends the process, as natively */
	const bool main = t->kind == MAIN;
	int e = st_sys(361, main ? 0 : t->base, main ? 0 : t->size, (uint32_t)t->tsd[3], 0, 0, 0, NULL);
	st_die("a thread does not end, error", e);
}

int st_thread_new(uint32_t flags, size_t stack, void *(*fn)(void *), void *arg, uint32_t *port)
{
	const uint64_t size = GPAGE + ROUND(stack, GPAGE) + ROUND(sizeof(struct st_thread), GPAGE);
	uint64_t r[2];
	if (port && !(flags & 0x20000000))
		st_die("the port of a thread that already runs was asked for, flags", (long)flags);
	/* mmap, tagged as a stack */
	int e = st_sys(197, st_facts.stack_hint, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, 30u << 24, 0, r);
	if (e)
		return e;
	const uint64_t base = r[0];
	e = st_sys(74, base, GPAGE, PROT_NONE, 0, 0, 0, NULL);
	struct st_thread *t = (struct st_thread *)(base + GPAGE + ROUND(stack, GPAGE));
	if (!e) {
		t->kind = OWN;
		t->base = base;
		t->size = size;
		t->tsd[0] = (uint64_t)t;		/* now: a signal can come before begin runs. The kernel sets gs and writes slot 3 */
		t->tsd[1] = (uint64_t)&t->err;
		atomic_fetch_add(&g_count, 1);
		e = st_sys(360, (uint64_t)fn, (uint64_t)arg, (uint64_t)t, (uint64_t)t, flags | 0x01000000, 0, NULL);	/* PTHREAD_START_CUSTOM: our stack */
		if (e)
			atomic_fetch_sub(&g_count, 1);
	}
	if (e)
		st_sys(73, base, size, 0, 0, 0, 0, NULL);
	else if (port)
		*port = (uint32_t)t->tsd[3];
	return e;
}

__attribute__((noreturn, used)) static void begin(struct st_thread *t, uint32_t port, void *(*fn)(void *), void *arg, uint64_t stack, uint32_t flags) __asm__("_st_begin");
static void begin(struct st_thread *t, uint32_t port, void *(*fn)(void *), void *arg, uint64_t stack, uint32_t flags)
{
	(void)stack;
	if (!(flags & 0x10000000))	/* PTHREAD_START_TSD_BASE_SET */
		st_die("the kernel did not set a new thread's gs, flags", (long)flags);
	set_up(t, port);
	pthread_exit(fn(arg));
}

/* ---- workqueue threads ----
 * The kernel makes the stack: one page without access, 512 KiB, then struct st_thread. The data stays when the thread sleeps and runs again. */
static st_up *g_up;
static _Atomic bool g_wq_open;

__attribute__((noreturn, used)) static void wq_begin(struct st_thread *t, uint32_t port, uint64_t bottom, void *list, uint32_t flags, int n) __asm__("_st_wq_begin");
static void wq_begin(struct st_thread *t, uint32_t port, uint64_t bottom, void *list, uint32_t flags, int n)
{
	enum { REUSE = 0x20000, KEVENT = 0x80000, TSD_SET = 0x200000, WORKLOOP = 0x400000 };	/* WQ_FLAG_THREAD_ */
	if (!(flags & REUSE)) {
		if (!(flags & TSD_SET))
			st_die("the kernel did not set a workqueue thread's gs, flags", (long)flags);
		if (bottom + WQ_STACK != (uint64_t)t)
			st_die("a workqueue thread's stack has another size:", (long)((uint64_t)t - bottom));
		t->kind = QUEUE;
		t->base = bottom - KPAGE;
		t->size = KPAGE + WQ_STACK + ROUND(sizeof(struct st_thread), KPAGE);
		set_up(t, port);
		atomic_fetch_add(&g_count, 1);
	}
	if (n == -1) {		/* WORKQ_EXIT_THREAD_NKEVENT */
		if (t->used)
			g_up(flags, NULL, NULL, &n);
		pthread_exit(NULL);
	}
	t->used = true;
	uint32_t op = 4;	/* WQOPS_THREAD_RETURN */
	if (flags & KEVENT) {
		op = flags & WORKLOOP ? 0x100 : 0x40;	/* THREAD_WORKLOOP_RETURN, THREAD_KEVENT_RETURN */
		g_up(flags, flags & WORKLOOP && list ? (uint64_t *)list - 1 : NULL, &list, &n);	/* the kernel puts the workloop's id right below the list */
	} else {
		g_up(flags, NULL, NULL, NULL);
		list = NULL;
		n = 0;
	}
	int e = st_sys(368, op, (uint64_t)list, (uint64_t)n, 0, 0, 0, NULL);
	st_die("the kernel does not take a workqueue thread back, error", e);
}

int st_wq_setup(uint64_t serialno_offs, uint64_t label_offs, uint32_t version, st_up *up)
{
	const struct __attribute__((packed, aligned(4))) { uint32_t version, flags; uint64_t serialno, label; } c = { version, 0, serialno_offs, label_offs };
	int e;
	g_up = up;
	if (!atomic_load(&g_wq_open)) {		/* twice does no harm */
		if ((e = st_sys(367, 0, 0, 0, 0, 0, 0, NULL)))
			return e;
		atomic_store(&g_wq_open, true);
	}
	return st_sys(368, 0x400, (uint64_t)&c, sizeof c, 0, 0, 0, NULL);	/* WQOPS_SETUP_DISPATCH */
}

/* ---- fork ----
 * The child has the calling thread only. Its registration, the entry points and gs come from the parent; ports do not. The stacks of the others stay mapped.
 * No signal may come in between: its handler would take a lock under the parent's port name. */
pid_t fork(void)
{
	const sigset_t all = ~(sigset_t)0;
	sigset_t was = 0;
	uint64_t r[2];
	int e = pthread_sigmask(SIG_SETMASK, &all, &was);
	if (e)
		return fail(e);
	e = st_sys(2, 0, 0, 0, 0, 0, 0, r);
	if (e || !(r[1] & 1)) {
		pthread_sigmask(SIG_SETMASK, &was, NULL);
		return e ? fail(e) : (pid_t)r[0];
	}
	struct st_thread *t = self();
	g_task = (uint32_t)st_trap(28, 0, 0, 0, 0);
	t->tsd[2] = 0;
	t->tsd[3] = (uint32_t)st_trap(27, 0, 0, 0, 0);
	atomic_store(&g_count, 1);
	atomic_store(&g_wq_open, false);
	pthread_sigmask(SIG_SETMASK, &was, NULL);
	return 0;
}

/* ---- start ---- */

HIDDEN extern const struct mach_header_64 base __asm__("__mh_execute_header");

__asm__(".text\n .globl start\nstart: xorl %ebp, %ebp\n movq %rsp, %rdi\n andq $-16, %rsp\n call _st_go\n ud2\n"
	".globl _st_thread, _st_wqthread\n .private_extern _st_thread\n .private_extern _st_wqthread\n"
	"_st_thread: xorl %ebp, %ebp\n andq $-16, %rsp\n call _st_begin\n ud2\n"
	"_st_wqthread: xorl %ebp, %ebp\n andq $-16, %rsp\n call _st_wq_begin\n ud2\n");
HIDDEN void st_thread(void);
HIDDEN void st_wqthread(void);

/* Corrects every pointer in our data by the distance the kernel moved us. The linker leaves one note for each: 8 bytes, counted from the first writable segment. */
static int move(void)
{
	const struct load_command *c = (const struct load_command *)(&base + 1);
	const struct dysymtab_command *d = NULL;
	uint64_t slide = 0, data = 0, link = 0;
	bool text = false, writable = false, linked = false;
	for (uint32_t i = 0; i < base.ncmds; i++, c = (const struct load_command *)((const char *)c + c->cmdsize)) {
		const struct segment_command_64 *s = (const struct segment_command_64 *)c;
		if (c->cmd == LC_DYSYMTAB)
			d = (const struct dysymtab_command *)c;
		if (c->cmd != LC_SEGMENT_64)
			continue;
		if (!s->fileoff && s->filesize) {
			slide = (uint64_t)&base - s->vmaddr;
			text = true;
		}
		if (!writable && s->initprot & 2) {
			data = s->vmaddr;
			writable = true;
		}
		if (s->segname[2] == 'L' && s->segname[3] == 'I') {	/* __LINKEDIT */
			link = s->vmaddr - s->fileoff;
			linked = true;
		}
	}
	if (!text || !d || d->nextrel || (d->nlocrel && (!writable || !linked)))
		return 1;
	const struct { int32_t at; uint32_t what; } *n = (const void *)(link + slide + d->locreloff);
	for (uint32_t i = 0; slide && i < d->nlocrel; i++) {
		if (n[i].what >> 24 != 6)	/* X86_64_RELOC_UNSIGNED, 8 bytes, not relative, local */
			return 2;
		*(uint64_t *)(data + slide + (uint64_t)(int64_t)n[i].at) += slide;
	}
	return 0;
}

struct __attribute__((packed)) regdata {	/* struct _pthread_registration_data */
	uint64_t version, dispatch_queue_offset, main_qos;
	uint32_t tsd_offset, return_to_kernel_offset, thread_self_offset;
	uint64_t stack_hint;
	uint32_t mutex_policy, joinable_offset_bits, wq_quantum_offset;
};

__attribute__((noreturn, used)) static void go(uint64_t *sp) __asm__("_st_go");
static void go(uint64_t *sp)
{
	uint64_t r[2];
	int e = move();
	if (e)
		st_die("this file can not be moved to where it is, reason", e);
	const bool told = sp[0] == (uint64_t)&base;	/* by hand there is no header on the stack: argc is the first word */
	if (told)
		sp++;
	const int argc = (int)sp[0];
	char **argv = (char **)(sp + 1), **envp = argv + argc + 1, **apple = envp;
	while (*apple++)
		;
	g_main.kind = MAIN;
	raw(0x3000003, (uint64_t)g_main.tsd, 0, 0, 0, 0, 0, r);		/* thread_fast_set_cthread_self: gs */
	g_task = (uint32_t)st_trap(28, 0, 0, 0, 0);
	set_up(&g_main, (uint32_t)st_trap(27, 0, 0, 0, 0));
	struct regdata d = { .version = sizeof d, .tsd_offset = offsetof(struct st_thread, tsd), .thread_self_offset = 3 * 8 };
	e = st_sys(366, (uint64_t)st_thread, (uint64_t)st_wqthread, sizeof(struct st_thread), (uint64_t)&d, sizeof d, 0, r);	/* bsdthread_register */
	if (e)
		st_die("the kernel does not take our thread entries, error", e);
	st_facts = (struct st_facts){ d.main_qos, d.stack_hint, (uint32_t)r[0], d.mutex_policy };
	g_main.tsd[4] = d.main_qos;
	st_end(st_main(argc, argv, envp, apple, told));
}
