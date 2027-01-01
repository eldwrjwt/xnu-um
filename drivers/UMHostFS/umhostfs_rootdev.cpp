/*
 * UMHostFS: publish a root-device nub so that IOFindBSDRoot() (iokit/bsddev/IOKitBSDInit.cpp)
 * resolves "rd=hostfs" without any XNU patch: it waits for an IOService whose "BSD Name" matches the
 * rd= boot-arg and takes "BSD Major"/"BSD Minor" from it to form rootdev. vfs_mountroot() then
 * offers that device to every root-capable filesystem; hostfs claims it.
 *
 * Root media: the device behind the nub is a real IOMedia, as on a Mac, where the root mount's devvp is
 * the APFS volume's IOMedia. umhostfs_publish_root_media() publishes a whole, read-only, 1 MiB IOMedia
 * (content hint "UMHostFS") on a provider that fails all I/O with kIOReturnUnsupported; IOMediaBSDClient
 * (UMStorageFamily, built in) makes it /dev/diskN, and the nub carries that disk's BSD Major/Minor under the
 * rd= name. rootdev, rootvp and the root mount's mnt_devvp are then that block device, so Sandbox.kext's SIP
 * device walk (rootless_protect_device -> walk_bsd_root_device: vfs_devvp(root mount) -> IOMedia) succeeds.
 * hostfs never does I/O through it. IOMediaBSDClient matches only once IOKitBSDInit() publishes the IOBSD
 * resource, which is after bsd_autoconf() (umhostfs_boot_init) and before setconf()/IOFindBSDRoot(); so the media
 * is published at boot_init and a thread publishes the nub when the BSD client has named the disk (IOFindBSDRoot
 * waits for the nub). Boot-arg hostfs_media=0, or no BSD client within 30 s: the older dummy bdevsw slot
 * (umhostfs_root_fallback(), umhostfs_vfsops.c) is the root device instead.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: iokit (xnu/build/um-cc.py: compile with the flags of XNU's own iokit objects)
 * UM-CFLAGS: -I../UMStorageFamily/include
 */
#include <IOKit/IOService.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/storage/IOStorage.h>
#include <IOKit/storage/IOMedia.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>

#ifndef kIOBundleResourceFileKey
#define kIOBundleResourceFileKey "IOBundleResourceFile"   /* IOKitKeys.h */
#endif

extern "C" int umhostfs_publish_root_nub(int bmajor, int bminor);
extern "C" int umhostfs_publish_root_media(void);
extern "C" void umhostfs_root_fallback(void);   /* umhostfs_vfsops.c: dummy bdevsw slot + nub */

/* the provider of the root IOMedia: opens always succeed, all I/O fails */
class UMHostFSRootStorage : public IOStorage
{
	OSDeclareDefaultStructors(UMHostFSRootStorage);
protected:
	virtual bool handleOpen(IOService *, IOOptionBits, void *) APPLE_KEXT_OVERRIDE { return true; }
	virtual bool handleIsOpen(const IOService *) const APPLE_KEXT_OVERRIDE { return false; }
	virtual void handleClose(IOService *, IOOptionBits) APPLE_KEXT_OVERRIDE { }
public:
	virtual void read(IOService *, UInt64, IOMemoryDescriptor *, IOStorageAttributes *,
	    IOStorageCompletion *completion) APPLE_KEXT_OVERRIDE
	{
		complete(completion, kIOReturnUnsupported, 0);
	}
	virtual void write(IOService *, UInt64, IOMemoryDescriptor *, IOStorageAttributes *,
	    IOStorageCompletion *completion) APPLE_KEXT_OVERRIDE
	{
		complete(completion, kIOReturnUnsupported, 0);
	}
	/* pure virtual on !TARGET_OS_OSX (the arm64e build), plain virtual on macOS */
	virtual IOReturn unmap(IOService *, IOStorageExtent *, UInt32, IOStorageUnmapOptions) APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
	virtual IOReturn synchronize(IOService *, UInt64, UInt64, IOStorageSynchronizeOptions) APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
};
OSDefineMetaClassAndStructors(UMHostFSRootStorage, IOStorage);

