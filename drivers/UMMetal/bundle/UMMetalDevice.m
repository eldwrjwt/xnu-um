/*
 * UMMetal.bundle: the guest Metal driver for xnu-um (drivers/UMMetal/DESIGN.md).
 * Metal.framework loads /Library/GPUBundles/UMMetal.bundle because UMGPUAccelerator publishes
 * MetalPluginName=UMMetal / MetalPluginClassName=UMMetalDevice (DESIGN.md section 1), then calls
 * [[UMMetalDevice alloc] initWithAcceleratorPort:service] and -_setAcceleratorService:.
 *
 * Decision K1 (DESIGN.md 1.4): UMMetalDevice subclasses MTLIOAccelDevice (that is where the accelerator-port
 * plumbing Metal and SkyLight call lives) but never runs MTLIOAccelDevice code: -initWithAcceleratorPort: calls
 * _MTLDevice's -init directly, and +load overrides every remaining MTLIOAccelDevice method with a logging stub
 * (the audit), so nothing falls through to the IOAcceleratorFamily2 user-client paths.
 *
 * M1 scope: device creation and properties. M2: the UMGPU MTL slot (umtl_chan.c) is opened lazily by the first
 * object that needs the GPU (queue, buffer, texture), so processes that only enumerate devices cost nothing; the
 * objects themselves are in UMMetalObjects.m.
 *
 * Built without an Apple SDK (include/umsdk.h, P-G4); Objective-C, manual retain/release.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "ummetal.h"

@interface UMMetalDevice : MTLIOAccelDevice {
	io_service_t _umPort;
	id _umService;
	CFStringRef _umName;
	uint64_t _umRegistryID;
	uint64_t _umVRAMBytes;
	uint32_t _umVendorID, _umDeviceID;
	struct umtl_chan *_umChan;
	uint64_t _umChanRetryNs;   /* P-MTL-RESTART 2a: no slot open before this (a failed open backs off) */
	uint32_t _umChanFails;     /* failed opens since the last success */
}
@end

static int um_audit_failed;
static unsigned um_audit_stubbed;

int
um_verbose(void)
{
	static int v = -1;
	if (v < 0) {
		v = getenv("UMMETAL_LOG") != NULL;
	}
	return v;
}

/* Stub for a MTLIOAccelDevice method UMMetal does not implement yet. Every such method returns void, an integer,
   a BOOL, an object or a pointer (checked against the type encodings when +load installs it), so returning 0 in
   rax is a valid "nil / NO / 0" for all of them. Logged once per selector; the log is the to-do list. */
#define UM_MAX_STUBS 640
static SEL um_stub_sel[UM_MAX_STUBS];
static volatile int um_stub_seen[UM_MAX_STUBS];

static unsigned um_stub_count;   /* um_audit_stubbed audit stubs, then +resolveInstanceMethod: ones */
static os_unfair_lock um_stub_lock = OS_UNFAIR_LOCK_INIT;
static int um_type_ok(const char *t);

static uintptr_t
um_stub(id self, SEL cmd)
{
	unsigned n = __atomic_load_n(&um_stub_count, __ATOMIC_ACQUIRE);
	for (unsigned i = 0; i < n; i++) {
		if (um_stub_sel[i] == cmd) {
			if (!__atomic_exchange_n(&um_stub_seen[i], 1, __ATOMIC_RELAXED)) {
				const char *who = i < um_audit_stubbed ? "MTLIOAccelDevice" : object_getClassName(self);
				UM_LOG("unimplemented -[%s %s] called, returning 0", who, sel_getName(cmd));
				syslog(LOG_NOTICE, "UMMetal: unimplemented -[%s %s]", who, sel_getName(cmd));
			}
			break;
		}
	}
	return 0;
}

int
um_resolve_stub(Class cls, SEL sel, const char *const *pn, int np)
{
	for (int i = 0; i < np; i++) {
		Protocol *p = objc_getProtocol(pn[i]);
		struct objc_method_description md = p ? protocol_getMethodDescription(p, sel, 1, 1) :
		    (struct objc_method_description){ 0, 0 };
		if (!md.name || !md.types) {
			continue;
		}
		os_unfair_lock_lock(&um_stub_lock);
		int ok = um_type_ok(md.types) && um_stub_count < UM_MAX_STUBS;
		if (ok) {
			unsigned k;
			for (k = 0; k < um_stub_count && um_stub_sel[k] != sel; k++) {
			}
			if (k == um_stub_count) {
				um_stub_sel[k] = sel;
				__atomic_store_n(&um_stub_count, k + 1, __ATOMIC_RELEASE);
			}
		}
		os_unfair_lock_unlock(&um_stub_lock);
		UM_LOG("resolve: required -[%s %s] (%s) %s: %s", class_getName(cls), sel_getName(sel), pn[i], md.types,
		    ok ? "0-stub" : "NOT stubbable (struct/float return)");
		syslog(LOG_NOTICE, "UMMetal: missing required -[%s %s] (%s) %s", class_getName(cls), sel_getName(sel), pn[i],
		    md.types);
		return ok && class_addMethod(cls, sel, (IMP)um_stub, md.types);
	}
	return 0;
}

/* ---- the sink (see ummetal.h) */
@interface UMMetalSink : NSObject
@end

static uintptr_t
um_sink_imp(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return 0;
}

#define UM_MAX_SINK 256
static SEL um_sink_seen[UM_MAX_SINK];
static unsigned um_nsink;
static os_unfair_lock um_sink_lock = OS_UNFAIR_LOCK_INIT;

@implementation UMMetalSink
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	return class_addMethod(self, sel, (IMP)um_sink_imp, "Q@:");
}
@end

id
um_sink(id receiver, SEL sel)
{
	static id sink;
	static os_unfair_lock make = OS_UNFAIR_LOCK_INIT;
	int first = 1;
	os_unfair_lock_lock(&um_sink_lock);
	for (unsigned i = 0; i < um_nsink; i++) {
		if (um_sink_seen[i] == sel) {
			first = 0;
			break;
		}
	}
	if (first && um_nsink < UM_MAX_SINK) {
		um_sink_seen[um_nsink++] = sel;
	}
	os_unfair_lock_unlock(&um_sink_lock);
	if (first) {
		UM_LOG("unimplemented -[%s %s] sent (no protocol lists it): returning 0", object_getClassName(receiver),
		    sel_getName(sel));
		syslog(LOG_NOTICE, "UMMetal: unimplemented -[%s %s] sent: returning 0", object_getClassName(receiver),
		    sel_getName(sel));
	}
	os_unfair_lock_lock(&make);
	if (!sink) {
		sink = [[UMMetalSink alloc] init];
	}
	os_unfair_lock_unlock(&make);
	return sink;
}

