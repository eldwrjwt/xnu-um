/*
 * nulltrap: the pure round-trip cost of the cheapest BSD / Mach calls and of the commpage clocks (macOS only; built by
 * build.sh). The "distance to native" number: native macOS getppid is about 0.1-0.5 us.
 *
 *   nulltrap bench [SCALE]       every op: 7 batches, ns per op (median, min, max), and per op the Unix / Mach traps
 *                                and context switches the task took (task_info TASK_EVENTS_INFO deltas over all
 *                                batches). SCALE multiplies the batch sizes (default 1).
 *   nulltrap phase OP SECS       OP back to back for SECS seconds (for the host-side XNU_UM_SKAS_STATS windows: the
 *                                begin / end lines sit between the periodic dumps in console.log)
 *   nulltrap list
 * Ops: nop (empty loop: the loop itself), getppid (BSD null), task_self (task_self_trap, Mach trap -28; the send-right
 * urefs it adds are dropped with one mach_port_mod_refs per 1000 calls), reply_pair (mach_reply_port + mach_port_mod_refs
 * of the receive right: two Mach traps), mat (mach_absolute_time), cgt_mono (clock_gettime CLOCK_MONOTONIC),
 * cgt_uptime (clock_gettime CLOCK_UPTIME_RAW), gtod (gettimeofday), pipe_pair (write 1 byte + read it back, one thread:
 * two Unix calls), msg_self (mach_msg SEND|RCV of a header-only message to a port this task receives on: one trap).
 * Output: "@@PERF b nt_<op> MEDIAN ns n=7 min= max= note=unix=U mach=M csw=C per op" and
 * "@@PERF nt phase op= secs= n= ns_per= unix_per= mach_per= csw_per= begin/end" lines.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"

struct dtimespec { long tv_sec; long tv_nsec; };
struct dtimeval { long tv_sec; int tv_usec; };
int gettimeofday(struct dtimeval *, void *);
struct task_events { int faults, pageins, cow_faults, messages_sent, messages_received, syscalls_mach, syscalls_unix, csw; };
int task_info(mach_port_t, int, int *, unsigned int *);
#define TASK_EVENTS_INFO 2
#define RTLD_DEFAULT ((void *)-2)
void *dlsym(void *, const char *);
void *dlopen(const char *, int);
int strncmp(const char *, const char *, size_t);
#define CLOCK_MONOTONIC  6
#define CLOCK_UPTIME_RAW 8
#define MACH_PORT_RIGHT_SEND 0

typedef mach_port_name_t (*trapfn)(void);
typedef kern_return_t (*modrefs_fn)(mach_port_t, mach_port_name_t, unsigned int, int);
typedef int (*cgt_fn)(int, struct dtimespec *);
static trapfn p_task_self, p_reply_port;
static modrefs_fn p_mod_refs;
static cgt_fn p_cgt;

static struct mach_timebase_info tb;
static uint64_t now_ns(void) { return mach_absolute_time() * tb.numer / tb.denom; }
static volatile uint64_t g_sink;
static int g_pfd[2];
static mach_port_t g_port;

static void events(struct task_events *e)
{
	unsigned int cnt = sizeof(*e) / sizeof(int);
	memset(e, 0, sizeof(*e));
	task_info(mach_task_self(), TASK_EVENTS_INFO, (int *)e, &cnt);
}

static int op_nop(long n)
{
	for (long i = 0; i < n; i++)
		__asm__ volatile("" ::: "memory");
	return 0;
}

static int op_getppid(long n)
{
	for (long i = 0; i < n; i++)
		g_sink += (uint64_t)getppid();
	return 0;
}

static int op_task_self(long n)
{
	mach_port_name_t t = 0;
	long k = 0;
	for (long i = 0; i < n; i++) {
		t = p_task_self();
		if (++k == 1000) {
			p_mod_refs(mach_task_self(), t, MACH_PORT_RIGHT_SEND, -1000);
			k = 0;
		}
	}
	if (k)
		p_mod_refs(mach_task_self(), t, MACH_PORT_RIGHT_SEND, (int)-k);
	return 0;
}

static int op_reply_pair(long n)
{
	for (long i = 0; i < n; i++) {
		mach_port_name_t p = p_reply_port();
		if (p == MACH_PORT_NULL || p_mod_refs(mach_task_self(), p, MACH_PORT_RIGHT_RECEIVE, -1) != 0)
			return -1;
	}
	return 0;
}

static int op_mat(long n)
{
	for (long i = 0; i < n; i++)
		g_sink += mach_absolute_time();
	return 0;
}

static int cgt(int clk, long n)
{
	struct dtimespec ts;
	for (long i = 0; i < n; i++) {
		if (p_cgt(clk, &ts) != 0)
			return -1;
		g_sink += (uint64_t)ts.tv_nsec;
	}
	return 0;
}
static int op_cgt_mono(long n) { return cgt(CLOCK_MONOTONIC, n); }
static int op_cgt_uptime(long n) { return cgt(CLOCK_UPTIME_RAW, n); }

static int op_gtod(long n)
{
	struct dtimeval tv;
	for (long i = 0; i < n; i++) {
		if (gettimeofday(&tv, NULL) != 0)
			return -1;
		g_sink += (uint64_t)tv.tv_usec;
	}
	return 0;
}

static int op_pipe_pair(long n)
{
	char c = 'x';
	for (long i = 0; i < n; i++)
		if (write(g_pfd[1], &c, 1) != 1 || read(g_pfd[0], &c, 1) != 1)
			return -1;
	return 0;
}

static int op_msg_self(long n)
{
	struct { mach_msg_header_t h; char pad[64]; } m;
	for (long i = 0; i < n; i++) {
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
		m.h.msgh_size = sizeof(mach_msg_header_t);
		m.h.msgh_remote_port = g_port;
		m.h.msgh_local_port = MACH_PORT_NULL;
		m.h.msgh_voucher_port = MACH_PORT_NULL;
		m.h.msgh_id = 7;
		if (mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(mach_msg_header_t), sizeof m, g_port, 0, 0) != 0)
			return -1;
	}
	return 0;
}

/*
 * WindowServer / daemon hot calls (coordinator 2026-12-24 21:5x: GPU boots 264/265, runtime's shutdown samples), all
 * looked up with dlsym so the stub libSystem needs no change:
 *   qos_self   pthread_set_qos_class_self_np alternating UTILITY / DEFAULT: one __bsdthread_ctl(SET_SELF) each
 *   ovr_pair   on a dispatch worker: __bsdthread_ctl(QOS_OVERRIDE_DISPATCH, self, UI) + (QOS_OVERRIDE_RESET): two calls
 *   mkt_pair   mk_timer_arm (1000 s ahead) + mk_timer_cancel of one timer: two Mach traps
 *   ul_wake    __ulock_wake(UL_COMPARE_AND_WAIT) with no waiter (-ENOENT)
 *   ul_wait2   __ulock_wait2(UL_COMPARE_AND_WAIT) on a value mismatch (returns at once)
 *   ul_pp      ulock ping-pong with a helper thread: per op one wait + one wake on each side and two thread switches
 *   msg_rpc    Mach RPC to a server thread of this task (RCV, then SEND reply): client 1 trap, server 2 per op
 *   msg_rpc2   the same with the server replying and waiting in one SEND|RCV (mach_msg_server shape): 1 + 1 traps
 *   dq_async   dispatch_group_async_f of an empty function to the DEFAULT global queue (wait per batch): the
 *              _dispatch_root_queue_poke_slow / __workq_kernreturn(REQTHREADS) path; unix_per = pokes per item
 *   wq_req     __workq_kernreturn(WQOPS_QUEUE_REQTHREADS, 1, DEFAULT) directly (each wakes a worker that finds no work)
 */
