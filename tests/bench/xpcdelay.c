/*
 * xpcdelay: how long an XPC connection to a mach service that cannot be looked up takes to report the error, in a
 * sandboxed and an unsandboxed process (macOS only; built by build.sh). Rootfs saw iconservicesagent's libTCC wait
 * 31.35 s for XPC_ERROR_CONNECTION_INVALID after launchd denied its sandboxed look-up of com.apple.tccd (xpc_error 159),
 * with the agent idle; on a stock Mac the error is immediate.
 *
 *   xpcdelay NAME N [sandbox|plain [sync|async [PRIV [main|queue|workloop [SLEEPERS]]]]]
 *       The loop runs on the main thread, or in one block on a serial dispatch queue or a dispatch workloop
 *       (iconservicesagent's TCC call runs on its "iconservicesagent workloop").
 *       sandbox: first sandbox_init() with an SBPL profile "(allow default)" that denies mach-lookup of NAME,
 *       com.apple.tccd and com.apple.tccd.system. Then N times:
 *         1. bootstrap_look_up(bootstrap_port, NAME): its kern_return and time (launchd's answer);
 *         2. xpc_connection_create_mach_service(NAME, NULL, PRIV ? XPC_CONNECTION_MACH_SERVICE_PRIVILEGED : 0), an
 *            event handler, resume, then one message with reply: sync = xpc_connection_send_message_with_reply_sync
 *            (libTCC's call), async = send_message_with_reply + wait (60 s cap). Times: until the reply / error
 *            object comes back (from the send), and until the connection's event handler sees an error (from the
 *            resume: the error can come before the send, pre_send=1; 60 s cap).
 *       Output: "@@PERF xd i=.. lookup_kr=.. lookup_us=.. reply_us=.. reply=<XPCErrorDescription> handler_us=.. pre_send=0|1"
 *       and "@@PERF b xd_<mode>_<sync|async>_reply_ms MEDIAN ms n=N min=.. max=..", the same for handler_ms.
 *   xpcdelay tcc N sandbox|plain [preflight|request [SERVICE [main|workloop]]]
 *       libTCC itself, N times: TCCAccessPreflight (sync) or TCCAccessRequest (callback) of SERVICE
 *       [kTCCServiceSystemPolicyAllFiles], sandboxed so that the tccd look-ups are denied (isa's case) or not.
 *       "@@PERF xd tcc i=.. call=.. rc=.. us=.." and "@@PERF b xd_tcc_<sb>_<call>_<ctx>_ms".
 *   xpcdelay timers N GAP_MS
 *       N rounds, each step after GAP_MS of idle: usleep 1 / 20 / 50 ms overshoot (kernel timers only), dispatch_async
 *       to the default global queue (enqueue to block start: workqueue thread request / creator), dispatch_after 50 ms
 *       on it (overshoot: timer plus workqueue). "@@PERF xt i=.." lines and "@@PERF b xt_*_ms" summaries.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"

typedef void *xpc_object_t;
typedef void *xpc_connection_t;
typedef void *dispatch_queue_t;
typedef void *dispatch_semaphore_t;
typedef uint64_t dispatch_time_t;
typedef void (^xpc_handler_t)(xpc_object_t);
xpc_connection_t xpc_connection_create_mach_service(const char *, dispatch_queue_t, uint64_t);
void xpc_connection_set_event_handler(xpc_connection_t, xpc_handler_t);
void xpc_connection_resume(xpc_connection_t);
void xpc_connection_cancel(xpc_connection_t);
xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t);
void xpc_dictionary_set_uint64(xpc_object_t, const char *, uint64_t);
const char *xpc_dictionary_get_string(xpc_object_t, const char *);
xpc_object_t xpc_connection_send_message_with_reply_sync(xpc_connection_t, xpc_object_t);
void xpc_connection_send_message_with_reply(xpc_connection_t, xpc_object_t, dispatch_queue_t, xpc_handler_t);
void xpc_release(xpc_object_t);
dispatch_semaphore_t dispatch_semaphore_create(long);
long dispatch_semaphore_wait(dispatch_semaphore_t, dispatch_time_t);
long dispatch_semaphore_signal(dispatch_semaphore_t);
dispatch_time_t dispatch_time(dispatch_time_t, long long);
dispatch_queue_t dispatch_queue_create(const char *, void *);
dispatch_queue_t dispatch_workloop_create(const char *);
void dispatch_async_f(dispatch_queue_t, void *, void (*)(void *));
dispatch_queue_t dispatch_get_global_queue(long, unsigned long);
void dispatch_after_f(dispatch_time_t, dispatch_queue_t, void *, void (*)(void *));
int sandbox_init(const char *, uint64_t, char **);
kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
extern mach_port_t bootstrap_port;
#define XPC_CONNECTION_MACH_SERVICE_PRIVILEGED 2ULL
#define NSEC_PER_SEC 1000000000LL

static struct mach_timebase_info tb;
static uint64_t now_ns(void) { return mach_absolute_time() * tb.numer / tb.denom; }

static volatile uint64_t h_abs;        /* handler: now_ns() when the first error was seen, 0 = none yet */
static uint64_t res_ns;                 /* now_ns() just before xpc_connection_resume (handler times count from here) */
static uint64_t send_ns;
static dispatch_semaphore_t h_sem, r_sem;
static char r_desc[160];               /* async: the reply's XPCErrorDescription, copied in the reply handler */
static int r_err;
static uint64_t r_ns;

