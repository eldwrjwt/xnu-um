/*
 * UMFramebuffer: x86_64 macOS display driver for the xnu-um "display0" ring device
 * (include/um/dev_display.h). An IOFramebuffer (IOGraphicsFamily) subclass in the style of
 * IOGraphics' own IOBootFramebuffer (IOGraphicsFamily/IOBootFramebuffer.cpp, APSL): a linear 32 bpp
 * aperture in guest RAM that WindowServer maps and renders into; the host scans it out every vsync.
 * Adds what IOBootFramebuffer lacks: several modes (setDisplayMode), EDID (DDC), VBL interrupts.
 *
 * Lifecycle (IOGraphics-600 IOFramebuffer.cpp): start() attaches display0 (the boot console's instance when the
 * machine layer has one) so the mode queries work before open(); IOFramebuffer::start() then registers the
 * service. IOFramebuffer::open() (first IOFramebufferUserClient, i.e. WindowServer, or IODisplayWrangler) calls
 * enableController(), which hooks the host interrupt and programs the current mode.
 * VRAM = display0's framebuffers, which live in guest RAM shared with the host (the host scans them out).
 *
 * Status: built as UMDisplay.kext (build-kexts.sh) against Apple's binary IOGraphicsFamily from the system KC.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 * UM-CFLAGS: -Ithird_party/IOGraphics/include
 */
#if defined(__x86_64__)   /* arm64 macOS uses IOMobileFramebuffer instead (no driver yet) */
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/IOUserClient.h>
#include <sys/proc.h>
#include <libkern/OSAtomic.h>

#include <um/dev_display.h>
#include "um_kdev.h"
#include "umfb_scanout.h"
#include <pexpert/pexpert.h>

/* umfb_hwcursor=1 (default): hardware cursor on the host cursor plane; 0: IOFramebuffer draws the
   cursor into the framebuffer */
#define UMFB_HWCURSOR_DEFAULT 1
static bool
hwCursorOn(void)
{
	static int v = -1;
	if (v < 0) {
		uint32_t a = UMFB_HWCURSOR_DEFAULT;
		v = PE_parse_boot_argn("umfb_hwcursor", &a, sizeof(a)) ? (a != 0) : UMFB_HWCURSOR_DEFAULT;
	}
	return v != 0;
}

/* umfb_vblmask=0: keep VSYNC in irq_mask while the VBL handler is disabled (to compare) */
static bool
vblMaskFollowsState(void)
{
	static int v = -1;
	if (v < 0) {
		uint32_t a = 1;
		v = PE_parse_boot_argn("umfb_vblmask", &a, sizeof(a)) ? (a != 0) : 1;
	}
	return v != 0;
}

/* guest uptime for the boot timeline (kext start -> first vblank) */
static unsigned long long
um_uptime_ms(void)
{
	uint64_t t, ns;
	clock_get_uptime(&t);
	absolutetime_to_nanoseconds(t, &ns);
	return (unsigned long long)(ns / 1000000);
}

/* ------------------------------------------------------------------ clipboard (dev_display.h 1.2) */
/*
 * UMClipboard: a nub UMFramebuffer publishes when display0 has a clipboard (the host runs a viewer: clip.size != 0).
 * The session's clipboard agent (drivers/UMDisplay/clip/umclipd.c) opens it with IOServiceOpen(type kUMClipOpenType)
 * and polls (no interrupt: the agent polls the pasteboard anyway). Methods (UMClipUserClient::externalMethod):
 *   0 GetState  scalars out { enabled, host_seq, host_len, guest_seq, size }
 *   1 Read      structure out: buffer [0], the host's (viewer's) text; scalars out { seq, len }. kIOReturnNoSpace when
 *               the output is smaller than the text, kIOReturnBusy when the host kept writing (retry)
 *   2 Write     structure in: buffer [1], the guest's text, at most size bytes (kIOReturnNoSpace beyond)
 * Both copies go through a kernel buffer under the seqlock, so the shm is never mapped into a task and a client
 * never sees half a text. Who may open: the console user (the GUI session's processes) or root; nobody else.
 * Counters: property UMClipCounters (reads, writes, bytes each way, busy retries, refused opens).
 */
#define kUMClipOpenType 0x554d4342u   /* 'UMCB' */

class UMClipboard : public IOService
{
	OSDeclareDefaultStructors(UMClipboard)

public:
	bool initClip(volatile struct umdisp_shm *shm, uint64_t shm_size);
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	void getState(uint64_t out[5]);
	IOReturn readHost(uint8_t *dst, uint32_t cap, uint32_t *seq, uint32_t *len);
	IOReturn writeGuest(const uint8_t *src, uint32_t len);
	uint32_t clipSize(void) const { return fShm->clip.size; }
	void countRefused(void);

private:
	volatile struct umdisp_shm *fShm;
	volatile uint8_t *fBuf;      /* buffer [0]; [1] at + size */
	IOLock *fLock;               /* writers of buffer [1]; the counters */
	uint64_t fCnt[7];            /* reads, read bytes, writes, write bytes, busy, too big, refused opens */
	void publish(void);
};

#undef super
#define super IOService
OSDefineMetaClassAndStructors(UMClipboard, IOService)

bool
UMClipboard::initClip(volatile struct umdisp_shm *shm, uint64_t shm_size)
{
	uint64_t off = shm->clip.offset, sz = shm->clip.size;
	if (sz == 0 || sz > UMDISP_CLIP_MAX || off % UMDISP_ALIGN || off < sizeof(struct umdisp_shm) || off > shm_size ||
	    2 * sz > shm_size - off) {
		return false;
	}
	fShm = shm;
	fBuf = (volatile uint8_t *)shm + off;
	fLock = IOLockAlloc();
	bzero(fCnt, sizeof(fCnt));
	if (!fLock) {
		return false;
	}
	setProperty("IOUserClientClass", "UMClipUserClient");
	setProperty("xnu-um,clipboard-bytes", (unsigned long long)sz, 32);
	publish();
	return true;
}

void
UMClipboard::free(void)
{
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	super::free();
}

void
UMClipboard::publish(void)
{
	static const char *const keys[7] = { "reads", "read-bytes", "writes", "write-bytes", "busy-retries", "too-big",
		                             "refused-opens" };
	OSDictionary *d = OSDictionary::withCapacity(7);
	if (!d) {
		return;
	}
	for (int i = 0; i < 7; i++) {
		OSNumber *n = OSNumber::withNumber(fCnt[i], 64);
		if (n) {
			d->setObject(keys[i], n);
			n->release();
		}
	}
	setProperty("UMClipCounters", d);
	d->release();
}

