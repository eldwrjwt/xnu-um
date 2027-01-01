/*
 * UMIOMFB present op "pages" (umiomfb_present.h): layer 0's IOSurface shown zero-copy through
 * UMFramebuffer's scanout hook.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 *
 * IOSurface.kext (26's, com.apple.iokit.IOSurface) exports these member functions but no header
 * declares them. They are declared below by their exported names, as C functions whose first
 * argument is the object; the names are from nm of the kext, the 32-bit returns as another
 * project's guest notes give them (facts only; no code of theirs). The object is never touched otherwise.
 *
 * A swapped surface is shown once the GPU's writes to it are done. The compositor swaps a surface as soon as it
 * has committed the command buffer that draws it, and the GPU may still be drawing it for seconds (a shader's
 * first compile, say); shown then, the picture lacks what is not drawn yet. So the present first takes a
 * read-only CPU lock of the surface (IOSurface::lockSurface), which a GPU driver makes wait for the GPU's
 * pending writes of the surface and, where the GPU keeps its own copy, for that copy to reach the pages, as any
 * CPU reader's lock does; only then is it converted or handed to the scanout, and the lock is let go. The wait
 * has no time limit, as a CPU reader's has none; SwapEnd returns once the frame is on screen. That includes a GPU
 * device whose process has died: the GPU driver is not told, so the wait ends only when the swapping thread is
 * aborted (its process killed), as every other CPU lock of a surface with pending GPU writes. The waits of two
 * swaps may end in another order than the swaps began, so each swap takes a ticket as it begins, and one that ends
 * after a newer swap is on screen is not shown (it answers success): an older picture never replaces a newer one.
 *
 * A swap's surface is retained and its memory prepared (wired) while the scanout may read it: until
 * the swap after the next one has latched, so that the host never reads a page that was let go.
 * What is refused, with a line naming it: a swap without a desktop surface, an id the client cannot
 * see, a surface of a kind the scanout does not show (umiomfb_kind.h), a plane not starting on a
 * page, runs past the scanout's table. One kind is converted: half-float 'RGhA' into a kext buffer of
 * 8-bit BGRX (umiomfb_half.h, "half-float" below), with integers only. Logged once per kind: the format,
 * plane count, size and row bytes; and each of the first 20 swaps shown, with its program. Never addresses.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <kern/clock.h>
#include <sys/proc.h>

#include <um/dev_display.h>
#include "../umfb_scanout.h"
#include "umiomfb_calls.h"
#include "umiomfb_half.h"
#include "umiomfb_kind.h"
#include "umiomfb_present.h"
#include "umiomfb_scanout.h"

extern "C" {
OSObject *umiomfb_ios_lookup(void *root, uint32_t surfaceId, task_t task)
    __asm__("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");    /* retained, or NULL */
IOMemoryDescriptor *umiomfb_ios_memory(const OSObject *surface)
    __asm__("__ZNK9IOSurface19getMemoryDescriptorEv");
uint32_t umiomfb_ios_format(const OSObject *surface) __asm__("__ZNK9IOSurface14getPixelFormatEv");
uint32_t umiomfb_ios_width(const OSObject *surface) __asm__("__ZNK9IOSurface8getWidthEv");
uint32_t umiomfb_ios_height(const OSObject *surface) __asm__("__ZNK9IOSurface9getHeightEv");
uint32_t umiomfb_ios_bpr(const OSObject *surface) __asm__("__ZNK9IOSurface14getBytesPerRowEv");
uint32_t umiomfb_ios_planes(const OSObject *surface) __asm__("__ZNK9IOSurface13getPlaneCountEv");
uint32_t umiomfb_ios_plane_offset(const OSObject *surface, uint32_t plane)
    __asm__("__ZNK9IOSurface14getPlaneOffsetEj");
uint32_t umiomfb_ios_alloc(const OSObject *surface) __asm__("__ZNK9IOSurface12getAllocSizeEv");
uint32_t umiomfb_ios_base(const OSObject *surface) __asm__("__ZNK9IOSurface13getBaseOffsetEv");
/* A CPU lock of the surface and its unlock, with IOSurface's lock options, the seed after it in *seed where not
 * NULL: the lock a process's IOSurfaceLock takes. */
IOReturn umiomfb_ios_lock(OSObject *surface, uint32_t options, uint32_t *seed)
    __asm__("__ZN9IOSurface11lockSurfaceEjPj");
