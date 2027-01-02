/*
 * The return from a kernel fault (um_kfault_tramp) and a kernel trap (um_ktrap_tramp) with the real arch.c, irq.S and
 * a64tls.c: every register comes back, on a thread where all asynchronous signals are blocked (guest process, kernel
 * half) and where none is, with a fault inside the fault's own handling, on a stack whose next page is not mapped, and
 * with a signal that arrives all the time.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime_int.h"
#include "loader.h"
#include "inproc.h"
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <sys/uio.h>
#include <unistd.h>

struct regs { uint64_t x[31], nzcv; __uint128_t q[32]; };
_Static_assert(offsetof(struct regs, q) == 256, "regs.S");
void run_fault(const struct regs *in, struct regs *out, void *page);
void run_trap(const struct regs *in, struct regs *out, void *page);

/* what arch.c needs from the rest */
int um_addr_in_image_text(uint64_t pc) { (void)pc; return 0; }
int um_sig_iret(void) { return SIGRTMIN + 3; }
int um_safe_write(uint64_t a, const void *b, size_t n)
{
	struct iovec l = { (void *)(uintptr_t)b, n }, r = { (void *)(uintptr_t)a, n };
	return process_vm_writev(getpid(), &l, 1, &r, 1, 0) == (ssize_t)n ? 0 : -1;
}
int um_ip_on = 1;
void um_ip_kpages(uint64_t va, uint64_t size)
{
	const uint64_t a = va & ~4095ull;
	(void)mprotect((void *)(uintptr_t)a, (va + size - a + 4095) & ~4095ull, PROT_READ | PROT_WRITE);
}
void um_log(const char *f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); printf("\n"); }
int um_irq_dispatch(void) { abort(); }

/* the page the test stores to; one that the fault's handling itself
   touches */
static __thread char *t_page, *t_inner;
static __thread int t_nest;
static _Atomic int g_nfault, g_ntrap, g_nret, g_nasync;
static __attribute__((noinline)) void dirty(void)       /* other values in every register the C code may use */
{
	register uint64_t s = 0;
	for (int i = 0; i < 64; i++)
		s = s * 31 + (uint64_t)i;
	__asm__ volatile("dup v0.2d, %0\n dup v1.2d, %0\n dup v7.2d, %0\n dup v16.2d, %0\n dup v31.2d, %0\n msr nzcv, xzr"
	                 : : "r"(s) : "v0", "v1", "v7", "v16", "v31", "cc");
}
int um_kfault_dispatch(uint64_t addr, uint32_t access, uint64_t pc, uint64_t *save)
{
	(void)pc; (void)save;
	atomic_fetch_add(&g_nfault, 1);
	if (access != UM_PROT_WRITE || (addr & ~4095ull) == 0)
		abort();
	if (t_nest) {
		t_nest = 0;
		*(volatile uint64_t *)(void *)t_inner = 1;      /* the second fault, on the same stack */
	}
	if (mprotect((void *)(uintptr_t)(addr & ~4095ull), 4096, PROT_READ | PROT_WRITE))
		abort();
	dirty();
	return 0;
}
void um_ktrap_dispatch(uint32_t trapno, uint64_t *save)
{
	if (trapno != 3)
		abort();
	atomic_fetch_add(&g_ntrap, 1);
	save[1 + 32] += 4;      /* struct a64_frame: magic, x0..x30, sp, pc */
	dirty();
}
#ifdef OLD
int um_arch_trap_ret(void *uc);
int um_arch_trap_ret(void *uc) { (void)uc; return 0; }
static void on_iret(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si;
	atomic_fetch_add(&g_nret, 1);
	if (um_arch_iret(uc))
		_exit(5);
}
#endif
/* as crash.c */
static void on_fault(int sig, siginfo_t *si, void *uc)
{
	if (sig == SIGTRAP && um_arch_trap_ret(uc)) {
		atomic_fetch_add(&g_nret, 1);
		return;
	}
	if (sig == SIGTRAP && *(const uint32_t *)(uintptr_t)um_arch_uc_pc(uc) != 0xd4200020u /* brk #1 */) {
		static const char m[] = "trapret: a trampoline's brk was not taken as the return: the VM would stop here\n";
		(void)!write(1, m, sizeof(m) - 1);
		_exit(4);
	}
	if (sig == SIGSEGV ? um_arch_redirect_kfault(uc, (uint64_t)(uintptr_t)si->si_addr, um_arch_fault_access(uc, si),
	    um_arch_uc_pc(uc))
	                   : um_arch_redirect_ktrap(uc, 3)) {
		static const char m[] = "not redirected\n";
		(void)!write(2, m, sizeof(m) - 1);
		_exit(3);
	}
}
static void on_async(int sig) { (void)sig; atomic_fetch_add(&g_nasync, 1); }