int
um_adopt(Class cls, const char *const *pn, int np)
{
	int ok = 1;
	for (int i = 0; i < np; i++) {
		int optional = pn[i][0] == '?';           /* "?Name": an SPI protocol this Metal build may not have */
		Protocol *p = objc_getProtocol(pn[i] + optional);
		if (!p && optional) {
			continue;
		}
		if (!p || (!class_conformsToProtocol(cls, p) && !class_addProtocol(cls, p))) {
			syslog(LOG_ERR, "UMMetal: %s cannot adopt %s", class_getName(cls), pn[i] + optional);
			ok = 0;
		}
	}
	return ok;
}

static int
um_type_ok(const char *t)
{
	/* the return type is the first character after optional qualifiers: v c C s S i I l L q Q @ # : ^ * */
	while (*t == 'r' || *t == 'n' || *t == 'N' || *t == 'o' || *t == 'O' || *t == 'R' || *t == 'V') {
		t++;
	}
	return (*t == 'v' || *t == 'c' || *t == 'C' || *t == 's' || *t == 'S' || *t == 'i' || *t == 'I' || *t == 'l' ||
	     *t == 'L' || *t == 'q' || *t == 'Q' || *t == '@' || *t == '#' || *t == ':' || *t == '^' || *t == '*' ||
	     *t == 'B');
}

static int
um_own_method(Class cls, SEL sel)
{
	unsigned n = 0;
	Method *ms = class_copyMethodList(cls, &n);
	int found = 0;
	for (unsigned i = 0; i < n && !found; i++) {
		found = method_getName(ms[i]) == sel;
	}
	free(ms);
	return found;
}

/* K1 audit: every method MTLIOAccelDevice itself defines must be UMMetalDevice's own. */
static void
um_audit(Class cls)
{
	Class base = objc_getClass("MTLIOAccelDevice");
	if (!base || class_getSuperclass(cls) != base) {
		um_audit_failed = 1;
		return;
	}
	unsigned n = 0;
	Method *ms = class_copyMethodList(base, &n);
	for (unsigned i = 0; i < n; i++) {
		SEL sel = method_getName(ms[i]);
		const char *name = sel_getName(sel);
		if (strcmp(name, ".cxx_destruct") == 0 || um_own_method(cls, sel)) {
			continue;   /* .cxx_destruct runs per class on zeroed ivars: harmless */
		}
		const char *types = method_getTypeEncoding(ms[i]);
		if (!types || !um_type_ok(types) || um_audit_stubbed >= UM_MAX_STUBS ||
		    !class_addMethod(cls, sel, (IMP)um_stub, types)) {
			syslog(LOG_ERR, "UMMetal: audit: cannot override -[MTLIOAccelDevice %s] (%s)", name, types ? types : "?");
			um_audit_failed = 1;
			continue;
		}
		um_stub_sel[um_audit_stubbed++] = sel;
	}
	um_stub_count = um_audit_stubbed;
	free(ms);
	/* MTLAddDevice asserts [device conformsToProtocol:@protocol(MTLDevice)]; _MTLDevice and MTLIOAccelDevice do not
	   declare it, the vendor class does (AppleParavirtDevice: MTLDeviceSPI, which adopts MTLDevice). Host-verified
	   in boot1. The protocols are Metal's own objects, looked up by name at load time. */
	Protocol *spi = objc_getProtocol("MTLDeviceSPI"), *dev = objc_getProtocol("MTLDevice");
	if (spi) {
		class_addProtocol(cls, spi);
	}
	if (!dev || !class_conformsToProtocol(cls, dev)) {
		if (!dev || !class_addProtocol(cls, dev)) {
			syslog(LOG_ERR, "UMMetal: audit: cannot adopt MTLDevice");
			um_audit_failed = 1;
		}
	}
	UM_LOG("audit: MTLIOAccelDevice has %u methods, %u stubbed, protocols %s%s, %s", n, um_audit_stubbed,
	    spi ? "MTLDeviceSPI " : "", dev ? "MTLDevice" : "-",
	    um_audit_failed ? "FAILED" : "ok");
}

static CFStringRef
um_cfstr(const char *s)
{
	return CFStringCreateWithCString(kCFAllocatorDefault, s, kCFStringEncodingUTF8);
}

static CFTypeRef
um_prop(io_service_t s, const char *key)
{
	CFStringRef k = um_cfstr(key);
	CFTypeRef v = k ? IORegistryEntryCreateCFProperty(s, k, kCFAllocatorDefault, 0) : NULL;
	if (k) {
		CFRelease(k);
	}
	return v;
}

static uint64_t
um_prop_u64(io_service_t s, const char *key)
{
	uint64_t v = 0;
	CFTypeRef p = um_prop(s, key);
	if (p) {
		if (CFGetTypeID(p) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)p, kCFNumberSInt64Type, &v);
		}
		CFRelease(p);
	}
	return v;
}

/* ---- crash diagnostics (bring-up aid, off unless UMMETAL_CRASHLOG is in the environment, e.g. through
   `launchctl setenv` for launchd jobs, or the file Contents/Resources/UMMETAL_CRASHLOG in the installed bundle).
   Daemons that load this bundle (iconservicesagent, WallpaperAgent) die in GUI
   boots while the guest's ReportCrash is out of corpses ("Too many corpses being created"), so nothing says where.
   With it set, a fatal signal or an uncaught ObjC exception writes the signal, pc and a frame-pointer backtrace
   (image+offset, symbol) to /private/var/tmp/ummetal-crash.<pid>.txt (stderr if the sandbox refuses the file) and to
   syslog, then hands the signal back to the previous disposition. */
static struct sigaction um_old_sa[32];
static objc_uncaught_exception_handler um_old_xh;

static int
um_crash_open(void)
{
	char path[96];
	snprintf(path, sizeof(path), "/private/var/tmp/ummetal-crash.%d.txt", getpid());
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	return fd >= 0 ? fd : 2;
}

static void
um_crash_line(int fd, const char *s)
{
	write(fd, s, strlen(s));
	syslog(LOG_ERR, "UMMetal: crash: %s", s);
}

