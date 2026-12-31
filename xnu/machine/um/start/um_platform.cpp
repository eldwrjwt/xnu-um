/*
 * xnu-um platform expert: UMPlatformExpert matches the root IOPlatformExpertDevice (device-tree root
 * compatible "xnu-um") in place of the Intel AppleACPIPlatform kext / Apple's ARM platform experts.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: iokit
 *
 * Built into the kernel image, so its personality is not in any kext Info.plist: um_platform_add_personality()
 * adds it to gIOCatalogue between InitIOKit() and StartIOKitMatching() (um_w_pe_init.c). Without it
 * the only candidate is IOPanicPlatform ("Unable to find driver for this platform").
 */
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOCPU.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSUnserialize.h>
#include <IOKit/nvram/IONVRAMController.h>
#include <IOKit/IONVRAM.h>
#include "um_identity.h"
#include <kern/startup.h>
#include <libkern/OSAtomic.h>

extern "C" uint32_t um_platform_ncpus(void);   /* um_firmware.c: vCPUs the host provides */
extern "C" uint32_t um_platform_start_cpus(void); /* um_firmware.c: CPUs to start (< ncpus: shape B B0 slots) */
extern "C" uint64_t um_platform_wall_ns(void); /* um_firmware.c: host CLOCK_REALTIME */
extern "C" void um_ml_cpus_registered(void);   /* um_machine_routines.c: releases ml_wait_max_cpus() */
extern "C" void um_platform_halt_restart(int restart) __attribute__((noreturn)); /* um_firmware.c */
extern "C" char fake_bootuuid[37];             /* bsd/kern/kern_sysctl.c (uuid_string_t), read first by kern.bootuuid */

/*
 * One IOCPU per vCPU, the role AppleACPICPU plays on a Mac. On x86 the IOCPU is only the cpu_id
 * cookie handed to ml_processor_register(): cpu_start() brings secondaries up directly
 * (intel_startCPU -> i386_start_cpu -> ops->cpu_start) and each vCPU calls
 * PE_cpu_machine_init(cpu_id) -> initCPU() from cpu_machine_init().
 */
class UMCPU : public IOCPU
{
	OSDeclareDefaultStructors(UMCPU);

public:
	bool           umInit(IOService *nub, UInt32 cpuNumber);
	void           setMachProcessor(processor_t p) { machProcessor = p; }
	virtual void           initCPU(bool boot) APPLE_KEXT_OVERRIDE;
	virtual void           quiesceCPU(void) APPLE_KEXT_OVERRIDE;
	virtual kern_return_t  startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr) APPLE_KEXT_OVERRIDE;
	virtual void           haltCPU(void) APPLE_KEXT_OVERRIDE;
	virtual const OSSymbol *getCPUName(void) APPLE_KEXT_OVERRIDE;

private:
	const OSSymbol *umName;
};

OSDefineMetaClassAndStructors(UMCPU, IOCPU);

bool
UMCPU::umInit(IOService *nub, UInt32 cpuNumber)
{
	char name[16];

	if (!init() || !attach(nub) || !start(nub)) {
		return false;
	}
	snprintf(name, sizeof(name), "CPU%u", (unsigned)cpuNumber);
	umName = OSSymbol::withCString(name);
	setCPUNumber(cpuNumber);
	setCPUState(kIOCPUStateUninitalized);
	return true;
}

void
UMCPU::initCPU(__unused bool boot)
{
	setCPUState(kIOCPUStateRunning);
}

void
UMCPU::quiesceCPU(void)
{
	setCPUState(kIOCPUStateStopped);
}

kern_return_t
UMCPU::startCPU(__unused vm_offset_t start_paddr, __unused vm_offset_t arg_paddr)
{
	/* not reached on x86: cpu_start() takes the intel_startCPU() shortcut */
	return KERN_FAILURE;
}

void
UMCPU::haltCPU(void)
{
	setCPUState(kIOCPUStateStopped);
}

const OSSymbol *
UMCPU::getCPUName(void)
{
	return umName;
}

/*
 * The NVRAM "flash" behind IODTNVRAM (the role AppleEFINVRAM's store plays on a Mac): one CHRP
 * bank (/chosen nvram-bank-count = 1) held by um_identity.c, written through to the hostfs file
 * named by um.nvram=. IONVRAMCHRPHandler::serializeVariables writes the whole bank on each sync.
 */
