/*
 * UMSMC.kext: a virtual Apple SMC for xnu-um, the equivalent of QEMU's isa-applesmc device (include/um/PROPOSALS.md
 * P-SMC1..3). Its one client is Apple's own Dont Steal Mac OS X.kext (boot KC), which looks up
 * serviceMatching("AppleSMC"), casts the service to AppleSMCFamily and reads the keys OSK0/OSK1 with smcReadKey
 * (vtable slot 268, which calls smcReadKeyWithSMC). With the user's own keys it then registers the kernel's
 * dsmos_page_transform hook, as on a Mac.
 *
 *   UMSMC : AppleSMC (Apple's class from com.apple.driver.AppleSMC, linked from the boot KC; AppleSMCABI.h)
 *     - IOKit personality on IOResources; start() publishes the service only if the host has an SMC
 *       (um_ops->smc_read_key != NULL), so without one nothing changes.
 *     - Reads come from the host key table (host/backends/smc). AppleSMC::start, which drives the SMC hardware,
 *       never runs; every AppleSMC entry point that would touch hardware or state made there is overridden.
 *     - No user client and no properties carrying key data: user space cannot read OSK0/OSK1 (on a Mac,
 *       AppleSMCClient can). Key values are never logged; the first read of each key *name* is.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <um/hostops.h>
#include "AppleSMCABI.h"

extern "C" const struct um_hostops *um_ops;

static_assert(sizeof(IOService) == 0x88, "IOService layout differs from the one Apple's AppleSMC was built against");
static_assert(sizeof(AppleSMCFamily) == 0xc0, "AppleSMCFamily size");
static_assert(sizeof(AppleSMC) == 0x2f8, "AppleSMC size");

typedef int64_t (*umsmc_read_fn)(uint32_t key, void *buf, uint32_t len);

static umsmc_read_fn
umsmc_host(void)
{
#ifdef UM_HOSTOPS_SMC
	/* the table may be shorter than this header's (hostops.h: the end is optional): it only has to reach the one entry
	 * used here. NULL there means no SMC; start() checks that. */
	if (um_ops != NULL && um_ops->version >= 6 &&
	    um_ops->size >= __builtin_offsetof(struct um_hostops, smc_read_key) + sizeof(um_ops->smc_read_key)) {
		return um_ops->smc_read_key;
	}
#endif
	return NULL;   /* no SMC (or a hostops.h without P-SMC1) */
}

#define UMSMC_NAMES 16

class UMSMC : public AppleSMC
{
	OSDeclareDefaultStructors(UMSMC);
	umsmc_read_fn     fRead;
	volatile uint32_t fNames[UMSMC_NAMES];   /* key names already logged */
	volatile SInt32   fReads;

