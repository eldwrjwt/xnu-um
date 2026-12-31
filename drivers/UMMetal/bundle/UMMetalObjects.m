/*
 * UMMetal M2 objects: command queue, command buffer, render (load/clear/store) and blit encoders, buffers, textures.
 * drivers/UMMetal/DESIGN.md sections 2-5; wire format drivers/UMMetal/wire/umtl.h; transport umtl_chan.c.
 *
 * Model:
 *   - Objects are plain NSObject subclasses that adopt Metal's public protocols at +load (by name: Metal's own
 *     protocol objects). Required methods not implemented yet get a logged 0-stub via um_resolve_stub (the to-do
 *     list), so a caller that reaches one is visible in the log instead of crashing.
 *   - Resources: the guest picks the handle, pushes BUFFER_CREATE / TEXTURE_CREATE right away and DESTROY at dealloc.
 *     Shared/managed buffers live in guest memory (AllocMemory chunks or ImportMemory for ...NoCopy), so the host
 *     reads and writes the very same pages (zero copy). Textures live on the host (PRIVATE on the wire), and CPU
 *     access (replaceRegion/getBytes) goes through a staging buffer and one GPU copy per call: then the host copies
 *     a texture only when the CPU changed it, not in every command buffer that samples it. Exceptions are linear
 *     images in guest memory: IOSurface textures (the CPU writes the surface directly), and, with
 *     UMMETAL_LINEAR_TEX=1, shared/managed textures with one mip level and one sample (256-byte rows; the host
 *     then uploads them in every command buffer that samples them).
 *   - Command buffers encode into private memory; commit pushes CB_BEGIN, the records, CB_COMMIT(fence 0, value) as
 *     one ring write. Completion: status->timeline[0] >= value. Resources used by a command buffer stay retained
 *     until it completed (Metal's rule), reaped when a later commit or wait sees the fence, or by the completion
 *     thread, which exists only once a completed/scheduled handler was added.
 *   - Every record is validated here with the host decoder's rules first (umtl_decode.c): the host treats a bad
 *     record as a fatal slot error, so an application mistake must cost one dropped command, not the GPU.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "ummetal.h"

extern const CFStringRef MTLCommandBufferErrorDomain;   /* Metal.framework, public */

/* largest guest-side shadow of memory the host does not map (...NoCopy buffers, IOSurfaces; P-G8) */
#define UM_SHADOW_MAX (64ull << 20)

/* ------------------------------------------------------------------ typed views of Metal's own descriptor objects */
@protocol UMTexDescAPI
- (NSUInteger)textureType;
- (NSUInteger)pixelFormat;
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)depth;
- (NSUInteger)mipmapLevelCount;
- (NSUInteger)arrayLength;
- (NSUInteger)sampleCount;
- (NSUInteger)usage;
- (NSUInteger)storageMode;
- (NSUInteger)cpuCacheMode;
- (NSUInteger)hazardTrackingMode;
@end
@protocol UMRPDescAPI
- (id)colorAttachments;
- (id)depthAttachment;
- (id)stencilAttachment;
@end
@protocol UMIndexedAPI
- (id)objectAtIndexedSubscript:(NSUInteger)i;
@end
@protocol UMAttAPI
- (id)texture;
- (NSUInteger)level;
- (NSUInteger)slice;
- (NSUInteger)depthPlane;
- (NSUInteger)loadAction;
- (NSUInteger)storeAction;
- (MTLClearColor)clearColor;
@end
@protocol UMDepthAttAPI
- (double)clearDepth;
@end
@protocol UMStencilAttAPI
- (uint32_t)clearStencil;
@end

/* ------------------------------------------------------------------ pixel formats (= umtl_decode.c fmts[]) */
struct um_fmt {
	uint16_t mtl;
	uint8_t bytes, kind, renderable;   /* kind: 0 color, 1 depth, 2 stencil, 3 depth+stencil */
};
/* Values and names checked against Metal.framework's MTLPixelFormatGetName (umtltest pixfmts, boot76). Planned:
   block-compressed (130-236), 4:2:2 (240, 241), bfloat (26, 66, 116), packed 16-bit (40-44), stencil views (261,
   262). */
static const struct um_fmt um_fmts[] = {
	{ 1, 1, 0, 0 },      /* A8Unorm */
	{ 10, 1, 0, 1 },     /* R8Unorm */
	{ 11, 1, 0, 1 },     /* R8Unorm_sRGB */
	{ 12, 1, 0, 1 },     /* R8Snorm */
	{ 13, 1, 0, 1 },     /* R8Uint */
	{ 14, 1, 0, 1 },     /* R8Sint */
	{ 20, 2, 0, 1 },     /* R16Unorm */
	{ 22, 2, 0, 1 },     /* R16Snorm */
	{ 23, 2, 0, 1 },     /* R16Uint */
	{ 24, 2, 0, 1 },     /* R16Sint */
	{ 25, 2, 0, 1 },     /* R16Float */
	{ 30, 2, 0, 1 },     /* RG8Unorm */
	{ 31, 2, 0, 1 },     /* RG8Unorm_sRGB */
	{ 32, 2, 0, 1 },     /* RG8Snorm */
	{ 33, 2, 0, 1 },     /* RG8Uint (CoreVideo / VideoToolbox transfers, boot75) */
	{ 34, 2, 0, 1 },     /* RG8Sint */
	{ 53, 4, 0, 1 },     /* R32Uint */
	{ 54, 4, 0, 1 },     /* R32Sint */
	{ 55, 4, 0, 1 },     /* R32Float */
	{ 60, 4, 0, 1 },     /* RG16Unorm */
	{ 62, 4, 0, 1 },     /* RG16Snorm */
	{ 63, 4, 0, 1 },     /* RG16Uint */
	{ 64, 4, 0, 1 },     /* RG16Sint */
	{ 65, 4, 0, 1 },     /* RG16Float */
	{ 70, 4, 0, 1 },     /* RGBA8Unorm */
	{ 71, 4, 0, 1 },     /* RGBA8Unorm_sRGB */
	{ 72, 4, 0, 1 },     /* RGBA8Snorm */
	{ 73, 4, 0, 1 },     /* RGBA8Uint */
	{ 74, 4, 0, 1 },     /* RGBA8Sint */
	{ 80, 4, 0, 1 },     /* BGRA8Unorm */
	{ 81, 4, 0, 1 },     /* BGRA8Unorm_sRGB */
	{ 90, 4, 0, 1 },     /* RGB10A2Unorm */
	{ 91, 4, 0, 1 },     /* RGB10A2Uint */
	{ 92, 4, 0, 1 },     /* RG11B10Float */
	{ 93, 4, 0, 0 },     /* RGB9E5Float (sampled only) */
	{ 94, 4, 0, 1 },     /* BGR10A2Unorm */
	{ 103, 8, 0, 1 },    /* RG32Uint */
	{ 104, 8, 0, 1 },    /* RG32Sint */
	{ 105, 8, 0, 1 },    /* RG32Float */
	{ 110, 8, 0, 1 },    /* RGBA16Unorm */
	{ 112, 8, 0, 1 },    /* RGBA16Snorm */
	{ 113, 8, 0, 1 },    /* RGBA16Uint */
	{ 114, 8, 0, 1 },    /* RGBA16Sint */
	{ 115, 8, 0, 1 },    /* RGBA16Float */
	{ 123, 16, 0, 1 },   /* RGBA32Uint */
	{ 124, 16, 0, 1 },   /* RGBA32Sint */
	{ 125, 16, 0, 1 },   /* RGBA32Float */
	{ 250, 2, 1, 1 },    /* Depth16Unorm */
	{ 252, 4, 1, 1 },    /* Depth32Float */
	{ 253, 1, 2, 1 },    /* Stencil8 */
	{ 255, 4, 3, 1 },    /* Depth24Unorm_Stencil8 */
	{ 260, 8, 3, 1 },    /* Depth32Float_Stencil8 */
};

static const struct um_fmt *
um_fmt(NSUInteger mtl)
{
	for (unsigned i = 0; i < sizeof(um_fmts) / sizeof(um_fmts[0]); i++) {
		if (um_fmts[i].mtl == mtl) {
			return &um_fmts[i];
		}
	}
	return NULL;
}

int
um_pixfmt_kind(NSUInteger mtl)
{
	const struct um_fmt *f = um_fmt(mtl);
	return f ? f->kind : -1;
}

/* 0.8: why this device cannot have a texture of f with this usage, or NULL. These are the host's own refusals,
   which are fatal slot errors (wire/umtl.h UMTL_RESP_FORMATS), so the guest refuses first and the caller gets nil.
   A host older than 0.8 sends no caps: then the built-in table holds, minus R8Unorm_sRGB and RG8Unorm_sRGB, which
   Vulkan does not require (lavapipe lacks both). */
static const char *
um_fmt_refused(struct umtl_chan *c, const struct um_fmt *f, NSUInteger usage)
{
	uint8_t caps = 0;
	if (!c || !umtl_chan_fmt_caps(c, f->mtl, &caps)) {
		return f->mtl == 11 || f->mtl == 31 ? "optional in Vulkan, and the host sent no format caps" : NULL;
	}
	if (!(caps & UMTL_FMT_COPY)) {
		return "the GPU does not have it";
	}
	if ((usage & UMTL_USAGE_SHADER_READ) && !(caps & UMTL_FMT_SAMPLE)) {
		return "the GPU cannot sample it (ShaderRead usage)";
	}
	if ((usage & UMTL_USAGE_RENDER_TARGET) && !(caps & UMTL_FMT_RENDER)) {
		return "the GPU cannot render to it (RenderTarget usage)";
	}
	return NULL;
}

static int
um_fmt_gate(struct umtl_chan *c, const struct um_fmt *f, NSUInteger usage, const char *what)
{
	const char *why = um_fmt_refused(c, f, usage);
	if (why) {
		static int nlog;
		if (__atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 16) {
			syslog(LOG_NOTICE, "UMMetal: %s: pixel format %u with usage %#lx refused: %s", what, f->mtl,
			    (unsigned long)usage, why);
		}
		return 0;
	}
	return 1;
}

/* 0.9: a shape beyond the device's limits for the format (UMTL_RESP_TEXLIMITS) is refused here (nil), as the host
   would refuse it (since h14 without a slot error, but a texture without contents). Without the record (an older
   host), only the wire limits apply, checked by the caller. */
static uint32_t
um_tl_of(NSUInteger type)
{
	return type == UMTL_TEX_1D || type == UMTL_TEX_1D_ARRAY ? UMTL_TL_1D :
	    type == UMTL_TEX_CUBE || type == UMTL_TEX_CUBE_ARRAY ? UMTL_TL_CUBE : type == UMTL_TEX_3D ? UMTL_TL_3D : UMTL_TL_2D;
}

static int
um_shape_gate(struct umtl_chan *c, const struct um_fmt *f, NSUInteger type, NSUInteger w, NSUInteger h, NSUInteger d,
    NSUInteger layers, NSUInteger mips, NSUInteger smp)
{
	struct umtl_tex_limit l;
	const char *off = getenv("UMMETAL_SHAPE_GATE");   /* test aid (umtltest shapes): 0 = the host decides */
	if ((off && off[0] == '0') || !umtl_chan_tex_limit(c, f->mtl, um_tl_of(type), &l)) {
		return 1;
	}
	unsigned sb = smp == 1 ? 0 : smp == 2 ? 1 : smp == 4 ? 2 : smp == 8 ? 3 : 8;
	const char *why = !l.width ? "the GPU makes no texture of this type in this format" :
	    w > l.width || h > l.height || d > l.depth ? "larger than the GPU makes" :
	    layers > l.layers ? "more array layers than the GPU makes" : mips > l.mips ? "more mipmap levels than the GPU makes" :
	    (sb > 7 || !(l.samples & (1u << sb))) ? "a sample count the GPU does not make" : NULL;
	if (!why) {
		return 1;
	}
	static int nlog;
	if (__atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 16) {
		syslog(LOG_NOTICE, "UMMetal: texture refused: pixel format %u type %lu %lux%lux%lu layers %lu mips %lu "
		    "samples %lu: %s (at most %ux%ux%u, %u layers, %u mips, sample mask %#x)", f->mtl, (unsigned long)type,
		    (unsigned long)w, (unsigned long)h, (unsigned long)d, (unsigned long)layers, (unsigned long)mips,
		    (unsigned long)smp, why, l.width, l.height, l.depth, l.layers, l.mips, l.samples);
	}
	return 0;
}

/* -supportsTextureSampleCount: from the device's 2D sample mask of BGRA8Unorm (80) when the host sent its limits */
int
um_device_sample_count_ok(struct umtl_chan *c, NSUInteger n)
{
	int builtin = n == 1 || n == 2 || n == 4 || n == 8;
	struct umtl_tex_limit l;
	if (!builtin || !c || !umtl_chan_tex_limit(c, 80, UMTL_TL_2D, &l)) {
		return builtin;
	}
	unsigned sb = n == 1 ? 0 : n == 2 ? 1 : n == 4 ? 2 : 3;
	return (l.samples >> sb) & 1;
}

static uint32_t
mipdim(uint32_t d, uint32_t level)
{
	d >>= level;
	return d ? d : 1;
}

static int
fits(uint64_t a, uint64_t b, uint64_t lim)
{
	return a <= lim && b <= lim - a;
}

static int
um_is(id o, Class k)
{
	for (Class c = o ? object_getClass(o) : NULL; c; c = class_getSuperclass(c)) {
		if (c == k) {
			return 1;
		}
	}
	return 0;
}

static void
um_set_label(CFStringRef *slot, id label)
{
	if (label) {
		CFRetain((CFTypeRef)label);
	}
	if (*slot) {
		CFRelease(*slot);
	}
	*slot = (CFStringRef)label;
}

static id um_new_texture_buffer(id buf, id desc, NSUInteger off, NSUInteger bpr);

/* ------------------------------------------------------------------ class declarations */
@interface UMMetalResource : NSObject {
@public
	id _dev;
	struct umtl_chan *_chan;
	uint32_t _handle;
	uint32_t _storage;        /* Metal storage mode the application asked for */
	NSUInteger _options;
	CFStringRef _label;
	uint64_t _protection;     /* MTLResourceSPI protectionOptions (kept; no protected memory here) */
	int _owner_pid;           /* setResponsibleProcess: (kept for accounting only) */
	id _heap;                 /* the UMMetalHeap it was made from (not retained: the heap outlives its use), or nil */
}
- (id)device;
- (NSUInteger)storageMode;
- (NSUInteger)resourceOptions;
@end

@interface UMMetalBuffer : UMMetalResource {
@public
	struct umtl_alloc _mem;
	NSUInteger _length;
	void (^_dealloc)(void *, NSUInteger);
	void *_ptr;
	int _sh;                  /* ...NoCopy whose import the host refused (P-G8: not in the GPU window): _ptr is the
	                             caller's memory, _mem a GPU-window shadow synced per command buffer */
}
- (NSUInteger)length;
- (void *)contents;
@end

@interface UMMetalTexture : UMMetalResource {
@public
	const struct um_fmt *_fmt;
	uint32_t _type, _w, _h, _d, _mips, _layers, _samples, _usage;
	uint32_t _wire_storage;
	int _linear, _cpu;        /* linear: image in guest memory; cpu: CPU access allowed (staged if not linear) */
	uint32_t _bpr, _bpi;
	struct umtl_alloc _mem;
	void *_surf;              /* IOSurfaceRef (retained) of newTextureWithDescriptor:iosurface:plane:, else NULL */
	uint32_t _plane;
	int _surf_copied;         /* the import is a GPU-window copy: synced at commit (to GPU) and completion (back) */
	uint8_t *_sh_src, *_sh_va;   /* guest-side shadow (the kernel refused the import): _sh_len bytes of the surface
	                                at _sh_src mirrored at _sh_va, a GPU-window chunk; synced like _surf_copied */
	uint64_t _sh_len;
	UMMetalBuffer *_parent;   /* -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:]: the buffer (retained) */
	uint64_t _parent_off;
	UMMetalTexture *_root;    /* a texture view: the texture whose memory it reads (retained) */
	uint32_t _wire_mem;       /* what TEXTURE_CREATE named: memory and offset (views alias it) */
	uint64_t _wire_off;
	uint32_t _cpu_ups;        /* replaceRegion calls (tile-pass diagnostics) */
}
@end

@interface UMMetalCommandQueue : NSObject {
@public
	id _dev;
	struct umtl_chan *_chan;
	CFStringRef _label;
	id _subq, _compq;            /* MTLCommandQueueSPI dispatch queues (kept; work is submitted inline) */
	uint64_t _prio, _bgprio;
}
@end

@interface UMMetalCommandBuffer : NSObject {
@public
	id _queue, _dev;
	struct umtl_chan *_chan;
	CFStringRef _label;
	uint8_t *_rec;
	uint32_t _len, _cap;
	id *_refs;
	uint32_t _nrefs, _caprefs;
	int _retains;
	int _state;               /* MTLCommandBufferStatus: 0 not enqueued, 1 enqueued, 2 committed, 4 completed, 5 error */
	int _dropped;             /* records dropped while encoding (invalid or unsupported) */
	uint64_t _value;
	id _enc;                  /* open encoder (not retained) */
	void **_done_blocks, **_sched_blocks;
	uint32_t _ndone, _nsched;
	id *_surfs;               /* copy-backed resources the command buffer uses (retained): see cb_surf_track */
	uint8_t *_surfwr;         /* per entry: the GPU may write it (synced back at completion) */
	uint32_t _nsurf, _capsurf;
	uint64_t _wbt;            /* write-back ticket of the claim (0: none; UINT64_MAX: untracked), see cb_surf_claim */
	int _wbto;                /* a write-back it depends on failed or timed out: status Error (see -error) */
	id _udict;                /* userDictionary (MPS), made on first use */
	int _surf_w;              /* the GPU may write an IOSurface: "scheduled" waits for completion (see cb_sched_late) */
}
- (id)renderCommandEncoderWithDescriptor:(id)rpd;
- (id)blitCommandEncoder;
@end

@interface UMMetalEncoder : NSObject {
@public
	UMMetalCommandBuffer *_cb;
	CFStringRef _label;
	int _ended;
}
- (void)endEncoding;
@end
@interface UMMetalRenderEncoder : UMMetalEncoder {
@public
	int _began;
	uint32_t _w, _h;            /* render target size (scissor bounds) */
	id _pso;                    /* kept alive by the command buffer (cb_keep) */
	uint32_t _topo;             /* its MTLPrimitiveTopologyClass */
	uint32_t _cull, _winding, _fill;
	id _bound[2][UMTL_MAX_VBUF];   /* UMMetalBuffer per stage/index (for set*BufferOffset:) */
	struct umtl_set_depth_stencil _ds;   /* 0.4: what the host has (Metal's defaults until the first send) */
	int _has_ds;                /* the pass has a depth or stencil attachment */
	/* tile-pass diagnostics: a pass into an IOSurface of 1e6 pixels or more (the first 24 per process) */
	int _diag;
	uint32_t _dw, _dh, _dfmt, _dusage, _dload, _dstore, _ndraws, _ndtex;
	float _dclear[4];
	id _dtex[8];
	uint8_t _dstage[8], _didx[8];
}
@end
@interface UMMetalBlitEncoder : UMMetalEncoder
@end
@interface UMMetalComputeEncoder : UMMetalEncoder {   /* 0.5 */
@public
	int _began;                 /* COMPUTE_BEGIN sent */
	uint32_t _pso, _max;        /* pipeline handle and its maxTotalThreadsPerThreadgroup */
	id _bound[UMTL_MAX_VBUF];   /* for setBufferOffset:atIndex: */
	uint32_t _tgmem[UMTL_MAX_VBUF];   /* setThreadgroupMemoryLength:atIndex: */
}
@end

/* ------------------------------------------------------------------ command buffer helpers */
static void
cb_rec(UMMetalCommandBuffer *cb, const void *rec, uint32_t size)
{
	if (cb->_state >= 2) {
		UM_WARN_ONCE("encoding into a committed command buffer: dropped");
		return;
	}
	if (cb->_len + size > cb->_cap) {
		uint32_t cap = cb->_cap ? cb->_cap : 1024;
		while (cap < cb->_len + size) {
			cap *= 2;
		}
		uint8_t *n = realloc(cb->_rec, cap);
		if (!n) {
			cb->_dropped++;
			return;
		}
		cb->_rec = n;
		cb->_cap = cap;
	}
	memcpy(cb->_rec + cb->_len, rec, size);
	cb->_len += size;
}

