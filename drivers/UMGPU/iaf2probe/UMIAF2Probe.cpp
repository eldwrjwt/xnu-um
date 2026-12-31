/*
 * UMIAF2Probe: F1 (host/backends/gpu/DISPLAYPIPE.md sections 10-11). An IOAcceleratorFamily2 vendor driver on
 * IOResources, modeled on Apple's AppleParavirtAccelerator, declared from the generated
 * third_party/IOAccelFamily2/IOAccelFamily2.h.
 *
 * Step 3 goal: the family starts, its display machine finds UMFramebuffer and publishes a display pipe, so
 * CoreDisplay's IOP path (UMFB_IOCLASS=UMAppleParavirtFramebuffer + useIOP_onAPV) opens it.
 * Step 4: submitTransaction points the UMFramebuffer primary plane at the transaction's IOSurface pages.
 *
 * There is no GPU command stream behind this accelerator (UMGPU's own slots do the GPU work), so:
 *   - stamps live in one kernel page; writeStamp completes at once by storing the value;
 *   - tasks get an IORangeAllocator for a 16 GiB GPU VA space, as paravirt's do, with nothing behind it.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <IOAccelFamily2.h>
#include <AppleGraphicsDeviceControl.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORangeAllocator.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <um/dev_display.h>
#include "../../UMDisplay/umfb_scanout.h"

#define LOG(fmt, ...) IOLog("UMIAF2: " fmt "\n", ##__VA_ARGS__)
#define OK(r) ((uint8_t)(r) != 0) /* family bool results come back in al */

class UMIAF2Probe;

/*
 * ---- the GPU device: an AGDC (AppleGraphicsDeviceControl) on IOResources ----
 * AppleGPUWrangler makes one GPU of the services below one root, and an AGDC is such a root. IOPresentment (and so
 * CoreDisplay's display pipes) needs the GPU's AGDC for vendor information and GPU capabilities. UMFramebuffer (F1
 * builds) and UMIAF2Probe attach here. The answers are those of Apple's AppleParavirtGPUControl (static read,
 * DISPLAYPIPE.md section 13): vendor "AppleParavirt" 0x106b:0xeeee, one framebuffer, init flags 3; the
 * framebuffer and accelerator come from matching, not from the flags. Attributes it does not know: unsupported.
 */
class UMDisplayDevice : public AppleGraphicsDeviceControl
{
	OSDeclareDefaultStructors(UMDisplayDevice)
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	iaf2_ret_t vendor_doDeviceAttribute(unsigned int attr, unsigned long *in, unsigned long inSize, unsigned long *out,
	    unsigned long *outSize, IOExternalMethodArguments *args) APPLE_KEXT_OVERRIDE;

private:
	enum { kFramebuffers = 1 };
	uint32_t fInitFlags;
	uint32_t fLogged;
};
OSDefineMetaClassAndStructors(UMDisplayDevice, AppleGraphicsDeviceControl)

bool
UMDisplayDevice::start(IOService *provider)
{
	fInitFlags = 3;
	setProperty("model", "xnu-um display device");
	// IOPresentment keys every accelerator, framebuffer and AGDC service by the nearest ancestor whose "class-code"
	// is a display class (0x030000 etc., read little-endian), else by its own regID (DISPLAYPIPE.md section 13).
	// Our accel and fb sit below this nub, so tagging it as a VGA-class display device gives all three one key;
	// without it the fb finds no AGDC and IOServiceOpen(0) fails with 0x10000003.
	static const uint8_t kClassCode[4] = { 0x00, 0x00, 0x03, 0x00 };
	setProperty("class-code", (void *)kClassCode, sizeof(kClassCode));
	bool ok = AppleGraphicsDeviceControl::start(provider);
	LOG("display device (AGDC) on %s: %s", provider->getName(), ok ? "started" : "failed");
	return ok;
}

