/*
 * sbtime: where sandbox set-up time goes (macOS only; built by build.sh). xpcdelay saw sandbox_init() of a three-line
 * SBPL profile take 0.4 s (text boot, first runs) to 0.7-7.3 s (GUI boot) per process. Every step below prints its wall
 * time next to the process's CPU time (getrusage), faults, context switches and Mach messages (task_info
 * TASK_EVENTS_INFO): wall >> user+sys means waiting (on a daemon, a lock or the host), user >> sys means the SBPL
 * compiler, sys or faults mean the kernel side.
 *
 *   sbtime init                  sandbox_init(small SBPL string, 0) as one call, the way xpcdelay and daemons do it
 *   sbtime split [REPEAT]        dlopen libsandbox.1.dylib; sandbox_compile_string() of the same string REPEAT times
 *                                (default 5: first = cold, rest = warm, in-process); sandbox_apply() of the last one
 *   sbtime file PATH [REPEAT [K=V..]] as split, compiling the profile file PATH (sandbox_compile_file, empty parameters;
 *                                apply is skipped: the profile may deny what the tool needs to print)
 *   sbtime named NAME            sandbox_init(NAME, SANDBOX_NAMED), e.g. "no-internet"
 *   sbtime spin MS               calibration: MS ms of user-mode spinning (user+sys ~ wall when the thread owns a CPU)
 * Output: "@@PERF sb step=.. rc=.. wall_us= user_us= sys_us= minflt= majflt= vcsw= ivcsw= faults= cow= msent= mrecv=
 * mach_sc= unix_sc= csw= [err=..]" and "@@PERF b sb_<mode>_<step>_ms WALL ms ..." summaries.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"

struct dtimeval { long tv_sec; int tv_usec; };
struct drusage {
	struct dtimeval ru_utime, ru_stime;
	long ru_maxrss, ru_ixrss, ru_idrss, ru_isrss, ru_minflt, ru_majflt, ru_nswap, ru_inblock, ru_oublock;
	long ru_msgsnd, ru_msgrcv, ru_nsignals, ru_nvcsw, ru_nivcsw;
};
int getrusage(int, struct drusage *);
struct task_events { int faults, pageins, cow_faults, messages_sent, messages_received, syscalls_mach, syscalls_unix, csw; };
int task_info(mach_port_t, int, int *, unsigned int *);
#define TASK_EVENTS_INFO 2
#define RTLD_NOW 0x2
#define RTLD_GLOBAL 0x8
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
int sandbox_init(const char *, uint64_t, char **);

typedef void *(*compile_string_fn)(const char *, void *, char **);
typedef void *(*compile_file_fn)(const char *, void *, char **);
typedef void *(*create_params_fn)(void);
typedef int (*apply_fn)(void *);
typedef int (*set_param_fn)(void *, const char *, const char *);

static const char *PROF = "(version 1)(allow default)(deny mach-lookup (global-name \"com.apple.xnu-um.nonexistent\") "
    "(global-name \"com.apple.tccd\") (global-name \"com.apple.tccd.system\"))";

static struct mach_timebase_info tb;
static uint64_t now_ns(void) { return mach_absolute_time() * tb.numer / tb.denom; }

struct snap { uint64_t t; struct drusage ru; struct task_events te; };

static void take(struct snap *s)
{
	unsigned int cnt = sizeof(s->te) / sizeof(int);
	memset(s, 0, sizeof(*s));
	getrusage(0, &s->ru);
	task_info(mach_task_self(), TASK_EVENTS_INFO, (int *)&s->te, &cnt);
	s->t = now_ns();
}

static long tv_us(struct dtimeval a) { return a.tv_sec * 1000000L + a.tv_usec; }

static uint64_t report(const char *step, struct snap *a, int rc, const char *err)
{
	struct snap b;
	take(&b);
	uint64_t wall = (b.t - a->t) / 1000;
	dprintf(1, "@@PERF sb step=%s rc=%d wall_us=%llu user_us=%ld sys_us=%ld minflt=%ld majflt=%ld vcsw=%ld ivcsw=%ld "
	    "faults=%d cow=%d msent=%d mrecv=%d mach_sc=%d unix_sc=%d csw=%d%s%s\n", step, rc, (unsigned long long)wall,
	    tv_us(b.ru.ru_utime) - tv_us(a->ru.ru_utime), tv_us(b.ru.ru_stime) - tv_us(a->ru.ru_stime),
	    b.ru.ru_minflt - a->ru.ru_minflt, b.ru.ru_majflt - a->ru.ru_majflt, b.ru.ru_nvcsw - a->ru.ru_nvcsw,
	    b.ru.ru_nivcsw - a->ru.ru_nivcsw, b.te.faults - a->te.faults, b.te.cow_faults - a->te.cow_faults,
	    b.te.messages_sent - a->te.messages_sent, b.te.messages_received - a->te.messages_received,
	    b.te.syscalls_mach - a->te.syscalls_mach, b.te.syscalls_unix - a->te.syscalls_unix, b.te.csw - a->te.csw,
	    err ? " err=" : "", err ? err : "");
	return wall;
}

static void bsum(const char *mode, const char *step, uint64_t us)
{
	dprintf(1, "@@PERF b sb_%s_%s_ms %llu.%03llu ms\n", mode, step, (unsigned long long)(us / 1000),
	    (unsigned long long)(us % 1000));
}

int main(int argc, char **argv)
{
	struct snap s;
	char *err = NULL;
	mach_timebase_info(&tb);
	if (argc < 2) {
		dprintf(2, "usage: sbtime init | split [REPEAT] | file PATH [REPEAT [KEY=VALUE..]] | named NAME | spin MS\n");
		return 2;
	}
	const char *mode = argv[1];
	if (strcmp(mode, "init") == 0 || strcmp(mode, "named") == 0) {
		int named = mode[0] == 'n';
		if (named && argc < 3)
			return 2;
		take(&s);
		int rc = sandbox_init(named ? argv[2] : PROF, named ? 1 : 0, &err);
		bsum(mode, "init", report("init", &s, rc, err));
		return rc ? 1 : 0;
	}
	if (strcmp(mode, "spin") == 0) {
		/* calibration: MS ms of pure user-mode spinning. user+sys ~ wall: the thread had a CPU the whole time;
		 * wall >> user+sys with ivcsw > 0: it waited on the guest run queue (other runnable threads) */
		uint64_t ms = argc > 2 ? (uint64_t)strtol(argv[2], NULL, 10) : 200;
		take(&s);
		uint64_t end = s.t + ms * 1000000ULL;
		volatile uint64_t x = 0;
		while (now_ns() < end)
			x++;
		bsum(mode, "spin", report("spin", &s, 0, NULL));
		return 0;
	}
	int file = strcmp(mode, "file") == 0;
	if (!file && strcmp(mode, "split") != 0)
		return 2;
	if (file && argc < 3)
		return 2;
	int ai = file ? 3 : 2;
	int rep = argc > ai ? (int)strtol(argv[ai], NULL, 10) : 5;
	if (rep < 1 || rep > 100)
		rep = 5;
	take(&s);
	void *h = dlopen("/usr/lib/libsandbox.1.dylib", RTLD_NOW | RTLD_GLOBAL);
	bsum(mode, "dlopen", report("dlopen", &s, h ? 0 : -1, h ? NULL : "dlopen failed"));
	if (!h)
		return 1;
	compile_string_fn cs = (compile_string_fn)dlsym(h, "sandbox_compile_string");
	compile_file_fn cf = (compile_file_fn)dlsym(h, "sandbox_compile_file");
	create_params_fn cp = (create_params_fn)dlsym(h, "sandbox_create_params");
	apply_fn ap = (apply_fn)dlsym(h, "sandbox_apply");
	set_param_fn sp = (set_param_fn)dlsym(h, "sandbox_set_param");
	if (!cs || !cf || !cp || !ap) {
		dprintf(1, "@@PERF sb dlsym missing compile_string=%d compile_file=%d create_params=%d apply=%d\n", !!cs, !!cf,
		    !!cp, !!ap);
		return 1;
	}
	void *prof = NULL;
	uint64_t first = 0, warm[100];
	int nw = 0;
	for (int i = 0; i < rep; i++) {
		void *params = file ? cp() : NULL;
		/* file mode: KEY=VALUE arguments after REPEAT become profile parameters */
		for (int k = ai + 1; params && sp && k < argc; k++) {
			char kv[512], *eq = kv;
			snprintf(kv, sizeof(kv), "%s", argv[k]);
			while (*eq && *eq != '=')
				eq++;
			if (*eq == '=') {
				*eq = 0;
				sp(params, kv, eq + 1);
			}
		}
		err = NULL;
		take(&s);
		prof = file ? cf(argv[2], params, &err) : cs(PROF, NULL, &err);
		uint64_t w = report(i ? "compile_warm" : "compile_cold", &s, prof ? 0 : -1, err);
		if (i == 0)
			first = w;
		else
			warm[nw++] = w;
		if (!prof)
			return 1;
	}
	bsum(mode, "compile_cold", first);
	if (nw) {
		for (int i = 1; i < nw; i++)
			for (int j = i; j > 0 && warm[j - 1] > warm[j]; j--) {
				uint64_t t = warm[j]; warm[j] = warm[j - 1]; warm[j - 1] = t;
			}
		bsum(mode, "compile_warm_median", warm[nw / 2]);
	}
	if (file)
		return 0;
	take(&s);
	int rc = ap(prof);
	bsum(mode, "apply", report("apply", &s, rc, NULL));
	return rc ? 1 : 0;
}
