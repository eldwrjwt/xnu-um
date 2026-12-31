/*
 * umtltest comp [dir]: a compositing suite on CARenderer and our Metal device (#included by umtltest.c, so it shares
 * that file's helpers: still one translation unit, built by build.sh as before).
 *
 * Desktop-like layer trees (overlapping windows, opacity and group opacity, rounded corners with masksToBounds and
 * borders, mask layers, shape layers, text, shadows, backdrop blur, content blur, blend modes, scaled images with
 * linear and trilinear filtering, IOSurface contents and their updates, colour spaces, 2x scale, and a moving layer
 * over 120 frames with partial update rects) are rendered by CARenderer (rendererWithMTLTexture:options:) into
 * private BGRA8 textures of our device, read back on our own queue and checked against a reference:
 *   analytic    the expected composite computed here from the tree (rectangles, rounded-rect and circle distance
 *               functions, bilinear ramps, colour conversion), checked on every pixel outside 1-point edge bands;
 *   cg          the same tree through the software path, -[CALayer renderInContext:] into a CGBitmapContext. It is
 *               only used for a case if it agrees with the analytic expectation (where the case has one) on at
 *               least 99% of the checked pixels; otherwise renderInContext does not support that effect and the
 *               case says "cg: does not support it";
 *   ws          for the plain-windows tree: the same tree in an NSWindow, composited by WindowServer's software
 *               compositor and captured with CGWindowListCreateImage (if that works in the session; the window's
 *               screen rectangle is printed for the host's SCREEN_PNG frames either way);
 *   invariants  where no reference exists (shadow shape, blurs, trilinear minification): properties any correct
 *               implementation has, listed per case.
 * PASS RULE (written on 25 Dec 2026 before the first run; the numbers are in each case's code and printed):
 *   a case passes when (1) every check of its references holds: analytic: 0 wrong pixels outside the edge bands
 *   at its tolerance (3/255 per channel; 4/255 for colour conversion, scaled ramps and blend modes); cg (when it
 *   applies): at most F% of all pixels differ by more than T/255 (F, T per case); invariants: every one holds;
 *   (2) no pipeline, function, library, texture or sampler creation failed during the case, and the host's
 *   draws_skipped, textures_refused and ops_dropped did not grow; (3) no missing layer: a probe point in each
 *   layer shows that layer's expected colour. A case whose API is absent in this macOS is SKIP (not covered).
 *   The suite passes when no case fails. Milliseconds per frame (llvmpipe) are information only.
 *   Changes after the first run (g53), stated as such: (2) also counts the commands our bundle itself dropped
 *   while encoding (each committed command buffer's drop count, read through the recorder; "n/a" with the
 *   recorder off), a tightening; the shadow far point moved from 40 to 36 points below the layer, because 40 is
 *   off the image for layer B (a harness bug, same rule for both layers). After g58: the standard deviations
 *   clamp a variance that rounds a hair below 0 on a uniform region (it printed "std nan" and failed the images
 *   case with the expected uniform 0.502 grey); a harness bug, the rules are unchanged.
 * While it runs it records what CoreAnimation asks of our device: every render/compute pipeline descriptor
 * (functions, formats, blending, sample count), function specialisations, libraries, texture and sampler
 * descriptors, render-pass attachments, every method of our classes called from outside UMMetal (per calling
 * image) and every selector that reached our resolver or our sink (methods we do not implement). UMTL_COMP_NOTRACE=1
 * turns the recorder off. It does not cover SkyLight's own compositor code (WindowServer composites in software
 * here) nor the display-to-accelerator link.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */

double pow(double, double);
#define RTLD_DEFAULT_H ((void *)-2)   /* RTLD_DEFAULT */
double sqrt(double);
int mkdir(const char *, uint16_t);
typedef struct objc_ivar *Ivar;
Ivar class_getInstanceVariable(Class, const char *);
const char *ivar_getTypeEncoding(Ivar);
ptrdiff_t ivar_getOffset(Ivar);

typedef struct { CGFloat a, b, c, d, tx, ty; } CGAffineTransform;
typedef const void *CGPathRef;

/* ---- the recorder */
enum { RT_PSO, RT_CPSO, RT_FN, RT_LIB, RT_TEX, RT_SAMP, RT_PASS, RT_CALL, RT_MISS, RT_N };
static const char *const rt_name[RT_N] = { "render pipeline", "compute pipeline", "function", "library", "texture",
	"sampler", "render pass", "call", "missing" };
#define RT_MAX 600
struct tally {
	char k[300];
	uint32_t n, bad, used;
	int16_t first;
	char why[160];
};
static struct tally *rt_tab[RT_N];
static uint32_t rt_cnt[RT_N];
static os_unfair_lock rt_lk = OS_UNFAIR_LOCK_INIT;
static int rt_case = -1;          /* the case running: first-seen attribution */
static uint32_t rt_fail_case;     /* creation failures since the case started */
static const char *comp_case_name(int i);

static int
rt_add_locked(int t, const char *k, int bad, const char *why)
{
	if (!rt_tab[t]) {
		rt_tab[t] = calloc(RT_MAX, sizeof(struct tally));
		if (!rt_tab[t]) {
			return -1;
		}
	}
	uint32_t i;
	for (i = 0; i < rt_cnt[t] && strcmp(rt_tab[t][i].k, k); i++) {
	}
	if (i == rt_cnt[t]) {
		if (i == RT_MAX) {
			return -1;
		}
		snprintf(rt_tab[t][i].k, sizeof(rt_tab[t][i].k), "%s", k);
		rt_tab[t][i].first = (int16_t)rt_case;
		rt_cnt[t]++;
	}
	struct tally *e = &rt_tab[t][i];
	e->n++;
	if (bad) {
		e->bad++;
		rt_fail_case++;
		if (why && !e->why[0]) {
			snprintf(e->why, sizeof(e->why), "%s", why);
		}
	}
	return (int)i;
}

static int
rt_add(int t, const char *k, int bad, const char *why)
{
	os_unfair_lock_lock(&rt_lk);
	int i = rt_add_locked(t, k, bad, why);
	os_unfair_lock_unlock(&rt_lk);
	return i;
}

static void kcat(char *k, size_t n, const char *f, ...) __attribute__((format(printf, 3, 4)));
static void
kcat(char *k, size_t n, const char *f, ...)
{
	size_t l = strlen(k);
	if (l + 1 >= n) {
		return;
	}
	va_list ap;
	va_start(ap, f);
	vsnprintf(k + l, n - l, f, ap);
	va_end(ap);
}

static void
cstr(id s, char *b, size_t n)
{
	b[0] = 0;
	if (!s || !CFStringGetCString((CFStringRef)s, b, (CFIndex)n, kCFStringEncodingUTF8)) {
		snprintf(b, n, "-");
	}
}

static int
resp(id o, const char *sel)
{
	return o && class_respondsToSelector(object_getClass(o), sel_registerName(sel));
}

static uint64_t
q64(id o, const char *sel)
{
	return resp(o, sel) ? msg_u64(o, sel) : 0;
}

static void
err_str(id err, char *b, size_t n)
{
	snprintf(b, n, "nil, no error object");
	if (err && resp(err, "localizedDescription")) {
		cstr(msg(err, "localizedDescription"), b, n);
	}
}

/* pipeline pointer -> its tally (setRenderPipelineState: counts uses) */
#define PMAP_MAX 2048
static struct { id p; int i; } pmap[PMAP_MAX];
static uint32_t npmap;

static void
pmap_put(id p, int i)
{
	os_unfair_lock_lock(&rt_lk);
	if (npmap < PMAP_MAX) {
		pmap[npmap].p = p;
		pmap[npmap].i = i;
		npmap++;
	}
	os_unfair_lock_unlock(&rt_lk);
}

static void
fn_name(id fn, char *b, size_t n)
{
	cstr(fn && resp(fn, "name") ? msg(fn, "name") : nil, b, n);
}

static void
pso_key(id d, char *k, size_t n)
{
	char vf[96], ff[96];
	fn_name(resp(d, "vertexFunction") ? msg(d, "vertexFunction") : nil, vf, sizeof(vf));
	fn_name(resp(d, "fragmentFunction") ? msg(d, "fragmentFunction") : nil, ff, sizeof(ff));
	snprintf(k, n, "vf %s ff %s", vf, ff);
	id ca = resp(d, "colorAttachments") ? msg(d, "colorAttachments") : nil;
	for (uint64_t i = 0; ca && i < 4; i++) {
		id a = idx(ca, i);
		uint64_t pf = q64(a, "pixelFormat");
		if (!pf) {
			continue;
		}
		if (resp(a, "isBlendingEnabled") && msg_bool(a, "isBlendingEnabled")) {
			kcat(k, n, " c%llu fmt %llu blend rgb %llu/%llu op %llu alpha %llu/%llu op %llu wm %#llx", (unsigned long long)i,
			    (unsigned long long)pf, (unsigned long long)q64(a, "sourceRGBBlendFactor"),
			    (unsigned long long)q64(a, "destinationRGBBlendFactor"), (unsigned long long)q64(a, "rgbBlendOperation"),
			    (unsigned long long)q64(a, "sourceAlphaBlendFactor"),
			    (unsigned long long)q64(a, "destinationAlphaBlendFactor"),
			    (unsigned long long)q64(a, "alphaBlendOperation"), (unsigned long long)q64(a, "writeMask"));
		} else {
			kcat(k, n, " c%llu fmt %llu no-blend wm %#llx", (unsigned long long)i, (unsigned long long)pf,
			    (unsigned long long)q64(a, "writeMask"));
		}
	}
	id vd = resp(d, "vertexDescriptor") ? msg(d, "vertexDescriptor") : nil;
	int nva = 0;
	if (vd && resp(vd, "attributes")) {
		for (uint64_t i = 0; i < 8; i++) {
			nva += q64(idx(msg(vd, "attributes"), i), "format") != 0;
		}
	}
	kcat(k, n, " samples %llu depth %llu stencil %llu%s vertex-attrs %d", (unsigned long long)q64(d, "rasterSampleCount"),
	    (unsigned long long)q64(d, "depthAttachmentPixelFormat"), (unsigned long long)q64(d, "stencilAttachmentPixelFormat"),
	    resp(d, "isAlphaToCoverageEnabled") && msg_bool(d, "isAlphaToCoverageEnabled") ? " alpha-to-coverage" : "", nva);
}

static void
rpso_rec(id d, id p, id err)
{
	char k[300] = "", why[160] = "";
	if (d) {
		pso_key(d, k, sizeof(k));
	} else {
		snprintf(k, sizeof(k), "(no descriptor)");
	}
	if (!p) {
		err_str(err, why, sizeof(why));
	}
	int i = rt_add(RT_PSO, k, !p, why);
	if (p && i >= 0) {
		pmap_put(p, i);
	}
}

static void
cpso_rec(id fn, id d, id p, id err)
{
	char k[300] = "", why[160] = "";
	if (d && resp(d, "computeFunction")) {
		fn = msg(d, "computeFunction");
	}
	snprintf(k, sizeof(k), "fn ");
	fn_name(fn, k + 3, sizeof(k) - 3);
	if (d) {
		kcat(k, sizeof(k), " (descriptor)");
	}
	if (!p) {
		err_str(err, why, sizeof(why));
	}
	rt_add(RT_CPSO, k, !p, why);
}

static IMP o_rp1, o_rp2, o_rp3, o_rp4, o_cp1, o_cp2, o_cp3, o_cp4, o_cp5, o_cp6;

static id
w_rp1(id s, SEL c, id d, id *e)
{
	id err = nil;
	id p = ((id (*)(id, SEL, id, id *))o_rp1)(s, c, d, &err);
	rpso_rec(d, p, err);
	if (e) {
		*e = err;
	}
	return p;
}

static id
w_rp2(id s, SEL c, id d, uint64_t o, id *r, id *e)
{
	id err = nil;
	id p = ((id (*)(id, SEL, id, uint64_t, id *, id *))o_rp2)(s, c, d, o, r, &err);
	rpso_rec(d, p, err);
	if (e) {
		*e = err;
	}
	return p;
}

static void
w_rp3(id s, SEL c, id d, void (^h)(id, id))
{
	((void (*)(id, SEL, id, void (^)(id, id)))o_rp3)(s, c, d, ^(id p, id e) {
		rpso_rec(d, p, e);
		if (h) {
			h(p, e);
		}
	});
}

static void
w_rp4(id s, SEL c, id d, uint64_t o, void (^h)(id, id, id))
{
	((void (*)(id, SEL, id, uint64_t, void (^)(id, id, id)))o_rp4)(s, c, d, o, ^(id p, id r, id e) {
		rpso_rec(d, p, e);
		if (h) {
			h(p, r, e);
		}
	});
}

static id
w_cp1(id s, SEL c, id fn, id *e)
{
	id err = nil;
	id p = ((id (*)(id, SEL, id, id *))o_cp1)(s, c, fn, &err);
	cpso_rec(fn, nil, p, err);
	if (e) {
		*e = err;
	}
	return p;
}

static id
w_cp2(id s, SEL c, id fn, uint64_t o, id *r, id *e)
{
	id err = nil;
	id p = ((id (*)(id, SEL, id, uint64_t, id *, id *))o_cp2)(s, c, fn, o, r, &err);
	cpso_rec(fn, nil, p, err);
	if (e) {
		*e = err;
	}
	return p;
}

static id
w_cp3(id s, SEL c, id d, uint64_t o, id *r, id *e)
{
	id err = nil;
	id p = ((id (*)(id, SEL, id, uint64_t, id *, id *))o_cp3)(s, c, d, o, r, &err);
	cpso_rec(nil, d, p, err);
	if (e) {
		*e = err;
	}
	return p;
}

static void
w_cp4(id s, SEL c, id fn, void (^h)(id, id))
{
	((void (*)(id, SEL, id, void (^)(id, id)))o_cp4)(s, c, fn, ^(id p, id e) {
		cpso_rec(fn, nil, p, e);
		if (h) {
			h(p, e);
		}
	});
}

static void
w_cp5(id s, SEL c, id fn, uint64_t o, void (^h)(id, id, id))
{
	((void (*)(id, SEL, id, uint64_t, void (^)(id, id, id)))o_cp5)(s, c, fn, o, ^(id p, id r, id e) {
		cpso_rec(fn, nil, p, e);
		if (h) {
			h(p, r, e);
		}
	});
}

static void
w_cp6(id s, SEL c, id d, uint64_t o, void (^h)(id, id, id))
{
	((void (*)(id, SEL, id, uint64_t, void (^)(id, id, id)))o_cp6)(s, c, d, o, ^(id p, id r, id e) {
		cpso_rec(nil, d, p, e);
		if (h) {
			h(p, r, e);
		}
	});
}

/* functions: plain, specialised (function constants), from a descriptor */
static IMP o_fn1, o_fn2, o_fn3, o_fn4;