iaf2_ret_t
UMDisplayDevice::vendor_doDeviceAttribute(unsigned int attr, unsigned long *in, unsigned long inSize, unsigned long *out,
    unsigned long *outSize, IOExternalMethodArguments *args)
{
	size_t osz = outSize ? *outSize : 0;
	uint8_t *o = (uint8_t *)out;
	IOReturn r = kIOReturnUnsupported;
	switch (attr) {
	case 1:   /* vendor information, 0x2c bytes */
		if (osz == 0x2c && o) {
			bzero(o, 0x2c);
			*(uint32_t *)(void *)o = 0x10000;
			strlcpy((char *)o + 4, "AppleParavirt", 16);
			*(uint16_t *)(void *)(o + 0x24) = 0x106b;
			*(uint16_t *)(void *)(o + 0x26) = 0xeeee;
			*(uint32_t *)(void *)(o + 0x28) = 2;
			r = kIOReturnSuccess;
		}
		break;
	case 3:   /* init flags: get (4-byte out) or set (4-byte in; our services come from matching: recorded only) */
		if (osz == 4 && o) {
			*(uint32_t *)(void *)o = fInitFlags;
			r = kIOReturnSuccess;
		} else if (inSize == 4 && in) {
			fInitFlags &= *(uint32_t *)(void *)in;
			r = kIOReturnSuccess;
		}
		break;
	case 0x921:   /* GPU capabilities, 0xb0 bytes */
		if (osz == 0xb0 && o) {
			bzero(o, 0xb0);
			*(uint64_t *)(void *)(o + 0x08) = 1;
			*(uint32_t *)(void *)(o + 0x1c) = 0x500;
			*(uint32_t *)(void *)(o + 0x20) = 0x400;
			*(uint32_t *)(void *)(o + 0x44) = 0x500;
			*(uint32_t *)(void *)(o + 0x54) = 0x400;
			*(uint32_t *)(void *)(o + 0x84) = 1;
			r = kIOReturnSuccess;
		}
		break;
	case 0x980:   /* framebuffer topology, 0xdc bytes. The pointers at 0x34 (provider) and 0x3c (fbs) are filled for every
	                 caller: for user clients the AGDC base turns them into registry IDs before the copy-out (System KC
	                 0x13d3d9c6), and IOPresentment opens each fb by that ID (DISPLAYPIPE.md section 13) */
		if (osz == 0xdc && o) {
			uint64_t mask = (uint64_t)((~(0xffffffffu << kFramebuffers)) << 1);
			bzero(o, 0xdc);
			for (int i = 0; i < 4; i++)
				*(uint64_t *)(void *)(o + 8 * i) = mask;
			for (int i = 0; i < 5; i++)
				*(uint32_t *)(void *)(o + 0x20 + 4 * i) = kFramebuffers;
			*(uint64_t *)(void *)(o + 0x34) = (uint64_t)(uintptr_t)getProvider();
			OSIterator *it = getClientIterator();
			OSObject *c;
			while (it && (c = it->getNextObject()))
				if (OSDynamicCast(IOFramebuffer, c)) {
					*(uint64_t *)(void *)(o + 0x3c) = (uint64_t)(uintptr_t)c;
					break;
				}
			OSSafeReleaseNULL(it);
			r = kIOReturnSuccess;
		}
		break;
	}
	if (fLogged < 32) {
		fLogged++;
		LOG("AGDC attribute %#x in %lu out %zu%s -> %#x", attr, inSize, osz, args ? " (user)" : "", r);
	}
	return r;
}

/* ---- event machine: stamps in one page, completed immediately ---- */
class UMIAF2EventMachine : public IOAccelEventMachineFast2
{
	OSDeclareDefaultStructors(UMIAF2EventMachine)
public:
	iaf2_ret_t init(IOGraphicsAccelerator2 *a, unsigned int n, int i) APPLE_KEXT_OVERRIDE;
	iaf2_ret_t writeStamp(int idx, vendevtCommandRec *, unsigned int value) APPLE_KEXT_OVERRIDE;
	iaf2_ret_t prepareBarrier(vendevtBarrierRec *) APPLE_KEXT_OVERRIDE { return 0; }
	iaf2_ret_t completeBarrier(vendevtBarrierRec *) APPLE_KEXT_OVERRIDE { return 1; }
	iaf2_ret_t writeBarrierElement(vendevtBarrierRec *, int, unsigned int) APPLE_KEXT_OVERRIDE { return 0; }
	volatile uint32_t *fStamps;
};
OSDefineMetaClassAndStructors(UMIAF2EventMachine, IOAccelEventMachineFast2)