static void
um_crash_frame(int fd, const char *tag, uintptr_t pc)
{
	char line[512];
	Dl_info di;
	memset(&di, 0, sizeof(di));
	if (pc && dladdr((void *)pc, &di) && di.dli_fname) {
		snprintf(line, sizeof(line), "%s %#lx %s+%#lx (%s+%#lx)\n", tag, (unsigned long)pc, di.dli_fname,
		    (unsigned long)(pc - (uintptr_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "?",
		    (unsigned long)(di.dli_saddr ? pc - (uintptr_t)di.dli_saddr : 0));
	} else {
		snprintf(line, sizeof(line), "%s %#lx\n", tag, (unsigned long)pc);
	}
	um_crash_line(fd, line);
}

static void
um_crash_walk(int fd, uintptr_t fp)
{
	for (int i = 0; i < 40 && fp && !(fp & 7); i++) {
		uintptr_t ret = ((uintptr_t *)fp)[1], next = ((uintptr_t *)fp)[0];
		um_crash_frame(fd, "fr", ret);
		if (next <= fp || next - fp > (1u << 24)) {
			break;
		}
		fp = next;
	}
}

/* The caller's frame-pointer backtrace to syslog ("UMMetal: stack TAG: image+offset (symbol+offset)"), at most 24
   frames: where a refused request came from (bring-up aid, callers rate-limit it) */
void
um_log_stack(const char *tag)
{
	uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
	for (int i = 0; i < 24 && fp && !(fp & 7); i++) {
		uintptr_t ret = ((uintptr_t *)fp)[1], next = ((uintptr_t *)fp)[0];
		Dl_info di;
		memset(&di, 0, sizeof(di));
		if (ret && dladdr((void *)ret, &di) && di.dli_fname) {
			const char *b = strrchr(di.dli_fname, '/');
			syslog(LOG_NOTICE, "UMMetal: stack %s: %s+%#lx (%s+%#lx)", tag, b ? b + 1 : di.dli_fname,
			    (unsigned long)(ret - (uintptr_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "?",
			    (unsigned long)(di.dli_saddr ? ret - (uintptr_t)di.dli_saddr : 0));
		}
		if (next <= fp || next - fp > (1u << 24)) {
			break;
		}
		fp = next;
	}
}

static void
um_crash_sig(int sig, siginfo_t *si, void *ucv)
{
	if (sig > 0 && sig < 32) {
		sigaction(sig, &um_old_sa[sig], NULL);   /* a second fault, or the re-raise, takes the old way */
	}
	int fd = um_crash_open();
	char line[256];
	snprintf(line, sizeof(line), "pid %d %s: signal %d code %d addr %p\n", getpid(), getprogname(), sig,
	    si ? si->si_code : 0, si ? si->si_addr : NULL);
	um_crash_line(fd, line);
	uint8_t *mc = *(uint8_t **)((uint8_t *)ucv + UM_UC_MCONTEXT_OFF);
	um_crash_frame(fd, "pc", *(uintptr_t *)(mc + UM_MC_RIP_OFF));
	um_crash_walk(fd, *(uintptr_t *)(mc + UM_MC_RBP_OFF));
	if (fd != 2) {
		close(fd);
	}
	/* returning re-executes the faulting instruction (or abort() re-raises) under the old disposition */
}

static void
um_crash_exc(id e)
{
	int fd = um_crash_open();
	char name[160] = "?", reason[400] = "?", line[640];
	id n = ((id (*)(id, SEL))objc_msgSend)(e, sel_registerName("name"));
	id r = ((id (*)(id, SEL))objc_msgSend)(e, sel_registerName("reason"));
	if (n) {
		CFStringGetCString((CFStringRef)n, name, sizeof(name), kCFStringEncodingUTF8);
	}
	if (r) {
		CFStringGetCString((CFStringRef)r, reason, sizeof(reason), kCFStringEncodingUTF8);
	}
	snprintf(line, sizeof(line), "pid %d %s: uncaught exception %s: %s\n", getpid(), getprogname(), name, reason);
	um_crash_line(fd, line);
	um_crash_walk(fd, (uintptr_t)__builtin_frame_address(0));
	if (fd != 2) {
		close(fd);
	}
	if (um_old_xh) {
		um_old_xh(e);
	}
}

static void
um_crash_install(void)
{
	/* or a marker in the installed bundle: launchd agents do not always see `launchctl setenv` (boot51) */
	if (!getenv("UMMETAL_CRASHLOG") &&
	    access("/Library/GPUBundles/UMMetal.bundle/Contents/Resources/UMMETAL_CRASHLOG", 0)) {
		return;
	}
	static const int sigs[] = { SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGSEGV };
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction_ = um_crash_sig;
	sa.sa_flags = SA_SIGINFO;
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		sigaction(sigs[i], &sa, &um_old_sa[sigs[i]]);
	}
	um_old_xh = objc_setUncaughtExceptionHandler(um_crash_exc);
	syslog(LOG_NOTICE, "UMMetal: crash diagnostics on in pid %d (%s)", getpid(), getprogname());
}

@implementation UMMetalDevice
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }

+ (void)load
{
	um_crash_install();
	um_audit(self);
}

/* A required MTLDevice / MTLDeviceSPI method neither UMMetalDevice nor _MTLDevice implements: Metal sends it and
   would raise "unrecognized selector". Bring-up aid: log it (that is the to-do list) and, when the return type
   fits a register (integer, BOOL, pointer, object, void), install the 0-returning stub. Struct and floating-point
   returns are refused, so they still fail, but after the log line names them. Optional methods are never
   resolved: Metal probes those with -respondsToSelector:, and the answer must stay NO. */
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[2] = { "MTLDeviceSPI", "MTLDevice" };
	return um_resolve_stub(self, sel, pn, 2) != 0;
}

/* Per-process off switch (A/B aid): in the processes listed in UMMETAL_OFF_PROCS (comma-separated names) this bundle
   creates no device, so MTLCreateSystemDefaultDevice answers nil there and the frameworks take their CPU paths.
   Default: none. boot55 tried iconservicesagent off: its CPU path cannot finalize icons (174 TextureIOError 6,
   no Dock), so the device stays on and MPS compute is M3b's job. launchd agents do not reliably see `launchctl
   setenv` (boot51): the marker file Contents/Resources/UMMETAL_OFF_ICONSERVICES in the installed bundle turns it
   off in iconservicesagent for the A/B. */
static int
um_proc_off(void)
{
	const char *list = getenv("UMMETAL_OFF_PROCS");
	static char file[256];
	if (!list) {
		/* the same list in the installed bundle's Resources/UMMETAL_OFF_PROCS (apps LaunchServices starts) */
		int fd = open("/Library/GPUBundles/UMMetal.bundle/Contents/Resources/UMMETAL_OFF_PROCS", O_RDONLY | O_CLOEXEC);
		ssize_t n = fd >= 0 ? pread(fd, file, sizeof(file) - 1, 0) : -1;
		if (fd >= 0) {
			close(fd);
		}
		file[n > 0 ? n : 0] = 0;
		for (ssize_t i = 0; i < n; i++) {
			if (file[i] == '\n' || file[i] == ' ') {
				file[i] = 0;
			}
		}
		list = n > 0 ? file : NULL;
	}
	if (!list) {
		list = access("/Library/GPUBundles/UMMetal.bundle/Contents/Resources/UMMETAL_OFF_ICONSERVICES", 0) ? "" :
		    "iconservicesagent";
	}
	const char *me = getprogname();
	size_t n = me ? strlen(me) : 0;
	for (const char *p = list; n && *p;) {
		const char *e = p;
		while (*e && *e != ',') {
			e++;
		}
		if ((size_t)(e - p) == n && !strncmp(p, me, n)) {
			return 1;
		}
		p = *e ? e + 1 : e;
	}
	return 0;
}

- (id)initWithAcceleratorPort:(io_service_t)port
{
	/* _MTLDevice's -init, not MTLIOAccelDevice's -initWithAcceleratorPort: (which opens an IOAcceleratorFamily2
	   device user client UMGPU does not provide) */
	struct objc_super sup = { self, objc_getClass("_MTLDevice") };
	self = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("init"));
	if (!self) {
		return nil;
	}
	if (um_proc_off()) {
		syslog(LOG_NOTICE, "UMMetal: no device in %s (per-process off switch; UMMETAL_OFF_PROCS)", getprogname());
		((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("release"));
		return nil;
	}
	if (um_audit_failed || !port) {
		syslog(LOG_ERR, "UMMetal: not creating a device (audit %s, port %#x)", um_audit_failed ? "failed" : "ok", port);
		((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("release"));
		return nil;
	}
	IOObjectRetain(port);
	_umPort = port;
	IORegistryEntryGetRegistryEntryID(port, &_umRegistryID);
	_umVRAMBytes = um_prop_u64(port, "VRAM,totalMB") << 20;
	_umVendorID = (uint32_t)um_prop_u64(port, "VendorID");
	_umDeviceID = (uint32_t)um_prop_u64(port, "DeviceID");
	char model[96] = "unknown";
	CFTypeRef m = um_prop(port, "model");
	if (m) {
		if (CFGetTypeID(m) == CFStringGetTypeID()) {
			CFStringGetCString((CFStringRef)m, model, sizeof(model), kCFStringEncodingUTF8);
		} else if (CFGetTypeID(m) == CFDataGetTypeID()) {
			CFIndex len = CFDataGetLength((CFDataRef)m);
			if (len > (CFIndex)sizeof(model) - 1) {
				len = sizeof(model) - 1;
			}
			memcpy(model, CFDataGetBytePtr((CFDataRef)m), (size_t)len);
			model[len] = 0;
		}
		CFRelease(m);
	}
	char name[160];
	snprintf(name, sizeof(name), "xnu-um Metal (%s)", model);
	_umName = um_cfstr(name);
	UM_LOG("device \"%s\" registryID %#llx vendor %#x device %#x VRAM %llu MiB", name,
	    (unsigned long long)_umRegistryID, _umVendorID, _umDeviceID, (unsigned long long)(_umVRAMBytes >> 20));
	um_surfwin_install();
	return self;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-missing-super-calls"
- (void)dealloc
{
	if (_umName) {
		CFRelease(_umName);
	}
	umtl_chan_close(_umChan);
	if (_umService) {
		((void (*)(id, SEL))objc_msgSend)(_umService, sel_registerName("release"));
	}
	if (_umPort) {
		IOObjectRelease(_umPort);
	}
	struct objc_super sup = { self, objc_getClass("_MTLDevice") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("dealloc"));
}
#pragma clang diagnostic pop

/* ---- accelerator plumbing (MTLIOAccelDevice) */
- (void)_setAcceleratorService:(id)service
{
	if (service) {
		((id (*)(id, SEL))objc_msgSend)(service, sel_registerName("retain"));
	}
	if (_umService) {
		((void (*)(id, SEL))objc_msgSend)(_umService, sel_registerName("release"));
	}
	_umService = service;
}
- (unsigned int)acceleratorPort { return _umPort; }
- (uint64_t)registryID { return _umRegistryID; }
- (void)updateGPUSelectionProperties { }

/* ---- identity and placement */
- (id)name { return (id)_umName; }
- (BOOL)isLowPower { return 0; }
- (BOOL)isHeadless { return 0; }
- (BOOL)isRemovable { return 0; }
- (BOOL)isBuiltIn { return 1; }
- (BOOL)isSlotted { return 0; }
- (uint64_t)location { return 0; }        /* MTLDeviceLocationBuiltIn */
- (uint64_t)locationNumber { return 0; }
- (uint64_t)maxTransferRate { return 0; }
- (unsigned int)peerCount { return 1; }
- (uint64_t)peerGroupID { return 0; }
- (unsigned int)peerIndex { return 0; }
- (void)getBuiltInGPUProperties:(uint64_t *)location transferRate:(uint64_t *)rate
{
	if (location) {
		*location = 0;
	}
	if (rate) {
		*rate = 0;
	}
}

/* ---- memory (planned: host-reported limits once the slot is open; lavapipe memory is host RAM) */
- (BOOL)hasUnifiedMemory { return 1; }
- (uint64_t)recommendedMaxWorkingSetSize { return _umVRAMBytes ? _umVRAMBytes : (1ull << 30); }
- (uint64_t)dedicatedMemorySize { return 0; }
- (uint64_t)sharedMemorySize { return _umVRAMBytes; }
- (uint64_t)currentAllocatedSize { return 0; }
- (uint64_t)maxBufferLength { return 256ull << 20; }

/* ---- vendor identity, as AppleParavirtDevice answers (host-verified by disassembly of its x86_64 slice):
   featureProfile 0x2710 selects _MTLDevice -initLimits' paravirtual limits table; llvmVersion 0x7d17 = 32023, the
   AIR compiler generation of this macOS (metallibs say "32023.886.1"). */
- (uint64_t)featureProfile { return 0x2710; }
- (uint64_t)llvmVersion { return 0x7d17; }
- (BOOL)supportsOpenGL { return 0; }
- (id)familyName { static CFStringRef s; if (!s) { s = um_cfstr("xnu-um"); } return (id)s; }
- (id)vendorName { static CFStringRef s; if (!s) { s = um_cfstr("xnu-um"); } return (id)s; }
- (id)productName { return (id)_umName; }

/* ---- M2: the GPU slot and object factories (UMMetalObjects.m). Methods that return a new object return it +1
   (Metal's "new" rule). */
static os_unfair_lock um_chan_open_lock = OS_UNFAIR_LOCK_INIT;

struct umtl_chan *
um_device_chan(id device)
{
	UMMetalDevice *d = (UMMetalDevice *)device;
	struct umtl_chan *c = __atomic_load_n(&d->_umChan, __ATOMIC_ACQUIRE);
	if (c) {
		return c;
	}
	/* P-MTL-RESTART 2a: a failed open is tried again after 1, 2, 4, 8 s, then every 10 s (the host may respawn its
	   GPU helper, or bring one up late); until then the device's factories return nil at once */
	if (umtl_now_ns() < __atomic_load_n(&d->_umChanRetryNs, __ATOMIC_RELAXED)) {
		return NULL;
	}
	os_unfair_lock_lock(&um_chan_open_lock);
	uint64_t t0 = umtl_now_ns();
	if (!(c = d->_umChan) && t0 >= d->_umChanRetryNs) {
		const char *why = "?";
		c = umtl_chan_open(d->_umPort, &why);
		if (c) {
			UM_LOG("slot %u open in %.2f ms", umtl_chan_slot(c), (double)(umtl_now_ns() - t0) / 1e6);
			if (d->_umChanFails) {
				syslog(LOG_NOTICE, "UMMetal: GPU slot %u open after %u failed attempt(s)", umtl_chan_slot(c),
				    d->_umChanFails);
			}
			d->_umChanFails = 0;
			__atomic_store_n(&d->_umChan, c, __ATOMIC_RELEASE);
		} else {
			uint32_t n = ++d->_umChanFails;
			uint64_t back_s = n >= 5 ? 10 : 1ull << (n - 1);
			__atomic_store_n(&d->_umChanRetryNs, umtl_now_ns() + back_s * 1000000000ull, __ATOMIC_RELAXED);
			if (n == 1 || n % 32 == 0) {
				syslog(LOG_ERR, "UMMetal: no GPU slot: %s (attempt %u; tried again in %llu s)", why, n,
				    (unsigned long long)back_s);
			}
			UM_LOG("no GPU slot: %s (attempt %u)", why, n);
		}
	}
	os_unfair_lock_unlock(&um_chan_open_lock);
	return c;
}

- (id)newCommandQueue { return um_new_queue(self); }
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)n { (void)n; return um_new_queue(self); }
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
	return um_new_buffer(self, length, options, NULL);
}
- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(NSUInteger)options
{
	return um_new_buffer(self, length, options, bytes);
}
- (id)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(NSUInteger)options
    deallocator:(void (^)(void *, NSUInteger))deallocator
{
	return um_new_buffer_nocopy(self, pointer, length, options, deallocator);
}
- (id)newTextureWithDescriptor:(id)descriptor { return um_new_texture(self, descriptor); }
- (id)newHeapWithDescriptor:(id)descriptor { return um_new_heap(self, descriptor); }
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(NSUInteger)options
{
	(void)options;
	return um_heap_buffer_size(length);
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(id)descriptor { return um_heap_texture_size(descriptor); }
- (id)newTextureWithDescriptor:(id)descriptor iosurface:(void *)surface plane:(NSUInteger)plane
{
	return um_new_texture_iosurface(self, descriptor, surface, plane);
}
- (id)newTiledTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(id)descriptor
    offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr
{
	return um_new_texture_bytes(self, descriptor, bytes, length, offset, bpr);
}
- (id)newSamplerStateWithDescriptor:(id)descriptor { return um_new_sampler(self, descriptor); }
- (id)newDepthStencilStateWithDescriptor:(id)descriptor { return um_new_depth_stencil(self, descriptor); }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(NSUInteger)format { (void)format; return 256; }
/* MTLDeviceSPI: row alignment CA uses for IOSurfaces it wraps in textures (CAMetalLayer drawables). Any bytes-per-row
   works for an import (the host binds offset + pitch); 64 keeps rows cache-line aligned for the guest's CPU readers. */
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 64; }
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 64; }
/* +[MTLLoader sliceIDForDevice:...] (binary archives: RenderBox's function libraries) asserts through
   MTLReportFailure when this is nil (boot45: Spotlight and iconservicesagent aborted there). Metal's own
   MTLTargetDeviceArchitecture (init, setCpuType:, setSubType:) is filled with a CPU type no archive slice uses, so
   archives hold nothing for this device and clients build from their libraries. */
