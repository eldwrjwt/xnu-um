/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * xnu-um builtin kexts (see um_builtin_kexts.h): the table, and the prelinked-interface info dictionaries that make
 * OSKext know these IDs as loaded kexts provided by the kernel image.
 * UM-COMPONENT: libkern   (XNU-internal flags: OSKext.h is not usable from the exported Kernel.framework headers)
 */
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSKext.h>
#include <libkern/OSKextLib.h>
#include <libkern/OSKextLibPrivate.h>
#include <libkern/version.h>
#include <libkern/prelink.h>
#include <IOKit/IOLib.h>
#include <string.h>

#include "um_builtin_kexts.h"

#define UM_BK(id, ver, compat, flags, path) { id, ver, compat, flags, path },
extern "C" const struct um_builtin_kext um_builtin_kexts[] = {
#include "um_builtin_kexts_table.inc"
};
#undef UM_BK
extern "C" const unsigned um_builtin_kexts_count = sizeof(um_builtin_kexts) / sizeof(um_builtin_kexts[0]);

extern "C" bool
um_builtin_kext_owns(const char *bundle_id)
{
	for (unsigned i = 0; bundle_id && i < um_builtin_kexts_count; i++) {
		if (strcmp(bundle_id, um_builtin_kexts[i].id) == 0) {
			return true;
		}
	}
	return false;
}

static bool
um_bk_set(OSDictionary *d, const char *key, const char *val)
{
	OSString *s = OSString::withCString(val);
	bool ok = s && d->setObject(key, s);
	OSSafeReleaseNULL(s);
	return ok;
}

static OSDictionary *
um_bk_dict(const struct um_builtin_kext *k)
{
	const char *ver = k->version ? k->version : osrelease;
	OSDictionary *d = OSDictionary::withCapacity(12);
	if (d == NULL) {
		return NULL;
	}
	/*
	 * Every entry is an *interface* kext (OSBundleIsInterface) that declares an executable (CFBundleExecutable) but has
	 * no _PrelinkExecutableLoadAddr, i.e. a symbol set whose symbols are the kernel image's. Why not codeless: OSKext
	 * never marks a kext without CFBundleExecutable as loaded (load() returns before flags.loaded) and gives it no
	 * kmod_info, yet resolveDependencies() lists codeless *interface* libraries as dependencies and register_kmod
	 * dereferences their kmod_info. As prelinked interfaces they get a fake kmod_info and flags.loaded at load(), are
	 * never started (OSKext::start returns for interfaces), and registerIdentifier() refuses any later copy of the same
	 * ID ("already have prelinked"). No OSBundleLibraries, no IOKitPersonalities (each code kext registers its own
	 * when it starts, e.g. drivers/UMStorageFamily).
	 */
	const char *exe = strrchr(k->bundle_path, '/');
	char exename[64];
	strlcpy(exename, exe ? exe + 1 : k->id, sizeof(exename));
	char *dot = strrchr(exename, '.');
	if (dot) {
		*dot = 0;
	}
	bool ok = um_bk_set(d, kCFBundleIdentifierKey, k->id) && um_bk_set(d, kCFBundleVersionKey, ver) &&
	    (k->compat == NULL || um_bk_set(d, kOSBundleCompatibleVersionKey, k->compat)) &&
	    um_bk_set(d, "CFBundleInfoDictionaryVersion", "6.0") &&
	    um_bk_set(d, "CFBundlePackageType", "KEXT") && um_bk_set(d, kCFBundleNameKey, k->id) &&
	    um_bk_set(d, kOSBundleRequiredKey, "Root") && um_bk_set(d, kPrelinkBundlePathKey, k->bundle_path) &&
	    um_bk_set(d, kCFBundleExecutableKey, exename) && d->setObject(kOSBundleIsInterfaceKey, kOSBooleanTrue) &&
	    d->setObject("UMBuiltinKext", kOSBooleanTrue);
	/* OSKernelResource for all: "provided by the kernel itself", which is literally true here. OSKext then treats
	 * the entry as an interface with all dependencies satisfied and already started (no OSBundleLibraries needed). */
	if (ok) {
		ok = d->setObject(kOSKernelResourceKey, kOSBooleanTrue);
	}
	if (ok && (k->flags & UM_BK_KERNEL_EXTERNAL_COMPONENT)) {
		ok = d->setObject(kAppleKernelExternalComponentKey, kOSBooleanTrue);
	}
	if (!ok) {
		OSSafeReleaseNULL(d);
	}
	return d;
}