/* ---- task: GPU VA range allocator, page 0 reserved (paravirt: AppleParavirtTask::init) ---- */
class UMIAF2Task : public IOAccelTask
{
	OSDeclareDefaultStructors(UMIAF2Task)
public:
	bool initWith(IOGraphicsAccelerator2 *a)
	{
		IORangeAllocator *ra = IORangeAllocator::withRange(0x400000000ULL - 1, 0x1000, 0x400, 0);
		if (!ra)
			return false;
		ra->allocateRange(0, 0x1000);
		bool ok = OK(IOAccelTask::init(a, 1, &ra));
		if (ra)
			ra->release();
		return ok;
	}
};
OSDefineMetaClassAndStructors(UMIAF2Task, IOAccelTask)

/* ---- display machine and pipe over UMFramebuffer ---- */
class UMIAF2DisplayMachine : public IOAccelDisplayMachine
{
	OSDeclareDefaultStructors(UMIAF2DisplayMachine)
public:
	iaf2_ret_t displayModeWillChange() APPLE_KEXT_OVERRIDE { return 1; }
	iaf2_ret_t displayModeDidChange() APPLE_KEXT_OVERRIDE { return 1; }
	iaf2_ret_t found_framebuffer(IOFramebuffer *fb) APPLE_KEXT_OVERRIDE
	{
		iaf2_ret_t r = IOAccelDisplayMachine::found_framebuffer(fb);
		LOG("display machine: found_framebuffer %s -> %#llx", fb ? fb->getMetaClass()->getClassName() : "-",
		    (unsigned long long)r);
		return r;
	}
};
OSDefineMetaClassAndStructors(UMIAF2DisplayMachine, IOAccelDisplayMachine)

/*
 * Resource (IOAccelResource2): the family creates one per display pipe at pipe init (createResource(NULL, 0x40)),
 * and one per client resource later. Pure slots as AppleParavirtResource implements them; paging is not modelled
 * (no GPU page tables: memory is host-shared).
 */
class UMIAF2Resource : public IOAccelResource2
{
	OSDeclareDefaultStructors(UMIAF2Resource)
public:
	iaf2_ret_t rebuildPagingBuffer() APPLE_KEXT_OVERRIDE { return 0; }
	iaf2_ret_t getLevelOffset(unsigned char, unsigned char, int *o) APPLE_KEXT_OVERRIDE
	{
		if (o)
			*o = 0;
		return 0;
	}
	iaf2_ret_t getBackingLevelOffset(unsigned char, unsigned char, int *o) APPLE_KEXT_OVERRIDE
	{
		if (o)
			*o = 0;
		return 0;
	}
	iaf2_ret_t calculateIOSurfaceDeviceCacheVRAMBytes(unsigned long long *alloc, unsigned long long *bpr)
	    APPLE_KEXT_OVERRIDE;
	iaf2_ret_t addToAperture() APPLE_KEXT_OVERRIDE { return 0; }
	iaf2_ret_t removeFromAperture() APPLE_KEXT_OVERRIDE { return 0; }
	iaf2_ret_t getApertureMemoryDescriptor(unsigned long long *) APPLE_KEXT_OVERRIDE { return 0; }
};
OSDefineMetaClassAndStructors(UMIAF2Resource, IOAccelResource2)

/*
 * IOSurface.kext and family members we call (non-virtual, exported; return types from their x86_64 code: the
 * getters return 32-bit values in eax, so only the low half is used).
 */
