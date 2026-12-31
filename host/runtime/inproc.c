/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * inproc (scratch, off by default, XNU_UM_INPROC=1): guest processes that have the XNU kernel and this host program
 * mapped and enter them by a stack switch. One struct ipp per process; [0] is the server.
 *
 * Kernel window. IP_KTAB holds one word per 4 KiB: pa | prot << 1 | 1. Each process fills its window from the table on
 * a fault (um_ip_kfault, in the SIGSEGV handler) under its own lock p->klk, with system calls only: it takes no other
 * host lock, so any host or kernel code may be interrupted by it, also the holder of the same process's klk (klk_enter). Such
 * a holder touches kernel memory only through its own stack. A changed or removed valid entry is announced to every other process and the
 * caller waits until each one's helper thread dropped the range (um_ip_zap).
 *
 * Isolation is weak: user code in such a process can read, and without protection keys write, kernel memory. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* the fast build force-includes ipsync.h, which sets it; the normal build does not */
#endif
#include "runtime_int.h"
#include "inproc_arch.h"
#include "iplk.h"
#include "um/hostops.h"
#include "um/hostops_b.h"
#include "iptrim.h"
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <malloc.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/rseq.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/userfaultfd.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef P_PIDFD                      /* glibc before 2.36 */
#define P_PIDFD 3
#endif
#define NIPP 1024
#define NTLS 16384                   /* = NTLS_ in ipentry.S: threads of all guest processes */
#define SSZ  65536ull                 /* host stack a thread starts on */
#define HSZ  (256ull << 10)           /* host stack for hostops */
#define THSZ (IA_ASZ + SSZ + HSZ)         /* one thread's block: record and alternate stack, start stack, host stack */
#define KICK_SIG SIGURG
#define NREGW ((UM_KWIN_END - UM_KWIN_BASE) >> 21)  /* 2 MiB regions of the kernel window */
#define NREGD 32768u                                /* then those of the first 64 GiB of the file (DAX) window */
#define NREG (NREGW + NREGD)

struct ipp {
	_Atomic int used;                 /* 0 free, 1 being made, 2 has the kernel mapped */
	_Atomic int gone;                 /* killed on purpose (its address space is destroyed) */
	_Atomic int hbusy, hstop;         /* its helper has files open or the trim token, 2: a full trim (um_ip_in); it is to be ended: no new trim (helper_in) */
	_Atomic uint32_t gen;             /* counts the uses of this slot: the watcher must not mix up two processes */
	int pid, pidfd;
	int ufd;                          /* its userfaultfd for the heap file; the fd table is everybody's */
	_Atomic int mfd;                  /* its /proc/PID/statm, opened at the first use, -1 before */
	_Atomic uint32_t bell;            /* futex: work for the helper */
	_Atomic uint32_t zreq;            /* the last unmap it was asked to serve */
	_Atomic uint32_t zdone;           /* futex: last served unmap */
	_Atomic uint64_t lzdone;          /* futex (low half): last lazy unmap it has served */
	_Atomic uint32_t idle;            /* its helper sleeps, or is about to */
	_Atomic uint32_t ink;             /* its threads that are in kernel code now: not in user code, not parked */
	struct klk {
		_Atomic uint32_t w;       /* futex: the owner's thread number, bit 31: somebody may sleep */
#if defined(UM_KLK_DIAG) || defined(UM_SYCPU)
		_Atomic uint64_t site, t;
#endif
	} klk;
	_Atomic uint32_t live;            /* futex: threads that may still run kernel or host code */
	void *as;
	struct ipthr *thr;
	void (*run)(void *);
	void *arg;
	void *rseq;
	uint64_t t_new;
	uint32_t trf;
	_Atomic uint32_t act;             /* a thread entered the kernel since the helper last looked */
	_Atomic uint32_t trimmed;         /* its page tables were dropped and nothing ran since: the helper sleeps without a timer */
	_Atomic uint32_t hole, holes;     /* a trim has a hole in the map now; it ever had one */
	uint64_t t_trim, t_pos;           /* helper only: the end of the last trim; where a stopped one goes on */
	uint32_t n_trim;
	uint64_t t_act;                   /* helper only: when it last saw the process active */
	uint64_t t_light, light_pte;      /* helper only: the last light trim (or look), page tables just after it (KiB) */
#define NWARM 320
	_Atomic uint64_t wk_t;            /* when it first ran after a trim */
	_Atomic uint32_t wn;              /* kernel pages it faulted in just after wakes, for the next one: entries, then where to replace */
	uint32_t wown;                    /* pages of its own set that the last trim mapped again */
	uint32_t wa[NWARM];               /* page - UM_KWIN_BASE / 4096 */
#ifdef UM_SYCPU
	_Atomic uint32_t h_tid;           /* its helper; when it last woke; when somebody last asked for klk to serve, got it, was done */
	_Atomic uint64_t h_up, s_ask, s_klk, s_done;
#endif
	_Atomic int go;                   /* a spare: 1 = waiting for its address space, 2 = has it */
	_Atomic uint32_t cl;              /* futex, reuse: 1 its helper shall clean it, 2 done, 3 failed */
	_Atomic uint32_t lazy;            /* its program used MADV_FREE */
	uint32_t uses;                    /* address spaces it had before this one */
	_Atomic uint32_t fk;              /* futex, clone fork: 1 cleaned, 2 + n: step n failed */
	uint64_t (*keep)[2];              /* clone fork: the only user memory it may keep */
	uint32_t nkeep;
	int fresh;                        /* its program may not get, nor leave behind, a used process */
	struct ipthr *h0;                 /* the helper's record */
	_Atomic uint64_t kf_n, kf_pages;
	_Atomic uint64_t sg_n;            /* test build: SIGSEGVs, and the figures its last address space ended with */
	uint64_t pf0[3];
	int byclone;
	_Atomic uint64_t seen[NREG / 64 + 1];   /* regions where it may have a mapping made from the table */
};
static struct ipp g_p[NIPP];
#define WARM_NS 20000000ull               /* a wake is over after this */
static uint32_t g_warm = 2;               /* XNU_UM_INPROC_WARM: 0 off, 1 the waking thread maps the wake set, 2 the helper does after a trim */
#define NWKG 2048u
#define WKG_MIN 3u
static _Atomic uint64_t g_wkg[NWKG];      /* pages that many processes need at a wake: page << 8 | count. Only a hint */
static void wkg_add(uint64_t pg)
{
	uint32_t i = (uint32_t)((pg * 0x9e3779b97f4a7c15ull) >> 53), free = NWKG;
	for (uint32_t k = 0; k < 8; k++, i = (i + 1) % NWKG) {
		const uint64_t w = atomic_load_explicit(&g_wkg[i], memory_order_relaxed);
		if (w >> 8 == pg && (w & 255)) {
			if ((w & 255) < 255)
				atomic_store_explicit(&g_wkg[i], w + 1, memory_order_relaxed);
			return;
		}
		if (free == NWKG && (w & 255) == 0)
			free = i;
	}
	if (free != NWKG)
		atomic_store_explicit(&g_wkg[free], pg << 8 | 1, memory_order_relaxed);
}
static _Atomic uint64_t st_ws_own, st_ws_all, st_ws_ns, st_ws_blk, st_ws_b4, st_ws_b8, st_ws_b16;
static int trim_go_on(struct ipp *p, uint32_t s);
static int trim_in(struct ipp *p, uint32_t s);
static void wake_set(struct ipp *p, uint32_t s);
static _Atomic uint64_t st_wo[2], st_wo_kf[2], st_wo_lf[2], st_wo_n[2];      /* [1]: with an own set */
static __thread uint64_t t_wk, t_wk_mf;
static uint64_t mf_thread(void) { struct rusage u; getrusage(RUSAGE_THREAD, &u); return (uint64_t)u.ru_minflt; }
static _Atomic uint64_t st_wk, st_wk_kf, st_wk_kf_ns, st_warm, st_warm_ns, st_warm_none;
static void warm(struct ipp *p);
static _Atomic int g_trim_own;
static _Atomic uint64_t st_wk_age[5];
static _Atomic int g_np = 1;          /* entries used so far: scans end here (an entry is 32 KiB) */
/* The prepared parent (XNU_UM_INPROC_PARENT=0: off). A guest process forked from the server costs 20 ms: Linux copies
   thousands of mappings. This one holds only what every guest process keeps (kernel image, RAM, host program), all with
   the protection key set, and does nothing but serve kernel unmaps and clone itself. */
static struct { struct ipp *p; int off; _Atomic uint32_t req, rep; struct ipp *np; struct ipthr *nh; long pid;
	/* one clone made ahead (XNU_UM_INPROC_SPARE=0: off): an ordinary idle guest process that has no address space yet. It
	   serves kernel unmaps like any other, and one that is behind catches up when its first thread enters the kernel */
	_Atomic(struct ipp *) spare; _Atomic int want; } g_par;
static int g_spare_on = 1;
static _Atomic uint64_t st_spare;
static uint32_t g_trf[8] = { 0 };    /* XNU_UM_INPROC_TRF=a[,b...]: guest processes take these in turn (to compare in one boot) */
static uint32_t g_trf_n = 1, g_trf_i;
int um_ip_pk = -1;                   /* protection key of all kernel and host memory in guest processes, -1 = none */
static _Atomic uint64_t st_cl_ns, st_rdy_ns, st_rdy_n, st_srv_ns, st_skip, st_pkf;
static pthread_mutex_t g_zlk = PTHREAD_MUTEX_INITIALIZER;      /* one unmap at a time; also the process table */
static struct { uint64_t va, size; uint32_t prot; int kind; _Atomic uint32_t seq; } g_z;
static _Atomic uint64_t st_zap, st_zap_ns, st_zap_max, st_zap_procs, st_made, st_made_ns, st_thr, st_kset, st_khad;
static _Atomic uint64_t st_kf, st_kf_ns, st_mbx;
static _Atomic uint32_t g_nlive;     /* guest processes that have the kernel mapped */
__thread struct ipp *um_ip_self;
__thread struct ipthr *um_ip_thr;
static __thread uint64_t t_kf_addr;
/* one kernel fault in 16 is split: elapsed, wait for klk, the map call, on the CPU, off it after a sleep / a preemption only */
static _Atomic uint64_t st_ks_n, st_ks_ns, st_ks_lk, st_ks_map, st_ks_cpu, st_ks_slp, st_ks_pre, st_ks_nslp, st_ks_npre, st_ks_max;
static __thread uint32_t t_ks;
static __thread uint32_t t_kf_rep;

static long fx(void *w, int op, uint32_t v, const struct timespec *ts) { return UM_SY(SY_FUTEX, syscall(SYS_futex, w, op, v, ts, NULL, 0)); }
static uint64_t cpu_ns(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static struct ipp *me(void) { return um_ip_self ? um_ip_self : &g_p[0]; }

/* ------------------------------------------------ iplk.h */
#define NLK 256u
struct lkr { _Atomic uint64_t t0, t1; uint64_t cpu; int tid; int kind; int slept; };
static _Atomic uint64_t *kt(uint64_t va);
static struct lkr g_lk[NIPP][NLK];
static _Atomic uint32_t g_lkn[NIPP];
int um_ip_lk_on;
#ifdef UM_SYCPU
struct um_sy um_sy_st[SY_N];
__thread uint32_t um_sy_c;
static void zw_say(void);
void um_pu_say(void);
static void sg_say(void);
static void sy_say(void)
{
	static const char *const nm[SY_N] = { "kmmap", "kremap", "kprot", "kunmap", "ummap", "uprot", "uunmap", "uother", "tmove", "tunmap", "tdrop", "tmisc",
		"scan", "query", "clone", "uffd", "punch", "exit", "futex", "futex2", "yield", "thread", "slot wake", "slot wait", "half wake" };
	uint64_t b = ~0ull;
	for (int i = 0; i < 32; i++) {
		const uint64_t a = um_sy_now(), d = um_sy_now() - a;
		b = d < b ? d : b;
	}
	char l[1600];
	int o = 0;
	for (int k = 0; k < SY_N && o < 1500; k++) {
		const uint64_t n = atomic_load(&um_sy_st[k].n), t = atomic_load(&um_sy_st[k].t), c = atomic_load(&um_sy_st[k].cpu);
		const uint64_t a = t && c / t > b ? c / t - b : 0;
		if (n)
			o += snprintf(l + o, sizeof(l) - (size_t)o, " %s %llu x %llu ns = %llu ms;", nm[k], (unsigned long long)n, (unsigned long long)a, (unsigned long long)(a * n / 1000000));
	}
	um_log("inproc: CPU of Linux calls:%s", l);
}
#endif
__thread struct ipp *um_ip_lk_for;
static struct { _Atomic uint64_t n, ns, cpu, slept, max, h1ms, ov, ovs, ovn, xp, xo; } g_lks[LK_N];
static _Atomic uint64_t st_lkw[2][4];        /* slow faults that were preempted only / that slept: n, wait for klk, map call, klk was most of it */
static _Atomic uint64_t st_lkh[4];
static _Atomic uint64_t st_nx[2][5];
static _Atomic uint64_t st_im[64][4], st_rl[2][4];     /* image blocks: faults, pages, first in this process, entry flags changed inside; run lengths 1, 2-3, 4-15, 16+ */
static _Atomic uint64_t st_lkf, st_lkf_ns, st_lkf_none, st_lkf_open, st_lkf_gap;
static long nvcsw(void) { struct rusage u; getrusage(RUSAGE_THREAD, &u); return u.ru_nvcsw; }
struct um_ip_lk um_ip_lk_begin(int kind, uint64_t len)
{
	const uint32_t i = (uint32_t)((um_ip_lk_for ? um_ip_lk_for : me()) - g_p);
	struct lkr *r = &g_lk[i][atomic_fetch_add_explicit(&g_lkn[i], 1, memory_order_relaxed) % NLK];
	(void)len;
	atomic_store(&r->t0, 0);
	r->tid = (int)syscall(SYS_gettid);
	r->kind = kind;
	r->slept = -1;
	atomic_store(&r->t1, 0);
	const struct um_ip_lk b = { .r = r, .sw = nvcsw(), .cpu = cpu_ns() };
	atomic_store(&r->t0, um_now_ns());
	return b;
}
#ifdef UM_SYCPU
__thread uint64_t um_ip_lkslept[18];
_Static_assert(LK_N == 18, "hostops_b.h self_lk");
static _Atomic uint64_t st_cb[LK_N][4][2], st_cbh[2][LK_N][2];   /* slow calls that slept: n, ns; the call that ended just before the wake: same / other process, by kind */
/* this thread slept in a map call from a to b. A lock is handed over when its holder's call ends, so look for the call of another thread
   that lasted for half of the wait and ended just before b. 0: one of this process, 1: of another process (the RAM file has a lock of its
   own), 2: both kinds are possible, 3: none, e.g. a page fault that Linux handled itself */
static void lk_waker(int kind, uint64_t a, uint64_t b)
{
	const int self = (int)syscall(SYS_gettid), mi = (int)(me() - g_p);
	uint64_t best[2] = { 0, 0 };
	int bk[2] = { 0, 0 };
	for (int q = 0; q < atomic_load(&g_np); q++)
		for (uint32_t j = 0; j < NLK; j++) {
			struct lkr *r = &g_lk[q][j];
			const uint64_t t0 = atomic_load(&r->t0), t1 = atomic_load(&r->t1);
			if (!t0 || !t1 || r->tid == self || t1 < t0 || t1 + 300000 < b || t1 > b + 20000 || t0 >= t1)
				continue;
			const uint64_t o = t1 - (t0 > a ? t0 : a);
			const int k = q != mi;
			if (t1 > a && o > (b - a) / 2 && o > best[k])
				best[k] = o, bk[k] = r->kind;
		}
	const int c = best[0] && best[1] ? 2 : best[0] ? 0 : best[1] ? 1 : 3;
	atomic_fetch_add(&st_cb[kind][c][0], 1);
	atomic_fetch_add(&st_cb[kind][c][1], b - a);
	for (int k = 0; k < 2; k++)
		if (best[k]) {
			atomic_fetch_add(&st_cbh[k][bk[k]][0], 1);
			atomic_fetch_add(&st_cbh[k][bk[k]][1], b - a);
		}
}
#endif
void um_ip_lk_end(struct um_ip_lk b)
{
	struct lkr *r = b.r;
	const uint64_t t = um_now_ns(), c = cpu_ns() - b.cpu, d = t - atomic_load(&r->t0);
	const int sl = nvcsw() != b.sw;
	const int k = r->kind;
	r->cpu = c;
	r->slept = sl;
	atomic_store(&r->t1, t);
#ifdef UM_SYCPU
	if (sl) {
		um_ip_lkslept[k] += d;
		if (d > 500000 && k != LK_EXIT)
			lk_waker(k, t - d, t);
	}
#endif
	atomic_fetch_add_explicit(&g_lks[k].n, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&g_lks[k].ns, d, memory_order_relaxed);
	atomic_fetch_add_explicit(&g_lks[k].cpu, c, memory_order_relaxed);
	atomic_fetch_add_explicit(&g_lks[k].slept, (uint64_t)sl, memory_order_relaxed);
	if (!sl) {
		atomic_fetch_add_explicit(&g_lks[k].h1ms, d > 1000000, memory_order_relaxed);
		uint64_t m = atomic_load(&g_lks[k].max);
		while (d > m && !atomic_compare_exchange_weak(&g_lks[k].max, &m, d))
			;
	}
}
/* this thread's fault waited from a to b: which calls of other threads overlapped that */
static void lk_blame(uint64_t a, uint64_t b)
{
	const uint32_t i = (uint32_t)(me() - g_p);
	const int self = (int)syscall(SYS_gettid);
	uint64_t held = 0;
	int open = 0;
	for (uint32_t j = 0; j < NLK; j++) {
		struct lkr *r = &g_lk[i][j];
		const uint64_t t0 = atomic_load(&r->t0), t1 = atomic_load(&r->t1);
		if (!t0 || r->tid == self || t0 >= b || (t1 && t1 <= a))
			continue;
		const uint64_t o = (t1 && t1 < b ? t1 : b) - (t0 > a ? t0 : a);
		if (!t1) {
			open++;
			continue;
		}
		atomic_fetch_add(r->slept ? &g_lks[r->kind].ovs : &g_lks[r->kind].ov, o);
		if (!r->slept) {
			held += o;
			atomic_fetch_add(&g_lks[r->kind].ovn, o > (b - a) / 2);
		}
	}
	/* the RAM file has one lock for all processes: who in any process was in a call for most of this wait */
	int hit = 0;
	for (int q = 0; q < atomic_load(&g_np); q++)
		for (uint32_t j = 0; j < NLK; j++) {
			struct lkr *r = &g_lk[q][j];
			const uint64_t t0 = atomic_load(&r->t0), t1 = atomic_load(&r->t1);
			if (!t0 || r->tid == self || t0 >= b || (t1 && (t1 <= a || r->slept)))
				continue;
			const uint64_t o = (t1 && t1 < b ? t1 : b) - (t0 > a ? t0 : a);
			if (o > (b - a) * 3 / 4) {
				hit |= t1 ? 1 : 2;
				atomic_fetch_add(t1 ? &g_lks[r->kind].xp : &g_lks[r->kind].xo, 1);
			}
		}
	atomic_fetch_add(&st_lkh[hit], 1);
	atomic_fetch_add(&st_lkf, 1);
	atomic_fetch_add(&st_lkf_ns, b - a);
	atomic_fetch_add(&st_lkf_none, held < (b - a) / 10);
	atomic_fetch_add(&st_lkf_open, open != 0);
	atomic_fetch_add(&st_lkf_gap, held < b - a ? b - a - held : 0);
}
static void lk_stats(void)
{
#ifdef UM_SYCPU
	ia_hold_say();
#endif
	static const char *const nm[LK_N] = { "kernel mmap", "kernel mremap", "kernel protect", "kernel munmap", "user mmap", "user mprotect", "user munmap",
		"user other", "trim move", "trim munmap", "trim drop", "trim mmap", "pagemap scan", "maps query", "clone", "write tracking", "hole punch", "process end" };
	const uint64_t n = atomic_load(&st_lkf);
	if (!um_ip_lk_on)
		return;
#ifdef UM_SYCPU
	for (int k = 0; k < LK_N; k++)
		if (atomic_load(&st_cb[k][0][0]) + atomic_load(&st_cb[k][1][0]) + atomic_load(&st_cb[k][2][0]) + atomic_load(&st_cb[k][3][0])) {
			uint64_t v[8];
			for (int i = 0; i < 8; i++)
				v[i] = atomic_load(&st_cb[k][i / 2][i % 2]) / (i % 2 ? 1000 : 1);
			um_log("iplk: @@CB %s asleep over 0.5 ms; ended just before: this process %llu/%llu us, another %llu/%llu us, both %llu/%llu us, none %llu/%llu us", nm[k],
			       (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3], (unsigned long long)v[4],
			       (unsigned long long)v[5], (unsigned long long)v[6], (unsigned long long)v[7]);
		}
	for (int q = 0; q < 2; q++)
		for (int k = 0; k < LK_N; k++)
			if (atomic_load(&st_cbh[q][k][0]))
				um_log("iplk: @@CH %s process: %s %llu/%llu us", q ? "another" : "this", nm[k], (unsigned long long)atomic_load(&st_cbh[q][k][0]),
				       (unsigned long long)atomic_load(&st_cbh[q][k][1]) / 1000);
#endif
	um_log("iplk: kernel faults over 1 ms: %llu, %llu ms in all; no recorded holder in %llu, still running calls in %llu, time without a recorded holder %llu ms\n",
	       (unsigned long long)n, (unsigned long long)(atomic_load(&st_lkf_ns) / 1000000), (unsigned long long)atomic_load(&st_lkf_none),
	       (unsigned long long)atomic_load(&st_lkf_open), (unsigned long long)(atomic_load(&st_lkf_gap) / 1000000));
	um_log("iplk: slow faults that slept, any process: a call that did not sleep covered 3/4 of the wait in %llu, a call still running in %llu, both %llu, none %llu\n",
	       (unsigned long long)atomic_load(&st_lkh[1]), (unsigned long long)atomic_load(&st_lkh[2]), (unsigned long long)atomic_load(&st_lkh[3]), (unsigned long long)atomic_load(&st_lkh[0]));
	for (int k = 0; k < LK_N; k++)
		if (atomic_load(&g_lks[k].xp) || atomic_load(&g_lks[k].xo))
			um_log("iplk: likely holder %-14s %llu, still running %llu\n", nm[k], (unsigned long long)atomic_load(&g_lks[k].xp), (unsigned long long)atomic_load(&g_lks[k].xo));
	for (int k = 0; k < 2; k++)
		um_log("iplk: kernel faults in %s: mapping 1 page %llu, 2-3 %llu, 4-15 %llu, 16 and more %llu\n", k ? "the image" : "other memory", (unsigned long long)atomic_load(&st_rl[k][0]),
		       (unsigned long long)atomic_load(&st_rl[k][1]), (unsigned long long)atomic_load(&st_rl[k][2]), (unsigned long long)atomic_load(&st_rl[k][3]));
	for (int k = 0; k < 2; k++)
		um_log("iplk: after the mapped run in %s: no page %llu, descending %llu, same run with other bits %llu, elsewhere in RAM %llu, end of 2 MiB %llu\n", k ? "the image" : "other memory",
		       (unsigned long long)atomic_load(&st_nx[k][0]), (unsigned long long)atomic_load(&st_nx[k][1]), (unsigned long long)atomic_load(&st_nx[k][2]),
		       (unsigned long long)atomic_load(&st_nx[k][3]), (unsigned long long)atomic_load(&st_nx[k][4]));
	static _Atomic int once;
	if (atomic_load(&st_im[25][0]) > 3000 && !atomic_exchange(&once, 1))
		for (int k = 0; k < 512; k += 8) {
			uint64_t v[8];
			for (int j = 0; j < 8; j++)
				v[j] = atomic_load(kt(UM_KIMAGE_BASE + (25ull << 21) + (uint64_t)(k + j) * IP_PG)) >> IP_PGSH & 0xfffffff;
			um_log("iplk: +50 MiB page %d: frames %llx %llx %llx %llx %llx %llx %llx %llx\n", k, (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3],
			       (unsigned long long)v[4], (unsigned long long)v[5], (unsigned long long)v[6], (unsigned long long)v[7]);
		}
	for (int k = 0; k < 64; k++)
		if (atomic_load(&st_im[k][0]))
			um_log("iplk: image +%d MiB: faults %llu, pages %llu, other block before %llu, by mremap %llu\n", k * 2, (unsigned long long)atomic_load(&st_im[k][0]),
			       (unsigned long long)atomic_load(&st_im[k][1]), (unsigned long long)atomic_load(&st_im[k][2]), (unsigned long long)atomic_load(&st_im[k][3]));
	for (int k = 0; k < 2; k++)
		um_log("iplk: slow faults that %s: %llu, waited %llu ms for this process's own lock (most of %llu), %llu ms in the map call\n", k ? "slept" : "were preempted only",
		       (unsigned long long)atomic_load(&st_lkw[k][0]), (unsigned long long)(atomic_load(&st_lkw[k][1]) / 1000000), (unsigned long long)atomic_load(&st_lkw[k][3]),
		       (unsigned long long)(atomic_load(&st_lkw[k][2]) / 1000000));
	for (int k = 0; k < LK_N; k++) {
		const uint64_t c = atomic_load(&g_lks[k].n);
		if (c)
			um_log("iplk: %-14s n %llu avg %llu ns CPU %llu slept %llu; without a sleep: > 1 ms %llu longest %llu us; during slow faults: held %llu ms (most of %llu faults), waiting too %llu ms\n",
			       nm[k], (unsigned long long)c, (unsigned long long)(atomic_load(&g_lks[k].ns) / c), (unsigned long long)(atomic_load(&g_lks[k].cpu) / c),
			       (unsigned long long)atomic_load(&g_lks[k].slept), (unsigned long long)atomic_load(&g_lks[k].h1ms), (unsigned long long)(atomic_load(&g_lks[k].max) / 1000),
			       (unsigned long long)(atomic_load(&g_lks[k].ov) / 1000000), (unsigned long long)atomic_load(&g_lks[k].ovn), (unsigned long long)(atomic_load(&g_lks[k].ovs) / 1000000));
	}
}
/* what fault-around could save: was the 64 KiB / 2 MiB block of this fault faulted in before by this process (last 1024 blocks), and
   how many of the 15 neighbours does the table allow */
static uint32_t g_fa[NIPP][2][1024];
static _Atomic uint64_t st_fa_n, st_fa_64k, st_fa_2m, st_fa_nb;
int um_ip_pid(const struct ipp *p) { return p->pid; }
int um_ip_pidfd(const struct ipp *p) { return p->pidfd; }

/* ------------------------------------------------ p->klk
   Host code may run on a kernel stack, and that stack is in the kernel window: it can be unmapped here (a trim, or an old
   record of an address that is a stack again) and is mapped by the fault handler like everything else. If that happens to
   the holder of klk, the handler must not wait for klk. So the lock word is the owner's thread number: it is known from
   the moment the lock is taken, and um_ip_kfault goes on under the lock the thread has. Bit 31: somebody may sleep. */
#define KLK_W 0x80000000u
static int g_tid_off;                                  /* ia_tid_off; 0: not known yet */
static _Atomic uint64_t st_nest;                       /* faults of the thread that had klk */
static uint32_t self_tid(void)
{
	if (!g_tid_off)
		return (uint32_t)syscall(SYS_gettid);
	return *(const volatile uint32_t *)(uintptr_t)(ia_tp() + (uint64_t)g_tid_off);
}
static int klk_mine(struct ipp *p) { return (atomic_load_explicit(&p->klk.w, memory_order_relaxed) & ~KLK_W) == self_tid(); }
#ifdef UM_KLK_DIAG
static void klk_bad(struct ipp *p, const char *what, void *site)
{
	struct klk *d = &p->klk;
	char m[320];
	const int l = snprintf(m, sizeof(m), "\nxnu-um: inproc: KLK process %d thread %u %s at host+%#llx; owner %u from host+%#llx %llu us ago\n",
	                       p->pid, self_tid(), what, (unsigned long long)(uintptr_t)site - IP_HOST, atomic_load(&d->w) & ~KLK_W,
	                       (unsigned long long)atomic_load(&d->site) - IP_HOST, (unsigned long long)(um_now_ns() - atomic_load(&d->t)) / 1000);
	(void)!write(2, m, (size_t)l);
	syscall(SYS_exit_group, 135);                /* the watcher stops the VM */
}
#endif
static void klk_lock_at(struct ipp *p, void *site)
{
	const uint32_t t = self_tid();
	uint32_t c = 0;
	(void)site;
#ifdef UM_KLK_DIAG
	if (klk_mine(p))
		klk_bad(p, "takes its map lock again", site);
#endif
	for (int i = 0; i < 100; i++, c = 0) {
		if (atomic_compare_exchange_strong_explicit(&p->klk.w, &c, t, memory_order_acquire, memory_order_relaxed))
			goto got;
		ia_pause();
	}
	UM_SLP_BEG;
	for (;;) {
		c = atomic_load_explicit(&p->klk.w, memory_order_relaxed);
		if (!c) {                             /* others may sleep: keep the bit */
			if (atomic_compare_exchange_strong_explicit(&p->klk.w, &c, t | KLK_W, memory_order_acquire, memory_order_relaxed))
				break;
		} else if ((c & KLK_W) || atomic_compare_exchange_strong_explicit(&p->klk.w, &c, c | KLK_W, memory_order_relaxed, memory_order_relaxed)) {
			fx(&p->klk.w, FUTEX_WAIT, c | KLK_W, NULL);
		}
	}
	UM_SLP_END(2);
got:;
#if defined(UM_KLK_DIAG) || defined(UM_SYCPU)
	atomic_store(&p->klk.site, (uint64_t)(uintptr_t)site);
	atomic_store(&p->klk.t, um_now_ns());
#endif
}
static __attribute__((noinline)) void klk_lock(struct ipp *p) { klk_lock_at(p, __builtin_return_address(0)); }
static __attribute__((noinline)) void klk_unlock(struct ipp *p)
{
#ifdef UM_KLK_DIAG
	if (!klk_mine(p))
		klk_bad(p, "releases a map lock it does not have", __builtin_return_address(0));
#endif
	if (atomic_exchange_explicit(&p->klk.w, 0, memory_order_release) & KLK_W)
		fx(&p->klk.w, FUTEX_WAKE, 1, NULL);
}
/* the fault handler: 1 = taken here, 0 = the interrupted code of this thread has it */
static __attribute__((noinline)) int klk_enter(struct ipp *p)
{
	if (klk_mine(p)) {
		atomic_fetch_add_explicit(&st_nest, 1, memory_order_relaxed);
		return 0;
	}
	klk_lock_at(p, __builtin_return_address(0));
	return 1;
}
/* this thread goes to user code or parks */
static void klk_none(struct ipp *p, void *site)
{
	(void)p;
	(void)site;
#ifdef UM_KLK_DIAG
	if (klk_mine(p))
		klk_bad(p, "leaves kernel code with its map lock held", site);
#endif
}
static void klk_say(const struct ipp *p)
{
	const uint32_t w = atomic_load(&p->klk.w), o = w & ~KLK_W;
	char n[64], b[160] = "gone";
	snprintf(n, sizeof(n), "/proc/%d/task/%u/syscall", p->pid, o);
	const int fd = o ? open(n, O_RDONLY | O_CLOEXEC) : -1;
	const ssize_t r = fd >= 0 ? read(fd, b, sizeof(b) - 1) : -1;
	if (fd >= 0)
		close(fd);
	if (r > 0)
		b[r - (b[r - 1] == '\n')] = 0;
	if (!o)
		um_log("inproc:   its map lock is free");
	else
		um_log("inproc:   its map lock: thread %u has it%s, state: %s", o, w & KLK_W ? ", others wait" : "", b);
#ifdef UM_KLK_DIAG
	um_log("inproc:   KLK last taken at host+%#llx %llu us ago", (unsigned long long)atomic_load(&p->klk.site) - IP_HOST,
	       (unsigned long long)(um_now_ns() - atomic_load(&p->klk.t)) / 1000);
#endif
}

/* ------------------------------------------------ kernel window table */
static _Atomic uint64_t *kt(uint64_t va) { return (_Atomic uint64_t *)IP_KTAB + ((va - UM_KWIN_BASE) >> IP_PGSH); }
void um_ip_klock(void) { klk_lock_at(me(), __builtin_return_address(0)); }
void um_ip_kunlock(void) { klk_unlock(me()); }

/* ------------------------------------------------ lazy unmaps (XNU_UM_INPROC_LAZY=0: off)
   Kernel code does not use an address after it was unmapped, so an old mapping in another process does no harm until the
   address is mapped again: only then could that process reach the wrong page. So an unmap records its range, stores the
   record's number in the table words, and wakes the helpers. Before an address is mapped again, um_ip_premap waits until
   every process that may have the old mapping has served that number. An unmap runs under XNU's pmap lock: it must not wait.
   As with lazy TLB flushes, a guest process serves pending records itself when a thread enters the kernel (um_ip_in). A
   process whose threads are all in user code, parked, stopped or gone (ink = 0) counts as served: it cannot use an old
   mapping before it has passed um_ip_in. The server always counts as inside. */
#define NLZ 8192u
static struct { _Atomic uint64_t seq, va, size; } g_lz[NLZ];   /* record n is in [n % NLZ]; seq = n: complete */
static _Atomic uint64_t g_lzseq;                      /* last record */
static int g_lazy = 1;
static _Atomic uint64_t st_lzin, st_lzall, st_lzspin, st_lzchk, st_lzw, st_lzw_ns, st_lzw_max, st_lzfull, st_lzallin, st_inw, st_inw_max;
static int seen(const struct ipp *p, uint64_t va, uint64_t size);
static int dead(const struct ipp *p);
static void raise_max(_Atomic uint64_t *m, uint64_t v)
{
	uint64_t o = atomic_load_explicit(m, memory_order_relaxed);
	while (v > o && !atomic_compare_exchange_weak(m, &o, v))
		;
}

/* lockcut (joint tree): a kernel-window drop that fails (ENOMEM at the map limit) would leave the old page or file at
   an address that is given out again: wrong data without a message. Say which call and errno, then stop the VM. */
static void __attribute__((noreturn)) kwin_fail(const char *what)
{
	char m[128];
	snprintf(m, sizeof(m), "inproc: %s in the kernel window failed (errno %d): stale mappings would stay", what, errno);
	um_host_abort(m);
}
/* the whole kernel window but the kernel image [UM_KIMAGE_BASE, ie): it comes back page by page */
static void kwin_drop_all(uint64_t ie)
{
	if (UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, UM_KWIN_BASE, UM_KIMAGE_BASE - UM_KWIN_BASE)) != 0 ||
	    UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, ie, UM_KWIN_END - ie)) != 0)
		kwin_fail("dropping the whole window: munmap");
}
static void lz_drop(struct ipp *p, uint64_t va, uint64_t size)
{
	if (p == &g_p[0]) {
		if (UM_IP_LK(LK_KMMAP, 0, syscall(SYS_mmap, va, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0)) == -1)
			kwin_fail("lazy drop: mmap");
	} else if (UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, va, size)) != 0)
		kwin_fail("lazy drop: munmap");
}
/* a thread in p: drop everything recorded up to now */
static void lz_serve(struct ipp *p)
{
	if (atomic_load(&p->lzdone) == atomic_load(&g_lzseq))
		return;
#ifdef UM_SYCPU
	atomic_store(&p->s_ask, um_now_ns());
#endif
	klk_lock(p);
#ifdef UM_SYCPU
	atomic_store(&p->s_klk, um_now_ns());
#endif
	uint64_t n = atomic_load(&p->lzdone);
	const uint64_t e = atomic_load(&g_lzseq);
	uint64_t a = 0, z = 0;
	while (n < e) {
		n++;
		uint64_t q;
		for (unsigned k = 0; (q = atomic_load(&g_lz[n % NLZ].seq)) < n; k++)   /* being written */
			if (k > 1000)
				sched_yield();
		const uint64_t va = atomic_load_explicit(&g_lz[n % NLZ].va, memory_order_relaxed);
		const uint64_t sz = atomic_load_explicit(&g_lz[n % NLZ].size, memory_order_relaxed);
		atomic_thread_fence(memory_order_seq_cst);
		if (q != n || atomic_load(&g_lz[n % NLZ].seq) != n) {
			/* a whole table behind (never the server: um_ip_premap waits for it): drop the whole window */
			const uint64_t ie = um_ip_image_end();
			/* a record's table words are written before it is complete. Until then a fault could map the old page again from
			   them, after this process has said that it dropped it */
			for (uint64_t j = e >= n + NLZ ? e - NLZ + 1 : n; j <= e; j++)
				for (unsigned k = 0; atomic_load(&g_lz[j % NLZ].seq) < j; k++)
					if (k > 1000)
						sched_yield();
			kwin_drop_all(ie);
			atomic_fetch_add(&st_lzall, 1);
			atomic_fetch_add(&st_lzallin, atomic_load(&p->ink) > 1);
			z = 0;
			break;
		}
		if (!seen(p, va, sz))
			continue;
		if (va == z) {
			z += sz;
			continue;
		}
		if (z)
			lz_drop(p, a, z - a);
		a = va;
		z = va + sz;
	}
	if (z)
		lz_drop(p, a, z - a);
#ifdef UM_SYCPU
	atomic_store(&p->s_done, um_now_ns());
#endif
	if (atomic_load(&p->lzdone) < e)
		atomic_store(&p->lzdone, e);
	klk_unlock(p);
	fx(&p->lzdone, FUTEX_WAKE, INT32_MAX, NULL);
}
/* p cannot use an old mapping before it has passed um_ip_in (or it is gone) */
static int lz_out(const struct ipp *p)
{
	return atomic_load(&p->used) != 2 || atomic_load(&p->gone) || (p != &g_p[0] && !atomic_load(&p->ink));
}
/* the calling thread stops / starts using kernel memory: around user code and around a park. No-ops in the server */
void um_ip_out(void)
{
	if (um_ip_self) {
		klk_none(um_ip_self, __builtin_return_address(0));
		atomic_fetch_sub(&um_ip_self->ink, 1);
	}
}
void um_ip_in(void)
{
	struct ipp *p = um_ip_self;
	if (!p)
		return;
	if (__builtin_expect(t_wk != 0, 0) && um_now_ns() - t_wk > 1000000) {
		atomic_fetch_add(&st_wo_lf[p->wown != 0], mf_thread() - t_wk_mf);
		atomic_fetch_add(&st_wo_n[p->wown != 0], 1);
		t_wk = 0;
	}
	atomic_fetch_add(&p->ink, 1);                 /* before the records are read: a waiter writes, then reads ink */
	if (atomic_load(&p->hbusy) == 2) {            /* a full trim: let its step end. It takes klk, then reads ink, and begins no other */
		const uint64_t t0 = um_now_ns();
		klk_lock(p);
		klk_unlock(p);
		atomic_fetch_add_explicit(&st_inw, 1, memory_order_relaxed);
		raise_max(&st_inw_max, um_now_ns() - t0);
	}
	if (!atomic_load_explicit(&p->act, memory_order_relaxed))
		atomic_store_explicit(&p->act, 1, memory_order_relaxed);
	if (atomic_load(&p->trimmed) && atomic_exchange(&p->trimmed, 0)) {      /* after ink: the trim writes this, then reads ink */
		atomic_store(&p->wk_t, t_wk = um_now_ns());
		t_wk_mf = mf_thread();
		atomic_fetch_add(&st_wo[p->wown != 0], 1);
		atomic_fetch_add_explicit(&st_wk, 1, memory_order_relaxed);
		{       /* how long the trim lasted; [0]: the trim was still at work and gives up */
			const uint64_t d = (t_wk - p->t_trim) / 1000000000ull;
			atomic_fetch_add_explicit(&st_wk_age[atomic_load(&g_trim_own) == (int)(p - g_p) + 1 ? 0 : d < 10 ? 1 : d < 30 ? 2 : d < 60 ? 3 : 4], 1, memory_order_relaxed);
		}
		if (g_warm == 1)
			warm(p);
		um_ip_bell(p);                        /* the helper starts its idle timer again */
	}
	if (atomic_load(&p->lzdone) != atomic_load(&g_lzseq)) {
		atomic_fetch_add_explicit(&st_lzin, 1, memory_order_relaxed);
		lz_serve(p);
	}
}
/* a wait for p that takes long: which thread of p waits, and on what (offsets into this program: nm) */
static void stall(const struct ipp *p, const char *what, uint64_t t0, uint64_t *next)
{
	const uint64_t now = um_now_ns();
	if (now < *next)
		return;
	*next = now + 10000000000ull;
	um_log("inproc: waited %llu s for process %d (%s); its state: made %d, threads in the kernel %d, live %u", (unsigned long long)(now - t0) / 1000000000,
	       p->pid, what, atomic_load(&p->used), (int)atomic_load(&p->ink), (unsigned)atomic_load(&p->live));
	klk_say(p);
	char n[64], b[256];
	snprintf(n, sizeof(n), "/proc/%d/task", p->pid);
	DIR *d = opendir(n);
	struct dirent *e;
	for (int k = 0; d && (e = readdir(d)) && k < 16;) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(n, sizeof(n), "/proc/%d/task/%.12s/syscall", p->pid, e->d_name);
		const int fd = open(n, O_RDONLY | O_CLOEXEC);
		const ssize_t r = fd >= 0 ? read(fd, b, sizeof(b) - 1) : -1;
		if (fd >= 0)
			close(fd);
		if (r <= 0)
			continue;
		b[r - (b[r - 1] == '\n')] = 0;
		unsigned long nr = ~0ul, a = 0, op = 0, val = 0;
		if (sscanf(b, "%lu 0x%lx 0x%lx 0x%lx", &nr, &a, &op, &val) == 4 && nr == SYS_futex) {
			const int sh = a >= IP_HOST && a < IP_HEAP + IP_HEAPSZ && !(a & 3);
			um_log("inproc:   thread %s: futex op %lu%s on %#lx (%s%#lx), waits while %lu, now %d", e->d_name, op & 127, op & 128 ? " PRIVATE" : "", a,
			       a >= IP_HEAP ? "heap+" : "host+", (unsigned long)(a >= IP_HEAP ? a - IP_HEAP : a - IP_HOST), val, sh ? (int)*(volatile uint32_t *)a : -1);
		} else {
			um_log("inproc:   thread %s: system call %s", e->d_name, b);
		}
		k++;
	}
	if (d)
		closedir(d);
}
#ifdef UM_SYCPU
/* test builds: where a wait of over 1 ms for one process went. Its helper: woken late (and how much of that it was runnable without a
   CPU), waiting for klk (and what klk's owner did after 1 ms), dropping; then the waiter itself runs late */
