/*
 * umresize: the guest half of viewer resize (include/um/dev_display.h 1.3, UMDISP_HOST_RESIZE). A LaunchAgent in the
 * user's GUI session (org.xnu-um.umresize.plist) that switches the display to the mode the host made preferred when
 * a viewer sent SetDesktopSize (RFB ExtendedDesktopSize), so the guest's desktop follows the viewer's window.
 *   - UMFramebuffer (drivers/UMDisplay/UMFramebuffer.cpp) publishes "xnu-um,preferred-mode" (width << 16 | height)
 *     and "xnu-um,viewer-resized", and sends kIOMessageServicePropertyChange when the preferred mode changes.
 *   - umresize sleeps in mach_msg on an IOKit interest notification for UMFramebuffer: no polling, no CPU while
 *     idle, no AppKit. It works with or without the clipboard (clip=0).
 *   - Each switch runs in a child ("umresize --set W H") with plain CoreGraphics. Never in this process:
 *     CoreGraphics stops updating the display state of a process that reconfigured the display, so a follower
 *     that switches itself sees only its first change (gpu STATUS round 18, boots 194-200).
 *   - The next child is pre-started ("umresize --warm": spawned, CoreGraphics loaded, not yet connected to
 *     WindowServer) and gets the size on a pipe, so spawn and framework loading are off the request's path. It is
 *     started only while no switch runs; a warm child that fails is retried once in a fresh --set child.
 *   - At start it switches to the viewer's size if a viewer resized before the session came up.
 * With no UMFramebuffer, or a host without viewer resize (resize=0, the default), it exits 0 at once and launchd
 * leaves it stopped. The log (stderr) has sizes and timings only.
 *   umresize             run (the LaunchAgent); --cold: no pre-started child; --ab: alternate cold and warm
 *                        switches (measurement only)
 *   umresize --probe     print the published state, exit (0: resize on)
 *   umresize --set W H   switch the main display to its W x H mode permanently (CGBeginDisplayConfiguration,
 *                        CGConfigureDisplayWithDisplayMode, CGCompleteDisplayConfiguration kCGConfigurePermanently),
 *                        waiting up to 5 s for WindowServer to list the mode; exit 0 switched or already there
 *   umresize --warm      the pre-started child: reads "W H\n" on stdin, then does what --set does
 * No SDK and no architecture-specific code: the declarations are below, build.sh links against stub dylibs with the
 * real install names; CoreGraphics is dlopen'ed by the child only.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stddef.h>
#include <stdint.h>

typedef unsigned int mach_port_t;
typedef int kern_return_t;
typedef mach_port_t io_object_t, io_service_t, io_registry_entry_t;
typedef const void *CFTypeRef;
typedef const void *CFStringRef;
typedef long CFIndex;
typedef long ssize_t;
typedef int pid_t;
typedef struct IONotificationPort *IONotificationPortRef;
typedef void (*IOServiceInterestCallback)(void *refcon, io_service_t service, uint32_t messageType, void *arg);

typedef struct {
	uint32_t msgh_bits, msgh_size;
	mach_port_t msgh_remote_port, msgh_local_port, msgh_voucher_port;
	int32_t msgh_id;
} mach_msg_header_t;
#define MACH_RCV_MSG        0x00000002
#define MACH_RCV_TIMEOUT    0x00000100
#define MACH_RCV_TIMED_OUT  0x10004003
#define MACH_RCV_TOO_LARGE  0x10004004

void *dlopen(const char *path, int mode);
void *dlsym(void *handle, const char *name);
int usleep(unsigned int us);
ssize_t write(int fd, const void *buf, size_t n);
int snprintf(char *s, size_t n, const char *fmt, ...);
int strcmp(const char *a, const char *b);
unsigned int getuid(void);
int posix_spawn(pid_t *pid, const char *path, const void *file_actions, const void *attr, char *const argv[],
                char *const envp[]);
pid_t waitpid(pid_t pid, int *status, int options);
char ***_NSGetEnviron(void);
#define WNOHANG 1
typedef void *posix_spawn_file_actions_t;   /* Darwin: an opaque pointer */
int posix_spawn_file_actions_init(posix_spawn_file_actions_t *fa);
int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *fa, int fd, int newfd);
int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *fa, int fd);
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *fa);
int pipe(int fds[2]);
int close(int fd);
ssize_t read(int fd, void *buf, size_t n);
int fcntl(int fd, int cmd, ...);
#define F_SETFD 2
#define FD_CLOEXEC 1
void (*signal(int sig, void (*fn)(int)))(int);
#define SIGPIPE 13                          /* Darwin, all architectures */
#define SIG_IGN ((void (*)(int))1)
uint64_t mach_absolute_time(void);
kern_return_t mach_timebase_info(void *info);   /* struct { uint32_t numer, denom; } */
kern_return_t mach_msg(mach_msg_header_t *msg, int option, uint32_t send_size, uint32_t rcv_size, mach_port_t rcv_name,
                       uint32_t timeout, mach_port_t notify);

