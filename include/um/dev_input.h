/*
 * xnu-um "input0" device protocol: keyboard / pointer / touch events from the host window to
 * the guest HID driver.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Status: v1.1 — host producer (host/backends/display/input.c, unit-tested; scripted injection with
 * --display input=FILE); guest consumer drivers/UMDisplay/hid/UMHIDDevice.cpp (UMHID.kext: an IOHIDDevice
 * publishing a keyboard + pointer report descriptor, so IOHIDFamily's IOHIDEventDriver delivers the events to
 * the HID event system / WindowServer unchanged).
 *
 * Keys use USB HID usages (page 0x07 keyboard, page 0x0C consumer), which is what IOHIDFamily
 * wants and what SDL scancodes already are. Absolute pointer coordinates are in display pixels of
 * the current mode of display `display`.
 *
 * Shared memory (ops->dev_open("input0")):
 *   0           struct umin_shm
 *   ev_offset   struct umin_event[nevents]  (nevents power of two)
 * The host produces (head), the guest consumes (tail). On overflow the host drops the newest
 * events and increments `dropped` (the guest then resynchronises key state with UMIN_EV_RESET).
 * Interrupt: raised when head moves while `irq_enabled`. No doorbell is needed except
 * dev_notify(dev_id, UMIN_QUEUE_LEDS) after changing `leds`.
 */
#ifndef UM_DEV_INPUT_H
#define UM_DEV_INPUT_H

#include <stdint.h>

#define UMIN_DEV_TYPE   0x4e504e49u  /* 'INPN' */
#define UMIN_MAGIC      0x4e494d55u  /* "UMIN" */
#define UMIN_VERSION    0x00010001u  /* 1.1: abs_width/abs_height */
#define UMIN_QUEUE_LEDS 0u

enum umin_ev_type {
	UMIN_EV_SYNC    = 0,   /* end of a group of events that belong together (one HID report) */
	UMIN_EV_KEY     = 1,   /* code = (usage_page << 16) | usage, value = 1 down / 0 up */
	UMIN_EV_BUTTON  = 2,   /* code = button index (0 left, 1 right, 2 middle, ...), value = 1/0 */
	UMIN_EV_REL     = 3,   /* x, y = relative motion (mickeys) */
	UMIN_EV_ABS     = 4,   /* x, y = absolute position in display pixels */
	UMIN_EV_SCROLL  = 5,   /* x, y = scroll delta in 1/120 detent units (precise trackpad-like) */
	UMIN_EV_TOUCH   = 6,   /* code = contact id, value = enum umin_touch_phase, x, y = pixels */
	UMIN_EV_RESET   = 7,   /* all keys/buttons released (focus lost, overflow) */
};
enum umin_touch_phase { UMIN_TOUCH_DOWN = 1, UMIN_TOUCH_MOVE = 2, UMIN_TOUCH_UP = 3 };

#define UMIN_MOD_CAPS 1u
struct umin_event {
	uint16_t type;         /* enum umin_ev_type */
	uint16_t display;      /* display index for ABS/TOUCH */
	uint32_t code;
	int32_t  value;
	int32_t  x, y;
	uint32_t _pad;
	uint64_t time_ns;      /* host CLOCK_MONOTONIC */
};

#define UMIN_LED_CAPS 1u
#define UMIN_LED_NUM  2u
struct umin_shm {
	uint32_t magic, version, header_size;
	uint32_t nevents;               /* power of two */
	uint32_t ev_offset;
	uint32_t has_keyboard, has_pointer, has_touch;
	uint32_t pointer_absolute;      /* 1 = ABS events (window), 0 = REL (grabbed) */
	uint32_t _pad0;
	volatile uint32_t head;         /* host: free-running event index */
	/* v1.1 (same layout; 0 in v1.0): the range of ABS/TOUCH x, y = current mode of display 0 in pixels, so the
	   guest can scale to its HID logical range. Host-written on mode changes. */
	volatile uint32_t abs_width, abs_height;
	uint32_t _pad1[13];
	volatile uint32_t tail;         /* guest */
	volatile uint32_t irq_enabled;
	volatile uint32_t leds;         /* guest: UMIN_LED_* */
	volatile uint32_t dropped;      /* host */
	uint32_t _pad2[12];
};

#endif /* UM_DEV_INPUT_H */
