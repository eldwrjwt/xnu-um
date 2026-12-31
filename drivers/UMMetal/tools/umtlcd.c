/*
 * umtltest cdpre: what CoreDisplay's MetalDevice needs from our device, checked in our own process (#included by
 * umtltest.c after umtlcomp.c: one translation unit). Static reads of the guest's CoreDisplay (25 Dec 2026) give the
 * sequence this mirrors:
 *   - the ctor (0x7ff805440116) sends compilerPropagatesThreadPriority: and newLibraryWithFile: on
 *     CoreDisplay.framework/Versions/A/Resources/default.metallib, and asks for ViewportToNDC, TextureCopy, ColorFill;
 *   - its draw helper (0x7ff80543fbae..0x7ff80543fd2d) binds setVertexBytes at 0 and 1 (two float2 arrays) and a
 *     64-byte matrix at 2, setFragmentBytes 16 bytes (a float4 colour) at 0, drawPrimitives triangle 0..6, then
 *     commitAndWaitUntilSubmitted (waitUntilScheduled when that answers NO).
 *   The metallib's own metadata names the arguments: ViewportToNDC(vertexArray, texCoords: packed_float2 arrays;
 *   mvpMatrix: float4x4; vertex_id), TextureCopy(texture2d tex, constexpr sampler), ColorFill(color: float4 buffer),
 *   GPUPass (function constants availableFeatures/optionalFeatures, a 1D-array LUT, CSC matrices).
 * The library is opened from its stock path in the guest at run time; nothing is copied.
 * Checks (analytic, written before the first run): a 64x64 BGRA8 target cleared to (0.1,0.1,0.1,1);
 *   ColorFill of the quad [16,48)^2 with (0.2,0.4,0.6,1): every pixel inside = that colour, outside = the clear
 *   colour, each channel within 1/255;
 *   TextureCopy of the same quad from a 64x64 BGRA IOSurface texture (pattern x*4, y*4, (x^y)*4 & 255): inside =
 *   the source pixel at the same position (texture coordinates at texel centres, so any filter gives the texel),
 *   outside = the clear colour, within 1/255.
 *   The positions are a quad in [0,1] units and the matrix maps [0,1]^2 onto the whole target (y down). Run 1
 *   (g55) gave the texture coordinates the same values; TextureCopy then showed source texel (0,0) everywhere,
 *   so its sampler takes pixel coordinates: run 2 passes them in pixels (the rule is unchanged).
 * GPUPass with every feature off is information only (its other bindings are not read statically).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#define CD_LIB "/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib"

static uint32_t
cd_src(int x, int y)
{
	uint32_t b = (uint32_t)(x * 4) & 255, g = (uint32_t)(y * 4) & 255, r = (uint32_t)((x ^ y) * 4) & 255;
	return 0xff000000u | r << 16 | g << 8 | b;   /* BGRA in memory: b, g, r, a */
}

static id
cd_pso(id dev, id vf, id ff, const char *what)
{
	id pd = msg(msg((id)objc_getClass("MTLRenderPipelineDescriptor"), "alloc"), "init");
	msg_id(pd, "setVertexFunction:", vf);
	msg_id(pd, "setFragmentFunction:", ff);
	msg_set_u64(idx(msg(pd, "colorAttachments"), 0), "setPixelFormat:", 80);   /* BGRA8Unorm */
	id err = nil;
	uint64_t t0 = now_ns();
	id pso = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, sel_registerName("newRenderPipelineStateWithDescriptor:error:"),
	    pd, &err);
	printf("umtltest: cdpre: pipeline ViewportToNDC + %s: %s (%.2f ms)\n", what, pso ? "made" : "REFUSED",
	    (now_ns() - t0) / 1e6);
	if (!pso) {
		print_error("  error", err);
	}
	msg(pd, "release");
	return pso;
}

/* one CoreDisplay-style draw of the quad [lo,hi)^2 (in [0,1] units) into tgt; returns the command buffer status.
   tcs: texture coordinates = position * tcs (1: normalised; 64: pixels of the 64x64 source). swap: positions at
   vertex index 1 and texture coordinates at 0 (the other order) */