typedef unsigned long uintptr_t;
typedef int (*bsdctl_fn)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef int (*wqk_fn)(int, void *, int, int);
typedef int (*qosself_fn)(unsigned int, int);
typedef mach_port_name_t (*mkcreate_fn)(void);
typedef kern_return_t (*mkarm_fn)(mach_port_name_t, uint64_t);
typedef kern_return_t (*mkcancel_fn)(mach_port_name_t, uint64_t *);
typedef int (*ulw2_fn)(uint32_t, void *, uint64_t, uint64_t, uint64_t);
typedef int (*ulwk_fn)(uint32_t, void *, uint64_t);
typedef void *(*gq_fn)(long, unsigned long);
typedef void *(*gcreate_fn)(void);
typedef void (*gasync_fn)(void *, void *, void *, void (*)(void *));
typedef long (*gwait_fn)(void *, uint64_t);
static bsdctl_fn p_bsdctl;
static wqk_fn p_wqk;
static qosself_fn p_qosself;
static mkcreate_fn p_mkcreate;
static mkarm_fn p_mkarm;
static mkcancel_fn p_mkcancel;
static ulw2_fn p_ulw2;
static ulwk_fn p_ulwk;
static gq_fn p_gq;
static gcreate_fn p_gcreate;
static gasync_fn p_gasync;
static gwait_fn p_gwait;
static trapfn p_thread_self;

