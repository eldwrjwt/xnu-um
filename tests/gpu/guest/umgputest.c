/*
 * umgputest: guest-side check of UMGPU's P-MTL1 user-client surface (drivers/UMGPU/umgpu_uc.h, dev_gpu.h 1.1):
 *   1. IOServiceOpen(UMGPUAccelerator, type = slot class) for VK (0) and MTL (1); GetInfo returns the class (7th
 *      scalar); type 2 must be refused.
 *   2. AllocMemory(4 MiB): two physically contiguous 2 MiB chunks mapped into this task; write + read back a
 *      pattern; ReleaseMemory.
 *   3. WaitTimeline on a value the host never reaches: returns a timeout (exercises the fence-page waiters count).
 *   4. ImportIOSurface (P-MTL1.7): a 256x256 BGRA IOSurface becomes a memory object by IOSurfaceID, with the surface's
 *      byte length and page segments; a bogus ID is refused; ReleaseMemory. VK class: always the surface's own pages
 *      (0 bytes copied, SyncIOSurface a no-op). MTL class with the GPU window on (P-G8): a bounded copy into a window
 *      buffer; SyncIOSurface round trips (buffer -> surface restores the import snapshot; a damaged range -> buffer ->
 *      surface comes back exactly), and GetCounters deltas match the bytes moved.
 *   5. MTL class, GPU window on: the "UMGPUWindow" IOSurface memory region (host/backends/gpu/IOSURFACE_WINDOW.md).
 *      A 1280x800 BGRA surface created untagged (guest RAM: bounded copy at import, SyncIOSurface per frame) against
 *      the same surface tagged IOSurfaceMemoryRegion = "UMGPUWindow" (+ IOSurfaceName "QuartzCore", the kext's gate):
 *      the tagged one is imported zero-copy, and N frames of CPU damage + SyncIOSurface move 0 bytes. A tagged
 *      256x256 surface is refused by the region (too small) and stays in guest RAM.
 *   6. Open types 0x554d4700 / 0x554d4701 ('UMG' 00/01, umgpu_uc.h) select VK / MTL like the bare 0 / 1 (GetInfo
 *      class); 0x554d4702 is refused.
 *   7. Teardown under load (boot46: dropImport panic when a crashing client was torn down mid-import). Child
 *      processes (this binary, argv[1] = "--churn") open an MTL slot and run 3 threads of ImportIOSurface /
 *      SyncIOSurface / ReleaseMemory / AllocMemory, keeping some records held. Each child dies mid-churn, in turn:
 *      kill -9 from here (no-senders at task exit), a NULL store of its own (SIGSEGV, like iconservicesagent), or
 *      IOServiceClose from its main thread while the others are still calling in (explicit close beside methods in
 *      flight). The kernel must survive every round, and GetCounters' live-import count must come back to where it
 *      was (no record leaked or dropped twice); slot closes must grow by one per child.
 * No SDK headers (see umfbtest.c). Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdint.h>

typedef unsigned int mach_port_t;
typedef int kern_return_t;
typedef mach_port_t io_object_t, io_service_t, io_connect_t;
typedef const void *CFDictionaryRef;
extern mach_port_t mach_task_self_;
int printf(const char *, ...);
int setvbuf(void *, char *, int, unsigned long);
extern void *__stdoutp;
void *IOServiceMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
kern_return_t IOServiceOpen(io_service_t service, mach_port_t owningTask, uint32_t type, io_connect_t *connect);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IOConnectCallMethod(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t nin, const void *sin,
                                  uint64_t sinlen, uint64_t *out, uint32_t *nout, void *sout, uint64_t *soutlen);

int posix_spawn(int *pid, const char *path, const void *fa, const void *attr, char *const argv[], char *const envp[]);
int kill(int pid, int sig);
int waitpid(int pid, int *status, int options);
int usleep(uint32_t us);
int pthread_create(void **t, const void *attr, void *(*fn)(void *), void *arg);
void _exit(int) __attribute__((noreturn));

typedef void *IOSurfaceRef;
extern const void *kIOSurfaceWidth, *kIOSurfaceHeight, *kIOSurfaceBytesPerElement, *kIOSurfacePixelFormat;
extern char kCFTypeDictionaryKeyCallBacks[], kCFTypeDictionaryValueCallBacks[];
void *CFDictionaryCreateMutable(const void *alloc, long cap, const void *kcb, const void *vcb);
void CFDictionarySetValue(void *d, const void *k, const void *v);
void *CFNumberCreate(const void *alloc, long type, const void *valuePtr);
void CFRelease(const void *cf);
const void *CFStringCreateWithCString(const void *alloc, const char *s, uint32_t enc);
IOSurfaceRef IOSurfaceCreate(const void *props);
uint32_t IOSurfaceGetID(IOSurfaceRef s);
kern_return_t IOSurfaceLock(IOSurfaceRef s, uint32_t options, uint32_t *seed);
kern_return_t IOSurfaceUnlock(IOSurfaceRef s, uint32_t options, uint32_t *seed);
void *IOSurfaceGetBaseAddress(IOSurfaceRef s);
uint64_t IOSurfaceGetAllocSize(IOSurfaceRef s);

enum { SEL_GETINFO = 0, SEL_RELEASE = 3, SEL_WAIT = 4, SEL_IMPORT_SURFACE = 5, SEL_ALLOC = 6, SEL_SYNC_SURFACE = 7,
       SEL_COUNTERS = 8 };
enum { CNT_COPIES, CNT_IMPORT_BYTES, CNT_TO_GPU, CNT_FROM_GPU, CNT_HELD, CNT_SYNCS, CNT_N };
#define CHUNK (2u << 20)

static int fails;

static void setnum(void *d, const void *key, int32_t v)
{
	void *n = CFNumberCreate(0, 3 /* kCFNumberSInt32Type */, &v);
	CFDictionarySetValue(d, key, n);
	CFRelease(n);
}

