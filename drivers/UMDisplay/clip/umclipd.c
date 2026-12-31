/*
 * umclipd: the guest half of the xnu-um clipboard (include/um/dev_display.h 1.2). A LaunchAgent in the user's GUI
 * session (org.xnu-um.umclipd.plist) that moves UTF-8 text between the general pasteboard (NSPasteboard) and the
 * host viewer, through UMDisplay's UMClipboard user client (drivers/UMDisplay/UMFramebuffer.cpp):
 *   - host -> guest: when the host's text sequence moves, read it (selector 1) and put it on the pasteboard;
 *   - guest -> host: when the pasteboard's changeCount moves (and not by our own write), take its plain text and
 *     write it (selector 2), at most 1 MiB (a larger text is skipped and counted).
 * It polls: 300 ms while a viewer client is connected (GetState: enabled), 2 s otherwise; nothing else runs. With no
 * UMClipboard (the host runs no viewer, or clip=0) it exits 0 at once, and launchd does not restart it.
 * Text never goes to a shell, a file or the log; the log has sizes and counts only.
 *   umclipd           run (the LaunchAgent)
 *   umclipd --probe   open UMClipboard, print its state, exit (0: opened)
 * No SDK: the few declarations are below; build.sh links against stub dylibs with the real install names. AppKit is
 * dlopen'ed (the agent uses NSPasteboard through the Objective-C runtime's C API).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stddef.h>
#include <stdint.h>

typedef unsigned int mach_port_t;
typedef int kern_return_t;
typedef mach_port_t io_object_t, io_service_t, io_connect_t;
typedef const void *CFTypeRef;
typedef const void *CFStringRef;
typedef long CFIndex;
typedef struct { CFIndex location, length; } CFRange;
typedef void *id;
typedef void *SEL;
typedef long ssize_t;

extern mach_port_t mach_task_self_;
void *dlopen(const char *path, int mode);
void *dlsym(void *handle, const char *name);
int usleep(unsigned int us);
ssize_t write(int fd, const void *buf, size_t n);
int snprintf(char *s, size_t n, const char *fmt, ...);
int strcmp(const char *a, const char *b);
unsigned int getuid(void);
void exit(int status);

void *IOServiceMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t mainPort, const void *matching);
kern_return_t IOServiceOpen(io_service_t service, mach_port_t owningTask, uint32_t type, io_connect_t *connect);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IOObjectRelease(io_object_t object);
kern_return_t IOConnectCallMethod(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t nin, const void *sin,
                                  size_t sinlen, uint64_t *out, uint32_t *nout, void *sout, size_t *soutlen);

CFStringRef CFStringCreateWithBytes(CFTypeRef alloc, const uint8_t *bytes, CFIndex n, uint32_t enc, unsigned char ext);
CFIndex CFStringGetLength(CFStringRef s);
CFIndex CFStringGetBytes(CFStringRef s, CFRange r, uint32_t enc, uint8_t loss, unsigned char ext, uint8_t *buf,
                         CFIndex max, CFIndex *used);
void CFRelease(CFTypeRef cf);

id objc_getClass(const char *name);
SEL sel_registerName(const char *name);
void objc_msgSend(void);   /* called only through casts to the exact method types below */
void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *pool);

#define RTLD_LAZY 1
#define kCFStringEncodingUTF8 0x08000100u
#define CLIP_MAX (1u << 20)                  /* UMDISP_CLIP_MAX */
#define kUMClipOpenType 0x554d4342u          /* 'UMCB' */
enum { SEL_STATE = 0, SEL_READ = 1, SEL_WRITE = 2 };

static uint8_t g_buf[CLIP_MAX];              /* one text at a time, either way (BSS: touched only as used) */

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
#define LOG(...) do { char b_[256]; snprintf(b_, sizeof(b_), "umclipd: " __VA_ARGS__); logf_(b_); } while (0)

static io_connect_t open_clip(kern_return_t *kr_out)
{
	io_service_t s = IOServiceGetMatchingService(0, IOServiceMatching("UMClipboard"));
	io_connect_t c = 0;
	*kr_out = -1;
	if (!s)
		return 0;
	*kr_out = IOServiceOpen(s, mach_task_self_, kUMClipOpenType, &c);
	IOObjectRelease(s);
	return *kr_out == 0 ? c : 0;
}

/* st: enabled, host_seq, host_len, guest_seq, size */
static kern_return_t get_state(io_connect_t c, uint64_t st[5])
{
	uint32_t n = 5;
	return IOConnectCallMethod(c, SEL_STATE, NULL, 0, NULL, 0, st, &n, NULL, NULL);
}

struct pb {
	id pb, type;
	SEL changeCount, stringForType, clearContents, setStringForType;
};

static int pb_init(struct pb *p)
{
	void *ak = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_LAZY);
	id *tp = ak ? (id *)dlsym(ak, "NSPasteboardTypeString") : NULL;
	id cls = objc_getClass("NSPasteboard");
	if (!tp || !*tp || !cls)
		return -1;
	p->type = *tp;
	p->changeCount = sel_registerName("changeCount");
	p->stringForType = sel_registerName("stringForType:");
	p->clearContents = sel_registerName("clearContents");
	p->setStringForType = sel_registerName("setString:forType:");
	p->pb = ((id (*)(id, SEL))objc_msgSend)(cls, sel_registerName("generalPasteboard"));
	return p->pb ? 0 : -1;
}

