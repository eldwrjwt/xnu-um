/*
 * xnu-um machine-layer test kext: an IOService subclass matched on IOResources, plus a C++ static constructor and a
 * kmod start routine, to check that a host-loaded kext goes through OSKext's prelinked path (P-M7): personality in
 * the catalogue, on-demand load, constructors before kmod start, start(), registerService().
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: iokit
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <mach/kmod.h>

static int g_um_test_ctor = 0;
struct UMTestCtor {
	UMTestCtor() { g_um_test_ctor = 0x5a; }
};
static UMTestCtor g_um_test_ctor_obj;

class UMTestDriver : public IOService {
	OSDeclareDefaultStructors(UMTestDriver);
public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(UMTestDriver, IOService);

bool
UMTestDriver::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	IOLog("UMTestDriver: start on %s, ctor 0x%x\n", provider->getName(), g_um_test_ctor);
	setProperty("UMTestStarted", g_um_test_ctor == 0x5a);
	registerService();
	return true;
}

extern "C" {
static kern_return_t
um_test_kmod_start(kmod_info_t *ki, void *d)
{
	(void)d;
	IOLog("UMTestKext: kmod start %s %s, ctor 0x%x\n", ki->name, ki->version, g_um_test_ctor);
	return KERN_SUCCESS;
}
static kern_return_t
um_test_kmod_stop(kmod_info_t *ki, void *d)
{
	(void)ki; (void)d;
	return KERN_SUCCESS;
}
__attribute__((visibility("default"), used))
kmod_info_t kmod_info = {
	.next = NULL, .info_version = KMOD_INFO_VERSION, .id = (uint32_t)-1,
	.name = "com.xnu-um.test.UMTestKext", .version = "1.0.0", .reference_count = -1,
	.reference_list = NULL, .address = 0, .size = 0, .hdr_size = 0,
	.start = um_test_kmod_start, .stop = um_test_kmod_stop,
};
}
