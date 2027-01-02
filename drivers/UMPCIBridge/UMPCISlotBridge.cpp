/*
 * UMPCIBridge.kext (drivers/UMPCIBridge/build.sh): the PCI slot's host bridge, without any register access of its
 * own, plus one read-only report per published nub:
 *   UMPCISlotBridge : IOPCIHostBridge (Apple's IOPCIFamily, boot KC), matched on IOResources. Its one function 00:01.0
 *   is built from the host's slot info (um_pcislot_info): ids, class, the register BARs and the memory BAR at the
 *   kernel's fixed addresses (moves refused and counted), a plain MSI capability (1 message), the host's mem32 and
 *   pref windows, the slot's irq line into Apple's IOPCIMessagedInterruptController.
 *   publishNub: after Apple's publishNub, one line with the nub's ids and class read back through its config space,
 *   and the count of refused moves. Config space only; no BAR is touched, and the nub's device memory is neither
 *   built nor read here (matching builds it on its own thread as the nub is registered; building it a second time
 *   here races with that: "BAR0 not mapped").
 *   A device that dies: the host kicks the line once more and every take is then empty; an interrupt that takes
 *   nothing reads the slot's info, and once it says gone the nub is terminated on a thread, once (goneCall), so the
 *   device's driver gets willTerminate and stop as for a device pulled out and can end its waits.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOInterrupts.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <um/hostops.h>
#include "iopci_abi.h"

extern "C" {
bool _ZN32IOPCIMessagedInterruptController4initEj(void *self, UInt32 numVectors);
boolean_t ml_set_interrupts_enabled(boolean_t enable);
boolean_t ml_get_interrupts_enabled(void);
/* the slot's kernel side (um_pcislot.h, um_private.h): bound by name by the host's kext binder */
extern bool um_pcislot_on;
uint64_t um_pcislot_bar_pa(uint32_t slot, uint32_t bar);
const struct um_pci_slot_info *um_pcislot_info(uint32_t slot);
typedef void (*um_irq_handler_t)(void *refcon, uint32_t line);
int um_irq_register(uint32_t line, um_irq_handler_t handler, void *refcon);
void um_irq_unregister(uint32_t line);
extern const struct um_hostops *um_ops;
}

#define LOG(fmt, ...) do { if (ml_get_interrupts_enabled()) IOLog("UMPCISLOT " fmt "\n", ##__VA_ARGS__); } while (0)

enum { kDevNum = 1, kMsiCap = 0x40 };
enum : uint32_t { kSlotGone = 2u };   /* um_pci_slot_info.flags: the device is gone (host dev/pci, um_pcislot.c) */

static void
put32(UInt8 *c, unsigned off, UInt32 v)
{
	c[off] = (UInt8)v; c[off + 1] = (UInt8)(v >> 8); c[off + 2] = (UInt8)(v >> 16); c[off + 3] = (UInt8)(v >> 24);
}

class UMPCISlotBridge : public IOPCIHostBridge {
	OSDeclareDefaultStructors(UMPCISlotBridge)
public:
	using IOPCIBridge::callPlatformFunction;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool configure(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
	    void *param3, void *param4) APPLE_KEXT_OVERRIDE;
	IODeviceMemory *ioDeviceMemory(void) APPLE_KEXT_OVERRIDE;
	UInt32 configRead32(IOPCIAddressSpace space, UInt8 offset) APPLE_KEXT_OVERRIDE;
	void configWrite32(IOPCIAddressSpace space, UInt8 offset, UInt32 data) APPLE_KEXT_OVERRIDE;
	UInt16 configRead16(IOPCIAddressSpace space, UInt8 offset) APPLE_KEXT_OVERRIDE;
	void configWrite16(IOPCIAddressSpace space, UInt8 offset, UInt16 data) APPLE_KEXT_OVERRIDE;
	UInt8 configRead8(IOPCIAddressSpace space, UInt8 offset) APPLE_KEXT_OVERRIDE;
	void configWrite8(IOPCIAddressSpace space, UInt8 offset, UInt8 data) APPLE_KEXT_OVERRIDE;
	IOPCIAddressSpace getBridgeSpace(void) APPLE_KEXT_OVERRIDE;
	bool publishNub(IOPCIDevice *nub, UInt32 index) APPLE_KEXT_OVERRIDE;