static void sort(uint64_t *v, int n)
{
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0 && v[j - 1] > v[j]; j--) {
			uint64_t t = v[j]; v[j] = v[j - 1]; v[j - 1] = t;
		}
}

static void summary(const char *tag, uint64_t *v, int n)
{
	if (n <= 0)
		return;
	sort(v, n);
	dprintf(1, "@@PERF b %s %llu.%03llu ms n=%d min=%llu.%03llu max=%llu.%03llu\n", tag,
	    (unsigned long long)(v[n / 2] / 1000000), (unsigned long long)(v[n / 2] / 1000 % 1000), n,
	    (unsigned long long)(v[0] / 1000000), (unsigned long long)(v[0] / 1000 % 1000),
	    (unsigned long long)(v[n - 1] / 1000000), (unsigned long long)(v[n - 1] / 1000 % 1000));
}

static const char *name, *ctxname = "main";
static int n, sb, async;
static uint64_t flags;
static dispatch_semaphore_t done_sem;

static void run_all(void *unused)
{
	(void)unused;
	uint64_t *rv = malloc(sizeof(uint64_t) * (size_t)n), *hv = malloc(sizeof(uint64_t) * (size_t)n);
	int nr = 0, nh = 0;
	for (int i = 0; i < n; i++) {
		mach_port_t sp = MACH_PORT_NULL;
		uint64_t t0 = now_ns();
		kern_return_t kr = bootstrap_look_up(bootstrap_port, name, &sp);
		uint64_t lk = now_ns() - t0;
		h_abs = 0;
		xpc_connection_t c = xpc_connection_create_mach_service(name, NULL, flags);
		xpc_connection_set_event_handler(c, ^(xpc_object_t ev) {
			if (h_abs == 0 && xpc_dictionary_get_string(ev, "XPCErrorDescription")) {
				h_abs = now_ns();
				dispatch_semaphore_signal(h_sem);
			}
		});
		res_ns = now_ns();
		xpc_connection_resume(c);
		xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
		xpc_dictionary_set_uint64(m, "xnu-um-xpcdelay", (uint64_t)i);
		send_ns = now_ns();
		xpc_object_t r = NULL;
		uint64_t rt;
		const char *desc = NULL;
		if (async) {
			r_ns = 0; r_err = 0; r_desc[0] = 0;
			xpc_connection_send_message_with_reply(c, m, NULL, ^(xpc_object_t rep) {
				const char *d = xpc_dictionary_get_string(rep, "XPCErrorDescription");
				r_ns = now_ns() - send_ns;
				if (d) {
					r_err = 1;
					snprintf(r_desc, sizeof(r_desc), "%s", d);
				}
				dispatch_semaphore_signal(r_sem);
			});
			long w = dispatch_semaphore_wait(r_sem, dispatch_time(0, 60 * NSEC_PER_SEC));
			rt = w == 0 ? r_ns : 0;
			desc = r_err ? r_desc : (w == 0 ? "(non-error reply)" : "(reply_timeout_60s)");
		} else {
			r = xpc_connection_send_message_with_reply_sync(c, m);
			rt = now_ns() - send_ns;
			desc = r ? xpc_dictionary_get_string(r, "XPCErrorDescription") : NULL;
			if (r && !desc)
				desc = "(non-error reply)";
		}
		long hw = dispatch_semaphore_wait(h_sem, dispatch_time(0, 60 * NSEC_PER_SEC));
		uint64_t ha = h_abs, ht = hw == 0 && ha >= res_ns ? ha - res_ns + 1 : 0;
		int pre = hw == 0 && ha < send_ns; /* the error came before the message was sent */
		dprintf(1, "@@PERF xd i=%d name=%s mode=%s/%s lookup_kr=%d lookup_us=%llu reply_us=%llu reply=%s handler_us=%llu pre_send=%d%s\n",
		    i, name, sb ? "sandbox" : "plain", async ? "async" : "sync", kr, (unsigned long long)(lk / 1000),
		    (unsigned long long)(rt / 1000), desc ? desc : "(none)",
		    (unsigned long long)(ht / 1000), pre, hw ? " handler_timeout_60s" : "");
		if (rt)
			rv[nr++] = rt;
		if (ht)
			hv[nh++] = ht;
		xpc_connection_cancel(c);
		xpc_release(m);
		if (r && !async)
			xpc_release(r);
		usleep(100000);
	}
	char tag[96];
	snprintf(tag, sizeof(tag), "xd_%s_%s_%s_reply_ms", sb ? "sandbox" : "plain", async ? "async" : "sync", ctxname);
	summary(tag, rv, nr);
	snprintf(tag, sizeof(tag), "xd_%s_%s_%s_handler_ms", sb ? "sandbox" : "plain", async ? "async" : "sync", ctxname);
	summary(tag, hv, nh);
	if (done_sem)
		dispatch_semaphore_signal(done_sem);
}