class IOSurface : public OSObject
{
public:
	IOMemoryDescriptor *getMemoryDescriptor() const;
	uint64_t getWidth() const;
	uint64_t getHeight() const;
	uint64_t getBytesPerRow() const;
	uint64_t getPixelFormat() const;
	uint64_t getSurfaceID() const;
	uint64_t getAllocSize() const;
};
class IOAccelDisplayPipeTransaction2 : public OSObject
{
public:
	IOSurface *getPlaneIOSurface(unsigned int plane, unsigned int index) const;
};

/* as AppleParavirtResource: the resource's IOSurface (family private at +0xe0, surface at +0x10 there) */
iaf2_ret_t
UMIAF2Resource::calculateIOSurfaceDeviceCacheVRAMBytes(unsigned long long *alloc, unsigned long long *bpr)
{
	uintptr_t priv = *(uintptr_t *)((uintptr_t)this + 0xe0);
	IOSurface *sf = priv ? *(IOSurface **)(priv + 0x10) : nullptr;
	if (bpr)
		*bpr = sf ? (uint32_t)sf->getBytesPerRow() : 0;
	if (alloc)
		*alloc = sf ? sf->getAllocSize() : 0;
	return 0;
}

/*
 * The flip (F1 step 4): a transaction names an IOSurface for plane 0; its own pages (wired here) become the
 * UMFramebuffer primary plane (UMDISP_SRC_PAGES), which the host scans out zero-copy. A flip is complete once the
 * host latched it (plane done_gen). Pages of a surface are released once a later flip is latched.
 */
class UMIAF2DisplayPipe : public IOAccelDisplayPipe
{
	OSDeclareDefaultStructors(UMIAF2DisplayPipe)
public:
	iaf2_ret_t init(IOGraphicsAccelerator2 *a, IOAccelDisplayMachine *dm, IOFramebuffer *fb, unsigned int i)
	    APPLE_KEXT_OVERRIDE;
	iaf2_ret_t submitTransaction(IOAccelDisplayPipeTransaction2 *t) APPLE_KEXT_OVERRIDE;
	iaf2_ret_t isTransactionComplete(IOAccelDisplayPipeTransaction2 *t) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;

private:
	enum { kHeld = 4, kMaxSegs = 4096 };
	struct Held { IOMemoryDescriptor *md; uint32_t gen; };
	bool done(uint32_t gen);
	void reap(void);
	IOFramebuffer *fFB;
	const OSSymbol *fSetSym, *fDoneSym;
	struct umfb_scanout_seg *fSegs;
	Held fHeld[kHeld];
	uint32_t fNHeld;
	IOAccelDisplayPipeTransaction2 *fLastT;
	uint32_t fLastGen;
	uint64_t fSubmits, fFlips, fBytes, fEarly;
};
OSDefineMetaClassAndStructors(UMIAF2DisplayPipe, IOAccelDisplayPipe)

iaf2_ret_t
UMIAF2DisplayPipe::init(IOGraphicsAccelerator2 *a, IOAccelDisplayMachine *dm, IOFramebuffer *fb, unsigned int i)
{
	iaf2_ret_t r = IOAccelDisplayPipe::init(a, dm, fb, i);
	LOG("display pipe %u: init on %s -> %#llx", i, fb ? fb->getMetaClass()->getClassName() : "-",
	    (unsigned long long)r);
	if (!OK(r))
		return r;
	fFB = fb;
	fSetSym = OSSymbol::withCStringNoCopy(UMFB_FN_SET_SCANOUT);
	fDoneSym = OSSymbol::withCStringNoCopy(UMFB_FN_SCANOUT_DONE);
	fSegs = (struct umfb_scanout_seg *)IOMallocData(kMaxSegs * sizeof(*fSegs));
	return fSetSym && fDoneSym && fSegs ? r : 0;
}

bool
UMIAF2DisplayPipe::done(uint32_t gen)
{
	return fFB && fFB->callPlatformFunction(fDoneSym, false, (void *)(uintptr_t)gen, NULL, NULL, NULL) ==
	    kIOReturnSuccess;
}