static void cb_surf_track(UMMetalCommandBuffer *cb, id res, int wr);

static void
cb_use(UMMetalCommandBuffer *cb, id res)
{
	cb_surf_track(cb, res, 0);
	if (!cb->_retains || !res) {
		return;
	}
	for (uint32_t i = cb->_nrefs > 8 ? cb->_nrefs - 8 : 0; i < cb->_nrefs; i++) {
		if (cb->_refs[i] == res) {
			return;
		}
	}
	if (cb->_nrefs == cb->_caprefs) {
		uint32_t cap = cb->_caprefs ? 2 * cb->_caprefs : 16;
		id *n = realloc(cb->_refs, cap * sizeof(id));
		if (!n) {
			return;
		}
		cb->_refs = n;
		cb->_caprefs = cap;
	}
	cb->_refs[cb->_nrefs++] = [res retain];
}

/* retain until the command buffer completed, whatever retainedReferences says: objects whose DESTROY would reach
   the ring before this command buffer's records (pipeline states) */
static void
cb_keep(UMMetalCommandBuffer *cb, id obj)
{
	int r = cb->_retains;
	cb->_retains = 1;
	cb_use(cb, obj);
	cb->_retains = r;
}

/* Resources whose GPU-visible memory is a copy of guest memory outside the GPU window (P-G8):
 *  - IOSurface textures whose import the kernel made a GPU-window copy (_surf_copied): SyncIOSurface;
 *  - guest-side shadows, made here when the host refused an import: ...NoCopy buffers (_sh) and IOSurface textures
 *    (_sh_va), and textures over such a buffer (_parent; the buffer is what is tracked).
 * The copy is brought up to date before the GPU runs and written back once it completed, the latter only where this
 * command buffer may have written: render-pass attachments, blit destinations (cb_use_w), and textures bound to a
 * shader with shader-write usage (cb_use_tex). A texture that merely has render-target or shader-write usage but is
 * only read here is not written back: its copy dates from the commit, so writing it back would undo whatever the CPU
 * (or another process) wrote to the surface while the GPU ran (Preview's PDF page turned black that way, planned
 * to confirm). UMMETAL_SURF_WB=usage restores the old usage rule for A/B runs. Buffers written by shaders are not synced back (no compute encoder here; fragment-stage buffer stores
 * into a ...NoCopy buffer are not seen by the CPU: planned). Zero-copy imports need none of this. */
/* UMMETAL_SURF_WB=usage: the pre-dev30 rule (write back every texture with render-target or shader-write usage) */
static int
um_surf_wb_usage(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("UMMETAL_SURF_WB");
		v = e && strcmp(e, "usage") == 0;
	}
	return v;
}

static id
sh_owner(id res, int *wr)
{
	if (!res) {
		return nil;
	}
	if (um_is(res, [UMMetalBuffer class])) {
		return ((UMMetalBuffer *)res)->_sh ? res : nil;
	}
	if (!um_is(res, [UMMetalTexture class])) {
		return nil;
	}
	UMMetalTexture *t = res;
	if (um_surf_wb_usage() && (t->_usage & (UMTL_USAGE_RENDER_TARGET | UMTL_USAGE_SHADER_WRITE))) {
		*wr = 1;
	}
	if (t->_root) {
		t = t->_root;
		res = t;
	}
	if (t->_parent) {
		return t->_parent->_sh ? (id)t->_parent : nil;
	}
	return t->_surf_copied || t->_sh_va ? res : nil;
}

static void
cb_surf_track(UMMetalCommandBuffer *cb, id res, int wr)
{
	if (wr && res && um_is(res, [UMMetalTexture class])) {
		UMMetalTexture *t = res;
		if (t->_surf || (t->_root && t->_root->_surf)) {
			cb->_surf_w = 1;
		}
	}
	if (!(res = sh_owner(res, &wr))) {
		return;
	}
	for (uint32_t i = 0; i < cb->_nsurf; i++) {
		if (cb->_surfs[i] == res) {
			cb->_surfwr[i] |= (uint8_t)wr;
			return;
		}
	}
	if (cb->_nsurf == cb->_capsurf) {
		uint32_t cap = cb->_capsurf ? 2 * cb->_capsurf : 4;
		id *n = realloc(cb->_surfs, cap * sizeof(id));
		if (n) {
			cb->_surfs = n;
		}
		uint8_t *w = n ? realloc(cb->_surfwr, cap) : NULL;
		if (!w) {
			cb->_dropped++;
			return;
		}
		cb->_surfwr = w;
		cb->_capsurf = cap;
	}
	cb->_surfwr[cb->_nsurf] = (uint8_t)wr;
	cb->_surfs[cb->_nsurf++] = [res retain];
}

/* a blit destination: written by the GPU */
static void
cb_use_w(UMMetalCommandBuffer *cb, id res)
{
	cb_surf_track(cb, res, 1);
	cb_use(cb, res);
}

/* useResource:usage: (argument buffers): MTLResourceUsageWrite (1 << 1) means the GPU may write it */
static void
cb_use_u(UMMetalCommandBuffer *cb, id res, NSUInteger usage)
{
	if (usage & 2) {
		cb_use_w(cb, res);
	} else {
		cb_use(cb, res);
	}
}

/* a texture bound to a shader stage: the shader may write it only if it has shader-write usage */
static void
cb_use_tex(UMMetalCommandBuffer *cb, id tex)
{
	UMMetalTexture *t = tex;
	int wr = (t->_usage & UMTL_USAGE_SHADER_WRITE) != 0;
	if (!wr && t->_usage & UMTL_USAGE_RENDER_TARGET && (t->_surf_copied || t->_sh_va || (t->_root &&
	    (t->_root->_surf_copied || t->_root->_sh_va)))) {
		static int nro;
		if (__atomic_fetch_add(&nro, 1, __ATOMIC_RELAXED) < 8) {
			syslog(LOG_NOTICE, "UMMetal: IOSurface copy of a %ux%u render-target texture only sampled: not written "
			    "back%s", t->_w, t->_h, um_surf_wb_usage() ? " (except under UMMETAL_SURF_WB=usage)" : "");
		}
	}
	cb_surf_track(cb, tex, wr);
	cb_use(cb, tex);
}

/* 0, or -1: the kernel's SyncIOSurface failed (the surface keeps its old contents) */
static int
sh_sync(UMMetalCommandBuffer *cb, id res, int dir)
{
	if (um_is(res, [UMMetalBuffer class])) {
		UMMetalBuffer *b = res;
		if (dir == 1) {
			memcpy(b->_mem.va, b->_ptr, b->_length);
		} else {
			memcpy(b->_ptr, b->_mem.va, b->_length);
		}
		umtl_chan_count_cpu_copy(cb->_chan, b->_length);
		return 0;
	}
	UMMetalTexture *t = res;
	if (t->_sh_va) {
		if (dir == 1) {
			memcpy(t->_sh_va, t->_sh_src, t->_sh_len);
		} else {
			memcpy(t->_sh_src, t->_sh_va, t->_sh_len);
		}
		umtl_chan_count_cpu_copy(cb->_chan, t->_sh_len);
	} else if (umtl_chan_surface_sync(cb->_chan, t->_mem.mem, 0, 0, dir) < 0) {
		UM_WARN_ONCE("IOSurface sync with the GPU failed");
		return -1;
	}
	return 0;
}

static void
cb_surf_commit(UMMetalCommandBuffer *cb)
{
	for (uint32_t i = 0; i < cb->_nsurf; i++) {
		sh_sync(cb, cb->_surfs[i], 1);
	}
}

static void um_peek(UMMetalTexture *t, char *out, size_t n, int may_stage);
static int um_tile_diag(void);

/* P-MTL ca-ios (28 Dec): surface write-backs that were claimed and have not finished. A claim takes a command buffer's
   surfaces (once, whoever sees it done first) under um_fl_lock, in the same step as taking the command buffer off the
   in-flight list, and hands out the next ticket. A thread that waited for a command buffer notes the last ticket while
   it still holds um_fl_lock (um_reap(1)) and then waits only for the claims up to that ticket: every earlier command
   buffer's surfaces are then current, whichever thread copies them, and write-backs claimed later (other surfaces'
   traffic) never hold it up. Before, the loser of the claim returned at once, and a reader could copy a surface while
   the completion thread was still writing it back (prom24 gate p24g, run p24cai-p1: ca-ios frame 0 read 0,0,0,0 in its
   first rows, right 20 ms later).
   Locks: um_wb_lock is a leaf (taken inside um_fl_lock by a claim, alone otherwise) and never held while waiting or
   copying. The wait is bounded (UM_WB_WAIT_NS): a write-back ends by itself, since sh_sync is a memcpy or one
   SyncIOSurface call (no host wait; at worst behind fImportLock while a ReleaseMemory waits up to 5 s for the host).
   If the bound is reached anyway the wait fails: the waiting command buffer reports an error (status Error, see
   -error), syslog says so and the timeouts counter (_umtlWriteBackStats:) counts it, so stale pixels are never shown
   silently. A claim that cannot be tracked (no memory) is counted and makes every wait wait for it as well. */
#define UM_WB_WAIT_NS 10000000000ull
static os_unfair_lock um_wb_lock = OS_UNFAIR_LOCK_INIT;
static uint64_t um_wb_last;                /* last ticket handed out (um_wb_lock; read under um_fl_lock) */
static uint64_t *um_wb_pend;               /* tickets claimed, write-back not finished (um_wb_lock) */
static uint32_t um_wb_npend, um_wb_cap;
static uint32_t um_wb_untracked;           /* claims without a ticket (no memory), not finished (um_wb_lock) */
static uint64_t um_wb_st[6];               /* claims, waits that waited, wait timeouts, untracked, longest wait ns,
                                              failed syncs (um_wb_lock) */

/* _umtlWriteBackStats: (UMMetalDevice.m) */
void
um_wb_stats(uint64_t out[6])
{
	os_unfair_lock_lock(&um_wb_lock);
	memcpy(out, um_wb_st, sizeof(um_wb_st));
	os_unfair_lock_unlock(&um_wb_lock);
}

/* um_fl_lock held: claim the write-back; returns the number of surfaces to write back (0: none, or claimed already) */
static uint32_t
cb_surf_claim(UMMetalCommandBuffer *cb)
{
	uint32_t n = __atomic_exchange_n(&cb->_nsurf, 0, __ATOMIC_ACQ_REL);
	if (!n) {
		return 0;   /* claimed already: _wbt belongs to the claimer, leave it */
	}
	cb->_wbt = 0;
	os_unfair_lock_lock(&um_wb_lock);
	um_wb_st[0]++;
	if (um_wb_npend == um_wb_cap) {
		uint32_t cap = um_wb_cap ? um_wb_cap * 2 : 16;
		uint64_t *p = realloc(um_wb_pend, cap * sizeof(uint64_t));
		if (p) {
			um_wb_pend = p;
			um_wb_cap = cap;
		}
	}
	if (um_wb_npend < um_wb_cap) {
		cb->_wbt = ++um_wb_last;
		um_wb_pend[um_wb_npend++] = cb->_wbt;
	} else {
		cb->_wbt = UINT64_MAX;   /* untracked: every waiter waits for it */
		um_wb_untracked++;
		um_wb_st[3]++;
	}
	os_unfair_lock_unlock(&um_wb_lock);
	return n;
}

/* um_fl_lock held: the last ticket so far (what a thread that saw its command buffer done must wait for) */
static uint64_t
um_wb_mark(void)
{
	return __atomic_load_n(&um_wb_last, __ATOMIC_ACQUIRE);
}

/* no lock held: wait until every write-back claimed with a ticket up to upto has finished. 0, or -1 when the bound
   was reached (the caller fails its command buffer: see um_wb_fail) */
static int
um_wb_wait(uint64_t upto)
{
	uint64_t t0 = 0;
	unsigned us = 20;
	for (;;) {
		int busy = 0;
		os_unfair_lock_lock(&um_wb_lock);
		busy = um_wb_untracked != 0;
		for (uint32_t i = 0; i < um_wb_npend && !busy; i++) {
			busy = um_wb_pend[i] <= upto;
		}
		uint64_t now = (t0 || busy) ? umtl_now_ns() : 0;
		if (!busy && t0) {
			um_wb_st[1]++;
			if (now - t0 > um_wb_st[4]) {
				um_wb_st[4] = now - t0;
			}
		}
		const int late = busy && t0 && now - t0 >= UM_WB_WAIT_NS;
		if (late) {
			um_wb_st[2]++;
		}
		os_unfair_lock_unlock(&um_wb_lock);
		if (!busy) {
			return 0;
		}
		if (!t0) {
			t0 = now;
		} else if (late) {
			syslog(LOG_ERR, "UMMetal: an IOSurface write-back still runs after %llu ms: the command buffer waited "
			    "for fails (its surfaces may be stale)", (unsigned long long)((now - t0) / 1000000));
			return -1;
		}
		usleep(us);
		us = us < 1000 ? us * 2 : 1000;
	}
}

/* the write-back this command buffer's waiter depends on did not finish in time: status Error, with its reason */
static void
um_wb_fail(UMMetalCommandBuffer *cb)
{
	cb->_wbto = 1;
	cb->_state = 5;
}

#ifndef UMMETAL_TEST_WB_DELAY_US
#define UMMETAL_TEST_WB_DELAY_US 0   /* test builds only: the completion thread sleeps this long before a write-back */
#endif

static void
cb_surf_back(UMMetalCommandBuffer *cb, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		id r = cb->_surfs[i];
		if (cb->_surfwr[i]) {
			if (sh_sync(cb, r, 2)) {   /* old contents left: the command buffer (its present handler) sees an error */
				os_unfair_lock_lock(&um_wb_lock);
				um_wb_st[5]++;
				os_unfair_lock_unlock(&um_wb_lock);
				um_wb_fail(cb);
			}
			static int nwb;
			if (__atomic_fetch_add(&nwb, 1, __ATOMIC_RELAXED) < 8 && um_is(r, [UMMetalTexture class])) {
				UMMetalTexture *t = r;
				syslog(LOG_NOTICE, "UMMetal: IOSurface copy written back after the GPU: %ux%u, usage %#x",
				    t->_w, t->_h, t->_usage);
			}
			static int nsum;
			if (um_tile_diag() && um_is(r, [UMMetalTexture class]) &&
			    ((UMMetalTexture *)r)->_w * ((UMMetalTexture *)r)->_h >= 1000000u &&
			    __atomic_fetch_add(&nsum, 1, __ATOMIC_RELAXED) < 24) {
				char b[200];
				um_peek(r, b, sizeof(b), 0);
				syslog(LOG_NOTICE, "UMMetal: tile after the GPU: %s", b);
			}
		}
		[r release];
	}
	if (n && cb->_wbt) {   /* finished (a failed sync counted and failed its command buffer above) */
		os_unfair_lock_lock(&um_wb_lock);
		if (cb->_wbt == UINT64_MAX) {
			um_wb_untracked--;
		}
		for (uint32_t i = 0; cb->_wbt != UINT64_MAX && i < um_wb_npend; i++) {
			if (um_wb_pend[i] == cb->_wbt) {
				um_wb_pend[i] = um_wb_pend[--um_wb_npend];
				break;
			}
		}
		os_unfair_lock_unlock(&um_wb_lock);
		cb->_wbt = 0;
	}
}

static void
cb_drop(UMMetalCommandBuffer *cb, const char *why)
{
	cb->_dropped++;
	syslog(LOG_NOTICE, "UMMetal: command dropped: %s", why);
	UM_LOG("command dropped: %s", why);
}

/* ------------------------------------------------------------------ in-flight command buffers, completion thread */
struct um_flight {
	UMMetalCommandBuffer *cb;   /* retained */
	struct umtl_chan *chan;
	uint64_t value;
	int handlers;
};
static os_unfair_lock um_fl_lock = OS_UNFAIR_LOCK_INIT;
static struct um_flight *um_fl;
static uint32_t um_nfl, um_capfl;
static dispatch_semaphore_t um_fl_sem;
static int um_fl_thread;

static void cb_run_blocks(UMMetalCommandBuffer *cb, void **blocks, uint32_t n);

/* release command buffers (and so their resources) whose fence passed; never the ones with handlers (only the
   completion thread runs those, never inside an application call). wait: the caller waited for a command buffer
   (waitUntilCompleted): return only after every write-back claimed before this point finished (see um_wb_wait).
   0, or -1 when that wait reached its bound (the caller fails its command buffer) */
static int
um_reap(int wait)
{
	UMMetalCommandBuffer *done[64], *hdone[64];
	uint32_t nd = 0, nh = 0, dn[64], hn[64];
	uint64_t upto;
	os_unfair_lock_lock(&um_fl_lock);
	uint32_t j = 0;
	for (uint32_t i = 0; i < um_nfl; i++) {
		struct um_flight f = um_fl[i];
		if (!f.handlers && nd < 64 && umtl_chan_done(f.chan, f.value)) {
			dn[nd] = cb_surf_claim(f.cb);
			done[nd++] = f.cb;
		} else {
			/* one with handlers stays for the completion thread, but its IOSurface write-back happens as soon as
			   anyone sees it done (a reader that waited on a later command buffer must find the surface current) */
			if (f.handlers && f.cb->_nsurf && nh < 64 && umtl_chan_done(f.chan, f.value)) {
				hn[nh] = cb_surf_claim(f.cb);
				hdone[nh++] = [f.cb retain];
			}
			um_fl[j++] = f;
		}
	}
	um_nfl = j;
	upto = um_wb_mark();   /* covers every command buffer already off the list, and the claims just made */
	os_unfair_lock_unlock(&um_fl_lock);
	for (uint32_t i = 0; i < nh; i++) {
		cb_surf_back(hdone[i], hn[i]);
		[hdone[i] release];
	}
	for (uint32_t i = 0; i < nd; i++) {
		if (!done[i]->_wbto) {
			done[i]->_state = 4;
		}
		cb_surf_back(done[i], dn[i]);
		[done[i] release];
	}
	return wait ? um_wb_wait(upto) : 0;
}

/*
 * "Scheduled" for a command buffer that may write an IOSurface (dev32). On Apple's drivers, once a command buffer is
 * scheduled the kernel orders its IOSurface writes before any later user of the surface, so Core Animation and Core
 * Image hand a surface to WindowServer at schedule time (waitUntilScheduled or a scheduled handler). We have no such
 * fence across processes: WindowServer reads guest memory, and the GPU's writes reach it only at completion (and
 * after the GPU-window copy is written back). Handing the surface over earlier showed WindowServer the old contents,
 * and nothing redraws it afterwards: Preview's PDF page stayed black until quit (STATUS.md, boots 88-94). So for these
 * command buffers, waitUntilScheduled waits for completion and scheduled handlers run after it, before the completed
 * handlers. UMMETAL_SCHED_EARLY=1 restores the old behaviour for A/B runs.
 */
static int
cb_sched_late(UMMetalCommandBuffer *cb)
{
	static int early = -1;
	if (early < 0) {
		early = getenv("UMMETAL_SCHED_EARLY") != NULL;
	}
	return cb->_surf_w && !early;
}

static void *
um_completion_thread(void *arg)
{
	(void)arg;
	for (;;) {
		dispatch_semaphore_wait(um_fl_sem, DISPATCH_TIME_FOREVER);
		struct um_flight f = { 0, 0, 0, 0 };
		os_unfair_lock_lock(&um_fl_lock);
		for (uint32_t i = 0; i < um_nfl; i++) {
			if (um_fl[i].handlers) {
				f = um_fl[i];
				break;
			}
		}
		os_unfair_lock_unlock(&um_fl_lock);
		if (!f.cb) {
			continue;
		}
		int late = cb_sched_late(f.cb);
		if (!late) {
			cb_run_blocks(f.cb, f.cb->_sched_blocks, f.cb->_nsched);
		}
		int rc = umtl_chan_wait(f.chan, f.value, 0);
		if (rc || !f.cb->_wbto) {   /* a failed write-back by another thread (um_wb_fail) stays an error */
			f.cb->_state = rc ? 5 : 4;
		}
		uint32_t n = 0;
		uint64_t upto;
		os_unfair_lock_lock(&um_fl_lock);
		for (uint32_t i = 0; i < um_nfl; i++) {
			if (um_fl[i].cb == f.cb) {
				memmove(&um_fl[i], &um_fl[i + 1], (um_nfl - i - 1) * sizeof(um_fl[0]));
				um_nfl--;
				break;
			}
		}
		if (!rc) {
			n = cb_surf_claim(f.cb);   /* in the same step as leaving the list: a waiter sees one or the other */
		}
		upto = um_wb_mark();
		os_unfair_lock_unlock(&um_fl_lock);
		if (UMMETAL_TEST_WB_DELAY_US && n) {
			usleep(UMMETAL_TEST_WB_DELAY_US);   /* test builds: widen the window a reader could copy the surface in */
		}
		cb_surf_back(f.cb, n);
		if (!rc && !n && um_wb_wait(upto)) {
			/* another thread may have claimed this one's write-back (um_reap): the handlers (cb_present) run after
			   it. Only claims up to here: this thread never waits for one it holds or for later traffic. Not
			   finished in time: the handlers see an error */
			um_wb_fail(f.cb);
		}
		if (late) {
			cb_run_blocks(f.cb, f.cb->_sched_blocks, f.cb->_nsched);
		}
		cb_run_blocks(f.cb, f.cb->_done_blocks, f.cb->_ndone);
		[f.cb release];
		um_reap(0);
	}
	return NULL;
}