IOReturn umiomfb_ios_unlock(OSObject *surface, uint32_t options, uint32_t *seed)
    __asm__("__ZN9IOSurface13unlockSurfaceEjPj");
}

namespace {

constexpr uint32_t kMaxRuns = 8192;   /* 32 MiB of scattered 4 KiB pages */
constexpr uint32_t kLockReadOnly = 1;   /* IOSurface's kIOSurfaceLockReadOnly */

IOService *gFramebuffer;
void *gSurfaceRoot;
IOLock *gShowLock;
struct umiomfb_kinds gKinds;
struct umiomfb_seen gRefusalSeen;
uint64_t gSwapTickets;          /* atomic: the last ticket a swap took (the head of this file); the first is 1 */
uint64_t gShownTicket;          /* under gShowLock: the ticket of the swap last put on screen */

/* What the scanout may still read: the surface shown (cur) and the one before it (old). */
struct Shown {
	OSObject *surface;
	IOMemoryDescriptor *memory;
	uint32_t gen;
};
Shown gCur, gOld;

void
letGo(Shown *s)
{
	if (s->memory != nullptr) {
		s->memory->complete();
		s->memory->release();
	}
	if (s->surface != nullptr) {
		s->surface->release();
	}
	s->surface = nullptr;
	s->memory = nullptr;
	s->gen = 0;
}

/* Waits up to 100 ms for the host to latch flip `gen`. */
bool
latched(uint32_t gen)
{
	for (int i = 0; i < 100; i++) {
		if (gFramebuffer->callPlatformFunction(UMFB_FN_SCANOUT_DONE, false, (void *)(uintptr_t)gen, nullptr,
		    nullptr, nullptr) == kIOReturnSuccess) {
			return true;
		}
		IOSleep(1);
	}
	return false;
}

/* One line the first time each refusal reason (0..63) is met. */
void
refuse(uint32_t why, const char *what)
{
	if (umiomfb_first(&gRefusalSeen, why)) {
		IOLog("UMIOMFB: present refused: %s (logged once)\n", what);
	}
}

/* With gShowLock held: true when a swap that began after the one with `ticket` is already on screen, so this one
 * is not shown (the head of this file). One line the first time. */
bool
stale(uint32_t swap_id, uint64_t ticket)
{
	if (ticket > gShownTicket) {
		return false;
	}
	if (umiomfb_first(&gRefusalSeen, 14)) {
		IOLog("UMIOMFB: swap %u ended after a newer swap was shown: it is not shown (logged once)\n", swap_id);
	}
	return true;
}

/* One line for each of the first 20 swaps put on screen, with the swapping program (a test boot waits
 * for it). */
volatile uint32_t gShownLogged;

void
shownLog(const struct umiomfb_swap *swap, uint32_t id, const struct umiomfb_surface &s, const char *how)
{
	if (__atomic_fetch_add(&gShownLogged, 1, __ATOMIC_RELAXED) >= 20) {
		return;
	}
	char name[32];
	name[0] = '\0';
	proc_selfname(name, sizeof(name));
	char fc[11];
	umiomfb_fourcc_str(s.pixel_format, fc);
	IOLog("UMIOMFB: %s[%d] swap %u shown: surface %u '%s' %ux%u%s\n", name, proc_selfpid(), swap->swap_id, id, fc,
	    s.width, s.height, how);
}

/* Puts the plane `s` of `md` on screen: its pages become UMFramebuffer's primary plane. Called with gShowLock
 * held. Takes the caller's references to surf (may be nullptr) and md (retained and prepared by the caller):
 * kept in gCur on success, let go otherwise. */
IOReturn
showPages(const struct umiomfb_surface &s, OSObject *surf, IOMemoryDescriptor *md)
{
	const uint32_t pages = (uint32_t)((s.alloc_size + PAGE_SIZE - 1) / PAGE_SIZE);
	const uint32_t cap = pages < kMaxRuns ? pages : kMaxRuns;
	struct umiomfb_run *runs = (struct umiomfb_run *)IOMallocData(2 * cap * sizeof(*runs));
	if (runs == nullptr) {
		md->complete();
		md->release();
		if (surf != nullptr) {
			surf->release();
		}
		return kIOReturnNoMemory;
	}
	struct umiomfb_run *out = runs + cap;
	size_t nruns = 0;
	for (uint64_t off = 0; off < s.alloc_size && nruns < cap;) {
		IOByteCount len = 0;
		const addr64_t pa = md->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
		if (pa == 0 || len == 0) {
			break;
		}
		runs[nruns].pa = pa;
		runs[nruns].len = len;
		nruns++;
		off += len;
	}
	size_t n = 0;
	IOReturn ret = kIOReturnUnsupported;
	if (umiomfb_scanout_runs(&s, runs, nruns, out, cap, &n) != UMIOMFB_SO_OK) {
		refuse(6, "a surface whose pages do not cover its plane in the scanout's table");
	} else {
		/* the plane starts on a page; its last run is rounded up to the page, as the scanout takes
		 * whole pages */
		out[n - 1].len = (out[n - 1].len + PAGE_SIZE - 1) & ~(uint64_t)PAGE_MASK;
		bool aligned = true;
		for (size_t i = 0; i < n; i++) {
			aligned = aligned && ((out[i].pa | out[i].len) & PAGE_MASK) == 0;
		}
		if (!aligned) {
			refuse(7, "a surface whose pages are not whole pages");
		} else {
			struct umfb_scanout so;
			so.width = s.width;
			so.height = s.height;
			so.stride = s.bytes_per_row;
			so.format = umiomfb_scanout_format(s.pixel_format);
			so.nsegs = (uint32_t)n;
			so._pad = 0;
			so.segs = (const struct umfb_scanout_seg *)out;   /* same layout: {pa, len} */
			if (gOld.memory != nullptr) {
				/* the one before goes once the current one is on screen */
				if (!latched(gCur.gen)) {
					refuse(8, "the host had not shown the last frame after 100 ms (the frame before it "
					    "is kept)");
				} else {
					letGo(&gOld);
				}
			}
			if (gOld.memory != nullptr) {
				ret = kIOReturnBusy;
			} else {
				uint32_t gen = 0;
				ret = gFramebuffer->callPlatformFunction(UMFB_FN_SET_SCANOUT, false, &so, &gen, nullptr,
				    nullptr);
				if (ret == kIOReturnSuccess) {
					gOld = gCur;
					gCur.surface = surf;
					gCur.memory = md;
					gCur.gen = gen;
					surf = nullptr;
					md = nullptr;
				} else {
					refuse(9, "UMFramebuffer did not take the scanout");
				}
			}
		}
	}
	IOFreeData(runs, 2 * cap * sizeof(*runs));
	if (md != nullptr) {
		md->complete();
		md->release();
	}
	if (surf != nullptr) {
		surf->release();
	}
	return ret;
}

/* ---- half-float 'RGhA' (umiomfb_half.h) ---------------------------------------------------------------
 * The swapped RGhA surface is converted, with integers only, into a kext buffer of 8-bit BGRX, and that
 * buffer's pages are what the scanout shows. A later RGhA swap of the same size converts into the same buffer
 * while it is on screen (the host may read a row half old: no tearing guard). It is converted once, after the
 * GPU's writes to it are done (the head of this file), and let go right after: the buffer holds the picture.
 * The source is read with IOMemoryDescriptor::readBytes, a band of rows at a time into a buffer made once: a copy
 * from the pages' physical addresses, with no kernel mapping of the surface. A new mapping per swap would take a
 * kernel page fault for each page on first touch, each under the kernel's page table lock. Memory that readBytes
 * reads short is still converted, through such a mapping (halfConvertMapped). */
struct Half {
	OSObject *surface;              /* the RGhA surface being converted, retained; only while gShowLock is held */
	IOMemoryDescriptor *memory;     /* its memory, retained and prepared */
	struct umiomfb_surface s;       /* its facts, checked */
	IOBufferMemoryDescriptor *buf;  /* the BGRX buffer made for its size (our reference) */
	uint32_t bw, bh;                /* the size the scanout was given for buf */
	uint32_t swap_id;               /* the swap that made it the newest (log lines only) */
	uint64_t swap_at;               /* that swap's mach_absolute_time (log lines only) */
	uint64_t prepare_took;          /* the time its memory's prepare (wiring) took, absolute time units (log lines) */
};
Half gHalf;
uint8_t *gHalfTable;            /* 65536 bytes, made once */
uint8_t *gHalfBand;             /* kHalfBand bytes, made once: the rows being converted; only while gShowLock is held */
const uint32_t kHalfBand = 256u * 1024u;   /* two rows of the widest plane (16384 pixels of 8 bytes) */
uint64_t gHalfConversions;
uint32_t gHalfCountLogged;      /* conversion count lines written (the first kHalfCountLines) */
const uint32_t kHalfCountLines = 40;

/* Converts the plane `s` of `md` (checked by umiomfb_half_check against md's length) into `dst`, a band of rows at
 * a time: each row's width * 8 bytes are read into gHalfBand (readBytes), and the band is converted as a plane of
 * its own, of packed rows starting at 0. With `c`, also counts the band's pixels (umiomfb_half_count) in the same
 * pass. With gShowLock held. false when a read gave fewer bytes than asked, which readBytes does only where the
 * descriptor has no physical segment: it does not report a failed copy. */
bool
halfBands(IOMemoryDescriptor *md, const struct umiomfb_surface &s, uint8_t *dst, struct umiomfb_half_counts *c)
{
	const uint32_t rb = s.width * 8u;               /* <= 131072 (umiomfb_half_check) */
	const uint32_t rows = kHalfBand / rb;           /* >= 2 */
	struct umiomfb_surface b = s;
	b.bytes_per_row = rb;
	b.base_offset = 0;
	b.alloc_size = kHalfBand;
	if (c != nullptr) {
		c->nonzero = c->lit = c->alpha0 = 0;
	}
	for (uint32_t y = 0; y < s.height; y += rows) {
		const uint32_t n = s.height - y < rows ? s.height - y : rows;
		const IOByteCount at = (IOByteCount)(s.base_offset + (uint64_t)y * s.bytes_per_row);
		if (s.bytes_per_row == rb) {
			if (md->readBytes(at, gHalfBand, (IOByteCount)n * rb) != (IOByteCount)n * rb) {
				return false;
			}
		} else {
			for (uint32_t i = 0; i < n; i++) {
				if (md->readBytes(at + (IOByteCount)i * s.bytes_per_row, gHalfBand + (size_t)i * rb, rb) != rb) {
					return false;
				}
			}
		}
		b.height = n;
		umiomfb_half_rows(&b, gHalfBand, dst + (size_t)y * s.width * 4u, gHalfTable);
		if (c != nullptr) {
			struct umiomfb_half_counts k;
			umiomfb_half_count(&b, gHalfBand, gHalfTable, &k);
			c->nonzero += k.nonzero;
			c->lit += k.lit;
			c->alpha0 += k.alpha0;
		}
	}
	return true;
}

/* When readBytes gave fewer bytes than asked: gHalf's source through a read-only kernel mapping, so that such a
 * surface is still shown and never as a black frame. One line the first time. Each page of a new mapping takes a
 * kernel fault on first touch. With gShowLock held. false when the mapping cannot be made or does not cover the
 * allocation. */
bool
halfConvertMapped(uint8_t *dst, struct umiomfb_half_counts *c)
{
	if (umiomfb_first(&gRefusalSeen, 15)) {
		IOLog("UMIOMFB: an RGhA surface's memory read short through readBytes: it is converted through a kernel "
		    "mapping (logged once)\n");
	}
	IOMemoryMap *map = gHalf.memory->map(kIOMapReadOnly);    /* into the kernel's map, anywhere */
	if (map == nullptr || umiomfb_half_check(&gHalf.s, map->getLength(), UINT64_MAX) != UMIOMFB_SO_OK) {
		if (map != nullptr) {
			map->release();
		}
		return false;
	}
	const uint8_t *src = (const uint8_t *)(uintptr_t)map->getVirtualAddress();
	umiomfb_half_rows(&gHalf.s, src, dst, gHalfTable);
	if (c != nullptr) {
		umiomfb_half_count(&gHalf.s, src, gHalfTable, c);
	}
	map->release();
	return true;
}

/* Converts gHalf's source into `dst` (readBytes, or the mapping when that reads short) and, for each of the first
 * kHalfCountLines conversions, prints its swap, the ms since that swap and how many source pixels are non-zero,
 * convert to something other than black, or have alpha 0 (umiomfb_half_count). Counts only, never a pixel value.
 * With gShowLock held. */
bool
halfConvertInto(uint8_t *dst)
{
	struct umiomfb_half_counts c;
	const bool count = gHalfCountLogged < kHalfCountLines;
	if (!halfBands(gHalf.memory, gHalf.s, dst, count ? &c : nullptr) &&
	    !halfConvertMapped(dst, count ? &c : nullptr)) {
		return false;
	}
	if (!count) {
		return true;
	}
	gHalfCountLogged++;
	uint64_t now = 0, ns = 0, pns = 0;
	clock_get_uptime(&now);
	absolutetime_to_nanoseconds(now - gHalf.swap_at, &ns);
	absolutetime_to_nanoseconds(gHalf.prepare_took, &pns);
	IOLog("UMIOMFB: RGhA conversion %u of swap %u at +%llu ms (its memory's prepare took %llu us): %llu of %llu "
	    "source pixels non-zero, %llu not black, %llu with alpha 0\n", gHalfCountLogged, gHalf.swap_id,
	    (unsigned long long)(ns / 1000000), (unsigned long long)(pns / 1000), (unsigned long long)c.nonzero,
	    (unsigned long long)gHalf.s.width * gHalf.s.height, (unsigned long long)c.lit, (unsigned long long)c.alpha0);
	return true;
}

void
halfSourceLetGo()
{
	if (gHalf.memory != nullptr) {
		gHalf.memory->complete();
		gHalf.memory->release();
	}
	if (gHalf.surface != nullptr) {
		gHalf.surface->release();
	}
	gHalf.memory = nullptr;
	gHalf.surface = nullptr;
}

/* Converts the RGhA source into the buffer on screen; with gShowLock held. Refuses by name when it cannot. */
IOReturn
halfConvert()
{
	if (gHalf.memory == nullptr || gHalf.buf == nullptr || gCur.memory != gHalf.buf ||
	    umiomfb_half_check(&gHalf.s, gHalf.memory->getLength(), gHalf.buf->getLength()) != UMIOMFB_SO_OK) {
		refuse(11, "an RGhA surface without a buffer of its size for the conversion");
		return kIOReturnUnsupported;
	}
	uint64_t t0 = 0, t1 = 0;
	clock_get_uptime(&t0);
	if (!halfConvertInto((uint8_t *)gHalf.buf->getBytesNoCopy())) {
		refuse(10, "an RGhA surface whose memory the kext could neither read nor map");
		return kIOReturnIOError;
	}
	/* The buffer on screen was written by the kernel, which the host's write tracking does not see: every row is
	 * reported in display0's damage ring, so the host shows the new picture at its next vsync. */
	if (gFramebuffer != nullptr) {
		const struct umfb_rect all = { 0, 0, (int32_t)gHalf.bw, (int32_t)gHalf.bh };
		(void)gFramebuffer->callPlatformFunction(UMFB_FN_DAMAGE, false, (void *)&all, nullptr, nullptr, nullptr);
	}
	if (gHalfConversions++ == 0) {
		uint64_t ns = 0;
		clock_get_uptime(&t1);
		absolutetime_to_nanoseconds(t1 - t0, &ns);
		IOLog("UMIOMFB: first RGhA conversion, %ux%u to 8-bit BGRX: %llu us\n", gHalf.s.width, gHalf.s.height,
		    (unsigned long long)(ns / 1000));
	}
	return kIOReturnSuccess;
}

/* An RGhA swap whose GPU writes are done (presentPages); takes the caller's reference to surf. */
IOReturn
presentHalf(const struct umiomfb_swap *swap, uint64_t ticket, uint32_t id, OSObject *surf,
    const struct umiomfb_surface &s)
{
	if (gHalfTable == nullptr || gHalfBand == nullptr) {
		uint8_t *t = (uint8_t *)IOMallocData(UMIOMFB_HALF_TABLE), *band = (uint8_t *)IOMallocData(kHalfBand);
		if (t == nullptr || band == nullptr) {
			refuse(12, "an RGhA surface, but the conversion's table or band buffer could not be made");
			if (t != nullptr) {
				IOFreeData(t, UMIOMFB_HALF_TABLE);
			}
			if (band != nullptr) {
				IOFreeData(band, kHalfBand);
			}
			surf->release();
			return kIOReturnNoMemory;
		}
		umiomfb_half_table(t);
		IOLockLock(gShowLock);
		if (gHalfTable == nullptr) {
			gHalfTable = t;
			t = nullptr;
		}
		if (gHalfBand == nullptr) {
			gHalfBand = band;
			band = nullptr;
		}
		IOLockUnlock(gShowLock);
		if (t != nullptr) {
			IOFreeData(t, UMIOMFB_HALF_TABLE);
		}
		if (band != nullptr) {
			IOFreeData(band, kHalfBand);
		}
	}
	/* the plane, the allocation and what the kext can read are checked before any read */
	if (umiomfb_half_check(&s, s.alloc_size, UINT64_MAX) != UMIOMFB_SO_OK) {
		refuse(3, "a surface whose plane does not fit its allocation (RGhA)");
		surf->release();
		return kIOReturnUnsupported;
	}
	IOMemoryDescriptor *md = umiomfb_ios_memory(surf);
	if (md == nullptr || md->getLength() < s.alloc_size) {
		refuse(4, "a surface without memory of its size");
		surf->release();
		return kIOReturnUnsupported;
	}
	md->retain();
	uint64_t p0 = 0, p1 = 0;
	clock_get_uptime(&p0);
	if (md->prepare(kIODirectionOut) != kIOReturnSuccess) {
		refuse(5, "a surface whose memory could not be wired");
		md->release();
		surf->release();
		return kIOReturnNoResources;
	}
	clock_get_uptime(&p1);
	const uint64_t want = ((uint64_t)s.width * 4u * s.height + PAGE_SIZE - 1) & ~(uint64_t)PAGE_MASK;
	IOLockLock(gShowLock);
	gHalf.prepare_took = p1 - p0;
	if (stale(swap->swap_id, ticket)) {
		IOLockUnlock(gShowLock);
		md->complete();
		md->release();
		surf->release();
		return kIOReturnSuccess;
	}
	gHalf.surface = surf;
	gHalf.memory = md;
	gHalf.s = s;
	gHalf.swap_id = swap->swap_id;
	clock_get_uptime(&gHalf.swap_at);
	const bool same = gHalf.buf != nullptr && gCur.memory == gHalf.buf && gHalf.bw == s.width && gHalf.bh == s.height &&
	    gHalf.buf->getLength() >= want;
	IOReturn ret = kIOReturnSuccess;
	if (same) {
		ret = halfConvert();
	} else {
		IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, want, PAGE_SIZE);
		if (buf == nullptr || umiomfb_half_check(&s, md->getLength(), buf->getLength()) != UMIOMFB_SO_OK) {
			refuse(11, "an RGhA surface without a buffer of its size for the conversion");
			if (buf != nullptr) {
				buf->release();
			}
			halfSourceLetGo();
			IOLockUnlock(gShowLock);
			return kIOReturnNoMemory;
		}
		if (!halfConvertInto((uint8_t *)buf->getBytesNoCopy())) {
			refuse(10, "an RGhA surface whose memory the kext could neither read nor map");
			buf->release();
			halfSourceLetGo();
			IOLockUnlock(gShowLock);
			return kIOReturnIOError;
		}
		struct umiomfb_surface o;
		o.width = s.width;
		o.height = s.height;
		o.bytes_per_row = s.width * 4u;
		o.pixel_format = UMIOMFB_PF_BGRA;
		o.base_offset = 0;
		o.alloc_size = buf->getLength();
		buf->retain();                      /* showPages takes this one */
		if (buf->prepare(kIODirectionOut) != kIOReturnSuccess) {
			buf->release();
			ret = kIOReturnNoResources;
		} else {
			ret = showPages(o, nullptr, buf);
		}
		if (ret == kIOReturnSuccess) {
			if (gHalf.buf != nullptr) {
				gHalf.buf->release();       /* the scanout's own references keep it while it may be read */
			}
			gHalf.buf = buf;
			gHalf.bw = s.width;
			gHalf.bh = s.height;
		} else {
			buf->release();
		}
	}
	if (ret == kIOReturnSuccess) {
		gShownTicket = ticket;
	}
	halfSourceLetGo();                      /* converted: the buffer holds the picture */
	IOLockUnlock(gShowLock);
	if (ret == kIOReturnSuccess) {
		shownLog(swap, id, s, " (converted to 8-bit BGRX)");
	}
	return ret;
}