- (id)targetDeviceArchitecture
{
	static void *arch;
	id a = (id)__atomic_load_n(&arch, __ATOMIC_ACQUIRE);
	if (a)
		return a;
	Class c = objc_getClass("MTLTargetDeviceArchitecture");
	if (!c)
		return nil;
	a = ((id (*)(id, SEL))objc_msgSend)(((id (*)(Class, SEL))objc_msgSend)(c, sel_registerName("alloc")),
	    sel_registerName("init"));
	if (!a)
		return nil;
	((void (*)(id, SEL, uint64_t))objc_msgSend)(a, sel_registerName("setCpuType:"), 0x554d);   /* 'UM', not a CPU type */
	((void (*)(id, SEL, uint64_t))objc_msgSend)(a, sel_registerName("setSubType:"), 0);
	void *expect = NULL;
	if (!__atomic_compare_exchange_n(&arch, &expect, (void *)a, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		((void (*)(id, SEL))objc_msgSend)(a, sel_registerName("release"));
		a = (id)expect;
	}
	return a;
}
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format { (void)format; return 256; }
/* 0.9: what the GPU makes (the host's texture limits; opens the slot: a caller asking is about to render) */
- (BOOL)supportsTextureSampleCount:(NSUInteger)n { return um_device_sample_count_ok(um_device_chan(self), n) != 0; }

/* ---- M3: libraries and render pipelines (UMMetalPipeline.m). Synchronous: the completion-handler variants call
   the handler before returning, as Metal allows. */
static id
um_path(id s, char *buf, size_t n)
{
	return s && CFStringGetCString((CFStringRef)s, buf, (CFIndex)n, kCFStringEncodingUTF8) ? (id)buf : nil;
}
- (id)newLibraryWithFile:(id)path error:(id *)error
{
	char p[1024];
	return um_new_library_file(self, um_path(path, p, sizeof(p)) ? p : NULL, error);
}
- (id)newLibraryWithURL:(id)url error:(id *)error
{
	char p[1024];
	int ok = url && CFURLGetFileSystemRepresentation((CFURLRef)url, 1, (uint8_t *)p, sizeof(p));
	return um_new_library_file(self, ok ? p : NULL, error);
}
- (id)newLibraryWithData:(dispatch_data_t)data error:(id *)error { return um_new_library_data(self, data, error); }
/* Runtime Metal source (Core Image's CIKL kernels, ImageKit): Metal's own compiler makes the AIR. _MTLDevice's
   -newLibraryWithSource:options:compilerTask:error: (Apple's implementation, called on this device) runs the source
   through Metal's compiler service and returns an Apple _MTLLibrary; its serialized form (-libraryDataContents, a
   metallib) then goes through the UMMetal loader like any precompiled library, so the functions are UMMetal's and the
   host translates their AIR as usual. Apple's library stays with ours only to answer reflection (-arguments,
   -returnType, -externFunctionNames); it never makes a pipeline. UMMETAL_SRC=0 restores the old refusal. */
static id
um_new_library_source(id dev, id source, id options, id *error)
{
	const char *env = getenv("UMMETAL_SRC");
	if (env && env[0] == '0') {
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "Metal source compile is off in UMMetal (UMMETAL_SRC=0)");
		return nil;
	}
	SEL sel = sel_registerName("newLibraryWithSource:options:compilerTask:error:");
	Method m = class_getInstanceMethod(objc_getClass("_MTLDevice"), sel);
	if (!m || !source) {
		um_set_error(error, UM_LIBERR_UNSUPPORTED, m ? "no source" : "Metal has no source compiler entry");
		return nil;
	}
	id aerr = nil;
	uint64_t t0 = mach_absolute_time();
	id alib = ((id (*)(id, SEL, id, id, id, id *))method_getImplementation(m))(dev, sel, source, options, nil, &aerr);
	uint64_t t1 = mach_absolute_time();
	if (!alib) {
		/* Metal's compile error (the source's diagnostics) goes back as is */
		if (error) {
			*error = aerr;
		}
		syslog(LOG_NOTICE, "UMMetal: Metal's compiler refused a source library (%s)", aerr ? "with diagnostics" : "no error");
		return nil;
	}
	id d = class_respondsToSelector(object_getClass(alib), sel_registerName("libraryDataContents")) ?
	    ((id (*)(id, SEL))objc_msgSend)(alib, sel_registerName("libraryDataContents")) : nil;
	const void *p = NULL;
	size_t n = 0;
	dispatch_data_t map = NULL, dd = NULL;
	if (d && CFGetTypeID((CFTypeRef)d) == CFDataGetTypeID()) {
		p = CFDataGetBytePtr((CFDataRef)d);
		n = (size_t)CFDataGetLength((CFDataRef)d);
	} else if (d && strstr(object_getClassName(d), "dispatch_data")) {
		map = dispatch_data_create_map((dispatch_data_t)d, &p, &n);
	}
	if (p && n >= 4 && memcmp(p, "MTLB", 4) == 0) {
		dd = dispatch_data_create(p, n, NULL, NULL);   /* a copy: Apple's library goes away below */
	}
	if (map) {
		dispatch_release(map);
	}
	const char *dcls = d ? object_getClassName(d) : "nil";
	if (!dd) {
		((void (*)(id, SEL))objc_msgSend)(alib, sel_registerName("release"));
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "Metal's compiler gave no metallib (%s, %zu bytes)", dcls, n);
		return nil;
	}
	id lib = um_new_library_data(dev, dd, error);
	dispatch_release(dd);
	um_library_set_reflection(lib, alib);   /* Core Image reads the kernels' argument reflection */
	((void (*)(id, SEL))objc_msgSend)(alib, sel_registerName("release"));
	static int logged;
	if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 8) {
		static mach_timebase_info_data_t tb;
		if (!tb.denom) {
			mach_timebase_info(&tb);
		}
		syslog(LOG_NOTICE, "UMMetal: source library: Metal's compiler made %zu bytes of AIR in %.1f ms; UMMetal loader %s",
		    n, (double)((t1 - t0) * tb.numer / tb.denom) / 1e6, lib ? "took it" : "refused it");
	}
	return lib;
}
/* Reflection of a source library's functions: Metal's _MTLFunctionInternal asks [device compiler]
   (-reflectionWithFunction:options:sync:completionHandler:, Metal's compiler service) for arguments and return type.
   This device has no compiler: -compiler answers one only while UMMetal itself asks Metal's function for reflection
   (um_refl_enter/leave, per thread), and nil everywhere else as before, so no other Metal path changes. The compiler
   is Metal's own MTLCompiler. Its plug-in path must not be nil (Metal asserts; boot87): it names the paravirtual GPU's
   compiler plug-in, with 8 bytes of target data and the flags that driver passes (AppleParavirtGPUMetal
   -setupCompiler); reflection is the only request this compiler ever gets. UMMETAL_REFL_CC=0 turns it off (then
   Core Image's source kernels fail their reflection, as before this). */
