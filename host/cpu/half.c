/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Shape B: kernel threads on host threads of their own, which are not vCPUs ("halves"), and what such a thread uses.
 * For systems with signal stacks. */
#define _GNU_SOURCE
#include "cpu_int.h"
#include "loader.h"
#include "runtime_int.h"
#include "um_skas.h"
#include <os.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#ifdef UM_SKAS_HOSTED
void UM_HCALL um_thread_use(uint64_t u[4])
{
	struct rusage r;
	memset(&r, 0, sizeof(r));
	(void)getrusage(RUSAGE_THREAD, &r);
	u[0] = ((uint64_t)r.ru_utime.tv_sec + (uint64_t)r.ru_stime.tv_sec) * 1000000000ull +
	       ((uint64_t)r.ru_utime.tv_usec + (uint64_t)r.ru_stime.tv_usec) * 1000ull;
	u[1] = (uint64_t)r.ru_nvcsw;
	u[2] = (uint64_t)r.ru_nivcsw;
	u[3] = (uint64_t)r.ru_majflt;
}
#endif

/* memory of the halves: regions 0 pthread stack, 1 own sigaltstack, 2 interposer's sigaltstack, 3 host stack */
#define ALTSTACK_SIZE (128 * 1024)
#define KBM_N 256
#define KBM_R 4
struct kbm { _Atomic int live; uint64_t lo[KBM_R], len[KBM_R]; };
static struct kbm g_kbm[KBM_N];
static _Atomic uint64_t g_kbm_ex, g_kbm_ex_res[KBM_R], g_kbm_ex_max, g_kbm_ovf;
static uint64_t kbm_res(uint64_t lo, uint64_t len)
{
	unsigned char v[256];   /* 1 MiB of 4 KiB pages per mincore call */
	long pg = sysconf(_SC_PAGESIZE);
	uint64_t a = lo & ~(uint64_t)(pg - 1), e = lo + len, n = 0;
	while (a < e) {
		uint64_t l = e - a < (uint64_t)pg * sizeof(v) ? e - a : (uint64_t)pg * sizeof(v);
		if (mincore((void *)(uintptr_t)a, l, v))
			break;
		for (uint64_t i = 0; i < (l + pg - 1) / pg; i++)
			n += v[i] & 1;
		a += l;
	}
	return n * (uint64_t)pg;
}
static int kbm_add(const uint64_t lo[KBM_R], const uint64_t len[KBM_R])
{
	for (int i = 0; i < KBM_N; i++) {
		int z = 0;
		if (atomic_load(&g_kbm[i].live) == 0 && atomic_compare_exchange_strong(&g_kbm[i].live, &z, 2)) {
			memcpy(g_kbm[i].lo, lo, sizeof(g_kbm[i].lo));
			memcpy(g_kbm[i].len, len, sizeof(g_kbm[i].len));
			atomic_store(&g_kbm[i].live, 1);
			return i;
		}
	}
	atomic_fetch_add(&g_kbm_ovf, 1);
	return -1;
}
static void kbm_exit(int i)
{
	if (i < 0)
		return;
	uint64_t t = 0;
	for (int r = 0; r < KBM_R; r++) {
		uint64_t x = g_kbm[i].len[r] ? kbm_res(g_kbm[i].lo[r], g_kbm[i].len[r]) : 0;
		atomic_fetch_add(&g_kbm_ex_res[r], x);
		t += x;
	}
	uint64_t m = atomic_load(&g_kbm_ex_max);
	while (t > m && !atomic_compare_exchange_weak(&g_kbm_ex_max, &m, t))
		;
	atomic_fetch_add(&g_kbm_ex, 1);
	atomic_store(&g_kbm[i].live, 0);
}
void um_kb_mem_stats(void)
{
	uint64_t n = 0, res[KBM_R] = { 0 }, vir[KBM_R] = { 0 }, mx = 0;
	for (int i = 0; i < KBM_N; i++) {
		if (atomic_load(&g_kbm[i].live) != 1)
			continue;
		uint64_t t = 0;
		for (int r = 0; r < KBM_R; r++) {
			uint64_t x = g_kbm[i].len[r] ? kbm_res(g_kbm[i].lo[r], g_kbm[i].len[r]) : 0;
			res[r] += x;
			vir[r] += g_kbm[i].len[r];
			t += x;
		}
		mx = t > mx ? t : mx;
		n++;
	}
	uint64_t ex = atomic_load(&g_kbm_ex);
	if (!n && !ex)
		return;
	um_log("shape B: half memory: live %llu halves, resident KiB pthread stack %llu altstack %llu interposer altstack %llu "
	       "host stack %llu (max %llu per half; mapped KiB %llu %llu %llu %llu)", (unsigned long long)n,
	       (unsigned long long)(res[0] >> 10), (unsigned long long)(res[1] >> 10), (unsigned long long)(res[2] >> 10),
	       (unsigned long long)(res[3] >> 10), (unsigned long long)(mx >> 10), (unsigned long long)(vir[0] >> 10),
	       (unsigned long long)(vir[1] >> 10), (unsigned long long)(vir[2] >> 10), (unsigned long long)(vir[3] >> 10));
	um_log("shape B: half memory: exited %llu halves, resident KiB at exit pthread stack %llu altstack %llu interposer "
	       "altstack %llu host stack %llu (max %llu per half), untracked %llu", (unsigned long long)ex,
	       (unsigned long long)(atomic_load(&g_kbm_ex_res[0]) >> 10), (unsigned long long)(atomic_load(&g_kbm_ex_res[1]) >> 10),
	       (unsigned long long)(atomic_load(&g_kbm_ex_res[2]) >> 10), (unsigned long long)(atomic_load(&g_kbm_ex_res[3]) >> 10),
	       (unsigned long long)(atomic_load(&g_kbm_ex_max) >> 10), (unsigned long long)atomic_load(&g_kbm_ovf));
}
struct kb_start { void (UM_HCALL *fn)(void *); void *arg; };