/* 4. ImportIOSurface: by ID; the surface's own pages, or (MTL + GPU window) a bounded copy kept in step by SyncIOSurface */
static uint32_t pat(uint32_t i) { return 0xff000000u | i; }

/* words [lo, hi) of the surface (as one linear array) := v, or the pattern when v == 0 */
static void fill(IOSurfaceRef sf, uint32_t lo, uint32_t hi, uint32_t v)
{
	if (IOSurfaceLock(sf, 0, 0))
		return;
	volatile uint32_t *p = (volatile uint32_t *)IOSurfaceGetBaseAddress(sf);
	for (uint32_t i = lo; i < hi; i++)
		p[i] = v ? v : pat(i);
	IOSurfaceUnlock(sf, 0, 0);
}

/* mismatches against: pattern everywhere except [dlo, dhi) == dv */
static uint32_t verify(IOSurfaceRef sf, uint32_t words, uint32_t dlo, uint32_t dhi, uint32_t dv)
{
	if (IOSurfaceLock(sf, 1 /* read-only */, 0))
		return words;
	volatile uint32_t *p = (volatile uint32_t *)IOSurfaceGetBaseAddress(sf);
	uint32_t bad = 0;
	for (uint32_t i = 0; i < words; i++)
		bad += p[i] != (i >= dlo && i < dhi ? dv : pat(i));
	IOSurfaceUnlock(sf, 1, 0);
	return bad;
}

static void counters(io_connect_t c, uint64_t *v)
{
	uint32_t n = CNT_N;
	for (int i = 0; i < CNT_N; i++)
		v[i] = 0;
	if (IOConnectCallMethod(c, SEL_COUNTERS, 0, 0, 0, 0, v, &n, 0, 0) || n != CNT_N) {
		printf("umgputest:   GetCounters failed (%u scalars)\n", n);
		fails++;
	}
}

static uint64_t sync_surface(io_connect_t c, uint64_t id, uint64_t off, uint64_t len, uint64_t dir, kern_return_t *kr)
{
	uint64_t in[4] = { id, off, len, dir }, out[1] = { 0 };
	uint32_t n = 1;
	*kr = IOConnectCallMethod(c, SEL_SYNC_SURFACE, in, 4, 0, 0, out, &n, 0, 0);
	return out[0];
}