#define BSDTHREAD_CTL_QOS_OVERRIDE_RESET    0x200
#define BSDTHREAD_CTL_QOS_OVERRIDE_DISPATCH 0x400
#define WQOPS_QUEUE_REQTHREADS              0x020
#define PP_UI      0x20ffu  /* _pthread_priority_make_from_thread_qos(THREAD_QOS_USER_INTERACTIVE, 0, 0) */
#define PP_DEFAULT 0x08ffu  /* ... (THREAD_QOS_DEFAULT, 0, 0) */
#define QOS_CLASS_UTILITY 0x11
#define QOS_CLASS_DEFAULT 0x15
#define UL_COMPARE_AND_WAIT 1
#define ULF_NO_ERRNO 0x01000000
#define DISPATCH_TIME_FOREVER (~0ul)
static void *g_group;
static mach_port_name_t g_timer;

static int op_qos_self(long n)
{
	for (long i = 0; i < n; i++)
		if (p_qosself((i & 1) ? QOS_CLASS_DEFAULT : QOS_CLASS_UTILITY, 0) != 0)
			return -1;
	return p_qosself(QOS_CLASS_DEFAULT, 0);
}

struct wctx { long n; int rc, err; };
static void ovr_worker(void *v)
{
	struct wctx *c = v;
	mach_port_name_t me = p_thread_self();
	for (long i = 0; i < c->n; i++) {
		if (p_bsdctl(BSDTHREAD_CTL_QOS_OVERRIDE_DISPATCH, me, PP_UI, 0) != 0 ||
		    p_bsdctl(BSDTHREAD_CTL_QOS_OVERRIDE_RESET, 0, 0, 0) != 0) {
			c->rc = -1;
			c->err = errno;
			break;
		}
	}
	p_mod_refs(mach_task_self(), me, MACH_PORT_RIGHT_SEND, -1);
}
static int op_ovr_pair(long n)
{
	struct wctx c = { n, 0, 0 };
	p_gasync(g_group, p_gq(QOS_CLASS_DEFAULT, 0), &c, ovr_worker);
	p_gwait(g_group, DISPATCH_TIME_FOREVER);
	if (c.rc)
		errno = c.err;
	return c.rc;
}

static int op_mkt_pair(long n)
{
	uint64_t far = mach_absolute_time() + 1000ull * 1000000000ull * tb.denom / tb.numer;
	for (long i = 0; i < n; i++)
		if (p_mkarm(g_timer, far) != 0 || p_mkcancel(g_timer, NULL) != 0)
			return -1;
	return 0;
}

static volatile uint32_t g_ulw;
static int op_ul_wake(long n)
{
	for (long i = 0; i < n; i++) {
		int r = p_ulwk(UL_COMPARE_AND_WAIT | ULF_NO_ERRNO, (void *)&g_ulw, 0);
		if (r != 0 && r != -2)   /* -ENOENT: no waiter */
			return -1;
	}
	return 0;
}

static int op_ul_wait2(long n)
{
	g_ulw = 0;
	for (long i = 0; i < n; i++)
		if (p_ulw2(UL_COMPARE_AND_WAIT | ULF_NO_ERRNO, (void *)&g_ulw, 1, 0, 0) < 0)
			return -1;
	return 0;
}

/* ping-pong word: 0 = helper's turn to wait, 1 = main posted, helper answers by writing 2 */
static volatile uint32_t g_pp, g_pp_stop;
static pthread_t g_pp_th;
static void *pp_helper(void *v)
{
	(void)v;
	for (;;) {
		uint32_t x = __atomic_load_n(&g_pp, __ATOMIC_ACQUIRE);
		if (x != 1) {
			if (g_pp_stop)
				return NULL;
			p_ulw2(UL_COMPARE_AND_WAIT | ULF_NO_ERRNO, (void *)&g_pp, x, 0, 0);
			continue;
		}
		__atomic_store_n(&g_pp, 2, __ATOMIC_RELEASE);
		p_ulwk(UL_COMPARE_AND_WAIT | ULF_NO_ERRNO, (void *)&g_pp, 0);
	}
}
static int op_ul_pp(long n)
{
	if (!g_pp_th && pthread_create(&g_pp_th, NULL, pp_helper, NULL) != 0)
		return -1;
	for (long i = 0; i < n; i++) {
		__atomic_store_n(&g_pp, 1, __ATOMIC_RELEASE);
		p_ulwk(UL_COMPARE_AND_WAIT | ULF_NO_ERRNO, (void *)&g_pp, 0);
		while (__atomic_load_n(&g_pp, __ATOMIC_ACQUIRE) == 1)
			p_ulw2(UL_COMPARE_AND_WAIT | ULF_NO_ERRNO, (void *)&g_pp, 1, 0, 0);
	}
	return 0;
}

