/*
 * UMPCIBridge: our own ABI declarations for the parts of Apple's binary com.apple.iokit.IOPCIFamily 2.9 (macOS 26
 * boot KC) that the bridge subclasses or calls. Written from the binary's vtable dumps: slot order and mangled names
 * only, no Apple header text.
 * Sizes from the OSMetaClass constructors: IOPCIBridge 0xa0, IOPCIHostBridge 0xb8, IOPCIDevice 0xb8.
 * Non-virtual members are not declared unless called. The host binder patches every inherited slot against the
 * KC parent's vtable (host/loader/kext.c vt_patch), so only positions and the names we call or override matter.
 */
#ifndef UMPCI_IOPCI_ABI_H
#define UMPCI_IOPCI_ABI_H

#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORangeAllocator.h>
#include <IOKit/IOInterruptController.h>

/* 32 bits, passed in a register: bits 0-7 register, 8-10 function, 11-15 device, 16-23 bus, 24-27 extended register */
union IOPCIAddressSpace {
	UInt32 bits;
};

enum tIOPCILinkSpeed {
	kUMPCILinkSpeedDummy = 0
};

enum {
	kIOInterruptTypePCIMessaged  = 0x00010000,   /* IOService::getInterruptType bits IOPCIFamily sets */
	kIOInterruptTypePCIMessagedX = 0x00020000,
};

class IOPCIDevice;
class IOAGPDevice;
class IOPCIConfigEntry;
class IOPCIEventSource;
struct IOPCIEvent;
typedef void (*IOPCIEventAction)(OSObject *owner, IOPCIEventSource *src, const IOPCIEvent *event);

class IOPCIBridge : public IOService {
	OSDeclareAbstractStructors(IOPCIBridge)
public:
	using IOService::callPlatformFunction;
	/* IOService slots IOPCIBridge overrides and we call non-virtually */
	virtual IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1,
	    void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;