static __thread int um_refl_depth;
void um_refl_enter(void) { um_refl_depth++; }
void um_refl_leave(void) { um_refl_depth--; }
static id
um_refl_compiler(id dev)
{
	static id comp;
	static int tried;
	if (__atomic_load_n(&tried, __ATOMIC_ACQUIRE)) {
		return comp;
	}
	static os_unfair_lock lk = OS_UNFAIR_LOCK_INIT;
	os_unfair_lock_lock(&lk);
	if (!tried) {
		const char *v = getenv("UMMETAL_REFL_CC");
		int var = v && v[0] == '0' ? 0 : 2;
		Class cc = objc_getClass("MTLCompiler");
		if (var && cc) {
			static const uint32_t td8[2] = { 2, 0 };
			static uint8_t uuid[32] = { 'U', 'M', 'M', 'e', 't', 'a', 'l', ' ', 'r', 'e', 'f', 'l' };
			dispatch_data_t td = var >= 2 ? dispatch_data_create(td8, sizeof(td8), NULL, NULL) : NULL;
			id pp = var == 2 ? (id)CFStringCreateWithCString(kCFAllocatorDefault,
			    "/System/Library/Extensions/AppleParavirtGPUMetal.bundle/Contents/Resources/"
			    "libAppleParavirtCompilerPlugin.dylib", kCFStringEncodingUTF8) : nil;
			id a = ((id (*)(id, SEL))objc_msgSend)((id)cc, sel_registerName("alloc"));
			comp = ((id (*)(id, SEL, dispatch_data_t, void *, id, id, uint64_t))objc_msgSend)(a,
			    sel_registerName("initWithTargetData:cacheUUID:pluginPath:device:compilerFlags:"), td, uuid, pp, dev,
			    var == 2 ? 0x20 : 0);
			if (td) {
				dispatch_release(td);
			}
			if (pp) {
				CFRelease((CFTypeRef)pp);
			}
		}
		syslog(LOG_NOTICE, "UMMetal: reflection compiler (variant %d): %s", var, comp ? object_getClassName(comp) : "none");
		__atomic_store_n(&tried, 1, __ATOMIC_RELEASE);
	}
	os_unfair_lock_unlock(&lk);
	return comp;
}
- (id)compiler { return um_refl_depth > 0 ? um_refl_compiler(self) : nil; }
- (id)newLibraryWithSource:(id)source options:(id)options error:(id *)error
{
	UM_ENTRY_ONCE("newLibraryWithSource:options:error:");
	return um_new_library_source(self, source, options, error);
}
/* Every other library-making selector of _MTLDevice. Left inherited, Metal's own code builds an Apple _MTLLibrary on
   this device whose functions no UMMetal pipeline can take (boot60: RenderBox's "custom_fn"). The default library is
   the bundle's default.metallib through the UMMetal loader; the stitched forms are UMMetal's; the rest answer a clean
   error. Each logs its first caller per process ("UMMetal: entry SEL" + stack). */