class UMNVRAMController : public IONVRAMController
{
	OSDeclareDefaultStructors(UMNVRAMController);

public:
	virtual void     sync(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn select(uint32_t bank) APPLE_KEXT_OVERRIDE;
	virtual IOReturn eraseBank(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn read(IOByteCount offset, UInt8 *buffer, IOByteCount length) APPLE_KEXT_OVERRIDE;
	virtual IOReturn write(IOByteCount offset, UInt8 *buffer, IOByteCount length) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(UMNVRAMController, IONVRAMController);

void
UMNVRAMController::sync(void)
{
	um_nvram_store_sync();
}

IOReturn
UMNVRAMController::select(uint32_t bank)
{
	return bank == 0 ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn
UMNVRAMController::eraseBank(void)
{
	return kIOReturnSuccess;        /* write() replaces the whole bank */
}

IOReturn
UMNVRAMController::read(IOByteCount offset, UInt8 *buffer, IOByteCount length)
{
	return um_nvram_store_read(offset, buffer, length) == 0 ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn
UMNVRAMController::write(IOByteCount offset, UInt8 *buffer, IOByteCount length)
{
	return um_nvram_store_write(offset, buffer, length) == 0 ? kIOReturnSuccess : kIOReturnIOError;
}

class UMPlatformExpert : public IOPlatformExpert
{
	OSDeclareDefaultStructors(UMPlatformExpert);

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual bool getMachineName(char *name, int maxLength) APPLE_KEXT_OVERRIDE;
	virtual bool getModelName(char *name, int maxLength) APPLE_KEXT_OVERRIDE;
	virtual bool getTargetName(char *name, int maxLength) APPLE_KEXT_OVERRIDE;
	virtual bool getProductName(char *name, int maxLength) APPLE_KEXT_OVERRIDE;
	virtual void registerNVRAMController(IONVRAMController *nvram) APPLE_KEXT_OVERRIDE;
	virtual OSString *createSystemSerialNumberString(OSData *myProperty) APPLE_KEXT_OVERRIDE;
	virtual long getGMTTimeOfDay(void) APPLE_KEXT_OVERRIDE;
	virtual void setGMTTimeOfDay(long secs) APPLE_KEXT_OVERRIDE;
	virtual void getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs) APPLE_KEXT_OVERRIDE;
	virtual int haltRestart(unsigned int type) APPLE_KEXT_OVERRIDE;
	using IOPlatformExpert::callPlatformFunction;
	virtual IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1,
	    void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;

	void publishNVRAMDeferred(void);

private:
	void registerCPUs(void);
	void startNVRAM(void);
	bool copyRootString(const char *key, char *name, int maxLength);
};

OSDefineMetaClassAndStructors(UMPlatformExpert, IOPlatformExpert);

/*
 * AppleACPICPU's sequence: register every CPU (start=FALSE), fix the CPU count
 * (ml_set_max_cpus, which releases ml_wait_max_cpus() in commpage_populate), then start them in
 * cpu-number order (start=TRUE -> cpu_topology_start_cpu -> processor_boot; the boot CPU runs
 * cpu_machine_init in place, the others are started through cpu_start). APIC id == vCPU index,
 * as in the synthesized MADT (um_firmware.c).
 */
#if defined(__x86_64__)
void
UMPlatformExpert::registerCPUs(void)
{
	uint32_t n = um_platform_ncpus();
	UMCPU *cpus[64] = {};     /* MAX_CPUS (osfmk/i386/mp.h) */
	processor_t proc;

	for (uint32_t i = 0; i < n; i++) {
		IOService *nub = OSTypeAlloc(IOService);
		char name[16];

		snprintf(name, sizeof(name), "cpu%u", (unsigned)i);
		if (nub == NULL || !nub->init() || !nub->attach(this)) {
			panic("xnu-um: cannot create the %s nub", name);
		}
		nub->setName(name);
		cpus[i] = OSTypeAlloc(UMCPU);
		if (cpus[i] == NULL || !cpus[i]->umInit(nub, i)) {
			panic("xnu-um: cannot create the IOCPU for %s", name);
		}
		nub->release();
		if (ml_processor_register((cpu_id_t)cpus[i], i, &proc, i == 0, FALSE) != KERN_SUCCESS) {
			panic("xnu-um: ml_processor_register(%u) failed", (unsigned)i);
		}
		cpus[i]->setMachProcessor(proc);
	}
	/* shape B B0 (um_slot.c): n counts every slot, only the vCPUs start (the cpus= path); off: start == n */
	const uint32_t start = um_platform_start_cpus();
	ml_set_max_cpus(start < n ? start : n);
	for (uint32_t i = 0; i < n; i++) {
		kern_return_t kr = ml_processor_register((cpu_id_t)cpus[i], i, &proc, i == 0, TRUE);
		if (kr != KERN_SUCCESS && i < start) {
			/* beyond the cpus= limit: cpu_topology_start_cpu refuses, as on a Mac */
			IOLog("UMPlatformExpert: CPU%u not started (%d)\n", (unsigned)i, kr);
		}
		cpus[i]->registerService();
	}
	um_ml_cpus_registered();
	if (start < n) {
		IOLog("UMPlatformExpert: %u CPU slot(s) registered, %u vCPU(s) started\n", (unsigned)n, (unsigned)start);
	} else {
		IOLog("UMPlatformExpert: %u vCPU(s) registered\n", (unsigned)n);
	}
}
#else
/* machine/um/<arch>: registers and starts the CPUs of the device tree's /cpus (arm64: um_a64_platform.cpp) */
extern void um_md_register_cpus(IOService *pe);

void
UMPlatformExpert::registerCPUs(void)
{
	um_md_register_cpus(this);
}
#endif /* __x86_64__ */

bool
UMPlatformExpert::start(IOService *provider)
{
	if (!IOPlatformExpert::start(provider)) {
		return false;
	}
	IOLog("UMPlatformExpert: xnu-um platform (%s)\n", provider->getName());
	/*
	 * No system sleep: a secondary vCPU cannot be started again after sleep (the host refuses a
	 * second cpu_start, -EBUSY), so a wake halts the platform. Clearing IOSleepSupported makes
	 * IOPMSleepEnabled() false for powerd and pmset; callPlatformFunction below answers the root
	 * domain's IOPMSetSleepSupported query with kPCICantSleep, so a sleep request is refused in the
	 * kernel too (kPMPCIUnsupported), as on a Mac with a PCI card that cannot sleep.
	 */
	if (IOPMrootDomain *rd = getPMRootDomain()) {
		rd->setProperty("IOSleepSupported", false);
	}
	registerCPUs();
	/*
	 * What AppleRTC and AppleEFINVRAM publish on a Mac; IOKitInitializeTime() (bsd_init) waits up
	 * to 30 s for each. The RTC is the host's CLOCK_REALTIME (getUTCTimeOfDay below). The NVRAM
	 * controller's registerService() reaches registerNVRAMController() below, which publishes
	 * IOPlatformUUID and the IONVRAM resource (the x86 order: UUID after NVRAM).
	 */
	publishResource("IORTC");
	startNVRAM();
	registerService();
	return true;
}

long
UMPlatformExpert::getGMTTimeOfDay(void)
{
	return (long)(um_platform_wall_ns() / 1000000000ull);
}

void
UMPlatformExpert::setGMTTimeOfDay(__unused long secs)
{
	/* the host clock is not ours to set */
}

/*
 * Without an override IOPlatformExpert::haltRestart falls back to PE_halt_restart, which only a
 * firmware platform (AppleACPIPlatform) sets, and halt_all_cpus() then spins forever. Halt / restart
 * end the host process instead; the panic notifications (kPEPanicBegin/End/Sync, kPEPagingOff, ...)
 * are no-ops here, since the panic path already ends in the machine layer's ml_panic_trap_to_debugger.
 */
int
UMPlatformExpert::haltRestart(unsigned int type)
{
	switch (type) {
	case kPEHaltCPU:
	case kPEUPSDelayHaltCPU:
		um_platform_halt_restart(0);
	case kPERestartCPU:
	case kPEPanicRestartCPU:
		um_platform_halt_restart(1);
	case kPEHangCPU:
		return IOPlatformExpert::haltRestart(type);
	default:
		return 0;
	}
}

IOReturn
UMPlatformExpert::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1,
    void *param2, void *param3, void *param4)
{
	if (functionName != NULL && functionName->isEqualTo("IOPMSetSleepSupported")) {
		if (IOPMrootDomain *rd = getPMRootDomain()) {
			rd->setSleepSupported(kPCICantSleep);
		}
		return kIOReturnSuccess;
	}
	return IOPlatformExpert::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

void
UMPlatformExpert::getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs)
{
	uint64_t ns = um_platform_wall_ns();

	*secs = (clock_sec_t)(ns / 1000000000ull);
	*nsecs = (clock_nsec_t)(ns % 1000000000ull);
}

/*
 * P-K2 handshake between UMPlatformExpert::start (an IOKit matching thread) and the LOCKDOWN startup
 * hook (kernel_bootstrap_thread): whichever comes second publishes /options.
 * 0: neither yet; 1: the PE is waiting for lockdown; 2: lockdown passed, no PE yet; 3: published.
 */
static UMPlatformExpert *um_nvram_pe;
static volatile SInt32 um_nvram_state;

static void
um_platform_nvram_defer(UMPlatformExpert *pe)
{
	pe->retain();
	um_nvram_pe = pe;
	if (OSCompareAndSwap(0, 1, &um_nvram_state)) {
		return;                         /* the lockdown hook will publish */
	}
	if (OSCompareAndSwap(2, 3, &um_nvram_state)) {
		um_nvram_pe = NULL;
		pe->publishNVRAMDeferred();     /* already past lockdown */
		pe->release();
	}
}

static void
um_platform_nvram_lockdown(void)
{
	if (OSCompareAndSwap(0, 2, &um_nvram_state)) {
		return;                         /* the PE has not started; it publishes when it does */
	}
	if (OSCompareAndSwap(1, 3, &um_nvram_state)) {
		UMPlatformExpert *pe = um_nvram_pe;

		um_nvram_pe = NULL;
		pe->publishNVRAMDeferred();
		pe->release();
	}
}
STARTUP(LOCKDOWN, STARTUP_RANK_FIRST, um_platform_nvram_lockdown);

void
UMPlatformExpert::startNVRAM(void)
{
	const struct um_identity *id = um_identity_get(NULL);   /* decided at the device-tree build */
	const char *notes = um_identity_notes();

	if (notes[0] != 0) {
		IOLog("%s", notes);
	}
	IOLog("UMPlatformExpert: model %s, board-id %s, serial %s, system-id %s (%s)\n", id->model,
	    id->board_id, id->serial, id->system_id_str, id->system_id_source);
	IOLog("UMPlatformExpert: boot-uuid %s, NVRAM %s\n", id->have_boot_uuid ? id->boot_uuid : "(none)",
	    id->nvram_desc);
	/*
	 * kern.bootuuid: on a Mac /chosen boot-uuid, which IOFindBSDRoot also treats as "root on the media
	 * with this UUID" and so cannot be used with rd=hostfs. kern.bootuuid (and kern.bootobjectspath on
	 * x86) read fake_bootuuid first, the hook imageboot uses for the same situation.
	 */
	if (id->have_boot_uuid && fake_bootuuid[0] == 0) {
		strlcpy(fake_bootuuid, id->boot_uuid, 37);
	}
	/*
	 * P-K2: /options appears only after the security extensions are loaded, as on an Intel Mac where
	 * AppleEFINVRAM publishes it after matching. AppleImage4's phase 0 (image4_start, from
	 * mac_policy_initmach -> loadSecurityExtensions) looks up /options and, when it exists, queries a
	 * property with a NULL key on x86 (IODTNVRAM::getProperty(NULL) -> strnlen(NULL)). Its phase 1
	 * needs /options to exist, so it is published at STARTUP_SUB_LOCKDOWN (after mac_policy_initmach,
	 * before bsd_init, whose IOKitInitializeTime waits for IONVRAM).
	 */
	um_platform_nvram_defer(this);
}

/* The deferred half of startNVRAM: the IODTNVRAM on /options, then the controller (-> IONVRAM). */
void
UMPlatformExpert::publishNVRAMDeferred(void)
{
	UMNVRAMController *nvc = OSTypeAlloc(UMNVRAMController);

	/*
	 * x86 never calls ConfigureIOKit() (IOPlatformExpertDevice::configureDefaults is the ARM path), so
	 * create the IODTNVRAM on /options here: publishNVRAM() -> createNVRAM(), which starts it from
	 * /chosen nvram-proxy-data.
	 */
	IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);

	if (options == NULL) {
		/* the device tree has no /options (um_firmware.c, P-K2): add the node createNVRAM() needs */
		IORegistryEntry *dtRoot = IORegistryEntry::fromPath("/", gIODTPlane);

		options = new IORegistryEntry;
		if (dtRoot == NULL || options == NULL || !options->init()) {
			panic("xnu-um: cannot create IODeviceTree:/options");
		}
		options->setName("options");
		options->attachToParent(dtRoot, gIODTPlane);
		dtRoot->release();
	}
	options->release();
	publishNVRAM();
	IOLog("UMPlatformExpert: /options (IODTNVRAM) published after the security extensions\n");
	if (nvc == NULL || !nvc->init() || !nvc->attach(this) || !nvc->start(this)) {
		panic("xnu-um: cannot start the NVRAM controller");
	}
	nvc->registerService();         /* -> registerNVRAMController(nvc) */
	nvc->release();

#if XNU_UM_TESTS
	/* um.nvram_test=1: a boot counter in NVRAM, to check persistence across boots */
	uint32_t test = 0;
	if (PE_parse_boot_argn("um.nvram_test", &test, sizeof(test)) && test != 0) {
		uint32_t count = 0;
		unsigned int len = sizeof(count);
		bool had = PEReadNVRAMProperty("xnu-um-test-count", &count, &len) && len == sizeof(count);

		count = had ? count + 1 : 1;
		bool ok = PEWriteNVRAMProperty("xnu-um-test-count", &count, sizeof(count));
		IOLog("UMPlatformExpert: NVRAM test: xnu-um-test-count %s, now %u, write %s\n",
		    had ? "read" : "absent", count, ok ? "ok" : "failed");
	}
#endif /* XNU_UM_TESTS */
}

void
UMPlatformExpert::registerNVRAMController(IONVRAMController *nvram)
{
	/*
	 * IOPlatformExpert's version (x86) does the panic-watchdog / osenvironment handling, publishes
	 * IOPlatformUUID and IONVRAM, but hands the controller to no one; IODTPlatformExpert gives it to
	 * its dtNVRAM. Do the latter for gIOOptionsEntry, the IODTNVRAM createNVRAM() put on /options.
	 */
	IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
	IODTNVRAM *dtNVRAM = OSDynamicCast(IODTNVRAM, options);

	if (dtNVRAM != NULL) {
		dtNVRAM->registerNVRAMController(nvram);
	} else {
		IOLog("UMPlatformExpert: no IODTNVRAM on /options; NVRAM unavailable\n");
	}
	OSSafeReleaseNULL(options);
	IOPlatformExpert::registerNVRAMController(nvram);
}

/* root "serial-number" is a C string (um_firmware.c), as IOPlatformExpertDevice::configureDefaults reads it */
OSString *
UMPlatformExpert::createSystemSerialNumberString(OSData *myProperty)
{
	char buf[64];
	size_t n = myProperty != NULL ? myProperty->getLength() : 0;

	if (n == 0) {
		return NULL;
	}
	strlcpy(buf, (const char *)myProperty->getBytesNoCopy(), n < sizeof(buf) ? n : sizeof(buf));
	return OSString::withCString(buf);
}

bool
UMPlatformExpert::copyRootString(const char *key, char *name, int maxLength)
{
	OSData *d = OSDynamicCast(OSData, getProvider()->getProperty(key));

	if (d == NULL || d->getLength() == 0 || maxLength <= 0) {
		return false;
	}
	strlcpy(name, (const char *)d->getBytesNoCopy(), ((size_t)maxLength < (size_t)d->getLength() ? (size_t)maxLength : (size_t)d->getLength()));
	return true;
}

/* hw.machine (and uname -m): the architecture, as AppleACPIPlatformExpert reports it */
bool
UMPlatformExpert::getMachineName(char *name, int maxLength)
{
	strlcpy(name, "x86_64", (size_t)maxLength);
	return true;
}

/* hw.model: the device-tree root "model" (um.model=) */
bool
UMPlatformExpert::getModelName(char *name, int maxLength)
{
	if (!copyRootString("model", name, maxLength)) {
		strlcpy(name, "VMware7,1", (size_t)maxLength);
	}
	return true;
}

/* hw.target: IODTPlatformExpert on x86 reports the T2 bridge model, "" without a bridge */
bool
UMPlatformExpert::getTargetName(char *name, int maxLength)
{
	if (maxLength > 0) {
		name[0] = 0;
	}
	return true;
}

/* hw.product: the model on x86 (IODTPlatformExpert::getProductName) */
bool
UMPlatformExpert::getProductName(char *name, int maxLength)
{
	return getModelName(name, maxLength);
}

static const char um_platform_personality[] =
    "("
    "  {"
    "    'IOClass'         = UMPlatformExpert;"
    "    'IOProviderClass' = IOPlatformExpertDevice;"
    "    'IONameMatch'     = 'xnu-um';"
    "    'IOProbeScore'    = 10000:32;"
    "  }"
    ")";

extern "C" void um_platform_add_personality(void);

extern "C" void
um_platform_add_personality(void)
{
	OSString *err = NULL;
	OSObject *obj = OSUnserialize(um_platform_personality, &err);
	OSArray *array = OSDynamicCast(OSArray, obj);

	if (array == NULL || !gIOCatalogue || !gIOCatalogue->addDrivers(array, false)) {
		panic("xnu-um: cannot add the UMPlatformExpert personality (%s)",
		    err ? err->getCStringNoCopy() : "addDrivers failed");
	}
	OSSafeReleaseNULL(obj);
	OSSafeReleaseNULL(err);
}