static uint64_t
cd_draw(id q, id pso, id tgt, id buf, const float *color, id tex, id zero, float tcs, int swap)
{
	static const float lo = 0.25f, hi = 0.75f;
	const float quad[12] = { lo, lo, hi, lo, lo, hi, hi, lo, hi, hi, lo, hi };   /* two triangles */
	float tc[12];
	for (int i = 0; i < 12; i++) {
		tc[i] = quad[i] * tcs;
	}
	const float mvp[16] = { 2, 0, 0, 0, 0, -2, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1 };   /* column-major, y down */
	id rpd = pass(tgt);
	set_clear(rpd, (MTLClearColor){ 0.1, 0.1, 0.1, 1 });
	id cb = msg(q, "commandBuffer");
	id e = msg_id(cb, "renderCommandEncoderWithDescriptor:", rpd);
	void (*bytes)(id, SEL, const void *, uint64_t, uint64_t) = (void *)objc_msgSend;
	msg_id(e, "setRenderPipelineState:", pso);
	bytes(e, sel_registerName("setVertexBytes:length:atIndex:"), quad, sizeof(quad), swap ? 1 : 0);
	bytes(e, sel_registerName("setVertexBytes:length:atIndex:"), tc, sizeof(tc), swap ? 0 : 1);
	bytes(e, sel_registerName("setVertexBytes:length:atIndex:"), mvp, sizeof(mvp), 2);
	if (color) {
		bytes(e, sel_registerName("setFragmentBytes:length:atIndex:"), color, 16, 0);
	}
	if (tex) {
		((void (*)(id, SEL, id, uint64_t))objc_msgSend)(e, sel_registerName("setFragmentTexture:atIndex:"), tex, 0);
	}
	for (uint64_t i = 0; zero && i < 8; i++) {
		((void (*)(id, SEL, id, uint64_t, uint64_t))objc_msgSend)(e, sel_registerName("setFragmentBuffer:offset:atIndex:"),
		    zero, 0, i);
	}
	((void (*)(id, SEL, uint64_t, uint64_t, uint64_t))objc_msgSend)(e,
	    sel_registerName("drawPrimitives:vertexStart:vertexCount:"), 3, 0, 6);
	msg(e, "endEncoding");
	id bl = msg(cb, "blitCommandEncoder");
	((void (*)(id, SEL, id, uint64_t, uint64_t, MTLOrigin, MTLSize, id, uint64_t, uint64_t, uint64_t))objc_msgSend)(
	    bl, sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:"
	    "destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"), tgt, 0, 0, (MTLOrigin){ 0, 0, 0 },
	    (MTLSize){ 64, 64, 1 }, buf, 0, 256, 64 * 256);
	msg(bl, "endEncoding");
	BOOL sub = ((BOOL (*)(id, SEL))objc_msgSend)(cb, sel_registerName("commitAndWaitUntilSubmitted"));
	if (!sub) {
		msg(cb, "waitUntilScheduled");
	}
	msg(cb, "waitUntilCompleted");
	uint64_t st = msg_u64(cb, "status");
	msg(rpd, "release");
	return st;
}

/* wrong pixels of the 64x64 readback: inside [16,48)^2 the expected pixel, outside the clear colour */
static uint32_t
cd_check(const uint8_t *p, int fill, const uint8_t want[4], uint32_t *first)
{
	uint32_t bad = 0;
	const uint8_t clr = unorm8(0.1);
	for (int y = 0; y < 64; y++) {
		for (int x = 0; x < 64; x++) {
			const uint8_t *g = p + 4 * (y * 64 + x);
			uint8_t ex[4] = { clr, clr, clr, 255 };
			if (x >= 16 && x < 48 && y >= 16 && y < 48) {
				if (fill) {
					memcpy(ex, want, 4);
				} else {
					uint32_t s = cd_src(x, y);
					memcpy(ex, &s, 4);
				}
			}
			int w = !near(g[0], ex[0]) || !near(g[1], ex[1]) || !near(g[2], ex[2]) || !near(g[3], ex[3]);
			if (w && !bad) {
				*first = (uint32_t)(y << 16 | x);
			}
			bad += w;
		}
	}
	return bad;
}

