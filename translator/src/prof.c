/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Measuring, off unless asked for. -P: where the main thread's processor time goes; a second thread looks every 2 ms at which instruction it is
 * and gives that place the user and system time used since the last look. -M: what becomes of the pages of large ranges the program makes
 * read-only. -W: what the memory is made of at the end, by kind and the largest ranges. All only read; the program's calls and memory stay as they are. */
#define _GNU_SOURCE
#include "run.h"

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach_init.h>
#include <mach/task_info.h>
#include <mach/thread_info.h>
#include <mach/thread_status.h>
#include <mach/vm_region.h>
#include <sys/resource.h>
/* As in host_darwin.c: declared here, same order as in XNU's task.defs, thread_act.defs and mach_vm.defs. */
kern_return_t task_info(task_name_t task, task_flavor_t flavor, task_info_t out, mach_msg_type_number_t *count);
kern_return_t thread_info(thread_inspect_t thread, thread_flavor_t flavor, thread_info_t out, mach_msg_type_number_t *count);
kern_return_t thread_get_state(thread_read_t thread, thread_state_flavor_t flavor, thread_state_t out, mach_msg_type_number_t *count);
kern_return_t task_threads(task_inspect_t task, thread_act_array_t *list, mach_msg_type_number_t *n);
kern_return_t mach_port_deallocate(ipc_space_t task, mach_port_name_t name);
kern_return_t mach_vm_deallocate(vm_map_t map, mach_vm_address_t addr, mach_vm_size_t size);
kern_return_t mach_vm_region_recurse(vm_map_read_t map, mach_vm_address_t *addr, mach_vm_size_t *size, natural_t *depth, vm_region_recurse_info_t info,
	mach_msg_type_number_t *count);
kern_return_t mach_vm_page_range_query(vm_map_t map, mach_vm_offset_t addr, mach_vm_size_t size, mach_vm_address_t out, mach_vm_size_t *count);
#else
#include <ucontext.h>
#endif

typedef unsigned long long ull;
bool g_prof, g_memcheck;

struct used { uint64_t us, sys; };		/* microseconds */
static pthread_t g_main;
static uint64_t g_t0;
static pid_t g_pid;
static struct used g_u0;

static struct used used(void)			/* of the main thread; after its end what it was at the start of measuring */
{
	struct used u = g_u0;
#ifdef __APPLE__
	thread_extended_info_data_t i;
	mach_msg_type_number_t n = THREAD_EXTENDED_INFO_COUNT;
	if (thread_info(pthread_mach_thread_np(g_main), THREAD_EXTENDED_INFO, (thread_info_t)&i, &n) == KERN_SUCCESS)
		u = (struct used){ i.pth_user_time / 1000, i.pth_system_time / 1000 };
#else
	clockid_t c;
	struct timespec t;
	if (!pthread_getcpuclockid(g_main, &c) && !clock_gettime(c, &t))	/* user and system together */
		u.us = (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
#endif
	return u;
}

static uint64_t micros(void) { return host_counter() / (host_counter_hz() / 1000000); }

#ifdef __APPLE__
static uint64_t where(void)
{
	x86_thread_state64_t s;
	mach_msg_type_number_t n = x86_THREAD_STATE64_COUNT;
	return thread_get_state(pthread_mach_thread_np(g_main), x86_THREAD_STATE64, (thread_state_t)&s, &n) == KERN_SUCCESS ? s.__rip : 0;
}
#else
static _Atomic uint64_t g_rip;
static void on_prof(int s, siginfo_t *i, void *u)
{
	(void)s, (void)i;
	g_rip = (uint64_t)((ucontext_t *)u)->uc_mcontext.gregs[REG_RIP];
}
static uint64_t where(void)
{
	g_rip = 0;
	pthread_kill(g_main, SIGPROF);
	for (int i = 0; i < 1000 && !g_rip; i++)
		usleep(5);
	return g_rip;
}
#endif

/* ---- samples ---- */

#define NSAMPLE 16384
static struct sample { uint64_t rip, us, sys; } g_s[NSAMPLE];
static uint32_t g_ns, g_lost, g_blind;
static _Atomic bool g_stop;
static pthread_t g_sampler;

static void *sampler(void *arg)
{
	struct used a = used();
	(void)arg;
	while (!g_stop) {
		usleep(2000);
		uint64_t rip = where();
		struct used b = used();
		if (b.us < a.us || b.sys < a.sys || (b.us == a.us && b.sys == a.sys))	/* less: the main thread is gone */
			continue;
		g_blind += !rip;
		if (g_ns < NSAMPLE)
			g_s[g_ns++] = (struct sample){ rip, b.us - a.us, b.sys - a.sys };
		else
			g_lost++;
		a = b;
	}
	return NULL;
}

/* ---- calls and footprint ---- */

#define NCALL 768
static struct { uint64_t n, wall, us, sys; } g_call[NCALL];	/* 0..127: Mach traps, then the Unix calls */
static struct { uint64_t t; struct used u; uint64_t a[8]; int nr; } g_now;
static uint64_t g_ncalls;

#ifdef __APPLE__
static int64_t g_foot;
static bool vm(task_vm_info_data_t *v)
{
	mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
	return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)v, &n) == KERN_SUCCESS;
}
#endif