static void
um_flight_add(UMMetalCommandBuffer *cb)
{
	int handlers = cb->_ndone || cb->_nsched;
	int start = 0;
	os_unfair_lock_lock(&um_fl_lock);
	if (um_nfl == um_capfl) {
		uint32_t cap = um_capfl ? 2 * um_capfl : 64;
		struct um_flight *n = realloc(um_fl, cap * sizeof(*n));
		if (!n) {
			os_unfair_lock_unlock(&um_fl_lock);
			UM_WARN_ONCE("out of memory tracking command buffers: resources released at commit");
			return;
		}
		um_fl = n;
		um_capfl = cap;
	}
	um_fl[um_nfl++] = (struct um_flight){ [cb retain], cb->_chan, cb->_value, handlers };
	if (handlers && !um_fl_thread) {
		um_fl_thread = start = 1;
		um_fl_sem = dispatch_semaphore_create(0);
	}
	os_unfair_lock_unlock(&um_fl_lock);
	if (start) {
		pthread_t t;
		if (pthread_create(&t, NULL, um_completion_thread, NULL) == 0) {
			pthread_detach(t);
		} else {
			syslog(LOG_ERR, "UMMetal: cannot start the completion thread");
		}
	}
	if (handlers) {
		dispatch_semaphore_signal(um_fl_sem);
	}
}

/* Block ABI (clang's documented Block_layout): invoke(block, args...) */
struct um_block {
	void *isa;
	int flags, reserved;
	void (*invoke)(void *, id);
};

static void
cb_run_blocks(UMMetalCommandBuffer *cb, void **blocks, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		struct um_block *b = blocks[i];
		b->invoke(b, cb);
	}
}

/* ------------------------------------------------------------------ resources */
@implementation UMMetalResource
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }
- (id)device { return _dev; }
- (id)label { return (id)_label; }
- (void)setLabel:(id)label { um_set_label(&_label, label); }
- (NSUInteger)storageMode { return _storage; }
- (NSUInteger)cpuCacheMode { return UM_RES_CACHE(_options); }
- (NSUInteger)hazardTrackingMode { return UM_RES_HAZARD(_options) ? UM_RES_HAZARD(_options) : 2; }   /* Tracked */
- (NSUInteger)resourceOptions { return _options; }
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }   /* MTLPurgeableStateNonVolatile */
- (id)heap { return _heap; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return 0; }
- (void)makeAliasable { }
- (BOOL)isAliasable { return 0; }
/* MTLResourceSPI: every resource is complete once the command buffers using it completed, which the caller orders
   with waits or handlers; nothing is purgeable or aliased; ownership changes are accounting only here */
- (uint64_t)protectionOptions { return _protection; }
- (void)setProtectionOptions:(uint64_t)o { _protection = o; }
- (int)responsibleProcess { return _owner_pid; }
- (void)setResponsibleProcess:(int)pid { _owner_pid = pid; }
- (int)setOwnerWithIdentity:(unsigned)identity { (void)identity; return 0; }   /* KERN_SUCCESS */
- (BOOL)isComplete { return 1; }
- (BOOL)isWriteComplete { return 1; }
- (void)waitUntilComplete { }
- (BOOL)isPurgeable { return 0; }
- (uint64_t)allocationID { return _handle; }
- (NSUInteger)unfilteredResourceOptions { return _options; }
- (BOOL)doesAliasResource:(id)r { (void)r; return 0; }
- (BOOL)doesAliasAnyResources:(const id *)r count:(NSUInteger)n { (void)r; (void)n; return 0; }
- (BOOL)doesAliasAllResources:(const id *)r count:(NSUInteger)n { (void)r; (void)n; return 0; }
- (void)umDestroy
{
	if (_handle) {
		umtl_chan_handle_destroy(_chan, _handle);
		_handle = 0;
	}
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-missing-super-calls"
- (void)dealloc
{
	[self umDestroy];
	if (_label) {
		CFRelease(_label);
	}
	[_dev release];
	[super dealloc];
}
#pragma clang diagnostic pop
@end

@implementation UMMetalBuffer
+ (void)load
{
	static const char *const pn[3] = { "MTLBuffer", "?MTLBufferSPI", "?MTLResourceSPI" };
	um_adopt(self, pn, 3);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[3] = { "MTLBufferSPI", "MTLResourceSPI", "MTLBuffer" };
	return um_resolve_stub(self, sel, pn, 3) != 0;
}
- (void *)iosurface { return NULL; }
- (NSUInteger)length { return _length; }
- (void *)contents { return _ptr; }
- (NSUInteger)allocatedSize { return _mem.len ? _mem.len : _length; }
- (void)didModifyRange:(NSRange)range { (void)range; }   /* guest pages are the GPU's pages: nothing to flush */
- (uint64_t)gpuAddress { return 0; }                      /* planned (M3: argument buffers) */
- (void)addDebugMarker:(id)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers { }
- (id)newTextureWithDescriptor:(id)d offset:(NSUInteger)o bytesPerRow:(NSUInteger)bpr
{
	return um_new_texture_buffer(self, d, o, bpr);
}
- (void)dealloc
{
	[self umDestroy];             /* DESTROY is on the ring before the memory goes */
	umtl_chan_mem_free(_chan, &_mem);
	if (_dealloc) {
		_dealloc(_ptr, _length);
		_Block_release(_dealloc);
	}
	[super dealloc];
}
@end

static int
um_storage_ok(NSUInteger s)
{
	return s <= 3;   /* Shared, Managed, Private, Memoryless */
}

id
um_new_buffer(id dev, NSUInteger length, NSUInteger options, const void *bytes)
{
	struct umtl_chan *c = um_device_chan(dev);
	uint32_t storage = UM_RES_STORAGE(options);
	if (!c || !length || length > (256ull << 20) || !um_storage_ok(storage)) {
		return nil;
	}
	if (storage == 3 || (bytes && storage == 2)) {
		storage = 0;   /* memoryless buffers do not exist; private with initial bytes: keep them CPU-visible */
	}
	UMMetalBuffer *b = [[UMMetalBuffer alloc] init];
	b->_dev = [dev retain];
	b->_chan = c;
	b->_storage = storage;
	b->_options = (options & ~(NSUInteger)0xf0) | ((NSUInteger)storage << 4);
	b->_length = length;
	if (storage != 2) {
		if (umtl_chan_mem_alloc(c, length, 256, &b->_mem)) {
			[b release];
			return nil;
		}
		b->_ptr = b->_mem.va;
		if (bytes) {
			memcpy(b->_ptr, bytes, length);
			umtl_chan_count_cpu_copy(c, length);
		}
	}
	if (!(b->_handle = umtl_chan_handle_new(c))) {
		[b release];
		return nil;
	}
	struct umtl_buffer_create r = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(r) }, b->_handle, b->_mem.mem, b->_mem.off,
		length, storage, 0 };
	if (umtl_chan_push(c, &r, sizeof(r))) {
		b->_handle = 0;
		[b release];
		return nil;
	}
	return b;
}

id
um_new_buffer_nocopy(id dev, void *p, NSUInteger length, NSUInteger options, void (^deallocator)(void *, NSUInteger))
{
	struct umtl_chan *c = um_device_chan(dev);
	uint32_t storage = UM_RES_STORAGE(options);
	if (!c || !p || !length || ((uintptr_t)p & 4095) || (length & 4095) || storage > 1) {
		return nil;
	}
	UMMetalBuffer *b = [[UMMetalBuffer alloc] init];
	b->_dev = [dev retain];
	b->_chan = c;
	b->_storage = storage;
	b->_options = options;
	b->_length = length;
	b->_ptr = p;
	/* Zero-copy when the host can map the pages. Under P-G8 it maps only the GPU window, and ordinary guest memory
	   is refused (boot51: iconservicesagent and Spotlight crashed on the nil buffer). Then the buffer gets a
	   GPU-window shadow, copied in here and synced per command buffer (cb_surf_track). After one refusal the
	   process does not ask again (each refusal is a kernel call and a host log line). */
	static int refused;
	int sh = __atomic_load_n(&refused, __ATOMIC_RELAXED) || umtl_chan_mem_import(c, p, length, 0, &b->_mem);
	if (sh) {
		if (!__atomic_exchange_n(&refused, 1, __ATOMIC_RELAXED)) {
			syslog(LOG_NOTICE, "UMMetal: newBufferWithBytesNoCopy: the host does not map this memory; such "
			    "buffers get a GPU-window shadow synced per command buffer");
		}
		if (length > UM_SHADOW_MAX || umtl_chan_mem_alloc(c, length, 256, &b->_mem)) {
			UM_WARN_ONCE("newBufferWithBytesNoCopy: no GPU-window shadow (too large or out of memory)");
			[b release];
			return nil;
		}
		b->_sh = 1;
		memcpy(b->_mem.va, p, length);
		umtl_chan_count_cpu_copy(c, length);
	}
	if (!(b->_handle = umtl_chan_handle_new(c))) {
		umtl_chan_mem_free(c, &b->_mem);
		b->_mem.mem = 0;
		[b release];
		return nil;
	}
	struct umtl_buffer_create r = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(r) }, b->_handle, b->_mem.mem, b->_mem.off,
		length, storage, 0 };
	if (umtl_chan_push(c, &r, sizeof(r))) {
		b->_handle = 0;
		[b release];
		return nil;
	}
	if (deallocator) {
		b->_dealloc = _Block_copy(deallocator);   /* only once the buffer exists: on failure the caller keeps p */
	}
	return b;
}

/* ------------------------------------------------------------------ textures */
static uint32_t
tex_slices(UMMetalTexture *t)
{
	return t->_layers * ((t->_type == UMTL_TEX_CUBE || t->_type == UMTL_TEX_CUBE_ARRAY) ? 6 : 1);
}

/* one region of one mip level / slice, checked like umtl_decode.c copy_tex_buf */
static int
tex_region_ok(UMMetalTexture *t, MTLRegion r, NSUInteger level, NSUInteger slice)
{
	if (level >= t->_mips || slice >= tex_slices(t) || !r.size.width || !r.size.height || !r.size.depth) {
		return 0;
	}
	uint32_t lw = mipdim(t->_w, (uint32_t)level), lh = mipdim(t->_h, (uint32_t)level);
	uint32_t ld = t->_type == UMTL_TEX_3D ? mipdim(t->_d, (uint32_t)level) : 1;
	return fits(r.origin.x, r.size.width, lw) && fits(r.origin.y, r.size.height, lh) &&
	       fits(r.origin.z, r.size.depth, ld);
}

/* staging for CPU access to textures that live on the host: one buffer per process, grown on demand */
static dispatch_semaphore_t um_stage_sem;
static struct {
	struct umtl_chan *chan;
	uint32_t handle;
	struct umtl_alloc mem;
} um_stage;

static int
tex_staged(UMMetalTexture *t, int upload, MTLRegion r, NSUInteger level, NSUInteger slice, void *bytes,
    NSUInteger bpr, NSUInteger bpi)
{
	static os_unfair_lock init = OS_UNFAIR_LOCK_INIT;
	os_unfair_lock_lock(&init);
	if (!um_stage_sem) {
		um_stage_sem = dispatch_semaphore_create(1);
	}
	os_unfair_lock_unlock(&init);
	uint64_t row = (uint64_t)r.size.width * t->_fmt->bytes, img = row * r.size.height, need = img * r.size.depth;
	if (need > (64ull << 20) || row > 0xffffffffull || img > 0xffffffffull) {
		UM_WARN_ONCE("texture CPU access over 64 MiB through staging: not supported");
		return -1;
	}
	struct umtl_chan *c = t->_chan;
	dispatch_semaphore_wait(um_stage_sem, DISPATCH_TIME_FOREVER);
	int rc = 0;
	if (um_stage.chan != c || um_stage.mem.len < need) {
		if (um_stage.handle) {
			umtl_chan_handle_destroy(um_stage.chan, um_stage.handle);
			umtl_chan_mem_free(um_stage.chan, &um_stage.mem);
			um_stage.handle = 0;
		}
		uint64_t len = (need + 65535) & ~65535ull;
		um_stage.chan = c;
		if (umtl_chan_mem_alloc(c, len, 256, &um_stage.mem) || !(um_stage.handle = umtl_chan_handle_new(c))) {
			umtl_chan_mem_free(c, &um_stage.mem);
			um_stage.chan = NULL;
			rc = -1;
		} else {
			struct umtl_buffer_create bc = { { UMTL_OP_BUFFER_CREATE, 0, sizeof(bc) }, um_stage.handle,
				um_stage.mem.mem, um_stage.mem.off, len, UMTL_STORAGE_SHARED, 0 };
			if (umtl_chan_push(c, &bc, sizeof(bc))) {
				um_stage.handle = 0;
				rc = -1;
			}
		}
	}
	if (!rc) {
		uint8_t *s = um_stage.mem.va;
		if (upload) {
			for (NSUInteger z = 0; z < r.size.depth; z++) {
				for (NSUInteger y = 0; y < r.size.height; y++) {
					memcpy(s + z * img + y * row, (uint8_t *)bytes + z * bpi + y * bpr, row);
				}
			}
		}
		struct umtl_copy_tex_buf cp = { { upload ? UMTL_OP_COPY_BUF_TO_TEX : UMTL_OP_COPY_TEX_TO_BUF, 0, sizeof(cp) },
			t->_handle, um_stage.handle, (uint32_t)level, (uint32_t)slice, (uint32_t)r.origin.x, (uint32_t)r.origin.y,
			(uint32_t)r.origin.z, (uint32_t)r.size.width, (uint32_t)r.size.height, (uint32_t)r.size.depth, 0,
			(uint32_t)row, (uint32_t)img };
		uint64_t v = 0;
		rc = umtl_chan_commit(c, &cp, sizeof(cp), &v) || umtl_chan_wait(c, v, 0) ? -1 : 0;
		if (!rc && !upload) {
			for (NSUInteger z = 0; z < r.size.depth; z++) {
				for (NSUInteger y = 0; y < r.size.height; y++) {
					memcpy((uint8_t *)bytes + z * bpi + y * bpr, s + z * img + y * row, row);
				}
			}
		}
		umtl_chan_count_cpu_copy(c, need);
	}
	dispatch_semaphore_signal(um_stage_sem);
	return rc;
}

static void
tex_cpu(UMMetalTexture *t, int upload, MTLRegion r, NSUInteger level, NSUInteger slice, void *bytes, NSUInteger bpr,
    NSUInteger bpi)
{
	if (!t->_cpu) {
		UM_WARN_ONCE("CPU access to a private texture: ignored (Metal does not allow it)");
		return;
	}
	if (!bytes || !tex_region_ok(t, r, level, slice) || bpr < r.size.width * t->_fmt->bytes ||
	    (r.size.depth > 1 && bpi < bpr * r.size.height)) {
		UM_WARN_ONCE("texture %s with a bad region or row pitch: ignored", upload ? "replaceRegion" : "getBytes");
		return;
	}
	if (upload) {
		t->_cpu_ups++;
	}
	if (!t->_linear) {
		tex_staged(t, upload, r, level, slice, bytes, bpr, bpi);
		return;
	}
	/* linear image in guest memory (level 0): image index = slice, or z for 3D */
	uint8_t *base = t->_mem.va;
	uint64_t row = (uint64_t)r.size.width * t->_fmt->bytes;
	for (NSUInteger z = 0; z < r.size.depth; z++) {
		uint64_t img = (uint64_t)(t->_type == UMTL_TEX_3D ? r.origin.z + z : slice) * t->_bpi;
		for (NSUInteger y = 0; y < r.size.height; y++) {
			uint8_t *p = base + img + (r.origin.y + y) * t->_bpr + r.origin.x * t->_fmt->bytes;
			uint8_t *q = (uint8_t *)bytes + z * bpi + y * bpr;
			if (upload) {
				memcpy(p, q, row);
			} else {
				memcpy(q, p, row);
			}
		}
	}
}

@implementation UMMetalTexture
+ (void)load
{
	static const char *const pn[3] = { "MTLTexture", "?MTLTextureSPI", "?MTLResourceSPI" };
	um_adopt(self, pn, 3);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[3] = { "MTLTextureSPI", "MTLResourceSPI", "MTLTexture" };
	return um_resolve_stub(self, sel, pn, 3) != 0;
}
/* the resource ID a shader would see through an argument buffer: planned (bindless index granted by the host);
   today the wire handle, unique per device */
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ _handle }; }
- (NSInteger)compressionType { return 0; }                /* MTLTextureCompressionTypeLossless: nothing compressed */
- (BOOL)isCompressed { return 0; }
- (NSInteger)sparseTextureTier { return 0; }             /* MTLTextureSparseTierNone */
- (BOOL)isSparse { return 0; }
- (NSUInteger)tailSizeInBytes { return 0; }
- (NSUInteger)firstMipmapInTail { return 0; }
- (NSUInteger)rotation { return 0; }
- (NSUInteger)numFaces { return _type == UMTL_TEX_CUBE || _type == UMTL_TEX_CUBE_ARRAY ? 6 : 1; }
- (BOOL)isDrawable { return 0; }
- (void)didModifyData { }
- (uint64_t)gpuHandle { return 0; }
- (uint64_t)swizzleKey { return 0; }
- (id)remoteStorageTexture { return nil; }
- (id)newSharedTextureHandle { return nil; }
- (NSUInteger)textureType { return _type; }
- (NSUInteger)pixelFormat { return _fmt->mtl; }
- (NSUInteger)width { return _w; }
- (NSUInteger)height { return _h; }
- (NSUInteger)depth { return _d; }
- (NSUInteger)mipmapLevelCount { return _mips; }
- (NSUInteger)arrayLength { return _layers; }
- (NSUInteger)sampleCount { return _samples; }
- (NSUInteger)usage { return _usage; }
- (BOOL)isFramebufferOnly { return 0; }
- (BOOL)framebufferOnly { return 0; }
- (BOOL)isShareable { return 0; }
- (BOOL)allowGPUOptimizedContents { return 1; }
- (id)rootResource { return nil; }
- (id)parentTexture { return _root; }
/* texture views. The whole texture in its own format and type: the same object answers (the same storage seen the
   same way). A linear texture (its image in guest memory: IOSurface, buffer-backed, shared linear) seen whole in
   another color format of the same texel size (sRGB <-> linear, BGRA <-> RGBA, unorm <-> uint): a second texture
   over the same memory, like Metal's own linear views. Everything else (private textures, level or slice ranges,
   swizzles, a different type) is planned and answers nil, logged with its arguments. */