/*
 * msg_rpc / msg_rpc2: Mach RPC with a server thread in the same task (perfbench's mach_msg_rpc shape). The client
 * does one SEND|RCV trap per op (request + wait for the reply on its own reply port, MAKE_SEND_ONCE).
 *   msg_rpc:  the server receives (RCV) and then replies (SEND): two traps per op on the server side.
 *   msg_rpc2: the server replies and waits for the next request in one SEND|RCV trap (mach_msg_server's shape), so
 *             both directions can hand off directly from the sender to a waiting receiver.
 */
struct rpcm { mach_msg_header_t h; char pad[64]; };
static mach_port_t g_rpc_srv[2], g_rpc_reply[2];   /* per shape: each server owns its own request port */
static pthread_t g_rpc_th[2];
static void *rpc_server(void *v)
{
	int combined = (int)(long)v;
	struct rpcm m;
	m.h.msgh_size = 0;
	if (mach_msg(&m.h, MACH_RCV_MSG, 0, sizeof m, g_rpc_srv[combined], 0, 0) != 0)
		return NULL;
	for (;;) {
		mach_port_t to = m.h.msgh_remote_port;
		int id = m.h.msgh_id;
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
		m.h.msgh_size = sizeof(mach_msg_header_t);
		m.h.msgh_remote_port = to;
		m.h.msgh_local_port = MACH_PORT_NULL;
		m.h.msgh_voucher_port = MACH_PORT_NULL;
		m.h.msgh_id = id + 100;
		if (combined) {
			if (mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(mach_msg_header_t), sizeof m, g_rpc_srv[combined], 0, 0) != 0)
				return NULL;
		} else {
			if (mach_msg(&m.h, MACH_SEND_MSG, sizeof(mach_msg_header_t), 0, 0, 0, 0) != 0)
				return NULL;
			m.h.msgh_size = 0;
			if (mach_msg(&m.h, MACH_RCV_MSG, 0, sizeof m, g_rpc_srv[combined], 0, 0) != 0)
				return NULL;
		}
	}
}
static int rpc_call(int c)
{
	struct rpcm m;
	m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.h.msgh_size = sizeof(mach_msg_header_t);
	m.h.msgh_remote_port = g_rpc_srv[c];
	m.h.msgh_local_port = g_rpc_reply[c];
	m.h.msgh_voucher_port = MACH_PORT_NULL;
	m.h.msgh_id = 1;
	return mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(mach_msg_header_t), sizeof m, g_rpc_reply[c], 0, 0);
}
static int rpc_op(long n, int combined)
{
	/* each shape has its own request / reply ports and its own server thread (started on first use) */
	if (g_rpc_srv[combined] == MACH_PORT_NULL &&
	    (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &g_rpc_srv[combined]) != 0 ||
	     mach_port_insert_right(mach_task_self(), g_rpc_srv[combined], g_rpc_srv[combined], MACH_MSG_TYPE_MAKE_SEND) != 0 ||
	     mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &g_rpc_reply[combined]) != 0))
		return -1;
	if (!g_rpc_th[combined]) {
		if (pthread_create(&g_rpc_th[combined], NULL, rpc_server, (void *)(long)combined) != 0)
			return -1;
	}
	for (long i = 0; i < n; i++)
		if (rpc_call(combined) != 0)
			return -1;
	return 0;
}
static int op_msg_rpc(long n) { return rpc_op(n, 0); }
static int op_msg_rpc2(long n) { return rpc_op(n, 1); }

static void noop(void *v) { (void)v; }
static int op_dq_async(long n)
{
	void *q = p_gq(QOS_CLASS_DEFAULT, 0);
	for (long i = 0; i < n; i++)
		p_gasync(g_group, q, NULL, noop);
	p_gwait(g_group, DISPATCH_TIME_FOREVER);
	return 0;
}

static int op_wq_req(long n)
{
	for (long i = 0; i < n; i++)
		if (p_wqk(WQOPS_QUEUE_REQTHREADS, NULL, 1, (int)PP_DEFAULT) != 0)
			return -1;
	return 0;
}

