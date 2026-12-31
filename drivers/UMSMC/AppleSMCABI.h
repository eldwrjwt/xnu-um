/*
 * The binary interface of Apple's com.apple.driver.AppleSMC classes that UMSMC derives from (macOS 26 x86_64, boot KC
 * entry, AppleSMC 3.1.9). A declaration only, written from the entry's exported symbol names, vtables and metaclass
 * constructors (read-only static inspection, include/um/PROPOSALS.md P-SMC1..3); no Apple code or header is copied.
 *
 *   AppleSMCFamily : IOService  abstract, 0xc0 bytes. Its own virtuals start at vtable slot 268 (vptr + 0x850):
 *                               smcReadKey ... _RESERVEDAppleSMCFamily9, 32 slots, 7 of them pure.
 *   AppleSMC : AppleSMCFamily   0x2f8 bytes; implements the 7 pure virtuals with the SMC hardware (port/MMIO).
 *
 * Only the slot order and the object sizes matter for the ABI. The host kext binder (host/loader/kext.c,
 * kxld_vtable_patch semantics) re-points every slot UMSMC inherits at Apple's implementation by name, so an
 * inherited method needs no exact signature here; methods UMSMC implements must have the caller's argument types.
 * SMC status results are a UInt8 in al; UMSMC returns them zero-extended in 32 bits (valid for either width).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMSMC_APPLESMCABI_H
#define UMSMC_APPLESMCABI_H

#include <IOKit/IOService.h>

#define UMSMC_KEY4(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

/* SMC status codes (the SMC protocol's result byte) */
enum {
	kUMSMCSuccess            = 0x00,
	kUMSMCError              = 0x01,
	kUMSMCKeyNotFound        = 0x84,
	kUMSMCKeyNotWritable     = 0x86,
	kUMSMCKeySizeMismatch    = 0x87,
	kUMSMCBadArgumentError   = 0x89,
	kUMSMCKeyIndexRangeError = 0xb8,
	kUMSMCUnsupported        = 0xcb,   /* AppleSMCFamily's smcTry* defaults */
};
typedef uint32_t UMSMCResult;

/* AppleSMCFamily::_checkAndSwizzle reads dataSize at +0 and dataAttributes at +8 */
struct SMCKeyInfoData {
	uint32_t dataSize;
	uint32_t dataType;
	uint8_t  dataAttributes;
};
struct SMCVersion;
struct SMCParamStruct;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Woverloaded-virtual"

class AppleSMCFamily : public IOService
{
	OSDeclareAbstractStructors(AppleSMCFamily);
public:
	virtual UMSMCResult smcReadKey(uint32_t key, uint64_t size, void *buf);                                  /* 268 */
	virtual UMSMCResult smcReadPKey(uint32_t key, uint64_t size, void *buf, uint64_t psize, void *pbuf);
	virtual UMSMCResult smcReadKeyHostEndian(uint32_t key, uint64_t size, void *buf);
	virtual UMSMCResult smcWriteKey(uint32_t key, uint64_t size, void *buf);
	virtual UMSMCResult smcWriteKeyHostEndian(uint32_t key, uint64_t size, void *buf);
	virtual UMSMCResult smcReadKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf) = 0;          /* 273 */
	virtual UMSMCResult smcReadPKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf, uint64_t psize, void *pbuf);
	virtual UMSMCResult smcWriteKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf) = 0;
	virtual UMSMCResult smcGetKeyCount(uint32_t *count);
	virtual UMSMCResult smcGetKeyFromIndex(uint32_t index, uint32_t *key) = 0;
	virtual UMSMCResult smcGetKeyInfo(uint32_t key, SMCKeyInfoData *info) = 0;                               /* 278 */
	virtual IOReturn    smcRegisterNotificationController(const OSSymbol *type,
	    int (*fn)(OSObject *target, const OSSymbol *type, OSObject *val, unsigned long refcon),
	    OSObject *target, unsigned long refcon, OSObject **handle) = 0;
	virtual IOReturn    smcUnregisterNotificationController(OSObject *handle) = 0;
	virtual UMSMCResult smcGetVers(SMCVersion *vers);
	virtual UMSMCResult smcGetVersWithSMC(uint8_t smc, SMCVersion *vers);
	virtual IOReturn    smcHandleYPCEvent(SMCParamStruct *in, SMCParamStruct *out, uint32_t smc, unsigned long long *outsize);
	virtual OSObject   *copyProperty(const char *key);                                                       /* 284 */
	virtual IOReturn    changePowerState(unsigned long state, void *arg);
	virtual void        _RESERVEDAppleSMCFamily10();
	virtual IOReturn    sensorHubDirectWriteSensorExchKey(uint32_t key, void *buf);
	virtual void        smcPublishVersion();
	virtual IOReturn    smcHandleYPCEventAction(OSObject *target, SMCParamStruct *in, SMCParamStruct *out, void *arg) = 0;
	virtual UMSMCResult smcTryReadKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf);           /* 290 */
	virtual UMSMCResult smcTryReadPKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf, uint64_t psize, void *pbuf);
	virtual UMSMCResult smcTryWriteKeyWithSMC(uint32_t key, uint8_t smc, uint64_t size, void *buf);
	virtual UMSMCResult smcTryGetKeyInfo(uint32_t key, SMCKeyInfoData *info);
	virtual void        _RESERVEDAppleSMCFamily4();
	virtual void        _RESERVEDAppleSMCFamily5();
	virtual void        _RESERVEDAppleSMCFamily6();
	virtual void        _RESERVEDAppleSMCFamily7();
	virtual void        _RESERVEDAppleSMCFamily8();
	virtual void        _RESERVEDAppleSMCFamily9();                                                          /* 299 */
protected:
	uint8_t             _umFamilyOpaque[0xc0 - 0x88];
};

class AppleSMC : public AppleSMCFamily
{
	OSDeclareDefaultStructors(AppleSMC);
protected:
	uint8_t             _umAppleSMCOpaque[0x2f8 - 0xc0];
};

#pragma clang diagnostic pop

#endif