void *IOServiceMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t mainPort, const void *matching);
kern_return_t IOObjectRelease(io_object_t object);
CFTypeRef IORegistryEntryCreateCFProperty(io_registry_entry_t entry, CFStringRef key, CFTypeRef allocator,
                                          uint32_t options);
IONotificationPortRef IONotificationPortCreate(mach_port_t mainPort);
mach_port_t IONotificationPortGetMachPort(IONotificationPortRef notify);
kern_return_t IOServiceAddInterestNotification(IONotificationPortRef notifyPort, io_service_t service,
                                               const char *interestType, IOServiceInterestCallback callback,
                                               void *refCon, io_object_t *notification);
void IODispatchCalloutFromMessage(void *unused, mach_msg_header_t *msg, void *reference);

CFStringRef CFStringCreateWithBytes(CFTypeRef alloc, const uint8_t *bytes, CFIndex n, uint32_t enc, unsigned char ext);
unsigned char CFNumberGetValue(CFTypeRef number, CFIndex type, void *value);
unsigned char CFBooleanGetValue(CFTypeRef boolean);
CFIndex CFGetTypeID(CFTypeRef cf);
CFIndex CFBooleanGetTypeID(void);
CFIndex CFNumberGetTypeID(void);
void CFRelease(CFTypeRef cf);

#define RTLD_LAZY 1
#define kCFStringEncodingUTF8 0x08000100u
#define kCFNumberSInt64Type 4

static size_t slen(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	return n;
}

static void logf_(const char *m)
{
	write(2, m, slen(m));
}
#define LOG(...) do { char b_[384]; snprintf(b_, sizeof(b_), "umresize: " __VA_ARGS__); logf_(b_); } while (0)

static unsigned num(const char *s)
{
	unsigned v = 0;
	while (*s >= '0' && *s <= '9' && v < 100000)
		v = v * 10 + (unsigned)(*s++ - '0');
	return v;
}

/* ms since boot */
static uint64_t now_ms(void)
{
	static struct { uint32_t numer, denom; } tb;
	if (!tb.denom && (mach_timebase_info(&tb) != 0 || !tb.denom))
		tb.numer = tb.denom = 1;
	return mach_absolute_time() * tb.numer / tb.denom / 1000000u;
}

/* ---------------------------------------------------------------- the children: --set W H (cold), --warm */
typedef uint32_t CGDirectDisplayID;
struct cg {
	CGDirectDisplayID (*MainID)(void);
	CFTypeRef (*CopyMode)(CGDirectDisplayID);
	CFTypeRef (*CopyAll)(CGDirectDisplayID, CFTypeRef);
	size_t (*MW)(CFTypeRef), (*MH)(CFTypeRef), (*MPW)(CFTypeRef);
	int32_t (*Begin)(void **);
	int32_t (*Conf)(void *, CGDirectDisplayID, CFTypeRef, CFTypeRef);
	int32_t (*Complete)(void *, uint32_t);
	CFIndex (*ACount)(CFTypeRef);
	CFTypeRef (*AGet)(CFTypeRef, CFIndex);
};