static void sleeper(void *unused)
{
	(void)unused;
	usleep(45000000);
}

/* timers mode: where does a late async delivery come from? */
static volatile uint64_t t_fired;
static void t_mark(void *unused)
{
	(void)unused;
	t_fired = now_ns();
	dispatch_semaphore_signal(r_sem);
}

static void tsum(const char *tag, uint64_t *v, int n) { summary(tag, v, n); }

/* xpcdelay timers N GAP_MS: N rounds, each after GAP_MS of idle:
 *   usleep 1 / 20 / 50 ms overshoot (the kernel timer path, no workqueue);
 *   dispatch_async_f to the default global queue: enqueue -> block start (workqueue thread request / creator);
 *   dispatch_after_f 50 ms on the default global queue: overshoot past 50 ms (timer + workqueue). */
static int cmd_timers(int rounds, int gap_ms)
{
	static uint64_t u1[1000], u20[1000], u50[1000], da[1000], dl[1000];
	r_sem = dispatch_semaphore_create(0);
	dispatch_queue_t gq = dispatch_get_global_queue(0x15, 0);
	if (rounds < 1 || rounds > 1000)
		rounds = 1;
	for (int i = 0; i < rounds; i++) {
		usleep((unsigned)gap_ms * 1000);
		uint64_t t0 = now_ns(); usleep(1000); u1[i] = now_ns() - t0 - 1000000ULL;
		usleep((unsigned)gap_ms * 1000);
		t0 = now_ns(); usleep(20000); u20[i] = now_ns() - t0 - 20000000ULL;
		usleep((unsigned)gap_ms * 1000);
		t0 = now_ns(); usleep(50000); u50[i] = now_ns() - t0 - 50000000ULL;
		usleep((unsigned)gap_ms * 1000);
		t0 = now_ns(); dispatch_async_f(gq, NULL, t_mark);
		long w = dispatch_semaphore_wait(r_sem, dispatch_time(0, 60 * NSEC_PER_SEC));
		da[i] = w == 0 ? t_fired - t0 : 60000000000ULL;
		usleep((unsigned)gap_ms * 1000);
		t0 = now_ns(); dispatch_after_f(dispatch_time(0, 50000000LL), gq, NULL, t_mark);
		w = dispatch_semaphore_wait(r_sem, dispatch_time(0, 60 * NSEC_PER_SEC));
		dl[i] = w == 0 && t_fired - t0 > 50000000ULL ? t_fired - t0 - 50000000ULL : (w ? 60000000000ULL : 0);
		dprintf(1, "@@PERF xt i=%d usleep1_over_us=%llu usleep20_over_us=%llu usleep50_over_us=%llu async_us=%llu after50_over_us=%llu\n",
		    i, (unsigned long long)(u1[i] / 1000), (unsigned long long)(u20[i] / 1000), (unsigned long long)(u50[i] / 1000),
		    (unsigned long long)(da[i] / 1000), (unsigned long long)(dl[i] / 1000));
	}
	tsum("xt_usleep1_over_ms", u1, rounds); tsum("xt_usleep20_over_ms", u20, rounds); tsum("xt_usleep50_over_ms", u50, rounds);
	tsum("xt_async_global_ms", da, rounds); tsum("xt_after50_over_ms", dl, rounds);
	return 0;
}

