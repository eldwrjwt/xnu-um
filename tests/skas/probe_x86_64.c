/*
 * Experiments backing the x86_64 SKAS design decisions (no engine involved):
 *  1. PTRACE_SYSEMU stop register state (rax/orig_rax/rcx/r11), skip semantics
 *  2. int $0x80 under SYSEMU (ia32 gate) and int $0x81 (#GP)
 *  3. vsyscall page call under SYSEMU without seccomp: does it reach Linux?
 *  4. SIGSEGV page fault: what ptrace siginfo carries (no error code)
 *  5. gs_base via PTRACE_SETREGS visible to %gs: loads
 *  6. baseline costs: getpid, raw SYSEMU round trip done by the tracer thread itself (no handoff),
 *     futex ping-pong between two threads (the handoff the engine adds)
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PTRACE_SYSEMU
#define PTRACE_SYSEMU 31
#endif
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static volatile uint64_t gsval = 0x6773626173652121ull;

/* child: a sequence of probes separated by int3 markers */
static volatile char *ro_page;
static void child(void)
{
	ro_page = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	raise(SIGSTOP);
	__asm__ volatile("int3");  /* tracer switches from PTRACE_CONT to PTRACE_SYSEMU here */
	/* A: syscall with distinctive registers */
	__asm__ volatile("mov $0x2000004, %%rax\n mov $0x1111, %%rdi\n mov $0x2222, %%rsi\n mov $0x3333, %%rdx\n"
			 "mov $0x4444, %%r10\n mov $0x5555, %%r8\n mov $0x6666, %%r9\n syscall\n int3"
			 ::: "rax", "rdi", "rsi", "rdx", "r10", "r8", "r9", "rcx", "r11", "memory");
	/* B: int $0x80 with a 64-bit rax */
	__asm__ volatile("mov $0x1234567800000014, %%rax\n mov $0x77, %%rcx\n int $0x80\n int3" ::: "rax", "rcx", "memory");
	/* C: int $0x81 */
	__asm__ volatile("int $0x81\n int3" ::: "memory");
	/* D: vsyscall time(&t) */
	{
		static volatile long t = 0;
		long r;
		__asm__ volatile("mov $0xffffffffff600400, %%rax\n lea %1, %%rdi\n call *%%rax\n" : "=a"(r), "=m"(t) :: "rdi", "rcx", "r11", "memory");
		__asm__ volatile("mov %0, %%rdi\n int3" :: "r"(t) : "rdi");
	}
	/* E: page fault: write to PROT_READ page, then read of unmapped address */
	{
		volatile char *p = ro_page;
		__asm__ volatile("mov %0, %%rbx\n movb $1, (%%rbx)\n int3" :: "r"(p) : "rbx", "memory");
		__asm__ volatile("mov $0x10000, %%rbx\n mov (%%rbx), %%al\n int3" ::: "rbx", "rax", "memory");
	}
	/* F: %gs:0 after the tracer set gs_base */
	{
		uint64_t v;
		__asm__ volatile("int3\n mov %%gs:0, %0\n mov %0, %%rdi\n int3" : "=r"(v) :: "rdi");
	}
	/* G: benchmark loop of syscalls */
	for (int i = 0; i < 100000; i++)
		__asm__ volatile("mov $0x2000005, %%eax\n syscall" ::: "rax", "rcx", "r11", "memory");
	__asm__ volatile("int3");
	_exit(0);
}

static pid_t pid;
static int st;
static struct user_regs_struct g;
static void wt(void) { if (waitpid(pid, &st, __WALL) != pid) { perror("waitpid"); exit(1); } }
static void regs(void) { ptrace(PTRACE_GETREGS, pid, 0, &g); }
static const char *stopdesc(void)
{
	static char b[64];
	if (WIFEXITED(st)) snprintf(b, sizeof b, "exited %d", WEXITSTATUS(st));
	else if (WIFSIGNALED(st)) snprintf(b, sizeof b, "killed by %d", WTERMSIG(st));
	else if (WSTOPSIG(st) == (SIGTRAP | 0x80)) snprintf(b, sizeof b, "SYSEMU syscall stop");
	else snprintf(b, sizeof b, "signal-stop %d event %d", WSTOPSIG(st), st >> 16);
	return b;
}
/* continue past an int3 marker stop with SYSEMU */
static void emu(int sig) { ptrace(PTRACE_SYSEMU, pid, 0, sig); wt(); }

