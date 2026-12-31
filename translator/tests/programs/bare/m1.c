/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Milestone 1 test program: static arm64 Darwin, raw svc #0x80, no Apple code. Darwin services for insn.c as well.
 * Usage: m1 [hello|all]; default all. Exit code 0 = everything right. */
#include "os.h"

struct ret { uint64_t v; int err; };

static struct ret sys6(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
	register uint64_t x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c;
	register uint64_t x3 __asm__("x3") = d, x4 __asm__("x4") = e, x5 __asm__("x5") = f;
	register uint64_t x16 __asm__("x16") = nr;
	uint64_t carry;
	__asm__ volatile("svc #0x80\n\tcset %1, cs" : "+r"(x0), "=&r"(carry), "+r"(x1)
		: "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16) : "memory", "cc");
	return (struct ret){ x0, (int)carry };
}
#define SYS(nr, a, b, c, d, e, f) sys6(nr, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), (uint64_t)(e), (uint64_t)(f))

enum { S_exit = 1, S_write = 4, S_close = 6, S_getpid = 20, S_kill = 37, S_sigaction = 46, S_munmap = 73, S_mprotect = 74,
	S_sigreturn = 184, S_mmap = 197, S_bsdthread_create = 360, S_bsdthread_terminate = 361, S_bsdthread_register = 366,
	S_selfid = 372, S_ulock_wait = 515, S_ulock_wake = 516 };

void *memset(void *d, int c, size_t n)
{
	volatile unsigned char *p = d;
	while (n--)
		*p++ = (unsigned char)c;
	return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
	volatile unsigned char *p = d;
	const unsigned char *q = s;
	while (n--)
		*p++ = *q++;
	return d;
}

void os_puts(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	SYS(S_write, 1, s, n, 0, 0, 0);
}

static __attribute__((noreturn)) void die(int code)
{
	SYS(S_exit, code, 0, 0, 0, 0, 0);
	__builtin_trap();
}

static int bad;
static void check(const char *name, int ok)
{
	os_puts(name);
	os_puts(ok ? " ok\n" : " BAD\n");
	if (!ok)
		bad = 1;
}

/* ---- threads ---- */
#define STACK 0x40000
struct thr { uint64_t self; uint64_t tsd[16]; void (*fn)(int); int id; uint32_t done; uint32_t tsd_ok; };
static struct thr thr[MAX_THREADS];
static _Alignas(16) char stacks[MAX_THREADS][STACK];

static uint64_t tpidrro(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, tpidrro_el0" : "=r"(v));
	return v;
}

/* Kernel enters here: x0 = pthread, x1 = port, x2 = func, x3 = arg, x4 = stack size or stack, x5 = flags. */
__attribute__((noreturn, used)) static void thread_start(struct thr *t, uint64_t port)
{
	/* tsd base = pthread + tsd_offset, set by the kernel */
	t->tsd_ok = tpidrro() == (uint64_t)(uintptr_t)t->tsd;
	t->fn(t->id);
	__atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
	SYS(S_ulock_wake, 1 /* UL_COMPARE_AND_WAIT */, &t->done, 0, 0, 0, 0);
	SYS(S_bsdthread_terminate, 0, 0, port, 0, 0, 0);
	die(97);
}

void os_threads(int n, void (*fn)(int))
{
	for (int i = 0; i < n; i++) {
		thr[i].self = (uint64_t)(uintptr_t)&thr[i];
		thr[i].fn = fn;
		thr[i].id = i;
		thr[i].done = 0;
		struct ret r = SYS(S_bsdthread_create, fn, 0, stacks[i] + STACK, &thr[i], 0x01000000 /* custom stack */, 0);
		if (r.err) {
			os_puts("bsdthread_create failed\n");
			die(98);
		}
	}
	for (int i = 0; i < n; i++)
		while (!__atomic_load_n(&thr[i].done, __ATOMIC_ACQUIRE))
			SYS(S_ulock_wait, 1, &thr[i].done, 0, 0, 0, 0);
}

static void nothing(int id) { (void)id; }

/* ---- signals ---- */
struct act { void *handler; void *tramp; uint32_t mask; int flags; };
struct sinfo { int signo, err, code, pid, uid, status; void *addr; };
struct mctx { uint64_t far; uint32_t esr, exc; uint64_t x[31], sp, pc; uint32_t cpsr, flags; };
struct uctx { int onstack; uint32_t mask; uint64_t ss_sp, ss_size; int ss_flags, pad; uint64_t link, mcsize; struct mctx *mc; };
typedef void handler_t(int, struct sinfo *, struct uctx *);

__attribute__((noreturn, used)) static void tramp(handler_t *h, int style, int sig, struct sinfo *si, struct uctx *uc, uint64_t token)
{
	(void)style;
	h(sig, si, uc);
	SYS(S_sigreturn, uc, 0x1e /* UC_FLAVOR */, token, 0, 0, 0);
	die(96);
}

static volatile int got_sig;
static void *volatile fault_page;
static void *volatile fault_addr;
static volatile uint64_t fault_esr;

static void on_usr1(int sig, struct sinfo *si, struct uctx *uc)
{
	(void)si;
	(void)uc;
	got_sig = sig;
}

static void step(struct mctx *mc)
{
#if __has_feature(ptrauth_calls)
	/* The kernel gives the pc signed. The changed one is signed as the program's own, with the frame's diversifier. */
	uint64_t name = __builtin_ptrauth_string_discriminator("pc"), div = mc->flags & 0xff000000;
	uint64_t pc = (uint64_t)__builtin_ptrauth_auth((void *)mc->pc, 0, mc->flags & 4 ? name : __builtin_ptrauth_blend_discriminator((void *)div, name));
	mc->flags &= ~4u;
	mc->pc = (uint64_t)__builtin_ptrauth_sign_unauthenticated((void *)(pc + 4), 0, div ? __builtin_ptrauth_blend_discriminator((void *)div, name) : name);
#else
	mc->pc += 4;
#endif
}

static void on_segv(int sig, struct sinfo *si, struct uctx *uc)
{
	got_sig = sig;
	fault_addr = si->addr;
	fault_esr = uc->mc->esr;
	if (fault_page)
		SYS(S_mprotect, fault_page, 0x4000, 3, 0, 0, 0);
	else
		step(uc->mc); /* step over the refused instruction */
}

static void set_action(int sig, handler_t *h)
{
	struct act a = { (void *)h, (void *)tramp, 0, 0x440 /* SA_SIGINFO, SA_VALIDATE_SIGRETURN_FROM_SIGTRAMP */ };
	check("sigaction", !SYS(S_sigaction, sig, &a, 0, 0, 0, 0).err);
}

static void signals(void)
{
	uint64_t regs_ok;
	set_action(30, on_usr1);
	uint64_t pid = SYS(S_getpid, 0, 0, 0, 0, 0, 0).v;
	/* registers and vector registers survive a signal taken at a system call */
	__asm__ volatile("mov x19, #0x123\n\tmov x28, #0x77\n\tdup v9.2d, x19\n\tdup v31.2d, x28\n\tmov x0, %1\n\tmov x1, #30\n\tmov x2, #1\n\t"
		"mov x16, #37\n\tsvc #0x80\n\tumov x0, v9.d[1]\n\tumov x1, v31.d[1]\n\tsub x0, x0, x19\n\tsub x1, x1, x28\n\torr x0, x0, x1\n\t"
		"sub x1, x19, #0x123\n\torr %0, x0, x1" : "=r"(regs_ok) : "r"(pid)
		: "x0", "x1", "x2", "x16", "x19", "x28", "v9", "v31", "cc", "memory");
	check("signal delivered", got_sig == 30);
	check("registers after signal", regs_ok == 0);

	set_action(11, on_segv);
	set_action(10, on_segv);
	struct ret r = SYS(S_mmap, 0, 0x4000, 1, 0x1002, -1, 0);
	check("mmap", !r.err && !(r.v & 0x3fff));
	volatile uint64_t *p = (volatile uint64_t *)r.v;
	got_sig = 0;
	fault_page = (void *)r.v;
	p[5] = 42; /* read-only: faults, the handler makes it writable, the store runs again */
	check("write fault repaired", (got_sig == 11 || got_sig == 10) && p[5] == 42 && fault_addr == (void *)&p[5]);
	check("esr says write", (fault_esr >> 26) == 0x24 && (fault_esr & 0x40));
	fault_page = 0;
	got_sig = 0;
	__asm__ volatile("ldr x9, [%0]" : : "r"(8ull) : "x9", "memory");
	check("null read faults", got_sig == 11 || got_sig == 10);

	/* a pointer signed with one modifier and checked with another must not be usable */
	got_sig = 0;
	uint64_t sig = (uint64_t)p, other, mod = 1;	/* eight bits only: one modifier in 256 gives the same signature, so take one that does not */
	__asm__ volatile("pacda %0, %1" : "+r"(sig) : "r"(1ull));
	do {
		other = (uint64_t)p;
		mod++;
		__asm__ volatile("pacda %0, %1" : "+r"(other) : "r"(mod));
	} while (other == sig && mod < 1000);
	__asm__ volatile("mov x9, %0\n\tautda x9, %1\n\tldr x9, [x9]" : : "r"(sig), "r"(mod) : "x9", "memory");
	check("bad pointer signature refused", got_sig != 0);
}

/* ---- changed code ---- */
static void flush(void *p)
{
	__asm__ volatile("dc cvau, %0\n\tdsb ish\n\tic ivau, %0\n\tdsb ish\n\tisb" : : "r"(p) : "memory");
}

static void jit(void)
{
	struct ret r = SYS(S_mmap, 0, 0x4000, 7, 0x1802 /* PRIVATE|ANON|JIT */, -1, 0);
	check("mmap MAP_JIT", !r.err);
	if (r.err)
		return;
	uint32_t *c = (uint32_t *)r.v;
	void *f = c;
#if __has_feature(ptrauth_calls)
	f = __builtin_ptrauth_sign_unauthenticated(f, 0, 0);	/* as an arm64e program must, before it calls code it made */
#endif
	int ok = 1;
	for (uint32_t i = 0; i < 1000; i++) {
		c[0] = 0x52800000 | (i << 5); /* mov w0, #i */
		c[1] = 0xd65f03c0;		/* ret */
		flush(c);
		if (((uint32_t (*)(void))f)() != i)
			ok = 0;
	}
	check("changed code runs", ok);
	check("munmap", !SYS(S_munmap, c, 0x4000, 0, 0, 0, 0).err);
}

__attribute__((noreturn, used)) static void cmain(uint64_t *sp)
{
	const char *a = sp[0] > 1 ? (const char *)sp[2] : "all";
	os_puts("hello from arm64\n");
	if (a[0] == 'h')
		die(0);
	if (a[1] == '_') {
		edge_only = a;
		die(selfcheck());
	}
	struct ret r = SYS(S_close, -1, 0, 0, 0, 0, 0);
	check("error return", r.err && r.v == 9);
	r = SYS(S_getpid, 0, 0, 0, 0, 0, 0);
	check("good return", !r.err && r.v > 1);
	/* The registration data as I remember it from libpthread; to be checked against the kernel's copy of the layout. */
	struct __attribute__((packed)) {
		uint64_t version, dispatch_queue_offset, main_qos;
		uint32_t tsd_offset, return_to_kernel_offset, mach_thread_self_offset;
		uint64_t stack_address_hint;
		uint32_t mutex_default_policy, joinable_offset_bits, wq_quantum_expiry_offset;
	} data = { .version = sizeof data, .tsd_offset = offsetof(struct thr, tsd) };
	r = SYS(S_bsdthread_register, thread_start, 0, sizeof(struct thr), &data, sizeof data, 0);
	check("bsdthread_register", !r.err);
	os_threads(4, nothing);
	check("thread register", thr[0].tsd_ok && thr[1].tsd_ok && thr[2].tsd_ok && thr[3].tsd_ok);
	signals();
	jit();
	if (selfcheck())
		bad = 1;
	os_puts(bad ? "M1 BAD\n" : "M1 PASS\n");
	die(bad);
}

__asm__(".globl _start\n.p2align 2\n_start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tb _cmain\n");