static void import_surface(io_connect_t c, uint32_t cls)
{
	void *d = CFDictionaryCreateMutable(0, 0, kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);
	setnum(d, kIOSurfaceWidth, 256);
	setnum(d, kIOSurfaceHeight, 256);
	setnum(d, kIOSurfaceBytesPerElement, 4);
	setnum(d, kIOSurfacePixelFormat, 0x42475241 /* 'BGRA' */);
	IOSurfaceRef sf = IOSurfaceCreate(d);
	CFRelease(d);
	if (!sf) {
		printf("umgputest:   IOSurfaceCreate failed\n");
		fails++;
		return;
	}
	uint32_t sid = IOSurfaceGetID(sf);
	uint64_t asz = IOSurfaceGetAllocSize(sf);
	uint32_t words = (uint32_t)(asz / 4);
	fill(sf, 0, words, 0);
	uint64_t c0[CNT_N], c1[CNT_N], c2[CNT_N];
	counters(c, c0);
	uint64_t in[2] = { sid, 0 }, out[4] = { 0, 0, 0, 0 };
	uint32_t n = 4;
	kern_return_t kr = IOConnectCallMethod(c, SEL_IMPORT_SURFACE, in, 2, 0, 0, out, &n, 0, 0);
	uint64_t copied = n >= 4 ? out[3] : 0;
	printf("umgputest:   ImportIOSurface(id %u, alloc size %llu) kr %#x: memory id %llu, %llu bytes, %llu segments, "
	       "%llu bytes copied (%s)\n", sid, (unsigned long long)asz, kr, (unsigned long long)out[0],
	       (unsigned long long)out[1], (unsigned long long)out[2], (unsigned long long)copied,
	       copied ? "bounded copy into a GPU-window buffer" : "the surface's own pages");
	if (kr || n != 4 || out[1] < 256 * 256 * 4 || out[1] < asz || (out[1] & 4095) || out[2] == 0)
		fails++;
	if (copied && (cls != 1 || copied != out[1]))   /* only MTL slots copy, and then the whole surface */
		fails++;
	if (kr == 0) {
		uint64_t id = out[0];
		kern_return_t k1, k2, k3;
		if (copied) {
			/* buffer -> surface restores the snapshot taken at import */
			fill(sf, 0, words, 0x55555555u);
			uint64_t s1 = sync_surface(c, id, 0, 0, 2, &k1);
			uint32_t bad1 = verify(sf, words, 0, 0, 0);
			/* CPU damage of 40 KiB at +40 KiB -> buffer, then wipe, then buffer -> surface: only the damage differs */
			const uint32_t dlo = 10240, dhi = 20480;
			fill(sf, dlo, dhi, 0x11111111u);
			uint64_t s2 = sync_surface(c, id, (uint64_t)dlo * 4, (uint64_t)(dhi - dlo) * 4, 1, &k2);
			fill(sf, 0, words, 0x22222222u);
			uint64_t s3 = sync_surface(c, id, 0, 0, 2, &k3);
			uint32_t bad2 = verify(sf, words, dlo, dhi, 0x11111111u);
			counters(c, c1);
			printf("umgputest:   SyncIOSurface: from GPU %llu B (kr %#x, %u mismatches), damage to GPU %llu B (kr %#x), "
			       "from GPU %llu B (kr %#x, %u mismatches)\n", (unsigned long long)s1, k1, bad1,
			       (unsigned long long)s2, k2, (unsigned long long)s3, k3, bad2);
			printf("umgputest:   counters: copies +%llu, import +%llu B, to GPU +%llu B, from GPU +%llu B, held +%llu B, "
			       "syncs +%llu\n", (unsigned long long)(c1[CNT_COPIES] - c0[CNT_COPIES]),
			       (unsigned long long)(c1[CNT_IMPORT_BYTES] - c0[CNT_IMPORT_BYTES]),
			       (unsigned long long)(c1[CNT_TO_GPU] - c0[CNT_TO_GPU]),
			       (unsigned long long)(c1[CNT_FROM_GPU] - c0[CNT_FROM_GPU]),
			       (unsigned long long)(c1[CNT_HELD] - c0[CNT_HELD]), (unsigned long long)(c1[CNT_SYNCS] - c0[CNT_SYNCS]));
			if (k1 || k2 || k3 || s1 != asz || s2 != (uint64_t)(dhi - dlo) * 4 || s3 != asz || bad1 || bad2)
				fails++;
			if (c1[CNT_COPIES] - c0[CNT_COPIES] != 1 || c1[CNT_IMPORT_BYTES] - c0[CNT_IMPORT_BYTES] != asz ||
			    c1[CNT_TO_GPU] - c0[CNT_TO_GPU] != s2 || c1[CNT_FROM_GPU] - c0[CNT_FROM_GPU] != s1 + s3 ||
			    c1[CNT_HELD] - c0[CNT_HELD] != asz || c1[CNT_SYNCS] - c0[CNT_SYNCS] != 3)
				fails++;
			/* out of range */
			sync_surface(c, id, asz, 4096, 1, &k1);
			if ((unsigned)k1 != 0xe00002c2u)
				fails++;
		} else {
			uint64_t s0 = sync_surface(c, id, 0, 0, 1, &k1);
			printf("umgputest:   SyncIOSurface on the surface's own pages: %llu B (kr %#x; want 0 B, 0)\n",
			       (unsigned long long)s0, k1);
			if (k1 || s0)
				fails++;
		}
		in[0] = id;
		kr = IOConnectCallMethod(c, SEL_RELEASE, in, 1, 0, 0, 0, 0, 0, 0);
		printf("umgputest:   ReleaseMemory(%llu) = %#x\n", (unsigned long long)id, kr);
		if (kr)
			fails++;
		counters(c, c2);
		if (c2[CNT_HELD] != c0[CNT_HELD]) {
			printf("umgputest:   window bytes held after release: %llu, before import %llu\n",
			       (unsigned long long)c2[CNT_HELD], (unsigned long long)c0[CNT_HELD]);
			fails++;
		}
	}
	in[0] = 0x7ffffff0u;
	n = 4;
	kr = IOConnectCallMethod(c, SEL_IMPORT_SURFACE, in, 2, 0, 0, out, &n, 0, 0);
	printf("umgputest:   ImportIOSurface(bogus id) = %#x (want kIOReturnNotFound 0xe00002f0)\n", kr);
	if ((unsigned)kr != 0xe00002f0u)
		fails++;
	CFRelease(sf);
}