/* tcc mode: libTCC's own path (isa logged "send_message_with_reply_sync(): user tccd unavailable, sending .. to system
 * tccd", then XPC_ERROR_CONNECTION_INVALID 29 s later). TCCAccessPreflight is synchronous; TCCAccessRequest calls back. */
#define RTLD_NOW_ 0x2
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
typedef void *(*cfstr_fn)(void *, const char *, uint32_t);
typedef int (*tcc_pre_fn)(void *, void *);
typedef void (*tcc_req_fn)(void *, void *, void (^)(unsigned char));
static tcc_pre_fn tcc_pre;
static tcc_req_fn tcc_req;
static void *tcc_svc;
static int tcc_n, tcc_request;
static volatile int tcc_granted;

static void tcc_all(void *unused)
{
	(void)unused;
	uint64_t *v = malloc(sizeof(uint64_t) * (size_t)tcc_n);
	for (int i = 0; i < tcc_n; i++) {
		int rc = -1;
		uint64_t t0 = now_ns(), dt;
		long w = 0;
		if (tcc_request) {
			tcc_granted = -1;
			tcc_req(tcc_svc, NULL, ^(unsigned char g) {
				tcc_granted = g;
				dispatch_semaphore_signal(r_sem);
			});
			w = dispatch_semaphore_wait(r_sem, dispatch_time(0, 120 * NSEC_PER_SEC));
			rc = tcc_granted;
		} else {
			rc = tcc_pre(tcc_svc, NULL);
		}
		dt = now_ns() - t0;
		v[i] = dt;
		dprintf(1, "@@PERF xd tcc i=%d call=%s rc=%d us=%llu%s\n", i, tcc_request ? "request" : "preflight", rc,
		    (unsigned long long)(dt / 1000), w ? " timeout_120s" : "");
		usleep(100000);
	}
	char tag[96];
	snprintf(tag, sizeof(tag), "xd_tcc_%s_%s_%s_ms", sb ? "sandbox" : "plain", tcc_request ? "request" : "preflight",
	    ctxname);
	summary(tag, v, tcc_n);
	if (done_sem)
		dispatch_semaphore_signal(done_sem);
}

static int apply_sandbox(const char *svc)
{
	char prof[1024], *err = NULL;
	snprintf(prof, sizeof(prof), "(version 1)(allow default)(deny mach-lookup (global-name \"%s\") "
	    "(global-name \"com.apple.tccd\") (global-name \"com.apple.tccd.system\"))", svc);
	uint64_t t0 = now_ns();
	int rc = sandbox_init(prof, 0, &err);
	dprintf(1, "@@PERF xd sandbox_init rc=%d us=%llu err=%s\n", rc, (unsigned long long)((now_ns() - t0) / 1000),
	    err ? err : "-");
	return rc;
}