void
UMClipboard::countRefused(void)
{
	IOLockLock(fLock);
	fCnt[6]++;
	publish();
	IOLockUnlock(fLock);
}

void
UMClipboard::getState(uint64_t out[5])
{
	volatile struct umdisp_clip *c = &fShm->clip;
	out[0] = __atomic_load_n(&c->enabled, __ATOMIC_ACQUIRE);
	out[1] = __atomic_load_n(&c->host_seq, __ATOMIC_ACQUIRE);
	out[2] = c->host_len;
	out[3] = c->guest_seq;
	out[4] = c->size;
}

/* buffer [0] (host-written) under its seqlock; a few tries, then busy */
IOReturn
UMClipboard::readHost(uint8_t *dst, uint32_t cap, uint32_t *seq, uint32_t *len)
{
	volatile struct umdisp_clip *c = &fShm->clip;
	for (int i = 0; i < 8; i++) {
		uint32_t q = __atomic_load_n(&c->host_seq, __ATOMIC_ACQUIRE);
		if (q & 1u) {
			IODelay(50);
			continue;
		}
		uint32_t n = c->host_len;
		if (n > c->size) {
			return kIOReturnIOError;
		}
		if (n > cap) {
			*len = n;
			return kIOReturnNoSpace;
		}
		memcpy(dst, (const void *)(uintptr_t)fBuf, n);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&c->host_seq, __ATOMIC_RELAXED) == q) {
			*seq = q;
			*len = n;
			IOLockLock(fLock);
			fCnt[0]++;
			fCnt[1] += n;
			publish();
			IOLockUnlock(fLock);
			return kIOReturnSuccess;
		}
	}
	IOLockLock(fLock);
	fCnt[4]++;
	IOLockUnlock(fLock);
	return kIOReturnBusy;
}

/* buffer [1] (guest-written): the host copies it out at its next vsync */
IOReturn
UMClipboard::writeGuest(const uint8_t *src, uint32_t len)
{
	volatile struct umdisp_clip *c = &fShm->clip;
	if (len > c->size) {
		IOLockLock(fLock);
		fCnt[5]++;
		publish();
		IOLockUnlock(fLock);
		return kIOReturnNoSpace;
	}
	IOLockLock(fLock);
	uint32_t g = c->guest_seq;
	__atomic_store_n(&c->guest_seq, g | 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	memcpy((void *)(uintptr_t)(fBuf + c->size), src, len);
	c->guest_len = len;
	__atomic_store_n(&c->guest_seq, (g | 1u) + 1u, __ATOMIC_RELEASE);
	fCnt[2]++;
	fCnt[3] += len;
	publish();
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

class UMClipUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(UMClipUserClient)

public:
	virtual bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;

private:
	UMClipboard *fClip;
	bool fAllowed;
};

#undef super
#define super IOUserClient
OSDefineMetaClassAndStructors(UMClipUserClient, IOUserClient)

bool
UMClipUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (type != kUMClipOpenType || !super::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	/* the logged-in GUI session ("console", IOKitKeysPrivate.h kIOClientPrivilegeConsoleUser) or root */
	fAllowed = clientHasPrivilege(securityID, "console") == kIOReturnSuccess ||
	    clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
	return true;   /* start() refuses (and counts) a client that is not allowed */
}

bool
UMClipUserClient::start(IOService *provider)
{
	fClip = OSDynamicCast(UMClipboard, provider);
	if (!fClip) {
		return false;
	}
	if (!fAllowed) {
		char pname[32] = "?";
		proc_name(proc_selfpid(), pname, sizeof(pname));
		IOLog("UMClipboard: open refused for pid %d (%s): not the console user or root\n", proc_selfpid(), pname);
		fClip->countRefused();
		return false;
	}
	if (!super::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanFalse);
	return true;
}

IOReturn
UMClipUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

IOReturn
UMClipUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
    OSObject *target, void *reference)
{
	(void)dispatch;
	(void)target;
	(void)reference;
	if (!fClip) {
		return kIOReturnNotOpen;
	}
	switch (selector) {
	case 0: {   /* GetState */
		if (args->scalarOutputCount < 5) {
			return kIOReturnBadArgument;
		}
		fClip->getState(args->scalarOutput);
		args->scalarOutputCount = 5;
		return kIOReturnSuccess;
	}
	case 1: {   /* Read */
		IOMemoryDescriptor *md = args->structureOutputDescriptor;
		uint64_t cap64 = md ? md->getLength() : args->structureOutputSize;
		uint32_t cap = (uint32_t)(cap64 < fClip->clipSize() ? cap64 : fClip->clipSize());
		uint8_t *tmp = (uint8_t *)IOMallocData(cap ? cap : 1);
		if (!tmp) {
			return kIOReturnNoMemory;
		}
		uint32_t seq = 0, len = 0;
		IOReturn r = fClip->readHost(tmp, cap, &seq, &len);
		if (r == kIOReturnSuccess && md) {
			r = md->prepare(kIODirectionIn);
			if (r == kIOReturnSuccess) {
				r = md->writeBytes(0, tmp, len) == len ? kIOReturnSuccess : kIOReturnVMError;
				md->complete(kIODirectionIn);
			}
			args->structureOutputDescriptorSize = r == kIOReturnSuccess ? len : 0;
		} else if (r == kIOReturnSuccess) {
			memcpy(args->structureOutput, tmp, len);
			args->structureOutputSize = len;
		}
		IOFreeData(tmp, cap ? cap : 1);
		if (args->scalarOutputCount >= 2) {
			args->scalarOutput[0] = seq;
			args->scalarOutput[1] = len;
			args->scalarOutputCount = 2;
		}
		return r;
	}
	case 2: {   /* Write */
		IOMemoryDescriptor *md = args->structureInputDescriptor;
		uint64_t len64 = md ? md->getLength() : args->structureInputSize;
		if (len64 > fClip->clipSize()) {
			return fClip->writeGuest(NULL, (uint32_t)(len64 > 0xffffffffu ? 0xffffffffu : len64));   /* counts, refuses */
		}
		uint32_t len = (uint32_t)len64;
		if (!md) {
			return fClip->writeGuest((const uint8_t *)args->structureInput, len);
		}
		uint8_t *tmp = (uint8_t *)IOMallocData(len ? len : 1);
		if (!tmp) {
			return kIOReturnNoMemory;
		}
		IOReturn r = md->prepare(kIODirectionOut);
		if (r == kIOReturnSuccess) {
			r = md->readBytes(0, tmp, len) == len ? kIOReturnSuccess : kIOReturnVMError;
			md->complete(kIODirectionOut);
		}
		if (r == kIOReturnSuccess) {
			r = fClip->writeGuest(tmp, len);
		}
		IOFreeData(tmp, len ? len : 1);
		return r;
	}
	default:
		return kIOReturnUnsupported;
	}
}