static id
um_default_library(id dev, id bundle, id *error)
{
	if (!bundle) {
		bundle = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSBundle"), sel_registerName("mainBundle"));
	}
	id rp = bundle ? ((id (*)(id, SEL))objc_msgSend)(bundle, sel_registerName("resourcePath")) : nil;
	char p[1024];
	if (!rp || !CFStringGetCString((CFStringRef)rp, p, (CFIndex)sizeof(p) - 20, kCFStringEncodingUTF8)) {
		um_set_error(error, UM_LIBERR_FILE_NOT_FOUND, "no default library: the bundle has no resource path");
		return nil;
	}
	strlcat(p, "/default.metallib", sizeof(p));
	return um_new_library_file(dev, p, error);
}
static id
um_lib_refuse(id *error, const char *sel)
{
	um_set_error(error, UM_LIBERR_UNSUPPORTED, "%s is not supported by UMMetal (precompiled metallibs only)", sel);
	return nil;
}
#define UM_LIB_REFUSE(sel) do { UM_ENTRY_ONCE(sel); return um_lib_refuse(error, sel); } while (0)
#define UM_LIB_REFUSE_CB(sel) do { \
	UM_ENTRY_ONCE(sel); \
	id err_ = nil; \
	um_lib_refuse(&err_, sel); \
	if (handler) { handler(nil, err_); } \
} while (0)
- (id)newDefaultLibrary
{
	UM_ENTRY_ONCE("newDefaultLibrary");
	return um_default_library(self, nil, NULL);
}
- (id)newDefaultLibraryWithBundle:(id)bundle error:(id *)error
{
	UM_ENTRY_ONCE("newDefaultLibraryWithBundle:error:");
	return um_default_library(self, bundle, error);
}
- (id)newLibraryWithStitchedDescriptorSPI:(id)desc error:(id *)error
{
	UM_ENTRY_ONCE("newLibraryWithStitchedDescriptorSPI:error:");
	return um_new_stitched_library(self, desc, error);
}
- (id)newLibraryWithStitchedDescriptor:(id)desc destinationBinaryArchive:(id)archive error:(id *)error
{
	(void)archive;
	UM_ENTRY_ONCE("newLibraryWithStitchedDescriptor:destinationBinaryArchive:error:");
	return um_new_stitched_library(self, desc, error);
}
/* The other three source forms: the same compile, synchronous (the handler runs before return, as Metal allows); a
   compiler task is not used. The handler gets the library (or the error) autoreleased, as Metal's own does. */