IOReturn presentInPlace(const struct umiomfb_swap *swap, uint64_t ticket, uint32_t id, OSObject *surf,
    const struct umiomfb_surface &s);

/* Print only: the wait for the GPU's writes of swap `swap_id`'s surface `id`, `took` absolute time units, whose
 * lock answered `locked`. One line for each of the first kLongWaitLines waits of kLongWaitMs or more, and the first
 * time a lock answers anything but success (the surface is then shown without a wait). */
const uint32_t kLongWaitMs = 100, kLongWaitLines = 40;
uint32_t gLongWaitLogged;

void
lockLog(uint32_t swap_id, uint32_t id, IOReturn locked, uint64_t took)
{
	if (locked != kIOReturnSuccess && umiomfb_first(&gRefusalSeen, 13)) {
		IOLog("UMIOMFB: the CPU lock of swapped surface %u answered 0x%x: it is shown without waiting for the "
		    "GPU's writes (logged once)\n", id, locked);
	}
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(took, &ns);
	const uint64_t ms = ns / 1000000;
	if (ms < kLongWaitMs || __atomic_fetch_add(&gLongWaitLogged, 1, __ATOMIC_RELAXED) >= kLongWaitLines) {
		return;
	}
	IOLog("UMIOMFB: swap %u waited %llu ms for the GPU's writes of surface %u\n", swap_id, (unsigned long long)ms,
	    id);
}

