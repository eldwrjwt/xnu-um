/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * a64run PROGRAM [ARGS]: runs an arm64 Darwin program on an x86_64 Darwin kernel. Threads, signals, system calls. */
#define _GNU_SOURCE
#include "run.h"
#include "um_a64sr.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#ifdef A64_SAY_TIME
#include <sys/resource.h>
#include <time.h>
#ifndef A64_FIRST_DIES
#error "A64_SAY_TIME needs A64_FIRST_DIES"
#endif
#endif
#include <sys/stat.h>
#ifdef __APPLE__
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#include <unistd.h>

static const char **g_env;	/* the environment as the kernel gave it to this process */
extern char a64r_begin[], a64r_sys[], a64r_skip[];

/* The arm64 kernel's signal frame (bsd/dev/arm/unix_signal.c, bsd/arm/_mcontext.h) */
struct gsiginfo { int32_t signo, err, code, pid; uint32_t uid; int32_t status; uint64_t addr, value; int64_t band; uint64_t pad[7]; };
struct gmctx {
	uint64_t far; uint32_t esr, exception;
	uint64_t x[31], sp, pc; uint32_t cpsr, flags;
	_Alignas(16) uint8_t v[32][16]; uint32_t fpsr, fpcr;
};
struct guctx { int32_t onstack; uint32_t sigmask; uint64_t ss_sp, ss_size; int32_t ss_flags, pad; uint64_t link, mcsize, mcontext; };
struct gframe { struct gsiginfo si; struct guctx uc; struct gmctx mc; };
_Static_assert(sizeof(struct gsiginfo) == 104 && sizeof(struct guctx) == 56 && offsetof(struct gframe, mc) == 160, "signal frame");
_Static_assert(offsetof(struct gmctx, v) == 288 && offsetof(struct gmctx, fpsr) == 800, "machine context");
#define MCSIZE 816

struct gact { uint64_t handler, tramp; uint32_t mask, flags; };

struct thr {
	struct a64_cpu *cpu;
	volatile uint32_t pending;		/* bit n-1: guest signal n was taken by the host handler */
	struct gsiginfo info[32];
	uint64_t alt_sp, alt_size;
	bool on_alt, alt_set;
	uint64_t token;
	uint32_t token32, diversifier;		/* for the signed registers of a signal frame, arm64e */
	uint32_t held;				/* SIGSEGV and SIGBUS as the guest blocked them; the host never blocks them */
	uint32_t kept;				/* of these two, sent by somebody while the guest blocks them: the kernel would keep them, here we do */
	bool waited;				/* a signal ended sigsuspend or pselect: the wait's mask is in force until its handler is called, old_mask comes back after it */
	uint32_t old_mask;
	/* start values of a new thread */
	struct a64_regs regs;
	uint64_t tsd;
	bool failed;				/* could not be set up: ends without running the program */
	/* a workqueue thread: its stack's lowest address, and what the program gave back with its return to the kernel */
	uint64_t wq_stack;
	int wq_want, wq_nevents;		/* the return operation that fits this call */
	void *wq_events;
	bool leave;				/* go back to the native libpthread */
	struct hold *hold;
};
static _Thread_local struct thr *me;
#define FAULT_SIGS (1u << (G_SIGSEGV - 1) | 1u << (G_SIGBUS - 1))

static struct gact g_act[33];
static int g_sigret;	/* ps_sigreturn_validation: 0 not decided, 1 on, 2 off; the first sigaction decides (kern_sig.c:472, 526) */
static pthread_mutex_t g_act_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t start, wqstart; uint32_t pthsize, tsd_off, self_off; bool done; } g_reg;
static struct image g_im, g_dy;
const char *g_path;
bool g_trace, g_check, g_jit, g_makes, g_started;
static uint32_t g_cache_mb = 128;
static bool g_dyld_default;	/* -D: do not ask dyld for a private shared cache, leave its variable unset */
static uint64_t g_amfi;
static bool g_amfi_asked;
static bool g_kinds;		/* -W */
bool g_stats;
static bool g_each;		/* the engine keeps a list with every block, 32 bytes each, never made smaller: not where memory is measured */
static bool g_hard;
static bool g_quiet;	/* a set-id program: descriptor 2 is its caller's, who may read no more than the program's name. Decided once, at the start */

/* The program can close descriptor 2 and get the number again for a file of its own: nothing is written there then. Files, terminals, pipes and local sockets have
 * a number of their own; an internet socket has 0 on XNU (pru_sense_null), so it can not be told from another one: a64run never writes to one. */
static struct stat g_err_file;
static bool g_err_known;
static bool err_open(void)
{
	struct stat s;
	return !g_err_known || (g_err_file.st_ino && !fstat(2, &s) && s.st_dev == g_err_file.st_dev && s.st_ino == g_err_file.st_ino && s.st_rdev == g_err_file.st_rdev);
}

void say(const char *fmt, ...)
{
	char b[600];
	va_list ap;
	if (g_quiet)
		return;
	va_start(ap, fmt);
	int n = snprintf(b, sizeof b, "a64run: ");
	n += vsnprintf(b + n, sizeof b - 1 - (size_t)n, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof b - 2)
		n = sizeof b - 2;
	b[n++] = '\n';
	const int was = errno;
	if (err_open() && write(2, b, (size_t)n)) {}
	errno = was;
}

_Noreturn void quit(const char *fmt, ...)
{
	char b[500];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	if (g_quiet) {
		const char *p = g_path ? strrchr(g_path, '/') : NULL;
		int n = snprintf(b, sizeof b, "a64run: %.255s: stopped\n", p ? p + 1 : g_path ? g_path : "a program");
		if (err_open() && write(2, b, (size_t)n)) {}
	}
	say("%s", b);
	_exit(126);
}

/* ---- signals ---- */

static uint64_t host_mask_to_guest(const sigset_t *s)
{
	uint32_t m = 0;
	for (int g = 1; g < 32; g++)
		if (host_sig(g) > 0 && sigismember(s, host_sig(g)) == 1)
			m |= 1u << (g - 1);
	return m;
}

static void guest_mask_to_host(uint32_t m, sigset_t *s)
{
	sigemptyset(s);
	for (int g = 1; g < 32; g++)
		if ((m & 1u << (g - 1)) && host_sig(g) > 0)
			sigaddset(s, host_sig(g));
}

static uint32_t get_mask(void)
{
	sigset_t s;
	pthread_sigmask(SIG_BLOCK, NULL, &s);
	return ((uint32_t)host_mask_to_guest(&s) & ~FAULT_SIGS) | me->held;
}

static void set_mask(uint32_t m)
{
	sigset_t s;
	me->held = m & FAULT_SIGS;
	guest_mask_to_host(m & ~FAULT_SIGS, &s);
	pthread_sigmask(SIG_SETMASK, &s, NULL);
	const uint32_t now = me->kept & ~m;
	if (now) {	/* as if the kernel sent them at this moment */
		me->kept &= ~now;
		__atomic_or_fetch(&me->pending, now, __ATOMIC_SEQ_CST);
		a64_kick(me->cpu);
	}
}

#ifdef A64_FIRST_DIES
/* A crash report of a translated program shows our registers, not the program's, and a service's descriptor 2 is mostly not the console; process 1 has none at all.
 * So one line about a death goes to the console, if this process may open it. The signal then does what it always did. TEST-ONLY. */
static int where(char *b, size_t size, const char *what, uint64_t a)
{
	a &= 0x7fffffffffff;	/* without a pointer's signature */
	const struct image *i = a >= g_im.lo && a < g_im.hi ? &g_im : a >= g_dy.lo && a < g_dy.hi ? &g_dy : NULL;
	const bool cache = !i && region_in() && a >= region_at() && a - UM_A64SR_BASE < region_size();
	return snprintf(b, size, "%s%s%#llx", what, i ? i == &g_im ? "program+" : "dyld+" : cache ? "cache+" : "", (unsigned long long)(a - (i ? i->header : cache ? region_at() : 0)));
}

/* /private/tmp/a64stack.PID, for this user only and never an older file or a link: its lines hold addresses. -1: none */
static int stack_file(void)
{
	static _Atomic int made;	/* the process that made it */
	char p[48];
	struct stat s;
	snprintf(p, sizeof p, "%s/a64stack.%d",
#ifdef __APPLE__
		"/private/tmp",
#else
		"/tmp",
#endif
		(int)getpid());
	int fd = open(p, O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd >= 0) {
		made = (int)getpid();
	} else if (made == (int)getpid() && (fd = open(p, O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC)) >= 0
		&& (fstat(fd, &s) || !S_ISREG(s.st_mode) || s.st_uid != geteuid() || s.st_nlink != 1 || s.st_mode & 077)) {
		close(fd);
		fd = -1;
	}
	return fd;
}

static void first_dies(int gsig, bool itself)	/* itself: the program sends the signal, nothing else was said about it */
{
	struct a64_regs r;
	uint32_t w;
	uint64_t f[2];
	char b[1100], word[12] = "unreadable";
	int n;
	struct stat c, e;
	if (g_quiet)
		return;
	a64_get_regs(me->cpu, &r);
	if (a64_copy_in(&w, r.pc, sizeof w))
		snprintf(word, sizeof word, "%08x", w);
	const char *name = g_path ? strrchr(g_path, '/') : NULL;
	n = snprintf(b, sizeof b, "a64run: process %d (%.60s) %s signal %d: pc %#llx", (int)getpid(), name ? name + 1 : g_path ? g_path : "?", itself ? "ends itself by" : "dies by", gsig,
		(unsigned long long)r.pc);
	n += where(b + n, sizeof b - (size_t)n, " = ", r.pc);
	n += snprintf(b + n, sizeof b - (size_t)n, ", instruction %s, x0 to x3 %#llx %#llx %#llx %#llx", word, (unsigned long long)r.x[0], (unsigned long long)r.x[1], (unsigned long long)r.x[2], (unsigned long long)r.x[3]);
	n += where(b + n, sizeof b - (size_t)n, ", x30 ", r.x[30]);
	n += snprintf(b + n, sizeof b - (size_t)n, ", called from");
	uint64_t fp = r.x[29];
	for (int i = 0; i < 16 && fp && !(fp & 15) && a64_copy_in(f, fp, sizeof f); i++) {
		n += where(b + n, sizeof b - (size_t)n, " ", f[1]);
		if (f[0] <= fp)
			break;
		fp = f[0];
	}
	b[n++] = '\n';		/* all of it is less than 900 bytes */
	const bool err = itself && err_open();
	if (err && write(2, b, (size_t)n)) {}
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	if (fd >= 0) {
		if (!(err && !fstat(fd, &c) && !fstat(2, &e) && c.st_rdev && c.st_rdev == e.st_rdev) && write(fd, b, (size_t)n)) {}	/* not twice */
		close(fd);
	} else if ((fd = stack_file()) >= 0) {
		if (write(fd, b, (size_t)n)) {}
		close(fd);
	}
}
#endif
#ifdef A64_SAY_TIME
/* MEASURING BUILD ONLY. One line on the console with what this process has translated so far: whenever the time has grown by a quarter (at least 20 ms), and before exit, exec, spawn and death.
 * Services mostly never exit, so the last line of each process counts. "translated" is time on the clock inside the translator, all threads added; the processor times are the whole process's. */
static struct a64_stats g_time_from;	/* a child of fork starts with its parent's figures */
static uint64_t g_time_next = 20000000, g_time_born;
static atomic_flag g_time_busy = ATOMIC_FLAG_INIT;
static uint64_t time_now(void)
{
	struct timespec c;
	clock_gettime(CLOCK_MONOTONIC, &c);
	return (uint64_t)c.tv_sec * 1000000000 + (uint64_t)c.tv_nsec;
}

static void say_time(const char *when)	/* NULL: only if it is due */
{
	struct a64_stats s;
	struct rusage u;
	struct a64_saved_use f = { 0 };	/* all 0 if another thread keeps the lock */
	char b[2000];	/* save_made_text with every source and reason */
	const int was = errno;
	if (g_quiet)
		return;
	a64_get_stats(&s);
	const uint64_t ns = s.translate_ns - g_time_from.translate_ns;
	if ((!when && ns < g_time_next) || atomic_flag_test_and_set(&g_time_busy))
		return;
	if (when || ns >= g_time_next) {
		g_time_next = ns + (ns / 4 > 20000000 ? ns / 4 : 20000000);
		getrusage(RUSAGE_SELF, &u);
		a64_saved_figures(&f);
		const char *name = g_path ? strrchr(g_path, '/') : NULL;
		const int n = snprintf(b, sizeof b, "a64run: time: process %d (%.60s) %s: translated %llu us, %llu blocks, %llu bytes; processor user %llu us, system %llu us; alive %llu us; from files %llu units, %llu blocks, %llu bytes in %llu us, looked up %llu, units refused: %llu no page, %llu page differs, %llu damaged, %llu no room; give-backs %llu, longest %llu us, own time %llu us, over 1 ms %llu, of own time %llu\n", (int)getpid(),
			name ? name + 1 : g_path ? g_path : "?", when ? when : "runs", (unsigned long long)ns / 1000, (unsigned long long)(s.blocks - g_time_from.blocks),
			(unsigned long long)(s.code_bytes - g_time_from.code_bytes), (unsigned long long)u.ru_utime.tv_sec * 1000000 + (unsigned long long)u.ru_utime.tv_usec,
			(unsigned long long)u.ru_stime.tv_sec * 1000000 + (unsigned long long)u.ru_stime.tv_usec, (unsigned long long)(time_now() - g_time_born) / 1000,
			(unsigned long long)f.units, (unsigned long long)f.blocks, (unsigned long long)f.bytes, (unsigned long long)f.ns / 1000, (unsigned long long)f.asked,
			(unsigned long long)f.no_page, (unsigned long long)f.other_page, (unsigned long long)f.bad, (unsigned long long)f.no_room,
			(unsigned long long)f.gives, (unsigned long long)f.give_most / 1000, (unsigned long long)f.give_own_most / 1000, (unsigned long long)f.give_over, (unsigned long long)f.give_own_over);
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
		if (fd < 0)
			fd = stack_file();
		if (fd >= 0) {
			if (write(fd, b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1) < 0 || !when || write(fd, b, save_made_text(b, sizeof b, &f))) {}
			close(fd);
		}
	}
	atomic_flag_clear(&g_time_busy);
	errno = was;
}