static _Atomic uint64_t st_sg[12];
static _Atomic uint64_t st_ow[24][4];         /* lock owner 1 ms into a wait, by code site: site, n, ns of these waits, ns it had held the lock by then */
static uint64_t g_lzt[NLZ];                   /* when record n was made */
static _Atomic uint64_t st_age[8][3];         /* maps of an address unmapped earlier, by age of the unmap: n, n that waited, ns waited */
static void ow_add(uint64_t site, uint64_t dt, uint64_t held)
{
	for (int i = 0; i < 24; i++) {
		uint64_t z = 0;
		if (atomic_load(&st_ow[i][0]) != site && !atomic_compare_exchange_strong(&st_ow[i][0], &z, site) && z != site)
			continue;
		atomic_fetch_add(&st_ow[i][1], 1);
		atomic_fetch_add(&st_ow[i][2], dt);
		atomic_fetch_add(&st_ow[i][3], held);
		return;
	}
}
static void age_add(uint64_t n, uint64_t t, uint64_t dt)
{
	const uint64_t e = atomic_load(&g_lzseq), a = e - n >= NLZ ? ~0ull : t - g_lzt[n % NLZ];
	int b = 0;
	for (uint64_t l = 10000; b < 7 && a >= l; l *= 10)      /* 10 us, 100 us, 1, 10, 100 ms, 1, 10 s */
		b++;
	atomic_fetch_add(&st_age[b][0], 1);
	atomic_fetch_add(&st_age[b][1], dt != 0);
	atomic_fetch_add(&st_age[b][2], dt);
}
static uint64_t rq_wait(int pid, uint32_t tid)                /* ns this thread was runnable without a CPU */
{
	char n[64], b[96];
	unsigned long long r = 0, w = 0;
	snprintf(n, sizeof(n), "/proc/%d/task/%u/schedstat", pid, tid);
	const int fd = open(n, O_RDONLY | O_CLOEXEC);
	const ssize_t k = fd >= 0 ? read(fd, b, sizeof(b) - 1) : -1;
	if (fd >= 0)
		close(fd);
	if (k > 0) {
		b[k] = 0;
		(void)sscanf(b, "%llu %llu", &r, &w);
	}
	return w;
}
static char th_state(int pid, uint32_t tid)
{
	char n[64], b[256];
	snprintf(n, sizeof(n), "/proc/%d/task/%u/stat", pid, tid);
	const int fd = open(n, O_RDONLY | O_CLOEXEC);
	const ssize_t k = fd >= 0 ? read(fd, b, sizeof(b) - 1) : -1;
	if (fd >= 0)
		close(fd);
	b[k > 0 ? k : 0] = 0;
	const char *c = k > 0 ? strrchr(b, ')') : NULL;
	return c && c[1] ? c[2] : '?';
}
static void sg_end(struct ipp *p, uint64_t t0, uint64_t rq0, int own, int st)
{
	const uint64_t t = um_now_ns(), up = atomic_load(&p->h_up), a = atomic_load(&p->s_ask), k = atomic_load(&p->s_klk), z = atomic_load(&p->s_done);
	atomic_fetch_add(&st_sg[0], 1);
	atomic_fetch_add(&st_sg[1], t - t0);
	if (a > t0 && a < t)
		atomic_fetch_add(&st_sg[2], a - t0);                       /* until somebody of p asked for klk */
	if (up > t0 && up < t)
		atomic_fetch_add(&st_sg[3], up - t0);                      /* until its helper ran */
	atomic_fetch_add(&st_sg[4], rq_wait(p->pid ? p->pid : getpid(), atomic_load(&p->h_tid)) - rq0);
	if (k > t0 && k < t && a <= k)
		atomic_fetch_add(&st_sg[5], k - (a > t0 ? a : t0));        /* klk */
	if (z > t0 && z < t && k <= z)
		atomic_fetch_add(&st_sg[6], z - (k > t0 ? k : t0));        /* drop */
	if (z > t0 && z < t)
		atomic_fetch_add(&st_sg[7], t - z);                        /* the waiter late */
	atomic_fetch_add(&st_sg[own ? (st == 'R' ? 8 : 9) : st == 'R' ? 10 : 11], 1);
}
static void sg_say(void)
{
	for (int i = 0; i < 24 && atomic_load(&st_ow[i][0]); i++)
		um_log("inproc: @@OW lock owner at host+%#llx: %llu waits, %llu us, had held it %llu us when seen", (unsigned long long)atomic_load(&st_ow[i][0]) - IP_HOST,
		       (unsigned long long)atomic_load(&st_ow[i][1]), (unsigned long long)atomic_load(&st_ow[i][2]) / 1000, (unsigned long long)atomic_load(&st_ow[i][3]) / 1000);
	static const char *const an[8] = { "10us", "100us", "1ms", "10ms", "100ms", "1s", "10s", "more" };
	for (int i = 0; i < 8; i++)
		um_log("inproc: @@AG unmapped less than %s before: %llu maps, %llu waited, %llu us", an[i], (unsigned long long)atomic_load(&st_age[i][0]),
		       (unsigned long long)atomic_load(&st_age[i][1]), (unsigned long long)atomic_load(&st_age[i][2]) / 1000);
	uint64_t v[12];
	for (int i = 0; i < 12; i++)
		v[i] = (uint64_t)atomic_load(&st_sg[i]) / (i && i < 8 ? 1000 : 1);
	um_log("inproc: waits over 1 ms for one process: %llu, %llu us: until its helper ran %llu (runnable without a CPU %llu), until klk was asked for %llu, for klk %llu, "
	       "drop %llu, waiter late %llu; after 1 ms: klk owner running or runnable %llu, asleep %llu, no owner and helper runnable %llu, asleep %llu",
	       (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[3], (unsigned long long)v[4], (unsigned long long)v[2], (unsigned long long)v[5],
	       (unsigned long long)v[6], (unsigned long long)v[7], (unsigned long long)v[8], (unsigned long long)v[9], (unsigned long long)v[10], (unsigned long long)v[11]);
}
#endif
/* no klk held: wait until p has served record n. Its helper takes only p's klk, whose holders never wait */
static void lz_wait(struct ipp *p, uint64_t n)
{
	uint64_t d;
	if (p == me()) {
		lz_serve(p);
		return;
	}
	for (unsigned k = 0; k < 400; k++) {          /* some 20 us: its threads leave the kernel, or serve it */
		if (atomic_load(&p->lzdone) >= n || lz_out(p))
			return;
		ia_pause();
	}
	atomic_fetch_add_explicit(&st_lzspin, 1, memory_order_relaxed);
#ifdef UM_SYCPU
	const uint64_t rq0 = rq_wait(p->pid ? p->pid : getpid(), atomic_load(&p->h_tid));
	int own = 0, st = 0;
	uint64_t osite = 0, oheld = 0;
#endif
	um_ip_bell(p);
	const uint64_t t0 = um_now_ns();
	uint64_t nx = t0 + 3000000000ull;
	while ((d = atomic_load(&p->lzdone)) < n && !lz_out(p)) {
		const struct timespec ts = { 0, 1000000 };
		if (fx(&p->lzdone, FUTEX_WAIT, (uint32_t)d, &ts) && errno == ETIMEDOUT) {
#ifdef UM_SYCPU
			if (!st) {
				const uint32_t w = atomic_load(&p->klk.w) & ~KLK_W;
				own = w != 0;
				osite = own ? atomic_load(&p->klk.site) : IP_HOST;
				oheld = own ? um_now_ns() - atomic_load(&p->klk.t) : 0;
				st = th_state(p->pid ? p->pid : getpid(), w ? w : atomic_load(&p->h_tid));
			}
#endif
			if (dead(p))
				break;
			stall(p, "to drop a kernel mapping, lazy", t0, &nx);
		}
	}
#ifdef UM_SYCPU
	if (st) {
		sg_end(p, t0, rq0, own, st);
		ow_add(osite, um_now_ns() - t0, oheld);
	}
#endif
}
/* XNU_UM_INPROC_PAR=1: wait for several processes at once. One by one, each costs a wake and a turn on a CPU before the next is even
   asked; so spin once for all, ring everyone still missing, and only then wait. Which processes are waited for does not change */
static int g_wpar;
static _Atomic uint64_t st_par, st_par_n;
/* Before a scan over all processes that follows a change they must see: the change first, then g_np and their states. A new
   process does it the other way round (it raises g_np, then reads). An acquire load alone does not order that */
static void np_fence(void) { atomic_thread_fence(memory_order_seq_cst); }
static int lz_need(struct ipp *p, uint64_t va, uint64_t size, uint64_t n)
{
	return p != me() && atomic_load(&p->lzdone) < n && !lz_out(p) && seen(p, va, size);
}
static void lz_ring(uint64_t va, uint64_t size, uint64_t n)
{
	np_fence();
	const int e = atomic_load_explicit(&g_np, memory_order_acquire);
	int c = 0;
	for (int i = 0; i < e && c < 2; i++)
		c += lz_need(&g_p[i], va, size, n);
	if (c < 2)
		return;
	for (unsigned k = 0; k < 400; k++)
		ia_pause();
	c = 0;
	for (int i = 0; i < e; i++)
		if (lz_need(&g_p[i], va, size, n)) {
			um_ip_bell(&g_p[i]);
			c++;
		}
	atomic_fetch_add_explicit(&st_par, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&st_par_n, (uint64_t)c, memory_order_relaxed);
}
static _Atomic uint64_t g_lzlook;                     /* the last record at which lz_far looked */
static _Atomic uint64_t g_lzfloor;                    /* every process with a thread in the kernel has served this one */
static _Atomic uint64_t st_lzf, st_lzf_must, st_lzf_max;
/* A process a whole table behind drops its whole window (lz_serve), also what its other threads are using. So those with a thread in the kernel
   are made to serve up to half a table back: every 1,024 records by one caller, and by every caller that finds the floor nearly a table back.
   A caller adds one record after this, so with fewer than 1,024 threads between the two nobody inside falls a whole table behind. The others
   drop it as their first thread enters: all that enter wait for that */
static void lz_far(uint64_t e)
{
	uint64_t c = atomic_load(&g_lzlook), f = atomic_load(&g_lzfloor);
	const int must = e > NLZ - 1024 && f < e - (NLZ - 1024);
	if (e < NLZ / 2 || (!must && (e < c + 1024 || !atomic_compare_exchange_strong(&g_lzlook, &c, e))))
		return;
	const uint64_t t0 = um_now_ns(), to = e - NLZ / 2;
	np_fence();
	for (int i = 1; i < atomic_load_explicit(&g_np, memory_order_acquire); i++)
		if (atomic_load(&g_p[i].lzdone) < to && !lz_out(&g_p[i]))
			lz_wait(&g_p[i], to);
	while (f < to && !atomic_compare_exchange_weak(&g_lzfloor, &f, to))
		;
	raise_max(&st_lzf_max, um_now_ns() - t0);
	atomic_fetch_add_explicit(&st_lzf, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&st_lzf_must, (uint64_t)must, memory_order_relaxed);
}
static __thread int t_prewait;                        /* this wait is outside the kernel's pmap lock */
static _Atomic uint64_t st_pre, st_pre_ns, st_pre_max;
/* before klk, before a range is mapped (map = 1) or unmapped */
void um_ip_premap(uint64_t va, uint64_t size, int map)
{
	uint64_t n = 0;
	if (!g_lazy)
		return;
	const uint64_t e = atomic_load(&g_lzseq);
	if (e > NLZ - 1024)                           /* record slots are reused: nobody may be a whole table behind */
		if (atomic_load(&g_p[0].lzdone) < e - (NLZ - 1024))      /* guest processes can drop everything instead */
			atomic_fetch_add(&st_lzfull, 1), lz_wait(&g_p[0], e - (NLZ - 1024));
	lz_far(e);
	if (!map)
		return;
	for (uint64_t o = 0; o < size; o += IP_PG) {
		const uint64_t w = atomic_load_explicit(kt(va + o), memory_order_relaxed);
		if (!(w & 1) && w >> 1 > n)
			n = w >> 1;
	}
	if (!n)
		return;
	atomic_fetch_add_explicit(&st_lzchk, 1, memory_order_relaxed);
	uint64_t t0 = 0;
#ifdef UM_SYCPU
	const uint64_t ta = um_now_ns();
#endif
	if (g_wpar)
		lz_ring(va, size, n);
	np_fence();
	for (int i = 0; i < atomic_load_explicit(&g_np, memory_order_acquire); i++)
		if (atomic_load(&g_p[i].lzdone) < n && !lz_out(&g_p[i]) && seen(&g_p[i], va, size)) {
			if (!t0)
				t0 = um_now_ns();
			lz_wait(&g_p[i], n);
		}
#ifdef UM_SYCPU
	age_add(n, ta, t0 ? um_now_ns() - t0 : 0);
#endif
	if (t0) {
		const uint64_t dt = um_now_ns() - t0;
		if (t_prewait) {
			atomic_fetch_add(&st_pre, 1);
			atomic_fetch_add(&st_pre_ns, dt);
			uint64_t pm = atomic_load(&st_pre_max);
			while (dt > pm && !atomic_compare_exchange_weak(&st_pre_max, &pm, dt))
				;
			return;
		}
		atomic_fetch_add(&st_lzw, 1);
		atomic_fetch_add(&st_lzw_ns, dt);
		uint64_t m = atomic_load(&st_lzw_max);
		while (dt > m && !atomic_compare_exchange_weak(&st_lzw_max, &m, dt))
			;
	}
}
void um_ip_map_wait(uint64_t va, uint64_t size)
{
	if (!g_lazy || va < UM_KWIN_BASE || va + size > UM_KWIN_END || um_ip_hf(va))
		return;
	t_prewait = 1;
	um_ip_premap(va, size, 1);
	t_prewait = 0;
}
/* after the caller dropped its own mapping of record n: wake the helpers that sleep and may have it mapped */
void um_ip_lz_wake(uint64_t va, uint64_t size, uint64_t n)
{
	struct ipp *self = me();
	uint64_t d = n - 1;
	atomic_compare_exchange_strong(&self->lzdone, &d, n);
	if (!atomic_load(&g_nlive))
		return;
	/* only the server's helper is woken: its threads do not pass um_ip_in */
	if (atomic_load(&g_p[0].idle) && ((self != &g_p[0] && seen(&g_p[0], va, size)) || atomic_load(&g_p[0].lzdone) + NLZ / 2 < n) &&
	    atomic_exchange(&g_p[0].idle, 0))
		um_ip_bell(&g_p[0]);
}

/* fill in record n. A reader that sees the new va or size also sees that seq is no longer the old number: the fence */
static void lz_put(uint64_t n, uint64_t va, uint64_t size)
{
	atomic_store(&g_lz[n % NLZ].seq, 0);
	atomic_thread_fence(memory_order_release);
	atomic_store_explicit(&g_lz[n % NLZ].va, va, memory_order_relaxed);
	atomic_store_explicit(&g_lz[n % NLZ].size, size, memory_order_relaxed);
#ifdef UM_SYCPU
	g_lzt[n % NLZ] = um_now_ns();
#endif
	atomic_store(&g_lz[n % NLZ].seq, n);
}
static uint64_t lz_record(uint64_t va, uint64_t size)
{
	const uint64_t n = atomic_fetch_add(&g_lzseq, 1) + 1;
	lz_put(n, va, size);
	return n;
}

/* klk held. A lazy unmap (valid = 0) returns its record number: the caller drops its mapping, then calls um_ip_lz_wake.
   had: some entry was valid (another process may have it mapped) */
uint64_t um_ip_kset(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot, int valid, int lazy, int *had)
{
	_Atomic uint64_t *t = kt(va);
	int h = 0;
	atomic_fetch_add_explicit(&st_kset, 1, memory_order_relaxed);
	if (!valid && lazy && g_lazy) {
		for (uint64_t o = 0; o < size && !h; o += IP_PG)
			h = (int)(atomic_load_explicit(&t[o >> IP_PGSH], memory_order_relaxed) & 1);
		*had = 0;                            /* nothing to announce */
		if (!h)
			return 0;
		const uint64_t n = atomic_fetch_add(&g_lzseq, 1) + 1;      /* the words before the record is complete: lz_serve waits */
		for (uint64_t o = 0; o < size; o += IP_PG, t++)
			if (atomic_load_explicit(t, memory_order_relaxed) & 1)
				atomic_store_explicit(t, n << 1, memory_order_release);
		lz_put(n, va, size);
		atomic_fetch_add_explicit(&st_khad, 1, memory_order_relaxed);
		return n;
	}
	for (uint64_t o = 0; o < size; o += IP_PG, t++) {
		const uint64_t old = atomic_load_explicit(t, memory_order_relaxed), n = valid ? (pa + o) | (prot & 7) << 1 | 1 : 0;
		h |= (int)(old & 1);
		if (old != n)
			atomic_store_explicit(t, n, memory_order_release);
	}
	*had = h;
	if (h)
		atomic_fetch_add_explicit(&st_khad, 1, memory_order_relaxed);
	return 0;
}

int um_ip_kreprot(uint64_t va, uint64_t size, uint32_t prot)
{
	_Atomic uint64_t *t = kt(va);
	int less = 0;
	for (uint64_t o = 0; o < size; o += IP_PG, t++) {
		const uint64_t old = atomic_load_explicit(t, memory_order_relaxed);
		if (!(old & 1))
			continue;
		less |= ((old >> 1) & 7 & ~prot) != 0;
		atomic_store_explicit(t, (old & ~0xeull) | (prot & 7) << 1, memory_order_release);
	}
	return less;
}

static int hprot(uint64_t e)
{
	return ((e >> 1) & UM_PROT_READ ? PROT_READ : 0) | ((e >> 1) & UM_PROT_WRITE ? PROT_WRITE : 0) |
	       ((e >> 1) & UM_PROT_EXEC ? PROT_EXEC : 0);
}

/* the regions of [va, va + size): kernel window, or file window. 0 = neither (or too far up): treat as mapped by all */
static uint64_t g_daxva;
static int regs(uint64_t va, uint64_t size, uint64_t *a, uint64_t *z)
{
	uint64_t b = UM_KWIN_BASE, o = 0;
	if (va < UM_KWIN_BASE || va + size > UM_KWIN_END) {
		if (!g_daxva || va < g_daxva || va + size > g_daxva + ((uint64_t)NREGD << 21))
			return 0;
		b = g_daxva;
		o = NREGW;
	}
	*a = o + ((va - b) >> 21);
	*z = o + ((va + size - 1 - b) >> 21);
	return 1;
}
/* klk held: p may map part of [va, va + size) from now on; before the table is read (announce reads it after a change) */
static void see(struct ipp *p, uint64_t va, uint64_t size)
{
	uint64_t r, z;
	if (regs(va, size, &r, &z))
		for (; r <= z; r++) {
			const uint64_t b = 1ull << (r & 63);
			if (!(atomic_load_explicit(&p->seen[r >> 6], memory_order_relaxed) & b))
				atomic_fetch_or(&p->seen[r >> 6], b);
		}
	atomic_thread_fence(memory_order_seq_cst);
}
static int seen(const struct ipp *p, uint64_t va, uint64_t size)
{
	uint64_t r, z;
	if (!regs(va, size, &r, &z))
		return 1;
	for (; r <= z; r++)
		if (atomic_load(&p->seen[r >> 6]) >> (r & 63) & 1)
			return 1;
	return 0;
}
/* ---- file extents (dax.c): a release waits until every other process has dropped the extent (um_ip_zap) */
void um_ip_dax_base(uint64_t va) { g_daxva = va; }

/* ---- P-DEVC: devices and CPUs belong to the server. Counted in bss, which every process of the VM shares */
static _Atomic uint64_t st_guest_op[3];
static const char *const guest_op_name[3] = { "dev_open", "dev_close", "cpu_start" };
void um_ip_guest_op(unsigned k)
{
	if (!um_ip_self || k >= 3)
		return;
	if (atomic_fetch_add(&st_guest_op[k], 1) == 0)
		um_log("inproc: %s called from guest process %d (first such call; devices and CPUs are the server's)",
		       guest_op_name[k], (int)getpid());
}
void um_ip_guest_ops_say(void)
{
	um_log("inproc: calls from guest processes: dev_open %llu, dev_close %llu, cpu_start %llu",
	       (unsigned long long)atomic_load(&st_guest_op[0]), (unsigned long long)atomic_load(&st_guest_op[1]),
	       (unsigned long long)atomic_load(&st_guest_op[2]));
}
void um_ip_dax_see(uint64_t va, uint64_t size) { see(me(), va, size); }
/* With the key a mapping takes two calls. In place, the pages would be unreadable between them, and a Linux system call of another thread that uses
   one fails. So it is made at IP_KTMP and moved in one call. A signal can bring a fault of this thread in between, which maps
   too: each level has its own place */
#define KTMP_SZ 0x200000000ull                        /* 8 GiB: larger than any piece */
static __thread uint32_t t_ktmp;
static _Atomic uint64_t st_ktmp_no;
/* klk held: map kernel memory in this process, with the key in a guest process. 0 or errno */
int um_ip_kmmap(uint64_t va, uint64_t size, int pr, int fd, uint64_t off)
{
	const int k = um_ip_self ? um_ip_pk : -1;
	if (va < UM_KWIN_END)
		see(me(), va, size);
	if (k < 0)
		return UM_IP_LK(LK_KMMAP, 0, syscall(SYS_mmap, va, size, pr, MAP_SHARED | MAP_FIXED, fd, off)) == (long)va ? 0 : errno;
	const uint32_t l = t_ktmp++;
	atomic_signal_fence(memory_order_seq_cst);
	const int away = size <= KTMP_SZ && l < (IP_END - IP_KTMP) / KTMP_SZ;
	const uint64_t at = away ? IP_KTMP + l * KTMP_SZ : va;
	int e = 0;
	if (!away)
		atomic_fetch_add(&st_ktmp_no, 1);
	if (UM_IP_LK(LK_KMMAP, 0, syscall(SYS_mmap, at, size, PROT_NONE, MAP_SHARED | MAP_FIXED, fd, off)) != (long)at)
		e = errno;
	else if (UM_IP_LK(LK_KPROT, 0, ia_key_set(at, size, pr, k)) ||
	         (away && UM_IP_LK(LK_KREMAP, 0, syscall(SYS_mremap, at, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, va)) != (long)va)) {
		e = errno;
		if (away)
			UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, at, size));
	}
	atomic_signal_fence(memory_order_seq_cst);
	t_ktmp--;
	return e;
}