static int one(io_service_t svc, uint32_t cls)
{
	io_connect_t c = 0;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self_, cls, &c);
	printf("umgputest: IOServiceOpen(UMGPUAccelerator, class %u) = %#x\n", cls, kr);
	if (kr)
		return 1;
	uint64_t out[7] = { 0 };
	uint32_t n = 7;
	kr = IOConnectCallMethod(c, SEL_GETINFO, 0, 0, 0, 0, out, &n, 0, 0);
	printf("umgputest:   GetInfo kr %#x: slot %llu slot_size %llu caps %#llx version %llu.%llu class %llu (%u scalars)\n", kr,
	       (unsigned long long)out[0], (unsigned long long)out[1], (unsigned long long)out[4],
	       (unsigned long long)(out[5] >> 16), (unsigned long long)(out[5] & 0xffff), (unsigned long long)out[6], n);
	if (kr || n != 7 || out[6] != cls)
		fails++;
	uint64_t in[3] = { 2 * CHUNK, 1 /* UMGPU_MEMF_COHERENT */, 0 }, ao[3] = { 0, 0, 0 };
	n = 3;
	kr = IOConnectCallMethod(c, SEL_ALLOC, in, 2, 0, 0, ao, &n, 0, 0);
	printf("umgputest:   AllocMemory(4 MiB) kr %#x: va %#llx id %llu, %llu segments (2 = both chunks contiguous)\n", kr,
	       (unsigned long long)ao[0], (unsigned long long)ao[1], (unsigned long long)ao[2]);
	if (kr == 0) {
		volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)ao[0];
		uint32_t nz = 0, bad = 0;
		for (uint32_t i = 0; i < 2 * CHUNK / 4; i += 1024)
			nz += p[i] != 0;
		for (uint32_t i = 0; i < 2 * CHUNK / 4; i++)
			p[i] = i * 2654435761u;
		for (uint32_t i = 0; i < 2 * CHUNK / 4; i++)
			bad += p[i] != i * 2654435761u;
		printf("umgputest:   chunk memory: %u nonzero samples before write (want 0), %u readback mismatches\n", nz, bad);
		if (nz || bad)
			fails++;
		in[0] = ao[1];
		kr = IOConnectCallMethod(c, SEL_RELEASE, in, 1, 0, 0, 0, 0, 0, 0);
		printf("umgputest:   ReleaseMemory(%llu) = %#x\n", (unsigned long long)ao[1], kr);
		if (kr)
			fails++;
	} else {
		fails++;
	}
	in[0] = 0; in[1] = 1ull << 60; in[2] = 30000000;   /* fence 0, unreachable value, 30 ms */
	kr = IOConnectCallMethod(c, SEL_WAIT, in, 3, 0, 0, 0, 0, 0, 0);
	printf("umgputest:   WaitTimeline(unreachable, 30 ms) = %#x (want kIOReturnTimeout 0xe00002d6)\n", kr);
	if ((unsigned)kr != 0xe00002d6u)
		fails++;
	import_surface(c, cls);
	IOServiceClose(c);
	return 0;
}

