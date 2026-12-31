/*
 * UMHIDDevice: keyboard + pointer for the xnu-um "input0" ring device (include/um/dev_input.h). An IOHIDDevice
 * (Apple's binary IOHIDFamily from the kernel collections) in the style of IOHIDFamily's own virtual devices: it
 * publishes one report descriptor with two application collections (report 1 = keyboard with LED output, report 2 =
 * mouse with absolute or relative X/Y, 5 buttons, wheel and AC Pan), turns ring events into input reports and hands
 * them to IOHIDDevice::handleReport. IOHIDFamily's IOHIDEventDriver matches the collections, so the events reach the
 * HID event system (hidd / WindowServer) exactly as a USB keyboard and mouse would.
 *
 * Event path: host producer (umin_push) -> ring in guest RAM -> device irq -> interrupt event source on our work
 * loop -> drain() -> handleReport. Events are coalesced up to each UMIN_EV_SYNC (one HID report per group).
 *
 * Counters: ioreg property "UMHIDCounters" (`ioreg -r -c UMHIDDevice -d 1`), refreshed at most every 250 ms by a timer on
 * our work loop: ring events received (key down/up, pointer) against reports handed to handleReport, key presses that
 * reached a report, handleReport errors, ring overflows and resets. A key-down that never reaches a report, or a
 * failed handleReport, is a loss in this driver; anything after handleReport succeeded is IOHIDFamily's or later.
 *
 * Status: built as UMHID.kext (drivers/UMDisplay/build-kexts.sh); loaded with --kext-bundle (shared host loader).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#if defined(__x86_64__)
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   /* KPI IOHIDDevice is __deprecated_msg("Use DriverKit") */
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDKeys.h>

#include <um/dev_input.h>
#include "../../UMGPU/um_kdev.h"

#define UMHID_REPORT_KBD 1
#define UMHID_REPORT_PTR 2
#define UMHID_ABS_MAX    32767
#define UMHID_LOG_REPORTS 24   /* log the first N input reports (boot-log evidence), then only counts */
#define UMHID_STATS_MS    250  /* UMHIDCounters refresh: at most this often, and only after input */
#define UMHID_LOG_ERRORS  8    /* log the first N handleReport errors */

struct umhid_kbd_report {
	uint8_t id, mods, reserved, keys[6];
} __attribute__((packed));
struct umhid_ptr_report {
	uint8_t id, buttons;
	int16_t x, y;      /* absolute 0..32767, or relative -32767..32767 */
	int8_t wheel, pan;
} __attribute__((packed));

/* report 1: boot-keyboard layout (modifier bits, reserved byte, 6-key array) + 5 LED outputs */
static const uint8_t kKbdDesc[] = {
	0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,             /* Generic Desktop / Keyboard / Collection (Application) */
	0x85, UMHID_REPORT_KBD,
	0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, /* modifiers */
	0x95, 0x01, 0x75, 0x08, 0x81, 0x01,             /* reserved */
	0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x95, 0x05, 0x75, 0x01, 0x91, 0x02, /* LEDs out */
	0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
	0x05, 0x07, 0x19, 0x00, 0x2a, 0xff, 0x00, 0x15, 0x00, 0x26, 0xff, 0x00, 0x95, 0x06, 0x75, 0x08, 0x81, 0x00,
	0xc0,
};
/* report 2: mouse; the X/Y item differs for absolute (window) and relative (grabbed) pointers */
static const uint8_t kPtrHead[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01,             /* Generic Desktop / Mouse / Collection (Application) */
	0x85, UMHID_REPORT_PTR,
	0x09, 0x01, 0xa1, 0x00,                         /* Pointer / Collection (Physical) */
	0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02, /* buttons */
	0x95, 0x01, 0x75, 0x03, 0x81, 0x01,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31,
};
static const uint8_t kPtrAbs[] = { 0x15, 0x00, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02 };
static const uint8_t kPtrRel[] = { 0x16, 0x01, 0x80, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06 };
static const uint8_t kPtrTail[] = {
	0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, /* Wheel, relative */
	0x05, 0x0c, 0x0a, 0x38, 0x02, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, /* AC Pan */
	0xc0, 0xc0,
};

