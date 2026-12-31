/*
 * CAMetalLayer drawables in the UMGPU GPU window (metal agent, 2026-12-23).
 *
 * QuartzCore creates a CAMetalLayer's drawable IOSurfaces itself, with IOSurfaceName "CAMetalLayer Drawable" or
 * "CAMetalLayer Display Drawable" and no IOSurfaceMemoryRegion, and CAMetalLayer has no hook to add properties.
 * Such a surface lives in guest RAM, so UMMetal's import of it is a bounded GPU-window copy that SyncIOSurface
 * repeats in both directions around every command buffer (about 2 MB per frame for a 640x400 drawable).
 * UMGPU registers an IOSurface memory region "UMGPUWindow" (host/backends/gpu/IOSURFACE_WINDOW.md). IOSurface.kext
 * consults a region only for surfaces named "QuartzCore" or "CA Framebuffer", and UMGPU takes only surfaces of
 * 1 MiB or more. A surface allocated there is imported zero-copy and needs no sync.
 *
 * QuartzCore makes every IOSurface through one generic function that calls IOSurfaceCreate without a name and sets
 * IOSurfaceName afterwards with IOSurfaceSetValue (static read: QuartzCore 0x7ff80d178be1, then 0x7ff80d178c0c), so
 * a drawable cannot be recognised by its properties at create time (boot45: 0 tagged). It is recognised by where it
 * is made instead: CAMetalLayer allocates drawable surfaces inside -nextDrawable, on the calling thread.
 *
 * So, in a process that created a UMMetalDevice:
 * - -[CAMetalLayer nextDrawable] is wrapped (method_setImplementation; the original IMP is called unchanged) to mark
 *   the thread while it runs;
 * - the import slot QuartzCore calls IOSurfaceCreate through is pointed at um_create below. While the thread is
 *   marked, a request of at least 1 MiB without a region gets IOSurfaceMemoryRegion = "UMGPUWindow" and
 *   IOSurfaceName = "QuartzCore" (CA renames it right after). Every other request goes to IOSurfaceCreate unchanged.
 *   If the tagged create fails, the untagged request is retried.
 * Only this process's copy of the slot's page changes (VM_PROT_COPY); no code is written. UMMETAL_SURFWIN=0 turns it
 * off.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "umsdk.h"
#include "umtl_chan.h"

int um_verbose(void);
#define SW_LOG(...) do { \
	if (um_verbose()) { fprintf(stderr, "UMMetal[%d %s]: ", getpid(), getprogname()); fprintf(stderr, __VA_ARGS__); \
	    fprintf(stderr, "\n"); } \
} while (0)

/* Mach-O 64-bit layouts (public ABI, mach-o/loader.h) */
struct sw_mh64 { uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved; };
struct sw_lc { uint32_t cmd, cmdsize; };
struct sw_seg64 {
	uint32_t cmd, cmdsize;
	char segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	int32_t maxprot, initprot;
	uint32_t nsects, flags;
};
struct sw_sect64 {
	char sectname[16], segname[16];
	uint64_t addr, size;
	uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};
#define SW_MH_MAGIC_64 0xfeedfacfu
#define SW_LC_SEGMENT_64 0x19u
#define SW_S_NON_LAZY 0x6u
#define SW_S_LAZY 0x7u
#define SW_S_SYMBOL_STUBS 0x8u

typedef void *(*sw_create_fn)(CFDictionaryRef);
static sw_create_fn sw_real;
static CFStringRef k_name, k_region, k_w, k_h, k_bpr, k_bpe, k_alloc, v_qc, v_win, v_d1, v_d2;
static volatile uint64_t sw_tagged, sw_small, sw_fallback, sw_calls, sw_calls_nd;
static _Thread_local int sw_in_next;   /* > 0 while this thread is inside -[CAMetalLayer nextDrawable] */
typedef id (*sw_next_fn)(id, SEL);
static sw_next_fn sw_orig_next;
static int sw_swizzled;
static int sw_patched;

static int64_t
sw_num(CFDictionaryRef d, CFStringRef k)
{
	CFTypeRef v = CFDictionaryGetValue(d, k);
	int64_t x = 0;
	if (v && CFGetTypeID(v) == CFNumberGetTypeID())
		CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &x);
	return x;
}

