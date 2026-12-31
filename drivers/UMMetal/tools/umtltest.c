/*
 * umtltest: guest-side checks for UMMetal milestones (drivers/UMMetal/DESIGN.md section 6).
 *   umtltest device   M1: list MTLCopyAllDevices() and MTLCreateSystemDefaultDevice(); exit 0 if a UMMetalDevice
 *                     is in the list, and print what the default device is.
 *   umtltest clear [frames] [ppm]
 *                     M2: per frame, one command buffer: clear a private 256x256 BGRA8 render target and a shared
 *                     64x64 RGBA8 one (render pass load=Clear store=Store), blit the private one into a shared buffer,
 *                     fill 1 MiB of a 4 MiB buffer (unaligned edges included) and copy the 256 KiB image into it,
 *                     commit, wait. Every frame uses a new clear color and is checked byte for byte on the CPU
 *                     (buffer, fill, copy, and the shared texture via getBytes). Prints per-frame guest and host
 *                     counters (doorbells, waits, bytes copied). Writes the last frame as a binary PPM if asked.
 *   umtltest triangle [frames] [ppm]
 *                     M3: the guest's SkyLightShaders metallib (newLibraryWithFile:), SimpleColorVertex/Fragment in
 *                     a pipeline built from Metal's own MTLRenderPipelineDescriptor + MTLVertexDescriptor, one
 *                     triangle per frame (setVertexBuffer, setVertexBytes matrix, drawPrimitives) into a private
 *                     256x256 BGRA8 target, blitted to a shared buffer and checked against barycentric colours.
 *   umtltest compute  M3b: MPSImage's clear_histogram_buffer kernel (guest metallib, read in place) through our compute
 *                     encoder: uniform, offset + non-uniform and threadgroup dispatches, each checked on the CPU.
 *   umtltest link     M3c: RenderBox's custom_effect pipeline with a visible function linked as custom_fn
 *                     (specializedName): refused without the link, built with it.
 *   umtltest stitch   M3d: a stitched kernel of CoreImage's stitchable functions, checked on the CPU.
 *   umtltest icon APP [size] [out.rgba]
 *                     an app icon from IconServices (NSWorkspace iconForFile:, rendered by the session's
 *                     iconservicesagent) drawn into a size x size RGBA8 bitmap: alpha coverage and its bounding box
 *                     (a correct app icon covers most of the square), optionally the raw pixels to a file.
 *   umtltest pixfmts LO HI  Metal.framework's own name for each MTLPixelFormat value LO..HI (MTLPixelFormatGetName)
 *   umtltest fmts     every colour format of the bundle's table: bytes -> private 16x8 texture -> bytes through the
 *                     host (compared bit for bit), and render-pass clears of RG8Uint, R16Sint, RGBA16Snorm read back.
 *   umtltest ci       M3e: CoreImage on UMMetal (contextWithMTLDevice:, stitched kernels) against CoreImage's own
 *                     software renderer: Lanczos 0.5 and 0.25, an affine rotate+scale, on a 128x128 RGBA8 pattern.
 *   umtltest win|win-mtk [frames] [w] [h] [hold s]
 *                     M5: an NSWindow whose content is a CAMetalLayer (or an MTKView) of our device, drawn and
 *                     presented every frame (presentDrawable:), shown by WindowServer; must run in a login session.
 *   umtltest ca [frames] [ppm]
 *                     M4 (in progress): a CoreAnimation layer tree (solid layers, one at opacity 0.5, one with a
 *                     CGImage) rendered by CARenderer (rendererWithMTLTexture:) into a private BGRA8 texture of our
 *                     device, read back on our own queue and checked against the expected composite.
 *   umtltest ca-diag [frames] [ppm] | ca-ios-diag [frames] [ppm]
 *                     ca / ca-ios with three "cadiag" lines per frame: the read, and the same frame read again
 *                     after 20 ms and 200 ms (wrong count, both orientations, 0,0,0,0 count, rows, cols, 16x16 tiles,
 *                     16-row bands). The ppm holds the last frame's last read.
 *   umtltest comp [dir]
 *                     the compositing suite (umtlcomp.c): desktop-like CARenderer trees against analytic, software
 *                     (renderInContext) and WindowServer references, with a record of what CoreAnimation asks of
 *                     our device; images to dir (default /private/var/tmp/umtlcomp).
 *   umtltest cdpre
 *                     what CoreDisplay's MetalDevice needs (umtlcd.c): its default.metallib from the stock path,
 *                     ViewportToNDC + ColorFill / TextureCopy (from an IOSurface) checked analytically, and
 *                     compilerPropagatesThreadPriority:.
 *   umtltest blit
 *                     wire 0.10 (umtlblit.c): texture-to-texture copies (a region, a whole texture, into another
 *                     level) and generateMipmapsForTexture: (RGBA8, BGRA8), checked analytically.
 * Plain C over the public Metal C entry points and the ObjC runtime (no SDK, include/umsdk.h); Metal's own
 * MTLTextureDescriptor / MTLRenderPassDescriptor classes build the descriptors, as an application would.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "umsdk.h"
#include "../bundle/umtl_chan.h"   /* struct umtl_gstats, struct umtl_stats (the bundle's stats SPI) */

typedef struct { uint64_t x, y, z; } MTLOrigin;
typedef struct { uint64_t w, h, d; } MTLSize;
typedef struct { MTLOrigin o; MTLSize s; } MTLRegion;
typedef struct { double r, g, b, a; } MTLClearColor;
typedef struct { uint64_t loc, len; } NSRange;

CFArrayRef MTLCopyAllDevices(void);
id MTLCreateSystemDefaultDevice(void);

/* Crash reporter: the guest's ReportCrash is often unavailable ("Too many corpses"), so print the faulting pc and a
   frame-pointer backtrace with image/symbol names ourselves. */
static void
where(const char *tag, uintptr_t pc)
{
	Dl_info di;
	memset(&di, 0, sizeof(di));
	if (pc && dladdr((void *)pc, &di) && di.dli_fname) {
		fprintf(stderr, "umtltest:   %s %#lx %s+%#lx (%s+%#lx)\n", tag, (unsigned long)pc, di.dli_fname,
		    (unsigned long)(pc - (uintptr_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "?",
		    (unsigned long)(di.dli_saddr ? pc - (uintptr_t)di.dli_saddr : 0));
	} else {
		fprintf(stderr, "umtltest:   %s %#lx\n", tag, (unsigned long)pc);
	}
}

static void
on_crash(int sig, siginfo_t *si, void *ucv)
{
	uint8_t *mc = *(uint8_t **)((uint8_t *)ucv + UM_UC_MCONTEXT_OFF);
	uintptr_t pc = *(uintptr_t *)(mc + UM_MC_RIP_OFF), fp = *(uintptr_t *)(mc + UM_MC_RBP_OFF);
	fprintf(stderr, "umtltest: signal %d code %d addr %p\n", sig, si->si_code, si->si_addr);
	where("pc", pc);
	for (int i = 0; i < 24 && fp && !(fp & 7); i++) {
		uintptr_t ret = ((uintptr_t *)fp)[1];
		where("fr", ret);
		uintptr_t next = ((uintptr_t *)fp)[0];
		if (next <= fp) {
			break;
		}
		fp = next;
	}
	fflush(stderr);
	_exit(128 + sig);
}

static id
msg(id o, const char *sel)
{
	return ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel));
}