class UMHIDDevice : public IOHIDDevice
{
	OSDeclareDefaultStructors(UMHIDDevice)

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual bool handleStart(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void handleStop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const APPLE_KEXT_OVERRIDE;
	virtual OSString *newTransportString() const APPLE_KEXT_OVERRIDE;
	virtual OSString *newManufacturerString() const APPLE_KEXT_OVERRIDE;
	virtual OSString *newProductString() const APPLE_KEXT_OVERRIDE;
	virtual OSNumber *newVendorIDNumber() const APPLE_KEXT_OVERRIDE;
	virtual OSNumber *newProductIDNumber() const APPLE_KEXT_OVERRIDE;
	virtual OSNumber *newLocationIDNumber() const APPLE_KEXT_OVERRIDE;
	virtual OSNumber *newPrimaryUsageNumber() const APPLE_KEXT_OVERRIDE;
	virtual OSNumber *newPrimaryUsagePageNumber() const APPLE_KEXT_OVERRIDE;
	virtual IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType,
	    IOOptionBits options = 0) APPLE_KEXT_OVERRIDE;

private:
	struct um_dev_info fInfo;
	volatile struct umin_shm *fShm;
	volatile struct umin_event *fEv;
	bool fOpen, fIrq, fAbsolute;
	IOWorkLoop *fWL;
	IOInterruptEventSource *fIES;
	IOBufferMemoryDescriptor *fKbdMD, *fPtrMD;
	/* state */
	uint32_t fDown[8];          /* keyboard page usages 0x00..0xff currently down (bit set) */
	uint8_t fMods, fButtons;
	int32_t fAbsX, fAbsY;       /* HID logical units 0..32767 */
	int32_t fRelX, fRelY;       /* accumulated since the last report */
	int32_t fScrollX, fScrollY; /* 1/120 detents, remainder carried */
	bool fKbdDirty, fPtrDirty;
	uint32_t fNReports, fDroppedSeen;
	/* counters (work loop only; published as UMHIDCounters) */
	IOTimerEventSource *fStatsTimer;
	bool fStatsArmed;
	uint32_t fLastDown[8];      /* keyboard usages down in the last delivered report */
	uint8_t fLastMods;
	uint64_t fEvKeyDown, fEvKeyUp, fEvPtr, fKeyPresses, fModPresses, fKbdReports, fKbdErrors, fPtrReports,
	    fPtrErrors, fRingOverflows, fResets;

	static void hostIrq(void *refcon, uint32_t line);
	void handleIrq(IOInterruptEventSource *src, int count);
	void drain(void);
	void applyEvent(const struct umin_event &e);
	void emit(void);
	void closeDevice(void);
	void publishStats(void);
	static void statsTimer(OSObject *owner, IOTimerEventSource *sender);
};

OSDefineMetaClassAndStructors(UMHIDDevice, IOHIDDevice)