static _Atomic uint32_t ping, pong;
static void *ponger(void *a)
{
	(void)a;
	uint32_t s = 0;
	for (;;) {
		while (atomic_load(&ping) == s) syscall(SYS_futex, &ping, FUTEX_WAIT_PRIVATE, s, NULL, NULL, 0);
		s = atomic_load(&ping);
		if (s == UINT32_MAX) return NULL;
		atomic_fetch_add(&pong, 1);
		syscall(SYS_futex, &pong, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
	}
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	FILE *y = fopen("/proc/sys/kernel/yama/ptrace_scope", "r");
	int ys = -1;
	if (y) { if (fscanf(y, "%d", &ys) != 1) ys = -1; fclose(y); }
	printf("uid=%d yama.ptrace_scope=%d\n", getuid(), ys);

	pid = fork();
	if (pid == 0) child();
	if (ptrace(PTRACE_SEIZE, pid, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL) < 0) { perror("SEIZE"); return 1; }
	wt();  /* SIGSTOP signal-delivery stop */
	ptrace(PTRACE_CONT, pid, 0, 0);
	wt();  /* int3 marker */
	emu(0);
	/* probe A */
	regs();
	printf("A syscall: %s rax=%#llx orig_rax=%#llx rdi=%#llx r10=%#llx r9=%#llx rcx==rip:%d r11=%#llx eflags=%#llx\n", stopdesc(),
	       g.rax, g.orig_rax, g.rdi, g.r10, g.r9, g.rcx == g.rip, g.r11, g.eflags);
	g.rax = 0x99; g.eflags |= 1; g.orig_rax = -1;
	ptrace(PTRACE_SETREGS, pid, 0, &g);
	emu(0);  /* -> int3 */
	regs();
	printf("A after resume: %s rax=%#llx CF=%llu (skipped: Linux would have returned -ENOSYS)\n", stopdesc(), g.rax, g.eflags & 1);
	emu(0);  /* B */
	regs();
	printf("B int $0x80: %s rax=%#llx orig_rax=%#llx rcx=%#llx rcx==rip:%d\n", stopdesc(), g.rax, g.orig_rax, g.rcx, g.rcx == g.rip);
	emu(0); emu(0);  /* past int3 -> C */
	siginfo_t si;
	ptrace(PTRACE_GETSIGINFO, pid, 0, &si);
	regs();
	printf("C int $0x81: %s si_code=%d (SI_KERNEL=%d) si_addr=%p rip-at-insn:%d\n", stopdesc(), si.si_code, SI_KERNEL, si.si_addr,
	       ((unsigned)ptrace(PTRACE_PEEKTEXT, pid, g.rip, 0) & 0xffff) == 0x81cd);
	g.rip += 2;
	ptrace(PTRACE_SETREGS, pid, 0, &g);
	emu(0); /* int3 */
	emu(0); /* D: vsyscall, then int3 with rdi = t */
	regs();
	printf("D vsyscall time(): next stop is %s, rdi(t written by Linux)=%lld  => vsyscall emulation bypasses SYSEMU\n", stopdesc(), (long long)g.rdi);
	emu(0); /* E1 */
	ptrace(PTRACE_GETSIGINFO, pid, 0, &si);
	regs();
	printf("E1 write to RO page: %s si_code=%d(ACCERR=%d) si_addr=%p si_errno=%d; siginfo has no error-code field\n", stopdesc(), si.si_code,
	       SEGV_ACCERR, si.si_addr, si.si_errno);
	g.rip += 3;  /* skip movb $1,(%rbx) (c6 03 01) */
	ptrace(PTRACE_SETREGS, pid, 0, &g);
	emu(0); emu(0); /* int3, E2 */
	ptrace(PTRACE_GETSIGINFO, pid, 0, &si);
	regs();
	printf("E2 read unmapped: %s si_code=%d(MAPERR=%d) si_addr=%p\n", stopdesc(), si.si_code, SEGV_MAPERR, si.si_addr);
	g.rip += 2;  /* mov (%rbx),%al = 8a 03 */
	ptrace(PTRACE_SETREGS, pid, 0, &g);
	emu(0); emu(0);  /* int3 x2 -> F first int3 */
	regs();
	g.gs_base = (unsigned long long)(uintptr_t)&gsval;
	ptrace(PTRACE_SETREGS, pid, 0, &g);
	emu(0);
	regs();
	printf("F gs_base via SETREGS: %%gs:0 read %#llx (expect %#llx) %s\n", g.rdi, (unsigned long long)gsval, g.rdi == gsval ? "OK" : "MISMATCH");
	/* G: benchmark SYSEMU round trip by the tracer itself */
	uint64_t t0 = now();
	int n = 0;
	for (;;) {
		ptrace(PTRACE_SYSEMU, pid, 0, 0);
		wt();
		if (WSTOPSIG(st) != (SIGTRAP | 0x80)) break;
		n++;
	}
	uint64_t dt = now() - t0;
	printf("G raw SYSEMU round trip (tracer=same thread, no regs access): %.2f us (%d iters)\n", dt / 1000.0 / n, n);
	kill(pid, SIGKILL);
	waitpid(pid, &st, __WALL);

	/* same but with GETREGS + SETREGS + GETREGSET xstate per stop, like the engine */
	pid = fork();
	if (pid == 0) { raise(SIGSTOP); for (int i = 0; i < 100000; i++) __asm__ volatile("mov $0x2000005, %%eax\n syscall" ::: "rax", "rcx", "r11", "memory"); _exit(0); }
	ptrace(PTRACE_SEIZE, pid, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL);
	wt();
	static uint8_t xs[4096] __attribute__((aligned(64)));
	t0 = now(); n = 0;
	ptrace(PTRACE_SYSEMU, pid, 0, 0);
	for (;;) {
		wt();
		if (!WIFSTOPPED(st) || WSTOPSIG(st) != (SIGTRAP | 0x80)) break;
		struct iovec iov = { xs, sizeof xs };
		ptrace(PTRACE_GETREGS, pid, 0, &g);
		ptrace(PTRACE_GETREGSET, pid, 0x202, &iov);
		g.rax = 0; g.orig_rax = -1;
		ptrace(PTRACE_SETREGS, pid, 0, &g);
		n++;
		ptrace(PTRACE_SYSEMU, pid, 0, 0);
	}
	dt = now() - t0;
	printf("G2 SYSEMU + GETREGS + GETREGSET(xstate) + SETREGS, same thread: %.2f us (%d iters)\n", dt / 1000.0 / n, n);
	kill(pid, SIGKILL);
	waitpid(pid, &st, __WALL);

	t0 = now();
	for (int i = 0; i < 1000000; i++) syscall(SYS_getppid);
	printf("H plain Linux syscall (getppid): %.3f us\n", (now() - t0) / 1000.0 / 1000000);

	pthread_t th;
	pthread_create(&th, NULL, ponger, NULL);
	t0 = now();
	const int N = 100000;
	for (int i = 0; i < N; i++) {
		uint32_t p = atomic_load(&pong);
		atomic_fetch_add(&ping, 1);
		syscall(SYS_futex, &ping, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
		while (atomic_load(&pong) == p) syscall(SYS_futex, &pong, FUTEX_WAIT_PRIVATE, p, NULL, NULL, 0);
	}
	printf("I futex ping-pong between two threads (handoff cost): %.2f us/round trip\n", (now() - t0) / 1000.0 / N);
	atomic_store(&ping, UINT32_MAX);
	syscall(SYS_futex, &ping, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
	pthread_join(th, NULL);
	return 0;
}