/* dlopen + dlsym only, no CoreGraphics call: the WindowServer connection is made lazily by the first call, so a warm
 * child that has only loaded CoreGraphics should not be a WindowServer client that could hold up a reconfiguration
 * (WindowServer waits 0.25 s for each client that does not answer kCGSDisplayWillReconfigure). Never connect early,
 * and never switch in the agent itself: a process that reconfigured the display stops seeing later changes. */
static int cg_load(struct cg *g)
{
	void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY);
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
	if (!cg || !cf)
		return 1;
	g->MainID = (CGDirectDisplayID (*)(void))dlsym(cg, "CGMainDisplayID");
	g->CopyMode = (CFTypeRef (*)(CGDirectDisplayID))dlsym(cg, "CGDisplayCopyDisplayMode");
	g->CopyAll = (CFTypeRef (*)(CGDirectDisplayID, CFTypeRef))dlsym(cg, "CGDisplayCopyAllDisplayModes");
	g->MW = (size_t (*)(CFTypeRef))dlsym(cg, "CGDisplayModeGetWidth");
	g->MH = (size_t (*)(CFTypeRef))dlsym(cg, "CGDisplayModeGetHeight");
	g->MPW = (size_t (*)(CFTypeRef))dlsym(cg, "CGDisplayModeGetPixelWidth");
	g->Begin = (int32_t (*)(void **))dlsym(cg, "CGBeginDisplayConfiguration");
	g->Conf = (int32_t (*)(void *, CGDirectDisplayID, CFTypeRef, CFTypeRef))dlsym(cg, "CGConfigureDisplayWithDisplayMode");
	g->Complete = (int32_t (*)(void *, uint32_t))dlsym(cg, "CGCompleteDisplayConfiguration");
	g->ACount = (CFIndex (*)(CFTypeRef))dlsym(cf, "CFArrayGetCount");
	g->AGet = (CFTypeRef (*)(CFTypeRef, CFIndex))dlsym(cf, "CFArrayGetValueAtIndex");
	return !g->MainID || !g->CopyMode || !g->CopyAll || !g->MW || !g->MH || !g->MPW || !g->Begin || !g->Conf ||
	       !g->Complete || !g->ACount || !g->AGet;
}

/* Switch the main display to W x H permanently. t_up: the child's main; t_loaded: CoreGraphics loaded; t_req: the
 * request reached this child (t_loaded for a cold child). 0 switched or already W x H, 1 failed, 2 no such mode in 5 s */
static int cg_switch(const struct cg *g, unsigned w, unsigned h, int warm, uint64_t t_up, uint64_t t_loaded,
                     uint64_t t_req)
{
	uint64_t t1 = 0;
	for (int tries = 0; tries < 25; tries++) {   /* WindowServer re-reads the modes after the connect change */
		CGDirectDisplayID d = g->MainID();
		CFTypeRef cur = g->CopyMode(d);
		unsigned cw = cur ? (unsigned)g->MW(cur) : 0, ch = cur ? (unsigned)g->MH(cur) : 0;
		if (cur)
			CFRelease(cur);
		if (!t1)
			t1 = now_ms();   /* connected to WindowServer */
		if (cw == w && ch == h) {
			LOG("the display is %ux%u already\n", w, h);
			return 0;
		}
		CFTypeRef a = g->CopyAll(d, NULL);
		CFIndex n = a ? g->ACount(a) : 0;
		for (CFIndex i = 0; i < n; i++) {
			CFTypeRef m = g->AGet(a, i);
			if (g->MW(m) != w || g->MH(m) != h || g->MPW(m) != w)
				continue;
			void *cfg = NULL;
			uint64_t t2 = now_ms();
			int32_t e1 = g->Begin(&cfg), e2 = cfg ? g->Conf(cfg, d, m, NULL) : -1;
			int32_t e3 = cfg ? g->Complete(cfg, 2) : -1;   /* kCGConfigurePermanently */
			CFRelease(a);
			LOG("%ux%u -> %ux%u: begin %d configure %d complete %d (%s child up at %llu ms, CoreGraphics loaded "
			    "+%llu ms, request +%llu ms, connected +%llu ms, mode listed +%llu ms, switch %llu ms)\n", cw, ch, w,
			    h, (int)e1, (int)e2, (int)e3, warm ? "warm" : "cold", (unsigned long long)t_up,
			    (unsigned long long)(t_loaded - t_up), (unsigned long long)(t_req - t_up),
			    (unsigned long long)(t1 - t_req), (unsigned long long)(t2 - t1), (unsigned long long)(now_ms() - t2));
			return e3 == 0 ? 0 : 1;
		}
		if (a)
			CFRelease(a);
		usleep(200000);
	}
	LOG("no %ux%u mode in 5 s\n", w, h);
	return 2;
}