static void time_child(void)
{
	a64_get_stats(&g_time_from);
	g_time_next = 20000000;
	g_time_born = time_now();
	atomic_flag_clear(&g_time_busy);
}
#endif
static _Noreturn void die_by(int gsig)
{
	sigset_t s;
#ifdef A64_FIRST_DIES
	first_dies(gsig, false);
#endif
#ifdef A64_SAY_TIME
	say_time("dies");
#endif
	signal(host_sig(gsig), SIG_DFL);
	sigemptyset(&s);
	sigaddset(&s, host_sig(gsig));
	pthread_sigmask(SIG_UNBLOCK, &s, NULL);
	kill(getpid(), host_sig(gsig));
	for (;;)
		pause();
}

#ifdef A64_FIRST_DIES
#define G_SIGINFO 29
static void stacks_asked(uint64_t *rip);
#endif
static void on_signal(int hs, siginfo_t *si, void *ucv)
{
#ifdef __APPLE__
	uint64_t *rip = (uint64_t *)&((ucontext_t *)ucv)->uc_mcontext->__ss.__rip;
	bool sent = (hs == SIGSEGV || hs == SIGBUS) && si->si_pid != 0;
#else
	uint64_t *rip = (uint64_t *)&((ucontext_t *)ucv)->uc_mcontext.gregs[REG_RIP];
	bool sent = si->si_code <= 0;
#endif
	int gs = guest_sig(hs);
	if (hs == SIGSEGV || hs == SIGBUS) {
		if (!sent && a64_host_fault(gs, si->si_code, (uint64_t)si->si_addr, ucv))
			return;
		if (!sent || !me) {
			char b[512];
			int n = snprintf(b, sizeof b, "a64run: %s: own fault: signal %d at %p, address %p\n", g_path ? g_path : "?", hs, (void *)*rip, si->si_addr);
			if (!g_quiet && err_open() && write(2, b, (size_t)n)) {}
			signal(hs, SIG_DFL);
			return;
		}
	}
#ifdef A64_FIRST_DIES
	if (gs == G_SIGINFO && g_act[gs].handler <= 1) {
		const int was = errno;
		stacks_asked(rip);
		errno = was;
		return;
	}
#endif
	struct thr *t = me;
	if (!t || gs < 1 || gs > 31)
		return;
	struct gsiginfo *gi = &t->info[gs];
	memset(gi, 0, sizeof *gi);
	gi->signo = gs;
	gi->code = si->si_code;
	gi->pid = si->si_pid;
	gi->uid = si->si_uid;
	gi->status = gs == 20 ? si->si_status : 0;
	__atomic_or_fetch(&t->pending, 1u << (gs - 1), __ATOMIC_SEQ_CST);
	if (*rip >= (uint64_t)a64r_begin && *rip <= (uint64_t)a64r_sys)
		*rip = (uint64_t)a64r_skip;
	a64_kick(t->cpu);
}

static void host_action(int gs, uint64_t handler)
{
	struct sigaction sa;
	int hs = host_sig(gs);
	if (hs <= 0 || hs == SIGSEGV || hs == SIGBUS)
		return; /* always ours; the default is applied at delivery */
	memset(&sa, 0, sizeof sa);
	if (handler > 1) {
		sa.sa_sigaction = on_signal;
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK | (g_act[gs].flags & 8 ? SA_NOCLDSTOP : 0) | (g_act[gs].flags & 0x20 ? SA_NOCLDWAIT : 0);
		sigfillset(&sa.sa_mask);
#ifdef A64_FIRST_DIES
	} else if (gs == G_SIGINFO && !g_quiet) {	/* the program does nothing with it: ours. Calls go on; a fault while a stack is read must still arrive */
		sa.sa_sigaction = on_signal;
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
		sigfillset(&sa.sa_mask);
		sigdelset(&sa.sa_mask, SIGSEGV);
		sigdelset(&sa.sa_mask, SIGBUS);
#endif
	} else {
		sa.sa_handler = handler ? SIG_IGN : SIG_DFL;
	}
	sigaction(hs, &sa, NULL);
}

static int do_sigaction(int gs, uint64_t act, uint64_t old)
{
	struct gact n, o;
	if (gs < 1 || gs > 31 || ((gs == G_SIGKILL || gs == G_SIGSTOP) && act))
		return G_EINVAL;
	if (act && !a64_copy_in(&n, act, sizeof n))
		return G_EFAULT;
	if (act && n.tramp)	/* kern_sig.c:277; the handler itself goes to the trampoline as it is */
		n.tramp = a64_auth(n.tramp, A64_IA, 0);
	pthread_mutex_lock(&g_act_lock);
	o = g_act[gs];
	if (act) {
		if (!g_sigret)
			g_sigret = n.flags & 0x400 ? 1 : 2;	/* SA_VALIDATE_SIGRETURN_FROM_SIGTRAMP */
		n.flags &= 0x7f;	/* SA_USERSPACE_MASK */
		g_act[gs] = n;
		host_action(gs, n.handler);
	}
	pthread_mutex_unlock(&g_act_lock);
	/* the old action has no trampoline field: handler, mask, flags */
	struct { uint64_t handler; uint32_t mask, flags; } out = { o.handler, o.mask, o.flags };
	if (old && !a64_copy_out(old, &out, sizeof out))
		return G_EFAULT;
	return 0;
}

/* XNU runs a program that is not arm64e with the four address keys off, system libraries included (kern_exec.c:2038-2043, mach_loader.c:764): PAC and
 * AUT instructions leave the pointer as it is. Without -K arm64e programs run like that too. Then a corrupted pointer inside the program is not caught. */
bool g_exact;
bool signs_pointers(bool arm64e) { return g_exact && arm64e; }

/* The registers of a signal frame as an arm64e program sees them (osfmk/arm64/status.c machine_thread_state_convert_to_user and
 * _from_user, with the flags sendsig and sigreturn pass; mach/arm/_structs.h for the values). Without pointer signing it gets them
 * unsigned, marked so, as XNU does it for a plain arm64 program. The modifiers are ptrauth_string_discriminator of the names. */
enum { D_PC = 0x7481, D_LR = 0x77d3, D_SP = 0xcbed, D_FP = 0x4517, D_UCTX = 0xd4a6, D_NONCE = 0xb743 };
enum { F_NOAUTH = 1, F_IB_LR = 2, F_KPC = 4, F_KLR = 8 };
#define F_DIVERSIFIER 0xff000000u
#define F_PC_TOKEN 0xf0000u
#define F_LR_TOKEN 0xf00000u

static uint32_t frame_token(uint64_t ptr)
{
	return (uint32_t)(a64_sign(ptr ^ me->token32, A64_DA, D_NONCE) >> 32);
}

/* Signed with a return address key? Then some bit above the address differs from bit 55. */
static bool has_signature(uint64_t p)
{
	uint64_t top = 0xffff800000000000ull;
	return (p & top) != (p >> 55 & 1 ? top : 0);
}

static void sign_frame(struct gmctx *mc)
{
	uint64_t *fp = &mc->x[29], *lr = &mc->x[30];
	if (!signs_pointers(g_im.arm64e)) {
		mc->flags = F_NOAUTH;
		return;
	}
	mc->flags = F_KPC | F_KLR | (me->diversifier & F_DIVERSIFIER) | (*lr && has_signature(*lr) ? F_IB_LR : 0);
	if (mc->pc)
		mc->pc = a64_sign(mc->pc, A64_IA, D_PC);
	if (*lr && !(mc->flags & F_IB_LR))
		*lr = a64_sign(*lr, A64_IA, D_LR);
	if (mc->sp)
		mc->sp = a64_sign(mc->sp, A64_DA, D_SP);
	if (*fp)
		*fp = a64_sign(*fp, A64_DA, D_FP);
	mc->flags |= (frame_token(mc->pc) & F_PC_TOKEN) | (frame_token(*lr) & F_LR_TOKEN);
}

/* False: a token does not match. A bad pointer becomes an address that can not be used, as on hardware. */
static bool check_frame(struct gmctx *mc)
{
	uint64_t *fp = &mc->x[29], *lr = &mc->x[30], div = 0;
	if (!signs_pointers(g_im.arm64e))
		return true;
	mc->flags &= ~(uint32_t)F_NOAUTH;
	if ((mc->flags & F_IB_LR) && !has_signature(*lr))
		mc->flags &= ~(uint32_t)F_IB_LR;
	if (g_sigret != 2) {
		if ((mc->flags & F_KPC) && ((frame_token(mc->pc) ^ mc->flags) & F_PC_TOKEN))
			return false;
		if ((mc->flags & F_KLR) && ((frame_token(*lr) ^ mc->flags) & F_LR_TOKEN))
			return false;
		div = me->diversifier & F_DIVERSIFIER;
	}
	if (mc->pc)
		mc->pc = a64_auth(mc->pc, A64_IA, mc->flags & F_KPC || !div ? D_PC : div | (uint64_t)D_PC << 48);
	if (*lr && !(mc->flags & F_IB_LR))
		*lr = a64_auth(*lr, A64_IA, mc->flags & F_KLR || !div ? D_LR : div | (uint64_t)D_LR << 48);
	if (mc->sp)
		mc->sp = a64_auth(mc->sp, A64_DA, D_SP);
	if (*fp)
		*fp = a64_auth(*fp, A64_DA, D_FP);
	return true;
}

static uint64_t uctx_token(uint64_t uctx)
{
	return (signs_pointers(g_im.arm64e) && uctx ? a64_sign(uctx, A64_DA, D_UCTX) : uctx) ^ me->token;
}

/* The callers by their frame pointers, most of them at the most. A signature in a return address is taken away. */
static int frames(char *b, size_t size, uint64_t fp, int most)
{
	int n = 0;
	uint64_t f[2];
	b[0] = 0;
	for (int i = 0; i < most && n < (int)size - 20 && fp && !(fp & 7) && a64_copy_in(f, fp, sizeof f); i++) {
		n += snprintf(b + n, size - (size_t)n, " %#llx", (unsigned long long)(f[1] & 0x7fffffffffffull));
		if (f[0] <= fp)
			break;
		fp = f[0];
	}
	return n;
}

void guest_callers(uint64_t c[4]) { guest_stack(c, 4); }

void guest_stack(uint64_t *c, int n)
{
	struct a64_regs r;
	uint64_t f[2];
	if (!me) {	/* a64run's own request before the program's first thread is there (make_stack) or after a thread's end */
		memset(c, 0, (size_t)n * sizeof *c);
		return;
	}
	a64_get_regs(me->cpu, &r);
	c[0] = r.x[30] & 0x7fffffffffffull;
	uint64_t fp = r.x[29];
	for (int i = 1; i < n; i++) {
		c[i] = 0;
		if (!fp || (fp & 7) || !a64_copy_in(f, fp, sizeof f))
			fp = 0;
		else
			c[i] = f[1] & 0x7fffffffffffull, fp = f[0] > fp ? f[0] : 0;
	}
}

bool guest_memory(uint64_t a)
{
	return mem_owns(a) || (a >= g_im.lo && a < g_im.hi) || (a >= g_dy.lo && a < g_dy.hi) || (region_in() && a >= UM_A64SR_BASE && a - UM_A64SR_BASE < region_size());
}

static void say_frames(const struct a64_regs *r)	/* for the line about a deadly signal */
{
	char b[440];
	int n = frames(b, sizeof b, r->x[29], 20);
	say("%s: program at %#llx, shared cache at %#llx, called from%s", g_path, (unsigned long long)g_im.header, (unsigned long long)region_at(), n ? b : " nowhere");
	if (mem_shortened())
		say("%s: %llu frees were passed on without the unmapped rest of their last 16 KiB", g_path, (unsigned long long)mem_shortened());
	if (mem_advised())
		say("%s: %llu madvise calls were passed on without the unmapped rest of their last 16 KiB", g_path, (unsigned long long)mem_advised());
}

/* The rights of the four 4 KiB pages around a bad address, as the kernel has them now; - means that nothing is mapped. */
static void say_there(uint64_t far)
{
	char b[40];
	int n = 0;
	for (uint64_t at = far & ~0x3fffull, i = 0; i < 4; i++) {
		int prot = 0;
		n += host_region(at + i * 4096, &prot) ? snprintf(b + n, sizeof b - (size_t)n, " %d", prot & 7) : snprintf(b + n, sizeof b - (size_t)n, " -");
	}
	say("%s: the kernel's rights for the 4 KiB pages from %#llx:%s", g_path, (unsigned long long)(far & ~0x3fffull), b);
}