	void noteKey(uint32_t key, const char *what);
	UMSMCResult readKey(uint32_t key, uint64_t size, void *buf);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	virtual IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
	    void *param1, void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;
	virtual IOReturn message(UInt32 type, IOService *provider, void *argument) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setPowerState(unsigned long state, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	virtual UMSMCResult smcReadKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf) APPLE_KEXT_OVERRIDE;
	virtual UMSMCResult smcReadPKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf, uint64_t psize,
	    void *pbuf) APPLE_KEXT_OVERRIDE;
	virtual UMSMCResult smcWriteKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf) APPLE_KEXT_OVERRIDE;
	virtual UMSMCResult smcGetKeyFromIndex(uint32_t index, uint32_t *key) APPLE_KEXT_OVERRIDE;
	virtual UMSMCResult smcGetKeyInfo(uint32_t key, SMCKeyInfoData *info) APPLE_KEXT_OVERRIDE;
	virtual IOReturn smcRegisterNotificationController(const OSSymbol *type,
	    int (*fn)(OSObject *target, const OSSymbol *type, OSObject *val, unsigned long refcon),
	    OSObject *target, unsigned long refcon, OSObject **handle) APPLE_KEXT_OVERRIDE;
	virtual IOReturn smcUnregisterNotificationController(OSObject *handle) APPLE_KEXT_OVERRIDE;
	virtual IOReturn smcHandleYPCEvent(SMCParamStruct *in, SMCParamStruct *out, uint32_t smc,
	    unsigned long long *outsize) APPLE_KEXT_OVERRIDE;
	virtual IOReturn smcHandleYPCEventAction(OSObject *target, SMCParamStruct *in, SMCParamStruct *out,
	    void *arg) APPLE_KEXT_OVERRIDE;
	virtual IOReturn sensorHubDirectWriteSensorExchKey(uint32_t key, void *buf) APPLE_KEXT_OVERRIDE;
	/* AppleSMCFamily defines these as local (non-exported) symbols, so they cannot be inherited by name:
	   the binder would bind the slots to trap stubs. Reads never block here, so the try forms just read. */
	virtual UMSMCResult smcTryReadKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf) APPLE_KEXT_OVERRIDE;
	virtual UMSMCResult smcTryReadPKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf, uint64_t psize,
	    void *pbuf) APPLE_KEXT_OVERRIDE;
	virtual UMSMCResult smcTryWriteKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf) APPLE_KEXT_OVERRIDE;
	virtual UMSMCResult smcTryGetKeyInfo(uint32_t key, SMCKeyInfoData *info) APPLE_KEXT_OVERRIDE;
	virtual IOReturn changePowerState(unsigned long state, void *arg) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(UMSMC, AppleSMC);

static void
name4(uint32_t k, char out[5])
{
	for (int i = 0; i < 4; i++) {
		unsigned c = (k >> (24 - 8 * i)) & 0xff;
		out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
	}
	out[4] = 0;
}

void
UMSMC::noteKey(uint32_t key, const char *what)
{
	for (unsigned i = 0; i < UMSMC_NAMES; i++) {
		if (fNames[i] == key) {
			return;
		}
		if (fNames[i] == 0 && OSCompareAndSwap(0, key, &fNames[i])) {
			char n[5];
			name4(key, n);
			IOLog("UMSMC: key '%s' %s\n", n, what);   /* the name only, never the value */
			return;
		}
	}
}

bool
UMSMC::start(IOService *provider)
{
	fRead = umsmc_host();
	if (fRead == NULL) {
		static volatile UInt32 sSaid;   /* IOKit retries start on every rematch: say it once */
		if (OSCompareAndSwap(0, 1, &sSaid)) {
			IOLog("UMSMC: the host has no SMC (no smc_read_key): no AppleSMC published\n");
		}
		return false;
	}
	if (!IOService::start(provider)) {   /* not AppleSMC::start: that one drives the hardware */
		return false;
	}
	setProperty("xnu-um,smc", "virtual Apple SMC: host key table (host/backends/smc), no user client");
	registerService();
	IOLog("UMSMC: AppleSMC published on %s (host key table)\n", provider->getName());
	return true;
}

void
UMSMC::stop(IOService *provider)
{
	IOService::stop(provider);
}

IOReturn
UMSMC::setProperties(OSObject *properties)
{
	(void)properties;
	return kIOReturnUnsupported;   /* AppleSMC::setProperties writes SMC keys */
}

IOReturn
UMSMC::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
    void *param3, void *param4)
{
	/* AppleSMC's platform functions need the hardware state its start() sets up; not offered */
	return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

IOReturn
UMSMC::message(UInt32 type, IOService *provider, void *argument)
{
	return IOService::message(type, provider, argument);
}

IOReturn
UMSMC::setPowerState(unsigned long state, IOService *whatDevice)
{
	(void)state;
	(void)whatDevice;
	return kIOPMAckImplied;
}

UMSMCResult
UMSMC::readKey(uint32_t key, uint64_t size, void *buf)
{
	if (buf == NULL || size == 0 || size > 32) {
		return kUMSMCBadArgumentError;
	}
	int64_t r = fRead(key, buf, (uint32_t)size);
	OSIncrementAtomic(&fReads);
	if (r >= 0) {
		noteKey(key, "read (first read; value not logged)");
		return kUMSMCSuccess;
	}
	if (r == -22) {   /* EINVAL: the key exists with another size */
		noteKey(key, "read with a wrong size");
		return kUMSMCKeySizeMismatch;
	}
	noteKey(key, "not found");
	return kUMSMCKeyNotFound;
}

UMSMCResult
UMSMC::smcReadKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf)
{
	(void)smc;
	return readKey(key, size, buf);
}