static inline int32_t
umhid_clamp(int32_t v, int32_t lo, int32_t hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

bool
UMHIDDevice::handleStart(IOService *provider)
{
	void *shm = NULL;
	if (!IOHIDDevice::handleStart(provider)) {
		return false;
	}
	int err = um_kdev_open("input0", UMIN_DEV_TYPE, &fInfo, &shm);
	if (err || shm == NULL) {
		IOLog("UMHID: dev_open(input0) failed: %d\n", err);
		return false;
	}
	fShm = (volatile struct umin_shm *)shm;
	fOpen = true;
	if (fShm->magic != UMIN_MAGIC || (fShm->version >> 16) != (UMIN_VERSION >> 16) || fShm->nevents == 0 ||
	    (fShm->ev_offset & 7) || fShm->ev_offset < sizeof(struct umin_shm) ||
	    (fShm->nevents & (fShm->nevents - 1)) ||
	    fShm->ev_offset + (uint64_t)fShm->nevents * sizeof(struct umin_event) > fInfo.shm_size) {
		IOLog("UMHID: bad input0 header (magic %#x version %#x nevents %u)\n", fShm->magic, fShm->version,
		    fShm->nevents);
		closeDevice();
		return false;
	}
	fEv = (volatile struct umin_event *)((uintptr_t)fShm + fShm->ev_offset);   /* ev_offset is 256 (aligned) */
	fAbsolute = fShm->pointer_absolute != 0;
	fShm->tail = fShm->head;    /* events before the driver existed are stale */
	fDroppedSeen = fShm->dropped;

	fKbdMD = IOBufferMemoryDescriptor::withCapacity(sizeof(struct umhid_kbd_report), kIODirectionOutIn);
	fPtrMD = IOBufferMemoryDescriptor::withCapacity(sizeof(struct umhid_ptr_report), kIODirectionOutIn);
	fWL = IOWorkLoop::workLoop();
	if (fKbdMD == NULL || fPtrMD == NULL || fWL == NULL) {
		closeDevice();
		return false;
	}
	fIES = IOInterruptEventSource::interruptEventSource(this,
	    OSMemberFunctionCast(IOInterruptEventSource::Action, this, &UMHIDDevice::handleIrq));
	if (fIES == NULL || fWL->addEventSource(fIES) != kIOReturnSuccess) {
		IOLog("UMHID: no interrupt event source\n");
		closeDevice();
		return false;
	}
	fStatsTimer = IOTimerEventSource::timerEventSource(this, &UMHIDDevice::statsTimer);
	if (fStatsTimer != NULL && fWL->addEventSource(fStatsTimer) != kIOReturnSuccess) {
		fStatsTimer->release();   /* counters are optional: input works without them */
		fStatsTimer = NULL;
	}
	if (um_irq_register(fInfo.irq_line, &UMHIDDevice::hostIrq, this) != 0) {
		IOLog("UMHID: irq %u busy\n", fInfo.irq_line);
		closeDevice();
		return false;
	}
	fIrq = true;
	return true;
}

/* IOHIDDevice::start parses the descriptor, creates the IOHIDInterface and registers us; only then take events */
bool
UMHIDDevice::start(IOService *provider)
{
	if (!IOHIDDevice::start(provider)) {
		return false;
	}
	__atomic_store_n(&fShm->irq_enabled, 1, __ATOMIC_RELEASE);
	fIES->interruptOccurred(NULL, NULL, 0);   /* anything queued meanwhile */
	publishStats();
	IOLog("UMHID: started on %s: input0 keyboard + %s pointer, %u-event ring, irq %u\n",
	    provider->getName(), fAbsolute ? "absolute" : "relative", fShm->nevents, fInfo.irq_line);
	return true;
}

void
UMHIDDevice::handleStop(IOService *provider)
{
	closeDevice();
	IOHIDDevice::handleStop(provider);
}

void
UMHIDDevice::closeDevice(void)
{
	if (fShm != NULL) {
		__atomic_store_n(&fShm->irq_enabled, 0, __ATOMIC_RELEASE);
	}
	if (fIrq) {
		um_irq_unregister(fInfo.irq_line);
		fIrq = false;
	}
	if (fStatsTimer != NULL) {
		fStatsTimer->cancelTimeout();
		if (fWL != NULL) {
			fWL->removeEventSource(fStatsTimer);
		}
		fStatsTimer->release();
		fStatsTimer = NULL;
	}
	if (fIES != NULL) {
		if (fWL != NULL) {
			fWL->removeEventSource(fIES);
		}
		fIES->release();
		fIES = NULL;
	}
	OSSafeReleaseNULL(fWL);
	OSSafeReleaseNULL(fKbdMD);
	OSSafeReleaseNULL(fPtrMD);
	if (fOpen) {
		um_ops->dev_close(fInfo.dev_id);
		fOpen = false;
	}
	fShm = NULL;
	fEv = NULL;
}

/* interrupt context: defer to the work loop */
void
UMHIDDevice::hostIrq(void *refcon, uint32_t line)
{
	(void)line;
	UMHIDDevice *self = (UMHIDDevice *)refcon;
	if (self->fIES) {
		self->fIES->interruptOccurred(NULL, NULL, 0);
	}
}

void
UMHIDDevice::handleIrq(IOInterruptEventSource *src, int count)
{
	(void)src;
	(void)count;
	drain();
}

void
UMHIDDevice::drain(void)
{
	if (fShm == NULL) {
		return;
	}
	uint32_t mask = fShm->nevents - 1;
	uint32_t head = __atomic_load_n(&fShm->head, __ATOMIC_ACQUIRE);
	uint32_t tail = fShm->tail;
	if (head - tail > fShm->nevents) {   /* corrupt indices: resynchronise */
		tail = head;
	}
	while (tail != head) {
		struct umin_event e;
		volatile struct umin_event *s = &fEv[tail & mask];
		e.type = s->type;
		e.display = s->display;
		e.code = s->code;
		e.value = s->value;
		e.x = s->x;
		e.y = s->y;
		e.time_ns = s->time_ns;
		tail++;
		applyEvent(e);
		if (e.type == UMIN_EV_SYNC) {
			emit();
		}
	}
	__atomic_store_n(&fShm->tail, tail, __ATOMIC_RELEASE);
	uint32_t dropped = fShm->dropped;
	if (dropped != fDroppedSeen) {   /* host overflowed: key-ups may be lost, release everything */
		fRingOverflows += dropped - fDroppedSeen;
		fDroppedSeen = dropped;
		struct umin_event r = {};
		r.type = UMIN_EV_RESET;
		applyEvent(r);
	}
	emit();   /* a group without a trailing SYNC */
	if (fStatsTimer != NULL && !fStatsArmed) {
		fStatsArmed = true;
		fStatsTimer->setTimeoutMS(UMHID_STATS_MS);
	}
}

void
UMHIDDevice::statsTimer(OSObject *owner, IOTimerEventSource *sender)
{
	(void)sender;
	UMHIDDevice *self = OSDynamicCast(UMHIDDevice, owner);
	if (self != NULL) {
		self->fStatsArmed = false;
		self->publishStats();
	}
}

/* work loop: one small dictionary per refresh (at most 4 per second, only while input arrives) */
void
UMHIDDevice::publishStats(void)
{
	static const char *const names[] = { "key-events-down", "key-events-up", "pointer-events", "key-presses-delivered",
		"modifier-presses-delivered", "keyboard-reports", "keyboard-report-errors", "pointer-reports",
		"pointer-report-errors", "ring-overflows", "resets" };
	const uint64_t vals[] = { fEvKeyDown, fEvKeyUp, fEvPtr, fKeyPresses, fModPresses, fKbdReports, fKbdErrors,
		fPtrReports, fPtrErrors, fRingOverflows, fResets };
	OSDictionary *d = OSDictionary::withCapacity(sizeof(names) / sizeof(names[0]));
	if (d == NULL) {
		return;
	}
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		OSNumber *n = OSNumber::withNumber(vals[i], 64);
		if (n != NULL) {
			d->setObject(names[i], n);
			n->release();
		}
	}
	setProperty("UMHIDCounters", d);
	d->release();
}