/* Make the guest run its handler for gi->signo. far and esr describe a fault, 0 otherwise. The thread is at an exact point. */
static void deliver(struct gsiginfo *gi, uint64_t far, uint32_t esr, bool fault)
{
	struct thr *t = me;
	struct gframe f;
	struct a64_regs r;
	int gs = gi->signo;
	uint32_t mask = get_mask();
	pthread_mutex_lock(&g_act_lock);
	struct gact a = g_act[gs];
	if (a.handler > 1 && (a.flags & G_SA_RESETHAND)) {
		g_act[gs].handler = 0;
		host_action(gs, 0);
	}
	pthread_mutex_unlock(&g_act_lock);
	if (fault && (a.handler <= 1 || (mask & 1u << (gs - 1)))) {
		a64_get_regs(t->cpu, &r);
		say("%s: signal %d, address %#llx, pc %#llx, lr %#llx", g_path, gs, (unsigned long long)far, (unsigned long long)r.pc,
			(unsigned long long)r.x[30]);
		if (gs == G_SIGSEGV || gs == G_SIGBUS)
			say_there(far);
		say_frames(&r);
		for (int i = 0; i < 32; i += 8) {
			const uint64_t *x = r.x + i;
			say("%s: x%d to x%d: %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx", g_path, i, i + 7, (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2],
				(unsigned long long)x[3], (unsigned long long)x[4], (unsigned long long)x[5], (unsigned long long)x[6], (unsigned long long)(i == 24 ? r.sp : x[7]));
		}
		if (g_places) {
			place_last(far);
			place_end();
		}
		die_by(gs);
	}
	if (a.handler == 1)
		return;
	if (a.handler == 0) {	/* the guest took its handler away after the host had accepted the signal: default action */
		if (gs == G_SIGSEGV || gs == G_SIGBUS)	/* sent by somebody; on_signal always stays installed for these two, so sending it again would never end */
			die_by(gs);
		pthread_kill(pthread_self(), host_sig(gs));
		return;
	}

	a64_get_regs(t->cpu, &r);
	memset(&f, 0, sizeof f);
	bool alt = t->alt_set && !t->on_alt && (a.flags & G_SA_ONSTACK);
	uint64_t sp = alt ? t->alt_sp + t->alt_size : r.sp;
	sp = (sp - sizeof f - 128) & ~15ull;
	f.uc.onstack = t->on_alt;
	f.uc.sigmask = t->waited ? t->old_mask : mask;	/* postsig, UT_SAS_OLDMASK */
	t->waited = false;
	f.uc.ss_sp = sp;
	f.uc.ss_size = alt ? t->alt_size : 0;
	f.uc.ss_flags = t->on_alt;
	f.uc.mcsize = MCSIZE;
	f.uc.mcontext = sp + offsetof(struct gframe, mc);
	f.si = *gi;
	if (fault) {
		f.si.addr = far;
		f.si.code = gs == G_SIGSEGV ? 2 : 1;
	} else {
		f.si.addr = r.pc;
	}
	f.si.pad[0] = r.sp;
	f.mc.far = far;
	f.mc.esr = esr;
	memcpy(f.mc.x, r.x, sizeof r.x);
	f.mc.sp = r.sp;
	f.mc.pc = r.pc;
	f.mc.cpsr = r.nzcv;
	memcpy(f.mc.v, r.v, sizeof r.v);
	f.mc.fpsr = r.fpsr;
	f.mc.fpcr = r.fpcr;
	if (!t->token) {
		host_random(&t->token, sizeof t->token);
		host_random(&t->token32, sizeof t->token32);
		do
			host_random(&t->diversifier, sizeof t->diversifier);
		while (!(t->diversifier & F_DIVERSIFIER));
	}
	sign_frame(&f.mc);
	if (!a64_copy_out(sp, &f, sizeof f)) {
		say("%s: no stack for signal %d (sp %#llx)", g_path, gs, (unsigned long long)r.sp);
		die_by(G_SIGILL);
	}
	if (alt)
		t->on_alt = true;
	r.x[0] = a.handler;
	r.x[1] = a.flags & G_SA_SIGINFO ? 30 : 1;
	r.x[2] = (uint64_t)gs;
	r.x[3] = sp;
	r.x[4] = sp + offsetof(struct gframe, uc);
	r.x[5] = uctx_token(r.x[4]);
	r.sp = sp;
	r.pc = a.tramp;
	r.nzcv = 0;
	a64_set_regs(t->cpu, &r);
	a64_clear_exclusive(t->cpu);
	set_mask(mask | a.mask | (a.flags & G_SA_NODEFER ? 0 : 1u << (gs - 1)));
}

static void deliver_pending(void)
{
	struct thr *t = me;
	while (t->pending) {
		sigset_t all, old;
		struct gsiginfo gi;
		sigfillset(&all);
		pthread_sigmask(SIG_SETMASK, &all, &old);
		int gs = __builtin_ctz(t->pending) + 1;
		gi = t->info[gs];
		__atomic_and_fetch(&t->pending, ~(1u << (gs - 1)), __ATOMIC_SEQ_CST);
		pthread_sigmask(SIG_SETMASK, &old, NULL);
		if (me->held & FAULT_SIGS & 1u << (gs - 1))
			t->kept |= 1u << (gs - 1);
		else if (get_mask() & 1u << (gs - 1))
			pthread_kill(pthread_self(), host_sig(gs)); /* masked by an earlier handler of this round: the kernel keeps it */
		else
			deliver(&gi, 0, 0, false);
	}
	if (t->waited) {	/* no handler was called */
		t->waited = false;
		set_mask(t->old_mask);
	}
}

/* ---- restartable ranges (osfmk/kern/restartable.c): code that is started again when another thread asks for it while it runs ---- */

struct rr { uint64_t at; uint16_t len, recovery; uint32_t flags; };
static struct rr g_rr[64];
static _Atomic uint32_t g_nrr;	/* set once, while the program has one thread, as in the kernel */

static void rr_reset(uint64_t *pc)	/* strictly inside, as _ranges_lookup */
{
	for (uint32_t i = 0; i < g_nrr; i++)
		if (*pc > g_rr[i].at && *pc < g_rr[i].at + g_rr[i].len) {
			*pc = g_rr[i].at + g_rr[i].recovery;
			return;
		}
}

/* After the kernel's own answer to Mach message 8000 (register) or 8001 (synchronize) to this task. asked = the request's ranges. */
static void rr_message(uint32_t id, uint64_t buf, const struct rr *asked, uint32_t n)
{
	uint32_t h[9];
	if (!a64_copy_in(h, buf, sizeof h) || h[5] != id + 100 || h[8])	/* the kernel refused it */
		return;
	if (id == 8001) {
		if (g_nrr)
			a64_visit(rr_reset);
		return;
	}
	memcpy(g_rr, asked, n * sizeof *g_rr);
	g_nrr = n;
	if (g_check)
		say("check: %u restartable ranges registered, the first at %#llx, %u bytes", n, (unsigned long long)g_rr[0].at, g_rr[0].len);
}

static uint32_t rr_asked(const uint64_t a[8], struct rr r[64], uint32_t *n)	/* the message's number if it is one of the two, else 0 */
{
	uint32_t id = (uint32_t)(a[4] >> 32);
	*n = 0;
	if ((id != 8000 && id != 8001) || (uint32_t)a[3] != host_task_port() || (a[1] & 3) != 3)
		return 0;
	if (id == 8000 && (!a64_copy_in(n, a[0] + 32, 4) || !*n || *n > 64 || !a64_copy_in(r, a[0] + 36, *n * sizeof *r)))
		return 0;		/* the kernel refuses it */
	return id;
}

static int do_sigreturn(uint64_t uctx, uint32_t style, uint64_t token)
{
	struct thr *t = me;
	struct guctx uc;
	struct gmctx mc;
	struct a64_regs r;
	if (style == 0x40000000) {	/* UC_SET_ALT_STACK */
		t->on_alt = true;
		return 0;
	}
	if (style == 0x80000000) {	/* UC_RESET_ALT_STACK */
		t->on_alt = false;
		return 0;
	}
	if (!a64_copy_in(&uc, uctx, sizeof uc) || !a64_copy_in(&mc, uc.mcontext, MCSIZE))
		return G_EFAULT;
	/* As in stock, these two are set before the token is looked at, and stay when it is wrong. */
	t->on_alt = uc.onstack & 1;
	set_mask(uc.sigmask);
	if ((g_sigret != 2 && token != uctx_token(uctx)) || !check_frame(&mc))
		return G_EINVAL;
	memcpy(r.x, mc.x, sizeof r.x);
	r.sp = mc.sp;
	r.pc = mc.pc;
	rr_reset(&r.pc);		/* a signal's saved place, each time, as the kernel */
	r.nzcv = mc.cpsr;
	memcpy(r.v, mc.v, sizeof r.v);
	r.fpsr = mc.fpsr;
	r.fpcr = mc.fpcr;
	a64_set_regs(t->cpu, &r);
	a64_clear_exclusive(t->cpu);
	return -2; /* registers are complete */
}

/* ---- the program suspends its own threads (thread_suspend, thread_resume, thread_get_state) ----
 * The kernel would stop a thread anywhere, also while it holds a lock of a64run or of the native libraries, and would answer with x86_64 registers. So
 * these three messages are answered here. A thread stops where its registers are the program's: between two blocks, or before the result of a system
 * call reaches it. A thread that waits in the kernel stays there; it counts as stopped, as it can not come back into the program.
 * All other messages about threads go to the kernel, thread_set_state too, whose rules depend on the program's rights. */
enum { H_RUN, H_OUT, H_PARKED, H_GONE };	/* in translated code or in a64run; in the kernel for the program; stopped; ended */
struct hold {
	struct hold *next;
	struct thr *t;
	uint32_t port, refs;			/* refs: threads that wait for this one */
	_Atomic uint32_t count, where;		/* count changes only under the lock */
};
static struct hold *g_holds;
static pthread_mutex_t g_hold_lock = PTHREAD_MUTEX_INITIALIZER;	/* innermost: nothing else is taken under it */
static pthread_cond_t g_hold_cond = PTHREAD_COND_INITIALIZER;

static void hold_new(struct thr *t, uint32_t port)
{
	struct hold *h = calloc(1, sizeof *h);
	if (!h)
		quit("out of memory");
	h->t = t;
	h->port = port;
	h->where = H_OUT;
	t->hold = h;
	pthread_mutex_lock(&g_hold_lock);
	h->next = g_holds;
	g_holds = h;
	pthread_mutex_unlock(&g_hold_lock);
}

/* Either this thread sees the count, or the one that raised it sees H_OUT: both are written before the other is read. */
static void hold_out(struct thr *t)
{
	t->hold->where = H_OUT;
	if (t->hold->count) {
		pthread_mutex_lock(&g_hold_lock);
		pthread_cond_broadcast(&g_hold_cond);
		pthread_mutex_unlock(&g_hold_lock);
	}
}

static void hold_park(struct thr *t)
{
	struct hold *h = t->hold;
	pthread_mutex_lock(&g_hold_lock);
	h->where = H_PARKED;
	pthread_cond_broadcast(&g_hold_cond);
	while (h->count)
		pthread_cond_wait(&g_hold_cond, &g_hold_lock);
	h->where = H_RUN;
	pthread_mutex_unlock(&g_hold_lock);
}

static void hold_in(struct thr *t)	/* before anything of the program is touched again */
{
	t->hold->where = H_RUN;
	if (t->hold->count)
		hold_park(t);
}

static void hold_end(struct thr *t)
{
	struct hold *h = t->hold, **p = &g_holds;
	pthread_mutex_lock(&g_hold_lock);
	while (*p != h)
		p = &(*p)->next;
	*p = h->next;
	h->where = H_GONE;
	pthread_cond_broadcast(&g_hold_cond);
	if (!h->refs)
		free(h);
	pthread_mutex_unlock(&g_hold_lock);
}

#ifdef A64_FIRST_DIES
static atomic_flag g_stacks_busy = ATOMIC_FLAG_INIT;	/* of stacks(), below */
static _Atomic bool g_stacks_want;
#endif

static void hold_child(void)		/* of fork: this thread is the only one, and nobody waits for it */
{
	g_hold_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
	g_hold_cond = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
	for (struct hold *h = g_holds, *n; h; h = n) {
		n = h->next;
		if (h != me->hold)
			free(h);
	}
	g_holds = me->hold;
	g_holds->next = NULL;
	g_holds->port = host_thread_port();
	g_holds->count = g_holds->refs = 0;
#ifdef A64_FIRST_DIES
	atomic_flag_clear(&g_stacks_busy);	/* the thread that was printing is not here */
	g_stacks_want = false;
#endif
}

/* The lock is held. Raises h's count and waits until it stands or is gone. While this thread waits, others may stop it. False: it is gone, and so is h. */
static bool hold_stop(struct hold *h)
{
	h->count++;
	if (h == me->hold)
		return true;		/* stops at the end of its call */
	if (h->where != H_RUN)
		return h->where != H_GONE;
	h->refs++;
	me->hold->where = H_OUT;
	pthread_cond_broadcast(&g_hold_cond);
	a64_kick(h->t->cpu);
	while (h->where == H_RUN)
		pthread_cond_wait(&g_hold_cond, &g_hold_lock);
	const bool there = h->where != H_GONE;
	if (!--h->refs && !there)
		free(h);
	return there;
}

static void hold_free(struct hold *h)
{
	if (!--h->count)
		pthread_cond_broadcast(&g_hold_cond);
}

#ifdef A64_FIRST_DIES
/* Signal 29 to a program that does not use it itself: one line per thread with its arm64 stack, and the program goes on. TEST-ONLY. A thread in translated code is stopped for a moment
 * as thread_suspend does it; one that has not come out after a second is printed with the registers it last left there. A thread in the kernel stays there. */
static void stacks(void)	/* this thread counts as out (H_OUT) and holds no lock */
{
	enum { MOST = 128, DEEP = 40 };
	uint32_t port[MOST];
	uint64_t pc[DEEP], f[2];
	char b[2200];
	int n = 0;
	if (atomic_flag_test_and_set(&g_stacks_busy))
		return;
	const int fd = stack_file();
	const char *name = g_path ? strrchr(g_path, '/') : NULL;
	pthread_mutex_lock(&g_hold_lock);
	for (struct hold *h = g_holds; h && n < MOST; h = h->next)
		port[n++] = h->port;
	pthread_mutex_unlock(&g_hold_lock);
	for (int i = 0; i < n && fd >= 0; i++) {
		struct hold *h;
		struct a64_regs r;
		int deep = 0;
		pthread_mutex_lock(&g_hold_lock);
		for (h = g_holds; h && h->port != port[i]; h = h->next)
			;
		if (!h) {
			pthread_mutex_unlock(&g_hold_lock);
			continue;
		}
		const bool own = h == me->hold;
		if (!own)
			h->count++;
		if (!own && h->where == H_RUN && h->t->cpu) {
			struct timespec until;
			clock_gettime(CLOCK_REALTIME, &until);
			until.tv_sec++;
			h->refs++;
			a64_kick(h->t->cpu);
			while (h->where == H_RUN && !pthread_cond_timedwait(&g_hold_cond, &g_hold_lock, &until))
				;
			const bool gone = h->where == H_GONE;
			if (!--h->refs && gone)
				free(h);
			if (gone) {
				pthread_mutex_unlock(&g_hold_lock);
				continue;
			}
		}
		const uint32_t at = h->where;
		if (h->t->cpu)
			a64_get_regs(h->t->cpu, &r);
		else
			r = h->t->regs;
		for (uint64_t fp = r.x[29]; deep < DEEP && fp && !(fp & 15) && a64_copy_in(f, fp, sizeof f); fp = f[0]) {
			pc[deep++] = f[1];
			if (f[0] <= fp)
				break;
		}
		if (!own)
			hold_free(h);
		pthread_mutex_unlock(&g_hold_lock);
		int k = snprintf(b, sizeof b, "a64run: process %d (%.60s) thread %d of %d, %s", (int)getpid(), name ? name + 1 : g_path ? g_path : "?", i + 1, n,
			at == H_RUN ? "did not stop, last known" : at == H_PARKED ? "was running" : "outside, last call");
		if (at == H_OUT)
			k += snprintf(b + k, sizeof b - (size_t)k, " %d", (int)r.x[16]);
		k += where(b + k, sizeof b - (size_t)k, ": pc ", r.pc);
		k += where(b + k, sizeof b - (size_t)k, ", x30 ", r.x[30]);
		k += snprintf(b + k, sizeof b - (size_t)k, ", called from");
		for (int j = 0; j < deep; j++)
			k += where(b + k, sizeof b - (size_t)k, " ", pc[j]);
		b[k++] = '\n';		/* less than 1,300 bytes */
		if (write(fd, b, (size_t)k)) {}
	}
	if (fd >= 0)
		close(fd);
	atomic_flag_clear(&g_stacks_busy);
}