static void
fn_rec(id name, const char *how, id f, id err)
{
	char k[300], why[160] = "";
	cstr(name, k, sizeof(k));
	kcat(k, sizeof(k), "%s", how);
	if (!f) {
		err_str(err, why, sizeof(why));
	}
	rt_add(RT_FN, k, !f, why);
}

static id
w_fn1(id s, SEL c, id name)
{
	id f = ((id (*)(id, SEL, id))o_fn1)(s, c, name);
	fn_rec(name, "", f, nil);
	return f;
}

static id
w_fn2(id s, SEL c, id name, id cv, id *e)
{
	id err = nil;
	id f = ((id (*)(id, SEL, id, id, id *))o_fn2)(s, c, name, cv, &err);
	fn_rec(name, " (function constants)", f, err);
	if (e) {
		*e = err;
	}
	return f;
}

static void
w_fn3(id s, SEL c, id name, id cv, void (^h)(id, id))
{
	((void (*)(id, SEL, id, id, void (^)(id, id)))o_fn3)(s, c, name, cv, ^(id f, id e) {
		fn_rec(name, " (function constants, async)", f, e);
		if (h) {
			h(f, e);
		}
	});
}

static id
w_fn4(id s, SEL c, id d, id *e)
{
	id err = nil;
	id f = ((id (*)(id, SEL, id, id *))o_fn4)(s, c, d, &err);
	id cv = resp(d, "constantValues") ? msg(d, "constantValues") : nil;
	fn_rec(resp(d, "name") ? msg(d, "name") : nil, cv ? " (descriptor, function constants)" : " (descriptor)", f, err);
	if (e) {
		*e = err;
	}
	return f;
}

/* libraries */
static IMP o_lib1, o_lib2, o_lib3, o_lib4;

static void
lib_rec(const char *how, id path, id l, id err)
{
	char k[300], p[240], why[160] = "";
	cstr(path, p, sizeof(p));
	const char *b = strrchr(p, '/');
	snprintf(k, sizeof(k), "%s %s", how, b ? b + 1 : p);
	if (!l) {
		err_str(err, why, sizeof(why));
	}
	rt_add(RT_LIB, k, !l, why);
}

static id
w_lib1(id s, SEL c, id url, id *e)
{
	id err = nil;
	id l = ((id (*)(id, SEL, id, id *))o_lib1)(s, c, url, &err);
	lib_rec("URL", url && resp(url, "path") ? msg(url, "path") : nil, l, err);
	if (e) {
		*e = err;
	}
	return l;
}

static id
w_lib2(id s, SEL c, id path, id *e)
{
	id err = nil;
	id l = ((id (*)(id, SEL, id, id *))o_lib2)(s, c, path, &err);
	lib_rec("file", path, l, err);
	if (e) {
		*e = err;
	}
	return l;
}

static id
w_lib3(id s, SEL c, void *data, id *e)
{
	id err = nil;
	id l = ((id (*)(id, SEL, void *, id *))o_lib3)(s, c, data, &err);
	lib_rec("data", nil, l, err);
	if (e) {
		*e = err;
	}
	return l;
}

static id
w_lib4(id s, SEL c, id bundle, id *e)
{
	id err = nil;
	id l = ((id (*)(id, SEL, id, id *))o_lib4)(s, c, bundle, &err);
	lib_rec("default library of bundle", bundle && resp(bundle, "bundlePath") ? msg(bundle, "bundlePath") : nil, l, err);
	if (e) {
		*e = err;
	}
	return l;
}

/* textures and samplers */
static IMP o_tx1, o_tx2, o_tx3, o_tx4, o_sm1, o_rpe, o_setp;

static void
tex_rec(id d, const char *how, id t)
{
	char k[300];
	snprintf(k, sizeof(k), "%s type %llu fmt %llu%s samples %llu usage %#llx storage %llu", how,
	    (unsigned long long)q64(d, "textureType"), (unsigned long long)q64(d, "pixelFormat"),
	    q64(d, "mipmapLevelCount") > 1 ? " mipmapped" : "", (unsigned long long)q64(d, "sampleCount"),
	    (unsigned long long)q64(d, "usage"), (unsigned long long)q64(d, "storageMode"));
	char why[160];
	snprintf(why, sizeof(why), "nil for %llux%llu", (unsigned long long)q64(d, "width"), (unsigned long long)q64(d, "height"));
	rt_add(RT_TEX, k, !t, why);
}

static id
w_tx1(id s, SEL c, id d)
{
	id t = ((id (*)(id, SEL, id))o_tx1)(s, c, d);
	tex_rec(d, "new", t);
	return t;
}

static id
w_tx2(id s, SEL c, id d, void *surf, uint64_t plane)
{
	id t = ((id (*)(id, SEL, id, void *, uint64_t))o_tx2)(s, c, d, surf, plane);
	tex_rec(d, "IOSurface", t);
	return t;
}

static id
w_tx3(id s, SEL c, id d, uint64_t off, uint64_t bpr)
{
	id t = ((id (*)(id, SEL, id, uint64_t, uint64_t))o_tx3)(s, c, d, off, bpr);
	tex_rec(d, "linear (of a buffer)", t);
	return t;
}

static id
w_tx4(id s, SEL c, uint64_t pf)
{
	id t = ((id (*)(id, SEL, uint64_t))o_tx4)(s, c, pf);
	char k[160];
	snprintf(k, sizeof(k), "view fmt %llu of fmt %llu", (unsigned long long)pf, (unsigned long long)q64(s, "pixelFormat"));
	rt_add(RT_TEX, k, !t, "nil");
	return t;
}

static id
w_sm1(id s, SEL c, id d)
{
	id st = ((id (*)(id, SEL, id))o_sm1)(s, c, d);
	char k[300];
	snprintf(k, sizeof(k), "min %llu mag %llu mip %llu address s %llu t %llu r %llu aniso %llu%s compare %llu",
	    (unsigned long long)q64(d, "minFilter"), (unsigned long long)q64(d, "magFilter"),
	    (unsigned long long)q64(d, "mipFilter"), (unsigned long long)q64(d, "sAddressMode"),
	    (unsigned long long)q64(d, "tAddressMode"), (unsigned long long)q64(d, "rAddressMode"),
	    (unsigned long long)q64(d, "maxAnisotropy"),
	    resp(d, "normalizedCoordinates") && !msg_bool(d, "normalizedCoordinates") ? " pixel-coords" : "",
	    (unsigned long long)q64(d, "compareFunction"));
	rt_add(RT_SAMP, k, !st, "nil");
	return st;
}

static void
att_key(char *k, size_t n, const char *tag, id a)
{
	id t = a && resp(a, "texture") ? msg(a, "texture") : nil;
	if (!t) {
		return;
	}
	kcat(k, n, " %s fmt %llu samples %llu load %llu store %llu%s", tag, (unsigned long long)q64(t, "pixelFormat"),
	    (unsigned long long)q64(t, "sampleCount"), (unsigned long long)q64(a, "loadAction"),
	    (unsigned long long)q64(a, "storeAction"), resp(a, "resolveTexture") && msg(a, "resolveTexture") ? " resolve" : "");
}

static id
w_rpe(id s, SEL c, id rpd)
{
	char k[300] = "pass";
	id ca = resp(rpd, "colorAttachments") ? msg(rpd, "colorAttachments") : nil;
	for (uint64_t i = 0; ca && i < 4; i++) {
		char tag[8];
		snprintf(tag, sizeof(tag), "c%llu", (unsigned long long)i);
		att_key(k, sizeof(k), tag, idx(ca, i));
	}
	att_key(k, sizeof(k), "depth", resp(rpd, "depthAttachment") ? msg(rpd, "depthAttachment") : nil);
	att_key(k, sizeof(k), "stencil", resp(rpd, "stencilAttachment") ? msg(rpd, "stencilAttachment") : nil);
	id e = ((id (*)(id, SEL, id))o_rpe)(s, c, rpd);
	rt_add(RT_PASS, k, !e, "nil encoder");
	return e;
}

static void
w_setp(id s, SEL c, id p)
{
	os_unfair_lock_lock(&rt_lk);
	for (uint32_t i = npmap; i-- > 0;) {
		if (pmap[i].p == p) {
			rt_tab[RT_PSO][pmap[i].i].used++;
			break;
		}
	}
	os_unfair_lock_unlock(&rt_lk);
	((void (*)(id, SEL, id))o_setp)(s, c, p);
}

/* commands our bundle dropped while encoding (its int _dropped per command buffer), summed at commit */
static IMP o_commit;
static ptrdiff_t drop_off = -1;
static uint64_t rt_dropped;
static void
w_commit(id s, SEL c)
{
	if (drop_off >= 0) {
		__atomic_add_fetch(&rt_dropped, (uint64_t)*(const int *)((const char *)s + drop_off), __ATOMIC_RELAXED);
	}
	((void (*)(id, SEL))o_commit)(s, c);
}

/* every method of our classes: one trampoline entry per class (the class index in r10) that saves the argument
   registers, asks comp_hit for the original IMP (and counts the call), restores them and jumps there. Methods that
   return structs are left alone (their hidden return pointer shifts the arguments). */
#define TR_MAX 40
#define TRE(n) ".globl _comp_tr" #n "\n.private_extern _comp_tr" #n "\n_comp_tr" #n ":\n\tmovl $" #n ", %r10d\n" \
	"\tjmp _comp_tr_common\n"
__asm__(".text\n"
	TRE(0) TRE(1) TRE(2) TRE(3) TRE(4) TRE(5) TRE(6) TRE(7) TRE(8) TRE(9) TRE(10) TRE(11) TRE(12) TRE(13) TRE(14)
	TRE(15) TRE(16) TRE(17) TRE(18) TRE(19) TRE(20) TRE(21) TRE(22) TRE(23) TRE(24) TRE(25) TRE(26) TRE(27) TRE(28)
	TRE(29) TRE(30) TRE(31) TRE(32) TRE(33) TRE(34) TRE(35) TRE(36) TRE(37) TRE(38) TRE(39)
	".p2align 4\n_comp_tr_common:\n"
	"\tpushq %rbp\n\tmovq %rsp, %rbp\n\tsubq $208, %rsp\n"
	"\tmovq %rdi, 0(%rsp)\n\tmovq %rsi, 8(%rsp)\n\tmovq %rdx, 16(%rsp)\n\tmovq %rcx, 24(%rsp)\n"
	"\tmovq %r8, 32(%rsp)\n\tmovq %r9, 40(%rsp)\n\tmovq %rax, 48(%rsp)\n"
	"\tmovdqu %xmm0, 64(%rsp)\n\tmovdqu %xmm1, 80(%rsp)\n\tmovdqu %xmm2, 96(%rsp)\n\tmovdqu %xmm3, 112(%rsp)\n"
	"\tmovdqu %xmm4, 128(%rsp)\n\tmovdqu %xmm5, 144(%rsp)\n\tmovdqu %xmm6, 160(%rsp)\n\tmovdqu %xmm7, 176(%rsp)\n"
	"\tmovl %r10d, %edx\n\tmovq 8(%rbp), %rcx\n\tmovq 16(%rsp), %r8\n"
	"\tcallq _comp_hit\n\tmovq %rax, %r11\n"
	"\tmovq 0(%rsp), %rdi\n\tmovq 8(%rsp), %rsi\n\tmovq 16(%rsp), %rdx\n\tmovq 24(%rsp), %rcx\n"
	"\tmovq 32(%rsp), %r8\n\tmovq 40(%rsp), %r9\n\tmovq 48(%rsp), %rax\n"
	"\tmovdqu 64(%rsp), %xmm0\n\tmovdqu 80(%rsp), %xmm1\n\tmovdqu 96(%rsp), %xmm2\n\tmovdqu 112(%rsp), %xmm3\n"
	"\tmovdqu 128(%rsp), %xmm4\n\tmovdqu 144(%rsp), %xmm5\n\tmovdqu 160(%rsp), %xmm6\n\tmovdqu 176(%rsp), %xmm7\n"
	"\tmovq %rbp, %rsp\n\tpopq %rbp\n\tjmpq *%r11\n");
#define TRX(n) extern void comp_tr##n(void);
TRX(0) TRX(1) TRX(2) TRX(3) TRX(4) TRX(5) TRX(6) TRX(7) TRX(8) TRX(9) TRX(10) TRX(11) TRX(12) TRX(13) TRX(14) TRX(15)
TRX(16) TRX(17) TRX(18) TRX(19) TRX(20) TRX(21) TRX(22) TRX(23) TRX(24) TRX(25) TRX(26) TRX(27) TRX(28) TRX(29)
TRX(30) TRX(31) TRX(32) TRX(33) TRX(34) TRX(35) TRX(36) TRX(37) TRX(38) TRX(39)
static void (*const tr_ent[TR_MAX])(void) = {
	comp_tr0, comp_tr1, comp_tr2, comp_tr3, comp_tr4, comp_tr5, comp_tr6, comp_tr7, comp_tr8, comp_tr9, comp_tr10,
	comp_tr11, comp_tr12, comp_tr13, comp_tr14, comp_tr15, comp_tr16, comp_tr17, comp_tr18, comp_tr19, comp_tr20,
	comp_tr21, comp_tr22, comp_tr23, comp_tr24, comp_tr25, comp_tr26, comp_tr27, comp_tr28, comp_tr29, comp_tr30,
	comp_tr31, comp_tr32, comp_tr33, comp_tr34, comp_tr35, comp_tr36, comp_tr37, comp_tr38, comp_tr39,
};

#define IMG_MAX 48
struct trm {
	SEL sel;
	IMP orig;
	int16_t ti[IMG_MAX];   /* tally index per calling image, -1 = not yet */
};
static struct {
	const char *name;
	int meta;
	struct trm *m;
	uint32_t n;
} trc[TR_MAX];
static uint32_t ntrc;
static char img_name[IMG_MAX][48];
static uintptr_t img_base[IMG_MAX];
static uint32_t nimg;
static int img_self = -2;    /* UMMetal's own image: its internal calls are not counted */
static struct { uintptr_t ret; int16_t img; } rcache[4096];
static SEL sel_fwd;

static int
img_of(uintptr_t ret)
{
	uint32_t h = (uint32_t)((ret >> 1) * 2654435761u) & 4095;
	if (rcache[h].ret == ret) {
		return rcache[h].img;
	}
	Dl_info di;
	memset(&di, 0, sizeof(di));
	int im = -1;
	if (dladdr((void *)ret, &di) && di.dli_fname) {
		uintptr_t b = (uintptr_t)di.dli_fbase;
		for (uint32_t i = 0; i < nimg && im < 0; i++) {
			if (img_base[i] == b) {
				im = (int)i;
			}
		}
		if (im < 0 && nimg < IMG_MAX) {
			const char *s = strrchr(di.dli_fname, '/');
			im = (int)nimg;
			img_base[nimg] = b;
			snprintf(img_name[nimg], sizeof(img_name[nimg]), "%s", s ? s + 1 : di.dli_fname);
			if (!strcmp(img_name[nimg], "UMMetal")) {
				img_self = im;
			}
			nimg++;
		}
	}
	rcache[h].ret = ret;
	rcache[h].img = (int16_t)im;
	return im;
}

