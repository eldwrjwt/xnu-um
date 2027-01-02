/*
 * UMIOMFB: an IOMobileFramebuffer service for macOS 27's arm64 WindowServer on the x86_64 kernel.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 *
 * An arm64 WindowServer draws only through QuartzCore's IOMFBServer, which opens a service of class
 * IOMobileFramebuffer and calls its user client (docs/iomfb.md). No x86_64
 * kernel collection has that class. This kext publishes one, with the smallest call list
 * that is enough (docs/iomfb.md, umiomfb_calls.c). Nothing here is Apple's code: only the
 * class names the library matches and the call shapes it uses are taken. Shapes and properties
 * marked OTHER are another project's published reading (facts only, no code);
 * each is logged on first use.
 *
 * Off by default. The service starts only with the boot-arg um_iomfb=1.
 *
 * The one display mode. SkyLight asserts a preferred and a current mode, so before it registers
 * the service reads the host display's current mode from UMFramebuffer (UMDisplay.kext,
 * "UMDisplayGetMode", ../umfb_scanout.h) and reports that one mode as both. Without UMFramebuffer
 * within 10 s, or with a mode of no size or rate, start() fails and says so: no mode is invented.
 *
 * What it answers:
 *   - the open, of any user-client type; the type is logged once;
 *   - the display calls from that mode: size, main display, dot pitch and area (the last two only
 *     if the host knows the physical size), power state, power on, and setting the digital-out mode
 *     to the one published timing and colour element;
 *   - notices (umiomfb_notice.h): a port of each of the library's 12 notice types is kept per
 *     client and selector 72 switches a type on or off. Only vsync (type 5) is sent: while a client has it
 *     on, every refresh interval of the mode (60 Hz for a 60 Hz host mode), IOKit's own async-completion
 *     message (sendAsyncResult64) with a tick count, the time (mach_continuous_time) and the interval. Hot
 *     plug, power, need-swap and DCP reset are switched on and stay silent: none of those events happens on
 *     the one fixed display. Switching on a type this kext would have something to report for (frame info,
 *     CRC, relbuf info, the unnamed ones) answers kIOReturnUnsupported. There is no swap-done message (27's QuartzCore switches none on; SwapWait is
 *     it). Finished-swap reports (frame info) are not offered: power off and the report memory answer
 *     kIOReturnUnsupported; the report list answers count 0;
 *   - SwapBegin: a swap id from the client's own counter;
 *   - SwapWait: success once this client's swaps are on screen. SwapEnd shows its frame before it
 *     returns, once the GPU's writes of its surface are done (umiomfb_surface.cpp), so SwapWait waits only
 *     while a SwapEnd of the same client runs on another thread, as long as that SwapEnd takes (on the
 *     client's lock, which is dropped while sleeping; woken by each SwapEnd's end; interrupted, it answers
 *     kIOReturnAborted; clientClose cannot run while a SwapWait is in its call, as IOKit's write lock waits
 *     for the call's read lock), then answers the last SwapEnd's own result. Its three scalars are not read;
 *   - SwapSetColorMatrix: accepted and NOT applied (the surface is shown as it is); its 136 bytes
 *     are logged as hex at first use and when they change (at most 4 lines);
 *   - SwapEnd: the record is read (umiomfb_swap.h) and its fields logged for the first swaps, then
 *     the present op is asked (umiomfb_present.h): "pages" (umiomfb_surface.cpp) waits for the GPU's
 *     writes of layer 0's IOSurface with no time limit (a dead GPU device process included: only the
 *     caller's abort ends that), then shows it zero-copy (or converted, for half-float) unless a newer swap
 *     is on screen already, and refuses by name a kind it cannot show. While it waits, IOKit's read lock
 *     of this client is held, so a close or notification-port call of the same client waits too; "none", if
 *     IOSurfaceRoot is missing, answers kIOReturnUnsupported;
 *   - every other selector, every call of another shape, and every memory type: an honest
 *     kIOReturnUnsupported or kIOReturnBadArgument, and the first use of each is logged.
 * What it logs: process name and pid, selector, call name, counts and sizes, the user-client type,
 * memory types, the registry keys a process reads from the service (names only), and for the first
 * swaps their id, layer mask, surface ids and rectangle sizes; each notice port and selector 72 request
 * (type, on or off, whether a refcon was given, the order; at most 32 lines), the first notice of each type
 * sent, the first two vsync notices' values and the colour matrix's bytes. Never other scalar values, other
 * struct contents, addresses or guest memory.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>

#include <um/dev_display.h>
#include "../umfb_scanout.h"
#include "umiomfb_calls.h"
#include "umiomfb_mode.h"
#include "umiomfb_notice.h"
#include "umiomfb_present.h"
#include "umiomfb_swap.h"

/* ---- logging ---------------------------------------------------------------------------------- */

