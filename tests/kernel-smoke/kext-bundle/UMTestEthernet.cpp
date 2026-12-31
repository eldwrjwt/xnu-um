/*
 * tests/kernel-smoke/kext-bundle: UMTestEthernet, a loose (non-KC) kext bundle whose class subclasses
 * IOEthernetController from Apple's binary com.apple.iokit.IONetworkingFamily in the boot KC. It checks the host's
 * --kext-bundle path (host/loader/kext.c + kc.c): the bundle is linked kxld-style for a run address in the kext
 * basement against our kernel plus the KC entry, its vtable is patched against the KC parent's, and it starts through
 * IOKit matching (personality on IOResources). start() also calls into the family through both directions of the
 * vtable: IONetworkController::start (family code), then getHardwareAddress()/getMaxPacketSize() by virtual dispatch
 * (ours, resp. inherited from IOEthernetController in the KC). Expected log lines:
 *   UMTestEthernet: start(IOResources)
 *   UMTestEthernet: started: superclass IOEthernetController, max packet 1518, hw 02:75:6d:00:00:01
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <IOKit/IOLib.h>
#include <IOKit/network/IOEthernetController.h>

class UMTestEthernet : public IOEthernetController {
	OSDeclareDefaultStructors(UMTestEthernet)
public:
	bool start(IOService *provider) override;
	IOReturn getHardwareAddress(IOEthernetAddress *addr) override;
};

OSDefineMetaClassAndStructors(UMTestEthernet, IOEthernetController)

IOReturn
UMTestEthernet::getHardwareAddress(IOEthernetAddress *addr)
{
	static const UInt8 mac[6] = { 0x02, 0x75, 0x6d, 0x00, 0x00, 0x01 };   /* locally administered */
	for (int i = 0; i < 6; i++) {
		addr->bytes[i] = mac[i];
	}
	return kIOReturnSuccess;
}

bool
UMTestEthernet::start(IOService *provider)
{
	IOLog("UMTestEthernet: start(%s)\n", provider ? provider->getName() : "NULL");
	if (!IOEthernetController::start(provider)) {
		IOLog("UMTestEthernet: IOEthernetController::start failed\n");
		return false;
	}
	IOEthernetAddress a = {};
	UInt32 maxp = 0;
	IOReturn r1 = getHardwareAddress(&a);   /* virtual: ours */
	IOReturn r2 = getMaxPacketSize(&maxp);  /* virtual: IOEthernetController's, in the KC */
	const OSMetaClass *sup = getMetaClass()->getSuperClass();
	IOLog("UMTestEthernet: started: superclass %s, max packet %u%s, hw %02x:%02x:%02x:%02x:%02x:%02x%s\n",
	    sup ? sup->getClassName() : "?", (unsigned)maxp, r2 == kIOReturnSuccess ? "" : " (error)", a.bytes[0], a.bytes[1],
	    a.bytes[2], a.bytes[3], a.bytes[4], a.bytes[5], r1 == kIOReturnSuccess ? "" : " (error)");
	registerService();
	return true;
}