	static void irqHandler(void *refcon, uint32_t line);
	UInt64 takeAndDeliver(void);
	void checkGone(void);
	static void goneCall(thread_call_param_t me, thread_call_param_t unused);
	volatile UInt32 fIrqs, fTaken, fDelivered, fDropped, fMoves;
	volatile UInt32 fGone;    /* 1 once the slot was found gone: the nub is ended once (goneCall) */
	IOPCIDevice *fNub;        /* the published nub, retained, or NULL; set before the nub is registered */
	thread_call_t fGoneCall;
	volatile UInt32 fIrqOn;   /* 1 while the line's handler may use this object (cleared before a failed start returns) */
	UInt64 fBarPa[6];

private:
	bool present(IOPCIAddressSpace s, unsigned *off, UInt8 offset);
	UInt32 rd32(unsigned off) const;
	void wrMerge(unsigned off, unsigned size, UInt32 val);
	IOSimpleLock *fLock;
	IOInterruptController *fMsi;
	const struct um_pci_slot_info *fInfo;
	UInt8 fCfg[4096];
	UInt32 fBarSize[6], fBarFlags[6];   /* config-space flags bits (0x4 64-bit, 0x8 prefetchable) */
	UInt8 fSizing[6];
};

OSDefineMetaClassAndStructors(UMPCISlotBridge, IOPCIHostBridge)

bool
UMPCISlotBridge::start(IOService *provider)
{
	fInfo = um_pcislot_info(0);
	if (!__atomic_load_n(&um_pcislot_on, __ATOMIC_ACQUIRE) || !fInfo) {
		LOG("RESULT0 on=0 info=%d: no slot, no bridge", fInfo != NULL);
		return false;
	}
	fLock = IOSimpleLockAlloc();
	if (!fLock) {
		return false;
	}
	bzero(fCfg, sizeof(fCfg));
	put32(fCfg, 0x00, ((UInt32)fInfo->device << 16) | fInfo->vendor);
	put32(fCfg, 0x04, 0x00100000);                  /* status: capability list */
	put32(fCfg, 0x08, fInfo->class_rev);
	for (unsigned b = 0; b < 6; b++) {
		fBarPa[b] = um_pcislot_bar_pa(0, b);
		/* the register BARs, and the memory BAR when the host offered it (memfd_len) and the kernel placed it (at
		   memfd_pa, below RAM and below 4 GiB); each at most 1 GiB, so the size fits the low half */
		const bool reg = (fInfo->bar_flags[b] & UM_PCI_BAR_TRAP) != 0;
		const bool mem = (fInfo->bar_flags[b] & UM_PCI_BAR_MEMORY) && fInfo->memfd_len;
		if (!(reg || mem) || fInfo->bar_size[b] == 0 || fInfo->bar_size[b] > (1ull << 30) || fBarPa[b] == 0) {
			fBarPa[b] = 0;
			continue;
		}
		fBarSize[b] = (UInt32)fInfo->bar_size[b];
		fBarFlags[b] = ((fInfo->bar_flags[b] & UM_PCI_BAR_64) ? 0x4 : 0) | ((fInfo->bar_flags[b] & UM_PCI_BAR_PREF) ? 0x8 : 0);
		put32(fCfg, 0x10 + 4 * b, (UInt32)fBarPa[b] | fBarFlags[b]);
		if (fInfo->bar_flags[b] & UM_PCI_BAR_64) {
			b++;                                    /* the upper half: the pa's high 32 bits (0 below 4 GiB) */
			put32(fCfg, 0x10 + 4 * b, (UInt32)(fBarPa[b - 1] >> 32));
		} else if (fBarPa[b] >> 32) {
			fBarPa[b] = 0;                          /* a 32-bit BAR above 4 GiB cannot be programmed */
			fBarSize[b] = 0;
			put32(fCfg, 0x10 + 4 * b, 0);
		}
	}
	put32(fCfg, 0x2c, ((UInt32)fInfo->device << 16) | fInfo->vendor);
	fCfg[0x34] = kMsiCap;
	put32(fCfg, kMsiCap + 0, 0x00800005);           /* MSI, 64-bit address capable, 1 message */

	OSObject *o = OSMetaClass::allocClassWithName("IOPCIMessagedInterruptController");
	fMsi = OSDynamicCast(IOInterruptController, o);
	if (!fMsi || !_ZN32IOPCIMessagedInterruptController4initEj(fMsi, 32)) {
		LOG("bridge: no IOPCIMessagedInterruptController");
		OSSafeReleaseNULL(o);
		fMsi = NULL;
	}
	fGoneCall = thread_call_allocate(goneCall, this);
	if (!fGoneCall) {
		LOG("bridge: no thread call: a device that dies is not ended (its driver's waits go on)");
	}
	if (fMsi) {
		__atomic_store_n(&fIrqOn, 1, __ATOMIC_RELEASE);
		const int r = um_irq_register(fInfo->irq_line, irqHandler, this);
		LOG("bridge: irq line %u registered -> %d", fInfo->irq_line, r);
		if (!takeAndDeliver()) {                    /* right after every registration */
			checkGone();                        /* a device that died before the handler was there */
		}
	}
	LOG("bridge: slot %04x:%04x class %08x, BAR0 pa %s, BAR2 pa %s%s, BAR4 pa %s, %u vectors", fInfo->vendor,
	    fInfo->device, fInfo->class_rev, fBarPa[0] ? "set" : "none", fBarPa[2] ? "set" : "none",
	    fBarPa[2] >> 32 ? " (above 4 GiB)" : "", fBarPa[4] ? "set" : "none", fInfo->vectors);
	bool ok = IOPCIHostBridge::start(provider);
	LOG("bridge: IOPCIHostBridge::start -> %d", ok);
	if (!ok && fMsi) {
		/* the object may be freed after a failed start; the handler must never reach it again */
		__atomic_store_n(&fIrqOn, 0, __ATOMIC_RELEASE);
		um_irq_unregister(fInfo->irq_line);
		/* a handler already running on another CPU may still hold `this`; one reference is kept
		   for the rest of the boot, so the object is never freed under it (one small object leaked, once) */
		retain();
		LOG("bridge: start failed: irq line %u unregistered, later interrupts refused, object kept", fInfo->irq_line);
	}
	return ok;
}