namespace {

struct Caller {
	char name[32];
	int pid;
	Caller()
	{
		name[0] = '\0';
		proc_selfname(name, sizeof(name));
		pid = proc_selfpid();
	}
};

/* One set for the kext: first use of each selector, first use of each user-client type (0..63, the
 * rest share bit 63), first use of each memory type. */
struct umiomfb_seen gSelSeen;
struct umiomfb_seen gTypeSeen;
struct umiomfb_seen gMemSeen;
struct umiomfb_seen gBlockSeen;   /* GetBlock types refused, logged once each */
volatile uint64_t gCalls;       /* every external method call */
volatile uint64_t gUnsupported; /* calls answered kIOReturnUnsupported */

/* Every SwapEnd's result over all callers: one line for each of the first 20 failures and when the
 * total is 1, 10, 100, 1000 ...; last = this call's result. */
volatile uint64_t gSwapTotal, gSwapOk, gSwapFailed;

void
swapEndCount(IOReturn ret)
{
	const uint64_t total = __atomic_add_fetch(&gSwapTotal, 1, __ATOMIC_RELAXED);
	uint64_t failedNow = 0;
	if (ret == kIOReturnSuccess) {
		__atomic_add_fetch(&gSwapOk, 1, __ATOMIC_RELAXED);
	} else {
		failedNow = __atomic_add_fetch(&gSwapFailed, 1, __ATOMIC_RELAXED);
	}
	uint64_t p = 1;
	while (p < total && p <= UINT64_MAX / 10) {
		p *= 10;
	}
	if ((failedNow != 0 && failedNow <= 20) || p == total) {
		Caller c;
		IOLog("UMIOMFB: %s[%d] SwapEnd total %llu ok %llu failed %llu last 0x%x\n", c.name, c.pid,
		    (unsigned long long)total, (unsigned long long)__atomic_load_n(&gSwapOk, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&gSwapFailed, __ATOMIC_RELAXED), (unsigned)ret);
	}
}

/* The registry keys a process read from the service: logged once each, by hash, at most kKeys. */
constexpr unsigned kKeys = 64;
IOLock *gKeyLock;
uint32_t gKeyHash[kKeys];
unsigned gKeyCount;
bool gKeysFull;

void
noteKey(const char *key, bool published)
{
	if (key == nullptr || gKeyLock == nullptr) {
		return;
	}
	const uint32_t h = umiomfb_fnv1a(key, strnlen(key, 128));
	bool first = true, full = false;
	IOLockLock(gKeyLock);
	for (unsigned i = 0; i < gKeyCount; i++) {
		if (gKeyHash[i] == h) {
			first = false;
		}
	}
	if (first && gKeyCount < kKeys) {
		gKeyHash[gKeyCount++] = h;
	} else if (first) {
		full = !gKeysFull;
		gKeysFull = true;
		first = false;
	}
	IOLockUnlock(gKeyLock);
	if (first) {
		Caller c;
		IOLog("UMIOMFB: %s[%d] reads property \"%.63s\": %s\n", c.name, c.pid, key,
		    published ? "published" : "not published");
	} else if (full) {
		IOLog("UMIOMFB: more than %u property keys read; no more are logged\n", kKeys);
	}
}

const char *
markName(uint8_t mark)
{
	switch (mark) {
	case UMIOMFB_READ:
		return "read";
	case UMIOMFB_GUESS:
		return "guess";
	default:
		return "other project's reading";
	}
}

/* ---- the mode --------------------------------------------------------------------------------- */

struct umiomfb_mode gMode;
uint32_t gMaxWidth, gMaxHeight;
volatile uint32_t gPowerOn = 1;   /* the panel starts on, as the host window is there */

IOService *gFramebuffer;   /* UMFramebuffer, retained from start */

/* The host display's current mode, from UMFramebuffer, waiting up to 10 s for it to be published.
 * The framebuffer is kept in gFramebuffer for the present op. */
bool
readHostMode(struct umfb_mode *out)
{
	OSDictionary *match = IOService::serviceMatching("UMFramebuffer");
	if (match == nullptr) {
		return false;
	}
	IOService *fb = IOService::waitForMatchingService(match, 10ull * 1000 * 1000 * 1000);
	match->release();
	if (fb == nullptr) {
		return false;
	}
	const IOReturn r = fb->callPlatformFunction(UMFB_FN_GET_MODE, false, out, nullptr, nullptr, nullptr);
	if (r != kIOReturnSuccess) {
		fb->release();
		return false;
	}
	gFramebuffer = fb;
	return true;
}

bool
putNumber(OSDictionary *d, const char *key, uint64_t v, unsigned bits)
{
	OSNumber *n = OSNumber::withNumber((unsigned long long)v, bits);
	if (n == nullptr) {
		return false;
	}
	const bool ok = d->setObject(key, n);
	n->release();
	return ok;
}

/* Takes the reference on `o`. */
bool
putObject(OSDictionary *d, const char *key, OSObject *o)
{
	if (o == nullptr) {
		return false;
	}
	const bool ok = d->setObject(key, o);
	o->release();
	return ok;
}

/* rate_q16 0: no SyncRate keys (the horizontal one, whose format is not read) */
OSDictionary *
attributes(uint32_t active, uint32_t total, uint32_t rate_q16)
{
	OSDictionary *d = OSDictionary::withCapacity(4);
	if (d == nullptr || !putNumber(d, "Active", active, 32) || !putNumber(d, "Total", total, 32) ||
	    (rate_q16 != 0 && (!putNumber(d, "SyncRate", rate_q16, 32) || !putNumber(d, "PreciseSyncRate", rate_q16, 32)))) {
		if (d != nullptr) {
			d->release();
		}
		return nullptr;
	}
	return d;
}

/* The colour elements a timing element can be shown with: the one, by id. */
OSArray *
colorModes()
{
	OSArray *a = OSArray::withCapacity(1);
	OSNumber *n = OSNumber::withNumber((unsigned long long)UMIOMFB_MODE_ID, 32);
	const bool ok = a != nullptr && n != nullptr && a->setObject(n);
	if (n != nullptr) {
		n->release();
	}
	if (!ok && a != nullptr) {
		a->release();
		return nullptr;
	}
	return a;
}

/* The properties the mode is published as. The mode list is QuartzCore's
 * GetSupportedDigitalOutModes, which reads two arrays on the service, TimingElements and
 * ColorElements (our read of 27's QuartzCore); the preferred one by IsPreferred; DisplayAttributes with
 * the native size (the same read), ProductAttributes and the other dictionaries by the other project's reading.
 * One timing element and one colour element, both id 1. The timing uses the host's own blanking
 * (umdisp_mode_timing), so its totals and rates agree with the host's EDID.
 * The element values ID 1, IsPreferred, IsVirtual, Score 1, ColorModes [1] and the colour element's
 * PixelEncoding 0, Depth 8, Colorimetry 1, EOTF 0, DynamicRange 0, Range 0 are the other project's
 * (facts only); what the enumerated values mean is not read by us.
 * VerticalAttributes' SyncRate and PreciseSyncRate are the refresh rate in Hz as 16.16 (our read
 * of 27's QuartzCore: PreciseSyncRate first, compared with a window of about 49 to 61 Hz in 16.16;
 * the format is INFERRED from that window). HorizontalAttributes has no rate: QuartzCore reads its
 * PreciseSyncRate as a 32-bit divisor of unknown format and skips it when missing.
 * Left out: the per-element keys whose meaning is not read (DownstreamFormat, pipe counts, variable
 * refresh, preferredUIScale), PreferredTimingElements (type not read), identity, colours, UUIDs and
 * Transport, the multi-plane and cursor-region booleans, and ProductAttributes when the host does
 * not know the physical size. MaxNumLayers is 1: layer 1, the cursor, is not shown. */
bool
publishMode(IOService *svc)
{
	const struct umdisp_mode um = { gMode.width, gMode.height, gMode.refresh_mhz, 0 };
	struct umdisp_timing t;
	umdisp_mode_timing(&um, &t);
	const uint32_t htotal = t.hactive + t.hblank, vtotal = t.vactive + t.vblank;
	const uint32_t vrate = umiomfb_rate_q16(gMode.refresh_mhz);
	uint64_t mach = 0;
	nanoseconds_to_absolutetime(umiomfb_interval_ns(gMode.refresh_mhz), &mach);
	const uint64_t q32 = umiomfb_interval_q32(gMode.refresh_mhz);

	bool ok = true;
	OSDictionary *refresh = OSDictionary::withCapacity(6);
	ok = refresh != nullptr && putNumber(refresh, "displayMinRefreshInterval", q32, 64) &&
	    putNumber(refresh, "displayMaxRefreshInterval", q32, 64) &&
	    putNumber(refresh, "displayMinRefreshIntervalMachTime", mach, 64) &&
	    putNumber(refresh, "displayMaxRefreshIntervalMachTime", mach, 64) &&
	    putNumber(refresh, "displayRefreshStep", 0, 64) && putNumber(refresh, "displayRefreshStepMachTime", 0, 64);
	if (ok) {
		ok = svc->setProperty("IOMFBDisplayRefresh", refresh);
	}
	if (refresh != nullptr) {
		refresh->release();
	}

	OSDictionary *timing = ok ? OSDictionary::withCapacity(8) : nullptr;
	ok = ok && timing != nullptr && putNumber(timing, "ID", UMIOMFB_MODE_ID, 32) &&
	    timing->setObject("IsVirtual", kOSBooleanFalse) && timing->setObject("IsPreferred", kOSBooleanTrue) &&
	    timing->setObject("IsOverscanned", kOSBooleanFalse) && putNumber(timing, "Score", 1, 32) &&
	    putObject(timing, "ColorModes", colorModes()) &&
	    putObject(timing, "HorizontalAttributes", attributes(gMode.width, htotal, 0)) &&
	    putObject(timing, "VerticalAttributes", attributes(gMode.height, vtotal, vrate));
	OSArray *timings = ok ? OSArray::withCapacity(1) : nullptr;
	ok = ok && timings != nullptr && timings->setObject(timing) && svc->setProperty("TimingElements", timings);
	if (timing != nullptr) {
		timing->release();
	}
	if (timings != nullptr) {
		timings->release();
	}

	OSDictionary *color = ok ? OSDictionary::withCapacity(8) : nullptr;
	ok = ok && color != nullptr && putNumber(color, "ID", UMIOMFB_MODE_ID, 32) &&
	    color->setObject("IsVirtual", kOSBooleanFalse) && putNumber(color, "PixelEncoding", 0, 32) &&
	    putNumber(color, "Colorimetry", 1, 32) && putNumber(color, "EOTF", 0, 32) &&
	    putNumber(color, "Depth", 8, 32) && putNumber(color, "DynamicRange", 0, 32) &&
	    putNumber(color, "Range", 0, 32) && putNumber(color, "Score", 1, 32);
	OSArray *colors = ok ? OSArray::withCapacity(1) : nullptr;
	ok = ok && colors != nullptr && colors->setObject(color) && svc->setProperty("ColorElements", colors);
	if (color != nullptr) {
		color->release();
	}
	if (colors != nullptr) {
		colors->release();
	}

	ok = ok && svc->setProperty("IOFBTransform", 0ull, 32);

	OSDictionary *attrs = ok ? OSDictionary::withCapacity(3) : nullptr;
	ok = ok && attrs != nullptr && putNumber(attrs, "NativeFormatHorizontalPixels", gMode.width, 32) &&
	    putNumber(attrs, "NativeFormatVerticalPixels", gMode.height, 32);
	if (ok && umiomfb_mode_has_size(&gMode)) {
		OSDictionary *product = OSDictionary::withCapacity(2);
		ok = product != nullptr &&
		    putNumber(product, "MaxHorizontalImageSize", umiomfb_cm(gMode.width_mm), 32) &&
		    putNumber(product, "MaxVerticalImageSize", umiomfb_cm(gMode.height_mm), 32) &&
		    attrs->setObject("ProductAttributes", product);
		if (product != nullptr) {
			product->release();
		}
	}
	ok = ok && svc->setProperty("DisplayAttributes", attrs);
	if (attrs != nullptr) {
		attrs->release();
	}

	OSDictionary *layers = ok ? OSDictionary::withCapacity(2) : nullptr;
	ok = ok && layers != nullptr && putNumber(layers, "MaxNumLayers", 1, 32) &&
	    layers->setObject("FullFrameRequired", kOSBooleanFalse) && svc->setProperty("IOMFBNumLayers", layers);
	if (layers != nullptr) {
		layers->release();
	}

	/* What the scanout takes: buffers up to the host's limit, shown unscaled, so a source rectangle
	 * is at most the mode. */
	OSDictionary *src = ok ? OSDictionary::withCapacity(5) : nullptr;
	ok = ok && src != nullptr && putNumber(src, "MaxSrcBufferWidth", gMaxWidth, 32) &&
	    putNumber(src, "MaxSrcBufferHeight", gMaxHeight, 32) && putNumber(src, "MaxSrcRectWidth", gMode.width, 32) &&
	    putNumber(src, "MaxSrcRectTotal", (uint64_t)gMode.width * gMode.height, 32) &&
	    putNumber(src, "IOMFBMaxCompressedSizeInBytes", 0, 32) && svc->setProperty("IOMFBMaxSrcPixels", src);
	if (src != nullptr) {
		src->release();
	}
	return ok;
}

/* ---- notices (umiomfb_notice.h) ------------------------------------------------------- */

/* A slot for each open user client that gave a port or switched a notice on, at most kNoticeSlots. Everything in
 * the table is under gNoticeLock: the ports (send rights the kext holds until it releases them), the callouts and
 * refcons the notices go with, and which types are on. The vsync call and the user clients meet only here:
 * clientClose (and free, after a client died without one) takes its slot out under the lock and releases the ports
 * after, so no notice goes to a port that was released, and the timer stops when no slot has vsync on. Sending never
 * blocks (kIOUserNotifyOptionCanDrop: a full queue drops that one notice), so it is done with the lock held. */
constexpr unsigned kNoticeSlots = 8;
constexpr uint32_t kNoticeLines = 32;   /* request lines (ports and selector 72) for the whole kext */
constexpr uint32_t kVsyncLines = 2;     /* the first vsync notices are logged with their values */
struct NoticeSlot {
	const void *owner;                      /* the user client, as an identity only; nullptr: free */
	uint64_t flags;                         /* IOKit's async flags for the client's task (64-bit message) */
	mach_port_t port[UMIOMFB_NT_COUNT];
	uint64_t callout[UMIOMFB_NT_COUNT];     /* 0: off */
	uint64_t refcon[UMIOMFB_NT_COUNT];
};
IOLock *gNoticeLock;
NoticeSlot gNotice[kNoticeSlots];
thread_call_t gVsyncCall;               /* made at start, never freed (the kext is not unloaded) */
bool gVsyncArmed;                       /* under gNoticeLock: the call is entered (or running and will look again) */
bool gNoticeStopped;                    /* under gNoticeLock: the service stopped; the timer is not entered again */
uint64_t gVsyncInterval;                /* mach time: the mode's refresh interval (umiomfb_interval_ns) */
uint64_t gVsyncDeadline;                /* under gNoticeLock: the next tick */
uint64_t gVsyncTicks, gVsyncSent, gVsyncDropped;   /* under gNoticeLock */
uint32_t gNoticeOrder;                  /* under gNoticeLock: port and selector 72 requests so far */
uint32_t gNoticeFirst;                  /* under gNoticeLock: a bit per type whose first notice was logged */

const char *
noticeName(uint32_t type)
{
	switch (type) {
	case UMIOMFB_NT_HOTPLUG:
		return "hot plug";
	case UMIOMFB_NT_POWER:
		return "power";
	case UMIOMFB_NT_FRAMEINFO:
		return "frame info";
	case UMIOMFB_NT_CRC:
		return "CRC";
	case UMIOMFB_NT_VSYNC:
		return "vsync";
	case UMIOMFB_NT_NEEDSWAP:
		return "need swap";
	case UMIOMFB_NT_RELBUF:
		return "relbuf info";
	case UMIOMFB_NT_DCPRESET:
		return "DCP reset";
	default:
		return "other";
	}
}

/* IOKit's async helpers are protected members of IOUserClient: these three call them through the user client's
 * class (defined after it). noticeFlags: IOKit's async flags for the calling task (setAsyncReference64 with the
 * task sets the 64-bit flag in word 0; the plain one keeps those flag bits); called in the client's own call.
 * noticeRef: the reference for one port, callout and refcon. noticeResult: the message, not queued past the
 * port's limit (kIOUserNotifyOptionCanDrop). */
uint64_t noticeFlags();
void noticeRef(OSAsyncReference64 ref, mach_port_t port, uint64_t callout, uint64_t refcon);
IOReturn noticeResult(OSAsyncReference64 ref, io_user_reference_t *args, uint32_t n);

/* Under gNoticeLock. The owner's slot, or with make a free one taken for it; nullptr if none. */
NoticeSlot *
noticeSlot(const void *owner, bool make)
{
	NoticeSlot *spare = nullptr;
	for (unsigned i = 0; i < kNoticeSlots; i++) {
		if (gNotice[i].owner == owner) {
			return &gNotice[i];
		}
		if (gNotice[i].owner == nullptr && spare == nullptr) {
			spare = &gNotice[i];
		}
	}
	if (!make || spare == nullptr) {
		return nullptr;
	}
	bzero(spare, sizeof(*spare));
	spare->owner = owner;
	return spare;
}

/* Under gNoticeLock: the slot of a client with neither a port nor a notice on is given back. */
void
noticeTidy(NoticeSlot *s)
{
	for (uint32_t t = 0; t < UMIOMFB_NT_COUNT; t++) {
		if (s->port[t] != nullptr || s->callout[t] != 0) {
			return;
		}
	}
	s->owner = nullptr;
}

/* Under gNoticeLock. One notice of `type` to the slot, if it has that port and the type on: IOKit's own
 * async-completion message (id 53, type 150, the reference, result, 64-bit arguments), not queued past the
 * port's limit. Returns the send's code, or kIOReturnNotReady when the slot has not that port or type on. */
IOReturn
noticeSend(NoticeSlot *s, uint32_t type, io_user_reference_t *args, uint32_t n)
{
	if (s->port[type] == nullptr || s->callout[type] == 0) {
		return kIOReturnNotReady;
	}
	OSAsyncReference64 ref;
	bzero(ref, sizeof(ref));
	ref[kIOAsyncReservedIndex] = s->flags;
	noticeRef(ref, s->port[type], s->callout[type], s->refcon[type]);
	const IOReturn r = noticeResult(ref, args, n);
	if ((gNoticeFirst & (1u << type)) == 0) {
		gNoticeFirst |= 1u << type;
		IOLog("UMIOMFB: first %s notice sent (%u arguments): 0x%x\n", noticeName(type), (unsigned)n, (unsigned)r);
	}
	return r;
}

void vsyncTick(thread_call_param_t, thread_call_param_t);

/* Under gNoticeLock: is any client's vsync on (port and callout)? */
bool
vsyncWanted()
{
	for (unsigned i = 0; i < kNoticeSlots; i++) {
		const NoticeSlot &s = gNotice[i];
		if (s.owner != nullptr && s.port[UMIOMFB_NT_VSYNC] != nullptr && s.callout[UMIOMFB_NT_VSYNC] != 0) {
			return true;
		}
	}
	return false;
}

/* Under gNoticeLock: the timer starts if a client wants vsync and it is not running. */
void
vsyncArm()
{
	if (gVsyncArmed || gNoticeStopped || gVsyncCall == nullptr || gVsyncInterval == 0 || !vsyncWanted()) {
		return;
	}
	gVsyncDeadline = mach_absolute_time() + gVsyncInterval;
	gVsyncArmed = true;
	thread_call_enter_delayed(gVsyncCall, gVsyncDeadline);
}

/* The vsync timer: one tick each refresh interval while any client has vsync on, then it stops by not entering
 * itself again (gVsyncArmed false). The message's three values, as IOMobileFramebufferVsyncNotifyFunc and
 * QuartzCore's IOMFBServer::vsync_callback read them: a tick count (only traced by QuartzCore), the time in
 * mach_continuous_time (the library's kern_egest_timestamp turns it into mach_absolute_time), and the interval in
 * mach time. Units: a64run gives arm64 programs this kernel's mach_absolute_time as CNTVCT_EL0, its rate as
 * CNTFRQ_EL0 and continuous minus absolute at its start as the commpage's continuous base (translator/src/arm.c,
 * host_darwin.c), so the factor is 1. */
void
vsyncTick(thread_call_param_t, thread_call_param_t)
{
	IOLockLock(gNoticeLock);
	if (gNoticeStopped || !vsyncWanted()) {
		gVsyncArmed = false;
		IOLockUnlock(gNoticeLock);
		return;
	}
	const uint64_t now = mach_absolute_time(), cont = mach_continuous_time();
	const uint64_t v[3] = { ++gVsyncTicks, cont, gVsyncInterval };
	io_user_reference_t args[6];
	const uint32_t n = umiomfb_notice_halves(v, 3, args);
	for (unsigned i = 0; i < kNoticeSlots; i++) {
		if (gNotice[i].owner == nullptr) {
			continue;
		}
		const IOReturn r = noticeSend(&gNotice[i], UMIOMFB_NT_VSYNC, args, n);
		if (r == kIOReturnNotReady) {
			continue;
		}
		if (r == KERN_SUCCESS) {
			gVsyncSent++;
		} else if (r == MACH_SEND_TIMED_OUT) {
			if (++gVsyncDropped <= 3) {
				IOLog("UMIOMFB: vsync notice %llu not queued: 0x%x (the client's queue is full; dropped, %llu so "
				    "far)\n", (unsigned long long)gVsyncTicks, (unsigned)r, (unsigned long long)gVsyncDropped);
			}
		} else {
			/* a dead or bad port; no new reference each tick (IOKit's "logged" flag would be lost):
			   this client's vsync is switched off, one line */
			gNotice[i].callout[UMIOMFB_NT_VSYNC] = 0;
			gNotice[i].refcon[UMIOMFB_NT_VSYNC] = 0;
			IOLog("UMIOMFB: vsync notice %llu failed: 0x%x; vsync switched off for that client (slot %u)\n",
			    (unsigned long long)gVsyncTicks, (unsigned)r, i);
		}
	}
	if (gVsyncTicks <= kVsyncLines) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(gVsyncInterval, &ns);
		IOLog("UMIOMFB: vsync %llu: time (continuous) %llu, interval %llu (%llu ns), now absolute %llu, continuous %llu\n",
		    (unsigned long long)gVsyncTicks, (unsigned long long)cont, (unsigned long long)gVsyncInterval,
		    (unsigned long long)ns, (unsigned long long)now, (unsigned long long)cont);
	}
	uint64_t p = 1;
	while (p < gVsyncTicks && p <= UINT64_MAX / 10) {
		p *= 10;
	}
	if (p == gVsyncTicks && gVsyncTicks >= 100) {
		IOLog("UMIOMFB: vsync %llu ticks, %llu notices sent, %llu dropped\n", (unsigned long long)gVsyncTicks,
		    (unsigned long long)gVsyncSent, (unsigned long long)gVsyncDropped);
	}
	/* the next tick on the interval's grid; after a late tick (more than one interval behind) from now */
	gVsyncDeadline += gVsyncInterval;
	if (gVsyncDeadline <= now) {
		gVsyncDeadline = now + gVsyncInterval;
	}
	thread_call_enter_delayed(gVsyncCall, gVsyncDeadline);
	IOLockUnlock(gNoticeLock);
}