static id
tex_view(UMMetalTexture *t, NSUInteger fmt, NSUInteger type, NSRange lv, NSRange sl, int swz)
{
	int whole = lv.location == 0 && lv.length == t->_mips && sl.location == 0 && sl.length == tex_slices(t);
	if (fmt == t->_fmt->mtl && type == t->_type && whole && !swz) {
		return [t retain];
	}
	const struct um_fmt *f = um_fmt(fmt);
	UMMetalTexture *root = t->_root ? t->_root : t;
	if (f && !um_fmt_gate(t->_chan, f, root->_usage, "newTextureViewWithPixelFormat")) {
		return nil;
	}
	if (f && whole && !swz && type == t->_type && t->_linear && t->_wire_mem && t->_type == UMTL_TEX_2D &&
	    t->_mips == 1 && t->_layers == 1 && t->_samples == 1 && f->bytes == t->_fmt->bytes && f->kind == 0 &&
	    t->_fmt->kind == 0 && !(t->_bpr % f->bytes)) {
		UMMetalTexture *v = [[UMMetalTexture alloc] init];
		v->_dev = [t->_dev retain];
		v->_chan = t->_chan;
		v->_storage = t->_storage;
		v->_options = t->_options;
		v->_fmt = f;
		v->_type = t->_type;
		v->_w = t->_w;
		v->_h = t->_h;
		v->_d = t->_d;
		v->_mips = t->_mips;
		v->_layers = t->_layers;
		v->_samples = t->_samples;
		v->_usage = t->_usage;
		v->_wire_storage = t->_wire_storage;
		v->_linear = t->_linear;
		v->_cpu = t->_cpu;
		v->_bpr = t->_bpr;
		v->_bpi = t->_bpi;
		v->_mem = t->_mem;          /* CPU access only: never freed through the view */
		v->_mem.chunk = 0;
		v->_root = [root retain];
		v->_wire_mem = t->_wire_mem;
		v->_wire_off = t->_wire_off;
		if (!(v->_handle = umtl_chan_handle_new(v->_chan))) {
			[v release];
			return nil;
		}
		struct umtl_texture_create r = { { UMTL_OP_TEXTURE_CREATE, 0, sizeof(r) }, v->_handle, v->_wire_mem,
			v->_wire_off, v->_bpr, v->_bpi, v->_type, f->mtl, v->_w, v->_h, v->_d, 1, 1, 1, v->_usage,
			v->_wire_storage };
		if (umtl_chan_push(v->_chan, &r, sizeof(r))) {
			v->_handle = 0;
			[v release];
			return nil;
		}
		return v;
	}
	UM_LOG("texture view not implemented (planned): format %lu -> %lu, type %u -> %lu, levels %lu+%lu of %u, "
	    "slices %lu+%lu of %u%s%s", (unsigned long)t->_fmt->mtl, (unsigned long)fmt, t->_type, (unsigned long)type,
	    (unsigned long)lv.location, (unsigned long)lv.length, t->_mips, (unsigned long)sl.location,
	    (unsigned long)sl.length, tex_slices(t), swz ? ", swizzled" : "", t->_linear ? "" : ", not linear");
	static int nlog;
	if (__atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 16) {
		syslog(LOG_NOTICE, "UMMetal: texture view refused: format %lu -> %lu, type %u -> %lu, levels %lu+%lu of %u, "
		    "slices %lu+%lu of %u%s%s, storage %u usage %#x", (unsigned long)t->_fmt->mtl, (unsigned long)fmt,
		    t->_type, (unsigned long)type, (unsigned long)lv.location, (unsigned long)lv.length, t->_mips,
		    (unsigned long)sl.location, (unsigned long)sl.length, tex_slices(t), swz ? ", swizzled" : "",
		    t->_linear ? "" : ", not linear", t->_storage, t->_usage);
	}
	return nil;
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)f
{
	return tex_view(self, f, _type, (NSRange){ 0, _mips }, (NSRange){ 0, tex_slices(self) }, 0);
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)f textureType:(NSUInteger)t levels:(NSRange)l slices:(NSRange)s
{
	return tex_view(self, f, t, l, s, 0);
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)f textureType:(NSUInteger)t levels:(NSRange)l slices:(NSRange)s
                            swizzle:(uint32_t)z
{
	return tex_view(self, f, t, l, s, z != 0x05040302u);   /* MTLTextureSwizzleChannels identity: R G B A */
}
- (NSUInteger)parentRelativeLevel { return 0; }
- (NSUInteger)parentRelativeSlice { return 0; }
- (id)buffer { return _parent ? _parent : _root ? _root->_parent : nil; }
- (NSUInteger)bufferOffset { return _parent ? _parent_off : 0; }
- (NSUInteger)bufferBytesPerRow { return _parent ? _bpr : 0; }
- (void *)iosurface { return _surf; }
- (NSUInteger)iosurfacePlane { return _plane; }
- (MTLTextureSwizzleChannels)swizzle { return (MTLTextureSwizzleChannels){ 2, 3, 4, 5 }; }
- (NSUInteger)allocatedSize { return _parent ? 0 : _mem.len; }
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
    withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi
{
	tex_cpu(self, 1, region, level, slice, (void *)(uintptr_t)bytes, bpr, bpi);
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes
    bytesPerRow:(NSUInteger)bpr
{
	tex_cpu(self, 1, region, level, 0, (void *)(uintptr_t)bytes, bpr, bpr * region.size.height);
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi fromRegion:(MTLRegion)region
    mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
	tex_cpu(self, 0, region, level, slice, bytes, bpr, bpi);
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
{
	tex_cpu(self, 0, region, level, 0, bytes, bpr, bpr * region.size.height);
}
- (void)dealloc
{
	[self umDestroy];
	if (_parent || _root) {
		[_parent release];   /* its memory: not ours to free */
		[_root release];
	} else {
		umtl_chan_mem_free(_chan, &_mem);
	}
	if (_surf) {
		CFRelease(_surf);
	}
	[super dealloc];
}
@end

/* IOSurface.framework, looked up at the first use (QuartzCore and every IOSurface client have it loaded) */
static struct {
	int done, ok;
	uint32_t (*get_id)(void *);
	size_t (*plane_count)(void *), (*width)(void *), (*height)(void *), (*bpr)(void *), (*alloc_size)(void *);
	size_t (*pwidth)(void *, size_t), (*pheight)(void *, size_t), (*pbpr)(void *, size_t);
	void *(*base)(void *), *(*pbase)(void *, size_t);
} um_ios;

static int
um_ios_load(void)
{
	if (!__atomic_load_n(&um_ios.done, __ATOMIC_ACQUIRE)) {
		void *h = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW | RTLD_NOLOAD);
		if (!h) {
			h = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW);
		}
#define UM_IOS(f, n) (*(void **)&um_ios.f = h ? dlsym(h, n) : NULL)
		UM_IOS(get_id, "IOSurfaceGetID");
		UM_IOS(plane_count, "IOSurfaceGetPlaneCount");
		UM_IOS(width, "IOSurfaceGetWidth");
		UM_IOS(height, "IOSurfaceGetHeight");
		UM_IOS(bpr, "IOSurfaceGetBytesPerRow");
		UM_IOS(alloc_size, "IOSurfaceGetAllocSize");
		UM_IOS(pwidth, "IOSurfaceGetWidthOfPlane");
		UM_IOS(pheight, "IOSurfaceGetHeightOfPlane");
		UM_IOS(pbpr, "IOSurfaceGetBytesPerRowOfPlane");
		UM_IOS(base, "IOSurfaceGetBaseAddress");
		UM_IOS(pbase, "IOSurfaceGetBaseAddressOfPlane");
#undef UM_IOS
		um_ios.ok = um_ios.get_id && um_ios.plane_count && um_ios.width && um_ios.height && um_ios.bpr &&
		    um_ios.alloc_size && um_ios.pwidth && um_ios.pheight && um_ios.pbpr && um_ios.base && um_ios.pbase;
		__atomic_store_n(&um_ios.done, 1, __ATOMIC_RELEASE);
	}
	return um_ios.ok;
}

static id um_new_texture_ex(id dev, id desc, void *surf, NSUInteger plane);

/* UMMETAL_LINEAR_TEX=1: shared/managed textures as linear images in guest memory (the 0.3 behaviour, for A/B runs) */
static int
um_linear_tex(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("UMMETAL_LINEAR_TEX");
		v = e && e[0] == '1';
	}
	return v;
}

/*
 * -[MTLDevice newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:] (SPI; CA's CGImage path):
 * a texture whose level 0 is the caller's rows at bytes + offset. The Metal helper maps only the GPU window
 * (P-G8), never ordinary guest memory, so the bytes cannot be used in place: the texture gets one staged GPU
 * upload here, at creation. The caller's later writes to the bytes are not seen (CGImage data is immutable).
 */
id
um_new_texture_bytes(id dev, id desc, void *bytes, NSUInteger length, NSUInteger offset, NSUInteger bpr)
{
	if (!bytes || !desc) {
		return nil;
	}
	id<UMTexDescAPI> d = desc;
	NSUInteger type = [d textureType], w = [d width], h = [d height], mips = [d mipmapLevelCount];
	const struct um_fmt *f = um_fmt([d pixelFormat]);
	uint64_t row = f ? (uint64_t)w * f->bytes : 0;
	UM_LOG("newTiledTextureWithBytesNoCopy: %lux%lu format %lu type %lu mips %lu storage %lu usage %#lx, %lu bytes "
	    "at offset %lu, %lu bytes/row", (unsigned long)w, (unsigned long)h, (unsigned long)[d pixelFormat],
	    (unsigned long)type, (unsigned long)mips, (unsigned long)[d storageMode], (unsigned long)[d usage],
	    (unsigned long)length, (unsigned long)offset, (unsigned long)bpr);
	if (!f || type != UMTL_TEX_2D || mips != 1 || !w || !h || bpr < row || offset > length ||
	    (uint64_t)bpr * (h - 1) + row > length - offset) {
		UM_WARN_ONCE("newTiledTextureWithBytesNoCopy: layout not supported (needs 2D, 1 mip, rows within length)");
		return nil;
	}
	UMMetalTexture *t = um_new_texture_ex(dev, desc, NULL, 0);
	if (!t) {
		return nil;
	}
	MTLRegion r = { { 0, 0, 0 }, { w, h, 1 } };
	int rc = 0;
	if (t->_linear) {
		tex_cpu(t, 1, r, 0, 0, (uint8_t *)bytes + offset, bpr, bpr * h);
	} else {
		rc = tex_staged(t, 1, r, 0, 0, (uint8_t *)bytes + offset, bpr, bpr * h);
	}
	if (rc) {
		[t release];
		return nil;
	}
	return t;
}

id
um_new_texture(id dev, id desc)
{
	return um_new_texture_ex(dev, desc, NULL, 0);
}

id
um_new_texture_iosurface(id dev, id desc, void *surf, NSUInteger plane)
{
	if (!surf) {
		return nil;
	}
	if (!um_ios_load()) {
		UM_LOG("newTextureWithDescriptor:iosurface:plane: IOSurface.framework functions not found");
		return nil;
	}
	return um_new_texture_ex(dev, desc, surf, plane);
}

static id
um_new_texture_ex(id dev, id desc, void *surf, NSUInteger plane)
{
	struct umtl_chan *c = um_device_chan(dev);
	if (!c || !desc) {
		return nil;
	}
	id<UMTexDescAPI> d = desc;
	NSUInteger type = [d textureType], pf = [d pixelFormat], w = [d width], h = [d height], dp = [d depth];
	NSUInteger mips = [d mipmapLevelCount], layers = [d arrayLength], smp = [d sampleCount], usage = [d usage];
	NSUInteger storage = [d storageMode], cache = [d cpuCacheMode], hazard = [d hazardTrackingMode];
	const struct um_fmt *f = um_fmt(pf);
	if (!f) {
		syslog(LOG_NOTICE, "UMMetal: pixel format %lu not supported yet", (unsigned long)pf);
		static int stk;
		if (!__atomic_exchange_n(&stk, 1, __ATOMIC_RELAXED)) {
			um_log_stack("pixfmt");
		}
		UM_LOG("newTexture: pixel format %lu not supported yet", (unsigned long)pf);
		return nil;
	}
	if (!um_fmt_gate(c, f, usage, surf ? "newTextureWithDescriptor:iosurface:plane:" : "newTexture")) {
		return nil;
	}
	int is3d = type == UMTL_TEX_3D, is1d = type == UMTL_TEX_1D || type == UMTL_TEX_1D_ARRAY;
	int arr = type == UMTL_TEX_1D_ARRAY || type == UMTL_TEX_2D_ARRAY || type == UMTL_TEX_CUBE_ARRAY ||
	          type == UMTL_TEX_2D_MS_ARRAY;
	int ms = type == UMTL_TEX_2D_MS || type == UMTL_TEX_2D_MS_ARRAY;
	int cube = type == UMTL_TEX_CUBE || type == UMTL_TEX_CUBE_ARRAY;
	NSUInteger maxd = is3d ? UMTL_MAX_TEX_DIM3D : UMTL_MAX_TEX_DIM;
	if (!arr) {
		layers = 1;
	}
	if (!is3d) {
		dp = 1;
	}
	if (is1d) {
		h = 1;
	}
	NSUInteger big = w > h ? w : h, maxmip = 1;
	if (is3d && dp > big) {
		big = dp;
	}
	while ((big >> maxmip) && maxmip < UMTL_MAX_MIPS) {
		maxmip++;
	}
	if (type > UMTL_TEX_2D_MS_ARRAY || !w || !h || !dp || !layers || w > maxd || h > maxd || dp > UMTL_MAX_TEX_DIM3D ||
	    layers > UMTL_MAX_LAYERS || (cube && w != h) || (ms ? (smp != 2 && smp != 4 && smp != 8) : smp != 1) ||
	    !mips || mips > maxmip || (ms && mips != 1) || !um_storage_ok(storage)) {
		syslog(LOG_NOTICE, "UMMetal: texture descriptor not supported (type %lu %lux%lux%lu mips %lu layers %lu "
		    "samples %lu storage %lu)", (unsigned long)type, (unsigned long)w, (unsigned long)h, (unsigned long)dp,
		    (unsigned long)mips, (unsigned long)layers, (unsigned long)smp, (unsigned long)storage);
		return nil;
	}
	if (!um_shape_gate(c, f, type, w, h, dp, layers, mips, smp)) {
		return nil;
	}
	uint64_t s_off = 0, s_bpr = 0;
	if (surf) {
		/* one plane of the surface, read as a linear 2D image in place: no mipmaps, no arrays, no MSAA */
		size_t np = um_ios.plane_count(surf);
		size_t pw = np ? um_ios.pwidth(surf, plane) : um_ios.width(surf);
		size_t ph = np ? um_ios.pheight(surf, plane) : um_ios.height(surf);
		s_bpr = np ? um_ios.pbpr(surf, plane) : um_ios.bpr(surf);
		uint8_t *b0 = um_ios.base(surf), *bp = np ? um_ios.pbase(surf, plane) : b0;
		s_off = (uint64_t)(bp - b0);
		uint64_t row = (uint64_t)w * f->bytes;
		if ((np ? plane >= np : plane != 0) || type != UMTL_TEX_2D || mips != 1 || smp != 1 || w > pw || h > ph ||
		    bp < b0 || row > s_bpr || (s_bpr % f->bytes) || s_bpr > 0xffffffffull ||
		    s_off + s_bpr * (h - 1) + row > um_ios.alloc_size(surf)) {
			UM_LOG("newTextureWithDescriptor:iosurface:plane: descriptor does not fit plane %lu (%lux%lu, %lu "
			    "bytes/row, %lu planes; texture %lux%lu format %lu type %lu)", (unsigned long)plane,
			    (unsigned long)pw, (unsigned long)ph, (unsigned long)s_bpr, (unsigned long)np, (unsigned long)w,
			    (unsigned long)h, (unsigned long)pf, (unsigned long)type);
			return nil;
		}
	}
	UMMetalTexture *t = [[UMMetalTexture alloc] init];
	t->_dev = [dev retain];
	t->_chan = c;
	t->_storage = (uint32_t)storage;
	t->_options = (cache & 0xf) | (storage << 4) | ((hazard & 3) << 8);
	t->_fmt = f;
	t->_type = (uint32_t)type;
	t->_w = (uint32_t)w;
	t->_h = (uint32_t)h;
	t->_d = (uint32_t)dp;
	t->_mips = (uint32_t)mips;
	t->_layers = (uint32_t)layers;
	t->_samples = (uint32_t)smp;
	t->_usage = (uint32_t)(usage & (UMTL_USAGE_SHADER_READ | UMTL_USAGE_SHADER_WRITE | UMTL_USAGE_RENDER_TARGET |
	                                UMTL_USAGE_PIXEL_FORMAT_VIEW));
	t->_cpu = storage == UMTL_STORAGE_SHARED || storage == UMTL_STORAGE_MANAGED;
	/* linear (the image in guest memory) on request, and for CPU-visible single 2D images that may be viewed in
	   another format: such a view is then a second texture over the same memory (tex_view) */
	t->_linear = t->_cpu && mips == 1 && !ms &&
	    (um_linear_tex() || (type == UMTL_TEX_2D && (usage & UMTL_USAGE_PIXEL_FORMAT_VIEW)));
	t->_wire_storage = t->_linear ? (uint32_t)storage : storage == UMTL_STORAGE_MEMORYLESS ? UMTL_STORAGE_MEMORYLESS :
	    UMTL_STORAGE_PRIVATE;
	if (surf) {
		/* the surface's memory is the texture, whatever storage mode the descriptor states: the host reads and
		   writes it as a shared linear image (its own GPU-side copy is the shadow, as for any shared texture) */
		uint64_t copied = 0, need = s_off + s_bpr * (h - 1) + (uint64_t)w * f->bytes;
		int sh = 0;
		if (umtl_chan_mem_import_surface(c, um_ios.get_id(surf), 0, &t->_mem, &copied)) {
			/* the host refused the pages (P-G8: guest RAM outside the GPU window, and the kernel made no copy):
			   a guest-side shadow of the plane's bytes, synced per command buffer like a kernel copy */
			uint64_t len = need - s_off;
			if (len > UM_SHADOW_MAX || umtl_chan_mem_alloc(c, len, 256, &t->_mem)) {
				UM_LOG("newTextureWithDescriptor:iosurface:plane: ImportIOSurface of surface %u failed, and no "
				    "shadow of %llu bytes", um_ios.get_id(surf), (unsigned long long)len);
				[t release];
				return nil;
			}
			UM_WARN_ONCE("ImportIOSurface refused: IOSurface textures get a guest-side GPU-window shadow");
			sh = 1;
			t->_sh_va = t->_mem.va;
			t->_sh_src = (uint8_t *)um_ios.base(surf) + s_off;
			t->_sh_len = len;
			memcpy(t->_sh_va, t->_sh_src, len);
			umtl_chan_count_cpu_copy(c, len);
			copied = 1;
		}
		if (!sh && need > t->_mem.len) {
			UM_LOG("newTextureWithDescriptor:iosurface:plane: the import (%llu bytes) is smaller than the plane "
			    "needs (%llu)", (unsigned long long)t->_mem.len, (unsigned long long)need);
			[t release];
			return nil;
		}
		if (!sh) {
			t->_mem.off = s_off;   /* in the import; a shadow starts at the plane */
		}
		t->_mem.va = (uint8_t *)um_ios.base(surf) + s_off;   /* CPU access (replaceRegion/getBytes): the surface */
		t->_surf = (void *)CFRetain(surf);
		t->_plane = (uint32_t)plane;
		t->_surf_copied = copied != 0 && !sh;
		t->_linear = 1;
		t->_wire_storage = UMTL_STORAGE_SHARED;
		t->_bpr = (uint32_t)s_bpr;
		t->_bpi = (uint32_t)(s_bpr * h);
		UM_LOG("texture over IOSurface %u plane %lu: %ux%u, %llu bytes/row at offset %llu, %s",
		    um_ios.get_id(surf), (unsigned long)plane, t->_w, t->_h, (unsigned long long)s_bpr,
		    (unsigned long long)s_off, copied ? "a GPU-window copy (synced per command buffer)" : "zero-copy");
	} else if (t->_linear) {
		uint64_t row = (uint64_t)w * f->bytes, bpr = (row + 255) & ~255ull, bpi = bpr * h;
		uint64_t images = (uint64_t)dp * tex_slices(t), need = (images - 1) * bpi + bpr * (h - 1) + row;
		if (bpi > 0xffffffffull || umtl_chan_mem_alloc(c, need, 256, &t->_mem)) {
			[t release];
			return nil;
		}
		t->_bpr = (uint32_t)bpr;
		t->_bpi = (uint32_t)bpi;
	}
	if (!(t->_handle = umtl_chan_handle_new(c))) {
		[t release];
		return nil;
	}
	struct umtl_texture_create r = { { UMTL_OP_TEXTURE_CREATE, 0, sizeof(r) }, t->_handle, t->_mem.mem, t->_mem.off,
		t->_bpr, t->_bpi, t->_type, f->mtl, t->_w, t->_h, t->_d, t->_mips,
		t->_layers, t->_samples, t->_usage, t->_wire_storage };
	t->_wire_mem = r.mem;
	t->_wire_off = r.offset;
	if (umtl_chan_push(c, &r, sizeof(r))) {
		t->_handle = 0;
		[t release];
		return nil;
	}
	return t;
}

/*
 * -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:]: a linear 2D texture whose rows are the buffer's bytes at
 * offset (the same memory: CPU writes to the buffer are what the texture samples, GPU writes to the texture land in
 * the buffer). The texture keeps the buffer alive. Private buffers have no guest memory to alias: refused (planned).
 */
