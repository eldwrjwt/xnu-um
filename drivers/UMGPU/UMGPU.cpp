/*
 * UMGPU: kernel side of the xnu-um "gpu0" device (include/um/dev_gpu.h).
 *
 *  UMGPUAccelerator  IOAccelerator (IOGraphicsFamily) subclass, so Metal.framework's device discovery
 *                    (IOServiceMatching("IOAccelerator") + MetalPluginName / MetalPluginClassName) finds it.
 *                    Owns the shared window, the kernel ring and the slot allocator; turns the host irq into
 *                    wake-ups of waiting user clients.
 *  UMGPUUserClient   one per IOServiceOpen (= one Metal device connection of a process): allocates a slot,
 *                    maps the slot's fence page (RO) and rings (RW) into the task, forwards doorbells,
 *                    imports user memory as guest-page lists via the kernel ring, waits on timeline values.
 *
 * Status: UMGPU.kext loads in macOS 26 boots on the KC IOGraphicsFamily (host-verified, gpu STATUS.md round 5):
 * P-MTL1 slot classes (IOServiceOpen type), AllocMemory, fence-page waiters, IOAccelTypes on UMFramebuffer.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 * UM-CFLAGS: -I../UMDisplay/third_party/IOGraphics/include -Ithird_party/IOSurface
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMultiMemoryDescriptor.h>
#include <libkern/c++/OSString.h>
#include <libkern/OSAtomic.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <IOSurfaceMemoryRegion.h>   /* generated from the boot KC (third_party/IOSurface) */

#include <um/dev_gpu.h>
#include "um_kdev.h"
#include "user/umgpu_ring.h"
#include "umgpu_uc.h"

/* P-G8 GPU-window allocator (x86_64/um_gpumem.c, k70+, um_private.h). Weak so UMGPU also loads on older kernels. */
extern "C" {
kern_return_t um_gpumem_alloc(uint64_t size, uint64_t align, uint64_t *pa) __attribute__((weak_import));
void um_gpumem_free(uint64_t pa, uint64_t size) __attribute__((weak_import));
bool um_gpumem_window(uint64_t *base, uint64_t *size) __attribute__((weak_import));
}
/* AllocMemory comes from the GPU window only when the host put gpu0's own shm there (--gpu window=1): then skas maps
   window pa into tasks and the helper gets the window memfd. Set once in UMGPUAccelerator::start. */
static bool gGpuWindow;
static uint64_t gWinBase, gWinSize;   /* um_gpumem_window(): the kernel allocator's range */
/* bounded IOSurface copies (MTL slots with the window on): counters for GetCounters, updated atomically */
enum { kCntSurfaceCopies, kCntImportBytes, kCntSyncToGpuBytes, kCntSyncFromGpuBytes, kCntCopyHeldBytes, kCntSyncCalls,
	kCntRegionSurfaces, kCntRegionHeldBytes, kCntRegionRefused,   /* the "UMGPUWindow" IOSurface memory region */
	kCntLiveImports, kCntClientCloses,   /* import records held now (all clients), slot closes so far */
	kCntImportTimeouts,   /* imports the host did not acknowledge in time (kept wired until it answers) */
	kCntKringRefused,   /* kernel records not queued because an earlier one was still unanswered */
	kCntSlotsParked, kCntSlotTimeouts,   /* slot numbers held now for a late host answer; open/close timeouts so far */
	/* closes not acknowledged, and the imports/bytes they left wired (leaked surface copies stay in CopyHeldBytes
	   too: those bytes are still held) */
	kCntCloseLeaks, kCntCloseLeakedImports, kCntCloseLeakedBytes,
	/* late answers (struct UMGPULate). GetCounters has room for 16 scalars: from kCntCloseLeakedImports on, only its
	   struct output shows them */
	kCntClosePendingBytes,   /* wired now by closed clients whose close the host has not answered yet */
	kCntLateCloses,          /* closes answered late with success: their imports were freed then */
	kCntLateImports,         /* timed-out imports answered late, after which the slot could import again */
	/* prom24 async kernel answers (UMGPU_CAP_KRING_ASYNC): answers taken, answers refused as not ours (unknown, duplicate
	   or zero tag, or a host head outside the ring), closes held back (sent later) because a limit was reached */
	kCntKaAnswers, kCntKaBadAnswers, kCntKaDeferred,
	/* longest wait of an open or import so far, in microseconds, both modes: for room (async: a free entry within the
	   limits; in order: fKLock, i.e. the records before it) and for its own answer after the ring write */
	kCntRoomWaitMaxUs, kCntAnswerWaitMaxUs,
	kCntCount };