static void line(const char *what, int nr)
{
	struct used u = used();
	say("prof: %s, call %llu (%d): %llu ms, user %llu ms, system %llu ms", what, (ull)g_ncalls, nr, (ull)(micros() - g_t0) / 1000,
		(ull)(u.us - g_u0.us) / 1000, (ull)(u.sys - g_u0.sys) / 1000);
#ifdef __APPLE__
	task_vm_info_data_t v;
	struct rusage r;
	getrusage(RUSAGE_SELF, &r);
	if (vm(&v))
		say("prof:   footprint %llu KiB (peak %lld), resident %llu, internal %llu, external %llu, compressed %llu, reusable %llu; faults %ld, reads %ld",
			(ull)v.phys_footprint >> 10, (long long)v.ledger_phys_footprint_peak >> 10, (ull)v.resident_size >> 10, (ull)v.internal >> 10,
			(ull)v.external >> 10, (ull)v.compressed >> 10, (ull)v.reusable >> 10, r.ru_minflt, r.ru_majflt);
#endif
}

/* ---- -W ---- */

#ifdef __APPLE__
struct kind { uint64_t at, size, n; uint32_t tag, mode, file, prot; uint64_t in, dirty, out; };	/* pages: present, written, compressed */
static void one_kind(const char *what, const struct kind *k)
{
	say("memory: %s %#llx tag %u mode %u file %u prot %u: %llu ranges, %llu KiB; present %llu, written %llu, compressed %llu KiB", what, (ull)k->at, k->tag, k->mode, k->file,
		k->prot, (ull)k->n, (ull)k->size >> 10, (ull)k->in * 4, (ull)k->dirty * 4, (ull)k->out * 4);
}

void prof_kinds(void)
{
	static struct kind all[256], top[24];		/* by tag, share mode, file or not, rights; and the ranges with most written pages */
	uint32_t n = 0, lost = 0;
	natural_t depth = 0;
	task_vm_info_data_t v;
	if (vm(&v))
		say("memory: footprint %llu KiB (peak %lld), resident %llu, internal %llu, external %llu, compressed %llu, reusable %llu", (ull)v.phys_footprint >> 10,
			(long long)v.ledger_phys_footprint_peak >> 10, (ull)v.resident_size >> 10, (ull)v.internal >> 10, (ull)v.external >> 10, (ull)v.compressed >> 10, (ull)v.reusable >> 10);
	for (mach_vm_address_t a = 0;;) {
		mach_vm_size_t size = 0;
		vm_region_submap_info_data_64_t i;
		mach_msg_type_number_t c = VM_REGION_SUBMAP_INFO_COUNT_64;
		if (mach_vm_region_recurse(mach_task_self(), &a, &size, &depth, (vm_region_recurse_info_t)&i, &c) != KERN_SUCCESS)
			break;
		if (i.is_submap) {
			depth++;
			continue;
		}
		struct kind k = { a, size, 1, i.user_tag, i.share_mode, i.external_pager, (uint32_t)i.protection, i.pages_resident, i.pages_dirtied, i.pages_swapped_out };
		a += size;
		uint32_t j = 0;
		while (j < n && (all[j].tag != k.tag || all[j].mode != k.mode || all[j].file != k.file || all[j].prot != k.prot))
			j++;
		if (j == 256) {
			lost++;
			continue;
		}
		if (j == n)
			all[n++] = (struct kind){ 0, 0, 0, k.tag, k.mode, k.file, k.prot, 0, 0, 0 };
		all[j].size += k.size, all[j].n++, all[j].in += k.in, all[j].dirty += k.dirty, all[j].out += k.out;
		uint32_t least = 0;
		for (uint32_t t = 1; t < 24; t++)
			if (top[t].dirty + top[t].out < top[least].dirty + top[least].out)
				least = t;
		if (k.dirty + k.out > top[least].dirty + top[least].out)
			top[least] = k;
	}
	for (uint32_t j = 0; j < n; j++)
		if (all[j].in + all[j].out)
			one_kind("kind", &all[j]);
	for (uint32_t t = 0; t < 24; t++)
		if (top[t].n)
			one_kind("range", &top[t]);
	if (lost)
		say("memory: %u ranges of further kinds left out", lost);
}
#else
void prof_kinds(void) { }
#endif