static uintptr_t
comp_none(void)
{
	return 0;
}

IMP comp_hit(id self, SEL sel, uint32_t k, uintptr_t ret, uintptr_t a2);
IMP
comp_hit(id self, SEL sel, uint32_t k, uintptr_t ret, uintptr_t a2)
{
	(void)self;
	struct trm *m = NULL;
	if (k < ntrc) {
		for (uint32_t i = 0; i < trc[k].n; i++) {
			if (trc[k].m[i].sel == sel) {
				m = &trc[k].m[i];
				break;
			}
		}
	}
	if (!m) {
		return (IMP)comp_none;   /* cannot happen: only installed methods come here */
	}
	char key[300];
	if (trc[k].meta || sel == sel_fwd) {
		/* +resolveInstanceMethod: (asked for a method the class lacks: Metal's optional-method probes too) and
		   -forwardingTargetForSelector: (sent, unimplemented: our sink answers 0) */
		snprintf(key, sizeof(key), "%s -[%s %s]", trc[k].meta ? "asked (resolver)" : "sent, unimplemented (sink)",
		    trc[k].name, a2 ? sel_getName((SEL)a2) : "?");
		rt_add(RT_MISS, key, 0, NULL);
		return m->orig;
	}
	os_unfair_lock_lock(&rt_lk);
	int im = img_of(ret);
	if (im != img_self) {
		int t = im >= 0 ? m->ti[im] : -1;
		if (t < 0) {
			snprintf(key, sizeof(key), "-[%s %s] from %s", trc[k].name, sel_getName(sel), im >= 0 ? img_name[im] : "?");
			t = rt_add_locked(RT_CALL, key, 0, NULL);
			if (im >= 0) {
				m->ti[im] = (int16_t)t;
			}
		} else {
			rt_tab[RT_CALL][t].n++;
		}
	}
	os_unfair_lock_unlock(&rt_lk);
	return m->orig;
}

static int
tr_skip(const char *s)
{
	static const char *const no[] = { "retain", "release", "autorelease", "retainCount", "respondsToSelector:",
		"isKindOfClass:", "isMemberOfClass:", "conformsToProtocol:", "class", "methodSignatureForSelector:",
		"forwardInvocation:", ".cxx_destruct", "isEqual:", "hash", "description", "debugDescription",
		"_umtlGuestStats:hostStats:", "load", "initialize", "allowsWeakReference", "retainWeakReference" };
	for (unsigned i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
		if (!strcmp(s, no[i])) {
			return 1;
		}
	}
	return 0;
}

static void
tr_class(const char *name, int meta)
{
	Class c = objc_getClass(name);
	if (!c || ntrc >= TR_MAX) {
		return;
	}
	if (meta) {
		c = object_getClass((id)c);
	}
	unsigned n = 0;
	Method *ml = class_copyMethodList(c, &n);
	struct trm *t = calloc(n ? n : 1, sizeof(*t));
	if (!ml || !t) {
		return;
	}
	uint32_t k = ntrc, u = 0;
	Method use[1024];
	for (unsigned i = 0; i < n && u < 1024; i++) {
		const char *s = sel_getName(method_getName(ml[i])), *ty = method_getTypeEncoding(ml[i]);
		if (meta ? strcmp(s, "resolveInstanceMethod:") != 0 : (tr_skip(s) || !ty || ty[0] == '{' || ty[0] == '(')) {
			continue;
		}
		t[u].sel = method_getName(ml[i]);
		t[u].orig = method_getImplementation(ml[i]);
		for (int j = 0; j < IMG_MAX; j++) {
			t[u].ti[j] = -1;
		}
		use[u++] = ml[i];
	}
	trc[k].name = name;
	trc[k].meta = meta;
	trc[k].m = t;
	trc[k].n = u;
	ntrc++;
	for (uint32_t i = 0; i < u; i++) {
		method_setImplementation(use[i], (IMP)tr_ent[k]);
	}
	free(ml);
}

static void
wrap(const char *cls, const char *sel, IMP w, IMP *orig)
{
	Class c = objc_getClass(cls);
	Method m = c ? class_getInstanceMethod(c, sel_registerName(sel)) : NULL;
	if (m) {
		*orig = method_getImplementation(m);
		method_setImplementation(m, w);
	}
}

static void
rec_install(void)
{
	sel_fwd = sel_registerName("forwardingTargetForSelector:");
	/* the specific wrappers first; the class trampolines then wrap them (and count the calls) */
	wrap("UMMetalDevice", "newRenderPipelineStateWithDescriptor:error:", (IMP)w_rp1, &o_rp1);
	wrap("UMMetalDevice", "newRenderPipelineStateWithDescriptor:options:reflection:error:", (IMP)w_rp2, &o_rp2);
	wrap("UMMetalDevice", "newRenderPipelineStateWithDescriptor:completionHandler:", (IMP)w_rp3, &o_rp3);
	wrap("UMMetalDevice", "newRenderPipelineStateWithDescriptor:options:completionHandler:", (IMP)w_rp4, &o_rp4);
	wrap("UMMetalDevice", "newComputePipelineStateWithFunction:error:", (IMP)w_cp1, &o_cp1);
	wrap("UMMetalDevice", "newComputePipelineStateWithFunction:options:reflection:error:", (IMP)w_cp2, &o_cp2);
	wrap("UMMetalDevice", "newComputePipelineStateWithDescriptor:options:reflection:error:", (IMP)w_cp3, &o_cp3);
	wrap("UMMetalDevice", "newComputePipelineStateWithFunction:completionHandler:", (IMP)w_cp4, &o_cp4);
	wrap("UMMetalDevice", "newComputePipelineStateWithFunction:options:completionHandler:", (IMP)w_cp5, &o_cp5);
	wrap("UMMetalDevice", "newComputePipelineStateWithDescriptor:options:completionHandler:", (IMP)w_cp6, &o_cp6);
	wrap("UMMetalLibrary", "newFunctionWithName:", (IMP)w_fn1, &o_fn1);
	wrap("UMMetalLibrary", "newFunctionWithName:constantValues:error:", (IMP)w_fn2, &o_fn2);
	wrap("UMMetalLibrary", "newFunctionWithName:constantValues:completionHandler:", (IMP)w_fn3, &o_fn3);
	wrap("UMMetalLibrary", "newFunctionWithDescriptor:error:", (IMP)w_fn4, &o_fn4);
	wrap("UMMetalDevice", "newLibraryWithURL:error:", (IMP)w_lib1, &o_lib1);
	wrap("UMMetalDevice", "newLibraryWithFile:error:", (IMP)w_lib2, &o_lib2);
	wrap("UMMetalDevice", "newLibraryWithData:error:", (IMP)w_lib3, &o_lib3);
	wrap("UMMetalDevice", "newDefaultLibraryWithBundle:error:", (IMP)w_lib4, &o_lib4);
	wrap("UMMetalDevice", "newTextureWithDescriptor:", (IMP)w_tx1, &o_tx1);
	wrap("UMMetalDevice", "newTextureWithDescriptor:iosurface:plane:", (IMP)w_tx2, &o_tx2);
	wrap("UMMetalBuffer", "newTextureWithDescriptor:offset:bytesPerRow:", (IMP)w_tx3, &o_tx3);
	wrap("UMMetalTexture", "newTextureViewWithPixelFormat:", (IMP)w_tx4, &o_tx4);
	wrap("UMMetalDevice", "newSamplerStateWithDescriptor:", (IMP)w_sm1, &o_sm1);
	wrap("UMMetalCommandBuffer", "renderCommandEncoderWithDescriptor:", (IMP)w_rpe, &o_rpe);
	wrap("UMMetalRenderEncoder", "setRenderPipelineState:", (IMP)w_setp, &o_setp);
	Class cbc = objc_getClass("UMMetalCommandBuffer");
	Ivar dv = cbc ? class_getInstanceVariable(cbc, "_dropped") : NULL;
	const char *dty = dv ? ivar_getTypeEncoding(dv) : NULL;
	if (dty && !strcmp(dty, "i")) {
		wrap("UMMetalCommandBuffer", "commit", (IMP)w_commit, &o_commit);
		drop_off = o_commit ? ivar_getOffset(dv) : -1;
	}
	static const char *const cls[] = { "UMMetalDevice", "UMMetalCommandQueue", "UMMetalCommandBuffer", "UMMetalEncoder",
		"UMMetalRenderEncoder", "UMMetalBlitEncoder", "UMMetalComputeEncoder", "UMMetalResource", "UMMetalBuffer",
		"UMMetalTexture", "UMMetalLibrary", "UMMetalFunction", "UMMetalRenderPipelineState",
		"UMMetalComputePipelineState", "UMMetalSamplerState", "UMMetalDepthStencilState", "UMMetalHeap" };
	for (unsigned i = 0; i < sizeof(cls) / sizeof(cls[0]); i++) {
		tr_class(cls[i], 0);
		tr_class(cls[i], 1);
	}
	uint32_t nm = 0;
	for (uint32_t i = 0; i < ntrc; i++) {
		nm += trc[i].n;
	}
	printf("umtltest: comp: recorder on: %u methods of %u UMMetal classes (and their resolvers) counted\n", nm, ntrc / 2);
}

static void
rec_print(void)
{
	static const int order[] = { RT_PSO, RT_CPSO, RT_FN, RT_LIB, RT_TEX, RT_SAMP, RT_PASS, RT_MISS, RT_CALL };
	for (unsigned o = 0; o < sizeof(order) / sizeof(order[0]); o++) {
		int t = order[o];
		uint32_t tot = 0, bad = 0;
		for (uint32_t i = 0; i < rt_cnt[t]; i++) {
			tot += rt_tab[t][i].n;
			bad += rt_tab[t][i].bad;
		}
		printf("umtltest: comp record: %s: %u distinct, %u total, %u failed%s\n", rt_name[t], rt_cnt[t], tot, bad,
		    rt_cnt[t] == RT_MAX ? " (table full)" : "");
		for (uint32_t i = 0; i < rt_cnt[t]; i++) {
			struct tally *e = &rt_tab[t][i];
			char u[32] = "";
			if (t == RT_PSO) {
				snprintf(u, sizeof(u), ", bound %u", e->used);
			}
			printf("umtltest: comp %s [%ux%s, first %s]%s %s%s%s\n", rt_name[t], e->n, u, comp_case_name(e->first),
			    e->bad ? " FAILED" : "", e->k, e->bad ? ": " : "", e->bad ? e->why : "");
		}
	}
	fflush(stdout);
}

/* ---- the suite */
static struct {
	id dev, q, buf;
	Class L, T;
	CGColorSpaceRef srgb, p3, lin;
	CGColorRef (*color)(CGColorSpaceRef, const CGFloat *);
	CGContextRef (*bmctx)(void *, size_t, size_t, size_t, size_t, CGColorSpaceRef, uint32_t);
	CGImageRef (*bmimg)(CGContextRef);
	void (*ctx_release)(CGContextRef);
	CGPathRef (*ellipse)(CGRect, const CGAffineTransform *);
	CGPathRef (*rectpath)(CGRect, const CGAffineTransform *);
	double (*media_time)(void);
	id nearest, linear, trilinear, cs_key;
	const char *dir;
	int flipped;
	uint8_t *img, *ref, *win;    /* 512x512 BGRA each, row 0 = top */
	void *ios;
} C;

static double
clamp01(double v)
{
	return v < 0 ? 0 : v > 1 ? 1 : v;
}

static double
dabs(double v)
{
	return v < 0 ? -v : v;
}