/* In the signal handler. A thread at the system call it makes for the program holds no lock of ours or of libc: it prints at once, and the call goes on. Any other thread does it on its way
 * round the loop; if that one goes to sleep in the kernel first, the next signal finds it there. */
static void stacks_asked(uint64_t *rip)
{
	if (me && me->hold && me->hold->where == H_OUT && *rip >= (uint64_t)a64r_begin && *rip <= (uint64_t)a64r_sys + 2) {
		stacks();
		/* a sent SIGSEGV or SIGBUS may have come meanwhile and did not see the call: it must not sleep then. None can come between here and the return, which sets the old mask */
		sigset_t all;
		sigfillset(&all);
		pthread_sigmask(SIG_SETMASK, &all, NULL);
		if (me->pending && *rip >= (uint64_t)a64r_begin && *rip <= (uint64_t)a64r_sys)
			*rip = (uint64_t)a64r_skip;
		return;
	}
	g_stacks_want = true;
	if (me)
		a64_kick(me->cpu);
}
#endif

static void sign_frame(struct gmctx *mc);

/* The kernel's answer for an arm64 thread (osfmk/arm64/status.c, machine_thread_get_state). s has room for 132 words; n: room the caller has, then the length. */
static uint32_t hold_state(const struct hold *h, uint32_t flavor, uint32_t *s, uint32_t *n)
{
	enum { UNIFIED = 1, STATE64 = 6, EXCEPTION64 = 7, NEON64 = 17, KR_ARGUMENT = 4 };
	const uint32_t need = flavor == UNIFIED ? 70 : flavor == STATE64 ? 68 : flavor == EXCEPTION64 ? 4 : flavor == NEON64 ? 132 : 0;
	struct a64_regs r;
	if (!need)
		quit("the program asks for the registers of a thread in form %u, which is not supported yet", flavor);
	if (*n < need)
		return KR_ARGUMENT;
	*n = need;
	memset(s, 0, need * 4);
	if (h->t->cpu)
		a64_get_regs(h->t->cpu, &r);
	else
		r = h->t->regs;		/* it has not started yet */
	if (flavor == NEON64) {
		memcpy(s, r.v, 512);
		s[128] = r.fpsr;
		s[129] = r.fpcr;
	} else if (flavor != EXCEPTION64) {	/* that one tells about the last fault: none */
		struct gmctx mc = { .sp = r.sp, .pc = r.pc, .cpsr = r.nzcv };
		memcpy(mc.x, r.x, sizeof mc.x);
		sign_frame(&mc);
		mc.flags &= 0xff;		/* what a signal frame has besides, a thread's state has not */
		if (flavor == UNIFIED) {
			*s++ = STATE64;
			*s++ = 68;
		}
		memcpy(s, mc.x, 272);		/* x0 to x28, fp, lr, sp, pc, cpsr, flags */
	}
	return 0;
}

/* True: answered. thread_suspend 3605, thread_resume 3606, act_get_state 3601 and thread_get_state 3603 (mach/thread_act.defs). */
static bool hold_message(const uint64_t a[8], uint64_t r[2])
{
	enum { KR_TERMINATED = 37 };
	const uint32_t id = (uint32_t)(a[4] >> 32), port = (uint32_t)a[3], size = (uint32_t)(a[2] >> 32), get = id == 3601 || id == 3603;
	struct { uint32_t h[6], ndr[2], kr, n, s[132]; } m;
	struct hold *h;
	uint32_t in[4];			/* NDR, form, room */
	if ((!get && id != 3605 && id != 3606) || !(a[1] & 1))
		return false;
	pthread_mutex_lock(&g_hold_lock);
	for (h = g_holds; h && h->port != port; h = h->next)
		;
	if (!h || (id == 3606 && !h->count)) {	/* another process's thread, or one that a64run has not stopped: the kernel knows */
		pthread_mutex_unlock(&g_hold_lock);
		return false;
	}
	pthread_mutex_unlock(&g_hold_lock);
	/* the form of every MIG caller: one buffer, sent and received in one call, the thread's port lent */
	if ((a[1] & 3) != 3 || a[1] >> 32 & 1 || (a[2] & 0x1f) != 19 || size != (get ? 40 : 24) || (uint32_t)a[6] < 44)
		quit("the program sends Mach message %u about one of its threads in a form that is not supported yet (options %#llx, bits %#x, %u bytes)", id,
			(unsigned long long)a[1], (uint32_t)a[2], size);
	if (get && !a64_copy_in(in, a[0] + 24, sizeof in))
		return false;			/* nor can the kernel read it */
	memset(&m, 0, sizeof m);
	m.ndr[1] = 1;				/* NDR_record: little-endian integers */
	pthread_mutex_lock(&g_hold_lock);
	for (h = g_holds; h && h->port != port; h = h->next)	/* it can have ended since */
		;
	if (!h) {
		m.kr = KR_TERMINATED;
	} else if (id == 3606) {
		if (h->count)
			hold_free(h);
		else
			m.kr = 5;		/* another thread was faster: KERN_FAILURE */
	} else if (!hold_stop(h)) {
		m.kr = KR_TERMINATED;
	} else if (get) {
		m.n = in[3];
		m.kr = hold_state(h, in[2], m.s, &m.n);
		hold_free(h);
	}
	pthread_mutex_unlock(&g_hold_lock);
	if (me->hold->where == H_OUT)		/* it has waited */
		hold_in(me);
	const uint32_t n = get && !m.kr ? 40 + 4 * m.n : 36;
	if ((uint32_t)a[6] < n + 8)
		quit("the program has %u bytes for the answer to Mach message %u, not %u", (uint32_t)a[6], id, n + 8);
	m.h[0] = 18 << 8;			/* MACH_MSGH_BITS(0, MOVE_SEND_ONCE) */
	m.h[1] = n;
	m.h[3] = (uint32_t)(a[3] >> 32);
	m.h[5] = id + 100;
	const uint32_t trailer[2] = { 0, 8 };
	r[0] = a64_copy_out(a[0], &m, n) && a64_copy_out(a[0] + n, trailer, sizeof trailer) ? 0 : 0x10004008;	/* MACH_RCV_INVALID_DATA */
	return true;
}

/* A call that may wait in the kernel, with no lock of ours held */
static int call_out(uint64_t nr, const uint64_t a[8], uint64_t r[2])
{
	hold_out(me);
	int e = host_call(nr, a, r, &me->pending);
	hold_in(me);
	return e;
}

/* ---- threads ---- */

static void loop(void);

static void thread_setup(struct thr *t)
{
	size_t n = 256 * 1024;
	stack_t ss = { .ss_sp = malloc(n), .ss_size = n };
	if (!ss.ss_sp || sigaltstack(&ss, NULL))
		quit("no signal stack");
	struct a64_cpu *c = a64_cpu_new();
	if (!c)
		quit("too many threads");
	a64_set_tpidrro(c, t->tsd);
	a64_set_regs(c, &t->regs);
	if (!t->hold)
		hold_new(t, host_thread_port());
	pthread_mutex_lock(&g_hold_lock);	/* another thread may be reading t->regs */
	t->cpu = c;
	pthread_mutex_unlock(&g_hold_lock);
	me = t;
}

static void *thread_main(void *arg)
{
	struct thr *t = arg;
	uint32_t mask = (uint32_t)t->regs.x[6]; /* parent's mask, carried here */
	t->regs.x[6] = 0;
	if (t->failed) {
		free(t);
		return NULL;
	}
	thread_setup(t);
	save_more_threads();
	set_mask(mask);
	hold_in(t);
	loop();
	return NULL;
}

static int do_thread_create(uint64_t func, uint64_t arg, uint64_t stack, uint64_t pth, uint32_t flags, uint64_t *out)
{
	struct host_thread h;
	sigset_t all, old;
	uint64_t slot = 0;
	if (!g_reg.done)
		return G_EINVAL;
	if (!(flags & 0x01000000))	/* PTHREAD_START_CUSTOM: the only form libpthread uses since the kernel stopped making stacks */
		return G_EINVAL;
	const bool suspended = flags & 0x20000000;	/* PTHREAD_START_SUSPENDED: runs after a thread_resume; the kernel takes the flag out */
	flags &= ~0x20000000u;
	if (!(flags & 0x02000000) && flags & 0x08000000 && (!(flags & 0x3f00) || (int8_t)flags > -1 || (int8_t)flags < -16))
		return G_EINVAL;	/* _pthread_priority_to_policy: no class, or the place in it is out of range */
	struct thr *t = calloc(1, sizeof *t);
	if (!t)
		return G_ENOMEM;
	t->regs.pc = g_reg.start;
	t->regs.sp = stack & ~15ull;
	t->regs.x[0] = pth;
	t->regs.x[2] = func;
	t->regs.x[3] = arg;
	t->regs.x[4] = stack;
	t->regs.x[5] = flags | 0x10000000;	/* PTHREAD_START_TSD_BASE_SET: thread_setup does it before the first instruction; libpthread stops without it */
	t->regs.x[6] = get_mask();
	t->tsd = pth + g_reg.tsd_off;
	if (g_reg.self_off && g_reg.tsd_off)
		slot = t->tsd + g_reg.self_off;
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	int e = host_thread_new(&h, flags, thread_main, t);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (e) {
		free(t);
		return G_EAGAIN;
	}
	/* The port is in x1 and in the thread's own slot before it runs and before this call returns: its creator may read it at once. */
	t->regs.x[1] = h.port;
	if (slot && !a64_copy_out(slot, &t->regs.x[1], 8)) {
		t->failed = true;
		host_thread_go(&h);
		return G_EFAULT;
	}
	hold_new(t, h.port);
	if (!suspended)		/* otherwise it waits for the program's own thread_resume, which goes to XNU as it is */
		host_thread_go(&h);
	*out = pth;
	return 0;
}

static void do_thread_end(uint64_t stack, uint64_t size, uint64_t sem)
{
	struct thr *t = me;
	sigset_t all;
	stack_t ss = { .ss_flags = SS_DISABLE, .ss_size = SIGSTKSZ }, old;
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, NULL);
	if (size) {
		mem_enter();
		mem_unmap(stack, size);
		mem_leave();
	}
	if (t->wq_stack) {	/* the native libpthread ends a workqueue thread; thread_gone frees the rest */
		t->wq_stack = 0;
		t->leave = true;
		return;
	}
	hold_end(t);
	me = NULL;
	a64_cpu_free(t->cpu);
	free(t);
	if (!sigaltstack(&ss, &old))
		free(old.ss_sp);
	/* The joiner waits on a ulock or, in older code, a semaphore port; as in XNU a port name fits in 32 bits and ends in 3
	 * (pthread_shims.c). Our own libpthread gives the thread's port back, after this. */
	if (sem) {
		static const volatile uint32_t none;
		uint64_t r[2];
		bool skipped;
		if (sem >> 32 || (sem & 3) != 3) {
			const uint64_t w[8] = { 2 | 0x100 | 0x400, sem, 0 };	/* UL_UNFAIR_LOCK, wake all, not the owner */
			host_call(516, w, r, &none);
		} else {
			const uint64_t w[8] = { sem };
			host_trap(-33, w, r, &none, &skipped);		/* semaphore_signal */
		}
	}
	pthread_exit(NULL);
}

/* The data libpthread hands over with bsdthread_register (packed; first field is its size on the way in). */
struct __attribute__((packed)) regdata {
	uint64_t version, dispatch_queue_offset, main_qos;
	uint32_t tsd_offset, return_to_kernel_offset, mach_thread_self_offset;
	uint64_t stack_addr_hint;
	uint32_t mutex_default_policy, joinable_offset_bits, wq_quantum_expiry_offset;
};

/* ---- workqueue threads ----
 * XNU makes, wakes and parks them, by its own rules, and starts each in the native libpthread, because that one is registered for this process.
 * It calls us as it would call libdispatch. Here the program's own entry runs with the registers XNU would have set (UMPthread, kern_support.c,
 * workq_set_register_state), on a stack laid out like workq_create_threadstack's. When the program gives the thread back (workq_kernreturn), we
 * return to the native libpthread, and that gives it back to the kernel. */
enum { WQ_STACK = 512 * 1024, WQ_SELF_OFF = 12 * 1024, WQ_NLIST = 16, WQ_KEVENT = 72 };	/* PTH_DEFAULT_STACKSIZE, PTHREAD_T_OFFSET, struct kevent_qos_s */
enum { WQ_F_REUSE = 0x20000, WQ_F_KEVENT = 0x80000, WQ_F_TSD = 0x200000, WQ_F_WORKLOOP = 0x400000 };
enum { WQ_RETURN = 4, WQ_NEWSPI = 0x10, WQ_REQ = 0x20, WQ_REQ2 = 0x30, WQ_KEVENT_RETURN = 0x40, WQ_MANAGER = 0x80, WQ_LOOP_RETURN = 0x100, WQ_NARROW = 0x200,
	WQ_SETUP = 0x400 };
static _Atomic bool g_wq;