/*
 * IORegistry RPCs (coordinator 23:0x: WindowServer's IOHIDEventServicePlugin CopyProperty ->
 * IORegistryEntrySearchCFProperty while typing). Target: the first IOHIDEventService, else IOHIDDevice, else
 * IOHIDSystem, else the registry root (text boots have no HID); its class is printed by `nulltrap list`.
 *   io_get     IORegistryEntryCreateCFProperty(IOClass): one MIG RPC, small OSString serialized
 *   io_miss    IORegistryEntryCreateCFProperty of an absent key: the RPC without the serialize work
 *   io_search  IORegistryEntrySearchCFProperty(absent key, IOService plane, recursive | parents): the plugin's
 *              CopyProperty miss case, the kernel walks to the root
 *   io_all     IORegistryEntryCreateCFProperties: the whole property table serialized (OSSerialize scaling)
 */
typedef const void *cfref;
typedef cfref (*cfstr_fn)(const void *, const char *, uint32_t);
typedef void (*cfrel_fn)(cfref);
typedef void *(*iomatch_fn)(const char *);
typedef unsigned int (*iogetsvc_fn)(unsigned int, void *);
typedef unsigned int (*ioroot_fn)(unsigned int);
typedef cfref (*iocreate_fn)(unsigned int, cfref, const void *, uint32_t);
typedef cfref (*iosearch_fn)(unsigned int, const char *, cfref, const void *, uint32_t);
typedef kern_return_t (*ioprops_fn)(unsigned int, void **, const void *, uint32_t);
typedef kern_return_t (*ioclass_fn)(unsigned int, char *);
static cfrel_fn p_cfrel;
static iocreate_fn p_iocreate;
static iosearch_fn p_iosearch;
static ioprops_fn p_ioprops;
static ioclass_fn p_ioclass;
static unsigned int g_ioent;
static cfref g_k_class, g_k_absent;
static char g_ioent_class[128];
static int g_io_tried;

static int io_init(void)
{
	if (g_io_tried)
		return g_ioent != 0;
	g_io_tried = 1;
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 1);
	void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", 1);
	if (!cf || !io)
		return 0;
	cfstr_fn mk = (cfstr_fn)dlsym(cf, "CFStringCreateWithCString");
	p_cfrel = (cfrel_fn)dlsym(cf, "CFRelease");
	iomatch_fn match = (iomatch_fn)dlsym(io, "IOServiceMatching");
	iogetsvc_fn getsvc = (iogetsvc_fn)dlsym(io, "IOServiceGetMatchingService");
	ioroot_fn root = (ioroot_fn)dlsym(io, "IORegistryGetRootEntry");
	p_iocreate = (iocreate_fn)dlsym(io, "IORegistryEntryCreateCFProperty");
	p_iosearch = (iosearch_fn)dlsym(io, "IORegistryEntrySearchCFProperty");
	p_ioprops = (ioprops_fn)dlsym(io, "IORegistryEntryCreateCFProperties");
	p_ioclass = (ioclass_fn)dlsym(io, "IOObjectGetClass");
	if (!mk || !p_cfrel || !match || !getsvc || !root || !p_iocreate || !p_iosearch || !p_ioprops || !p_ioclass)
		return 0;
	g_k_class = mk(NULL, "IOClass", 0x08000100);
	g_k_absent = mk(NULL, "XnuUmPerfNoSuchKey", 0x08000100);
	static const char *const cls[] = { "IOHIDEventService", "IOHIDDevice", "IOHIDSystem" };
	for (unsigned i = 0; i < 3 && !g_ioent; i++)
		g_ioent = getsvc(0, match(cls[i]));
	if (!g_ioent)
		g_ioent = root(0);
	if (g_ioent && p_ioclass(g_ioent, g_ioent_class) != 0)
		g_ioent_class[0] = 0;
	return g_ioent != 0 && g_k_class && g_k_absent;
}
static int op_io_get(long n)
{
	for (long i = 0; i < n; i++) {
		cfref v = p_iocreate(g_ioent, g_k_class, NULL, 0);
		if (!v)
			return -1;
		p_cfrel(v);
	}
	return 0;
}
static int op_io_miss(long n)
{
	for (long i = 0; i < n; i++)
		if (p_iocreate(g_ioent, g_k_absent, NULL, 0) != NULL)
			return -1;
	return 0;
}
static int op_io_search(long n)
{
	for (long i = 0; i < n; i++)
		if (p_iosearch(g_ioent, "IOService", g_k_absent, NULL, 3) != NULL)
			return -1;
	return 0;
}
static int op_io_all(long n)
{
	for (long i = 0; i < n; i++) {
		void *d = NULL;
		if (p_ioprops(g_ioent, &d, NULL, 0) != 0 || !d)
			return -1;
		p_cfrel(d);
	}
	return 0;
}