static uint64_t gCnt[kCntCount];
static void cntAdd(int i, int64_t v) { __atomic_fetch_add(&gCnt[i], (uint64_t)v, __ATOMIC_RELAXED); }
static uint64_t cnt(int i) { return __atomic_load_n(&gCnt[i], __ATOMIC_RELAXED); }
static void
cntMax(int i, uint64_t v)
{
	uint64_t o = __atomic_load_n(&gCnt[i], __ATOMIC_RELAXED);
	while (v > o && !__atomic_compare_exchange_n(&gCnt[i], &o, v, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
}
/* t0 submit entry, t1 ring write done (0: never written), t2 answer or give-up (mach absolute time) */
static void
waitNote(uint32_t op, uint64_t t0, uint64_t t1, uint64_t t2)
{
	if ((op != UMGPU_OP_K_SLOT_OPEN && op != UMGPU_OP_K_MEMORY_IMPORT) || t0 == 0) {
		return;
	}
	uint64_t ns;
	absolutetime_to_nanoseconds((t1 ? t1 : t2) - t0, &ns);
	cntMax(kCntRoomWaitMaxUs, ns / 1000);
	if (t1) {
		absolutetime_to_nanoseconds(t2 - t1, &ns);
		cntMax(kCntAnswerWaitMaxUs, ns / 1000);
	}
}
/* true at most once per 10 s per *next (one line for all clients; the counters have the totals) */
static bool
logAllowed(uint64_t *next)
{
	uint64_t now, step, prev = __atomic_load_n(next, __ATOMIC_RELAXED);
	clock_get_uptime(&now);
	nanoseconds_to_absolutetime(10ULL * NSEC_PER_SEC, &step);
	return now >= prev && __atomic_compare_exchange_n(next, &prev, now + step, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}
static void
importTimeoutLog(int slot, uint64_t len)
{
	static uint64_t next;   /* mach absolute time of the next allowed line */
	if (!logAllowed(&next)) {
		return;
	}
	IOLog("UMGPU: slot %d import of %llu bytes not acknowledged in time: kept wired, and no more imports, until the "
	    "host answers it (%llu timeouts so far)\n", slot, (unsigned long long)len,
	    (unsigned long long)__atomic_load_n(&gCnt[kCntImportTimeouts], __ATOMIC_RELAXED));
}
#define kMaxSurfaceCopy (64ULL << 20)   /* per imported surface; larger ones are refused (kIOReturnNoSpace) */
static void gpuChunksFree(const uint64_t *win, uint32_t n);
static void surfaceRegionRemove(OSObject *region);

class UMGPUUserClient;
/* One memory object of a slot. map: AllocMemory's task mapping; win: its GPU-window chunks (nwin x kUMGPUAllocChunk),
   freed after md. src/copyPA/copyLen: a guest-RAM IOSurface imported as a bounded copy in a window buffer (md covers the
   buffer, src is the surface's own descriptor, retained and prepared, for SyncIOSurface).
   timedOut: a K_MEMORY_IMPORT or K_MEMORY_RELEASE of it is (or was) unanswered: the client no longer has it, everything
   stays wired until the host answered (lateImport, lateRelease) or the slot close was acknowledged */
struct UMGPUImport { uint32_t id; IOMemoryDescriptor *md; IOMemoryMap *map; uint64_t *win; uint32_t nwin;
	IOMemoryDescriptor *src; uint64_t copyPA, copyLen; bool timedOut; };
#define kMaxImports 1024
static void dropImport(UMGPUImport *im);

/* A kernel record whose answer did not come in time. kernelSubmit makes it while it still holds fKLock, so the answer is
   read (harvestLocked) before a later record can overwrite kring_status; the submitter then says what it is about
   (attachLate) and lateWork finishes it once the host answered. Rule: nothing the record names is reused or freed before.
   queued false: a close or release that is not in the ring yet, because an earlier record was unanswered: lateWork
   sends it when the ring is free. */
enum { kLateNone, kLateOpen, kLateClose, kLateImport, kLateRelease };
struct UMGPULate {
	UMGPULate *next;
	int kind;                 /* kLateNone: not attached yet */
	bool queued, answered;
	IOReturn result;          /* valid once answered */
	uint32_t seq;             /* kring_done number, valid while queued */
	int slot;
	uint32_t id;              /* import, release: the memory object */
	UMGPUUserClient *client;  /* import, release: retained */
	UMGPUImport *imports;     /* close: the closed client's table (kMaxImports), owned */
	uint32_t n;
	uint64_t bytes;
};

#if UMGPU_BASE_IOSERVICE
#define UMGPU_SUPER IOService
#else
#include <IOKit/graphics/IOAccelerator.h>
#define UMGPU_SUPER IOAccelerator
#endif

class UMGPUAccelerator : public UMGPU_SUPER
{
	OSDeclareDefaultStructors(UMGPUAccelerator)

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;

	/* for UMGPUUserClient */
	int  allocSlot(void);   /* -1: none free (or too many parked: the host is behind) */
	void freeSlot(int slot);
	/* the slot's open or close is unanswered (or not sent yet): keep the number until lateWork saw the answer */
	void parkSlot(int slot, const char *what, bool sent);
	/* blocks until the host processed it; on kIOReturnTimeout *late is the record to attach (attachLate) */
	IOReturn kernelSubmit(const void *rec, uint32_t size, UMGPULate **late);
	IOReturn submitClose(int slot, UMGPULate **late);
	void lateClose(UMGPULate *l);   /* the close was answered (l->result): free or leak its imports, and the table */
	void attachLate(UMGPULate *l, int kind);   /* the other fields are filled in; the list owns l from here */
	void doorbell(uint32_t slot) { um_ops->dev_notify(fInfo.dev_id, UMGPU_QUEUE_SLOT(slot)); }
	IOReturn waitTimeline(uint32_t slot, uint32_t index, uint64_t value, uint64_t timeout_ns);
	uint32_t nextMemId(void) { return UMGPU_KERNEL_ID_BASE + (uint32_t)OSIncrementAtomic(&fNextMem); }
	uint64_t slotPA(uint32_t slot) const { return fInfo.shm_pa + fHdr->slot_offset + (uint64_t)slot * fHdr->slot_size; }
	volatile struct umgpu_slot_status *slotStatus(uint32_t slot) const
	{
		/* slot_offset/slot_size are UMGPU_SLOT_ALIGN multiples (validated in validateHeader) */
		return (volatile struct umgpu_slot_status *)(uintptr_t)((uintptr_t)fHdr + fHdr->slot_offset +
		       (uint64_t)slot * fHdr->slot_size);
	}
	volatile struct umgpu_shm_header *header(void) const { return fHdr; }
	uint64_t shmPA(void) const { return fInfo.shm_pa; }

private:
	struct um_dev_info fInfo;
	volatile struct umgpu_shm_header *fHdr;
	struct umgpu_ring_prod fKRing;
	IOLock *fLock;              /* slot bitmap, wait/wakeup */
	IOLock *fKLock;             /* serialises kernel-ring writers */
	uint32_t fKSent;
	uint64_t fSlotsUsed;
	uint64_t fSlotsParked;      /* subset of fSlotsUsed, fLock: a late open or close of the slot is in fLate */
	UMGPULate *fLate;           /* fLock: unanswered records; at most one of them is queued and not answered */
	thread_call_t fLateCall;    /* lateWork */
	volatile SInt32 fNextMem;
	volatile uint64_t fPending;
	IOWorkLoop *fWL;
	IOInterruptEventSource *fIES;
	bool fOpen;

	IONotifier *fFbNotifier;
	IONotifier *fSurfaceRootNotifier;
	OSObject *fSurfaceRegion;   /* UMGPUSurfaceRegion, added to IOSurfaceRoot */

	static void hostIrq(void *refcon, uint32_t line);
	static bool fbPublished(void *target, void *ref, IOService *fb, IONotifier *n);
	static bool surfaceRootPublished(void *target, void *ref, IOService *root, IONotifier *n);
	void handleIrq(IOInterruptEventSource *src, int count);
	bool validateHeader(void);
	bool ringIdle(void) const { return (int32_t)(__atomic_load_n(&fHdr->kring_done, __ATOMIC_ACQUIRE) - fKSent) >= 0; }
	void harvestLocked(void);   /* fKLock held */
	static void lateCall(void *self, void *unused);
	void lateWork(void);
	void lateRequeue(UMGPULate *l);
	void lateFree(UMGPULate *l);

	/* prom24 async kernel answers (dev_gpu.h umgpu_ka_area), used when the host has UMGPU_CAP_KRING_ASYNC. Each record
	   gets a request entry and a tag; fKLock is held only while the record is written; the submitter waits for its own
	   answer, so a slow record of one slot no longer holds up the others. See "Async kernel answers" below. */
	struct KReq {
		uint32_t tag;      /* rec_hdr.flags: ((generation & 0x7ff) << 5) | (index + 1), never 0 */
		uint32_t slot, op;
		bool used, answered;
		IOReturn result;   /* valid once answered */
		UMGPULate *late;   /* the submitter gave up (5 s): the answer goes here, the entry and tag stay taken until then */
	};
	bool fAsync;                             /* latched in start, never changes */
	KReq fReq[UMGPU_KA_ANSWERS];             /* fLock */
	uint32_t fReqUsed, fTagGen, fKaTail;     /* fLock */
	uint32_t fClosesOut, fLateImports;       /* fLock: closes unanswered; imports whose submitter gave up */
	uint32_t fLateReqs, fLateCloses;         /* fLock: entries whose submitter gave up; of those, closes */
	uint8_t fSlotOut[UMGPU_MAX_SLOTS];       /* fLock: records of the slot sent and unanswered */
	uint8_t fSlotLate[UMGPU_MAX_SLOTS];      /* fLock: of those, the ones whose submitter gave up */
	bool fKaBadHead;                         /* fLock: the host's head left the ring once: no answer is read again */
	IOReturn kernelSubmitAsync(const void *rec, uint32_t size, UMGPULate **late);
	bool roomLocked(uint32_t slot, uint32_t op) const;
	bool lateBlockedLocked(uint32_t slot, uint32_t op) const;
	void drainLocked(void);
	void reqFreeLocked(KReq *q);
};

#undef super
#define super UMGPU_SUPER
OSDefineMetaClassAndStructors(UMGPUAccelerator, UMGPU_SUPER)

bool
UMGPUAccelerator::validateHeader(void)
{
	const volatile struct umgpu_shm_header *h = fHdr;
	if (h->magic != UMGPU_MAGIC || h->version_major != UMGPU_VERSION_MAJOR || h->nslots == 0 ||
	    h->nslots > UMGPU_MAX_SLOTS || (h->slot_size % UMGPU_SLOT_ALIGN) || (h->slot_offset % UMGPU_SLOT_ALIGN)) {
		return false;
	}
	uint64_t end = (uint64_t)h->slot_offset + (uint64_t)h->slot_size * h->nslots;
	return end <= fInfo.shm_size && h->kring_offset + sizeof(struct umgpu_ring_hdr) <= h->slot_offset &&
	       h->slot_cmd_offset >= UMGPU_SLOT_ALIGN && h->slot_resp_offset > h->slot_cmd_offset &&
	       h->slot_resp_offset < h->slot_size;
}

bool
UMGPUAccelerator::start(IOService *provider)
{
	if (!super::start(provider)) {
		return false;
	}
	bzero(&fInfo, sizeof(fInfo));
	void *shm = NULL;
	int err = um_kdev_open("gpu0", UMGPU_DEV_TYPE, &fInfo, &shm);
	if (err) {
		IOLog("UMGPU: dev_open(gpu0) failed: %d\n", err);
		return false;
	}
	fOpen = true;
	fHdr = (volatile struct umgpu_shm_header *)shm;
	if (!validateHeader()) {
		IOLog("UMGPU: bad gpu0 header (magic %#x v%u.%u)\n", fHdr->magic, fHdr->version_major, fHdr->version_minor);
		stop(provider);
		return false;
	}
	umgpu_ring_prod_init(&fKRing, (uint8_t *)shm + fHdr->kring_offset);
	fKSent = fHdr->kring_done;
	/* prom24: opt in to async kernel answers before the first kernel record (the host latches the mode there).
	   Boot-arg umgpu_ka=0 keeps the in-order protocol (old/new pair tests). The host's area is checked once here.
	   ka.active != 0 cannot happen here: only an earlier start on this same device open could have sent records, and
	   start sends none before it fails. The in-order fallback for it would NOT work against a host that has latched
	   async; it is only a refusal to opt in on an area that is not fresh. */
	uint32_t kaArg = 1;
	(void)PE_parse_boot_argn("umgpu_ka", &kaArg, sizeof(kaArg));
	fAsync = kaArg != 0 && (fHdr->caps & UMGPU_CAP_KRING_ASYNC) && fHdr->ka.nans == UMGPU_KA_ANSWERS &&
	    fHdr->ka.active == 0;
	if (fAsync) {
		fKaTail = __atomic_load_n(&fHdr->ka.head, __ATOMIC_ACQUIRE);
		__atomic_store_n(&fHdr->ka.tail, fKaTail, __ATOMIC_RELEASE);
		__atomic_store_n(&fHdr->ka.enable, UMGPU_KA_ENABLE, __ATOMIC_RELEASE);
	}
	IOLog("UMGPU: kernel answers %s (host caps %s async, umgpu_ka=%u)\n", fAsync ? "async, by tag" : "in order",
	    (fHdr->caps & UMGPU_CAP_KRING_ASYNC) ? "with" : "without", kaArg);
	/* the host part of the window (device shm, UM_DEV_SHM_GPU) follows the kernel allocator's range directly, at most
	   1 GiB (P-G8); um_pa_is_gpumem covers the kernel range only */
	uint64_t wbase = 0, wsize = 0;
	gGpuWindow = um_gpumem_alloc && um_gpumem_free && um_gpumem_window && um_gpumem_window(&wbase, &wsize) && wsize &&
	    fInfo.shm_pa >= wbase && fInfo.shm_pa - wbase < wsize + (1ULL << 30);
	gWinBase = wbase;
	gWinSize = wsize;
	IOLog("UMGPU: gpu0 shm at pa %#llx, GPU window [%#llx, +%#llx); AllocMemory from %s\n",
	    (unsigned long long)fInfo.shm_pa, (unsigned long long)wbase, (unsigned long long)wsize,
	    gGpuWindow ? "the GPU window" : "guest RAM");
	fLock = IOLockAlloc();
	fKLock = IOLockAlloc();
	fLateCall = thread_call_allocate(&UMGPUAccelerator::lateCall, this);
	fWL = IOWorkLoop::workLoop();
	fIES = fWL ? IOInterruptEventSource::interruptEventSource(this,
	    OSMemberFunctionCast(IOInterruptEventSource::Action, this, &UMGPUAccelerator::handleIrq)) : NULL;
	if (!fLock || !fKLock || !fLateCall || !fIES || fWL->addEventSource(fIES) != kIOReturnSuccess ||
	    um_irq_register(fInfo.irq_line, &UMGPUAccelerator::hostIrq, this) != 0) {
		stop(provider);
		return false;
	}

	/* Metal device discovery (research/metal-on-vulkan.md §2): plugin bundle + class read by IOGPUMetalDevice */
	setProperty("MetalPluginName", "UMMetal");
	setProperty("MetalPluginClassName", "UMMetalDevice");
	setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
	setProperty("IOUserClientClass", "UMGPUUserClient");
	char model[sizeof(fHdr->device_name)];
	for (size_t i = 0; i < sizeof(model); i++) {
		model[i] = fHdr->device_name[i]; /* volatile array would bind setProperty(const char *, bool) */
	}
	model[sizeof(model) - 1] = 0;
	setProperty("model", model);
	setProperty("VendorID", (unsigned long long)fHdr->vk_vendor_id, 32);
	setProperty("DeviceID", (unsigned long long)fHdr->vk_device_id, 32);
	setProperty("VRAM,totalMB", (unsigned long long)(fHdr->device_local_bytes >> 20), 32);
	setProperty("xnu-um,caps", (unsigned long long)fHdr->caps, 64);
	setProperty("Removable", kOSBooleanFalse);   /* MTLIOAccelService reads it (drivers/UMMetal/DESIGN.md 1.5) */
	registerService();
	/* display association: IOKit's IOAccelFindAccelerator() and CoreDisplay read the framebuffer's IOAccelTypes
	   (registry path of the accelerator) and IOAccelIndex. Covers framebuffers published before and after us. */
	fFbNotifier = addMatchingNotification(gIOFirstPublishNotification, serviceMatching("UMFramebuffer"),
	    &UMGPUAccelerator::fbPublished, this, NULL, 0);
	/* the IOSurface memory region (IOSURFACE_WINDOW.md): asynchronous, because IOSurfaceRoot matches on the same
	   IOResources thread that runs this start (waiting here would deadlock, DISPLAYPIPE.md section 12 boot74) */
	if (gGpuWindow) {
		fSurfaceRootNotifier = addMatchingNotification(gIOFirstPublishNotification, serviceMatching("IOSurfaceRoot"),
		    &UMGPUAccelerator::surfaceRootPublished, this, NULL, 0);
	}
	uint64_t up, upns;
	clock_get_uptime(&up);
	absolutetime_to_nanoseconds(up, &upns);
	IOLog("UMGPU: started at uptime %llu ms\n", (unsigned long long)(upns / 1000000));
	IOLog("UMGPU: gpu0 \"%s\" vk %u.%u caps %#llx, %u slots x %u bytes, irq %u\n", fHdr->device_name,
	    fHdr->vk_api_version >> 22, (fHdr->vk_api_version >> 12) & 0x3ff, (unsigned long long)fHdr->caps,
	    fHdr->nslots, fHdr->slot_size, fInfo.irq_line);
	return true;
}

bool
UMGPUAccelerator::fbPublished(void *target, void *ref, IOService *fb, IONotifier *n)
{
	(void)ref;
	(void)n;
	/* IOAccelDisplayPipe::init publishes the pipe accelerator's path and index on
	   framebuffers under this nub. A late gpu0 publication must not replace them. */
	IOService *provider = fb->getProvider();
	if (provider && provider->metaCast("UMDisplayDevice")) {
		return true;
	}
	UMGPUAccelerator *self = (UMGPUAccelerator *)target;
	char path[256];
	int len = sizeof(path);
	if (self->getPath(path, &len, gIOServicePlane)) {
		fb->setProperty("IOAccelTypes", path);   /* kIOAccelTypesKey */
		fb->setProperty("IOAccelIndex", 0ULL, 32); /* kIOAccelIndexKey: one display pipe per framebuffer */
		IOLog("UMGPU: %s IOAccelTypes = %s\n", fb->getName(), path);
	}
	return true;
}

void
UMGPUAccelerator::stop(IOService *provider)
{
	if (fFbNotifier) {
		fFbNotifier->remove();
		fFbNotifier = NULL;
	}
	if (fSurfaceRootNotifier) {
		fSurfaceRootNotifier->remove();
		fSurfaceRootNotifier = NULL;
	}
	surfaceRegionRemove(fSurfaceRegion);   /* surfaces still in it keep their chunks until they are freed */
	fSurfaceRegion = NULL;
	if (fOpen) {
		um_irq_unregister(fInfo.irq_line);
		um_ops->dev_close(fInfo.dev_id);
		fOpen = false;
	}
	if (fIES) {
		fWL->removeEventSource(fIES);
		fIES->release();
		fIES = NULL;
	}
	OSSafeReleaseNULL(fWL);
	if (fLateCall) {   /* only a failed start gets here: no record was ever sent */
		thread_call_cancel(fLateCall);
		thread_call_free(fLateCall);
		fLateCall = NULL;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	if (fKLock) {
		IOLockFree(fKLock);
		fKLock = NULL;
	}
	super::stop(provider);
}

/* interrupt context */
void
UMGPUAccelerator::hostIrq(void *refcon, uint32_t line)
{
	(void)line;
	UMGPUAccelerator *self = (UMGPUAccelerator *)refcon;
	uint64_t bits = __atomic_exchange_n(&self->fHdr->irq_slots, 0, __ATOMIC_ACQ_REL);
	__atomic_fetch_or(&self->fPending, bits, __ATOMIC_ACQ_REL);
	self->fIES->interruptOccurred(NULL, NULL, 0);
}

/* work loop: wake every waiter (they re-check their own condition); the host interrupts after every kernel-ring batch */
void
UMGPUAccelerator::handleIrq(IOInterruptEventSource *src, int count)
{
	(void)src;
	(void)count;
	(void)__atomic_exchange_n(&fPending, 0, __ATOMIC_ACQ_REL);
	IOLockLock(fLock);
	if (fAsync) {
		drainLocked();   /* irq bit 63 follows answers; late ones are marked here, lateWork (below) finishes them */
	}
	IOLockWakeup(fLock, (event_t)&fPending, false);
	bool late = fLate != NULL;
	IOLockUnlock(fLock);
	if (late) {
		thread_call_enter(fLateCall);   /* it blocks: not on this work loop */
	}
}

/* Parked slots: a K_SLOT_OPEN or K_SLOT_CLOSE that timed out is still in the FIFO kernel ring, so the host may act on
   it later; the number is reused only after its answer (lateWork). kernelSubmit keeps at most one record unanswered, but
   closes that could not be queued meanwhile park their slots too. kMaxParkedSlots: from there on new clients are
   refused at once, before any record, until the host catches up. */
#define kMaxParkedSlots 2
#define kMaxParkedSlotsAsync 4   /* async: slots are parked by a timed-out open/close or a close held back (kMaxClosesOut) */
int
UMGPUAccelerator::allocSlot(void)
{
	static uint64_t logNext;
	int slot = -1;
	uint32_t parked = 0;
	const uint32_t maxParked = fAsync ? kMaxParkedSlotsAsync : kMaxParkedSlots;
	IOLockLock(fLock);
	parked = (uint32_t)__builtin_popcountll(fSlotsParked);
	for (uint32_t i = 0; parked < maxParked && i < fHdr->nslots; i++) {
		if (!(fSlotsUsed & (1ull << i))) {
			fSlotsUsed |= 1ull << i;
			slot = (int)i;
			break;
		}
	}
	IOLockUnlock(fLock);
	if (parked >= maxParked && logAllowed(&logNext)) {
		IOLog("UMGPU: %u slots wait for a late host answer: no new GPU clients until it catches up (%llu slot "
		    "timeouts so far)\n", parked, (unsigned long long)cnt(kCntSlotTimeouts));
	}
	return slot;
}

void
UMGPUAccelerator::freeSlot(int slot)
{
	IOLockLock(fLock);
	fSlotsUsed &= ~(1ull << slot);
	IOLockUnlock(fLock);
}

void
UMGPUAccelerator::parkSlot(int slot, const char *what, bool sent)
{
	static uint64_t logNext;
	IOLockLock(fLock);
	fSlotsParked |= 1ull << slot;   /* stays in fSlotsUsed */
	IOLockUnlock(fLock);
	cntAdd(kCntSlotsParked, 1);
	cntAdd(sent ? kCntSlotTimeouts : kCntKaDeferred, 1);   /* held back: both modes */
	if (logAllowed(&logNext)) {
		uint64_t up, ns;   /* the time lets latecheck match the line with the host's late answer */
		clock_get_uptime(&up);
		absolutetime_to_nanoseconds(up, &ns);
		if (sent) {
			IOLog("UMGPU: slot %d %s not answered in time at %llu.%03llu s: the number is reused only after the host "
			    "answers it (%llu parked now, %llu slot timeouts so far)\n", slot, what,
			    (unsigned long long)(ns / NSEC_PER_SEC), (unsigned long long)(ns % NSEC_PER_SEC / 1000000),
			    (unsigned long long)cnt(kCntSlotsParked), (unsigned long long)cnt(kCntSlotTimeouts));
		} else {
			/* never sent: the host was not asked. lateWork sends it when an answer frees room */
			IOLog("UMGPU: slot %d %s held back at %llu.%03llu s: not sent, no room; sent once an answer frees room "
			    "(%llu parked now, %llu held back so far)\n", slot, what,
			    (unsigned long long)(ns / NSEC_PER_SEC), (unsigned long long)(ns % NSEC_PER_SEC / 1000000),
			    (unsigned long long)cnt(kCntSlotsParked), (unsigned long long)cnt(kCntKaDeferred));
		}
	}
}

/* fKLock held: record the answer of the timed-out record, if it came. At most one is unanswered and nothing was submitted
   after it, so kring_status is its own */
void
UMGPUAccelerator::harvestLocked(void)
{
	if (fAsync) {   /* answers by tag: drainLocked marks late records answered; the caller (lateWork) looks at them */
		IOLockLock(fLock);
		drainLocked();
		IOLockUnlock(fLock);
		return;
	}
	bool kick = false;
	IOLockLock(fLock);
	for (UMGPULate *l = fLate; l; l = l->next) {
		if (l->queued && !l->answered && (int32_t)(__atomic_load_n(&fHdr->kring_done, __ATOMIC_ACQUIRE) - l->seq) >= 0) {
			l->result = __atomic_load_n(&fHdr->kring_status, __ATOMIC_ACQUIRE) ? kIOReturnError : kIOReturnSuccess;
			l->answered = true;
			kick = true;
		}
	}
	IOLockUnlock(fLock);
	if (kick) {
		thread_call_enter(fLateCall);
	}
}

void
UMGPUAccelerator::attachLate(UMGPULate *l, int kind)
{
	IOLockLock(fLock);
	l->kind = kind;
	if (!l->queued) {   /* a queued one is in the list since kernelSubmit */
		l->next = fLate;
		fLate = l;
	}
	IOLockUnlock(fLock);
	thread_call_enter(fLateCall);   /* the answer (or a free ring) may have come before it was attached */
}

IOReturn
UMGPUAccelerator::submitClose(int slot, UMGPULate **late)
{
	struct umgpu_k_slot_close r;
	bzero(&r, sizeof(r));
	r.h.op = UMGPU_OP_K_SLOT_CLOSE;
	r.h.size = sizeof(r);
	r.slot = (uint32_t)slot;
	return kernelSubmit(&r, sizeof(r), late);
}

/* ---- Async kernel answers (prom24, dev_gpu.h umgpu_ka_area)
   Ordering and limits (also in drivers/UMGPU/DESIGN.md, "Kernel ring: ordering and answers"):
   - fKLock covers only the ring write, so records reach the ring in fKLock order. The host keeps that order within a
     slot and answers slots independently; a client's own records are already serialised by its fImportLock.
   - a request entry (fReq) and its tag stay taken from the write until the host's answer is consumed (drainLocked),
     also when the submitter stopped waiting after 5 s: a tag is never reused while unanswered.
   - at most UMGPU_KA_ANSWERS records unanswered in all (the host's answer ring never overflows), UMGPU_KA_SLOT_QUEUE per
     slot (the host's per-slot queue), kMaxClosesOut closes. A record over a limit waits for room (10 ms steps, a
     drain each round, up to 5 s) while the records holding the limit are only busy. It is refused at once
     (kIOReturnNotResponding, nothing sent) only when the block comes from late records (lateBlockedLocked) or after
     the 5 s. A close refused that way is never lost: clientClose parks the slot (attachLate, not queued, "held back")
     and lateWork sends the close when an answer frees room; the program's exit goes on. A release lateWork sends
     waits the same way. A client's own ReleaseMemory refused that way fails as before (the import stays, and its slot
     close frees it).
   - a slot with a request whose submitter gave up takes no new import, and at most kMaxLateImports imports are wired
     for a late answer at a time: that bounds what a stuck host keeps wired.
   - answers are untrusted: head is read once per drain and must be within UMGPU_KA_ANSWERS of the tail, a tag must
     name a taken, unanswered entry. Anything else is counted (kCntKaBadAnswers) and ignored, never written through. */
#define kMaxClosesOut 4
#define kMaxLateImports 2

bool
UMGPUAccelerator::roomLocked(uint32_t slot, uint32_t op) const
{
	if (fReqUsed >= UMGPU_KA_ANSWERS || slot >= UMGPU_MAX_SLOTS || fSlotOut[slot] >= UMGPU_KA_SLOT_QUEUE) {
		return false;
	}
	if (op == UMGPU_OP_K_SLOT_CLOSE) {
		return fClosesOut < kMaxClosesOut;
	}
	if (op == UMGPU_OP_K_MEMORY_IMPORT) {
		return fSlotLate[slot] == 0 && fLateImports < kMaxLateImports;
	}
	return true;
}

/* fLock held, !roomLocked(slot, op): true when waiting cannot help soon, because the limit is held by records whose
   submitter gave up (late: the host is behind on them) or answers are no longer read */
bool
UMGPUAccelerator::lateBlockedLocked(uint32_t slot, uint32_t op) const
{
	if (fKaBadHead || slot >= UMGPU_MAX_SLOTS) {
		return true;
	}
	if (op == UMGPU_OP_K_MEMORY_IMPORT && (fSlotLate[slot] != 0 || fLateImports >= kMaxLateImports)) {
		return true;
	}
	if (fReqUsed >= UMGPU_KA_ANSWERS && fLateReqs >= fReqUsed) {
		return true;
	}
	if (fSlotOut[slot] >= UMGPU_KA_SLOT_QUEUE && fSlotLate[slot] >= fSlotOut[slot]) {
		return true;
	}
	return op == UMGPU_OP_K_SLOT_CLOSE && fClosesOut >= kMaxClosesOut && fLateCloses >= fClosesOut;
}

void
UMGPUAccelerator::reqFreeLocked(KReq *q)
{
	if (q->late) {
		fSlotLate[q->slot]--;
		fLateReqs--;
		if (q->op == UMGPU_OP_K_MEMORY_IMPORT) {
			fLateImports--;
		}
		if (q->op == UMGPU_OP_K_SLOT_CLOSE) {
			fLateCloses--;
		}
	}
	if (q->op == UMGPU_OP_K_SLOT_CLOSE) {
		fClosesOut--;
	}
	fSlotOut[q->slot]--;
	fReqUsed--;
	q->used = q->answered = false;
	q->late = NULL;
	IOLockWakeup(fLock, (event_t)&fPending, false);   /* submitters waiting for room see it now, not at their next step */
}

/* fLock held: consume the host's answers */
void
UMGPUAccelerator::drainLocked(void)
{
	static uint64_t logNext;
	if (fKaBadHead) {
		return;
	}
	const uint32_t head = __atomic_load_n(&fHdr->ka.head, __ATOMIC_ACQUIRE);
	if (head - fKaTail > UMGPU_KA_ANSWERS) {
		/* not a ring position: read nothing from now on. Every waiter times out and every late record stays (slots
		   parked, pages wired): nothing is reused on an answer that cannot be trusted */
		fKaBadHead = true;
		cntAdd(kCntKaBadAnswers, 1);
		IOLog("UMGPU: host answer head %u is %u past tail %u (ring of %u): async answers are no longer read\n", head,
		    head - fKaTail, fKaTail, UMGPU_KA_ANSWERS);
		return;
	}
	for (; fKaTail != head; fKaTail++) {
		const volatile struct umgpu_ka_answer *a = &fHdr->ka.ans[fKaTail % UMGPU_KA_ANSWERS];
		const uint32_t tag = a->tag;
		const int32_t status = a->status;
		const uint32_t i = (tag & 0x1f) - 1;
		KReq *q = i < UMGPU_KA_ANSWERS ? &fReq[i] : NULL;
		if (tag == 0 || tag > 0xffff || !q || !q->used || q->answered || q->tag != tag) {
			cntAdd(kCntKaBadAnswers, 1);
			if (logAllowed(&logNext)) {
				IOLog("UMGPU: host answer with tag %#x (status %d) names no open request: ignored (%llu so far)\n", tag,
				    status, (unsigned long long)cnt(kCntKaBadAnswers));
			}
			continue;
		}
		cntAdd(kCntKaAnswers, 1);
		const IOReturn r = status ? kIOReturnError : kIOReturnSuccess;
		if (q->late) {
			q->late->result = r;
			q->late->answered = true;   /* lateWork finishes it (handleIrq / harvest callers kick it) */
			reqFreeLocked(q);
		} else {
			q->result = r;
			q->answered = true;         /* its submitter frees the entry */
		}
	}
	__atomic_store_n(&fHdr->ka.tail, fKaTail, __ATOMIC_RELEASE);
}

IOReturn
UMGPUAccelerator::kernelSubmitAsync(const void *rec, uint32_t size, UMGPULate **late)
{
	/* the caller's own buffer: the tag goes into its header */
	struct umgpu_rec_hdr *h = (struct umgpu_rec_hdr *)(uintptr_t)rec;
	const uint32_t op = h->op;
	const uint32_t slot = size >= sizeof(struct umgpu_k_slot_close) ? ((const struct umgpu_k_slot_close *)rec)->slot :
	    UMGPU_MAX_SLOTS;
	*late = NULL;
	if (slot >= fHdr->nslots) {
		return kIOReturnBadArgument;
	}
	uint64_t t0, t1, t2;
	clock_get_uptime(&t0);
	UMGPULate *l = (UMGPULate *)IOMallocZero(sizeof(*l));   /* small and may block: taken before fLock, mostly unused */
	uint64_t deadline;
	clock_interval_to_deadline(5, kSecondScale, &deadline);   /* the wait for room */
	IOLockLock(fLock);
	bool room;
	for (;;) {
		drainLocked();
		room = roomLocked(slot, op);
		if (room || lateBlockedLocked(slot, op)) {
			break;
		}
		uint64_t now, step;
		clock_get_uptime(&now);
		if (now > deadline) {
			break;
		}
		/* only busy records hold the limit: their answers free room (reqFreeLocked wakes &fPending) */
		clock_interval_to_deadline(10, kMillisecondScale, &step);
		IOLockSleepDeadline(fLock, (event_t)&fPending, step, THREAD_UNINT);
	}
	if (!room) {
		const bool lateKick = fLate != NULL;
		IOLockUnlock(fLock);
		IOFree(l, sizeof(*l));
		if (lateKick) {
			thread_call_enter(fLateCall);
		}
		cntAdd(kCntKringRefused, 1);   /* a close: clientClose parks it ("held back", ka_deferred); lateWork sends it */
		clock_get_uptime(&t2);
		waitNote(op, t0, 0, t2);
		return kIOReturnNotResponding;
	}
	uint32_t i = 0;
	while (fReq[i].used) {   /* fReqUsed < UMGPU_KA_ANSWERS: one is free */
		i++;
	}
	KReq *q = &fReq[i];
	q->used = true;
	q->answered = false;
	q->late = NULL;
	q->slot = slot;
	q->op = op;
	q->tag = ((fTagGen++ & 0x7ff) << 5) | (i + 1);
	fReqUsed++;
	fSlotOut[slot]++;
	if (op == UMGPU_OP_K_SLOT_CLOSE) {
		fClosesOut++;
	}
	h->flags = (uint16_t)q->tag;
	IOLockUnlock(fLock);   /* entry taken in the fLock section that saw the room */

	IOReturn ret = kIOReturnSuccess;
	clock_interval_to_deadline(5, kSecondScale, &deadline);   /* the ring write */
	IOLockLock(fKLock);
	uint32_t head = fKRing.hdr->head;
	int w;
	while ((w = umgpu_ring_write(&fKRing, &head, rec, size)) == 0) {
		/* ring full: the host drains it on the doorbell (it always has answer room: fReqUsed bounds the records) */
		um_ops->dev_notify(fInfo.dev_id, UMGPU_QUEUE_KERNEL);
		uint64_t now;
		clock_get_uptime(&now);
		if (now > deadline) {
			ret = kIOReturnNotResponding;   /* never queued: the host cannot act on it later */
			break;
		}
		IOSleep(1);
	}
	if (w > 0) {
		umgpu_ring_publish(&fKRing, head);
		++fKSent;
		um_ops->dev_notify(fInfo.dev_id, UMGPU_QUEUE_KERNEL);
	} else if (w < 0) {
		ret = kIOReturnNoSpace;
	}
	IOLockUnlock(fKLock);
	clock_get_uptime(&t1);
	if (w <= 0) {
		waitNote(op, t0, 0, t1);
		IOLockLock(fLock);
		reqFreeLocked(q);
		const bool lateKick = fLate != NULL;   /* the freed room may be what a held-back close waits for */
		IOLockUnlock(fLock);
		IOFree(l, sizeof(*l));
		if (lateKick) {
			thread_call_enter(fLateCall);
		}
		return ret;
	}

	clock_interval_to_deadline(5, kSecondScale, &deadline);   /* the answer gets its own 5 s */
	bool kick = false;
	IOLockLock(fLock);
	for (;;) {
		drainLocked();
		if (q->answered) {
			ret = q->result;
			reqFreeLocked(q);
			break;
		}
		uint64_t now, step;
		clock_get_uptime(&now);
		if (now > deadline) {
			ret = kIOReturnTimeout;
			l->queued = true;
			l->slot = (int)slot;
			q->late = l;
			fSlotLate[slot]++;
			fLateReqs++;
			if (op == UMGPU_OP_K_MEMORY_IMPORT) {
				fLateImports++;
			}
			if (op == UMGPU_OP_K_SLOT_CLOSE) {
				fLateCloses++;
			}
			l->next = fLate;
			fLate = l;
			*late = l;
			break;
		}
		clock_interval_to_deadline(10, kMillisecondScale, &step);   /* bounded sleep: no lost-wakeup window */
		IOLockSleepDeadline(fLock, (event_t)&fPending, step, THREAD_UNINT);
	}
	/* room may have freed, or a drain here marked a late record answered: lateWork looks (held-back closes, releases) */
	kick = fLate != NULL;
	IOLockUnlock(fLock);
	clock_get_uptime(&t2);
	waitNote(op, t0, t1, t2);
	if (!*late) {
		IOFree(l, sizeof(*l));
	}
	if (kick) {
		thread_call_enter(fLateCall);
	}
	return ret;
}

IOReturn
UMGPUAccelerator::kernelSubmit(const void *rec, uint32_t size, UMGPULate **late)
{
	if (fAsync) {
		return kernelSubmitAsync(rec, size, late);
	}
	IOReturn ret = kIOReturnSuccess;
	*late = NULL;
	const uint32_t rop = ((const struct umgpu_rec_hdr *)rec)->op;
	uint64_t t0, t1, t2;
	clock_get_uptime(&t0);
	IOLockLock(fKLock);
	uint64_t deadline;
	clock_interval_to_deadline(5, kSecondScale, &deadline);
	/* At most one unanswered record in the ring: the host writes kring_status only on error and never clears it, so
	   a late error of an earlier (timed-out) record would read as this record's, and a failed-looking import would
	   free pages the host has imported. Opens and imports are refused at once while one is unanswered (never
	   queued, nothing to keep); closes and releases wait for it until the deadline. */
	if ((int32_t)(__atomic_load_n(&fHdr->kring_done, __ATOMIC_ACQUIRE) - fKSent) < 0) {
		const uint32_t op = ((const struct umgpu_rec_hdr *)rec)->op;
		bool answered = false;
		if (op == UMGPU_OP_K_SLOT_CLOSE || op == UMGPU_OP_K_MEMORY_RELEASE) {
			IOLockLock(fLock);
			for (;;) {
				if ((int32_t)(__atomic_load_n(&fHdr->kring_done, __ATOMIC_ACQUIRE) - fKSent) >= 0) {
					answered = true;
					break;
				}
				uint64_t now, step;
				clock_get_uptime(&now);
				if (now > deadline) {
					break;
				}
				clock_interval_to_deadline(10, kMillisecondScale, &step);
				IOLockSleepDeadline(fLock, (event_t)&fPending, step, THREAD_UNINT);
			}
			IOLockUnlock(fLock);
		}
		if (!answered) {
			cntAdd(kCntKringRefused, 1);
			IOLockUnlock(fKLock);
			clock_get_uptime(&t2);
			waitNote(rop, t0, 0, t2);
			return kIOReturnNotResponding;
		}
	}
	harvestLocked();   /* before kring_status is cleared below */
	uint32_t head = fKRing.hdr->head;
	int w;
	while ((w = umgpu_ring_write(&fKRing, &head, rec, size)) == 0) {
		/* ring full: the host drains it on the doorbell */
		um_ops->dev_notify(fInfo.dev_id, UMGPU_QUEUE_KERNEL);
		uint64_t now;
		clock_get_uptime(&now);
		if (now > deadline) {
			IOLockUnlock(fKLock);
			waitNote(rop, t0, 0, now);   /* never written: room wait only, as in the async path */
			return kIOReturnNotResponding;   /* never queued: the host cannot act on it later */
		}
		IOSleep(1);
	}
	if (w < 0) {
		IOLockUnlock(fKLock);
		clock_get_uptime(&t2);
		waitNote(rop, t0, 0, t2);
		return kIOReturnNoSpace;
	}
	__atomic_store_n(&fHdr->kring_status, 0, __ATOMIC_RELEASE);
	umgpu_ring_publish(&fKRing, head);
	uint32_t seq = ++fKSent;
	um_ops->dev_notify(fInfo.dev_id, UMGPU_QUEUE_KERNEL);
	clock_get_uptime(&t1);
	clock_interval_to_deadline(5, kSecondScale, &deadline);   /* the answer gets its own 5 s, however long the queueing took */
	IOLockLock(fLock);
	while ((int32_t)(__atomic_load_n(&fHdr->kring_done, __ATOMIC_ACQUIRE) - seq) < 0) {
		uint64_t now;
		clock_get_uptime(&now);
		if (now > deadline) {
			ret = kIOReturnTimeout;
			break;
		}
		uint64_t step;
		clock_interval_to_deadline(10, kMillisecondScale, &step);  /* bounded sleep: no lost-wakeup window */
		IOLockSleepDeadline(fLock, (event_t)&fPending, step, THREAD_UNINT);
	}
	IOLockUnlock(fLock);
	if (ret == kIOReturnSuccess && __atomic_load_n(&fHdr->kring_status, __ATOMIC_ACQUIRE) != 0) {
		ret = kIOReturnError;
	}
	if (ret == kIOReturnTimeout) {
		UMGPULate *l = (UMGPULate *)IOMallocZero(sizeof(*l));   /* small and may block: does not fail */
		l->queued = true;
		l->seq = seq;
		IOLockLock(fLock);
		l->next = fLate;
		fLate = l;
		IOLockUnlock(fLock);
		*late = l;
	}
	IOLockUnlock(fKLock);
	clock_get_uptime(&t2);
	waitNote(rop, t0, t1, t2);
	return ret;
}

IOReturn
UMGPUAccelerator::waitTimeline(uint32_t slot, uint32_t index, uint64_t value, uint64_t timeout_ns)
{
	if (index >= UMGPU_FENCE_COUNT) {
		return kIOReturnBadArgument;
	}
	volatile struct umgpu_slot_status *st = slotStatus(slot);
	uint64_t deadline;
	nanoseconds_to_absolutetime(timeout_ns, &deadline);
	uint64_t now;
	clock_get_uptime(&now);
	deadline += now;
	IOReturn ret = kIOReturnSuccess;
	/* dev_gpu.h 1.1: the host interrupts this slot only while a waiter is registered (increment, then re-read) */
	__atomic_fetch_add(&st->waiters, 1, __ATOMIC_SEQ_CST);
	IOLockLock(fLock);
	while (__atomic_load_n(&st->timeline[index], __ATOMIC_SEQ_CST) < value) {
		if (st->error || fHdr->device_lost) {
			ret = kIOReturnIOError;
			break;
		}
		clock_get_uptime(&now);
		if (now >= deadline) {
			ret = kIOReturnTimeout;
			break;
		}
		uint64_t step;
		clock_interval_to_deadline(10, kMillisecondScale, &step);
		if (step > deadline) {
			step = deadline;
		}
		if (IOLockSleepDeadline(fLock, (event_t)&fPending, step, THREAD_ABORTSAFE) == THREAD_INTERRUPTED) {
			ret = kIOReturnAborted;
			break;
		}
	}
	IOLockUnlock(fLock);
	__atomic_fetch_sub(&st->waiters, 1, __ATOMIC_SEQ_CST);
	return ret;
}

/*
 * IOSurface.kext (com.apple.iokit.IOSurface, boot KC; OSBundleLibraries): only the non-virtual members we call, by
 * their KC symbols. Static read of the x86_64 code: IOSurfaceRoot::lookupSurface(id, task) takes the surface with
 * tryRetain (the caller releases it) or returns NULL; IOSurface::getMemoryDescriptor() const returns a member (not
 * retained).
 */
class IOSurface : public OSObject
{
public:
	IOMemoryDescriptor *getMemoryDescriptor(void) const;
	uint64_t getAllocSize(void) const;   /* returns the member at +0x90 */
};
class IOSurfaceRoot : public IOService
{
public:
	IOSurface *lookupSurface(uint32_t surface_id, task_t task);
	void addMemoryRegion(IOSurfaceMemoryRegion *region);      /* keyed by the region's name (its init dictionary) */
	void removeMemoryRegion(IOSurfaceMemoryRegion *region);
};

/*
 * "UMGPUWindow": an IOSurface memory region in the GPU window (host/backends/gpu/IOSURFACE_WINDOW.md). A surface is
 * allocated here only if its creation properties hold IOSurfaceMemoryRegion = "UMGPUWindow" and IOSurfaceName
 * "QuartzCore" or "CA Framebuffer" (IOSurface::parse_properties gates the region loop on that name). Then an MTL
 * slot imports it zero-copy (mdInWindow): no bounded copy, no SyncIOSurface. Everything else is unchanged.
 * Static read of IOSurface.kext (boot KC, IOSurfaceDeviceMemoryRegion is Apple's own subclass of the same hook):
 * IOSurface::allocate() asks each named region's getCacheMode() and then allocateSurfaceBuffer(sf). On true it
 * takes region->getMemoryDescriptor() (not retained) and gives the surface the sub-range [sf+0x88, +round_page(
 * getAllocSize())]. No exported setter exists for that offset (+0x88, next to the alloc size at +0x90 that
 * getAllocSize returns), so this region writes it as IOSurfaceDeviceMemoryRegion does, after checking that it is
 * still 0. deallocateSurfaceBuffer(sf) comes from IOSurface::deallocate. The region's descriptor is the whole window
 * range; each surface gets its own 2 MiB-aligned run from um_gpumem_alloc (fresh window pages read zero).
 */
class UMGPUSurfaceRegion : public IOSurfaceMemoryRegion
{
	OSDeclareDefaultStructors(UMGPUSurfaceRegion)

public:
	static UMGPUSurfaceRegion *withRoot(IOSurfaceRoot *root);
	static UMGPUSurfaceRegion *balanceWithRoot(IOSurfaceRoot *root);   /* unlisted name, never allocates */
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual iaf2_ret_t allocateSurfaceBuffer(IOSurface *sf) APPLE_KEXT_OVERRIDE;   /* bool */
	virtual iaf2_ret_t deallocateSurfaceBuffer(IOSurface *sf) APPLE_KEXT_OVERRIDE; /* void */
	virtual iaf2_ret_t getMemoryDescriptor(void) APPLE_KEXT_OVERRIDE;              /* IOMemoryDescriptor *, not retained */
	virtual iaf2_ret_t getRegionPhysicalAddress(void) APPLE_KEXT_OVERRIDE;
	virtual iaf2_ret_t getRegionSize(void) APPLE_KEXT_OVERRIDE;
	IOSurfaceRoot *root(void) const { return fRoot; }

private:
	static UMGPUSurfaceRegion *make(IOSurfaceRoot *root, const char *name, bool window);
	enum { kMaxRecs = 1024, kSfOffset = 0x88, kSfAllocSize = 0x90 };
	static const uint64_t kMinBytes = 1ULL << 20;   /* smaller surfaces would waste most of a 2 MiB run */
	struct Rec {
		IOSurface *sf;
		uint64_t pa, len;
	};
	IOSurfaceRoot *fRoot;
	IOMemoryDescriptor *fMD;
	IOLock *fRLock;
	Rec *fRecs;
	uint32_t fNRecs;
	bool fLayoutWarned;
};

#undef super
#define super IOSurfaceMemoryRegion
OSDefineMetaClassAndStructors(UMGPUSurfaceRegion, IOSurfaceMemoryRegion)

UMGPUSurfaceRegion *
UMGPUSurfaceRegion::withRoot(IOSurfaceRoot *root)
{
	return make(root, "UMGPUWindow", true);
}

UMGPUSurfaceRegion *
UMGPUSurfaceRegion::balanceWithRoot(IOSurfaceRoot *root)
{
	return make(root, "UMGPUWindow.balance", false);
}

UMGPUSurfaceRegion *
UMGPUSurfaceRegion::make(IOSurfaceRoot *root, const char *rname, bool window)
{
	UMGPUSurfaceRegion *r = OSTypeAlloc(UMGPUSurfaceRegion);
	OSDictionary *d = OSDictionary::withCapacity(1);
	OSString *name = OSString::withCString(rname);
	bool ok = r && d && name && d->setObject("IOSurfaceMemoryRegion", name) && r->init(root, d);
	OSSafeReleaseNULL(name);
	OSSafeReleaseNULL(d);
	if (ok) {
		r->fRoot = root;
		root->retain();
	}
	if (ok && window) {
		r->fRLock = IOLockAlloc();
		r->fRecs = (Rec *)IOMallocZeroData(kMaxRecs * sizeof(Rec));
		r->fMD = IOMemoryDescriptor::withPhysicalAddress(gWinBase, gWinSize, kIODirectionInOut);
		ok = r->fRLock && r->fRecs && r->fMD && r->fMD->prepare() == kIOReturnSuccess;
		if (!ok) {
			OSSafeReleaseNULL(r->fMD);   /* not prepared */
		}
	}
	if (!ok) {
		OSSafeReleaseNULL(r);
	}
	return r;
}

void
UMGPUSurfaceRegion::free(void)
{
	if (fMD) {
		fMD->complete();
		fMD->release();
	}
	if (fRecs) {
		IOFreeData(fRecs, kMaxRecs * sizeof(Rec));   /* all surfaces are gone: they hold the region */
	}
	if (fRLock) {
		IOLockFree(fRLock);
	}
	OSSafeReleaseNULL(fRoot);
	super::free();
}

iaf2_ret_t
UMGPUSurfaceRegion::allocateSurfaceBuffer(IOSurface *sf)
{
	uint64_t size = sf ? sf->getAllocSize() : 0;
	if (!fMD) {
		return false;   /* the balance region */
	}
	if (size < kMinBytes) {
		cntAdd(kCntRegionRefused, 1);
		return false;   /* IOSurface falls back to its wired pool in guest RAM */
	}
	volatile uint64_t *off = (volatile uint64_t *)((uintptr_t)sf + kSfOffset);
	if (*off != 0 || *(volatile uint64_t *)((uintptr_t)sf + kSfAllocSize) != size) {
		if (!fLayoutWarned) {
			fLayoutWarned = true;
			IOLog("UMGPU: UMGPUWindow: IOSurface layout differs from the one read (offset %#llx), region unused\n",
			    (unsigned long long)*off);
		}
		cntAdd(kCntRegionRefused, 1);
		return false;
	}
	uint64_t len = (size + kUMGPUAllocChunk - 1) & ~(uint64_t)(kUMGPUAllocChunk - 1);
	uint64_t pa = 0;
	IOLockLock(fRLock);
	uint32_t i = 0;
	while (i < fNRecs && fRecs[i].sf) {
		i++;
	}
	bool ok = i < kMaxRecs && um_gpumem_alloc(len, kUMGPUAllocChunk, &pa) == KERN_SUCCESS && pa >= gWinBase &&
	    pa - gWinBase + len <= gWinSize;
	if (ok) {
		fRecs[i].sf = sf;
		fRecs[i].pa = pa;
		fRecs[i].len = len;
		if (i == fNRecs) {
			fNRecs++;
		}
		*off = pa - gWinBase;
	} else if (pa) {
		um_gpumem_free(pa, len);
	}
	IOLockUnlock(fRLock);
	if (!ok) {
		cntAdd(kCntRegionRefused, 1);   /* window full: guest RAM, as before */
		return false;
	}
	cntAdd(kCntRegionSurfaces, 1);
	cntAdd(kCntRegionHeldBytes, (int64_t)len);
	static uint32_t logged;
	if (logged < 8) {
		logged++;
		IOLog("UMGPU: UMGPUWindow: surface %llu B at window pa %#llx (+%#llx B)\n", (unsigned long long)size,
		    (unsigned long long)pa, (unsigned long long)len);
	}
	return true;
}

iaf2_ret_t
UMGPUSurfaceRegion::deallocateSurfaceBuffer(IOSurface *sf)
{
	uint64_t pa = 0, len = 0;
	if (!fMD) {
		return 0;
	}
	IOLockLock(fRLock);
	for (uint32_t i = 0; i < fNRecs; i++) {
		if (fRecs[i].sf == sf) {
			pa = fRecs[i].pa;
			len = fRecs[i].len;
			fRecs[i].sf = NULL;
			*(volatile uint64_t *)((uintptr_t)sf + kSfOffset) = 0;
			break;
		}
	}
	IOLockUnlock(fRLock);
	if (len) {
		um_gpumem_free(pa, len);   /* the surface's sub-descriptor is gone before deallocate (IOSurface::deallocate) */
		cntAdd(kCntRegionSurfaces, -1);
		cntAdd(kCntRegionHeldBytes, -(int64_t)len);
	}
	return 0;
}

iaf2_ret_t
UMGPUSurfaceRegion::getMemoryDescriptor(void)
{
	return (iaf2_ret_t)(uintptr_t)fMD;
}

iaf2_ret_t
UMGPUSurfaceRegion::getRegionPhysicalAddress(void)
{
	return gWinBase;
}

iaf2_ret_t
UMGPUSurfaceRegion::getRegionSize(void)
{
	return gWinSize;
}

/*
 * IOSurfaceRoot counts installed regions (+0x184, add/remove move it by one; add also wakes) against the platform
 * regions it expects (+0x180, set in start from the device tree's /vram node, 0 here), and lookupMemoryRegion()
 * sleeps until the two are equal. So an add on its own would park every later lookup by name (boot85: the tagged
 * IOSurfaceCreate never returned). Each change is therefore a pair of exported calls whose net count is 0: a
 * remove first (for an unlisted name it is a dictionary no-op), then an add (which wakes any lookup that slept in
 * between). No IOSurfaceRoot field is written by us.
 */
static void
surfaceRegionRemove(OSObject *region)
{
	UMGPUSurfaceRegion *r = OSDynamicCast(UMGPUSurfaceRegion, region);
	if (r) {
		IOSurfaceRoot *root = r->root();
		UMGPUSurfaceRegion *b = UMGPUSurfaceRegion::balanceWithRoot(root);
		root->removeMemoryRegion(r);
		if (b) {
			root->addMemoryRegion(b);   /* stays listed under its unused name */
			b->release();
		}
		r->release();
	}
}

bool
UMGPUAccelerator::surfaceRootPublished(void *target, void *ref, IOService *root, IONotifier *n)
{
	(void)ref;
	UMGPUAccelerator *self = (UMGPUAccelerator *)target;
	if (self->fSurfaceRegion || !root->metaCast("IOSurfaceRoot")) {
		return true;
	}
	UMGPUSurfaceRegion *r = UMGPUSurfaceRegion::withRoot((IOSurfaceRoot *)root);
	UMGPUSurfaceRegion *b = r ? UMGPUSurfaceRegion::balanceWithRoot((IOSurfaceRoot *)root) : NULL;
	if (r && b) {
		((IOSurfaceRoot *)root)->removeMemoryRegion(b);   /* unlisted: count -1 only (see surfaceRegionRemove) */
		((IOSurfaceRoot *)root)->addMemoryRegion(r);      /* count +1 and wake; the dictionary retains it */
		self->fSurfaceRegion = r;                         /* our reference, dropped in stop */
	} else {
		OSSafeReleaseNULL(r);
	}
	OSSafeReleaseNULL(b);
	IOLog("UMGPU: IOSurface memory region \"UMGPUWindow\" [%#llx, +%#llx): %s\n", (unsigned long long)gWinBase,
	    (unsigned long long)gWinSize, r ? "added" : "failed");
	n->disable();   /* one root */
	return true;
}

/* ------------------------------------------------------------------ user client */
class UMGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(UMGPUUserClient)

public:
	virtual bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;

	/* lateWork, no locks held; both do nothing once the client is closed (the close covers the record) */
	bool lateImport(uint32_t id, IOReturn result);   /* true: the host has it, a release must follow */
	void lateRelease(uint32_t id, IOReturn result);
	IOReturn sendRelease(uint32_t id, UMGPULate *l);   /* a release lateWork sends; kIOReturnTimeout: attached again */

private:
	enum { kMaxAllocChunks = 512 };
	typedef UMGPUImport Import;

	task_t fTask;
	UMGPUAccelerator *fDev;
	int fSlot;
	uint32_t fClass;            /* UMGPU_SLOT_CLASS_* = IOServiceOpen type */
	/* fImports/fNumImports/fClosed: only under fImportLock. Two locks, always in this order:
	   - IOUserClient::lock (IOKit's default locking, set in start): externalMethod holds it shared, clientClose
	     (IOServiceClose or no-senders at task exit) exclusive, so close never runs beside a method in flight;
	   - fImportLock: concurrent methods of one task (import vs release swap-remove vs sync) and lateWork.
	   fImports itself lives until free() (or goes to a UMGPULate at close, with fNumImports 0), so a late caller
	   never reads a freed table (boot46 panic). */
	Import *fImports;
	uint32_t fNumImports;
	IOLock *fImportLock;
	bool fClosed;

	IOReturn importMemory(uint64_t va, uint64_t len, uint32_t flags, uint64_t *id_out);
	IOReturn importSurface(uint32_t surface_id, uint32_t flags, uint64_t *id_out, uint64_t *len_out,
	    uint32_t *nsegs_out, uint64_t *copied_out);
	IOReturn allocMemory(uint64_t len, uint32_t flags, uint64_t *va_out, uint64_t *id_out, uint32_t *nsegs_out);
	IOReturn importSurfaceCopy(IOMemoryDescriptor *src, uint64_t len, uint32_t flags, uint64_t *id_out,
	    uint32_t *nsegs_out);
	IOReturn syncSurface(uint32_t id, uint64_t off, uint64_t len, uint32_t dir, uint64_t *copied_out);
	IOReturn submitImport(IOMemoryDescriptor *md, uint64_t len, uint32_t flags, IOMemoryMap *map, uint64_t *id_out,
	    uint32_t *nsegs_out = NULL);
	Import *findHidden(uint32_t id);   /* fImportLock held: the timedOut record, NULL once closed */
	void removeImport(Import *im);     /* fImportLock held: drop and swap-remove */
	IOReturn submitRelease(uint32_t id, UMGPULate **late);
	IOReturn releaseMemory(uint32_t id);
	void releaseAll(void);
	uint64_t detachAll(UMGPULate *l);   /* close not answered: hand the table to l; returns the bytes it keeps wired */
};

#undef super
#define super IOUserClient
OSDefineMetaClassAndStructors(UMGPUUserClient, IOUserClient)

bool
UMGPUUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!super::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	/* who opens us, and as what: CoreDisplay's page-flip path opens accelerators with kIOAccelSurfaceClientType (0),
	   which today collides with UMGPU_SLOT_CLASS_VK (DISPLAYPIPE.md section 9) */
	char pname[32] = "?";
	proc_name(proc_selfpid(), pname, sizeof(pname));
	IOLog("UMGPU: IOServiceOpen type %u by pid %d (%s)\n", (unsigned)type, proc_selfpid(), pname);
	/* our own open types (UMGPU_OPEN_TYPE_*) keep clear of Apple's accelerator client types; the bare classes
	   0/1 stay accepted until every client has moved (PROPOSALS: metal agent tries 0x554d4701 first) */
	uint32_t cls = type;
	if (type == kUMGPUOpenTypeVK || type == kUMGPUOpenTypeMTL) {
		cls = type - kUMGPUOpenTypeVK;
	}
	if (cls != UMGPU_SLOT_CLASS_VK && cls != UMGPU_SLOT_CLASS_MTL) {
		return false;
	}
	fTask = owningTask;
	fSlot = -1;
	fClass = cls;
	return true;
}

bool
UMGPUUserClient::start(IOService *provider)
{
	fDev = OSDynamicCast(UMGPUAccelerator, provider);
	if (!fDev || !super::start(provider)) {
		return false;
	}
	/* Our kext links IOSurface, so is_io_service_open_extended no longer turns on default locking by itself
	   (it does so only for kexts without that dependency): without this, clientClose at task exit ran beside an
	   in-flight import on another thread (boot46, dropImport on a freed descriptor). Read after start returns. */
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanFalse);
	fImportLock = IOLockAlloc();
	fImports = (Import *)IOMallocZero(sizeof(Import) * kMaxImports);
	fSlot = fImportLock && fImports ? fDev->allocSlot() : -1;
	if (!fImportLock || !fImports || fSlot < 0) {
		static uint64_t logNext;
		if (logAllowed(&logNext)) {
			IOLog("UMGPU: no free slot (%llu parked)\n", (unsigned long long)cnt(kCntSlotsParked));
		}
		return false;
	}
	struct umgpu_k_slot_open r;
	bzero(&r, sizeof(r));
	r.h.op = UMGPU_OP_K_SLOT_OPEN;
	r.h.size = sizeof(r);
	r.slot = (uint32_t)fSlot;
	r.pid = (uint32_t)proc_selfpid();
	r.slot_class = fClass;
	UMGPULate *late;
	IOReturn ret = fDev->kernelSubmit(&r, sizeof(r), &late);
	if (ret != kIOReturnSuccess || !fDev->slotStatus((uint32_t)fSlot)->open) {
		if (ret == kIOReturnTimeout) {
			fDev->parkSlot(fSlot, "open", true);   /* the host may still open it: no new owner until it answered */
			late->slot = fSlot;
			fDev->attachLate(late, kLateOpen);
		} else {
			fDev->freeSlot(fSlot);
		}
		fSlot = -1;
		return false;
	}
	return true;
}

/* only after the host acknowledged the release (or the slot close): the GPU no longer uses the pages */
static void
dropImport(UMGPUImport *im)
{
	cntAdd(kCntLiveImports, -1);
	if (im->map) {
		im->map->release();   /* unmaps AllocMemory chunks from the task */
		im->map = NULL;
	}
	if (im->md) {
		im->md->complete();
		im->md->release();
		im->md = NULL;
	}
	gpuChunksFree(im->win, im->nwin);
	im->win = NULL;
	im->nwin = 0;
	if (im->src) {
		im->src->complete();
		im->src->release();
		im->src = NULL;
	}
	if (im->copyLen) {
		um_gpumem_free(im->copyPA, im->copyLen);   /* after md: the host released the buffer before the ack */
		cntAdd(kCntCopyHeldBytes, -(int64_t)im->copyLen);
		im->copyLen = 0;
	}
}

void
UMGPUUserClient::releaseAll(void)
{
	for (uint32_t i = 0; i < fNumImports; i++) {
		dropImport(&fImports[i]);
		bzero(&fImports[i], sizeof(fImports[i]));
	}
	fNumImports = 0;
}

/* The close is unanswered: the host may still use the pages, so the table goes to l with everything wired and lateClose
   frees or leaks it. Only the task's own mappings go now (they hold the task's vm_map; the host uses physical pages). */
uint64_t
UMGPUUserClient::detachAll(UMGPULate *l)
{
	uint64_t bytes = 0;
	for (uint32_t i = 0; i < fNumImports; i++) {
		Import *im = &fImports[i];
		if (im->map) {
			im->map->release();
			im->map = NULL;
		}
		bytes += (im->md ? im->md->getLength() : 0) + (im->src ? im->src->getLength() : 0);
	}
	l->imports = fImports;
	l->n = fNumImports;
	l->bytes = bytes;
	cntAdd(kCntClosePendingBytes, (int64_t)bytes);
	fImports = NULL;
	fNumImports = 0;
	return bytes;
}

UMGPUUserClient::Import *
UMGPUUserClient::findHidden(uint32_t id)
{
	for (uint32_t i = 0; !fClosed && i < fNumImports; i++) {
		if (fImports[i].id == id && fImports[i].timedOut) {
			return &fImports[i];
		}
	}
	return NULL;
}

void
UMGPUUserClient::removeImport(Import *im)
{
	dropImport(im);
	*im = fImports[--fNumImports];
	bzero(&fImports[fNumImports], sizeof(fImports[fNumImports]));   /* no stale copy of a moved record */
}

bool
UMGPUUserClient::lateImport(uint32_t id, IOReturn result)
{
	static uint64_t logNext;
	IOLockLock(fImportLock);
	Import *im = findHidden(id);
	bool release = im && result == kIOReturnSuccess;   /* its owner was told it failed: nobody else releases it */
	if (im) {
		cntAdd(kCntLateImports, 1);
		if (logAllowed(&logNext)) {
			IOLog("UMGPU: slot %d late import answered (%#x): the slot can import again (%llu such so far)\n", fSlot,
			    result, (unsigned long long)cnt(kCntLateImports));
		}
		if (!release) {
			removeImport(im);   /* the host did not take the pages */
		}
	}
	IOLockUnlock(fImportLock);
	return release;
}

void
UMGPUUserClient::lateRelease(uint32_t id, IOReturn result)
{
	IOLockLock(fImportLock);
	Import *im = findHidden(id);
	if (im && result == kIOReturnSuccess) {
		removeImport(im);
	}   /* an error: the host could not finish the GPU work; it stays wired until the slot close */
	IOLockUnlock(fImportLock);
}

/* lateWork sends the release of a late import. l is attached again on a timeout, else still the caller's */
IOReturn
UMGPUUserClient::sendRelease(uint32_t id, UMGPULate *l)
{
	IOReturn ret = kIOReturnNotFound;
	IOLockLock(fImportLock);
	Import *im = findHidden(id);
	if (im) {
		UMGPULate *late;
		ret = submitRelease(id, &late);
		if (ret == kIOReturnSuccess) {
			removeImport(im);
		} else if (ret == kIOReturnTimeout) {
			late->id = id;
			late->client = l->client;   /* its reference moves */
			l->client = NULL;
			fDev->attachLate(late, kLateRelease);
		}
	}
	IOLockUnlock(fImportLock);
	return ret;
}

/* ---- late answers: accelerator side */
void
UMGPUAccelerator::lateCall(void *self, void *unused)
{
	(void)unused;
	((UMGPUAccelerator *)self)->lateWork();
}

/* put back a close or release that still could not be queued; lateWork's loop looks at it again */
void
UMGPUAccelerator::lateRequeue(UMGPULate *l)
{
	l->queued = l->answered = false;
	IOLockLock(fLock);
	l->next = fLate;
	fLate = l;
	IOLockUnlock(fLock);
}

/* done with an open, import or release record */
void
UMGPUAccelerator::lateFree(UMGPULate *l)
{
	if (l->kind == kLateOpen || l->kind == kLateClose) {
		IOLockLock(fLock);
		fSlotsParked &= ~(1ull << l->slot);   /* a late open leaves the host slot open: the next K_SLOT_OPEN of it */
		fSlotsUsed &= ~(1ull << l->slot);     /* closes it first (host slot_open) */
		IOLockUnlock(fLock);
		cntAdd(kCntSlotsParked, -1);
	}
	if (l->client) {
		l->client->release();
	}
	IOFree(l, sizeof(*l));
}

/* the host answered the close: free the imports, or after an error leave them wired for good and count them */
void
UMGPUAccelerator::lateClose(UMGPULate *l)
{
	static uint64_t logNext;
	const bool ok = l->result == kIOReturnSuccess;
	const uint32_t n = l->n;
	const uint64_t bytes = l->bytes;
	if (ok) {
		for (uint32_t i = 0; i < n; i++) {
			dropImport(&l->imports[i]);
		}
		cntAdd(kCntLateCloses, 1);
	} else {
		cntAdd(kCntLiveImports, -(int64_t)n);
		cntAdd(kCntCloseLeaks, 1);
		cntAdd(kCntCloseLeakedImports, n);
		cntAdd(kCntCloseLeakedBytes, (int64_t)bytes);   /* a leaked copy also stays in kCntCopyHeldBytes: still held */
	}
	cntAdd(kCntClosePendingBytes, -(int64_t)bytes);
	if (l->imports) {
		IOFree(l->imports, sizeof(UMGPUImport) * kMaxImports);
		l->imports = NULL;
	}
	if (logAllowed(&logNext)) {
		IOLog("UMGPU: slot %d close answered (%#x): %u imports, %llu bytes %s (so far: %llu freed late; leaked %llu closes, "
		    "%llu bytes)\n", l->slot, l->result, n, (unsigned long long)bytes, ok ? "freed" : "LEAKED",
		    (unsigned long long)cnt(kCntLateCloses), (unsigned long long)cnt(kCntCloseLeaks),
		    (unsigned long long)cnt(kCntCloseLeakedBytes));
	}
}

/* Thread call: finish every late record that can be finished now. Runs after attachLate, after a harvest and after every
   host interrupt while fLate is not empty (the host interrupts after each kernel-ring batch), so an answer is not missed.
   A record is unlinked before it is worked on, so two runs at once are fine. Takes fImportLock and fKLock like any
   client call, never while holding fLock. */
void
UMGPUAccelerator::lateWork(void)
{
	for (;;) {
		IOLockLock(fKLock);
		harvestLocked();
		const bool idle = ringIdle();
		UMGPULate *l, **pp;
		IOLockLock(fLock);
		for (pp = &fLate; (l = *pp) != NULL; pp = &l->next) {
			/* not queued yet: in order mode once the ring is idle; async once this record has room */
			const bool canSend = !fAsync ? idle : roomLocked((uint32_t)l->slot, l->kind == kLateClose ?
			    UMGPU_OP_K_SLOT_CLOSE : UMGPU_OP_K_MEMORY_RELEASE);
			if (l->kind != kLateNone && (l->queued ? l->answered : canSend)) {
				*pp = l->next;
				break;
			}
		}
		IOLockUnlock(fLock);
		IOLockUnlock(fKLock);
		if (!l) {
			return;
		}
		if (!l->queued) {
			UMGPULate *late = NULL;
			IOReturn ret = l->kind == kLateClose ? submitClose(l->slot, &late) : l->client->sendRelease(l->id, l);
			if (ret == kIOReturnNotResponding) {
				lateRequeue(l);
				continue;
			}
			if (l->kind == kLateClose) {
				if (ret == kIOReturnTimeout) {
					late->slot = l->slot;
					late->imports = l->imports;
					late->n = l->n;
					late->bytes = l->bytes;
					attachLate(late, kLateClose);
					IOFree(l, sizeof(*l));   /* the slot stays parked */
					continue;
				}
				l->result = ret;
				lateClose(l);
			}
			lateFree(l);
			continue;
		}
		switch (l->kind) {
		case kLateClose:
			lateClose(l);
			break;
		case kLateImport:
			if (l->client->lateImport(l->id, l->result)) {
				l->kind = kLateRelease;   /* now release it on the host, then unwire */
				lateRequeue(l);
				continue;
			}
			break;
		case kLateRelease:
			l->client->lateRelease(l->id, l->result);
			break;
		default:
			break;
		}
		lateFree(l);
	}
}

/* Once per client (IOKit calls it from IOServiceClose, from no-senders at task exit, and on a failed open). Runs
   with IOUserClient::lock held exclusive, so no externalMethod of this client is in flight; fImportLock also
   covers the table. The table itself is freed in free(). */
IOReturn
UMGPUUserClient::clientClose(void)
{
	if (fImportLock) {
		IOLockLock(fImportLock);
	}
	bool first = !fClosed;
	fClosed = true;
	int slot = first ? fSlot : -1;
	if (slot >= 0) {
		/* the host waits for the slot's GPU work and frees its objects before acknowledging */
		UMGPULate *late;
		IOReturn ret = fDev->submitClose(slot, &late);
		if (ret == kIOReturnSuccess) {
			releaseAll();   /* only now are the imported pages unused */
			fDev->freeSlot(slot);
		} else {
			/* a timeout (late: queued), not queued (lateWork sends it), or the host answered an error (-EIO: its wait
			   for the GPU failed; lateClose leaks and counts the imports) */
			static uint64_t logNext;
			if (!late) {
				late = (UMGPULate *)IOMallocZero(sizeof(*late));
			}
			uint32_t n = fNumImports;
			uint64_t bytes = detachAll(late);
			late->slot = slot;
			const bool unanswered = ret == kIOReturnTimeout || ret == kIOReturnNotResponding;
			if (unanswered) {   /* not responding: not sent (async: held back over a limit, sent by lateWork) */
				fDev->parkSlot(slot, "close", ret == kIOReturnTimeout);
			}
			if (unanswered && logAllowed(&logNext)) {
				IOLog("UMGPU: slot %d close not acknowledged (%#x): %u imports, %llu bytes stay wired until the host "
				    "answers it\n", slot, ret, n, (unsigned long long)bytes);
			}
			if (unanswered) {
				fDev->attachLate(late, kLateClose);
			} else {
				late->result = ret;
				fDev->lateClose(late);
				IOFree(late, sizeof(*late));
				fDev->freeSlot(slot);
			}
		}
		fSlot = -1;
		cntAdd(kCntClientCloses, 1);
	}
	if (fImportLock) {
		IOLockUnlock(fImportLock);
	}
	if (first) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
UMGPUUserClient::free(void)
{
	/* a client that never got its close (start failed after allocSlot cannot happen: start frees or parks the slot) */
	if (fImports) {
		if (fNumImports) {
			IOLog("UMGPU: client freed with %u imports, leaking them wired\n", fNumImports);
		}
		IOFree(fImports, sizeof(Import) * kMaxImports);
		fImports = NULL;
	}
	if (fImportLock) {
		IOLockFree(fImportLock);
		fImportLock = NULL;
	}
	super::free();
}

IOReturn
UMGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	if (fSlot < 0) {
		return kIOReturnNotOpen;
	}
	volatile struct umgpu_shm_header *h = fDev->header();
	uint64_t pa = fDev->slotPA((uint32_t)fSlot);
	IOMemoryDescriptor *md = NULL;
	switch (type) {
	case kUMGPUMemStatus:   /* fence page: host writes, task reads */
		md = IOMemoryDescriptor::withPhysicalAddress(pa, UMGPU_SLOT_ALIGN, kIODirectionIn);
		*options |= kIOMapReadOnly;
		break;
	case kUMGPUMemRings:    /* command + response rings */
		md = IOMemoryDescriptor::withPhysicalAddress(pa + h->slot_cmd_offset, h->slot_size - h->slot_cmd_offset,
		    kIODirectionInOut);
		break;
	case kUMGPUMemHeader:   /* device description */
		md = IOMemoryDescriptor::withPhysicalAddress(fDev->shmPA(), UMGPU_SLOT_ALIGN, kIODirectionIn);
		*options |= kIOMapReadOnly;
		break;
	default:
		return kIOReturnBadArgument;
	}
	if (!md) {
		return kIOReturnNoMemory;
	}
	*memory = md;   /* IOUserClient releases it after mapping */
	return kIOReturnSuccess;
}

/* md is prepared (wired). Sends its coalesced page list as one K_MEMORY_IMPORT; on success the Import owns md (and
   map), otherwise the caller still does. Caller holds fImportLock (the record is appended after the host's ack).
   kIOReturnTimeout is the exception: the record is in the ring and the host may import it later, so a timed-out
   record is appended too and owns md (and map) like a successful one; the caller hands it the rest (win, src,
   copy buffer) and frees nothing. lateWork drops it after the host's late answer (or the acknowledged slot close does).
   Until that answer kernelSubmit refuses every import, so at most one timed-out import is wired at a time. */
IOReturn
UMGPUUserClient::submitImport(IOMemoryDescriptor *md, uint64_t len, uint32_t flags, IOMemoryMap *map, uint64_t *id_out,
    uint32_t *nsegs_out)
{
	if (fClosed || fSlot < 0) {
		return kIOReturnNotOpen;   /* closed while the caller built md: it still owns md and releases it */
	}
	if (fNumImports >= kMaxImports) {
		return kIOReturnNoResources;
	}
	/* page list, coalesced; must fit one kernel-ring record (host ring is >= 64 KiB, records <= size/2) */
	const uint32_t maxsegs = 1024;
	uint32_t rsize = (uint32_t)(sizeof(struct umgpu_k_memory_import) + maxsegs * sizeof(struct umgpu_seg));
	struct umgpu_k_memory_import *r = (struct umgpu_k_memory_import *)IOMallocZero(rsize);
	IOReturn ret = r ? kIOReturnSuccess : kIOReturnNoMemory;
	uint32_t n = 0;
	for (uint64_t off = 0; r && off < len && ret == kIOReturnSuccess;) {
		IOByteCount seglen = 0;
		addr64_t pa = md->getPhysicalSegment(off, &seglen, kIOMemoryMapperNone);
		if (!pa || !seglen) {
			ret = kIOReturnVMError;
			break;
		}
		if (seglen > len - off) {
			seglen = len - off;
		}
		if (n && r->segs[n - 1].pa + r->segs[n - 1].len == pa) {
			r->segs[n - 1].len += seglen;
		} else if (n < maxsegs) {
			r->segs[n].pa = pa;
			r->segs[n].len = seglen;
			n++;
		} else {
			ret = kIOReturnNoSpace;
		}
		off += seglen;
	}
	if (ret == kIOReturnSuccess) {
		uint32_t used = (uint32_t)(sizeof(*r) + n * sizeof(struct umgpu_seg));
		r->h.op = UMGPU_OP_K_MEMORY_IMPORT;
		r->h.size = umgpu_align8(used);
		r->slot = (uint32_t)fSlot;
		r->id = fDev->nextMemId();
		r->size = len;
		r->flags = flags & (UMGPU_MEMF_COHERENT | UMGPU_MEMF_READONLY);
		r->nsegs = n;
		UMGPULate *late;
		ret = fDev->kernelSubmit(r, r->h.size, &late);
		if (ret == kIOReturnSuccess || ret == kIOReturnTimeout) {
			fImports[fNumImports].id = r->id;
			fImports[fNumImports].md = md;
			fImports[fNumImports].map = map;
			fImports[fNumImports].win = NULL;
			fImports[fNumImports].nwin = 0;
			fImports[fNumImports].src = NULL;
			fImports[fNumImports].copyPA = 0;
			fImports[fNumImports].copyLen = 0;
			fImports[fNumImports].timedOut = ret == kIOReturnTimeout;
			fNumImports++;
			cntAdd(kCntLiveImports, 1);
		}
		if (ret == kIOReturnSuccess) {
			*id_out = r->id;
			if (nsegs_out) {
				*nsegs_out = n;
			}
		} else if (ret == kIOReturnTimeout) {
			late->id = r->id;
			late->client = this;
			retain();
			fDev->attachLate(late, kLateImport);   /* it waits for fImportLock: the caller completes the record first */
			cntAdd(kCntImportTimeouts, 1);
			importTimeoutLog(fSlot, len);
		}
	}
	if (r) {
		IOFree(r, rsize);
	}
	return ret;
}

IOReturn
UMGPUUserClient::importMemory(uint64_t va, uint64_t len, uint32_t flags, uint64_t *id_out)
{
	if ((va & PAGE_MASK) || (len & PAGE_MASK) || len == 0 ||
	    __atomic_load_n(&fNumImports, __ATOMIC_RELAXED) >= kMaxImports) {   /* early out; submitImport decides */
		return kIOReturnBadArgument;
	}
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(va, len, kIODirectionInOut, fTask);
	if (!md) {
		return kIOReturnNoMemory;
	}
	IOReturn ret = md->prepare();   /* wire */
	if (ret != kIOReturnSuccess) {
		md->release();
		return ret;
	}
	IOLockLock(fImportLock);
	ret = submitImport(md, len, flags, NULL, id_out);
	IOLockUnlock(fImportLock);
	if (ret != kIOReturnSuccess && ret != kIOReturnTimeout) {   /* a timed-out record owns md */
		md->complete();
		md->release();
	}
	return ret;
}

/* every page of md lies in the GPU window (then a surface needs no copy) */
static bool
mdInWindow(IOMemoryDescriptor *md, uint64_t len)
{
	for (uint64_t off = 0; off < len;) {
		IOByteCount seglen = 0;
		addr64_t pa = md->getPhysicalSegment(off, &seglen, kIOMemoryMapperNone);
		if (!pa || !seglen || pa < gWinBase || pa - gWinBase >= gWinSize || seglen > gWinSize - (pa - gWinBase)) {
			return false;
		}
		off += seglen;
	}
	return true;
}

/* copy [off, off+len) of a prepared descriptor to (toMd = false) or from (toMd = true) kva, through its physical
   segments and the linear physmap (um_phystokv). Plain memcpy: boot52 showed readBytes/writeBytes returning the full
   length on xnu-um without moving the surface's bytes. Returns the bytes copied. */
static uint64_t
mdCopy(IOMemoryDescriptor *md, uint64_t off, uint8_t *kva, uint64_t len, bool toMd)
{
	uint64_t done = 0;
	while (done < len) {
		IOByteCount seglen = 0;
		addr64_t pa = md->getPhysicalSegment(off + done, &seglen, kIOMemoryMapperNone);
		uint8_t *p = pa && seglen ? (uint8_t *)um_phystokv(pa) : NULL;
		if (!p) {
			break;
		}
		uint64_t n = seglen < len - done ? seglen : len - done;
		if (toMd) {
			memcpy(p, kva + done, n);
		} else {
			memcpy(kva + done, p, n);
		}
		done += n;
	}
	return done;
}

/*
 * Bounded copy of a guest-RAM IOSurface (src: retained, prepared) into one window buffer, for an MTL slot: the Metal
 * helper maps only the GPU window, never guest RAM (P-G8). The copy happens here, once, and then only on
 * SyncIOSurface for the range the caller names (CPU damage -> GPU, GPU results -> surface). At most kMaxSurfaceCopy
 * bytes per surface; the window allocator bounds the total. On success the import record owns src and the buffer.
 */
IOReturn
UMGPUUserClient::importSurfaceCopy(IOMemoryDescriptor *src, uint64_t len, uint32_t flags, uint64_t *id_out,
    uint32_t *nsegs_out)
{
	if (len > kMaxSurfaceCopy) {
		return kIOReturnNoSpace;
	}
	uint64_t pa = 0;
	kern_return_t kr = um_gpumem_alloc(len, 0, &pa);
	if (kr != KERN_SUCCESS) {
		return kr == KERN_RESOURCE_SHORTAGE ? kIOReturnNoMemory : kIOReturnUnsupported;
	}
	void *dst = um_phystokv(pa);   /* the window is linear in the physmap */
	IOMemoryDescriptor *wmd = dst ? IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut) : NULL;
	IOReturn ret = wmd ? kIOReturnSuccess : kIOReturnNoMemory;
	bool kept = false;
	if (ret == kIOReturnSuccess && mdCopy(src, 0, (uint8_t *)dst, len, false) != len) {
		ret = kIOReturnVMError;
	}
	if (ret == kIOReturnSuccess) {
		ret = wmd->prepare();
	}
	if (ret == kIOReturnSuccess) {
		ret = submitImport(wmd, len, flags, NULL, id_out, nsegs_out);
		kept = ret == kIOReturnTimeout;   /* only submitImport's timeout leaves a record behind */
		if (ret != kIOReturnSuccess && !kept) {
			wmd->complete();
		}
	}
	if (ret != kIOReturnSuccess && !kept) {
		OSSafeReleaseNULL(wmd);
		um_gpumem_free(pa, len);
		return ret == kIOReturnTimeout ? kIOReturnError : ret;   /* the caller reads a timeout as "record kept" */
	}
	/* submitImport appended it (also on a timeout: then the record owns src and the buffer until the late answer);
	   fImportLock is still held */
	Import *im = &fImports[fNumImports - 1];
	im->src = src;
	im->copyPA = pa;
	im->copyLen = len;
	cntAdd(kCntCopyHeldBytes, (int64_t)len);
	if (kept) {
		return kIOReturnTimeout;
	}
	cntAdd(kCntSurfaceCopies, 1);
	cntAdd(kCntImportBytes, (int64_t)len);
	return kIOReturnSuccess;
}