/* At start: the lock, the timer and the interval from the one mode. */
bool
noticeStart()
{
	if (gNoticeLock == nullptr) {
		gNoticeLock = IOLockAlloc();
	}
	if (gVsyncCall == nullptr) {
		gVsyncCall = thread_call_allocate_with_options(vsyncTick, nullptr, THREAD_CALL_PRIORITY_HIGH,
		    THREAD_CALL_OPTIONS_ONCE);
	}
	nanoseconds_to_absolutetime(umiomfb_interval_ns(gMode.refresh_mhz), &gVsyncInterval);
	return gNoticeLock != nullptr && gVsyncCall != nullptr && gVsyncInterval != 0;
}

/* At stop: no more ticks (gNoticeStopped; the call is not freed). */
void
noticeStop()
{
	if (gNoticeLock == nullptr) {
		return;
	}
	IOLockLock(gNoticeLock);
	gNoticeStopped = true;   /* a tick already waiting for the lock ends without entering itself again */
	if (gVsyncCall != nullptr) {
		thread_call_cancel(gVsyncCall);
	}
	gVsyncArmed = false;
	IOLockUnlock(gNoticeLock);
}

/* A client's whole slot out (clientClose, free): its ports are released after the lock. */
void
noticeDrop(const void *owner)
{
	if (gNoticeLock == nullptr) {
		return;
	}
	mach_port_t ports[UMIOMFB_NT_COUNT];
	bool had = false;
	IOLockLock(gNoticeLock);
	NoticeSlot *s = noticeSlot(owner, false);
	if (s != nullptr) {
		had = true;
		for (uint32_t t = 0; t < UMIOMFB_NT_COUNT; t++) {
			ports[t] = s->port[t];
		}
		bzero(s, sizeof(*s));
	}
	IOLockUnlock(gNoticeLock);   /* the timer stops at its next tick if no client wants vsync */
	if (!had) {
		return;
	}
	for (uint32_t t = 0; t < UMIOMFB_NT_COUNT; t++) {
		if (ports[t] != nullptr) {
			IOUserClient::releaseNotificationPort(ports[t]);
		}
	}
}

