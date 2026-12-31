/*
 * umtltest blit: texture-to-texture copies and generateMipmapsForTexture: through our device (wire 0.10), checked
 * analytically (#included by umtltest.c after umtlcd.c: one translation unit). The rule, written before the first
 * run:
 *   A, B, C: 32x16 RGBA8Unorm, each uploaded with its own pattern (replaceRegion); D: 32x16 RGBA8Unorm, 3 levels,
 *   level 1 (16x8) uploaded with a fourth pattern. One command buffer, one blit encoder:
 *     1. the region (3,2) 10x5 of A to (20,9) of B;
 *     2. copyFromTexture:A toTexture:C (the whole texture, every level and slice: here one);
 *     3. the region (8,4) 16x8 of A, level 0, to level 1 of D at (0,0);
 *     4. generateMipmapsForTexture: on M (16x16 RGBA8Unorm, 5 levels, level 0 uploaded) and N (8x8 BGRA8Unorm,
 *        4 levels: the format of the compositing suite's images case).
 *   Read back with getBytes: B and C every texel exact (inside the region A's texel, outside the texture's own),
 *   D level 1 exact (A's region), every level below level 0 of M and N within 2/255 per channel of the rounded 2x2
 *   mean of the level above as the device made it, the command buffer completed (status 4), and the host's
 *   ops_dropped and the bundle's refusals unchanged (0 commands dropped).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */

static uint8_t
bl_pat(int k, uint32_t x, uint32_t y, int c)
{
	return (uint8_t)((x * 37u + y * 101u + (uint32_t)c * 53u + (uint32_t)k * 71u) * 2654435761u >> 24);
}

static void
bl_fill(uint8_t *p, int k, uint32_t w, uint32_t h)
{
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			for (int c = 0; c < 4; c++) {
				p[(y * w + x) * 4 + c] = bl_pat(k, x, y, c);
			}
		}
	}
}

static id
bl_tex(id dev, uint64_t fmt, uint64_t w, uint64_t h, uint64_t mips)
{
	id td = tex_desc(fmt, w, h, 1, 0);   /* ShaderRead, shared */
	if (mips > 1) {
		msg_set_u64(td, "setMipmapLevelCount:", mips);
	}
	return ((id (*)(id, SEL, id))objc_msgSend)(dev, sel_registerName("newTextureWithDescriptor:"), td);
}

static void
bl_put(id t, uint32_t level, uint32_t w, uint32_t h, const uint8_t *p)
{
	((void (*)(id, SEL, MTLRegion, uint64_t, const void *, uint64_t))objc_msgSend)(t,
	    sel_registerName("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"), (MTLRegion){ { 0, 0, 0 }, { w, h, 1 } },
	    level, p, (uint64_t)w * 4);
}