/* ------------------------------------------------ hot set (XNU_UM_INPROC_HOT=0: off)
   Every new guest process touches much the same kernel pages, and each costs a signal and two system calls. The prepared
   parent keeps the ones that HOT_MIN processes had to fault in; a clone inherits them for a tenth of that. A slot is
   vpage << 8 | count; g_hot_in: the parent mapped it. Only a hint: a lost update or a stale slot costs one fault. */
#define NHOT 4096u
#define HOT_MIN 3u
#define HOT_AGE 8u
static _Atomic uint64_t g_hot[NHOT];
static _Atomic uint8_t g_hot_in[NHOT];
static int g_hot_on = 1;
static uint32_t g_hot_max = 1024;                      /* XNU_UM_INPROC_HOTMAX */
static uint32_t g_hot_n;                               /* the parent's: mappings made since it last dropped all */
static _Atomic uint64_t st_hot, st_hot_drop, st_hot_had, st_kfr[2112];      /* faults by 256 MiB of the window */
void um_ip_hot(uint64_t addr)
{
	if (!um_ip_self || um_ip_self == g_par.p)
		return;
	const uint64_t pg = addr >> IP_PGSH;
	uint32_t i = (uint32_t)((pg * 0x9e3779b97f4a7c15ull) >> 52), free = NHOT;
	for (uint32_t k = 0; k < 8; k++, i = (i + 1) % NHOT) {
		const uint64_t w = atomic_load_explicit(&g_hot[i], memory_order_relaxed);
		if (w >> 8 == pg) {
			if ((w & 255) < 255)
				atomic_store_explicit(&g_hot[i], w + 1, memory_order_relaxed);
			atomic_store_explicit(&g_hot_in[i], 0, memory_order_relaxed);   /* the parent lost it, or never had it */
			return;
		}
		if (free == NHOT && (w & 255) == 0)
			free = i;
	}
	if (free != NHOT) {
		atomic_store_explicit(&g_hot_in[free], 0, memory_order_relaxed);
		atomic_store_explicit(&g_hot[free], pg << 8 | 1, memory_order_relaxed);
	}
}

/* klk held, see() done: map the run of pages around va as the table says, 1 = mapped */
static int kmap_one(struct ipp *p, uint64_t va, uint64_t err, int again)
{
	const uint64_t lo0 = va & ~0x1fffffull, hi0 = lo0 + 0x200000;
	int rc = 0;
	const uint64_t e = atomic_load_explicit(kt(va), memory_order_acquire);
	const int pr = hprot(e);
	if ((e & 1) && pr && (!(err & IA_WRITE) || (pr & PROT_WRITE)) && (!(err & IA_EXEC) || (pr & PROT_EXEC))) {
		uint64_t a = va, b = va + IP_PG, off = 0;
		int fd = -1;
		while (a > lo0 && a > UM_KWIN_BASE && atomic_load_explicit(kt(a - IP_PG), memory_order_relaxed) == e - (va - (a - IP_PG)))
			a -= IP_PG;
		while (b < hi0 && b < UM_KWIN_END && atomic_load_explicit(kt(b), memory_order_relaxed) == e + (b - va))
			b += IP_PG;
		uint64_t sl, sh;
		um_ip_ram_span(e & ~(IP_PG - 1), &sl, &sh);        /* one call maps one file */
		if (va - a > sl)
			a = va - sl;
		if (b - va > sh)
			b = va + sh;
		uint64_t pa = (e & ~(IP_PG - 1)) - (va - a), dpa, dsz;
		struct um_dax_ref r;
		if (um_dax_window(&dpa, &dsz) && (e & ~(IP_PG - 1)) >= dpa && (e & ~(IP_PG - 1)) - dpa < dsz && !um_dax_lookup(e & ~(IP_PG - 1), IP_PG, &r)) {
			a = va;                      /* stay inside the extent */
			pa = e & ~(IP_PG - 1);
			if (b - a > r.len)
				b = a + r.len;
		}
		/* RAM is mapped in every process, writable and with the key: one call copies that mapping. Not on a second fault at
		   the same address: a part of the window may have other rights */
		uint64_t w = um_ip_self && um_ip_pk > 0 && pr == (PROT_READ | PROT_WRITE) && !again ? um_ip_ram_va(pa, b - a) : 0;
		if (w && UM_IP_LK(LK_KREMAP, 0, syscall(SYS_mremap, w, 0, b - a, MREMAP_MAYMOVE | MREMAP_FIXED, a)) != (long)a)
			w = 0;
		if (w || (um_ip_backing(pa, &fd, &off) == 0 && um_ip_kmmap(a, b - a, pr, fd, off) == 0)) {
			rc = 1;
			if (um_ip_lk_on && um_ip_self) {
				const uint64_t np = (b - a) >> IP_PGSH, ib = (va - UM_KIMAGE_BASE) >> 21;
				const int im = va >= UM_KIMAGE_BASE && ib < 64;
				atomic_fetch_add(&st_rl[im][np > 15 ? 3 : np > 3 ? 2 : np > 1], 1);
				if (b < hi0) {        /* the entry after the run: none, the page before in RAM (descending), other rights, elsewhere */
					const uint64_t en = atomic_load_explicit(kt(b), memory_order_relaxed), want = e + (b - va);
					const int64_t dd = (int64_t)(en & 0xffffffffff000ull) - (int64_t)(want & 0xffffffffff000ull);
					atomic_fetch_add(&st_nx[im][!(en & 1) ? 0 : dd == -8192 ? 1 : dd == 0 ? 2 : 3], 1);
				} else {
					atomic_fetch_add(&st_nx[im][4], 1);
				}
				if (im) {
					atomic_fetch_add(&st_im[ib][0], 1);
					atomic_fetch_add(&st_im[ib][1], np);
					atomic_fetch_add(&st_im[ib][2], g_fa[p - g_p][1][(va >> 21) & 1023] != (uint32_t)(va >> 21));
					atomic_fetch_add(&st_im[ib][3], w != 0);
				}
			}
			atomic_fetch_add_explicit(&p->kf_n, 1, memory_order_relaxed);
			atomic_fetch_add_explicit(&p->kf_pages, (b - a) >> IP_PGSH, memory_order_relaxed);
			atomic_fetch_add_explicit(&st_kf, 1, memory_order_relaxed);
		}
	}
	return rc;
}
/* p was trimmed and its first thread enters the kernel */
static void warm(struct ipp *p)
{
	const uint64_t t0 = um_now_ns();
	uint32_t va[NWARM], n = atomic_load(&p->wn);
	if (!n)
		atomic_fetch_add(&st_warm_none, 1);
	klk_lock(p);
	memcpy(va, p->wa, sizeof(va));
	uint64_t did = 0;
	for (uint32_t i = 0; i < n && i < NWARM; i++) {
		const uint64_t a = UM_KWIN_BASE + ((uint64_t)va[i] << IP_PGSH);
		see(p, a, IP_PG);
		did += (uint64_t)kmap_one(p, a, 0, 0);
	}
	klk_unlock(p);
	atomic_fetch_add(&st_warm, did);
	atomic_fetch_add(&st_warm_ns, um_now_ns() - t0);
}

/* p's helper, after a complete trim: mappings only, no page tables. An entry the kernel has freed since is dropped */
static void wake_set(struct ipp *p, uint32_t s)
{
	const uint64_t t0 = um_now_ns();
	uint64_t own = 0, all = 0;
	uint32_t i = 0, w = 0, n = atomic_load(&p->wn);
	uint32_t bk[NWARM], bn[NWARM], nb = 0;
	const uint32_t common = (uint32_t)(atomic_load(&st_wk) / 8 < WKG_MIN ? WKG_MIN : atomic_load(&st_wk) / 8 > 31 ? 31 : atomic_load(&st_wk) / 8);
	uint64_t have[128] = { 0 };                   /* by the low bits of the page: a clash skips one page */
	n = n < NWARM ? n : NWARM;
	while (i < n && trim_in(p, s)) {              /* kmap_one maps whole runs again: as a trim step, only while no thread is in the kernel */
		for (uint32_t e = i + 8; i < n && i < e; i++) {
			const uint64_t a = UM_KWIN_BASE + ((uint64_t)p->wa[i] << IP_PGSH);
			see(p, a, IP_PG);
			if (kmap_one(p, a, 0, 0)) {
				have[p->wa[i] >> 6 & 127] |= 1ull << (p->wa[i] & 63);
				p->wa[w++] = p->wa[i];
				uint32_t j = 0;
				while (j < nb && bk[j] != p->wa[i] >> 9)
					j++;
				if (j == nb)
					bk[nb] = p->wa[i] >> 9, bn[nb++] = 0;
				bn[j]++;
				own++;
			}
		}
		if (i == n)
			atomic_store(&p->wn, w);
		klk_unlock(p);
	}
	for (i = 0; i < NWKG; i++) {
		const uint64_t g = atomic_load_explicit(&g_wkg[i], memory_order_relaxed), a = UM_KWIN_BASE + (g >> 8 << IP_PGSH);
		if ((g & 255) < common || (have[g >> 14 & 127] >> (g >> 8 & 63) & 1))
			continue;
		if (!trim_in(p, s))
			break;
		see(p, a, IP_PG);
		if (kmap_one(p, a, 0, 0))
			all++;
		else
			atomic_store_explicit(&g_wkg[i], 0, memory_order_relaxed);
		klk_unlock(p);
	}
	atomic_fetch_add(&st_ws_blk, nb);
	for (uint32_t k = 0, c = 0; k < 16; k++) {            /* the 4, 8, 16 fullest blocks */
		uint32_t m = 0;
		for (uint32_t j = 1; j < nb; j++)
			m = bn[j] > bn[m] ? j : m;
		if (nb)
			c += bn[m], bn[m] = 0;
		if (k == 3)
			atomic_fetch_add(&st_ws_b4, c);
		if (k == 7)
			atomic_fetch_add(&st_ws_b8, c);
		if (k == 15)
			atomic_fetch_add(&st_ws_b16, c);
	}
	p->wown = (uint32_t)own;
	atomic_fetch_add(&st_ws_own, own);
	atomic_fetch_add(&st_ws_all, all);
	atomic_fetch_add(&st_ws_ns, um_now_ns() - t0);
}


/* ------------------------------------------------ heap file (kernel boot-arg um_heapf, PROTOTYPE)
   A range of zone memory lives in its own sparse file at offset = address - base. Every process maps the whole range with
   one call; Linux fills the page tables by ordinary faults. The kernel makes a page exist (fallocate) before it uses it
   and punches it when it frees it, which removes it from every process at once. A hole must fault as a hole did before:
   each process registers the range with a userfaultfd of its own in SIGBUS mode (a clone does not inherit that). */
uint64_t um_ip_hf_base, um_ip_hf_size;
int64_t um_ip_hf_range_ok(uint64_t v, uint64_t size);      /* mem.c */
static int g_hf_fd = -1, g_hf_guard = 1;              /* XNU_UM_INPROC_HFGUARD=0: a touched hole gives a zero page (tests) */
static uint64_t g_hf_ro, g_hf_rosz;                    /* the read-only zones */
static int g_hf_sfd = -1;                              /* the server's userfaultfd */
static _Atomic uint64_t st_hf_map, st_hf_map_ns, st_hf_had, st_hf_noguard[2], st_hf_fill, st_hf_fillp, st_hf_fill_ns, st_hf_pun, st_hf_punp, st_hf_pun_ns,
	st_hf_pun_max, st_hf_reg, st_hf_reg_ns;
static _Atomic int st_hf_errno[2];                     /* the last failure of each caller of hf_guard: hf_map, child_main */
static void hf_noguard(int who, int e)
{
	atomic_fetch_add(&st_hf_noguard[who], 1);
	atomic_store(&st_hf_errno[who], e);
}
static int hf_guard(int *ufd)
{
	if (!g_hf_guard)
		return 0;
	const uint64_t t0 = um_now_ns();
	if (*ufd < 0) {
		const int u = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
		if (u < 0)
			return errno;
		struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_SIGBUS | UFFD_FEATURE_MISSING_SHMEM };
		if (syscall(SYS_ioctl, u, UFFDIO_API, &api)) {
			const int e = errno;
			close(u);
			return e;
		}
		*ufd = u;
	}
	struct uffdio_register r = { .range = { um_ip_hf_base, um_ip_hf_size }, .mode = UFFDIO_REGISTER_MODE_MISSING };
	if (syscall(SYS_ioctl, *ufd, UFFDIO_REGISTER, &r))
		return errno;
	struct uffdio_register ra = { .range = { IP_HFA, g_hf_rosz }, .mode = UFFDIO_REGISTER_MODE_MISSING };
	if (g_hf_rosz && syscall(SYS_ioctl, *ufd, UFFDIO_REGISTER, &ra))
		return errno;
	atomic_fetch_add_explicit(&st_hf_reg, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&st_hf_reg_ns, um_now_ns() - t0, memory_order_relaxed);
	return 0;
}
/* klk held: the whole range, afresh. The guard comes before the rights: no thread can touch a hole in between */
static int hf_map(int *ufd)
{
	const uint64_t t0 = um_now_ns();
	const int k = um_ip_self ? um_ip_pk : -1;
	if (UM_IP_LK(LK_KMMAP, 0, syscall(SYS_mmap, um_ip_hf_base, um_ip_hf_size, PROT_NONE, MAP_SHARED | MAP_FIXED | MAP_NORESERVE, g_hf_fd, 0)) != (long)um_ip_hf_base)
		return errno;
	if (g_hf_rosz && UM_IP_LK(LK_KMMAP, 0, syscall(SYS_mmap, IP_HFA, g_hf_rosz, PROT_NONE, MAP_SHARED | MAP_FIXED | MAP_NORESERVE, g_hf_fd, g_hf_ro - um_ip_hf_base)) != (long)IP_HFA)
		return errno;
	const int e = hf_guard(ufd);
	if (e)
		hf_noguard(0, e);
	const uint64_t end = um_ip_hf_base + um_ip_hf_size, ro = g_hf_rosz ? g_hf_ro : end;
	if (ro > um_ip_hf_base && UM_IP_LK(LK_KPROT, 0, ia_key_set(um_ip_hf_base, ro - um_ip_hf_base, PROT_READ | PROT_WRITE, k)))
		return errno;
	if (g_hf_rosz && (UM_IP_LK(LK_KPROT, 0, ia_key_set(ro, g_hf_rosz, PROT_READ, k)) ||
	                  UM_IP_LK(LK_KPROT, 0, ia_key_set(IP_HFA, g_hf_rosz, PROT_READ | PROT_WRITE, k)) ||
	                  (ro + g_hf_rosz < end && UM_IP_LK(LK_KPROT, 0, ia_key_set(ro + g_hf_rosz, end - ro - g_hf_rosz, PROT_READ | PROT_WRITE, k)))))
		return errno;
	atomic_fetch_add(&st_hf_map, 1);
	atomic_fetch_add(&st_hf_map_ns, um_now_ns() - t0);
	return e;
}
int64_t um_ip_heap_region(struct um_heap_region *hr)
{
	const uint64_t v = hr->va, size = hr->size;
	if (!um_ip_on || um_ip_hf_size || um_ip_self || !um_ip_hf_range_ok(v, size) || v < UM_KWIN_BASE || v + size > UM_KWIN_END ||
	    (hr->ro_size && (hr->ro < v || hr->ro + hr->ro_size > v + size || hr->ro_size > IP_UPG - IP_HFA)) || hr->moved > size)
		return -22;
	const char *g = getenv("XNU_UM_INPROC_HFGUARD");
	g_hf_guard = !g || atoi(g);
	g_hf_fd = memfd_create("xnu-um-heap", MFD_CLOEXEC);
	if (g_hf_fd < 0 || ftruncate(g_hf_fd, (off_t)size))
		return -12;
	uint32_t moved = 0;
	for (uint64_t o = 0; o < hr->moved; o += IP_PG)        /* early boot: nothing else runs */
		if (atomic_load(kt(v + o)) & 1) {
			if (pwrite(g_hf_fd, (const void *)(uintptr_t)(v + o), IP_PG, (off_t)o) != (ssize_t)IP_PG)
				return -12;
			moved++;
		}
	um_ip_hf_base = v;
	um_ip_hf_size = size;
	g_hf_ro = hr->ro;
	g_hf_rosz = hr->ro_size;
	um_ip_klock();
	const int e = hf_map(&g_hf_sfd);
	um_ip_kunlock();
	if (e) {
		um_log("inproc: heap file refused: %s", strerror(e));
		um_ip_hf_size = 0;
		return -22;
	}
	hr->pa = IP_HFPA;
	hr->ro_alias = IP_HFA;
	um_log("inproc: heap file on for %#llx + %llu MiB, %u pages moved, holes %s", (unsigned long long)v, (unsigned long long)(size >> 20), moved, g_hf_guard ? "fault" : "read as zero");
	return 0;
}
int64_t um_ip_heap_probe(const uint64_t *pa, uint32_t n)
{
	int64_t r = 0;
	for (uint32_t i = 0; i < n; i++) {
		unsigned char mc = 0;
		const uint64_t a = um_ip_ram_va(pa[i], IP_PG);
		if (!a || syscall(SYS_mincore, a, IP_PG, &mc))
			return -22;
		r += mc & 1;
	}
	return r;
}
int um_ip_hf_fill(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	if (va + size > um_ip_hf_base + um_ip_hf_size || pa - IP_HFPA != va - um_ip_hf_base ||
	    prot != (g_hf_rosz && va - g_hf_ro < g_hf_rosz ? UM_PROT_READ : UM_PROT_READ | UM_PROT_WRITE)) {
		um_log("heap file: map of %#llx + %#llx at pa %#llx prot %u refused", (unsigned long long)va, (unsigned long long)size, (unsigned long long)pa, prot);
		return EINVAL;
	}
	const uint64_t t0 = um_now_ns();
	if (fallocate(g_hf_fd, FALLOC_FL_KEEP_SIZE, (off_t)(va - um_ip_hf_base), (off_t)size))
		return errno;
	atomic_fetch_add_explicit(&st_hf_fill, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&st_hf_fillp, size >> IP_PGSH, memory_order_relaxed);
	atomic_fetch_add_explicit(&st_hf_fill_ns, um_now_ns() - t0, memory_order_relaxed);
	return 0;
}
int um_ip_hf_punch(uint64_t va, uint64_t size)
{
	if (va + size > um_ip_hf_base + um_ip_hf_size)
		return EINVAL;
	const uint64_t t0 = um_now_ns();
	if (UM_IP_LK(LK_PUNCH, size, fallocate(g_hf_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(va - um_ip_hf_base), (off_t)size)))
		return errno;
	const uint64_t d = um_now_ns() - t0;
	atomic_fetch_add_explicit(&st_hf_pun, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&st_hf_punp, size >> IP_PGSH, memory_order_relaxed);
	atomic_fetch_add_explicit(&st_hf_pun_ns, d, memory_order_relaxed);
	uint64_t m = atomic_load_explicit(&st_hf_pun_max, memory_order_relaxed);
	while (d > m && !atomic_compare_exchange_weak(&st_hf_pun_max, &m, d))
		;
	return 0;
}
/* SIGSEGV in the range: the process does not have it mapped (new, or trimmed) */
static int hf_fault(struct ipp *p, uint64_t addr, uint64_t err)
{
	unsigned char mc;
	if (err & IA_KEY)
		return 0;
	const int lk = klk_enter(p);
	int rc = 1;
	if (syscall(SYS_mincore, addr & ~(IP_PG - 1), IP_PG, &mc) == 0)
		atomic_fetch_add(&st_hf_had, 1);       /* another thread was first */
	else
		rc = hf_map(um_ip_self ? &p->ufd : &g_hf_sfd) == 0;
	if (lk)
		klk_unlock(p);
	return rc;
}
/* tests (recorder on, one new process in 8): what Linux's own faults cost here, on pages the kernel uses */
static _Atomic uint64_t st_hf_tn, st_hf_tns, st_hf_tmf;
static void hf_time(void)
{
	enum { N = 256 };
	const uint64_t mf = mf_thread(), t0 = um_now_ns();
	uint64_t n = 0;
	off_t a = 0, z;
	uint64_t skip = 0;
	while (n < N && (a = lseek(g_hf_fd, a, SEEK_DATA)) >= 0) {        /* the file position is shared; only SEEK_DATA/HOLE use it */
		const uint64_t s0 = um_now_ns();
		z = lseek(g_hf_fd, a, SEEK_HOLE);
		skip += um_now_ns() - s0;
		if (z <= a)
			break;
		for (; a < z && n < N; a += IP_PG, n++)
			(void)*(const volatile char *)(uintptr_t)(um_ip_hf_base + (uint64_t)a);
	}
	atomic_fetch_add(&st_hf_tns, um_now_ns() - t0 - skip);
	atomic_fetch_add(&st_hf_tn, n);
	atomic_fetch_add(&st_hf_tmf, mf_thread() - mf);
}
static void hf_stats(void)
{
	if (!um_ip_hf_size)
		return;
	struct stat sb = { 0 };
	fstat(g_hf_fd, &sb);
	const uint64_t m = atomic_load(&st_hf_map), f = atomic_load(&st_hf_fill), u = atomic_load(&st_hf_pun), r = atomic_load(&st_hf_reg);
	um_log("inproc: heap file: %llu KiB now; mapped %llu times (avg %llu ns), already there %llu, guard set %llu times (avg %llu ns), failed: map %llu (errno %d), clone %llu (errno %d)",
	       (unsigned long long)sb.st_blocks / 2, (unsigned long long)m, (unsigned long long)(m ? atomic_load(&st_hf_map_ns) / m : 0),
	       (unsigned long long)atomic_load(&st_hf_had), (unsigned long long)r, (unsigned long long)(r ? atomic_load(&st_hf_reg_ns) / r : 0),
	       (unsigned long long)atomic_load(&st_hf_noguard[0]), atomic_load(&st_hf_errno[0]), (unsigned long long)atomic_load(&st_hf_noguard[1]), atomic_load(&st_hf_errno[1]));
	um_log("inproc: heap file: made %llu pages in %llu calls (avg %llu ns), punched %llu pages in %llu calls (avg %llu ns, max %llu ns), processes now %u",
	       (unsigned long long)atomic_load(&st_hf_fillp), (unsigned long long)f, (unsigned long long)(f ? atomic_load(&st_hf_fill_ns) / f : 0),
	       (unsigned long long)atomic_load(&st_hf_punp), (unsigned long long)u, (unsigned long long)(u ? atomic_load(&st_hf_pun_ns) / u : 0),
	       (unsigned long long)atomic_load(&st_hf_pun_max), atomic_load(&g_nlive));
	const uint64_t tf = atomic_load(&st_hf_tmf);
	if (tf)
		um_log("inproc: heap file: test: %llu pages touched with %llu Linux faults, %llu ns per fault", (unsigned long long)atomic_load(&st_hf_tn),
		       (unsigned long long)tf, (unsigned long long)(atomic_load(&st_hf_tns) / tf));
}