static double
srgb_dec(double c)
{
	return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

static double
srgb_enc(double l)
{
	l = clamp01(l);
	return l <= 0.0031308 ? l * 12.92 : 1.055 * pow(l, 1 / 2.4) - 0.055;
}

/* Display P3 -> sRGB (both D65, the sRGB transfer function): linear matrix */
static void
p3_to_srgb(const double p[3], double out[3])
{
	static const double m[3][3] = { { 1.2249401, -0.2249404, 0 }, { -0.0420569, 1.0420571, 0 },
		{ -0.0196376, -0.0786361, 1.0982735 } };
	double l[3] = { srgb_dec(p[0]), srgb_dec(p[1]), srgb_dec(p[2]) };
	for (int i = 0; i < 3; i++) {
		out[i] = srgb_enc(m[i][0] * l[0] + m[i][1] * l[1] + m[i][2] * l[2]);
	}
}

static void
tx_begin(void)
{
	msg((id)C.T, "begin");
	((void (*)(id, SEL, BOOL))objc_msgSend)((id)C.T, sel_registerName("setDisableActions:"), 1);
}

static void
tx_end(void)
{
	msg((id)C.T, "commit");
	msg((id)C.T, "flush");
}

static id
rgb(CGColorSpaceRef sp, double r, double g, double b, double a)
{
	const CGFloat v[4] = { r, g, b, a };
	return (id)C.color(sp, v);
}

static void
setf(id o, const char *sel, double v)
{
	((void (*)(id, SEL, double))objc_msgSend)(o, sel_registerName(sel), v);
}

static void
setfl(id o, const char *sel, float v)
{
	((void (*)(id, SEL, float))objc_msgSend)(o, sel_registerName(sel), v);
}

static void
setb(id o, const char *sel, int v)
{
	((void (*)(id, SEL, BOOL))objc_msgSend)(o, sel_registerName(sel), (BOOL)v);
}

static id
lay(id parent, const char *cls, double x, double y, double w, double h)
{
	Class k = objc_getClass(cls);
	id l = k ? msg((id)k, "layer") : nil;
	if (!l) {
		return nil;
	}
	msg_rect(l, "setFrame:", (CGRect){ { x, y }, { w, h } });
	if (parent) {
		msg_id(parent, "addSublayer:", l);
	}
	return l;
}

static id
solid(id parent, double x, double y, double w, double h, double r, double g, double b)
{
	id l = lay(parent, "CALayer", x, y, w, h);
	msg_id(l, "setBackgroundColor:", rgb(C.srgb, r, g, b, 1));
	return l;
}

static CGImageRef
mkimg(uint32_t *px, uint32_t w, uint32_t h, CGColorSpaceRef sp)
{
	CGContextRef ctx = C.bmctx(px, w, h, 8, w * 4, sp, 0x2002);
	CGImageRef im = ctx ? C.bmimg(ctx) : NULL;
	if (ctx) {
		C.ctx_release(ctx);
	}
	return im;
}

/* expected composites: rectangles composited in order (source over, in the encoded space, as CA blends 8-bit
   targets: cmd_ca's opacity case checks that), edges within EB points of a rectangle side skipped */
#define EB 1.0
struct crect {
	double x, y, w, h, c[3], a;
};
static struct crect cr[48];
static int ncr;

static void
cr_add(double x, double y, double w, double h, double r, double g, double b, double a)
{
	if (ncr < 48) {
		cr[ncr++] = (struct crect){ x, y, w, h, { r, g, b }, a };
	}
}

static void
cr_border(double x, double y, double w, double h, double bw, double r, double g, double b)
{
	cr_add(x, y, w, bw, r, g, b, 1);
	cr_add(x, y + h - bw, w, bw, r, g, b, 1);
	cr_add(x, y, bw, h, r, g, b, 1);
	cr_add(x + w - bw, y, bw, h, r, g, b, 1);
}

static int
near_side(double v, double a, double b)
{
	return dabs(v - a) < EB || dabs(v - b) < EB;
}

/* 1 inside; *edge set when the point is within EB of a side of the rectangle */
static int
in_rect(double x, double y, double x0, double y0, double w, double h, int *edge)
{
	double x1 = x0 + w, y1 = y0 + h;
	if ((near_side(x, x0, x1) && y > y0 - EB && y < y1 + EB) || (near_side(y, y0, y1) && x > x0 - EB && x < x1 + EB)) {
		*edge = 1;
	}
	return x >= x0 && x < x1 && y >= y0 && y < y1;
}

static void
over(double c[3], const double s[3], double a)
{
	for (int i = 0; i < 3; i++) {
		c[i] = c[i] * (1 - a) + s[i] * a;
	}
}

static int
exp_rects(double x, double y, double c[3])
{
	int e = 0;
	memcpy(c, cr[0].c, sizeof(cr[0].c));
	for (int i = 1; i < ncr; i++) {
		if (in_rect(x, y, cr[i].x, cr[i].y, cr[i].w, cr[i].h, &e)) {
			over(c, cr[i].c, cr[i].a);
		}
	}
	return !e;
}

typedef int (*comp_exp)(double x, double y, double c[3]);

static int
px_diff(const uint8_t *p, const double c[3])
{
	const int want[3] = { unorm8(clamp01(c[2])), unorm8(clamp01(c[1])), unorm8(clamp01(c[0])) };
	int d = 0;
	for (int i = 0; i < 3; i++) {
		int v = p[i] - want[i];
		v = v < 0 ? -v : v;
		d = v > d ? v : d;
	}
	return d;
}

/* wrong pixels (channel difference > tol) against an expectation, every step-th pixel; img row 0 = top */
static uint64_t
comp_check(const uint8_t *img, uint32_t w, uint32_t h, double s, comp_exp e, int tol, int step, uint64_t *checked,
    const char *tag)
{
	uint64_t bad = 0, n = 0;
	for (uint32_t y = 0; y < h; y += step) {
		for (uint32_t x = 0; x < w; x += step) {
			double c[3];
			if (!e((x + 0.5) / s, (h - y - 0.5) / s, c)) {
				continue;
			}
			const uint8_t *p = img + 4 * (y * w + x);
			n++;
			if (px_diff(p, c) > tol) {
				if (bad < 3 && tag) {
					printf("umtltest: comp %s: px (%u,%u) [layer %.1f,%.1f] BGRA %u,%u,%u,%u want %u,%u,%u\n", tag, x, y,
					    (x + 0.5) / s, (h - y - 0.5) / s, p[0], p[1], p[2], p[3], unorm8(clamp01(c[2])),
					    unorm8(clamp01(c[1])), unorm8(clamp01(c[0])));
				}
				bad++;
			}
		}
	}
	if (checked) {
		*checked = n;
	}
	return bad;
}

/* layer probes: points (layer coordinates) where one layer's colour must show */
struct probe {
	const char *layer;
	double x, y;
};

static int
comp_probes(const uint8_t *img, uint32_t w, uint32_t h, double s, comp_exp e, const struct probe *pr, int n, int tol,
    char *note, size_t nn)
{
	int ok = 0;
	for (int i = 0; i < n; i++) {
		double c[3];
		int px = (int)(pr[i].x * s), py = (int)(h - pr[i].y * s);
		if (px < 0 || py < 0 || px >= (int)w || py >= (int)h) {
			continue;
		}
		e(pr[i].x, pr[i].y, c);
		if (px_diff(img + 4 * (py * (int)w + px), c) <= tol) {
			ok++;
		} else {
			kcat(note, nn, " missing:%s", pr[i].layer);
		}
	}
	return ok;
}

struct cmpres {
	uint64_t n, over;
	int maxd;
	double mean;
};

static void
comp_diff(const uint8_t *a, const uint8_t *b, size_t npx, int tol, struct cmpres *r)
{
	memset(r, 0, sizeof(*r));
	double sum = 0;
	for (size_t i = 0; i < npx; i++) {
		int d = 0;
		for (int k = 0; k < 4; k++) {
			int v = a[4 * i + k] - b[4 * i + k];
			v = v < 0 ? -v : v;
			d = v > d ? v : d;
		}
		sum += d;
		r->maxd = d > r->maxd ? d : r->maxd;
		r->over += d > tol;
	}
	r->n = npx;
	r->mean = npx ? sum / npx : 0;
}

static void
comp_ppm(const char *name, const char *what, const uint8_t *img, uint32_t w, uint32_t h)
{
	char p[512];
	snprintf(p, sizeof(p), "%s/%s-%s.ppm", C.dir, name, what);
	FILE *fp = fopen(p, "wb");
	if (!fp) {
		return;
	}
	fprintf(fp, "P6\n%u %u\n255\n", w, h);
	uint8_t row[512 * 3];
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			row[3 * x] = img[4 * (y * w + x) + 2];
			row[3 * x + 1] = img[4 * (y * w + x) + 1];
			row[3 * x + 2] = img[4 * (y * w + x)];
		}
		fwrite(row, 1, w * 3, fp);
	}
	fclose(fp);
}

/* one CARenderer on a new private w x h BGRA8 render target of our device */
struct comp_tgt {
	uint32_t w, h;
	id tex, rnd;
};

static int
comp_target(struct comp_tgt *t, id root, uint32_t w, uint32_t h)
{
	t->w = w;
	t->h = h;
	t->tex = ((id (*)(id, SEL, id))objc_msgSend)(C.dev, sel_registerName("newTextureWithDescriptor:"),
	    tex_desc(80, w, h, 5, 2));
	const void *k[1] = { C.cs_key }, *v[1] = { C.srgb };
	CFDictionaryRef opts = CFDictionaryCreate(kCFAllocatorDefault, k, v, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	t->rnd = t->tex ? ((id (*)(id, SEL, id, id))objc_msgSend)((id)objc_getClass("CARenderer"),
	    sel_registerName("rendererWithMTLTexture:options:"), t->tex, (id)opts) : nil;
	CFRelease(opts);
	if (!t->rnd) {
		return 0;
	}
	msg(t->rnd, "retain");
	tx_begin();
	msg_id(t->rnd, "setLayer:", root);
	msg_rect(t->rnd, "setBounds:", (CGRect){ { 0, 0 }, { w, h } });
	tx_end();
	return 1;
}

static void
comp_untarget(struct comp_tgt *t)
{
	if (t->rnd) {
		tx_begin();
		msg_id(t->rnd, "setLayer:", nil);
		tx_end();
		msg(t->rnd, "release");
	}
	if (t->tex) {
		msg(t->tex, "release");
	}
	t->rnd = t->tex = nil;
}

/* one frame: CA's calls, then a readback blit on our queue (ordered after CA's work); out: row 0 = top.
   Returns the frame's ms; *ca_ms the part in CA's calls. */
static double
comp_frame(struct comp_tgt *t, CGRect upd, uint8_t *out, double *ca_ms)
{
	uint64_t fs = now_ns();
	((void (*)(id, SEL, double, void *))objc_msgSend)(t->rnd, sel_registerName("beginFrameAtTime:timeStamp:"),
	    C.media_time(), NULL);
	msg_rect(t->rnd, "addUpdateRect:", upd);
	msg(t->rnd, "render");
	msg(t->rnd, "endFrame");
	uint64_t fc = now_ns();
	id cb = msg(C.q, "commandBuffer");
	id bl = msg(cb, "blitCommandEncoder");
	((void (*)(id, SEL, id, uint64_t, uint64_t, MTLOrigin, MTLSize, id, uint64_t, uint64_t, uint64_t))objc_msgSend)(bl,
	    sel_registerName("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:"
	    "destinationBytesPerRow:destinationBytesPerImage:"), t->tex, 0, 0, (MTLOrigin){ 0, 0, 0 },
	    (MTLSize){ t->w, t->h, 1 }, C.buf, 0, t->w * 4, t->w * t->h * 4);
	msg(bl, "endEncoding");
	msg(cb, "commit");
	msg(cb, "waitUntilCompleted");
	uint64_t fe = now_ns();
	const uint8_t *bp = (const uint8_t *)msg(C.buf, "contents");
	for (uint32_t y = 0; y < t->h; y++) {
		memcpy(out + y * t->w * 4, bp + (C.flipped ? t->h - 1 - y : y) * t->w * 4, t->w * 4);
	}
	if (ca_ms) {
		*ca_ms = (fc - fs) / 1e6;
	}
	return (fe - fs) / 1e6;
}

struct comp_res {
	int pass, skip;
	char note[1400];
	double first_ms, ms, ms_max, ca_ms;
	int frames;
	uint32_t w, h;
};

/* a static tree: frames frames over the whole target (the first one untimed: pipelines and uploads land there) */
static int
comp_static(id root, uint32_t w, uint32_t h, int frames, struct comp_res *r)
{
	struct comp_tgt t;
	memset(&t, 0, sizeof(t));
	if (!comp_target(&t, root, w, h)) {
		kcat(r->note, sizeof(r->note), " no CARenderer on a %ux%u texture of our device", w, h);
		comp_untarget(&t);
		return 0;
	}
	double sum = 0, mx = 0, cas = 0;
	for (int f = 0; f < frames; f++) {
		double ca = 0, ms = comp_frame(&t, (CGRect){ { 0, 0 }, { w, h } }, C.img, &ca);
		if (!f) {
			r->first_ms = ms;
		} else {
			sum += ms;
			cas += ca;
			mx = ms > mx ? ms : mx;
		}
	}
	r->frames = frames - 1;
	r->ms = r->frames ? sum / r->frames : 0;
	r->ca_ms = r->frames ? cas / r->frames : 0;
	r->ms_max = mx;
	r->w = w;
	r->h = h;
	comp_untarget(&t);
	return 1;
}

static int
comp_cg(id root, uint32_t w, uint32_t h, uint8_t *out)
{
	memset(out, 0, (size_t)w * h * 4);
	CGContextRef ctx = C.bmctx(out, w, h, 8, w * 4, C.srgb, 0x2002);
	if (!ctx) {
		return 0;
	}
	((void (*)(id, SEL, CGContextRef))objc_msgSend)(root, sel_registerName("renderInContext:"), ctx);
	C.ctx_release(ctx);
	return 1;
}

/* analytic check of our render, then the cg reference: valid when it agrees with the analytic expectation on 99% of
   the checked pixels; then at most fmax of all pixels may differ from ours by more than tol */
static int
comp_judge(const char *name, uint32_t w, uint32_t h, double s, comp_exp e, int atol, id cgroot, int ctol, double fmax,
    const struct probe *pr, int npr, struct comp_res *r)
{
	int ok = 1;
	uint64_t n = 0, bad = 0;
	if (e) {
		bad = comp_check(C.img, w, h, s, e, atol, 1, &n, name);
		kcat(r->note, sizeof(r->note), " analytic %llu of %llu wrong (tol %d)", (unsigned long long)bad,
		    (unsigned long long)n, atol);
		ok &= !bad && n > 0;
		if (pr && npr) {
			int po = comp_probes(C.img, w, h, s, e, pr, npr, atol + 2, r->note, sizeof(r->note));
			kcat(r->note, sizeof(r->note), "; layers %d/%d", po, npr);
			ok &= po == npr;
		}
	}
	comp_ppm(name, "ca", C.img, w, h);
	if (cgroot && comp_cg(cgroot, w, h, C.ref)) {
		comp_ppm(name, "cg", C.ref, w, h);
		int valid = 1;
		if (e) {
			uint64_t cn = 0, cb = comp_check(C.ref, w, h, s, e, atol, 1, &cn, NULL);
			valid = cn > 0 && cb * 100 <= cn;
			kcat(r->note, sizeof(r->note), "; cg vs analytic %llu of %llu wrong", (unsigned long long)cb,
			    (unsigned long long)cn);
		}
		if (valid) {
			struct cmpres d;
			comp_diff(C.img, C.ref, (size_t)w * h, ctol, &d);
			double f = 100.0 * d.over / (d.n ? d.n : 1);
			int dok = f <= fmax;
			kcat(r->note, sizeof(r->note), "; cg: %.2f%% of pixels over %d (max %d, mean %.2f), rule <= %.1f%% %s", f, ctol,
			    d.maxd, d.mean, fmax, dok ? "ok" : "EXCEEDED");
			ok &= dok;
		} else {
			kcat(r->note, sizeof(r->note), " -> cg: does not support it (not a reference here)");
		}
	} else if (cgroot) {
		kcat(r->note, sizeof(r->note), "; cg: no bitmap context");
	}
	return ok;
}

/* ---- the cases */
static void
tree_windows(id root)
{
	ncr = 0;
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 0.25, 0.35, 0.45, 1));
	cr_add(0, 0, 256, 256, 0.25, 0.35, 0.45, 1);
	id a = solid(root, 16, 72, 150, 120, 0.92, 0.92, 0.92);
	cr_add(16, 72, 150, 120, 0.92, 0.92, 0.92, 1);
	solid(a, 0, 100, 150, 20, 0.75, 0.75, 0.78);
	cr_add(16, 172, 150, 20, 0.75, 0.75, 0.78, 1);
	setf(a, "setBorderWidth:", 3);
	msg_id(a, "setBorderColor:", rgb(C.srgb, 0.3, 0.3, 0.3, 1));
	cr_border(16, 72, 150, 120, 3, 0.3, 0.3, 0.3);
	id b = solid(root, 96, 24, 144, 136, 1, 1, 1);
	cr_add(96, 24, 144, 136, 1, 1, 1, 1);
	solid(b, 0, 116, 144, 20, 0.2, 0.45, 0.85);
	cr_add(96, 140, 144, 20, 0.2, 0.45, 0.85, 1);
	solid(b, 12, 12, 48, 20, 0.9, 0.3, 0.2);
	cr_add(108, 36, 48, 20, 0.9, 0.3, 0.2, 1);
	id hid = solid(root, 200, 200, 40, 40, 0, 1, 1);   /* hidden: must not show */
	setb(hid, "setHidden:", 1);
}

static const struct probe pr_windows[] = { { "desktop", 8, 8 }, { "A", 40, 110 }, { "A.title", 40, 180 },
	{ "A.border", 17.5, 120 }, { "B", 200, 80 }, { "B.title", 200, 150 }, { "B.button", 120, 45 },
	{ "hidden", 220, 220 } };