/*
 * nulltrap starve SECS NBUSY (runtime relay 22:0x: akd's pri-4 thread RUN but not running for a whole sample):
 * does a runnable background-QoS (base pri 4) thread make progress while NBUSY default-QoS threads spin? A solo
 * calibration of the bg loop first (1 s), then the bg thread and NBUSY spinners for SECS s. Native XNU timeshare
 * decays busy threads' sched_pri with usage (and a runnable BG thread adds 1 to the FG/DF load), so the bg thread
 * should get some CPU; 0 progress for seconds means our scheduler is not decaying (sched_tick / maintenance).
 * Output: "@@PERF nt starve nbusy= secs= solo_ips= bg_ips= ratio= maxgap_ms= persec=a,b,.. busy_ips=".
 */
#define QOS_CLASS_BACKGROUND 0x09
#define STARVE_MAXS 120
static volatile int g_st_stop;
static struct { volatile long v; char pad[120]; } g_st_busy[64] __attribute__((aligned(128)));   /* one line pair each: no false sharing */
static long g_st_persec[STARVE_MAXS];
static uint64_t g_st_maxgap, g_st_t0;
static long g_st_iters;
static void *st_busy(void *v)
{
	long k = (long)v;
	while (!g_st_stop)
		for (int i = 0; i < 10000; i++)
			g_st_busy[k].v++;
	return NULL;
}
static void *st_bg(void *v)
{
	(void)v;
	if (p_qosself)
		p_qosself(QOS_CLASS_BACKGROUND, 0);
	uint64_t last = now_ns();
	while (!g_st_stop) {
		for (int i = 0; i < 10000; i++)
			g_sink++;
		uint64_t t = now_ns();
		if (t - last > g_st_maxgap)
			g_st_maxgap = t - last;
		last = t;
		g_st_iters += 10000;
		long s = (long)((t - g_st_t0) / 1000000000ull);
		if (s >= 0 && s < STARVE_MAXS)
			g_st_persec[s] += 10000;
	}
	return NULL;
}
static void starve(double secs, int nbusy)
{
	pthread_t bt[64], bg;
	if (nbusy > 64)
		nbusy = 64;
	if (secs > STARVE_MAXS)
		secs = STARVE_MAXS;
	/* solo calibration */
	g_st_stop = 0;
	g_st_t0 = now_ns();
	if (pthread_create(&bg, NULL, st_bg, NULL) != 0)
		return;
	usleep(1000000);
	g_st_stop = 1;
	pthread_join(bg, NULL);
	double solo = (double)g_st_iters / ((double)(now_ns() - g_st_t0) / 1e9);
	g_st_iters = 0;
	g_st_maxgap = 0;
	memset(g_st_persec, 0, sizeof g_st_persec);
	g_st_stop = 0;
	for (int k = 0; k < nbusy; k++)
		if (pthread_create(&bt[k], NULL, st_busy, (void *)(long)k) != 0)
			return;
	usleep(200000);
	g_st_t0 = now_ns();
	if (pthread_create(&bg, NULL, st_bg, NULL) != 0)
		return;
	usleep((unsigned int)(secs * 1e6));
	g_st_stop = 1;
	uint64_t t1 = now_ns();
	pthread_join(bg, NULL);
	long busy = 0;
	for (int k = 0; k < nbusy; k++) {
		pthread_join(bt[k], NULL);
		busy += g_st_busy[k].v;
	}
	double el = (double)(t1 - g_st_t0) / 1e9;
	char ps[STARVE_MAXS * 8];
	int o = 0;
	for (int s = 0; s < (int)secs && o < (int)sizeof ps - 16; s++)
		o += snprintf(ps + o, sizeof ps - (size_t)o, "%s%.0f", s ? "," : "", 100.0 * (double)g_st_persec[s] / (solo > 0 ? solo : 1));
	dprintf(1, "@@PERF nt starve nbusy=%d secs=%.1f solo_ips=%.0f bg_ips=%.0f ratio=%.4f maxgap_ms=%.1f persec_pct=%s busy_ips=%.0f\n",
	    nbusy, el, solo, (double)g_st_iters / el, solo > 0 ? (double)g_st_iters / el / solo : 0, (double)g_st_maxgap / 1e6, ps,
	    (double)busy / el);
}