/* SIGSEGV on addr in the kernel window: 1 = mapped from the table, retry */
static int um_ip_kfault(uint64_t addr, uint64_t err)
{
	if (addr < UM_KWIN_BASE || addr >= UM_KWIN_END)
		return 0;
	struct ipp *p = me();
	const uint64_t va = addr & ~(IP_PG - 1);
	int rc = 0;
	if (t_kf_addr == addr && ++t_kf_rep > 1000)
		return 0;                    /* mapped as the table says and still faulting: a real fault */
	if (t_kf_addr != addr) {
		t_kf_addr = addr;
		t_kf_rep = 0;
	}
	if (um_ip_hf(va))
		return hf_fault(p, addr, err);
	const int smp = (++t_ks & 15) == 1 || um_ip_lk_on;
	struct rusage ru0, ru1;
	uint64_t c0 = 0, n1 = 0, n2 = 0;
	if (smp) {
		getrusage(RUSAGE_THREAD, &ru0);
		c0 = cpu_ns();
	}
	const uint64_t t0 = ia_ticks(), n0 = um_now_ns();
	const int lk = klk_enter(p);
	if (smp)
		n1 = um_now_ns();
	see(p, va, IP_PG);
	rc = kmap_one(p, va, err, t_kf_rep != 0);
	if (smp)
		n2 = um_now_ns();
	if (rc && um_ip_lk_on && um_ip_self) {
		uint32_t (*fa)[1024] = g_fa[p - g_p];
		const uint32_t b16 = (uint32_t)(va >> 16), b21 = (uint32_t)(va >> 21);
		atomic_fetch_add_explicit(&st_fa_n, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&st_fa_64k, fa[0][b16 & 1023] == b16, memory_order_relaxed);
		atomic_fetch_add_explicit(&st_fa_2m, fa[1][b21 & 1023] == b21, memory_order_relaxed);
		fa[0][b16 & 1023] = b16;
		fa[1][b21 & 1023] = b21;
		uint64_t nb = 0;
		for (uint64_t x = va & ~0xffffull; x < (va & ~0xffffull) + 0x10000; x += IP_PG)
			nb += x != va && (atomic_load_explicit(kt(x), memory_order_relaxed) & 1);
		atomic_fetch_add_explicit(&st_fa_nb, nb, memory_order_relaxed);
	}
	if (rc) {
		um_ip_hot(va);
		if (um_ip_self)
			atomic_fetch_add_explicit(&st_kfr[(va - UM_KWIN_BASE) >> 28], 1, memory_order_relaxed);
		const uint64_t wk = atomic_load_explicit(&p->wk_t, memory_order_relaxed);
		if (wk && um_now_ns() - wk < WARM_NS) {
			const uint32_t k = atomic_load_explicit(&p->wn, memory_order_relaxed);        /* klk held */
			wkg_add((va - UM_KWIN_BASE) >> IP_PGSH);
			p->wa[k % NWARM] = (uint32_t)((va - UM_KWIN_BASE) >> IP_PGSH);
			atomic_store_explicit(&p->wn, k + 1 < 2 * NWARM ? k + 1 : NWARM, memory_order_relaxed);
			atomic_fetch_add_explicit(&st_wk_kf, 1, memory_order_relaxed);
			atomic_fetch_add_explicit(&st_wo_kf[p->wown != 0], 1, memory_order_relaxed);
			atomic_fetch_add_explicit(&st_wk_kf_ns, um_now_ns() - n0, memory_order_relaxed);
		}
	}
	if (lk)
		klk_unlock(p);
	if (um_ip_lk_on) {
		const uint64_t e = um_now_ns() - n0;
		if (e > 1000000) {
			getrusage(RUSAGE_THREAD, &ru1);
			const int sl = ru1.ru_nvcsw != ru0.ru_nvcsw;
			atomic_fetch_add(&st_lkw[sl][0], 1);
			atomic_fetch_add(&st_lkw[sl][1], n1 - n0);
			atomic_fetch_add(&st_lkw[sl][2], n2 - n1);
			atomic_fetch_add(&st_lkw[sl][3], n1 - n0 > e / 2);
			if (sl)
				lk_blame(n0, n0 + e);
		}
	}
	atomic_fetch_add_explicit(&st_kf_ns, ia_ticks() - t0, memory_order_relaxed);
	if (smp) {
		const uint64_t el = um_now_ns() - n0, cpu = cpu_ns() - c0, off = el > cpu ? el - cpu : 0;
		getrusage(RUSAGE_THREAD, &ru1);
		atomic_fetch_add_explicit(&st_ks_n, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&st_ks_ns, el, memory_order_relaxed);
		atomic_fetch_add_explicit(&st_ks_lk, n1 - n0, memory_order_relaxed);
		atomic_fetch_add_explicit(&st_ks_map, n2 - n1, memory_order_relaxed);
		atomic_fetch_add_explicit(&st_ks_cpu, cpu, memory_order_relaxed);
		if (ru1.ru_nvcsw != ru0.ru_nvcsw) {
			atomic_fetch_add_explicit(&st_ks_slp, off, memory_order_relaxed);
			atomic_fetch_add_explicit(&st_ks_nslp, 1, memory_order_relaxed);
		} else if (ru1.ru_nivcsw != ru0.ru_nivcsw) {
			atomic_fetch_add_explicit(&st_ks_pre, off, memory_order_relaxed);
			atomic_fetch_add_explicit(&st_ks_npre, 1, memory_order_relaxed);
		}
		uint64_t m = atomic_load_explicit(&st_ks_max, memory_order_relaxed);
		while (el > m && !atomic_compare_exchange_weak(&st_ks_max, &m, el))
			;
	}
	return rc;
}

/* ------------------------------------------------ mailbox mappings of ring processes: faulted in by index */
static _Atomic int g_mbx_fd[IP_NMBX];          /* fd + 1 */
static _Atomic uint8_t g_mbx_used[IP_NMBX];    /* a guest process has it mapped */
static uint32_t g_mbx_next;
static pthread_mutex_t g_mbx_lk = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint32_t g_mbx_len;
void *um_ip_mbx_map(int fd, size_t len)
{
	if (len > (1u << 20)) {
		errno = EINVAL;
		return MAP_FAILED;
	}
	atomic_store(&g_mbx_len, (uint32_t)len);
	pthread_mutex_lock(&g_mbx_lk);
	for (uint32_t n = 0; n < IP_NMBX; n++) {
		const uint32_t i = g_mbx_next++ % IP_NMBX;
		if (atomic_load(&g_mbx_fd[i]))
			continue;
		atomic_store(&g_mbx_fd[i], fd + 1);
		pthread_mutex_unlock(&g_mbx_lk);
		void *p = mmap((void *)(uintptr_t)(IP_MBX + ((uint64_t)i << 20)), len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
		if (p == MAP_FAILED)
			atomic_store(&g_mbx_fd[i], 0);
		return p;
	}
	pthread_mutex_unlock(&g_mbx_lk);
	errno = ENOMEM;
	return MAP_FAILED;
}
void um_ip_mbx_unmap(void *p, size_t len)
{
	const uint32_t i = (uint32_t)(((uint64_t)(uintptr_t)p - IP_MBX) >> 20);
	munmap(p, len);
	if (atomic_exchange(&g_mbx_used[i], 0))
		um_ip_zap((uint64_t)(uintptr_t)p, len);
	atomic_store(&g_mbx_fd[i], 0);
}
static int mbx_fault(uint64_t addr)
{
	if (addr < IP_MBX || addr >= IP_MBX + ((uint64_t)IP_NMBX << 20))
		return 0;
	const uint32_t i = (uint32_t)((addr - IP_MBX) >> 20);
	atomic_store(&g_mbx_used[i], 1);
	const int fd = atomic_load(&g_mbx_fd[i]) - 1;
	atomic_fetch_add(&st_mbx, 1);
	if (fd < 0 || UM_IP_LK(LK_KMMAP, 0, syscall(SYS_mmap, IP_MBX + ((uint64_t)i << 20), (uint64_t)atomic_load(&g_mbx_len), PROT_READ | PROT_WRITE,
	                      MAP_SHARED | MAP_FIXED, fd, 0)) <= 0)
		return 0;
	return um_ip_pk < 0 || !um_ip_self ||
	       UM_IP_LK(LK_KPROT, 0, ia_key_set(IP_MBX + ((uint64_t)i << 20), (uint64_t)atomic_load(&g_mbx_len), PROT_READ | PROT_WRITE, um_ip_pk)) == 0;
}

/* a fault on user memory or the kernel image: did a trim have a hole there? 1 = it is mapped, try again */
static __thread uint64_t t_hole_a;
static __thread uint32_t t_hole_n;
static _Atomic uint64_t st_hole_f;
static int hole_fault(uint64_t a, uint64_t err)
{
	struct ipp *p = um_ip_self;
	if (!p || !atomic_load(&p->holes) || (err & IA_KEY))
		return 0;
	if (a != t_hole_a)
		t_hole_a = a, t_hole_n = 0;
	if (++t_hole_n > 50)
		return 0;
	while (atomic_load(&p->hole))
		sched_yield();
	const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	const int r = fd >= 0 && um_trim_mapped(fd, a, err);
	if (fd >= 0)
		close(fd);
	if (r)
		atomic_fetch_add(&st_hole_f, 1);
	return r;
}
static int ip_hook(int sig, void *vsi, void *ucv)
{
	const siginfo_t *si = vsi;
	const uint64_t a = (uint64_t)(uintptr_t)si->si_addr;
	if (sig != SIGSEGV || (si->si_code != SEGV_MAPERR && si->si_code != SEGV_ACCERR))
		return 0;
	const uint64_t err = ia_access(si, ucv, um_ip_thr);
	if (um_ip_kfault(a, err) || (g_hf_rosz && a - IP_HFA < g_hf_rosz && hf_fault(me(), a, err)) || mbx_fault(a) || hole_fault(a, err))
		return 1;
	if (a < IP_PHYS || a >= IP_HOST || (err & (IA_WRITE | IA_EXEC)))
		return 0;
	const int lk = klk_enter(me());
	const int d = um_dax_fault(a);
	if (lk)
		klk_unlock(me());
	return d;
}

/* ------------------------------------------------ announcing an unmap */
void um_ip_bell(struct ipp *p)
{
	atomic_fetch_add(&p->bell, 1);
	fx(&p->bell, FUTEX_WAKE, 1, NULL);
}
uint32_t um_ip_bell_seq(struct ipp *p) { return atomic_load(&p->bell); }
void um_ip_wait_bell(struct ipp *p, uint32_t s)
{
#ifdef UM_SYCPU
	atomic_store_explicit(&p->h_tid, self_tid(), memory_order_relaxed);
#endif
	atomic_store(&p->idle, 1);
	const uint64_t d = atomic_load(&p->lzdone);
	/* the server sleeps only with no record pending: um_ip_lz_wake writes the record, then reads idle */
	if (atomic_load(&p->bell) == s && (p != &g_p[0] || atomic_load(&g_lzseq) == d))
		fx(&p->bell, FUTEX_WAIT, s, NULL);
#ifdef UM_SYCPU
	atomic_store(&p->h_up, um_now_ns());
#endif
	atomic_store(&p->idle, 0);
}

/* ------------------------------------------------ idle trim (XNU_UM_INPROC_TRIM=<seconds>, 0 = off)
   Most page tables of a sleeping guest process are for shared mappings Linux can fill again by itself. Linux frees a
   table only when its mapping goes, so each shared mapping is duplicated (mremap with old size 0: same pages, rights and
   key, no tables) and the copy is moved over the original in one call. Any thread may run meanwhile: it finds the old
   mapping or the new one. What the kernel fault path can map again (kernel heap window, DAX extents) is just unmapped. */
#define TRIM_TMP IP_TRIM
#define TRIM_TMPSZ (IP_HOA - IP_TRIM)            /* 4 GiB; a larger mapping keeps its tables (st_trim_big) */
static _Atomic uint64_t st_trim_big;
static uint32_t g_trim_multi = 1;         /* XNU_UM_INPROC_TRIM_MULTI=0: leave blocks with several mappings and empty tables alone */
static _Atomic uint64_t st_trim_files, st_trim_holes, st_trim_pte, st_trim_whole_ns;
static uint32_t g_trim_s = 10, g_trim_min = 60, g_trim_old, g_trim_force, g_trim_bad, g_trim_hold, g_trim_hold_free;
static _Atomic uint64_t st_step_cpu_max, st_step_off_max, st_step_long, st_step_long_off, st_trim_held;
static _Atomic uint64_t st_trim, st_trim_ns, st_trim_maps, st_trim_err, st_trim_act, st_trim_ink;
static _Atomic uint64_t st_trim_cpu, st_trim_steps, st_trim_step_ns, st_trim_step_max, st_trim_tok_ns, st_trim_cut, st_trim_busy, st_trim_shared;
static _Atomic uint64_t st_trim_first;
static _Atomic int g_trim_own;                        /* the process that trims now (index + 1): one at a time */
/* The fd table and g_trim_own belong to all processes: what a helper has open or holds when it is killed stays so. So it
   works on them only between these two, and ip_end stops new work and waits for the end of the work before it kills */
static int helper_in(struct ipp *p, int kind)
{
	atomic_store(&p->hbusy, kind);
	if (!atomic_load(&p->hstop))
		return 1;
	atomic_store(&p->hbusy, 0);
	return 0;
}
static void helper_out(struct ipp *p) { atomic_store(&p->hbusy, 0); }
static _Atomic uint64_t st_hw, st_hw_ns, st_hw_max;
static uint64_t vmpte(void)                         /* KiB */
{
	char b[4096];
	const int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
	const ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof(b) - 1);
	if (fd >= 0)
		close(fd);
	b[n > 0 ? n : 0] = 0;
	const char *q = strstr(b, "VmPTE:");
	return q ? strtoull(q + 6, NULL, 10) : 0;
}
/* Light trim, for a process that is not idle: RAM, the shared heap and the kernel table are one shared mapping each, and
   nearly every page a program's system calls touch there costs a table of its own. When the process's tables have grown by
   g_light_kib since the last time, the three are mapped afresh. Linux fills them again without a call of ours. */
static uint32_t g_light_ms = 5000, g_light_kib = 512;      /* XNU_UM_INPROC_LIGHT=<ms>[,<KiB>], 0 = off */
static _Atomic uint64_t st_light, st_light_ns, st_light_max, st_light_kib, st_light_look, st_light_err;
static uint32_t g_light_drop = 64;             /* XNU_UM_INPROC_LIGHT_DROP=<MiB>: a power of 2, 0 = replace only */
static _Atomic uint64_t st_light_dmax, st_light_cmax, st_light_n, st_light_1ms, st_light_5ms, st_light_c1ms, st_light_c5ms;
static void light_hist(uint64_t d, uint64_t c)       /* one replace: elapsed, CPU */
{
	atomic_fetch_add(&st_light_n, 1);
	atomic_fetch_add(&st_light_1ms, d > 1000000);
	atomic_fetch_add(&st_light_5ms, d > 5000000);
	atomic_fetch_add(&st_light_c1ms, c > 1000000);
	atomic_fetch_add(&st_light_c5ms, c > 5000000);
	uint64_t m = atomic_load(&st_light_cmax);
	while (c > m && !atomic_compare_exchange_weak(&st_light_cmax, &m, c))
		;
}
static void light_trim(struct ipp *p)
{
	const uint64_t k0 = vmpte();
	atomic_fetch_add(&st_light_look, 1);
	if (k0 < p->light_pte)
		p->light_pte = k0;
	if (k0 < p->light_pte + g_light_kib)
		return;
	struct um_trim t = { .tmp = TRIM_TMP, .tmpsz = TRIM_TMPSZ };
	t.maps = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	if (t.maps < 0)
		return;
	const uint64_t t0 = um_now_ns();
	static const uint64_t part[3][2] = { { IP_PHYS, IP_HOST }, { IP_HEAP, IP_KTAB }, { IP_KTAB, IP_MBX } };
	uint64_t y, most = 0, dmost = 0;
	for (int k = 0; g_light_drop && k < 3; k++)
		for (y = part[k][0]; y < part[k][1] && !atomic_load(&p->hstop);) {
			klk_lock(p);
			const uint64_t a = um_now_ns();
			y = um_trim_drop(&t, y, (uint64_t)g_light_drop << 20);
			const uint64_t d = um_now_ns() - a;
			klk_unlock(p);
			dmost = d > dmost ? d : dmost;
		}
	y = IP_PHYS;
	for (int k = 0; k < 66 && !atomic_load(&p->hstop);) {      /* the lock for one mapping at a time */
		klk_lock(p);
		const uint64_t a = um_now_ns(), c = cpu_ns();
		if (y < IP_HOST) {
			y = um_trim_whole(&t, y);
			k++;
		} else {
			um_trim_whole(&t, k < 65 ? IP_HEAP : IP_KTAB);
			k = k < 65 ? 65 : 66;
		}
		const uint64_t d = um_now_ns() - a, dc = cpu_ns() - c;
		klk_unlock(p);
		most = d > most ? d : most;
		light_hist(d, dc);
	}
	uint64_t dm = atomic_load(&st_light_dmax);
	while (dmost > dm && !atomic_compare_exchange_weak(&st_light_dmax, &dm, dmost))
		;
	close(t.maps);
	p->light_pte = vmpte();
	atomic_fetch_add(&st_light, 1);
	atomic_fetch_add(&st_light_ns, um_now_ns() - t0);
	atomic_fetch_add(&st_light_err, (uint64_t)t.err);
	atomic_fetch_add(&st_trim_big, t.big);
	atomic_fetch_add(&st_light_kib, k0 > p->light_pte ? k0 - p->light_pte : 0);
	uint64_t m = atomic_load(&st_light_max);
	while (most > m && !atomic_compare_exchange_weak(&st_light_max, &m, most))
		;
}
/* the helper's sleep. 1 = the process has been idle long enough: trim it */
int um_ip_wait_idle(struct ipp *p, uint32_t s)
{
	if (!g_trim_s || (atomic_load(&p->trimmed) && !g_trim_force)) {
		um_ip_wait_bell(p, s);
		return 0;
	}
	const uint64_t now = um_now_ns();
	uint64_t w;
	if (g_trim_force) {                           /* tests: at a fixed rate, whatever the program does */
		if (now >= p->t_trim + g_trim_force * 1000000ull)
			return 1;
		w = p->t_trim + g_trim_force * 1000000ull - now;
	} else {
		const int act = (int)atomic_exchange(&p->act, 0);
		if (act)
			atomic_fetch_add(&st_trim_act, 1);
		else if (atomic_load(&p->ink))
			atomic_fetch_add(&st_trim_ink, 1);
		if (act || atomic_load(&p->ink) || !p->t_act)
			p->t_act = now;
		const uint64_t light = g_light_ms * 1000000ull;
		if (light && now >= p->t_light + light) {
			if (p->t_light && helper_in(p, 1)) {
				light_trim(p);
				helper_out(p);
			}
			p->t_light = um_now_ns();
		}
		uint64_t at = p->t_act + g_trim_s * 1000000000ull;
		if (p->t_trim && at < p->t_trim + g_trim_min * 1000000000ull)
			at = p->t_trim + g_trim_min * 1000000000ull;
		if (now >= at) {
			p->t_act = now - (g_trim_s - 1) * 1000000000ull;      /* a trim that gives up is tried again after 1 s */
			return 1;
		}
		w = at - now;
		if (light && w > light)
			w = light;
		if (w > 1000000000ull * g_trim_s)
			w = 1000000000ull * g_trim_s;
	}
	const struct timespec ts = { (time_t)(w / 1000000000ull), (long)(w % 1000000000ull) };
	atomic_store(&p->idle, 1);
	const int to = atomic_load(&p->bell) == s && fx(&p->bell, FUTEX_WAIT, s, &ts) && errno == ETIMEDOUT;
	atomic_store(&p->idle, 0);
	return to && g_trim_force;
}
extern uint32_t um_ip_lose, um_ip_nocheck;    /* cpu.c */
extern _Atomic uint64_t um_ip_lost, um_ip_late;
/* A step takes mappings away that a page fault brings back. A Linux system call does not fault: it fails when its buffer is not mapped, and
   the program sees that error. So no step runs while a thread is in the kernel. That is asked with klk held (trim_in), and a thread that enters
   waits for the step (um_ip_in): each side writes, then reads the other's word */
static int trim_go_on(struct ipp *p, uint32_t s)
{
	return !atomic_load(&p->hstop) && !atomic_load(&p->ink) && (g_trim_force || (!atomic_load(&p->act) && atomic_load(&p->bell) == s));
}
static int trim_in(struct ipp *p, uint32_t s)
{
	klk_lock(p);
	if (trim_go_on(p, s))
		return 1;
	klk_unlock(p);
	return 0;
}
/* p's helper. mlk: the lock that every change of p's user mappings takes. It and klk are held for one step at a time;
   mlk is only tried, its holder may be waiting for this thread */