static int
case_windows(struct comp_res *r)
{
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	tree_windows(root);
	tx_end();
	if (!comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	memcpy(C.win, C.img, 256 * 256 * 4);
	return comp_judge("windows", 256, 256, 1, exp_rects, 3, root, 8, 0.5, pr_windows, 8, r);
}

static int
case_windows2x(struct comp_res *r)
{
	tx_begin();
	id scr = lay(nil, "CALayer", 0, 0, 512, 512);
	id root = msg((id)C.L, "layer");
	msg_rect(root, "setBounds:", (CGRect){ { 0, 0 }, { 256, 256 } });
	((void (*)(id, SEL, CGPoint))objc_msgSend)(root, sel_registerName("setAnchorPoint:"), (CGPoint){ 0, 0 });
	((void (*)(id, SEL, CGPoint))objc_msgSend)(root, sel_registerName("setPosition:"), (CGPoint){ 0, 0 });
	((void (*)(id, SEL, CGAffineTransform))objc_msgSend)(root, sel_registerName("setAffineTransform:"),
	    (CGAffineTransform){ 2, 0, 0, 2, 0, 0 });
	msg_id(scr, "addSublayer:", root);
	tree_windows(root);
	tx_end();
	if (!comp_static(scr, 512, 512, 11, r)) {
		return 0;
	}
	return comp_judge("windows2x", 512, 512, 2, exp_rects, 3, scr, 8, 0.5, pr_windows, 8, r);
}

static int
exp_opacity(double x, double y, double c[3])
{
	int ok = exp_rects(x, y, c), e = 0;
	static const double yel[3] = { 1, 1, 0 }, mag[3] = { 1, 0, 1 };
	const double *g = NULL;
	if (in_rect(x, y, 120, 120, 80, 80, &e)) {
		g = yel;
	}
	if (in_rect(x, y, 160, 152, 80, 80, &e)) {
		g = mag;
	}
	if (g) {
		over(c, g, 0.5);   /* group opacity: the group composited first, then faded as one */
	}
	return ok && !e;
}

static int
case_opacity(struct comp_res *r)
{
	tx_begin();
	ncr = 0;
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 0.1, 0.2, 0.6, 1));
	cr_add(0, 0, 256, 256, 0.1, 0.2, 0.6, 1);
	solid(root, 16, 16, 96, 96, 1, 0, 0);
	cr_add(16, 16, 96, 96, 1, 0, 0, 1);
	id b = solid(root, 64, 64, 128, 96, 0, 1, 0);
	setfl(b, "setOpacity:", 0.5f);
	cr_add(64, 64, 128, 96, 0, 1, 0, 0.5);
	id g = lay(root, "CALayer", 120, 120, 120, 112);
	setfl(g, "setOpacity:", 0.5f);
	setb(g, "setAllowsGroupOpacity:", 1);
	solid(g, 0, 0, 80, 80, 1, 1, 0);
	solid(g, 40, 32, 80, 80, 1, 0, 1);
	id z = solid(root, 8, 200, 40, 40, 1, 1, 1);   /* opacity 0: must not show */
	setfl(z, "setOpacity:", 0.0f);
	id hid = solid(root, 60, 200, 40, 40, 0, 1, 1);
	setb(hid, "setHidden:", 1);
	tx_end();
	if (!comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	static const struct probe pr[] = { { "root", 240, 20 }, { "A", 30, 30 }, { "B(0.5)", 150, 80 },
		{ "B over A", 90, 90 }, { "group.C1", 130, 130 }, { "group overlap", 180, 170 }, { "group.C2", 220, 220 },
		{ "zero-opacity", 20, 220 }, { "hidden", 80, 220 } };
	return comp_judge("opacity", 256, 256, 1, exp_opacity, 3, root, 8, 0.5, pr, 9, r);
}

static double
rr_sdf(double x, double y, double cx, double cy, double hw, double hh, double rad)
{
	double qx = dabs(x - cx) - (hw - rad), qy = dabs(y - cy) - (hh - rad);
	double ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0, in = qx > qy ? qx : qy;
	return sqrt(ox * ox + oy * oy) + (in < 0 ? in : 0) - rad;
}

static int
exp_corners(double x, double y, double c[3])
{
	static const double bg[3] = { 0.5, 0.5, 0.5 }, bo[3] = { 0.1, 0.1, 0.1 }, or[3] = { 1, 0.6, 0.1 },
		ch[3] = { 0.1, 0.3, 0.9 };
	double d = rr_sdf(x, y, 128, 128, 80, 64, 24);
	memcpy(c, bg, sizeof(bg));
	if (dabs(d) < EB || dabs(d + 3) < EB) {
		return 0;
	}
	if (d > 0) {
		return 1;
	}
	if (d > -3) {
		memcpy(c, bo, sizeof(bo));
		return 1;
	}
	int e = 0;
	memcpy(c, in_rect(x, y, 28, 44, 100, 80, &e) ? ch : or, sizeof(or));
	return !e;
}

static int
case_corners(struct comp_res *r)
{
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 0.5, 0.5, 0.5, 1));
	id p = solid(root, 48, 64, 160, 128, 1, 0.6, 0.1);
	setf(p, "setCornerRadius:", 24);
	setb(p, "setMasksToBounds:", 1);
	setf(p, "setBorderWidth:", 3);
	msg_id(p, "setBorderColor:", rgb(C.srgb, 0.1, 0.1, 0.1, 1));
	solid(p, -20, -20, 100, 80, 0.1, 0.3, 0.9);   /* overflows the parent: clipped by the rounded rect */
	tx_end();
	if (!comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	static const struct probe pr[] = { { "root (outside the corner)", 51, 67 }, { "border", 49.5, 128 },
		{ "parent", 180, 160 }, { "child (clipped)", 80, 100 } };
	return comp_judge("corners", 256, 256, 1, exp_corners, 3, root, 8, 2.0, pr, 4, r);
}

static double
mask_a(double x, double y)
{
	double ix = x - 64, iyt = 192 - y;
	return iyt < 16 ? 0 : ix < 64 ? 1 : ix < 96 ? 128 / 255.0 : 0;
}

static int
exp_mask(double x, double y, double c[3])
{
	static const double bg[3] = { 0.2, 0.2, 0.2 }, gr[3] = { 0.1, 0.8, 0.2 }, rd[3] = { 1, 0, 0 };
	int e = 0;
	memcpy(c, bg, sizeof(bg));
	if (in_rect(x, y, 64, 64, 128, 128, &e)) {
		const double *s = in_rect(x, y, 96, 96, 64, 64, &e) ? rd : gr;
		over(c, s, mask_a(x, y));
	}
	if (dabs(x - 128) < EB || dabs(x - 160) < EB || dabs(y - 176) < EB) {
		e = 1;
	}
	return !e;
}

static int
case_mask(struct comp_res *r)
{
	static uint32_t m[128 * 128];
	for (int y = 0; y < 128; y++) {
		for (int x = 0; x < 128; x++) {
			uint32_t a = (uint32_t)unorm8(mask_a(64 + x + 0.5, 192 - y - 0.5));
			m[y * 128 + x] = a << 24 | a << 16 | a << 8 | a;   /* premultiplied white at alpha a */
		}
	}
	CGImageRef mi = mkimg(m, 128, 128, C.srgb);
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 0.2, 0.2, 0.2, 1));
	id p = solid(root, 64, 64, 128, 128, 0.1, 0.8, 0.2);
	solid(p, 32, 32, 64, 64, 1, 0, 0);
	id ml = lay(nil, "CALayer", 0, 0, 128, 128);
	msg_id(ml, "setContents:", (id)mi);
	msg_id(p, "setMask:", ml);
	tx_end();
	if (!mi || !comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	static const struct probe pr[] = { { "parent (mask 1)", 80, 80 }, { "child (mask 1)", 110, 110 },
		{ "parent (mask 0.5)", 140, 80 }, { "masked out", 180, 80 }, { "masked out (top band)", 100, 185 } };
	return comp_judge("mask", 256, 256, 1, exp_mask, 3, root, 8, 0.5, pr, 5, r);
}

static int
exp_shape(double x, double y, double c[3])
{
	static const double bg[3] = { 1, 1, 1 }, fi[3] = { 0.9, 0.2, 0.3 }, st[3] = { 0.1, 0.1, 0.5 };
	double d = sqrt((x - 128) * (x - 128) + (y - 128) * (y - 128));
	memcpy(c, d < 76 ? fi : d < 84 ? st : bg, sizeof(bg));
	return !(dabs(d - 76) < EB || dabs(d - 84) < EB);
}

static int
case_shape(struct comp_res *r)
{
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 1, 1, 1, 1));
	id s = lay(root, "CAShapeLayer", 0, 0, 256, 256);
	CGPathRef path = s ? C.ellipse((CGRect){ { 48, 48 }, { 160, 160 } }, NULL) : NULL;
	if (s && path) {
		((void (*)(id, SEL, CGPathRef))objc_msgSend)(s, sel_registerName("setPath:"), path);
		msg_id(s, "setFillColor:", rgb(C.srgb, 0.9, 0.2, 0.3, 1));
		msg_id(s, "setStrokeColor:", rgb(C.srgb, 0.1, 0.1, 0.5, 1));
		setf(s, "setLineWidth:", 8);
	}
	tx_end();
	if (!s || !path) {
		r->skip = 1;
		kcat(r->note, sizeof(r->note), " no CAShapeLayer / CGPathCreateWithEllipseInRect");
		return 0;
	}
	if (!comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	static const struct probe pr[] = { { "root", 10, 10 }, { "fill", 128, 128 }, { "stroke", 208, 128 } };
	return comp_judge("shape", 256, 256, 1, exp_shape, 3, root, 8, 2.0, pr, 3, r);
}

static uint64_t
dark_px(const uint8_t *img, uint32_t w, uint32_t x0, uint32_t y0t, uint32_t x1, uint32_t y1t)
{
	uint64_t n = 0;
	for (uint32_t y = y0t; y < y1t; y++) {
		for (uint32_t x = x0; x < x1; x++) {
			const uint8_t *p = img + 4 * (y * w + x);
			n += p[0] + p[1] + p[2] < 3 * 128;
		}
	}
	return n;
}

static int
case_text(struct comp_res *r)
{
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 1, 1, 1, 1));
	id t = lay(root, "CATextLayer", 8, 96, 240, 64);
	if (t) {
		msg_id(t, "setString:", cfstr("Compositing 123 Ag"));
		setf(t, "setFontSize:", 28);
		msg_id(t, "setForegroundColor:", rgb(C.srgb, 0, 0, 0, 1));
		setf(t, "setContentsScale:", 1);
	}
	tx_end();
	if (!t) {
		r->skip = 1;
		kcat(r->note, sizeof(r->note), " no CATextLayer");
		return 0;
	}
	if (!comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	comp_ppm("text", "ca", C.img, 256, 256);
	/* the text layer spans layer y 96..160 = rows 96..160 from the top */
	uint64_t ours = dark_px(C.img, 256, 8, 96, 248, 160), outside = dark_px(C.img, 256, 0, 0, 256, 90);
	int ok = ours >= 200 && outside == 0;
	kcat(r->note, sizeof(r->note), " text: %llu dark pixels in the layer (rule >= 200), %llu outside it (rule 0)",
	    (unsigned long long)ours, (unsigned long long)outside);
	if (comp_cg(root, 256, 256, C.ref)) {
		comp_ppm("text", "cg", C.ref, 256, 256);
		uint64_t theirs = dark_px(C.ref, 256, 8, 96, 248, 160);
		struct cmpres d;
		comp_diff(C.img, C.ref, 256 * 256, 24, &d);
		double f = 100.0 * d.over / d.n;
		int dok = theirs >= 200 && f <= 2.0;
		kcat(r->note, sizeof(r->note), "; cg: %llu dark pixels, %.2f%% of pixels over 24 (max %d), rule <= 2%% %s",
		    (unsigned long long)theirs, f, d.maxd, dok ? "ok" : "EXCEEDED");
		ok &= dok;
	}
	return ok;
}

static double
lum_at(const uint8_t *img, uint32_t w, uint32_t h, double x, double y)
{
	int px = (int)x, py = (int)(h - y);
	if (px < 0 || py < 0 || px >= (int)w || py >= (int)h) {
		return -1;
	}
	const uint8_t *p = img + 4 * (py * (int)w + px);
	return (p[0] + p[1] + p[2]) / (3 * 255.0);
}

static int
shadow_inv(const char *tag, double x0, double y0, double w, double h, double bgl, double prof[40], struct comp_res *r)
{
	const uint8_t *im = C.img;
	double mx = x0 + w / 2 + 8;
	double off = lum_at(im, 256, 256, mx, y0 - 4), opp = lum_at(im, 256, 256, x0 + w / 2 - 8, y0 + h + 4);
	double right = lum_at(im, 256, 256, x0 + w + 4, y0 + h / 2), left = lum_at(im, 256, 256, x0 - 4, y0 + h / 2);
	double far = lum_at(im, 256, 256, mx, y0 - 36);   /* 40 was off the image for B (y0 40): harness fix */
	int mono = 1;
	for (int i = 0; i < 40; i++) {
		prof[i] = lum_at(im, 256, 256, mx, y0 - 1 - i);
		if (i && prof[i] < 0) {
			prof[i] = prof[i - 1];
		}
		if (i && prof[i] + 2 / 255.0 < prof[i - 1]) {
			mono = 0;
		}
	}
	int ok = off >= 0 && off <= bgl - 0.08 && opp >= bgl - 0.04 && opp > off && right <= bgl - 0.08 &&
	    left >= bgl - 0.04 && mono && dabs(far - bgl) <= 3 / 255.0;
	kcat(r->note, sizeof(r->note), " %s: offset side %.3f, opposite %.3f, right %.3f, left %.3f (bg %.3f), "
	    "monotone %s, at 36 px %.3f -> %s;", tag, off, opp, right, left, bgl, mono ? "yes" : "NO", far, ok ? "ok" : "WRONG");
	return ok;
}

static int
exp_shadow_in(double x, double y, double c[3])
{
	int e = 0;
	if (in_rect(x, y, 43, 123, 74, 74, &e)) {
		c[0] = c[1] = c[2] = 1;
		return !e;
	}
	if (in_rect(x, y, 153, 43, 74, 74, &e)) {
		c[0] = 0.2;
		c[1] = 0.4;
		c[2] = 0.9;
		return !e;
	}
	return 0;
}

static int
exp_far(double x, double y, double c[3])
{
	c[0] = c[1] = c[2] = 0.85;
	/* away from both layers and their shadows (offset 8, radius 6: A's reaches x 28..148, y 92..212; B's x >= 138,
	   y 12..132) */
	return y > 224 || x < 20 || (x < 130 && y < 80);
}