/* xpcdelay tcc N sandbox|plain [preflight|request [SERVICE [main|workloop]]] */
static int cmd_tcc(int argc, char **argv)
{
	tcc_n = argc > 2 ? (int)strtol(argv[2], NULL, 10) : 5;
	if (tcc_n < 1 || tcc_n > 1000)
		tcc_n = 1;
	sb = argc > 3 && strcmp(argv[3], "sandbox") == 0;
	tcc_request = argc > 4 && strcmp(argv[4], "request") == 0;
	const char *svc = argc > 5 ? argv[5] : "kTCCServiceSystemPolicyAllFiles";
	ctxname = argc > 6 ? argv[6] : "main";
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_NOW_);
	void *tc = dlopen("/System/Library/PrivateFrameworks/TCC.framework/TCC", RTLD_NOW_);
	cfstr_fn mk = cf ? (cfstr_fn)dlsym(cf, "CFStringCreateWithCString") : NULL;
	tcc_pre = tc ? (tcc_pre_fn)dlsym(tc, "TCCAccessPreflight") : NULL;
	tcc_req = tc ? (tcc_req_fn)dlsym(tc, "TCCAccessRequest") : NULL;
	if (!mk || !tcc_pre || !tcc_req) {
		dprintf(1, "@@PERF xd tcc dlsym missing cf=%d mk=%d pre=%d req=%d\n", !!cf, !!mk, !!tcc_pre, !!tcc_req);
		return 1;
	}
	tcc_svc = mk(NULL, svc, 0x08000100u); /* kCFStringEncodingUTF8 */
	if (sb && apply_sandbox("com.apple.xnu-um.nonexistent") != 0)
		return 1;
	r_sem = dispatch_semaphore_create(0);
	if (strcmp(ctxname, "workloop") == 0) {
		done_sem = dispatch_semaphore_create(0);
		dispatch_async_f(dispatch_workloop_create("xnu-um.xpcdelay.tcc"), NULL, tcc_all);
		dispatch_semaphore_wait(done_sem, ~0ULL);
	} else {
		ctxname = "main";
		tcc_all(NULL);
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "tcc") == 0) {
		mach_timebase_info(&tb);
		return cmd_tcc(argc, argv);
	}
	if (argc > 1 && strcmp(argv[1], "timers") == 0) {
		mach_timebase_info(&tb);
		return cmd_timers(argc > 2 ? (int)strtol(argv[2], NULL, 10) : 20, argc > 3 ? (int)strtol(argv[3], NULL, 10) : 1000);
	}
	if (argc < 3) {
		dprintf(2, "usage: xpcdelay NAME N [sandbox|plain [sync|async [PRIV [main|queue|workloop [SLEEPERS]]]]]\n");
		return 2;
	}
	name = argv[1];
	n = (int)strtol(argv[2], NULL, 10);
	sb = argc > 3 && strcmp(argv[3], "sandbox") == 0;
	async = argc > 4 && strcmp(argv[4], "async") == 0;
	flags = argc > 5 && strtol(argv[5], NULL, 10) ? XPC_CONNECTION_MACH_SERVICE_PRIVILEGED : 0;
	if (argc > 6)
		ctxname = argv[6];
	if (n < 1 || n > 1000)
		n = 1;
	mach_timebase_info(&tb);
	if (sb) {
		char prof[1024], *err = NULL;
		snprintf(prof, sizeof(prof), "(version 1)(allow default)(deny mach-lookup (global-name \"%s\") "
		    "(global-name \"com.apple.tccd\") (global-name \"com.apple.tccd.system\"))", name);
		uint64_t t0 = now_ns();
		int rc = sandbox_init(prof, 0, &err);
		dprintf(1, "@@PERF xd sandbox_init rc=%d us=%llu err=%s\n", rc, (unsigned long long)((now_ns() - t0) / 1000),
		    err ? err : "-");
		if (rc != 0)
			return 1;
	}
	h_sem = dispatch_semaphore_create(0);
	r_sem = dispatch_semaphore_create(0);
	/* SLEEPERS: park that many blocks (usleep 45 s each) on the default-QoS global queue first. On XNU a blocked
	 * worker does not count against the constrained pool, so error delivery must stay fast; if the kernel's
	 * workqueue accounting misses the block, delivery waits for the sleepers. */
	int sleepers = argc > 7 ? (int)strtol(argv[7], NULL, 10) : 0;
	for (int i = 0; i < sleepers && i < 64; i++)
		dispatch_async_f(dispatch_get_global_queue(0x15, 0), NULL, sleeper);
	if (sleepers > 0) {
		usleep(500000);
		dprintf(1, "@@PERF xd sleepers=%d parked\n", sleepers);
	}
	if (strcmp(ctxname, "queue") == 0 || strcmp(ctxname, "workloop") == 0) {
		/* iconservicesagent makes its TCC call from a block on "iconservicesagent workloop" */
		dispatch_queue_t q = strcmp(ctxname, "queue") == 0 ? dispatch_queue_create("xnu-um.xpcdelay.queue", NULL)
		    : dispatch_workloop_create("xnu-um.xpcdelay.workloop");
		done_sem = dispatch_semaphore_create(0);
		dispatch_async_f(q, NULL, run_all);
		dispatch_semaphore_wait(done_sem, ~0ULL);
	} else {
		ctxname = "main";
		run_all(NULL);
	}
	return 0;
}