/* umresize --set W H */
static int set_mode(unsigned w, unsigned h)
{
	uint64_t t0 = now_ms();
	struct cg g;
	if (cg_load(&g))
		return 1;
	uint64_t t1 = now_ms();
	return cg_switch(&g, w, h, 0, t0, t1, t1);
}

/* umresize --warm: load CoreGraphics, then wait on stdin (a pipe from the agent) for one "W H\n" request. EOF
 * without a request (the agent exited) is exit 0. */
static int warm_child(void)
{
	uint64_t t0 = now_ms();
	struct cg g;
	if (cg_load(&g))
		return 1;
	uint64_t t1 = now_ms();
	char b[32];
	size_t n = 0;
	while (n < sizeof(b) - 1 && read(0, b + n, 1) == 1 && b[n] != '\n')
		n++;
	if (!n)
		return 0;
	b[n] = 0;
	size_t i = 0;
	while (b[i] && b[i] != ' ')
		i++;
	unsigned w = num(b), h = b[i] ? num(b + i + 1) : 0;
	if (!w || !h)
		return 1;
	return cg_switch(&g, w, h, 1, t0, t1, now_ms());
}

/* ---------------------------------------------------------------- the agent */
static CFStringRef cfstr(const char *s)
{
	return CFStringCreateWithBytes(NULL, (const uint8_t *)s, (CFIndex)slen(s), kCFStringEncodingUTF8, 0);
}

/* *pref: "xnu-um,preferred-mode" (0 none); return: 1 resize on, 0 off; *resized: "xnu-um,viewer-resized" */
static int read_state(io_service_t fb, uint32_t *pref, int *resized)
{
	static CFStringRef kOn, kPref, kResized;
	if (!kOn) {
		kOn = cfstr("xnu-um,viewer-resize");
		kPref = cfstr("xnu-um,preferred-mode");
		kResized = cfstr("xnu-um,viewer-resized");
	}
	int on = 0;
	*pref = 0;
	*resized = 0;
	CFTypeRef v = IORegistryEntryCreateCFProperty(fb, kOn, NULL, 0);
	if (v) {
		on = CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue(v);
		CFRelease(v);
	}
	if ((v = IORegistryEntryCreateCFProperty(fb, kPref, NULL, 0))) {
		int64_t x = 0;
		if (CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(v, kCFNumberSInt64Type, &x))
			*pref = (uint32_t)x;
		CFRelease(v);
	}
	if ((v = IORegistryEntryCreateCFProperty(fb, kResized, NULL, 0))) {
		*resized = CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue(v);
		CFRelease(v);
	}
	return on;
}

static void interest(void *refcon, io_service_t service, uint32_t type, void *arg)
{
	(void)refcon;
	(void)service;
	(void)type;
	(void)arg;   /* not dispatched: the agent re-reads the properties after any message */
}

struct follow {
	const char *self;
	uint32_t seen, want;         /* preferred mode last seen / still to switch to (w << 16 | h; 0 none) */
	pid_t child;                 /* the switch in progress */
	pid_t warm;                  /* a pre-started --warm child waiting on warm_fd, or 0 */
	int warm_fd;
	int child_warm, force_cold;  /* the switch in progress runs in a warm child; the next one must be cold */
	int ab;                      /* --ab (measurement only): odd switches cold, even ones warm */
	int nowarm;                  /* --cold: never pre-start */
	uint32_t child_mode;
	uint64_t spawned, failed, warmed, t_seen, t_spawn;
};

