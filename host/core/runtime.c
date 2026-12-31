/*
 * xnu-um host runtime: console, time, abort/exit, options, boot-args, module installation.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "loader.h"
#include "runtime_int.h"
#include "inproc.h"
#include <errno.h>
#include <stdatomic.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

int um_verbose;

/* defined in cpu.c / mem.c / dev.c */
int um_cpus_init(uint32_t ncpus, uint64_t stack);
void um_cpu_fill_ops(struct um_hostops *ops);
int um_physmem_init(uint64_t base, uint64_t size, uint64_t host_mem);
void um_mem_fill_ops(struct um_hostops *ops);
void um_dev_fill_ops(struct um_hostops *ops);

void um_log(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof(buf) - 2)
		n = (int)sizeof(buf) - 2;
	buf[n++] = '\n';
	(void)!write(2, "xnu-um: ", 8);
	(void)!write(2, buf, (size_t)n);
}

/* ---------------- console ---------------- */

static void op_console_write(const char *buf, uint64_t len)
{
	if (um_crash_hold_console(buf, len))   /* P-CR2: a crash report is being written; it prints this after */
		return;
	while (len) {
		ssize_t w = write(1, um_ip_touch(buf, len), len);
		if (w < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return;
		}
		buf += w;
		len -= (uint64_t)w;
	}
}

static int64_t op_console_read(char *buf, uint64_t len)
{
	struct pollfd p = { .fd = 0, .events = POLLIN };
	if (!len || poll(&p, 1, 0) <= 0 || !(p.revents & POLLIN))
		return 0;
	ssize_t r = read(0, um_ip_touch_w(buf, len), len);
	if (r < 0)
		return errno == EAGAIN || errno == EINTR ? 0 : um_err(errno);
	return r;
}

/* ---------------- abort / exit: um_host_abort is in abort.c (P-CR2) ---------------- */

/* XNU_UM_MEMSTAT=FILE|- : loader memory accounting (loader/memacct.c) at host exit, and XNU_UM_MEMSTAT_AFTER=N
   seconds after boot; XNU_UM_MEMSTAT_RANGES=1 lists every range */
void um_memstat_report(const char *when)
{
	const char *p = getenv("XNU_UM_MEMSTAT");
	if (!p || !*p)
		return;
	FILE *f = strcmp(p, "-") ? fopen(p, "a") : stderr;
	if (!f)
		return;
	const char *r = getenv("XNU_UM_MEMSTAT_RANGES");
	um_memacct_report(f, r && *r == '1', um_physmem_fd(), when);
	if (f != stderr)
		fclose(f);
}

static void *memstat_thread(void *arg)
{
	unsigned s = (unsigned)(uintptr_t)arg;
	char w[48];
	sleep(s);
	snprintf(w, sizeof(w), "%u s after boot", s);
	um_memstat_report(w);
	return NULL;
}

void um_memstat_start(void)
{
	const char *a = getenv("XNU_UM_MEMSTAT_AFTER");
	pthread_t t;
	if (a && atoi(a) > 0 && getenv("XNU_UM_MEMSTAT") && !pthread_create(&t, NULL, memstat_thread, (void *)(uintptr_t)atoi(a)))
		pthread_detach(t);
}

void um_host_exit(int32_t status)
{
	um_exit_reports_run();   /* P-EX1: module one-line summaries (exitrep.c) */
	if (um_verbose)
		um_cpu_stats();
	um_slots_stats();   /* shape B B0: one line, only with XNU_UM_SHAPE_B=1 */
	if (um_ip_on)
		um_ip_guest_ops_say();   /* P-DEVC: fast mode, always printed */
	um_memstat_report("host exit");
	um_memlog_sample("exit");
	fflush(stdout);
	fflush(stderr);
#ifdef __x86_64__
	extern _Atomic int um_ip_exit_status;   /* inproc.c, linked on x86_64 only */
	atomic_store(&um_ip_exit_status, (status & 0xff) + 256);
#endif
	_exit(status & 0xff);
}

static void __attribute__((noreturn)) op_host_abort(const char *msg) { um_host_abort(msg); }
static void __attribute__((noreturn)) op_host_exit(int32_t status) { um_host_exit(status); }
static int64_t op_cpu_set_base(uint64_t base) { return um_arch_set_cpu_base(base); }

/* ---------------- time ---------------- */

static uint64_t op_now_ns(void) { return um_now_ns(); }

static uint64_t op_wall_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---------------- options ---------------- */

#define MAX_OPTS 128
static struct { const char *name, *value; } g_opts[MAX_OPTS];
static unsigned g_nopts;

void um_opts_add(const char *name, const char *value)
{
	if (g_nopts < MAX_OPTS) {
		g_opts[g_nopts].name = name;
		g_opts[g_nopts].value = value;
		g_nopts++;
	}
}

const char *um_opt_get(const char *name, unsigned idx)
{
	for (unsigned i = 0; i < g_nopts; i++)
		if (!strcmp(g_opts[i].name, name) && idx-- == 0)
			return g_opts[i].value;
	return NULL;
}

unsigned um_opt_count(const char *name)
{
	unsigned n = 0;
	for (unsigned i = 0; i < g_nopts; i++)
		n += !strcmp(g_opts[i].name, name);
	return n;
}

int um_opt_kv(const char *s, const char *key, char *buf, size_t len)
{
	size_t kl = strlen(key);
	while (s && *s) {
		const char *e = strchr(s, ',');
		size_t l = e ? (size_t)(e - s) : strlen(s);
		if (l > kl && !strncmp(s, key, kl) && s[kl] == '=') {
			size_t vl = l - kl - 1;
			if (vl >= len)
				vl = len - 1;
			memcpy(buf, s + kl + 1, vl);
			buf[vl] = 0;
			return 1;
		}
		if (l == kl && !strncmp(s, key, kl)) {
			if (len)
				buf[0] = 0;
			return 1;
		}
		s = e ? e + 1 : NULL;
	}
	return 0;
}

