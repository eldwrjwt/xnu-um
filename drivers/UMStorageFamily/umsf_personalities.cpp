/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * UMStorageFamily: register the IOKitPersonalities of com.apple.iokit.IOStorageFamily with the IOCatalogue.
 *
 * A real kext's personalities reach gIOCatalogue through OSKext when it is loaded; this kext is linked into the
 * kernel image, so nobody else will.  The data is src/Info.plist (preprocessed for TARGET_OS_OSX), generated into
 * umsf_personalities.inc by tools/gen-personalities.py.  CFBundleIdentifier is kept (as OSKext adds it);
 * IOCatalogue::isModuleLoaded() only tries to load a kext for CFBundleIdentifierKernel, so matching instantiates
 * the statically linked classes.  Called from umsf_startup.c at STARTUP(EARLY_BOOT), after PE_init_iokit().
 * UM-COMPONENT: kext
 * UM-CFLAGS: -Iinclude -Isrc
 */
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>

#include "umsf_personalities.inc"

extern "C" void umsf_register_personalities(void);

extern "C" void
umsf_register_personalities(void)
{
	OSString *err = NULL;
	OSObject *obj = OSUnserializeXML(umsf_personalities_xml, &err);
	OSArray *array = OSDynamicCast(OSArray, obj);
	const char *missing = NULL;

	if (array == NULL || array->getCount() != UMSF_PERSONALITY_COUNT) {
		panic("UMStorageFamily: bad personalities (%s)", err ? err->getCStringNoCopy() : "not a 6-entry array");
	}
	/* every IOClass must be linked in: a personality whose class is missing would only fail later at match time */
	for (unsigned i = 0; i < array->getCount(); i++) {
		OSDictionary *p = OSDynamicCast(OSDictionary, array->getObject(i));
		OSString *cls = p ? OSDynamicCast(OSString, p->getObject("IOClass")) : NULL;
		const OSSymbol *sym = cls ? OSSymbol::withString(cls) : NULL;   /* kext ABI: raw retained pointer */
		if (sym == NULL || OSMetaClass::getMetaClassWithName(sym) == NULL) {
			missing = cls ? cls->getCStringNoCopy() : "?";
		}
		OSSafeReleaseNULL(sym);
	}
	if (missing) {
		panic("UMStorageFamily: personality class %s is not linked into the image", missing);
	}
	if (!gIOCatalogue || !gIOCatalogue->addDrivers(array, false)) {
		panic("UMStorageFamily: gIOCatalogue->addDrivers failed");
	}
	OSSafeReleaseNULL(obj);
	OSSafeReleaseNULL(err);
}