struct op { const char *name; int (*fn)(long); long n; };
static const struct op ops[] = {
	{ "nop", op_nop, 1000000 },       { "getppid", op_getppid, 20000 },       { "task_self", op_task_self, 20000 },
	{ "reply_pair", op_reply_pair, 10000 }, { "mat", op_mat, 1000000 },      { "cgt_mono", op_cgt_mono, 1000000 },
	{ "cgt_uptime", op_cgt_uptime, 1000000 }, { "gtod", op_gtod, 1000000 },  { "pipe_pair", op_pipe_pair, 10000 },
	{ "msg_self", op_msg_self, 10000 },
	{ "qos_self", op_qos_self, 10000 },     { "ovr_pair", op_ovr_pair, 5000 },     { "mkt_pair", op_mkt_pair, 5000 },
	{ "ul_wake", op_ul_wake, 10000 },       { "ul_wait2", op_ul_wait2, 10000 },    { "ul_pp", op_ul_pp, 2000 },
	{ "dq_async", op_dq_async, 5000 },
	{ "msg_rpc", op_msg_rpc, 2000 },        { "msg_rpc2", op_msg_rpc2, 2000 },
	{ "io_get", op_io_get, 2000 },          { "io_miss", op_io_miss, 2000 },       { "io_search", op_io_search, 2000 },
	{ "io_all", op_io_all, 500 },
	{ "wq_req", op_wq_req, 2000 },          /* last: each call wakes a dispatch worker that finds no work */
};
#define NOPS (sizeof(ops) / sizeof(ops[0]))

static const struct op *find(const char *name)
{
	for (unsigned i = 0; i < NOPS; i++)
		if (strcmp(ops[i].name, name) == 0)
			return &ops[i];
	return NULL;
}

static int usable(const struct op *o)
{
	if (strcmp(o->name, "task_self") == 0)
		return p_task_self && p_mod_refs;
	if (strcmp(o->name, "reply_pair") == 0)
		return p_reply_port && p_mod_refs;
	if (strncmp(o->name, "cgt_", 4) == 0)
		return p_cgt != NULL;
	if (strcmp(o->name, "qos_self") == 0)
		return p_qosself != NULL;
	if (strcmp(o->name, "ovr_pair") == 0)
		return p_bsdctl && p_thread_self && p_mod_refs && p_gq && g_group && p_gasync && p_gwait;
	if (strcmp(o->name, "mkt_pair") == 0)
		return p_mkarm && p_mkcancel && g_timer != MACH_PORT_NULL;
	if (strncmp(o->name, "ul_", 3) == 0)
		return p_ulw2 && p_ulwk;
	if (strcmp(o->name, "dq_async") == 0)
		return p_gq && g_group && p_gasync && p_gwait;
	if (strncmp(o->name, "io_", 3) == 0)
		return io_init();
	if (strcmp(o->name, "wq_req") == 0)
		return p_wqk && p_gq && g_group && p_gasync && p_gwait;   /* dispatch has set the workqueue up by then */
	return 1;
}

static void sort(double *v, int k)
{
	for (int i = 1; i < k; i++)
		for (int j = i; j > 0 && v[j] < v[j - 1]; j--) {
			double t = v[j];
			v[j] = v[j - 1];
			v[j - 1] = t;
		}
}

static void bench(const struct op *o, long scale)
{
	double v[7];
	long n = o->n * scale, tot = 0;
	struct task_events a, b;
	o->fn(n / 10 + 1);   /* warm-up: binds the stubs, faults the code in */
	events(&a);
	for (int k = 0; k < 7; k++) {
		uint64_t t0 = now_ns();
		if (o->fn(n) != 0) {
			dprintf(1, "@@PERF e nt_%s op failed errno=%d\n", o->name, errno);
			return;
		}
		v[k] = (double)(now_ns() - t0) / (double)n;
		tot += n;
	}
	events(&b);
	sort(v, 7);
	dprintf(1, "@@PERF b nt_%s %.1f ns n=7 min=%.1f max=%.1f note=unix=%.3f_mach=%.3f_csw=%.3f_faults=%.4f_per_op\n",
	    o->name, v[3], v[0], v[6], (double)(b.syscalls_unix - a.syscalls_unix) / (double)tot,
	    (double)(b.syscalls_mach - a.syscalls_mach) / (double)tot, (double)(b.csw - a.csw) / (double)tot,
	    (double)(b.faults - a.faults) / (double)tot);
}