static int
case_shadow(struct comp_res *r)
{
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 0.85, 0.85, 0.85, 1));
	id a = solid(root, 40, 120, 80, 80, 1, 1, 1);
	id b = solid(root, 150, 40, 80, 80, 0.2, 0.4, 0.9);
	id l2[2] = { a, b };
	for (int i = 0; i < 2; i++) {
		setfl(l2[i], "setShadowOpacity:", 0.6f);
		setf(l2[i], "setShadowRadius:", 6);
		((void (*)(id, SEL, CGSize))objc_msgSend)(l2[i], sel_registerName("setShadowOffset:"), (CGSize){ 8, -8 });
	}
	CGPathRef bp = C.rectpath((CGRect){ { 0, 0 }, { 80, 80 } }, NULL);
	((void (*)(id, SEL, CGPathRef))objc_msgSend)(b, sel_registerName("setShadowPath:"), bp);
	tx_end();
	if (!comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	uint64_t n1 = 0, n2 = 0;
	uint64_t b1 = comp_check(C.img, 256, 256, 1, exp_shadow_in, 3, 1, &n1, "shadow");
	uint64_t b2 = comp_check(C.img, 256, 256, 1, exp_far, 3, 1, &n2, "shadow");
	kcat(r->note, sizeof(r->note), " invariants: layer interiors %llu of %llu wrong, far background %llu of %llu "
	    "wrong;", (unsigned long long)b1, (unsigned long long)n1, (unsigned long long)b2, (unsigned long long)n2);
	double pa[40], pb[40];
	int ok = !b1 && !b2 && n1 && n2;
	ok &= shadow_inv("A (from alpha)", 40, 120, 80, 80, 0.85, pa, r);
	ok &= shadow_inv("B (shadowPath)", 150, 40, 80, 80, 0.85, pb, r);
	double md = 0;
	for (int i = 0; i < 40; i++) {
		md = dabs(pa[i] - pb[i]) > md ? dabs(pa[i] - pb[i]) : md;
	}
	kcat(r->note, sizeof(r->note), " (info) A vs B profile max difference %.3f;", md);
	comp_ppm("shadow", "ca", C.img, 256, 256);
	if (comp_cg(root, 256, 256, C.ref)) {
		comp_ppm("shadow", "cg", C.ref, 256, 256);
		struct cmpres d;
		comp_diff(C.img, C.ref, 256 * 256, 24, &d);
		double o = lum_at(C.ref, 256, 256, 40 + 48, 116);
		kcat(r->note, sizeof(r->note), " (info) cg: %.2f%% of pixels over 24 (max %d), its A offset side %.3f",
		    100.0 * d.over / d.n, d.maxd, o);
	}
	return ok;
}

/* 8-pixel black/white vertical stripes */
static uint32_t *
stripes(uint32_t w, uint32_t h)
{
	uint32_t *s = malloc((size_t)w * h * 4);
	for (uint32_t y = 0; s && y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			s[y * w + x] = (x / 8) & 1 ? 0xffffffffu : 0xff000000u;
		}
	}
	return s;
}

static int
exp_stripes_out(double x, double y, double c[3])
{
	/* the stripes, outside the blurred square (64..192) and its 2-point margin */
	if (x > 62 && x < 194 && y > 62 && y < 194) {
		return 0;
	}
	double v = ((int)x / 8) & 1 ? 1 : 0;
	c[0] = c[1] = c[2] = v;
	double fx = x - 8 * (int)(x / 8);
	return fx > EB && fx < 8 - EB;
}

/* blur invariants over a region (rows/cols in pixels, top-down) of C.img */
static int
blur_inv(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, struct comp_res *r)
{
	double sum = 0, sq = 0, vmax = 0, per = 0;
	uint64_t n = 0, changed = 0;
	for (uint32_t y = y0; y < y1; y++) {
		for (uint32_t x = x0; x < x1; x++) {
			const uint8_t *p = C.img + 4 * (y * 256 + x);
			double l = (p[0] + p[1] + p[2]) / (3 * 255.0), src = (x / 8) & 1 ? 1 : 0;
			sum += l;
			sq += l * l;
			n++;
			changed += dabs(l - src) > 16 / 255.0;
			if (x + 16 < x1) {
				const uint8_t *q = p + 4 * 16;
				double d = dabs(l - (q[0] + q[1] + q[2]) / (3 * 255.0));
				per = d > per ? d : per;
			}
		}
	}
	for (uint32_t x = x0; x < x1; x++) {
		double lo = 1, hi = 0;
		for (uint32_t y = y0; y < y1; y++) {
			const uint8_t *p = C.img + 4 * (y * 256 + x);
			double l = (p[0] + p[1] + p[2]) / (3 * 255.0);
			lo = l < lo ? l : lo;
			hi = l > hi ? l : hi;
		}
		vmax = hi - lo > vmax ? hi - lo : vmax;
	}
	double m = sum / n, v = sq / n - m * m, sd = v > 0 ? sqrt(v) : 0;   /* v may round below 0 */
	int ok = sd <= 0.175 && m >= 0.40 && m <= 0.80 && vmax <= 6 / 255.0 && per <= 6 / 255.0 && changed * 2 >= n;
	kcat(r->note, sizeof(r->note), " blur invariants: mean %.3f (%s; rule 0.40..0.80), std %.3f (source 0.5, rule <= "
	    "0.175), column variation %.1f/255 (rule <= 6), 16-px period error %.1f/255 (rule <= 6), %.0f%% changed (rule >= "
	    "50%%) -> %s", m, dabs(m - 0.5) < dabs(m - 0.735) ? "near the encoded-space mean 0.5" :
	    "near the linear-space mean 0.735", sd, vmax * 255, per * 255, 100.0 * changed / n, ok ? "ok" : "WRONG");
	return ok;
}

static id
gauss(double radius)
{
	Class F = objc_getClass("CAFilter");
	const id *gb = dlsym(RTLD_DEFAULT_H, "kCAFilterGaussianBlur");
	if (!F || !gb || !class_respondsToSelector(object_getClass((id)F), sel_registerName("filterWithType:"))) {
		return nil;
	}
	id f = msg_id((id)F, "filterWithType:", *gb);
	double v = radius;
	id num = (id)CFNumberCreate(kCFAllocatorDefault, 13 /* kCFNumberDoubleType */, &v);
	if (f) {
		((void (*)(id, SEL, id, id))objc_msgSend)(f, sel_registerName("setValue:forKey:"), num, cfstr("inputRadius"));
	}
	return f;
}

static id
one(id o)
{
	const void *v[1] = { o };
	return (id)CFArrayCreate(kCFAllocatorDefault, v, 1, &kCFTypeArrayCallBacks);
}

static int
case_backdrop(struct comp_res *r)
{
	id f = gauss(8);
	if (!f || !objc_getClass("CABackdropLayer")) {
		r->skip = 1;
		kcat(r->note, sizeof(r->note), " CABackdropLayer / CAFilter gaussianBlur absent");
		return 0;
	}
	uint32_t *s = stripes(256, 256);
	CGImageRef im = s ? mkimg(s, 256, 256, C.srgb) : NULL;
	free(s);
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 0, 0, 0, 1));
	id st = lay(root, "CALayer", 0, 0, 256, 256);
	msg_id(st, "setContents:", (id)im);
	msg_id(st, "setMagnificationFilter:", C.nearest);
	msg_id(st, "setMinificationFilter:", C.nearest);
	id bd = lay(root, "CABackdropLayer", 64, 64, 128, 128);
	if (resp(bd, "setEnabled:")) {
		setb(bd, "setEnabled:", 1);
	}
	msg_id(bd, "setFilters:", one(f));
	tx_end();
	if (!im || !comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	uint64_t n = 0, b = comp_check(C.img, 256, 256, 1, exp_stripes_out, 3, 1, &n, "backdrop");
	kcat(r->note, sizeof(r->note), " outside: %llu of %llu wrong (tol 3);", (unsigned long long)b, (unsigned long long)n);
	comp_ppm("backdrop", "ca", C.img, 256, 256);
	/* interior: 16 points in from the backdrop's edges (layer 80..176 = rows/cols 80..176) */
	return blur_inv(80, 80, 176, 176, r) && !b && n;
}

static int
exp_grey_far(double x, double y, double c[3])
{
	c[0] = c[1] = c[2] = 0.5;
	return x < 40 || x > 216 || y < 40 || y > 216;
}

static int
case_blur(struct comp_res *r)
{
	id f = gauss(8);
	if (!f) {
		r->skip = 1;
		kcat(r->note, sizeof(r->note), " CAFilter gaussianBlur absent");
		return 0;
	}
	uint32_t *s = stripes(128, 128);
	CGImageRef im = s ? mkimg(s, 128, 128, C.srgb) : NULL;
	free(s);
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 0.5, 0.5, 0.5, 1));
	id l = lay(root, "CALayer", 64, 64, 128, 128);
	msg_id(l, "setContents:", (id)im);
	msg_id(l, "setMagnificationFilter:", C.nearest);
	msg_id(l, "setMinificationFilter:", C.nearest);
	msg_id(l, "setFilters:", one(f));
	tx_end();
	if (!im || !comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	uint64_t n = 0, b = comp_check(C.img, 256, 256, 1, exp_grey_far, 3, 1, &n, "blur");
	kcat(r->note, sizeof(r->note), " beyond 24 points of the layer: %llu of %llu wrong (tol 3);", (unsigned long long)b,
	    (unsigned long long)n);
	comp_ppm("blur", "ca", C.img, 256, 256);
	return blur_inv(88, 88, 168, 168, r) && !b && n;
}

static int blend_lin;   /* exp_blend: 0 = blend in the encoded space, 1 = in linear light */

static int
exp_blend(double x, double y, double c[3])
{
	static const double d[3] = { 0.6, 0.4, 0.2 }, s[3] = { 0.5, 0.8, 0.3 };
	int e = 0, k = -1;
	memcpy(c, d, sizeof(d));
	for (int i = 0; i < 3; i++) {
		if (in_rect(x, y, 16 + 80 * i, 96, 64, 64, &e)) {
			k = i;
		}
	}
	if (k >= 0) {
		for (int i = 0; i < 3; i++) {
			double dv = blend_lin ? srgb_dec(d[i]) : d[i], sv = blend_lin ? srgb_dec(s[i]) : s[i];
			double v = k == 0 ? sv * dv : k == 1 ? clamp01(sv + dv) : clamp01(sv + dv - 1);
			c[i] = blend_lin ? srgb_enc(v) : v;
		}
	}
	return !e;
}

static int
case_blend(struct comp_res *r)
{
	static const char *const nm[3] = { "kCAFilterMultiplyBlendMode", "kCAFilterPlusL", "kCAFilterPlusD" };
	id f[3];
	Class F = objc_getClass("CAFilter");
	for (int i = 0; i < 3; i++) {
		const id *n = dlsym(RTLD_DEFAULT_H, nm[i]);
		f[i] = n ? (F ? msg_id((id)F, "filterWithType:", *n) : *n) : nil;
		if (!f[i]) {
			r->skip = 1;
			kcat(r->note, sizeof(r->note), " %s absent", nm[i]);
			return 0;
		}
	}
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 0.6, 0.4, 0.2, 1));
	for (int i = 0; i < 3; i++) {
		id l = solid(root, 16 + 80 * i, 96, 64, 64, 0.5, 0.8, 0.3);
		msg_id(l, "setCompositingFilter:", f[i]);
	}
	tx_end();
	if (!comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	uint64_t n = 0, be, bl;
	blend_lin = 0;
	be = comp_check(C.img, 256, 256, 1, exp_blend, 4, 1, &n, NULL);
	blend_lin = 1;
	bl = comp_check(C.img, 256, 256, 1, exp_blend, 4, 1, &n, NULL);
	blend_lin = bl < be;
	static const struct probe pr[] = { { "multiply", 48, 128 }, { "plusL", 128, 128 }, { "plusD", 208, 128 },
		{ "root", 128, 20 } };
	kcat(r->note, sizeof(r->note), " multiply/plusL/plusD: encoded-space model %llu wrong, linear-light model %llu "
	    "wrong of %llu; judged on the %s model:", (unsigned long long)be, (unsigned long long)bl, (unsigned long long)n,
	    blend_lin ? "linear" : "encoded");
	return comp_judge("blend", 256, 256, 1, exp_blend, 4, nil, 0, 0, pr, 4, r);
}

static int
exp_ramp(double x, double y, double c[3])
{
	int e = 0;
	if (!in_rect(x, y, 8, 56, 144, 144, &e) || e) {
		return 0;
	}
	double u = (x - 8) * 64 / 144, v = (200 - y) * 64 / 144;
	u = u < 0.5 ? 0.5 : u > 63.5 ? 63.5 : u;
	v = v < 0.5 ? 0.5 : v > 63.5 ? 63.5 : v;
	c[0] = u / 64;
	c[1] = v / 64;
	c[2] = 0.5;
	return 1;
}

static void
region_stats(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, double *m, double *sd)
{
	double sum = 0, sq = 0;
	uint64_t n = 0;
	for (uint32_t y = y0; y < y1; y++) {
		for (uint32_t x = x0; x < x1; x++) {
			const uint8_t *p = C.img + 4 * (y * 256 + x);
			double l = (p[0] + p[1] + p[2]) / (3 * 255.0);
			sum += l;
			sq += l * l;
			n++;
		}
	}
	*m = sum / n;
	double v = sq / n - *m * *m;   /* a uniform region: rounding can make this a hair below 0 (sqrt: nan) */
	*sd = v > 0 ? sqrt(v) : 0;
}

static int
case_images(struct comp_res *r)
{
	static uint32_t ramp[64 * 64];
	for (int y = 0; y < 64; y++) {
		for (int x = 0; x < 64; x++) {
			uint32_t rr = unorm8((x + 0.5) / 64), gg = unorm8((y + 0.5) / 64);
			ramp[y * 64 + x] = 0xff000000u | rr << 16 | gg << 8 | 128;
		}
	}
	uint32_t *chk = malloc(256 * 256 * 4);
	for (int y = 0; chk && y < 256; y++) {
		for (int x = 0; x < 256; x++) {
			chk[y * 256 + x] = ((x / 2 + y / 2) & 1) ? 0xffffffffu : 0xff000000u;
		}
	}
	CGImageRef ri = mkimg(ramp, 64, 64, C.srgb), ci = chk ? mkimg(chk, 256, 256, C.srgb) : NULL;
	free(chk);
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 0, 0, 0, 1));
	id a = lay(root, "CALayer", 8, 56, 144, 144);
	msg_id(a, "setContents:", (id)ri);
	msg_id(a, "setMagnificationFilter:", C.linear);
	id t = lay(root, "CALayer", 168, 8, 64, 64);
	msg_id(t, "setContents:", (id)ci);
	msg_id(t, "setMinificationFilter:", C.trilinear);
	id l = lay(root, "CALayer", 168, 104, 64, 64);
	msg_id(l, "setContents:", (id)ci);
	msg_id(l, "setMinificationFilter:", C.linear);
	tx_end();
	if (!ri || !ci || !comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	uint64_t n = 0, b = comp_check(C.img, 256, 256, 1, exp_ramp, 4, 1, &n, "images");
	double tm, ts, lm, ls;
	/* the trilinear square: layer 168..232 x 8..72 = rows 184..248; inset 2 */
	region_stats(170, 186, 230, 246, &tm, &ts);
	region_stats(170, 90, 230, 150, &lm, &ls);
	int tok = ts <= 0.06 && tm >= 0.40 && tm <= 0.80;
	kcat(r->note, sizeof(r->note), " magnified ramp (linear, x2.25): %llu of %llu wrong (tol 4); trilinear 4:1 "
	    "checker: mean %.3f std %.3f (rule: std <= 0.06, mean 0.40..0.80) %s; (info) linear 4:1: mean %.3f std %.3f; cg: "
	    "not a reference (CG resamples with its own filters)", (unsigned long long)b, (unsigned long long)n, tm, ts,
	    tok ? "ok" : "WRONG", lm, ls);
	comp_ppm("images", "ca", C.img, 256, 256);
	return !b && n && tok;
}