static id
um_new_texture_buffer(id buf, id desc, NSUInteger off, NSUInteger bpr)
{
	UMMetalBuffer *b = buf;
	struct umtl_chan *c = b->_chan;
	if (!desc || !c) {
		return nil;
	}
	id<UMTexDescAPI> d = desc;
	NSUInteger type = [d textureType], pf = [d pixelFormat], w = [d width], h = [d height];
	NSUInteger usage = [d usage], storage = [d storageMode];
	const struct um_fmt *f = um_fmt(pf);
	if (f && !um_fmt_gate(c, f, usage, "MTLBuffer newTextureWithDescriptor")) {
		return nil;
	}
	uint64_t row = f ? (uint64_t)w * f->bytes : 0;
	UM_LOG("MTLBuffer newTextureWithDescriptor: %lux%lu format %lu type %lu storage %lu, offset %lu, %lu bytes/row, "
	    "buffer %lu bytes storage %u", (unsigned long)w, (unsigned long)h, (unsigned long)pf, (unsigned long)type,
	    (unsigned long)storage, (unsigned long)off, (unsigned long)bpr, (unsigned long)b->_length, b->_storage);
	if (!f || type != UMTL_TEX_2D || [d mipmapLevelCount] != 1 || [d sampleCount] != 1 || !w || !h ||
	    w > UMTL_MAX_TEX_DIM || h > UMTL_MAX_TEX_DIM || f->kind != 0 || bpr < row || bpr % f->bytes ||
	    bpr > 0xffffffffull || (bpr * h) > 0xffffffffull || off > b->_length ||
	    (uint64_t)bpr * (h - 1) + row > b->_length - off || !b->_mem.mem || b->_storage == UMTL_STORAGE_PRIVATE) {
		static int nlog;
		if (__atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 8) {
			syslog(LOG_NOTICE, "UMMetal: -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:] refused (only 2D, "
			    "1 level, color, rows inside a CPU-visible buffer; others planned): %lux%lu format %lu type %lu, "
			    "offset %lu, %lu bytes/row, buffer %lu bytes storage %u", (unsigned long)w, (unsigned long)h,
			    (unsigned long)pf, (unsigned long)type, (unsigned long)off, (unsigned long)bpr,
			    (unsigned long)b->_length, b->_storage);
		}
		return nil;
	}
	UMMetalTexture *t = [[UMMetalTexture alloc] init];
	t->_dev = [b->_dev retain];
	t->_chan = c;
	t->_storage = b->_storage;
	t->_options = b->_options;
	t->_fmt = f;
	t->_type = UMTL_TEX_2D;
	t->_w = (uint32_t)w;
	t->_h = (uint32_t)h;
	t->_d = t->_mips = t->_layers = t->_samples = 1;
	t->_usage = (uint32_t)(usage & (UMTL_USAGE_SHADER_READ | UMTL_USAGE_SHADER_WRITE | UMTL_USAGE_RENDER_TARGET |
	                                UMTL_USAGE_PIXEL_FORMAT_VIEW));
	t->_cpu = 1;
	t->_linear = 1;
	t->_wire_storage = b->_storage == UMTL_STORAGE_MANAGED ? UMTL_STORAGE_MANAGED : UMTL_STORAGE_SHARED;
	t->_bpr = (uint32_t)bpr;
	t->_bpi = (uint32_t)(bpr * h);
	t->_parent = [b retain];
	t->_parent_off = off;
	t->_mem.va = (uint8_t *)b->_ptr + off;   /* CPU access: the buffer's contents (the caller's, for a shadow) */
	t->_mem.len = b->_length - off;
	if (!(t->_handle = umtl_chan_handle_new(c))) {
		[t release];
		return nil;
	}
	struct umtl_texture_create r = { { UMTL_OP_TEXTURE_CREATE, 0, sizeof(r) }, t->_handle, b->_mem.mem,
		b->_mem.off + off, t->_bpr, t->_bpi, t->_type, f->mtl, t->_w, t->_h, 1, 1, 1, 1, t->_usage,
		t->_wire_storage };
	t->_wire_mem = r.mem;
	t->_wire_off = r.offset;
	if (umtl_chan_push(c, &r, sizeof(r))) {
		t->_handle = 0;
		[t release];
		return nil;
	}
	return t;
}

/* ------------------------------------------------------------------ sampler and depth/stencil states */
@protocol UMSamplerDescAPI
- (NSUInteger)minFilter;
- (NSUInteger)magFilter;
- (NSUInteger)mipFilter;
- (NSUInteger)maxAnisotropy;
- (NSUInteger)sAddressMode;
- (NSUInteger)tAddressMode;
- (NSUInteger)rAddressMode;
- (NSUInteger)borderColor;
- (BOOL)normalizedCoordinates;
- (float)lodMinClamp;
- (float)lodMaxClamp;
- (BOOL)lodAverage;
- (NSUInteger)compareFunction;
- (id)label;
@end
@protocol UMDepthStencilDescAPI
- (NSUInteger)depthCompareFunction;
- (BOOL)isDepthWriteEnabled;
- (id)frontFaceStencil;
- (id)backFaceStencil;
- (id)label;
@end
@protocol UMStencilDescAPI
- (NSUInteger)stencilCompareFunction;
- (NSUInteger)stencilFailureOperation;
- (NSUInteger)depthFailureOperation;
- (NSUInteger)depthStencilPassOperation;
- (uint32_t)readMask;
- (uint32_t)writeMask;
@end

@interface UMMetalSamplerState : NSObject {
@public
	id _dev;
	struct umtl_chan *_chan;
	uint32_t _handle;
	CFStringRef _label;
}
@end
@implementation UMMetalSamplerState
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }
+ (void)load
{
	static const char *const pn[2] = { "MTLSamplerState", "?MTLSamplerStateSPI" };
	um_adopt(self, pn, 2);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[2] = { "MTLSamplerStateSPI", "MTLSamplerState" };
	return um_resolve_stub(self, sel, pn, 2) != 0;
}
- (id)device { return _dev; }
- (id)label { return (id)_label; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ _handle }; }   /* bindless sampler index: planned */
- (NSUInteger)pixelFormat { return 0; }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-missing-super-calls"
- (void)dealloc
{
	if (_handle) {
		umtl_chan_handle_destroy(_chan, _handle);
	}
	if (_label) {
		CFRelease(_label);
	}
	[_dev release];
	[super dealloc];
}
#pragma clang diagnostic pop
@end

uint32_t
um_sampler_handle(id smp)
{
	return smp && um_is(smp, [UMMetalSamplerState class]) ? ((UMMetalSamplerState *)smp)->_handle : 0;
}

id
um_new_sampler(id dev, id desc)
{
	struct umtl_chan *c = um_device_chan(dev);
	if (!c || !desc) {
		return nil;
	}
	id<UMSamplerDescAPI> d = desc;
	NSUInteger minf = [d minFilter], magf = [d magFilter], mipf = [d mipFilter], an = [d maxAnisotropy];
	NSUInteger sa = [d sAddressMode], ta = [d tAddressMode], ra = [d rAddressMode], bc = [d borderColor];
	NSUInteger cmp = [d compareFunction];
	float lmin = [d lodMinClamp], lmax = [d lodMaxClamp];
	if (minf > 1 || magf > 1 || mipf > 2 || sa > 5 || ta > 5 || ra > 5 || bc > 2 || cmp > 7) {
		syslog(LOG_NOTICE, "UMMetal: sampler descriptor out of range");
		return nil;
	}
	if (!(lmin >= 0)) {
		lmin = 0;
	}
	if (!(lmax >= lmin)) {
		lmax = lmin;
	}
	if (lmax > 1000.0f) {
		lmax = 1000.0f;                   /* FLT_MAX (Metal's default) means "all levels" */
	}
	if (lmin > lmax) {
		lmin = lmax;
	}
	UMMetalSamplerState *o = [[UMMetalSamplerState alloc] init];
	o->_dev = [dev retain];
	o->_chan = c;
	id label = [d label];
	if (label) {
		um_set_label(&o->_label, label);
	}
	if (!(o->_handle = umtl_chan_handle_new(c))) {
		[o release];
		return nil;
	}
	struct umtl_sampler_create r;
	memset(&r, 0, sizeof(r));
	r.h = (struct umgpu_rec_hdr){ UMTL_OP_SAMPLER_CREATE, 0, sizeof(r) };
	r.handle = o->_handle;
	r.min_filter = (uint8_t)minf;
	r.mag_filter = (uint8_t)magf;
	r.mip_filter = (uint8_t)mipf;
	r.max_anisotropy = (uint8_t)(an < 1 ? 1 : an > 16 ? 16 : an);
	r.s_address = (uint8_t)sa;
	r.t_address = (uint8_t)ta;
	r.r_address = (uint8_t)ra;
	r.border_color = (uint8_t)bc;
	r.compare = (uint8_t)cmp;
	r.normalized = [d normalizedCoordinates] ? 1 : 0;
	r.lod_average = [d lodAverage] ? 1 : 0;
	r.lod_min = lmin;
	r.lod_max = lmax;
	if (umtl_chan_push(c, &r, sizeof(r))) {
		o->_handle = 0;
		[o release];
		return nil;
	}
	return o;
}

/* depth/stencil state (0.4): the SET_DEPTH_STENCIL record it stands for, without the reference values (those are
   encoder state); setDepthStencilState: sends it */
@interface UMMetalDepthStencilState : NSObject {
@public
	id _dev;
	CFStringRef _label;
	struct umtl_set_depth_stencil _rec;
}
@end
@implementation UMMetalDepthStencilState
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }
+ (void)load
{
	static const char *const pn[2] = { "MTLDepthStencilState", "?MTLDepthStencilStateSPI" };
	um_adopt(self, pn, 2);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[2] = { "MTLDepthStencilStateSPI", "MTLDepthStencilState" };
	return um_resolve_stub(self, sel, pn, 2) != 0;
}
- (id)device { return _dev; }
- (id)label { return (id)_label; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ 0 }; }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-missing-super-calls"
- (void)dealloc
{
	if (_label) {
		CFRelease(_label);
	}
	[_dev release];
	[super dealloc];
}
#pragma clang diagnostic pop
@end

id
um_new_depth_stencil(id dev, id desc)
{
	if (!dev || !desc) {
		return nil;
	}
	id<UMDepthStencilDescAPI> d = desc;
	UMMetalDepthStencilState *o = [[UMMetalDepthStencilState alloc] init];
	o->_dev = [dev retain];
	NSUInteger dc = [d depthCompareFunction];
	o->_rec.depth_compare = dc <= 7 ? (uint8_t)dc : 7;
	o->_rec.depth_write = [d isDepthWriteEnabled] ? 1 : 0;
	for (int k = 0; k < 2; k++) {
		id<UMStencilDescAPI> sd = k ? [d backFaceStencil] : [d frontFaceStencil];
		struct umtl_stencil_face *f = k ? &o->_rec.back : &o->_rec.front;
		if (!sd) {
			continue;                   /* enabled 0: Metal's default (always, keep, masks 0xff) */
		}
		NSUInteger v[4] = { [sd stencilCompareFunction], [sd stencilFailureOperation], [sd depthFailureOperation],
		                    [sd depthStencilPassOperation] };
		for (int i = 0; i < 4; i++) {
			v[i] = v[i] <= 7 ? v[i] : (i ? 0 : 7);   /* out of range: keep / always */
		}
		f->compare = (uint8_t)v[0];
		f->fail = (uint8_t)v[1];
		f->depth_fail = (uint8_t)v[2];
		f->pass = (uint8_t)v[3];
		f->read_mask = (uint8_t)[sd readMask];
		f->write_mask = (uint8_t)[sd writeMask];
		f->enabled = 1;
	}
	id label = [d label];
	if (label) {
		um_set_label(&o->_label, label);
	}
	return o;
}

/* ------------------------------------------------------------------ command queue */
@implementation UMMetalCommandQueue
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }
+ (void)load
{
	static const char *const pn[1] = { "MTLCommandQueue" };
	um_adopt(self, pn, 1);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[1] = { "MTLCommandQueue" };
	return um_resolve_stub(self, sel, pn, 1) != 0;
}
- (id)device { return _dev; }
- (id)label { return (id)_label; }
- (void)setLabel:(id)label { um_set_label(&_label, label); }
- (id)umCommandBuffer:(int)retains
{
	UMMetalCommandBuffer *cb = [[UMMetalCommandBuffer alloc] init];
	cb->_queue = [self retain];
	cb->_dev = [_dev retain];
	cb->_chan = _chan;
	cb->_retains = retains;
	return [cb autorelease];
}
- (id)commandBuffer { return [self umCommandBuffer:1]; }
- (id)commandBufferWithUnretainedReferences { return [self umCommandBuffer:0]; }
- (id)commandBufferWithDescriptor:(id)desc { (void)desc; return [self umCommandBuffer:1]; }
- (void)insertDebugCaptureBoundary { }
/* MTLCommandQueueSPI (CoreAnimation sets these on its queues, CA::OGL::new_metal_context). Command buffers are
   submitted on the committing thread and completion handlers run on the channel's completion thread; the queues
   are kept so the getters answer what was set. Priorities are recorded only (one host queue: planned). */
- (void)setSubmissionQueue:(id)q { [q retain]; [_subq release]; _subq = q; }
- (id)submissionQueue { return _subq; }
- (void)setCompletionQueue:(id)q { [q retain]; [_compq release]; _compq = q; }
- (id)completionQueue { return _compq; }
- (void)setGPUPriority:(uint64_t)p { _prio = p; }
- (uint64_t)GPUPriority { return _prio; }
- (void)setBackgroundGPUPriority:(uint64_t)p { _bgprio = p; }
- (uint64_t)backgroundGPUPriority { return _bgprio; }
/* the same getters under the names RenderBox's RB::Device::command_queue sends (MTLCommandQueueSPI; their absence
   was an unrecognized-selector abort in every RenderBox user: iconservicesagent, WallpaperAgent, Spotlight) */
- (uint64_t)getGPUPriority { return _prio; }
- (uint64_t)getBackgroundGPUPriority { return _bgprio; }
- (void)dealloc
{
	if (_label) {
		CFRelease(_label);
	}
	[_subq release];
	[_compq release];
	[_dev release];
	[super dealloc];
}
@end

id
um_new_queue(id dev)
{
	struct umtl_chan *c = um_device_chan(dev);
	if (!c) {
		return nil;
	}
	UMMetalCommandQueue *q = [[UMMetalCommandQueue alloc] init];
	q->_dev = [dev retain];
	q->_chan = c;
	return q;
}

/* ------------------------------------------------------------------ encoders */
@implementation UMMetalEncoder
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }
- (id)device { return _cb->_dev; }
- (id)label { return (id)_label; }
- (void)setLabel:(id)label { um_set_label(&_label, label); }
- (void)pushDebugGroup:(id)s { (void)s; }
- (void)popDebugGroup { }
- (void)insertDebugSignpost:(id)s { (void)s; }
- (void)umEnd
{
	_ended = 1;
	if (_cb->_enc == self) {
		_cb->_enc = nil;
	}
}
- (void)endEncoding
{
	if (!_ended) {
		[self umEnd];
	}
}
- (void)dealloc
{
	if (!_ended) {
		[self endEncoding];
	}
	if (_label) {
		CFRelease(_label);
	}
	[_cb release];
	[super dealloc];
}
@end

static void
cb_end_encoder(UMMetalCommandBuffer *cb)
{
	if (cb->_enc) {
		[cb->_enc endEncoding];
	}
}

static int
cb_begin_encoder(UMMetalCommandBuffer *cb, UMMetalEncoder *e)
{
	if (cb->_state >= 2) {
		UM_WARN_ONCE("encoder on a committed command buffer");
		return 0;
	}
	if (cb->_enc) {
		UM_WARN_ONCE("new encoder while another is open: ended the old one");
		cb_end_encoder(cb);
	}
	e->_cb = [cb retain];
	cb->_enc = e;
	return 1;
}

/* tile-pass diagnostics (dev31, for the black Preview PDF page): what a texture holds right now, read on the CPU
   where it is in guest memory (IOSurface or linear), else one texel through the staging path */
static void
um_peek(UMMetalTexture *t, char *out, size_t n, int may_stage)
{
	const char *kind = t->_surf ? (t->_surf_copied ? "surface(copy)" : t->_sh_va ? "surface(shadow)" : "surface") :
	    t->_parent ? "buffer" : t->_linear ? "linear" : "host";
	if (t->_root) {
		kind = "view";
	}
	if (t->_mem.va && t->_bpr && t->_fmt->bytes == 4 && !t->_root) {
		unsigned zero = 0, black = 0, white = 0, other = 0;
		for (uint32_t gy = 0; gy < 8; gy++) {
			for (uint32_t gx = 0; gx < 8; gx++) {
				const uint8_t *q = (const uint8_t *)t->_mem.va + (uint64_t)((gy * 2 + 1) * t->_h / 16) * t->_bpr +
				    (uint64_t)((gx * 2 + 1) * t->_w / 16) * 4;
				if (!(q[0] | q[1] | q[2] | q[3])) {
					zero++;
				} else if (!(q[0] | q[1] | q[2]) && q[3] == 0xff) {
					black++;
				} else if ((q[0] & q[1] & q[2] & q[3]) == 0xff) {
					white++;
				} else {
					other++;
				}
			}
		}
		const uint8_t *c = (const uint8_t *)t->_mem.va + (uint64_t)(t->_h / 2) * t->_bpr + (uint64_t)(t->_w / 2) * 4;
		snprintf(out, n, "%s %ux%u fmt %u usage %#x ups %u: grid 64: %u zero %u black %u white %u other, centre "
		    "%02x%02x%02x%02x", kind, t->_w, t->_h, t->_fmt->mtl, t->_usage, t->_cpu_ups, zero, black, white, other,
		    c[0], c[1], c[2], c[3]);
		return;
	}
	uint8_t px[16] = { 0 };
	int rc = -1;
	if (may_stage && !t->_root && !t->_parent && !t->_linear && t->_fmt->bytes <= 16 && t->_fmt->kind == 0 && t->_samples == 1) {
		MTLRegion r = { { t->_w / 2, t->_h / 2, 0 }, { 1, 1, 1 } };
		rc = tex_staged(t, 0, r, 0, 0, px, 16, 16);
	}
	if (rc) {
		snprintf(out, n, "%s %ux%u fmt %u usage %#x ups %u", kind, t->_w, t->_h, t->_fmt->mtl, t->_usage,
		    t->_cpu_ups);
	} else {
		snprintf(out, n, "%s %ux%u fmt %u usage %#x ups %u: centre now %02x%02x%02x%02x", kind, t->_w, t->_h,
		    t->_fmt->mtl, t->_usage, t->_cpu_ups, px[0], px[1], px[2], px[3]);
	}
}

static int um_diag_n;

/* UMMETAL_TILE_DIAG=1 turns the tile-pass log on (it changes timing: the black page did not show with it on) */
static int
um_tile_diag(void)
{
	static int v = -1;
	if (v < 0) {
		v = getenv("UMMETAL_TILE_DIAG") != NULL;
	}
	return v;
}

static void
re_diag_log(UMMetalRenderEncoder *e)
{
	if (!e->_diag) {
		return;
	}
	int k = __atomic_fetch_add(&um_diag_n, 1, __ATOMIC_RELAXED);
	if (k < 24) {
		syslog(LOG_NOTICE, "UMMetal: tile pass %d: into %ux%u fmt %u usage %#x, load %u store %u clear %.2f %.2f %.2f "
		    "%.2f, %u draws, %u textures bound", k, e->_dw, e->_dh, e->_dfmt, e->_dusage, e->_dload, e->_dstore,
		    e->_dclear[0], e->_dclear[1], e->_dclear[2], e->_dclear[3], e->_ndraws, e->_ndtex);
		for (uint32_t i = 0; i < e->_ndtex; i++) {
			char b[200];
			um_peek(e->_dtex[i], b, sizeof(b), getenv("UMMETAL_TILE_PEEK") != NULL);   /* a GPU round trip each */
			syslog(LOG_NOTICE, "UMMetal: tile pass %d: stage %u texture %u: %s", k, e->_dstage[i], e->_didx[i], b);
		}
	}
	for (uint32_t i = 0; i < e->_ndtex; i++) {
		[e->_dtex[i] release];
	}
	e->_ndtex = 0;
	e->_diag = 0;
}

