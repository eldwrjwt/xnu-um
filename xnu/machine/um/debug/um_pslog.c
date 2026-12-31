/*
 * xnu-um: periodic process list on the console, for bringing up a real macOS userspace without logd.
 * Boot-arg um_pslog=<seconds> (0/absent = off): a kernel thread prints every <seconds>
 *   xnu-um pslog t=<s>s procs=<n>: <pid>/<ppid> <name> <threads>t <state> ...
 * state: R run, S sleep, Z zombie, I idle (embryo), T stopped.
 * um_pslog_cpu=1: also the CPU seconds of each process since its start, "<user>u/<kernel>k", as proc_pidinfo reports them.
 * um_pslog_who=<name>[,<name>..] (x86_64): also every thread of these programs with its state, wait event and kernel
 *   stack (um_debug_task_report, x86_64/um_debug.c), before the list. The lines hold kernel addresses.
 * um_pslog_detail=1: one line per process with up to 4 threads' TH_* state, wait event, user rip and rax
 * (x86_64/um_pslog_mach.c).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc_internal.h>
#include <sys/proc_private.h>
#include <sys/bsdtask_info.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>

extern int get_task_numacts(task_t t);
extern void um_pslog_task(task_t t, char *buf, size_t len);     /* x86_64/um_pslog_mach.c */
#ifdef __x86_64__
extern void um_pslog_threads(const char *names);        /* the same file */
static char um_pslog_who[128];
#endif

static uint32_t um_pslog_secs, um_pslog_detail, um_pslog_cpu;

struct um_pslog_acc {
	char line[160];
	size_t len;
	uint32_t n;
};

static void
um_pslog_flush(struct um_pslog_acc *a)
{
	if (a->len != 0) {
		printf("xnu-um pslog:%s\n", a->line);
		a->len = 0;
		a->line[0] = 0;
	}
}

/* " 12.3u/4.5k": CPU seconds of a task since its start; empty with um_pslog_cpu=0 */
static void
um_pslog_times(task_t t, char *buf, size_t len)
{
	struct proc_taskinfo_internal ti;
	uint64_t u, k;

	buf[0] = 0;
	if (!um_pslog_cpu || t == TASK_NULL) {
		return;
	}
	bzero(&ti, sizeof(ti));
	fill_taskprocinfo(t, &ti);
	absolutetime_to_nanoseconds(ti.pti_total_user, &u);
	absolutetime_to_nanoseconds(ti.pti_total_system, &k);
	u /= NSEC_PER_SEC / 10;         /* tenths */
	k /= NSEC_PER_SEC / 10;
	snprintf(buf, len, " %llu.%lluu/%llu.%lluk", u / 10, u % 10, k / 10, k % 10);
}

static int
um_pslog_one(proc_t p, void *arg)
{
	struct um_pslog_acc *a = arg;
	static const char st[] = "?IRSTZ";      /* SIDL 1, SRUN 2, SSLEEP 3, SSTOP 4, SZOMB 5 */
	char s = (p->p_stat >= 0 && p->p_stat < (int)sizeof(st) - 1) ? st[(int)p->p_stat] : '?';
	task_t t = proc_task(p);
	char cpu[48];

	um_pslog_times(t, cpu, sizeof(cpu));
	if (um_pslog_detail && t != TASK_NULL) {
		char d[200];
		um_pslog_task(t, d, sizeof(d));
		printf("xnu-um pslog: %d/%d %s %dt%s:%s\n", proc_getpid(p), proc_ppid(p), proc_best_name(p),
		    get_task_numacts(t), cpu, d);
		a->n++;
		return PROC_RETURNED;
	}
	char item[112];
	int n = snprintf(item, sizeof(item), " %d/%d %s %dt %c%s", proc_getpid(p), proc_ppid(p), proc_best_name(p),
	    t != TASK_NULL ? get_task_numacts(t) : 0, s, cpu);
	if (n < 0) {
		return PROC_RETURNED;
	}
	if (a->len + (size_t)n >= sizeof(a->line)) {
		um_pslog_flush(a);
	}
	strlcpy(a->line + a->len, item, sizeof(a->line) - a->len);
	a->len += strlen(item);
	a->n++;
	return PROC_RETURNED;
}

__attribute__((noreturn))
static void
um_pslog_thread(__unused void *param, __unused wait_result_t wr)
{
	uint64_t start = mach_absolute_time();
	for (;;) {
		assert_wait_timeout((event_t)&um_pslog_secs, THREAD_UNINT, um_pslog_secs, NSEC_PER_SEC);
		thread_block(THREAD_CONTINUE_NULL);
		if (initproc == PROC_NULL) {
			continue;               /* before bsd_init: nothing to list */
		}
		uint64_t ns;
		absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
		struct um_pslog_acc a = { .len = 0, .n = 0 };
		a.line[0] = 0;
		printf("xnu-um pslog t=%llus\n", (unsigned long long)(ns / NSEC_PER_SEC));
#ifdef __x86_64__
		if (um_pslog_who[0] != 0) {
			um_pslog_threads(um_pslog_who);
		}
#endif
		proc_iterate(PROC_ALLPROCLIST, um_pslog_one, &a, NULL, NULL);
		um_pslog_flush(&a);
		printf("xnu-um pslog: %u procs\n", a.n);
	}
}

static void
um_pslog_init(void)
{
	if (!PE_parse_boot_argn("um_pslog", &um_pslog_secs, sizeof(um_pslog_secs)) || um_pslog_secs == 0) {
		return;
	}
#ifdef __x86_64__
	(void)PE_parse_boot_arg_str("um_pslog_who", um_pslog_who, sizeof(um_pslog_who));
#endif
	(void)PE_parse_boot_argn("um_pslog_cpu", &um_pslog_cpu, sizeof(um_pslog_cpu));
	(void)PE_parse_boot_argn("um_pslog_detail", &um_pslog_detail, sizeof(um_pslog_detail));
	thread_t th;
	if (kernel_thread_start(um_pslog_thread, NULL, &th) == KERN_SUCCESS) {
		thread_set_thread_name(th, "um_pslog");
		thread_deallocate(th);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_pslog_init);

/* Names the process of the current thread for the um_ufault_log report in um_w_trap.c. */
void um_ufault_report_bsd(thread_t thread, char *buf, size_t len);
void
um_ufault_report_bsd(__unused thread_t thread, char *buf, size_t len)
{
	proc_t p = current_proc();

	if (p == PROC_NULL) {
		strlcpy(buf, "?", len);
		return;
	}
	snprintf(buf, len, "pid %d %s", proc_getpid(p), proc_best_name(p));
}

/* um_sctrace (um_trap.c): does the current process's name match (or is name "*")? Fills who. */
bool um_sctrace_match(const char *name, char *who, size_t len);
bool
um_sctrace_match(const char *name, char *who, size_t len)
{
	proc_t p = current_proc();
	const char *pn;

	if (p == PROC_NULL) {
		return false;
	}
	pn = proc_best_name(p);
	if (!(name[0] == '*' && name[1] == 0)) {
		/* name is one process name or a comma-separated list: um_sctrace=tccd,sw_vers */
		size_t pl = strlen(pn);
		const char *s = name;
		bool hit = false;

		while (*s != 0 && !hit) {
			const char *e = s;

			while (*e != 0 && *e != ',') {
				e++;
			}
			hit = ((size_t)(e - s) == pl && strncmp(s, pn, pl) == 0);
			s = (*e == ',') ? e + 1 : e;
		}
		if (!hit) {
			return false;
		}
	}
	snprintf(who, len, "pid %d %s", proc_getpid(p), pn);
	return true;
}