UMSMCResult
UMSMC::smcReadPKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf, uint64_t psize, void *pbuf)
{
	(void)smc; (void)size; (void)buf; (void)psize; (void)pbuf;
	noteKey(key, "read as a parameterized key: not supported");
	return kUMSMCKeyNotFound;
}

UMSMCResult
UMSMC::smcWriteKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf)
{
	(void)smc; (void)size; (void)buf;
	noteKey(key, "write: refused (read-only SMC)");
	return kUMSMCKeyNotWritable;
}

UMSMCResult
UMSMC::smcGetKeyFromIndex(uint32_t index, uint32_t *key)
{
	(void)index;
	(void)key;
	return kUMSMCKeyIndexRangeError;
}

UMSMCResult
UMSMC::smcGetKeyInfo(uint32_t key, SMCKeyInfoData *info)
{
	if (info == NULL) {
		return kUMSMCBadArgumentError;
	}
	int64_t r = fRead(key, NULL, 0);
	if (r < 0) {
		noteKey(key, "info: not found");
		return kUMSMCKeyNotFound;
	}
	info->dataSize = (uint32_t)r & 0xffffffffu;
	info->dataType = (uint32_t)((uint64_t)r >> 32);
	info->dataAttributes = 0x80;   /* readable */
	return kUMSMCSuccess;
}

IOReturn
UMSMC::smcRegisterNotificationController(const OSSymbol *type,
    int (*fn)(OSObject *target, const OSSymbol *type, OSObject *val, unsigned long refcon),
    OSObject *target, unsigned long refcon, OSObject **handle)
{
	(void)type; (void)fn; (void)target; (void)refcon;
	if (handle != NULL) {
		*handle = NULL;
	}
	return kIOReturnUnsupported;
}

IOReturn
UMSMC::smcUnregisterNotificationController(OSObject *handle)
{
	(void)handle;
	return kIOReturnUnsupported;
}

IOReturn
UMSMC::smcHandleYPCEvent(SMCParamStruct *in, SMCParamStruct *out, uint32_t smc, unsigned long long *outsize)
{
	(void)in; (void)out; (void)smc; (void)outsize;
	return kIOReturnUnsupported;   /* the AppleSMCClient path: no user client here */
}

IOReturn
UMSMC::smcHandleYPCEventAction(OSObject *target, SMCParamStruct *in, SMCParamStruct *out, void *arg)
{
	(void)target; (void)in; (void)out; (void)arg;
	return kIOReturnUnsupported;
}

IOReturn
UMSMC::sensorHubDirectWriteSensorExchKey(uint32_t key, void *buf)
{
	(void)buf;
	noteKey(key, "sensor-hub write: refused");
	return kIOReturnUnsupported;
}

UMSMCResult
UMSMC::smcTryReadKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf)
{
	return smcReadKeyWithSMC(key, smc, size, buf);
}

UMSMCResult
UMSMC::smcTryReadPKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf, uint64_t psize, void *pbuf)
{
	return smcReadPKeyWithSMC(key, smc, size, buf, psize, pbuf);
}

UMSMCResult
UMSMC::smcTryWriteKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf)
{
	return smcWriteKeyWithSMC(key, smc, size, buf);
}

UMSMCResult
UMSMC::smcTryGetKeyInfo(uint32_t key, SMCKeyInfoData *info)
{
	return smcGetKeyInfo(key, info);
}

IOReturn
UMSMC::changePowerState(unsigned long state, void *arg)
{
	(void)state;
	(void)arg;
	return kIOReturnUnsupported;   /* not in the power tree */
}