/* IOSurface contents: 128x128 BGRA; gen 1 / gen 2 patterns */
static uint32_t
ios_pat(int ix, int iyt, int gen)
{
	uint32_t ck = ((ix >> 4) + (iyt >> 4)) & 1 ? 255 : 0;
	uint32_t rr = gen == 1 ? ck : 255 - ck;
	return 0xff000000u | rr << 16 | (uint32_t)(iyt * 2) << 8 | (uint32_t)(ix * 2);
}

static int ios_gen, ios_flip;

static int
exp_ios(double x, double y, double c[3])
{
	int e = 0;
	c[0] = c[1] = c[2] = 0.1;
	if (in_rect(x, y, 64, 64, 128, 128, &e)) {
		int ix = (int)(x - 64), iyt = ios_flip ? (int)(y - 64) : (int)(192 - y);
		uint32_t p = ios_pat(ix, iyt, ios_gen);
		c[0] = ((p >> 16) & 255) / 255.0;
		c[1] = ((p >> 8) & 255) / 255.0;
		c[2] = (p & 255) / 255.0;
		double fy = (192 - y) - 16 * (int)((192 - y) / 16), fx = (x - 64) - 16 * (int)((x - 64) / 16);
		if (fx < EB || fx > 16 - EB || fy < EB || fy > 16 - EB) {
			e = 1;   /* the checker's edges */
		}
	}
	return !e;
}

static void
ios_fill(void *surf, int gen, int (*lk)(void *, uint32_t, uint32_t *), int (*ul)(void *, uint32_t, uint32_t *),
    void *(*base)(void *), size_t (*bpr)(void *))
{
	lk(surf, 0, NULL);
	uint8_t *b = base(surf);
	size_t r = bpr(surf);
	for (int y = 0; y < 128; y++) {
		for (int x = 0; x < 128; x++) {
			((uint32_t *)(b + y * r))[x] = ios_pat(x, y, gen);
		}
	}
	ul(surf, 0, NULL);
}

static int
case_iosurface(struct comp_res *r)
{
	if (!C.ios) {
		C.ios = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW);
	}
	int (*lk)(void *, uint32_t, uint32_t *) = sym(C.ios, "IOSurfaceLock");
	int (*ul)(void *, uint32_t, uint32_t *) = sym(C.ios, "IOSurfaceUnlock");
	void *(*base)(void *) = sym(C.ios, "IOSurfaceGetBaseAddress");
	size_t (*bpr)(void *) = sym(C.ios, "IOSurfaceGetBytesPerRow");
	void *surf = C.ios ? make_surface(C.ios, 128, 128) : NULL;
	if (!lk || !ul || !base || !bpr || !surf) {
		kcat(r->note, sizeof(r->note), " no IOSurface");
		return 0;
	}
	ios_fill(surf, 1, lk, ul, base, bpr);
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 0.1, 0.1, 0.1, 1));
	id l = lay(root, "CALayer", 64, 64, 128, 128);
	msg_id(l, "setContents:", (id)surf);
	msg_id(l, "setMagnificationFilter:", C.nearest);
	msg_id(l, "setMinificationFilter:", C.nearest);
	tx_end();
	struct comp_tgt t;
	memset(&t, 0, sizeof(t));
	if (!comp_target(&t, root, 256, 256)) {
		kcat(r->note, sizeof(r->note), " no CARenderer");
		return 0;
	}
	int ok = 1;
	double sum = 0;
	int nf = 0;
	for (int gen = 1; gen <= 2; gen++) {
		if (gen == 2) {
			/* new contents in the same surface: CA must show them (setContentsChanged, or contents set again) */
			ios_fill(surf, 2, lk, ul, base, bpr);
			tx_begin();
			if (resp(l, "setContentsChanged")) {
				msg(l, "setContentsChanged");
			} else {
				msg_id(l, "setContents:", nil);
				msg_id(l, "setContents:", (id)surf);
			}
			tx_end();
		}
		for (int f = 0; f < 6; f++) {
			double ms = comp_frame(&t, (CGRect){ { 0, 0 }, { 256, 256 } }, C.img, NULL);
			if (f) {
				sum += ms;
				nf++;
			}
		}
		uint64_t n = 0, b, bf;
		ios_gen = gen;
		ios_flip = 0;
		b = comp_check(C.img, 256, 256, 1, exp_ios, 3, 1, &n, "iosurface");
		ios_flip = 1;
		bf = comp_check(C.img, 256, 256, 1, exp_ios, 3, 1, &n, NULL);
		ios_flip = 0;
		uint64_t b1 = 0;
		if (gen == 2) {
			ios_gen = 1;
			b1 = comp_check(C.img, 256, 256, 1, exp_ios, 3, 1, &n, NULL);
			ios_gen = 2;
		}
		kcat(r->note, sizeof(r->note), " contents %d: %llu of %llu wrong (tol 3; with row 0 at the layer bottom: %llu%s)",
		    gen, (unsigned long long)b, (unsigned long long)n, (unsigned long long)bf,
		    gen == 2 && b1 < b ? ", the OLD contents match better: stale" : "");
		ok &= !b && n;
		comp_ppm(gen == 1 ? "iosurface1" : "iosurface2", "ca", C.img, 256, 256);
	}
	r->frames = nf;
	r->ms = nf ? sum / nf : 0;
	comp_untarget(&t);
	static const struct probe pr[] = { { "root", 20, 20 }, { "surface", 72, 184 } };
	ok &= comp_probes(C.img, 256, 256, 1, exp_ios, pr, 2, 5, r->note, sizeof(r->note)) == 2;
	if (comp_cg(root, 256, 256, C.ref)) {
		uint64_t cn = 0, cb = comp_check(C.ref, 256, 256, 1, exp_ios, 3, 1, &cn, NULL);
		kcat(r->note, sizeof(r->note), "; cg vs analytic %llu of %llu wrong%s", (unsigned long long)cb,
		    (unsigned long long)cn, cb * 100 <= cn ? "" : " -> cg: does not support IOSurface contents (not a reference)");
		if (cb * 100 <= cn) {
			struct cmpres d;
			comp_diff(C.img, C.ref, 256 * 256, 8, &d);
			double f = 100.0 * d.over / d.n;
			kcat(r->note, sizeof(r->note), "; cg: %.2f%% over 8, rule <= 0.5%% %s", f, f <= 0.5 ? "ok" : "EXCEEDED");
			ok &= f <= 0.5;
		}
	}
	return ok;
}

static double col_root[3], col_a[3], col_b[3];

static int
exp_colour(double x, double y, double c[3])
{
	int e = 0;
	memcpy(c, col_root, sizeof(col_root));
	if (in_rect(x, y, 32, 32, 96, 96, &e)) {
		memcpy(c, col_a, sizeof(col_a));
	}
	if (in_rect(x, y, 128, 128, 96, 96, &e)) {
		memcpy(c, col_b, sizeof(col_b));
	}
	return !e;
}

static int
case_colour(struct comp_res *r)
{
	if (!C.p3 || !C.lin) {
		r->skip = 1;
		kcat(r->note, sizeof(r->note), " no Display P3 / linear sRGB colour space");
		return 0;
	}
	static const double rp3[3] = { 0.8, 0.5, 0.3 };
	p3_to_srgb(rp3, col_root);
	col_a[0] = col_a[1] = col_a[2] = srgb_enc(0.5);
	static uint32_t im[32 * 32];
	const uint32_t br = unorm8(0.3), bg = unorm8(0.6), bb = unorm8(0.7);
	for (int i = 0; i < 32 * 32; i++) {
		im[i] = 0xff000000u | br << 16 | bg << 8 | bb;
	}
	const double ip3[3] = { br / 255.0, bg / 255.0, bb / 255.0 };
	p3_to_srgb(ip3, col_b);
	CGImageRef pi = mkimg(im, 32, 32, C.p3);
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.p3, rp3[0], rp3[1], rp3[2], 1));
	id a = lay(root, "CALayer", 32, 32, 96, 96);
	msg_id(a, "setBackgroundColor:", rgb(C.lin, 0.5, 0.5, 0.5, 1));
	id b = lay(root, "CALayer", 128, 128, 96, 96);
	msg_id(b, "setContents:", (id)pi);
	msg_id(b, "setMagnificationFilter:", C.nearest);
	tx_end();
	if (!pi || !comp_static(root, 256, 256, 11, r)) {
		return 0;
	}
	kcat(r->note, sizeof(r->note), " expected sRGB: P3 root %.0f,%.0f,%.0f; linear 0.5 grey %.0f; P3 image %.0f,%.0f,%.0f;",
	    col_root[0] * 255, col_root[1] * 255, col_root[2] * 255, col_a[0] * 255, col_b[0] * 255, col_b[1] * 255,
	    col_b[2] * 255);
	static const struct probe pr[] = { { "root (P3 colour)", 240, 20 }, { "A (linear sRGB colour)", 60, 60 },
		{ "B (P3 image)", 200, 200 } };
	return comp_judge("colour", 256, 256, 1, exp_colour, 4, root, 8, 0.5, pr, 3, r);
}

/* moving layer: 120 frames, the mover's frame changes each frame, update rect = old | new (+2) */
static double mv_x, mv_y;

static int
exp_moving(double x, double y, double c[3])
{
	int e = 0, ok = exp_rects(x, y, c);
	static const double ye[3] = { 1, 0.8, 0 };
	if (in_rect(x, y, mv_x, mv_y, 40, 40, &e)) {
		memcpy(c, ye, sizeof(ye));
	}
	return ok && !e;
}

static int
case_moving(struct comp_res *r)
{
	enum { MF = 120 };
	tx_begin();
	ncr = 0;
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	msg_id(root, "setBackgroundColor:", rgb(C.srgb, 0.1, 0.2, 0.6, 1));
	cr_add(0, 0, 256, 256, 0.1, 0.2, 0.6, 1);
	solid(root, 16, 140, 120, 90, 0.8, 0.8, 0.8);
	cr_add(16, 140, 120, 90, 0.8, 0.8, 0.8, 1);
	id m = solid(root, 8, 8, 40, 40, 1, 0.8, 0);
	tx_end();
	struct comp_tgt t;
	memset(&t, 0, sizeof(t));
	if (!comp_target(&t, root, 256, 256)) {
		kcat(r->note, sizeof(r->note), " no CARenderer");
		return 0;
	}
	static double ft[MF], fc[MF];
	uint64_t bad = 0, n = 0;
	double px = 8, py = 8;
	for (int f = 0; f < MF; f++) {
		void *pool = objc_autoreleasePoolPush();
		mv_x = 8 + 1.5 * f;
		mv_y = 8 + 1.25 * f;
		CGRect upd = { { 0, 0 }, { 256, 256 } };
		if (f) {
			tx_begin();
			msg_rect(m, "setFrame:", (CGRect){ { mv_x, mv_y }, { 40, 40 } });
			tx_end();
			double x0 = px < mv_x ? px : mv_x, y0 = py < mv_y ? py : mv_y;
			upd = (CGRect){ { x0 - 2, y0 - 2 }, { 40 + dabs(mv_x - px) + 4, 40 + dabs(mv_y - py) + 4 } };
		}
		px = mv_x;
		py = mv_y;
		ft[f] = comp_frame(&t, upd, C.img, &fc[f]);
		uint64_t k = 0;
		bad += comp_check(C.img, 256, 256, 1, exp_moving, 3, f == MF - 1 ? 1 : 2, &k, bad < 3 ? "moving" : NULL);
		n += k;
		objc_autoreleasePoolPop(pool);
	}
	comp_untarget(&t);
	comp_ppm("moving", "ca", C.img, 256, 256);
	/* timing over frames 1.. (frame 0 builds the pipelines) */
	static double srt[MF];
	double sum = 0, cas = 0;
	for (int i = 1; i < MF; i++) {
		srt[i - 1] = ft[i];
		sum += ft[i];
		cas += fc[i];
	}
	for (int i = 1; i < MF - 1; i++) {
		double v = srt[i];
		int j = i - 1;
		for (; j >= 0 && srt[j] > v; j--) {
			srt[j + 1] = srt[j];
		}
		srt[j + 1] = v;
	}
	r->first_ms = ft[0];
	r->frames = MF - 1;
	r->ms = sum / (MF - 1);
	r->ca_ms = cas / (MF - 1);
	r->ms_max = srt[MF - 2];
	kcat(r->note, sizeof(r->note), " %d frames with partial update rects: %llu of %llu checked pixels wrong (tol 3); "
	    "frame p50 %.3f ms", MF, (unsigned long long)bad, (unsigned long long)n, srt[(MF - 2) / 2]);
	static const struct probe pr[] = { { "root", 250, 10 }, { "window", 30, 200 } };
	mv_x = 8 + 1.5 * (MF - 1);
	mv_y = 8 + 1.25 * (MF - 1);
	int po = comp_probes(C.img, 256, 256, 1, exp_moving, pr, 2, 5, r->note, sizeof(r->note));
	double c[3];
	exp_moving(mv_x + 20, mv_y + 20, c);
	int mo = px_diff(C.img + 4 * ((int)(256 - mv_y - 20) * 256 + (int)(mv_x + 20)), c) <= 5;
	kcat(r->note, sizeof(r->note), "; layers %d/3", po + mo);
	return !bad && n && po == 2 && mo;
}