/* Pre-start the next switch child: spawn and loading CoreGraphics are then off the request's path. Only while no
 * switch runs, so it never competes with one for the CPU. */
static void spawn_warm(struct follow *f)
{
	int p[2];
	if (pipe(p) != 0)
		return;
	fcntl(p[1], F_SETFD, FD_CLOEXEC);   /* later children must not hold the write end */
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, p[0], 0);
	if (p[0] != 0)
		posix_spawn_file_actions_addclose(&fa, p[0]);
	char *av[] = { (char *)f->self, (char *)"--warm", NULL };
	int e = posix_spawn(&f->warm, f->self, &fa, NULL, av, *_NSGetEnviron());
	posix_spawn_file_actions_destroy(&fa);
	close(p[0]);
	if (e != 0) {
		close(p[1]);
		f->warm = 0;
		LOG("could not pre-start %s --warm (%d)\n", f->self, e);
		return;
	}
	f->warm_fd = p[1];
	f->warmed++;
}

static void follow_tick(struct follow *f, uint32_t pref)
{
	if (pref && pref != f->seen) {
		f->seen = pref;
		f->want = pref;
		f->t_seen = now_ms();
	}
	int st = 0;
	if (f->warm > 0 && waitpid(f->warm, &st, WNOHANG) == f->warm) {   /* died before it got a request */
		LOG("the pre-started child exited early (status %d)\n", st);
		close(f->warm_fd);
		f->warm = 0;
	}
	if (f->child > 0) {
		if (waitpid(f->child, &st, WNOHANG) != f->child)
			return;
		f->child = 0;
		if (st != 0)
			f->failed++;
		LOG("switch %llu (%s) done in %llu ms (exit %d)\n", (unsigned long long)f->spawned,
		    f->child_warm ? "warm" : "cold", (unsigned long long)(now_ms() - f->t_spawn), st);
		if (st != 0 && f->child_warm && !f->want) {   /* try once more in a fresh child */
			f->want = f->child_mode;
			f->force_cold = 1;
		}
	}
	if (f->want) {
		uint32_t m = f->want;
		char ws[8], hs[8], line[24];
		snprintf(ws, sizeof(ws), "%u", m >> 16);
		snprintf(hs, sizeof(hs), "%u", m & 0xffffu);
		f->want = 0;
		f->child_mode = m;
		int use_warm = f->warm > 0 && !f->force_cold && !(f->ab && f->spawned % 2 == 0);
		f->force_cold = 0;
		f->child_warm = 0;
		if (use_warm) {
			snprintf(line, sizeof(line), "%s %s\n", ws, hs);
			ssize_t n = write(f->warm_fd, line, slen(line));
			close(f->warm_fd);
			if (n == (ssize_t)slen(line)) {
				f->child = f->warm;
				f->child_warm = 1;
			} else {
				waitpid(f->warm, &st, 0);   /* its read end is gone, so it has exited */
			}
			f->warm = 0;
		}
		if (!f->child_warm) {
			char *av[] = { (char *)f->self, (char *)"--set", ws, hs, NULL };
			if (posix_spawn(&f->child, f->self, NULL, NULL, av, *_NSGetEnviron()) != 0) {
				f->child = 0;
				f->failed++;
				LOG("could not start %s --set %s %s\n", f->self, ws, hs);
				return;
			}
		}
		f->spawned++;
		f->t_spawn = now_ms();
		LOG("the host prefers %sx%s now (seen %llu ms ago, %s child at %llu ms; %llu switches, %llu failed)\n", ws, hs,
		    (unsigned long long)(f->t_spawn - f->t_seen), f->child_warm ? "warm" : "cold",
		    (unsigned long long)f->t_spawn, (unsigned long long)f->spawned, (unsigned long long)f->failed);
		return;
	}
	if (!f->child && f->warm <= 0 && !f->nowarm)
		spawn_warm(f);
}