class UMFramebuffer : public IOFramebuffer
{
	OSDeclareDefaultStructors(UMFramebuffer)

public:
	virtual IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;

	virtual IOReturn enableController(void) APPLE_KEXT_OVERRIDE;
	virtual const char *getPixelFormats(void) APPLE_KEXT_OVERRIDE;
	virtual IOItemCount getDisplayModeCount(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getDisplayModes(IODisplayModeID *allDisplayModes) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) APPLE_KEXT_OVERRIDE;
	virtual UInt64 getPixelFormatsForDisplayMode(IODisplayModeID mode, IOIndex depth) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
	    IOPixelInformation *pixelInfo) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) APPLE_KEXT_OVERRIDE;
	virtual IODeviceMemory *getApertureRange(IOPixelAperture aperture) APPLE_KEXT_OVERRIDE;
	virtual IODeviceMemory *getVRAMRange(void) APPLE_KEXT_OVERRIDE;
	virtual bool isConsoleDevice(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setCLUTWithEntries(IOColorEntry *colors, UInt32 index, UInt32 numEntries,
	    IOOptionBits options) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth, void *data) APPLE_KEXT_OVERRIDE;
	virtual IOItemCount getConnectionCount(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t *value) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t value) APPLE_KEXT_OVERRIDE;
	virtual bool hasDDCConnect(IOIndex connectIndex) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getDDCBlock(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType, IOOptionBits options,
	    UInt8 *data, IOByteCount *length) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerForInterruptType(IOSelect interruptType, IOFBInterruptProc proc, OSObject *target,
	    void *ref, void **interruptRef) APPLE_KEXT_OVERRIDE;
	virtual IOReturn unregisterInterrupt(void *interruptRef) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setInterruptState(void *interruptRef, UInt32 state) APPLE_KEXT_OVERRIDE;
	/* hardware cursor: the host's cursor plane (dev_display.h), composed host-side */
	virtual IOReturn getAttribute(IOSelect attribute, uintptr_t *value) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setCursorImage(void *cursorImage) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) APPLE_KEXT_OVERRIDE;
	/* scanout hook (umfb_scanout.h) */
	virtual IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *p1, void *p2,
	    void *p3, void *p4) APPLE_KEXT_OVERRIDE;

private:
	enum { kNumIrqTypes = 2 };   /* 0 = VBL, 1 = connect change */
	struct IrqSlot {
		IOFBInterruptProc proc;
		OSObject *target;
		void *ref;
		bool enabled;
	};

	struct um_dev_info fInfo;
	volatile struct umdisp_shm *fShm;
	bool fOpen;             /* display0 attached (start .. stop) */
	bool fEnabled;          /* enableController done: irq hooked */
	bool fBootDev;          /* display0 opened by the machine layer for the boot console */
	uint32_t fMode;              /* index into fShm->modes */
	IOInterruptEventSource *fIES;
	volatile uint32_t fPendingIrq;
	IrqSlot fIrq[kNumIrqTypes];
	uint64_t fHotplugSig;   /* hotplugSig() when IOFramebuffer last saw the connection */
	uint32_t fHotplugs;     /* connect changes delivered */
	uint32_t fConnChecks;   /* kConnectionChanged queries (connect changes IOFramebuffer processed) */
	uint32_t *fCursorStage; /* convertCursorImage output: UMDISP_CURSOR_MAX^2 straight-alpha ARGB, cursorWidth stride */
	bool fCursorValid;      /* the shm cursor image holds a converted cursor */
	bool fFrameDone;        /* um_framedone: the kernel wants to know whether somebody looks */
	UMClipboard *fClip;     /* dev_display.h 1.2 clipboard nub (a host with a viewer), else NULL */

	uint64_t hotplugSig(void) const;
	uint32_t fBootPref;     /* the preferred mode at start (width << 16 | height), before any viewer resize */
	uint32_t fPubPref;      /* the preferred mode last published */
	void publishPreferred(void);
	bool attachDisplay(void);
	void detachDisplay(void);
	static void hostIrq(void *refcon, uint32_t line);
	void handleIrq(IOInterruptEventSource *src, int count);
	void notifyHost(void);
	void tellViewer(void);
	void programPrimary(uint32_t modeIndex);
	bool modeIndex(IODisplayModeID id, uint32_t *idx);
	uint64_t fbPhys(void) const { return fInfo.shm_pa + fShm->fb_offset; }
};

#undef super
#define super IOFramebuffer
OSDefineMetaClassAndStructors(UMFramebuffer, IOFramebuffer)

/*
 * CoreDisplay classifies every IOFramebuffer by its class name (IOObjectCopyClass, case-insensitive substring):
 * "Intel" = IG, "AMD", "NVDA", "AppleParavirt" = APV; anything else is dropped. Its IOPresentment path (display
 * pipe flips, "useIOP") is taken only for a known vendor whose useIOP_on<vendor> preference is set (static read).
 * This empty subclass gives UMFramebuffer the APV name so that path can be enabled with useIOP_onAPV. A personality
 * IOClass can select it (build-kexts.sh UMFB_IOCLASS); no personality does.
 */
class UMAppleParavirtFramebuffer : public UMFramebuffer
{
	OSDeclareDefaultStructors(UMAppleParavirtFramebuffer)
};
OSDefineMetaClassAndStructors(UMAppleParavirtFramebuffer, UMFramebuffer)


/* mode IDs are 1-based indexes into umdisp_shm.modes[] (IODisplayModeID 0 is invalid) */
bool
UMFramebuffer::modeIndex(IODisplayModeID id, uint32_t *idx)
{
	if (!fShm || id < 1 || (uint32_t)id > fShm->nmodes) {
		return false;
	}
	*idx = (uint32_t)id - 1;
	return true;
}

IOService *
UMFramebuffer::probe(IOService *provider, SInt32 *score)
{
	IOService *r = super::probe(provider, score); /* == this on success */
	return (r != NULL && um_ops != NULL) ? r : NULL;
}