void
UMHIDDevice::applyEvent(const struct umin_event &e)
{
	switch (e.type) {
	case UMIN_EV_KEY: {
		uint32_t page = e.code >> 16, usage = e.code & 0xffff;
		if (page != kHIDPage_KeyboardOrKeypad || usage > 0xff) {
			break;   /* consumer-page keys: not in this descriptor yet */
		}
		if (e.value) {
			fEvKeyDown++;
		} else {
			fEvKeyUp++;
		}
		if (usage >= kHIDUsage_KeyboardLeftControl && usage <= kHIDUsage_KeyboardRightGUI) {
			uint8_t bit = (uint8_t)(1u << (usage - kHIDUsage_KeyboardLeftControl));
			fMods = e.value ? (fMods | bit) : (fMods & ~bit);
		} else if (e.value) {
			fDown[usage / 32] |= 1u << (usage % 32);
		} else {
			fDown[usage / 32] &= ~(1u << (usage % 32));
		}
		fKbdDirty = true;
		break;
	}
	case UMIN_EV_BUTTON:
		fEvPtr++;
		if (e.code < 5) {
			uint8_t bit = (uint8_t)(1u << e.code);
			fButtons = e.value ? (fButtons | bit) : (fButtons & ~bit);
			fPtrDirty = true;
		}
		break;
	case UMIN_EV_ABS:
	case UMIN_EV_TOUCH: {   /* single-touch: the touch point drives the pointer, contact = left button */
		fEvPtr++;
		uint32_t w = fShm->abs_width, h = fShm->abs_height;
		if (w < 2 || h < 2) {
			w = 1280;   /* v1.0 host: the default display mode */
			h = 800;
		}
		fAbsX = (int32_t)(((int64_t)umhid_clamp(e.x, 0, (int32_t)w - 1) * UMHID_ABS_MAX) / (w - 1));
		fAbsY = (int32_t)(((int64_t)umhid_clamp(e.y, 0, (int32_t)h - 1) * UMHID_ABS_MAX) / (h - 1));
		if (e.type == UMIN_EV_TOUCH) {
			fButtons = e.value == UMIN_TOUCH_UP ? (fButtons & ~1u) : (fButtons | 1u);
		}
		fPtrDirty = true;
		break;
	}
	case UMIN_EV_REL:
		fEvPtr++;
		fRelX += e.x;
		fRelY += e.y;
		fPtrDirty = true;
		break;
	case UMIN_EV_SCROLL:
		fEvPtr++;
		fScrollX += e.x;
		fScrollY += e.y;
		fPtrDirty = true;
		break;
	case UMIN_EV_RESET:
		fResets++;
		bzero(fDown, sizeof(fDown));
		fMods = 0;
		fButtons = 0;
		fRelX = fRelY = fScrollX = fScrollY = 0;
		fKbdDirty = fPtrDirty = true;
		break;
	default:
		break;
	}
}

