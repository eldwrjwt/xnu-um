/*
 * UMIOMFB: the notices, in plain C with no kernel header, so the host's unit test
 * (tests/gpu/umiomfb_notice_test.c) checks the same code the kext runs.
 *
 * What macOS 27's own arm64e code reads (our reading of its disassembly; no Apple code copied):
 *   - IOMobileFramebuffer gives one mach port per notice type with IOConnectSetNotificationPort(type, ref 0):
 *     kern_GetRunLoopSource / ScheduleWithDispatchQueue, the type being the caller's index. Type 3 alone may use an
 *     IODataQueue port with memory type 3 (only when the library's frame-info flag is set).
 *   - Enable/DisableNotifications is selector 72 with four scalars: the library's own callout for that type (from
 *     its table NotifyCallbackFuncs), the library's framebuffer object as refcon, the type, and 0. Disable sends
 *     callout 0 and refcon 0.
 *   - The port is served by IOKit's IODispatchCalloutFromCFMessage: message id 53 (kOSNotificationMessageID), an
 *     OSNotificationHeader64 of type 150 (kIOAsyncCompletionNotificationType) with the reference, then the result
 *     and 64-bit arguments; 0, 1 or 2 arguments are passed as values, more as an array and a count. That is exactly
 *     what IOUserClient::sendAsyncResult64 sends with a reference made by setAsyncReference64 (task: 64-bit flag).
 *   - The callouts: hot plug (0) takes two arguments, the low and high 32 bits of one value; power (1) two
 *     arguments passed as they are; vsync (5) six arguments, three values as low/high 32-bit halves, the middle
 *     one (a timestamp) put through the library's kern_egest_timestamp first; need-swap (6) and DCP reset (9)
 *     read no argument.
 *   - QuartzCore's IOMFBServer (27) asks for the ports of types 7, 9, 0, 3, 1, 6 in that order, enables hot plug,
 *     power and need-swap at once, and vsync only while it wants it (IOMFBServer::set_vsync_enabled/disabled).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMIOMFB_NOTICE_H
#define UMIOMFB_NOTICE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The library's notice types (its NotifyCallbackFuncs table has 12). */
enum umiomfb_notice_type {
	UMIOMFB_NT_HOTPLUG   = 0,
	UMIOMFB_NT_POWER     = 1,
	UMIOMFB_NT_FRAMEINFO = 3,
	UMIOMFB_NT_CRC       = 4,
	UMIOMFB_NT_VSYNC     = 5,
	UMIOMFB_NT_NEEDSWAP  = 6,
	UMIOMFB_NT_RELBUF    = 7,
	UMIOMFB_NT_DCPRESET  = 9,
};
#define UMIOMFB_NT_COUNT 12u

/* Selector 72's request. */
struct umiomfb_notice_req {
	uint64_t callout;   /* 0: switch off */
	uint64_t refcon;
	uint32_t type;
	int on;
};

/* 0: a request of a known type (*r filled); -1: fewer than 3 scalars or a type past the table. The fourth scalar
 * is not read. Switching off asks callout 0; refcon is then not used. */
int umiomfb_notice_parse(const uint64_t *in, uint32_t n, struct umiomfb_notice_req *r);

/* Splits values into 32-bit halves, low first, as the library's callouts join them: out[2i] = low of v[i],
 * out[2i+1] = high. Returns 2 * nv. */
uint32_t umiomfb_notice_halves(const uint64_t *v, uint32_t nv, uint64_t *out);

/* The types this kext sends notices of (vsync). */
int umiomfb_notice_served(uint32_t type);

/* The types selector 72 may switch on: vsync (sent), and hot plug, power, need-swap and DCP reset, which stay
 * silent because the event does not happen on the one fixed display. The others (frame info, CRC, relbuf info and
 * the unnamed 2, 8, 10, 11) would have something to report here: switching them on answers kIOReturnUnsupported
 * (no empty success). Switching any known type off is accepted. */
int umiomfb_notice_on_ok(uint32_t type);

#ifdef __cplusplus
}
#endif

#endif /* UMIOMFB_NOTICE_H */