/* release every held surface older than the newest latched one */
void
UMIAF2DisplayPipe::reap(void)
{
	int newest = -1;
	for (uint32_t i = 0; i < fNHeld; i++)
		if (done(fHeld[i].gen))
			newest = (int)i;
	if (newest <= 0)
		return;
	for (int i = 0; i < newest; i++) {
		fHeld[i].md->complete();
		fHeld[i].md->release();
	}
	for (uint32_t i = newest; i < fNHeld; i++)
		fHeld[i - newest] = fHeld[i];
	fNHeld -= newest;
}

iaf2_ret_t
UMIAF2DisplayPipe::submitTransaction(IOAccelDisplayPipeTransaction2 *t)
{
	fSubmits++;
	IOSurface *sf = t ? t->getPlaneIOSurface(0, 0) : nullptr;
	IOMemoryDescriptor *md = sf ? sf->getMemoryDescriptor() : nullptr;
	if (!md) {
		if (fSubmits <= 8)
			LOG("display pipe: transaction #%llu without a plane-0 surface", (unsigned long long)fSubmits);
		fLastT = t;
		fLastGen = 0;
		return kIOReturnSuccess;
	}
	struct umfb_scanout so = {};
	so.width = (uint32_t)sf->getWidth();
	so.height = (uint32_t)sf->getHeight();
	so.stride = (uint32_t)sf->getBytesPerRow();
	uint32_t pf = (uint32_t)sf->getPixelFormat();
	so.format = UMDISP_FMT_XRGB8888;   /* 'BGRA' (WindowServer's display surfaces) and 32-bit little-endian ARGB */
	if (pf != 0x42475241 && pf != 0x20 && pf != 0x00000000) {
		if (fSubmits <= 8)
			LOG("display pipe: surface %u format %#x not handled", (unsigned)sf->getSurfaceID(), pf);
		return kIOReturnUnsupported;
	}
	reap();
	if (fNHeld == kHeld) {   /* host stalled: drop the oldest (it is not on screen: a later one was requested) */
		fHeld[0].md->complete();
		fHeld[0].md->release();
		for (uint32_t i = 1; i < fNHeld; i++)
			fHeld[i - 1] = fHeld[i];
		fNHeld--;
	}
	md->retain();
	if (md->prepare() != kIOReturnSuccess) {
		md->release();
		return kIOReturnNoMemory;
	}
	uint64_t len = md->getLength(), off = 0;
	uint32_t n = 0;
	while (off < len && n < kMaxSegs) {
		IOByteCount sl = 0;
		addr64_t pa = md->getPhysicalSegment(off, &sl, kIOMemoryMapperNone);
		if (!pa || !sl)
			break;
		if (n && fSegs[n - 1].pa + fSegs[n - 1].len == pa)
			fSegs[n - 1].len += sl;
		else
			fSegs[n++] = { pa, sl };
		off += sl;
	}
	so.nsegs = n;
	so.segs = fSegs;
	uint32_t gen = 0;
	IOReturn r = off < len ? kIOReturnNoResources :
	    fFB->callPlatformFunction(fSetSym, false, &so, &gen, NULL, NULL);
	if (r != kIOReturnSuccess) {
		md->complete();
		md->release();
		if (fSubmits <= 8 || (fSubmits & 1023) == 0)
			LOG("display pipe: flip of surface %u (%ux%u stride %u, %u segs) refused: %#x",
			    (unsigned)sf->getSurfaceID(), so.width, so.height, so.stride, n, r);
		return r;
	}
	fHeld[fNHeld++] = { md, gen };
	fLastT = t;
	fLastGen = gen;
	fFlips++;
	fBytes += (uint64_t)so.stride * so.height;
	if (fFlips <= 4 || (fFlips & 1023) == 0)
		LOG("display pipe: flip #%llu surface %u %ux%u stride %u fmt %#x, %u segs, gen %u (zero-copy)",
		    (unsigned long long)fFlips, (unsigned)sf->getSurfaceID(), so.width, so.height, so.stride, pf, n, gen);
	return kIOReturnSuccess;
}