/*
 * SyncIOSurface: copy [off, off+len) of a copied surface import (len 0 = to the end) between the surface and its window
 * buffer. dir 1 = surface -> buffer (CPU wrote the surface: before the GPU reads it); dir 2 = buffer -> surface (after
 * the GPU wrote it: the caller waits for the timeline first). A zero-copy import (the surface itself is GPU-visible)
 * copies nothing and succeeds, so callers need not know which kind they have.
 */
IOReturn
UMGPUUserClient::syncSurface(uint32_t id, uint64_t off, uint64_t len, uint32_t dir, uint64_t *copied_out)
{
	*copied_out = 0;
	if (dir != 1 && dir != 2) {
		return kIOReturnBadArgument;
	}
	IOReturn ret = kIOReturnNotFound;
	IOLockLock(fImportLock);   /* a concurrent ReleaseMemory must not free src or the buffer mid-copy */
	for (uint32_t i = 0; !fClosed && i < fNumImports; i++) {
		Import *im = &fImports[i];
		if (im->id != id || im->timedOut) {
			continue;
		}
		if (!im->copyLen) {
			ret = kIOReturnSuccess;
			break;
		}
		if (off >= im->copyLen || len > im->copyLen - off) {
			ret = kIOReturnBadArgument;
			break;
		}
		if (len == 0) {
			len = im->copyLen - off;
		}
		uint8_t *buf = (uint8_t *)um_phystokv(im->copyPA) + off;
		uint64_t n = mdCopy(im->src, off, buf, len, dir == 2);
		if (n != len) {
			ret = kIOReturnVMError;
			break;
		}
		cntAdd(kCntSyncCalls, 1);
		cntAdd(dir == 1 ? kCntSyncToGpuBytes : kCntSyncFromGpuBytes, (int64_t)len);
		*copied_out = len;
		ret = kIOReturnSuccess;
		break;
	}
	IOLockUnlock(fImportLock);
	return ret;
}