void
UMHIDDevice::emit(void)
{
	if (fKbdDirty) {
		struct umhid_kbd_report r = {};
		r.id = UMHID_REPORT_KBD;
		r.mods = fMods;
		unsigned n = 0;
		for (unsigned u = 4; u < 256; u++) {   /* 0..3 are error/reserved codes */
			if (fDown[u / 32] & (1u << (u % 32))) {
				if (n == 6) {
					memset(r.keys, kHIDUsage_KeyboardErrorRollOver, sizeof(r.keys));
					break;
				}
				r.keys[n++] = (uint8_t)u;
			}
		}
		fKbdMD->writeBytes(0, &r, sizeof(r));
		fKbdMD->setLength(sizeof(r));
		IOReturn rc = handleReport(fKbdMD, kIOHIDReportTypeInput);
		fKbdReports++;
		if (rc == kIOReturnSuccess) {   /* presses: usages down now that were not down in the last delivered report */
			for (unsigned w = 0; w < 8; w++) {
				fKeyPresses += (uint64_t)__builtin_popcount(fDown[w] & ~fLastDown[w]);
				fLastDown[w] = fDown[w];
			}
			fModPresses += (uint64_t)__builtin_popcount((unsigned)(fMods & ~fLastMods));
			fLastMods = fMods;
		} else if (fKbdErrors++ < UMHID_LOG_ERRORS) {
			IOLog("UMHID: keyboard handleReport -> %#x\n", rc);
		}
		if (fNReports++ < UMHID_LOG_REPORTS) {
			IOLog("UMHID: report %u keyboard mods %#x keys %02x %02x %02x %02x %02x %02x -> %#x\n", fNReports,
			    r.mods, r.keys[0], r.keys[1], r.keys[2], r.keys[3], r.keys[4], r.keys[5], rc);
		}
		fKbdDirty = false;
	}
	while (fPtrDirty) {
		struct umhid_ptr_report r = {};
		r.id = UMHID_REPORT_PTR;
		r.buttons = fButtons;
		if (fAbsolute) {
			r.x = (int16_t)fAbsX;
			r.y = (int16_t)fAbsY;
		} else {
			int32_t dx = umhid_clamp(fRelX, -32767, 32767), dy = umhid_clamp(fRelY, -32767, 32767);
			r.x = (int16_t)dx;
			r.y = (int16_t)dy;
			fRelX -= dx;
			fRelY -= dy;
		}
		int32_t wy = umhid_clamp(fScrollY / 120, -127, 127), wx = umhid_clamp(fScrollX / 120, -127, 127);
		r.wheel = (int8_t)wy;
		r.pan = (int8_t)wx;
		fScrollY -= wy * 120;
		fScrollX -= wx * 120;
		fPtrMD->writeBytes(0, &r, sizeof(r));
		fPtrMD->setLength(sizeof(r));
		IOReturn rc = handleReport(fPtrMD, kIOHIDReportTypeInput);
		fPtrReports++;
		if (rc != kIOReturnSuccess && fPtrErrors++ < UMHID_LOG_ERRORS) {
			IOLog("UMHID: pointer handleReport -> %#x\n", rc);
		}
		if (fNReports++ < UMHID_LOG_REPORTS) {
			IOLog("UMHID: report %u pointer buttons %#x x %d y %d wheel %d pan %d -> %#x\n", fNReports, r.buttons,
			    r.x, r.y, r.wheel, r.pan, rc);
		}
		/* more to send only if a relative motion or scroll did not fit into one report */
		fPtrDirty = (!fAbsolute && (fRelX || fRelY)) || fScrollY / 120 || fScrollX / 120;
	}
}