static void *
um_create(CFDictionaryRef props)
{
	__atomic_fetch_add(&sw_calls, 1, __ATOMIC_RELAXED);
	if (sw_in_next)
		__atomic_fetch_add(&sw_calls_nd, 1, __ATOMIC_RELAXED);
	if (props && CFGetTypeID(props) == CFDictionaryGetTypeID()) {
		CFTypeRef n = CFDictionaryGetValue(props, k_name);
		int drawable = sw_in_next > 0 || (n && (CFEqual(n, v_d1) || CFEqual(n, v_d2)));
		if (drawable && !CFDictionaryGetValue(props, k_region)) {
			int64_t h = sw_num(props, k_h), bpr = sw_num(props, k_bpr), as = sw_num(props, k_alloc);
			int64_t w = sw_num(props, k_w), bpe = sw_num(props, k_bpe);
			int64_t est = as ? as : bpr ? bpr * h : w * h * (bpe ? bpe : 4);
			if (est >= (1 << 20)) {
				CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, props);
				if (m) {
					CFDictionarySetValue(m, k_name, v_qc);
					CFDictionarySetValue(m, k_region, v_win);
					void *s = sw_real(m);
					CFRelease(m);
					if (s) {
						if (__atomic_fetch_add(&sw_tagged, 1, __ATOMIC_RELAXED) == 0)
							SW_LOG("drawable surface (%lld bytes) tagged IOSurfaceMemoryRegion=UMGPUWindow", (long long)est);
						return s;
					}
					__atomic_fetch_add(&sw_fallback, 1, __ATOMIC_RELAXED);
				}
			} else {
				__atomic_fetch_add(&sw_small, 1, __ATOMIC_RELAXED);
			}
		}
	}
	return sw_real(props);
}

#define SW_RANGES 32
static struct { uintptr_t lo, hi; int prot; } sw_rng[SW_RANGES];
static unsigned sw_nrng;
#define SW_MAXSLOT 16
static void **sw_slot[SW_MAXSLOT];
static unsigned sw_nslot;

/* Is a (an 8-byte slot) inside a readable mapping? Asks the VM (mach_vm_region) once per mapping and remembers it.
   The shared cache keeps a subcache's coalesced import slots at the start of its data mapping, outside every image,
   so image segments (dladdr) do not cover them. */
static int
sw_readable(uintptr_t a, int *prot)
{
	for (unsigned i = 0; i < sw_nrng; i++)
		if (a >= sw_rng[i].lo && a + 8 <= sw_rng[i].hi) {
			*prot = sw_rng[i].prot;
			return (sw_rng[i].prot & VM_PROT_READ) != 0;
		}
	mach_vm_address_t ra = a;
	mach_vm_size_t rs = 0;
	int info[16] = { 0 };
	uint32_t cnt = UM_VM_REGION_BASIC_INFO_COUNT_64;
	mach_port_t obj = 0;
	if (mach_vm_region(mach_task_self(), &ra, &rs, UM_VM_REGION_BASIC_INFO_64, info, &cnt, &obj) || ra > a ||
	    a + 8 > ra + rs)
		return 0;
	*prot = info[0];   /* vm_region_basic_info_64.protection */
	if (sw_nrng < SW_RANGES)
		sw_rng[sw_nrng].lo = ra, sw_rng[sw_nrng].hi = ra + rs, sw_rng[sw_nrng].prot = *prot, sw_nrng++;
	return (*prot & VM_PROT_READ) != 0;
}

static void
sw_consider(uintptr_t slot)
{
	int prot;
	if ((slot & 7) || !sw_readable(slot, &prot))
		return;
	if (*(void *volatile *)slot != (void *)sw_real)
		return;
	for (unsigned i = 0; i < sw_nslot; i++)
		if (sw_slot[i] == (void **)slot)
			return;
	if (sw_nslot >= SW_MAXSLOT)
		return;
	uintptr_t pg = slot & ~(uintptr_t)4095;
	kern_return_t kr = vm_protect(mach_task_self(), pg, 4096, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr) {
		syslog(LOG_NOTICE, "UMMetal: surface steering: vm_protect(%#lx) = %#x; drawables stay in guest RAM",
		    (unsigned long)pg, kr);
		return;
	}
	__atomic_store_n((void **)slot, (void *)um_create, __ATOMIC_RELEASE);
	if (!(prot & VM_PROT_WRITE))
		vm_protect(mach_task_self(), pg, 4096, 0, prot & 7);
	for (unsigned i = sw_nrng; i-- > 0;)   /* that page's protection may differ now; ask again next time */
		if (pg + 4096 > sw_rng[i].lo && pg < sw_rng[i].hi)
			sw_rng[i] = sw_rng[--sw_nrng];
	sw_slot[sw_nslot++] = (void **)slot;
}

/* Every import slot QuartzCore reaches IOSurfaceCreate through: its own pointer sections and the slots its __stubs
   jump through. In the shared cache those are coalesced slots at the start of the subcache's data mapping, outside
   every image (static read: QuartzCore's stub at 0x7ff80d40dc76 jumps through 0x7ff84001cfc0). Only well-formed stub
   entries are followed: scanning __text for ff 15/ff 25 bytes produced bogus slot addresses, and reading one of
   them raised SIGBUS (boot44). */