static void wq_upcall(uint32_t flags, const uint64_t *id, void **events, int *n)
{
	struct thr *t = me;
	const bool first = !t, end = n && *n == -1;
	struct a64_regs r;
	if (first) {
		uint64_t at = 0, size = GPAGE + WQ_STACK + GROUND((uint64_t)g_reg.pthsize + WQ_SELF_OFF);
		sigset_t s;
		if (!(t = calloc(1, sizeof *t)))
			quit("out of memory");
		mem_enter();
		if (mem_map(&at, size, 3, G_MAP_PRIVATE | G_MAP_ANON, -1, 0) || mem_protect(at, GPAGE, 0))
			quit("no stack for a workqueue thread");
		mem_leave();
		t->wq_stack = at;
		t->tsd = at + GPAGE + WQ_STACK + WQ_SELF_OFF + g_reg.tsd_off;
		thread_setup(t);
		save_more_threads();
		pthread_sigmask(SIG_BLOCK, NULL, &s);	/* the kernel's mask for these threads; the two fault signals stay open for us */
		set_mask((uint32_t)host_mask_to_guest(&s));
	}
	hold_in(t);
	if (!t->wq_stack)
		quit("a workqueue thread was used again after its end");
	uint64_t self = t->wq_stack + GPAGE + WQ_STACK + WQ_SELF_OFF, list = 0, top = self;
	int count = end ? -1 : 0;
	if (flags & WQ_F_KEVENT && !end) {
		count = *n;
		if (count < 0 || count > WQ_NLIST)
			quit("the kernel gave a workqueue thread %d events", count);
		top = self - WQ_NLIST * WQ_KEVENT;
		if (*events) {		/* data the events point to stays where the kernel put it: above the stack this call runs on */
			list = top;
			memcpy((void *)list, *events, (size_t)count * WQ_KEVENT);
			mem_events(list, count);
		}
		if (id) {		/* libpthread looks for it right below the list */
			list = self - WQ_NLIST * WQ_KEVENT;
			top = list - 8;
			memcpy((void *)top, id, 8);
		}
	}
	t->wq_want = flags & WQ_F_WORKLOOP ? WQ_LOOP_RETURN : flags & WQ_F_KEVENT ? WQ_KEVENT_RETURN : WQ_RETURN;
	t->wq_events = NULL;
	t->wq_nevents = 0;
	t->leave = false;
	memset(&r, 0, sizeof r);
	r.pc = g_reg.wqstart;
	r.sp = top & ~15ull;
	r.x[0] = self;
	r.x[1] = host_thread_port();
	r.x[2] = t->wq_stack + GPAGE;
	r.x[3] = list;
	r.x[4] = flags | (first ? WQ_F_TSD : WQ_F_REUSE);
	r.x[5] = (uint64_t)(int64_t)count;
	if (g_trace)
		say("workqueue thread %#llx: flags %#llx, %d events", (unsigned long long)self, (unsigned long long)r.x[4], count);
	a64_clear_exclusive(t->cpu);
	a64_set_regs(t->cpu, &r);
	loop();
	if (end) {		/* the program's libpthread has run its destructors and given the stack back */
		stack_t ss = { .ss_flags = SS_DISABLE, .ss_size = SIGSTKSZ }, was;
		sigset_t all;
		sigfillset(&all);
		pthread_sigmask(SIG_SETMASK, &all, NULL);
		hold_end(t);
		me = NULL;
		a64_cpu_free(t->cpu);
		free(t);
		if (!sigaltstack(&ss, &was))
			free(was.ss_sp);
		return;
	}
	if (flags & WQ_F_KEVENT) {
		*events = t->wq_events;
		*n = t->wq_nevents;
	}
	hold_out(t);		/* the kernel keeps it until there is work */
}

static int do_wq_setup(const struct wq_config *c)
{
	if (!g_reg.wqstart)
		return G_EINVAL;
	int e = host_wq_setup(c, wq_upcall);
	if (!e)
		g_wq = true;
	return e;
}

int call_now(uint64_t nr, const uint64_t a[8], uint64_t r[2])
{
	static const volatile uint32_t none;
	int e;
	do		/* the signal handler can still push the thread out right before the kernel is entered: then nothing was called */
		e = host_call(nr, a, r, &none);
	while (e == -1);
	return e;
}

/* workq_kernreturn(operation, item, count, priority) */
static int do_workq(const uint64_t *a, uint64_t *r)
{
	struct thr *t = me;
	struct wq_config c = { 0 };
	size_t n;
	switch ((int)a[0]) {
	case WQ_SETUP:
		n = (uint32_t)a[2] < sizeof c ? (uint32_t)a[2] : sizeof c;
		if (!a64_copy_in(&c, a[1], n))
			return G_EFAULT;
		r[0] = 0;
		return do_wq_setup(&c);
	case WQ_NEWSPI:		/* the older form: only the first offset */
		c.version = 1;
		c.serialno = (uint64_t)(int64_t)(int)a[2];
		r[0] = 0;
		return do_wq_setup(&c);
	case WQ_RETURN: case WQ_KEVENT_RETURN: case WQ_LOOP_RETURN:
		if (!t->wq_stack)
			return G_EINVAL;
		if ((int)a[0] != t->wq_want)
			quit("a workqueue thread goes back with operation %#x, not %#x", (int)a[0], t->wq_want);
		t->wq_events = (void *)a[1];
		t->wq_nevents = (int)a[2];
		t->leave = true;
		return 0;
	case WQ_REQ: case WQ_REQ2: case WQ_MANAGER: case WQ_NARROW:
		if (!g_wq)
			return G_EINVAL;
		return host_call(368, a, r, &t->pending);
	}
	quit("the program uses workqueue operation %#x, which is not supported yet", (int)a[0]);
}

/* An offset from the TSD base must leave room for one slot, otherwise it counts as not given. */
static uint32_t in_tsd(uint32_t off, uint32_t max) { return off > max ? 0 : off; }

static int do_register(const uint64_t *x, uint64_t *features)
{
	struct regdata d;
	size_t n = x[4] < sizeof d ? x[4] : sizeof d;
	uint32_t size = (uint32_t)x[2], max = 0;
	if (size > 64 * 1024 || (x[3] && x[4] < 8))
		return G_EINVAL;
	memset(&d, 0, sizeof d);
	if (x[3] && !a64_copy_in(&d, x[3], n))
		return G_EFAULT;
	if ((x[3] && d.version != x[4]) || g_reg.done)
		return G_EINVAL;
	if (size >= 8 && d.tsd_offset <= size - 8)
		max = size - 8 - d.tsd_offset;
	else
		d.tsd_offset = 0;
	d.mach_thread_self_offset = in_tsd(d.mach_thread_self_offset, max);
	/* pthread_shims.c:349: an arm64e program passes signed function pointers, the kernel checks them */
	g_reg.start = x[0] ? a64_auth(x[0], A64_IA, 0) : 0;
	g_reg.wqstart = x[1] ? a64_auth(x[1], A64_IA, 0) : 0;
	g_reg.pthsize = size;
	g_reg.tsd_off = d.tsd_offset;
	g_reg.self_off = d.mach_thread_self_offset;
	g_reg.done = true;
	/* The kernel's answers. Not given: a hint where to put stacks (stays as the program sent it, 0 in libpthread = no hint). */
	uint64_t qos;
	*features = host_thread_facts(&qos);
	d.version = sizeof d;
	d.main_qos = qos;
	d.mutex_default_policy = g_facts.mutex_policy;
	return x[3] && !a64_copy_out(x[3], &d, n) ? G_EINVAL : 0;
}

/* ---- system calls ---- */

/* fcntl(F_ADDFILESIGS_RETURN): dyld registers a file's signature. The kernel decides; its answer is noted for the code rule. */
static int do_register_code(uint64_t nr, const uint64_t *a, uint64_t *r)
{
	struct { int64_t start; uint64_t blob, size; } in, out;	/* fsignatures_t */
	uint64_t b[8];
	char path[1024] = "?";
	if (!a64_copy_in(&in, a[2], sizeof in))
		return G_EFAULT;
	out = in;		/* the kernel gets our copy: the program can not change it in between */
	memcpy(b, a, sizeof b);
	b[2] = (uint64_t)&out;
	int e = host_call(nr, b, r, &me->pending);
	if (e == -1)
		return e;
	if (e || g_check)
		host_fd_path((int)a[0], path);
	if (e) {
		say("the kernel refused the code signature of %s, part at %#llx: error %d", path, (unsigned long long)in.start, e);
		return e;
	}
	mem_signed((int)a[0], (uint64_t)in.start, in.blob, in.size);
	if (g_check)
		say("check: %s, part at %#llx: signature accepted, covered up to %#llx", path, (unsigned long long)in.start, (unsigned long long)out.start);
	return a64_copy_out(a[2], &out, sizeof out) ? 0 : G_EFAULT;
}

static void say_text(const char *what, uint64_t space, uint64_t code, uint64_t text)
{
	char b[400] = "";
	for (size_t i = 0; text && i < sizeof b - 1 && a64_copy_in(b + i, text + i, 1) && b[i]; i++)
		;
	say("%s: the program ended itself (%s): namespace %llu, code %llu: %s", g_path, what, (unsigned long long)space, (unsigned long long)code, b);
}

/* fork and vfork. The child has this thread only. All locks of ours are taken first, so that nothing they guard is half done in the child;
 * the child makes them new. The generated code, the lists of code and signatures, the signal actions and the keys are its own copies.
 * vfork is a fork: the parent does not wait, and memory is not shared. -1 = a signal first, then again. */
static int do_fork(uint64_t *r)
{
	sigset_t all, old;
	uint32_t f = 0;
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	if (me->pending) {
		pthread_sigmask(SIG_SETMASK, &old, NULL);
		return -1;
	}
	mem_fork_before();
	a64_fork_before();
	mem_fork_locks();
	pthread_mutex_lock(&g_act_lock);
	pthread_mutex_lock(&g_hold_lock);
	if (g_places)
		place_fork_before();
	pid_t p = fork();
	int e = p < 0 ? errno : 0;
	if (g_places)
		place_fork_after(!p);
	if (p) {
		pthread_mutex_unlock(&g_hold_lock);
		pthread_mutex_unlock(&g_act_lock);
		mem_fork_after(false);
		a64_fork_after(false);
	} else {
		g_act_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
		hold_child();
		me->kept = 0;	/* a child starts without waiting signals */
		mem_fork_after(true);
		a64_fork_after(true);
		mem_fork_made();
#ifdef A64_SAY_TIME
		time_child();
#endif
		if (g_hard) {	/* the kernel hands the mark on (kern_fork.c); without it nothing is run */
			int fe = host_sign_flags(&f);
			if (fe || !(f & 0x100))
				quit("hard: the child of fork does not have the mark (signing flags %#x, error %d), stopped before running anything", f, fe);
			if (g_check)
				say("hard: signing flags %#x in the child of fork", f);
		}
	}
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	r[0] = p ? (uint64_t)p : (uint64_t)getpid();
	r[1] = !p;
	return e == EAGAIN ? G_EAGAIN : e;
}

/* The call list names the file: open, access, readlink, execve, stat64, lstat64, open_nocancel; posix_spawn, openat, faccessat, fstatat64. */
static void say_file(int nr, const uint64_t *a, bool after)
{
	char b[400] = "";
	int k = nr == 5 || nr == 33 || nr == 58 || nr == 59 || nr == 338 || nr == 340 || nr == 398 ? 0 : nr == 244 || nr == 463 || nr == 466 || nr == 470 ? 1 : -1;
	if (after)
		k = nr == 92 && (int)a[1] == 50 ? 2 : -1;	/* fcntl(F_GETPATH): the kernel's answer */
	if (k < 0)
		return;
	for (size_t i = 0; a[k] && i < sizeof b - 1 && a64_copy_in(b + i, a[k] + i, 1) && b[i]; i++)
		;
	say("call %d file %s", nr, b);
}

/* The place of the flags in the calls that give a file descriptor for a file, 0 for all others: open, open_dprotected_np, openat_dprotected_np, fhopen, open_extended, open_nocancel,
 * fileport_makefd (no flags), guarded_open_np, openat, openat_nocancel, openbyid_np, guarded_open_dprotected_np (syscalls.master). */
static int opens(int nr)
{
	switch (nr) {
	case 5: case 216: case 248: case 277: case 398: case 431:
		return 1;
	case 218: case 463: case 464: case 479:
		return 2;
	case 441: case 484:
		return 3;
	}
	return 0;
}

/* Calls the kernel starts again itself when a signal with SA_RESTART arrives. All others report EINTR. */
static bool restarts(uint64_t nr)
{
	switch (nr) {
	case 3: case 4: case 5: case 7: case 27: case 28: case 29: case 30: case 54: case 92: case 120: case 121: case 131: case 133:
	case 153: case 154: case 173: case 396: case 397: case 398: case 400: case 401: case 402: case 403: case 404: case 406:
	case 411: case 412: case 413: case 414: case 415: case 416: case 463: case 464:
		return true;
	}
	return false;
}

/* sigsuspend, pselect and their _nocancel forms wait with a mask of their own (kern_sig.c, sys_generic.c: UT_SAS_OLDMASK). False: this call has none. */
static bool wait_mask(int nr, const uint64_t a[8], uint32_t *m)
{
	if (nr == 111 || nr == 410)
		*m = (uint32_t)a[0];
	else if ((nr != 394 && nr != 395) || !a[5] || !a64_copy_in(m, a[5], 4))
		return false;
	*m &= ~(1u << (G_SIGKILL - 1) | 1u << (G_SIGSTOP - 1));
	return true;
}

static bool pending_wants_restart(uint32_t pend)
{
	bool yes = true;
	pthread_mutex_lock(&g_act_lock);
	for (; pend; pend &= pend - 1)
		if (!(g_act[__builtin_ctz(pend) + 1].flags & G_SA_RESTART))
			yes = false;
	pthread_mutex_unlock(&g_act_lock);
	return yes;
}

_Thread_local struct call_now t_now;

/* -t only, after the call: one line for a map call. The stub that makes the call has no frame of its own, so its caller is in x30. */
static void say_map(const char *how, uint32_t nr, const struct map_line *l, uint64_t result, const uint64_t *x)
{
	char b[300], asked[24] = "unreadable", got[24] = "none";
	frames(b, sizeof b, x[29], 12);
	if (!l->unread)
		snprintf(asked, sizeof asked, "%#llx", (unsigned long long)l->asked);
	if (!result)
		snprintf(got, sizeof got, "%#llx", (unsigned long long)l->got);
	say("map %s %u: asked %s got %s size %#llx mask %#llx flags %#x = %#llx%s; program %#llx cache %#llx from %#llx%s", how, nr, asked, got,
		(unsigned long long)l->size, (unsigned long long)l->mask, l->flags, (unsigned long long)result, l->id && !l->done && !result ? " (answer not read)" : "",
		(unsigned long long)g_im.header, (unsigned long long)region_at(), (unsigned long long)(x[30] & 0x7fffffffffffull), b);
}