static void *kb_thread_main(void *a)
{
	struct kb_start st = *(struct kb_start *)a;
	free(a);
	/* created from a vCPU thread: not an interrupt target (the vCPU IRQ / iret signals stay blocked here) */
	os_take_kicks(false);
	stack_t ss, prev = { .ss_flags = SS_DISABLE };
	sigaltstack(NULL, &prev);
	ss.ss_sp = mmap(NULL, ALTSTACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ss.ss_size = ALTSTACK_SIZE;
	ss.ss_flags = 0;
	if (ss.ss_sp == MAP_FAILED || sigaltstack(&ss, NULL))
		um_host_abort("kernel half: sigaltstack failed");
	um_hstack_thread_init(); /* the kernel thread calls hostops from its 16 KiB kernel stack, as on a vCPU */
	uint64_t mlo[KBM_R] = { 0 }, mlen[KBM_R] = { 0 }, hlo, htop;
	pthread_attr_t ma;
	void *sa;
	size_t sz;
	if (!pthread_getattr_np(pthread_self(), &ma)) {
		if (!pthread_attr_getstack(&ma, &sa, &sz))
			mlo[0] = (uint64_t)(uintptr_t)sa, mlen[0] = sz;
		pthread_attr_destroy(&ma);
	}
	mlo[1] = (uint64_t)(uintptr_t)ss.ss_sp, mlen[1] = ALTSTACK_SIZE;
	if (!(prev.ss_flags & SS_DISABLE))
		mlo[2] = (uint64_t)(uintptr_t)prev.ss_sp, mlen[2] = prev.ss_size;
	um_hstack_bounds(&hlo, &htop);
	mlo[3] = hlo, mlen[3] = htop - hlo;
	int mi = kbm_add(mlo, mlen);
	st.fn(st.arg);
	kbm_exit(mi);
	/* the kernel thread terminated or moved to a vCPU; this thread holds no slot */
	um_hstack_thread_fini();
	stack_t off = { .ss_flags = SS_DISABLE };
	if (!sigaltstack(&off, NULL))
		munmap(ss.ss_sp, ALTSTACK_SIZE);
	atomic_fetch_add_explicit(&um_kb_exits, 1, memory_order_relaxed);
	return NULL;
}

int UM_HCALL um_kb_thread_create(void (UM_HCALL *fn)(void *), void *arg)
{
	struct kb_start *st = malloc(sizeof(*st));
	if (!st)
		return ENOMEM;
	st->fn = kernel_fn(fn);
	st->arg = arg;
	pthread_t t;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 64 * 1024);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	int rc = pthread_create(&t, &at, kb_thread_main, st);
	pthread_attr_destroy(&at);
	if (rc) {
		free(st);
		return rc;
	}
	pthread_setname_np(t, "um-kb");
	atomic_fetch_add_explicit(&um_kb_threads, 1, memory_order_relaxed);
	return 0;
}