IOReturn
presentPages(const struct umiomfb_swap *swap, task_t task)
{
	if (!umiomfb_swap_changes(swap, UMIOMFB_LAYER_DESKTOP)) {
		return kIOReturnSuccess;   /* the picture stays (a cursor-only swap) */
	}
	const uint64_t ticket = __atomic_add_fetch(&gSwapTickets, 1, __ATOMIC_RELAXED);   /* the order swaps began */
	const uint32_t id = swap->surface[UMIOMFB_LAYER_DESKTOP];
	if (id == 0) {
		refuse(0, "a swap without a desktop surface (layer 0 id 0)");
		return kIOReturnUnsupported;
	}
	OSObject *surf = umiomfb_ios_lookup(gSurfaceRoot, id, task);
	if (surf == nullptr) {
		refuse(1, "a surface id the swapping client cannot see");
		return kIOReturnBadArgument;
	}
	const uint32_t planes = umiomfb_ios_planes(surf);
	struct umiomfb_surface s;
	s.width = umiomfb_ios_width(surf);
	s.height = umiomfb_ios_height(surf);
	s.bytes_per_row = umiomfb_ios_bpr(surf);
	s.pixel_format = umiomfb_ios_format(surf);
	s.base_offset = (uint64_t)umiomfb_ios_base(surf) + (planes == 1 ? umiomfb_ios_plane_offset(surf, 0) : 0);
	s.alloc_size = umiomfb_ios_alloc(surf);
	const char *why = umiomfb_kind_refusal(s.pixel_format, planes);
	IOLockLock(gShowLock);
	const int firstKind = umiomfb_kind_first(&gKinds, s.pixel_format, planes);
	IOLockUnlock(gShowLock);
	const bool half = s.pixel_format == UMIOMFB_PF_RGHA;
	if (firstKind) {
		/* before the present: "accepted" only; that a picture really went up is the "swap N shown" line */
		char fc[11];
		umiomfb_fourcc_str(s.pixel_format, fc);
		IOLog("UMIOMFB: surface kind '%s', %u plane(s), %ux%u, %u bytes a row: %s%s\n", fc, planes, s.width,
		    s.height, s.bytes_per_row,
		    why ? "refused, " : (half ? "accepted, to be converted to 8-bit BGRX" : "accepted, zero-copy"),
		    why ? why : "");
	}
	if (why != nullptr) {
		surf->release();
		return kIOReturnUnsupported;
	}
	if (swap->src[0].w != 0 && (swap->src[0].w != s.width || swap->src[0].h != s.height ||
	    swap->src[0].x != 0 || swap->src[0].y != 0)) {
		refuse(2, "a source rectangle other than the whole surface (the whole surface is shown)");
	}
	/* the GPU's pending writes of the surface first (the head of this file); the present takes surf's
	 * reference, so the lock keeps one of its own until the unlock */
	surf->retain();
	uint64_t t0 = 0, t1 = 0;
	clock_get_uptime(&t0);
	const IOReturn locked = umiomfb_ios_lock(surf, kLockReadOnly, nullptr);
	clock_get_uptime(&t1);
	lockLog(swap->swap_id, id, locked, t1 - t0);
	const IOReturn ret = half ? presentHalf(swap, ticket, id, surf, s) : presentInPlace(swap, ticket, id, surf, s);
	if (locked == kIOReturnSuccess) {
		umiomfb_ios_unlock(surf, kLockReadOnly, nullptr);
	}
	surf->release();
	return ret;
}