static _Atomic int g_bad, g_checks, g_stop, g_low;
static void one(int trap, unsigned seed)
{
	struct regs in, out;
	uint64_t s = seed * 0x9e3779b97f4a7c15ull + 1;
	for (size_t i = 0; i < sizeof(in) / 8; i++) {
		s ^= s << 13; s ^= s >> 7; s ^= s << 17;
		((uint64_t *)(void *)&in)[i] = s;
	}
	in.nzcv = (uint64_t)(seed & 15) << 28;
	memset(&out, 0, sizeof(out));
	mprotect(t_page, 4096, PROT_NONE);
	mprotect(t_inner, 4096, PROT_NONE);
	/* below the stack pointer, where the frame of the fault goes: at some depths another page */
	volatile char *const room = __builtin_alloca(16 + (seed * 16u & 4095u));
	room[0] = 1;
	const uint64_t sp = (uint64_t)(uintptr_t)__builtin_alloca(16), low = (sp - 1100) & ~4095ull;
	if (low != (sp & ~4095ull)) {
		atomic_fetch_add(&g_low, 1);
		mprotect((void *)(uintptr_t)low, 4096, PROT_NONE);
	}
	(trap ? run_trap : run_fault)(&in, &out, t_page);
	in.x[30] = (uint64_t)(uintptr_t)t_page;
	const int ok = !memcmp(&in, &out, sizeof(in)) && (trap || *(uint64_t *)(void *)t_page == in.x[7]);
	atomic_fetch_add(&g_checks, 1);
	if (!ok && atomic_fetch_add(&g_bad, 1) < 5) {
		printf("BAD trap %d seed %u:", trap, seed);
		for (int i = 0; i < 31; i++)
			if (in.x[i] != out.x[i]) printf(" x%d", i);
		for (int i = 0; i < 32; i++)
			if (in.q[i] != out.q[i]) printf(" q%d", i);
		printf(in.nzcv != out.nzcv ? " nzcv\n" : "\n");
	}
}
static void *work(void *a)
{
	const int blocked = (int)(intptr_t)a & 1;
	const size_t n = 65536;
	stack_t ss = { .ss_sp = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), .ss_size = n };
	sigset_t m, sync;
	t_page = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	t_inner = t_page + 4096;
	sigaltstack(&ss, NULL);
	sigemptyset(&sync);
	sigaddset(&sync, SIGSEGV); sigaddset(&sync, SIGTRAP);
	sigfillset(&m);
	sigdelset(&m, SIGSEGV); sigdelset(&m, SIGTRAP);
	pthread_sigmask(blocked ? SIG_SETMASK : SIG_UNBLOCK, blocked ? &m : &m, NULL);
	for (unsigned i = 0; i < 20000; i++) {
		t_nest = i % 5 == 0;
		one(i & 1, i + 1);
	}
	sigset_t now;
	pthread_sigmask(SIG_SETMASK, NULL, &now);
	if (sigismember(&now, SIGUSR1) != blocked) { printf("BAD the mask changed\n"); atomic_fetch_add(&g_bad, 1); }
	return NULL;
}
static pthread_t g_t[4];
static void *poke(void *a)
{
	(void)a;
	while (!atomic_load(&g_stop))
		for (int i = 0; i < 4; i++) {
			pthread_kill(g_t[i], SIGUSR1);
			usleep(20);
		}
	return NULL;
}
int main(void)
{
	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER };
	pthread_t p;
	alarm(60);
	um_arch_init();
	sigaction(SIGSEGV, &sa, NULL); sigaction(SIGTRAP, &sa, NULL);
#ifdef OLD
	struct sigaction ir = { .sa_sigaction = on_iret, .sa_flags = SA_SIGINFO | SA_ONSTACK };
	sigaction(um_sig_iret(), &ir, NULL);
#endif
	struct sigaction as = { .sa_handler = on_async, .sa_flags = SA_ONSTACK | SA_RESTART };
	sigaction(SIGUSR1, &as, NULL);
	for (int i = 0; i < 4; i++)
		pthread_create(&g_t[i], NULL, work, (void *)(intptr_t)i);
	pthread_create(&p, NULL, poke, NULL);
	for (int i = 0; i < 4; i++)
		pthread_join(g_t[i], NULL);
	/* the poker only stops after the joins: SIGUSR1 to an ended thread is an error code, the handles stay valid until
	   then */
	atomic_store(&g_stop, 1);
	pthread_join(p, NULL);
	const int f = atomic_load(&g_nfault), t = atomic_load(&g_ntrap), r = atomic_load(&g_nret);
	if (f + t != r || t != 40000 || f <= 40000 || g_low < 1000) { printf("BAD counts\n"); g_bad++; }
	printf("trapret: %d checks, %d bad; faults %d, traps %d, returns %d, stacks at a page's end %d, "
	       "other signals taken %d\n", atomic_load(&g_checks), atomic_load(&g_bad), f, t, r, atomic_load(&g_low),
	       atomic_load(&g_nasync));
	return atomic_load(&g_bad) != 0;
}