bool
UMFramebuffer::start(IOService *provider)
{
	bzero(&fInfo, sizeof(fInfo));
	fShm = NULL;
	fOpen = false;
	fEnabled = false;
	fBootDev = false;
	fIES = NULL;
	fPendingIrq = 0;
	fHotplugs = 0;
	fConnChecks = 0;
	fBootPref = fPubPref = 0;
	bzero(fIrq, sizeof(fIrq));
	fCursorValid = false;
	fClip = NULL;
	fFrameDone = false;
	fCursorStage = (uint32_t *)IOMallocData(UMDISP_CURSOR_MAX * UMDISP_CURSOR_MAX * 4);
	if (!attachDisplay()) {
		return false;
	}
	if (!super::start(provider)) {
		IOLog("UMFramebuffer: IOFramebuffer::start failed\n");
		detachDisplay();
		return false;
	}
	IOLog("UMFramebuffer: started on %s at uptime %llu ms: display0 %s, %u modes (current %ux%u), %u fbs x %u bytes at pa "
	    "%#llx\n", provider->getName(), um_uptime_ms(), fBootDev ? "(boot console)" : "(own)", fShm->nmodes,
	    fShm->modes[fMode].width,
	    fShm->modes[fMode].height, fShm->fb_count, fShm->fb_size, (unsigned long long)fbPhys());
	if (fShm->clip.size) {   /* a nub of ours: the clipboard agent opens it (UMClipUserClient) */
		UMClipboard *c = OSTypeAlloc(UMClipboard);
		if (c && c->init() && c->initClip(fShm, fInfo.shm_size) && c->attach(this)) {
			c->registerService();
			fClip = c;
			IOLog("UMFramebuffer: clipboard: %u bytes per direction (UMClipboard)\n", fShm->clip.size);
		} else {
			IOLog("UMFramebuffer: clipboard: bad layout (offset %#x size %u), off\n", fShm->clip.offset, fShm->clip.size);
			if (c) {
				c->release();
			}
		}
	}
	if (fShm->host_flags & UMDISP_HOST_RESIZE) {   /* 1.3: viewer resize; umresize follows "xnu-um,preferred-mode" */
		setProperty("xnu-um,viewer-resize", kOSBooleanTrue);
		publishPreferred();
		fBootPref = fPubPref;
		setProperty("xnu-um,viewer-resized", kOSBooleanFalse);
		IOLog("UMFramebuffer: viewer resize on (preferred %ux%u)\n", fBootPref >> 16, fBootPref & 0xffffu);
	}
	return true;
}

void
UMFramebuffer::stop(IOService *provider)
{
	if (fClip) {
		fClip->terminate(kIOServiceSynchronous);
		fClip->release();
		fClip = NULL;
	}
	if (fEnabled) {
		um_irq_unregister(fInfo.irq_line);
		fEnabled = false;
	}
	if (fIES) {
		getWorkLoop()->removeEventSource(fIES);
		fIES->release();
		fIES = NULL;
	}
	if (fFrameDone) {
		um_framedone_detach();
		fFrameDone = false;
	}
	detachDisplay();
	super::stop(provider);
	if (fCursorStage) {
		IOFreeData(fCursorStage, UMDISP_CURSOR_MAX * UMDISP_CURSOR_MAX * 4);
		fCursorStage = NULL;
	}
}

/* display0: the boot console's instance (the host has one display0 and refuses a second open), else our own */
bool
UMFramebuffer::attachDisplay(void)
{
	void *shm = NULL;
	int err = 0;
	if (um_bootfb_device != NULL && um_bootfb_device(&fInfo) && fInfo.type == UMDISP_DEV_TYPE) {
		fBootDev = true;
		shm = um_phystokv(fInfo.shm_pa);
	} else {
		fBootDev = false;
		err = um_kdev_open("display0", UMDISP_DEV_TYPE, &fInfo, &shm);
	}
	if (err || shm == NULL) {
		IOLog("UMFramebuffer: dev_open(display0) failed: %d\n", err);
		return false;
	}
	fShm = (volatile struct umdisp_shm *)shm;
	if (fShm->magic != UMDISP_MAGIC || (fShm->version >> 16) != (UMDISP_VERSION >> 16) || fShm->nmodes == 0 ||
	    fShm->nmodes > UMDISP_MAX_MODES) {
		IOLog("UMFramebuffer: bad display0 header (magic %#x version %#x)\n", fShm->magic, fShm->version);
		detachDisplay();
		return false;
	}
	fOpen = true;
	fMode = fShm->cur_mode < fShm->nmodes ? fShm->cur_mode : 0;
	char name[sizeof(fShm->name)];
	for (size_t i = 0; i < sizeof(name); i++) {
		name[i] = fShm->name[i]; /* volatile -> plain copy; a volatile char * would bind setProperty(bool) */
	}
	name[sizeof(name) - 1] = 0;
	setProperty("xnu-um,display", name);
	setProperty("xnu-um,boot-console", fBootDev);
	return true;
}

void
UMFramebuffer::detachDisplay(void)
{
	if (fShm != NULL && !fBootDev) {
		um_ops->dev_close(fInfo.dev_id);   /* the boot console keeps using its display0 */
	}
	fShm = NULL;
	fOpen = false;
}

/* from IOFramebuffer::open(), on the controller work loop's gate */
IOReturn
UMFramebuffer::enableController(void)
{
	if (!fOpen) {
		return kIOReturnNoDevice;
	}
	if (fEnabled) {
		return kIOReturnSuccess;
	}
	if (fIES == NULL) {
		fIES = IOInterruptEventSource::interruptEventSource(this,
		    OSMemberFunctionCast(IOInterruptEventSource::Action, this, &UMFramebuffer::handleIrq));
		if (fIES == NULL || getWorkLoop()->addEventSource(fIES) != kIOReturnSuccess) {
			IOLog("UMFramebuffer: enableController: no interrupt event source\n");
			return kIOReturnNoResources;
		}
	}
	if (um_irq_register(fInfo.irq_line, &UMFramebuffer::hostIrq, this) != 0) {
		IOLog("UMFramebuffer: enableController: irq %u busy\n", fInfo.irq_line);
		return kIOReturnNoResources;
	}
	fEnabled = true;
	fHotplugSig = hotplugSig();
	programPrimary(fMode);
	/* the host says with UMDISP_IRQ_FLAGS when a viewer comes or goes, also while
	   VSYNC is masked; the bit is in the mask before the first look at host_flags, so no change is missed */
	if (um_framedone_attach != NULL && um_framedone_attach(fInfo.dev_id, fShm)) {
		fFrameDone = true;
		__atomic_fetch_or(&fShm->irq_mask, UMDISP_IRQ_FLAGS, __ATOMIC_SEQ_CST);
		notifyHost();
		tellViewer();
	}
	IOLog("UMFramebuffer: enableController at uptime %llu ms: display0 %u modes, %ux%u, fb %u x %u bytes at pa %#llx, "
	    "irq %u\n", um_uptime_ms(), fShm->nmodes, fShm->modes[fMode].width, fShm->modes[fMode].height, fShm->fb_count,
	    fShm->fb_size,
	    (unsigned long long)fbPhys(), fInfo.irq_line);
	return kIOReturnSuccess;
}

void
UMFramebuffer::notifyHost(void)
{
	um_ops->dev_notify(fInfo.dev_id, UMDISP_QUEUE_CTRL);
}