/* 5. the UMGPUWindow region */
enum { CNT_REGION_SURFACES = CNT_N, CNT_REGION_HELD, CNT_REGION_REFUSED, CNT_N9 };

static void counters9(io_connect_t c, uint64_t *v)
{
	uint32_t n = CNT_N9;
	for (int i = 0; i < CNT_N9; i++)
		v[i] = 0;
	if (IOConnectCallMethod(c, SEL_COUNTERS, 0, 0, 0, 0, v, &n, 0, 0) || n != CNT_N9) {
		printf("umgputest:   GetCounters(9) failed (%u scalars; an older UMGPU returns 6)\n", n);
		fails++;
	}
}

static IOSurfaceRef make_surface(int w, int h, int tagged)
{
	void *d = CFDictionaryCreateMutable(0, 0, kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);
	setnum(d, kIOSurfaceWidth, w);
	setnum(d, kIOSurfaceHeight, h);
	setnum(d, kIOSurfaceBytesPerElement, 4);
	setnum(d, kIOSurfacePixelFormat, 0x42475241 /* 'BGRA' */);
	if (tagged) {
		const void *k1 = CFStringCreateWithCString(0, "IOSurfaceMemoryRegion", 0x08000100 /* UTF-8 */);
		const void *v1 = CFStringCreateWithCString(0, "UMGPUWindow", 0x08000100);
		const void *k2 = CFStringCreateWithCString(0, "IOSurfaceName", 0x08000100);
		const void *v2 = CFStringCreateWithCString(0, "QuartzCore", 0x08000100);
		CFDictionarySetValue(d, k1, v1);
		CFDictionarySetValue(d, k2, v2);
		CFRelease(k1); CFRelease(v1); CFRelease(k2); CFRelease(v2);
	}
	IOSurfaceRef sf = IOSurfaceCreate(d);
	CFRelease(d);
	return sf;
}

/* import, then `frames` rounds of CPU damage (one 64-row band) + SyncIOSurface(to GPU); prints and checks the bytes */
static void region_case(io_connect_t c, const char *what, int w, int h, int tagged, int frames, int want_region)
{
	uint64_t c0[CNT_N9], c1[CNT_N9], c2[CNT_N9], c3[CNT_N9];
	counters9(c, c0);
	IOSurfaceRef sf = make_surface(w, h, tagged);
	if (!sf) {
		printf("umgputest:   %s: IOSurfaceCreate failed\n", what);
		fails++;
		return;
	}
	counters9(c, c1);
	uint64_t asz = IOSurfaceGetAllocSize(sf);
	printf("umgputest:   %s: created (id %u, %llu B)\n", what, IOSurfaceGetID(sf), (unsigned long long)asz);
	uint32_t words = (uint32_t)(asz / 4);
	fill(sf, 0, words, 0);
	uint32_t bad0 = verify(sf, words, 0, 0, 0);
	uint64_t in[2] = { IOSurfaceGetID(sf), 0 }, out[4] = { 0, 0, 0, 0 };
	uint32_t n = 4;
	kern_return_t kr = IOConnectCallMethod(c, SEL_IMPORT_SURFACE, in, 2, 0, 0, out, &n, 0, 0);
	uint64_t copied = n >= 4 ? out[3] : 0, synced = 0;
	kern_return_t ks = 0;
	printf("umgputest:   %s: CPU fill ok, import kr %#x\n", what, kr);
	uint32_t band = (uint32_t)w * 64;
	for (int f = 0; kr == 0 && f < frames; f++) {
		uint32_t lo = ((uint32_t)f * band) % (words - band);
		fill(sf, lo, lo + band, 0x10000000u + (uint32_t)f);
		kern_return_t k;
		synced += sync_surface(c, out[0], (uint64_t)lo * 4, (uint64_t)band * 4, 1, &k);
		ks |= k;
	}
	counters9(c, c2);
	int in_region = c1[CNT_REGION_SURFACES] - c0[CNT_REGION_SURFACES] == 1;
	printf("umgputest:   %s %dx%d: alloc %llu B, %s (region +%llu surfaces, +%llu B held, +%llu refused), "
	       "pattern mismatches %u; import kr %#x: %llu segments, %llu B copied; %d frames: %llu B synced to GPU "
	       "(kr %#x), counters to GPU +%llu B\n", what, w, h, (unsigned long long)asz,
	       in_region ? "in the GPU window" : "in guest RAM",
	       (unsigned long long)(c1[CNT_REGION_SURFACES] - c0[CNT_REGION_SURFACES]),
	       (unsigned long long)(c1[CNT_REGION_HELD] - c0[CNT_REGION_HELD]),
	       (unsigned long long)(c1[CNT_REGION_REFUSED] - c0[CNT_REGION_REFUSED]), bad0, kr,
	       (unsigned long long)out[2], (unsigned long long)copied, frames, (unsigned long long)synced, ks,
	       (unsigned long long)(c2[CNT_TO_GPU] - c0[CNT_TO_GPU]));
	if (kr || ks || bad0 || in_region != want_region)
		fails++;
	if (want_region && (copied || synced || out[2] != 1))   /* zero-copy, one contiguous run */
		fails++;
	if (!want_region && tagged && c1[CNT_REGION_REFUSED] - c0[CNT_REGION_REFUSED] != 1)
		fails++;
	if (kr == 0) {
		in[0] = out[0];
		if (IOConnectCallMethod(c, SEL_RELEASE, in, 1, 0, 0, 0, 0, 0, 0))
			fails++;
	}
	CFRelease(sf);
	counters9(c, c3);
	if (c3[CNT_REGION_SURFACES] != c0[CNT_REGION_SURFACES] || c3[CNT_REGION_HELD] != c0[CNT_REGION_HELD]) {
		printf("umgputest:   %s: region still holds %llu surfaces / %llu B after release (before: %llu / %llu)\n",
		       what, (unsigned long long)c3[CNT_REGION_SURFACES], (unsigned long long)c3[CNT_REGION_HELD],
		       (unsigned long long)c0[CNT_REGION_SURFACES], (unsigned long long)c0[CNT_REGION_HELD]);
		fails++;
	}
}