static void
um_source_cb(id dev, id source, id options, void (^handler)(id, id))
{
	id err = nil;
	id lib = um_new_library_source(dev, source, options, &err);
	if (handler) {
		handler(lib, lib ? nil : err);
	}
	if (lib) {
		((void (*)(id, SEL))objc_msgSend)(lib, sel_registerName("release"));
	}
}
- (void)newLibraryWithSource:(id)source options:(id)options completionHandler:(void (^)(id, id))handler
{
	UM_ENTRY_ONCE("newLibraryWithSource:options:completionHandler:");
	um_source_cb(self, source, options, handler);
}
- (id)newLibraryWithSource:(id)source options:(id)options compilerTask:(id)task error:(id *)error
{
	(void)task;
	UM_ENTRY_ONCE("newLibraryWithSource:options:compilerTask:error:");
	return um_new_library_source(self, source, options, error);
}
- (void)newLibraryWithSource:(id)source options:(id)options compilerTask:(id)task
    completionHandler:(void (^)(id, id))handler
{
	(void)task;
	UM_ENTRY_ONCE("newLibraryWithSource:options:compilerTask:completionHandler:");
	um_source_cb(self, source, options, handler);
}
/* Metal's own -newLibraryWithDescriptor: takes a stitched library descriptor too (CoreImage's
   CreateStitchedFunctionFromDescriptor: boot61 refused 100+ of them here). A descriptor with functionGraphs goes to
   the UMMetal stitched path; any other kind is refused with its class named. */
static id
um_lib_desc(id dev, id desc, id *error, const char *sel)
{
	if (desc && class_respondsToSelector(object_getClass(desc), sel_registerName("functionGraphs")) &&
	    class_respondsToSelector(object_getClass(desc), sel_registerName("functions"))) {
		return um_new_stitched_library(dev, desc, error);
	}
	um_set_error(error, UM_LIBERR_UNSUPPORTED, "%s with a %s is not supported by UMMetal", sel,
	    desc ? object_getClassName(desc) : "nil descriptor");
	return nil;
}
- (id)newLibraryWithDescriptor:(id)desc error:(id *)error
{
	UM_ENTRY_ONCE("newLibraryWithDescriptor:error:");
	return um_lib_desc(self, desc, error, "newLibraryWithDescriptor:error:");
}
- (id)newLibraryWithDescriptorSPI:(id)desc error:(id *)error
{
	UM_ENTRY_ONCE("newLibraryWithDescriptorSPI:error:");
	return um_lib_desc(self, desc, error, "newLibraryWithDescriptorSPI:error:");
}
- (id)newLibraryWithDescriptor:(id)desc destinationBinaryArchive:(id)archive error:(id *)error
{
	(void)archive;
	UM_ENTRY_ONCE("newLibraryWithDescriptor:destinationBinaryArchive:error:");
	return um_lib_desc(self, desc, error, "newLibraryWithDescriptor:destinationBinaryArchive:error:");
}
- (void)newLibraryWithDescriptor:(id)desc completionHandler:(void (^)(id, id))handler
{
	UM_ENTRY_ONCE("newLibraryWithDescriptor:completionHandler:");
	id err = nil;
	id l = um_lib_desc(self, desc, &err, "newLibraryWithDescriptor:completionHandler:");
	if (handler) {
		handler(l, err);
	}
	if (l) {
		((void (*)(id, SEL))objc_msgSend)(l, sel_registerName("release"));
	}
}
- (id)newLibraryWithDAG:(id)dag functions:(id)fns error:(id *)error
{
	(void)dag;
	(void)fns;
	UM_LIB_REFUSE("newLibraryWithDAG:functions:error:");
}
- (id)newLibraryWithFunctionArray:(id)fns error:(id *)error
{
	(void)fns;
	UM_LIB_REFUSE("newLibraryWithFunctionArray:error:");
}
- (id)newLibraryWithCIFilters:(id)filters imageFilterFunctionInfo:(id)info error:(id *)error
{
	(void)filters;
	(void)info;
	UM_LIB_REFUSE("newLibraryWithCIFilters:imageFilterFunctionInfo:error:");
}
- (id)newLibraryWithImageFilterFunctionsSPI:(id)fns imageFilterFunctionInfo:(id)info error:(id *)error
{
	(void)fns;
	(void)info;
	UM_LIB_REFUSE("newLibraryWithImageFilterFunctionsSPI:imageFilterFunctionInfo:error:");
}
- (id)newLibraryWithMPSGraphPackageURL:(id)url name:(id)name error:(id *)error
{
	(void)url;
	(void)name;
	UM_LIB_REFUSE("newLibraryWithMPSGraphPackageURL:name:error:");
}
- (id)newLibraryWithMetalPackageURL:(id)url error:(id *)error
{
	(void)url;
	UM_LIB_REFUSE("newLibraryWithMetalPackageURL:error:");
}
- (id)newDynamicLibrary:(id)lib error:(id *)error { (void)lib; UM_LIB_REFUSE("newDynamicLibrary:error:"); }
- (id)newDynamicLibrary:(id)lib computeDescriptor:(id)desc error:(id *)error
{
	(void)lib;
	(void)desc;
	UM_LIB_REFUSE("newDynamicLibrary:computeDescriptor:error:");
}
- (id)newDynamicLibraryWithURL:(id)url error:(id *)error { (void)url; UM_LIB_REFUSE("newDynamicLibraryWithURL:error:"); }
- (id)newDynamicLibraryWithURL:(id)url options:(NSUInteger)options error:(id *)error
{
	(void)url;
	(void)options;
	UM_LIB_REFUSE("newDynamicLibraryWithURL:options:error:");
}
- (id)newDynamicLibraryFromURL:(id)url error:(id *)error { (void)url; UM_LIB_REFUSE("newDynamicLibraryFromURL:error:"); }
- (id)newDynamicLibraryWithDescriptor:(id)desc error:(id *)error
{
	(void)desc;
	UM_LIB_REFUSE("newDynamicLibraryWithDescriptor:error:");
}
- (id)newBinaryLibraryWithOptions:(NSUInteger)options url:(id)url error:(id *)error
{
	(void)options;
	(void)url;
	UM_LIB_REFUSE("newBinaryLibraryWithOptions:url:error:");
}
- (id)compileVisibleFunction:(id)fn withDescriptor:(id)desc error:(id *)error
{
	(void)fn;
	(void)desc;
	UM_LIB_REFUSE("compileVisibleFunction:withDescriptor:error:");
}
- (id)compileVisibleFunction:(id)fn withDescriptor:(id)desc destinationBinaryArchive:(id)archive error:(id *)error
{
	(void)fn;
	(void)desc;
	(void)archive;
	UM_LIB_REFUSE("compileVisibleFunction:withDescriptor:destinationBinaryArchive:error:");
}
- (void)compileVisibleFunction:(id)fn withDescriptor:(id)desc completionHandler:(void (^)(id, id))handler
{
	(void)fn;
	(void)desc;
	UM_LIB_REFUSE_CB("compileVisibleFunction:withDescriptor:completionHandler:");
}
- (BOOL)supportsDynamicLibraries { return 0; }
- (BOOL)supportsRenderDynamicLibraries { return 0; }
- (BOOL)supportsBinaryLibraries { return 0; }
/* 0.5 compute pipelines: reflection is planned (nil), options ignored; the completion-handler forms call back before
   returning, as Metal allows */