static void phase(const struct op *o, double secs)
{
	struct task_events a, b;
	long chunk = o->n / 10 + 1, n = 0;
	o->fn(chunk);
	events(&a);
	uint64_t t0 = now_ns(), t1;
	dprintf(1, "@@PERF nt phase begin op=%s t=%.3f\n", o->name, (double)t0 / 1e9);
	do {
		if (o->fn(chunk) != 0) {
			dprintf(1, "@@PERF e nt_phase_%s op failed errno=%d\n", o->name, errno);
			break;
		}
		n += chunk;
		t1 = now_ns();
	} while ((double)(t1 - t0) / 1e9 < secs);
	events(&b);
	dprintf(1, "@@PERF nt phase end op=%s t=%.3f secs=%.3f n=%ld ns_per=%.1f unix_per=%.3f mach_per=%.3f csw_per=%.4f\n",
	    o->name, (double)t1 / 1e9, (double)(t1 - t0) / 1e9, n, (double)(t1 - t0) / (double)n,
	    (double)(b.syscalls_unix - a.syscalls_unix) / (double)n, (double)(b.syscalls_mach - a.syscalls_mach) / (double)n,
	    (double)(b.csw - a.csw) / (double)n);
}

int main(int argc, char **argv)
{
	mach_timebase_info(&tb);
	p_task_self = (trapfn)dlsym(RTLD_DEFAULT, "task_self_trap");
	p_reply_port = (trapfn)dlsym(RTLD_DEFAULT, "mach_reply_port");
	p_mod_refs = (modrefs_fn)dlsym(RTLD_DEFAULT, "mach_port_mod_refs");
	p_cgt = (cgt_fn)dlsym(RTLD_DEFAULT, "clock_gettime");
	p_bsdctl = (bsdctl_fn)dlsym(RTLD_DEFAULT, "__bsdthread_ctl");
	p_wqk = (wqk_fn)dlsym(RTLD_DEFAULT, "__workq_kernreturn");
	p_qosself = (qosself_fn)dlsym(RTLD_DEFAULT, "pthread_set_qos_class_self_np");
	p_mkcreate = (mkcreate_fn)dlsym(RTLD_DEFAULT, "mk_timer_create");
	p_mkarm = (mkarm_fn)dlsym(RTLD_DEFAULT, "mk_timer_arm");
	p_mkcancel = (mkcancel_fn)dlsym(RTLD_DEFAULT, "mk_timer_cancel");
	p_ulw2 = (ulw2_fn)dlsym(RTLD_DEFAULT, "__ulock_wait2");
	p_ulwk = (ulwk_fn)dlsym(RTLD_DEFAULT, "__ulock_wake");
	p_gq = (gq_fn)dlsym(RTLD_DEFAULT, "dispatch_get_global_queue");
	p_gcreate = (gcreate_fn)dlsym(RTLD_DEFAULT, "dispatch_group_create");
	p_gasync = (gasync_fn)dlsym(RTLD_DEFAULT, "dispatch_group_async_f");
	p_gwait = (gwait_fn)dlsym(RTLD_DEFAULT, "dispatch_group_wait");
	p_thread_self = (trapfn)dlsym(RTLD_DEFAULT, "mach_thread_self");
	if (p_gcreate)
		g_group = p_gcreate();
	if (p_mkcreate)
		g_timer = p_mkcreate();
	if (pipe(g_pfd) != 0 || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &g_port) != 0) {
		dprintf(1, "@@PERF e nt setup errno=%d\n", errno);
		return 1;
	}
	const char *mode = argc > 1 ? argv[1] : "bench";
	if (strcmp(mode, "list") == 0) {
		for (unsigned i = 0; i < NOPS; i++)
			dprintf(1, "%s%s\n", ops[i].name, usable(&ops[i]) ? "" : " (symbol missing)");
		if (io_init())
			dprintf(1, "@@PERF nt io target class=%s\n", g_ioent_class);
		return 0;
	}
	if (strcmp(mode, "bench") == 0) {
		long scale = argc > 2 ? strtol(argv[2], NULL, 10) : 1;
		for (unsigned i = 0; i < NOPS; i++) {
			if (!usable(&ops[i])) {
				dprintf(1, "@@PERF e nt_%s symbol missing\n", ops[i].name);
				continue;
			}
			bench(&ops[i], scale < 1 ? 1 : scale);
		}
		return 0;
	}
	if (strcmp(mode, "phase") == 0 && argc > 3) {
		const struct op *o = find(argv[2]);
		if (!o || !usable(o)) {
			dprintf(1, "@@PERF e nt phase: unknown or unusable op %s\n", argv[2]);
			return 2;
		}
		phase(o, (double)strtol(argv[3], NULL, 10));
		return 0;
	}
	if (strcmp(mode, "starve") == 0 && argc > 3) {
		starve((double)strtol(argv[2], NULL, 10), (int)strtol(argv[3], NULL, 10));
		return 0;
	}
	dprintf(1, "usage: nulltrap bench [SCALE] | phase OP SECS | starve SECS NBUSY | list\n");
	return 2;
}