static void region_test(io_service_t svc)
{
	io_connect_t c = 0;
	if (IOServiceOpen(svc, mach_task_self_, 1, &c)) {
		fails++;
		return;
	}
	printf("umgputest: 5. UMGPUWindow IOSurface region (MTL slot)\n");
	region_case(c, "untagged", 1280, 800, 0, 300, 0);
	region_case(c, "tagged", 1280, 800, 1, 300, 1);
	region_case(c, "tagged small", 256, 256, 1, 0, 0);
	IOServiceClose(c);
}

/* 7. teardown under load */
enum { CNT_LIVE = CNT_N9, CNT_CLOSES, CNT_N11 };
enum { CHURN_THREADS = 3, CHURN_HOLD = 48, CHURN_ROUNDS = 24 };
static io_connect_t gc;
static volatile int gstop;
static uint32_t gsid[2];
static volatile uint32_t gops;

static void rel(uint64_t id)
{
	uint64_t in[1] = { id };
	IOConnectCallMethod(gc, SEL_RELEASE, in, 1, 0, 0, 0, 0, 0, 0);
}

static void *churn(void *arg)
{
	uint64_t held[CHURN_HOLD];
	int nh = 0;
	uint32_t seed = (uint32_t)(uintptr_t)arg * 2654435761u + 1;
	while (!gstop) {
		seed = seed * 1103515245u + 12345u;
		uint64_t in[2] = { gsid[(seed >> 8) & 1], 0 }, out[4] = { 0, 0, 0, 0 };
		uint32_t n = 4;
		if (IOConnectCallMethod(gc, SEL_IMPORT_SURFACE, in, 2, 0, 0, out, &n, 0, 0) == 0) {
			uint64_t sin[4] = { out[0], 0, 0, 1 }, so[1] = { 0 };
			uint32_t sn = 1;
			IOConnectCallMethod(gc, SEL_SYNC_SURFACE, sin, 4, 0, 0, so, &sn, 0, 0);
			if (nh < CHURN_HOLD && ((seed >> 16) & 1))
				held[nh++] = out[0];
			else
				rel(out[0]);
		}
		if (((seed >> 20) & 15) == 0) {
			uint64_t ain[2] = { CHUNK, 0 }, ao[3] = { 0, 0, 0 };
			uint32_t an = 3;
			if (IOConnectCallMethod(gc, SEL_ALLOC, ain, 2, 0, 0, ao, &an, 0, 0) == 0) {
				((volatile uint32_t *)(uintptr_t)ao[0])[seed & 1023] = seed;   /* touch the task mapping */
				if (nh < CHURN_HOLD)
					held[nh++] = ao[1];
				else
					rel(ao[1]);
			}
		}
		if (nh == CHURN_HOLD) {
			while (nh > CHURN_HOLD / 2)
				rel(held[--nh]);
		}
		__atomic_fetch_add(&gops, 1, __ATOMIC_RELAXED);
	}
	return 0;
}