/*
 * P-MTL1.7 ImportIOSurface: the surface's own pages (no copy) become a memory object, like ImportMemory but by
 * IOSurfaceID, so it also works for a surface the caller never locked or mapped (CAMetalLayer drawables, CoreDisplay
 * and WindowServer surfaces passed by ID). The import holds the descriptor (retained, prepared = wired) until
 * ReleaseMemory, so the pages stay valid even if the surface is released first.
 * GPU window (planned, see gpuChunkAlloc): a surface lives in ordinary guest RAM, outside the window that the Metal
 * helper maps. Its pages then need either (a) an explicit, bounded copy into a window chunk, done per
 * submit and only for the damaged or used range, with the ID kept so the result can be written back; or (b) later,
 * udmabuf over the RAM memfd for just these pages (P-G6 sealing). This zero-copy page-list import stays valid for the
 * Vulkan backend, which maps guest RAM itself.
 */
IOReturn
UMGPUUserClient::importSurface(uint32_t surface_id, uint32_t flags, uint64_t *id_out, uint64_t *len_out,
    uint32_t *nsegs_out, uint64_t *copied_out)
{
	*copied_out = 0;
	if (__atomic_load_n(&fNumImports, __ATOMIC_RELAXED) >= kMaxImports) {   /* early out; submitImport decides */
		return kIOReturnNoResources;
	}
	OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot");
	IOService *svc = match ? IOService::copyMatchingService(match) : NULL;   /* retained, no wait */
	if (match) {
		match->release();
	}
	if (!svc) {
		return kIOReturnNotReady;
	}
	IOSurface *sf = NULL;
	if (svc->metaCast("IOSurfaceRoot")) {
		sf = ((IOSurfaceRoot *)svc)->lookupSurface(surface_id, fTask);   /* access check against the caller's task */
	}
	svc->release();
	if (!sf) {
		return kIOReturnNotFound;
	}
	IOMemoryDescriptor *md = sf->getMemoryDescriptor();
	IOReturn ret = kIOReturnSuccess;
	bool kept = false;
	uint64_t len = md ? md->getLength() : 0;
	if (!md || len == 0 || (len & PAGE_MASK)) {
		ret = md ? kIOReturnUnsupported : kIOReturnNotReady;   /* not yet backed, or not whole pages */
	} else {
		md->retain();
		ret = md->prepare();   /* wire */
		if (ret == kIOReturnSuccess) {
			IOLockLock(fImportLock);
			if (fClass == UMGPU_SLOT_CLASS_MTL && gGpuWindow && !mdInWindow(md, len)) {
				ret = importSurfaceCopy(md, len, flags, id_out, nsegs_out);   /* keeps md on success or timeout */
				if (ret == kIOReturnSuccess) {
					*copied_out = len;
				}
			} else {
				ret = submitImport(md, len, flags, NULL, id_out, nsegs_out);
			}
			IOLockUnlock(fImportLock);
			kept = ret == kIOReturnTimeout;   /* a timed-out record owns md */
			if (ret != kIOReturnSuccess && !kept) {
				md->complete();
			}
		}
		if (ret != kIOReturnSuccess && !kept) {
			md->release();
		}
	}
	sf->release();
	if (ret == kIOReturnSuccess) {
		*len_out = len;
	}
	return ret;
}