/* on the work loop */
void
UMFramebuffer::tellViewer(void)
{
	um_framedone_viewer((__atomic_load_n(&fShm->host_flags, __ATOMIC_SEQ_CST) & UMDISP_HOST_VIEWER) != 0);
}

/* primary plane = fb buffer 0, packed rows (IOFramebuffer clients assume one linear aperture) */
void
UMFramebuffer::programPrimary(uint32_t idx)
{
	volatile struct umdisp_plane *p = &fShm->planes[UMDISP_PLANE_PRIMARY];
	p->format = UMDISP_FMT_XRGB8888;
	p->width = fShm->modes[idx].width;
	p->height = fShm->modes[idx].height;
	p->stride = fShm->modes[idx].width * 4;
	p->src_kind = UMDISP_SRC_FB;
	p->src = 0;
	p->x = 0;
	p->y = 0;
	p->enable = 1;
	fShm->cur_mode = idx;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	fShm->mode_gen = fShm->mode_gen + 1;
	p->req_gen = p->req_gen + 1;
	notifyHost();
}

/*
 * Primary plane from guest pages (an IOSurface the display pipe flips), see umfb_scanout.h. The sg table
 * lives in the display0 shm (sg_offset, sg_max entries); the host maps the runs zero-copy (display.c pages_remap).
 */
IOReturn
UMFramebuffer::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
	if (fn && fn->isEqualTo(UMFB_FN_SCANOUT_DONE)) {
		if (!fShm) {
			return kIOReturnNotReady;
		}
		uint32_t gen = (uint32_t)(uintptr_t)p1;
		return (int32_t)(fShm->planes[UMDISP_PLANE_PRIMARY].done_gen - gen) >= 0 ? kIOReturnSuccess : kIOReturnBusy;
	}
	if (fn && fn->isEqualTo(UMFB_FN_GET_MODE)) {
		struct umfb_mode *out = (struct umfb_mode *)p1;
		if (!out) {
			return kIOReturnBadArgument;
		}
		if (!fShm || !fOpen) {
			return kIOReturnNotReady;
		}
		const uint32_t i = fMode < fShm->nmodes ? fMode : 0;
		out->width = fShm->modes[i].width;
		out->height = fShm->modes[i].height;
		out->refresh_mhz = fShm->modes[i].refresh_mhz;
		out->width_mm = fShm->width_mm;
		out->height_mm = fShm->height_mm;
		out->preferred = (fShm->modes[i].flags & UMDISP_MODE_PREFERRED) ? 1u : 0u;
		out->max_width = fShm->max_width;
		out->max_height = fShm->max_height;
		return kIOReturnSuccess;
	}
	if (fn && fn->isEqualTo(UMFB_FN_DAMAGE)) {
		/* the ring's one producer is the caller (umfb_scanout.h): the entry first, then head (release) */
		const struct umfb_rect *r = (const struct umfb_rect *)p1;
		if (!r) {
			return kIOReturnBadArgument;
		}
		if (!fShm) {
			return kIOReturnNotReady;
		}
		volatile struct umdisp_damage *dm = &fShm->damage;
		const uint32_t head = dm->head;
		volatile struct umdisp_rect *e = &dm->ring[head % UMDISP_DAMAGE_RING];
		e->x0 = r->x0;
		e->y0 = r->y0;
		e->x1 = r->x1;
		e->y1 = r->y1;
		__atomic_store_n(&dm->head, head + 1, __ATOMIC_RELEASE);
		return kIOReturnSuccess;
	}
	if (!fn || !fn->isEqualTo(UMFB_FN_SET_SCANOUT)) {
		return super::callPlatformFunction(fn, wait, p1, p2, p3, p4);
	}
	/*
	 * display0 attached is enough: this path only writes the primary plane and the sg table in the shm and calls
	 * dev_notify; the host latches req_gen on its next tick whether or not anyone enabled the controller. Without
	 * enableController no handler is on our irq line: the host raises one only for irq_mask bits (set only by
	 * registerForInterruptType), and um_intr.c ignores a device line without a handler.
	 * macOS 27's WindowServer uses UMIOMFB only and never opens the IOFramebuffer (its SwapEnd: 0xe00002d8).
	 * A later enableController calls programPrimary and puts plane 0 back on the fb once (accepted).
	 */
	if (!fShm || !fOpen) {
		return kIOReturnNotReady;
	}
	const struct umfb_scanout *so = (const struct umfb_scanout *)p1;
	volatile struct umdisp_plane *p = &fShm->planes[UMDISP_PLANE_PRIMARY];
	if (!so) {
		programPrimary(fMode);
	} else {
		if (so->nsegs == 0 || so->nsegs > fShm->sg_max || so->width == 0 || so->height == 0 ||
		    so->stride < so->width * 4 || so->width > fShm->max_width || so->height > fShm->max_height) {
			return kIOReturnBadArgument;
		}
		uint64_t total = 0;
		/* sg_offset is 8-aligned (dev_display.h layout) */
		volatile struct umdisp_seg *sg = (volatile struct umdisp_seg *)((uintptr_t)fShm + fShm->sg_offset);
		for (uint32_t i = 0; i < so->nsegs; i++) {
			if ((so->segs[i].pa | so->segs[i].len) & PAGE_MASK) {
				return kIOReturnNotAligned;
			}
			sg[i].pa = so->segs[i].pa;
			sg[i].len = so->segs[i].len;
			total += so->segs[i].len;
		}
		if (total < (uint64_t)so->stride * so->height) {
			return kIOReturnBadArgument;
		}
		p->format = so->format;
		p->width = so->width;
		p->height = so->height;
		p->stride = so->stride;
		p->src_kind = UMDISP_SRC_PAGES;
		p->src = 0;
		p->sg_count = so->nsegs;
		p->x = 0;
		p->y = 0;
		p->enable = 1;
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		p->req_gen = p->req_gen + 1;
		notifyHost();
	}
	if (p2) {
		*(uint32_t *)p2 = p->req_gen;
	}
	return kIOReturnSuccess;
}

/* interrupt context: record, defer to the work loop */
void
UMFramebuffer::hostIrq(void *refcon, uint32_t line)
{
	(void)line;
	UMFramebuffer *self = (UMFramebuffer *)refcon;
	uint32_t st = __atomic_exchange_n(&self->fShm->irq_status, 0, __ATOMIC_ACQ_REL);
	__atomic_fetch_or(&self->fPendingIrq, st, __ATOMIC_ACQ_REL);
	if (self->fIES) {
		self->fIES->interruptOccurred(NULL, NULL, 0);
	}
}