static uint64_t
msg_u64(id o, const char *sel)
{
	return ((uint64_t (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel));
}

static int
msg_bool(id o, const char *sel)
{
	return ((BOOL (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)) != 0;
}

static id
msg_id(id o, const char *sel, id a)
{
	return ((id (*)(id, SEL, id))objc_msgSend)(o, sel_registerName(sel), a);
}

static void
msg_set_u64(id o, const char *sel, uint64_t v)
{
	((void (*)(id, SEL, uint64_t))objc_msgSend)(o, sel_registerName(sel), v);
}

static void
show(const char *tag, id dev)
{
	char name[256] = "(nil)";
	id n = msg(dev, "name");
	if (n) {
		CFStringGetCString((CFStringRef)n, name, sizeof(name), kCFStringEncodingUTF8);
	}
	printf("%s class=%s name=\"%s\" registryID=%#llx lowPower=%d headless=%d removable=%d unified=%d "
	    "workingSet=%llu MiB port=%#llx\n", tag, object_getClassName(dev), name,
	    (unsigned long long)msg_u64(dev, "registryID"), msg_bool(dev, "isLowPower"), msg_bool(dev, "isHeadless"),
	    msg_bool(dev, "isRemovable"), msg_bool(dev, "hasUnifiedMemory"),
	    (unsigned long long)(msg_u64(dev, "recommendedMaxWorkingSetSize") >> 20),
	    (unsigned long long)(uint32_t)msg_u64(dev, "acceleratorPort"));
}

static int
cmd_device(void)
{
	int ours = 0;
	CFArrayRef all = MTLCopyAllDevices();
	CFIndex n = all ? CFArrayGetCount(all) : 0;
	printf("umtltest: MTLCopyAllDevices: %ld device(s)\n", (long)n);
	for (CFIndex i = 0; i < n; i++) {
		id d = (id)CFArrayGetValueAtIndex(all, i);
		char tag[32];
		snprintf(tag, sizeof(tag), "umtltest: [%ld]", (long)i);
		show(tag, d);
		ours |= strcmp(object_getClassName(d), "UMMetalDevice") == 0;
	}
	if (all) {
		CFRelease(all);
	}
	id def = MTLCreateSystemDefaultDevice();
	if (def) {
		show("umtltest: default", def);
		ours |= 2 * (strcmp(object_getClassName(def), "UMMetalDevice") == 0);
	} else {
		printf("umtltest: default: nil\n");
	}
	printf("umtltest: M1 %s: UMMetalDevice in list=%s, default=%s\n", (ours & 1) ? "PASS" : "FAIL",
	    (ours & 1) ? "yes" : "no", (ours & 2) ? "UMMetalDevice" : def ? "other" : "nil");
	fflush(stdout);
	return (ours & 1) ? 0 : 1;
}

/* ---- M2: clear */
static id
find_ours(void)
{
	CFArrayRef all = MTLCopyAllDevices();
	id dev = nil;
	for (CFIndex i = 0; all && i < CFArrayGetCount(all) && !dev; i++) {
		id d = (id)CFArrayGetValueAtIndex(all, i);
		if (strcmp(object_getClassName(d), "UMMetalDevice") == 0) {
			dev = msg(d, "retain");
		}
	}
	if (all) {
		CFRelease(all);
	}
	return dev;
}

static id
tex_desc(uint64_t fmt, uint64_t w, uint64_t h, uint64_t usage, uint64_t storage)
{
	id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)((id)objc_getClass("MTLTextureDescriptor"),
	    sel_registerName("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), fmt, w, h, 0);
	msg_set_u64(td, "setUsage:", usage);
	msg_set_u64(td, "setStorageMode:", storage);
	return td;
}

static id
pass(id tex)
{
	id rpd = msg((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
	id att = ((id (*)(id, SEL, uint64_t))objc_msgSend)(msg(rpd, "colorAttachments"),
	    sel_registerName("objectAtIndexedSubscript:"), 0);
	msg_id(att, "setTexture:", tex);
	msg_set_u64(att, "setLoadAction:", 2);    /* MTLLoadActionClear */
	msg_set_u64(att, "setStoreAction:", 1);   /* MTLStoreActionStore */
	return msg(rpd, "retain");
}

static void
set_clear(id rpd, MTLClearColor c)
{
	id att = ((id (*)(id, SEL, uint64_t))objc_msgSend)(msg(rpd, "colorAttachments"),
	    sel_registerName("objectAtIndexedSubscript:"), 0);
	((void (*)(id, SEL, MTLClearColor))objc_msgSend)(att, sel_registerName("setClearColor:"), c);
}

static uint8_t
unorm8(double v)
{
	return (uint8_t)(v * 255.0 + 0.5);
}

static int
near(uint8_t a, uint8_t b)
{
	return a == b || a + 1 == b || a == b + 1;   /* float -> unorm rounding may differ by one */
}

static uint64_t
now_ns(void)
{
	static mach_timebase_info_data_t tb;
	if (!tb.denom) {
		mach_timebase_info(&tb);
	}
	return mach_absolute_time() * tb.numer / tb.denom;
}

static volatile int handler_calls;

static int
cmd_clear(int frames, const char *ppm)
{
	id dev = find_ours();
	if (!dev) {
		printf("umtltest: M2 FAIL: no UMMetalDevice\n");
		return 1;
	}
	SEL gsel = sel_registerName("_umtlGuestStats:hostStats:");
	BOOL (*stats)(id, SEL, struct umtl_gstats *, struct umtl_stats *) = (void *)objc_msgSend;
	uint64_t t0 = now_ns();
	id q = msg(dev, "newCommandQueue");
	uint64_t t1 = now_ns();
	if (!q) {
		printf("umtltest: M2 FAIL: newCommandQueue = nil (no GPU slot)\n");
		return 1;
	}
	printf("umtltest: queue %s (slot open + helper start: %.2f ms)\n", object_getClassName(q), (t1 - t0) / 1e6);
	id (*newtex)(id, SEL, id) = (void *)objc_msgSend;
	id tex = newtex(dev, sel_registerName("newTextureWithDescriptor:"), tex_desc(80, 256, 256, 5, 2));
	id stex = newtex(dev, sel_registerName("newTextureWithDescriptor:"), tex_desc(70, 64, 64, 5, 0));
	id (*newbuf)(id, SEL, uint64_t, uint64_t) = (void *)objc_msgSend;
	id buf = newbuf(dev, sel_registerName("newBufferWithLength:options:"), 256 * 256 * 4, 0);
	id big = newbuf(dev, sel_registerName("newBufferWithLength:options:"), 4u << 20, 0);
	if (!tex || !stex || !buf || !big) {
		printf("umtltest: M2 FAIL: resource creation (tex %p stex %p buf %p big %p)\n", (void *)tex, (void *)stex,
		    (void *)buf, (void *)big);
		return 1;
	}
	printf("umtltest: texture %s storage %llu, buffer %s length %llu contents %p\n", object_getClassName(tex),
	    (unsigned long long)msg_u64(tex, "storageMode"), object_getClassName(buf),
	    (unsigned long long)msg_u64(buf, "length"), (void *)msg(buf, "contents"));
	uint8_t *bp = (uint8_t *)msg(buf, "contents"), *gp = (uint8_t *)msg(big, "contents");
	id rpd = pass(tex), rpd2 = pass(stex);
	struct umtl_gstats g0, g1;
	struct umtl_stats h0, h1;
	memset(&g0, 0, sizeof(g0));
	memset(&h0, 0, sizeof(h0));
	int have0 = stats(dev, gsel, &g0, &h0);
	static uint8_t img[64 * 64 * 4];
	uint64_t bad = 0, worst = 0, sum = 0;
	MTLClearColor cc = { 0, 0, 0, 1 };
	for (int f = 0; f < frames; f++) {
		void *pool = objc_autoreleasePoolPush();
		cc.r = ((f * 37) % 256) / 255.0;
		cc.g = ((f * 11 + 128) % 256) / 255.0;
		cc.b = ((f * 5 + 64) % 256) / 255.0;
		set_clear(rpd, cc);
		set_clear(rpd2, cc);
		uint8_t v = (uint8_t)((f * 7) % 255 + 1);   /* never 0: the bytes around the range stay 0 */
		uint64_t fs = now_ns();
		id cb = msg(q, "commandBuffer");
		if (f == 0) {
			((void (*)(id, SEL, void (^)(id)))objc_msgSend)(cb, sel_registerName("addCompletedHandler:"),
			    ^(id c) { (void)c; __atomic_fetch_add(&handler_calls, 1, __ATOMIC_RELAXED); });
		}
		msg(msg_id(cb, "renderCommandEncoderWithDescriptor:", rpd), "endEncoding");
		msg(msg_id(cb, "renderCommandEncoderWithDescriptor:", rpd2), "endEncoding");
		id bl = msg(cb, "blitCommandEncoder");
		((void (*)(id, SEL, id, uint64_t, uint64_t, MTLOrigin, MTLSize, id, uint64_t, uint64_t, uint64_t))objc_msgSend)(
		    bl, sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:"
		    "destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"), tex, 0, 0, (MTLOrigin){ 0, 0, 0 },
		    (MTLSize){ 256, 256, 1 }, buf, 0, 1024, 262144);
		((void (*)(id, SEL, id, NSRange, uint8_t))objc_msgSend)(bl, sel_registerName("fillBuffer:range:value:"), big,
		    (NSRange){ (1u << 20) + 3, (1u << 20) - 2 }, v);
		((void (*)(id, SEL, id, uint64_t, id, uint64_t, uint64_t))objc_msgSend)(bl,
		    sel_registerName("copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:"), buf, 0, big, 0, 262144);
		msg(bl, "endEncoding");
		msg(cb, "commit");
		msg(cb, "waitUntilCompleted");
		uint64_t dt = now_ns() - fs;
		sum += dt;
		worst = dt > worst ? dt : worst;
		uint64_t st = msg_u64(cb, "status");
		uint8_t eb = unorm8(cc.b), eg = unorm8(cc.g), er = unorm8(cc.r);
		uint64_t fb = 0;
		for (uint32_t i = 0; i < 256 * 256; i++) {
			const uint8_t *p = bp + 4 * i;
			fb += !near(p[0], eb) || !near(p[1], eg) || !near(p[2], er) || p[3] != 255;
		}
		fb += memcmp(gp, bp, 262144) != 0;
		for (uint32_t i = (1u << 20) + 3; i < (2u << 20) + 1; i += 4093) {
			fb += gp[i] != v;
		}
		fb += gp[(1u << 20) + 3] != v || gp[(2u << 20)] != v || gp[(1u << 20) + 2] == v || gp[(2u << 20) + 1] == v;
		((void (*)(id, SEL, void *, uint64_t, MTLRegion, uint64_t))objc_msgSend)(stex,
		    sel_registerName("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), img, 256,
		    (MTLRegion){ { 0, 0, 0 }, { 64, 64, 1 } }, 0);
		for (uint32_t i = 0; i < 64 * 64; i++) {
			const uint8_t *p = img + 4 * i;
			fb += !near(p[0], er) || !near(p[1], eg) || !near(p[2], eb) || p[3] != 255;
		}
		if (st != 4 || fb) {
			if (bad < 5) {
				printf("umtltest: frame %d: status %llu, %llu mismatches (want BGRA %02x %02x %02x ff, got %02x %02x %02x "
				    "%02x; shared texture %02x %02x %02x %02x)\n", f, (unsigned long long)st, (unsigned long long)fb,
				    eb, eg, er, bp[0], bp[1], bp[2], bp[3], img[0], img[1], img[2], img[3]);
			}
			bad++;
		}
		objc_autoreleasePoolPop(pool);
	}
	memset(&g1, 0, sizeof(g1));
	memset(&h1, 0, sizeof(h1));
	int have1 = stats(dev, gsel, &g1, &h1);
	double n = frames ? frames : 1;
	printf("umtltest: %d frames, %llu bad; frame (commit to completion seen) avg %.3f ms, worst %.3f ms\n", frames,
	    (unsigned long long)bad, sum / n / 1e6, worst / 1e6);
	printf("umtltest: guest per frame: pushes %.2f, records %.2f, ring bytes %.1f, doorbells %.3f (skipped %.2f), "
	    "fence waits %.2f, WaitTimeline calls %.3f, wait %.3f ms avg (%.3f ms worst), driver memcpy %.1f bytes\n",
	    (g1.pushes - g0.pushes) / n, (g1.records - g0.records) / n, (g1.ring_bytes - g0.ring_bytes) / n,
	    (g1.doorbells - g0.doorbells) / n, (g1.doorbells_skipped - g0.doorbells_skipped) / n,
	    (g1.waits - g0.waits) / n, (g1.wait_calls - g0.wait_calls) / n, (g1.wait_ns - g0.wait_ns) / n / 1e6,
	    g1.wait_ns_max / 1e6, (g1.cpu_copy_bytes - g0.cpu_copy_bytes) / n);
	printf("umtltest: guest memory: %llu AllocMemory chunk(s), %llu KiB, %llu imports\n",
	    (unsigned long long)g1.mem_chunks, (unsigned long long)(g1.mem_bytes >> 10),
	    (unsigned long long)g1.mem_imports);
	if (have0 && have1) {
		printf("umtltest: host per frame: helper doorbells %.3f (idle %.3f), records %.2f (%.1f bytes), commits %.2f, "
		    "completions %.2f, host CPU copies %.1f bytes, host GPU shadow copies %.1f bytes, gpu busy %.3f ms, "
		    "irqs %.3f\n", (h1.doorbells - h0.doorbells) / n, (h1.wakeups_idle - h0.wakeups_idle) / n,
		    (h1.records - h0.records) / n, (h1.record_bytes - h0.record_bytes) / n, (h1.commits - h0.commits) / n,
		    (h1.completions - h0.completions) / n, (h1.host_copy_bytes - h0.host_copy_bytes) / n,
		    (h1.gpu_copy_bytes - h0.gpu_copy_bytes) / n, (h1.gpu_busy_ns - h0.gpu_busy_ns) / n / 1e6,
		    (h1.irqs - h0.irqs) / n);
	} else {
		printf("umtltest: host stats unavailable (%d %d)\n", have0, have1);
	}
	/* pipelined: the same frame without waiting in between (how a compositor runs: completion handlers, not
	   waitUntilCompleted), one wait at the end; checks the last frame only */
	struct umtl_gstats g2;
	struct umtl_stats h2;
	memset(&g2, 0, sizeof(g2));
	memset(&h2, 0, sizeof(h2));
	int have2 = stats(dev, gsel, &g1, &h1);
	uint64_t ps = now_ns();
	id last = nil;
	for (int f = 0; f < frames; f++) {
		void *pool = objc_autoreleasePoolPush();
		id cb = msg(q, "commandBuffer");
		msg(msg_id(cb, "renderCommandEncoderWithDescriptor:", rpd), "endEncoding");
		msg(msg_id(cb, "renderCommandEncoderWithDescriptor:", rpd2), "endEncoding");
		id bl = msg(cb, "blitCommandEncoder");
		((void (*)(id, SEL, id, uint64_t, uint64_t, MTLOrigin, MTLSize, id, uint64_t, uint64_t, uint64_t))objc_msgSend)(
		    bl, sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:"
		    "destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"), tex, 0, 0, (MTLOrigin){ 0, 0, 0 },
		    (MTLSize){ 256, 256, 1 }, buf, 0, 1024, 262144);
		msg(bl, "endEncoding");
		msg(cb, "commit");
		if (f == frames - 1) {
			last = msg(cb, "retain");
		}
		objc_autoreleasePoolPop(pool);
	}
	uint64_t pc = now_ns();
	if (last) {
		msg(last, "waitUntilCompleted");
	}
	uint64_t pe = now_ns();
	have2 = have2 && stats(dev, gsel, &g2, &h2);
	uint64_t pbad = 0;
	for (uint32_t i = 0; i < 256 * 256; i++) {
		const uint8_t *p = bp + 4 * i;
		pbad += !near(p[0], unorm8(cc.b)) || !near(p[1], unorm8(cc.g)) || !near(p[2], unorm8(cc.r)) || p[3] != 255;
	}
	printf("umtltest: pipelined: %d frames, %llu bad pixels in the last; encode+commit %.3f ms/frame, all done after "
	    "%.3f ms/frame; status %llu\n", frames, (unsigned long long)pbad, (pc - ps) / n / 1e6, (pe - ps) / n / 1e6,
	    (unsigned long long)(last ? msg_u64(last, "status") : 0));
	printf("umtltest: pipelined guest per frame: doorbells %.3f (skipped %.2f), ring-full waits %.3f, WaitTimeline "
	    "calls %.3f; host per frame: helper doorbells %.3f, gpu busy %.3f ms, irqs %.3f, host CPU copies %.1f bytes\n",
	    (g2.doorbells - g1.doorbells) / n, (g2.doorbells_skipped - g1.doorbells_skipped) / n,
	    (g2.ring_full_waits - g1.ring_full_waits) / n, (g2.wait_calls - g1.wait_calls) / n,
	    have2 ? (h2.doorbells - h1.doorbells) / n : -1.0, have2 ? (h2.gpu_busy_ns - h1.gpu_busy_ns) / n / 1e6 : -1.0,
	    have2 ? (h2.irqs - h1.irqs) / n : -1.0, have2 ? (h2.host_copy_bytes - h1.host_copy_bytes) / n : -1.0);
	if (last) {
		bad += pbad != 0 || msg_u64(last, "status") != 4;
		msg(last, "release");
	}
	for (int i = 0; i < 200 && !handler_calls; i++) {
		usleep(5000);
	}
	printf("umtltest: completed handler ran %d time(s) (want 1)\n", handler_calls);
	if (ppm && frames) {
		FILE *fp = fopen(ppm, "wb");
		if (fp) {
			static uint8_t rgb[256 * 256 * 3];
			uint32_t ck = 0;
			for (uint32_t i = 0; i < 256 * 256; i++) {
				rgb[3 * i] = bp[4 * i + 2];
				rgb[3 * i + 1] = bp[4 * i + 1];
				rgb[3 * i + 2] = bp[4 * i];
			}
			for (uint32_t i = 0; i < sizeof(rgb); i++) {
				ck = ck * 31 + rgb[i];
			}
			fprintf(fp, "P6\n256 256\n255\n");
			fwrite(rgb, 1, sizeof(rgb), fp);
			fclose(fp);
			printf("umtltest: wrote %s: last clear color rgb(%u,%u,%u), checksum %08x\n", ppm, unorm8(cc.r),
			    unorm8(cc.g), unorm8(cc.b), ck);
		} else {
			printf("umtltest: cannot write %s\n", ppm);
		}
	}
	int ok = !bad && frames > 0 && handler_calls == 1;
	printf("umtltest: M2 %s\n", ok ? "PASS" : "FAIL");
	fflush(stdout);
	return ok ? 0 : 1;
}

/* ---- M3: a triangle through AIR -> SPIR-V */
#define SKYLIGHT_LIB "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/SkyLightShaders.air64.metallib"

static id
cfstr(const char *s)
{
	return (id)CFStringCreateWithCString(kCFAllocatorDefault, s, kCFStringEncodingUTF8);
}

static void
print_error(const char *what, id err)
{
	char m[512] = "(no error object)";
	id d = err ? msg(err, "localizedDescription") : nil;
	if (d) {
		CFStringGetCString((CFStringRef)d, m, sizeof(m), kCFStringEncodingUTF8);
	}
	printf("umtltest: %s: %s\n", what, m);
}

static id
idx(id arr, uint64_t i)
{
	return ((id (*)(id, SEL, uint64_t))objc_msgSend)(arr, sel_registerName("objectAtIndexedSubscript:"), i);
}

/* expected BGRA at pixel (x, y) of the 256x256 target, triangle shifted by tx; -1 on an edge (= test_metald.c) */
static int
tri_expect(int x, int y, float tx, uint8_t out[4])
{
	float px = (x + 0.5f) / 128.0f - 1.0f, py = 1.0f - (y + 0.5f) / 128.0f;
	const float ax = -0.5f + tx, ay = -0.5f, bx = 0.5f + tx, by = -0.5f, cx = tx, cy = 0.5f;
	float den = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy);
	float l0 = ((by - cy) * (px - cx) + (cx - bx) * (py - cy)) / den;
	float l1 = ((cy - ay) * (px - cx) + (ax - cx) * (py - cy)) / den;
	float l2 = 1.0f - l0 - l1;
	float m = l0 < l1 ? (l0 < l2 ? l0 : l2) : (l1 < l2 ? l1 : l2);
	if (m > -0.02f && m < 0.02f) {
		return -1;
	}
	if (m < 0) {
		out[0] = out[1] = out[2] = 0;
		out[3] = 255;
		return 0;
	}
	out[0] = (uint8_t)(l2 * 255.0f + 0.5f);
	out[1] = (uint8_t)(l1 * 255.0f + 0.5f);
	out[2] = (uint8_t)(l0 * 255.0f + 0.5f);
	out[3] = 255;
	return 1;
}

static int
cmd_triangle(int frames, const char *ppm)
{
	id dev = find_ours();
	if (!dev) {
		printf("umtltest: M3 FAIL: no UMMetalDevice\n");
		return 1;
	}
	SEL gsel = sel_registerName("_umtlGuestStats:hostStats:");
	BOOL (*stats)(id, SEL, struct umtl_gstats *, struct umtl_stats *) = (void *)objc_msgSend;
	id q = msg(dev, "newCommandQueue");
	if (!q) {
		printf("umtltest: M3 FAIL: newCommandQueue = nil\n");
		return 1;
	}
	struct umtl_gstats g0, g1, g2;
	struct umtl_stats h0, h1, h2;
	memset(&g0, 0, sizeof(g0));
	memset(&h0, 0, sizeof(h0));
	int have0 = stats(dev, gsel, &g0, &h0);
	/* library: the guest's own SkyLight shaders (read from the guest file system, never copied anywhere else) */
	id err = nil;
	uint64_t t0 = now_ns();
	id lib = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, sel_registerName("newLibraryWithFile:error:"),
	    cfstr(SKYLIGHT_LIB), &err);
	uint64_t t1 = now_ns();
	if (!lib) {
		print_error("M3 FAIL: newLibraryWithFile", err);
		return 1;
	}
	id names = msg(lib, "functionNames");
	printf("umtltest: library %s: %ld functions, loaded in %.2f ms\n", object_getClassName(lib),
	    names ? (long)CFArrayGetCount((CFArrayRef)names) : -1L, (t1 - t0) / 1e6);
	id vf = msg_id(lib, "newFunctionWithName:", cfstr("SimpleColorVertex"));
	id ff = msg_id(lib, "newFunctionWithName:", cfstr("SimpleColorFragment"));
	id none = msg_id(lib, "newFunctionWithName:", cfstr("NoSuchFunction"));
	if (!vf || !ff || none) {
		printf("umtltest: M3 FAIL: functions vertex %p fragment %p missing %p\n", (void *)vf, (void *)ff,
		    (void *)none);
		return 1;
	}
	printf("umtltest: functions %s type %llu / type %llu\n", object_getClassName(vf),
	    (unsigned long long)msg_u64(vf, "functionType"), (unsigned long long)msg_u64(ff, "functionType"));
	/* pipeline descriptor: Metal's own classes, as an application builds them */
	id pd = msg(msg((id)objc_getClass("MTLRenderPipelineDescriptor"), "alloc"), "init");
	msg_id(pd, "setVertexFunction:", vf);
	msg_id(pd, "setFragmentFunction:", ff);
	msg_set_u64(idx(msg(pd, "colorAttachments"), 0), "setPixelFormat:", 80);   /* BGRA8Unorm */
	id vd = msg((id)objc_getClass("MTLVertexDescriptor"), "vertexDescriptor");
	id a0 = idx(msg(vd, "attributes"), 0), a1 = idx(msg(vd, "attributes"), 1), l0 = idx(msg(vd, "layouts"), 0);
	msg_set_u64(a0, "setFormat:", 31);   /* Float4 color @0 */
	msg_set_u64(a0, "setOffset:", 0);
	msg_set_u64(a0, "setBufferIndex:", 0);
	msg_set_u64(a1, "setFormat:", 29);   /* Float2 position @16 */
	msg_set_u64(a1, "setOffset:", 16);
	msg_set_u64(a1, "setBufferIndex:", 0);
	msg_set_u64(l0, "setStride:", 32);
	msg_id(pd, "setVertexDescriptor:", vd);
	id (*newpso)(id, SEL, id, id *) = (void *)objc_msgSend;
	SEL psel = sel_registerName("newRenderPipelineStateWithDescriptor:error:");
	t0 = now_ns();
	id pso = newpso(dev, psel, pd, &err);
	t1 = now_ns();
	id pso2 = pso ? newpso(dev, psel, pd, &err) : nil;
	uint64_t t2 = now_ns();
	if (!pso || !pso2) {
		print_error("M3 FAIL: newRenderPipelineStateWithDescriptor", err);
		return 1;
	}
	printf("umtltest: pipeline %s: first %.2f ms (translate + build), second %.2f ms (host cache)\n",
	    object_getClassName(pso), (t1 - t0) / 1e6, (t2 - t1) / 1e6);
	/* a refused pipeline is nil + NSError, never a slot error: a fragment function as the vertex function */
	msg_id(pd, "setVertexFunction:", ff);
	err = nil;
	id badp = newpso(dev, psel, pd, &err);
	printf("umtltest: invalid pipeline -> %s\n", badp ? "an object (wrong)" : "nil");
	if (!badp) {
		print_error("  error", err);
	}
	msg_id(pd, "setVertexFunction:", vf);
	/* target, readback buffer, vertices */
	id (*newtex)(id, SEL, id) = (void *)objc_msgSend;
	id tex = newtex(dev, sel_registerName("newTextureWithDescriptor:"), tex_desc(80, 256, 256, 5, 2));
	id (*newbuf)(id, SEL, uint64_t, uint64_t) = (void *)objc_msgSend;
	id buf = newbuf(dev, sel_registerName("newBufferWithLength:options:"), 256 * 256 * 4, 0);
	id vb = newbuf(dev, sel_registerName("newBufferWithLength:options:"), 3 * 32, 0);
	if (!tex || !buf || !vb) {
		printf("umtltest: M3 FAIL: resources\n");
		return 1;
	}
	static const float verts[3][8] = {
		{ 1, 0, 0, 1, -0.5f, -0.5f, 0, 0 },   /* red, bottom left */
		{ 0, 1, 0, 1, 0.5f, -0.5f, 0, 0 },    /* green, bottom right */
		{ 0, 0, 1, 1, 0.0f, 0.5f, 0, 0 },     /* blue, top */
	};
	memcpy(msg(vb, "contents"), verts, sizeof(verts));
	const uint8_t *bp = (const uint8_t *)msg(buf, "contents");
	id rpd = pass(tex);
	set_clear(rpd, (MTLClearColor){ 0, 0, 0, 1 });
	memset(&g1, 0, sizeof(g1));
	memset(&h1, 0, sizeof(h1));
	int have1 = stats(dev, gsel, &g1, &h1);
	uint64_t checked = 0, bad = 0, sum = 0, worst = 0;
	float tx = 0;
	for (int f = 0; f < frames; f++) {
		void *pool = objc_autoreleasePoolPush();
		tx = (float)((f % 9) - 4) / 32.0f;
		float m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, tx, 0, 0, 1 };   /* column-major; column 3 = (tx,0,0,1) */
		uint64_t fs = now_ns();
		id cb = msg(q, "commandBuffer");
		id e = msg_id(cb, "renderCommandEncoderWithDescriptor:", rpd);
		msg_id(e, "setRenderPipelineState:", (f & 1) ? pso2 : pso);
		((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(e, sel_registerName("setVertexBuffer:offset:atIndex:"),
		    vb, 0, 0);
		((void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend)(e,
		    sel_registerName("setVertexBytes:length:atIndex:"), m, sizeof(m), 1);
		((void (*)(id, SEL, uint64_t, uint64_t, uint64_t))objc_msgSend)(e,
		    sel_registerName("drawPrimitives:vertexStart:vertexCount:"), 3, 0, 3);   /* MTLPrimitiveTypeTriangle */
		msg(e, "endEncoding");
		id bl = msg(cb, "blitCommandEncoder");
		((void (*)(id, SEL, id, uint64_t, uint64_t, MTLOrigin, MTLSize, id, uint64_t, uint64_t, uint64_t))objc_msgSend)(
		    bl, sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:"
		    "destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"), tex, 0, 0, (MTLOrigin){ 0, 0, 0 },
		    (MTLSize){ 256, 256, 1 }, buf, 0, 1024, 262144);
		msg(bl, "endEncoding");
		msg(cb, "commit");
		msg(cb, "waitUntilCompleted");
		uint64_t dt = now_ns() - fs;
		sum += dt;
		worst = dt > worst ? dt : worst;
		uint64_t st = msg_u64(cb, "status");
		uint64_t fb = st != 4;
		for (int y = 0; y < 256; y += 3) {
			for (int x = 0; x < 256; x += 3) {
				uint8_t ex[4];
				if (tri_expect(x, y, tx, ex) < 0) {
					continue;
				}
				checked++;
				const uint8_t *p = bp + 4 * (y * 256 + x);
				for (int c = 0; c < 4; c++) {
					int d = (int)p[c] - (int)ex[c];
					if (d > 3 || d < -3) {
						if (bad + fb < 4) {
							printf("umtltest: frame %d px (%d,%d): got %u,%u,%u,%u want %u,%u,%u,%u\n", f, x, y, p[0],
							    p[1], p[2], p[3], ex[0], ex[1], ex[2], ex[3]);
						}
						fb++;
						break;
					}
				}
			}
		}
		bad += fb;
		objc_autoreleasePoolPop(pool);
	}
	memset(&g2, 0, sizeof(g2));
	memset(&h2, 0, sizeof(h2));
	int have2 = stats(dev, gsel, &g2, &h2);
	double n = frames ? frames : 1;
	printf("umtltest: %d frames, %llu pixels checked, %llu wrong; frame avg %.3f ms, worst %.3f ms\n", frames,
	    (unsigned long long)checked, (unsigned long long)bad, sum / n / 1e6, worst / 1e6);
	printf("umtltest: guest per frame: pushes %.2f, records %.2f, ring bytes %.1f, doorbells %.3f, WaitTimeline calls "
	    "%.3f, wait %.3f ms, driver memcpy %.1f bytes\n", (g2.pushes - g1.pushes) / n, (g2.records - g1.records) / n,
	    (g2.ring_bytes - g1.ring_bytes) / n, (g2.doorbells - g1.doorbells) / n, (g2.wait_calls - g1.wait_calls) / n,
	    (g2.wait_ns - g1.wait_ns) / n / 1e6, (g2.cpu_copy_bytes - g1.cpu_copy_bytes) / n);
	printf("umtltest: setup (library + pipelines): driver memcpy %llu bytes (file read straight into GPU-visible "
	    "memory)\n", (unsigned long long)(g1.cpu_copy_bytes - g0.cpu_copy_bytes));
	int sok = 0;
	if (have0 && have1 && have2) {
		printf("umtltest: host per frame: draws %.2f (skipped %.2f), inline bytes %.1f, records %.2f, host CPU copies "
		    "%.1f bytes, GPU shadow copies %.1f bytes, helper doorbells %.3f, gpu busy %.3f ms\n",
		    (h2.draws - h1.draws) / n, (h2.draws_skipped - h1.draws_skipped) / n, (h2.inline_bytes - h1.inline_bytes) / n,
		    (h2.records - h1.records) / n, (h2.host_copy_bytes - h1.host_copy_bytes) / n,
		    (h2.gpu_copy_bytes - h1.gpu_copy_bytes) / n, (h2.doorbells - h1.doorbells) / n,
		    (h2.gpu_busy_ns - h1.gpu_busy_ns) / n / 1e6);
		printf("umtltest: host setup: %llu translation(s), %.2f ms translating, library bytes copied by the host %llu\n",
		    (unsigned long long)(h1.xlat_count - h0.xlat_count), (h1.xlat_ns - h0.xlat_ns) / 1e6,
		    (unsigned long long)(h1.host_copy_bytes - h0.host_copy_bytes));
		sok = h2.draws - h1.draws == (uint64_t)frames && h2.draws_skipped == h1.draws_skipped &&
		      h1.xlat_count - h0.xlat_count <= 1;
	} else {
		printf("umtltest: host stats unavailable\n");
	}
	if (ppm && frames) {
		FILE *fp = fopen(ppm, "wb");
		if (fp) {
			static uint8_t rgb[256 * 256 * 3];
			for (uint32_t i = 0; i < 256 * 256; i++) {
				rgb[3 * i] = bp[4 * i + 2];
				rgb[3 * i + 1] = bp[4 * i + 1];
				rgb[3 * i + 2] = bp[4 * i];
			}
			fprintf(fp, "P6\n256 256\n255\n");
			fwrite(rgb, 1, sizeof(rgb), fp);
			fclose(fp);
			printf("umtltest: wrote %s (last frame, tx %.4f)\n", ppm, (double)tx);
		}
	}
	int ok = frames > 0 && !bad && checked > 0 && sok && !badp;
	printf("umtltest: M3 %s\n", ok ? "PASS" : "FAIL");
	fflush(stdout);
	return ok ? 0 : 1;
}

/* ---- M4 work: a CoreAnimation layer tree rendered by CARenderer into a texture of our device */
typedef double CGFloat;
typedef struct { CGFloat x, y; } CGPoint;
typedef struct { CGFloat w, h; } CGSize;
typedef struct { CGPoint o; CGSize s; } CGRect;
typedef const void *CGColorRef, *CGColorSpaceRef, *CGContextRef, *CGImageRef;

static void *
sym(void *h, const char *n)
{
	void *p = h ? dlsym(h, n) : NULL;
	if (!p) {
		printf("umtltest: M4 FAIL: no symbol %s\n", n);
	}
	return p;
}

static void
msg_rect(id o, const char *sel, CGRect r)
{
	((void (*)(id, SEL, CGRect))objc_msgSend)(o, sel_registerName(sel), r);
}

/* the tree: root (0,0,256,256) dark blue; A (16,16,96,96) red; B (64,64,128,96) green at opacity 0.5 (blending);
   C (144,144,96,96) a 96x96 CGImage of 16 px yellow/magenta squares, nearest filtering (a sampled texture).
   Layer coordinates have y up; expect() gets the pixel centre in layer coordinates. */
static void
ca_expect(double x, double y, double out[3])
{
	double c[3] = { 0.1, 0.2, 0.6 };
	if (x >= 16 && x < 112 && y >= 16 && y < 112) {
		c[0] = 1; c[1] = 0; c[2] = 0;
	}
	if (x >= 64 && x < 192 && y >= 64 && y < 160) {
		c[0] = 0.5 * c[0]; c[1] = 0.5 * c[1] + 0.5; c[2] = 0.5 * c[2];
	}
	if (x >= 144 && x < 240 && y >= 144 && y < 240) {
		/* image row 0 is the top of the layer */
		int ix = (int)(x - 144) / 16, iy = (int)(240 - y) / 16;
		if ((ix + iy) & 1) {
			c[0] = 1; c[1] = 0; c[2] = 1;
		} else {
			c[0] = 1; c[1] = 1; c[2] = 0;
		}
	}
	memcpy(out, c, sizeof(c));
}

static int
ca_edge(double v)
{
	static const double e[] = { 16, 112, 64, 192, 160, 144, 240 };
	for (unsigned i = 0; i < sizeof(e) / sizeof(e[0]); i++) {
		if (v > e[i] - 1.5 && v < e[i] + 1.5) {
			return 1;
		}
	}
	return 0;
}

/* an IOSurface of w x h BGRA8 (IOSurface.framework through dlsym; its keys are CFStrings it exports) */
static void *
make_surface(void *ios, uint32_t w, uint32_t h)
{
	void *(*create)(CFDictionaryRef) = sym(ios, "IOSurfaceCreate");
	const CFStringRef *kw = sym(ios, "kIOSurfaceWidth"), *kh = sym(ios, "kIOSurfaceHeight"),
	    *kb = sym(ios, "kIOSurfaceBytesPerElement"), *kr = sym(ios, "kIOSurfaceBytesPerRow"),
	    *kp = sym(ios, "kIOSurfacePixelFormat");
	if (!create || !kw || !kh || !kb || !kr || !kp) {
		return NULL;
	}
	int32_t v[5] = { (int32_t)w, (int32_t)h, 4, (int32_t)(w * 4), 0x42475241 /* 'BGRA' */ };
	const void *k[5] = { *kw, *kh, *kb, *kr, *kp }, *n[5];
	for (int i = 0; i < 5; i++) {
		n[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v[i]);
	}
	CFDictionaryRef d = CFDictionaryCreate(kCFAllocatorDefault, k, n, 5, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	void *s = create(d);
	CFRelease(d);
	for (int i = 0; i < 5; i++) {
		CFRelease(n[i]);
	}
	return s;
}

/* ca-diag / ca-ios-diag (P-MTL ca-ios A/B, 28 Dec): per frame, the wrong pixels of each read, where they are, and the
   same frame read again after 20 ms and 200 ms. Same sampling as the pass check: every second pixel, edges skipped. */
static int g_ca_diag;

struct ca_scan {
	uint64_t bad, checked;
	int r0, r1, c0, c1;      /* first and last wrong row and column (texture rows); -1: none */
	uint32_t band[16];       /* wrong pixels per 16-row band (texture row / 16) */
	uint32_t tiles;          /* 16x16 tiles with at least one wrong pixel, of 256 */
	uint32_t zero;           /* wrong pixels that read 0,0,0,0 */
};

static void
ca_scan(const uint8_t *bp, int flipped, struct ca_scan *o)
{
	static uint8_t tw[256];
	memset(o, 0, sizeof(*o));
	memset(tw, 0, sizeof(tw));
	o->r0 = o->r1 = o->c0 = o->c1 = -1;
	for (int y = 0; y < 256; y += 2) {
		for (int x = 0; x < 256; x += 2) {
			double lx = x + 0.5, ly = flipped ? y + 0.5 : 255.5 - y;
			if (ca_edge(lx) || ca_edge(ly)) {
				continue;
			}
			double e[3];
			ca_expect(lx, ly, e);
			const uint8_t *p = bp + 4 * (y * 256 + x);
			const uint8_t want[4] = { unorm8(e[2]), unorm8(e[1]), unorm8(e[0]), 255 };
			o->checked++;
			for (int k2 = 0; k2 < 4; k2++) {
				int d = (int)p[k2] - (int)want[k2];
				if (d > 3 || d < -3) {
					o->bad++;
					o->band[y / 16]++;
					tw[(y / 16) * 16 + x / 16] = 1;
					if (!p[0] && !p[1] && !p[2] && !p[3]) {
						o->zero++;
					}
					if (o->r0 < 0) {
						o->r0 = y;
					}
					o->r1 = y;
					if (o->c0 < 0 || x < o->c0) {
						o->c0 = x;
					}
					if (x > o->c1) {
						o->c1 = x;
					}
					break;
				}
			}
		}
	}
	for (int i = 0; i < 256; i++) {
		o->tiles += tw[i];
	}
}

/* one line: the read's wrong count as used by the check (orientation `flipped`) and with the other orientation, the
   two orientation pixels, and the pattern of the counted one */
static void
ca_diag_line(int f, const char *when, const uint8_t *bp, int flipped)
{
	struct ca_scan a, b;
	ca_scan(bp, flipped, &a);
	ca_scan(bp, !flipped, &b);
	const uint8_t *top = bp + 4 * ((255 - 40) * 256 + 40), *bot = bp + 4 * (40 * 256 + 40);
	char bands[16 * 7 + 1];
	int o = 0;
	for (int i = 0; i < 16; i++) {
		o += snprintf(bands + o, sizeof(bands) - (size_t)o, "%s%u", i ? "," : "", a.band[i]);
	}
	printf("umtltest: cadiag frame %d %s: wrong %llu of %llu (other orientation %llu; zero 0,0,0,0 %u); rows %d-%d "
	    "cols %d-%d; tiles %u/256; bands16 %s; px(40,40) %u,%u,%u,%u px(40,215) %u,%u,%u,%u; row 0 = layer %s\n", f,
	    when, (unsigned long long)a.bad, (unsigned long long)a.checked, (unsigned long long)b.bad, a.zero, a.r0, a.r1,
	    a.c0, a.c1, a.tiles, bands, bot[0], bot[1], bot[2], bot[3], top[0], top[1], top[2], top[3],
	    flipped ? "bottom" : "top");
	fflush(stdout);
}

static int
cmd_ca(int frames, const char *ppm, int ios)
{
	id dev = find_ours();
	if (!dev) {
		printf("umtltest: M4 FAIL: no UMMetalDevice\n");
		return 1;
	}
	void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
	void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_NOW);
	CGColorSpaceRef (*cs_named)(CFStringRef) = sym(cg, "CGColorSpaceCreateWithName");
	const CFStringRef *srgb = sym(cg, "kCGColorSpaceSRGB");
	CGColorRef (*color)(CGColorSpaceRef, const CGFloat *) = sym(cg, "CGColorCreate");
	CGContextRef (*bmctx)(void *, size_t, size_t, size_t, size_t, CGColorSpaceRef, uint32_t) =
	    sym(cg, "CGBitmapContextCreate");
	CGImageRef (*bmimg)(CGContextRef) = sym(cg, "CGBitmapContextCreateImage");
	double (*media_time)(void) = sym(qc, "CACurrentMediaTime");
	const id *nearest = sym(qc, "kCAFilterNearest");
	const id *opt_cs = sym(qc, "kCARendererColorSpace");
	if (!cs_named || !srgb || !color || !bmctx || !bmimg || !media_time || !nearest || !opt_cs) {
		return 1;
	}
	CGColorSpaceRef space = cs_named(*srgb);
	/* the checker image: BGRA premultiplied-first little endian (what CA uploads without conversion) */
	static uint32_t img[96 * 96];
	for (int y = 0; y < 96; y++) {
		for (int x = 0; x < 96; x++) {
			img[y * 96 + x] = ((x / 16 + y / 16) & 1) ? 0xffff00ffu : 0xffffff00u;
		}
	}
	CGContextRef ctx = bmctx(img, 96, 96, 8, 96 * 4, space, 0x2002);
	CGImageRef image = ctx ? bmimg(ctx) : NULL;
	Class L = objc_getClass("CALayer"), R = objc_getClass("CARenderer"), T = objc_getClass("CATransaction");
	if (!image || !L || !R || !T) {
		printf("umtltest: M4 FAIL: image %p CALayer %p CARenderer %p\n", image, (void *)L, (void *)R);
		return 1;
	}
	msg((id)T, "begin");
	((void (*)(id, SEL, BOOL))objc_msgSend)((id)T, sel_registerName("setDisableActions:"), 1);
	const CGFloat cb[4] = { 0.1, 0.2, 0.6, 1 }, cr[4] = { 1, 0, 0, 1 }, cgr[4] = { 0, 1, 0, 1 };
	id root = msg((id)L, "layer"), a = msg((id)L, "layer"), b = msg((id)L, "layer"), c = msg((id)L, "layer");
	msg_rect(root, "setFrame:", (CGRect){ { 0, 0 }, { 256, 256 } });
	msg_id(root, "setBackgroundColor:", (id)color(space, cb));
	msg_rect(a, "setFrame:", (CGRect){ { 16, 16 }, { 96, 96 } });
	msg_id(a, "setBackgroundColor:", (id)color(space, cr));
	msg_rect(b, "setFrame:", (CGRect){ { 64, 64 }, { 128, 96 } });
	msg_id(b, "setBackgroundColor:", (id)color(space, cgr));
	((void (*)(id, SEL, float))objc_msgSend)(b, sel_registerName("setOpacity:"), 0.5f);
	msg_rect(c, "setFrame:", (CGRect){ { 144, 144 }, { 96, 96 } });
	msg_id(c, "setContents:", (id)image);
	msg_id(c, "setMagnificationFilter:", *nearest);
	msg_id(c, "setMinificationFilter:", *nearest);
	msg_id(root, "addSublayer:", a);
	msg_id(root, "addSublayer:", b);
	msg_id(root, "addSublayer:", c);
	msg((id)T, "commit");
	/* the target: a private BGRA8 render target of our device, as CARenderer's Metal path renders into it; or
	   (ca-ios, M4 -> M5) an IOSurface, what app layers hand WindowServer: the pixels are then read from the
	   surface's own memory, with no readback blit */
	id (*newtex)(id, SEL, id) = (void *)objc_msgSend;
	id tex;
	void *surf = NULL, *iosh = NULL;
	int (*s_lock)(void *, uint32_t, uint32_t *) = NULL, (*s_unlock)(void *, uint32_t, uint32_t *) = NULL;
	void *(*s_base)(void *) = NULL;
	size_t (*s_bpr)(void *) = NULL;
	if (ios) {
		iosh = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW);
		s_lock = sym(iosh, "IOSurfaceLock");
		s_unlock = sym(iosh, "IOSurfaceUnlock");
		s_base = sym(iosh, "IOSurfaceGetBaseAddress");
		s_bpr = sym(iosh, "IOSurfaceGetBytesPerRow");
		surf = make_surface(iosh, 256, 256);
		if (!surf || !s_lock || !s_unlock || !s_base || !s_bpr) {
			printf("umtltest: M4 FAIL: no IOSurface (%p)\n", surf);
			return 1;
		}
		id (*newtex_s)(id, SEL, id, void *, uint64_t) = (void *)objc_msgSend;
		tex = newtex_s(dev, sel_registerName("newTextureWithDescriptor:iosurface:plane:"), tex_desc(80, 256, 256, 5, 1),
		    surf, 0);
		printf("umtltest: IOSurface 256x256 BGRA, %zu bytes/row; texture %s\n", s_bpr(surf), tex ? "made" : "nil");
	} else {
		tex = newtex(dev, sel_registerName("newTextureWithDescriptor:"), tex_desc(80, 256, 256, 5, 2));
	}
	id (*newbuf)(id, SEL, uint64_t, uint64_t) = (void *)objc_msgSend;
	id buf = newbuf(dev, sel_registerName("newBufferWithLength:options:"), 256 * 256 * 4, 0);
	id q = msg(dev, "newCommandQueue");
	const void *k[1] = { *opt_cs }, *v[1] = { space };
	CFDictionaryRef opts = CFDictionaryCreate(kCFAllocatorDefault, k, v, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	uint64_t t0 = now_ns();
	id rnd = ((id (*)(id, SEL, id, id))objc_msgSend)((id)R, sel_registerName("rendererWithMTLTexture:options:"), tex,
	    (id)opts);
	printf("umtltest: CARenderer %s (%s) in %.2f ms\n", rnd ? "created" : "nil", rnd ? object_getClassName(rnd) : "-",
	    (now_ns() - t0) / 1e6);
	fflush(stdout);
	if (!tex || !buf || !q || !rnd) {
		printf("umtltest: M4 FAIL: texture %p buffer %p queue %p renderer %p\n", (void *)tex, (void *)buf, (void *)q,
		    (void *)rnd);
		return 1;
	}
	/* in an explicit transaction: this tool runs no run loop, so an implicit one would never commit and the
	   renderer's context would stay empty */
	msg((id)T, "begin");
	msg_id(rnd, "setLayer:", root);
	msg_rect(rnd, "setBounds:", (CGRect){ { 0, 0 }, { 256, 256 } });
	msg((id)T, "commit");
	msg((id)T, "flush");
	const uint8_t *bp = (const uint8_t *)msg(buf, "contents");
	uint64_t sum = 0, worst = 0, bad = 0, checked = 0;
	int flipped = -1;
	enum { CA_MAXF = 4096 };
	static uint64_t ft[CA_MAXF], fca[CA_MAXF];   /* per frame: whole frame, CA's calls (begin .. endFrame) */
	if (frames > CA_MAXF) {
		frames = CA_MAXF;
	}
	int w = frames > 20 ? 10 : frames / 2, ns = frames - w;
	SEL gsel = sel_registerName("_umtlGuestStats:hostStats:");
	BOOL (*stats)(id, SEL, struct umtl_gstats *, struct umtl_stats *) = (void *)objc_msgSend;
	struct umtl_gstats g0, g1;
	struct umtl_stats h0, h1;
	int have0 = 0, have1 = 0;
	for (int f = 0; f < frames; f++) {
		void *pool = objc_autoreleasePoolPush();
		if (f == w) {
			memset(&g0, 0, sizeof(g0));
			memset(&h0, 0, sizeof(h0));
			have0 = stats(dev, gsel, &g0, &h0);
		}
		uint64_t fs = now_ns();
		((void (*)(id, SEL, double, void *))objc_msgSend)(rnd, sel_registerName("beginFrameAtTime:timeStamp:"),
		    media_time(), NULL);
		msg_rect(rnd, "addUpdateRect:", (CGRect){ { 0, 0 }, { 256, 256 } });
		msg(rnd, "render");
		msg(rnd, "endFrame");
		fca[f] = now_ns() - fs;
		/* read back on our own queue (after CA's command buffers in submission order) */
		id cbuf = msg(q, "commandBuffer");
		if (!ios) {
			id bl = msg(cbuf, "blitCommandEncoder");
			((void (*)(id, SEL, id, uint64_t, uint64_t, MTLOrigin, MTLSize, id, uint64_t, uint64_t,
			    uint64_t))objc_msgSend)(bl, sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:"
			    "sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"), tex, 0, 0,
			    (MTLOrigin){ 0, 0, 0 }, (MTLSize){ 256, 256, 1 }, buf, 0, 1024, 262144);
			msg(bl, "endEncoding");
		}
		msg(cbuf, "commit");   /* ios: an empty one, ordered after CA's: waiting on it waits for CA's work */
		msg(cbuf, "waitUntilCompleted");
		if (ios) {
			s_lock(surf, 1, NULL);   /* kIOSurfaceLockReadOnly */
			const uint8_t *sb = s_base(surf);
			size_t sbpr = s_bpr(surf);
			for (int y = 0; y < 256; y++) {
				memcpy((uint8_t *)bp + y * 1024, sb + y * sbpr, 1024);   /* the checks below read bp */
			}
			s_unlock(surf, 1, NULL);
		}
		uint64_t dt = now_ns() - fs;
		ft[f] = dt;
		sum += dt;
		worst = dt > worst ? dt : worst;
		if (flipped < 0) {
			/* orientation: texture row 0 = layer top (y = 255.5) or layer bottom; decided once, by a pixel of A */
			const uint8_t *top = bp + 4 * ((255 - 40) * 256 + 40), *bot = bp + 4 * (40 * 256 + 40);
			flipped = bot[2] > 200 && bot[1] < 50 ? 1 : 0;
			printf("umtltest: first frame: px(40,40) BGRA %u,%u,%u,%u, px(40,215) %u,%u,%u,%u -> row 0 is the layer %s\n",
			    bot[0], bot[1], bot[2], bot[3], top[0], top[1], top[2], top[3], flipped ? "bottom" : "top");
		}
		for (int y = 0; y < 256; y += 2) {
			for (int x = 0; x < 256; x += 2) {
				double lx = x + 0.5, ly = flipped ? y + 0.5 : 255.5 - y;
				if (ca_edge(lx) || ca_edge(ly)) {
					continue;
				}
				double e[3];
				ca_expect(lx, ly, e);
				const uint8_t *p = bp + 4 * (y * 256 + x);
				const uint8_t want[4] = { unorm8(e[2]), unorm8(e[1]), unorm8(e[0]), 255 };
				checked++;
				for (int k2 = 0; k2 < 4; k2++) {
					int d = (int)p[k2] - (int)want[k2];
					if (d > 3 || d < -3) {
						if (bad < 6) {
							printf("umtltest: frame %d px (%d,%d): got %u,%u,%u,%u want %u,%u,%u,%u\n", f, x, y, p[0],
							    p[1], p[2], p[3], want[0], want[1], want[2], want[3]);
						}
						bad++;
						break;
					}
				}
			}
		}
		if (g_ca_diag) {   /* not counted in the frame times (they are taken above); the next frame starts later */
			ca_diag_line(f, "read0", bp, flipped);
			static const unsigned waits_us[2] = { 20000, 180000 };   /* re-reads at +20 ms and +200 ms */
			static const char *const names[2] = { "read+20ms", "read+200ms" };
			for (int k = 0; k < 2; k++) {
				usleep(waits_us[k]);
				if (ios) {
					s_lock(surf, 1, NULL);
					const uint8_t *sb = s_base(surf);
					size_t sbpr = s_bpr(surf);
					for (int y = 0; y < 256; y++) {
						memcpy((uint8_t *)bp + y * 1024, sb + y * sbpr, 1024);
					}
					s_unlock(surf, 1, NULL);
				} else {
					id cb2 = msg(q, "commandBuffer");
					id bl = msg(cb2, "blitCommandEncoder");
					((void (*)(id, SEL, id, uint64_t, uint64_t, MTLOrigin, MTLSize, id, uint64_t, uint64_t,
					    uint64_t))objc_msgSend)(bl, sel_registerName("copyFromTexture:sourceSlice:sourceLevel:"
					    "sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:"
					    "destinationBytesPerImage:"), tex, 0, 0, (MTLOrigin){ 0, 0, 0 }, (MTLSize){ 256, 256, 1 }, buf,
					    0, 1024, 262144);
					msg(bl, "endEncoding");
					msg(cb2, "commit");
					msg(cb2, "waitUntilCompleted");
				}
				ca_diag_line(f, names[k], bp, flipped);
			}
		}
		objc_autoreleasePoolPop(pool);
	}
	memset(&g1, 0, sizeof(g1));
	memset(&h1, 0, sizeof(h1));
	have1 = stats(dev, gsel, &g1, &h1);
	double n = frames ? frames : 1;
	printf("umtltest: CA %d frames, %llu pixels checked, %llu wrong; frame avg %.3f ms, worst %.3f ms\n", frames,
	    (unsigned long long)checked, (unsigned long long)bad, sum / n / 1e6, worst / 1e6);
	/* steady state: the frames after the first 10 (pipeline builds and first-use costs land in those) */
	if (ns > 0 && have0 && have1) {
		double m = ns;
		printf("umtltest: CA steady state per frame: commits %.2f, draws %.2f, host GPU shadow copies %.1f bytes, "
		    "pass breaks %.3f, host CPU copies %.1f bytes, guest driver memcpy %.1f bytes, gpu busy %.3f ms\n",
		    (h1.commits - h0.commits) / m, (h1.draws - h0.draws) / m, (h1.gpu_copy_bytes - h0.gpu_copy_bytes) / m,
		    (h1.pass_breaks - h0.pass_breaks) / m, (h1.host_copy_bytes - h0.host_copy_bytes) / m,
		    (g1.cpu_copy_bytes - g0.cpu_copy_bytes) / m, (h1.gpu_busy_ns - h0.gpu_busy_ns) / m / 1e6);
	}
	if (ns > 0) {
		static uint64_t srt[2][CA_MAXF];
		uint64_t s2[2] = { 0, 0 };
		for (int i = 0; i < ns; i++) {
			srt[0][i] = ft[w + i];
			srt[1][i] = fca[w + i];
			s2[0] += ft[w + i];
			s2[1] += fca[w + i];
		}
		for (int k = 0; k < 2; k++) {   /* insertion sort: at most 4096 */
			for (int i = 1; i < ns; i++) {
				uint64_t v = srt[k][i];
				int j = i - 1;
				for (; j >= 0 && srt[k][j] > v; j--) {
					srt[k][j + 1] = srt[k][j];
				}
				srt[k][j + 1] = v;
			}
		}
		int p50 = (ns - 1) / 2, p99 = (int)((ns * 99 + 99) / 100) - 1;
		printf("umtltest: CA steady state (%d frames after %d warm-up): frame avg %.3f ms p50 %.3f p99 %.3f max %.3f; "
		    "CA calls avg %.3f ms p50 %.3f p99 %.3f; readback+wait avg %.3f ms\n", ns, w, s2[0] / (double)ns / 1e6,
		    srt[0][p50] / 1e6, srt[0][p99] / 1e6, srt[0][ns - 1] / 1e6, s2[1] / (double)ns / 1e6, srt[1][p50] / 1e6,
		    srt[1][p99] / 1e6, (s2[0] - s2[1]) / (double)ns / 1e6);
	}
	if (ppm && frames) {
		FILE *fp = fopen(ppm, "wb");
		if (fp) {
			static uint8_t rgb[256 * 256 * 3];
			for (uint32_t i = 0; i < 256 * 256; i++) {
				rgb[3 * i] = bp[4 * i + 2];
				rgb[3 * i + 1] = bp[4 * i + 1];
				rgb[3 * i + 2] = bp[4 * i];
			}
			fprintf(fp, "P6\n256 256\n255\n");
			fwrite(rgb, 1, sizeof(rgb), fp);
			fclose(fp);
			printf("umtltest: wrote %s (row 0 = layer %s)\n", ppm, flipped ? "bottom" : "top");
		}
	}
	int ok = frames > 0 && checked > 0 && !bad;
	/* P-MTL ca-ios: the process's IOSurface write-backs (bundles with the ticket wait): a timed-out or failed one
	   fails the run even if the pixels happen to be right */
	SEL wsel = sel_registerName("_umtlWriteBackStats:");
	if (class_respondsToSelector(object_getClass(dev), wsel)) {
		uint64_t wb[6] = { 0 };
		((BOOL(*)(id, SEL, uint64_t *))objc_msgSend)(dev, wsel, wb);
		printf("umtltest: write-backs: claims %llu, waits that waited %llu, timeouts %llu, untracked %llu, longest "
		    "wait %.3f ms, failed syncs %llu\n", (unsigned long long)wb[0], (unsigned long long)wb[1],
		    (unsigned long long)wb[2], (unsigned long long)wb[3], wb[4] / 1e6, (unsigned long long)wb[5]);
		ok = ok && !wb[2] && !wb[5];
	} else {
		printf("umtltest: write-backs: no stats SPI (a bundle without the ticket wait)\n");
	}
	printf("umtltest: M4 %s\n", ok ? "PASS" : "FAIL");
	fflush(stdout);
	return ok ? 0 : 1;
}

/* ---- M5: a window whose content is a CAMetalLayer (or an MTKView), shown by WindowServer. Per frame: nextDrawable,
   one render pass into the drawable's texture (an animated clear colour + the M3 triangle), presentDrawable,
   commit; no waits (CA's drawable pool throttles, as in an application). Prints how CA allocated the drawables
   (IOSurface name, size, whether our IOSurfaceMemoryRegion tag reached the surface), the steady-state frame
   interval, the copies per frame, and checks the last presented drawable's pixels in its IOSurface. */
struct um_rusage {
	struct { long s; int us; } ut, st;
	long rest[14];
};
int getrusage(int, struct um_rusage *);

static double
cpu_s(void)
{
	struct um_rusage ru;
	memset(&ru, 0, sizeof(ru));
	getrusage(0, &ru);
	return ru.ut.s + ru.ut.us / 1e6 + ru.st.s + ru.st.us / 1e6;
}

static void
cf_print(const char *tag, const void *v)
{
	char s[160] = "(none)";
	if (v && CFGetTypeID(v) == CFStringGetTypeID()) {
		CFStringGetCString(v, s, sizeof(s), kCFStringEncodingUTF8);
	} else if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
		long long n = 0;
		CFNumberGetValue(v, kCFNumberSInt64Type, &n);
		snprintf(s, sizeof(s), "%lld", n);
	} else if (v) {
		snprintf(s, sizeof(s), "(a CF object, type %lu)", (unsigned long)CFGetTypeID(v));
	}
	printf("umtltest: win: %s %s\n", tag, s);
}

static double
tri_wave(int f, int period)
{
	int p = f % period;
	return p < period / 2 ? (double)p / (period / 2) : (double)(period - p) / (period / 2);
}

static void
pump_events(id app, id distant_past, id mode)
{
	for (int i = 0; i < 64; i++) {
		id ev = ((id (*)(id, SEL, uint64_t, id, id, BOOL))objc_msgSend)(app,
		    sel_registerName("nextEventMatchingMask:untilDate:inMode:dequeue:"), ~0ULL, distant_past, mode, 1);
		if (!ev) {
			break;
		}
		msg_id(app, "sendEvent:", ev);
	}
}

static int
cmd_win(int frames, int mtk, uint32_t W, uint32_t H, int hold_s)
{
	void *ak = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_NOW);
	void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
	void *iosh = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW);
	void *mk = mtk ? dlopen("/System/Library/Frameworks/MetalKit.framework/MetalKit", RTLD_NOW) : NULL;
	id dev = find_ours();
	if (!ak || !qc || !iosh || (mtk && !mk) || !dev) {
		printf("umtltest: M5 win FAIL: AppKit %p QuartzCore %p IOSurface %p MetalKit %p device %p\n", ak, qc, iosh,
		    mk, (void *)dev);
		return 1;
	}
	const void *(*s_copy)(void *, CFStringRef) = sym(iosh, "IOSurfaceCopyValue");
	uint32_t (*s_id)(void *) = sym(iosh, "IOSurfaceGetID");
	size_t (*s_bpr)(void *) = sym(iosh, "IOSurfaceGetBytesPerRow"), (*s_size)(void *) = sym(iosh, "IOSurfaceGetAllocSize");
	int (*s_lock)(void *, uint32_t, uint32_t *) = sym(iosh, "IOSurfaceLock");
	int (*s_unlock)(void *, uint32_t, uint32_t *) = sym(iosh, "IOSurfaceUnlock");
	void *(*s_base)(void *) = sym(iosh, "IOSurfaceGetBaseAddress");
	if (!s_copy || !s_id || !s_bpr || !s_size || !s_lock || !s_unlock || !s_base) {
		return 1;
	}
	/* the M3 pipeline (SkyLight's SimpleColor shaders) */
	id err = nil;
	id lib = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, sel_registerName("newLibraryWithFile:error:"),
	    cfstr(SKYLIGHT_LIB), &err);
	id vf = lib ? msg_id(lib, "newFunctionWithName:", cfstr("SimpleColorVertex")) : nil;
	id ff = lib ? msg_id(lib, "newFunctionWithName:", cfstr("SimpleColorFragment")) : nil;
	id pd = msg(msg((id)objc_getClass("MTLRenderPipelineDescriptor"), "alloc"), "init");
	msg_id(pd, "setVertexFunction:", vf);
	msg_id(pd, "setFragmentFunction:", ff);
	msg_set_u64(idx(msg(pd, "colorAttachments"), 0), "setPixelFormat:", 80);
	id vd = msg((id)objc_getClass("MTLVertexDescriptor"), "vertexDescriptor");
	id a0 = idx(msg(vd, "attributes"), 0), a1 = idx(msg(vd, "attributes"), 1), l0 = idx(msg(vd, "layouts"), 0);
	msg_set_u64(a0, "setFormat:", 31);
	msg_set_u64(a0, "setOffset:", 0);
	msg_set_u64(a0, "setBufferIndex:", 0);
	msg_set_u64(a1, "setFormat:", 29);
	msg_set_u64(a1, "setOffset:", 16);
	msg_set_u64(a1, "setBufferIndex:", 0);
	msg_set_u64(l0, "setStride:", 32);
	msg_id(pd, "setVertexDescriptor:", vd);
	id pso = vf && ff ? ((id (*)(id, SEL, id, id *))objc_msgSend)(dev,
	    sel_registerName("newRenderPipelineStateWithDescriptor:error:"), pd, &err) : nil;
	id (*newbuf)(id, SEL, uint64_t, uint64_t) = (void *)objc_msgSend;
	id vb = newbuf(dev, sel_registerName("newBufferWithLength:options:"), 3 * 32, 0);
	id q = msg(dev, "newCommandQueue");
	if (!pso || !vb || !q) {
		print_error("M5 win FAIL: pipeline", err);
		return 1;
	}
	static const float verts[3][8] = {
		{ 1, 0, 0, 1, -0.5f, -0.5f, 0, 0 }, { 0, 1, 0, 1, 0.5f, -0.5f, 0, 0 }, { 0, 0, 1, 1, 0.0f, 0.5f, 0, 0 },
	};
	memcpy(msg(vb, "contents"), verts, sizeof(verts));
	/* the application and its window */
	id app = msg((id)objc_getClass("NSApplication"), "sharedApplication");
	((BOOL (*)(id, SEL, long))objc_msgSend)(app, sel_registerName("setActivationPolicy:"), 0);   /* Regular */
	msg(app, "finishLaunching");
	CGRect frame = { { 160, 160 }, { W, H } }, bounds = { { 0, 0 }, { W, H } };
	id win = ((id (*)(id, SEL, CGRect, uint64_t, uint64_t, BOOL))objc_msgSend)(msg((id)objc_getClass("NSWindow"),
	    "alloc"), sel_registerName("initWithContentRect:styleMask:backing:defer:"), frame, 7, 2, 0);
	msg_id(win, "setTitle:", cfstr(mtk ? "umtltest MTKView" : "umtltest CAMetalLayer"));
	double scale = ((double (*)(id, SEL))objc_msgSend)(win, sel_registerName("backingScaleFactor"));
	if (scale < 1) {
		scale = 1;
	}
	id view, layer;
	if (mtk) {
		view = ((id (*)(id, SEL, CGRect, id))objc_msgSend)(msg((id)objc_getClass("MTKView"), "alloc"),
		    sel_registerName("initWithFrame:device:"), bounds, dev);
		((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setPaused:"), 1);
		((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setEnableSetNeedsDisplay:"), 0);
		msg_set_u64(view, "setColorPixelFormat:", 80);
		msg_id(win, "setContentView:", view);
		layer = msg(view, "layer");
	} else {
		view = ((id (*)(id, SEL, CGRect))objc_msgSend)(msg((id)objc_getClass("NSView"), "alloc"),
		    sel_registerName("initWithFrame:"), bounds);
		layer = msg((id)objc_getClass("CAMetalLayer"), "layer");
		msg_id(layer, "setDevice:", dev);
		msg_set_u64(layer, "setPixelFormat:", 80);
		((void (*)(id, SEL, CGSize))objc_msgSend)(layer, sel_registerName("setDrawableSize:"),
		    (CGSize){ W * scale, H * scale });
		msg_id(view, "setLayer:", layer);   /* layer-hosting: the view's content is this layer */
		((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setWantsLayer:"), 1);
		msg_id(win, "setContentView:", view);
	}
	/* tag the drawables for the gpu agent's GPU-window IOSurface region, if CAMetalLayer takes extra surface
	   properties (SPI setDrawableProperties:; whether CA merges them into its IOSurfaceCreate is what we check) */
	int tag = !getenv("UMTL_NO_TAG");
	SEL sdp = sel_registerName("setDrawableProperties:");
	int has_dp = layer && class_respondsToSelector(object_getClass(layer), sdp);
	printf("umtltest: win: layer %s, device %s, scale %.1f, drawable %ux%u, setDrawableProperties: %s\n",
	    layer ? object_getClassName(layer) : "nil", object_getClassName(msg(layer, "device")), scale,
	    (unsigned)(W * scale), (unsigned)(H * scale), has_dp ? "yes" : "no");
	if (has_dp && tag) {
		const void *k[1] = { cfstr("IOSurfaceMemoryRegion") }, *v[1] = { cfstr("UMGPUWindow") };
		CFDictionaryRef d = CFDictionaryCreate(kCFAllocatorDefault, k, v, 1, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		msg_id(layer, "setDrawableProperties:", (id)d);
	}
	msg_id(win, "makeKeyAndOrderFront:", nil);
	((void (*)(id, SEL, BOOL))objc_msgSend)(app, sel_registerName("activateIgnoringOtherApps:"), 1);
	id past = msg((id)objc_getClass("NSDate"), "distantPast");
	id mode = cfstr("kCFRunLoopDefaultMode");
	pump_events(app, past, mode);
	SEL gsel = sel_registerName("_umtlGuestStats:hostStats:");
	BOOL (*stats)(id, SEL, struct umtl_gstats *, struct umtl_stats *) = (void *)objc_msgSend;
	struct umtl_gstats g0, g1;
	struct umtl_stats h0, h1;
	enum { WIN_MAXF = 4096 };
	static uint64_t fi[WIN_MAXF], fn[WIN_MAXF];   /* frame start interval; time in nextDrawable */
	if (frames > WIN_MAXF) {
		frames = WIN_MAXF;
	}
	int warm = frames > 20 ? 10 : frames / 2, nils = 0;
	uint64_t prev = 0, tw0 = 0;
	double c0 = 0;
	id last_cb = nil;
	void *last_surf = NULL;
	MTLClearColor last_c = { 0, 0, 0, 1 };
	for (int f = 0; f < frames; f++) {
		void *pool = objc_autoreleasePoolPush();
		pump_events(app, past, mode);
		if (f == warm) {
			memset(&g0, 0, sizeof(g0));
			memset(&h0, 0, sizeof(h0));
			stats(dev, gsel, &g0, &h0);
			tw0 = now_ns();
			c0 = cpu_s();
		}
		uint64_t fs = now_ns();
		fi[f] = prev ? fs - prev : 0;
		prev = fs;
		id d = mtk ? msg(view, "currentDrawable") : msg(layer, "nextDrawable");
		fn[f] = now_ns() - fs;
		if (!d) {
			nils++;
			objc_autoreleasePoolPop(pool);
			continue;
		}
		id tex = msg(d, "texture");
		void *surf = tex ? (void *)msg(tex, "iosurface") : NULL;
		if (f == 0) {
			printf("umtltest: win: drawable %s, texture %s %llux%llu usage %#llx, IOSurface %#x %zu bytes, %zu "
			    "bytes/row\n", object_getClassName(d), tex ? object_getClassName(tex) : "nil",
			    (unsigned long long)msg_u64(tex, "width"), (unsigned long long)msg_u64(tex, "height"),
			    (unsigned long long)msg_u64(tex, "usage"), surf ? s_id(surf) : 0, surf ? s_size(surf) : 0,
			    surf ? s_bpr(surf) : 0);
			if (surf) {
				cf_print("IOSurfaceName", s_copy(surf, (CFStringRef)cfstr("IOSurfaceName")));
				cf_print("IOSurfaceMemoryRegion", s_copy(surf, (CFStringRef)cfstr("IOSurfaceMemoryRegion")));
			}
			fflush(stdout);
		}
		MTLClearColor c = { 0.2 + 0.6 * tri_wave(f, 120), 0.3 * tri_wave(f + 40, 90), 0.8 - 0.6 * tri_wave(f, 150),
			1 };
		float tx = (float)(tri_wave(f, 100) - 0.5);
		float m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, tx, 0, 0, 1 };
		id rpd = pass(tex);
		set_clear(rpd, c);
		id cb = msg(q, "commandBuffer");
		id e = msg_id(cb, "renderCommandEncoderWithDescriptor:", rpd);
		msg_id(e, "setRenderPipelineState:", pso);
		((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(e, sel_registerName("setVertexBuffer:offset:atIndex:"),
		    vb, 0, 0);
		((void (*)(id, SEL, const void *, uint64_t, uint64_t))objc_msgSend)(e,
		    sel_registerName("setVertexBytes:length:atIndex:"), m, sizeof(m), 1);
		((void (*)(id, SEL, uint64_t, uint64_t, uint64_t))objc_msgSend)(e,
		    sel_registerName("drawPrimitives:vertexStart:vertexCount:"), 3, 0, 3);
		msg(e, "endEncoding");
		msg_id(cb, "presentDrawable:", d);
		msg(cb, "commit");
		msg(rpd, "release");
		if (mtk) {
			msg(view, "draw");   /* MTKView drops its currentDrawable here (no delegate: nothing else runs) */
		}
		if (last_cb) {
			msg(last_cb, "release");
		}
		last_cb = msg(cb, "retain");
		if (surf) {
			if (last_surf) {
				CFRelease(last_surf);
			}
			last_surf = (void *)CFRetain(surf);
			last_c = c;
		}
		objc_autoreleasePoolPop(pool);
	}
	if (last_cb) {
		msg(last_cb, "waitUntilCompleted");
	}
	uint64_t tw1 = now_ns();
	double c1 = cpu_s();
	memset(&g1, 0, sizeof(g1));
	memset(&h1, 0, sizeof(h1));
	int have = stats(dev, gsel, &g1, &h1);
	/* the last presented frame, in the drawable's own IOSurface memory (what WindowServer reads): a corner pixel is
	   the clear colour (the triangle spans the middle half) */
	int ok_px = -1;
	if (last_surf) {
		s_lock(last_surf, 1, NULL);
		const uint8_t *p = (const uint8_t *)s_base(last_surf) + 8 * s_bpr(last_surf) + 4 * 8;
		uint8_t want[4] = { unorm8(last_c.b), unorm8(last_c.g), unorm8(last_c.r), 255 };
		ok_px = near(p[0], want[0]) && near(p[1], want[1]) && near(p[2], want[2]) && p[3] == 255;
		printf("umtltest: win: last drawable px(8,8) BGRA %u,%u,%u,%u, want %u,%u,%u,%u -> %s\n", p[0], p[1], p[2], p[3],
		    want[0], want[1], want[2], want[3], ok_px ? "ok" : "WRONG");
		s_unlock(last_surf, 1, NULL);
	}
	int ns = frames - warm;
	if (ns > 0) {
		static uint64_t srt[WIN_MAXF];
		uint64_t sum = 0, nsum = 0;
		for (int i = 0; i < ns; i++) {
			srt[i] = fi[warm + i];
			sum += fi[warm + i];
			nsum += fn[warm + i];
		}
		for (int i = 1; i < ns; i++) {
			uint64_t v = srt[i];
			int j = i - 1;
			for (; j >= 0 && srt[j] > v; j--) {
				srt[j + 1] = srt[j];
			}
			srt[j + 1] = v;
		}
		int p50 = (ns - 1) / 2, p99 = (int)((ns * 99 + 99) / 100) - 1;
		double wall = (tw1 - tw0) / 1e9;
		printf("umtltest: win steady state (%d frames after %d warm-up, %ux%u): interval avg %.3f ms p50 %.3f p99 "
		    "%.3f max %.3f (%.1f fps); nextDrawable avg %.3f ms; app CPU %.3f s over %.3f s wall (%.0f%%)\n", ns, warm,
		    (unsigned)(W * scale), (unsigned)(H * scale), sum / (double)ns / 1e6, srt[p50] / 1e6, srt[p99] / 1e6,
		    srt[ns - 1] / 1e6, ns / (sum / 1e9), nsum / (double)ns / 1e6, c1 - c0, wall,
		    wall > 0 ? 100 * (c1 - c0) / wall : 0);
		if (have) {
			double m = ns;
			printf("umtltest: win per frame: presents %.2f, commits %.2f, draws %.2f, host GPU shadow copies %.1f bytes, "
			    "host CPU copies %.1f bytes, guest copies (driver memcpy + IOSurface sync) %.1f bytes, gpu busy %.3f ms\n",
			    (g1.presents - g0.presents) / m, (h1.commits - h0.commits) / m, (h1.draws - h0.draws) / m,
			    (h1.gpu_copy_bytes - h0.gpu_copy_bytes) / m, (h1.host_copy_bytes - h0.host_copy_bytes) / m,
			    (g1.cpu_copy_bytes - g0.cpu_copy_bytes) / m, (h1.gpu_busy_ns - h0.gpu_busy_ns) / m / 1e6);
		}
	}
	void (*swst)(uint64_t *) = (void (*)(uint64_t *))dlsym((void *)-2 /* RTLD_DEFAULT */, "um_surfwin_stats");
	if (swst) {
		uint64_t sw[7] = { 0 };
		swst(sw);
		printf("umtltest: win: surface steering: %llu slot(s) retargeted, nextDrawable wrapped %llu, %llu IOSurfaceCreate "
		    "calls (%llu in nextDrawable), %llu drawables tagged UMGPUWindow, %llu too small (< 1 MiB), %llu tagged "
		    "creates failed\n", (unsigned long long)sw[0], (unsigned long long)sw[6], (unsigned long long)sw[4],
		    (unsigned long long)sw[5], (unsigned long long)sw[1], (unsigned long long)sw[2], (unsigned long long)sw[3]);
	}
	printf("umtltest: win: %d nil drawables; holding the window %d s\n", nils, hold_s);
	fflush(stdout);
	for (int i = 0; i < hold_s * 10; i++) {
		pump_events(app, past, mode);
		usleep(100000);
	}
	int ok = frames > 0 && nils < frames && ok_px == 1;
	printf("umtltest: M5 win%s %s\n", mtk ? " (MTKView)" : "", ok ? "PASS" : "FAIL");
	fflush(stdout);
	return ok ? 0 : 1;
}

/* ---- bring-up: protocol methods our classes lack (no resolver involved), optionally only those a client
   references (a file of selector names, one per line, e.g. QuartzCore's selector references) */
static char **todo_sels;
static unsigned todo_n;

static int
todo_wanted(const char *s)
{
	if (!todo_sels) {
		return 1;
	}
	for (unsigned i = 0; i < todo_n; i++) {
		if (!strcmp(todo_sels[i], s)) {
			return 1;
		}
	}
	return 0;
}

static int
class_has(Class c, SEL sel)
{
	for (; c; c = class_getSuperclass(c)) {
		unsigned n = 0;
		Method *ms = class_copyMethodList(c, &n);
		for (unsigned i = 0; i < n; i++) {
			if (method_getName(ms[i]) == sel) {
				free(ms);
				return 1;
			}
		}
		free(ms);
	}
	return 0;
}

static unsigned
todo_proto(Class c, Protocol *p, int depth)
{
	unsigned missing = 0;
	if (!p || depth > 6 || !strcmp(protocol_getName(p), "NSObject")) {
		return 0;
	}
	for (int req = 1; req >= 0; req--) {
		unsigned n = 0;
		struct objc_method_description *md = protocol_copyMethodDescriptionList(p, req, 1, &n);
		for (unsigned i = 0; i < n; i++) {
			const char *sn = sel_getName(md[i].name);
			if (!class_has(c, md[i].name) && todo_wanted(sn)) {
				printf("umtltest: todo %s %s %c %s %s\n", class_getName(c), protocol_getName(p), req ? 'R' : 'O', sn,
				    md[i].types ? md[i].types : "?");
				missing++;
			}
		}
		free(md);
	}
	unsigned np = 0;
	Protocol **ps = protocol_copyProtocolList(p, &np);
	for (unsigned i = 0; i < np; i++) {
		missing += todo_proto(c, ps[i], depth + 1);
	}
	free(ps);
	return missing;
}

static int
cmd_todo(const char *selfile)
{
	if (selfile) {
		FILE *f = fopen(selfile, "r");
		static char line[512];
		unsigned cap = 0;
		while (f && fgets(line, sizeof(line), f)) {
			size_t l = strlen(line);
			while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) {
				line[--l] = 0;
			}
			if (!l) {
				continue;
			}
			if (todo_n == cap) {
				cap = cap ? cap * 2 : 1024;
				todo_sels = realloc(todo_sels, cap * sizeof(char *));
			}
			todo_sels[todo_n] = malloc(l + 1);
			memcpy(todo_sels[todo_n++], line, l + 1);
		}
		if (f) {
			fclose(f);
		}
		printf("umtltest: todo: %u client selectors from %s\n", todo_n, selfile);
	}
	find_ours();   /* loads the bundle */
	static const char *const map[][3] = {
		{ "UMMetalDevice", "MTLDevice", "MTLDeviceSPI" },
		{ "UMMetalCommandQueue", "MTLCommandQueue", "MTLCommandQueueSPI" },
		{ "UMMetalCommandBuffer", "MTLCommandBuffer", "MTLCommandBufferSPI" },
		{ "UMMetalRenderEncoder", "MTLRenderCommandEncoder", "MTLRenderCommandEncoderSPI" },
		{ "UMMetalBlitEncoder", "MTLBlitCommandEncoder", "MTLBlitCommandEncoderSPI" },
		{ "UMMetalTexture", "MTLTexture", "MTLTextureSPI" },
		{ "UMMetalBuffer", "MTLBuffer", "MTLBufferSPI" },
		{ "UMMetalLibrary", "MTLLibrary", "MTLLibrarySPI" },
		{ "UMMetalFunction", "MTLFunction", "MTLFunctionSPI" },
		{ "UMMetalRenderPipelineState", "MTLRenderPipelineState", "MTLRenderPipelineStateSPI" },
		{ "NSObject", "MTLSamplerState", "MTLSamplerStateSPI" },
		{ "NSObject", "MTLDepthStencilState", "MTLDepthStencilStateSPI" },
		{ "NSObject", "MTLComputeCommandEncoder", "MTLComputeCommandEncoderSPI" },
	};
	unsigned total = 0;
	for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
		Class c = objc_getClass(map[i][0]);
		for (int k = 1; k < 3 && c; k++) {
			Protocol *p = objc_getProtocol(map[i][k]);
			if (!p) {
				printf("umtltest: todo: no protocol %s\n", map[i][k]);
				continue;
			}
			total += todo_proto(c, p, 0);
		}
	}
	printf("umtltest: todo: %u methods missing\n", total);
	fflush(stdout);
	return 0;
}

/* ---- bring-up probe: what MTLFunctionConstantValues hands out (its SPI), to read an application's constants */
static void
describe(const char *tag, id o)
{
	char b[1024] = "(nil)";
	id d = o ? msg(o, "description") : nil;
	if (d) {
		CFStringGetCString((CFStringRef)d, b, sizeof(b), kCFStringEncodingUTF8);
	}
	printf("umtltest: fcv %s: %s %s\n", tag, o ? object_getClassName(o) : "-", b);
}

static int
cmd_fcv(void)
{
	find_ours();
	id v = msg(msg((id)objc_getClass("MTLFunctionConstantValues"), "alloc"), "init");
	BOOL t = 1;
	int32_t i3 = 7;
	float f = 2.5f;
	void (*setidx)(id, SEL, const void *, uint64_t, uint64_t) = (void *)objc_msgSend;
	void (*setname)(id, SEL, const void *, uint64_t, id) = (void *)objc_msgSend;
	setidx(v, sel_registerName("setConstantValue:type:atIndex:"), &t, 53, 0);     /* MTLDataTypeBool */
	setidx(v, sel_registerName("setConstantValue:type:atIndex:"), &i3, 29, 3);    /* MTLDataTypeInt */
	setname(v, sel_registerName("setConstantValue:type:withName:"), &f, 3, cfstr("fconst"));   /* Float */
	describe("values", v);
	id ia = msg(v, "newIndexedConstantArray"), na = msg(v, "newNamedConstantArray");
	describe("indexed", ia);
	describe("named", na);
	for (int k = 0; k < 2; k++) {
		id a = k ? na : ia;
		uint64_t n = a ? msg_u64(a, "count") : 0;
		for (uint64_t i = 0; i < n && i < 8; i++) {
			char tg[32];
			snprintf(tg, sizeof(tg), "%s[%llu]", k ? "named" : "indexed", (unsigned long long)i);
			describe(tg, idx(a, i));
		}
	}
	fflush(stdout);
	return 0;
}

/* M3b: an Apple MPS kernel from the guest's own MPSImage metallib (read in place), run through our compute encoder and
   checked on the CPU. clear_histogram_buffer stores a zero uint4 at buffer[thread_position_in_grid.x] (16 B per thread,
   read from its SPIR-V translation); three cases: uniform dispatchThreads, a buffer offset with a non-uniform last
   threadgroup, and dispatchThreadgroups. Everything outside the expected range must keep its 0xAB fill. */
#define MPSIMAGE_LIB "/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSImage.framework/Versions/A/Resources/default.metallib"

static int
compute_case(id q, id pso, id buf, uint64_t len, uint64_t off, int threads_mode, MTLSize n, MTLSize tg,
    uint64_t zlo, uint64_t zhi, const char *name)
{
	uint8_t *p = (uint8_t *)((void *(*)(id, SEL))objc_msgSend)(buf, sel_registerName("contents"));
	memset(p, 0xab, len);
	id cb = msg(q, "commandBuffer");
	id ce = msg(cb, "computeCommandEncoder");
	if (!cb || !ce) {
		printf("umtltest: M3b FAIL %s: commandBuffer %p computeCommandEncoder %p\n", name, (void *)cb, (void *)ce);
		return 1;
	}
	msg_id(ce, "setComputePipelineState:", pso);
	((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(ce, sel_registerName("setBuffer:offset:atIndex:"), buf,
	    off, 0);
	((void (*)(id, SEL, MTLSize, MTLSize))objc_msgSend)(ce,
	    sel_registerName(threads_mode ? "dispatchThreads:threadsPerThreadgroup:" :
					    "dispatchThreadgroups:threadsPerThreadgroup:"),
	    n, tg);
	msg(ce, "endEncoding");
	uint64_t t0 = now_ns();
	msg(cb, "commit");
	msg(cb, "waitUntilCompleted");
	uint64_t t1 = now_ns();
	uint64_t st = msg_u64(cb, "status");
	uint64_t bad = 0, first = len;
	for (uint64_t i = 0; i < len; i++) {
		uint8_t want = (i >= zlo && i < zhi) ? 0 : 0xab;
		if (p[i] != want) {
			if (first == len) {
				first = i;
			}
			bad++;
		}
	}
	printf("umtltest: compute %s: status %llu, zero [%llu,%llu) of %llu, %llu wrong bytes (first %lld), %.2f ms\n",
	    name, (unsigned long long)st, (unsigned long long)zlo, (unsigned long long)zhi, (unsigned long long)len,
	    (unsigned long long)bad, first == len ? -1LL : (long long)first, (t1 - t0) / 1e6);
	return bad != 0 || st != 4;
}

static int
cmd_compute(void)
{
	id dev = find_ours();
	if (!dev) {
		printf("umtltest: M3b FAIL: no UMMetalDevice\n");
		return 1;
	}
	id q = msg(dev, "newCommandQueue");
	id err = nil;
	uint64_t t0 = now_ns();
	id lib = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, sel_registerName("newLibraryWithFile:error:"),
	    cfstr(MPSIMAGE_LIB), &err);
	if (!q || !lib) {
		print_error("M3b FAIL: newLibraryWithFile", err);
		return 1;
	}
	id fn = msg_id(lib, "newFunctionWithName:", cfstr("clear_histogram_buffer"));
	if (!fn) {
		printf("umtltest: M3b FAIL: clear_histogram_buffer not found\n");
		return 1;
	}
	err = nil;
	id pso = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev,
	    sel_registerName("newComputePipelineStateWithFunction:error:"), fn, &err);
	uint64_t t1 = now_ns();
	if (!pso) {
		print_error("M3b FAIL: newComputePipelineStateWithFunction", err);
		return 1;
	}
	printf("umtltest: compute pso %s: function type %llu, max threads %llu, width %llu, %.2f ms\n",
	    object_getClassName(pso), (unsigned long long)msg_u64(fn, "functionType"),
	    (unsigned long long)msg_u64(pso, "maxTotalThreadsPerThreadgroup"),
	    (unsigned long long)msg_u64(pso, "threadExecutionWidth"), (t1 - t0) / 1e6);
	id (*newbuf)(id, SEL, uint64_t, uint64_t) = (void *)objc_msgSend;
	uint64_t len = 16384;
	id buf = newbuf(dev, sel_registerName("newBufferWithLength:options:"), len, 0);
	if (!buf) {
		printf("umtltest: M3b FAIL: newBufferWithLength\n");
		return 1;
	}
	int fails = 0;
	MTLSize n1 = { 256, 1, 1 }, tg1 = { 64, 1, 1 };
	fails += compute_case(q, pso, buf, len, 0, 1, n1, tg1, 0, 256 * 16, "uniform");
	MTLSize n2 = { 100, 1, 1 }, tg2 = { 32, 1, 1 };
	fails += compute_case(q, pso, buf, len, 512, 1, n2, tg2, 512, 512 + 100 * 16, "offset+nonuniform");
	MTLSize n3 = { 3, 1, 1 }, tg3 = { 128, 1, 1 };
	fails += compute_case(q, pso, buf, len, 4096, 0, n3, tg3, 4096, 4096 + 3 * 128 * 16, "threadgroups");
	printf("umtltest: M3b %s (%d of 3 cases failed)\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}

/* M3c (0.6): linked functions. RenderBox's own custom_effect_vertex/fragment pipeline (guest metallib, read in place)
   calls a visible function custom_fn; RenderBox links one of its visible effects under that name with
   MTLFunctionDescriptor.specializedName. Without the link the host refuses the pipeline; with it the pipeline must
   build. UMMETAL_REFUSED_PSO=nil makes a refused pipeline nil (no interim degrade), so nil means refused. */
#define RENDERBOX_LIB "/System/Library/PrivateFrameworks/RenderBox.framework/Versions/A/Resources/default.metallib"

static id
link_pso(id dev, id vf, id ff, id linked, id *err)
{
	id pd = msg(msg((id)objc_getClass("MTLRenderPipelineDescriptor"), "alloc"), "init");
	msg_id(pd, "setVertexFunction:", vf);
	msg_id(pd, "setFragmentFunction:", ff);
	msg_set_u64(idx(msg(pd, "colorAttachments"), 0), "setPixelFormat:", 80);   /* BGRA8Unorm */
	if (linked) {
		id lf = msg(msg((id)objc_getClass("MTLLinkedFunctions"), "alloc"), "init");
		const void *v[1] = { linked };
		msg_id(lf, "setFunctions:", (id)CFArrayCreate(kCFAllocatorDefault, v, 1, &kCFTypeArrayCallBacks));
		msg_id(pd, "setFragmentLinkedFunctions:", lf);
	}
	return ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, sel_registerName("newRenderPipelineStateWithDescriptor:error:"),
	    pd, err);
}

static int
cmd_link(void)
{
	setenv("UMMETAL_REFUSED_PSO", "nil", 1);
	id dev = find_ours();
	if (!dev) {
		printf("umtltest: M3c FAIL: no UMMetalDevice\n");
		return 1;
	}
	id err = nil;
	id lib = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, sel_registerName("newLibraryWithFile:error:"),
	    cfstr(RENDERBOX_LIB), &err);
	if (!lib) {
		print_error("M3c FAIL: newLibraryWithFile", err);
		return 1;
	}
	id vf = msg_id(lib, "newFunctionWithName:", cfstr("custom_effect_vertex"));
	id ff = msg_id(lib, "newFunctionWithName:", cfstr("custom_effect_fragment"));
	id fd = msg(msg((id)objc_getClass("MTLFunctionDescriptor"), "alloc"), "init");
	msg_id(fd, "setName:", cfstr("distanceGradient_v1"));
	msg_id(fd, "setSpecializedName:", cfstr("custom_fn"));
	err = nil;
	id cf = ((id (*)(id, SEL, id, id *))objc_msgSend)(lib, sel_registerName("newFunctionWithDescriptor:error:"), fd,
	    &err);
	if (!vf || !ff || !cf) {
		print_error("M3c FAIL: functions", err);
		return 1;
	}
	char nm[64] = "?";
	CFStringGetCString((CFStringRef)msg(cf, "name"), nm, sizeof(nm), kCFStringEncodingUTF8);
	printf("umtltest: link: visible function type %llu answers name %s\n",
	    (unsigned long long)msg_u64(cf, "functionType"), nm);
	err = nil;
	uint64_t t0 = now_ns();
	id without = link_pso(dev, vf, ff, nil, &err);
	uint64_t t1 = now_ns();
	print_error("link: without linked functions", err);
	err = nil;
	id with = link_pso(dev, vf, ff, cf, &err);
	uint64_t t2 = now_ns();
	if (!with) {
		print_error("link: with custom_fn", err);
	}
	int ok = !without && with && strcmp(nm, "custom_fn") == 0;
	printf("umtltest: link: without %s (%.2f ms), with %s (%.2f ms)\n", without ? "built" : "refused", (t1 - t0) / 1e6,
	    with ? "built" : "refused", (t2 - t1) / 1e6);
	printf("umtltest: M3c %s\n", ok ? "PASS" : "FAIL");
	return !ok;
}

/* M3d (0.7): a stitched kernel, built the way CoreImage builds its own (Metal's kernel-stitching classes over
   CoreImage's stitchable functions, read in place), run through our compute encoder and checked on the CPU:
   t_fill(gid) = return if _ci_early_out(gid, m); _ci_write_pixel(out, color, gid, 0). m (buffer 0 + 0, a float4x4)
   holds the size 48x20 in m[3].zw, color (buffer 0 + 64) is (0.25, 0.5, 0.75, 1). Over a 64x32 RGBA8 texture filled
   with 0x11, the 48x20 corner must hold the color and the rest its fill. */
#define CI_STITCHABLE_LIB "/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/ci_stdlib_stitchable.metallib"

static id
arr(const void **v, long n)
{
	return (id)CFArrayCreate(kCFAllocatorDefault, v, n, &kCFTypeArrayCallBacks);
}

static id
st_new(const char *cls)
{
	return msg(msg((id)objc_getClass(cls), "alloc"), "init");
}

static id
st_addr(uint64_t bind, uint64_t off, BOOL deref)
{
	return ((id (*)(id, SEL, uint64_t, uint64_t, BOOL))objc_msgSend)(
	    msg((id)objc_getClass("MTLFunctionStitchingInputBufferAddress"), "alloc"),
	    sel_registerName("initWithBindIndex:byteOffset:dereference:"), bind, off, deref);
}

static id
st_node(const char *fn, id args, id deps)
{
	return ((id (*)(id, SEL, id, id, id))objc_msgSend)(msg((id)objc_getClass("MTLFunctionStitchingFunctionNode"),
	    "alloc"), sel_registerName("initWithName:arguments:controlDependencies:"), cfstr(fn), args, deps);
}

static int
cmd_stitch(void)
{
	setenv("UMMETAL_STITCH", "1", 1);
	id dev = find_ours();
	if (!dev) {
		printf("umtltest: M3d FAIL: no UMMetalDevice\n");
		return 1;
	}
	id err = nil;
	id lib = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, sel_registerName("newLibraryWithFile:error:"),
	    cfstr(CI_STITCHABLE_LIB), &err);
	if (!lib) {
		print_error("M3d FAIL: newLibraryWithFile", err);
		return 1;
	}
	id fe = msg_id(lib, "newFunctionWithName:", cfstr("_ci_early_out"));
	id fw = msg_id(lib, "newFunctionWithName:", cfstr("_ci_write_pixel"));
	Class cer = objc_getClass("MTLFunctionStitchingEarlyReturnNode"), ctex = objc_getClass("MTLFunctionStitchingInputTexture");
	if (!fe || !fw || !cer || !ctex || !objc_getClass("MTLFunctionStitchingBuiltinThreadPositionInGrid")) {
		printf("umtltest: M3d FAIL: functions %p %p or stitching classes missing\n", (void *)fe, (void *)fw);
		return 1;
	}
	id tpig = st_new("MTLFunctionStitchingBuiltinThreadPositionInGrid");
	id out = ((id (*)(id, SEL, uint64_t))objc_msgSend)(msg((id)ctex, "alloc"), sel_registerName("initWithBindIndex:"), 0);
	const void *a0[2] = { tpig, st_addr(0, 0, 1) };
	id n0 = st_node("_ci_early_out", arr(a0, 2), arr(NULL, 0));
	id n1 = ((id (*)(id, SEL, id, id))objc_msgSend)(msg((id)cer, "alloc"),
	    sel_registerName("initWithCondition:controlDependencies:"), n0, arr(NULL, 0));
	const void *a2[4] = { out, st_addr(0, 64, 1), tpig, st_addr(0, 80, 1) }, *d2[1] = { n1 };
	id n2 = st_node("_ci_write_pixel", arr(a2, 4), arr(d2, 1));
	const void *nodes[3] = { n0, n1, n2 };
	id g = ((id (*)(id, SEL, id, id, id, id))objc_msgSend)(msg((id)objc_getClass("MTLFunctionStitchingGraph"), "alloc"),
	    sel_registerName("initWithFunctionName:nodes:outputNode:attributes:"), cfstr("t_fill"), arr(nodes, 3), n2,
	    arr(NULL, 0));
	id sd = st_new("MTLStitchedLibraryDescriptor");
	const void *fns[2] = { fe, fw }, *gs[1] = { g };
	msg_id(sd, "setFunctions:", arr(fns, 2));
	msg_id(sd, "setFunctionGraphs:", arr(gs, 1));
	uint64_t t0 = now_ns();
	err = nil;
	id sl = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, sel_registerName("newLibraryWithStitchedDescriptor:error:"),
	    sd, &err);
	if (!sl) {
		print_error("M3d FAIL: newLibraryWithStitchedDescriptor", err);
		return 1;
	}
	id fn = msg_id(sl, "newFunctionWithName:", cfstr("t_fill"));
	err = nil;
	id pso = fn ? ((id (*)(id, SEL, id, id *))objc_msgSend)(dev,
	    sel_registerName("newComputePipelineStateWithFunction:error:"), fn, &err) : nil;
	uint64_t t1 = now_ns();
	if (!pso) {
		print_error("M3d FAIL: stitched kernel pipeline", err);
		return 1;
	}
	printf("umtltest: stitch: t_fill function type %llu, pipeline %.2f ms\n",
	    (unsigned long long)msg_u64(fn, "functionType"), (t1 - t0) / 1e6);
	id (*newbuf)(id, SEL, uint64_t, uint64_t) = (void *)objc_msgSend;
	id buf = newbuf(dev, sel_registerName("newBufferWithLength:options:"), 256, 0);
	id (*newtex)(id, SEL, id) = (void *)objc_msgSend;
	id tex = newtex(dev, sel_registerName("newTextureWithDescriptor:"), tex_desc(70, 64, 32, 3, 0));
	id q = msg(dev, "newCommandQueue");
	if (!buf || !tex || !q) {
		printf("umtltest: M3d FAIL: buffer %p texture %p queue %p\n", (void *)buf, (void *)tex, (void *)q);
		return 1;
	}
	float *bp = (float *)((void *(*)(id, SEL))objc_msgSend)(buf, sel_registerName("contents"));
	memset(bp, 0, 256);
	bp[14] = 48.0f;    /* m[3].z */
	bp[15] = 20.0f;    /* m[3].w */
	bp[16] = 0.25f;
	bp[17] = 0.5f;
	bp[18] = 0.75f;
	bp[19] = 1.0f;
	static uint8_t img[64 * 32 * 4];
	memset(img, 0x11, sizeof(img));
	((void (*)(id, SEL, MTLRegion, uint64_t, const void *, uint64_t))objc_msgSend)(tex,
	    sel_registerName("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), (MTLRegion){ { 0, 0, 0 }, { 64, 32, 1 } },
	    0, img, 256);
	id cb = msg(q, "commandBuffer");
	id ce = msg(cb, "computeCommandEncoder");
	msg_id(ce, "setComputePipelineState:", pso);
	((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(ce, sel_registerName("setBuffer:offset:atIndex:"), buf, 0, 0);
	((void (*)(id, SEL, id, uint64_t))objc_msgSend)(ce, sel_registerName("setTexture:atIndex:"), tex, 0);
	((void (*)(id, SEL, MTLSize, MTLSize))objc_msgSend)(ce, sel_registerName("dispatchThreads:threadsPerThreadgroup:"),
	    (MTLSize){ 64, 32, 1 }, (MTLSize){ 16, 8, 1 });
	msg(ce, "endEncoding");
	uint64_t t2 = now_ns();
	msg(cb, "commit");
	msg(cb, "waitUntilCompleted");
	uint64_t t3 = now_ns();
	memset(img, 0, sizeof(img));
	((void (*)(id, SEL, void *, uint64_t, MTLRegion, uint64_t))objc_msgSend)(tex,
	    sel_registerName("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), img, 256,
	    (MTLRegion){ { 0, 0, 0 }, { 64, 32, 1 } }, 0);
	static const uint8_t in[4] = { 64, 128, 191, 255 };
	uint32_t bad = 0, first = ~0u;
	for (uint32_t y = 0; y < 32; y++) {
		for (uint32_t x = 0; x < 64; x++) {
			const uint8_t *p = img + 4 * (y * 64 + x);
			int inside = x < 48 && y < 20, wrong = 0;
			for (int c = 0; c < 4; c++) {
				int want = inside ? in[c] : 0x11;
				wrong |= p[c] < want - 1 || p[c] > want + 1;
			}
			if (wrong && first == ~0u) {
				first = y * 64 + x;
			}
			bad += (uint32_t)wrong;
		}
	}
	uint64_t st = msg_u64(cb, "status");
	printf("umtltest: stitch: dispatch status %llu, %u of 2048 pixels wrong (first %d: %02x%02x%02x%02x), %.2f ms\n",
	    (unsigned long long)st, bad, first == ~0u ? -1 : (int)first, first == ~0u ? 0 : img[4 * first],
	    first == ~0u ? 0 : img[4 * first + 1], first == ~0u ? 0 : img[4 * first + 2],
	    first == ~0u ? 0 : img[4 * first + 3], (t3 - t2) / 1e6);
	printf("umtltest: M3d %s\n", !bad && st == 4 ? "PASS" : "FAIL");
	return bad || st != 4;
}

static int
cmd_icon(const char *app, uint32_t n, const char *outp)
{
	void *ak = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_NOW);
	void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_NOW);
	void *(*push)(void) = (void *(*)(void))dlsym((void *)-2, "objc_autoreleasePoolPush");
	if (push) {
		push();
	}
	CGColorSpaceRef (*mkcs)(void) = cg ? (CGColorSpaceRef (*)(void))sym(cg, "CGColorSpaceCreateDeviceRGB") : NULL;
	CGContextRef (*mkctx)(void *, size_t, size_t, size_t, size_t, CGColorSpaceRef, uint32_t) =
	    cg ? (CGContextRef (*)(void *, size_t, size_t, size_t, size_t, CGColorSpaceRef, uint32_t))sym(cg,
	    "CGBitmapContextCreate") : NULL;
	void (*draw)(CGContextRef, CGRect, CGImageRef) = cg ? (void (*)(CGContextRef, CGRect, CGImageRef))sym(cg,
	    "CGContextDrawImage") : NULL;
	if (!ak || !mkcs || !mkctx || !draw || n < 8 || n > 1024) {
		printf("umtltest: icon FAIL: AppKit/CoreGraphics missing or bad size\n");
		return 1;
	}
	id ws = msg((id)objc_getClass("NSWorkspace"), "sharedWorkspace");
	id img = ws ? msg_id(ws, "iconForFile:", cfstr(app)) : nil;
	if (!img) {
		printf("umtltest: icon FAIL: no icon for %s\n", app);
		return 1;
	}
	CGSize sz = { n, n };
	((void (*)(id, SEL, CGSize))objc_msgSend)(img, sel_registerName("setSize:"), sz);
	CGRect pr = { { 0, 0 }, { n, n } };
	CGImageRef cgi = ((CGImageRef (*)(id, SEL, CGRect *, id, id))objc_msgSend)(img,
	    sel_registerName("CGImageForProposedRect:context:hints:"), &pr, nil, nil);
	uint8_t *px = calloc((size_t)n * n, 4);
	CGContextRef ctx = px && cgi ? mkctx(px, n, n, 8, (size_t)n * 4, mkcs(), 1 /* premultiplied last */) : NULL;
	if (!ctx) {
		printf("umtltest: icon FAIL: CGImage %p / context\n", (void *)cgi);
		return 1;
	}
	draw(ctx, pr, cgi);
	uint32_t cov = 0, x0 = n, y0 = n, x1 = 0, y1 = 0;
	uint64_t rs = 0, gs = 0, bs = 0;
	for (uint32_t y = 0; y < n; y++) {
		for (uint32_t x = 0; x < n; x++) {
			const uint8_t *p = &px[4 * (y * n + x)];
			if (p[3] > 8) {
				cov++;
				rs += p[0];
				gs += p[1];
				bs += p[2];
				x0 = x < x0 ? x : x0;
				y0 = y < y0 ? y : y0;
				x1 = x > x1 ? x : x1;
				y1 = y > y1 ? y : y1;
			}
		}
	}
	printf("umtltest: icon %s at %u: coverage %u of %u (%.1f%%), box (%u,%u)-(%u,%u), mean rgb %llu %llu %llu\n", app, n,
	    cov, n * n, 100.0 * cov / (n * n), x0, y0, x1, y1, cov ? (unsigned long long)(rs / cov) : 0ull,
	    cov ? (unsigned long long)(gs / cov) : 0ull, cov ? (unsigned long long)(bs / cov) : 0ull);
	if (outp) {
		int fd = open(outp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			write(fd, px, (size_t)n * n * 4);
			close(fd);
		}
	}
	return 0;
}

/* ---- M3e: CoreImage on our device against CoreImage's software renderer (the reference; no GPU needed) */
static int
ci_case_out(id gctx, id cctx, id out, const char *name, int (*fmt), CGColorSpaceRef cs, uint32_t w, uint32_t h)
{
	if (!out) {
		printf("umtltest: ci %s: no output image\n", name);
		return 1;
	}
	uint8_t *g = calloc((size_t)w * h, 4), *c = calloc((size_t)w * h, 4);
	if (!g || !c) {
		return 1;
	}
	CGRect r = { { 0, 0 }, { w, h } };
	void (*render)(id, SEL, id, void *, long, CGRect, int, CGColorSpaceRef) = (void *)objc_msgSend;
	SEL rs = sel_registerName("render:toBitmap:rowBytes:bounds:format:colorSpace:");
	uint64_t t0 = now_ns();
	render(gctx, rs, out, g, (long)w * 4, r, *fmt, cs);
	uint64_t t1 = now_ns();
	render(cctx, rs, out, c, (long)w * 4, r, *fmt, cs);
	uint32_t maxd = 0, nbad = 0, gcov = 0, ccov = 0, first = ~0u;
	for (uint32_t i = 0; i < w * h; i++) {
		gcov += g[4 * i + 3] > 8;
		ccov += c[4 * i + 3] > 8;
		for (int k = 0; k < 4; k++) {
			uint32_t d = g[4 * i + k] > c[4 * i + k] ? g[4 * i + k] - c[4 * i + k] : c[4 * i + k] - g[4 * i + k];
			if (d > maxd) {
				maxd = d;
			}
			if (d > 6) {
				nbad++;
				if (first == ~0u) {
					first = i;
				}
				break;
			}
		}
	}
	int fail = nbad > w * h / 100;
	printf("umtltest: ci %s: %ux%u, %u pixels differ by more than 6 (max %u), coverage GPU %u CPU %u, GPU %.2f ms%s\n",
	    name, w, h, nbad, maxd, gcov, ccov, (t1 - t0) / 1e6, fail ? " FAIL" : "");
	if (first != ~0u) {
		printf("umtltest: ci %s: first at (%u,%u): GPU %02x%02x%02x%02x CPU %02x%02x%02x%02x\n", name, first % w,
		    first / w, g[4 * first], g[4 * first + 1], g[4 * first + 2], g[4 * first + 3], c[4 * first],
		    c[4 * first + 1], c[4 * first + 2], c[4 * first + 3]);
	}
	free(g);
	free(c);
	return fail;
}

static int
ci_case(id gctx, id cctx, id img, id filter, const char *name, int (*fmt), CGColorSpaceRef cs, uint32_t w, uint32_t h)
{
	(void)img;
	return ci_case_out(gctx, cctx, msg(filter, "outputImage"), name, fmt, cs, w, h);
}

unsigned int alarm(unsigned int);
#define UM_SIGALRM 14

static void
on_alarm(int sig, siginfo_t *si, void *uc)
{
	(void)sig;
	(void)si;
	(void)uc;
	printf("umtltest: FAIL: no return within 120 s (alarm)\n");
	fflush(stdout);
	_exit(3);
}

/* cikl: Core Image kernels from source (CIKL, as ImageKit's _clampImageAlphaTo01 makes): Core Image turns them
   into Metal source and calls -newLibraryWithSource:, so they test the runtime source path end to end, including the
   argument reflection Core Image reads back (CIKernelReflection) */
static int
ci_kl(id gctx, id cctx, id img, const char *name, const char *src, id arg2, int (*fmt), CGColorSpaceRef cs, uint32_t w,
    uint32_t h)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction_ = on_alarm;
	sa.sa_flags = SA_SIGINFO;
	sigaction(UM_SIGALRM, &sa, NULL);
	alarm(120);
	uint64_t t0 = now_ns();
	id k = msg_id((id)objc_getClass("CIColorKernel"), "kernelWithString:", cfstr(src));
	uint64_t t1 = now_ns();
	alarm(0);
	printf("umtltest: cikl %s: kernelWithString -> %s in %.1f ms\n", name, k ? object_getClassName(k) : "nil",
	    (t1 - t0) / 1e6);
	if (!k) {
		return 1;
	}
	const void *a[2] = { img, arg2 };
	id args = arr(a, arg2 ? 2 : 1);
	CGRect ext = { { 0, 0 }, { w, h } };
	id out = ((id (*)(id, SEL, CGRect, id))objc_msgSend)(k, sel_registerName("applyWithExtent:arguments:"), ext, args);
	return ci_case_out(gctx, cctx, out, name, fmt, cs, w, h);
}

static int
cmd_ci(int kl)
{
	id dev = find_ours();
	void *ci = dlopen("/System/Library/Frameworks/CoreImage.framework/CoreImage", RTLD_NOW);
	void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_NOW);
	void *pool = NULL;
	void *(*push)(void) = (void *(*)(void))dlsym((void *)-2, "objc_autoreleasePoolPush");
	if (push) {
		pool = push();
	}
	int *fmt = ci ? sym(ci, "kCIFormatRGBA8") : NULL;
	const CFStringRef *soft = ci ? sym(ci, "kCIContextUseSoftwareRenderer") : NULL;
	CGColorSpaceRef (*mkcs)(void) = cg ? (CGColorSpaceRef (*)(void))sym(cg, "CGColorSpaceCreateDeviceRGB") : NULL;
	CFDataRef (*mkdata)(CFAllocatorRef, const uint8_t *, CFIndex) =
	    (CFDataRef (*)(CFAllocatorRef, const uint8_t *, CFIndex))dlsym((void *)-2, "CFDataCreate");
	const void *const *yes = dlsym((void *)-2, "kCFBooleanTrue");
	if (!dev || !fmt || !soft || !mkcs || !mkdata || !yes) {
		printf("umtltest: M3e FAIL: device %p or CoreImage/CoreGraphics symbols missing\n", (void *)dev);
		return 1;
	}
	CGColorSpaceRef cs = mkcs();
	enum { W = 128, H = 128 };
	static uint8_t px[W * H * 4];
	for (uint32_t y = 0; y < H; y++) {
		for (uint32_t x = 0; x < W; x++) {
			uint8_t *p = &px[4 * (y * W + x)];
			int disc = (x - 40) * (x - 40) + (y - 80) * (y - 80) < 24 * 24;
			p[0] = disc ? 250 : (uint8_t)(x * 2);
			p[1] = disc ? 30 : (uint8_t)(y * 2);
			p[2] = ((x / 16 + y / 16) & 1) ? 200 : 40;
			p[3] = 255;
		}
	}
	id data = (id)mkdata(kCFAllocatorDefault, px, sizeof(px));
	CGSize sz = { W, H };
	id img = ((id (*)(id, SEL, id, size_t, CGSize, int, CGColorSpaceRef))objc_msgSend)((id)objc_getClass("CIImage"),
	    sel_registerName("imageWithBitmapData:bytesPerRow:size:format:colorSpace:"), data, (size_t)W * 4, sz, *fmt, cs);
	id gctx = msg_id((id)objc_getClass("CIContext"), "contextWithMTLDevice:", dev);
	const void *k[1] = { *soft }, *v[1] = { *yes };
	id opts = (id)CFDictionaryCreate(kCFAllocatorDefault, k, v, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	id cctx = msg_id((id)objc_getClass("CIContext"), "contextWithOptions:", opts);
	if (!img || !gctx || !cctx) {
		printf("umtltest: M3e FAIL: image %p, contexts %p %p\n", (void *)img, (void *)gctx, (void *)cctx);
		return 1;
	}
	void (*setv)(id, SEL, id, id) = (void *)objc_msgSend;
	SEL sv = sel_registerName("setValue:forKey:");
	int fails = 0;
	if (kl) {
		double half = 0.5;
		fails += ci_kl(gctx, cctx, img, "clamp", "kernel vec4 um_clamp01(__sample s) { return clamp(s, 0.0, 1.0); }",
		    nil, fmt, cs, W, H);
		fails += ci_kl(gctx, cctx, img, "swap+scale",
		    "kernel vec4 um_swap_scale(__sample s, float k) { return vec4(s.b * k, s.g, s.r, s.a); }",
		    (id)CFNumberCreate(kCFAllocatorDefault, 6, &half), fmt, cs, W, H);
		printf("umtltest: cikl %s (%d of 2 cases failed)\n", fails ? "FAIL" : "PASS", fails);
		return fails != 0;
	}
	static const double scales[2] = { 0.5, 0.25 };
	for (int i = 0; i < 2; i++) {
		id f = msg_id((id)objc_getClass("CIFilter"), "filterWithName:", cfstr("CILanczosScaleTransform"));
		double one = 1.0;
		setv(f, sv, img, cfstr("inputImage"));
		setv(f, sv, (id)CFNumberCreate(kCFAllocatorDefault, 6 /* kCFNumberFloat64Type */, &scales[i]),
		    cfstr("inputScale"));
		setv(f, sv, (id)CFNumberCreate(kCFAllocatorDefault, 6, &one), cfstr("inputAspectRatio"));
		uint32_t n = (uint32_t)(W * scales[i]);
		fails += ci_case(gctx, cctx, img, f, i ? "lanczos 0.25" : "lanczos 0.5", fmt, cs, n, n);
	}
	/* affine: rotate 20 degrees and scale 0.7 about the origin (CGAffineTransform a b c d tx ty in an NSValue) */
	id f = msg_id((id)objc_getClass("CIFilter"), "filterWithName:", cfstr("CIAffineTransform"));
	struct { double a, b, c, d, tx, ty; } t = { 0.7 * 0.9396926, 0.7 * 0.3420201, -0.7 * 0.3420201, 0.7 * 0.9396926,
		40, 0 };
	id val = ((id (*)(id, SEL, const void *, const char *))objc_msgSend)((id)objc_getClass("NSValue"),
	    sel_registerName("valueWithBytes:objCType:"), &t, "{CGAffineTransform=dddddd}");
	setv(f, sv, img, cfstr("inputImage"));
	setv(f, sv, val, cfstr("inputTransform"));
	fails += ci_case(gctx, cctx, img, f, "affine rotate 20 scale 0.7", fmt, cs, 128, 128);
	(void)pool;
	printf("umtltest: M3e %s (%d of 3 cases failed)\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}

/* `umtltest pixfmts LO HI`: Metal.framework's own name for each MTLPixelFormat value LO..HI, from its exported
   MTLPixelFormatGetName (it returns the first field of MTLPixelFormatGetInfoForDevice(nil, value): a name pointer,
   a C string or a CFString). Prints "try V" before each lookup, so a caller can restart after V if Metal asserts on
   it, then "pixfmt V NAME" for named values. This is how the wire's format table is checked against the platform
   (no SDK headers on the host). */
static int
cmd_pixfmts(uint64_t lo, uint64_t hi)
{
	const void *(*getname)(uint64_t) = (const void *(*)(uint64_t))dlsym((void *)-2, "MTLPixelFormatGetName");
	if (!getname) {
		printf("umtltest: pixfmts: MTLPixelFormatGetName not found\n");
		return 1;
	}
	for (uint64_t v = lo; v <= hi; v++) {
		printf("try %llu\n", (unsigned long long)v);
		fflush(stdout);
		const char *p = getname(v);
		char nm[128] = "";
		if (p && strncmp(p, "MTLPixelFormat", 14) == 0) {
			snprintf(nm, sizeof(nm), "%s", p);
		} else if (p) {
			CFStringGetCString((CFStringRef)p, nm, sizeof(nm), kCFStringEncodingUTF8);
		}
		if (nm[0] && (strcmp(nm, "MTLPixelFormatInvalid") || v == 0)) {
			printf("pixfmt %llu %s\n", (unsigned long long)v, nm);
		}
	}
	printf("umtltest: pixfmts: done %llu..%llu\n", (unsigned long long)lo, (unsigned long long)hi);
	return 0;
}

/* Pixel formats: for each colour format of the bundle's table, bytes -> private 16x8 texture -> bytes (two host GPU
   copies, compared bit for bit), and for a few integer / snorm ones a render-pass clear read back. */
static int
fmt_clear(id dev, id q, uint64_t fmt, MTLClearColor cc, const void *want, uint32_t bpp, int tol)
{
	id (*newtex)(id, SEL, id) = (void *)objc_msgSend;
	id (*newbuf)(id, SEL, uint64_t, uint64_t) = (void *)objc_msgSend;
	id tex = newtex(dev, sel_registerName("newTextureWithDescriptor:"), tex_desc(fmt, 16, 8, 5, 2));
	id buf = newbuf(dev, sel_registerName("newBufferWithLength:options:"), 16 * 8 * bpp, 0);
	if (!tex || !buf) {
		printf("umtltest: fmts: clear %llu: no texture or buffer\n", (unsigned long long)fmt);
		return 1;
	}
	id rpd = pass(tex);
	set_clear(rpd, cc);
	id cb = msg(q, "commandBuffer");
	msg(msg_id(cb, "renderCommandEncoderWithDescriptor:", rpd), "endEncoding");
	id bl = msg(cb, "blitCommandEncoder");
	((void (*)(id, SEL, id, uint64_t, uint64_t, MTLOrigin, MTLSize, id, uint64_t, uint64_t, uint64_t))objc_msgSend)(
	    bl, sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:"
	    "destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"), tex, 0, 0, (MTLOrigin){ 0, 0, 0 },
	    (MTLSize){ 16, 8, 1 }, buf, 0, 16 * bpp, 16 * 8 * bpp);
	msg(bl, "endEncoding");
	msg(cb, "commit");
	msg(cb, "waitUntilCompleted");
	uint64_t st = msg_u64(cb, "status");
	const uint8_t *p = (const uint8_t *)msg(buf, "contents");
	uint32_t bad = 0;
	for (uint32_t i = 0; i < 16 * 8; i++) {
		if (tol == 0) {                   /* integer formats: exact bytes */
			bad += memcmp(p + i * bpp, want, bpp) != 0;
			continue;
		}
		for (uint32_t b = 0; b + 1 < bpp; b += 2) {   /* 16-bit snorm lanes, within tol */
			int16_t g, w;
			memcpy(&g, p + i * bpp + b, 2);
			memcpy(&w, (const uint8_t *)want + b, 2);
			bad += g - w > tol || w - g > tol;
		}
	}
	printf("umtltest: fmts: clear %llu: status %llu, %u of 128 pixels wrong (first ", (unsigned long long)fmt,
	    (unsigned long long)st, bad);
	for (uint32_t b = 0; b < bpp; b++) {
		printf("%02x", p[b]);
	}
	printf(")\n");
	msg(rpd, "release");
	return st != 4 || bad;
}

static int
cmd_fmts(void)
{
	static const struct { uint16_t mtl, bpp; const char *name; } F[] = {
		{ 10, 1, "R8Unorm" }, { 11, 1, "R8Unorm_sRGB" }, { 12, 1, "R8Snorm" }, { 13, 1, "R8Uint" },
		{ 14, 1, "R8Sint" }, { 20, 2, "R16Unorm" }, { 22, 2, "R16Snorm" }, { 23, 2, "R16Uint" },
		{ 24, 2, "R16Sint" }, { 25, 2, "R16Float" }, { 30, 2, "RG8Unorm" }, { 31, 2, "RG8Unorm_sRGB" },
		{ 32, 2, "RG8Snorm" }, { 33, 2, "RG8Uint" }, { 34, 2, "RG8Sint" }, { 53, 4, "R32Uint" },
		{ 54, 4, "R32Sint" }, { 55, 4, "R32Float" }, { 60, 4, "RG16Unorm" }, { 62, 4, "RG16Snorm" },
		{ 63, 4, "RG16Uint" }, { 64, 4, "RG16Sint" }, { 65, 4, "RG16Float" }, { 70, 4, "RGBA8Unorm" },
		{ 71, 4, "RGBA8Unorm_sRGB" }, { 72, 4, "RGBA8Snorm" }, { 73, 4, "RGBA8Uint" }, { 74, 4, "RGBA8Sint" },
		{ 80, 4, "BGRA8Unorm" }, { 81, 4, "BGRA8Unorm_sRGB" }, { 90, 4, "RGB10A2Unorm" }, { 91, 4, "RGB10A2Uint" },
		{ 92, 4, "RG11B10Float" }, { 93, 4, "RGB9E5Float" }, { 94, 4, "BGR10A2Unorm" }, { 103, 8, "RG32Uint" },
		{ 104, 8, "RG32Sint" }, { 105, 8, "RG32Float" }, { 110, 8, "RGBA16Unorm" }, { 112, 8, "RGBA16Snorm" },
		{ 113, 8, "RGBA16Uint" }, { 114, 8, "RGBA16Sint" }, { 115, 8, "RGBA16Float" }, { 123, 16, "RGBA32Uint" },
		{ 124, 16, "RGBA32Sint" }, { 125, 16, "RGBA32Float" },
	};
	id dev = find_ours();
	id q = dev ? msg(dev, "newCommandQueue") : nil;
	if (!q) {
		printf("umtltest: fmts FAIL: no UMMetalDevice or queue\n");
		return 1;
	}
	id (*newtex)(id, SEL, id) = (void *)objc_msgSend;
	id (*newbuf)(id, SEL, uint64_t, uint64_t) = (void *)objc_msgSend;
	unsigned nf = sizeof(F) / sizeof(F[0]), fail = 0, nref = 0;   /* nref: textures refused (nil) */
	for (unsigned k = 0; k < nf; k++) {
		void *pool = objc_autoreleasePoolPush();
		uint32_t bpp = F[k].bpp, n = 16 * 8 * bpp;
		/* RGB9E5 is not renderable: sampled + blit only (usage ShaderRead); the others as render targets too */
		id tex = newtex(dev, sel_registerName("newTextureWithDescriptor:"),
		    tex_desc(F[k].mtl, 16, 8, F[k].mtl == 93 ? 1 : 5, 2));
		id src = newbuf(dev, sel_registerName("newBufferWithLength:options:"), n, 0);
		id dst = newbuf(dev, sel_registerName("newBufferWithLength:options:"), n, 0);
		if (!tex || !src || !dst) {
			printf("umtltest: fmts: %u %s: refused (texture %p): the device lacks it, or a bug\n", F[k].mtl,
			    F[k].name, (void *)tex);
			nref += !tex;
			fail += !!tex;
			objc_autoreleasePoolPop(pool);
			continue;
		}
		uint8_t *sp = (uint8_t *)msg(src, "contents"), *dp = (uint8_t *)msg(dst, "contents");
		for (uint32_t i = 0; i < n; i++) {
			sp[i] = (uint8_t)(i * 7 + F[k].mtl * 13 + 1);
		}
		if (F[k].mtl == 25 || F[k].mtl == 55 || F[k].mtl == 65 || F[k].mtl == 105 || F[k].mtl == 115 ||
		    F[k].mtl == 125) {
			for (uint32_t i = 0; i < n; i++) {   /* floats: keep exponents finite (no NaN payloads to argue over) */
				if (((F[k].mtl == 25 || F[k].mtl == 65 || F[k].mtl == 115) && i % 2 == 1) ||
				    ((F[k].mtl == 55 || F[k].mtl == 105 || F[k].mtl == 125) && i % 4 == 3)) {
					sp[i] &= 0x3f;
				}
			}
		}
		memset(dp, 0, n);
		id cb = msg(q, "commandBuffer");
		id bl = msg(cb, "blitCommandEncoder");
		((void (*)(id, SEL, id, uint64_t, uint64_t, uint64_t, MTLSize, id, uint64_t, uint64_t, MTLOrigin))objc_msgSend)(
		    bl, sel_registerName("copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:"
		    "toTexture:destinationSlice:destinationLevel:destinationOrigin:"), src, 0, 16 * bpp, n,
		    (MTLSize){ 16, 8, 1 }, tex, 0, 0, (MTLOrigin){ 0, 0, 0 });
		((void (*)(id, SEL, id, uint64_t, uint64_t, MTLOrigin, MTLSize, id, uint64_t, uint64_t, uint64_t))objc_msgSend)(
		    bl, sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:"
		    "destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"), tex, 0, 0, (MTLOrigin){ 0, 0, 0 },
		    (MTLSize){ 16, 8, 1 }, dst, 0, 16 * bpp, n);
		msg(bl, "endEncoding");
		msg(cb, "commit");
		msg(cb, "waitUntilCompleted");
		uint64_t st = msg_u64(cb, "status");
		uint32_t diff = 0;
		for (uint32_t i = 0; i < n; i++) {
			diff += sp[i] != dp[i];
		}
		printf("umtltest: fmts: %u %s: status %llu, %u of %u bytes differ\n", F[k].mtl, F[k].name,
		    (unsigned long long)st, diff, n);
		fail += st != 4 || diff;
		objc_autoreleasePoolPop(pool);
	}
	unsigned cfail = 0;
	{
		const uint8_t rg8u[2] = { 3, 200 };
		cfail += fmt_clear(dev, q, 33, (MTLClearColor){ 3, 200, 0, 0 }, rg8u, 2, 0);
		const int16_t r16s[1] = { -5 };
		cfail += fmt_clear(dev, q, 24, (MTLClearColor){ -5, 0, 0, 0 }, r16s, 2, 0);
		const int16_t rgba16sn[4] = { -32767, 16384, 0, 32767 };   /* -1, 0.5, 0, 1 */
		cfail += fmt_clear(dev, q, 112, (MTLClearColor){ -1, 0.5, 0, 1 }, rgba16sn, 8, 1);
	}
	printf("umtltest: fmts %s (%u of %u formats failed the round trip, %u refused as missing on this GPU, %u of 3 "
	    "clears failed)\n", fail || cfail ? "FAIL" : "PASS", fail, nf, nref, cfail);
	return fail || cfail;
}

/* srclib: runtime Metal source through Apple's own compiler. "base" calls Metal's _MTLDevice implementation of
   -newLibraryWithSource:options:error: on our device directly (diagnostic: what Apple's path does with a UMMetal
   device, and what the resulting library holds); "dev" calls the device (the UMMetal answer). Either way the AIR
   library then goes through UMMetal's own loader (newLibraryWithData:), a compute pipeline and one dispatch whose
   output is checked. An alarm bounds a hung compiler. */
static const char um_src_kernel[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "kernel void um_src_double(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]])\n"
    "{\n"
    "\to[i] = i * 2u + 1u;\n"
    "}\n";

static void
on_objc_exc(id e)
{
	char n[256] = "?", r[512] = "?";
	id nm = e ? msg(e, "name") : nil, rs = e ? msg(e, "reason") : nil;
	if (nm) {
		CFStringGetCString((CFStringRef)nm, n, sizeof(n), kCFStringEncodingUTF8);
	}
	if (rs) {
		CFStringGetCString((CFStringRef)rs, r, sizeof(r), kCFStringEncodingUTF8);
	}
	printf("umtltest: srclib FAIL: Objective-C exception %s: %s\n", n, r);
	fflush(stdout);
}

/* bytes of an object that is either dispatch data or CFData; *keep receives what to release (a map) */
static const uint8_t *
srclib_bytes(id d, size_t *n, dispatch_data_t *keep)
{
	*n = 0;
	*keep = NULL;
	if (!d) {
		return NULL;
	}
	if (CFGetTypeID((CFTypeRef)d) == CFDataGetTypeID()) {
		*n = (size_t)CFDataGetLength((CFDataRef)d);
		return CFDataGetBytePtr((CFDataRef)d);
	}
	if (strstr(object_getClassName(d), "dispatch_data")) {
		const void *p = NULL;
		*keep = dispatch_data_create_map((dispatch_data_t)d, &p, n);
		return p;
	}
	return NULL;
}

static void
srclib_show(const char *what, id d)
{
	size_t n = 0;
	dispatch_data_t keep = NULL;
	const uint8_t *p = srclib_bytes(d, &n, &keep);
	printf("umtltest: srclib %s: %s, %zu bytes, magic %.4s\n", what, d ? object_getClassName(d) : "nil", n,
	    p && n >= 4 ? (const char *)p : "----");
	if (keep) {
		dispatch_release(keep);
	}
}

static int
cmd_srclib(const char *mode)
{
	int base = strcmp(mode, "base") == 0;
	id dev = find_ours();
	if (!dev) {
		printf("umtltest: srclib FAIL: no UMMetalDevice\n");
		return 1;
	}
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction_ = on_alarm;
	sa.sa_flags = SA_SIGINFO;
	sigaction(UM_SIGALRM, &sa, NULL);
	objc_setUncaughtExceptionHandler(on_objc_exc);
	id opts = msg(msg((id)objc_getClass("MTLCompileOptions"), "alloc"), "init");
	id src = cfstr(um_src_kernel), err = nil, lib = nil;
	SEL sel = sel_registerName("newLibraryWithSource:options:error:");
	alarm(120);
	uint64_t t0 = now_ns();
	if (base) {
		Method m = class_getInstanceMethod(objc_getClass("_MTLDevice"), sel);
		id (*imp)(id, SEL, id, id, id *) = m ? (id (*)(id, SEL, id, id, id *))method_getImplementation(m) : NULL;
		lib = imp ? imp(dev, sel, src, opts, &err) : nil;
	} else {
		lib = ((id (*)(id, SEL, id, id, id *))objc_msgSend)(dev, sel, src, opts, &err);
	}
	uint64_t t1 = now_ns();
	alarm(0);
	printf("umtltest: srclib %s: newLibraryWithSource -> %s in %.1f ms\n", mode, lib ? object_getClassName(lib) : "nil",
	    (t1 - t0) / 1e6);
	if (!lib) {
		print_error("srclib FAIL: newLibraryWithSource", err);
		return 1;
	}
	id names = msg(lib, "functionNames");
	printf("umtltest: srclib %s: %llu function name(s)\n", mode, (unsigned long long)(names ? msg_u64(names, "count") : 0));
	id air = lib;
	if (base) {
		/* what Apple's library holds, then its serialized form for our loader */
		Class lc = object_getClass(lib);
		id ldc = class_respondsToSelector(lc, sel_registerName("libraryDataContents")) ? msg(lib, "libraryDataContents") : nil;
		id bc = class_respondsToSelector(lc, sel_registerName("bitcodeData")) ? msg(lib, "bitcodeData") : nil;
		srclib_show("libraryDataContents", ldc);
		srclib_show("bitcodeData", bc);
		size_t n = 0;
		dispatch_data_t keep = NULL;
		const uint8_t *p = srclib_bytes(ldc, &n, &keep);
		if (!p || n < 4 || memcmp(p, "MTLB", 4) != 0) {
			printf("umtltest: srclib FAIL: Apple's library gave no metallib bytes\n");
			return 1;
		}
		FILE *f = fopen("/private/var/tmp/umsrc.metallib", "w");
		if (f) {
			fwrite(p, 1, n, f);
			fclose(f);
		}
		dispatch_data_t dd = dispatch_data_create(p, n, NULL, NULL);
		if (keep) {
			dispatch_release(keep);
		}
		err = nil;
		air = ((id (*)(id, SEL, dispatch_data_t, id *))objc_msgSend)(dev, sel_registerName("newLibraryWithData:error:"),
		    dd, &err);
		dispatch_release(dd);
		printf("umtltest: srclib base: UMMetal loader -> %s\n", air ? object_getClassName(air) : "nil");
		if (!air) {
			print_error("srclib FAIL: newLibraryWithData", err);
			return 1;
		}
	}
	id fn = msg_id(air, "newFunctionWithName:", cfstr("um_src_double"));
	if (fn) {
		id a = msg(fn, "arguments"), rt = msg(fn, "returnType");
		uint64_t na = a ? msg_u64(a, "count") : 0;
		printf("umtltest: srclib %s: reflection: arguments %s (%llu), returnType %s\n", mode,
		    a ? object_getClassName(a) : "nil", (unsigned long long)na, rt ? object_getClassName(rt) : "nil");
		for (uint64_t i = 0; i < na && i < 4; i++) {
			id e = idx(a, i);
			char n[64] = "?";
			id nm = msg(e, "name");
			if (nm) {
				CFStringGetCString((CFStringRef)nm, n, sizeof(n), kCFStringEncodingUTF8);
			}
			printf("umtltest: srclib %s:   arg %llu %s: %s type %llu index %llu\n", mode, (unsigned long long)i,
			    object_getClassName(e), n, (unsigned long long)msg_u64(e, "type"), (unsigned long long)msg_u64(e, "index"));
		}
	}
	err = nil;
	id pso = fn ? ((id (*)(id, SEL, id, id *))objc_msgSend)(dev,
	    sel_registerName("newComputePipelineStateWithFunction:error:"), fn, &err) : nil;
	if (!pso) {
		print_error(fn ? "srclib FAIL: newComputePipelineStateWithFunction" : "srclib FAIL: no um_src_double", err);
		return 1;
	}
	id q = msg(dev, "newCommandQueue");
	uint64_t len = 256 * 4;
	id buf = ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(dev, sel_registerName("newBufferWithLength:options:"),
	    len, 0);
	uint32_t *o = buf ? (uint32_t *)((void *(*)(id, SEL))objc_msgSend)(buf, sel_registerName("contents")) : NULL;
	if (!q || !o) {
		printf("umtltest: srclib FAIL: queue %p buffer %p\n", (void *)q, (void *)buf);
		return 1;
	}
	memset(o, 0xab, len);
	id cb = msg(q, "commandBuffer"), ce = msg(cb, "computeCommandEncoder");
	msg_id(ce, "setComputePipelineState:", pso);
	((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(ce, sel_registerName("setBuffer:offset:atIndex:"), buf, 0, 0);
	MTLSize n = { 256, 1, 1 }, tg = { 64, 1, 1 };
	((void (*)(id, SEL, MTLSize, MTLSize))objc_msgSend)(ce, sel_registerName("dispatchThreads:threadsPerThreadgroup:"),
	    n, tg);
	msg(ce, "endEncoding");
	msg(cb, "commit");
	msg(cb, "waitUntilCompleted");
	unsigned bad = 0;
	for (uint32_t i = 0; i < 256; i++) {
		bad += o[i] != i * 2u + 1u;
	}
	printf("umtltest: srclib %s (%s: status %llu, %u of 256 words wrong)\n", bad || msg_u64(cb, "status") != 4 ?
	    "FAIL" : "PASS", mode, (unsigned long long)msg_u64(cb, "status"), bad);
	fflush(stdout);
	return bad != 0 || msg_u64(cb, "status") != 4;
}

/* shapes (0.9): texture shapes the GPU does not make. With the host's limits record the bundle refuses them itself
   (nil) and -supportsTextureSampleCount: says so; with that gate off (UMMETAL_SHAPE_GATE=0) the host gets the
   texture, refuses it without a slot error and drops its uses: a pass on it completes, and the next clear and
   readback on the same slot are exact. */
static id
ms_tex(id dev, uint64_t samples)
{
	id td = tex_desc(70, 64, 64, 4, 2);   /* RGBA8Unorm, RenderTarget, private */
	msg_set_u64(td, "setTextureType:", 4); /* MTLTextureType2DMultisample */
	msg_set_u64(td, "setSampleCount:", samples);
	return ((id (*)(id, SEL, id))objc_msgSend)(dev, sel_registerName("newTextureWithDescriptor:"), td);
}

static int
cmd_shapes(void)
{
	id dev = find_ours();
	if (!dev) {
		printf("umtltest: shapes FAIL: no UMMetalDevice\n");
		return 1;
	}
	BOOL (*sup)(id, SEL, uint64_t) = (void *)objc_msgSend;
	SEL ss = sel_registerName("supportsTextureSampleCount:");
	unsigned mask = 0;
	for (unsigned b = 0; b < 4; b++) {
		mask |= sup(dev, ss, 1ull << b) ? 1u << b : 0;
	}
	unsigned made = 0;
	for (unsigned b = 1; b < 4; b++) {
		id t = ms_tex(dev, 1ull << b);
		made |= t ? 1u << b : 0;
	}
	int gate_ok = (made & ~1u) == (mask & ~1u);
	printf("umtltest: shapes: supportsTextureSampleCount mask %#x, multisample textures made %#x (%s)\n", mask, made,
	    gate_ok ? "consistent" : "INCONSISTENT");
	/* the host's half: an unsupported count past the gate */
	unsigned want = 0;
	for (unsigned b = 1; b < 4 && !want; b++) {
		want = (mask >> b) & 1 ? 0 : 1u << b;
	}
	SEL gsel = sel_registerName("_umtlGuestStats:hostStats:");
	BOOL (*stats)(id, SEL, struct umtl_gstats *, struct umtl_stats *) = (void *)objc_msgSend;
	struct umtl_gstats g;
	struct umtl_stats h0, h1;
	memset(&h0, 0, sizeof(h0));
	memset(&h1, 0, sizeof(h1));
	stats(dev, gsel, &g, &h0);
	id q = msg(dev, "newCommandQueue");
	uint64_t st1 = 0;
	if (want) {
		setenv("UMMETAL_SHAPE_GATE", "0", 1);
		id bad = ms_tex(dev, want);
		setenv("UMMETAL_SHAPE_GATE", "1", 1);
		printf("umtltest: shapes: %u-sample texture past the gate: %s\n", want, bad ? "made (host decides)" : "nil");
		if (bad) {
			id rpd = pass(bad);
			id cb = msg(q, "commandBuffer");
			msg(msg_id(cb, "renderCommandEncoderWithDescriptor:", rpd), "endEncoding");
			msg(cb, "commit");
			msg(cb, "waitUntilCompleted");
			st1 = msg_u64(cb, "status");
		}
	}
	id tex = ((id (*)(id, SEL, id))objc_msgSend)(dev, sel_registerName("newTextureWithDescriptor:"),
	    tex_desc(80, 16, 16, 5, 2));
	id buf = ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(dev, sel_registerName("newBufferWithLength:options:"),
	    16 * 16 * 4, 0);
	id rpd = pass(tex);
	set_clear(rpd, (MTLClearColor){ 0.25, 0.5, 0.75, 1 });
	id cb = msg(q, "commandBuffer");
	msg(msg_id(cb, "renderCommandEncoderWithDescriptor:", rpd), "endEncoding");
	id bl = msg(cb, "blitCommandEncoder");
	((void (*)(id, SEL, id, uint64_t, uint64_t, MTLOrigin, MTLSize, id, uint64_t, uint64_t, uint64_t))objc_msgSend)(
	    bl, sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:"
	    "destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"), tex, 0, 0, (MTLOrigin){ 0, 0, 0 },
	    (MTLSize){ 16, 16, 1 }, buf, 0, 64, 1024);
	msg(bl, "endEncoding");
	msg(cb, "commit");
	msg(cb, "waitUntilCompleted");
	uint64_t st2 = msg_u64(cb, "status");
	const uint8_t *p = (const uint8_t *)msg(buf, "contents");
	unsigned wrong = 0;
	for (unsigned i = 0; p && i < 256; i++) {   /* BGRA */
		wrong += !near(p[4 * i], unorm8(0.75)) || !near(p[4 * i + 1], unorm8(0.5)) || !near(p[4 * i + 2], unorm8(0.25)) ||
		    p[4 * i + 3] != 255;
	}
	stats(dev, gsel, &g, &h1);
	int ok = gate_ok && (!want || st1 == 4) && st2 == 4 && p && !wrong;
	printf("umtltest: shapes %s (refused-texture pass status %llu, clear status %llu, %u of 256 texels wrong; host: "
	    "%llu textures refused, %llu ops dropped)\n", ok ? "PASS" : "FAIL", (unsigned long long)st1,
	    (unsigned long long)st2, wrong, (unsigned long long)(h1.textures_refused - h0.textures_refused),
	    (unsigned long long)(h1.ops_dropped - h0.ops_dropped));
	fflush(stdout);
	return !ok;
}

/* vt [FOURCC [SIZE]]: VideoToolbox's pixel transfer (VTPixelTransferSession; Preview's Live Text reaches
   VTMetalTransferSession on this device through it) of an IOSurface-backed BGRA SIZExSIZE image (default 256) into a
   half-size buffer of FOURCC (default BGRA; also L008, 420v, 420f, ...). The source has four flat quadrants.
   Checks: the transfer returns 0; the source is unchanged afterwards; for BGRA, the destination is the 2:1 downscale;
   for other formats, plane 0 is no longer the 0x55 fill and its quadrant centres are printed. The host's commit
   count shows whether the transfer ran on the GPU (UMMetal) or on the CPU. */
static int
cmd_vt(const char *fcc, unsigned n)
{
	void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_NOW);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW);
	int (*pbcreate)(CFAllocatorRef, size_t, size_t, uint32_t, CFDictionaryRef, void **) = cv ? sym(cv, "CVPixelBufferCreate") : NULL;
	int (*lock)(void *, uint64_t) = cv ? sym(cv, "CVPixelBufferLockBaseAddress") : NULL;
	int (*unlock)(void *, uint64_t) = cv ? sym(cv, "CVPixelBufferUnlockBaseAddress") : NULL;
	uint8_t *(*base)(void *) = cv ? sym(cv, "CVPixelBufferGetBaseAddress") : NULL;
	size_t (*bpr)(void *) = cv ? sym(cv, "CVPixelBufferGetBytesPerRow") : NULL;
	int (*planar)(void *) = cv ? sym(cv, "CVPixelBufferIsPlanar") : NULL;
	uint8_t *(*pbase)(void *, size_t) = cv ? sym(cv, "CVPixelBufferGetBaseAddressOfPlane") : NULL;
	size_t (*pbpr)(void *, size_t) = cv ? sym(cv, "CVPixelBufferGetBytesPerRowOfPlane") : NULL;
	size_t (*pht)(void *, size_t) = cv ? sym(cv, "CVPixelBufferGetHeightOfPlane") : NULL;
	const CFStringRef *ioskey = cv ? sym(cv, "kCVPixelBufferIOSurfacePropertiesKey") : NULL;
	int (*screate)(CFAllocatorRef, void **) = vt ? sym(vt, "VTPixelTransferSessionCreate") : NULL;
	int (*xfer)(void *, void *, void *) = vt ? sym(vt, "VTPixelTransferSessionTransferImage") : NULL;
	if (!pbcreate || !lock || !unlock || !base || !bpr || !planar || !pbase || !pbpr || !pht || !ioskey || !screate ||
	    !xfer) {
		printf("umtltest: vt FAIL: CoreVideo/VideoToolbox symbols missing\n");
		return 1;
	}
	if (strlen(fcc) != 4 || n < 16 || n > 4096 || n % 4) {
		printf("umtltest: vt FAIL: usage: vt [FOURCC [SIZE, a multiple of 4 in 16..4096]]\n");
		return 1;
	}
	uint32_t dfmt = (uint32_t)fcc[0] << 24 | (uint32_t)fcc[1] << 16 | (uint32_t)fcc[2] << 8 | (uint32_t)fcc[3];
	unsigned m = n / 2, hq = n / 2, dq = m / 2;
	id dev = find_ours();
	SEL gsel = sel_registerName("_umtlGuestStats:hostStats:");
	BOOL (*stats)(id, SEL, struct umtl_gstats *, struct umtl_stats *) = (void *)objc_msgSend;
	struct umtl_gstats g0, g1;
	struct umtl_stats h0, h1;
	memset(&h0, 0, sizeof(h0));
	memset(&h1, 0, sizeof(h1));
	int have = dev && stats(dev, gsel, &g0, &h0);
	id empty = (id)CFDictionaryCreate(kCFAllocatorDefault, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	const void *k[1] = { *ioskey }, *v[1] = { empty };
	CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, k, v, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	void *src = NULL, *dst = NULL, *ses = NULL;
	const uint32_t bgra = 0x42475241;   /* 'BGRA' */
	int crc = pbcreate(kCFAllocatorDefault, n, n, bgra, attrs, &src);
	int drc = crc ? -1 : pbcreate(kCFAllocatorDefault, m, m, dfmt, attrs, &dst);
	if (crc || drc || screate(kCFAllocatorDefault, &ses)) {
		printf("umtltest: vt %s FAIL: pixel buffers %p (rc %d) %p (rc %d) session %p\n", fcc, src, crc, dst, drc, ses);
		return 1;
	}
	static const uint8_t q[4][4] = { { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 }, { 40, 120, 200, 255 } };
	lock(src, 0);
	uint8_t *p = base(src);
	size_t sb = bpr(src);
	for (uint32_t y = 0; y < n; y++) {
		for (uint32_t x = 0; x < n; x++) {
			memcpy(p + y * sb + 4 * x, q[(y >= hq) * 2 + (x >= hq)], 4);
		}
	}
	unlock(src, 0);
	int pl = planar(dst);
	lock(dst, 0);
	if (pl) {
		for (size_t i = 0; i < (size_t)pl; i++) {
			memset(pbase(dst, i), 0x55, pbpr(dst, i) * pht(dst, i));
		}
	} else {
		memset(base(dst), 0x55, bpr(dst) * m);
	}
	unlock(dst, 0);
	uint64_t t0 = now_ns();
	int rc = xfer(ses, src, dst);
	uint64_t t1 = now_ns();
	if (have) {
		have = stats(dev, gsel, &g1, &h1);
	}
	/* the source must not change */
	lock(src, 1);
	p = base(src);
	sb = bpr(src);
	unsigned sbad = 0, sfirst = ~0u;
	for (uint32_t y = 0; y < n; y++) {
		for (uint32_t x = 0; x < n; x++) {
			if (memcmp(p + y * sb + 4 * x, q[(y >= hq) * 2 + (x >= hq)], 4)) {
				if (sfirst == ~0u) {
					sfirst = y * n + x;
				}
				sbad++;
			}
		}
	}
	const uint8_t *sf = sfirst == ~0u ? p : p + (sfirst / n) * sb + 4 * (sfirst % n);
	char sfs[16];
	snprintf(sfs, sizeof(sfs), "%02x%02x%02x%02x", sf[0], sf[1], sf[2], sf[3]);
	unlock(src, 1);
	lock(dst, 1);
	uint8_t *d0 = pl ? pbase(dst, 0) : base(dst);
	size_t db = pl ? pbpr(dst, 0) : bpr(dst);
	unsigned bad = 0, fill = 0, first = ~0u;
	char cen[96] = "";
	if (dfmt == bgra) {
		for (uint32_t y = 0; y < m; y++) {
			for (uint32_t x = 0; x < m; x++) {
				if ((x % dq) < 2 || (y % dq) < 2 || (x % dq) > dq - 3 || (y % dq) > dq - 3) {
					continue;   /* filter seams */
				}
				const uint8_t *e = q[(y >= dq) * 2 + (x >= dq)], *g = d0 + y * db + 4 * x;
				int w = 0;
				for (int c = 0; c < 4; c++) {
					w |= g[c] > e[c] + 3 || g[c] + 3 < e[c];
				}
				if (w && first == ~0u) {
					first = y * m + x;
				}
				bad += (unsigned)w;
			}
		}
		const uint8_t *f = first == ~0u ? d0 : d0 + (first / m) * db + 4 * (first % m);
		snprintf(cen, sizeof(cen), "first wrong %d: %02x%02x%02x%02x", first == ~0u ? -1 : (int)first, f[0], f[1],
		    f[2], f[3]);
	} else {
		/* plane 0's first byte per sample at the four quadrant centres, and how much is still the fill */
		size_t ps = pl ? 1 : (db / m >= 1 ? db / m : 1);
		for (uint32_t y = 0; y < m; y++) {
			for (uint32_t x = 0; x < m; x++) {
				fill += d0[y * db + ps * x] == 0x55;
			}
		}
		unsigned c4[4];
		for (int i = 0; i < 4; i++) {
			uint32_t cy = (i >> 1) ? m - dq / 2 : dq / 2, cx = (i & 1) ? m - dq / 2 : dq / 2;
			c4[i] = d0[cy * db + ps * cx];
		}
		snprintf(cen, sizeof(cen), "plane 0 centres %u %u %u %u, %u of %u still the fill, %d planes", c4[0], c4[1],
		    c4[2], c4[3], fill, m * m, pl);
		bad = fill > m * m / 2;
	}
	unlock(dst, 1);
	int ok = !rc && !bad && !sbad;
	printf("umtltest: vt %s %ux%u %s (transfer rc %d in %.1f ms; source %u pixels changed, first %d: %s; dest %u "
	    "wrong, %s; host %s %llu commits, %llu gpu copy bytes)\n", fcc, n, n, ok ? "PASS" : "FAIL", rc,
	    (t1 - t0) / 1e6, sbad, sfirst == ~0u ? -1 : (int)sfirst, sfs, bad, cen, have ? "saw" : "(no stats)",
	    (unsigned long long)(h1.commits - h0.commits), (unsigned long long)(h1.gpu_copy_bytes - h0.gpu_copy_bytes));
	fflush(stdout);
	return !ok;
}

/* ---- dev36: relfree (asynchronous memory release under a long command buffer) */
static int
cmd_relfree(void)
{
	id dev = find_ours();
	if (!dev) {
		printf("umtltest: relfree FAIL: no UMMetalDevice\n");
		return 1;
	}
	SEL gsel = sel_registerName("_umtlGuestStats:hostStats:");
	BOOL (*stats)(id, SEL, struct umtl_gstats *, struct umtl_stats *) = (void *)objc_msgSend;
	id (*newbuf)(id, SEL, uint64_t, uint64_t) = (void *)objc_msgSend;
	BOOL (*rstats)(id, SEL, uint64_t *) = (void *)objc_msgSend;
	SEL rsel = sel_registerName("_umtlReleaseStats:");
	uint64_t r0[3] = { 0 }, r1[3] = { 0 }, rm[3] = { 0 }, rb[3] = { 0 };
	id q = msg(dev, "newCommandQueue");
	const uint64_t big = 64ull << 20, sz = 4ull << 20;
	id src = newbuf(dev, sel_registerName("newBufferWithLength:options:"), big, 0);
	id dst = newbuf(dev, sel_registerName("newBufferWithLength:options:"), big, 0);
	if (!q || !src || !dst) {
		printf("umtltest: relfree FAIL: queue or buffers\n");
		return 1;
	}
	uint32_t *sp = (uint32_t *)msg(src, "contents");
	for (uint64_t i = 0; i < big / 4; i++) {
		sp[i] = (uint32_t)(i * 2654435761u);
	}
	struct umtl_gstats g0, g1;
	struct umtl_stats h0, h1;
	memset(&g0, 0, sizeof(g0));
	memset(&g1, 0, sizeof(g1));
	if (!stats(dev, gsel, &g0, &h0) || !rstats(dev, rsel, r0)) {
		printf("umtltest: relfree FAIL: no stats SPI (a bundle before dev36)\n");
		return 1;
	}
	uint64_t t0 = now_ns();
	id cb = msg(q, "commandBuffer");
	id bl = msg(cb, "blitCommandEncoder");
	for (int i = 0; i < 16; i++) {
		((void (*)(id, SEL, id, uint64_t, id, uint64_t, uint64_t))objc_msgSend)(bl,
		    sel_registerName("copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:"), src, 0, dst, 0, big);
	}
	msg(bl, "endEncoding");
	msg(cb, "commit");
	uint64_t worst = 0, nonzero = 0, sameaddr = 0, rounds = 0, gprev = r0[0], pend_max = 0;
	for (int r = 0; r < 16; r++) {
		id a = newbuf(dev, sel_registerName("newBufferWithLength:options:"), sz, 0);
		if (!a) {
			break;
		}
		uint8_t *ap = (uint8_t *)msg(a, "contents");
		memset(ap, 0xa5, sz);
		uint64_t f0 = now_ns();
		msg(a, "release");
		uint64_t ft = now_ns() - f0;
		worst = ft > worst ? ft : worst;
		struct umtl_gstats gm;
		struct umtl_stats hm;
		stats(dev, gsel, &gm, &hm);
		rstats(dev, rsel, rm);
		id b = newbuf(dev, sel_registerName("newBufferWithLength:options:"), sz, 0);
		if (!b) {
			break;
		}
		uint8_t *bp = (uint8_t *)msg(b, "contents");
		for (uint64_t i = 0; i < sz; i += 4096) {
			if (bp[i] || bp[i + 4095]) {
				nonzero++;
				break;
			}
		}
		/* a's release deferred this round and nothing released since (FIFO: a is the newest pending one): its
		   range is still mapped for the helper and must not be handed out again */
		struct umtl_gstats gb;
		stats(dev, gsel, &gb, &hm);
		rstats(dev, rsel, rb);
		/* dev36b: a is the newest deferred release (FIFO) and reaped is counted before ReleaseMemory, so a was
		   never released while deferred is unchanged and reaped < deferred after b's allocation */
		if (bp == ap && rm[0] > gprev && rb[0] == rm[0] && rb[1] < rb[0]) {
			sameaddr++;
		}
		gprev = rm[0];
		pend_max = rm[2] > pend_max ? rm[2] : pend_max;
		msg(b, "release");
		rounds++;
	}
	stats(dev, gsel, &g1, &h1);
	rstats(dev, rsel, r1);
	uint64_t inflight = msg_u64(cb, "status") < 4;
	msg(cb, "waitUntilCompleted");
	uint64_t t1 = now_ns();
	uint32_t *dp = (uint32_t *)msg(dst, "contents");
	uint64_t badw = 0;
	for (uint64_t i = 0; i < big / 4; i++) {
		badw += dp[i] != (uint32_t)(i * 2654435761u);
	}
	uint64_t deferred = r1[0] - r0[0];
	uint64_t ga = msg_u64(src, "gpuAddress");   /* dev36b: no address to store in another buffer */
	int ok = rounds == 16 && !nonzero && !sameaddr && !badw && deferred > 0 && worst < 5000000ull && !ga &&
	    msg_u64(cb, "status") == 4;
	printf("umtltest: relfree: %llu rounds during a %.1f ms command buffer (%s after the rounds); %llu releases "
	    "deferred to the reaper (up to %llu pending at once); slowest release %.3f ms; new buffers not zero %llu, on a still-pending freed address "
	    "%llu; copy words wrong %llu; gpuAddress %#llx; %s\n", (unsigned long long)rounds, (t1 - t0) / 1e6,
	    inflight ? "still in flight" : "already done", (unsigned long long)deferred,
	    (unsigned long long)pend_max, worst / 1e6,
	    (unsigned long long)nonzero, (unsigned long long)sameaddr, (unsigned long long)badw, (unsigned long long)ga, ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}

#include "umtlcomp.c"   /* umtltest comp: the compositing suite (one translation unit with this file) */
#include "umtlcd.c"     /* umtltest cdpre: the CoreDisplay pre-check (likewise) */
#include "umtlblit.c"   /* umtltest blit: texture copies and mipmaps (likewise) */

int
main(int argc, char **argv)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction_ = on_crash;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);
	sigaction(SIGABRT, &sa, NULL);
	if (argc >= 2 && strcmp(argv[1], "device") == 0) {
		return cmd_device();
	}
	if (argc >= 2 && strcmp(argv[1], "clear") == 0) {
		int frames = 0;
		for (const char *p = argc >= 3 ? argv[2] : "60"; *p >= '0' && *p <= '9'; p++) {
			frames = frames * 10 + (*p - '0');
		}
		return cmd_clear(frames, argc >= 4 ? argv[3] : NULL);
	}
	if (argc >= 2 && strcmp(argv[1], "triangle") == 0) {
		int frames = 0;
		for (const char *p = argc >= 3 ? argv[2] : "60"; *p >= '0' && *p <= '9'; p++) {
			frames = frames * 10 + (*p - '0');
		}
		return cmd_triangle(frames, argc >= 4 ? argv[3] : NULL);
	}
	if (argc >= 2 && strcmp(argv[1], "link") == 0) {
		return cmd_link();
	}
	if (argc >= 2 && strcmp(argv[1], "stitch") == 0) {
		return cmd_stitch();
	}
	if (argc >= 3 && strcmp(argv[1], "icon") == 0) {
		uint32_t n = 0;
		for (const char *p = argc >= 4 ? argv[3] : "128"; *p >= '0' && *p <= '9'; p++) {
			n = n * 10 + (uint32_t)(*p - '0');
		}
		return cmd_icon(argv[2], n, argc >= 5 ? argv[4] : NULL);
	}
	if (argc >= 2 && strcmp(argv[1], "pixfmts") == 0) {
		uint64_t lo = 0, hi = 0;
		for (const char *p = argc >= 3 ? argv[2] : "0"; *p >= '0' && *p <= '9'; p++) {
			lo = lo * 10 + (uint64_t)(*p - '0');
		}
		for (const char *p = argc >= 4 ? argv[3] : "700"; *p >= '0' && *p <= '9'; p++) {
			hi = hi * 10 + (uint64_t)(*p - '0');
		}
		return cmd_pixfmts(lo, hi > 4096 ? 4096 : hi);
	}
	if (argc >= 2 && strcmp(argv[1], "ci") == 0) {
		return cmd_ci(0);
	}
	if (argc >= 2 && strcmp(argv[1], "cikl") == 0) {
		return cmd_ci(1);
	}
	if (argc >= 2 && strcmp(argv[1], "fmts") == 0) {
		return cmd_fmts();
	}
	if (argc >= 2 && strcmp(argv[1], "compute") == 0) {
		return cmd_compute();
	}
	if (argc >= 2 && strcmp(argv[1], "vt") == 0) {
		unsigned vn = argc >= 4 ? 0 : 256;
		for (const char *p = argc >= 4 ? argv[3] : ""; *p >= '0' && *p <= '9' && vn < 100000; p++) {
			vn = vn * 10 + (unsigned)(*p - '0');
		}
		return cmd_vt(argc >= 3 ? argv[2] : "BGRA", vn);
	}
	if (argc >= 2 && strcmp(argv[1], "shapes") == 0) {
		return cmd_shapes();
	}
	if (argc >= 2 && strcmp(argv[1], "srclib") == 0) {
		return cmd_srclib(argc >= 3 ? argv[2] : "dev");
	}
	if (argc >= 2 && strcmp(argv[1], "fcv") == 0) {
		return cmd_fcv();
	}
	if (argc >= 2 && strcmp(argv[1], "todo") == 0) {
		return cmd_todo(argc >= 3 ? argv[2] : NULL);
	}
	if (argc >= 2 && (strcmp(argv[1], "ca-diag") == 0 || strcmp(argv[1], "ca-ios-diag") == 0)) {
		int frames = 0;
		for (const char *p = argc >= 3 ? argv[2] : "10"; *p >= '0' && *p <= '9'; p++) {
			frames = frames * 10 + (*p - '0');
		}
		g_ca_diag = 1;
		return cmd_ca(frames, argc >= 4 ? argv[3] : NULL, strcmp(argv[1], "ca-ios-diag") == 0);
	}
	if (argc >= 2 && strcmp(argv[1], "ca") == 0) {
		int frames = 0;
		for (const char *p = argc >= 3 ? argv[2] : "10"; *p >= '0' && *p <= '9'; p++) {
			frames = frames * 10 + (*p - '0');
		}
		return cmd_ca(frames, argc >= 4 ? argv[3] : NULL, 0);
	}
	if (argc >= 2 && strcmp(argv[1], "ca-ios") == 0) {
		int frames = 0;
		for (const char *p = argc >= 3 ? argv[2] : "10"; *p >= '0' && *p <= '9'; p++) {
			frames = frames * 10 + (*p - '0');
		}
		return cmd_ca(frames, argc >= 4 ? argv[3] : NULL, 1);
	}
	if (argc >= 2 && (strcmp(argv[1], "win") == 0 || strcmp(argv[1], "win-mtk") == 0)) {
		int v[4] = { 300, 640, 400, 5 };
		for (int i = 0; i < 4 && argc >= 3 + i; i++) {
			v[i] = 0;
			for (const char *p = argv[2 + i]; *p >= '0' && *p <= '9'; p++) {
				v[i] = v[i] * 10 + (*p - '0');
			}
		}
		return cmd_win(v[0], argv[1][3] == '-', (uint32_t)v[1], (uint32_t)v[2], v[3]);
	}
	if (argc >= 2 && strcmp(argv[1], "relfree") == 0) {
		return cmd_relfree();
	}
	if (argc >= 2 && strcmp(argv[1], "comp") == 0) {
		return cmd_comp(argc >= 3 ? argv[2] : "/private/var/tmp/umtlcomp");
	}
	if (argc >= 2 && strcmp(argv[1], "cdpre") == 0) {
		return cmd_cdpre();
	}
	if (argc >= 2 && strcmp(argv[1], "blit") == 0) {
		return cmd_blit();
	}
	fprintf(stderr, "usage: umtltest device | clear [frames] [ppm] | triangle [frames] [ppm] | compute | link | ca [frames] [ppm] | ca-ios [frames] [ppm] | win|win-mtk [frames] [w] [h] [hold s] | comp [dir] | cdpre | blit\n");
	return 2;
}