int main(int argc, char **argv)
{
	uint64_t t_main = now_ms();
	if (argc > 3 && !strcmp(argv[1], "--set"))
		return set_mode(num(argv[2]), num(argv[3]));
	if (argc > 1 && !strcmp(argv[1], "--warm"))
		return warm_child();
	io_service_t fb = IOServiceGetMatchingService(0, IOServiceMatching("UMFramebuffer"));
	uint32_t pref = 0;
	int resized = 0, on = fb ? read_state(fb, &pref, &resized) : 0;
	if (argc > 1 && !strcmp(argv[1], "--probe")) {
		char b[224];
		snprintf(b, sizeof(b), "umresize --probe: uid %u UMFramebuffer %s, viewer resize %s, preferred %ux%u, "
		         "viewer-resized %d (main at %llu ms)\n", getuid(), fb ? "found" : "missing", on ? "on" : "off",
		         pref >> 16, pref & 0xffffu, resized, (unsigned long long)t_main);
		logf_(b);
		return on ? 0 : 1;
	}
	if (!on) {
		LOG("%s: nothing to follow, exiting\n", fb ? "the host has viewer resize off" : "no UMFramebuffer");
		return 0;
	}
	IONotificationPortRef np = IONotificationPortCreate(0);
	io_object_t note = 0;
	if (!np || IOServiceAddInterestNotification(np, fb, "IOGeneralInterest", interest, NULL, &note) != 0) {
		LOG("no interest notification for UMFramebuffer\n");
		return 1;   /* launchd restarts us (KeepAlive SuccessfulExit=false) */
	}
	mach_port_t port = IONotificationPortGetMachPort(np);
	signal(SIGPIPE, SIG_IGN);   /* a warm child that died: write() fails instead */
	struct follow fw = { 0 };
	fw.self = argc > 0 && argv[0][0] == '/' ? argv[0] : "/Library/xnu-um/umresize";
	fw.seen = pref;
	fw.warm_fd = -1;
	fw.ab = argc > 1 && !strcmp(argv[1], "--ab");
	fw.nowarm = argc > 1 && !strcmp(argv[1], "--cold");
	if (resized) {   /* a viewer resized before the session came up: switch to it now */
		fw.want = pref;
		fw.t_seen = now_ms();
	}
	LOG("started at uptime %llu s (main at %llu ms; uid %u), preferred %ux%u%s\n", (unsigned long long)(now_ms() / 1000),
	    (unsigned long long)t_main, getuid(), pref >> 16, pref & 0xffffu, resized ? ", the viewer's size first" : "");
	uint32_t p2;
	int r2;
	if (read_state(fb, &p2, &r2))   /* a change between the first read and the registration */
		follow_tick(&fw, p2);
	union {
		mach_msg_header_t h;
		uint8_t b[4096];
	} msg;
	for (;;) {
		follow_tick(&fw, 0);
		/* sleep until UMFramebuffer messages us; while a child runs, wake every 200 ms to reap it */
		msg.h.msgh_size = sizeof(msg);
		kern_return_t kr = mach_msg(&msg.h, MACH_RCV_MSG | (fw.child > 0 ? MACH_RCV_TIMEOUT : 0), 0, sizeof(msg), port,
		                            fw.child > 0 ? 200 : 0, 0);
		if (kr != 0 && kr != MACH_RCV_TIMED_OUT && kr != MACH_RCV_TOO_LARGE) {
			LOG("mach_msg %#x, exiting\n", (unsigned)kr);
			return 1;
		}
		if (kr == 0)
			IODispatchCalloutFromMessage(NULL, &msg.h, np);   /* IOKit's own handling of the notification */
		if (kr == 0 || kr == MACH_RCV_TOO_LARGE) {        /* too large: the kernel dropped it; re-read anyway */
			int r;
			if (!read_state(fb, &pref, &r)) {
				LOG("viewer resize went off, exiting\n");
				return 0;
			}
			follow_tick(&fw, pref);
		}
	}
}