static void trim_steps(struct ipp *p, pthread_mutex_t *mlk, uint32_t s)
{
	const int self = (int)(p - g_p) + 1;
	const uint64_t q0 = um_now_ns(), ie = um_ip_image_end();
	int o = 0;
	while (!atomic_compare_exchange_strong(&g_trim_own, &o, self)) {
		const struct timespec ts = { 0, 5000000 + self % 16 * 1000000 };
		if (!trim_go_on(p, s))
			return;
		if (g_trim_force && um_now_ns() - q0 > 200000000ull)
			return;
		if (!(fx(&p->bell, FUTEX_WAIT, s, &ts) && errno == ETIMEDOUT) && !g_trim_force)
			return;
		o = 0;
	}
	const uint64_t t0 = um_now_ns(), c0 = cpu_ns();
	struct um_trim t = { .tmp = TRIM_TMP, .tmpsz = TRIM_TMPSZ };
	if (g_trim_multi) {
		atomic_store(&p->holes, 1);
		t.hole = &p->hole;
	}
	t.maps = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	t.pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
	atomic_store(&p->trimmed, 1);                 /* before: a thread that enters from now on clears it */
	uint64_t x = p->t_pos, most = 0, sum = 0;
	unsigned n = 0;
	int cut = 0, busy = 0, dax = x != 0, last = 0;
	uint64_t blk = 0, gib = 0;                    /* user memory below blk goes by 2 MiB blocks; else the GiB at gib is next */
	while (!last) {
		if (!trim_go_on(p, s)) {
			cut = 1;
			break;
		}
		gib = 0;
		if (dax && g_trim_multi && x != UM_TRIM_NONE && x >= blk && (x < UM_KWIN_BASE || x >= IP_END)) {
			struct procmap_query q;
			if (um_trim_vma(&t, x, PROCMAP_QUERY_COVERING_OR_NEXT_VMA, &q) || q.vma_start >= IA_TASK_TOP) {
				x = UM_TRIM_NONE;
			} else {
				x = q.vma_start > x ? q.vma_start : x;
				if (x < UM_KWIN_BASE || x >= IP_END)
					gib = 1;
			}
		}
		if (dax && !gib)                      /* stops at TRIM_TMP at the latest */
			x = um_trim_next(&t, x, IA_TASK_TOP);
		if (x != UM_TRIM_NONE && x >= IP_MBX && x < IP_END) {     /* few tables, and a fault there maps without a lock */
			x = IP_END;
			continue;
		}
		/* user mappings change under mlk, everything else under klk. klk always: threads that enter wait for it */
		const int user = dax && x != UM_TRIM_NONE && (x < UM_KWIN_BASE || x >= IP_END);
		if (user && pthread_mutex_trylock(mlk)) {
			busy = 1;
			break;
		}
		if (!trim_in(p, s)) {
			if (user)
				pthread_mutex_unlock(mlk);
			cut = 1;
			break;
		}
		const uint64_t a = um_now_ns(), ca = cpu_ns();
		if (g_trim_hold && !g_trim_hold_free && n == 20) {        /* tests: a wake meets a trim that holds its lock */
			atomic_fetch_add(&st_trim_held, 1);
			usleep(g_trim_hold * 1000);
		}
		if (!dax) {
			um_dax_drop();
			dax = 1;
			if (g_trim_multi) {           /* RAM, the shared heap, the kernel table: one mapping each, many tables without a page */
				const uint64_t w = um_now_ns();
				for (uint64_t y = IP_PHYS; y < IP_HOST;)
					y = um_trim_whole(&t, y);
				um_trim_whole(&t, IP_HEAP);
				um_trim_whole(&t, IP_KTAB);
				atomic_fetch_add(&st_trim_whole_ns, um_now_ns() - w);
			}
		} else if (gib) {
			const uint64_t b = x & ~((1ull << 30) - 1), e = b + (1ull << 30) < IA_TASK_TOP ? b + (1ull << 30) : IA_TASK_TOP;
			if (um_trim_multi(&t, b, e, UM_TRIM_NV))
				x = e;
			else
				blk = e;
		} else if (x == UM_TRIM_NONE) {       /* and the mappings without pages */
			kwin_drop_all(ie);
			last = 1;
		} else if (um_ip_hf(x)) {             /* one mapping: it comes back whole at the next touch */
			UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, um_ip_hf_base, um_ip_hf_size));
			x = um_ip_hf_base + um_ip_hf_size;
		} else {
			const int kw = x >= UM_KWIN_BASE && x < UM_KWIN_END, img = kw && x >= UM_KIMAGE_BASE && x < ie;
			t.bad = user ? (int)g_trim_bad : 0;
			x = !kw ? um_trim_step(&t, x, user && x >= IP_END ? IP_END : 0, user && x < UM_KWIN_BASE ? UM_KWIN_BASE : IA_TASK_TOP, 0) :
			    img && g_trim_multi ? um_trim_file(&t, x, UM_KIMAGE_BASE, ie, um_ip_pk) :
			    img ? um_trim_step(&t, x, UM_KIMAGE_BASE, ie, 0) :
			    um_trim_step(&t, x, x < UM_KIMAGE_BASE ? UM_KWIN_BASE : ie, x < UM_KIMAGE_BASE ? UM_KIMAGE_BASE : UM_KWIN_END, 1);
		}
		const uint64_t d = um_now_ns() - a, dc = cpu_ns() - ca, off = d > dc ? d - dc : 0;
		klk_unlock(p);
		if (user)
			pthread_mutex_unlock(mlk);
		sum += d;
		most = d > most ? d : most;
		if (dc > atomic_load(&st_step_cpu_max))        /* only one trim at a time writes these */
			atomic_store(&st_step_cpu_max, dc);
		if (off > atomic_load(&st_step_off_max))
			atomic_store(&st_step_off_max, off);
		if (d > 1000000) {
			atomic_fetch_add(&st_step_long, 1);
			atomic_fetch_add(&st_step_long_off, off > dc);
		}
		n++;
		if (g_trim_hold && g_trim_hold_free && n == 20) {         /* tests: the same between two steps, no lock held */
			atomic_fetch_add(&st_trim_held, 1);
			usleep(g_trim_hold * 1000);
		}
	}
	close(t.maps);
	close(t.pm);
	atomic_store(&g_trim_own, 0);
	p->t_pos = cut || busy ? x : 0;
	if (cut || busy) {
		atomic_store(&p->trimmed, 0);
		atomic_fetch_add(cut ? &st_trim_cut : &st_trim_busy, 1);
	} else {
		if (g_warm == 2)
			wake_set(p, s);
		atomic_fetch_add(&st_trim_pte, vmpte());
		p->t_trim = um_now_ns();
		p->n_trim++;
		const uint64_t k = atomic_fetch_add(&st_trim, 1) + 1;
		uint64_t z = 0;
		atomic_compare_exchange_strong(&st_trim_first, &z, t0);
		if (k % 25 == 0 && !g_trim_force)
			um_log("inproc: %llu trims done, %llu ms after the first began", (unsigned long long)k, (unsigned long long)((um_now_ns() - atomic_load(&st_trim_first)) / 1000000));
	}
	atomic_fetch_add(&st_trim_maps, t.moved + t.unmapped);
	atomic_fetch_add(&st_trim_shared, t.shared);
	atomic_fetch_add(&st_trim_holes, t.holes);
	atomic_fetch_add(&st_trim_files, t.files);
	atomic_fetch_add(&st_trim_big, t.big);
	atomic_fetch_add(&st_trim_err, (uint64_t)t.err);
	atomic_fetch_add(&st_trim_steps, n);
	atomic_fetch_add(&st_trim_step_ns, sum);
	atomic_fetch_add(&st_trim_tok_ns, t0 - q0);
	atomic_fetch_add(&st_trim_ns, um_now_ns() - t0);
	atomic_fetch_add(&st_trim_cpu, cpu_ns() - c0);
	uint64_t m = atomic_load(&st_trim_step_max);
	while (most > m && !atomic_compare_exchange_weak(&st_trim_step_max, &m, most))
		;
}
void um_ip_trim_steps(struct ipp *p, pthread_mutex_t *mlk, uint32_t s)
{
	if (!helper_in(p, 2))
		return;
	trim_steps(p, mlk, s);
	if (g_trim_force)                             /* tests: a trim that gave up waits for its next turn too */
		p->t_trim = um_now_ns();
	helper_out(p);
}
int um_ip_trim_old(void) { return (int)g_trim_old; }
/* the first version, for comparison (XNU_UM_INPROC_TRIM_OLD=1): everything in one go, the caller holds the map lock throughout */
/* p's helper, with the lock that every change of p's user mappings takes */
void um_ip_trim(struct ipp *p)
{
	enum { BUF = 262144 };
	const uint64_t t0 = um_now_ns(), c0 = cpu_ns();
	if (!helper_in(p, 2))
		return;
	char *b = malloc(BUF);
	if (!b) {
		helper_out(p);
		return;
	}
	atomic_store(&p->trimmed, 1);                 /* before: a thread that enters from now on clears it */
	klk_lock(p);
	if (atomic_load(&p->ink)) {
		klk_unlock(p);
		atomic_store(&p->trimmed, 0);
		if (g_trim_force)
			p->t_trim = um_now_ns();
		free(b);
		helper_out(p);
		return;
	}
	const uint64_t ie = um_ip_image_end();
	kwin_drop_all(ie);
	um_dax_drop();
	const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	size_t n = 0;
	ssize_t r;
	while (n < BUF - 1 && (r = read(fd, b + n, BUF - 1 - n)) > 0)
		n += (size_t)r;
	close(fd);
	b[n] = 0;
	unsigned m = 0;
	for (char *l = b, *e; (e = strchr(l, '\n')); l = e + 1) {
		char *q;
		const uint64_t a = strtoull(l, &q, 16), z = strtoull(q + 1, &q, 16);
		if (q[4] != 's' || q[1] != 'r' || a >= IA_TASK_TOP || (a >= UM_KWIN_BASE && a < IP_PHYS && !(a >= UM_KIMAGE_BASE && a < ie)))
			continue;
		if (z - a > TRIM_TMPSZ) {
			atomic_fetch_add(&st_trim_big, 1);
			continue;
		}
		if (UM_IP_LK(LK_KREMAP, 0, syscall(SYS_mremap, a, 0, z - a, MREMAP_MAYMOVE | MREMAP_FIXED, TRIM_TMP)) != (long)TRIM_TMP)
			continue;
		if (UM_IP_LK(LK_KREMAP, 0, syscall(SYS_mremap, TRIM_TMP, z - a, z - a, MREMAP_MAYMOVE | MREMAP_FIXED, a)) != (long)a) {
			UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, TRIM_TMP, z - a));
			atomic_fetch_add(&st_trim_err, 1);
		}
		m++;
	}
	klk_unlock(p);
	free(b);
	atomic_fetch_add(&st_trim, 1);
	atomic_fetch_add(&st_trim_maps, m);
	atomic_fetch_add(&st_trim_ns, um_now_ns() - t0);
	atomic_fetch_add(&st_trim_cpu, cpu_ns() - c0);
	p->t_trim = um_now_ns();
	p->n_trim++;
	helper_out(p);
}

void um_ip_serve(struct ipp *p)
{
	lz_serve(p);
	const uint32_t s = atomic_load(&p->zreq);
	if (atomic_load(&p->zdone) == s)
		return;
	const uint64_t t0 = um_now_ns();
	const uint64_t va = g_z.va, size = g_z.size;
	klk_lock(p);
	if (g_z.kind) {
		if (UM_IP_LK(LK_KPROT, 0, syscall(SYS_mprotect, va, size, g_z.prot)) != 0)
			kwin_fail("serve: mprotect");
	} else if (p == &g_p[0]) {
		if (UM_IP_LK(LK_KMMAP, 0, syscall(SYS_mmap, va, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0)) == -1)
			kwin_fail("serve: mmap");
	} else if (UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, va, size)) != 0)
		kwin_fail("serve: munmap");
	klk_unlock(p);
	atomic_fetch_add_explicit(&st_srv_ns, um_now_ns() - t0, memory_order_relaxed);
	atomic_store(&p->zdone, s);
	fx(&p->zdone, FUTEX_WAKE, INT32_MAX, NULL);
}

static int dead(const struct ipp *p)
{
	struct pollfd f = { .fd = p->pidfd, .events = POLLIN };
	return f.fd >= 0 && poll(&f, 1, 0) == 1 && (f.revents & POLLIN);
}

/* announcements by 256 MiB of the window: count, waiting time; [0] an entry changed or went, [1] fewer rights */
static _Atomic uint64_t st_zr[2][2112][2];
static void zr(uint64_t va, int kind, uint64_t dt)
{
	const uint64_t i = va < UM_KWIN_END ? (va - UM_KWIN_BASE) >> 28 : 2111;
	atomic_fetch_add_explicit(&st_zr[kind][i][0], 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&st_zr[kind][i][1], dt, memory_order_relaxed);
}
static void zr_say(void)
{
	for (int k = 0; k < 2; k++) {
		char l[1600];
		int o = 0;
		l[0] = 0;
		for (int i = 0; i < 2112 && o < 1500; i++)
			if (atomic_load(&st_zr[k][i][0]) >= 40)
				o += snprintf(l + o, sizeof(l) - (size_t)o, " %#llx: %llu/%llu ms", UM_KWIN_BASE + ((unsigned long long)i << 28),
					      (unsigned long long)atomic_load(&st_zr[k][i][0]), (unsigned long long)atomic_load(&st_zr[k][i][1]) / 1000000);
		um_log("inproc: announcements by 256 MiB, %s (40 and more):%s", k ? "fewer rights" : "changed or removed", l);
	}
}
static _Atomic uint64_t st_kp, st_kp_ns;                /* announce() alone: rights that changed */
static _Atomic uint64_t st_zto[2];            /* its 100 ms ran out; [1]: the answer was there, the wake was lost */
static void announce(uint64_t va, uint64_t size, int kind, uint32_t prot)
{
	atomic_thread_fence(memory_order_seq_cst);   /* the table change before this read: see proc_main's registration */
	if (!atomic_load(&g_nlive))
		return;
	const uint64_t t0 = um_now_ns();
	const struct ipp *self = me();
	unsigned n = 0;
	if (!kind) {                                 /* nobody else has it mapped: no lock, no wait */
		int i = 0;
		while (i < atomic_load_explicit(&g_np, memory_order_acquire) && (&g_p[i] == self || atomic_load(&g_p[i].used) != 2 || !seen(&g_p[i], va, size)))
			i++;
		if (i == atomic_load_explicit(&g_np, memory_order_acquire)) {
			atomic_fetch_add_explicit(&st_skip, 1, memory_order_relaxed);
			return;
		}
	}
	pthread_mutex_lock(&g_zlk);
	g_z.va = va;
	g_z.size = size;
	g_z.kind = kind;
	g_z.prot = prot;
	const uint32_t s = atomic_fetch_add(&g_z.seq, 1) + 1;
	for (int i = 0; i < atomic_load_explicit(&g_np, memory_order_acquire); i++) {
		if (atomic_load(&g_p[i].used) != 2)
			continue;
		/* the caller changed its own mapping */
		if (&g_p[i] != self && !atomic_load(&g_p[i].gone) && (kind || seen(&g_p[i], va, size))) {
			atomic_store(&g_p[i].zreq, s);
			um_ip_bell(&g_p[i]);
			n++;
		}
	}
	for (int i = 0; i < atomic_load_explicit(&g_np, memory_order_acquire); i++) {
		struct ipp *p = &g_p[i];
		if (atomic_load(&p->used) != 2 || atomic_load(&p->zreq) != s)
			continue;
		uint32_t d;
		uint64_t nx = t0 + 3000000000ull;
		while ((d = atomic_load(&p->zdone)) != s && !atomic_load(&p->gone)) {
			const struct timespec ts = { 0, 100000000 };
			if (fx(&p->zdone, FUTEX_WAIT, d, &ts) && errno == ETIMEDOUT) {
				atomic_fetch_add(&st_zto[atomic_load(&p->zdone) == s], 1);
				if (dead(p))
					break;                       /* the watcher stops the VM unless its death was wanted */
				stall(p, "to drop a kernel mapping", t0, &nx);
			}
		}
	}
	pthread_mutex_unlock(&g_zlk);
	const uint64_t dt = um_now_ns() - t0;
#ifdef UM_SYCPU
	um_ip_slept[3] += dt;
#endif
	atomic_fetch_add(&st_zap, 1);
	atomic_fetch_add(&st_zap_procs, n);
	zr(va, kind != 0, dt);
	atomic_fetch_add(&st_zap_ns, dt);
	if (kind) {
		atomic_fetch_add(&st_kp, 1);
		atomic_fetch_add(&st_kp_ns, dt);
	}
	uint64_t m = atomic_load(&st_zap_max);
	while (dt > m && !atomic_compare_exchange_weak(&st_zap_max, &m, dt))
		;
}
#ifdef UM_SYCPU
/* test builds: each wait of um_ip_zap by caller (map over an entry, unmap, fewer rights, DAX map) and whether the kernel's pmap lock was
   held exclusively at its start and end (XNU_UM_INPROC_RW=<address of um_pmap_rw>); what the wait for each process was for */
__thread int um_ip_zwhy;
static uint64_t g_rw_at;
static _Atomic uint64_t st_zw[4][4];          /* n, ns, n under the lock, ns under the lock */
static _Atomic uint64_t st_zp[4], st_zpn;     /* single process waits: n over 1 ms, ns of these, ended by leaving the kernel, longest */
static int rw_held(void) { return g_rw_at && (*(volatile uint32_t *)(uintptr_t)g_rw_at & 0x80000000u) != 0; }
static void zw_say(void)
{
	static const char *const nm[4] = { "map over an entry", "unmap", "fewer rights", "DAX map" };
	for (int i = 0; i < 4; i++)
		um_log("inproc: waits for others by caller: %s %llu, %llu ms; pmap lock held %llu, %llu ms", nm[i], (unsigned long long)atomic_load(&st_zw[i][0]),
		       (unsigned long long)atomic_load(&st_zw[i][1]) / 1000000, (unsigned long long)atomic_load(&st_zw[i][2]), (unsigned long long)atomic_load(&st_zw[i][3]) / 1000000);
	um_log("inproc: of %llu waits for one process %llu took over 1 ms (%llu ms in all, longest %llu us), %llu of these ended because it left the kernel",
	       (unsigned long long)atomic_load(&st_zpn), (unsigned long long)atomic_load(&st_zp[0]), (unsigned long long)atomic_load(&st_zp[1]) / 1000000,
	       (unsigned long long)atomic_load(&st_zp[3]) / 1000, (unsigned long long)atomic_load(&st_zp[2]));
}
#endif
/* the range changed and may be used again at once (page-out of pageable kernel memory, fewer rights, another page):
   no other process may use its old mapping when this returns. Processes with no thread in the kernel are not waited for */
void um_ip_zap(uint64_t va, uint64_t size)
{
	if (!g_lazy || va < UM_KWIN_BASE || va + size > UM_KWIN_END) {
		announce(va, size, 0, 0);
		return;
	}
	um_ip_premap(va, size, 0);
	const uint64_t n = lz_record(va, size), t0 = um_now_ns();
#ifdef UM_SYCPU
	const int rw0 = rw_held();
#endif
	um_ip_lz_wake(va, size, n);
	if (g_wpar)
		lz_ring(va, size, n);
	np_fence();
	for (int i = 0; i < atomic_load_explicit(&g_np, memory_order_acquire); i++)
		if (&g_p[i] != me() && atomic_load(&g_p[i].lzdone) < n && !lz_out(&g_p[i]) && seen(&g_p[i], va, size)) {
#ifdef UM_SYCPU
			const uint64_t a = um_now_ns();
			lz_wait(&g_p[i], n);
			const uint64_t w = um_now_ns() - a;
			atomic_fetch_add(&st_zpn, 1);
			if (w > 1000000) {
				atomic_fetch_add(&st_zp[0], 1);
				atomic_fetch_add(&st_zp[1], w);
				atomic_fetch_add(&st_zp[2], atomic_load(&g_p[i].lzdone) < n);
				uint64_t mx = atomic_load(&st_zp[3]);
				while (w > mx && !atomic_compare_exchange_weak(&st_zp[3], &mx, w))
					;
			}
#else
			lz_wait(&g_p[i], n);
#endif
			atomic_fetch_add(&st_zap_procs, 1);
		}
	const uint64_t dt = um_now_ns() - t0;
	atomic_fetch_add(&st_zap, 1);
	zr(va, 0, dt);
#ifdef UM_SYCPU
	atomic_fetch_add(&st_zw[um_ip_zwhy & 3][0], 1);
	atomic_fetch_add(&st_zw[um_ip_zwhy & 3][1], dt);
	if (rw0 && rw_held()) {
		atomic_fetch_add(&st_zw[um_ip_zwhy & 3][2], 1);
		atomic_fetch_add(&st_zw[um_ip_zwhy & 3][3], dt);
	}
#endif
	atomic_fetch_add(&st_zap_ns, dt);
	uint64_t m = atomic_load(&st_zap_max);
	while (dt > m && !atomic_compare_exchange_weak(&st_zap_max, &m, dt))
		;
}
void um_ip_kprot(uint64_t va, uint64_t size, uint32_t prot) { announce(va, size, 1, prot); }

/* ------------------------------------------------ thread control blocks: made at first use, then reused */
static void *g_tls[NTLS];
static struct ipthr *g_trec[NTLS];            /* a slot keeps its record and stacks too: made at first use, never freed */
enum { TS_COLD, TS_USED, TS_WARM };           /* warm: free, its pages still there. The next thread takes a warm one */
static _Atomic uint8_t g_tls_used[NTLS];
static _Atomic int g_nused, g_nwarm;
static uint64_t g_tls_sz, g_tls_fsz;
static const void *g_tls_img;
extern void *_dl_allocate_tls(void *);
/* glibc's own locks around thread control blocks. They are private mutexes, but every guest process shares their memory
   with the server: a wake from another process never reaches a private futex, and the waiter sleeps for good (boot lim1,
   26 Dec: a new guest process in _dl_allocate_tls). The process-shared bit of the mutex kind makes both sides use
   shared futexes; set before any second process exists. */
#ifdef UM_FAST /* the static C library of the fast build only; the normal build never runs this code */
extern pthread_mutex_t _dl_load_tls_lock, _dl_load_lock, _dl_load_write_lock;
static void loader_locks_shared(void)
{
	pthread_mutex_t *const m[] = { &_dl_load_tls_lock, &_dl_load_lock, &_dl_load_write_lock };
	for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
		if (m[i]->__data.__kind != PTHREAD_MUTEX_RECURSIVE_NP || m[i]->__data.__lock)
			um_host_abort("inproc: the C library's loader lock is not what this build expects");
		m[i]->__data.__kind |= 128;              /* PTHREAD_MUTEX_PSHARED_BIT */
	}
}
#else
static void loader_locks_shared(void) { }
#endif
static uint64_t g_tls_al;
static void tls_init(void)
{
	loader_locks_shared();
	const Elf64_Phdr *ph = (const Elf64_Phdr *)getauxval(AT_PHDR);
	for (unsigned i = 0; i < (unsigned)getauxval(AT_PHNUM); i++)
		if (ph[i].p_type == PT_TLS) {
			g_tls_sz = (ph[i].p_memsz + ph[i].p_align - 1) & ~(ph[i].p_align - 1);
			g_tls_al = ph[i].p_align;
			g_tls_fsz = ph[i].p_filesz;
			g_tls_img = (const void *)(IP_HOST + ph[i].p_vaddr);
		}
	g_tid_off = ia_tid_off();
	atomic_store(&g_tls_used[UPG_ENTRY], TS_USED);
}
static int tls_find(uint8_t want)
{
	for (int i = 0; i < NTLS; i++) {
		uint8_t z = want;
		const uint8_t *q = memchr((const uint8_t *)(uintptr_t)g_tls_used + i, want, (size_t)(NTLS - i));   /* a hint; the exchange decides */
		if (!q)
			return -1;
		i = (int)(q - (const uint8_t *)(uintptr_t)g_tls_used);
		if (atomic_compare_exchange_strong(&g_tls_used[i], &z, TS_USED))
			return i;
	}
	return -1;
}
static void tls_put(int i)
{
	/* as many warm ones as new threads soon need: more than 64 + an eighth of those in use give their pages back */
	const int n = atomic_fetch_sub(&g_nused, 1);
	const int keep = g_trec[i] && atomic_fetch_add(&g_nwarm, 1) < 64 + n / 8;
	if (!keep && g_trec[i]) {
		atomic_fetch_sub(&g_nwarm, 1);
		madvise(g_trec[i], THSZ, MADV_REMOVE);
	}
	atomic_store(&g_tls_used[i], keep ? TS_WARM : TS_COLD);
}
/* a free slot with everything a thread needs, its thread control block set up; -1: none, or no memory */
static int tls_get(void)
{
	int i = atomic_load(&g_nwarm) > 0 ? tls_find(TS_WARM) : -1;
	const int warm = i >= 0 || ((i = tls_find(TS_COLD)) < 0 && (i = tls_find(TS_WARM)) >= 0);
	if (i < 0)
		return -1;
	if (warm)
		atomic_fetch_sub(&g_nwarm, 1);
	atomic_fetch_add(&g_nused, 1);
	if (!g_tls[i] && !(g_tls[i] = _dl_allocate_tls(NULL)))
		um_host_abort("inproc: no memory for thread control blocks");
	if (!g_trec[i] && !(g_trec[i] = memalign(IA_ASZ, THSZ))) {
		tls_put(i);
		return -1;
	}
	ia_tls_fill(g_tls[i], g_tls_img, g_tls_fsz, g_tls_sz, g_tls_al);
	return i;
}

/* ------------------------------------------------ threads and processes */
struct ipthr *um_ip_hs[NTLS];                 /* thread record of each user page */

static struct ipthr *thr_new(struct ipp *p, void (*fn)(void *), void *arg)
{
	const int i = tls_get();
	if (i < 0)
		return NULL;
	struct ipthr *h = g_trec[i];
	memset(h, 0, sizeof(*h));
	h->slot = i;
	h->tcb = g_tls[i];
	h->fs = (uint64_t)(uintptr_t)h->tcb;
	h->stk = (uint8_t *)h + IA_ASZ;
	h->pp = p;
	h->trf = p->trf;
	h->fn = fn;
	h->arg = arg;
	h->tid = -1;
	h->upg = IP_UPG + (uint64_t)i * IP_PG;
	__atomic_store_n(&um_ip_hs[i], h, __ATOMIC_RELEASE);        /* um_ip_threads_ended and the statistics read it on other threads */
	h->next = p->thr;
	p->thr = h;
	return h;
}
static void thr_free(struct ipthr *h) { tls_put(h->slot); }

static void thr_enter(struct ipthr *h)
{
	*(int *)(void *)((uint8_t *)h->tcb + g_tid_off) = (int)syscall(SYS_gettid);
	um_ip_self = h->pp;
	um_ip_thr = h;
	const stack_t ss = { .ss_sp = (uint8_t *)h + 1024, .ss_size = IA_ASZ - 1024 };
	syscall(SYS_sigaltstack, &ss, NULL);
	um_hstack_thread_set((uint64_t)(uintptr_t)h->stk + SSZ, (uint64_t)(uintptr_t)h->stk + SSZ + HSZ);
}

static void thr_main(void *a)
{
	struct ipthr *h = a;
	struct ipp *p = h->pp;
	thr_enter(h);
	ia_thread_init(h);
	syscall(SYS_prctl, PR_SET_NAME, "um-ip", 0, 0, 0);
	um_ip_in();
	h->fn(h->arg);
	um_ip_out();
	atomic_fetch_sub(&p->live, 1);           /* from here on this thread touches nothing shared; the process may go */
	fx(&p->live, FUTEX_WAKE, INT32_MAX, NULL);
	for (;;)
		syscall(SYS_exit, 0);
}

int um_ip_thread(struct ipp *p, void (*fn)(void *), void *arg)
{
	/* reuse: threads that are gone (Linux cleared tid) give their memory back here */
	for (struct ipthr **q = &p->thr; *q;) {
		struct ipthr *x = *q;
		if (__atomic_load_n(&x->tid, __ATOMIC_ACQUIRE) == 0) {
			*q = x->next;
			thr_free(x);
		} else {
			q = &x->next;
		}
	}
	struct ipthr *h = thr_new(p, fn, arg);
	if (!h)
		return ENOMEM;
	atomic_fetch_add(&p->live, 1);
	atomic_fetch_add(&st_thr, 1);
	const long r = UM_SY(SY_THREAD, um_ip_clone(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS |
	                               CLONE_CHILD_CLEARTID, h->stk + SSZ, thr_main, h, h->tcb, &h->tid, NULL));
	if (r < 0) {
		p->thr = h->next;
		thr_free(h);
		atomic_fetch_sub(&st_thr, 1);
		atomic_fetch_sub(&p->live, 1);
		return (int)-r;
	}
	return 0;
}

/* everything mapped now gets the key, except what user code may see: the host's text and the vdso (read only) */
static void key_all(int k)
{
	static char b[262144];
	const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	size_t n = 0;
	ssize_t r;
	while (n < sizeof(b) - 1 && (r = read(fd, b + n, sizeof(b) - 1 - n)) > 0)
		n += (size_t)r;
	close(fd);
	b[n] = 0;
	unsigned m = 0;
	for (char *l = b; *l; l = strchr(l, '\n') + 1, m++) {
		char *q;
		const uint64_t a = strtoull(l, &q, 16), e = strtoull(q + 1, &q, 16);
		const int pr = (q[1] == 'r' ? PROT_READ : 0) | (q[2] == 'w' ? PROT_WRITE : 0) | (q[3] == 'x' ? PROT_EXEC : 0);
		if (a >= UM_KWIN_BASE && a < IP_END && !(a >= IP_HOST && a < IP_HEAP && !(pr & PROT_WRITE)) &&
		    UM_IP_LK(LK_KPROT, 0, ia_key_set(a, e - a, pr, k)))
			_exit(124);
		if (!strchr(l, '\n'))
			break;
	}
	if (n >= sizeof(b) - 1)
		_exit(125);
	um_log("inproc: protection key %d set on %u mappings of the guest process", k, m);
}