/* Port and selector 72 request lines, at most kNoticeLines for the kext. */
bool
noticeLineOk(uint32_t *order)
{
	IOLockLock(gNoticeLock);
	*order = ++gNoticeOrder;
	IOLockUnlock(gNoticeLock);
	return *order <= kNoticeLines;
}

/* ---- the present op --------------------------------------------------------------------------- */

/* umiomfb_present.h. "pages" is installed at start when IOSurfaceRoot is there; "none" otherwise. */
IOReturn
presentNone(const struct umiomfb_swap *, task_t)
{
	return kIOReturnUnsupported;
}

const umiomfb_present_ops kPresentNone = { "none (no IOSurfaceRoot: frames are not shown)", presentNone };
const umiomfb_present_ops *gPresent = &kPresentNone;   /* read and set atomically: the late op comes from a notifier */

static void
presentLate(const umiomfb_present_ops *op)
{
	__atomic_store_n(&gPresent, op, __ATOMIC_RELEASE);
}

} /* namespace */

/* ---- the service ------------------------------------------------------------------------------ */

/* The class names the arm64 user library matches: IOServiceMatching("IOMobileFramebuffer") by our
 * read of the library, "IOMobileFramebufferShim" by the other project's. Ours: IOServices with
 * nothing of their own; the x86_64 kernel has no class of either name. */