static void
sw_scan(const struct sw_mh64 *mh, intptr_t slide)
{
	const uint8_t *q = (const uint8_t *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++) {
		const struct sw_lc *lc = (const struct sw_lc *)q;
		if (lc->cmd == SW_LC_SEGMENT_64) {
			const struct sw_seg64 *sg = (const struct sw_seg64 *)q;
			const struct sw_sect64 *sc = (const struct sw_sect64 *)(sg + 1);
			for (uint32_t j = 0; j < sg->nsects; j++, sc++) {
				uintptr_t a = (uintptr_t)(sc->addr + slide);
				uint32_t type = sc->flags & 0xff;
				if (type == SW_S_NON_LAZY || type == SW_S_LAZY) {
					for (uint64_t o = 0; o + 8 <= sc->size; o += 8)
						sw_consider(a + o);
				} else if (type == SW_S_SYMBOL_STUBS) {
					/* x86_64 stubs are "jmp *disp32(%rip)" (ff 25), reserved2 bytes each */
					uint32_t st = sc->reserved2 ? sc->reserved2 : 6;
					const uint8_t *t = (const uint8_t *)a;
					for (uint64_t o = 0; st >= 6 && o + st <= sc->size; o += st)
						if (t[o] == 0xff && t[o + 1] == 0x25) {
							int32_t d;
							memcpy(&d, t + o + 2, 4);
							sw_consider(a + o + 6 + (intptr_t)d);
						}
				}
			}
		}
		q += lc->cmdsize;
	}
}

static id
sw_next_drawable(id self, SEL cmd)
{
	sw_in_next++;
	id d = sw_orig_next(self, cmd);
	sw_in_next--;
	return d;
}

static void
sw_swizzle(void)
{
	if (sw_swizzled)
		return;
	Class c = objc_getClass("CAMetalLayer");
	Method m = c ? class_getInstanceMethod(c, sel_registerName("nextDrawable")) : NULL;
	if (!m)
		return;
	sw_swizzled = 1;
	sw_orig_next = (sw_next_fn)method_setImplementation(m, (IMP)sw_next_drawable);
	SW_LOG("surface steering: -[CAMetalLayer nextDrawable] wrapped");
}

static void
sw_image_added(const struct mach_header *h, intptr_t slide)
{
	Dl_info di;
	if (sw_patched || !dladdr(h, &di) || !di.dli_fname)
		return;
	size_t n = strlen(di.dli_fname);
	static const char suf[] = "/QuartzCore.framework/Versions/A/QuartzCore";
	if (n < sizeof(suf) - 1 || strcmp(di.dli_fname + n - (sizeof(suf) - 1), suf))
		return;
	const struct sw_mh64 *mh = (const struct sw_mh64 *)h;
	if (mh->magic != SW_MH_MAGIC_64)
		return;
	sw_patched = 1;
	uint64_t t0 = umtl_now_ns();
	sw_scan(mh, slide);
	SW_LOG("surface steering: %u IOSurfaceCreate slot(s) in QuartzCore retargeted (%.2f ms)", sw_nslot,
	    (double)(umtl_now_ns() - t0) / 1e6);
	if (!sw_nslot)
		syslog(LOG_NOTICE, "UMMetal: surface steering: no IOSurfaceCreate slot found in QuartzCore");
	sw_swizzle();   /* objc_getClass is nil if QuartzCore's classes are not mapped yet; install retries */
}

static CFStringRef
sw_str(const char *s)
{
	return CFStringCreateWithCString(kCFAllocatorDefault, s, kCFStringEncodingUTF8);
}

/* Called when a UMMetalDevice is created; installs once per process. */
void
um_surfwin_install(void)
{
	static int once;
	if (__atomic_exchange_n(&once, 1, __ATOMIC_ACQ_REL))
		return;
	const char *e = getenv("UMMETAL_SURFWIN");
	if (e && e[0] == '0')
		return;
	void *h = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW | RTLD_NOLOAD);
	if (!h)
		h = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW);
	sw_real = h ? (sw_create_fn)dlsym(h, "IOSurfaceCreate") : NULL;
	if (!sw_real)
		return;
	k_name = sw_str("IOSurfaceName");
	k_region = sw_str("IOSurfaceMemoryRegion");
	k_w = sw_str("IOSurfaceWidth");
	k_h = sw_str("IOSurfaceHeight");
	k_bpr = sw_str("IOSurfaceBytesPerRow");
	k_bpe = sw_str("IOSurfaceBytesPerElement");
	k_alloc = sw_str("IOSurfaceAllocSize");
	v_qc = sw_str("QuartzCore");
	v_win = sw_str("UMGPUWindow");
	v_d1 = sw_str("CAMetalLayer Drawable");
	v_d2 = sw_str("CAMetalLayer Display Drawable");
	/* runs sw_image_added for every image already loaded, then for each later one (QuartzCore may come later) */
	_dyld_register_func_for_add_image(sw_image_added);
	if (sw_nslot)
		sw_swizzle();
}

void
um_surfwin_stats(uint64_t out[7])
{
	out[4] = __atomic_load_n(&sw_calls, __ATOMIC_RELAXED);
	out[5] = __atomic_load_n(&sw_calls_nd, __ATOMIC_RELAXED);
	out[6] = (uint64_t)sw_swizzled;
	out[0] = sw_nslot;
	out[1] = __atomic_load_n(&sw_tagged, __ATOMIC_RELAXED);
	out[2] = __atomic_load_n(&sw_small, __ATOMIC_RELAXED);
	out[3] = __atomic_load_n(&sw_fallback, __ATOMIC_RELAXED);
}