static int
cmd_cdpre(void)
{
	id dev = find_ours();
	if (!dev) {
		printf("umtltest: cdpre FAIL: no UMMetalDevice\n");
		return 1;
	}
	SEL gsel = sel_registerName("_umtlGuestStats:hostStats:");
	BOOL (*stats)(id, SEL, struct umtl_gstats *, struct umtl_stats *) = (void *)objc_msgSend;
	struct umtl_gstats g0, g1;
	struct umtl_stats h0, h1;
	memset(&h0, 0, sizeof(h0));
	memset(&h1, 0, sizeof(h1));
	int have = stats(dev, gsel, &g0, &h0);
	/* 1. compilerPropagatesThreadPriority: as the ctor sends it (void, BOOL argument) */
	SEL cpt = sel_registerName("compilerPropagatesThreadPriority:");
	int own = 0;
	{
		unsigned n = 0;
		Method *ml = class_copyMethodList(object_getClass(dev), &n);
		for (unsigned i = 0; ml && i < n; i++) {
			own |= method_getName(ml[i]) == cpt;
		}
		free(ml);
	}
	((void (*)(id, SEL, BOOL))objc_msgSend)(dev, cpt, 1);
	printf("umtltest: cdpre: compilerPropagatesThreadPriority:YES sent: %s; returned normally\n",
	    own ? "implemented by UMMetalDevice" : "not implemented before the call (our resolver/sink answered)");
	/* 2. the library from its stock path, and the functions */
	id err = nil;
	uint64_t t0 = now_ns();
	id lib = ((id (*)(id, SEL, id, id *))objc_msgSend)(dev, sel_registerName("newLibraryWithFile:error:"), cfstr(CD_LIB),
	    &err);
	if (!lib) {
		print_error("cdpre FAIL: newLibraryWithFile", err);
		return 1;
	}
	id names = msg(lib, "functionNames");
	printf("umtltest: cdpre: %s: %s, %ld functions, %.2f ms\n", CD_LIB, object_getClassName(lib),
	    names ? (long)CFArrayGetCount((CFArrayRef)names) : -1L, (now_ns() - t0) / 1e6);
	id vf = msg_id(lib, "newFunctionWithName:", cfstr("ViewportToNDC"));
	id tf = msg_id(lib, "newFunctionWithName:", cfstr("TextureCopy"));
	id cf = msg_id(lib, "newFunctionWithName:", cfstr("ColorFill"));
	printf("umtltest: cdpre: functions ViewportToNDC %s (type %llu), TextureCopy %s (type %llu), ColorFill %s (type "
	    "%llu)\n", vf ? "ok" : "MISSING", vf ? (unsigned long long)msg_u64(vf, "functionType") : 0ULL,
	    tf ? "ok" : "MISSING", tf ? (unsigned long long)msg_u64(tf, "functionType") : 0ULL, cf ? "ok" : "MISSING",
	    cf ? (unsigned long long)msg_u64(cf, "functionType") : 0ULL);
	if (!vf || !tf || !cf) {
		printf("umtltest: cdpre FAIL: functions\n");
		return 1;
	}
	id pf = cd_pso(dev, vf, cf, "ColorFill"), pt = cd_pso(dev, vf, tf, "TextureCopy");
	/* 3. resources: target, readback, the IOSurface source */
	id (*newtex)(id, SEL, id) = (void *)objc_msgSend;
	id (*newbuf)(id, SEL, uint64_t, uint64_t) = (void *)objc_msgSend;
	id tgt = newtex(dev, sel_registerName("newTextureWithDescriptor:"), tex_desc(80, 64, 64, 5, 2));
	id buf = newbuf(dev, sel_registerName("newBufferWithLength:options:"), 64 * 64 * 4, 0);
	id zero = newbuf(dev, sel_registerName("newBufferWithLength:options:"), 4096, 0);
	void *ios = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW);
	void *surf = ios ? make_surface(ios, 64, 64) : NULL;
	int (*lk)(void *, uint32_t, uint32_t *) = ios ? sym(ios, "IOSurfaceLock") : NULL;
	int (*ul)(void *, uint32_t, uint32_t *) = ios ? sym(ios, "IOSurfaceUnlock") : NULL;
	void *(*base)(void *) = ios ? sym(ios, "IOSurfaceGetBaseAddress") : NULL;
	size_t (*bpr)(void *) = ios ? sym(ios, "IOSurfaceGetBytesPerRow") : NULL;
	id stex = nil;
	if (surf && lk && ul && base && bpr) {
		lk(surf, 0, NULL);
		uint8_t *b = base(surf);
		for (int y = 0; y < 64; y++) {
			for (int x = 0; x < 64; x++) {
				((uint32_t *)(b + y * bpr(surf)))[x] = cd_src(x, y);
			}
		}
		ul(surf, 0, NULL);
		stex = ((id (*)(id, SEL, id, void *, uint64_t))objc_msgSend)(dev,
		    sel_registerName("newTextureWithDescriptor:iosurface:plane:"), tex_desc(80, 64, 64, 1, 1), surf, 0);
	}
	if (!tgt || !buf || !zero || !stex) {
		printf("umtltest: cdpre FAIL: resources (target %p, IOSurface texture %p)\n", (void *)tgt, (void *)stex);
		return 1;
	}
	memset(msg(zero, "contents"), 0, 4096);
	const uint8_t *p = (const uint8_t *)msg(buf, "contents");
	int ok = pf && pt;
	/* 4. ColorFill */
	if (pf) {
		static const float col[4] = { 0.2f, 0.4f, 0.6f, 1 };
		const uint8_t want[4] = { unorm8(0.6), unorm8(0.4), unorm8(0.2), 255 };
		uint64_t st = cd_draw(msg(dev, "newCommandQueue"), pf, tgt, buf, col, nil, nil, 1, 0);
		uint32_t first = 0, bad = cd_check(p, 1, want, &first);
		printf("umtltest: cdpre: ColorFill: status %llu, %u of 4096 pixels wrong (tol 1)%s", (unsigned long long)st,
		    bad, bad ? "; first at" : "\n");
		if (bad) {
			const uint8_t *g = p + 4 * ((first >> 16) * 64 + (first & 0xffff));
			printf(" %u,%u: %u,%u,%u,%u\n", first & 0xffff, first >> 16, g[0], g[1], g[2], g[3]);
		}
		ok &= st == 4 && !bad;
	}
	/* 5. TextureCopy from the IOSurface texture */
	if (pt) {
		/* g55: with normalised coordinates the whole quad showed source texel (0,0): TextureCopy's constexpr
		   sampler takes pixel coordinates (coord::pixel; inferred from that result). Pixels here; if the quad
		   stays the clear colour, the arrays are the other way round, which is tried and said */
		uint64_t st = cd_draw(msg(dev, "newCommandQueue"), pt, tgt, buf, NULL, stex, nil, 64, 0);
		uint32_t first = 0, bad = cd_check(p, 0, NULL, &first);
		const uint8_t *g16 = p + 4 * (20 * 64 + 20);
		if (bad && g16[0] == unorm8(0.1) && g16[1] == unorm8(0.1)) {
			st = cd_draw(msg(dev, "newCommandQueue"), pt, tgt, buf, NULL, stex, nil, 64, 1);
			bad = cd_check(p, 0, NULL, &first);
			printf("umtltest: cdpre: (vertex arrays: index 1 = positions, 0 = texture coordinates)\n");
		} else {
			printf("umtltest: cdpre: (vertex arrays: index 0 = positions, 1 = texture coordinates, in pixels)\n");
		}
		printf("umtltest: cdpre: TextureCopy from an IOSurface texture: status %llu, %u of 4096 pixels wrong (tol 1)%s",
		    (unsigned long long)st, bad, bad ? "; first at" : "\n");
		if (bad) {
			const uint8_t *g = p + 4 * ((first >> 16) * 64 + (first & 0xffff));
			uint32_t s = cd_src(first & 0xffff, first >> 16);
			printf(" %u,%u: %u,%u,%u,%u (source %u,%u,%u)\n", first & 0xffff, first >> 16, g[0], g[1], g[2], g[3],
			    s & 255, (s >> 8) & 255, (s >> 16) & 255);
		}
		ok &= st == 4 && !bad;
	}
	/* 6. GPUPass, every feature off (information only) */
	{
		id cv = msg(msg((id)objc_getClass("MTLFunctionConstantValues"), "alloc"), "init");
		uint32_t zero32 = 0;
		void (*setc)(id, SEL, const void *, uint64_t, id) = (void *)objc_msgSend;
		setc(cv, sel_registerName("setConstantValue:type:withName:"), &zero32, 33 /* MTLDataTypeUInt */,
		    cfstr("availableFeatures"));
		setc(cv, sel_registerName("setConstantValue:type:withName:"), &zero32, 33, cfstr("optionalFeatures"));
		err = nil;
		id gf = ((id (*)(id, SEL, id, id, id *))objc_msgSend)(lib, sel_registerName("newFunctionWithName:constantValues:error:"),
		    cfstr("GPUPass"), cv, &err);
		if (!gf) {
			print_error("cdpre: (info) GPUPass with features 0: no function", err);
		} else {
			id pg = cd_pso(dev, vf, gf, "GPUPass (features 0, info)");
			if (pg) {
				uint64_t st = cd_draw(msg(dev, "newCommandQueue"), pg, tgt, buf, NULL, stex, zero, 1, 0);
				uint32_t first = 0, bad = cd_check(p, 0, NULL, &first);
				printf("umtltest: cdpre: (info) GPUPass features 0 as a copy: status %llu, %u of 4096 pixels differ "
				    "from TextureCopy's expectation\n", (unsigned long long)st, bad);
			}
		}
	}
	have = have && stats(dev, gsel, &g1, &h1);
	uint64_t sk = h1.draws_skipped - h0.draws_skipped, tr = h1.textures_refused - h0.textures_refused,
	    od = h1.ops_dropped - h0.ops_dropped;
	ok &= !have || (!sk && !tr && !od);
	printf("umtltest: cdpre %s: host draws skipped %llu, textures refused %llu, ops dropped %llu%s. Not covered: "
	    "WindowServer itself, the display pipe's accelerator (the link), GPUPass with its features on\n",
	    ok ? "PASS" : "FAIL", (unsigned long long)sk, (unsigned long long)tr, (unsigned long long)od,
	    have ? "" : " (no host stats)");
	fflush(stdout);
	return ok ? 0 : 1;
}