class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};
OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferShim : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(IOMobileFramebufferShim);
};
OSDefineMetaClassAndStructors(IOMobileFramebufferShim, IOMobileFramebuffer);

class UMMobileFramebuffer : public IOMobileFramebufferShim {
	OSDeclareDefaultStructors(UMMobileFramebuffer);

public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    IOUserClient **handler) override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) override;

	OSObject *copyProperty(const char *aKey) const override;
	OSObject *copyProperty(const OSString *aKey) const override;
	OSObject *copyProperty(const OSSymbol *aKey) const override;
	OSObject *copyProperty(const char *aKey, const IORegistryPlane *plane,
	    IOOptionBits options) const override;
	bool serializeProperties(OSSerialize *s) const override;
};
OSDefineMetaClassAndStructors(UMMobileFramebuffer, IOMobileFramebufferShim);

class UMMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(UMMobileFramebufferUserClient);

public:
	bool initWithTask(task_t owningTask, void *securityToken, UInt32 type) override;
	IOReturn clientClose(void) override;
	void free(void) override;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) override;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	    IOMemoryDescriptor **memory) override;

private:
	IOLock *lock;          /* from initWithTask until free(); never freed while a call can run */
	bool refuseCalls;      /* set under lock by clientClose: later calls are refused */
	task_t task;           /* the client's: surface ids are looked up as it sees them */
	uint64_t nextSwap;
	UInt32 ucType;
	uint32_t swapsRunning; /* under lock: SwapEnds of this client in progress (SwapWait sleeps on it) */
	bool swapEnded;        /* under lock: a SwapEnd of this client finished */
	IOReturn lastSwap;     /* under lock: that SwapEnd's result */

	IOReturn answer(uint8_t what, IOExternalMethodArguments *args);
	IOReturn swapBegin(IOExternalMethodArguments *args);
	IOReturn swapEnd(IOExternalMethodArguments *args);
	IOReturn swapWait(void);
	IOReturn colorMatrix(IOExternalMethodArguments *args);
	IOReturn notice(IOExternalMethodArguments *args);

public:
	/* IOUserClient's protected async helpers, for the notice code above the class */
	static uint64_t asyncFlags(task_t t)
	{
		OSAsyncReference64 probe;
		bzero(probe, sizeof(probe));
		setAsyncReference64(probe, nullptr, 0, 0, t);
		return probe[kIOAsyncReservedIndex];
	}
	static void asyncRef(OSAsyncReference64 ref, mach_port_t port, uint64_t callout, uint64_t refcon)
	{
		setAsyncReference64(ref, port, callout, refcon);
	}
	static IOReturn asyncResult(OSAsyncReference64 ref, io_user_reference_t *args, uint32_t n)
	{
		return sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, n, kIOUserNotifyOptionCanDrop);
	}
};
OSDefineMetaClassAndStructors(UMMobileFramebufferUserClient, IOUserClient);

namespace {

uint64_t
noticeFlags()
{
	return UMMobileFramebufferUserClient::asyncFlags(current_task());
}

void
noticeRef(OSAsyncReference64 ref, mach_port_t port, uint64_t callout, uint64_t refcon)
{
	UMMobileFramebufferUserClient::asyncRef(ref, port, callout, refcon);
}

IOReturn
noticeResult(OSAsyncReference64 ref, io_user_reference_t *args, uint32_t n)
{
	return UMMobileFramebufferUserClient::asyncResult(ref, args, n);
}

} /* namespace */