/* A surface of a kind the scanout shows, whose GPU writes are done (presentPages), shown zero-copy; takes the
 * caller's reference to surf. */
IOReturn
presentInPlace(const struct umiomfb_swap *swap, uint64_t ticket, uint32_t id, OSObject *surf,
    const struct umiomfb_surface &s)
{
	if (umiomfb_scanout_check(&s) != UMIOMFB_SO_OK || (s.base_offset & PAGE_MASK) != 0) {
		refuse(3, "a surface whose plane does not start on a page or does not fit its allocation");
		surf->release();
		return kIOReturnUnsupported;
	}
	IOMemoryDescriptor *md = umiomfb_ios_memory(surf);
	if (md == nullptr || md->getLength() < s.alloc_size) {
		refuse(4, "a surface without memory of its size");
		surf->release();
		return kIOReturnUnsupported;
	}
	md->retain();
	if (md->prepare(kIODirectionOut) != kIOReturnSuccess) {
		refuse(5, "a surface whose memory could not be wired");
		md->release();
		surf->release();
		return kIOReturnNoResources;
	}
	IOLockLock(gShowLock);
	if (stale(swap->swap_id, ticket)) {
		IOLockUnlock(gShowLock);
		md->complete();
		md->release();
		surf->release();
		return kIOReturnSuccess;
	}
	const IOReturn ret = showPages(s, surf, md);
	if (ret == kIOReturnSuccess) {
		gShownTicket = ticket;
	}
	if (ret == kIOReturnSuccess && gHalf.buf != nullptr) {
		gHalf.buf->release();           /* a zero-copy surface replaced the converted one */
		gHalf.buf = nullptr;
	}
	IOLockUnlock(gShowLock);
	if (ret == kIOReturnSuccess) {
		shownLog(swap, id, s, "");
	}
	return ret;
}