@implementation UMMetalRenderEncoder
+ (void)load
{
	static const char *const pn[3] = { "MTLRenderCommandEncoder", "?MTLRenderCommandEncoderSPI", "?MTLCommandEncoderSPI" };
	um_adopt(self, pn, 3);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[3] = { "MTLRenderCommandEncoderSPI", "MTLCommandEncoderSPI", "MTLRenderCommandEncoder" };
	return um_resolve_stub(self, sel, pn, 3) != 0;
}
/* ---- M3 state and draws. Everything is validated with umtl_decode.c's rules; an invalid call drops one command. */
static int
re_live(UMMetalRenderEncoder *e)
{
	if (e->_ended || !e->_began) {
		if (!e->_ended) {
			UM_WARN_ONCE("render command on an encoder without a render target: dropped");
		}
		return 0;
	}
	return 1;
}
- (void)setRenderPipelineState:(id)pso
{
	if (!re_live(self)) {
		return;
	}
	uint32_t topo = 0, h = um_pso_handle(pso, &topo);
	if (!h) {
		cb_drop(_cb, "setRenderPipelineState: not a UMMetal render pipeline state");
		return;
	}
	cb_keep(_cb, pso);
	struct umtl_destroy r = { { UMTL_OP_SET_RENDER_PSO, 0, sizeof(r) }, h, 0 };
	cb_rec(_cb, &r, sizeof(r));
	_pso = pso;
	_topo = topo;
}
static void
re_buffer(UMMetalRenderEncoder *e, uint32_t stage, id buf, NSUInteger off, NSUInteger idx)
{
	if (!re_live(e)) {
		return;
	}
	if (idx >= UMTL_MAX_VBUF) {
		cb_drop(e->_cb, "buffer index out of range");
		return;
	}
	uint32_t h = 0;
	if (buf) {
		if (!um_is(buf, [UMMetalBuffer class])) {
			cb_drop(e->_cb, "bound buffer is not a UMMetal buffer");
			return;
		}
		UMMetalBuffer *b = buf;
		if (off > b->_length) {
			cb_drop(e->_cb, "buffer offset past the end");
			return;
		}
		h = b->_handle;
		cb_use(e->_cb, b);
	} else {
		off = 0;
	}
	struct umtl_set_buffer r = { { UMTL_OP_SET_BUFFER, 0, sizeof(r) }, stage, (uint32_t)idx, h, 0, off };
	cb_rec(e->_cb, &r, sizeof(r));
	e->_bound[stage][idx] = buf;
}
static void
re_offset(UMMetalRenderEncoder *e, uint32_t stage, NSUInteger off, NSUInteger idx)
{
	if (idx < UMTL_MAX_VBUF && !e->_bound[stage][idx]) {
		if (re_live(e)) {
			cb_drop(e->_cb, "set*BufferOffset: with no buffer bound at that index");
		}
		return;
	}
	re_buffer(e, stage, idx < UMTL_MAX_VBUF ? e->_bound[stage][idx] : nil, off, idx);
}
static void
re_bytes(UMMetalRenderEncoder *e, uint32_t stage, const void *bytes, NSUInteger len, NSUInteger idx)
{
	if (!re_live(e)) {
		return;
	}
	if (!bytes || !len || len > UMTL_MAX_INLINE || idx >= UMTL_MAX_VBUF) {
		cb_drop(e->_cb, "set*Bytes: length must be 1..4096 and the index < 31");
		return;
	}
	uint8_t rec[sizeof(struct umtl_set_bytes) + UMTL_MAX_INLINE + 8];
	struct umtl_set_bytes *r = (struct umtl_set_bytes *)rec;
	uint32_t size = (uint32_t)((sizeof(*r) + len + 7) & ~(size_t)7);
	memset(rec + size - 8, 0, 8);
	*r = (struct umtl_set_bytes){ { UMTL_OP_SET_BYTES, 0, size }, stage, (uint32_t)idx, (uint32_t)len, 0 };
	memcpy(rec + sizeof(*r), bytes, len);
	cb_rec(e->_cb, rec, size);
	e->_bound[stage][idx] = nil;
}
- (void)setVertexBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { re_buffer(self, UMTL_STAGE_VERTEX, b, o, i); }
- (void)setFragmentBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i
{
	re_buffer(self, UMTL_STAGE_FRAGMENT, b, o, i);
}
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { re_offset(self, UMTL_STAGE_VERTEX, o, i); }
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { re_offset(self, UMTL_STAGE_FRAGMENT, o, i); }
- (void)setVertexBuffers:(const id *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)range
{
	for (NSUInteger k = 0; k < range.length; k++) {
		re_buffer(self, UMTL_STAGE_VERTEX, bufs[k], offs ? offs[k] : 0, range.location + k);
	}
}
- (void)setFragmentBuffers:(const id *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)range
{
	for (NSUInteger k = 0; k < range.length; k++) {
		re_buffer(self, UMTL_STAGE_FRAGMENT, bufs[k], offs ? offs[k] : 0, range.location + k);
	}
}
- (void)setVertexBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i
{
	re_bytes(self, UMTL_STAGE_VERTEX, p, n, i);
}
- (void)setFragmentBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i
{
	re_bytes(self, UMTL_STAGE_FRAGMENT, p, n, i);
}
static int
fin(double v)
{
	return v == v && v <= 1e9 && v >= -1e9;
}
- (void)setViewport:(MTLViewport)v
{
	if (!re_live(self)) {
		return;
	}
	if (!fin(v.originX) || !fin(v.originY) || !fin(v.width) || !fin(v.height) || !fin(v.znear) || !fin(v.zfar)) {
		cb_drop(_cb, "viewport not finite");
		return;
	}
	struct umtl_set_viewport r = { { UMTL_OP_SET_VIEWPORT, 0, sizeof(r) }, (float)v.originX, (float)v.originY,
		(float)v.width, (float)v.height, (float)v.znear, (float)v.zfar };
	cb_rec(_cb, &r, sizeof(r));
}
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)n
{
	if (n > 1) {
		UM_WARN_ONCE("setViewports:count: %lu viewports: only the first is used (planned)", (unsigned long)n);
	}
	if (n && v) {
		[self setViewport:v[0]];
	}
}
- (void)setScissorRect:(MTLScissorRect)s
{
	if (!re_live(self)) {
		return;
	}
	/* Metal requires the rectangle inside the render target (umtl_decode.c too): clamp rather than lose the slot */
	NSUInteger x = s.x < _w ? s.x : _w, y = s.y < _h ? s.y : _h;
	NSUInteger w = s.width < _w - x ? s.width : _w - x, h = s.height < _h - y ? s.height : _h - y;
	if (x != s.x || y != s.y || w != s.width || h != s.height) {
		UM_WARN_ONCE("scissor rectangle outside the render target: clamped");
	}
	struct umtl_set_scissor r = { { UMTL_OP_SET_SCISSOR, 0, sizeof(r) }, (uint32_t)x, (uint32_t)y, (uint32_t)w,
		(uint32_t)h };
	cb_rec(_cb, &r, sizeof(r));
}
- (void)setScissorRects:(const MTLScissorRect *)s count:(NSUInteger)n
{
	if (n > 1) {
		UM_WARN_ONCE("setScissorRects:count: %lu rectangles: only the first is used (planned)", (unsigned long)n);
	}
	if (n && s) {
		[self setScissorRect:s[0]];
	}
}
static void
re_raster(UMMetalRenderEncoder *e)
{
	if (!re_live(e)) {
		return;
	}
	struct umtl_set_raster r = { { UMTL_OP_SET_RASTER, 0, sizeof(r) }, e->_cull, e->_winding, 0, 0 };
	cb_rec(e->_cb, &r, sizeof(r));
}
- (void)setCullMode:(NSUInteger)m
{
	if (m > 2) {
		cb_drop(_cb, "cull mode out of range");
		return;
	}
	_cull = (uint32_t)m;
	re_raster(self);
}
- (void)setFrontFacingWinding:(NSUInteger)w
{
	if (w > 1) {
		cb_drop(_cb, "winding out of range");
		return;
	}
	_winding = (uint32_t)w;
	re_raster(self);
}
- (void)setTriangleFillMode:(NSUInteger)m
{
	if (m) {
		UM_WARN_ONCE("MTLTriangleFillModeLines: drawn filled (planned)");
	}
	_fill = (uint32_t)m;
}
static void
re_texture(UMMetalRenderEncoder *e, uint32_t stage, id tex, NSUInteger idx)
{
	if (!re_live(e)) {
		return;
	}
	if (idx >= UMTL_MAX_TEXSLOT) {
		cb_drop(e->_cb, "texture index out of range (31 per stage today)");
		return;
	}
	uint32_t h = 0;
	if (tex) {
		if (!um_is(tex, [UMMetalTexture class])) {
			cb_drop(e->_cb, "bound texture is not a UMMetal texture");
			return;
		}
		h = ((UMMetalTexture *)tex)->_handle;
		cb_use_tex(e->_cb, tex);
		if (e->_diag && e->_ndtex < 8) {
			e->_dstage[e->_ndtex] = (uint8_t)stage;
			e->_didx[e->_ndtex] = (uint8_t)idx;
			e->_dtex[e->_ndtex++] = [tex retain];
		}
	}
	struct umtl_set_texture r = { { UMTL_OP_SET_TEXTURE, 0, sizeof(r) }, stage, (uint32_t)idx, h, 0 };
	cb_rec(e->_cb, &r, sizeof(r));
}
static void
re_sampler(UMMetalRenderEncoder *e, uint32_t stage, id smp, NSUInteger idx)
{
	if (!re_live(e)) {
		return;
	}
	if (idx >= UMTL_MAX_SAMPSLOT) {
		cb_drop(e->_cb, "sampler index out of range");
		return;
	}
	uint32_t h = 0;
	if (smp) {
		if (!(h = um_sampler_handle(smp))) {
			cb_drop(e->_cb, "bound sampler is not a UMMetal sampler state");
			return;
		}
		cb_keep(e->_cb, smp);
	}
	struct umtl_set_sampler r = { { UMTL_OP_SET_SAMPLER, 0, sizeof(r) }, stage, (uint32_t)idx, h, 0 };
	cb_rec(e->_cb, &r, sizeof(r));
}
- (void)setVertexTexture:(id)t atIndex:(NSUInteger)i { re_texture(self, UMTL_STAGE_VERTEX, t, i); }
- (void)setFragmentTexture:(id)t atIndex:(NSUInteger)i { re_texture(self, UMTL_STAGE_FRAGMENT, t, i); }
- (void)setVertexTextures:(const id *)t withRange:(NSRange)r
{
	for (NSUInteger k = 0; k < r.length; k++) {
		re_texture(self, UMTL_STAGE_VERTEX, t[k], r.location + k);
	}
}
- (void)setFragmentTextures:(const id *)t withRange:(NSRange)r
{
	for (NSUInteger k = 0; k < r.length; k++) {
		re_texture(self, UMTL_STAGE_FRAGMENT, t[k], r.location + k);
	}
}
- (void)setVertexSamplerState:(id)s atIndex:(NSUInteger)i { re_sampler(self, UMTL_STAGE_VERTEX, s, i); }
- (void)setFragmentSamplerState:(id)s atIndex:(NSUInteger)i { re_sampler(self, UMTL_STAGE_FRAGMENT, s, i); }
- (void)setVertexSamplerState:(id)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i
{
	(void)lo; (void)hi;
	UM_WARN_ONCE("sampler LOD clamp overrides ignored (planned)");
	re_sampler(self, UMTL_STAGE_VERTEX, s, i);
}
- (void)setFragmentSamplerState:(id)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i
{
	(void)lo; (void)hi;
	UM_WARN_ONCE("sampler LOD clamp overrides ignored (planned)");
	re_sampler(self, UMTL_STAGE_FRAGMENT, s, i);
}
- (void)setFragmentSamplerStates:(const id *)s withRange:(NSRange)r
{
	for (NSUInteger k = 0; k < r.length; k++) {
		re_sampler(self, UMTL_STAGE_FRAGMENT, s[k], r.location + k);
	}
}
- (void)setVertexSamplerStates:(const id *)s withRange:(NSRange)r
{
	for (NSUInteger k = 0; k < r.length; k++) {
		re_sampler(self, UMTL_STAGE_VERTEX, s[k], r.location + k);
	}
}
/* MTLRenderCommandEncoderSPI */
- (void)setFragmentTexture:(id)t atTextureIndex:(NSUInteger)ti samplerState:(id)s atSamplerIndex:(NSUInteger)si
{
	re_texture(self, UMTL_STAGE_FRAGMENT, t, ti);
	re_sampler(self, UMTL_STAGE_FRAGMENT, s, si);
}
/* 0.4: depth/stencil state and references ride in one record, sent when they change; without a depth or stencil
   attachment they have no effect and are not sent */
static void
re_ds(UMMetalRenderEncoder *e, const struct umtl_set_depth_stencil *n)
{
	if (!re_live(e) || !e->_has_ds || !memcmp(n, &e->_ds, sizeof(*n))) {
		e->_ds = *n;
		return;
	}
	e->_ds = *n;
	cb_rec(e->_cb, &e->_ds, sizeof(e->_ds));
}
- (void)setDepthStencilState:(id)ds
{
	struct umtl_set_depth_stencil n = _ds;
	memset(&n.front, 0, sizeof(n.front));
	memset(&n.back, 0, sizeof(n.back));
	n.depth_compare = 7;
	n.depth_write = 0;
	if (ds && um_is(ds, [UMMetalDepthStencilState class])) {
		const struct umtl_set_depth_stencil *r = &((UMMetalDepthStencilState *)ds)->_rec;
		n.depth_compare = r->depth_compare;
		n.depth_write = r->depth_write;
		n.front = r->front;
		n.back = r->back;
	} else if (ds) {
		cb_drop(_cb, "depth/stencil state is not a UMMetal one");
		return;
	}
	re_ds(self, &n);
}
- (void)setStencilReferenceValue:(uint32_t)v
{
	[self setStencilFrontReferenceValue:v backReferenceValue:v];
}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b
{
	struct umtl_set_depth_stencil n = _ds;
	n.ref_front = f & 0xff;
	n.ref_back = b & 0xff;
	re_ds(self, &n);
}
- (void)setDepthBias:(float)b slopeScale:(float)s clamp:(float)c { (void)b; (void)s; (void)c; }
- (void)setDepthClipMode:(NSUInteger)m { (void)m; }
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a
{
	if (r != 0 || g != 0 || b != 0 || a != 0) {
		UM_WARN_ONCE("setBlendColorRed:green:blue:alpha: not forwarded yet (planned): blend constants are 0");
	}
}
- (void)setLineWidth:(float)w { (void)w; }
- (void)setVisibilityResultMode:(NSUInteger)m offset:(NSUInteger)o
{
	if (m) {
		UM_WARN_ONCE("visibility results not implemented (planned)");
	}
	(void)o;
}
/* one queue, in-order execution, full barriers between passes on the host: nothing to add inside a pass */
- (void)memoryBarrierWithScope:(NSUInteger)sc afterStages:(NSUInteger)a beforeStages:(NSUInteger)b
{
	(void)sc; (void)a; (void)b;
}
- (void)memoryBarrierWithResources:(const id *)r count:(NSUInteger)n afterStages:(NSUInteger)a
    beforeStages:(NSUInteger)b
{
	(void)r; (void)n; (void)a; (void)b;
}
- (void)textureBarrier { }
- (void)useResource:(id)r usage:(NSUInteger)u { cb_use_u(_cb, r, u); }
- (void)useResource:(id)r usage:(NSUInteger)u stages:(NSUInteger)st { (void)st; cb_use_u(_cb, r, u); }
- (void)useResources:(const id *)r count:(NSUInteger)n usage:(NSUInteger)u
{
	for (NSUInteger k = 0; k < n; k++) {
		cb_use_u(_cb, r[k], u);
	}
}
static void
re_draw(UMMetalRenderEncoder *e, NSUInteger prim, NSUInteger start, NSUInteger count, NSUInteger inst,
    NSUInteger base)
{
	if (!re_live(e)) {
		return;
	}
	if (!e->_pso) {
		cb_drop(e->_cb, "draw without a render pipeline state");
		return;
	}
	if (prim > UMTL_PRIM_TRIANGLE_STRIP || count > (1u << 28) || inst > (1u << 24) || !fits(start, count, UINT32_MAX) ||
	    !fits(base, inst, UINT32_MAX)) {
		cb_drop(e->_cb, "draw arguments out of range");
		return;
	}
	static const uint8_t cls[5] = { 1, 2, 2, 3, 3 };   /* MTLPrimitiveType -> MTLPrimitiveTopologyClass */
	if (e->_topo && e->_topo != cls[prim]) {
		cb_drop(e->_cb, "primitive type does not match the pipeline's inputPrimitiveTopology");
		return;
	}
	struct umtl_draw r = { { UMTL_OP_DRAW, 0, sizeof(r) }, (uint32_t)prim, (uint32_t)start, (uint32_t)count,
		(uint32_t)inst, (uint32_t)base, 0 };
	e->_ndraws++;
	cb_rec(e->_cb, &r, sizeof(r));
}
- (void)drawPrimitives:(NSUInteger)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n
{
	re_draw(self, p, s, n, 1, 0);
}
- (void)drawPrimitives:(NSUInteger)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i
{
	re_draw(self, p, s, n, i, 0);
}
- (void)drawPrimitives:(NSUInteger)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i
    baseInstance:(NSUInteger)b
{
	re_draw(self, p, s, n, i, b);
}
static void
re_draw_indexed(UMMetalRenderEncoder *e, NSUInteger prim, NSUInteger count, NSUInteger type, id ib, NSUInteger off,
    NSUInteger inst, NSInteger basev, NSUInteger basei)
{
	if (!re_live(e)) {
		return;
	}
	if (!e->_pso) {
		cb_drop(e->_cb, "draw without a render pipeline state");
		return;
	}
	if (!ib || !um_is(ib, [UMMetalBuffer class])) {
		cb_drop(e->_cb, "index buffer is not a UMMetal buffer");
		return;
	}
	UMMetalBuffer *b = ib;
	NSUInteger isz = type == 0 ? 2 : 4;
	if (prim > UMTL_PRIM_TRIANGLE_STRIP || type > 1 || count > (1u << 28) || inst > (1u << 24) || (off % isz) ||
	    off > b->_length || count > (b->_length - off) / isz || basev < INT32_MIN || basev > INT32_MAX ||
	    !fits(basei, inst, UINT32_MAX)) {
		cb_drop(e->_cb, "indexed draw arguments out of range");
		return;
	}
	static const uint8_t cls[5] = { 1, 2, 2, 3, 3 };
	if (e->_topo && e->_topo != cls[prim]) {
		cb_drop(e->_cb, "primitive type does not match the pipeline's inputPrimitiveTopology");
		return;
	}
	cb_use(e->_cb, b);
	struct umtl_draw_indexed r = { { UMTL_OP_DRAW_INDEXED, 0, sizeof(r) }, (uint32_t)prim, (uint32_t)type,
		b->_handle, (uint32_t)count, off, (uint32_t)inst, (int32_t)basev, (uint32_t)basei, 0 };
	e->_ndraws++;
	cb_rec(e->_cb, &r, sizeof(r));
}
- (void)drawIndexedPrimitives:(NSUInteger)p indexCount:(NSUInteger)n indexType:(NSUInteger)t indexBuffer:(id)ib
    indexBufferOffset:(NSUInteger)o
{
	re_draw_indexed(self, p, n, t, ib, o, 1, 0, 0);
}
- (void)drawIndexedPrimitives:(NSUInteger)p indexCount:(NSUInteger)n indexType:(NSUInteger)t indexBuffer:(id)ib
    indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)i
{
	re_draw_indexed(self, p, n, t, ib, o, i, 0, 0);
}
- (void)drawIndexedPrimitives:(NSUInteger)p indexCount:(NSUInteger)n indexType:(NSUInteger)t indexBuffer:(id)ib
    indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)i baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi
{
	re_draw_indexed(self, p, n, t, ib, o, i, bv, bi);
}
- (void)endEncoding
{
	if (_ended) {
		return;
	}
	if (_began) {
		struct umgpu_rec_hdr e = { UMTL_OP_RENDER_END, 0, sizeof(e) };
		cb_rec(_cb, &e, sizeof(e));
	}
	re_diag_log(self);
	[self umEnd];
}
@end

static uint8_t
um_load(NSUInteger a)
{
	return a <= UMTL_LOAD_CLEAR ? (uint8_t)a : UMTL_LOAD_LOAD;
}