/*
 * The one place UMGPU gets GPU-visible memory from: one zeroed chunk of `size` bytes (a multiple of
 * kUMGPUAllocChunk), returned retained and not yet prepared.
 * - GPU window (P-G8, gGpuWindow): one 2 MiB-aligned run from um_gpumem_alloc, as a physical descriptor. *winpa gets
 *   its pa; the caller frees it with gpuChunksFree after the descriptor is gone. The pages read zero (fresh or
 *   punched memfd pages). The host's Metal helper then maps only the window, never guest RAM.
 * - Guest RAM (no window, or um_gpumem_alloc says NOT_SUPPORTED): a 2 MiB-aligned contiguous IOBMD, or scattered
 *   pages after a miss. *winpa = 0.
 * A full window is an allocation failure, not a fallback to RAM: RAM must not reach the helper once the window is on.
 */
static void
gpuChunksFree(const uint64_t *win, uint32_t n)
{
	for (uint32_t i = 0; win && i < n; i++) {
		if (win[i]) {
			um_gpumem_free(win[i], kUMGPUAllocChunk);
		}
	}
	if (win) {
		IOFree((void *)win, n * sizeof(*win));
	}
}

static IOMemoryDescriptor *
gpuChunkAlloc(uint64_t size, uint64_t *winpa)
{
	*winpa = 0;
	if (gGpuWindow) {
		uint64_t pa = 0;
		kern_return_t kr = um_gpumem_alloc(size, kUMGPUAllocChunk, &pa);
		if (kr == KERN_SUCCESS) {
			IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa, size, kIODirectionInOut);
			if (!md) {
				um_gpumem_free(pa, size);
				return NULL;
			}
			*winpa = pa;
			return md;
		}
		if (kr != KERN_NOT_SUPPORTED) {
			return NULL;
		}
	}
	/* physicalMask: bits 21..51 -> 2 MiB alignment, any address the guest has */
	/* a failed contiguous search scans all of RAM (vm_page_find_contiguous + zone_gc): after a miss, use the
	   scattered path for 10 s before trying again */
	static uint64_t contig_retry_at;
	uint64_t now;
	clock_get_uptime(&now);
	IOBufferMemoryDescriptor *b = NULL;
	if (now >= __atomic_load_n(&contig_retry_at, __ATOMIC_RELAXED)) {
		b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryKernelUserShared, size,
		    0x000FFFFFFFE00000ULL);
		if (!b) {
			uint64_t later;
			clock_interval_to_deadline(10, kSecondScale, &later);
			__atomic_store_n(&contig_retry_at, later, __ATOMIC_RELAXED);
		}
	}
	if (!b) {
		/* no free 2 MiB run (boot37: vm_page_find_contiguous(512) fails at MEM=1G after boot). Still correct, only
		   more segments / host mappings; nsegs tells the caller. Fix: the chunk pool in the GPU window (above). */
		b = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
		    size, PAGE_SIZE);
	}
	if (!b || !b->getBytesNoCopy()) {
		OSSafeReleaseNULL(b);
		return NULL;
	}
	bzero(b->getBytesNoCopy(), size);   /* never hand stale kernel pages to a task */
	return b;
}