/* a clone of the prepared parent: signals, seccomp and mappings are inherited, the parent registered it already */
static void run_all(struct ipp *p) __attribute__((noreturn));
static void child_main(void *a)
{
	struct ipthr *h = a;
	struct ipp *p = h->pp;
	thr_enter(h);
	ia_thread_init(h);
	syscall(SYS_prctl, PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
	if (syscall(SYS_getppid) != g_p[0].pid)
		_exit(1);
	syscall(SYS_setsid);
	if (UM_IP_LK(LK_KMMAP, 0, syscall(SYS_mmap, IP_UPG, NTLS * IP_PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0)) != (long)IP_UPG)
		_exit(126);
	ia_upg_init();
	/* par_clone fills in seen[] and lzdone after the clone: nothing here may touch the kernel window before. Not by its lock (g_zlk): a
	   holder may wait for this process to serve */
	while (atomic_load(&p->used) != 2)
		sched_yield();
	if (um_ip_hf_size) {                     /* the mapping is inherited, its guard is not */
		unsigned char mc;
		const int e = syscall(SYS_mincore, um_ip_hf_base, IP_PG, &mc) == 0 ? hf_guard(&p->ufd) : 0;
		if (e)
			hf_noguard(1, e);
		if (um_ip_lk_on && (p - g_p) % 8 == 0)
			hf_time();
	}
	atomic_fetch_add(&st_rdy_ns, um_now_ns() - p->t_new);
	atomic_fetch_add(&st_rdy_n, 1);
	run_all(p);
}
static void proc_free(struct ipp *p);
/* ------------------------------------------------ reuse of finished processes (the kernel's switch um_ip_reuse, default off)
   A process whose address space is destroyed is cleaned and waits for the next one, at most RU_MAX of them. Its kernel mappings
   stay, and it serves unmaps while it waits, like the spare. Rules: only its helper is left, which never runs user code, so
   registers, protection keys, alternate stacks, robust lists, thread-local bases and masks of user threads ended with their
   threads. Everything a user program can have mapped or read is unmapped or replaced by zero pages, and with the mappings go
   advice, locks and policies on them. The server then looks from outside, by address: any doubt and the process is killed. */
#define RU_MAX 4
#define RU_WAIT_NS 1000000000ull
enum { RU_TAKEN, RU_PUT, RU_FRESH, RU_USES, RU_FULL, RU_THREADS, RU_LATE, RU_SELF, RU_MAPS, RU_PAGES, RU_STATE, RU_DEAD, RU_DRAIN, RU_N };
static const char *const ru_nm[RU_N] = { "taken", "put", "not: fresh wanted", "not: used up", "not: enough wait", "killed: threads left",
	"killed: too late", "killed: cleaning failed", "killed: mapping left", "killed: page left", "killed: signal or lock state",
	"killed: dead", "drained" };
static _Atomic uint64_t st_ru[RU_N], st_ru_ns, st_ru_max, st_ru_self, st_ru_chk;
static _Atomic(struct ipp *) g_ru[RU_MAX];
static _Atomic int g_ru_on;
static uint32_t g_ru_uses = 100;               /* XNU_UM_INPROC_REUSE_USES: then the process is retired */
static uint64_t g_ru_blk;                      /* the prepared parent's signal mask */
static uint64_t g_fk_blk;                      /* signal mask and CPUs of the prepared parent: every guest process has them */
static cpu_set_t g_fk_cpus;
#ifdef UM_SYCPU
static int g_ru_bad;                           /* XNU_UM_INPROC_REUSE_BAD=n: every n-th cleaning leaves a page; -n: never ends */
static int g_ru_say;
static int g_fk_bad;                           /* XNU_UM_INPROC_FORK_BAD=n: every n-th clone fork fails in one of four ways */
#endif
void um_ip_reuse_set(int on) { atomic_store_explicit(&g_ru_on, on, memory_order_relaxed); }
int um_ip_asked(const struct ipp *p) { return atomic_load(&p->cl) == 1; }
/* its helper, out of the address space's loop: drop every user mapping */
static void ru_clean(struct ipp *p)
{
	const uint64_t t0 = um_now_ns();
	um_ip_serve(p);
	int bad = UM_IP_LK(LK_UUNMAP, 0, syscall(SYS_munmap, 0x1000, UM_KWIN_BASE - 0x1000)) != 0;
	bad |= UM_IP_LK(LK_UUNMAP, 0, syscall(SYS_munmap, IP_END, IA_TASK_TOP - IP_END)) != 0;
	/* the per-thread pages, and what is on its way out above them */
	bad |= UM_IP_LK(LK_UUNMAP, 0, syscall(SYS_munmap, IP_UPG, IP_END - IP_UPG)) != 0;
	bad |= UM_IP_LK(LK_KMMAP, 0, syscall(SYS_mmap, IP_UPG, NTLS * IP_PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0)) != (long)IP_UPG;
	if (!bad)
		ia_upg_init();
#ifdef UM_SYCPU
	static _Atomic int bn;
	const int bk = g_ru_bad ? atomic_fetch_add(&bn, 1) + 1 : 0;
	if (g_ru_bad > 0 && bk % g_ru_bad == 0) {
		if (bk / g_ru_bad % 2)
			*(volatile uint64_t *)(IP_UPG + IP_PG) = 1;
		else
			syscall(SYS_mmap, 0x7ff700000000ull, IP_PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	}
	while (g_ru_bad < 0 && bk % -g_ru_bad == 0)
		usleep(1000);
#endif
	um_ip_serve(p);
	atomic_fetch_add_explicit(&st_ru_self, um_now_ns() - t0, memory_order_relaxed);
	atomic_store(&p->go, bad ? 0 : 1);
	atomic_store(&p->cl, bad ? 3 : 2);
	fx(&p->cl, FUTEX_WAKE, INT32_MAX, NULL);
}
static void run_all(struct ipp *p) __attribute__((noreturn));
static void run_all(struct ipp *p)
{
	for (;;) {
		p->run(p->arg);                        /* the helper's loop: comes back only when asked to clean */
		if (!um_ip_asked(p))
			_exit(123);
		ru_clean(p);
		for (;;) {
			const uint32_t b = um_ip_bell_seq(p);
			um_ip_serve(p);
			if (atomic_load(&p->go) == 2)
				break;
			um_ip_wait_bell(p, b);
		}
	}
}
/* the first mapping of pid that ends above a: its start, UINT64_MAX none, 0 not known. *e: its end */
struct ru_pq { uint64_t size, qflags, addr, start, end, vflags, pgsz, off, ino; uint32_t major, minor, nsz, bsz; uint64_t name, bid; };
static uint64_t ru_vma(int fd, uint64_t a, uint64_t *e)
{
	struct ru_pq q = { .size = sizeof(q), .qflags = 0x10 /* covering or next */, .addr = a };
	if (ioctl(fd, _IOWR('f', 17, struct ru_pq), &q))
		return errno == ENOENT ? UINT64_MAX : 0;
	*e = q.end;
	return q.start;
}
/* pages of pid in [a, e), stops above max; -1: not known */
static long ru_pages(int fd, uint64_t a, uint64_t e, long max)
{
	struct page_region v[8];
	long n = 0;
	while (a < e && n <= max) {
		struct pm_scan_arg s = { .size = sizeof(s), .start = a, .end = e, .vec = (uintptr_t)v, .vec_len = 8,
			.category_anyof_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED, .return_mask = PAGE_IS_PRESENT };
		const int k = ioctl(fd, PAGEMAP_SCAN, &s);
		if (k < 0)
			return -1;
		for (int i = 0; i < k; i++)
			n += (long)((v[i].end - v[i].start) >> IP_PGSH);
		if (s.walk_end <= a)
			break;
		a = s.walk_end;
	}
	return n;
}
static int ru_open(const struct ipp *p, const char *f)
{
	char b[64];
	snprintf(b, sizeof(b), "/proc/%d/%s", p->pid, f);
	return open(b, O_RDONLY | O_CLOEXEC);
}
static uint64_t ru_num(const char *b, const char *k, int base)
{
	const char *q = strstr(b, k);
	return q ? strtoull(q + strlen(k), NULL, base) : UINT64_MAX;
}
/* 1 thread, nothing pending, the usual mask. 0 yes, 1 more threads, 2 no */
static int ru_state(const struct ipp *p, uint64_t *blk)
{
	char b[4096];
	const int fd = ru_open(p, "status");
	if (fd < 0)
		return 2;
	const ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	b[n > 0 ? n : 0] = 0;
	const uint64_t t = ru_num(b, "\nThreads:", 10);
	*blk = ru_num(b, "\nSigBlk:", 16);
	if (t == UINT64_MAX || *blk == UINT64_MAX || ru_num(b, "\nSigPnd:", 16) != 0 || ru_num(b, "\nShdPnd:", 16) != 0)
		return 2;
	return t != 1;
}
#ifdef UM_SYCPU
static int g_pf_say;                           /* XNU_UM_INPROC_PFSAY */
static void pf_read(const struct ipp *p, uint64_t v[3])
{
	char b[512], *c;
	const int fd = ru_open(p, "stat");
	const ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof(b) - 1);
	if (fd >= 0)
		close(fd);
	b[n > 0 ? n : 0] = 0;
	v[0] = 0;
	if ((c = strrchr(b, ')')))                     /* field 10 */
		(void)sscanf(c + 2, "%*c %*d %*d %*d %*d %*d %*u %llu", (unsigned long long *)&v[0]);
	v[1] = atomic_load(&p->sg_n);
	v[2] = atomic_load(&p->kf_n);
}
static void ru_say(const struct ipp *p)
{
	static char b[65536];                  /* one reaper */
	uint64_t m = 0, rss = 0, pte = 0, an = 0, sh = 0;
	ssize_t n;
	int fd = ru_open(p, "maps"), nfd = 0;
	while (fd >= 0 && (n = read(fd, b, sizeof(b))) > 0)
		for (ssize_t i = 0; i < n; i++)
			m += b[i] == '\n';
	if (fd >= 0)
		close(fd);
	if ((fd = ru_open(p, "status")) >= 0) {
		n = read(fd, b, sizeof(b) - 1);
		b[n > 0 ? n : 0] = 0;
		close(fd);
		rss = ru_num(b, "\nVmRSS:", 10);
		pte = ru_num(b, "\nVmPTE:", 10);
		an = ru_num(b, "\nRssAnon:", 10);
		sh = ru_num(b, "\nRssShmem:", 10);
	}
	for (int i = 0; i < 65536; i++)
		nfd += syscall(SYS_fcntl, i, F_GETFD) >= 0;
	um_log("inproc: @@RU process %d clean after %u uses: %llu mappings, Rss %llu KiB (anonymous %llu, shared %llu), page tables %llu KiB, %d descriptors in all", p->pid,
	       p->uses, (unsigned long long)m, (unsigned long long)rss, (unsigned long long)an, (unsigned long long)sh, (unsigned long long)pte, nfd);
}
#endif
/* server, no thread of p is in the kernel any more: 1 = p waits for its next address space, 0 = kill it */
static int ru_try(struct ipp *p)
{
	if (!atomic_load(&g_ru_on) || !g_par.p || g_par.off || !p->h0)
		return 0;
	int k = p->fresh ? RU_FRESH : p->uses + 1 >= g_ru_uses ? RU_USES : RU_FULL;
	for (int i = 0; i < RU_MAX && k == RU_FULL; i++)
		if (!atomic_load(&g_ru[i]))
			k = RU_N;
	if (k != RU_N)
		goto no;
	const uint64_t t0 = um_now_ns();
	const struct timespec us50 = { 0, 50000 };
	uint64_t blk;
	k = RU_THREADS;
	for (;;) {                                    /* they have left the kernel, but Linux may not have ended them yet */
		const struct ipthr *x = p->thr;
		while (x && (x == p->h0 || __atomic_load_n(&x->tid, __ATOMIC_ACQUIRE) == 0))
			x = x->next;
		const int s = x ? 1 : ru_state(p, &blk);
		if (!s)
			break;
		if (s == 2) {
			k = RU_STATE;
			goto no;
		}
		if (um_now_ns() - t0 > 50000000ull)
			goto no;
		nanosleep(&us50, NULL);
	}
	atomic_store(&p->cl, 1);
	um_ip_bell(p);
	k = RU_LATE;
	uint32_t c;
	while ((c = atomic_load(&p->cl)) == 1) {
		const struct timespec ts = { 0, 100000000 };
		if (fx(&p->cl, FUTEX_WAIT, 1, &ts) && errno == ETIMEDOUT && (dead(p) || um_now_ns() - t0 > RU_WAIT_NS))
			goto no;
	}
	k = RU_SELF;
	if (c != 2)
		goto no;
	/* from outside, by address: no mapping where user memory can be, one page of the per-thread pages (the entry address) */
	const uint64_t t1 = um_now_ns();
	uint64_t e = 0, s;
	k = RU_MAPS;
	int fd = ru_open(p, "maps");
	if (fd < 0)
		goto no;
	const uint64_t lo = ru_vma(fd, 0, &e), hi = ru_vma(fd, IP_END, &e);
	s = ru_vma(fd, IP_UPG, &e);
	const uint64_t e1 = e, up = ru_vma(fd, IP_UPG + NTLS * IP_PG, &e);
	close(fd);
	if (lo < UM_KWIN_BASE || hi != UINT64_MAX || s != IP_UPG || e1 != IP_UPG + NTLS * IP_PG || up != UINT64_MAX)
		goto no;
	k = RU_PAGES;
	if ((fd = ru_open(p, "pagemap")) < 0)
		goto no;
	const long pl = ru_pages(fd, 0, UM_KWIN_BASE, 0), ph = ru_pages(fd, IP_END, IA_TASK_TOP, 0), pu = ru_pages(fd, IP_UPG, IP_END, 1),
		   p1 = ru_pages(fd, IP_UPG + UPG_ENTRY * IP_PG, IP_UPG + (UPG_ENTRY + 1) * IP_PG, 1);
	close(fd);
	if (pl || ph || pu != 1 || p1 != 1)
		goto no;
	k = RU_STATE;
	if (ru_state(p, &blk) || (atomic_load(&p->klk.w) & ~KLK_W) || atomic_load(&p->ink) || atomic_load(&p->live))
		goto no;
	if (!g_ru_blk) {
		uint64_t b;
		if (ru_state(g_par.p, &b) == 2)
			goto no;
		g_ru_blk = b;
	}
	if (blk != g_ru_blk)
		goto no;
	for (struct ipthr **q = &p->thr; *q;) {       /* the records of the threads that ended */
		struct ipthr *x = *q;
		if (x == p->h0) {
			q = &x->next;
		} else {
			*q = x->next;
			thr_free(x);
		}
	}
	p->as = NULL;
	p->uses++;
	atomic_store(&p->trimmed, 0);
	atomic_store(&p->cl, 0);
#ifdef UM_SYCPU
	p->byclone = 0;
	if (g_pf_say)
		pf_read(p, p->pf0);
	if (g_ru_say && (p->uses == 10 || p->uses % 100 == 0))
		ru_say(p);
#endif
	const uint64_t t2 = um_now_ns();
	uint64_t m = atomic_load(&st_ru_max);
	while (t2 - t0 > m && !atomic_compare_exchange_weak(&st_ru_max, &m, t2 - t0))
		;
	atomic_fetch_add(&st_ru_ns, t2 - t0);
	atomic_fetch_add(&st_ru_chk, t2 - t1);
	for (int i = 0; i < RU_MAX; i++) {
		struct ipp *z = NULL;
		if (atomic_compare_exchange_strong(&g_ru[i], &z, p)) {
			atomic_fetch_add(&st_ru[RU_PUT], 1);
			return 1;
		}
	}
	k = RU_FULL;
no:
	atomic_fetch_add(&st_ru[k], 1);
	if (k >= RU_THREADS && atomic_load(&st_ru[k]) < 5)
		um_log("inproc: process %d is not used again after %u uses: %s", p->pid, p->uses, ru_nm[k]);
	return 0;
}
static struct ipp *ru_take(void)
{
	for (int i = 0; i < RU_MAX; i++) {
		struct ipp *p = atomic_load(&g_ru[i]) ? atomic_exchange(&g_ru[i], NULL) : NULL;
		if (p) {
			atomic_fetch_add(&st_ru[RU_TAKEN], 1);
			return p;
		}
	}
	return NULL;
}
static void ru_stats(void)
{
	char b[512];
	int n = 0;
	const uint64_t k = atomic_load(&st_ru[RU_PUT]);
	for (int i = 0; i < RU_N; i++)
		if (atomic_load(&st_ru[i]))
			n += snprintf(b + n, sizeof(b) - (size_t)n, ", %s %llu", ru_nm[i], (unsigned long long)atomic_load(&st_ru[i]));
	if (n)
		um_log("inproc: reuse%s; %llu us per cleaning (%llu in the process, %llu checks), longest %llu us", b + 1,
		       (unsigned long long)(atomic_load(&st_ru_ns) / (k ? k : 1) / 1000), (unsigned long long)(atomic_load(&st_ru_self) / (k ? k : 1) / 1000),
		       (unsigned long long)(atomic_load(&st_ru_chk) / (k ? k : 1) / 1000), (unsigned long long)atomic_load(&st_ru_max) / 1000);
}
static void spare_run(void *a)
{
	struct ipp *p = a;
	for (;;) {
		const uint32_t b = um_ip_bell_seq(p);
		um_ip_serve(p);
		if (atomic_load(&p->go) == 2)
			break;
		um_ip_wait_bell(p, b);
	}
	run_all(p);
}
static void register_locked(struct ipp *p, const struct ipp *z)
{
	atomic_store(&p->zreq, 0);
	atomic_store(&p->zdone, 0);
	/* a clone has what its parent had: the regions, and the unmaps the parent has not served (it serves them itself
	   when its first thread enters the kernel). Otherwise it has nothing of the window mapped yet */
	if (z)
		for (unsigned k = 0; k < NREG / 64 + 1; k++)
			atomic_store_explicit(&p->seen[k], atomic_load_explicit(&z->seen[k], memory_order_relaxed), memory_order_relaxed);
	atomic_store(&p->lzdone, atomic_load(z ? &z->lzdone : &g_lzseq));
	atomic_store(&p->idle, 0);
	atomic_store(&p->used, 2);
	atomic_fetch_add(&g_nlive, 1);
}
/* in the parent, after a clone: map what recent processes had to fault in */
static void hot_fill(struct ipp *z)
{
	static uint32_t turn;
	unsigned char hm;
	if (um_ip_hf_size && syscall(SYS_mincore, um_ip_hf_base, IP_PG, &hm)) {   /* clones inherit the heap file's mapping */
		klk_lock(z);
		(void)hf_map(&z->ufd);
		klk_unlock(z);
	}
	if (!g_hot_on)
		return;
	if (g_hot_n > g_hot_max) {                               /* start again; what is still in use comes back */
		klk_lock(z);
		const uint64_t ie = um_ip_image_end();
		kwin_drop_all(ie);
		um_dax_drop();
		klk_unlock(z);
		for (uint32_t i = 0; i < NHOT; i++) {
			/* one more fault brings back a page that was mapped here; what nobody uses ages away */
			const uint64_t w = atomic_load_explicit(&g_hot[i], memory_order_relaxed) & ~255ull;
			atomic_store_explicit(&g_hot[i], w | (atomic_load_explicit(&g_hot_in[i], memory_order_relaxed) ? HOT_MIN - 1 : 0), memory_order_relaxed);
			atomic_store_explicit(&g_hot_in[i], 0, memory_order_relaxed);
		}
		g_hot_n = 0;
		atomic_fetch_add(&st_hot_drop, 1);
		return;
	}
	const int age = ++turn % HOT_AGE == 0;              /* recent use counts, not use since boot */
	for (uint32_t i = 0; i < NHOT; i++) {
		const uint64_t w = atomic_load_explicit(&g_hot[i], memory_order_relaxed), va = w >> 8 << IP_PGSH;
		if (atomic_load_explicit(&g_hot_in[i], memory_order_relaxed) || !(w & 255))
			continue;
		if ((w & 255) < HOT_MIN) {
			if (age)
				atomic_store_explicit(&g_hot[i], (w & ~255ull) | (w & 255) >> 1, memory_order_relaxed);
			continue;
		}
		int ok;
		unsigned char mc;
		if (!syscall(SYS_mincore, va, IP_PG, &mc)) {
			/* still mapped here: the process that faulted was cloned before this page came in */
			atomic_store_explicit(&g_hot[i], (w & ~255ull) | (HOT_MIN - 1), memory_order_relaxed);
			atomic_store_explicit(&g_hot_in[i], 1, memory_order_relaxed);
			atomic_fetch_add(&st_hot_had, 1);
			continue;
		}
		if (va < UM_KWIN_END) {
			ok = um_ip_kfault(va, 0);
		} else {
			klk_lock(z);
			ok = um_dax_fault(va);
			klk_unlock(z);
		}
		atomic_store_explicit(&g_hot[i], (w & ~255ull) | (ok ? HOT_MIN - 1 : 0), memory_order_relaxed);
		if (ok) {
			atomic_store_explicit(&g_hot_in[i], 1, memory_order_relaxed);
			g_hot_n++;
			atomic_fetch_add(&st_hot, 1);
		}
	}
}
/* in the parent: clone it for p. 0 = the lock is taken, try again (its holder may be waiting for this process) */
static long par_clone(struct ipp *z, struct ipp *p, struct ipthr *h)
{
	/* under the lock no unmap is pending, so the clone has no mapping that should be gone */
	if (pthread_mutex_trylock(&g_zlk))
		return 0;
	const uint64_t t0 = um_now_ns();
	const long pid = UM_IP_LK(LK_CLONE, 0, um_ip_clone(CLONE_PIDFD | CLONE_FILES | CLONE_FS | CLONE_SETTLS | CLONE_PARENT, h->stk + SSZ, child_main, h, h->tcb, NULL, &p->pidfd));
	atomic_fetch_add(&st_cl_ns, um_now_ns() - t0);
	if (pid > 0) {
		p->pid = (int)pid;
		p->h0 = h;
		register_locked(p, z);
	} else {
		p->pidfd = -1;                         /* a failed clone may have written one it took back */
	}
	pthread_mutex_unlock(&g_zlk);
	return pid;
}
static void spare_make(struct ipp *z)
{
	static struct ipp *p;                          /* kept over a failed try */
	static struct ipthr *h;
	/* one is waiting already: two requests met (a process took the last one, another found none and asked too). Making a second
	   would overwrite g_par.spare, and the first would stay for ever: a Linux process, its page tables and a slot. Only this
	   thread stores a spare, so the check holds until the store below */
	if (atomic_load(&g_par.spare)) {
		atomic_store(&g_par.want, 0);
		return;
	}
	if (!p) {
		if (!(p = um_ip_new(NULL, 1))) {
			atomic_store(&g_par.want, 0);         /* no slot: asked again at the next spawn, not in a loop */
			return;
		}
		p->trf = g_trf[g_trf_i++ % g_trf_n];
		if (!(h = thr_new(p, NULL, NULL))) {
			atomic_store(&p->used, 0);
			p = NULL;
			atomic_store(&g_par.want, 0);
			return;
		}
		p->run = spare_run;
		p->arg = p;
		atomic_store(&p->go, 1);
	}
	const long pid = par_clone(z, p, h);
	if (!pid) {
		sched_yield();
		return;
	}
	atomic_store(&g_par.want, 0);
	if (pid < 0) {
		proc_free(p);
	} else {
		atomic_store(&g_par.spare, p);
	}
	p = NULL;
}
static void parent_loop(void *a)
{
	struct ipp *z = a;
	uint64_t mask = 0;
	if (syscall(SYS_sched_getaffinity, 0, sizeof(g_fk_cpus), &g_fk_cpus) > 0 && !syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &mask, 8))
		__atomic_store_n(&g_fk_blk, mask, __ATOMIC_RELEASE);     /* 0: no fork by clone */
	for (;;) {
		const uint32_t b = um_ip_bell_seq(z);
		um_ip_serve(z);
		if (atomic_load(&g_par.req) != atomic_load(&g_par.rep)) {
			if (!(g_par.pid = par_clone(z, g_par.np, g_par.nh))) {
				sched_yield();
				continue;
			}
			atomic_store(&g_par.rep, atomic_load(&g_par.req));
			fx(&g_par.rep, FUTEX_WAKE, 1, NULL);
			hot_fill(z);
			if (g_spare_on)
				atomic_store(&g_par.want, 1);
			continue;
		}
		if (atomic_load(&g_par.want)) {
			if (atomic_load(&g_par.want) == 2) {     /* the last one was just taken */
				hot_fill(z);
				atomic_store(&g_par.want, 1);
			}
			spare_make(z);
			continue;
		}
		um_ip_wait_bell(z, b);
	}
}

static void proc_main(void *a)
{
	struct ipthr *h = a;
	struct ipp *p = h->pp;
	syscall(SYS_prctl, PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
	if (syscall(SYS_getppid) != g_p[0].pid)
		_exit(1);
	syscall(SYS_setsid);
	if (__rseq_size && syscall(SYS_rseq, p->rseq, 32, 1, IA_RSEQ_SIG) < 0)
		(void)syscall(SYS_rseq, p->rseq, __rseq_size, 1, IA_RSEQ_SIG);
	thr_enter(h);
	ia_thread_init(h);
	static const int sg[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGSYS, KICK_SIG };
	ia_keys_open();
	ia_signals_on(sg, sizeof(sg) / sizeof(sg[0]));
	uint64_t mask = ~0ull;                    /* only the signals above are for this process */
	for (unsigned i = 0; i < sizeof(sg) / sizeof(sg[0]); i++)
		mask &= ~(1ull << (sg[i] - 1));
	mask &= ~(1ull << (SIGRTMIN + 4 - 1));    /* crash.c: thread dump */
	syscall(SYS_rt_sigprocmask, SIG_SETMASK, &mask, NULL, 8);
	const struct rlimit rl = { 1, 1 };
	syscall(SYS_setrlimit, RLIMIT_CORE, &rl);
	struct rlimit nf;                         /* the fd table is shared: the limit must not be lower than the server's */
	if (syscall(SYS_getrlimit, RLIMIT_NOFILE, &nf) == 0) {
		nf.rlim_cur = nf.rlim_max;
		syscall(SYS_setrlimit, RLIMIT_NOFILE, &nf);
	}
	syscall(SYS_prctl, PR_SET_NAME, "um-inproc", 0, 0, 0);
	/* keep the kernel image, RAM and this program; everything else goes. The rest of the kernel window comes back from
	   the table, page by page as it is used */
	const uint64_t ie = um_ip_image_end();
	if (UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, 0x10000, UM_KIMAGE_BASE - 0x10000)) || UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, ie, UM_KWIN_END - ie)) ||
	    UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, IP_MBX, IA_TASK_TOP - IP_MBX)))
		_exit(122);
	um_dax_drop();                            /* the server's extents: faulted in as they are used */
	ia_filter_on();
	if (um_ip_pk >= 0)
		key_all(um_ip_pk);
	if (UM_IP_LK(LK_KMMAP, 0, syscall(SYS_mmap, IP_UPG, NTLS * IP_PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0)) != (long)IP_UPG)
		_exit(126);
	pthread_mutex_lock(&g_zlk);
	register_locked(p, NULL);
	pthread_mutex_unlock(&g_zlk);
	p->run(p->arg);
	_exit(123);
}

static _Atomic uint64_t st_full;             /* no slot was free */
static struct ipp *ip_new(void *as, int fresh, int own);
struct ipp *um_ip_new(void *as, int fresh) { return ip_new(as, fresh, 0); }
struct ipp *um_ip_new_slot(void *as) { return ip_new(as, 0, 1); }        /* for um_ip_fork: neither a spare nor a used process */
static struct ipp *ip_new(void *as, int fresh, int own)
{
	struct ipp *s = as && !fresh && !own ? ru_take() : NULL;
	if (!s && as && !own)
		s = atomic_exchange(&g_par.spare, NULL);
	if (s) {
		s->fresh = fresh && atomic_load(&g_ru_on);
		atomic_store(&s->act, 1);
		atomic_store(&s->lazy, 0);
		s->as = as;
		s->t_new = um_now_ns();
		return s;
	}
#ifdef UM_SYCPU
	static int mx;                                /* test builds: fewer slots, to see what happens when they are all taken */
	if (!mx) {
		const char *me = getenv("XNU_UM_INPROC_MAXP");
		mx = me ? atoi(me) : NIPP;
	}
#else
	const int mx = NIPP;
#endif
	for (int i = 1; i < mx; i++) {
		int z = 0;
		if (atomic_compare_exchange_strong(&g_p[i].used, &z, 1)) {
			struct ipp *p = &g_p[i];
			for (int m = atomic_load(&g_np); m <= i && !atomic_compare_exchange_weak(&g_np, &m, i + 1);)
				;
			atomic_fetch_add(&p->gen, 1);  /* before gone = 0 */
#ifdef UM_SYCPU
			static int dl = -1;
			if (dl < 0) {
				const char *se = getenv("XNU_UM_INPROC_SLOTDELAY");
				dl = se ? atoi(se) : 0;
			}
			if (dl && i % 8 == 0)
				usleep((useconds_t)dl * 1000);
#endif
			atomic_store(&p->gone, 0);
			atomic_store(&p->go, 0);
			atomic_store(&p->cl, 0);
			p->uses = 0;
			atomic_store(&p->lazy, 0);
			p->fresh = fresh && atomic_load(&g_ru_on);
			p->h0 = NULL;
			atomic_store(&p->act, 1);
			atomic_store(&p->hbusy, 0);
			atomic_store(&p->hstop, 0);
			atomic_store(&p->trimmed, 0);
			p->t_trim = p->t_pos = 0;
			p->n_trim = 0;
			atomic_store(&p->bell, 0);
			atomic_store(&p->live, 0);
			atomic_store(&p->ink, 0);
			atomic_store(&p->klk.w, 0);
			for (unsigned k = 0; k < NREG / 64 + 1; k++)
				if (atomic_load_explicit(&p->seen[k], memory_order_relaxed))
					atomic_store(&p->seen[k], 0);
			p->as = as;
			p->thr = NULL;
			p->pid = 0;
			p->pidfd = -1;
			p->ufd = -1;
			atomic_store(&p->mfd, -1);
			p->t_new = um_now_ns();
			atomic_store(&p->kf_n, 0);
			atomic_store(&p->sg_n, 0);
			memset(p->pf0, 0, sizeof(p->pf0));
			p->byclone = own;
			atomic_store(&p->kf_pages, 0);
			return p;
		}
	}
	if (atomic_fetch_add(&st_full, 1) < 4)
		um_log("inproc: all %u process slots are taken: this guest process runs outside the in-process mode", NIPP);
	return NULL;
}

void um_ip_lazy_mark(struct ipp *p) { atomic_store_explicit(&p->lazy, 1, memory_order_relaxed); }

