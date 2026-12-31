/*
 * umfbtest: guest-side check of UMFramebuffer through Apple's IOGraphicsFamily, the way WindowServer starts:
 *   1. IOServiceOpen(IOFramebuffer, kIOFBServerConnectType) -> IOFramebuffer::open() -> UMFramebuffer::enableController()
 *   2. list the modes through IOFramebufferUserClient (selectors 6/7/5/2), optionally switch (4: setDisplayMode)
 *   3. map the VRAM (memory type 110, kIOFBVRAMMemory) = display0's framebuffers in guest RAM shared with the host,
 *      draw a test pattern into the current mode's buffer, hold it so the host sink snapshots it, then close.
 *   umfbtest [WIDTHxHEIGHT] [hold-seconds]
 * No SDK headers: the few IOKit/libSystem declarations are below; build.sh links against locally generated stub
 * dylibs with the real install names, and dyld binds to the real libraries from the shared cache at run time.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdint.h>

typedef unsigned int mach_port_t;
typedef int kern_return_t;
typedef mach_port_t io_object_t, io_service_t, io_connect_t;
typedef const void *CFDictionaryRef;
extern mach_port_t mach_task_self_;
int printf(const char *, ...);
unsigned int sleep(unsigned int);
long strtol(const char *, char **, int);
void *IOServiceMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
kern_return_t IOServiceOpen(io_service_t service, mach_port_t owningTask, uint32_t type, io_connect_t *connect);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IOObjectRelease(io_object_t object);
kern_return_t IOConnectCallMethod(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t nin, const void *sin,
                                  uint64_t sinlen, uint64_t *out, uint32_t *nout, void *sout, uint64_t *soutlen);
kern_return_t IOConnectMapMemory64(io_connect_t c, uint32_t type, mach_port_t task, uint64_t *addr, uint64_t *size,
                                   uint32_t options);
kern_return_t IOConnectUnmapMemory64(io_connect_t c, uint32_t type, mach_port_t task, uint64_t addr);

enum { kIOFBServerConnectType = 0, kIOFBVRAMMemory = 110, kIOMapAnywhere = 1 };
enum { SEL_CURMODE = 2, SEL_SETMODE = 4, SEL_MODEINFO = 5, SEL_MODECOUNT = 6, SEL_MODES = 7 };

struct modeinfo {   /* IODisplayModeInformation (IOGraphicsTypes.h) */
	uint32_t nominalWidth, nominalHeight, refreshRate, maxDepthIndex, flags;
	uint16_t imageWidth, imageHeight;
	uint32_t reserved[3];
};

static uint32_t pattern(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	static const uint32_t bars[8] = { 0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x000000 };
	if (x < 8 || y < 8 || x >= w - 8 || y >= h - 8)
		return 0xff8000;                                   /* orange border: the edges are visible */
	if (y < h / 2)
		return bars[x * 8 / w];                            /* SMPTE-like color bars */
	uint32_t g = (x * 255) / (w - 1);
	if (y < h * 3 / 4)
		return g << 16 | g << 8 | g;                       /* grey ramp */
	return ((x / 32 + y / 32) & 1) ? 0x2060c0 : 0xe0e0e0; /* checkerboard */
}

int main(int argc, char **argv)
{
	uint32_t want_w = 0, want_h = 0, hold = argc > 2 ? (uint32_t)strtol(argv[2], 0, 0) : 4;
	if (argc > 1) {
		char *e;
		want_w = (uint32_t)strtol(argv[1], &e, 10);
		want_h = *e == 'x' ? (uint32_t)strtol(e + 1, 0, 10) : 0;
	}
	io_service_t fb = IOServiceGetMatchingService(0, IOServiceMatching("IOFramebuffer"));
	if (!fb) { printf("umfbtest: no IOFramebuffer\n"); return 1; }
	io_connect_t c = 0;
	kern_return_t kr = IOServiceOpen(fb, mach_task_self_, kIOFBServerConnectType, &c);
	printf("umfbtest: IOServiceOpen(IOFramebuffer, kIOFBServerConnectType) = %#x\n", kr);
	if (kr) return 2;
	uint64_t out[2] = { 0, 0 };
	uint32_t nout = 1;
	kr = IOConnectCallMethod(c, SEL_MODECOUNT, 0, 0, 0, 0, out, &nout, 0, 0);
	uint32_t n = (uint32_t)out[0];
	printf("umfbtest: mode count %u (kr %#x)\n", n, kr);
	int32_t ids[16];
	uint64_t sl = (n > 16 ? 16 : n) * sizeof(int32_t);
	kr = IOConnectCallMethod(c, SEL_MODES, 0, 0, 0, 0, 0, 0, ids, &sl);
	int32_t pick = 0;
	for (uint32_t i = 0; !kr && i < sl / sizeof(int32_t); i++) {
		struct modeinfo mi;
		uint64_t in = (uint64_t)(int64_t)ids[i], ml = sizeof(mi);
		if (IOConnectCallMethod(c, SEL_MODEINFO, &in, 1, 0, 0, 0, 0, &mi, &ml))
			continue;
		printf("umfbtest: mode %d: %ux%u @%u Hz flags %#x\n", ids[i], mi.nominalWidth, mi.nominalHeight,
		       mi.refreshRate >> 16, mi.flags);
		if (mi.nominalWidth == want_w && mi.nominalHeight == want_h)
			pick = ids[i];
	}
	if (pick) {
		uint64_t in[2] = { (uint64_t)pick, 0 };
		kr = IOConnectCallMethod(c, SEL_SETMODE, in, 2, 0, 0, 0, 0, 0, 0);
		printf("umfbtest: setDisplayMode(%d, depth 0) = %#x\n", pick, kr);
	}
	nout = 2;
	kr = IOConnectCallMethod(c, SEL_CURMODE, 0, 0, 0, 0, out, &nout, 0, 0);
	struct modeinfo cur = { 0 };
	uint64_t in = out[0], ml = sizeof(cur);
	IOConnectCallMethod(c, SEL_MODEINFO, &in, 1, 0, 0, 0, 0, &cur, &ml);
	printf("umfbtest: current mode %d depth %d: %ux%u\n", (int)out[0], (int)out[1], cur.nominalWidth, cur.nominalHeight);
	uint64_t va = 0, size = 0;
	kr = IOConnectMapMemory64(c, kIOFBVRAMMemory, mach_task_self_, &va, &size, kIOMapAnywhere);
	printf("umfbtest: VRAM mapped at %#llx, %#llx bytes (kr %#x)\n", (unsigned long long)va, (unsigned long long)size, kr);
	if (!kr && cur.nominalWidth && (uint64_t)cur.nominalWidth * cur.nominalHeight * 4 <= size) {
		volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)va;   /* fb 0, rows packed (bytesPerRow = 4 * width) */
		uint32_t w = cur.nominalWidth, h = cur.nominalHeight, sum = 0;
		for (uint32_t y = 0; y < h; y++)
			for (uint32_t x = 0; x < w; x++)
				p[y * w + x] = pattern(x, y, w, h);
		for (uint32_t y = 0; y < h; y += 7)
			sum += p[y * w + (y % w)];
		printf("umfbtest: drew %ux%u test pattern, readback sample sum %#x; holding %u s\n", w, h, sum, hold);
		sleep(hold);
		IOConnectUnmapMemory64(c, kIOFBVRAMMemory, mach_task_self_, va);
	}
	IOServiceClose(c);
	IOObjectRelease(fb);
	printf("umfbtest: done\n");
	return 0;
}