void
UMFramebuffer::handleIrq(IOInterruptEventSource *src, int count)
{
	(void)src;
	(void)count;
	uint32_t st = __atomic_exchange_n(&fPendingIrq, 0, __ATOMIC_ACQ_REL);
	if (fFrameDone && fShm) {
		tellViewer();
	}
	if ((st & UMDISP_IRQ_VSYNC) && fIrq[0].enabled && fIrq[0].proc) {
		fIrq[0].proc(fIrq[0].target, fIrq[0].ref);
		if (fShm) {
			fShm->guest_vbl_delivered = fShm->guest_vbl_delivered + 1;   /* only this work loop writes them */
		}
	} else if ((st & UMDISP_IRQ_VSYNC) && fShm) {
		fShm->guest_vbl_dropped = fShm->guest_vbl_dropped + 1;
	}
	/*
	 * Connect change only when the connection really changed (connected / modes[]). A host that also
	 * flags HOTPLUG when it acknowledges our own mode switch must not look like a replug: IOFramebuffer
	 * would re-probe and WindowServer set the mode again, forever (IOFBSetDisplayModeAndDepth many times a
	 * second).
	 */
	/* A change that arrives while IOFramebuffer has the connect interrupt off is held (fHotplugSig keeps the old
	   value) and delivered when setInterruptState turns it back on: consuming it here would lose every viewer resize
	   after the first. */
	if ((st & UMDISP_IRQ_HOTPLUG) && fShm && (fShm->host_flags & UMDISP_HOST_RESIZE)) {
		publishPreferred();   /* the session's follower (umresize) wakes on the property change */
	}
	if ((st & UMDISP_IRQ_HOTPLUG) && fShm) {
		uint64_t sig = hotplugSig();
		if (sig != fHotplugSig && fIrq[1].enabled && fIrq[1].proc) {
			fHotplugSig = sig;
			fHotplugs++;
			IOLog("UMFramebuffer: connect change %u (%u modes)\n", fHotplugs, fShm->nmodes);
			fIrq[1].proc(fIrq[1].target, fIrq[1].ref);
		} else if (sig != fHotplugSig) {
			IOLog("UMFramebuffer: connect change held (connect interrupt %s)\n", fIrq[1].proc ? "disabled" : "unregistered");
		}
	}
}

/*
 * Viewer resize (dev_display.h 1.3, UMDISP_HOST_RESIZE): the host makes a viewer's SetDesktopSize the preferred
 * mode and flags HOTPLUG. Publish it as "xnu-um,preferred-mode" (width << 16 | height) and "xnu-um,viewer-resized"
 * (it is no longer the boot's), and tell interested clients (kIOMessageServicePropertyChange): the session's
 * follower (drivers/UMDisplay/clip/umresize.c) sleeps on that notification and switches the display. No polling.
 */
void
UMFramebuffer::publishPreferred(void)
{
	uint32_t n = fShm->nmodes < UMDISP_MAX_MODES ? fShm->nmodes : UMDISP_MAX_MODES, p = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (fShm->modes[i].flags & UMDISP_MODE_PREFERRED) {
			p = (fShm->modes[i].width & 0xffffu) << 16 | (fShm->modes[i].height & 0xffffu);
		}
	}
	if (p == fPubPref || !p) {
		return;
	}
	fPubPref = p;
	setProperty("xnu-um,preferred-mode", (unsigned long long)p, 32);
	if (fBootPref) {
		setProperty("xnu-um,viewer-resized", p != fBootPref ? kOSBooleanTrue : kOSBooleanFalse);
		messageClients(kIOMessageServicePropertyChange);
	}
}

/* FNV-1a over what a connect change means: connected + the mode list */
uint64_t
UMFramebuffer::hotplugSig(void) const
{
	uint64_t h = 0xcbf29ce484222325ULL;
	uint32_t n = fShm->nmodes < UMDISP_MAX_MODES ? fShm->nmodes : UMDISP_MAX_MODES;
	uint32_t v[4];
	v[0] = fShm->connected;
	v[1] = n;
	for (uint32_t k = 0; k < 2; k++) {
		h = (h ^ v[k]) * 0x100000001b3ULL;
	}
	for (uint32_t i = 0; i < n; i++) {
		v[0] = fShm->modes[i].width;
		v[1] = fShm->modes[i].height;
		v[2] = fShm->modes[i].refresh_mhz;
		v[3] = fShm->modes[i].flags;
		for (uint32_t k = 0; k < 4; k++) {
			h = (h ^ v[k]) * 0x100000001b3ULL;
		}
	}
	return h;
}

const char *
UMFramebuffer::getPixelFormats(void)
{
	return IO32BitDirectPixels;
}

IOItemCount
UMFramebuffer::getDisplayModeCount(void)
{
	return fShm ? fShm->nmodes : 0;
}

IOReturn
UMFramebuffer::getDisplayModes(IODisplayModeID *all)
{
	if (!fShm) {
		return kIOReturnNotReady;
	}
	for (uint32_t i = 0; i < fShm->nmodes; i++) {
		all[i] = (IODisplayModeID)(i + 1);
	}
	return kIOReturnSuccess;
}

IOReturn
UMFramebuffer::getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info)
{
	uint32_t i;
	if (!modeIndex(mode, &i)) {
		return kIOReturnBadArgument;
	}
	bzero(info, sizeof(*info));
	info->nominalWidth = fShm->modes[i].width;
	info->nominalHeight = fShm->modes[i].height;
	info->refreshRate = (IOFixed1616)(((uint64_t)fShm->modes[i].refresh_mhz << 16) / 1000);
	info->maxDepthIndex = 0;
	info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag |
	    ((fShm->modes[i].flags & UMDISP_MODE_PREFERRED) ? kDisplayModeDefaultFlag : 0);
	info->imageWidth = (UInt16)fShm->width_mm;
	info->imageHeight = (UInt16)fShm->height_mm;
	return kIOReturnSuccess;
}

UInt64
UMFramebuffer::getPixelFormatsForDisplayMode(IODisplayModeID mode, IOIndex depth)
{
	(void)mode;
	(void)depth;
	return 1;   /* bit 0: the first (only) entry of getPixelFormats() */
}

IOReturn
UMFramebuffer::getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi)
{
	uint32_t i;
	if (!modeIndex(mode, &i) || depth != 0 || aperture != kIOFBSystemAperture) {
		return kIOReturnUnsupportedMode;
	}
	bzero(pi, sizeof(*pi));
	pi->activeWidth = fShm->modes[i].width;
	pi->activeHeight = fShm->modes[i].height;
	pi->bytesPerRow = fShm->modes[i].width * 4;
	pi->bytesPerPlane = 0;
	strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof(pi->pixelFormat));
	pi->pixelType = kIORGBDirectPixels;
	pi->componentMasks[0] = 0x00ff0000;
	pi->componentMasks[1] = 0x0000ff00;
	pi->componentMasks[2] = 0x000000ff;
	pi->bitsPerPixel = 32;
	pi->componentCount = 3;
	pi->bitsPerComponent = 8;
	return kIOReturnSuccess;
}