/* the cases, in order; the pass rule is in the header comment */
static const struct {
	const char *name, *ref;
	int (*run)(struct comp_res *);
} comp_cases[] = {
	{ "windows", "analytic + cg + ws (below)", case_windows },
	{ "opacity", "analytic (+ cg where it supports group opacity)", case_opacity },
	{ "corners", "analytic distance function + cg (2% AA allowance)", case_corners },
	{ "mask", "analytic (+ cg where it supports masks)", case_mask },
	{ "shape", "analytic circle + cg (2% AA allowance)", case_shape },
	{ "text", "cg (CATextLayer through renderInContext) + presence", case_text },
	{ "shadow", "invariants (cg: information)", case_shadow },
	{ "backdrop", "invariants (CABackdropLayer + gaussianBlur: no software reference)", case_backdrop },
	{ "blur", "invariants (filters gaussianBlur: no software reference)", case_blur },
	{ "blend", "analytic (multiply, plusL, plusD; encoded or linear model)", case_blend },
	{ "images", "analytic ramp + trilinear invariants", case_images },
	{ "iosurface", "analytic, contents updated once (+ cg where it supports IOSurface contents)", case_iosurface },
	{ "colour", "analytic colour conversion + cg", case_colour },
	{ "windows2x", "analytic at 2x + cg", case_windows2x },
	{ "moving", "analytic per frame, partial updates", case_moving },
};
#define COMP_N (int)(sizeof(comp_cases) / sizeof(comp_cases[0]))

static const char *
comp_case_name(int i)
{
	return i >= 0 && i < COMP_N ? comp_cases[i].name : i == COMP_N ? "windows-ws" : i < 0 ? "setup" : "end";
}

/* the plain-windows tree in a borderless NSWindow, composited by WindowServer (its software compositor in this
   guest), captured in-process if CGWindowListCreateImage works in this session, against our windows render */
static int
case_ws(void *cg, struct comp_res *r)
{
	void *ak = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_NOW);
	CGImageRef (*wl)(CGRect, uint32_t, uint32_t, uint32_t) = dlsym(cg, "CGWindowListCreateImage");
	size_t (*iw)(CGImageRef) = dlsym(cg, "CGImageGetWidth"), (*ih)(CGImageRef) = dlsym(cg, "CGImageGetHeight");
	void (*draw)(CGContextRef, CGRect, CGImageRef) = dlsym(cg, "CGContextDrawImage");
	CGRect (*st_rect)(id, SEL) = dlsym(RTLD_DEFAULT_H, "objc_msgSend_stret");
	if (!ak || !objc_getClass("NSApplication") || !st_rect) {
		r->skip = 1;
		kcat(r->note, sizeof(r->note), " no AppKit");
		return 0;
	}
	Class vbl = objc_getClass("NSViewBackingLayer");
	if (!vbl || !class_respondsToSelector(vbl, sel_registerName("NS_setView:"))) {
		r->skip = 1;   /* layer-backed NSViews would throw in -[NSView setLayer:] (g53) */
		kcat(r->note, sizeof(r->note), " AppKit's CALayer methods are absent in this process (NS_setView:)");
		return 0;
	}
	id app = msg((id)objc_getClass("NSApplication"), "sharedApplication");
	((BOOL (*)(id, SEL, long))objc_msgSend)(app, sel_registerName("setActivationPolicy:"), 1);   /* accessory */
	msg(app, "finishLaunching");
	CGRect fr = { { 300, 300 }, { 256, 256 } };
	id win = ((id (*)(id, SEL, CGRect, uint64_t, uint64_t, BOOL))objc_msgSend)(msg((id)objc_getClass("NSWindow"),
	    "alloc"), sel_registerName("initWithContentRect:styleMask:backing:defer:"), fr, 0, 2, 0);
	setb(win, "setHasShadow:", 0);
	setb(win, "setOpaque:", 1);
	((void (*)(id, SEL, long))objc_msgSend)(win, sel_registerName("setLevel:"), 3);   /* floating */
	id view = ((id (*)(id, SEL, CGRect))objc_msgSend)(msg((id)objc_getClass("NSView"), "alloc"),
	    sel_registerName("initWithFrame:"), (CGRect){ { 0, 0 }, { 256, 256 } });
	tx_begin();
	id root = lay(nil, "CALayer", 0, 0, 256, 256);
	tree_windows(root);
	tx_end();
	msg_id(view, "setLayer:", root);
	setb(view, "setWantsLayer:", 1);
	msg_id(win, "setContentView:", view);
	msg(win, "orderFrontRegardless");
	id past = msg((id)objc_getClass("NSDate"), "distantPast"), mode = cfstr("kCFRunLoopDefaultMode");
	for (int i = 0; i < 30; i++) {
		pump_events(app, past, mode);
		msg((id)C.T, "flush");
		usleep(100000);
	}
	double scale = ((double (*)(id, SEL))objc_msgSend)(win, sel_registerName("backingScaleFactor"));
	id scr = msg((id)objc_getClass("NSScreen"), "mainScreen");
	CGRect sf = scr ? st_rect(scr, sel_registerName("frame")) : (CGRect){ { 0, 0 }, { 0, 0 } };
	uint32_t wid = (uint32_t)msg_u64(win, "windowNumber");
	kcat(r->note, sizeof(r->note), " window %u at screen points (300,300) 256x256 (top-left %.0f,%.0f in a %.0fx%.0f "
	    "screen, scale %.1f);", wid, 300.0, sf.s.h - 556, sf.s.w, sf.s.h, scale);
	int ok = -1;
	CGImageRef im = wl ? wl((CGRect){ { __builtin_inf(), __builtin_inf() }, { 0, 0 } }, 8 /* IncludingWindow */, wid,
	    1 /* BoundsIgnoreFraming */) : NULL;
	if (im && iw && ih && draw) {
		CGContextRef ctx = C.bmctx(C.ref, 256, 256, 8, 1024, C.srgb, 0x2002);
		memset(C.ref, 0, 256 * 256 * 4);
		if (ctx) {
			draw(ctx, (CGRect){ { 0, 0 }, { 256, 256 } }, im);
			C.ctx_release(ctx);
		}
		comp_ppm("windows", "ws", C.ref, 256, 256);
		struct cmpres d;
		comp_diff(C.win, C.ref, 256 * 256, 8, &d);
		uint64_t cn = 0, cb = comp_check(C.ref, 256, 256, 1, exp_rects, 3, 1, &cn, NULL);
		double f = 100.0 * d.over / d.n;
		ok = f <= 0.5;
		kcat(r->note, sizeof(r->note), " captured %zux%zu; vs analytic %llu of %llu wrong; ours vs WindowServer: %.2f%% "
		    "of pixels over 8 (max %d, mean %.2f), rule <= 0.5%% %s", iw(im), ih(im), (unsigned long long)cb,
		    (unsigned long long)cn, f, d.maxd, d.mean, ok ? "ok" : "EXCEEDED");
	} else {
		r->skip = 1;
		kcat(r->note, sizeof(r->note), " no in-process capture (CGWindowListCreateImage %s): the host's SCREEN_PNG "
		    "frames are the reference; holding the window 8 s", wl ? "returned NULL" : "absent");
	}
	fflush(stdout);
	for (int i = 0; i < 80; i++) {
		pump_events(app, past, mode);
		usleep(100000);
	}
	msg(win, "orderOut:");
	pump_events(app, past, mode);
	return ok == 1;
}

static int
cmd_comp(const char *dir)
{
	C.dir = dir;
	mkdir(dir, 0777);
	/* AppKit before anything touches CALayer: loaded late (g53, when the ws case opened it after the other cases),
	   CALayer lacked AppKit's methods (-[NSViewBackingLayer NS_setView:] unrecognized in -[NSView setLayer:]) */
	void *ak = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_NOW);
	Class vbl = ak ? objc_getClass("NSViewBackingLayer") : NULL;
	printf("umtltest: comp: AppKit %s first; its CALayer methods (NS_setView:) %s\n", ak ? "loaded" : "NOT loaded",
	    vbl && class_respondsToSelector(vbl, sel_registerName("NS_setView:")) ? "present" : "ABSENT");
	C.dev = find_ours();
	void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
	void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_NOW);
	if (!C.dev || !qc || !cg) {
		printf("umtltest: comp FAIL: device %p QuartzCore %p CoreGraphics %p\n", (void *)C.dev, qc, cg);
		return 1;
	}
	if (!getenv("UMTL_COMP_NOTRACE")) {
		rec_install();
	}
	CGColorSpaceRef (*cs_named)(CFStringRef) = sym(cg, "CGColorSpaceCreateWithName");
	const CFStringRef *srgb = sym(cg, "kCGColorSpaceSRGB"), *p3 = sym(cg, "kCGColorSpaceDisplayP3"),
	    *lin = sym(cg, "kCGColorSpaceLinearSRGB");
	C.color = sym(cg, "CGColorCreate");
	C.bmctx = sym(cg, "CGBitmapContextCreate");
	C.bmimg = sym(cg, "CGBitmapContextCreateImage");
	C.ctx_release = sym(cg, "CGContextRelease");
	C.ellipse = sym(cg, "CGPathCreateWithEllipseInRect");
	C.rectpath = sym(cg, "CGPathCreateWithRect");
	C.media_time = sym(qc, "CACurrentMediaTime");
	const id *nn = sym(qc, "kCAFilterNearest"), *ll = sym(qc, "kCAFilterLinear"), *tl = sym(qc, "kCAFilterTrilinear"),
	    *ck = sym(qc, "kCARendererColorSpace");
	C.L = objc_getClass("CALayer");
	C.T = objc_getClass("CATransaction");
	if (!cs_named || !srgb || !C.color || !C.bmctx || !C.bmimg || !C.ctx_release || !C.ellipse || !C.rectpath ||
	    !C.media_time || !nn || !ll || !tl || !ck || !C.L || !C.T || !objc_getClass("CARenderer")) {
		printf("umtltest: comp FAIL: CoreGraphics/QuartzCore symbols missing\n");
		return 1;
	}
	C.srgb = cs_named(*srgb);
	C.p3 = p3 ? cs_named(*p3) : NULL;
	C.lin = lin ? cs_named(*lin) : NULL;
	C.nearest = *nn;
	C.linear = *ll;
	C.trilinear = *tl;
	C.cs_key = *ck;
	C.img = calloc(512 * 512, 4);
	C.ref = calloc(512 * 512, 4);
	C.win = calloc(256 * 256, 4);
	C.buf = ((id (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(C.dev, sel_registerName("newBufferWithLength:options:"),
	    512 * 512 * 4, 0);
	C.q = msg(C.dev, "newCommandQueue");
	if (!C.img || !C.ref || !C.win || !C.buf || !C.q) {
		printf("umtltest: comp FAIL: buffers\n");
		return 1;
	}
	printf("umtltest: comp: pid %d, output %s. Pass rule (fixed before the first run): analytic 0 wrong pixels outside "
	    "1-point edge bands (tol 3/255, 4 for colour conversion, ramps, blend modes); cg only where it agrees with the "
	    "analytic expectation on 99%% of pixels, then <= F%% of pixels over T; listed invariants; no creation failure, "
	    "no host draws_skipped/textures_refused/ops_dropped growth; every layer probe shows its layer. ms per frame: "
	    "information only (llvmpipe)\n", getpid(), dir);
	/* orientation of the readback (as cmd_ca): a red square in the layer's bottom-left quadrant */
	{
		tx_begin();
		id root = solid(nil, 0, 0, 256, 256, 0.1, 0.2, 0.6);
		solid(root, 16, 16, 96, 96, 1, 0, 0);
		tx_end();
		struct comp_tgt t;
		memset(&t, 0, sizeof(t));
		if (!comp_target(&t, root, 256, 256)) {
			printf("umtltest: comp FAIL: no CARenderer on our device\n");
			return 1;
		}
		C.flipped = 0;
		comp_frame(&t, (CGRect){ { 0, 0 }, { 256, 256 } }, C.img, NULL);
		const uint8_t *top = C.img + 4 * (40 * 256 + 40);   /* row 40 from the top of the readback */
		C.flipped = top[2] > 200 && top[1] < 50;
		printf("umtltest: comp: readback row 0 is the layer %s\n", C.flipped ? "bottom" : "top");
		comp_untarget(&t);
	}
	SEL gsel = sel_registerName("_umtlGuestStats:hostStats:");
	BOOL (*stats)(id, SEL, struct umtl_gstats *, struct umtl_stats *) = (void *)objc_msgSend;
	int npass = 0, nfail = 0, nskip = 0;
	char failed[400] = "", skipped[400] = "";
	for (int i = 0; i <= COMP_N; i++) {
		void *pool = objc_autoreleasePoolPush();
		struct comp_res r;
		memset(&r, 0, sizeof(r));
		struct umtl_gstats g0, g1;
		struct umtl_stats h0, h1;
		memset(&h0, 0, sizeof(h0));
		memset(&h1, 0, sizeof(h1));
		if (i == COMP_N && !getenv("UMTL_COMP_NOTRACE")) {
			rec_print();   /* before the AppKit/WindowServer case, which uses no CARenderer of ours */
		}
		int have = stats(C.dev, gsel, &g0, &h0);
		rt_case = i;
		rt_fail_case = 0;
		uint64_t gd0 = __atomic_load_n(&rt_dropped, __ATOMIC_RELAXED);
		int ok = i < COMP_N ? comp_cases[i].run(&r) : case_ws(cg, &r);
		uint64_t gd = __atomic_load_n(&rt_dropped, __ATOMIC_RELAXED) - gd0;
		have = have && stats(C.dev, gsel, &g1, &h1);
		uint64_t sk = h1.draws_skipped - h0.draws_skipped, tr = h1.textures_refused - h0.textures_refused,
		    od = h1.ops_dropped - h0.ops_dropped;
		int clean = rt_fail_case == 0 && !gd && (!have || (!sk && !tr && !od));
		const char *v = r.skip ? "SKIP" : ok && clean ? "PASS" : "FAIL";
		char gds[24];
		snprintf(gds, sizeof(gds), drop_off >= 0 ? "%llu" : "n/a", (unsigned long long)gd);
		printf("umtltest: comp case %s [ref: %s]:%s; creation failures %u; commands our bundle dropped %s; host draws "
		    "skipped %llu, textures refused %llu, ops dropped %llu%s; %.2f ms first frame, %.2f ms/frame over %d (CA "
		    "calls %.2f, max %.2f) -> %s\n",
		    comp_case_name(i), i < COMP_N ? comp_cases[i].ref : "WindowServer software compositor capture", r.note,
		    rt_fail_case, gds, (unsigned long long)sk, (unsigned long long)tr, (unsigned long long)od,
		    have ? "" : " (no host stats)", r.first_ms, r.ms, r.frames, r.ca_ms, r.ms_max, v);
		fflush(stdout);
		if (r.skip) {
			nskip++;
			kcat(skipped, sizeof(skipped), " %s", comp_case_name(i));
		} else if (ok && clean) {
			npass++;
		} else {
			nfail++;
			kcat(failed, sizeof(failed), " %s", comp_case_name(i));
		}
		objc_autoreleasePoolPop(pool);
	}
	rt_case = COMP_N + 1;
	printf("umtltest: comp %s (%d of %d cases passed; failed:%s; skipped:%s). Not covered: SkyLight's own compositor "
	    "code (WindowServer composites in software here) and the display-to-accelerator link\n", nfail ? "FAIL" : "PASS",
	    npass, COMP_N + 1, nfail ? failed : " none", nskip ? skipped : " none");
	fflush(stdout);
	return nfail ? 1 : 0;
}