/* waits for IOMediaBSDClient to name the root media, then publishes the root nub with that disk's dev_t */
static void
umhostfs_root_media_wait(void *arg, wait_result_t __unused wr)
{
	IOMedia *m = (IOMedia *)arg;
	UInt32 maj = 0, min = 0;
	bool found = false;

	for (int i = 0; i < 3000 && !found; i++) {
		OSNumber *mj = OSDynamicCast(OSNumber, m->getProperty(kIOBSDMajorKey));
		OSNumber *mn = OSDynamicCast(OSNumber, m->getProperty(kIOBSDMinorKey));
		if (mj && mn) {
			maj = mj->unsigned32BitValue();
			min = mn->unsigned32BitValue();
			found = true;
		} else {
			IOSleep(10);
		}
	}
	if (!found) {
		IOLog("hostfs: root media: no BSD client within 30 s, using the dummy root device\n");
		umhostfs_root_fallback();
	} else {
		OSString *bn = OSDynamicCast(OSString, m->getProperty(kIOBSDNameKey));
		IOLog("hostfs: root media: IOMedia %s dev 0x%x is the root device\n", bn ? bn->getCStringNoCopy() : "?",
		    (unsigned)((maj << 24) | (min & 0xffffff)));
		if (umhostfs_publish_root_nub((int)maj, (int)min) != 0) {
			IOLog("hostfs: cannot publish root device nub\n");
		}
	}
	m->release();
}

/* The root media's icon, as IOBlockStorageDriver gives a whole internal disk on a Mac: the storage family's
   Internal.icns. Without it the volume has no icon source, and iconservices draws the desktop's "Macintosh HD" icon
   as an empty picture. */
static void
umhostfs_root_media_icon(IOMedia *m)
{
	OSDictionary *icon = OSDictionary::withCapacity(2);
	OSString *bundle = OSString::withCString("com.apple.iokit.IOStorageFamily");
	OSString *file = OSString::withCString("Internal.icns");

	if (icon && bundle && file && icon->setObject(kCFBundleIdentifierKey, bundle) &&
	    icon->setObject(kIOBundleResourceFileKey, file)) {
		m->setProperty(kIOMediaIconKey, icon);
	}
	OSSafeReleaseNULL(file);
	OSSafeReleaseNULL(bundle);
	OSSafeReleaseNULL(icon);
}

/* Publish the root IOMedia; 0: a thread publishes the root nub once it has a BSD node, -1: not used (disabled
   or failed), the caller falls back to the dummy root device. */
extern "C" int
umhostfs_publish_root_media(void)
{
	UMHostFSRootStorage *st;
	IOMedia *m;
	thread_t th;
	int on = 1;

	(void)PE_parse_boot_argn("hostfs_media", &on, sizeof(on));
	if (!on) {
		return -1;
	}
	st = OSTypeAlloc(UMHostFSRootStorage);
	m = OSTypeAlloc(IOMedia);
	if (st == NULL || m == NULL || !st->init() || !st->attach(IOService::getResourceService())) {
		IOLog("hostfs: root media: storage init failed\n");
		OSSafeReleaseNULL(st);
		OSSafeReleaseNULL(m);
		return -1;
	}
	st->registerService();
	if (!m->init(0, 1ULL << 20, 4096, 0, true, false, "UMHostFS") || !m->attach(st)) {
		IOLog("hostfs: root media: media init failed\n");
		OSSafeReleaseNULL(st);
		OSSafeReleaseNULL(m);
		return -1;
	}
	umhostfs_root_media_icon(m);
	m->registerService();
	st->release();   /* the registry holds it now */
	if (kernel_thread_start(umhostfs_root_media_wait, m, &th) != KERN_SUCCESS) {
		IOLog("hostfs: root media: no thread, using the dummy root device\n");
		m->release();
		return -1;
	}
	thread_deallocate(th);
	return 0;   /* the thread publishes the root nub (or falls back) */
}

extern "C" int
umhostfs_publish_root_nub(int bmajor, int bminor)
{
	IOService *nub;
	OSDictionary *props;
	OSString *name;
	OSNumber *maj, *min;
	char rd[32];
	int ok = 0;

	/* publish under the exact rd= spelling ("hostfs" or "hostfs<N>") */
	if (!PE_parse_boot_argn("rd", rd, sizeof(rd)) && !PE_parse_boot_argn("rootdev", rd, sizeof(rd))) {
		return 0;
	}
	props = OSDictionary::withCapacity(4);
	name = OSString::withCString(rd[0] == '*' ? rd + 1 : rd);
	maj = OSNumber::withNumber((unsigned long long)bmajor, 32);
	min = OSNumber::withNumber((unsigned long long)bminor, 32);
	nub = OSTypeAlloc(IOService);
	if (props && name && maj && min && nub) {
		props->setObject(kIOBSDNameKey, name);
		props->setObject(kIOBSDMajorKey, maj);
		props->setObject(kIOBSDMinorKey, min);
		props->setObject("IOUserClass", name);   /* cosmetic: shows up in ioreg */
		if (nub->init(props) && nub->attach(IOService::getResourceService())) {
			nub->registerService();
			ok = 1;
		}
	}
	if (props) {
		props->release();
	}
	if (name) {
		name->release();
	}
	if (maj) {
		maj->release();
	}
	if (min) {
		min->release();
	}
	if (nub) {
		nub->release();   /* the registry holds it now */
	}
	return ok ? 0 : 12 /* ENOMEM */;
}