bool
UMMobileFramebuffer::start(IOService *provider)
{
	int on = 0;
	if (!PE_parse_boot_argn("um_iomfb", &on, sizeof(on)) || on != 1) {
		IOLog("UMIOMFB: off (boot-arg um_iomfb=1 starts it)\n");
		return false;
	}
	struct umfb_mode fm = {};
	if (!readHostMode(&fm)) {
		IOLog("UMIOMFB: no display mode from UMFramebuffer within 10 s (UMDisplay.kext with the host "
		    "display is needed); not started\n");
		return false;
	}
	gMode.width = fm.width;
	gMode.height = fm.height;
	gMode.refresh_mhz = fm.refresh_mhz;
	gMode.width_mm = fm.width_mm;
	gMode.height_mm = fm.height_mm;
	gMaxWidth = fm.max_width >= fm.width ? fm.max_width : fm.width;
	gMaxHeight = fm.max_height >= fm.height ? fm.max_height : fm.height;
	if (!umiomfb_mode_ok(&gMode)) {
		IOLog("UMIOMFB: UMFramebuffer's mode has no size or rate; not started\n");
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	const umiomfb_present_ops *pages = umiomfb_present_pages(gFramebuffer, presentLate);
	if (pages != nullptr) {
		presentLate(pages);
	}
	if (gKeyLock == nullptr) {
		gKeyLock = IOLockAlloc();
	}
	if (!noticeStart()) {
		IOLog("UMIOMFB: the notice lock or the vsync timer could not be made; not started\n");
		IOService::stop(provider);
		return false;
	}
	if (gKeyLock == nullptr || !publishMode(this)) {
		IOLog("UMIOMFB: the mode's properties could not be set; not started\n");
		IOService::stop(provider);
		return false;
	}
	IOLog("UMIOMFB: IOMobileFramebuffer service on: one mode %ux%u at %u mHz, preferred and current "
	    "(the host's %s mode), size %s; %lu calls in its table, present op: %s\n",
	    gMode.width, gMode.height, gMode.refresh_mhz, fm.preferred ? "preferred" : "current",
	    umiomfb_mode_has_size(&gMode) ? "known" : "unknown (no dot pitch or area)",
	    (unsigned long)umiomfb_count(), __atomic_load_n(&gPresent, __ATOMIC_ACQUIRE)->name);
	registerService();
	return true;
}

void
UMMobileFramebuffer::stop(IOService *provider)
{
	IOLog("UMIOMFB: stop after %llu calls, %llu answered unsupported\n",
	    (unsigned long long)gCalls, (unsigned long long)gUnsupported);
	noticeStop();
	IOService::stop(provider);
}

IOReturn
UMMobileFramebuffer::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	(void)properties;
	return newUserClient(owningTask, securityID, type, handler);
}

IOReturn
UMMobileFramebuffer::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    IOUserClient **handler)
{
	if (umiomfb_first(&gTypeSeen, type < 64 ? type : 63)) {
		Caller c;
		IOLog("UMIOMFB: %s[%d] opens user-client type %u (guess: the design has not read it)\n",
		    c.name, c.pid, (unsigned)type);
	}
	UMMobileFramebufferUserClient *uc = OSTypeAlloc(UMMobileFramebufferUserClient);
	if (uc == nullptr) {
		return kIOReturnNoMemory;
	}
	if (!uc->initWithTask(owningTask, securityID, type) || !uc->attach(this)) {
		uc->release();
		return kIOReturnNoMemory;
	}
	if (!uc->start(this)) {
		uc->detach(this);
		uc->release();
		return kIOReturnError;
	}
	*handler = uc;
	return kIOReturnSuccess;
}

OSObject *
UMMobileFramebuffer::copyProperty(const char *aKey) const
{
	OSObject *o = IOMobileFramebufferShim::copyProperty(aKey);
	noteKey(aKey, o != nullptr);
	return o;
}

OSObject *
UMMobileFramebuffer::copyProperty(const OSString *aKey) const
{
	OSObject *o = IOMobileFramebufferShim::copyProperty(aKey);
	noteKey(aKey ? aKey->getCStringNoCopy() : nullptr, o != nullptr);
	return o;
}

OSObject *
UMMobileFramebuffer::copyProperty(const OSSymbol *aKey) const
{
	OSObject *o = IOMobileFramebufferShim::copyProperty(aKey);
	noteKey(aKey ? aKey->getCStringNoCopy() : nullptr, o != nullptr);
	return o;
}

OSObject *
UMMobileFramebuffer::copyProperty(const char *aKey, const IORegistryPlane *plane,
    IOOptionBits options) const
{
	OSObject *o = IOMobileFramebufferShim::copyProperty(aKey, plane, options);
	noteKey(aKey, o != nullptr);
	return o;
}

bool
UMMobileFramebuffer::serializeProperties(OSSerialize *s) const
{
	noteKey("(all properties)", true);
	return IOMobileFramebufferShim::serializeProperties(s);
}

/* ---- the user client -------------------------------------------------------------------------- */

bool
UMMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityToken, type)) {
		return false;
	}
	lock = IOLockAlloc();
	refuseCalls = false;
	task = owningTask;
	nextSwap = 1;
	ucType = type;
	swapsRunning = 0;
	swapEnded = false;
	lastSwap = kIOReturnSuccess;
	/* Both keys set explicitly. Default locking: IOServiceClose (clientClose) and memory mapping
	   never run beside externalMethod; registerNotificationPort runs under IOKit's write lock. No entitlement is
	   asked: any program may open the service (it needs a rule before it can be on by default). */
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
	setProperty(kIOUserClientEntitlementsKey, kOSBooleanFalse);
	return lock != nullptr;
}

IOReturn
UMMobileFramebufferUserClient::clientClose(void)
{
	if (lock != nullptr) {
		IOLockLock(lock);
		__atomic_store_n(&refuseCalls, true, __ATOMIC_RELEASE);
		/* a guard only: clientClose runs under IOKit's write lock, so no SwapWait is in its call now */
		IOLockWakeup(lock, &swapsRunning, false);
		IOLockUnlock(lock);
	}
	noticeDrop(this);   /* its ports released; the vsync timer stops at its next tick if no client wants it */
	/* the lock stays until free(): another thread of the program may still be in a call, or call after this */
	terminate();
	return kIOReturnSuccess;
}

void
UMMobileFramebufferUserClient::free(void)
{
	/* the last reference is gone: no call can run; ports left by a client that died without a close go here */
	noticeDrop(this);
	if (lock != nullptr) {
		IOLockFree(lock);
		lock = nullptr;
	}
	IOUserClient::free();
}

IOReturn
UMMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type,
    io_user_reference_t refCon)
{
	Caller c;
	if (type >= UMIOMFB_NT_COUNT) {
		if (umiomfb_first(&gMemSeen, 64 + (type < 63 ? type : 63))) {
			IOLog("UMIOMFB: %s[%d] notification port of type %u: not a type of the library's table (0..%u); "
			    "refused\n", c.name, c.pid, (unsigned)type, UMIOMFB_NT_COUNT - 1);
		}
		return kIOReturnUnsupported;
	}
	if (__atomic_load_n(&refuseCalls, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotOpen;
	}
	const uint64_t flags = noticeFlags();
	mach_port_t old = nullptr;
	bool full = false;
	IOLockLock(gNoticeLock);
	NoticeSlot *s = noticeSlot(this, port != nullptr);
	if (s == nullptr) {
		full = port != nullptr;
	} else {
		old = s->port[type];
		s->port[type] = port;
		s->flags = flags;
		if (port == nullptr) {
			noticeTidy(s);
		}
		vsyncArm();
	}
	IOLockUnlock(gNoticeLock);
	if (old != nullptr) {
		releaseNotificationPort(old);   /* the earlier send right of this type */
	}
	uint32_t order = 0;
	if (noticeLineOk(&order)) {
		IOLog("UMIOMFB: %s[%d] request %u: notification port of type %u (%s), refcon %s: %s\n", c.name, c.pid,
		    (unsigned)order, (unsigned)type, noticeName(type), refCon ? "given" : "0",
		    full ? "refused, no free slot (8 clients)" : port == nullptr ? "cleared" :
		    umiomfb_notice_served(type) ? "kept, notices are sent while the type is on" :
		    "kept, no notice of this type is sent (the event does not happen here)");
	}
	return full ? kIOReturnNoResources : kIOReturnSuccess;
}

IOReturn
UMMobileFramebufferUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
	(void)options;
	(void)memory;
	if (umiomfb_first(&gMemSeen, type < 63 ? type : 63)) {
		Caller c;
		IOLog("UMIOMFB: %s[%d] asks for memory of type %u: not supported (type 3 is the report "
		    "queue; no reports are offered)\n", c.name, c.pid, (unsigned)type);
	}
	return kIOReturnUnsupported;
}