static uint8_t
um_store(NSUInteger a)
{
	if (a == 0 || a == 1) {
		return (uint8_t)a;
	}
	UM_WARN_ONCE("store action %lu treated as Store (multisample resolve: planned)", (unsigned long)a);
	return UMTL_STORE_STORE;
}

/* ------------------------------------------------------------------ command buffer */
@implementation UMMetalCommandBuffer
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }
+ (void)load
{
	static const char *const pn[2] = { "MTLCommandBuffer", "?MTLCommandBufferSPI" };
	um_adopt(self, pn, 2);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[2] = { "MTLCommandBufferSPI", "MTLCommandBuffer" };
	return um_resolve_stub(self, sel, pn, 2) != 0;
}
- (id)device { return _dev; }
- (id)commandQueue { return _queue; }
- (id)userDictionary
{
	if (!_udict) {
		_udict = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSMutableDictionary"), sel_registerName("new"));
	}
	return _udict;
}
- (uint64_t)protectionOptions { return 0; }
- (void)setProtectionOptions:(uint64_t)o { (void)o; }
/* events: one in-order queue per slot, so a wait on work of the same device is already satisfied; cross-process
   shared events are planned */
- (void)encodeSignalEvent:(id)ev value:(uint64_t)v
{
	(void)ev; (void)v;
	UM_WARN_ONCE("encodeSignalEvent:value: not forwarded yet (planned)");
}
- (void)encodeWaitForEvent:(id)ev value:(uint64_t)v
{
	(void)ev; (void)v;
	UM_WARN_ONCE("encodeWaitForEvent:value: not forwarded yet (planned): work is in order on one queue");
}
- (BOOL)commitAndWaitUntilSubmitted
{
	[self commit];
	return 1;
}
- (id)label { return (id)_label; }
- (void)setLabel:(id)label { um_set_label(&_label, label); }
- (BOOL)retainedReferences { return _retains != 0; }
/* A failed buffer's error, in MTLCommandBufferErrorDomain: DeviceRemoved (11) when the slot died (P-MTL-RESTART 2c:
   the device lost its GPU, as Metal reports a removed one), else Internal (1: the commit did not reach the host).
   CoreImage retains the error of a failed buffer unchecked (CI::TileTask::setCommandBufferError), so a failed
   buffer must have one */
- (id)error
{
	if ([self status] != 5) {
		return nil;
	}
	char m[160];
	int se = umtl_chan_error(_chan);
	if (_wbto && !se) {   /* P-MTL ca-ios: the GPU work completed, an IOSurface write-back did not (um_wb_fail) */
		snprintf(m, sizeof(m), "UMMetal: an IOSurface write-back after the GPU failed or timed out; the surface may "
		    "hold its old contents");
	} else {
		snprintf(m, sizeof(m), "UMMetal: the GPU slot failed (error %d); later work of this device is not run", se);
	}
	CFStringRef d = CFStringCreateWithCString(kCFAllocatorDefault, m, kCFStringEncodingUTF8);
	if (!d) {
		return nil;
	}
	const void *k[1] = { kCFErrorLocalizedDescriptionKey }, *v[1] = { d };
	CFDictionaryRef ui = CFDictionaryCreate(kCFAllocatorDefault, k, v, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFErrorRef e = CFErrorCreate(kCFAllocatorDefault, MTLCommandBufferErrorDomain, se ? 11 : 1, ui);
	if (ui) {
		CFRelease(ui);
	}
	CFRelease(d);
	return e ? (id)CFAutorelease(e) : nil;
}
- (NSUInteger)errorOptions { return 0; }
- (double)kernelStartTime { return 0; }
- (double)kernelEndTime { return 0; }
- (double)GPUStartTime { return 0; }
- (double)GPUEndTime { return 0; }
- (void)pushDebugGroup:(id)s { (void)s; }
- (void)popDebugGroup { }
- (NSUInteger)status
{
	if (_state == 2) {
		if (umtl_chan_error(_chan)) {
			_state = 5;
		} else if (umtl_chan_done(_chan, _value)) {
			_state = 4;
		}
	}
	return (NSUInteger)_state;
}
- (void)enqueue
{
	if (_state == 0) {
		_state = 1;
	}
}
- (void)addCompletedHandler:(void (^)(id))block
{
	if (!block || _state >= 2) {
		return;
	}
	void **n = realloc(_done_blocks, (_ndone + 1) * sizeof(void *));
	if (n) {
		_done_blocks = n;
		_done_blocks[_ndone++] = _Block_copy(block);
	}
}
- (void)addScheduledHandler:(void (^)(id))block
{
	if (!block || _state >= 2) {
		return;
	}
	void **n = realloc(_sched_blocks, (_nsched + 1) * sizeof(void *));
	if (n) {
		_sched_blocks = n;
		_sched_blocks[_nsched++] = _Block_copy(block);
	}
}
/* Present once the GPU work completed and any GPU-window copy of the drawable's IOSurface was written back
   (cb_surf_back runs before the completed handlers), so WindowServer (software compositor: CPU reads of the surface)
   never sees a half-rendered frame. Real drivers present at schedule time and let the kernel order the surface;
   we have no such fence across WindowServer, so completion is the safe point. */
static void
cb_present(UMMetalCommandBuffer *cb, id drawable, int how, double arg)
{
	if (!drawable || cb->_state >= 2) {
		return;
	}
	[drawable retain];
	umtl_chan_count_present(cb->_chan);
	[cb addCompletedHandler:^(id done) {
		(void)done;
		if (how == 1) {
			((void (*)(id, SEL, double))objc_msgSend)(drawable, sel_registerName("presentAtTime:"), arg);
		} else if (how == 2) {
			((void (*)(id, SEL, double))objc_msgSend)(drawable, sel_registerName("presentAfterMinimumDuration:"),
			    arg);
		} else {
			((void (*)(id, SEL))objc_msgSend)(drawable, sel_registerName("present"));
		}
		[drawable release];
	}];
}
- (void)presentDrawable:(id)drawable { cb_present(self, drawable, 0, 0); }
- (void)presentDrawable:(id)drawable atTime:(double)t { cb_present(self, drawable, 1, t); }
- (void)presentDrawable:(id)drawable afterMinimumDuration:(double)d { cb_present(self, drawable, 2, d); }
- (void)commit
{
	if (_state >= 2) {
		UM_WARN_ONCE("command buffer committed twice: ignored");
		return;
	}
	if (_enc) {
		UM_WARN_ONCE("commit with an open encoder: ended it");
		cb_end_encoder(self);
	}
	cb_surf_commit(self);
	int rc = umtl_chan_commit(_chan, _rec, _len, &_value);
	free(_rec);
	_rec = NULL;
	_len = _cap = 0;
	_state = rc ? 5 : 2;
	if (_dropped) {
		UM_LOG("command buffer committed with %d dropped command(s)", _dropped);
	}
	if (!rc && (_nrefs || _ndone || _nsched || _nsurf)) {
		um_flight_add(self);
	} else if (rc && (_ndone || _nsched)) {
		cb_run_blocks(self, _sched_blocks, _nsched);
		cb_run_blocks(self, _done_blocks, _ndone);
	}
	um_reap(0);
}
- (void)waitUntilScheduled
{
	if (_state == 2 && cb_sched_late(self)) {
		static int n;
		if (__atomic_fetch_add(&n, 1, __ATOMIC_RELAXED) < 4) {
			syslog(LOG_NOTICE, "UMMetal: waitUntilScheduled on a command buffer that writes an IOSurface: waits for "
			    "completion");
		}
		[self waitUntilCompleted];
	}
}
- (void)waitUntilCompleted
{
	if (_state < 2) {
		return;   /* not committed */
	}
	if (_state == 2) {
		if (umtl_chan_wait(_chan, _value, 0)) {
			_state = 5;
		} else {
			if (!_wbto) {
				_state = 4;
			}
			os_unfair_lock_lock(&um_fl_lock);
			uint32_t n = cb_surf_claim(self);
			os_unfair_lock_unlock(&um_fl_lock);
			cb_surf_back(self, n);
		}
	}
	/* also when another thread already marked it complete (um_reap): its write-back, and every one claimed by now
	   (CA's command buffer, by the completion thread), finished before this returns */
	if (um_reap(1)) {
		um_wb_fail(self);
	}
}
- (id)blitCommandEncoderWithDescriptor:(id)desc { (void)desc; return [self blitCommandEncoder]; }
- (id)renderCommandEncoderWithDescriptor:(id)rpd
{
	UMMetalRenderEncoder *e = [[UMMetalRenderEncoder alloc] init];
	if (!cb_begin_encoder(self, e)) {
		e->_ended = 1;
		return [e autorelease];
	}
	struct umtl_render_begin rb;
	memset(&rb, 0, sizeof(rb));
	rb.h.op = UMTL_OP_RENDER_BEGIN;
	rb.h.size = sizeof(rb);
	id<UMIndexedAPI> atts = rpd ? [(id<UMRPDescAPI>)rpd colorAttachments] : nil;
	Class tk = [UMMetalTexture class];
	uint32_t n = 0, w = 0, h = 0;
	for (uint32_t i = 0; atts && i < UMTL_MAX_COLOR; i++) {
		id<UMAttAPI> a = [atts objectAtIndexedSubscript:i];
		id tex = a ? [a texture] : nil;
		if (!tex) {
			continue;
		}
		if (!um_is(tex, tk)) {
			cb_drop(self, "color attachment is not a UMMetal texture");
			continue;
		}
		UMMetalTexture *t = tex;
		uint32_t level = (uint32_t)[a level];
		uint32_t slice = (uint32_t)(t->_type == UMTL_TEX_3D ? [a depthPlane] : [a slice]);
		uint32_t nsl = t->_type == UMTL_TEX_3D ? mipdim(t->_d, level) : tex_slices(t);
		uint32_t lw = mipdim(t->_w, level), lh = mipdim(t->_h, level);
		if (t->_fmt->kind != 0 || !t->_fmt->renderable || !(t->_usage & UMTL_USAGE_RENDER_TARGET) ||
		    level >= t->_mips || slice >= nsl || (n && (lw != w || lh != h))) {
			cb_drop(self, "color attachment not renderable (format, usage, level, slice or size)");
			continue;
		}
		int dup = 0;
		for (uint32_t j = 0; j < i; j++) {
			dup |= rb.color[j].texture == t->_handle && rb.color[j].level == level && rb.color[j].slice == slice;
		}
		if (dup) {
			cb_drop(self, "the same texture level/slice in two color attachments");
			continue;
		}
		MTLClearColor cc = [a clearColor];
		float cl[4] = { (float)cc.red, (float)cc.green, (float)cc.blue, (float)cc.alpha };
		for (int k = 0; k < 4; k++) {
			if (cl[k] != cl[k]) {
				cl[k] = 0;   /* NaN */
			}
		}
		struct umtl_color_att *o = &rb.color[i];
		o->texture = t->_handle;
		o->level = (uint16_t)level;
		o->slice = (uint16_t)slice;
		o->load = um_load([a loadAction]);
		o->store = um_store([a storeAction]);
		memcpy(o->clear, cl, sizeof(cl));
		w = lw;
		h = lh;
		n = i + 1;
		cb_use_w(self, t);
		if (t->_surf && t->_w * t->_h >= 1000000u && !e->_diag && um_diag_n < 24 && um_tile_diag()) {
			e->_diag = 1;
			e->_dw = t->_w;
			e->_dh = t->_h;
			e->_dfmt = t->_fmt->mtl;
			e->_dusage = t->_usage;
			e->_dload = o->load;
			e->_dstore = o->store;
			memcpy(e->_dclear, cl, sizeof(cl));
		}
	}
	/* 0.4: depth and stencil (a combined texture may be both, at the same level and slice) */
	uint32_t nds = 0;
	id<UMAttAPI> dsa[2] = { rpd ? [(id<UMRPDescAPI>)rpd depthAttachment] : nil,
	                        rpd ? [(id<UMRPDescAPI>)rpd stencilAttachment] : nil };
	for (int k = 0; k < 2; k++) {
		id<UMAttAPI> a = dsa[k];
		id tex = a ? [a texture] : nil;
		if (!tex) {
			continue;
		}
		if (!um_is(tex, tk)) {
			cb_drop(self, "depth/stencil attachment is not a UMMetal texture");
			continue;
		}
		UMMetalTexture *t = tex;
		uint32_t level = (uint32_t)[a level], slice = (uint32_t)[a slice];
		uint32_t lw = mipdim(t->_w, level), lh = mipdim(t->_h, level);
		if (!(t->_fmt->kind & (k ? 2 : 1)) || !(t->_usage & UMTL_USAGE_RENDER_TARGET) || t->_type == UMTL_TEX_3D ||
		    level >= t->_mips || slice >= tex_slices(t) || ((n || nds) && (lw != w || lh != h)) ||
		    (k && rb.depth.texture == t->_handle && (rb.depth.level != level || rb.depth.slice != slice))) {
			cb_drop(self, "depth/stencil attachment not usable (format, usage, level, slice or size)");
			continue;
		}
		struct umtl_ds_att *o = k ? &rb.stencil : &rb.depth;
		o->texture = t->_handle;
		o->level = (uint16_t)level;
		o->slice = (uint16_t)slice;
		o->load = um_load([a loadAction]);
		o->store = um_store([a storeAction]);
		if (k) {
			o->clear_stencil = [(id<UMStencilAttAPI>)a clearStencil] & 0xff;
		} else {
			float cd = (float)[(id<UMDepthAttAPI>)a clearDepth];
			o->clear_depth = cd >= 0.0f && cd <= 1.0f ? cd : cd > 1.0f ? 1.0f : 0.0f;   /* NaN: 0 */
		}
		w = lw;
		h = lh;
		nds++;
		cb_use_w(self, t);
	}
	if (n || nds) {
		rb.ncolor = n;
		cb_rec(self, &rb, sizeof(rb));
		e->_began = 1;
		e->_w = w;
		e->_h = h;
		e->_has_ds = nds != 0;
		e->_ds.h.op = UMTL_OP_SET_DEPTH_STENCIL;   /* what the host starts each pass with */
		e->_ds.h.size = sizeof(e->_ds);
		e->_ds.depth_compare = 7;
	}
	return [e autorelease];
}
/* 0.5: compute encoders. Concurrent and serial dispatch types both run serially (a valid serial order). */
- (id)computeCommandEncoder
{
	UMMetalComputeEncoder *e = [[UMMetalComputeEncoder alloc] init];
	if (!cb_begin_encoder(self, e)) {
		e->_ended = 1;
	} else {
		struct umgpu_rec_hdr b = { UMTL_OP_COMPUTE_BEGIN, 0, sizeof(b) };
		cb_rec(self, &b, sizeof(b));
		e->_began = 1;
	}
	return [e autorelease];
}
- (id)computeCommandEncoderWithDispatchType:(NSUInteger)t { (void)t; return [self computeCommandEncoder]; }
- (id)computeCommandEncoderWithDescriptor:(id)d { (void)d; return [self computeCommandEncoder]; }
- (id)blitCommandEncoder
{
	UMMetalBlitEncoder *e = [[UMMetalBlitEncoder alloc] init];
	if (!cb_begin_encoder(self, e)) {
		e->_ended = 1;
	}
	return [e autorelease];
}
- (void)dealloc
{
	for (uint32_t i = 0; i < _nrefs; i++) {
		[_refs[i] release];
	}
	free(_refs);
	for (uint32_t i = 0; i < _nsurf; i++) {   /* left over only when it failed or was never committed */
		[_surfs[i] release];
	}
	free(_surfs);
	free(_surfwr);
	for (uint32_t i = 0; i < _ndone; i++) {
		_Block_release(_done_blocks[i]);
	}
	for (uint32_t i = 0; i < _nsched; i++) {
		_Block_release(_sched_blocks[i]);
	}
	free(_done_blocks);
	free(_sched_blocks);
	free(_rec);
	if (_label) {
		CFRelease(_label);
	}
	if (_udict) {
		((void (*)(id, SEL))objc_msgSend)(_udict, sel_registerName("release"));
	}
	[_queue release];
	[_dev release];
	[super dealloc];
}
@end


/* fillBuffer for unaligned edges: a tiny per-process buffer whose bytes [4v, 4v+4) all equal v */
static struct {
	struct umtl_chan *chan;
	UMMetalBuffer *buf;
} um_pat;

static UMMetalBuffer *
pattern_buffer(UMMetalCommandBuffer *cb)
{
	static os_unfair_lock l = OS_UNFAIR_LOCK_INIT;
	os_unfair_lock_lock(&l);
	if (um_pat.chan != cb->_chan || !um_pat.buf) {
		uint8_t pat[1024];
		for (int i = 0; i < 1024; i++) {
			pat[i] = (uint8_t)(i / 4);
		}
		UMMetalBuffer *b = um_new_buffer(cb->_dev, sizeof(pat), 0, pat);
		if (b) {
			um_pat.chan = cb->_chan;
			um_pat.buf = b;   /* kept for the life of the process */
		}
	}
	UMMetalBuffer *b = um_pat.chan == cb->_chan ? um_pat.buf : nil;
	os_unfair_lock_unlock(&l);
	return b;
}

static int
blit_ok(UMMetalEncoder *e, id a, Class k, const char *what)
{
	if (e->_ended || !e->_cb || e->_cb->_state >= 2) {
		UM_WARN_ONCE("blit after endEncoding: dropped");
		return 0;
	}
	if (!um_is(a, k)) {
		cb_drop(e->_cb, what);
		return 0;
	}
	return 1;
}

static void
copy_tex_buf(UMMetalEncoder *e, int to_buf, UMMetalTexture *t, NSUInteger slice, NSUInteger level, MTLOrigin o,
    MTLSize sz, UMMetalBuffer *b, NSUInteger off, NSUInteger bpr, NSUInteger bpi)
{
	UMMetalCommandBuffer *cb = e->_cb;
	MTLRegion r = { o, sz };
	uint64_t row = (uint64_t)sz.width * t->_fmt->bytes;
	uint32_t bpp = t->_fmt->bytes;
	if (t->_samples != 1 || t->_fmt->kind == 3 || !tex_region_ok(t, r, level, slice) || bpr < row ||
	    bpr > 0xffffffffull || (sz.depth > 1 && (bpi < bpr * sz.height || bpi > 0xffffffffull)) ||
	    (off & 3) || off % bpp || bpr % bpp) {
		cb_drop(cb, "texture/buffer copy: bad region, pitch or alignment");
		return;
	}
	uint64_t span = (uint64_t)(sz.depth - 1) * bpi + (uint64_t)(sz.height - 1) * bpr + row;
	if (!fits(off, span, b->_length)) {
		cb_drop(cb, "texture/buffer copy: outside the buffer");
		return;
	}
	struct umtl_copy_tex_buf c = { { to_buf ? UMTL_OP_COPY_TEX_TO_BUF : UMTL_OP_COPY_BUF_TO_TEX, 0, sizeof(c) },
		t->_handle, b->_handle, (uint32_t)level, (uint32_t)slice, (uint32_t)o.x, (uint32_t)o.y, (uint32_t)o.z,
		(uint32_t)sz.width, (uint32_t)sz.height, (uint32_t)sz.depth, off, (uint32_t)bpr,
		sz.depth > 1 ? (uint32_t)bpi : 0 };
	cb_rec(cb, &c, sizeof(c));
	if (to_buf) {
		cb_use(cb, t);
		cb_use_w(cb, b);
	} else {
		cb_use_w(cb, t);
		cb_use(cb, b);
	}
}

static void
copy_buf(UMMetalCommandBuffer *cb, UMMetalBuffer *s, uint64_t so, UMMetalBuffer *d, uint64_t dof, uint64_t n)
{
	struct umtl_copy_buffer c = { { UMTL_OP_COPY_BUFFER, 0, sizeof(c) }, s->_handle, d->_handle, so, dof, n };
	cb_rec(cb, &c, sizeof(c));
	cb_use(cb, s);
	cb_use_w(cb, d);
}

/* ------------------------------------------------------------------ compute encoder (0.5) */
static int
ce_live(UMMetalComputeEncoder *e)
{
	return !e->_ended && e->_began;
}
static void
ce_buffer(UMMetalComputeEncoder *e, id buf, NSUInteger off, NSUInteger idx)
{
	if (!ce_live(e)) {
		return;
	}
	if (idx >= UMTL_MAX_VBUF) {
		cb_drop(e->_cb, "compute buffer index out of range");
		return;
	}
	uint32_t h = 0;
	if (buf) {
		if (!um_is(buf, [UMMetalBuffer class])) {
			cb_drop(e->_cb, "bound buffer is not a UMMetal buffer");
			return;
		}
		UMMetalBuffer *b = buf;
		if (off > b->_length) {
			cb_drop(e->_cb, "buffer offset past the end");
			return;
		}
		h = b->_handle;
		cb_use_w(e->_cb, b);   /* a kernel may write any buffer it is given */
	} else {
		off = 0;
	}
	struct umtl_set_buffer r = { { UMTL_OP_SET_BUFFER, 0, sizeof(r) }, UMTL_STAGE_COMPUTE, (uint32_t)idx, h, 0, off };
	cb_rec(e->_cb, &r, sizeof(r));
	e->_bound[idx] = buf;
}
static void
ce_texture(UMMetalComputeEncoder *e, id tex, NSUInteger idx)
{
	if (!ce_live(e)) {
		return;
	}
	if (idx >= UMTL_MAX_TEXSLOT) {
		cb_drop(e->_cb, "texture index out of range (31 per stage today)");
		return;
	}
	uint32_t h = 0;
	if (tex) {
		if (!um_is(tex, [UMMetalTexture class])) {
			cb_drop(e->_cb, "bound texture is not a UMMetal texture");
			return;
		}
		h = ((UMMetalTexture *)tex)->_handle;
		cb_use_tex(e->_cb, tex);
	}
	struct umtl_set_texture r = { { UMTL_OP_SET_TEXTURE, 0, sizeof(r) }, UMTL_STAGE_COMPUTE, (uint32_t)idx, h, 0 };
	cb_rec(e->_cb, &r, sizeof(r));
}
static void
ce_sampler(UMMetalComputeEncoder *e, id smp, NSUInteger idx)
{
	if (!ce_live(e)) {
		return;
	}
	if (idx >= UMTL_MAX_SAMPSLOT) {
		cb_drop(e->_cb, "sampler index out of range");
		return;
	}
	uint32_t h = 0;
	if (smp) {
		if (!(h = um_sampler_handle(smp))) {
			cb_drop(e->_cb, "bound sampler is not a UMMetal sampler state");
			return;
		}
		cb_keep(e->_cb, smp);
	}
	struct umtl_set_sampler r = { { UMTL_OP_SET_SAMPLER, 0, sizeof(r) }, UMTL_STAGE_COMPUTE, (uint32_t)idx, h, 0 };
	cb_rec(e->_cb, &r, sizeof(r));
}
static void
ce_dispatch(UMMetalComputeEncoder *e, MTLSize groups, MTLSize tg, MTLSize grid, int threads)
{
	if (!ce_live(e)) {
		return;
	}
	if (!e->_pso) {
		cb_drop(e->_cb, "dispatch without a compute pipeline state");
		return;
	}
	uint64_t n = (uint64_t)tg.width * tg.height * tg.depth;
	if (!n || n > e->_max || tg.width > 1024 || tg.height > 1024 || tg.depth > 64) {
		cb_drop(e->_cb, "dispatch: threadsPerThreadgroup is 0 or above the pipeline's maximum");
		return;
	}
	if (threads) {
		if (!grid.width || !grid.height || !grid.depth) {
			return;   /* an empty grid runs nothing */
		}
		groups = (MTLSize){ (grid.width + tg.width - 1) / tg.width, (grid.height + tg.height - 1) / tg.height,
			(grid.depth + tg.depth - 1) / tg.depth };
	} else if (!groups.width || !groups.height || !groups.depth) {
		return;
	}
	if (groups.width > 0xffffffffu || groups.height > 0xffff || groups.depth > 0xffff ||
	    (threads && (grid.width > 0xffffffffu || grid.height > 0xffffffffu || grid.depth > 0xffffffffu))) {
		cb_drop(e->_cb, "dispatch: grid too large");
		return;
	}
	uint32_t mem = 0;
	for (uint32_t i = 0; i < UMTL_MAX_VBUF; i++) {
		mem += e->_tgmem[i];
	}
	if (mem > 32768) {
		cb_drop(e->_cb, "dispatch: threadgroup memory above 32 KiB");
		return;
	}
	struct umtl_dispatch r = { { UMTL_OP_DISPATCH, 0, sizeof(r) },
		{ (uint32_t)groups.width, (uint32_t)groups.height, (uint32_t)groups.depth },
		{ (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth },
		{ threads ? (uint32_t)grid.width : 0, threads ? (uint32_t)grid.height : 0, threads ? (uint32_t)grid.depth : 0 },
		mem };
	cb_rec(e->_cb, &r, sizeof(r));
}

@implementation UMMetalComputeEncoder
+ (void)load
{
	static const char *const pn[1] = { "MTLComputeCommandEncoder" };
	um_adopt(self, pn, 1);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[1] = { "MTLComputeCommandEncoder" };
	return um_resolve_stub(self, sel, pn, 1) != 0;
}
- (NSUInteger)dispatchType { return 0; }   /* MTLDispatchTypeSerial */
- (void)setComputePipelineState:(id)pso
{
	if (!ce_live(self)) {
		return;
	}
	uint32_t max = 0, h = um_cpso_handle(pso, &max);
	if (!h) {
		cb_drop(_cb, "setComputePipelineState: not a UMMetal compute pipeline state");
		return;
	}
	cb_keep(_cb, pso);
	struct umtl_destroy r = { { UMTL_OP_SET_COMPUTE_PSO, 0, sizeof(r) }, h, 0 };
	cb_rec(_cb, &r, sizeof(r));
	_pso = h;
	_max = max;
}
- (void)setBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { ce_buffer(self, b, o, i); }
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i
{
	if (i >= UMTL_MAX_VBUF || !_bound[i]) {
		if (ce_live(self)) {
			cb_drop(_cb, "setBufferOffset: with no buffer bound at that index");
		}
		return;
	}
	ce_buffer(self, _bound[i], o, i);
}
- (void)setBuffers:(const id *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)range
{
	for (NSUInteger k = 0; k < range.length; k++) {
		ce_buffer(self, bufs[k], offs ? offs[k] : 0, range.location + k);
	}
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx
{
	if (!ce_live(self)) {
		return;
	}
	if (!bytes || !len || len > UMTL_MAX_INLINE || idx >= UMTL_MAX_VBUF) {
		cb_drop(_cb, "setBytes: length must be 1..4096 and the index < 31");
		return;
	}
	uint8_t rec[sizeof(struct umtl_set_bytes) + UMTL_MAX_INLINE + 8];
	struct umtl_set_bytes *r = (struct umtl_set_bytes *)rec;
	uint32_t size = (uint32_t)((sizeof(*r) + len + 7) & ~(size_t)7);
	memset(rec + size - 8, 0, 8);
	*r = (struct umtl_set_bytes){ { UMTL_OP_SET_BYTES, 0, size }, UMTL_STAGE_COMPUTE, (uint32_t)idx, (uint32_t)len, 0 };
	memcpy(rec + sizeof(*r), bytes, len);
	cb_rec(_cb, rec, size);
	_bound[idx] = nil;
}
- (void)setTexture:(id)t atIndex:(NSUInteger)i { ce_texture(self, t, i); }
- (void)setTextures:(const id *)t withRange:(NSRange)r
{
	for (NSUInteger k = 0; k < r.length; k++) {
		ce_texture(self, t[k], r.location + k);
	}
}
- (void)setSamplerState:(id)s atIndex:(NSUInteger)i { ce_sampler(self, s, i); }
- (void)setSamplerState:(id)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i
{
	(void)lo;
	(void)hi;   /* per-binding LOD clamps: planned (the sampler's own clamps apply) */
	ce_sampler(self, s, i);
}
- (void)setSamplerStates:(const id *)s withRange:(NSRange)r
{
	for (NSUInteger k = 0; k < r.length; k++) {
		ce_sampler(self, s[k], r.location + k);
	}
}
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)i
{
	if (i < UMTL_MAX_VBUF) {
		_tgmem[i] = len > 32768 ? 32769 : (uint32_t)((len + 15) & ~(NSUInteger)15);
	}
}
- (void)setStageInRegion:(MTLRegion)r { (void)r; UM_WARN_ONCE("setStageInRegion: not implemented (planned)"); }
- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)tg
{
	ce_dispatch(self, groups, tg, (MTLSize){ 0, 0, 0 }, 0);
}
- (void)dispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg
{
	ce_dispatch(self, (MTLSize){ 0, 0, 0 }, tg, grid, 1);
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id)b indirectBufferOffset:(NSUInteger)o threadsPerThreadgroup:(MTLSize)t
{
	(void)b;
	(void)o;
	(void)t;
	cb_drop(_cb, "indirect dispatch: not implemented (planned)");
}
/* the host runs a compute pass's dispatches in order with a full barrier between them */
- (void)memoryBarrierWithScope:(NSUInteger)s { (void)s; }
- (void)memoryBarrierWithResources:(const id *)r count:(NSUInteger)n { (void)r; (void)n; }
- (void)useResource:(id)r usage:(NSUInteger)u { cb_use_u(_cb, r, u); }
- (void)useResources:(const id *)r count:(NSUInteger)n usage:(NSUInteger)u
{
	for (NSUInteger k = 0; k < n; k++) {
		cb_use_u(_cb, r[k], u);
	}
}
- (void)useHeap:(id)h { (void)h; }
- (void)useHeaps:(const id *)h count:(NSUInteger)n { (void)h; (void)n; }
- (void)updateFence:(id)f { (void)f; }
- (void)waitForFence:(id)f { (void)f; }
- (void)endEncoding
{
	if (_ended) {
		return;
	}
	if (_began) {
		struct umgpu_rec_hdr e = { UMTL_OP_COMPUTE_END, 0, sizeof(e) };
		cb_rec(_cb, &e, sizeof(e));
	}
	[self umEnd];
}
@end

@implementation UMMetalBlitEncoder
+ (void)load
{
	static const char *const pn[1] = { "MTLBlitCommandEncoder" };
	um_adopt(self, pn, 1);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[1] = { "MTLBlitCommandEncoder" };
	return um_resolve_stub(self, sel, pn, 1) != 0;
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
    sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id)dst destinationOffset:(NSUInteger)off
    destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi
{
	if (blit_ok(self, src, [UMMetalTexture class], "copy source is not a UMMetal texture") &&
	    blit_ok(self, dst, [UMMetalBuffer class], "copy destination is not a UMMetal buffer")) {
		copy_tex_buf(self, 1, src, slice, level, origin, size, dst, off, bpr, bpi);
	}
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
    sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id)dst destinationOffset:(NSUInteger)off
    destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi options:(NSUInteger)options
{
	if (options) {
		UM_WARN_ONCE("blit options %#lx ignored", (unsigned long)options);
	}
	[self copyFromTexture:src sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size toBuffer:dst
	    destinationOffset:off destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
}
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)off sourceBytesPerRow:(NSUInteger)bpr
    sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)size toTexture:(id)dst
    destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
{
	if (blit_ok(self, src, [UMMetalBuffer class], "copy source is not a UMMetal buffer") &&
	    blit_ok(self, dst, [UMMetalTexture class], "copy destination is not a UMMetal texture")) {
		copy_tex_buf(self, 0, dst, slice, level, origin, size, src, off, bpr, bpi);
	}
}
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)off sourceBytesPerRow:(NSUInteger)bpr
    sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)size toTexture:(id)dst
    destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
    options:(NSUInteger)options
{
	if (options) {
		UM_WARN_ONCE("blit options %#lx ignored", (unsigned long)options);
	}
	[self copyFromBuffer:src sourceOffset:off sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:size
	    toTexture:dst destinationSlice:slice destinationLevel:level destinationOrigin:origin];
}
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so toBuffer:(id)dst destinationOffset:(NSUInteger)dof
    size:(NSUInteger)n
{
	if (!blit_ok(self, src, [UMMetalBuffer class], "copy source is not a UMMetal buffer") ||
	    !blit_ok(self, dst, [UMMetalBuffer class], "copy destination is not a UMMetal buffer")) {
		return;
	}
	UMMetalBuffer *s = src, *d = dst;
	if (!n || !fits(so, n, s->_length) || !fits(dof, n, d->_length)) {
		cb_drop(_cb, "buffer copy outside a buffer");
		return;
	}
	copy_buf(_cb, s, so, d, dof, n);
}
- (void)fillBuffer:(id)dst range:(NSRange)range value:(uint8_t)value
{
	if (!blit_ok(self, dst, [UMMetalBuffer class], "fill target is not a UMMetal buffer")) {
		return;
	}
	UMMetalBuffer *b = dst;
	uint64_t off = range.location, n = range.length;
	if (!n || !fits(off, n, b->_length)) {
		cb_drop(_cb, "fill outside the buffer");
		return;
	}
	/* the GPU fill works on 4-byte words: unaligned head/tail bytes are copied from the pattern buffer */
	uint64_t head = (4 - (off & 3)) & 3;
	if (head > n) {
		head = n;
	}
	uint64_t mid = (n - head) & ~3ull, tail = n - head - mid;
	UMMetalBuffer *pat = (head || tail) ? pattern_buffer(_cb) : nil;
	if ((head || tail) && !pat) {
		cb_drop(_cb, "unaligned fill: no pattern buffer");
		return;
	}
	if (head) {
		copy_buf(_cb, pat, 4u * value, b, off, head);
	}
	if (mid) {
		struct umtl_fill_buffer f = { { UMTL_OP_FILL_BUFFER, 0, sizeof(f) }, b->_handle, value, { 0, 0, 0 },
			off + head, mid };
		cb_rec(_cb, &f, sizeof(f));
		cb_use_w(_cb, b);
	}
	if (tail) {
		copy_buf(_cb, pat, 4u * value, b, off + head + mid, tail);
	}
}
- (void)synchronizeResource:(id)res
{
	if (_ended || _cb->_state >= 2) {
		return;
	}
	uint32_t h = 0;
	if (um_is(res, [UMMetalTexture class])) {
		UMMetalTexture *t = res;
		h = t->_linear && t->_storage == UMTL_STORAGE_MANAGED ? t->_handle : 0;
	} else if (um_is(res, [UMMetalBuffer class])) {
		UMMetalBuffer *b = res;
		h = b->_storage == UMTL_STORAGE_MANAGED ? b->_handle : 0;
	}
	if (!h) {
		return;   /* shared memory, or a host-side texture read through staging: nothing to do */
	}
	struct umtl_destroy s = { { UMTL_OP_SYNC_RESOURCE, 0, sizeof(s) }, h, 0 };
	cb_rec(_cb, &s, sizeof(s));
	cb_use(_cb, res);
}
- (void)synchronizeTexture:(id)tex slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)slice;
	(void)level;
	[self synchronizeResource:tex];
}
- (void)optimizeContentsForGPUAccess:(id)tex { (void)tex; }
- (void)optimizeContentsForCPUAccess:(id)tex { (void)tex; }
- (void)generateMipmapsForTexture:(id)tex
{
	(void)tex;
	cb_drop(_cb, "generateMipmapsForTexture: not implemented yet (planned, M3)");
}
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so
    sourceSize:(MTLSize)size toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
    destinationOrigin:(MTLOrigin)dorg
{
	(void)src; (void)ss; (void)sl; (void)so; (void)size; (void)dst; (void)ds; (void)dl; (void)dorg;
	cb_drop(_cb, "texture-to-texture copy not implemented yet (planned, M3)");
}
- (void)copyFromTexture:(id)src toTexture:(id)dst
{
	(void)src; (void)dst;
	cb_drop(_cb, "texture-to-texture copy not implemented yet (planned, M3)");
}
@end