/* The program's main stack. The kernel's own idea of "the main stack" is a64run's, so what setrlimit does to it is done here for the program's. */
#define STACK_ALL (64ull << 20)			/* MAXSSIZ, guard included */
static struct { uint64_t top; bool fixed; } g_stack;	/* fixed: the file gave the size, the limit can not change it */
static pthread_mutex_t g_stack_lock = PTHREAD_MUTEX_INITIALIZER;	/* taken inside mem_enter, so it is free at a fork */

static uint64_t stack_part(uint64_t limit) { return limit < STACK_ALL - GPAGE ? limit : STACK_ALL - GPAGE; }

static uint64_t stack_limit(void)
{
	const uint64_t a[8] = { 3, (uint64_t)(uint64_t[2]){ 0, 0 } };	/* RLIMIT_STACK */
	uint64_t r[2];
	const int e = call_now(194, a, r);	/* not the C library's: the static form has none of macOS */
	if (e)
		quit("the stack limit can not be read: error %d", e);
	return stack_part(*(const uint64_t *)a[1]);
}

/* setrlimit(RLIMIT_STACK), dosetrlimit in kern_resource.c: raising opens more of the stack; lowering is refused when the caller is not on the main stack or
 * is deeper in it than the new limit, and closes nothing. The kernel also judges a64run's own stack then: it can only refuse more, with the same answer. */
static int do_stack_limit(struct thr *t, const uint64_t a[8], uint64_t r[2])
{
	uint64_t want[2], b[8];
	struct a64_regs now;
	int e;
	if (!a64_copy_in(want, a[1], sizeof want))
		return G_EFAULT;
	if (g_stack.fixed)
		return G_EINVAL;
	memcpy(b, a, sizeof b);
	b[1] = (uint64_t)want;
	a64_get_regs(t->cpu, &now);
	mem_enter();
	pthread_mutex_lock(&g_stack_lock);
	const uint64_t was = stack_limit(), is = stack_part(want[0]), low = g_stack.top - GROUND(was), lower = g_stack.top - GROUND(is);
	if (is < was && (now.sp > g_stack.top || now.sp <= low || now.sp <= lower))
		e = G_EINVAL;
	else
		e = host_call(195, b, r, &t->pending);
	if (!e && lower < low && mem_protect(lower, low - lower, 3))
		e = G_EINVAL;
	pthread_mutex_unlock(&g_stack_lock);
	mem_leave();
	return e;
}

/* Call 78. One byte for each 16 KiB (mincore16 in run.h); never more bytes than the program's length has such pages. */
static int do_mincore(const uint64_t a[8], const volatile uint32_t *pending)
{
	uint8_t part[4 * 64], page[64];
	uint64_t lo = a[0] & ~(GPAGE - 1), vec = a[2], left;
	if (!a[1])
		return 0;
	if (a[0] + a[1] < a[0] || GROUND(a[0] + a[1]) <= lo)
		return G_EINVAL;
	for (left = (GROUND(a[0] + a[1]) - lo) / GPAGE; left; ) {
		const uint64_t n = left < 64 ? left : 64, b[8] = { lo, n * GPAGE, (uint64_t)part };
		uint64_t r[2];
		const int e = host_call(78, b, r, pending);
		if (e)
			return e;
		for (uint64_t i = 0; i < n; i++)
			page[i] = mincore16(part + 4 * i);
		if (!a64_copy_out(vec, page, n))
			return G_EFAULT;
		lo += n * GPAGE, vec += n, left -= n;
	}
	return 0;
}

static void do_svc(void)
{
	struct thr *t = me;
	uint64_t *x = a64_x(t->cpu), a[8], r[2] = { 0, 0 };
	int nr = (int)x[16], e;
	memcpy(a, x, sizeof a);
#ifdef A64_SAY_TIME
	say_time(NULL);
#endif
	if (g_check) {
		t_now.nr = nr;
		memcpy(t_now.a, a, sizeof t_now.a);
	}

	if (nr == (int)0x80000000) {	/* platform calls: thread register */
		if (x[3] == 2) {
			t->tsd = x[0];
			a64_set_tpidrro(t->cpu, t->tsd);
		} else if (x[3] == 3) {
			x[0] = t->tsd;
		}
		return;
	}
	if (nr < 0) {
		bool skipped = false;
		if (nr == -3) {
			x[0] = host_counter();
			return;
		}
		if (nr == -47 && hold_message(a, r)) {
			if (g_trace)
				say("trap 47: message %u about thread %#x answered here: %#llx", (uint32_t)(a[4] >> 32), (uint32_t)a[3], (unsigned long long)r[0]);
			x[0] = r[0];
			return;
		}
		struct rr asked[64];
		uint32_t nrr = 0, rr = nr == -47 ? rr_asked(a, asked, &nrr) : 0;
		mem_enter();
		struct map_line line = { 0 };
		bool done = mem_trap(nr, a, r, &t->pending, &skipped, g_trace ? &line : NULL);
		mem_leave();
		if (!done) {
			hold_out(t);
			host_trap(nr, a, r, &t->pending, &skipped);
			hold_in(t);
		}
		if (!done && !skipped)
			mem_received(nr, a, (uint32_t)r[0]);
		if (rr && !skipped && !r[0])
			rr_message(rr, a[0], asked, nrr);
		if (g_trace)
			say("trap %d (%#llx %#llx %#llx %#llx) = %#llx%s", -nr, (unsigned long long)a[0], (unsigned long long)a[1],
				(unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)r[0], skipped ? " skipped" : "");
		if (g_trace && line.seen && !skipped)
			say_map(line.id ? "message" : "trap", line.id ? line.id : (uint32_t)-nr, &line, line.done ? line.kr : r[0], x);
		if (skipped)
			*a64_pc(t->cpu) -= 4;
		else
			x[0] = r[0];
		return;
	}
	const bool indirect = nr == 0;
	if (indirect) {			/* syscall(number, ...) */
		nr = (int)x[0];
		memcpy(a, x + 1, 7 * 8);
		a[7] = 0;
	}
	if (nr == 250)			/* minherit */
		mem_inherit(a[0], a[1], (int)a[2]);
	if (nr == 75)			/* madvise can drop what is there */
		mem_not_ours(a[0], a[1]);
	if (g_places && (int)a[1] == G_SIGABRT && (nr == 328 || (nr == 37 && (int)a[0] == (int)getpid()))) {	/* __pthread_kill, kill: the program aborts */
		struct a64_regs now;
		a64_get_regs(t->cpu, &now);
		say("place: the program sends itself signal %d, lr %#llx", G_SIGABRT, (unsigned long long)(now.x[30] & 0x7fffffffffffull));
		say_frames(&now);
	}
#ifdef A64_FIRST_DIES
	if ((nr == 328 || (nr == 37 && (int)a[0] == (int)getpid())) && (uint32_t)a[1] < 32 && 0xc70u >> (uint32_t)a[1] & 1 &&	/* ILL, TRAP, ABRT, BUS, SEGV */
	    !g_act[(uint32_t)a[1]].handler)	/* __pthread_kill, kill: abort and its like, with nobody to catch it */
		first_dies((int)a[1], true);
#endif
#ifdef A64_SAY_TIME
	if (nr == 1 || nr == 59 || nr == 244)
		say_time(nr == 1 ? "exits" : nr == 59 ? "calls exec" : "spawns");
#endif
	switch (nr) {
	case 1:
		if (g_check)
			mem_say_pages();
		if (g_check)
			mem_say_search();
		if (g_stats) {
			struct a64_stats s;
			a64_get_stats(&s);
			say("%llu blocks, %llu instructions translated into %llu bytes in %llu us", (unsigned long long)s.blocks,
				(unsigned long long)s.guest_insns, (unsigned long long)s.code_bytes, (unsigned long long)s.translate_ns / 1000);
			say("the largest block has %llu bytes", (unsigned long long)s.largest_block);
			if (s.cleared)
				say("full code cache emptied %llu times", (unsigned long long)s.cleared);
			static const char *const name[] = { "system cache", "dynamic linker", "program", "other files" };
			struct a64_part p[4] = { { .lo = 0x180000000ull, .hi = 0x300000000ull }, { .lo = g_dy.lo, .hi = g_dy.hi }, { .lo = g_im.lo, .hi = g_im.hi }, { .hi = ~0ull } };
			if (g_each)
				a64_count_parts(p, 4);
			for (int i = 0; g_each && i < 4; i++)
				say("%s: %llu blocks in %llu pages, %llu instructions, %llu bytes, %llu us, %llu blocks call helpers, %llu run into the next page, links %llu in the page, %llu out of it",
					name[i], (unsigned long long)p[i].blocks, (unsigned long long)p[i].pages, (unsigned long long)p[i].insns, (unsigned long long)p[i].bytes,
					(unsigned long long)p[i].ns / 1000, (unsigned long long)p[i].host, (unsigned long long)p[i].cross, (unsigned long long)p[i].links_in, (unsigned long long)p[i].links_out);
		}
		if (g_hard && g_check) {
			uint32_t f = 0;
			int fe = host_sign_flags(&f);
			say("hard: signing flags %#x at the end (read error %d)", f, fe);
		}
		if (g_kinds)
			prof_kinds();
		save_end(g_stats);
		if (g_prof || g_memcheck)
			prof_end(&g_im, &g_dy);
		if (g_places)
			place_end();
		_exit((int)a[0]);
	case 2: case 66: case 59: case 244:
		if (g_trace)
			say_file(nr, a, false);
		e = nr == 59 ? proc_exec(a, r, &t->pending) : nr == 244 ? proc_spawn(a, r, &t->pending) : do_fork(r);
		break;
	case 26:		/* ptrace: being traced takes the hard mark off this process, and with it the refusal of changed pages */
		if ((int)a[0] == 31) {	/* PT_DENY_ATTACH */
			e = host_call(26, a, r, &t->pending);
		} else {
			say("%s: ptrace request %d is refused", g_path, (int)a[0]);
			e = G_EPERM;
		}
		break;
	case 46:
		e = do_sigaction((int)a[0], a[1], a[2]);
		break;
	case 48: case 329: {	/* sigprocmask, __pthread_sigmask */
		uint32_t old = get_mask(), m = old, s = 0;
		e = a[1] && !a64_copy_in(&s, a[1], 4) ? G_EFAULT : 0;
		if (!e && a[1]) {
			if (a[0] == 1)
				m = old | s;
			else if (a[0] == 2)
				m = old & ~s;
			else if (a[0] == 3)
				m = s;
			else
				e = G_EINVAL;
		}
		if (!e && a[2] && !a64_copy_out(a[2], &old, 4))
			e = G_EFAULT;
		if (!e)
			set_mask(m);
		break;
	}
	case 53: {
		struct { uint64_t sp, size; int32_t flags, pad; } ss, o = { t->alt_sp, t->alt_size, t->on_alt ? 1 : t->alt_set ? 0 : 4, 0 };
		e = 0;
		if (a[1] && !a64_copy_out(a[1], &o, sizeof o))
			e = G_EFAULT;
		if (!e && a[0]) {
			if (!a64_copy_in(&ss, a[0], sizeof ss))
				e = G_EFAULT;
			else if (t->on_alt || (ss.flags & ~4))
				e = G_EINVAL;
			else if (!(ss.flags & 4) && ss.size < 32768)
				e = G_ENOMEM;
			else
				t->alt_sp = ss.sp, t->alt_size = ss.size, t->alt_set = !(ss.flags & 4);
		}
		break;
	}
	case 73:
		mem_enter();
		e = mem_unmap(a[0], a[1]);
		mem_leave();
		break;
	case 75: {
		uint64_t b[8];
		memcpy(b, a, sizeof b);
		b[1] = mem_advice(a[0], a[1]);
		e = host_call(75, b, r, &t->pending);
		break;
	}
	case 78:
		e = do_mincore(a, &t->pending);
		break;
	case 195:
		e = ((uint32_t)a[0] & ~0x1000u) == 3 ? do_stack_limit(t, a, r) : host_call(195, a, r, &t->pending);
		break;
	case 92: case 406:
		e = (int)a[1] == 97 ? do_register_code((uint64_t)nr, a, r) : call_out((uint64_t)nr, a, r);
		break;
	case 202: case 274:
		if (!arm_sysctl(nr, a, &e))
			e = host_call((uint64_t)nr, a, r, &t->pending);
		break;
	case 294:		/* the native shared cache is x86_64 code: never shown. A null pointer only takes the view away. */
		e = region_check(a[0]);	/* -R: the arm64 cache, if the kernel has it for us */
		break;
	case 381: {		/* __mac_syscall(policy, call, argument) */
		char pol[5] = "";
		uint64_t p = 0;
		e = host_call(381, a, r, &t->pending);
		if (e == -1)
			break;		/* no answer yet */
		if (g_entry_waits)
			entry_call(a, e);
		if (a[1] == 0x5a && a64_copy_in(pol, a[0], 5) && !memcmp(pol, "AMFI", 5)) {	/* what dyld may do for this process */
			g_amfi_asked = !e && a64_copy_in(&p, a[2] + 8, 8) && a64_copy_in(&g_amfi, p, 8);
			if (g_check || e)
				say("check: AMFI's answer to dyld: error %d, flags %#llx", e, (unsigned long long)g_amfi);
		}
		break;
	}
	case 520: say_text("terminate_with_payload", a[1], a[2], a[5]); e = call_now(520, a, r); break;
	case 521: say_text("abort_with_payload", a[0], a[1], a[4]); e = call_now(521, a, r); break;
	case 536:
		if (region_in()) {
			e = region_map(a);
			break;
		}
		quit("call 536 (%#llx %#llx %#llx %#llx): dyld asks the kernel for the system-wide shared cache instead of a private one (AMFI's answer: %s, flags %#llx)",
			(unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3],
			g_amfi_asked ? "given" : "none", (unsigned long long)g_amfi);
	case 550:		/* map_with_linking: the kernel knows only its own format; dyld then does it itself */
		e = 45;		/* ENOTSUP */
		break;
	case 74:
		mem_enter();
		e = mem_protect(a[0], a[1], (int)a[2]);
		mem_leave();
		break;
	case 184:
		e = do_sigreturn(a[0], (uint32_t)a[1], a[2]);
		if (e == -2)
			return;
		break;
	case 197:
		r[0] = a[0];
		mem_enter();
		e = mem_map(&r[0], a[1], (int)a[2], (int)a[3], (int)a[4], a[5]);
		mem_leave();
		break;
	case 360:
		e = do_thread_create(a[0], a[1], a[2], a[3], (uint32_t)a[4], &r[0]);
		break;
	case 361:
		do_thread_end(a[0], a[1], a[3]);
		return;
	case 367:		/* workq_open: the setup has done it; a program that opens first gets the kernel's answer, and no thread can come before the setup */
		e = host_call(367, a, r, &t->pending);
		break;
	case 368:
		e = do_workq(a, r);
		if (t->leave)
			return;
		break;
	case 366:
		r[0] = 0;
		e = do_register(a, &r[0]);
		break;
	case 374: case 375:	/* kevent_qos, kevent_id; with KEVENT_FLAG_WORKQ or KEVENT_FLAG_WORKLOOP the kernel starts workqueue threads for the events */
		if (indirect)
			quit("the program makes call %d through call 0, which is not supported yet", nr);
		if (!g_wq && (nr == 375 || a[7] & 0x420))
			quit("the program uses workqueue events (call %d, flags %#llx) before it has set workqueues up", nr, (unsigned long long)a[7]);
		/* fall through */
	default:
		if (g_trace)
			say_file(nr, a, false);
		uint32_t m = 0;
		bool own_mask = wait_mask(nr, a, &m);	/* before the call: another thread may change it later */
		e = call_out((uint64_t)nr, a, r);
		if (own_mask && e == G_EINTR && t->pending)
			t->waited = true, t->old_mask = get_mask(), set_mask(m);
		if (e == G_EINTR && t->pending && restarts((uint64_t)nr) && pending_wants_restart(t->pending))
			e = -1;
	}
	if (e == -1) {		/* in every case above: a signal waits and the call was not made. The signal first, then the same call again */
		*a64_pc(t->cpu) -= 4;
		return;
	}
	if (!e && (nr == 374 || nr == 375))
		mem_events(a[3], (int)r[0]);
	if (!e && opens(nr))
		mem_opened((int)r[0], nr != 431 && a[opens(nr)] & 0x400);	/* O_TRUNC */
	if (!e && nr == 200)
		mem_truncated((const char *)a[0]);
	if (g_trace && !e)
		say_file(nr, a, true);
	if (g_trace)
		say("call %d (%#llx %#llx %#llx %#llx %#llx %#llx) = %#llx error %d", nr, (unsigned long long)a[0], (unsigned long long)a[1],
			(unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)a[4], (unsigned long long)a[5],
			(unsigned long long)r[0], e);
	if (g_trace && nr == 197) {
		const struct map_line line = { .asked = a[0], .got = r[0], .size = a[1], .flags = (uint32_t)a[3] };
		say_map("call", 197, &line, (uint64_t)e, x);
	}
	if (e && g_places)
		place_error(nr, e, a);
	a64_set_carry(t->cpu, e != 0);
	x[0] = e ? (uint64_t)e : r[0];
	x[1] = e ? 0 : r[1];
}