/* the child: argv = { path, "--churn", mode digit, delay digits (ms) } */
static int churn_child(io_service_t svc, int mode, uint32_t ms)
{
	if (IOServiceOpen(svc, mach_task_self_, 0x554d4701u, &gc) != 0)
		return 3;
	IOSurfaceRef a = make_surface(256, 256, 0), b = make_surface(1280, 800, 1);
	if (!a || !b)
		return 4;
	gsid[0] = IOSurfaceGetID(a);
	gsid[1] = IOSurfaceGetID(b);
	void *t[CHURN_THREADS];
	for (uintptr_t i = 0; i < CHURN_THREADS; i++)
		if (pthread_create(&t[i], 0, churn, (void *)(i + 1)) != 0)
			return 5;
	while (__atomic_load_n(&gops, __ATOMIC_RELAXED) < 20)
		usleep(1000);
	usleep(ms * 1000);
	if (mode == 1)
		*(volatile int *)(uintptr_t)8 = 0;   /* SIGSEGV with 3 threads in the user client */
	if (mode == 2) {
		IOServiceClose(gc);   /* explicit close beside methods in flight */
		usleep(50000);
		_exit(0);
	}
	for (;;)
		usleep(1000000);   /* mode 0: the parent's kill -9 */
}

static void counters11(io_connect_t c, uint64_t *v)
{
	uint32_t n = CNT_N11;
	for (int i = 0; i < CNT_N11; i++)
		v[i] = 0;
	if (IOConnectCallMethod(c, SEL_COUNTERS, 0, 0, 0, 0, v, &n, 0, 0) || n != CNT_N11) {
		printf("umgputest:   GetCounters(11) failed (%u scalars; an older UMGPU returns 9)\n", n);
		fails++;
	}
}