/*
 * P-MTL1 AllocMemory: len / 2 MiB chunks, each physically contiguous and 2 MiB aligned (one host mmap per chunk,
 * DESIGN.md "Coarse host mappings"), zeroed, combined into one write-back cached mapping in the task. UMMetal
 * sub-allocates MTLBuffers from it.
 */
IOReturn
UMGPUUserClient::allocMemory(uint64_t len, uint32_t flags, uint64_t *va_out, uint64_t *id_out, uint32_t *nsegs_out)
{
	const uint64_t chunk = kUMGPUAllocChunk;
	if (len == 0 || (len % chunk) || len / chunk > kMaxAllocChunks ||
	    __atomic_load_n(&fNumImports, __ATOMIC_RELAXED) >= kMaxImports) {
		return kIOReturnBadArgument;
	}
	uint32_t nch = (uint32_t)(len / chunk);
	IOMemoryDescriptor **parts = (IOMemoryDescriptor **)IOMallocZero(nch * sizeof(*parts));
	uint64_t *win = (uint64_t *)IOMallocZero(nch * sizeof(*win));
	if (!parts || !win) {
		if (parts) {
			IOFree(parts, nch * sizeof(*parts));
		}
		if (win) {
			IOFree(win, nch * sizeof(*win));
		}
		return kIOReturnNoMemory;
	}
	IOReturn ret = kIOReturnSuccess;
	for (uint32_t i = 0; i < nch && ret == kIOReturnSuccess; i++) {
		parts[i] = gpuChunkAlloc(chunk, &win[i]);
		if (!parts[i]) {
			ret = kIOReturnNoMemory;
		}
	}
	IOMemoryDescriptor *md = NULL;
	if (ret == kIOReturnSuccess) {
		if (nch == 1) {
			md = parts[0];
			md->retain();
		} else {
			md = IOMultiMemoryDescriptor::withDescriptors(parts, nch, kIODirectionInOut, false);
		}
		ret = md ? md->prepare() : kIOReturnNoMemory;
		if (ret != kIOReturnSuccess) {
			OSSafeReleaseNULL(md);
		}
	}
	for (uint32_t i = 0; i < nch; i++) {
		OSSafeReleaseNULL(parts[i]);   /* the (multi) descriptor holds its own references */
	}
	IOFree(parts, nch * sizeof(*parts));
	if (ret != kIOReturnSuccess) {
		gpuChunksFree(win, nch);
		return ret;
	}
	IOMemoryMap *map = md->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapDefaultCache);
	if (!map) {
		md->complete();
		md->release();
		gpuChunksFree(win, nch);
		return kIOReturnVMError;
	}
	IOLockLock(fImportLock);
	ret = submitImport(md, len, flags, map, id_out, nsegs_out);
	bool kept = ret == kIOReturnTimeout;   /* the timed-out record owns md, map and win until the late answer */
	if (ret == kIOReturnSuccess || kept) {
		fImports[fNumImports - 1].win = win;   /* submitImport appended it; freed by dropImport after md */
		fImports[fNumImports - 1].nwin = nch;
	}
	if (ret == kIOReturnSuccess) {
		*va_out = map->getAddress();
	}
	IOLockUnlock(fImportLock);
	if (ret != kIOReturnSuccess && !kept) {
		map->release();
		md->complete();
		md->release();
		gpuChunksFree(win, nch);
	}
	return ret;   /* a kept (timed-out) record is still a failure for the caller: no va, no id */
}