/* The display calls (umiomfb_calls.h); the shape is already checked against the table. */
IOReturn
UMMobileFramebufferUserClient::answer(uint8_t what, IOExternalMethodArguments *args)
{
	uint64_t *out = args->scalarOutput;
	const uint32_t nout = args->scalarOutputCount;
	for (uint32_t i = 0; i < nout; i++) {
		out[i] = 0;
	}
	switch (what) {
	case UMIOMFB_DISPLAY_SIZE:
		out[0] = gMode.width;
		out[1] = gMode.height;
		return kIOReturnSuccess;
	case UMIOMFB_IS_MAIN:
		out[0] = 1;
		return kIOReturnSuccess;
	case UMIOMFB_POWER_STATE:
		if (nout < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = gPowerOn;
		return kIOReturnSuccess;
	case UMIOMFB_POWER_SET:
		if (args->scalarInput[0] == 0) {
			return kIOReturnUnsupported;   /* the host window cannot be switched off from here */
		}
		gPowerOn = 1;
		return kIOReturnSuccess;
	case UMIOMFB_DOT_PITCH: {
		const uint32_t ppi = umiomfb_ppi(&gMode);
		if (ppi == 0) {
			return kIOReturnUnsupported;
		}
		out[0] = ppi;
		return kIOReturnSuccess;
	}
	case UMIOMFB_DISPLAY_AREA: {
		uint32_t area[2];
		if (args->structureOutputDescriptor != nullptr || args->structureOutput == nullptr) {
			return kIOReturnUnsupported;
		}
		if (args->structureOutputSize < sizeof(area)) {
			return kIOReturnBadArgument;
		}
		if (umiomfb_area(&gMode, area) != 0) {
			return kIOReturnUnsupported;
		}
		memcpy(args->structureOutput, area, sizeof(area));
		args->structureOutputSize = sizeof(area);
		return kIOReturnSuccess;
	}
	case UMIOMFB_REPORTS_WANT:
		return args->scalarInput[1] == 0 ? kIOReturnSuccess : kIOReturnUnsupported;
	case UMIOMFB_OUT_MODE_SET:
		/* both ids are 1, so the order of the two scalars (not read) does not matter */
		return args->scalarInput[0] == UMIOMFB_MODE_ID && args->scalarInput[1] == UMIOMFB_MODE_ID
		    ? kIOReturnSuccess : kIOReturnUnsupported;
	case UMIOMFB_REPORTS_LIST:
		if (args->scalarInput[0] != 0) {
			return kIOReturnBadArgument;   /* past the last of no reports */
		}
		if (args->structureOutputDescriptor == nullptr && args->structureOutput != nullptr) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;           /* count 0: every scalar out is 0 */
	case UMIOMFB_GET_BLOCK: {
		if (args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		const uint64_t type = args->scalarInput[0];
		const uint64_t off = args->scalarInput[1];
		if (type != UMIOMFB_BLOCK_OUT_MODE || off != 0 || args->scalarInputCount != 2) {
			if (umiomfb_first(&gBlockSeen, type < UMIOMFB_BLOCK_SEEN ? (uint32_t)type : UMIOMFB_BLOCK_SEEN - 1)) {
				Caller c;
				IOLog("UMIOMFB: %s[%d] GetBlock type 0x%llx offset %llu (%u scalars): refused, only "
				    "block 0x41 at offset 0 is answered\n", c.name, c.pid, (unsigned long long)type,
				    (unsigned long long)off, (unsigned)args->scalarInputCount);
			}
			return kIOReturnUnsupported;
		}
		if (args->structureOutputDescriptor != nullptr || args->structureOutput == nullptr) {
			return kIOReturnUnsupported;
		}
		if (args->structureOutputSize < UMIOMFB_BLOCK_OUT_MODE_SIZE) {
			return kIOReturnBadArgument;
		}
		uint8_t blk[UMIOMFB_BLOCK_OUT_MODE_SIZE];
		umiomfb_block_out_mode(blk);
		memcpy(args->structureOutput, blk, sizeof(blk));
		args->structureOutputSize = sizeof(blk);
		return kIOReturnSuccess;
	}
	default:
		return kIOReturnUnsupported;
	}
}

IOReturn
UMMobileFramebufferUserClient::swapBegin(IOExternalMethodArguments *args)
{
	if (args->scalarOutputCount < 1) {
		return kIOReturnBadArgument;
	}
	IOLockLock(lock);
	const uint64_t id = nextSwap++;
	IOLockUnlock(lock);
	args->scalarOutput[0] = id;
	for (uint32_t i = 1; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = 0;
	}
	return kIOReturnSuccess;
}

IOReturn
UMMobileFramebufferUserClient::swapEnd(IOExternalMethodArguments *args)
{
	/* The record comes inline (structureInput); a descriptor-borne one is not mapped here. */
	const void *rec = args->structureInput;
	const uint32_t len = args->structureInputSize;
	struct umiomfb_swap s;
	if (rec == nullptr || umiomfb_swap_parse(rec, len, &s) != 0) {
		return kIOReturnBadArgument;
	}
	static volatile uint32_t logged;
	if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 3) {
		Caller c;
		IOLog("UMIOMFB: %s[%d] SwapEnd %u bytes (%s layout): swap %u, mask %#x, surfaces %u %u %u %u, "
		    "layer 0 source %ux%u panel %ux%u, layer 1 panel %ux%u\n", c.name, c.pid, len,
		    s.newer ? "newer" : "older", s.swap_id, s.mask, s.surface[0], s.surface[1], s.surface[2],
		    s.surface[3], s.src[0].w, s.src[0].h, s.dst[0].w, s.dst[0].h, s.dst[1].w, s.dst[1].h);
	}
	IOLockLock(lock);
	swapsRunning++;
	IOLockUnlock(lock);
	const IOReturn ret = __atomic_load_n(&gPresent, __ATOMIC_ACQUIRE)->present(&s, task);
	IOLockLock(lock);
	swapsRunning--;
	swapEnded = true;
	lastSwap = ret;
	IOLockWakeup(lock, &swapsRunning, false);
	IOLockUnlock(lock);
	return ret;
}

/* SwapWait: see the head. The swap the caller names is not read; every swap of this client that has
   ended is on screen (or failed, which its SwapEnd answered), so only one still running is waited for. */
IOReturn
UMMobileFramebufferUserClient::swapWait(void)
{
	IOLockLock(lock);
	while (swapsRunning != 0 && !refuseCalls) {
		if (IOLockSleep(lock, &swapsRunning, THREAD_INTERRUPTIBLE) == THREAD_INTERRUPTED) {
			break;
		}
	}
	IOReturn ret;
	if (refuseCalls) {
		ret = kIOReturnNotOpen;
	} else if (swapsRunning != 0) {
		ret = kIOReturnAborted;
	} else {
		ret = swapEnded ? lastSwap : kIOReturnSuccess;
	}
	IOLockUnlock(lock);
	return ret;
}

/* SwapSetColorMatrix: the 136-byte record comes inline; it is NOT applied. Its bytes
   are logged as hex at first use and whenever they change, at most kMatrixLines lines (a race between two callers
   can only add or skip a log line). */
IOReturn
UMMobileFramebufferUserClient::colorMatrix(IOExternalMethodArguments *args)
{
	if (args->structureInputDescriptor != nullptr || args->structureInput == nullptr) {
		return kIOReturnUnsupported;
	}
	constexpr uint32_t kMatrixLines = 4, kMatrixBytes = 136;
	static volatile uint32_t lines, lastHash;
	const uint8_t *m = (const uint8_t *)args->structureInput;
	const uint32_t len = args->structureInputSize < kMatrixBytes ? args->structureInputSize : kMatrixBytes;
	const uint32_t h = umiomfb_fnv1a(m, len);
	const uint32_t n = __atomic_load_n(&lines, __ATOMIC_RELAXED);
	if (n < kMatrixLines && (n == 0 || h != __atomic_load_n(&lastHash, __ATOMIC_RELAXED))) {
		__atomic_store_n(&lastHash, h, __ATOMIC_RELAXED);
		__atomic_add_fetch(&lines, 1, __ATOMIC_RELAXED);
		static const char hex[] = "0123456789abcdef";
		char text[2 * kMatrixBytes + 1];
		for (uint32_t i = 0; i < len; i++) {
			text[2 * i] = hex[m[i] >> 4];
			text[2 * i + 1] = hex[m[i] & 15];
		}
		text[2 * len] = '\0';
		Caller c;
		IOLog("UMIOMFB: %s[%d] SwapSetColorMatrix %s (accepted, NOT applied): %u bytes %s\n", c.name, c.pid,
		    n == 0 ? "first" : "changed", (unsigned)len, text);
	}
	return kIOReturnSuccess;
}

/* Selector 72: a notice type on (the library's callout, its refcon, the type, 0) or off (callout 0). */
IOReturn
UMMobileFramebufferUserClient::notice(IOExternalMethodArguments *args)
{
	Caller c;
	struct umiomfb_notice_req r;
	if (umiomfb_notice_parse(args->scalarInput, args->scalarInputCount, &r) != 0) {
		uint32_t order = 0;
		if (noticeLineOk(&order)) {
			IOLog("UMIOMFB: %s[%d] request %u: selector 72 with %u scalars or a type past the table: bad argument\n",
			    c.name, c.pid, (unsigned)order, (unsigned)args->scalarInputCount);
		}
		return kIOReturnBadArgument;
	}
	if (r.on && !umiomfb_notice_on_ok(r.type)) {
		uint32_t order = 0;
		if (noticeLineOk(&order)) {
			IOLog("UMIOMFB: %s[%d] request %u: selector 72 on type %u (%s): unsupported (this kext does not report "
			    "it)\n", c.name, c.pid, (unsigned)order, (unsigned)r.type, noticeName(r.type));
		}
		return kIOReturnUnsupported;
	}
	const uint64_t flags = noticeFlags();
	bool full = false, port = false;
	IOLockLock(gNoticeLock);
	NoticeSlot *s = noticeSlot(this, r.on != 0);
	if (s == nullptr) {
		full = r.on != 0;
	} else {
		s->flags = flags;
		s->callout[r.type] = r.on ? r.callout : 0;
		s->refcon[r.type] = r.on ? r.refcon : 0;
		port = s->port[r.type] != nullptr;
		if (!r.on) {
			noticeTidy(s);
		}
		vsyncArm();   /* vsync off: the timer stops at its next tick */
	}
	IOLockUnlock(gNoticeLock);
	uint32_t order = 0;
	if (noticeLineOk(&order)) {
		IOLog("UMIOMFB: %s[%d] request %u: selector 72 %s type %u (%s)%s: %s\n", c.name, c.pid, (unsigned)order,
		    r.on ? "on" : "off", (unsigned)r.type, noticeName(r.type), r.on && !port ? ", no port yet" : "",
		    full ? "refused, no free slot (8 clients)" : !r.on ? "off" :
		    umiomfb_notice_served(r.type) ? "on, sent each refresh interval" : "on, silent (the event does not happen here)");
	}
	return full ? kIOReturnNoResources : kIOReturnSuccess;
}

IOReturn
UMMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)dispatch;
	(void)target;
	(void)reference;
	__atomic_fetch_add(&gCalls, 1, __ATOMIC_RELAXED);
	if (args == nullptr) {
		return kIOReturnBadArgument;
	}
	if (__atomic_load_n(&refuseCalls, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotOpen;              /* after clientClose: nothing more is done for this client */
	}
	/* Only the task that opened the connection may call. "task" holds no reference: another task
	   that got the connection passed on may outlive it. The calling task is alive during its own call. */
	if (current_task() != task) {
		static volatile uint32_t refusedLogged;
		if (__atomic_fetch_add(&refusedLogged, 1, __ATOMIC_RELAXED) == 0) {
			Caller c;
			IOLog("UMIOMFB: %s[%d] calls on a connection another task opened: refused (logged once)\n",
			    c.name, c.pid);
		}
		return kIOReturnNotPermitted;
	}
	const uint32_t structIn = args->structureInputDescriptor
	    ? (uint32_t)args->structureInputDescriptor->getLength() : args->structureInputSize;
	const uint32_t structOut = args->structureOutputDescriptor
	    ? (uint32_t)args->structureOutputDescriptor->getLength() : args->structureOutputSize;
	const struct umiomfb_call *row = nullptr;
	const enum umiomfb_verdict v = umiomfb_check(selector, args->scalarInputCount,
	    args->scalarOutputCount, structIn, structOut, &row);

	IOReturn ret = kIOReturnUnsupported;
	if (v == UMIOMFB_BAD_SHAPE) {
		ret = kIOReturnBadArgument;
	} else if (v == UMIOMFB_OK && row->answer == UMIOMFB_SWAP_BEGIN) {
		ret = swapBegin(args);
	} else if (v == UMIOMFB_OK && row->answer == UMIOMFB_SWAP_END) {
		ret = args->structureInputDescriptor ? kIOReturnUnsupported : swapEnd(args);
	} else if (v == UMIOMFB_OK && row->answer == UMIOMFB_SWAP_WAIT) {
		ret = swapWait();
	} else if (v == UMIOMFB_OK && row->answer == UMIOMFB_COLOR_MATRIX) {
		ret = colorMatrix(args);
	} else if (v == UMIOMFB_OK && row->answer == UMIOMFB_NOTIFY) {
		ret = notice(args);
	} else if (v == UMIOMFB_OK && row->answer != UMIOMFB_UNSUPPORTED) {
		ret = answer(row->answer, args);
	}
	if (ret == kIOReturnUnsupported) {
		__atomic_fetch_add(&gUnsupported, 1, __ATOMIC_RELAXED);
	}
	if (row != nullptr && row->answer == UMIOMFB_SWAP_END) {
		swapEndCount(ret);
	}
	if (umiomfb_first(&gSelSeen, selector)) {
		Caller c;
		IOLog("UMIOMFB: %s[%d] uc type %u selector %u (%s, %s): scalars %u in %u out, struct %u in "
		    "%u out -> 0x%x%s\n", c.name, c.pid, (unsigned)ucType, selector,
		    row ? row->name : "not in the table", row ? markName(row->mark) : "-",
		    args->scalarInputCount, args->scalarOutputCount, structIn, structOut, ret,
		    v == UMIOMFB_BAD_SHAPE ? " (shape differs from the table)" : "");
	}
	return ret;
}