/* ---------------- boot info ---------------- */

static char g_boot_extra[2048];
static const void *g_dt;
static uint64_t g_dt_size;

void um_boot_set_device_tree(const void *adt, uint64_t size) { g_dt = adt; g_dt_size = size; }
const void *um_boot_dt(uint64_t *size) { *size = g_dt_size; return g_dt; }

void um_boot_append_arg(const char *w)
{
	size_t l = strlen(g_boot_extra);
	snprintf(g_boot_extra + l, sizeof(g_boot_extra) - l, "%s%s", l ? " " : "", w);
}

const char *um_boot_args_build(const char *user)
{
	size_t n = strlen(user ? user : "") + strlen(g_boot_extra) + 2;
	char *s = malloc(n);
	if (!s)
		return "";
	snprintf(s, n, "%s%s%s", user ? user : "", (user && *user && *g_boot_extra) ? " " : "", g_boot_extra);
	return s;
}

/* ---------------- modules ---------------- */

extern const struct um_module __start_um_modules[] __attribute__((weak));
extern const struct um_module __stop_um_modules[] __attribute__((weak));

int um_install_modules(struct um_hostops *ops)
{
	const struct um_module *a = __start_um_modules, *b = __stop_um_modules;
	if (!a || !b)
		return 0;
	unsigned n = (unsigned)(b - a);
	const struct um_module *order[64];
	if (n > 64)
		n = 64;
	for (unsigned i = 0; i < n; i++)
		order[i] = &a[i];
	for (unsigned i = 1; i < n; i++) /* insertion sort by prio, stable */
		for (unsigned j = i; j > 0 && order[j - 1]->prio > order[j]->prio; j--) {
			const struct um_module *t = order[j];
			order[j] = order[j - 1];
			order[j - 1] = t;
		}
	for (unsigned i = 0; i < n; i++) {
		if (um_verbose)
			um_log("module %s (prio %d)", order[i]->name, order[i]->prio);
		order[i]->install(ops);
	}
	return (int)n;
}

/* the runtime registers itself so the section always exists */
static void runtime_module_install(struct um_hostops *ops) { (void)ops; }
UM_HOST_MODULE(runtime, 0, runtime_module_install);

/* ---------------- init ---------------- */

int um_runtime_init(const struct um_runtime_cfg *cfg)
{
	um_host_text_init();
	um_arch_init();
	int r = um_kwin_init();
	if (r) {
		um_log("cannot reserve the kernel VA window [%#llx, %#llx): %s", (unsigned long long)UM_KWIN_BASE,
		       (unsigned long long)UM_KWIN_END, strerror(-r));
		return -1;
	}
	um_pcimem_request(um_opt_get("pci-slot", 0) != NULL);   /* reserve the PCI slot's memory window */
	r = um_physmem_init(cfg->phys_base, cfg->mem_size, cfg->host_mem);
	if (r) {
		um_log("physmem init (%llu MiB) failed: %s", (unsigned long long)(cfg->mem_size >> 20), strerror(-r));
		return -1;
	}
	if (um_cpus_init(cfg->ncpus, cfg->vcpu_stack)) {
		um_log("vCPU/signal init failed");
		return -1;
	}
	um_crash_handlers_init();
	return 0;
}

#if UM_HOSTOPS_VERSION >= 6
/* P-T2: one ioctl per call (the kernel polls a few times a second); no signal handler, no cache, no locks */
static int64_t op_console_winsize(void)
{
	struct winsize ws;
	if ((ioctl(0, TIOCGWINSZ, &ws) == 0 || ioctl(1, TIOCGWINSZ, &ws) == 0) && ws.ws_row && ws.ws_col)
		return ((int64_t)ws.ws_row << 16) | ws.ws_col;
	return -25; /* Darwin ENOTTY */
}
#endif

/* the hostops version this host reports: UM_HOSTOPS_VERSION, or XNU_UM_HOSTOPS_VERSION in
   [UM_HOSTOPS_MIN_VERSION, UM_HOSTOPS_VERSION] for a kernel that still checks for one exact older version */
uint32_t um_hostops_version(void)
{
#ifdef UM_HOSTOPS_MIN_VERSION
	const char *e = getenv("XNU_UM_HOSTOPS_VERSION");
	if (e && *e) {
		unsigned long v = strtoul(e, NULL, 0);
		if (v >= UM_HOSTOPS_MIN_VERSION && v <= UM_HOSTOPS_VERSION)
			return (uint32_t)v;
	}
#endif
	return UM_HOSTOPS_VERSION;
}

struct um_hostops_d_ops *um_hostops_d_area;   /* P-D1: set by main.c */

void um_runtime_fill_ops(struct um_hostops *ops)
{
	memset(ops, 0, sizeof(*ops));
	ops->version = um_hostops_version();
#if UM_HOSTOPS_VERSION >= 6
	ops->console_winsize = op_console_winsize;
#endif
	ops->size = sizeof(*ops);
	ops->console_write = op_console_write;
	ops->console_read = op_console_read;
	ops->host_abort = op_host_abort;
	ops->host_exit = op_host_exit;
	ops->cpu_set_base = op_cpu_set_base;
	ops->now_ns = op_now_ns;
	ops->wall_ns = op_wall_ns;
	um_cpu_fill_ops(ops);
	um_mem_fill_ops(ops);
	um_dev_fill_ops(ops);
	um_stubs_fill(ops);
}