static void place_svc(void)	/* measuring: what the call mapped, and for which message */
{
	const uint64_t *x = a64_x(me->cpu), at = x[0], opt = x[1], ids = x[4];
	const int nr = (int)x[16];
	const bool mach = nr == -31 || nr == -32 || nr == -47;
	uint32_t h[6] = { 0 };
	if (nr == -47 && opt & 1)
		h[5] = (uint32_t)(ids >> 32);
	else if (mach && opt & 1 && !a64_copy_in(h, at, sizeof h))
		h[5] = 0;
	place_before();
	do_svc();
	uint64_t v[2] = { at, 0 };		/* only received; with a vector its first entry says where */
	if (mach && !(opt & 1) && nr == -47 && opt >> 32 & 1 && !a64_copy_in(v, at, sizeof v))
		v[0] = v[1] = 0;
	if (mach && !(opt & 1) && !a64_copy_in(h, v[1] ? v[1] : v[0], sizeof h))
		h[5] = 0;
	place_after(nr, h[5]);
}

static void loop(void)
{
	struct thr *t = me;
	struct a64_event ev;
	struct gsiginfo gi;
	for (;;) {
		if (t->hold->count)
			hold_park(t);
#ifdef A64_FIRST_DIES
		if (g_stacks_want && atomic_exchange(&g_stacks_want, false)) {
			hold_out(t);
			stacks();
			hold_in(t);
		}
#endif
		if (t->pending)
			deliver_pending();
		a64_run(t->cpu, &ev);
		if (g_entry_waits)
			entry_look();
		if (ev.why == A64_FETCH && ev.addr >> 14 == ARM_PFZ >> 14 && arm_pfz(t->cpu, &ev))
			continue;
		memset(&gi, 0, sizeof gi);
		switch (ev.why) {
		case A64_SVC:
			if (g_prof || g_memcheck) {
				prof_before(a64_x(t->cpu));
				do_svc();
				prof_after();
			} else if (g_places) {
				place_svc();
			} else {
				do_svc();
			}
			if (t->leave)
				return;
			break;
		case A64_KICK:
			break;
		case A64_FAULT:
			gi.signo = ev.sig ? ev.sig : G_SIGSEGV;
			/* data abort from user code; bit 6 = write; "translation, level 3" or "permission, level 3" */
			deliver(&gi, ev.addr, 0x24u << 26 | 1u << 25 | (ev.arg ? 1u << 6 : 0) | (gi.signo == G_SIGBUS ? 0xf : 7), true);
			break;
		case A64_FETCH:
			gi.signo = G_SIGSEGV;
			deliver(&gi, ev.addr, 0x20u << 26 | 1u << 25 | 7, true);
			break;
		case A64_BRK:
			gi.signo = G_SIGTRAP;
			deliver(&gi, ev.addr, 0x3cu << 26 | 1u << 25 | ev.arg, true);
			break;
		case A64_UNDEF:
			say("%s: unknown instruction %08x at %#llx (image %#llx + %#llx)", g_path, ev.arg, (unsigned long long)ev.addr,
				(unsigned long long)g_im.header, (unsigned long long)(ev.addr - g_im.header));
			gi.signo = G_SIGILL;
			deliver(&gi, ev.addr, 1u << 25, true);
			break;
		default:
			quit("engine stopped for reason %d", ev.why);
		}
	}
}

/* ---- start ---- */

/* The arm64 kernel's start stack (kern_exec.c, exec_copyout_strings and exec_add_apple_strings): for a program with a dynamic
 * linker the address of its header, then argc, argv, 0, environment, 0, the kernel's own strings, 0. Above that the strings, upwards: the path,
 * argv, environment, the other own ones. Programs count on it: BSD diff takes the distance between two arguments as a length. */
struct start { char *s, *end; uint64_t *v; int n; };

/* What the kernel told this process about the program (exec_add_apple_strings), passed on as it is, in the kernel's order. NULL: exec did not start us, or the kernel
 * did not say it, and then the program is not told either. The two hashes are of the arm64 file; 27's libmalloc ends some system programs, launchd first, without the
 * second. dyld_flags= stays out: its meaning belongs to one version of dyld. */
enum { S_NANO, S_CDHASH, S_BOOTHASH, S_ROOT, S_EXPERIMENT, S_CONFIG, S_HARDENED, S_N };
static const char *g_given[S_N];