int64_t um_ip_lazy_of(int pid)
{
	char b[2048];
	snprintf(b, sizeof b, "/proc/%d/smaps_rollup", pid);
	const int fd = open(b, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	const ssize_t n = read(fd, b, sizeof b - 1);
	const int e = errno;
	close(fd);
	if (n <= 0)
		return n ? -e : -ESRCH;
	b[n] = 0;
	const char *q = strstr(b, "LazyFree:");
	return q ? (int64_t)strtoull(q + 9, NULL, 10) << 10 : -EIO;
}

/*
 * /proc/PID/statm: resident less shared is the count of anonymous pages. On this Linux (6.12.120, get_mm_counter_sum) every read adds up what
 * each CPU still holds back, so it is exact; an older one can be off by 32 pages per CPU either way (ho/rss/rssx.c tests it). The line is
 * made in one go, shared first.
 */
static _Atomic uint64_t g_mf_n, g_mf_max;          /* files opened for it, the longest open (ns) */
static _Atomic int g_swap;                         /* 1: this host has swap, and pages in it are not in the count */
static void swap_look(void)
{
	char b[512];
	const int fd = open("/proc/swaps", O_RDONLY | O_CLOEXEC);
	const ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
	if (fd >= 0)
		close(fd);
	b[n > 0 ? n : 0] = 0;
	const char *l = strchr(b, '\n');           /* one line of titles, then one for each area */
	if (!l || l[1])
		atomic_store(&g_swap, 1);
}
int64_t um_ip_anon(struct ipp *p)
{
	char b[128];
	char *q = b;
	int fd = atomic_load(&p->mfd);
	if (fd < 0) {
		int none = -1;
		if (p->pid <= 0)
			return -ESRCH;
		const uint64_t t0 = um_now_ns();
		snprintf(b, sizeof b, "/proc/%d/statm", p->pid);
		if ((fd = open(b, O_RDONLY | O_CLOEXEC)) < 0)
			return -errno;
		const uint64_t dt = um_now_ns() - t0;
		swap_look();
		atomic_fetch_add(&g_mf_n, 1);
		for (uint64_t m = atomic_load(&g_mf_max); m < dt && !atomic_compare_exchange_weak(&g_mf_max, &m, dt);)
			;
		if (!atomic_compare_exchange_strong(&p->mfd, &none, fd)) {
			close(fd);
			fd = none;
		}
	}
	if (atomic_load(&g_swap))
		return -EOPNOTSUPP;                    /* the caller scans, then */
	const ssize_t n = pread(fd, b, sizeof b - 1, 0);
	if (n <= 0)
		return n ? -errno : -ESRCH;
	b[n] = 0;
	/* no address space any more: all zero */
	const unsigned long long v = strtoull(q, &q, 10), res = strtoull(q, &q, 10), sh = strtoull(q, &q, 10);
	if (!v || *q != ' ' || res < sh)
		return -ESRCH;
	return (int64_t)((res - sh) << IP_PGSH);
}

double um_ip_lazy_mib(void)
{
	int64_t s = 0;
	if (!um_ip_on)
		return -1;
	for (int i = 1; i < atomic_load(&g_np); i++) {
		struct ipp *p = &g_p[i];
		if (atomic_load(&p->used) == 2 && !atomic_load(&p->gone) && atomic_load(&p->lazy)) {
			const int64_t v = um_ip_lazy_of(p->pid);
			s += v > 0 ? v : 0;
		}
	}
	return (double)s / 1048576.0;
}

int um_ip_own(struct ipp *p)
{
	p->fresh = 1;
	return p->uses == 0;
}

static void proc_free(struct ipp *p)
{
	while (p->thr) {
		struct ipthr *h = p->thr;
		p->thr = h->next;
		thr_free(h);
	}
	if (p->pidfd >= 0)
		close(p->pidfd);
	p->pidfd = -1;
	if (p->ufd >= 0)
		close(p->ufd);
	p->ufd = -1;
	const int mf = atomic_exchange(&p->mfd, -1);
	if (mf >= 0)
		close(mf);
	free(p->keep);
	p->keep = NULL;
	atomic_store(&p->used, 0);
}

static long spawn_from_server(struct ipp *p, void (*run)(void *), void *arg);
long um_ip_spawn(struct ipp *p, void (*run)(void *), void *arg)
{
	if (!g_par.p && !g_par.off) {
		struct ipp *z = um_ip_new(NULL, 1);
		const long r = z ? spawn_from_server(z, parent_loop, z) : -ENOMEM;
		if (r < 0) {
			um_log("inproc: no prepared parent process (%ld): every guest process is forked from the server", r);
			g_par.off = 1;
		} else {
			g_par.p = z;
		}
	}
	if (g_par.off)
		return spawn_from_server(p, run, arg);
	if (atomic_load(&p->go) == 1) {
		p->run = run;
		p->arg = arg;
		atomic_store(&p->go, 2);
		const uint32_t uses = p->uses;
		um_ip_bell(p);
		if (!uses) {
			atomic_store(&g_par.want, 2);
			um_ip_bell(g_par.p);
			atomic_fetch_add(&st_spare, 1);
		}
		atomic_fetch_add(&st_made, 1);
		atomic_fetch_add(&st_made_ns, um_now_ns() - p->t_new);
		return p->pid;
	}
	struct ipthr *h = thr_new(p, NULL, NULL);
	if (!h)
		return -ENOMEM;
	p->trf = g_trf[g_trf_i++ % g_trf_n];
	p->run = run;
	p->arg = arg;
	g_par.np = p;
	g_par.nh = h;
	const uint32_t q = atomic_load(&g_par.rep);
	atomic_store(&g_par.req, q + 1);
	um_ip_bell(g_par.p);
	const uint64_t t0 = um_now_ns();
	uint64_t nx = t0 + 3000000000ull;
	UM_SLP_BEG;
	while (atomic_load(&g_par.rep) == q) {
		const struct timespec ts = { 1, 0 };
		if (fx(&g_par.rep, FUTEX_WAIT, q, &ts) && errno == ETIMEDOUT)
			stall(g_par.p, "the prepared parent, to clone a process", t0, &nx);
	}
	UM_SLP_END(1);
	if (g_par.pid < 0) {
		proc_free(p);
		return g_par.pid;
	}
	p->pid = (int)g_par.pid;
	atomic_fetch_add(&st_made, 1);
	atomic_fetch_add(&st_made_ns, um_now_ns() - p->t_new);
	return p->pid;
}
static long spawn_from_server(struct ipp *p, void (*run)(void *), void *arg)
{
	struct ipthr *h = thr_new(p, NULL, NULL);
	if (!h)
		return -ENOMEM;
	p->run = run;
	p->arg = arg;
	p->rseq = (uint8_t *)__builtin_thread_pointer() + __rseq_offset;
	const long pid = um_ip_clone(CLONE_PIDFD | CLONE_FILES | CLONE_FS | CLONE_SETTLS, h->stk + SSZ, proc_main, h, h->tcb, NULL, &p->pidfd);
	if (pid < 0) {
		p->pidfd = -1;
		proc_free(p);
		return pid;
	}
	p->pid = (int)pid;
	atomic_fetch_add(&st_made, 1);
	atomic_fetch_add(&st_made_ns, um_now_ns() - p->t_new);
	return pid;
}

/* ------------------------------------------------ guest fork as a clone of the parent's process (hostops_b.h ip_as_clone)
   The clone starts on a stack of its own and touches only the host program's memory, which all processes share. It takes no lock
   before all that it may not have is unmapped: locks lie in that shared memory and stay with their owners. State:
   thread id, stack for signals, thread pointer: thr_enter and the clone's arguments. Signal mask, key register: set below.
   Handlers, key of each mapping, call filter: as in every guest process, all come from the prepared parent. Pending signals,
   timers, robust list, memory locks and userfaultfd registration: Linux does not copy them. No thread but a guest process's first one
   has an rseq area. CPU affinity: reset to what the prepared parent has. Memory policy: nobody sets one. */
enum { FK_DONE, FK_FAILED, FK_NOCLONE, FK_CHILD, FK_LATE, FK_MAPS, FK_PAGES, FK_STATE, FK_N };
static const char *const fk_nm[FK_N] = { "made", "failed", "no clone", "child could not clean itself", "child too late", "mapping left", "page left", "state" };
static _Atomic uint64_t st_fk[FK_N], st_fk_ns[4], st_fk_max;   /* ns: the clone call, until the child was clean, the checks, all */
static int fk_unmap(uint64_t a, uint64_t e) { return a < e && UM_IP_LK(LK_UUNMAP, 0, syscall(SYS_munmap, a, e - a)) != 0; }
/* [a, e) without the ranges it keeps */
static int fk_gaps(const struct ipp *p, uint64_t a, uint64_t e)
{
	int bad = 0;
	for (uint32_t i = 0; i < p->nkeep && a < e; i++) {
		if (p->keep[i][1] <= a || p->keep[i][0] >= e)
			continue;
		bad |= fk_unmap(a, p->keep[i][0]);
		a = p->keep[i][1];
	}
	return bad | fk_unmap(a, e);
}
static void fork_main(void *a)
{
	struct ipthr *h = a;
	struct ipp *p = h->pp;
	uint32_t bad = 0;
	thr_enter(h);
	ia_thread_init(h);
	ia_keys_open();
	syscall(SYS_prctl, PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
	if (syscall(SYS_getppid) != g_p[0].pid)
		_exit(1);                              /* the server is gone */
	syscall(SYS_setsid);
	uint64_t mask = g_fk_blk;
	if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, &mask, NULL, 8) || syscall(SYS_sched_setaffinity, 0, sizeof(g_fk_cpus), &g_fk_cpus) < 0)
		bad = 1;
	syscall(SYS_prctl, PR_SET_NAME, "um-inproc", 0, 0, 0);
	/* user memory first; then the kernel window, as proc_main: it comes back page by page */
	if (!bad && (fk_gaps(p, IP_PG, UM_KWIN_BASE) || fk_gaps(p, IP_END, IA_TASK_TOP) || fk_unmap(IP_MBX, IP_END)))
		bad = 2;
	const uint64_t ie = um_ip_image_end();
	if (!bad && (UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, UM_KWIN_BASE, UM_KIMAGE_BASE - UM_KWIN_BASE)) || UM_IP_LK(LK_KUNMAP, 0, syscall(SYS_munmap, ie, UM_KWIN_END - ie))))
		bad = 3;
	um_dax_drop();
	if (!bad && UM_IP_LK(LK_KMMAP, 0, syscall(SYS_mmap, IP_UPG, NTLS * IP_PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0)) != (long)IP_UPG)
		bad = 4;
	if (!bad)
		ia_upg_init();
	/* the heap file is not mapped now: its guard comes with the mapping (hf_map) */
#ifdef UM_SYCPU
	static _Atomic uint32_t bn;
	if (g_fk_bad && atomic_fetch_add(&bn, 1) % (uint32_t)g_fk_bad == (uint32_t)g_fk_bad - 1) {
		static _Atomic uint32_t bk;
		switch (atomic_fetch_add(&bk, 1) % 4) {
		case 0: *(volatile uint64_t *)(IP_UPG + IP_PG) = 1; break;
		case 1: syscall(SYS_mmap, 0x7ff700000000ull, IP_PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); break;
		case 2: bad = 9; break;
		case 3: usleep(3000000); break;
		}
	}
#endif
	pthread_mutex_lock(&g_zlk);
	register_locked(p, NULL);
	pthread_mutex_unlock(&g_zlk);
	atomic_store(&p->go, 1);
	atomic_store(&p->fk, bad ? 2 + bad : 1);
	fx(&p->fk, FUTEX_WAKE, INT32_MAX, NULL);
	spare_run(p);                              /* serves kernel unmaps, and waits for go 2; a failed one is killed here */
	_exit(123);
}
/* the server's view of the clone, by address: user mappings only inside the ranges it keeps, private and not executable */
static int fk_look(const struct ipp *p)
{
	uint64_t a = 0, blk;
	int fd = ru_open(p, "maps");
	if (fd < 0)
		return FK_STATE;
	uint32_t k = 0;
	for (;;) {
		struct ru_pq q = { .size = sizeof(q), .qflags = 0x10, .addr = a };
		if (ioctl(fd, _IOWR('f', 17, struct ru_pq), &q)) {
			if (errno == ENOENT)
				break;
			close(fd);
			return FK_STATE;
		}
		a = q.end;
		if (q.start >= UM_KWIN_BASE && q.end <= IP_MBX)
			continue;                      /* kernel window and host program: as in every guest process */
		if (q.start == IP_UPG && q.end == IP_UPG + NTLS * IP_PG)
			continue;
		while (k < p->nkeep && p->keep[k][1] <= q.start)
			k++;
		/* flags: 1 read, 2 write, 4 execute, 8 shared. Neighbouring ranges can be one mapping */
		uint64_t c = q.start;
		for (uint32_t j = k; j < p->nkeep && p->keep[j][0] <= c && c < q.end; j++)
			c = p->keep[j][1];
		if (c < q.end || (q.vflags & 12) || q.ino) {
			close(fd);
			return FK_MAPS;
		}
	}
	close(fd);
	if ((fd = ru_open(p, "pagemap")) < 0)
		return FK_STATE;
	long n = 0;
	a = 0;
	for (uint32_t i = 0; i <= p->nkeep && n == 0; i++) {
		const uint64_t e = i < p->nkeep ? p->keep[i][0] : IA_TASK_TOP;
		if (a < UM_KWIN_BASE && a < e)
			n += ru_pages(fd, a, e < UM_KWIN_BASE ? e : UM_KWIN_BASE, 0);
		if (e > IP_END && a < e && n == 0)
			n += ru_pages(fd, a > IP_END ? a : IP_END, e, 0);
		if (i < p->nkeep)
			a = p->keep[i][1];
	}
	const long pu = ru_pages(fd, IP_UPG, IP_END, 1), p1 = ru_pages(fd, IP_UPG + UPG_ENTRY * IP_PG, IP_UPG + (UPG_ENTRY + 1) * IP_PG, 1);
	close(fd);
	if (n || pu != 1 || p1 != 1)
		return FK_PAGES;
	return ru_state(p, &blk) || blk != g_fk_blk ? FK_STATE : FK_DONE;
}
/* the calling thread runs in the process that forks. 0: p is a clone of it, clean and checked, and waits for work. An errno: with
   *pid 0 there is no process and p is free again, else p only wants to be destroyed */
int um_ip_fork(struct ipp *p, void (*run)(void *), void *arg, const uint64_t (*r)[2], uint32_t n, int *pid)
{
	struct ipp *z = um_ip_self;
	const uint64_t t0 = um_now_ns();
	int k = FK_NOCLONE;
	struct ipthr *h = thr_new(p, NULL, NULL);
	*pid = 0;
	if (!g_fk_blk || !h || !(p->keep = malloc(n * sizeof(*r)))) {
		atomic_fetch_add(&st_fk[k], 1);
		proc_free(p);
		return EAGAIN;
	}
	memcpy(p->keep, r, n * sizeof(*r));
	p->nkeep = n;
	p->run = run;
	p->arg = arg;
	p->trf = g_trf[__atomic_fetch_add(&g_trf_i, 1, __ATOMIC_RELAXED) % g_trf_n];
	atomic_store(&p->fk, 0);
	const long c = UM_IP_LK(LK_CLONE, 0, um_ip_clone(CLONE_PIDFD | CLONE_FILES | CLONE_FS | CLONE_SETTLS | CLONE_PARENT, h->stk + SSZ, fork_main, h, h->tcb, NULL, &p->pidfd));
	const uint64_t t1 = um_now_ns();
	if (c < 0) {
		p->pidfd = -1;
		atomic_fetch_add(&st_fk[k], 1);
		proc_free(p);
		return (int)-c;
	}
	*pid = p->pid = (int)c;
	p->h0 = h;
	p->fresh = atomic_load(&g_ru_on) == 0;
	atomic_store(&p->lazy, um_ip_self ? atomic_load(&um_ip_self->lazy) : 0);
	/* it waits for g_zlk, whose holder may wait for this process to serve an unmap: serve while waiting */
	k = FK_LATE;
	uint32_t v;
	while ((v = atomic_load(&p->fk)) == 0) {
		const struct timespec ts = { 0, 2000000 };
		um_ip_serve(z);
		fx(&p->fk, FUTEX_WAIT, 0, &ts);
		if (atomic_load(&p->fk) == 0 && um_now_ns() - t0 > 2000000000ull)
			break;
	}
	const uint64_t t2 = um_now_ns();
	if (v > 1)
		k = FK_CHILD;
	else if (v == 1)
		k = p->pidfd < 0 ? FK_STATE : fk_look(p);
	const uint64_t t3 = um_now_ns();
	atomic_fetch_add(&st_fk[k], 1);
	if (k != FK_DONE) {                            /* its list is freed with it (proc_free): a late one may still read it */
		p->fresh = 1;                          /* never used again */
		if (atomic_fetch_add(&st_fk[FK_FAILED], 1) < 8)
			um_log("inproc: a fork by clone failed (%s, step %u): the kernel makes it the old way", fk_nm[k], v > 1 ? v - 2 : 0);
		return EAGAIN;
	}
	free(p->keep);
	p->keep = NULL;
	atomic_store(&p->go, 2);
	um_ip_bell(p);
	const uint64_t d[4] = { t1 - t0, t2 - t1, t3 - t2, t3 - t0 };
	for (int i = 0; i < 4; i++)
		atomic_fetch_add_explicit(&st_fk_ns[i], d[i], memory_order_relaxed);
	uint64_t m = atomic_load(&st_fk_max);
	while (d[3] > m && !atomic_compare_exchange_weak(&st_fk_max, &m, d[3]))
		;
	atomic_fetch_add(&st_made, 1);
	return 0;
}
static void fk_stats(void)
{
#ifdef UM_SYCPU
	if (!pthread_mutex_trylock(&g_zlk)) {          /* a stop can come with it taken */
		uint32_t u = 0;
		for (int i = 1; i < atomic_load_explicit(&g_np, memory_order_acquire); i++)
			u += atomic_load(&g_p[i].used) == 2;
		const uint32_t l = atomic_load(&g_nlive);
		pthread_mutex_unlock(&g_zlk);
		um_log("inproc: @@NLIVE counted %u, processes %u: %s", l, u, l == u ? "ok" : "WRONG");
	}
#endif
	char b[400];
	int n = 0;
	const uint64_t k = atomic_load(&st_fk[FK_DONE]);
	for (int i = 0; i < FK_N; i++)
		if (atomic_load(&st_fk[i]))
			n += snprintf(b + n, sizeof(b) - (size_t)n, ", %s %llu", fk_nm[i], (unsigned long long)atomic_load(&st_fk[i]));
	if (n)
		um_log("inproc: forks by clone%s; us each: clone call %llu, child clean %llu, checks %llu, all %llu, longest %llu", b + 1,
		       (unsigned long long)(atomic_load(&st_fk_ns[0]) / (k ? k : 1) / 1000), (unsigned long long)(atomic_load(&st_fk_ns[1]) / (k ? k : 1) / 1000),
		       (unsigned long long)(atomic_load(&st_fk_ns[2]) / (k ? k : 1) / 1000), (unsigned long long)(atomic_load(&st_fk_ns[3]) / (k ? k : 1) / 1000),
		       (unsigned long long)atomic_load(&st_fk_max) / 1000);
}

static void ip_end(struct ipp *p);
void um_ip_reuse_drain(void)
{
	if (atomic_load_explicit(&g_ru_on, memory_order_relaxed))
		return;
	for (int i = 0; i < RU_MAX; i++) {
		struct ipp *p = atomic_load(&g_ru[i]) ? atomic_exchange(&g_ru[i], NULL) : NULL;
		if (p) {
			atomic_fetch_add(&st_ru[RU_DRAIN], 1);
			ip_end(p);
		}
	}
}
void um_ip_finish(struct ipp *p)
{
	uint32_t l, w = 0;
	while ((l = atomic_load(&p->live)) != 0) {
		const struct timespec ts = { 1, 0 };
		if (fx(&p->live, FUTEX_WAIT, l, &ts) && errno == ETIMEDOUT && ++w % 10 == 0)
			um_log("inproc: process %d: address space destroyed %u s ago, %u threads still in the kernel", p->pid, w, l);
	}
#ifdef UM_SYCPU
	const int pf = g_pf_say;
	uint64_t v[3] = { 0 };
	if (pf) {                                      /* what this address space cost in faults; cleaning is not in it */
		pf_read(p, v);
		um_log("inproc: @@PF %s minor %llu segv %llu kernel %llu", p->byclone ? "clone" : p->uses ? "reused" : "new", (unsigned long long)(v[0] - p->pf0[0]),
		       (unsigned long long)(v[1] - p->pf0[1]), (unsigned long long)(v[2] - p->pf0[2]));
	}
	if (!ru_try(p))
		ip_end(p);
#else
	if (!ru_try(p))
		ip_end(p);
#endif
}
static void ip_end(struct ipp *p)
{
	/* A new process registers itself under g_zlk (register_locked). um_ip_fork can give up on a clone before that, and a kill
	   then could leave a lock taken that all processes share. So: wait until it has registered (or is dead), and pass g_zlk
	   once, so that it is out of it; from there it holds no shared lock. It may wait for g_zlk itself, whose holder may wait
	   for this process: serve, as um_ip_fork does */
	const uint64_t t0 = um_now_ns();
	uint64_t nx = t0 + 10000000000ull;
	while (atomic_load(&p->used) != 2 && !dead(p)) {
		if (um_ip_self)
			um_ip_serve(um_ip_self);
		usleep(1000);
		if (um_now_ns() > nx) {
			um_log("inproc: process %d: to be ended, not registered after %llu s", p->pid, (unsigned long long)(um_now_ns() - t0) / 1000000000);
			nx += 10000000000ull;
		}
	}
	pthread_mutex_lock(&g_zlk);
	pthread_mutex_unlock(&g_zlk);
	/* and out of a trim: it gives up at its next step */
	atomic_store(&p->hstop, 1);
	if (atomic_load(&p->hbusy)) {
		const uint64_t t1 = um_now_ns();
		um_ip_bell(p);
		nx = t1 + 10000000000ull;
		while (atomic_load(&p->hbusy) && !dead(p)) {
			if (um_ip_self)
				um_ip_serve(um_ip_self);
			usleep(100);
			if (um_now_ns() > nx) {
				um_log("inproc: process %d: to be ended, its helper still trims after %llu s", p->pid, (unsigned long long)(um_now_ns() - t1) / 1000000000);
				nx += 10000000000ull;
			}
		}
		const uint64_t d = um_now_ns() - t1;
		uint64_t m = atomic_load(&st_hw_max);
		atomic_fetch_add(&st_hw, 1);
		atomic_fetch_add(&st_hw_ns, d);
		while (d > m && !atomic_compare_exchange_weak(&st_hw_max, &m, d))
			;
	}
	atomic_store(&p->gone, 1);
	struct pollfd f = { .fd = p->pidfd, .events = POLLIN };
	um_ip_lk_for = p;
	(void)UM_IP_LK(LK_EXIT, 0, kill(p->pid, SIGKILL) | poll(&f, 1, 5000));
	um_ip_lk_for = NULL;
	while (poll(&f, 1, -1) < 0 && errno == EINTR)
		;
	/* dead, so its mappings are gone: what it was asked for is served. announce() may sleep for it, with g_zlk held, and
	   nobody else would wake it before its 100 ms are over. One that asks after this finds gone set */
	atomic_store(&p->zdone, atomic_load(&p->zreq));
	fx(&p->zdone, FUTEX_WAKE, INT32_MAX, NULL);
	int own = (int)(p - g_p) + 1;
	atomic_compare_exchange_strong(&g_trim_own, &own, 0);     /* died in a trim, not by us */
	int st;
	while (waitpid(p->pid, &st, __WALL) < 0 && errno == EINTR)
		;
	pthread_mutex_lock(&g_zlk);
	if (atomic_load(&p->used) == 2)                /* else it died before it was counted */
		atomic_fetch_sub(&g_nlive, 1);
	proc_free(p);
	pthread_mutex_unlock(&g_zlk);
}

/* ------------------------------------------------ signals in a guest process */
void um_fault_entry(int sig, siginfo_t *si, void *uc);   /* crash.c */
/* a user access that only the key stopped */
void um_ip_stray(uint64_t addr, uint64_t pc)
{
	if (atomic_fetch_add(&st_pkf, 1) < 32)
		um_log("inproc: process %d: user code at %#llx touched kernel or host memory at %#llx: stopped by the protection key",
		       me()->pid, (unsigned long long)pc, (unsigned long long)addr);
}
/* hostops_b.h ucopy_range. Written once, before the first guest process */
static uint64_t g_uc_lo, g_uc_hi, g_uc_fix;
static _Atomic uint64_t st_uc;
void um_ip_ucopy_range(const void *lo, const void *hi, const void *fix)
{
	g_uc_lo = (uint64_t)(uintptr_t)lo;
	g_uc_fix = (uint64_t)(uintptr_t)fix;
	g_uc_hi = (uint64_t)(uintptr_t)hi;
}
void um_ip_sigc(int sig, siginfo_t *si, void *ucv, struct ipthr *h, uint32_t was)
{
#ifdef UM_SYCPU
	if (sig == SIGSEGV)
		atomic_fetch_add_explicit(&me()->sg_n, 1, memory_order_relaxed);
#endif
	const ucontext_t *uc = ucv;
	const uint64_t pc = ia_pc(si, uc, h);
	if (!was) {
		/* first the kernel's own faults: a user page this host can bring back (a trimmed table) is retried there */
		if ((sig == SIGSEGV || sig == SIGBUS) && pc - g_uc_lo < g_uc_hi - g_uc_lo && si->si_code > 0 &&
		    ((uint64_t)(uintptr_t)si->si_addr < UM_KWIN_BASE || (uint64_t)(uintptr_t)si->si_addr - IP_END < IA_TASK_TOP - IP_END)) {
			const int e = errno;
			if (!ip_hook(sig, si, ucv)) {
				ia_set_pc(ucv, g_uc_fix);
				atomic_fetch_add_explicit(&st_uc, 1, memory_order_relaxed);
			}
			errno = e;
			return;
		}
		if (sig == KICK_SIG)
			return;                      /* not in user code: the flag is seen before the next entry */
		uint64_t a[6] = { 0 };
		if (sig == SIGSYS && si->si_syscall == SYS_futex)
			ia_sys_args(si, uc, h, a);
		if (a[1] & FUTEX_PRIVATE_FLAG) {
			char m[240];
			const int l = snprintf(m, sizeof(m), "\nxnu-um: inproc: process %d: private futex op %d on host+%#llx (value %#llx) at host+%#llx: a lock that "
			                       "other processes share; stopping\n", me()->pid, (int)(a[1] & 127), (unsigned long long)a[0] - IP_HOST,
			                       (unsigned long long)a[2], (unsigned long long)pc - IP_HOST);
			(void)!write(2, m, (size_t)l);
			syscall(SYS_exit_group, 135);        /* um-ip-watch stops the VM */
		}
		const int e = errno;
		um_fault_entry(sig, si, ucv);
		errno = e;
		return;
	}
#ifdef UM_SYCPU
	if (sig == KICK_SIG)
		ia_hold(uc, h);
#endif
	h->sig = sig;
	h->early = 0;
	const int part = pc >= (uint64_t)(uintptr_t)um_ip_exit_lo && pc < (uint64_t)(uintptr_t)um_ip_exit_hi;
	if (part && sig == KICK_SIG) {
		h->early = 1;                        /* registers half loaded: the caller's copy is still the state */
		um_ip_leave(h, 1);
	}
	ia_regs_out(h, si, uc, part);
	h->si = *si;
	um_ip_leave(h, 0);
}

/* ------------------------------------------------ server side */
static void *srv_helper(void *a)
{
	(void)a;
	pthread_setname_np(pthread_self(), "um-ip-help");
	for (;;) {
		const uint32_t b = um_ip_bell_seq(&g_p[0]);
		um_ip_serve(&g_p[0]);
		um_ip_wait_bell(&g_p[0], b);
	}
	return NULL;
}

/* A native thread of launchd can be the one that halts the machine: um_host_exit then ends its guest process only, and
   the watcher ends the VM with the kernel's status (stored + 256; this data is shared with the guest processes). */
_Atomic int um_ip_exit_status;

#ifdef UM_SYCPU
static int g_wmin;                            /* test builds: XNU_UM_INPROC_FD0=1 brings the old test (>= 0) back */
#define WATCH_MIN g_wmin
#else
#define WATCH_MIN 0
#endif
static void *srv_watch(void *a)
{
	(void)a;
	pthread_setname_np(pthread_self(), "um-ip-watch");
	for (;;) {
		struct pollfd f[NIPP];
		int ix[NIPP], n = 0;
		static int pn[NIPP];
		static uint32_t gn[NIPP];
		for (int i = 1; i < atomic_load_explicit(&g_np, memory_order_acquire); i++) {
			const uint32_t g = atomic_load(&g_p[i].gen);
			/* > 0: a slot that is used for the first time has pidfd 0 (static data) until it is set up. Polled, that is our stdin,
			   which is readable: the VM was stopped for a process that did not exist yet. Descriptor 0 is taken, see um_ip_init */
			if (atomic_load(&g_p[i].used) && !atomic_load(&g_p[i].gone) && g_p[i].pidfd > WATCH_MIN) {
				ix[n] = i;
				gn[n] = g;
				pn[n] = g_p[i].pid;
				f[n++] = (struct pollfd){ .fd = g_p[i].pidfd, .events = POLLIN };
			}
		}
		if (poll(f, (nfds_t)n, 100) <= 0)
			continue;
		for (int k = 0; k < n; k++) {
			struct ipp *p = &g_p[ix[k]];
			/* a process that is ended on purpose has gone = 1 before it is killed, so ask that after dead(); a new generation:
			   the slot (and maybe the descriptor number) was reused meanwhile, and the old process ended on purpose */
			if ((f[k].revents & POLLIN) && atomic_load(&p->used) && dead(p) && !atomic_load(&p->gone) && atomic_load(&p->gen) == gn[k]) {
				const int es = atomic_load(&um_ip_exit_status);
				if (es)
					_exit(es & 0xff);
				/* how it ended, without reaping it. No answer: someone reaped it, so its end was under way */
				siginfo_t si;
				memset(&si, 0, sizeof(si));
				const long wr = syscall(SYS_waitid, P_PIDFD, f[k].fd, &si, WEXITED | WNOWAIT | WNOHANG | __WALL, NULL);
				char m[320], how[64];
				if (wr)
					snprintf(how, sizeof(how), "end unknown (waitid errno %d)", errno);
				else
					snprintf(how, sizeof(how), "%s %d", !si.si_pid ? "not a zombie:" : si.si_code == CLD_EXITED ? "exit code" : "signal", si.si_status);
				const int l = snprintf(m, sizeof(m), "\nxnu-um: inproc: guest process %d (slot %d use %u, now pid %d use %u, %u threads in the kernel) died, %s, "
				                       "while it had the kernel mapped: kernel state may be inconsistent, stopping the VM\n", pn[k], ix[k], gn[k],
				                       p->pid, atomic_load(&p->gen), atomic_load(&p->live), how);
				(void)!write(2, m, (size_t)l);
				_exit(134);
			}
		}
	}
	return NULL;
}