IOReturn
UMFramebuffer::getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth)
{
	if (mode) {
		*mode = (IODisplayModeID)(fMode + 1);
	}
	if (depth) {
		*depth = 0;
	}
	return kIOReturnSuccess;
}

IOReturn
UMFramebuffer::getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth)
{
	return getCurrentDisplayMode(mode, depth);
}

IOReturn
UMFramebuffer::setDisplayMode(IODisplayModeID mode, IOIndex depth)
{
	uint32_t i;
	if (!modeIndex(mode, &i) || depth != 0) {
		return kIOReturnUnsupportedMode;
	}
	if ((uint64_t)fShm->modes[i].width * 4 * fShm->modes[i].height > fShm->fb_size) {
		return kIOReturnNoSpace;
	}
	fMode = i;
	programPrimary(i);
	return kIOReturnSuccess;
}

IOReturn
UMFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info)
{
	uint32_t i;
	if (!modeIndex(mode, &i)) {
		return kIOReturnBadArgument;
	}
	bzero(info, sizeof(*info));
	info->appleTimingID = kIOTimingIDInvalid;
	/* the same timing as the host's EDID detailed timings (umdisp_mode_timing, dev_display.h) */
	IODetailedTimingInformationV2 *t = &info->detailedInfo.v2;
	struct umdisp_mode m = { fShm->modes[i].width, fShm->modes[i].height, fShm->modes[i].refresh_mhz, 0 };
	struct umdisp_timing ut;
	umdisp_mode_timing(&m, &ut);
	t->horizontalActive = ut.hactive;
	t->horizontalBlanking = ut.hblank;
	t->horizontalSyncOffset = ut.hsync_off;
	t->horizontalSyncPulseWidth = ut.hsync_width;
	t->verticalActive = ut.vactive;
	t->verticalBlanking = ut.vblank;
	t->verticalSyncOffset = ut.vsync_off;
	t->verticalSyncPulseWidth = ut.vsync_width;
	t->pixelClock = ut.pixel_clock_hz;
	t->minPixelClock = t->maxPixelClock = t->pixelClock;
	t->horizontalSyncConfig = kIOSyncPositivePolarity;
	t->verticalSyncConfig = kIOSyncPositivePolarity;
	info->flags = kIODetailedTimingValid;
	return kIOReturnSuccess;
}

IODeviceMemory *
UMFramebuffer::getApertureRange(IOPixelAperture aperture)
{
	if (!fShm || aperture != kIOFBSystemAperture) {
		return NULL;
	}
	/* The current mode's pixels only, page-rounded; IOFramebuffer asks again after every mode set. The full
	   fb_size (sized for the largest mode) would make WindowServer's mapping touch all 8 MB at enable: resident,
	   all-zero pages past the picture. getVRAMRange still reports the whole buffer. */
	uint32_t m = fMode < fShm->nmodes ? fMode : 0;
	uint64_t used = (uint64_t)fShm->modes[m].width * 4 * fShm->modes[m].height;
	used = (used + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	return IODeviceMemory::withRange(fbPhys(), used && used < fShm->fb_size ? (IOByteCount)used : fShm->fb_size);
}

IODeviceMemory *
UMFramebuffer::getVRAMRange(void)
{
	if (!fShm) {
		return NULL;
	}
	return IODeviceMemory::withRange(fbPhys(), (IOByteCount)fShm->fb_size * fShm->fb_count);
}

bool
UMFramebuffer::isConsoleDevice(void)
{
	return fBootDev;   /* the kernel's video console (PE_state.video) draws into our fb 0 */
}

IOReturn
UMFramebuffer::setCLUTWithEntries(IOColorEntry *colors, UInt32 index, UInt32 numEntries, IOOptionBits options)
{
	(void)colors; (void)index; (void)numEntries; (void)options;
	return kIOReturnSuccess;
}

IOReturn
UMFramebuffer::setGammaTable(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth, void *data)
{
	(void)channelCount; (void)dataCount; (void)dataWidth; (void)data;
	return kIOReturnSuccess;   /* WindowServer retries forever on failure (UniXNU GopFramebuffer note) */
}

IOItemCount
UMFramebuffer::getConnectionCount(void)
{
	return 1;
}

IOReturn
UMFramebuffer::getAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t *value)
{
	if (connectIndex != 0) {
		return kIOReturnBadArgument;
	}
	switch (attribute) {
	case kConnectionEnable:
	case kConnectionCheckEnable:
		if (value) {
			*value = fShm && fShm->connected;
		}
		return kIOReturnSuccess;
	case kConnectionFlags:
		if (value) {
			*value = kIOConnectionBuiltIn;
		}
		return kIOReturnSuccess;
	case kConnectionSupportsHLDDCSense:
		return (fShm && fShm->edid_size >= 128) ? kIOReturnSuccess : kIOReturnUnsupported;
	case kConnectionChanged:
		/* IOFramebuffer::processConnectChange asks this once per connect change it processes, before it re-reads
		   the modes: nothing to probe here (modes[] and the EDID are already in shared memory); logged so a
		   delivered but unprocessed change shows */
		fConnChecks++;
		IOLog("UMFramebuffer: IOFramebuffer processes connect change (%u of %u delivered)\n", fConnChecks, fHotplugs);
		return kIOReturnSuccess;
	default:
		return super::getAttributeForConnection(connectIndex, attribute, value);
	}
}

IOReturn
UMFramebuffer::setAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t value)
{
	if (connectIndex == 0 && attribute == kConnectionPower && fShm) {
		fShm->blank = value ? 0 : 1;
		notifyHost();
		return kIOReturnSuccess;
	}
	return super::setAttributeForConnection(connectIndex, attribute, value);
}

bool
UMFramebuffer::hasDDCConnect(IOIndex connectIndex)
{
	return connectIndex == 0 && fShm && fShm->edid_size >= 128;
}

IOReturn
UMFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType, IOOptionBits options,
    UInt8 *data, IOByteCount *length)
{
	(void)blockType;
	(void)options;
	if (!hasDDCConnect(connectIndex) || blockNumber < 1 || !data || !length) {
		return kIOReturnUnsupported;
	}
	uint32_t off = (blockNumber - 1) * 128;
	if (off + 128 > fShm->edid_size || off + 128 > sizeof(fShm->edid) || *length < 128) {
		return kIOReturnBadArgument;
	}
	for (uint32_t i = 0; i < 128; i++) {
		data[i] = fShm->edid[off + i];
	}
	*length = 128;
	return kIOReturnSuccess;
}