const umiomfb_present_ops kPresentPages = { "pages (the surface's wired pages, zero-copy)", presentPages };

} /* namespace */

static_assert(sizeof(struct umfb_scanout_seg) == sizeof(struct umiomfb_run), "seg layout");

/* Takes root (retained by the caller) for the kext's life and readies the op; false (root released) if not. */
static bool
pagesTake(IOService *framebuffer, IOService *root)
{
	if (gShowLock == nullptr) {
		gShowLock = IOLockAlloc();
	}
	if (gShowLock == nullptr || framebuffer == nullptr) {
		root->release();
		return false;
	}
	framebuffer->retain();
	gFramebuffer = framebuffer;
	gSurfaceRoot = root;   /* kept for the kext's life */
	return true;
}

static IOService *gLateFramebuffer;                                    /* retained until the notification fires */
static void (*gLate)(const struct umiomfb_present_ops *op);
static IONotifier *gLateNotifier;
static volatile uint32_t gLateDone;

static bool
lateRoot(void *target, void *refCon, IOService *newService, IONotifier *notifier)
{
	(void)target;
	(void)refCon;
	(void)notifier;
	if (newService == nullptr || __atomic_exchange_n(&gLateDone, 1, __ATOMIC_ACQ_REL) != 0) {
		return true;
	}
	newService->retain();
	IOService *fb = gLateFramebuffer;
	if (pagesTake(fb, newService)) {
		gLate(&kPresentPages);
		IOLog("UMIOMFB: IOSurfaceRoot published: present op now %s\n", kPresentPages.name);
	} else {
		IOLog("UMIOMFB: IOSurfaceRoot published, but the present op could not be readied; frames are not shown\n");
	}
	if (fb != nullptr) {
		fb->release();
	}
	gLateFramebuffer = nullptr;
	/* the notifier stays installed (removing it from its own handler is not allowed); it does nothing more */
	return true;
}