- (id)newComputePipelineStateWithFunction:(id)fn error:(id *)error { return um_new_compute_pso(self, fn, nil, error); }
- (id)newComputePipelineStateWithFunction:(id)fn options:(NSUInteger)options reflection:(id *)reflection
    error:(id *)error
{
	(void)options;
	if (reflection) {
		*reflection = nil;
	}
	return um_new_compute_pso(self, fn, nil, error);
}
- (id)newComputePipelineStateWithDescriptor:(id)desc options:(NSUInteger)options reflection:(id *)reflection
    error:(id *)error
{
	(void)options;
	if (reflection) {
		*reflection = nil;
	}
	return um_new_compute_pso(self, nil, desc, error);
}
static void
um_cpso_cb(id p, id err, void (^h1)(id, id), void (^h2)(id, id, id))
{
	if (h1) {
		h1(p, err);
	}
	if (h2) {
		h2(p, nil, err);
	}
	if (p) {
		((void (*)(id, SEL))objc_msgSend)(p, sel_registerName("release"));
	}
}
- (void)newComputePipelineStateWithFunction:(id)fn completionHandler:(void (^)(id, id))handler
{
	id err = nil;
	um_cpso_cb(um_new_compute_pso(self, fn, nil, &err), err, handler, nil);
}
- (void)newComputePipelineStateWithFunction:(id)fn options:(NSUInteger)options
    completionHandler:(void (^)(id, id, id))handler
{
	(void)options;
	id err = nil;
	um_cpso_cb(um_new_compute_pso(self, fn, nil, &err), err, nil, handler);
}
- (void)newComputePipelineStateWithDescriptor:(id)desc options:(NSUInteger)options
    completionHandler:(void (^)(id, id, id))handler
{
	(void)options;
	id err = nil;
	um_cpso_cb(um_new_compute_pso(self, nil, desc, &err), err, nil, handler);
}
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; }
- (MTLSize)maxThreadsPerThreadgroup { return (MTLSize){ 1024, 1024, 1024 }; }

/* Stitched libraries (CoreImage's stitchable-function graphs, RenderBox): built on the host (wire 0.7). Metal's own
   -[_MTLDevice newLibraryWithStitchedDescriptor:error:] dereferences per-function bitcode hashes our functions do not
   have (boot52: iconservicesagent SIGSEGV in createStitchingScriptHash), so these answer it themselves. */
- (id)newLibraryWithStitchedDescriptor:(id)desc error:(id *)error { return um_new_stitched_library(self, desc, error); }
- (void)newLibraryWithStitchedDescriptor:(id)desc completionHandler:(void (^)(id, id))handler
{
	id err = nil;
	id l = um_new_stitched_library(self, desc, &err);
	if (handler) {
		handler(l, err);
	}
	if (l) {
		((void (*)(id, SEL))objc_msgSend)(l, sel_registerName("release"));
	}
}
- (id)newRenderPipelineStateWithDescriptor:(id)desc error:(id *)error { return um_new_render_pso(self, desc, error); }
- (id)newRenderPipelineStateWithDescriptor:(id)desc options:(NSUInteger)options reflection:(id *)reflection
    error:(id *)error
{
	(void)options;
	if (reflection) {
		*reflection = nil;   /* reflection: planned */
	}
	return um_new_render_pso(self, desc, error);
}
- (void)newRenderPipelineStateWithDescriptor:(id)desc completionHandler:(void (^)(id, id))handler
{
	id err = nil;
	id p = um_new_render_pso(self, desc, &err);
	if (handler) {
		handler(p, err);
	}
	if (p) {
		((void (*)(id, SEL))objc_msgSend)(p, sel_registerName("release"));
	}
}
- (void)newRenderPipelineStateWithDescriptor:(id)desc options:(NSUInteger)options
    completionHandler:(void (^)(id, id, id))handler
{
	(void)options;
	id err = nil;
	id p = um_new_render_pso(self, desc, &err);
	if (handler) {
		handler(p, nil, err);
	}
	if (p) {
		((void (*)(id, SEL))objc_msgSend)(p, sel_registerName("release"));
	}
}

/* Private SPI for umtltest: guest counters and the host's counters of this slot (UMTL_OP_STATS_QUERY). */
- (BOOL)_umtlGuestStats:(struct umtl_gstats *)g hostStats:(struct umtl_stats *)h
{
	struct umtl_chan *c = um_device_chan(self);
	if (!c) {
		return 0;
	}
	if (g) {
		umtl_chan_guest_stats(c, g);
	}
	return !h || umtl_chan_host_stats(c, h) == 0;
}

/* dev36 private SPI for umtltest relfree: out[0] releases deferred, out[1] of them released, out[2] pending */
- (BOOL)_umtlReleaseStats:(uint64_t *)out
{
	struct umtl_chan *c = um_device_chan(self);
	if (!c || !out) {
		return 0;
	}
	umtl_chan_rel_stats(c, out);
	return 1;
}

/* P-MTL ca-ios private SPI for umtltest: the process's IOSurface write-backs (um_wb_stats: out[0..5]) */
- (BOOL)_umtlWriteBackStats:(uint64_t *)out
{
	if (!out) {
		return 0;
	}
	um_wb_stats(out);
	return 1;
}

/* ---- features answered NO until implemented */
- (BOOL)supportPriorityBand { return 0; }
- (BOOL)supportsVertexAmplification { return 0; }
- (BOOL)supportsVertexAmplificationCount:(uint64_t)count { (void)count; return 0; }
- (BOOL)supportLazyInitialization { return 0; }

@end