	/* own virtuals, slot 0x850 on */
	virtual bool isDTNub(IOPCIDevice *nub);                                                     /* 0x850 */
	virtual IOReturn probeBus(IOService *provider, UInt8 busNum);                               /* 0x858 */
	virtual UInt8 firstBusNum(void);                                                            /* 0x860 */
	virtual UInt8 lastBusNum(void);                                                             /* 0x868 */
	virtual IOReturn spaceFromProperties(OSDictionary *propTable, IOPCIAddressSpace *space);    /* 0x870 */
	virtual OSDictionary *constructProperties(IOPCIAddressSpace space);                         /* 0x878 */
	virtual IOPCIDevice *createNub(OSDictionary *from);                                         /* 0x880 */
	virtual bool initializeNub(IOPCIDevice *nub, OSDictionary *from);                           /* 0x888 */
	virtual bool publishNub(IOPCIDevice *nub, UInt32 index);                                    /* 0x890 */
	virtual bool addBridgeMemoryRange(UInt64 start, UInt64 length, bool host);                  /* 0x898 */
	virtual bool addBridgeIORange(UInt64 start, UInt64 length);                                 /* 0x8a0 */
	virtual bool constructRange(IOPCIAddressSpace *flags, UInt64 phys, UInt64 len, OSArray *array); /* 0x8a8 */
	virtual bool matchNubWithPropertyTable(IOService *nub, OSDictionary *table, SInt32 *score); /* 0x8b0 */
	virtual bool compareNubName(const IOService *nub, OSString *name, OSString **matched) const; /* 0x8b8 */
	virtual bool pciMatchNub(IOPCIDevice *nub, OSDictionary *table, SInt32 *score);            /* 0x8c0 */
	virtual bool matchKeys(IOPCIDevice *nub, const char *keys, UInt32 defaultMask, UInt8 regNum); /* 0x8c8 */
	virtual IOReturn getNubResources(IOService *nub);                                           /* 0x8d0 */
	virtual IOReturn getNubAddressing(IOPCIDevice *nub);                                        /* 0x8d8 */
	virtual IOReturn getDTNubAddressing(IOPCIDevice *nub);                                      /* 0x8e0 */
	virtual bool configure(IOService *provider);                                                /* 0x8e8 */
	virtual IODeviceMemory *ioDeviceMemory(void) = 0;                                           /* 0x8f0 */
	virtual UInt32 configRead32(IOPCIAddressSpace space, UInt8 offset) = 0;                     /* 0x8f8 */
	virtual void configWrite32(IOPCIAddressSpace space, UInt8 offset, UInt32 data) = 0;         /* 0x900 */
	virtual UInt16 configRead16(IOPCIAddressSpace space, UInt8 offset) = 0;                     /* 0x908 */
	virtual void configWrite16(IOPCIAddressSpace space, UInt8 offset, UInt16 data) = 0;         /* 0x910 */
	virtual UInt8 configRead8(IOPCIAddressSpace space, UInt8 offset) = 0;                       /* 0x918 */
	virtual void configWrite8(IOPCIAddressSpace space, UInt8 offset, UInt8 data) = 0;           /* 0x920 */
	virtual IOPCIAddressSpace getBridgeSpace(void) = 0;                                         /* 0x928 */
	virtual UInt32 findPCICapability(IOPCIAddressSpace space, UInt8 capabilityID, UInt8 *offset); /* 0x930 */
	virtual IOReturn setDevicePowerState(IOPCIDevice *device, unsigned long whatToDo);         /* 0x938 */
	virtual IOReturn saveDeviceState(IOPCIDevice *device, IOOptionBits options);               /* 0x940 */
	virtual IOReturn restoreDeviceState(IOPCIDevice *device, IOOptionBits options);            /* 0x948 */
	virtual IOReturn createAGPSpace(IOAGPDevice *master, IOOptionBits options, UInt64 *address, UInt64 *length); /* 0x950 */
	virtual IOReturn destroyAGPSpace(IOAGPDevice *master);                                      /* 0x958 */
	virtual IORangeAllocator *getAGPRangeAllocator(IOAGPDevice *master);                        /* 0x960 */
	virtual IOOptionBits getAGPStatus(IOAGPDevice *master, IOOptionBits options);               /* 0x968 */
	virtual IOReturn resetAGPDevice(IOAGPDevice *master, IOOptionBits options);                 /* 0x970 */
	virtual IOReturn getAGPSpace(IOAGPDevice *master, UInt64 *address, UInt64 *length);         /* 0x978 */
	virtual IOReturn commitAGPMemory(IOAGPDevice *master, IOMemoryDescriptor *memory, UInt64 agpOffset, IOOptionBits options); /* 0x980 */
	virtual IOReturn releaseAGPMemory(IOAGPDevice *master, IOMemoryDescriptor *memory, UInt64 agpOffset, IOOptionBits options); /* 0x988 */
	virtual bool addBridgePrefetchableMemoryRange(UInt64 start, UInt64 length, bool host);      /* 0x990 */
	virtual UInt32 extendedFindPCICapability(IOPCIAddressSpace space, UInt32 capabilityID, UInt64 *offset); /* 0x998 */
	virtual IOReturn setDeviceASPMState(IOPCIDevice *device, IOService *client, IOOptionBits state); /* 0x9a0 */
	virtual IOReturn checkLink(UInt32 options);                                                 /* 0x9a8 */
	virtual IOReturn enableLTR(IOPCIDevice *device, bool enable);                               /* 0x9b0 */
	virtual IOPCIEventSource *createEventSource(IOPCIDevice *device, OSObject *owner, IOPCIEventAction action, UInt32 options); /* 0x9b8 */
	virtual UInt32 extendedFindPCICapability(IOPCIConfigEntry *entry, UInt32 capabilityID, UInt64 *offset); /* 0x9c0 */
	virtual IOReturn setLinkSpeed(tIOPCILinkSpeed linkSpeed, bool retrain) = 0;                 /* 0x9c8 */
	virtual IOReturn getLinkSpeed(tIOPCILinkSpeed *linkSpeed) = 0;                              /* 0x9d0 */
	virtual IOReturn warmResetDisable(void);                                                    /* 0x9d8 */
	virtual IOReturn warmResetEnable(void);                                                     /* 0x9e0 */
	virtual bool supportsWarmReset(void);                                                       /* 0x9e8 */
	virtual IOReturn waitForLinkUp(IOPCIDevice *device);                                        /* 0x9f0 */
	virtual IOReturn busProbe(IOPCIDevice *device, IOOptionBits options);                       /* 0x9f8 */
private:
	virtual void _RESERVEDIOPCIBridge14(void);                                                  /* 0xa00 */
	virtual void _RESERVEDIOPCIBridge15(void);
	virtual void _RESERVEDIOPCIBridge16(void);
	virtual void _RESERVEDIOPCIBridge17(void);
	virtual void _RESERVEDIOPCIBridge18(void);
	virtual void _RESERVEDIOPCIBridge19(void);
	virtual void _RESERVEDIOPCIBridge20(void);
	virtual void _RESERVEDIOPCIBridge21(void);
	virtual void _RESERVEDIOPCIBridge22(void);
	virtual void _RESERVEDIOPCIBridge23(void);
	virtual void _RESERVEDIOPCIBridge24(void);
	virtual void _RESERVEDIOPCIBridge25(void);
	virtual void _RESERVEDIOPCIBridge26(void);
	virtual void _RESERVEDIOPCIBridge27(void);
	virtual void _RESERVEDIOPCIBridge28(void);
	virtual void _RESERVEDIOPCIBridge29(void);
	virtual void _RESERVEDIOPCIBridge30(void);
	virtual void _RESERVEDIOPCIBridge31(void);                                                  /* 0xa88 */
	void *_umpci_bridge_ivars[3];                                                               /* 0x88..0xa0 */
};