/* the record is found, released by the host, dropped and swap-removed all under fImportLock: two threads
   releasing (or one importing) must not drop one record twice or move a record another is dropping */
IOReturn
UMGPUUserClient::submitRelease(uint32_t id, UMGPULate **late)
{
	struct umgpu_k_memory_release r;
	bzero(&r, sizeof(r));
	r.h.op = UMGPU_OP_K_MEMORY_RELEASE;
	r.h.size = sizeof(r);
	r.slot = (uint32_t)fSlot;
	r.id = id;
	return fDev->kernelSubmit(&r, sizeof(r), late);   /* acknowledged after the GPU is done with it */
}

IOReturn
UMGPUUserClient::releaseMemory(uint32_t id)
{
	IOReturn ret = kIOReturnNotFound;
	IOLockLock(fImportLock);
	for (uint32_t i = 0; !fClosed && fSlot >= 0 && i < fNumImports; i++) {
		if (fImports[i].id != id || fImports[i].timedOut) {   /* a timed-out record is lateWork's */
			continue;
		}
		UMGPULate *late;
		ret = submitRelease(id, &late);
		if (ret == kIOReturnSuccess) {
			removeImport(&fImports[i]);
		} else if (ret == kIOReturnTimeout) {
			fImports[i].timedOut = true;   /* gone for the client; unwired when the host answers */
			late->id = id;
			late->client = this;
			retain();
			fDev->attachLate(late, kLateRelease);
		}
		break;
	}
	IOLockUnlock(fImportLock);
	return ret;
}