iaf2_ret_t
UMIAF2DisplayPipe::isTransactionComplete(IOAccelDisplayPipeTransaction2 *t)
{
	if (t != fLastT || fLastGen == 0)
		return 1;
	if (!done(fLastGen) && (++fEarly <= 4 || (fEarly & 1023) == 0))
		LOG("display pipe: transaction gen %u reported complete before the host latched it (#%llu)", fLastGen,
		    (unsigned long long)fEarly);
	return 1;   /* pages stay wired in fHeld until a later flip is latched */
}

void
UMIAF2DisplayPipe::free()
{
	if (fFB && fSetSym)
		fFB->callPlatformFunction(fSetSym, false, NULL, NULL, NULL, NULL);   /* back to VRAM */
	for (uint32_t i = 0; i < fNHeld; i++) {
		fHeld[i].md->complete();
		fHeld[i].md->release();
	}
	fNHeld = 0;
	if (fSegs)
		IOFreeData(fSegs, kMaxSegs * sizeof(*fSegs));
	OSSafeReleaseNULL(fSetSym);
	OSSafeReleaseNULL(fDoneSym);
	IOAccelDisplayPipe::free();
}

/* ---- the accelerator ---- */
class UMIAF2Probe : public IOGraphicsAccelerator2
{
	OSDeclareDefaultStructors(UMIAF2Probe)
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task *owner, void *sid, unsigned int type, IOUserClient **h) APPLE_KEXT_OVERRIDE
	{
		IOReturn r = IOGraphicsAccelerator2::newUserClient(owner, sid, type, h);
		LOG("newUserClient type %u -> %#x", type, r);
		return r;
	}

	iaf2_ret_t getStampMemory(unsigned int *off) APPLE_KEXT_OVERRIDE
	{
		if (off)
			*off = 0;
		return (iaf2_ret_t)(uintptr_t)fStamp;
	}
	IOAccelEventMachine2 *newEventMachine() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(UMIAF2EventMachine); }
	IOAccelTask *createUserGPUTask() APPLE_KEXT_OVERRIDE { return newTask("user"); }
	IOAccelTask *createKernelGPUTask() APPLE_KEXT_OVERRIDE { return newTask("kernel"); }
	iaf2_ret_t populateAccelConfig(IOAccelConfig *c) APPLE_KEXT_OVERRIDE;
	bool configureDevice(IOPCIDevice *) APPLE_KEXT_OVERRIDE { return true; }
	iaf2_ret_t teardownDevice(IOPCIDevice *) APPLE_KEXT_OVERRIDE { return 0; }
	IOAccelDisplayMachine *newDisplayMachine() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(UMIAF2DisplayMachine); }
	IOAccelDisplayPipe *newDisplayPipe() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(UMIAF2DisplayPipe); }
	iaf2_ret_t newGLContext() APPLE_KEXT_OVERRIDE { return 0; }
	iaf2_ret_t newCLContext() APPLE_KEXT_OVERRIDE { return 0; }
	iaf2_ret_t newSurface() APPLE_KEXT_OVERRIDE { return 0; }
	iaf2_ret_t newVideoContext() APPLE_KEXT_OVERRIDE { return 0; }
	/* not reached by start (family call sites); step 4 implements them */
	IOAccel2DContext2 *new2DContext() APPLE_KEXT_OVERRIDE { return nullptr; }
	IOAccelSysMemory *newSysMemory() APPLE_KEXT_OVERRIDE { return nullptr; }
	IOAccelVidMemory *newVidMemory() APPLE_KEXT_OVERRIDE { return nullptr; }
	IOAccelResource2 *newResource() APPLE_KEXT_OVERRIDE { return OSTypeAlloc(UMIAF2Resource); }
	IOAccelMemoryMap *newMemoryMap() APPLE_KEXT_OVERRIDE { return nullptr; }

	volatile uint32_t *stampBase() const { return fStampVA; }