static void
bl_get(id t, uint32_t level, uint32_t w, uint32_t h, uint8_t *p)
{
	((void (*)(id, SEL, void *, uint64_t, MTLRegion, uint64_t))objc_msgSend)(t,
	    sel_registerName("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), p, (uint64_t)w * 4,
	    (MTLRegion){ { 0, 0, 0 }, { w, h, 1 } }, level);
}

/* levels 1..mips-1 of t (w x w) against the 2x2 means of the level above; level 0 is l0. Returns channels off by
   more than 2/255; *maxd the largest difference */
static uint32_t
bl_mips(id t, uint32_t w, uint32_t mips, const uint8_t *l0, int *maxd)
{
	static uint8_t up[16 * 16 * 4], cur[16 * 16 * 4];
	memcpy(up, l0, (size_t)w * w * 4);
	uint32_t bad = 0;
	for (uint32_t l = 1; l < mips; l++) {
		uint32_t lw = w >> l, pw = lw * 2;
		memset(cur, 0xee, sizeof(cur));
		bl_get(t, l, lw, lw, cur);
		for (uint32_t y = 0; y < lw; y++) {
			for (uint32_t x = 0; x < lw; x++) {
				for (int c = 0; c < 4; c++) {
					int s = up[((2 * y) * pw + 2 * x) * 4 + c] + up[((2 * y) * pw + 2 * x + 1) * 4 + c] +
					    up[((2 * y + 1) * pw + 2 * x) * 4 + c] + up[((2 * y + 1) * pw + 2 * x + 1) * 4 + c];
					int e = (s + 2) / 4, d = (int)cur[(y * lw + x) * 4 + c] - e;
					d = d < 0 ? -d : d;
					*maxd = d > *maxd ? d : *maxd;
					bad += d > 2;
				}
			}
		}
		memcpy(up, cur, (size_t)lw * lw * 4);
	}
	return bad;
}

static int
cmd_blit(void)
{
	id dev = find_ours();
	if (!dev) {
		printf("umtltest: blit FAIL: no UMMetalDevice\n");
		return 1;
	}
	SEL gsel = sel_registerName("_umtlGuestStats:hostStats:");
	BOOL (*stats)(id, SEL, struct umtl_gstats *, struct umtl_stats *) = (void *)objc_msgSend;
	struct umtl_gstats g0, g1;
	struct umtl_stats h0, h1;
	memset(&h0, 0, sizeof(h0));
	memset(&h1, 0, sizeof(h1));
	int have = stats(dev, gsel, &g0, &h0);
	id a = bl_tex(dev, 70, 32, 16, 1), b = bl_tex(dev, 70, 32, 16, 1), c = bl_tex(dev, 70, 32, 16, 1);
	id d = bl_tex(dev, 70, 32, 16, 3), m = bl_tex(dev, 70, 16, 16, 5), n = bl_tex(dev, 80, 8, 8, 4);
	id q = msg(dev, "newCommandQueue");
	if (!a || !b || !c || !d || !m || !n || !q) {
		printf("umtltest: blit FAIL: textures %p %p %p %p %p %p queue %p\n", (void *)a, (void *)b, (void *)c,
		    (void *)d, (void *)m, (void *)n, (void *)q);
		return 1;
	}
	static uint8_t pa[32 * 16 * 4], pb[32 * 16 * 4], pc[32 * 16 * 4], pd[16 * 8 * 4], pm[16 * 16 * 4], pn[8 * 8 * 4];
	static uint8_t img[32 * 16 * 4];
	bl_fill(pa, 1, 32, 16);
	bl_fill(pb, 2, 32, 16);
	bl_fill(pc, 3, 32, 16);
	bl_fill(pd, 4, 16, 8);
	bl_fill(pm, 5, 16, 16);
	bl_fill(pn, 6, 8, 8);
	bl_put(a, 0, 32, 16, pa);
	bl_put(b, 0, 32, 16, pb);
	bl_put(c, 0, 32, 16, pc);
	bl_put(d, 1, 16, 8, pd);
	bl_put(m, 0, 16, 16, pm);
	bl_put(n, 0, 8, 8, pn);
	id cb = msg(q, "commandBuffer");
	id bl = msg(cb, "blitCommandEncoder");
	void (*copy)(id, SEL, id, uint64_t, uint64_t, MTLOrigin, MTLSize, id, uint64_t, uint64_t, MTLOrigin) =
	    (void *)objc_msgSend;
	SEL cs = sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:"
	    "destinationSlice:destinationLevel:destinationOrigin:");
	copy(bl, cs, a, 0, 0, (MTLOrigin){ 3, 2, 0 }, (MTLSize){ 10, 5, 1 }, b, 0, 0, (MTLOrigin){ 20, 9, 0 });
	((void (*)(id, SEL, id, id))objc_msgSend)(bl, sel_registerName("copyFromTexture:toTexture:"), a, c);
	copy(bl, cs, a, 0, 0, (MTLOrigin){ 8, 4, 0 }, (MTLSize){ 16, 8, 1 }, d, 0, 1, (MTLOrigin){ 0, 0, 0 });
	msg_id(bl, "generateMipmapsForTexture:", m);
	msg_id(bl, "generateMipmapsForTexture:", n);
	msg(bl, "endEncoding");
	/* the bundle's own count of commands it dropped in this command buffer (its int ivar _dropped), before commit */
	Ivar dv = class_getInstanceVariable(object_getClass(cb), "_dropped");
	const char *dty = dv ? ivar_getTypeEncoding(dv) : NULL;
	int gdrop = dty && !strcmp(dty, "i") ? *(const int *)((const char *)cb + ivar_getOffset(dv)) : -1;
	uint64_t t0 = now_ns();
	msg(cb, "commit");
	msg(cb, "waitUntilCompleted");
	uint64_t t1 = now_ns(), st = msg_u64(cb, "status");
	uint32_t badb = 0, badc = 0, badd = 0;
	bl_get(b, 0, 32, 16, img);
	for (uint32_t y = 0; y < 16; y++) {
		for (uint32_t x = 0; x < 32; x++) {
			int in = x >= 20 && x < 30 && y >= 9 && y < 14;
			const uint8_t *want = in ? pa + ((y - 9 + 2) * 32 + (x - 20 + 3)) * 4 : pb + (y * 32 + x) * 4;
			badb += memcmp(img + (y * 32 + x) * 4, want, 4) != 0;
		}
	}
	bl_get(c, 0, 32, 16, img);
	for (uint32_t i = 0; i < 32 * 16; i++) {
		badc += memcmp(img + i * 4, pa + i * 4, 4) != 0;
	}
	bl_get(d, 1, 16, 8, img);
	for (uint32_t y = 0; y < 8; y++) {
		for (uint32_t x = 0; x < 16; x++) {
			badd += memcmp(img + (y * 16 + x) * 4, pa + ((y + 4) * 32 + x + 8) * 4, 4) != 0;
		}
	}
	int maxm = 0, maxn = 0;
	uint32_t badm = bl_mips(m, 16, 5, pm, &maxm), badn = bl_mips(n, 8, 4, pn, &maxn);
	int have1 = stats(dev, gsel, &g1, &h1);
	uint64_t dropped = have && have1 ? h1.ops_dropped - h0.ops_dropped : 0;
	int ok = st == 4 && !badb && !badc && !badd && !badm && !badn && have && have1 && !dropped && gdrop == 0;
	printf("umtltest: blit: status %llu, %.2f ms; region copy %u of 512 texels wrong, whole copy %u of 512, copy to "
	    "level 1 %u of 128; generateMipmaps RGBA8 16x16 levels 1-4: %u of 340 channels off by more than 2/255 "
	    "(largest %d), BGRA8 8x8 levels 1-3: %u of 84 (largest %d); commands the bundle dropped %d; host "
	    "ops_dropped %s%llu; %s\n",
	    (unsigned long long)st, (t1 - t0) / 1e6, badb, badc, badd, badm, maxm, badn, maxn, gdrop,
	    have && have1 ? "" : "(no stats) ", (unsigned long long)dropped, ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