bool
UMPCISlotBridge::configure(IOService *provider)
{
	bool ok = IOPCIHostBridge::configure(provider);
	bool m = addBridgeMemoryRange(fInfo->mem32_base, fInfo->mem32_len, true);
	bool p = fInfo->pref_len ? addBridgePrefetchableMemoryRange(fInfo->pref_base, fInfo->pref_len, true) : true;
	LOG("bridge: configure -> %d, mem32 window %d, pref window %d", ok, m, p);
	return ok;
}

IOReturn
UMPCISlotBridge::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
	if (fn && fn->isEqualTo("GetMessagedInterruptController")) {
		if (fMsi && p2) {
			*(IOInterruptController **)p2 = fMsi;
			return kIOReturnSuccess;
		}
		return kIOReturnUnsupported;
	}
	if (fn && fn->isEqualTo("GetMessagedInterruptAddress")) {
		if (!p4) {
			return kIOReturnBadArgument;
		}
		*(UInt64 *)p4 = 0xfee00000ULL;
		((UInt32 *)p4)[2] = (UInt32)(uintptr_t)p3;
		return kIOReturnSuccess;
	}
	return IOPCIHostBridge::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

IODeviceMemory *
UMPCISlotBridge::ioDeviceMemory(void)
{
	return NULL;
}

IOPCIAddressSpace
UMPCISlotBridge::getBridgeSpace(void)
{
	IOPCIAddressSpace s;
	s.bits = 0;
	return s;
}

bool
UMPCISlotBridge::present(IOPCIAddressSpace s, unsigned *off, UInt8 offset)
{
	unsigned bus = (s.bits >> 16) & 0xff, dev = (s.bits >> 11) & 0x1f, fn = (s.bits >> 8) & 7;
	*off = (((s.bits >> 24) & 0xf) << 8) | offset;
	return bus == 0 && dev == kDevNum && fn == 0;
}

UInt32
UMPCISlotBridge::rd32(unsigned off) const
{
	off &= ~3u;
	if (off >= 0x10 && off < 0x28) {
		const unsigned b = (off - 0x10) / 4;
		if (fSizing[b]) {
			if (fBarSize[b]) {
				return ~(fBarSize[b] - 1) | fBarFlags[b];
			}
			if (b > 0 && (fBarFlags[b - 1] & 0x4)) {
				return 0xffffffffu;             /* upper half of a 64-bit BAR of at most 1 GiB: all ones */
			}
			return 0;
		}
	}
	return fCfg[off] | (fCfg[off + 1] << 8) | (fCfg[off + 2] << 16) | ((UInt32)fCfg[off + 3] << 24);
}