extern "C" unsigned
um_builtin_kexts_append(OSArray *arr)
{
	unsigned n = 0, interim = 0;
	for (unsigned i = 0; arr && i < um_builtin_kexts_count; i++) {
		const struct um_builtin_kext *k = &um_builtin_kexts[i];
		OSKextVersion v = OSKextParseVersionString(k->version ? k->version : osrelease);
		OSKextVersion c = k->compat ? OSKextParseVersionString(k->compat) : 0;   /* no compat: not a library */
		if (v < 0 || c < 0 || c > v) {
			panic("xnu-um builtin kext %s: bad version %s / compatible %s", k->id,
			    k->version ? k->version : osrelease, k->compat ? k->compat : "(none)");
		}
		OSDictionary *d = um_bk_dict(k);
		if (d == NULL || !arr->setObject(d)) {
			panic("xnu-um builtin kext %s: cannot build its prelink info", k->id);
		}
		OSSafeReleaseNULL(d);
		n++;
		interim += (k->flags & UM_BK_INTERIM) != 0;
	}
	printf("xnu-um builtin kexts: %u registered as prelinked interface kexts (%u with interim versions)\n", n, interim);
	return n;
}

/*
 * Boot check (umbk_startup.c, STARTUP EARLY_BOOT, after StartIOKit() recorded the startup extensions): every builtin
 * ID must be a loaded builtin interface OSKext with the table's version. Loads the ones nobody loaded yet (IOStorageFamily
 * is otherwise loaded only when a dependent kext loads; com.apple.kpi.* and com.apple.kec.* are loaded by
 * bootstrap.cpp). Before um_kext.cpp calls um_builtin_kexts_append() (P-B2) nothing is registered: reported, not fatal.
 */
static bool
um_bk_is_ours(OSKext *kext)
{
	return kext->getPropertyForHostArch("UMBuiltinKext") == kOSBooleanTrue && kext->isInterface();
}

extern "C" void
um_builtin_kexts_verify(void)
{
	unsigned ok = 0, missing = 0, bad = 0, ours = 0;
	for (unsigned i = 0; i < um_builtin_kexts_count; i++) {
		OSKext *kext = OSKext::lookupKextWithIdentifier(um_builtin_kexts[i].id);   /* retained (raw OSPtr here) */
		if (kext) {
			ours += um_bk_is_ours(kext);
			kext->release();
		}
	}
	if (ours == 0) {   /* um_builtin_kexts_append() not called (yet): machine's own pseudo-kexts, or nothing */
		printf("xnu-um builtin kexts: not registered with OSKext; machine um_kext.cpp must call "
		    "um_builtin_kexts_append() first (proposal P-B2)\n");
		return;
	}
	for (unsigned i = 0; i < um_builtin_kexts_count; i++) {
		const struct um_builtin_kext *k = &um_builtin_kexts[i];
		OSKext *kext = OSKext::lookupKextWithIdentifier(k->id);
		if (kext == NULL) {
			printf("xnu-um builtin kexts: %s: not registered with OSKext\n", k->id);
			missing++;
			continue;
		}
		OSKextVersion want = OSKextParseVersionString(k->version ? k->version : osrelease);
		if (!kext->isLoaded()) {
			OSReturn r = OSKext::loadKextWithIdentifier(k->id, /* allowDefer */ false);
			if (r != kOSReturnSuccess) {
				printf("xnu-um builtin kexts: %s: load failed 0x%x\n", k->id, r);
			}
		}
		if (!kext->isLoaded() || !um_bk_is_ours(kext) || kext->getVersion() != want) {
			printf("xnu-um builtin kexts: %s: NOT the builtin entry (loaded %d, builtin interface %d, version match %d)\n",
			    k->id, kext->isLoaded(), um_bk_is_ours(kext), kext->getVersion() == want);
			bad++;
		} else {
			ok++;
		}
		kext->release();
	}
	if (bad || missing) {
		panic("xnu-um builtin kexts: %u ok, %u missing, %u not the builtin entry", ok, missing, bad);
	}
	printf("xnu-um builtin kexts: all %u loaded (interface kexts provided by this kernel image)\n", ok);
}