IOReturn
UMGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *dispatch,
    OSObject *target, void *reference)
{
	(void)dispatch;
	(void)target;
	(void)reference;
	if (fSlot < 0) {
		return kIOReturnNotOpen;
	}
	volatile struct umgpu_shm_header *h = fDev->header();
	switch (selector) {
	case kUMGPUMethodGetInfo:
		if (a->scalarOutputCount < 6) {
			return kIOReturnBadArgument;
		}
		if (a->scalarOutputCount >= 7) {
			a->scalarOutput[6] = fClass;
		}
		a->scalarOutput[0] = (uint64_t)fSlot;
		a->scalarOutput[1] = h->slot_size;
		a->scalarOutput[2] = h->slot_cmd_offset;
		a->scalarOutput[3] = h->slot_resp_offset;
		a->scalarOutput[4] = h->caps;
		a->scalarOutput[5] = ((uint64_t)h->version_major << 16) | h->version_minor;
		a->scalarOutputCount = a->scalarOutputCount >= 7 ? 7 : 6;
		return kIOReturnSuccess;
	case kUMGPUMethodDoorbell:
		fDev->doorbell((uint32_t)fSlot);
		return kIOReturnSuccess;
	case kUMGPUMethodImportMemory: {
		if (a->scalarInputCount != 3 || a->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		uint64_t id = 0;
		IOReturn ret = importMemory(a->scalarInput[0], a->scalarInput[1], (uint32_t)a->scalarInput[2], &id);
		a->scalarOutput[0] = id;
		a->scalarOutputCount = 1;
		return ret;
	}
	case kUMGPUMethodReleaseMemory:
		if (a->scalarInputCount != 1 || a->scalarInput[0] > UINT32_MAX) {
			return kIOReturnBadArgument;
		}
		return releaseMemory((uint32_t)a->scalarInput[0]);
	case kUMGPUMethodWaitTimeline:
		if (a->scalarInputCount != 3 || a->scalarInput[0] >= UMGPU_FENCE_COUNT) {
			return kIOReturnBadArgument;
		}
		return fDev->waitTimeline((uint32_t)fSlot, (uint32_t)a->scalarInput[0], a->scalarInput[1], a->scalarInput[2]);
	case kUMGPUMethodAllocMemory: {
		if (a->scalarInputCount != 2 || a->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		uint64_t va = 0, id = 0;
		uint32_t nsegs = 0;
		IOReturn ret = allocMemory(a->scalarInput[0], (uint32_t)a->scalarInput[1], &va, &id, &nsegs);
		a->scalarOutput[0] = va;
		a->scalarOutput[1] = id;
		if (a->scalarOutputCount >= 3) {
			a->scalarOutput[2] = nsegs;   /* len / 2 MiB when every chunk was contiguous */
		}
		a->scalarOutputCount = a->scalarOutputCount >= 3 ? 3 : 2;
		return ret;
	}
	case kUMGPUMethodImportIOSurface: {
		if (a->scalarInputCount != 2 || a->scalarInput[0] > UINT32_MAX || a->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		uint64_t id = 0, len = 0, copied = 0;
		uint32_t nsegs = 0;
		IOReturn ret = importSurface((uint32_t)a->scalarInput[0], (uint32_t)a->scalarInput[1], &id, &len, &nsegs,
		    &copied);
		a->scalarOutput[0] = id;
		a->scalarOutput[1] = len;
		if (a->scalarOutputCount >= 3) {
			a->scalarOutput[2] = nsegs;
		}
		if (a->scalarOutputCount >= 4) {
			a->scalarOutput[3] = copied;   /* 0: the surface's own pages; else bytes copied into a window buffer */
		}
		a->scalarOutputCount = a->scalarOutputCount >= 4 ? 4 : a->scalarOutputCount >= 3 ? 3 : 2;
		return ret;
	}
	case kUMGPUMethodSyncIOSurface: {
		if (a->scalarInputCount != 4 || a->scalarInput[0] > UINT32_MAX || a->scalarInput[3] > UINT32_MAX ||
		    a->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		uint64_t copied = 0;
		IOReturn ret = syncSurface((uint32_t)a->scalarInput[0], a->scalarInput[1], a->scalarInput[2],
		    (uint32_t)a->scalarInput[3], &copied);
		a->scalarOutput[0] = copied;
		a->scalarOutputCount = 1;
		return ret;
	}
	case kUMGPUMethodGetCounters: {
		uint32_t n = a->scalarOutputCount < kCntCount ? a->scalarOutputCount : kCntCount;
		for (uint32_t i = 0; i < n; i++) {
			a->scalarOutput[i] = __atomic_load_n(&gCnt[i], __ATOMIC_RELAXED);
		}
		a->scalarOutputCount = n;
		if (a->structureOutput) {   /* all of them, uint64_t each (scalars stop at 16) */
			n = a->structureOutputSize / sizeof(uint64_t) < kCntCount ? a->structureOutputSize / sizeof(uint64_t) : kCntCount;
			for (uint32_t i = 0; i < n; i++) {
				uint64_t v = cnt(i);
				memcpy((uint8_t *)a->structureOutput + i * sizeof(v), &v, sizeof(v));
			}
			a->structureOutputSize = n * sizeof(uint64_t);
		}
		return kIOReturnSuccess;
	}
	default:
		IOLog("UMGPU: slot %d class %u: unsupported selector %u (%u scalars in, %u struct bytes in)\n", fSlot, fClass,
		    selector, a->scalarInputCount, a->structureInputSize);
		return kIOReturnBadArgument;
	}
}