static void teardown_test(io_service_t svc, const char *self)
{
	io_connect_t c = 0;
	if (IOServiceOpen(svc, mach_task_self_, 1, &c)) {
		fails++;
		return;
	}
	printf("umgputest: 7. client teardown under load (%d children x %d threads)\n", CHURN_ROUNDS, CHURN_THREADS);
	uint64_t c0[CNT_N11], c1[CNT_N11];
	counters11(c, c0);
	static const char *how[3] = { "kill -9", "SIGSEGV", "IOServiceClose" };
	uint64_t heldmax[3] = { 0, 0, 0 }, heldsum[3] = { 0, 0, 0 };
	int dead[3] = { 0, 0, 0 };
	for (int r = 0; r < CHURN_ROUNDS; r++) {
		int mode = r % 3;
		uint32_t ms = 10 + (uint32_t)(r * 37) % 190;
		char m[2] = { (char)('0' + mode), 0 }, d[4] = { (char)('0' + ms / 100), (char)('0' + ms / 10 % 10),
		    (char)('0' + ms % 10), 0 };
		char *av[5] = { (char *)self, (char *)"--churn", m, d, 0 };
		int pid = 0, st = 0;
		if (posix_spawn(&pid, self, 0, 0, av, 0) != 0) {
			printf("umgputest:   round %d: posix_spawn(%s) failed\n", r, self);
			fails++;
			break;
		}
		uint64_t live[CNT_N11];
		for (int w = 0; w < 500; w++) {   /* until the child holds records (it is churning), at most 5 s */
			counters11(c, live);
			if (live[CNT_LIVE] > c0[CNT_LIVE])
				break;
			usleep(10000);
		}
		usleep(ms * 1000 / 2);   /* inside the child's churn window: it dies by itself after 20 operations + ms */
		counters11(c, live);
		if (mode == 0)
			kill(pid, 9);
		else
			usleep(400000);
		int k = 0;
		while (waitpid(pid, &st, 1 /* WNOHANG */) == 0 && k++ < 100) {
			if (k == 50)
				kill(pid, 9);   /* a child that did not die by itself */
			usleep(100000);
		}
		uint64_t h = live[CNT_LIVE] - c0[CNT_LIVE];
		heldsum[mode] += h;
		if (h > heldmax[mode])
			heldmax[mode] = h;
		int sig = st & 0x7f, code = (st >> 8) & 0xff;
		int want = mode == 0 ? sig == 9 : mode == 1 ? sig == 11 : (sig == 0 && code == 0);
		dead[mode] += want;
		if (!want) {
			printf("umgputest:   round %d (%s): child status %#x (signal %d, exit %d) unexpected\n", r, how[mode], st,
			       sig, code);
			fails++;
		}
	}
	usleep(200000);
	counters11(c, c1);
	for (int i = 0; i < 3; i++)
		printf("umgputest:   %-14s %d/%d children died as planned; records held at the kill: max %llu, mean %llu\n",
		       how[i], dead[i], (CHURN_ROUNDS + 2 - i) / 3, (unsigned long long)heldmax[i],
		       (unsigned long long)(heldsum[i] / ((CHURN_ROUNDS + 2 - i) / 3)));
	printf("umgputest:   live import records %llu -> %llu (want equal), slot closes +%llu (want %d), window copy bytes "
	       "held %llu -> %llu\n", (unsigned long long)c0[CNT_LIVE], (unsigned long long)c1[CNT_LIVE],
	       (unsigned long long)(c1[CNT_CLOSES] - c0[CNT_CLOSES]), CHURN_ROUNDS, (unsigned long long)c0[CNT_HELD],
	       (unsigned long long)c1[CNT_HELD]);
	if (c1[CNT_LIVE] != c0[CNT_LIVE] || c1[CNT_CLOSES] - c0[CNT_CLOSES] != CHURN_ROUNDS || c1[CNT_HELD] != c0[CNT_HELD])
		fails++;
	IOServiceClose(c);
}

int main(int argc, char **argv)
{
	setvbuf(__stdoutp, 0, 2 /* _IONBF: lines survive a kill */, 0);
	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("UMGPUAccelerator"));
	if (!svc) {
		printf("umgputest: no UMGPUAccelerator\n");
		return 1;
	}
	if (argc >= 4 && argv[1][0] == '-' && argv[1][1] == '-' && argv[1][2] == 'c') {
		uint32_t ms = 0;
		for (const char *q = argv[3]; *q >= '0' && *q <= '9'; q++)
			ms = ms * 10 + (uint32_t)(*q - '0');
		return churn_child(svc, argv[2][0] - '0', ms);
	}
	if (argc >= 2 && argv[1][0] == '7') {   /* "umgputest 7": only the teardown step */
		teardown_test(svc, argv[0]);
		printf("umgputest: %s (%d failures)\n", fails ? "FAILED" : "ok", fails);
		return fails ? 1 : 0;
	}
	fails += one(svc, 0);
	fails += one(svc, 1);
	region_test(svc);
	for (uint32_t t = 0x554d4700u; t <= 0x554d4702u; t++) {
		io_connect_t ct = 0;
		kern_return_t k = IOServiceOpen(svc, mach_task_self_, t, &ct);
		uint64_t o[7] = { 0 };
		uint32_t n = 7;
		if (k == 0)
			k = IOConnectCallMethod(ct, SEL_GETINFO, 0, 0, 0, 0, o, &n, 0, 0);
		printf("umgputest: 6. IOServiceOpen(type %#x) + GetInfo = %#x, class %llu (want %s)\n", t, k,
		       (unsigned long long)o[6], t == 0x554d4702u ? "refused" : t == 0x554d4700u ? "0, class 0" : "0, class 1");
		if (t == 0x554d4702u ? k == 0 : (k != 0 || n != 7 || o[6] != t - 0x554d4700u))
			fails++;
		if (ct)
			IOServiceClose(ct);
	}
	io_connect_t c = 0;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self_, 2, &c);
	printf("umgputest: IOServiceOpen(class 2) = %#x (want refused)\n", kr);
	if (kr == 0) {
		fails++;
		IOServiceClose(c);
	}
	teardown_test(svc, argv[0]);
	printf("umgputest: %s (%d failures)\n", fails ? "FAILED" : "ok", fails);
	return fails ? 1 : 0;
}