/* ---- -M ---- */

static struct range { uint64_t at, len, *sum; } g_r[32];	/* one sum for each 4 KiB page */
static int g_nr;

static uint64_t sum(uint64_t at, uint64_t len)
{
	const volatile uint64_t *p = (const volatile uint64_t *)at;
	uint64_t h = len;
	for (uint64_t i = 0; i < len / 8; i++) {
		h = (h ^ p[i]) * 0x9e3779b97f4a7c15ull;
		h ^= h >> 32;
	}
	return h;
}

static void pages(const struct range *r, const char *when)
{
#ifdef __APPLE__
	static int d[4096];
	uint64_t present = 0, dirty = 0, copied = 0, out = 0, external = 0;
	for (uint64_t o = 0; o < r->len;) {
		mach_vm_size_t n = (r->len - o) / 4096;
		if (n > 4096)
			n = 4096;
		const uint64_t asked = n * 4096;
		kern_return_t k = mach_vm_page_range_query(mach_task_self(), r->at + o, asked, (mach_vm_address_t)d, &n);
		if (k != KERN_SUCCESS || !n) {
			say("prof:   %s: no page facts for %#llx: error %d", when, (ull)(r->at + o), k);
			return;
		}
		for (uint64_t i = 0; i < n; i++) {
			present += d[i] & 1;
			dirty += d[i] >> 3 & 1;
			out += d[i] >> 4 & 1;
			copied += d[i] >> 5 & 1;
			external += d[i] >> 7 & 1;
		}
		o += n * 4096;
	}
	say("prof:   %s: %#llx, %llu pages: present %llu, dirty %llu, copied %llu, file's own %llu, paged out %llu", when, (ull)r->at,
		(ull)r->len / 4096, (ull)present, (ull)dirty, (ull)copied, (ull)external, (ull)out);
#else
	(void)r, (void)when;
#endif
}

static void protected(uint64_t at, uint64_t len, int prot)
{
	len = GROUND(len);
	if (prot != 1 || len < 1 << 20)
		return;
	for (int i = 0; i < g_nr; i++)
		if (g_r[i].at == at && g_r[i].len == len)
			return;
	if (g_nr == 32)
		return;
	struct range *r = &g_r[g_nr++];
	*r = (struct range){ at, len, malloc(len / 4096 * 8) };
	pages(r, "just made read-only");
	if (!r->sum)
		quit("prof: no memory");
	for (uint64_t i = 0; i < len / 4096; i++)
		r->sum[i] = sum(at + i * 4096, 4096);
	line("range made read-only by", g_now.nr);
}

/* ---- called from run.c ---- */

/* pthread_join comes back before XNU has taken the thread off the task's count (f6: message 8000 was refused for it). */
static void wait_alone(void)
{
#ifdef __APPLE__
	for (int i = 0; i < 1000; i++) {
		thread_act_array_t l;
		mach_msg_type_number_t n;
		if (task_threads(mach_task_self(), &l, &n) != KERN_SUCCESS)
			return;
		for (mach_msg_type_number_t k = 0; k < n; k++)
			mach_port_deallocate(mach_task_self(), l[k]);
		mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)l, n * sizeof *l);
		if (n == 1)
			return;
		usleep(1000);
	}
#endif
}

static void sampling(bool on)
{
	static bool is;
	if (on == is)
		return;
	is = on;
	if (!on) {
		g_stop = true;
		pthread_join(g_sampler, NULL);
		return;
	}
	g_stop = false;
	sigset_t all, old;
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);	/* the program's signals never go to the sampler */
	if (pthread_create(&g_sampler, NULL, sampler, NULL))
		quit("prof: no thread");
	pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static bool g_paused;