IOReturn
UMFramebuffer::registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **iref)
{
	int k = (type == kIOFBVBLInterruptType) ? 0 : (type == kIOFBConnectInterruptType) ? 1 : -1;
	if (k < 0) {
		return kIOReturnUnsupported;
	}
	fIrq[k].proc = proc;
	fIrq[k].target = target;
	fIrq[k].ref = ref;
	fIrq[k].enabled = true;
	*iref = &fIrq[k];
	if (fShm) {
		__atomic_fetch_or(&fShm->irq_mask, k == 0 ? UMDISP_IRQ_VSYNC : UMDISP_IRQ_HOTPLUG, __ATOMIC_ACQ_REL);
		notifyHost();
	}
	return kIOReturnSuccess;
}

IOReturn
UMFramebuffer::unregisterInterrupt(void *iref)
{
	IrqSlot *s = (IrqSlot *)iref;
	if (s != &fIrq[0] && s != &fIrq[1]) {
		return kIOReturnBadArgument;
	}
	s->enabled = false;
	s->proc = NULL;
	if (fShm) {
		__atomic_fetch_and(&fShm->irq_mask, ~(s == &fIrq[0] ? UMDISP_IRQ_VSYNC : UMDISP_IRQ_HOTPLUG), __ATOMIC_ACQ_REL);
	}
	return kIOReturnSuccess;
}

IOReturn
UMFramebuffer::setInterruptState(void *iref, UInt32 state)
{
	IrqSlot *s = (IrqSlot *)iref;
	if (s != &fIrq[0] && s != &fIrq[1]) {
		return kIOReturnBadArgument;
	}
	s->enabled = state != 0;
	if (s == &fIrq[1] && s->enabled && s->proc && fShm && fIES && hotplugSig() != fHotplugSig) {
		__atomic_fetch_or(&fPendingIrq, UMDISP_IRQ_HOTPLUG, __ATOMIC_ACQ_REL);   /* a held connect change */
		fIES->interruptOccurred(NULL, NULL, 0);
	}
	/* the host raises an interrupt only for bits in irq_mask: a disabled VBL handler must not cost a host
	   interrupt, a guest wakeup and a work-loop pass 60 times a second */
	if (fShm && s->proc && vblMaskFollowsState()) {
		uint32_t bit = s == &fIrq[0] ? UMDISP_IRQ_VSYNC : UMDISP_IRQ_HOTPLUG;
		if (s->enabled) {
			__atomic_fetch_or(&fShm->irq_mask, bit, __ATOMIC_ACQ_REL);
			notifyHost();
		} else {
			__atomic_fetch_and(&fShm->irq_mask, ~bit, __ATOMIC_ACQ_REL);
		}
	}
	return kIOReturnSuccess;
}

/*
 * Hardware cursor. IOFramebuffer's own path (IOGraphics-600 IOFramebuffer.cpp): with
 * kIOHardwareCursorAttribute set it calls setCursorImage(frame) when the cursor image changes and setCursorState(x, y)
 * on every move, with x/y already the top-left of the converted image (hotspot and its padding applied). Without it,
 * every move is a software lift/drop in the framebuffer: framebuffer writes, host damage, and a full-surface sink
 * frame for a pointer move. Here a move is a few plane fields in shared memory, latched by the host at its next vsync
 * (no doorbell); the host composes the cursor (PNG rows, SDL) or hands it to the viewer separately (umshare).
 */
IOReturn
UMFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value)
{
	if (attribute == kIOHardwareCursorAttribute && value) {
		*value = (hwCursorOn() && fCursorStage) ? 1 : 0;   /* kIOFBHWCursorSupported */
		return kIOReturnSuccess;
	}
	return super::getAttribute(attribute, value);
}

IOReturn
UMFramebuffer::setCursorImage(void *cursorImage)
{
	if (!fShm || !fCursorStage || !hwCursorOn()) {
		return kIOReturnUnsupported;
	}
	IOHardwareCursorDescriptor desc;
	IOHardwareCursorInfo info;
	bzero(&desc, sizeof(desc));
	bzero(&info, sizeof(info));
	desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
	desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
	desc.width = desc.height = UMDISP_CURSOR_MAX;
	desc.bitDepth = 32;                 /* direct ARGB; no inverting pixels: such cursors stay software */
	info.majorVersion = kHardwareCursorInfoMajorVersion;
	info.minorVersion = kHardwareCursorInfoMinorVersion;
	info.hardwareCursorData = (UInt8 *)fCursorStage;
	volatile struct umdisp_plane *c = &fShm->planes[UMDISP_PLANE_CURSOR];
	if (!convertCursorImage(cursorImage, &desc, &info) || !info.cursorWidth || !info.cursorHeight ||
	    info.cursorWidth > UMDISP_CURSOR_MAX || info.cursorHeight > UMDISP_CURSOR_MAX) {
		fCursorValid = false;
		c->enable = 0;
		c->req_gen = c->req_gen + 1;
		return kIOReturnUnsupported;
	}
	/* rows of cursorWidth straight-alpha pixels -> the shm image: premultiplied, stride UMDISP_CURSOR_MAX */
	uint32_t w = info.cursorWidth, h = info.cursorHeight;
	volatile uint32_t *dst = (volatile uint32_t *)(volatile void *)((volatile uint8_t *)fShm + fShm->cursor_offset);
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint32_t p = fCursorStage[y * w + x], a = p >> 24;
			uint32_t r = ((p >> 16) & 0xff) * a / 255, g = ((p >> 8) & 0xff) * a / 255, b = (p & 0xff) * a / 255;
			dst[y * UMDISP_CURSOR_MAX + x] = a << 24 | r << 16 | g << 8 | b;
		}
	}
	c->format = UMDISP_FMT_ARGB8888;
	c->width = w;
	c->height = h;
	c->stride = UMDISP_CURSOR_MAX * 4;
	c->hot_x = 0;                       /* setCursorState positions are top-left already */
	c->hot_y = 0;
	fCursorValid = true;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	c->req_gen = c->req_gen + 1;
	return kIOReturnSuccess;
}

IOReturn
UMFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible)
{
	if (!fShm || !hwCursorOn()) {
		return kIOReturnUnsupported;
	}
	volatile struct umdisp_plane *c = &fShm->planes[UMDISP_PLANE_CURSOR];
	c->x = x;
	c->y = y;
	c->enable = (visible && fCursorValid) ? 1 : 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	c->req_gen = c->req_gen + 1;
	return kIOReturnSuccess;
}

#endif /* __x86_64__ */