/* write `size` bytes at `off`; BARs keep the kernel's fixed address (sizing answered, moves refused and counted) */
void
UMPCISlotBridge::wrMerge(unsigned off, unsigned size, UInt32 val)
{
	unsigned d = off & ~3u, sh = (off & 3) * 8;
	UInt32 m = (size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1)) << sh;
	UInt32 old = rd32(d), nv = (old & ~m) | ((val << sh) & m), w;
	if (d >= 0x10 && d < 0x28) {
		const unsigned b = (d - 0x10) / 4;
		fSizing[b] = nv == 0xffffffffu;
		const bool upper = b > 0 && (fBarFlags[b - 1] & 0x4) && fBarSize[b] == 0;
		const UInt32 fixed = fBarSize[b] ? (UInt32)fBarPa[b] : upper ? (UInt32)(fBarPa[b - 1] >> 32) : 0;
		if (!fSizing[b] && (fBarSize[b] || upper) && (upper ? nv : (nv & ~0xfu)) != fixed) {
			OSIncrementAtomic((volatile SInt32 *)&fMoves);
		}
		return;                                     /* the stored value never changes */
	}
	switch (d) {
	case 0x04: w = (old & 0xffff0000u) | (nv & 0x0547); break;         /* command; status read-only */
	case 0x0c: w = (old & 0xffff0000u) | (nv & 0xffff); break;
	case 0x3c: w = (old & 0xffffff00u) | (nv & 0xff); break;
	case kMsiCap: w = (old & ~0x00710000u) | (nv & 0x00010000u); break;  /* MSI enable (1 message) */
	case kMsiCap + 4: w = nv & ~3u; break;
	case kMsiCap + 8: w = nv; break;
	case kMsiCap + 0xc: w = nv & 0xffffu; break;
	default: return;
	}
	put32(fCfg, d, w);
}

#define CFG_READ(bits, T)                                                                   \
	T UMPCISlotBridge::configRead##bits(IOPCIAddressSpace s, UInt8 offset)                  \
	{                                                                                       \
		unsigned off;                                                                       \
		T v = (T)~0u;                                                                       \
		if (present(s, &off, offset)) {                                                     \
			IOInterruptState is = IOSimpleLockLockDisableInterrupt(fLock);                  \
			v = (T)(rd32(off) >> ((off & 3) * 8));                                          \
			IOSimpleLockUnlockEnableInterrupt(fLock, is);                                   \
		}                                                                                   \
		return v;                                                                           \
	}
#define CFG_WRITE(bits, T)                                                                  \
	void UMPCISlotBridge::configWrite##bits(IOPCIAddressSpace s, UInt8 offset, T data)      \
	{                                                                                       \
		unsigned off;                                                                       \
		if (present(s, &off, offset)) {                                                     \
			IOInterruptState is = IOSimpleLockLockDisableInterrupt(fLock);                  \
			wrMerge(off, bits / 8, data);                                                   \
			IOSimpleLockUnlockEnableInterrupt(fLock, is);                                   \
		}                                                                                   \
	}
CFG_READ(32, UInt32)
CFG_READ(16, UInt16)
CFG_READ(8, UInt8)
CFG_WRITE(32, UInt32)
CFG_WRITE(16, UInt16)
CFG_WRITE(8, UInt8)

/* the slot's irq line: interrupt context, soft mask set; never blocks */
void
UMPCISlotBridge::irqHandler(void *refcon, uint32_t line)
{
	(void)line;
	UMPCISlotBridge *me = (UMPCISlotBridge *)refcon;
	if (!__atomic_load_n(&me->fIrqOn, __ATOMIC_ACQUIRE)) {
		return;
	}
	OSIncrementAtomic((volatile SInt32 *)&me->fIrqs);
	if (!me->takeAndDeliver()) {
		me->checkGone();        /* a kick with no vector: the host's kick when the slot dies, among others */
	}
}

/* Interrupt context. The slot's info read anew (pci_slot_info may be called with interrupts off); once it says the
 * device is gone (or cannot be read), the nub is ended on a thread, once (goneCall). A dead slot's take is always
 * empty (the host's pci_msi_take), so the handler's run after the host's death kick comes here. */