void prof_before(const uint64_t *x)
{
	/* task_restartable_ranges_register, Mach message 8000: XNU refuses it when the process has a second thread. The time of this one call is not sampled. */
	if (g_prof && (int)x[16] == -47 && x[4] >> 32 == 8000) {
		sampling(false);
		wait_alone();	/* a program with more threads of its own: after a second the kernel says no, as it should */
		g_paused = true;
	}
	g_now.nr = (int)x[16];
	memcpy(g_now.a, x, sizeof g_now.a);
	g_now.t = micros();
	if (g_prof)
		g_now.u = used();
}

void prof_after(void)
{
	const int nr = g_now.nr, i = nr < 0 ? (nr > -128 ? -nr : 0) : nr < NCALL - 128 ? nr + 128 : 0;
	g_ncalls++;
	if (g_paused) {
		g_paused = false;
		sampling(true);
	}
	if (g_prof) {
		struct used u = used();
		g_call[i].n++;
		g_call[i].wall += micros() - g_now.t;
		if (u.us >= g_now.u.us && u.sys >= g_now.u.sys) {
			g_call[i].us += u.us - g_now.u.us;
			g_call[i].sys += u.sys - g_now.u.sys;
		}
	}
#ifdef __APPLE__
	task_vm_info_data_t v;
	if (vm(&v)) {
		int64_t f = (int64_t)v.phys_footprint, d = f - g_foot;
		if (d > 8 << 20 || d < -(8 << 20)) {
			line(d > 0 ? "footprint grew before the end of" : "footprint shrank before the end of", nr);
			say("prof:   its arguments %#llx %#llx %#llx %#llx %#llx", (ull)g_now.a[0], (ull)g_now.a[1], (ull)g_now.a[2], (ull)g_now.a[3], (ull)g_now.a[4]);
			g_foot = f;
			if (d < 0)
				for (int k = 0; k < g_nr; k++)
					pages(&g_r[k], "after the footprint shrank");
		}
	}
#endif
	if (g_memcheck && nr == 74)
		protected(g_now.a[0], g_now.a[1], (int)g_now.a[2]);
	else if (g_memcheck && nr == -14 && !g_now.a[3])	/* mach_vm_protect: task, address, size, set maximum, protection */
		protected(g_now.a[1], g_now.a[2], (int)g_now.a[4]);
}

void prof_start(void)
{
	g_main = pthread_self();
	g_pid = getpid();
	g_t0 = micros();
	g_u0 = used();
	if (!g_prof)
		return;
#ifndef __APPLE__
	struct sigaction s;
	memset(&s, 0, sizeof s);
	s.sa_sigaction = on_prof;
	s.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
	sigaction(SIGPROF, &s, NULL);
#endif
	sampling(true);
}

void prof_point(const char *what) { line(what, 0); }

struct place { int kind; uint64_t key, us, sys, n; const char *name; };	/* kind: 0 program's block, 1 engine's fixed code, 2 a64run itself, 3 library */

static int by_place(const void *a, const void *b)
{
	const struct place *p = a, *q = b;
	return p->kind != q->kind ? p->kind - q->kind : p->key < q->key ? -1 : p->key > q->key;
}
static int by_time(const void *a, const void *b)
{
	const struct place *p = a, *q = b;
	const uint64_t x = p->us + p->sys, y = q->us + q->sys;
	return p->kind != q->kind ? p->kind - q->kind : x < y ? 1 : x > y ? -1 : 0;
}

