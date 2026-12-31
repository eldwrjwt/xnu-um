/*
 * UMPlatform.kext: a KextAudit stand-in for xnu-um.
 *
 * kernelmanagerd (macOS 26) looks up `IOProviderClass = KextAudit` once a second for 100 s before it gives up
 * ("Disabling kext auditing: could not find kext audit kext"), and only then goes on towards its check-in. Apple's
 * KextAudit (com.apple.private.KextAudit, boot KC) is a child of AppleSMC: it forwards kext-load notifications to
 * the T2 bridge through the SMC keys EFMS/EFKI/EFBS. On a Mac without a T2 (IODeviceTree:/efi/platform
 * "apple-coprocessor-version" < 0x20000) its notifyLoad answers response 3 at once, without touching the SMC.
 * xnu-um has no SMC and no bridge, so this stand-in is that no-bridge behaviour on IOResources:
 *   KextAudit (IOService, class name is what kernelmanagerd matches) -> UMKextAuditUserClient
 *     selector 0 notifyLoad: struct in 100 bytes (KextAuditLoadNotificationKext), struct out 1 byte -> 3
 *     selector 1 test:       same sizes, returns kIOReturnSuccess
 *   Open checks as Apple's KextAuditUserClient::initWithTask: the client is root and has the
 *   com.apple.private.KextAudit.user-access entitlement. It keeps no state and does no I/O.
 * The selector table and sizes are those of Apple's KextAuditUserClient::sMethods (read from the boot KC).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <sys/proc.h>

#define KA_ENTITLEMENT       "com.apple.private.KextAudit.user-access"
#define KA_NOTIFY_SIZE       100u   /* sizeof(KextAuditLoadNotificationKext) */
#define KA_RESPONSE_NOBRIDGE 3u     /* Apple's answer when there is no T2 bridge */

class KextAudit : public IOService
{
	OSDeclareDefaultStructors(KextAudit);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	uint32_t     fNotifies;
	uint32_t     fTests;
};

OSDefineMetaClassAndStructors(KextAudit, IOService);

bool
KextAudit::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	fNotifies = 0;
	fTests = 0;
	setProperty("IOUserClientClass", "UMKextAuditUserClient");
	setProperty("xnu-um,stand-in", "KextAudit without a T2 bridge: every notification answers 3");
	registerService();
	IOLog("UMPlatform: KextAudit stand-in started on %s (no bridge, response %u)\n",
	    provider->getName(), KA_RESPONSE_NOBRIDGE);
	return true;
}

class UMKextAuditUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(UMKextAuditUserClient);
	KextAudit *fAudit;
	bool       fAllowed;
	static const IOExternalMethodDispatch sMethods[2];
	static IOReturn notifyLoad(OSObject *target, void *ref, IOExternalMethodArguments *args);
	static IOReturn test(OSObject *target, void *ref, IOExternalMethodArguments *args);
public:
	virtual bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(UMKextAuditUserClient, IOUserClient);

const IOExternalMethodDispatch UMKextAuditUserClient::sMethods[2] = {
	{ &UMKextAuditUserClient::notifyLoad, 0, KA_NOTIFY_SIZE, 0, 1 },
	{ &UMKextAuditUserClient::test, 0, KA_NOTIFY_SIZE, 0, 1 },
};

bool
UMKextAuditUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
	fAllowed = false;
	fAudit = NULL;
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	if (clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		IOLog("UMPlatform: KextAudit open refused: client is not root\n");
		return false;
	}
	OSObject *e = copyClientEntitlement(owningTask, KA_ENTITLEMENT);
	bool ok = (e == kOSBooleanTrue);
	if (e != NULL) {
		e->release();
	}
	if (!ok) {
		IOLog("UMPlatform: KextAudit open refused: no %s entitlement\n", KA_ENTITLEMENT);
		return false;
	}
	fAllowed = true;
	return true;
}

bool
UMKextAuditUserClient::start(IOService *provider)
{
	fAudit = OSDynamicCast(KextAudit, provider);
	if (fAudit == NULL || !IOUserClient::start(provider)) {
		fAudit = NULL;
		return false;
	}
	IOLog("UMPlatform: KextAudit opened by pid %d\n", proc_selfpid());
	return true;
}

IOReturn
UMKextAuditUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

IOReturn
UMKextAuditUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target __unused, void *reference)
{
	if (!fAllowed) {
		return kIOReturnNotPrivileged;
	}
	if (selector >= sizeof(sMethods) / sizeof(sMethods[0])) {
		return kIOReturnBadArgument;
	}
	dispatch = const_cast<IOExternalMethodDispatch *>(&sMethods[selector]);
	return IOUserClient::externalMethod(selector, args, dispatch, this, reference);
}

IOReturn
UMKextAuditUserClient::notifyLoad(OSObject *target, void *ref, IOExternalMethodArguments *args)
{
	(void)ref;
	UMKextAuditUserClient *uc = OSDynamicCast(UMKextAuditUserClient, target);
	if (uc == NULL || uc->fAudit == NULL || args->structureOutput == NULL) {
		return kIOReturnBadArgument;
	}
	*(uint8_t *)args->structureOutput = KA_RESPONSE_NOBRIDGE;
	if (uc->fAudit->fNotifies++ < 4) {
		IOLog("UMPlatform: KextAudit notifyLoad -> %u (no bridge)\n", KA_RESPONSE_NOBRIDGE);
	}
	return kIOReturnSuccess;
}

IOReturn
UMKextAuditUserClient::test(OSObject *target, void *ref, IOExternalMethodArguments *args)
{
	(void)ref;
	UMKextAuditUserClient *uc = OSDynamicCast(UMKextAuditUserClient, target);
	if (uc == NULL || uc->fAudit == NULL) {
		return kIOReturnBadArgument;
	}
	if (args->structureOutput != NULL) {
		*(uint8_t *)args->structureOutput = 0;
	}
	uc->fAudit->fTests++;
	return kIOReturnSuccess;
}