const struct umiomfb_present_ops *
umiomfb_present_pages(IOService *framebuffer, void (*late)(const struct umiomfb_present_ops *op))
{
	if (gSurfaceRoot != nullptr) {
		return &kPresentPages;
	}
	if (framebuffer == nullptr) {
		return nullptr;
	}
	OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot");
	IOService *root = match ? IOService::copyMatchingService(match) : nullptr;
	if (root != nullptr) {
		if (match != nullptr) {
			match->release();
		}
		return pagesTake(framebuffer, root) ? &kPresentPages : nullptr;
	}
	if (match == nullptr || late == nullptr) {
		if (match != nullptr) {
			match->release();
		}
		IOLog("UMIOMFB: no IOSurfaceRoot and no way to wait for it; frames are not shown\n");
		return nullptr;
	}
	framebuffer->retain();
	gLateFramebuffer = framebuffer;
	gLate = late;
	gLateNotifier = IOService::addMatchingNotification(gIOFirstPublishNotification, match, lateRoot, nullptr);
	match->release();
	if (gLateNotifier == nullptr) {
		gLateFramebuffer = nullptr;
		framebuffer->release();
		IOLog("UMIOMFB: no IOSurfaceRoot yet and its notification failed; frames are not shown\n");
		return nullptr;
	}
	IOLog("UMIOMFB: no IOSurfaceRoot yet: frames are shown once it is published\n");
	return nullptr;
}