static void put(struct start *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(struct start *t, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int l = vsnprintf(t->s, (size_t)(t->end - t->s), fmt, ap) + 1;
	va_end(ap);
	if (l < 1 || l > t->end - t->s)
		quit("no room for the program's arguments");
	t->v[t->n++] = (uint64_t)t->s;
	t->s += l;
}

/* The native libraries of this process start before main and change the environment: libxpc takes the mark "started by launchd" out of XPC_FLAGS, as only the
 * process itself may see it. The program is that process, so it gets the kernel's own string: they lie in order behind the arguments, and setenv leaves them alone. */
static void given_env(int argc, char **argv, char **envp)
{
	int n = 0;
	const char *s = argc > 0 ? argv[argc - 1] + strlen(argv[argc - 1]) + 1 : NULL;
	while (envp[n])
		n++;
	g_env = calloc((size_t)n + 1, sizeof *g_env);
	if (!g_env)
		quit("out of memory");
	for (int i = 0; i < n; i++) {
		size_t l = strcspn(envp[i], "=") + 1;
		if (s && strncmp(s, envp[i], l)) {	/* another order: from here on as it is */
			if (g_check)
				say("check: environment: the kernel's strings are not in the expected order from number %d on", i);
			s = NULL;
		}
		g_env[i] = s ? s : envp[i];
		if (g_check && strcmp(g_env[i], envp[i]))
			say("check: environment: %.*s as the kernel gave it, not as the native libraries changed it", (int)l - 1, envp[i]);
		if (s)
			s += strlen(s) + 1;
	}
}

static void put_given(struct start *t, int i)
{
	if (g_given[i])
		put(t, "%s", g_given[i]);
}

static uint64_t make_stack(int argc, char **argv)
{
	/* As XNU (load_main, create_unix_stack): the size the file asks for and a guard page below it, or 64 MiB of which the limit's part can be used. */
	uint64_t at = 0, size = g_im.stack, all = STACK_ALL, guard = GPAGE, r[4];
	if (size) {
		all = size + GPAGE;
		g_stack.fixed = true;
	} else {
		size = stack_limit();
		guard = (all - size) & ~(GPAGE - 1);
	}
	int nenv = 0;
	size_t bytes = 0;
	bool dy = g_im.dyld[0];
	while (g_env[nenv])
		bytes += strlen(g_env[nenv++]) + 9;
	for (int i = 0; i < argc; i++)
		bytes += strlen(argv[i]) + 9;
	if (bytes > 1 << 20)
		quit("arguments and environment are longer than 1 MiB");
	for (int i = 0; i < S_N; i++)
		bytes += g_given[i] ? strlen(g_given[i]) + 1 : 0;
	const uint64_t text = GROUND(bytes + strlen(g_path) + 2048);	/* 2048: the kernel's own strings */
	if (text + (uint64_t)(argc + nenv + 32) * 8 + 16 > size)
		quit("arguments and environment do not fit on a stack of %#llx bytes", (unsigned long long)size);
	if (mem_map(&at, all, 3, G_MAP_PRIVATE | G_MAP_ANON, -1, 0) || mem_protect(at, guard, 0))
		quit("no stack of %#llx bytes", (unsigned long long)all);
	g_stack.top = at + GROUND(all);
	char *top = (char *)g_stack.top, *strings = top - text;
	struct start t = { strings, top, calloc((size_t)(argc + nenv + 32), 8), 0 };
	if (!t.v)
		quit("out of memory");
	put(&t, "executable_path=%s", g_path);
	uint64_t path = t.v[--t.n];
	t.s = (char *)(((uint64_t)t.s + 7) & ~7ull);
	if (dy)
		t.v[t.n++] = g_im.header;
	t.v[t.n++] = (uint64_t)argc;
	for (int i = 0; i < argc; i++)
		put(&t, "%s", argv[i]);
	t.v[t.n++] = 0;
	for (int i = 0; i < nenv; i++) {
		const char *s = proc_env(g_env[i], g_im.no_dyld_names);
		if (s && (!dy || strncmp(s, "DYLD_SHARED_REGION=", 19)))
			put(&t, "%s", s);
	}
	if (dy && !g_dyld_default && !region_in())	/* dyld maps the arm64e cache for this process alone; it registers and checks every file as always */
		put(&t, "DYLD_SHARED_REGION=private");
	t.v[t.n++] = 0;
	t.s = (char *)(((uint64_t)t.s + 7) & ~7ull);
	t.v[t.n++] = path;
	if (dy) {
		put(&t, "pfz=0x%llx", (unsigned long long)ARM_PFZ);
		put_given(&t, S_NANO);
		host_random(r, sizeof r);
		put(&t, "stack_guard=0x%llx", (unsigned long long)(r[0] & ~0xff00ull));
		put(&t, "malloc_entropy=0x%llx,0x%llx", (unsigned long long)r[1], (unsigned long long)r[2]);
		put(&t, "ptr_munge=0x%llx", (unsigned long long)r[3]);
		put(&t, "main_stack=0x%llx,0x%llx,0x%llx,0x%llx", (unsigned long long)g_stack.top, (unsigned long long)size,
			(unsigned long long)at, (unsigned long long)all);
		put(&t, "executable_file=0x%llx,0x%llx", (unsigned long long)g_im.dev, (unsigned long long)g_im.ino);
		put(&t, "dyld_file=0x%llx,0x%llx", (unsigned long long)g_dy.dev, (unsigned long long)g_dy.ino);
		put_given(&t, S_CDHASH);
		put_given(&t, S_BOOTHASH);
		put_given(&t, S_ROOT);
		put(&t, "th_port=0x%x", host_thread_port());
		put_given(&t, S_EXPERIMENT);
		if (g_started)
			put_given(&t, S_CONFIG);
		else
			put(&t, "security_config=0x0");
		put_given(&t, S_HARDENED);
	}
	t.v[t.n++] = 0;
	uint64_t sp = ((uint64_t)strings - (uint64_t)t.n * 8) & ~15ull;
	memcpy((void *)sp, t.v, (size_t)t.n * 8);
	free(t.v);
	return sp;
}

/* A thread that the program has suspended inside translated code can not come out. Waiting for it for ever would only look like a hang. */
static void stuck(unsigned seconds, uint64_t tsd)
{
	if (seconds == 3)
		say("%s: waiting for a thread to leave its translated code (thread register %#llx); has the program suspended it?", g_path, (unsigned long long)tsd);
	if (seconds == 15)
		quit("a thread does not leave its translated code (thread register %#llx), most likely suspended by the program: not supported yet", (unsigned long long)tsd);
}

/* Exec made this process for the arm64 program itself: its identity, rights and signing flags are the program's, its words are all for the program. Whether it may
 * run was the kernel's decision, and pages that fail their check stay out of this process, whatever its flags. So no options, no own refusals, no mark. */
static void by_exec(char **envp, char **apple)
{
	const char *p = host_exec_path(apple);
	g_path = p ? strdup(p) : NULL;
	if (!g_path)
		quit("the kernel's strings do not name the program");
	static const char key[S_N][24] = { [S_NANO] = "MallocNanoZone=", [S_CDHASH] = "executable_cdhash=", [S_BOOTHASH] = "executable_boothash=", [S_ROOT] = "subsystem_root_path=",
		[S_EXPERIMENT] = "MallocExperiment=", [S_CONFIG] = "security_config=", [S_HARDENED] = "HardenedRuntime=" };
	for (int i = 0; i < S_N; i++)
		g_given[i] = host_exec_string(apple, key[i]);
	for (int i = 0; envp[i]; i++)	/* exec hides the DYLD_ names from the native dyld */
		if (envp[i][0] == 1 && !strncmp(envp[i] + 1, "YLD_", 4))
			envp[i][0] = 'D';
}

/* -C DIR: the program, its dynamic linker and all their files are looked up in a root folder of their own. a64run itself is started, linked and marked before
 * that and opens no file of its own afterwards. The folder that was checked is the one that is entered, by its descriptor. */
static void enter_root(const char *dir)
{
	struct stat st;
	int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		quit("-C %s: open: error %d", dir, errno);
	if (fstat(fd, &st))
		quit("-C %s: fstat: error %d", dir, errno);
	if (st.st_uid || (st.st_mode & (S_IWGRP | S_IWOTH)))
		quit("-C %s: the folder must belong to root and be writable by nobody else (owner %u, mode %#o)", dir, (unsigned)st.st_uid, (unsigned)(st.st_mode & 07777));
	if (fchdir(fd))
		quit("-C %s: fchdir: error %d", dir, errno);
	if (chroot("."))
		quit("-C %s: chroot: error %d", dir, errno);
	if (chdir("/"))
		quit("-C %s: chdir to its /: error %d", dir, errno);
	close(fd);
}

/* Started by hand: a64run is the program. Returns the place of the program's own name in argv, or 0 after a usage message. */
static int by_hand(int argc, char **argv, const char **dyld)
{
	bool stats = false, hard = true, keep = false;
	const char *own_dyld = NULL, *file = NULL, *root = NULL;
	int i = 1;
	for (; i < argc && argv[i][0] == '-'; i++) {
		if (!strcmp(argv[i], "-t"))
			g_trace = true;
		else if (!strcmp(argv[i], "-c"))
			g_check = true;
		else if (!strcmp(argv[i], "-s"))
			stats = true;
		else if (!strcmp(argv[i], "-B"))	/* and what each part of the program came to */
			stats = g_each = true;
		else if (!strcmp(argv[i], "-N"))
			hard = false;   /* for comparison only */
		else if (!strcmp(argv[i], "-J"))
			g_jit = true;
		else if (!strcmp(argv[i], "-R"))
			g_region = true;
		else if (!strcmp(argv[i], "-K"))
			g_exact = true;
		else if (!strcmp(argv[i], "-G"))
			g_makes = true;
		else if (!strcmp(argv[i], "-S"))	/* small, so that it fills up: own tests */
			g_cache_mb = 16;
		else if (!strcmp(argv[i], "-P"))
			g_prof = true;
		else if (!strcmp(argv[i], "-M"))
			g_memcheck = true;
		else if (!strcmp(argv[i], "-W"))
			g_kinds = true;
		else if (!strcmp(argv[i], "-U"))
			g_places = true;
		else if (!strcmp(argv[i], "-D"))
			g_dyld_default = true;
		else if ((!strcmp(argv[i], "-A") || !strcmp(argv[i], "-L")) && i + 1 < argc) {
			if (!save_option(argv[i][1], argv[i + 1]))
				quit("%s %s: not a full path, or not a number of megabytes", argv[i], argv[i + 1]);
			i++;
		} else if (!strcmp(argv[i], "-X")) {	/* Linux only, own tests: run saved translations from their files */
			if (!save_option('X', ""))
				quit("-X: only on Linux");
		} else if (!strcmp(argv[i], "-H") && i + 1 < argc && argv[i + 1][0] == '/')
			hint_folder(argv[++i]);
		else if (!strcmp(argv[i], "-F") && i + 1 == argc)
			keep = true;
		else if (!strcmp(argv[i], "-d") && i + 1 < argc)
			own_dyld = argv[++i];
		else if (!strcmp(argv[i], "-C") && i + 1 < argc)
			root = argv[++i];
		else
			break;
	}
	*dyld = own_dyld;
	proc_setup(i - 1, argv + 1);
	if (i + 1 < argc && !strcmp(argv[i], "-p")) {	/* the last option: the program's file; all that follows is its arguments, from its own name on */
		file = argv[i + 1];
		i += 2;
	}
	if (keep)
		keeper();
	else if (!file && (i >= argc || argv[i][0] == '-')) {
		say("usage: a64run [-c] [-R] [-K] [-G] [-S] [-J] [-N] [-d linker] [-D] [-t] [-s] [-P] [-M] [-W] [-U] [-C folder] [-A folder] [-H folder] [-F] [-L megabytes] [-X] program [arguments], or [...] -p file [name arguments]   (-d: use this dynamic linker, for our own tests, -R: the shared cache from the kernel's region for arm64 programs, -K: arm64e programs sign and check pointers as on hardware, -G: the program may make code in memory it asks for with MAP_JIT, -S: small code cache, for our own tests, -J: allow generated code, not checked by the kernel, for our own tests, -N: do not mark this process hard, for comparison only, -c: show the kernel's check of the code, -D: do not ask dyld for a private shared cache, -t: list system calls, -s: figures at the end, -P: where the time goes, -W: what the memory is made of at the end, -M: what becomes of pages made read-only, -U: places from the kernel that are not on a 16 KiB page, -C: enter this root folder first; the program and its dynamic linker are looked up there, -A: root's folder of saved translations, -H: the folder for hints to the helper that writes them, -F: be that helper, -L: how large the first folder may get, 2048 without it, -X: run them from their files, on Linux only, for our own tests)");
		return 0;
	}
	g_stats = stats;
	if (!worker())
		g_path = strdup(file ? file : argv[i]);		/* argv lies on the main thread's stack, which can go before the process */
	if (!g_path)
		quit("out of memory");
	if (hard) {
		/* Before anything is mapped or generated. XNU sets the mark and then returns EINVAL to a
		 * process without a valid signature (kern_proc.c): go on only in exactly that case. No second try, no undo. */
		uint32_t f0 = 0, f1 = 0;
		int e = host_mark_hard(&f0, &f1);
		if (g_check || e != G_EINVAL || !(f1 & 0x100))
			say("hard: csops(CS_OPS_MARKHARD) on this process: error %d; signing flags %#x before, %#x after", e, f0, f1);
		if (e != G_EINVAL || !(f1 & 0x100))
			quit("hard: not the expected answer (error 22 with the mark 0x100 set), stopped before running anything");
		g_hard = true;
	}
	if (g_region && !g_hard)	/* XNU keeps a page that failed its check only from a process with the mark */
		quit("-R does not go with -N: without the mark 0x100 the kernel would hand out pages of the shared region that failed their check");

	if (g_region && g_jit)	/* -J also skips the question whether a page is still code */
		quit("-R does not go with -J");
	if (host_sandboxed())
		quit("%s: this process is in a sandbox, whose rules for starting programs would see a64run and not this file, so it is not run", g_path);
	if (root && own_dyld)
		quit("-C does not go with -d");
	if (root) {
		enter_root(root);
		proc_no_self();
	}
	return i;
}

int main(int argc, char **argv, char **envp)
{
	struct sigaction sa;
	struct a64_config cfg;
	struct thr *first = calloc(1, sizeof *first);	/* as every thread's: the main thread can end before the process does */
	char **apple = envp;	/* the kernel's strings follow the environment */
	while (*apple++)
		;
	const char *own_dyld = NULL;
	int i = 0;
	g_quiet = host_setid();
#ifdef A64_SAY_TIME
	g_time_born = time_now();
#endif
	g_err_known = true;
	if (fstat(2, &g_err_file))
		g_err_file.st_ino = 0;	/* there is none */
	if (!first)
		quit("out of memory");
	const struct um_a64_who *who = region_who(apple);
	g_started = who != NULL;
	if (g_started)
		by_exec(envp, apple);
	else if (!(i = by_hand(argc, argv, &own_dyld)))
		return 2;
	if (g_quiet && !(stderr = fmemopen(NULL, 4096, "w+")))	/* the engine's and the C++ library's own messages go nowhere. macOS refuses "w" without a buffer */
		quit("no memory stream for messages: error %d", errno);
	given_env(argc, argv, envp);
	/* Signals that were ignored stay ignored after exec, blocked ones blocked; the two for faults are never blocked in the host. */
	for (int g = 1; g < 32; g++)
		if (host_sig(g) > 0 && !sigaction(host_sig(g), NULL, &sa) && sa.sa_handler == SIG_IGN)
			g_act[g].handler = 1;
	pthread_sigmask(SIG_BLOCK, NULL, &sa.sa_mask);
	first->held = (uint32_t)host_mask_to_guest(&sa.sa_mask) & FAULT_SIGS;
	memset(&sa, 0, sizeof sa);
	sigaddset(&sa.sa_mask, SIGSEGV);
	sigaddset(&sa.sa_mask, SIGBUS);
	pthread_sigmask(SIG_UNBLOCK, &sa.sa_mask, NULL);
	sa.sa_sigaction = on_signal;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigfillset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
#ifdef A64_FIRST_DIES
	host_action(G_SIGINFO, g_act[G_SIGINFO].handler);
#endif

	if (g_prof || g_memcheck)
		prof_start();
	arm_setup();
	if (worker()) {
		worker_map();
	} else if (g_started) {
		macho_adopt(&who->program, M_PROGRAM, &g_im);
		macho_adopt(&who->dyld, M_DYLD, &g_dy);
		g_im.saved = save_by_exec();
	} else {
		macho_load(g_path, M_PROGRAM, &g_im);
	}
	if (g_places)
		place_on(g_im.header, region_at());
	if (g_makes && g_im.no_dyld_names) {	/* hardened, restricted, or a platform program: the kernel would ask for an entitlement */
		say("%s is hardened or a platform program: it gets no memory for generated code", g_path);
		g_makes = false;
	}
	if (g_started) {
		;	/* the kernel has loaded both */
	} else if (g_im.dyld[0]) {
		if (!own_dyld && strcmp(g_im.dyld, "/usr/lib/dyld"))	/* as XNU: no other one */
			quit("%s: asks for the dynamic linker %s", g_path, g_im.dyld);
		macho_load(own_dyld ? own_dyld : g_im.dyld, M_DYLD, &g_dy);
		if (g_dy.entry_is_main)
			quit("%s: a dynamic linker can not start at main", own_dyld ? own_dyld : g_im.dyld);
	} else if (g_im.entry_is_main) {
		quit("%s: starts at main but names no dynamic linker", g_path);
	}

	uint64_t code_at;
	size_t code_len;
	memset(&cfg, 0, sizeof cfg);
	cfg.pac_off = worker() ? !worker_signs() : !signs_pointers(g_im.arm64e);
	cfg.count_blocks = g_each;
	cfg.keep = worker();
	cfg.page_ok = mem_page_ok;
	cfg.sum_known = mem_sum_known;
	cfg.sum_keep = mem_sum_keep;
	cfg.read_code = worker() ? worker_read : NULL;
	cfg.may_exec = mem_may_exec;
	cfg.counter = host_counter;
	cfg.stuck = stuck;
	cfg.counter_hz = host_counter_hz();
	cfg.code_cache_bytes = (size_t)g_cache_mb << 20;
	if (g_started && who->code_addr) {	/* a program that may run signed pages only: exec made the one place where that does not hold */
		if (who->code_size < cfg.code_cache_bytes + GPAGE)
			cfg.code_cache_bytes = (who->code_size & ~(GPAGE - 1)) - GPAGE;
		if ((who->code_addr & (GPAGE - 1)) || who->code_size < (16 << 20) + GPAGE)
			quit("the kernel's region for translated code lies at %#llx and has %#llx bytes", (unsigned long long)who->code_addr, (unsigned long long)who->code_size);
		cfg.code_at = (void *)who->code_addr;
		cfg.code_size = who->code_size;
	}
	cfg.saved_space = save_space();
#ifdef A64_SAY_TIME
	cfg.saved_wanted = save_wanted() && !worker() ? save_missing : NULL;
	cfg.saved_made = cfg.saved_wanted ? save_made : NULL;
#else
	cfg.saved_wanted = save_wanted() && !worker() ? save_stretch : NULL;
#endif
	host_random(&cfg.keys, sizeof cfg.keys);
	if (!g_exact)	/* PACGA then gives a fixed result, the same in every process: QARMA5 with the key 0 */
		memset(cfg.keys.k[4], 0, sizeof cfg.keys.k[4]);
	region_keys(&cfg.keys);
	const int none = a64_engine_init(&cfg);
	if (none)
		quit("%s: no memory for translated code: the kernel refused %s with error %d", g_path, a64_refused, none);
	a64_code_memory(&code_at, &code_len);
	mem_ours(cfg.code_at ? who->code_addr : code_at, cfg.code_at ? who->code_size : code_len, cfg.code_at);
	a64_saved_space(&code_at, &code_len);
	mem_ours_saved(code_at, code_len);
	save_start(!cfg.pac_off, g_im.saved);
	if (g_started && save_wanted()) {
		macho_saved(&who->program, g_path, &g_im);
		macho_saved(&who->dyld, g_im.dyld, &g_dy);
	}
	if (worker())
		worker_run();

	if (g_prof || g_memcheck)
		prof_point("ready to start");
	first->regs.sp = make_stack(argc - i, argv + i);
	first->regs.pc = g_im.dyld[0] ? g_dy.entry : g_im.entry;
	thread_setup(first);
	hold_in(first);
	entry_begin(&g_dy);
	loop();
}