/* ------------------------------------------------------------------ heaps
   MTLHeap without placement (planned): each resource is an ordinary resource of the device, counted against the
   heap's size so maxAvailableSizeWithAlignment: and usedSize answer what Metal's would. makeAliasable keeps the
   memory (no aliasing). MPS and CoreImage make heaps for their temporary images (boot57). */
@protocol UMHeapDescAPI
- (NSUInteger)size;
- (NSUInteger)storageMode;
- (NSUInteger)cpuCacheMode;
- (NSUInteger)hazardTrackingMode;
- (NSUInteger)type;
@end

@interface UMMetalHeap : NSObject {
@public
	id _dev;
	NSUInteger _size, _used, _storage, _cache, _hazard, _type;
	CFStringRef _label;
}
@end

static uint64_t
heap_texture_bytes(id desc)
{
	id<UMTexDescAPI> d = desc;
	const struct um_fmt *f = um_fmt([d pixelFormat]);
	uint64_t w = [d width], h = [d height] ? [d height] : 1, z = [d depth] ? [d depth] : 1;
	uint64_t a = [d arrayLength] ? [d arrayLength] : 1, m = [d mipmapLevelCount] ? [d mipmapLevelCount] : 1;
	uint64_t px = (uint64_t)(f ? f->bytes : 4), sum = 0;
	if ([d textureType] == 5 || [d textureType] == 6) {
		a *= 6;                    /* cube faces */
	}
	for (uint64_t l = 0; l < m && l < 16; l++) {
		uint64_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1, lz = z >> l ? z >> l : 1;
		sum += ((lw * px + 255) & ~255ull) * lh * lz;
	}
	return ((sum * a) + 65535) & ~65535ull;
}

@implementation UMMetalHeap
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }
+ (void)load
{
	static const char *const pn[2] = { "MTLHeap", "?MTLHeapSPI" };
	um_adopt(self, pn, 2);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[2] = { "MTLHeapSPI", "MTLHeap" };
	return um_resolve_stub(self, sel, pn, 2) != 0;
}
- (id)device { return _dev; }
- (id)label { return (id)_label; }
- (void)setLabel:(id)label { um_set_label(&_label, label); }
- (NSUInteger)storageMode { return _storage; }
- (NSUInteger)cpuCacheMode { return _cache; }
- (NSUInteger)hazardTrackingMode { return _hazard; }
- (NSUInteger)resourceOptions { return (_storage << 4) | _cache | (_hazard << 8); }
- (NSUInteger)type { return _type; }
- (NSUInteger)size { return _size; }
- (NSUInteger)usedSize { return _used; }
- (NSUInteger)currentAllocatedSize { return _size; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)align
{
	(void)align;
	return _used < _size ? _size - _used : 0;
}
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
- (id)umAdopt:(id)res bytes:(uint64_t)n
{
	if (!res) {
		return nil;
	}
	((UMMetalResource *)res)->_heap = self;
	__atomic_fetch_add(&_used, (NSUInteger)n, __ATOMIC_RELAXED);
	return res;
}
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
	uint64_t n = ((uint64_t)length + 65535) & ~65535ull;
	if (_used + n > _size) {
		return nil;                /* Metal: nil when the heap has no room */
	}
	NSUInteger o = (options & ~(NSUInteger)0xf0) | (_storage << 4);
	return [self umAdopt:um_new_buffer(_dev, length, o, NULL) bytes:n];
}
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(NSUInteger)offset
{
	(void)offset;                  /* placement heaps: planned */
	return [self newBufferWithLength:length options:options];
}
- (id)newTextureWithDescriptor:(id)desc
{
	uint64_t n = heap_texture_bytes(desc);
	if (_used + n > _size) {
		return nil;
	}
	((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setStorageMode:"), _storage);
	return [self umAdopt:um_new_texture(_dev, desc) bytes:n];
}
- (id)newTextureWithDescriptor:(id)desc offset:(NSUInteger)offset
{
	(void)offset;
	return [self newTextureWithDescriptor:desc];
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-missing-super-calls"
- (void)dealloc
{
	if (_label) {
		CFRelease(_label);
	}
	[_dev release];
	[super dealloc];
}
#pragma clang diagnostic pop
@end

id
um_new_heap(id dev, id desc)
{
	id<UMHeapDescAPI> d = desc;
	if (!desc || ![d size]) {
		return nil;
	}
	UMMetalHeap *h = [[UMMetalHeap alloc] init];
	h->_dev = [dev retain];
	h->_size = [d size];
	h->_storage = [d storageMode];
	h->_cache = [d cpuCacheMode];
	h->_hazard = [d hazardTrackingMode];
	h->_type = [d type];
	UM_LOG("heap of %lu bytes, storage %lu, type %lu (no placement: resources are the device's)",
	    (unsigned long)h->_size, (unsigned long)h->_storage, (unsigned long)h->_type);
	return h;
}

/* MTLSizeAndAlign for heaps */
MTLSizeAndAlign
um_heap_buffer_size(NSUInteger length)
{
	return (MTLSizeAndAlign){ (length + 65535) & ~(NSUInteger)65535, 65536 };
}
MTLSizeAndAlign
um_heap_texture_size(id desc)
{
	return (MTLSizeAndAlign){ (NSUInteger)heap_texture_bytes(desc), 65536 };
}