IOReturn
UMHIDDevice::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
	const uint8_t *xy = fAbsolute ? kPtrAbs : kPtrRel;
	size_t xyn = fAbsolute ? sizeof(kPtrAbs) : sizeof(kPtrRel);
	size_t n = sizeof(kKbdDesc) + sizeof(kPtrHead) + xyn + sizeof(kPtrTail);
	IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withCapacity(n, kIODirectionOutIn);
	if (md == NULL) {
		return kIOReturnNoMemory;
	}
	size_t o = 0;
	md->writeBytes(o, kKbdDesc, sizeof(kKbdDesc));
	o += sizeof(kKbdDesc);
	md->writeBytes(o, kPtrHead, sizeof(kPtrHead));
	o += sizeof(kPtrHead);
	md->writeBytes(o, xy, xyn);
	o += xyn;
	md->writeBytes(o, kPtrTail, sizeof(kPtrTail));
	md->setLength(n);
	*descriptor = md;
	return kIOReturnSuccess;
}

/* LED output report (caps lock / num lock) -> host */
IOReturn
UMHIDDevice::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options)
{
	uint8_t b[2] = { 0, 0 };
	if (reportType != kIOHIDReportTypeOutput || report == NULL || fShm == NULL) {
		return kIOReturnUnsupported;
	}
	IOByteCount n = report->readBytes(0, b, sizeof(b));
	uint8_t reportID = (uint8_t)(options & 0xff);
	uint8_t leds = (n >= 2 && b[0] == UMHID_REPORT_KBD) ? b[1] : b[0];
	if (reportID != 0 && reportID != UMHID_REPORT_KBD) {
		return kIOReturnUnsupported;
	}
	fShm->leds = ((leds & 1) ? UMIN_LED_NUM : 0) | ((leds & 2) ? UMIN_LED_CAPS : 0);
	um_ops->dev_notify(fInfo.dev_id, UMIN_QUEUE_LEDS);
	return kIOReturnSuccess;
}

OSString *
UMHIDDevice::newTransportString() const
{
	return OSString::withCString("Virtual");
}

OSString *
UMHIDDevice::newManufacturerString() const
{
	return OSString::withCString("xnu-um");
}

OSString *
UMHIDDevice::newProductString() const
{
	return OSString::withCString("xnu-um input0 keyboard and pointer");
}

/* pid.codes (open-source vendor id 0x1209), test product 0x0001: not Apple's 0x05ac, so no Apple-keyboard quirks */
OSNumber *
UMHIDDevice::newVendorIDNumber() const
{
	return OSNumber::withNumber(0x1209, 32);
}

OSNumber *
UMHIDDevice::newProductIDNumber() const
{
	return OSNumber::withNumber(0x0001, 32);
}

OSNumber *
UMHIDDevice::newLocationIDNumber() const
{
	return OSNumber::withNumber(0x554d0000u | fInfo.dev_id, 32);
}

OSNumber *
UMHIDDevice::newPrimaryUsageNumber() const
{
	return OSNumber::withNumber(kHIDUsage_GD_Keyboard, 32);
}

OSNumber *
UMHIDDevice::newPrimaryUsagePageNumber() const
{
	return OSNumber::withNumber(kHIDPage_GenericDesktop, 32);
}

#pragma clang diagnostic pop
#endif /* __x86_64__ */