private:
	IOAccelTask *newTask(const char *what)
	{
		UMIAF2Task *t = OSTypeAlloc(UMIAF2Task);
		if (t && !t->initWith(this)) {
			t->release();
			t = nullptr;
		}
		LOG("create %s GPU task: %s", what, t ? "ok" : "failed");
		return t;
	}
	IOBufferMemoryDescriptor *fStamp;
	volatile uint32_t *fStampVA;
};
OSDefineMetaClassAndStructors(UMIAF2Probe, IOGraphicsAccelerator2)

iaf2_ret_t
UMIAF2EventMachine::init(IOGraphicsAccelerator2 *a, unsigned int n, int i)
{
	if (!OK(IOAccelEventMachineFast2::init(a, n, i))) {
		LOG("event machine: family init(%u, %d) failed", n, i);
		return 0;
	}
	fStamps = static_cast<UMIAF2Probe *>(a)->stampBase();
	if (!fStamps)
		return 0;
	setStampBaseAddress(fStamps);
	LOG("event machine: %u stamps at %p", n, fStamps);
	return 1;
}

iaf2_ret_t
UMIAF2EventMachine::writeStamp(int idx, vendevtCommandRec *, unsigned int value)
{
	/* no command stream: the "GPU" reaches the stamp at once */
	if (fStamps && idx >= 0 && idx < 1024)
		fStamps[idx] = value;
	return 0;
}

iaf2_ret_t
UMIAF2Probe::populateAccelConfig(IOAccelConfig *c)
{
	/* the values AppleParavirtAccelerator::populateAccelConfig stores (IOAccelConfig is family-private) */
	uint8_t *p = reinterpret_cast<uint8_t *>(c);
	*reinterpret_cast<const char **>(p + 0x00) = "xnu-um UMIAF2 Accelerator";
	*reinterpret_cast<uint32_t *>(p + 0x08) = 0x480000;
	*reinterpret_cast<uint64_t *>(p + 0x0c) = 0x7;
	*reinterpret_cast<uint64_t *>(p + 0x14) = 0x2000000000ULL;
	*reinterpret_cast<uint64_t *>(p + 0x20) = 0x40000000;
	*reinterpret_cast<uint64_t *>(p + 0x28) = 0x100000000008ULL;
	*reinterpret_cast<uint32_t *>(p + 0x30) = 0x40004000;
	p[0x47] = 1;
	*reinterpret_cast<uint32_t *>(p + 0x5c) = 4;
	*reinterpret_cast<uint32_t *>(p + 0x64) = 2;
	*reinterpret_cast<uint64_t *>(p + 0x68) = 0x10000000aULL;
	*reinterpret_cast<uint64_t *>(p + 0x88) = 0;
	return 0;
}

bool
UMIAF2Probe::start(IOService *provider)
{
	LOG("start on %s", provider ? provider->getName() : "-");
	/* paravirt setupRoot: one physically contiguous page for the stamps */
	fStamp = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryPhysicallyContiguous |
	    kIOMemoryMapperNone, PAGE_SIZE, PAGE_SIZE);
	if (!fStamp || fStamp->prepare() != kIOReturnSuccess) {
		LOG("stamp page: allocation failed");
		return false;
	}
	fStampVA = static_cast<volatile uint32_t *>(fStamp->getBytesNoCopy());
	bzero((void *)fStampVA, PAGE_SIZE);
	if (!IOGraphicsAccelerator2::start(provider)) {
		LOG("IOGraphicsAccelerator2::start failed");
		return false;
	}
	registerService();
	/* the display machine walks the device's clients for IOFramebuffers when probed (paravirt's framebuffer driver
	   triggers this); UMFramebuffer is already a client of IOResources */
	IOReturn pr = requestProbe(1);
	LOG("started; registered; requestProbe -> %#x", pr);
	return true;
}

void
UMIAF2Probe::stop(IOService *provider)
{
	LOG("stop");
	IOGraphicsAccelerator2::stop(provider);
}

void
UMIAF2Probe::free()
{
	if (fStamp) {
		fStamp->complete();
		fStamp->release();
		fStamp = nullptr;
	}
	IOGraphicsAccelerator2::free();
}