void
UMPCISlotBridge::checkGone(void)
{
	if (__atomic_load_n(&fGone, __ATOMIC_ACQUIRE) ||
	    um_ops->size < __builtin_offsetof(struct um_hostops, pci_slot_info) + sizeof(um_ops->pci_slot_info) ||
	    !um_ops->pci_slot_info) {
		return;
	}
	struct um_pci_slot_info t;
	bzero(&t, sizeof(t));
	t.size = sizeof(t);
	if (um_ops->pci_slot_info(0, &t) == 0 && t.size == sizeof(t) && !(t.flags & kSlotGone)) {
		return;
	}
	if (!__atomic_exchange_n(&fGone, 1, __ATOMIC_ACQ_REL) && fGoneCall) {
		thread_call_enter(fGoneCall);
	}
}

/* A thread: the slot's device is gone, so its nub is terminated. Its driver is told as on a device pulled out
 * (willTerminate, then stop): a driver that ends its waits there ends them with an error, instead of waiting for
 * answers from a device that never answers again. */
void
UMPCISlotBridge::goneCall(thread_call_param_t me, thread_call_param_t unused)
{
	(void)unused;
	UMPCISlotBridge *b = (UMPCISlotBridge *)me;
	IOPCIDevice *nub = __atomic_load_n(&b->fNub, __ATOMIC_ACQUIRE);
	LOG("bridge: the slot's device is gone: %s", nub ? "its nub is terminated" : "no nub was published");
	if (nub) {
		const bool ok = nub->terminate();
		LOG("bridge: nub terminate -> %d", ok);
	}
}

/* all pending vectors in one take; each goes to the controller with the message data the OS programmed (one MSI
 * message: vector 0 only; others are counted as dropped, as is anything while MSI or bus mastering is off).
 * Returns the vectors taken, 0 for none. */
UInt64
UMPCISlotBridge::takeAndDeliver(void)
{
	if (um_ops->size < __builtin_offsetof(struct um_hostops, pci_msi_take) + sizeof(um_ops->pci_msi_take) ||
	    !um_ops->pci_msi_take) {
		return 0;
	}
	UInt64 bits = um_ops->pci_msi_take(0);
	if (!bits) {
		return 0;
	}
	OSIncrementAtomic((volatile SInt32 *)&fTaken);
	IOInterruptState is = IOSimpleLockLockDisableInterrupt(fLock);
	UInt32 ctl = rd32(kMsiCap), data = rd32(kMsiCap + 0xc) & 0xffff;
	UInt64 addr = rd32(kMsiCap + 4) | ((UInt64)rd32(kMsiCap + 8) << 32);
	UInt16 cmd = (UInt16)rd32(0x04);
	IOSimpleLockUnlockEnableInterrupt(fLock, is);
	const bool on = fMsi && (ctl & 0x10000u) && (cmd & 0x4) && addr == 0xfee00000ULL;
	for (unsigned v = 0; v < 64; v++) {
		if (!(bits & (1ull << v))) {
			continue;
		}
		if (on && v == 0) {
			boolean_t en = ml_set_interrupts_enabled(FALSE);
			fMsi->handleInterrupt(NULL, NULL, (int)data);
			ml_set_interrupts_enabled(en);
			OSIncrementAtomic((volatile SInt32 *)&fDelivered);
		} else {
			OSIncrementAtomic((volatile SInt32 *)&fDropped);
		}
	}
	return bits;
}

/* Apple's publishNub, then the nub read back through its own config space (read-only; no BAR access). The slot's
 * one nub is kept (retained, for the rest of the boot) before Apple's publishNub registers it, so that a device
 * that dies during matching is ended too (goneCall). */
bool
UMPCISlotBridge::publishNub(IOPCIDevice *nub, UInt32 index)
{
	IOPCIDevice *none = NULL;
	if (nub && __atomic_compare_exchange_n(&fNub, &none, nub, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		nub->retain();
	}
	const bool ok = IOPCIHostBridge::publishNub(nub, index);
	if (nub && nub == __atomic_load_n(&fNub, __ATOMIC_ACQUIRE) && __atomic_load_n(&fGone, __ATOMIC_ACQUIRE) &&
	    fGoneCall) {
		thread_call_enter(fGoneCall);   /* gone before the nub was kept: end it now (a 2nd terminate: nothing) */
	}
	if (!nub) {
		LOG("bridge: publishNub(NULL, %u) -> %d", index, ok);
		return ok;
	}
	const UInt32 id = nub->configRead32((UInt8)0x00), cls = nub->configRead32((UInt8)0x08);
	LOG("bridge: nub %u published -> %d: ids %04x:%04x class %08x; moves %u (device memory left to matching)", index,
	    ok, id & 0xffff, id >> 16, cls, fMoves);
	return ok;
}