class IOPCIHostBridge : public IOPCIBridge {
	OSDeclareDefaultStructors(IOPCIHostBridge)
public:
	virtual IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual bool configure(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setLinkSpeed(tIOPCILinkSpeed linkSpeed, bool retrain) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getLinkSpeed(tIOPCILinkSpeed *linkSpeed) APPLE_KEXT_OVERRIDE;
private:
	void *_umpci_hostbridge_ivars[3];                                                           /* 0xa0..0xb8 */
};

/* Called only (never subclassed): slot order 0x850-0x970 */
class IOPCIDevice : public IOService {
	OSDeclareDefaultStructors(IOPCIDevice)
public:
	virtual UInt32 configRead32(IOPCIAddressSpace space, UInt8 offset);                         /* 0x850 */
	virtual void configWrite32(IOPCIAddressSpace space, UInt8 offset, UInt32 data);
	virtual UInt16 configRead16(IOPCIAddressSpace space, UInt8 offset);
	virtual void configWrite16(IOPCIAddressSpace space, UInt8 offset, UInt16 data);
	virtual UInt8 configRead8(IOPCIAddressSpace space, UInt8 offset);
	virtual void configWrite8(IOPCIAddressSpace space, UInt8 offset, UInt8 data);               /* 0x878 */
	virtual UInt32 configRead32(UInt8 offset);                                                  /* 0x880 */
	virtual UInt16 configRead16(UInt8 offset);
	virtual UInt8 configRead8(UInt8 offset);
	virtual void configWrite32(UInt8 offset, UInt32 data);
	virtual void configWrite16(UInt8 offset, UInt16 data);
	virtual void configWrite8(UInt8 offset, UInt8 data);                                        /* 0x8a8 */
	virtual IOReturn saveDeviceState(IOOptionBits options = 0);                                 /* 0x8b0 */
	virtual IOReturn restoreDeviceState(IOOptionBits options = 0);
	virtual UInt32 setConfigBits(UInt8 offset, UInt32 mask, UInt32 value);                      /* 0x8c0 */
	virtual bool setMemoryEnable(bool enable);                                                  /* 0x8c8 */
	virtual bool setIOEnable(bool enable, bool exclusive = false);                              /* 0x8d0 */
	virtual bool setBusMasterEnable(bool enable);                                               /* 0x8d8 */
	virtual UInt32 findPCICapability(UInt8 capabilityID, UInt8 *offset = NULL);                 /* 0x8e0 */
	virtual UInt8 getBusNumber(void);                                                           /* 0x8e8 */
	virtual UInt8 getDeviceNumber(void);
	virtual UInt8 getFunctionNumber(void);                                                      /* 0x8f8 */
	virtual IODeviceMemory *getDeviceMemoryWithRegister(UInt8 reg);                            /* 0x900 */
	virtual IOMemoryMap *mapDeviceMemoryWithRegister(UInt8 reg, IOOptionBits options = 0);      /* 0x908 */
	virtual IODeviceMemory *ioDeviceMemory(void);                                               /* 0x910 */
	/* 0x918.. not called */
};

#if defined(__x86_64__)
static_assert(sizeof(IOService) == 0x88, "IOService size differs from the KC's");
static_assert(sizeof(IOPCIBridge) == 0xa0, "IOPCIBridge size");
static_assert(sizeof(IOPCIHostBridge) == 0xb8, "IOPCIHostBridge size");
#endif

#endif /* UMPCI_IOPCI_ABI_H */