static long pb_count(struct pb *p)
{
	return ((long (*)(id, SEL))objc_msgSend)(p->pb, p->changeCount);
}

/* the pasteboard's plain text as UTF-8 into g_buf: length, -1 none, -2 larger than CLIP_MAX */
static long pb_get(struct pb *p)
{
	CFStringRef s = ((CFStringRef (*)(id, SEL, id))objc_msgSend)(p->pb, p->stringForType, p->type);
	if (!s)
		return -1;
	CFIndex n = CFStringGetLength(s), used = 0;
	CFIndex done = CFStringGetBytes(s, (CFRange){ 0, n }, kCFStringEncodingUTF8, 0, 0, g_buf, CLIP_MAX, &used);
	return done < n ? -2 : (long)used;   /* s is autoreleased: the caller's pool */
}

static int pb_set(struct pb *p, const uint8_t *t, uint32_t n)
{
	CFStringRef s = CFStringCreateWithBytes(NULL, t, n, kCFStringEncodingUTF8, 0);
	if (!s)
		return -1;   /* not UTF-8 (the host only sends UTF-8) */
	((long (*)(id, SEL))objc_msgSend)(p->pb, p->clearContents);
	signed char ok = ((signed char (*)(id, SEL, CFStringRef, id))objc_msgSend)(p->pb, p->setStringForType, s, p->type);
	CFRelease(s);
	return ok ? 0 : -1;
}

int main(int argc, char **argv)
{
	kern_return_t kr;
	io_connect_t c = open_clip(&kr);
	if (argc > 1 && !strcmp(argv[1], "--probe")) {
		uint64_t st[5] = { 0 };
		kern_return_t k2 = c ? get_state(c, st) : -1;
		char b[200];
		snprintf(b, sizeof(b), "umclipd --probe: uid %u open %#x state %#x: enabled %llu host_seq %llu host_len %llu "
		         "guest_seq %llu size %llu\n", getuid(), (unsigned)kr, (unsigned)k2, (unsigned long long)st[0],
		         (unsigned long long)st[1], (unsigned long long)st[2], (unsigned long long)st[3], (unsigned long long)st[4]);
		logf_(b);
		return c ? 0 : 1;
	}
	if (!c) {
		LOG("no UMClipboard (open %#x): the host has no viewer clipboard, exiting\n", (unsigned)kr);
		return 0;
	}
	struct pb p;
	if (pb_init(&p)) {
		LOG("AppKit / NSPasteboard unavailable\n");
		return 1;
	}
	uint64_t st[5];
	if (get_state(c, st))
		return 1;
	uint64_t hseq = st[1];          /* text the host had before we started is not ours to apply */
	long cc = pb_count(&p), mine = -1;
	int on = 0;
	uint64_t to_guest = 0, to_host = 0, skipped = 0;
	LOG("started (uid %u), %llu bytes per direction\n", getuid(), (unsigned long long)st[4]);
	for (;;) {
		void *pool = objc_autoreleasePoolPush();
		if ((kr = get_state(c, st)) != 0) {
			LOG("UMClipboard gone (%#x), exiting\n", (unsigned)kr);
			exit(1);   /* launchd restarts us (KeepAlive SuccessfulExit=false) */
		}
		if (st[0] && !on)
			cc = pb_count(&p);   /* a new viewer client: the guest's next change goes to it, not an old text */
		on = st[0] != 0;
		if (on && st[1] != hseq && !(st[1] & 1)) {
			uint64_t out[2] = { 0, 0 };
			uint32_t no = 2;
			size_t sz = sizeof(g_buf);
			kr = IOConnectCallMethod(c, SEL_READ, NULL, 0, NULL, 0, out, &no, g_buf, &sz);
			if (kr == 0) {
				hseq = out[0];
				if (pb_set(&p, g_buf, (uint32_t)sz) == 0) {
					mine = cc = pb_count(&p);
					to_guest++;
					LOG("to the guest: %zu bytes (%llu texts)\n", sz, (unsigned long long)to_guest);
				}
			}   /* busy (the host kept writing): next round */
		}
		long n = on ? pb_count(&p) : cc;
		if (n != cc) {
			cc = n;
			long len = n != mine ? pb_get(&p) : -1;
			if (len >= 0) {
				kr = IOConnectCallMethod(c, SEL_WRITE, NULL, 0, g_buf, (size_t)len, NULL, NULL, NULL, NULL);
				if (kr == 0) {
					to_host++;
					LOG("to the host: %ld bytes (%llu texts)\n", len, (unsigned long long)to_host);
				}
			} else if (len == -2) {
				skipped++;
				LOG("skipped a pasteboard text over %u bytes (%llu skipped)\n", CLIP_MAX, (unsigned long long)skipped);
			}
		}
		objc_autoreleasePoolPop(pool);
		usleep(on ? 300000 : 2000000);
	}
}