void prof_end(const struct image *im, const struct image *dy)
{
	static struct place p[NSAMPLE];
	static const char *const kinds[] = { "translated code", "engine's fixed code", "a64run itself", "libraries" };
	Dl_info own, l;
	uint32_t n = 0;
	if (getpid() != g_pid)		/* a child after fork: the second thread is not in it */
		return;
	line("at the program's end", 1);
	if (g_memcheck)
		for (int i = 0; i < g_nr; i++) {
			int prot = 0;
			pages(&g_r[i], "at the end");
			if (!host_region(g_r[i].at, &prot) || !(prot & 1)) {
				say("prof:   %#llx is not readable any more", (ull)g_r[i].at);
				continue;
			}
			uint64_t bad = 0;
			for (uint64_t j = 0; j < g_r[i].len / 4096; j++) {
				const uint64_t *q = (const uint64_t *)(g_r[i].at + j * 4096);
				if (sum((uint64_t)q, 4096) == g_r[i].sum[j])
					continue;
				if (bad++ < 4)
					for (int w = 0; w < 512; w += 4)
						say("prof:   changed page %#llx + %#x: %016llx %016llx %016llx %016llx", (ull)q, w * 8, (ull)q[w], (ull)q[w + 1], (ull)q[w + 2], (ull)q[w + 3]);
			}
			say("prof:   sum at the end of %#llx: %llu of %llu pages differ, %s", (ull)g_r[i].at, (ull)bad, (ull)g_r[i].len / 4096, bad ? "CHANGED" : "the same");
			pages(&g_r[i], "after reading them all");
		}
	if (!g_prof)
		return;
	sampling(false);
	say("prof: %u samples, %u lost, %u without a place", g_ns, g_lost, g_blind);
	if (!dladdr((void *)prof_end, &own))
		own.dli_fbase = NULL;
	for (uint32_t i = 0; i < g_ns; i++) {
		struct place q = { 1, 0, g_s[i].us, g_s[i].sys, 1, NULL };
		uint64_t pc;
		if (a64_code_at(g_s[i].rip, &pc)) {
			q.kind = 0, q.key = pc;
		} else if (dladdr((void *)g_s[i].rip, &l) && l.dli_fbase) {
			if (l.dli_fbase == own.dli_fbase)
				q.kind = 2, q.key = (g_s[i].rip - (uint64_t)l.dli_fbase) & ~15ull;
			else
				q.kind = 3, q.key = (uint64_t)l.dli_saddr, q.name = l.dli_sname;
		}
		p[i] = q;
	}
	qsort(p, g_ns, sizeof p[0], by_place);
	for (uint32_t i = 0; i < g_ns; i++) {
		if (n && !by_place(&p[n - 1], &p[i]))
			p[n - 1].us += p[i].us, p[n - 1].sys += p[i].sys, p[n - 1].n += p[i].n;
		else
			p[n++] = p[i];
	}
	qsort(p, n, sizeof p[0], by_time);
	for (int k = 0; k < 4; k++) {
		uint64_t us = 0, sys = 0, c = 0;
		for (uint32_t i = 0; i < n; i++)
			if (p[i].kind == k)
				us += p[i].us, sys += p[i].sys, c += p[i].n;
		say("prof: %-20s user %6llu ms, system %6llu ms, %llu samples", kinds[k], (ull)us / 1000, (ull)sys / 1000, (ull)c);
	}
	for (int k = 0, shown = 0; k < 4; k += k ? 1 : 2, shown = 0) {
		char b[500];
		int m = 0;
		for (uint32_t i = 0; i < n; i++) {
			if (p[i].kind != k || shown == (k == 2 ? 240 : 60))
				continue;
			char name[80];
			const uint64_t a = p[i].key;
			if (k == 3)
				snprintf(name, sizeof name, "%s", p[i].name ? p[i].name : "?");
			else if (k == 0 && dy->hi && a >= dy->lo && a < dy->hi)
				snprintf(name, sizeof name, "dyld+%#llx", (ull)(a - dy->header));
			else if (k == 0 && a >= im->lo && a < im->hi)
				snprintf(name, sizeof name, "program+%#llx", (ull)(a - im->header));
			else
				snprintf(name, sizeof name, "%#llx", (ull)a);
			m += snprintf(b + m, sizeof b - (size_t)m, " %s=%llu.%llu/%llu.%llu", name, (ull)p[i].us / 1000, (ull)p[i].us / 100 % 10,
				(ull)p[i].sys / 1000, (ull)p[i].sys / 100 % 10);
			if (++shown % 6 == 0 || m > 380)
				say("prof: %s:%s", kinds[k], b), m = 0;
		}
		if (m)
			say("prof: %s:%s", kinds[k], b);
	}
	for (int i = 0; i < NCALL; i++)
		if (g_call[i].wall >= 1000 || g_call[i].n >= 100)
			say("prof: %s %d: %llu times, %llu.%03llu ms, user %llu us, system %llu us", i && i < 128 ? "trap" : "call", i < 128 ? i : i - 128,
				(ull)g_call[i].n, (ull)g_call[i].wall / 1000, (ull)g_call[i].wall % 1000, (ull)g_call[i].us, (ull)g_call[i].sys);
}