static uint64_t resident(uint64_t a, uint64_t n)
{
	unsigned char v[512];
	uint64_t r = 0;
	for (uint64_t e = a + n; a < e; a += sizeof(v) * IP_PG) {
		const uint64_t k = e - a < sizeof(v) * IP_PG ? (e - a + IP_PG - 1) / IP_PG : sizeof(v);
		if (!syscall(SYS_mincore, a, k * IP_PG, v))
			for (uint64_t i = 0; i < k; i++)
				r += v[i] & 1;
	}
	return r * 4;
}
/* in KiB; thread records and stacks come from the heap, so the heap's number contains theirs */
void um_ip_heap_stats(void);
static void mem_stats(void)
{
#ifdef UM_FAST
	um_ip_heap_stats();   /* ipsync.c: the shared heap exists only in the fast build */
#endif
	uint64_t n[2] = { 0, 0 }, k[2] = { 0, 0 };
	for (int i = 0; i < NTLS; i++) {
		const struct ipthr *h = __atomic_load_n(&um_ip_hs[i], __ATOMIC_ACQUIRE);
		if (i == UPG_ENTRY || !h || atomic_load(&g_tls_used[i]) != TS_USED)
			continue;
		const int x = __atomic_load_n(&h->tid, __ATOMIC_ACQUIRE) == 0;     /* exited, not yet reused */
		n[x]++;
		k[x] += resident((uint64_t)(uintptr_t)h, IA_ASZ) + resident((uint64_t)(uintptr_t)h->stk, SSZ + HSZ);
	}
	const uint64_t used = mallinfo2().arena;
	um_log("inproc: memory: %llu threads with %llu KiB of stacks and records, %llu exited ones still hold %llu KiB, %d free slots keep theirs; host heap %llu KiB "
	       "resident of %llu", (unsigned long long)n[0], (unsigned long long)k[0], (unsigned long long)n[1], (unsigned long long)k[1], atomic_load(&g_nwarm),
	       (unsigned long long)resident(IP_HEAP, used), (unsigned long long)used / 1024);
}

/* threads made by um_ip_thread that are gone: Linux cleared tid when they ended, or their record is free again. Counted from the records, since a thread
   that ends with its process runs no code for it. One whose process has ended but is not cleaned up yet can still count as alive */
uint64_t um_ip_threads_ended(void)
{
	const uint64_t made = atomic_load(&st_thr);
	uint64_t live = 0;
	for (int i = 0; i < NTLS; i++) {
		const struct ipthr *h = __atomic_load_n(&um_ip_hs[i], __ATOMIC_ACQUIRE);
		if (h && atomic_load(&g_tls_used[i]) == TS_USED && h->fn && __atomic_load_n(&h->tid, __ATOMIC_ACQUIRE) != 0)
			live++;
	}
	return made > live ? made - live : 0;
}

void um_ip_stats(void)
{
#ifdef UM_SYCPU
	sy_say();
	zw_say();
	um_pu_say();
	sg_say();
	um_log("inproc: waits for several at once: %llu, %llu rung together", (unsigned long long)atomic_load(&st_par), (unsigned long long)atomic_load(&st_par_n));
#endif
	mem_stats();
	if (!um_ip_on)
		return;
	hf_stats();
	ru_stats();
	fk_stats();
	zr_say();
	const uint64_t z = atomic_load(&st_zap), k = atomic_load(&st_kf), n = atomic_load(&st_made);
	unsigned un = 0, tk = 0;                      /* made ahead and not used: 1 at most; more would be leftovers */
	for (int i = 1; i < atomic_load_explicit(&g_np, memory_order_acquire); i++) {
		un += atomic_load(&g_p[i].used) == 2 && atomic_load(&g_p[i].go) == 1;
		tk += atomic_load(&g_p[i].used) != 0;
	}
	um_log("inproc: process slots taken %u of %u, made ahead and not used %u, refused %llu", tk, NIPP, un, (unsigned long long)atomic_load(&st_full));
	um_log("inproc: processes made %llu (avg %llu us) live %u, threads %llu; kernel faults %llu (avg %llu cycles), mailbox faults "
	       "%llu", (unsigned long long)n, (unsigned long long)(n ? atomic_load(&st_made_ns) / n / 1000 : 0), atomic_load(&g_nlive),
	       (unsigned long long)atomic_load(&st_thr), (unsigned long long)k,
	       (unsigned long long)(k ? atomic_load(&st_kf_ns) / k : 0), (unsigned long long)atomic_load(&st_mbx));
	um_log("inproc: kernel map changes %llu, of a valid entry %llu; announced %llu to %llu processes, avg %llu ns max %llu ns",
	       (unsigned long long)atomic_load(&st_kset), (unsigned long long)atomic_load(&st_khad), (unsigned long long)z,
	       (unsigned long long)atomic_load(&st_zap_procs), (unsigned long long)(z ? atomic_load(&st_zap_ns) / z : 0),
	       (unsigned long long)atomic_load(&st_zap_max));
	const uint64_t pr = atomic_load(&st_zap_procs), rn = atomic_load(&st_rdy_n);
	um_log("inproc: announcements skipped (mapped nowhere else) %llu; serving one takes %llu ns of the wait; clone %llu us, ready after "
	       "%llu us (%llu processes); user accesses stopped by the key %llu", (unsigned long long)atomic_load(&st_skip),
	       (unsigned long long)(pr ? atomic_load(&st_srv_ns) / pr : 0), (unsigned long long)(rn ? atomic_load(&st_cl_ns) / rn / 1000 : 0),
	       (unsigned long long)(rn ? atomic_load(&st_rdy_ns) / rn / 1000 : 0), (unsigned long long)rn,
	       (unsigned long long)atomic_load(&st_pkf));
	extern void um_skas_ip_stats(uint64_t o[9]);
	uint64_t o[9];
	um_skas_ip_stats(o);
	lk_stats();
	if (atomic_load(&st_fa_n)) {
		uint64_t pg = 0, kn = 0;
		for (int i = 1; i < atomic_load(&g_np); i++)
			pg += atomic_load(&g_p[i].kf_pages), kn += atomic_load(&g_p[i].kf_n);
		const uint64_t fn = atomic_load(&st_fa_n);
		um_log("iplk: kernel faults of guest processes %llu: 64 KiB block seen before %llu, 2 MiB block %llu; valid neighbours in 64 KiB avg %llu.%llu of 15; pages mapped by one fault %llu.%02llu\n",
		       (unsigned long long)fn, (unsigned long long)atomic_load(&st_fa_64k), (unsigned long long)atomic_load(&st_fa_2m),
		       (unsigned long long)(atomic_load(&st_fa_nb) / fn), (unsigned long long)(atomic_load(&st_fa_nb) * 10 / fn % 10),
		       (unsigned long long)(kn ? pg / kn : 0), (unsigned long long)(kn ? pg * 100 / kn % 100 : 0));
	}
	const uint64_t pn = atomic_load(&st_pre), kpn = atomic_load(&st_kp);
	um_log("inproc: waits for old mappings before the pmap lock %llu (avg %llu ns max %llu ns); announcements for changed rights %llu (avg %llu ns); announcements that waited out 100 ms %llu, with the answer there %llu\n",
	       (unsigned long long)pn, (unsigned long long)(pn ? atomic_load(&st_pre_ns) / pn : 0), (unsigned long long)atomic_load(&st_pre_max),
	       (unsigned long long)kpn, (unsigned long long)(kpn ? atomic_load(&st_kp_ns) / kpn : 0), (unsigned long long)atomic_load(&st_zto[0]), (unsigned long long)atomic_load(&st_zto[1]));
	const uint64_t ksn = atomic_load(&st_ks_n) ? atomic_load(&st_ks_n) : 1;
	um_log("inproc: kernel faults sampled %llu: avg %llu ns = own lock %llu + map %llu + rest; on the CPU %llu, asleep %llu (%llu faults), "
	       "preempted %llu (%llu faults); longest %llu us\n", (unsigned long long)atomic_load(&st_ks_n),
	       (unsigned long long)(atomic_load(&st_ks_ns) / ksn), (unsigned long long)(atomic_load(&st_ks_lk) / ksn),
	       (unsigned long long)(atomic_load(&st_ks_map) / ksn), (unsigned long long)(atomic_load(&st_ks_cpu) / ksn),
	       (unsigned long long)(atomic_load(&st_ks_slp) / ksn), (unsigned long long)atomic_load(&st_ks_nslp),
	       (unsigned long long)(atomic_load(&st_ks_pre) / ksn), (unsigned long long)atomic_load(&st_ks_npre),
	       (unsigned long long)(atomic_load(&st_ks_max) / 1000));
	um_log("inproc: user map calls in the process %llu (avg %llu cycles), through its helper %llu (avg %llu cycles), %llu operations; "
	       "events: page faults %llu, system calls %llu, by trampoline %llu, other %llu", (unsigned long long)o[0],
	       (unsigned long long)(o[0] ? o[1] / o[0] : 0), (unsigned long long)o[2], (unsigned long long)(o[2] ? o[3] / o[2] : 0),
	       (unsigned long long)o[4], (unsigned long long)o[5], (unsigned long long)o[6], (unsigned long long)o[8], (unsigned long long)o[7]);
	um_log("inproc: %llu of the processes were made ahead; hot set: %llu mappings made in the parent, all dropped %llu times, %llu were still mapped",
	       (unsigned long long)atomic_load(&st_spare), (unsigned long long)atomic_load(&st_hot), (unsigned long long)atomic_load(&st_hot_drop), (unsigned long long)atomic_load(&st_hot_had));
	extern void um_skas_ip_tstat(void);
	um_skas_ip_tstat();
	extern void um_skas_ip_down_stat(void);
	um_skas_ip_down_stat();
	const uint64_t ln = atomic_load(&st_light), lz = ln ? ln : 1;
	um_log("inproc: light trim: %llu replaces, > 1 ms %llu (CPU alone %llu), > 5 ms %llu (CPU alone %llu), most CPU in one %llu us; longest drop %llu us\n",
	       (unsigned long long)atomic_load(&st_light_n), (unsigned long long)atomic_load(&st_light_1ms), (unsigned long long)atomic_load(&st_light_c1ms),
	       (unsigned long long)atomic_load(&st_light_5ms), (unsigned long long)atomic_load(&st_light_c5ms),
	       (unsigned long long)(atomic_load(&st_light_cmax) / 1000), (unsigned long long)(atomic_load(&st_light_dmax) / 1000));
	um_log("inproc: light trims %llu of %llu looks, avg %llu us, longest lock %llu us, %llu KiB of tables given back each, failed calls %llu",
	       (unsigned long long)ln, (unsigned long long)atomic_load(&st_light_look), (unsigned long long)(atomic_load(&st_light_ns) / lz / 1000),
	       (unsigned long long)(atomic_load(&st_light_max) / 1000), (unsigned long long)(atomic_load(&st_light_kib) / lz), (unsigned long long)atomic_load(&st_light_err));
	char kb[400];
	int kl = 0;
	for (int i = 0; i < 1024 && kl < 360; i++)
		if (atomic_load(&st_kfr[i]) * 50 > k)
			kl += snprintf(kb + kl, sizeof(kb) - (size_t)kl, " %#llx: %llu", UM_KWIN_BASE + ((unsigned long long)i << 28), (unsigned long long)atomic_load(&st_kfr[i]));
	um_log("inproc: kernel faults of guest processes by 256 MiB, above 2%%:%s", kl ? kb : " none");
	if (atomic_load(&st_hw))
		um_log("inproc: processes ended while their helper trimmed: %llu, waited avg %llu us, longest %llu us", (unsigned long long)atomic_load(&st_hw),
		       (unsigned long long)(atomic_load(&st_hw_ns) / atomic_load(&st_hw) / 1000), (unsigned long long)(atomic_load(&st_hw_max) / 1000));
	const uint64_t tn = atomic_load(&st_trim);
	const uint64_t sn = atomic_load(&st_trim_steps), al = tn + atomic_load(&st_trim_cut) + atomic_load(&st_trim_busy);
	unsigned np = 0, pt = 0, pm = 0, nowst[4] = { 0 };
	for (int i = 1; i < atomic_load_explicit(&g_np, memory_order_acquire); i++)
		if (atomic_load(&g_p[i].used) == 2 && !atomic_load(&g_p[i].gone)) {
			np++;
			pt += g_p[i].n_trim;
			pm = g_p[i].n_trim > pm ? g_p[i].n_trim : pm;
			/* now: 0 without tables since its trim, 1 never trimmed and not idle long enough, 2 trimmed before and not idle long enough, 3 idle long enough,
			   held back only by the minimum time between two trims */
			const uint64_t nw = um_now_ns(), ta = g_p[i].t_act, tt = g_p[i].t_trim;
			const int idle = !atomic_load(&g_p[i].act) && !atomic_load(&g_p[i].ink) && ta && nw >= ta + g_trim_s * 1000000000ull;
			nowst[atomic_load(&g_p[i].trimmed) ? 0 : idle && tt && nw < tt + g_trim_min * 1000000000ull ? 3 : tt ? 2 : 1]++;
		}
	um_log("inproc: idle trims %llu, stopped by a wake %llu, by a busy lock %llu; avg %llu us of which CPU %llu us, waited for its turn %llu us; "
	       "%llu blocks each (%llu had several mappings); steps %llu avg %llu ns max %llu ns; failed calls %llu",
	       (unsigned long long)tn, (unsigned long long)atomic_load(&st_trim_cut), (unsigned long long)atomic_load(&st_trim_busy),
	       (unsigned long long)(al ? atomic_load(&st_trim_ns) / al / 1000 : 0), (unsigned long long)(al ? atomic_load(&st_trim_cpu) / al / 1000 : 0),
	       (unsigned long long)(al ? atomic_load(&st_trim_tok_ns) / al / 1000 : 0), (unsigned long long)(al ? atomic_load(&st_trim_maps) / al : 0),
	       (unsigned long long)(al ? atomic_load(&st_trim_shared) / al : 0), (unsigned long long)sn,
	       (unsigned long long)(sn ? atomic_load(&st_trim_step_ns) / sn : 0), (unsigned long long)atomic_load(&st_trim_step_max),
	       (unsigned long long)atomic_load(&st_trim_err));
	um_log("inproc: trim steps: most CPU in one %llu ns, most time off the CPU in one %llu ns; longer than 1 ms: %llu, of these mostly off the CPU %llu; held for a test %llu",
	       (unsigned long long)atomic_load(&st_step_cpu_max), (unsigned long long)atomic_load(&st_step_off_max), (unsigned long long)atomic_load(&st_step_long),
	       (unsigned long long)atomic_load(&st_step_long_off), (unsigned long long)atomic_load(&st_trim_held));
	const uint64_t wk = atomic_load(&st_wk) ? atomic_load(&st_wk) : 1;
	um_log("inproc: count of anonymous pages: %llu files opened, longest %llu us", (unsigned long long)atomic_load(&g_mf_n),
	       (unsigned long long)atomic_load(&g_mf_max) / 1000);
	um_log("inproc: wakes after a trim %llu; each: kernel faults in the first 20 ms %llu.%llu taking %llu us; mapped ahead %llu.%llu in %llu us (no record yet %llu)",
	       (unsigned long long)atomic_load(&st_wk), (unsigned long long)(atomic_load(&st_wk_kf) / wk), (unsigned long long)(atomic_load(&st_wk_kf) * 10 / wk % 10),
	       (unsigned long long)(atomic_load(&st_wk_kf_ns) / wk / 1000), (unsigned long long)(atomic_load(&st_warm) / wk), (unsigned long long)(atomic_load(&st_warm) * 10 / wk % 10),
	       (unsigned long long)(atomic_load(&st_warm_ns) / wk / 1000), (unsigned long long)atomic_load(&st_warm_none));
	const uint64_t tz = tn ? tn : 1;
	um_log("inproc: after a trim: page tables of the process %llu KiB; holes %llu each, kernel text mappings %llu each, faults that met one %llu; the whole mappings took %llu us",
	       (unsigned long long)(atomic_load(&st_trim_pte) / tz), (unsigned long long)(atomic_load(&st_trim_holes) / tz), (unsigned long long)(atomic_load(&st_trim_files) / tz), (unsigned long long)atomic_load(&st_hole_f),
	       (unsigned long long)(atomic_load(&st_trim_whole_ns) / tz / 1000));
	for (int o = 0; o < 2; o++) {
		const uint64_t a = atomic_load(&st_wo[o]) ? atomic_load(&st_wo[o]) : 1, b = atomic_load(&st_wo_n[o]) ? atomic_load(&st_wo_n[o]) : 1;
		um_log("inproc: wakes %s an own set %llu: kernel faults %llu, Linux page faults %llu (%llu counted)", o ? "with" : "without", (unsigned long long)atomic_load(&st_wo[o]),
		       (unsigned long long)(atomic_load(&st_wo_kf[o]) / a), (unsigned long long)(atomic_load(&st_wo_lf[o]) / b), (unsigned long long)atomic_load(&st_wo_n[o]));
	}
	um_log("inproc: own wake sets: %llu blocks of 2 MiB; pages in the fullest 4: %llu, 8: %llu, 16: %llu",
	       (unsigned long long)(atomic_load(&st_ws_blk) / tz), (unsigned long long)(atomic_load(&st_ws_b4) / tz), (unsigned long long)(atomic_load(&st_ws_b8) / tz),
	       (unsigned long long)(atomic_load(&st_ws_b16) / tz));
	um_log("inproc: wake sets mapped after a trim: %llu pages of its own, %llu needed by many, %llu us", (unsigned long long)(atomic_load(&st_ws_own) / tz),
	       (unsigned long long)(atomic_load(&st_ws_all) / tz), (unsigned long long)(atomic_load(&st_ws_ns) / tz / 1000));
	um_log("inproc: trims of the %u live processes: %u in all, most for one %u; not idle at the check: ran since %llu, in the kernel %llu", np, pt, pm,
	       (unsigned long long)atomic_load(&st_trim_act), (unsigned long long)atomic_load(&st_trim_ink));
	um_log("inproc: trim now (minimum %u s): trimmed %u, never trimmed %u, trimmed before and active %u, idle but held back by the minimum %u; wakes after a trim: during it %llu, "
	       "under 10 s %llu, under 30 s %llu, under 60 s %llu, later %llu", g_trim_min, nowst[0], nowst[1], nowst[2], nowst[3], (unsigned long long)atomic_load(&st_wk_age[0]),
	       (unsigned long long)atomic_load(&st_wk_age[1]), (unsigned long long)atomic_load(&st_wk_age[2]), (unsigned long long)atomic_load(&st_wk_age[3]),
	       (unsigned long long)atomic_load(&st_wk_age[4]));
	um_log("inproc: parked threads: wakes found by the host's re-check %llu, wakes dropped on purpose %llu",
	       (unsigned long long)atomic_load(&um_ip_late), (unsigned long long)atomic_load(&um_ip_lost));
	const uint64_t w = atomic_load(&st_lzw);
	um_log("inproc: lazy unmaps %llu; maps of a once unmapped address %llu, waited %llu (avg %llu ns max %llu ns), of these for a helper %llu; "
	       "table full %llu, served at kernel entry %llu, whole window dropped %llu (with other threads in or entering %llu); entries that waited for a trim step %llu, longest %llu ns; far-behind checks %llu, forced %llu, longest %llu ns; mapped in place %llu; too large to trim %llu; faults with the map lock held %llu",
	       (unsigned long long)atomic_load(&g_lzseq), (unsigned long long)atomic_load(&st_lzchk), (unsigned long long)w,
	       (unsigned long long)(w ? atomic_load(&st_lzw_ns) / w : 0), (unsigned long long)atomic_load(&st_lzw_max),
	       (unsigned long long)atomic_load(&st_lzspin), (unsigned long long)atomic_load(&st_lzfull),
	       (unsigned long long)atomic_load(&st_lzin), (unsigned long long)atomic_load(&st_lzall), (unsigned long long)atomic_load(&st_lzallin), (unsigned long long)atomic_load(&st_inw),
	       (unsigned long long)atomic_load(&st_inw_max), (unsigned long long)atomic_load(&st_lzf), (unsigned long long)atomic_load(&st_lzf_must),
	       (unsigned long long)atomic_load(&st_lzf_max), (unsigned long long)atomic_load(&st_ktmp_no), (unsigned long long)atomic_load(&st_trim_big),
	       (unsigned long long)atomic_load(&st_nest));
}
static void *stat_thread(void *a)
{
	for (;;) {
		sleep((unsigned)(uintptr_t)a);
		um_ip_stats();
	}
	return NULL;
}

void um_ip_init(void)
{
	if (!um_ip_on)
		return;
	static const char w[] =
		"xnu-um: WARNING: in-process mode is on (XNU_UM_INPROC=1). Programs that run in it share their address space with\n"
		"xnu-um: WARNING: the guest kernel and this host program: isolation is WEAK. Development use only, trusted code only.\n";
	(void)!write(2, w, sizeof(w) - 1);
	if (mmap((void *)IP_KTAB, IP_KTABSZ, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0) !=
	    (void *)IP_KTAB)
		um_host_abort("inproc: cannot map the kernel mapping table");
	if (ia_check())
		um_host_abort("inproc: this host cannot run it");
	tls_init();
	if (!g_tid_off || !g_tls_sz)
		um_host_abort("inproc: unknown thread control block layout");
	g_p[0].pid = getpid();
	g_p[0].pidfd = -1;
	if (fcntl(0, F_GETFD) < 0)
		(void)!open("/dev/null", O_RDONLY);        /* no pidfd may be descriptor 0 */
#ifdef UM_SYCPU
	g_wmin = getenv("XNU_UM_INPROC_FD0") ? -1 : 0;
#endif
	atomic_store(&g_p[0].used, 2);
	um_add_fault_hook(ip_hook);
	const char *pe = getenv("XNU_UM_INPROC_PARENT"), *ke = getenv("XNU_UM_INPROC_PKU");
	g_par.off = pe && *pe == '0';
	const char *le = getenv("XNU_UM_INPROC_LAZY");
	g_lazy = !(le && *le == '0');
	const char *zpe = getenv("XNU_UM_INPROC_PAR");
	g_wpar = zpe && *zpe == '1';
#ifdef UM_SYCPU
	const char *rwa = getenv("XNU_UM_INPROC_RW");
	g_rw_at = rwa ? strtoull(rwa, NULL, 16) : 0;
#endif
	const char *he = getenv("XNU_UM_INPROC_HOT");
	g_hot_on = !(he && *he == '0');
	const char *hm = getenv("XNU_UM_INPROC_HOTMAX");
	if (hm && atoi(hm) > 0)
		g_hot_max = (uint32_t)atoi(hm);
	const char *ru = getenv("XNU_UM_INPROC_REUSE_USES");
	if (ru && atoi(ru) > 0)
		g_ru_uses = (uint32_t)atoi(ru);
#ifdef UM_SYCPU
	ru = getenv("XNU_UM_INPROC_REUSE_BAD");
	g_ru_bad = ru ? atoi(ru) : 0;
	g_ru_say = getenv("XNU_UM_INPROC_REUSE_SAY") != NULL;
	g_pf_say = getenv("XNU_UM_INPROC_PFSAY") != NULL;
	ru = getenv("XNU_UM_INPROC_FORK_BAD");
	g_fk_bad = ru ? atoi(ru) : 0;
#endif
	const char *se = getenv("XNU_UM_INPROC_SPARE");
	g_spare_on = !(se && *se == '0');
	const char *tr = getenv("XNU_UM_INPROC_TRIM");
	g_trim_s = tr ? (uint32_t)atoi(tr) : 10;
#ifdef UM_SYCPU /* test knobs only: they lose pages or wakes on purpose */
	um_ip_lose = (tr = getenv("XNU_UM_INPROC_LOSE")) ? (uint32_t)atoi(tr) : 0;
	um_ip_nocheck = (tr = getenv("XNU_UM_INPROC_NOCHECK")) != NULL && *tr == '1';
#endif
	g_trim_min = (tr = getenv("XNU_UM_INPROC_TRIM_MIN")) ? (uint32_t)atoi(tr) : 60;
	um_ip_lk_on = (tr = getenv("XNU_UM_INPROC_LK")) != NULL && *tr == '1';
	const char *ld = getenv("XNU_UM_INPROC_LIGHT_DROP");
	if (ld) {
		const uint32_t m = (uint32_t)atoi(ld);
		g_light_drop = m & (m - 1) || m > 1024 ? 64 : m;
	}
	if ((tr = getenv("XNU_UM_INPROC_LIGHT"))) {
		g_light_ms = (uint32_t)atoi(tr);
		if ((tr = strchr(tr, ',')))
			g_light_kib = (uint32_t)atoi(tr + 1);
	}
	g_trim_old = (tr = getenv("XNU_UM_INPROC_TRIM_OLD")) != NULL && *tr == '1';
#ifdef UM_SYCPU /* test knobs only: they lose pages or wakes on purpose */
	g_trim_force = (tr = getenv("XNU_UM_INPROC_TRIM_FORCE")) ? (uint32_t)atoi(tr) : 0;      /* tests: every N ms */
	g_trim_hold = (tr = getenv("XNU_UM_INPROC_TRIM_HOLD")) ? (uint32_t)atoi(tr) : 0;        /* tests: ms, in the 20th step */
	g_trim_hold_free = (tr = getenv("XNU_UM_INPROC_TRIM_HOLD_FREE")) != NULL && *tr == '1'; /* ... or after it, without the lock */
#endif
	g_trim_multi = (tr = getenv("XNU_UM_INPROC_TRIM_MULTI")) == NULL || *tr != '0';
	g_warm = (tr = getenv("XNU_UM_INPROC_WARM")) ? (uint32_t)atoi(tr) : 2;
#ifdef UM_SYCPU /* test knobs only: they lose pages or wakes on purpose */
	g_trim_bad = (tr = getenv("XNU_UM_INPROC_TRIM_BAD")) ? (uint32_t)atoi(tr) : 0;          /* tests: lose pages on purpose */
#endif
	const char *te = getenv("XNU_UM_INPROC_TRF");
	for (g_trf_n = 0; te && *te && g_trf_n < 8; te = strchr(te, ',') ? strchr(te, ',') + 1 : "")
		g_trf[g_trf_n++] = (uint32_t)atoi(te);
	if (!g_trf_n) {
		const char *rw = getenv("XNU_UM_INPROC_SYSRW");
		g_trf_n = 1;
		g_trf[0] = rw && *rw == '1' ? 3 : 0;
	}
	um_ip_pk = ke && *ke == '0' ? -1 : ia_key_alloc();
	um_log("inproc: protection keys %s", um_ip_pk > 0 ? "on: a stray user access to kernel or host memory faults"
	       : "OFF: user code can overwrite the kernel by mistake");
	pthread_t t;
	const char *s = getenv("XNU_UM_INPROC_STATS");
	if (pthread_create(&t, NULL, srv_helper, NULL) || pthread_create(&t, NULL, srv_watch, NULL) ||
	    (s && atoi(s) > 0 && pthread_create(&t, NULL, stat_thread, (void *)(uintptr_t)atoi(s))))
		um_host_abort("inproc: cannot start helper threads");
}
