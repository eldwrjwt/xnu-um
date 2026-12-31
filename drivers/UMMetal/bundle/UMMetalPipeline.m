/*
 * UMMetal M3: libraries, functions and render pipeline states (drivers/UMMetal/DESIGN.md; wire/umtl.h M3 ops).
 *
 *   - MTLLibrary: the metallib bytes go to the host once (LIBRARY_CREATE names an AllocMemory range; the host copies
 *     the bytes when it executes the record, so the range is freed as soon as the ring has drained past it). A file
 *     is read straight into that range (no extra copy); dispatch_data costs one memcpy. The function list (names,
 *     stages) is parsed here, bounds checked, for -functionNames and -newFunctionWithName:.
 *   - MTLFunction: FUNCTION_CREATE (library handle + name). Retains its library.
 *   - MTLRenderPipelineState: RENDER_PSO_CREATE from the descriptor (Metal's own MTLRenderPipelineDescriptor, read
 *     through its public properties), then a synchronous wait for UMTL_RESP_PSO (the host translates AIR -> SPIR-V
 *     and builds the Vulkan pipeline, or answers why not). A refused pipeline is nil + NSError, never a slot error:
 *     everything the host decoder would treat as fatal is checked here first (umtl_decode.c pso_create).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "ummetal.h"

extern const CFStringRef MTLLibraryErrorDomain;   /* Metal.framework, public */

/* ------------------------------------------------------------------ typed views of Metal's descriptor objects */
@protocol UMCPSODescAPI
- (id)label;
- (id)computeFunction;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
@end

@protocol UMPSODescAPI
- (id)label;
- (id)vertexFunction;
- (id)fragmentFunction;
- (id)vertexDescriptor;
- (id)colorAttachments;
- (NSUInteger)depthAttachmentPixelFormat;
- (NSUInteger)stencilAttachmentPixelFormat;
- (NSUInteger)rasterSampleCount;
- (NSUInteger)sampleCount;
- (NSUInteger)inputPrimitiveTopology;
- (BOOL)isAlphaToCoverageEnabled;
- (BOOL)isAlphaToOneEnabled;
- (BOOL)isRasterizationEnabled;
@end
@protocol UMBlendDescAPI
- (NSUInteger)pixelFormat;
- (BOOL)isBlendingEnabled;
- (NSUInteger)sourceRGBBlendFactor;
- (NSUInteger)destinationRGBBlendFactor;
- (NSUInteger)rgbBlendOperation;
- (NSUInteger)sourceAlphaBlendFactor;
- (NSUInteger)destinationAlphaBlendFactor;
- (NSUInteger)alphaBlendOperation;
- (NSUInteger)writeMask;
@end
@protocol UMVtxDescAPI
- (id)layouts;
- (id)attributes;
@end
@protocol UMVtxLayoutAPI
- (NSUInteger)stride;
- (NSUInteger)stepFunction;
- (NSUInteger)stepRate;
@end
@protocol UMVtxAttrAPI
- (NSUInteger)format;
- (NSUInteger)offset;
- (NSUInteger)bufferIndex;
@end
@protocol UMIndexed2API
- (id)objectAtIndexedSubscript:(NSUInteger)i;
@end

static int
responds(id o, const char *sel)
{
	return o && class_respondsToSelector(object_getClass(o), sel_registerName(sel));
}

void
um_set_error(id *error, long code, const char *fmt, ...)
{
	char m[320];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(m, sizeof(m), fmt, ap);
	va_end(ap);
	/* A missing function is a probe callers expect to fail (CoreImage asks ci_stdlib_stitchable for each filter
	   kernel before ci_filters_stitchable; Apple's Metal returns nil silently): the first 8, then every 256th. */
	static unsigned long nnf;
	unsigned long n = code == UM_LIBERR_NOTFOUND_FN ? __atomic_add_fetch(&nnf, 1, __ATOMIC_RELAXED) : 0;
	if (!n || n <= 8) {
		syslog(LOG_NOTICE, "UMMetal: %s", m);
	} else if (n % 256 == 0) {
		syslog(LOG_NOTICE, "UMMetal: %s (function-not-found refusal %lu in this process)", m, n);
	}
	UM_LOG("%s", m);
	if (!error) {
		return;
	}
	*error = nil;
	CFStringRef d = CFStringCreateWithCString(kCFAllocatorDefault, m, kCFStringEncodingUTF8);
	if (!d) {
		return;
	}
	const void *k[1] = { kCFErrorLocalizedDescriptionKey }, *v[1] = { d };
	CFDictionaryRef ui = CFDictionaryCreate(kCFAllocatorDefault, k, v, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFErrorRef e = CFErrorCreate(kCFAllocatorDefault, MTLLibraryErrorDomain, code, ui);
	if (ui) {
		CFRelease(ui);
	}
	CFRelease(d);
	if (e) {
		*error = (id)CFAutorelease(e);
	}
}

static void
set_label(CFStringRef *slot, id label)
{
	if (label) {
		CFRetain((CFTypeRef)label);
	}
	if (*slot) {
		CFRelease(*slot);
	}
	*slot = (CFStringRef)label;
}

static int
is_kind(id o, Class k)
{
	for (Class c = o ? object_getClass(o) : NULL; c; c = class_getSuperclass(c)) {
		if (c == k) {
			return 1;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ classes */
#define UM_FN_NAME_MAX 4095u   /* bytes of a name looked up in a library: a stitched graph's may exceed UMTL_MAX_NAME */
struct um_fn {
	char *name;               /* Metal's name: lookups and -name */
	char *wire;               /* the name sent to the host if Metal's does not fit the wire (stitched graphs), else NULL */
	uint8_t type;             /* metallib TYPE tag */
	uint64_t bc;              /* OFFT: the module's offset in the bitcode section (0 if absent) */
	uint64_t abs;             /* the same from the start of the metallib (header 0x48 + bc) */
};

@interface UMMetalLibrary : NSObject {
@public
	id _dev;
	struct umtl_chan *_chan;
	uint32_t _handle;         /* 0 until the bytes went to the host (lib_upload) */
	CFStringRef _label;
	struct um_fn *_fns;
	uint32_t _nfns;
	/* lazy upload: the bytes go to the host with the library's first function, so a library nothing takes a
	   function from (MPS loads its 18-75 MB libraries whole) costs the host nothing. Source: a file (_path, slice at
	   _base, _fsize the file's size when parsed) or a dispatch_data map (_map, bytes at _src). */
	char *_path;
	uint64_t _base, _len, _fsize;
	void *_map;
	const void *_src;
	int _up;                  /* 0 not sent, 1 sent, < 0 the upload failed (-errno) */
	os_unfair_lock _lk;
	CFArrayRef _keep;         /* 0.7 stitched library: the node functions it names (their host objects live on) */
	id _refl;                 /* source library: Metal's own library of the same AIR, kept for reflection only */
}
@end
static int lib_upload(UMMetalLibrary *l);

@interface UMMetalFunction : NSObject {
@public
	UMMetalLibrary *_lib;
	uint32_t _handle;
	uint32_t _ftype;          /* MTLFunctionType */
	uint32_t _flags;          /* UMTL_FN_* as sent (0.6) */
	CFStringRef _name, _label;
	CFStringRef _as;          /* MTLFunctionDescriptor.specializedName, NULL = none (0.6) */
	id _refl;                 /* Metal's function of that name in _lib->_refl (made on first reflection query) */
}
@end

@interface UMMetalRenderPipelineState : NSObject {
@public
	id _dev;
	struct umtl_chan *_chan;
	uint32_t _handle;
	uint32_t _topo;
	CFStringRef _label;
}
@end

@interface UMMetalComputePipelineState : NSObject {
@public
	id _dev;
	struct umtl_chan *_chan;
	uint32_t _handle;
	uint32_t _max;            /* maxTotalThreadsPerThreadgroup */
	CFStringRef _label;
}
@end

/* ------------------------------------------------------------------ metallib function list */
static uint32_t
rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
rd64(const uint8_t *p)
{
	return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

static void
free_fns(struct um_fn *f, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		free(f[i].name);
		free(f[i].wire);
	}
	free(f);
}

/* The header and function list of a metallib (layout: the translator's container docs, mtlb.rs): "MTLB", file_size
   u64 @16, function list (offset u64 @24, size u64 @32); the list is u32 count, then count entries of u32 entry_size
   (counting itself) + tags (fourcc, u16 length, bytes) up to "ENDT". NAME: NUL-terminated; TYPE: u8 stage. Every
   offset is checked against the buffer. 0, or a message. */
static const char *
parse_fns(const uint8_t *b, uint64_t avail, uint64_t len, struct um_fn **out, uint32_t *nout)
{
	*out = NULL;
	*nout = 0;
	if (avail < 0x58 || avail > len || memcmp(b, "MTLB", 4)) {
		return "not a metallib (no MTLB header)";
	}
	uint64_t fsize = rd64(b + 16), off = rd64(b + 24), size = rd64(b + 32);
	if (fsize > len || fsize < 0x58) {
		return "metallib file_size does not match the data";
	}
	if (off > fsize || fsize - off < 4 || size > fsize - off - 4) {
		return "metallib function list out of bounds";
	}
	if (off + 4 + size > avail) {
		return "metallib function list beyond the bytes read";   /* the caller read too little: a bug */
	}
	uint32_t count = rd32(b + off);
	uint64_t at = off + 4, end = off + 4 + size;
	if (count > size / 8) {
		return "metallib function count out of bounds";
	}
	struct um_fn *f = calloc(count ? count : 1, sizeof(*f));
	if (!f) {
		return "out of memory";
	}
	uint32_t n = 0;
	const char *bad = NULL;
	for (uint32_t i = 0; i < count && !bad; i++) {
		if (end - at < 4) {
			bad = "metallib function entry out of bounds";
			break;
		}
		uint64_t esz = rd32(b + at);
		if (esz < 8 || esz > end - at) {
			bad = "metallib function entry size out of bounds";
			break;
		}
		uint64_t t = at + 4, eend = at + esz;
		const uint8_t *name = NULL;
		uint32_t nlen = 0;
		int type = -1, done = 0;
		uint64_t bco = 0;
		while (!done && !bad) {
			if (eend - t < 4) {
				bad = "metallib tag list not terminated";
				break;
			}
			if (!memcmp(b + t, "ENDT", 4)) {
				done = 1;
				break;
			}
			if (eend - t < 6) {
				bad = "metallib tag out of bounds";
				break;
			}
			uint32_t tl = (uint32_t)b[t + 4] | (uint32_t)b[t + 5] << 8;
			if (tl > eend - t - 6) {
				bad = "metallib tag out of bounds";
				break;
			}
			const uint8_t *v = b + t + 6;
			if (!memcmp(b + t, "NAME", 4)) {
				uint32_t k = 0;
				while (k < tl && v[k]) {
					k++;
				}
				if (k == tl || k == 0 || k > UMTL_MAX_NAME) {
					bad = "metallib function name malformed";
					break;
				}
				name = v;
				nlen = k;
			} else if (!memcmp(b + t, "TYPE", 4) && tl >= 1) {
				type = v[0];
			} else if (!memcmp(b + t, "OFFT", 4) && tl >= 24) {
				bco = rd64(v + 16);
			}
			t += 6 + tl;
		}
		if (bad) {
			break;
		}
		if (name) {
			f[n].name = malloc(nlen + 1);
			if (!f[n].name) {
				bad = "out of memory";
				break;
			}
			memcpy(f[n].name, name, nlen);
			f[n].name[nlen] = 0;
			f[n].type = (uint8_t)(type < 0 ? 0xff : type);
			f[n].bc = bco;
			f[n].abs = rd64(b + 0x48) + bco;
			n++;
		}
		at = eend;
	}
	if (bad) {
		free_fns(f, n);
		return bad;
	}
	*out = f;
	*nout = n;
	return NULL;
}

/* umtl_decode.c name_ok: printable ASCII, no space, quote or backslash, not starting with '-' */
static int
name_ok(const char *n)
{
	if (!n[0] || n[0] == '-') {
		return 0;
	}
	for (const char *p = n; *p; p++) {
		if ((unsigned char)*p <= 0x20 || (unsigned char)*p >= 0x7f || *p == '"' || *p == '\\') {
			return 0;
		}
	}
	return 1;
}

/* metallib TYPE -> MTLFunctionType (public values: Vertex 1, Fragment 2, Kernel 3, Visible 5, Intersection 6,
   Mesh 7, Object 8) */
static uint32_t
fn_type(uint8_t t)
{
	switch (t) {
	case 0: return 1;
	case 1: return 2;
	case 2: return 3;
	case 6: return 6;
	case 7: return 7;
	case 8: return 8;
	default: return 5;
	}
}

/* ------------------------------------------------------------------ library */
@implementation UMMetalLibrary
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }
+ (void)load
{
	static const char *const pn[1] = { "MTLLibrary" };
	um_adopt(self, pn, 1);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[1] = { "MTLLibrary" };
	return um_resolve_stub(self, sel, pn, 1) != 0;
}
- (id)device { return _dev; }
- (id)label { return (id)_label; }
- (void)setLabel:(id)label { set_label(&_label, label); }
- (NSInteger)type { return 0; }   /* MTLLibraryTypeExecutable */
- (id)installName { return nil; }
- (id)externFunctionNames
{
	return _refl ? ((id (*)(id, SEL))objc_msgSend)(_refl, sel_registerName("externFunctionNames")) : nil;
}
/* SPI (Core Image's CI::MetalKernel): Metal's library answers for a source library, nil otherwise as before */
- (id)reflectionForFunctionWithName:(id)name
{
	if (!_refl) {
		return nil;
	}
	um_refl_enter();
	id r = ((id (*)(id, SEL, id))objc_msgSend)(_refl, sel_registerName("reflectionForFunctionWithName:"), name);
	um_refl_leave();
	return r;
}
- (id)functionNames
{
	const void **v = calloc(_nfns ? _nfns : 1, sizeof(void *));
	if (!v) {
		return nil;
	}
	CFIndex n = 0;
	for (uint32_t i = 0; i < _nfns; i++) {
		CFStringRef s = CFStringCreateWithCString(kCFAllocatorDefault, _fns[i].name, kCFStringEncodingUTF8);
		if (s) {
			v[n++] = s;
		}
	}
	CFArrayRef a = CFArrayCreate(kCFAllocatorDefault, v, n, &kCFTypeArrayCallBacks);
	for (CFIndex i = 0; i < n; i++) {
		CFRelease(v[i]);
	}
	free(v);
	return a ? (id)CFAutorelease(a) : nil;
}
/* ---- function constants: MTLFunctionConstantValues -> struct umtl_fconst[]. Metal keeps them in
   MTLFunctionConstantValuesInternal; its -newIndexedConstantArray / -newNamedConstantArray return arrays of
   MTLIndexedConstantValue (index, dataType, data) and MTLNamedConstantValue (name, dataType, data), found by probing
   macOS 26 (umtltest fcv). -data's return type is read from the runtime (a pointer or an object with -bytes). */
static const void *
fc_bytes(id v)
{
	SEL s = sel_registerName("data");
	Method m = class_getInstanceMethod(object_getClass(v), s);
	const char *t = m ? method_getTypeEncoding(m) : NULL;
	while (t && (*t == 'r' || *t == 'n' || *t == 'N' || *t == 'o' || *t == 'O' || *t == 'R' || *t == 'V')) {
		t++;
	}
	if (!t) {
		return NULL;
	}
	if (*t == '^' || *t == '*') {
		return ((const void *(*)(id, SEL))objc_msgSend)(v, s);
	}
	if (*t == '@') {
		id d = ((id (*)(id, SEL))objc_msgSend)(v, s);
		SEL b = sel_registerName("bytes");
		return d && class_respondsToSelector(object_getClass(d), b) ? ((const void *(*)(id, SEL))objc_msgSend)(d, b) :
		    NULL;
	}
	return NULL;
}

static int
fc_ident(const char *n, size_t len)
{
	if (!len || len > UMTL_MAX_FC_NAME || (n[0] >= '0' && n[0] <= '9')) {
		return 0;
	}
	for (size_t i = 0; i < len; i++) {
		char c = n[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
			return 0;
		}
	}
	return 1;
}

/* 0, or a message. *fc malloc'ed (NULL when there are none) */
static const char *
fc_collect(id values, struct umtl_fconst **fc, uint32_t *nfc)
{
	*fc = NULL;
	*nfc = 0;
	if (!values) {
		return NULL;
	}
	struct umtl_fconst *out = calloc(UMTL_MAX_FCONST, sizeof(*out));
	if (!out) {
		return "out of memory";
	}
	uint32_t n = 0;
	const char *bad = NULL;
	for (int named = 0; named < 2 && !bad; named++) {
		SEL ms = sel_registerName(named ? "newNamedConstantArray" : "newIndexedConstantArray");
		if (!class_respondsToSelector(object_getClass(values), ms)) {
			if (!named) {
				bad = "MTLFunctionConstantValues layout not recognized (no newIndexedConstantArray)";
			}
			break;
		}
		CFArrayRef a = (CFArrayRef)((id (*)(id, SEL))objc_msgSend)(values, ms);
		CFIndex cnt = a ? CFArrayGetCount(a) : 0;
		for (CFIndex i = 0; i < cnt && !bad; i++) {
			id v = (id)CFArrayGetValueAtIndex(a, i);
			NSUInteger type = ((NSUInteger (*)(id, SEL))objc_msgSend)(v, sel_registerName("dataType"));
			uint32_t sz = umtl_fc_size((uint32_t)type);
			const void *bytes = fc_bytes(v);
			if (n == UMTL_MAX_FCONST) {
				static __thread char many[96];
				snprintf(many, sizeof(many), "too many function constants (%ld %s, at most %u)", (long)cnt,
				    named ? "named" : "indexed", UMTL_MAX_FCONST);
				bad = many;
				break;
			}
			if (!sz || !bytes) {
				bad = !sz ? "function constant data type not supported" : "function constant value unreadable";
				break;
			}
			struct umtl_fconst *f = &out[n];
			f->type = (uint8_t)type;
			memcpy(f->value, bytes, sz);
			if (named) {
				CFStringRef nm = (CFStringRef)((id (*)(id, SEL))objc_msgSend)(v, sel_registerName("name"));
				if (!nm || !CFStringGetCString(nm, f->name, sizeof(f->name), kCFStringEncodingUTF8) ||
				    !fc_ident(f->name, strlen(f->name))) {
					bad = "function constant name not representable";
					break;
				}
				f->index = UMTL_FC_NAMED;
				f->name_len = (uint8_t)strlen(f->name);
			} else {
				NSUInteger ix = ((NSUInteger (*)(id, SEL))objc_msgSend)(v, sel_registerName("index"));
				if (ix >= UMTL_FC_NAMED) {
					bad = "function constant index out of range";
					break;
				}
				f->index = (uint16_t)ix;
			}
			for (uint32_t k = 0; k < n && !bad; k++) {
				if ((f->index != UMTL_FC_NAMED && out[k].index == f->index) ||
				    (f->index == UMTL_FC_NAMED && out[k].index == UMTL_FC_NAMED && !strcmp(out[k].name, f->name))) {
					bad = "function constant given twice";
				}
			}
			n++;
		}
		if (a) {
			CFRelease(a);
		}
	}
	if (bad) {
		free(out);
		return bad;
	}
	if (!n) {
		free(out);
		out = NULL;
	}
	*fc = out;
	*nfc = n;
	return NULL;
}

static void
fc_log(const char *fn, const struct umtl_fconst *fc, uint32_t n)
{
	if (!um_verbose()) {
		return;
	}
	char line[2048];
	int l = snprintf(line, sizeof(line), "constants of %s (%u):", fn, n);
	for (uint32_t i = 0; i < n && l > 0 && (size_t)l < sizeof(line) - 64; i++) {
		uint32_t sz = umtl_fc_size(fc[i].type);
		if (fc[i].index == UMTL_FC_NAMED) {
			l += snprintf(line + l, sizeof(line) - (size_t)l, " %s", fc[i].name);
		} else {
			l += snprintf(line + l, sizeof(line) - (size_t)l, " %u", fc[i].index);
		}
		l += snprintf(line + l, sizeof(line) - (size_t)l, ":%u:0x", fc[i].type);
		for (uint32_t k = sz; k-- > 0 && l > 0 && (size_t)l < sizeof(line) - 4;) {
			l += snprintf(line + l, sizeof(line) - (size_t)l, "%02x", fc[i].value[k]);
		}
	}
	UM_LOG("%s", line);
}

- (id)umNewFunction:(id)nameObj
{
	return [self umNewFunction:nameObj constants:NULL count:0 flags:0 as:nil];
}
- (id)umNewFunction:(id)nameObj constants:(const struct umtl_fconst *)fc count:(uint32_t)nfc
{
	return [self umNewFunction:nameObj constants:fc count:nfc flags:UMTL_FN_SPECIALIZED as:nil];
}
/* 0.6: flags UMTL_FN_SPECIALIZED (made with constant values or by a descriptor) and the descriptor's specializedName
   (asObj, nil = none), which the host links the function under */
- (id)umNewFunction:(id)nameObj constants:(const struct umtl_fconst *)fc count:(uint32_t)nfc flags:(uint32_t)flags
    as:(id)asObj
{
	char name[UM_FN_NAME_MAX + 1], as[UMTL_MAX_NAME + 1];
	as[0] = 0;
	if (asObj && (!CFStringGetCString((CFStringRef)asObj, as, sizeof(as), kCFStringEncodingUTF8) || !as[0] ||
	    !name_ok(as))) {
		UM_WARN_ONCE("specializedName not representable on the wire: function refused");
		return nil;
	}
	if (!nameObj || !CFStringGetCString((CFStringRef)nameObj, name, sizeof(name), kCFStringEncodingUTF8)) {
		return nil;
	}
	const struct um_fn *fn = NULL;
	for (uint32_t i = 0; i < _nfns && !fn; i++) {
		if (strcmp(_fns[i].name, name) == 0) {
			fn = &_fns[i];
		}
	}
	if (!fn) {
		UM_LOG("newFunctionWithName: no function \"%s\" in the library", name);
		static int nlog;
		if (__atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 16) {
			const char *src = _path ? strrchr(_path, '/') : NULL;
			syslog(LOG_NOTICE, "UMMetal: no function \"%s\" in a library of %u function(s) (%s%s%s; first \"%s\")",
			    name, _nfns, _keep ? "stitched" : _path ? "file " : "data", src ? src + 1 : "", "",
			    _nfns ? _fns[0].name : "");
		}
		return nil;
	}
	const char *wn = fn->wire ? fn->wire : name;   /* the name the host knows the function by */
	if (strlen(wn) > UMTL_MAX_NAME || !name_ok(wn)) {
		UM_WARN_ONCE("function name \"%.80s\" not representable on the wire: nil", wn);
		return nil;
	}
	if (lib_upload(self)) {
		return nil;
	}
	uint32_t h = umtl_chan_handle_new(_chan);
	if (!h) {
		return nil;
	}
	uint32_t nl = (uint32_t)strlen(wn), at = (uint32_t)((sizeof(struct umtl_function_create) + nl + 7) & ~(size_t)7);
	uint32_t at2 = at + nfc * (uint32_t)sizeof(struct umtl_fconst), al = (uint32_t)strlen(as);
	uint32_t size = al ? at2 + (uint32_t)((8 + al + 7) & ~7u) : at2;
	if (strcmp(as, name) == 0) {
		al = 0;                    /* a specialized name equal to the function's own is no other name */
		size = at2;
	}
	uint8_t *rec = calloc(1, size);
	if (!rec) {
		return nil;
	}
	struct umtl_function_create *r = (struct umtl_function_create *)rec;
	r->h.op = UMTL_OP_FUNCTION_CREATE;
	r->h.size = size;
	r->handle = h;
	r->library = _handle;
	r->name_len = nl;
	r->nconst = (uint16_t)nfc;
	uint16_t rflags = (uint16_t)((flags & UMTL_FN_SPECIALIZED) | (al ? UMTL_FN_AS_NAME : 0));
	r->flags = rflags;
	memcpy(rec + sizeof(*r), wn, nl);
	if (nfc) {
		memcpy(rec + at, fc, nfc * sizeof(*fc));
	}
	if (al) {
		uint32_t asl[2] = { al, 0 };
		memcpy(rec + at2, asl, sizeof(asl));
		memcpy(rec + at2 + 8, as, al);
	}
	int prc = umtl_chan_push(_chan, rec, size);
	free(rec);
	if (prc) {
		return nil;
	}
	UMMetalFunction *f = [[UMMetalFunction alloc] init];
	f->_lib = (UMMetalLibrary *)[self retain];
	f->_handle = h;
	f->_ftype = fn_type(fn->type);
	f->_name = CFStringCreateWithCString(kCFAllocatorDefault, name, kCFStringEncodingUTF8);
	f->_flags = rflags;           /* not r->flags: rec is freed */
	f->_as = al ? CFStringCreateWithCString(kCFAllocatorDefault, as, kCFStringEncodingUTF8) : NULL;
	return f;
}
- (id)newFunctionWithName:(id)name { return [self umNewFunction:name]; }
- (id)newFunctionWithName:(id)name constantValues:(id)values error:(id *)error
{
	struct umtl_fconst *fc = NULL;
	uint32_t nfc = 0;
	const char *why = fc_collect(values, &fc, &nfc);
	if (why) {
		UM_LOG("newFunctionWithName:constantValues: %s", why);
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "function constants: %s", why);
		return nil;
	}
	char nm[UMTL_MAX_NAME + 1];
	if (nfc && name && CFStringGetCString((CFStringRef)name, nm, sizeof(nm), kCFStringEncodingUTF8)) {
		fc_log(nm, fc, nfc);
	}
	id f = [self umNewFunction:name constants:fc count:nfc];
	free(fc);
	if (!f) {
		if (!name || !CFStringGetCString((CFStringRef)name, nm, sizeof(nm), kCFStringEncodingUTF8)) {
			nm[0] = '?'; nm[1] = 0;
		}
		um_set_error(error, UM_LIBERR_NOTFOUND_FN, "function not found in the library: %s", nm);
	}
	return f;
}
- (void)newFunctionWithName:(id)name constantValues:(id)values completionHandler:(void (^)(id, id))handler
{
	id err = nil;
	id f = [self newFunctionWithName:name constantValues:values error:&err];
	if (handler) {
		handler(f, err);
	}
	if (f) {
		((void (*)(id, SEL))objc_msgSend)(f, sel_registerName("release"));
	}
}
/* MTLFunctionDescriptor: name + constantValues. specializedName only renames the result, options (CompileToBinary,
   FailOnBinaryArchiveMiss, ...) and binaryArchives concern Apple's binary archives, which this device has none of:
   the host's pipeline cache plays that part. */
- (id)newFunctionWithDescriptor:(id)desc error:(id *)error
{
	id name = responds(desc, "name") ? ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("name")) : nil;
	if (!name) {
		um_set_error(error, UM_LIBERR_NOTFOUND_FN, "function descriptor without a name");
		return nil;
	}
	id values = responds(desc, "constantValues") ?
	    ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("constantValues")) : nil;
	id as = responds(desc, "specializedName") ?
	    ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("specializedName")) : nil;
	struct umtl_fconst *fc = NULL;
	uint32_t nfc = 0;
	if (values) {
		const char *why = fc_collect(values, &fc, &nfc);
		if (why) {
			UM_LOG("newFunctionWithDescriptor: %s", why);
			um_set_error(error, UM_LIBERR_UNSUPPORTED, "function constants: %s", why);
			return nil;
		}
	}
	id f = [self umNewFunction:name constants:fc count:nfc flags:UMTL_FN_SPECIALIZED as:as];
	free(fc);
	if (!f) {
		char nm[UMTL_MAX_NAME + 1];
		if (!CFStringGetCString((CFStringRef)name, nm, sizeof(nm), kCFStringEncodingUTF8)) {
			nm[0] = '?'; nm[1] = 0;
		}
		um_set_error(error, UM_LIBERR_NOTFOUND_FN, "function not found in the library: %s", nm);
	}
	return f;
}
- (void)newFunctionWithDescriptor:(id)desc completionHandler:(void (^)(id, id))handler
{
	id err = nil;
	id f = [self newFunctionWithDescriptor:desc error:&err];
	if (handler) {
		handler(f, err);
	}
	if (f) {
		((void (*)(id, SEL))objc_msgSend)(f, sel_registerName("release"));
	}
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-missing-super-calls"
- (void)dealloc
{
	if (_handle) {
		umtl_chan_handle_destroy(_chan, _handle);   /* only a library whose bytes the host has */
	}
	free_fns(_fns, _nfns);
	free(_path);
	if (_map) {
		dispatch_release(_map);
	}
	if (_keep) {
		CFRelease(_keep);
	}
	if (_refl) {
		[_refl release];
	}
	if (_label) {
		CFRelease(_label);
	}
	[_dev release];
	[super dealloc];
}
#pragma clang diagnostic pop
@end

/* The library's bytes to the host, once (the first function of the library calls it; any thread). 0 or -errno; a
   failed upload stays failed. The source is dropped once the host has its copy. */
static int
lib_upload(UMMetalLibrary *l)
{
	os_unfair_lock_lock(&l->_lk);
	if (l->_up) {
		int up = l->_up;
		os_unfair_lock_unlock(&l->_lk);
		return up > 0 ? 0 : up;
	}
	struct umtl_chan *c = l->_chan;
	struct umtl_alloc a;
	int rc = umtl_chan_mem_alloc(c, l->_len, 64, &a) ? -12 : 0, have = !rc;
	if (!rc && l->_path) {
		int fd = open(l->_path, O_RDONLY | O_CLOEXEC);
		uint64_t got = 0;
		if (fd >= 0 && (uint64_t)lseek(fd, 0, SEEK_END) == l->_fsize) {   /* the file parsed, not a newer one */
			while (got < l->_len) {
				ssize_t r = pread(fd, (uint8_t *)a.va + got, (size_t)(l->_len - got), (off_t)(l->_base + got));
				if (r <= 0) {
					break;
				}
				got += (uint64_t)r;
			}
		}
		if (fd >= 0) {
			close(fd);
		}
		if (got != l->_len) {
			rc = -5;
		}
	} else if (!rc) {
		memcpy(a.va, l->_src, l->_len);
		umtl_chan_count_cpu_copy(c, l->_len);
	}
	uint32_t h = rc ? 0 : umtl_chan_handle_new(c);
	if (!rc && !h) {
		rc = -12;
	}
	if (!rc) {
		struct umtl_library_create r = { { UMTL_OP_LIBRARY_CREATE, 0, sizeof(r) }, h, a.mem, a.off, l->_len };
		rc = umtl_chan_push(c, &r, sizeof(r));
		/* the host copies the bytes when it runs the record: free the range once the ring drained past it (if
		   the slot died, the slot close releases it) */
		if (!rc) {
			rc = umtl_chan_sync(c);
		}
		if (rc) {
			umtl_chan_handle_destroy(c, h);    /* the slot is dead: nothing reaches the host any more */
			h = 0;
		}
	}
	if (have) {
		umtl_chan_mem_free(c, &a);
	}
	l->_handle = h;
	l->_up = rc ? (rc < 0 ? rc : -rc) : 1;
	if (!rc) {
		UM_LOG("library %#x: %llu bytes sent with its first function, %u functions", h,
		    (unsigned long long)l->_len, l->_nfns);
		free(l->_path);
		l->_path = NULL;
		if (l->_map) {
			dispatch_release(l->_map);
			l->_map = NULL;
		}
		l->_src = NULL;
	} else {
		syslog(LOG_NOTICE, "UMMetal: library upload failed (%d): its functions are nil", rc);
	}
	os_unfair_lock_unlock(&l->_lk);
	return rc;
}

/* A library object over parsed bytes; the bytes go to the host with its first function (lib_upload). Consumes
   path (malloc'd) or map. */
static id
library_new(id dev, struct umtl_chan *c, struct um_fn *fns, uint32_t nfns, char *path, uint64_t base, uint64_t len,
    uint64_t fsize, void *map, const void *src)
{
	UMMetalLibrary *l = [[UMMetalLibrary alloc] init];
	l->_dev = [dev retain];
	l->_chan = c;
	l->_fns = fns;
	l->_nfns = nfns;
	l->_path = path;
	l->_base = base;
	l->_len = len;
	l->_fsize = fsize;
	l->_map = map;
	l->_src = src;
	l->_lk = OS_UNFAIR_LOCK_INIT;
	UM_LOG("library: %llu bytes, %u functions (sent with its first function)", (unsigned long long)len, nfns);
	return l;
}

/* Universal ("fat") metallibs: QuartzCore's default.metallib is a fat file of 19 slices, slice 0 an AIR64 MTLB
   library (cputype 0x01000017, read from that file), the others GPU-specific Mach-O binaries. Metal loads the slice
   for its device; ours translates AIR, so it takes the AIR64 MTLB slice. off, len: the slice; 0 if not fat,
   -1 if fat without an AIR slice or malformed. hdr: the first hlen bytes. */
#define UM_CPU_TYPE_AIR64 0x01000017u
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static int
fat_slice(const uint8_t *hdr, size_t hlen, uint64_t total, int (*peek)(void *, uint64_t, uint8_t[4]), void *ctx,
    uint64_t *off, uint64_t *len)
{
	if (hlen < 8) {
		return 0;
	}
	uint32_t magic = be32(hdr), n = be32(hdr + 4);
	if (magic != 0xcafebabeu && magic != 0xcafebabfu) {
		return 0;
	}
	size_t es = magic == 0xcafebabfu ? 32 : 20;
	if (n == 0 || n > 64 || 8 + n * es > hlen) {
		return -1;
	}
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t *e = hdr + 8 + i * es;
		uint64_t o = es == 32 ? be64(e + 8) : be32(e + 8), l = es == 32 ? be64(e + 16) : be32(e + 12);
		uint8_t m[4];
		if (be32(e) != UM_CPU_TYPE_AIR64 || o >= total || l < 0x58 || l > total - o || peek(ctx, o, m) ||
		    memcmp(m, "MTLB", 4)) {
			continue;
		}
		*off = o;
		*len = l;
		return 1;
	}
	return -1;
}

static int
peek_fd(void *ctx, uint64_t off, uint8_t m[4])
{
	return pread(*(int *)ctx, m, 4, (off_t)off) == 4 ? 0 : -1;
}

static int
peek_mem(void *ctx, uint64_t off, uint8_t m[4])
{
	memcpy(m, (const uint8_t *)ctx + off, 4);   /* fat_slice checked off < total */
	return 0;
}

id
um_new_library_file(id dev, const char *path, id *error)
{
	struct umtl_chan *c = um_device_chan(dev);
	if (!c) {
		um_set_error(error, UM_LIBERR_INTERNAL, "no GPU slot");
		return nil;
	}
	int fd = path ? open(path, O_RDONLY | O_CLOEXEC) : -1;
	if (fd < 0) {
		um_set_error(error, UM_LIBERR_FILE_NOT_FOUND, "cannot open the library file");
		return nil;
	}
	off_t len = lseek(fd, 0, SEEK_END), base = 0, fsize = len;
	uint8_t hdr[8 + 64 * 32];
	ssize_t hl = len > 0 ? pread(fd, hdr, sizeof(hdr), 0) : -1;
	uint64_t so = 0, sl = 0;
	int fat = hl > 0 ? fat_slice(hdr, (size_t)hl, (uint64_t)len, peek_fd, &fd, &so, &sl) : 0;
	if (fat < 0) {
		close(fd);
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "universal library without an AIR64 slice");
		return nil;
	}
	if (fat) {
		UM_LOG("library file: universal, AIR64 slice at %llu, %llu of %lld bytes", (unsigned long long)so,
		    (unsigned long long)sl, (long long)len);
		base = (off_t)so;
		len = (off_t)sl;
	}
	if (len <= 0 || (uint64_t)len > UMTL_MAX_LIBRARY) {
		close(fd);
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "library file size %lld not supported", (long long)len);
		return nil;
	}
	/* only the header and the function list now (parse_fns reads no further); the whole slice later, with the
	   first function (lib_upload) */
	uint8_t h0[0x58];
	uint64_t need = 0;
	if (len >= (off_t)sizeof(h0) && pread(fd, h0, sizeof(h0), base) == (ssize_t)sizeof(h0)) {
		uint64_t off = rd64(h0 + 24), size = rd64(h0 + 32);
		need = off < (uint64_t)len && size < (uint64_t)len - off && (uint64_t)len - off - size >= 4 ? off + 4 + size :
		    sizeof(h0);
	}
	uint8_t *pre = need ? malloc(need) : NULL;
	uint64_t got = 0;
	while (pre && got < need) {
		ssize_t r = pread(fd, pre + got, (size_t)(need - got), base + (off_t)got);
		if (r <= 0) {
			break;
		}
		got += (uint64_t)r;
	}
	close(fd);
	if (!pre || got != need) {
		free(pre);
		um_set_error(error, UM_LIBERR_INTERNAL, "cannot read the library file");
		return nil;
	}
	struct um_fn *fns;
	uint32_t nfns;
	const char *why = parse_fns(pre, need, (uint64_t)len, &fns, &nfns);
	free(pre);
	if (why) {
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "%s", why);
		return nil;
	}
	size_t pl = strlen(path);
	char *pc = malloc(pl + 1);
	if (!pc) {
		free_fns(fns, nfns);
		um_set_error(error, UM_LIBERR_INTERNAL, "out of memory");
		return nil;
	}
	memcpy(pc, path, pl + 1);
	return library_new(dev, c, fns, nfns, pc, (uint64_t)base, (uint64_t)len, (uint64_t)fsize, NULL, NULL);
}

id
um_new_library_data(id dev, dispatch_data_t data, id *error)
{
	struct umtl_chan *c = um_device_chan(dev);
	if (!c || !data) {
		um_set_error(error, UM_LIBERR_INTERNAL, c ? "no data" : "no GPU slot");
		return nil;
	}
	const void *p = NULL;
	size_t len = 0;
	dispatch_data_t map = dispatch_data_create_map(data, &p, &len);
	uint64_t so = 0, sl = 0;
	int fat = map && len ? fat_slice(p, len < 8 + 64 * 32 ? len : 8 + 64 * 32, len, peek_mem, (void *)p, &so, &sl) : 0;
	if (fat < 0) {
		dispatch_release(map);
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "universal library without an AIR64 slice");
		return nil;
	}
	if (fat) {
		p = (const uint8_t *)p + so;
		len = (size_t)sl;
	}
	if (!map || !len || len > UMTL_MAX_LIBRARY) {
		if (map) {
			dispatch_release(map);
		}
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "library data size %zu not supported", len);
		return nil;
	}
	struct um_fn *fns;
	uint32_t nfns;
	const char *why = parse_fns(p, len, len, &fns, &nfns);
	if (why) {
		dispatch_release(map);
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "%s", why);
		return nil;
	}
	return library_new(dev, c, fns, nfns, NULL, 0, len, 0, map, p);   /* the map keeps p until the upload */
}

/* ------------------------------------------------------------------ stitched library (0.7) */
/* newLibraryWithStitchedDescriptor: one STITCHED_LIBRARY_CREATE (wire/umtl.h) from the descriptor's public objects
   and Metal's kernel-stitching SPI classes, read by class name and selector (MTLFunctionStitchingInputBufferAddress
   bindIndex/byteOffset/dereference, MTLFunctionStitchingEarlyReturnNode condition, MTLFunctionStitchingFunctionNodeSPI
   isEarlyReturn, the Builtin* and Attribute* classes). The host builds the graphs' functions when a pipeline first
   uses one. The first 32 graphs of a process are logged as sent. */
static id
sl_call(id o, const char *sel)
{
	return o && responds(o, sel) ? ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)) : nil;
}
static NSUInteger
sl_uint(id o, const char *sel)
{
	return o && responds(o, sel) ? ((NSUInteger (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)) : 0;
}
static CFIndex
sl_count(id a)
{
	return a ? CFArrayGetCount((CFArrayRef)a) : 0;
}
static CFIndex
sl_find(id arr, id o)
{
	for (CFIndex k = 0; o && k < sl_count(arr); k++) {
		if ((id)CFArrayGetValueAtIndex((CFArrayRef)arr, k) == o) {
			return k;
		}
	}
	return -1;
}

struct sl_buf {
	uint8_t *b;
	uint32_t len;
	int full;
};
static void *
sl_put(struct sl_buf *w, uint32_t n)
{
	uint32_t at = w->len, pad = (n + 7u) & ~7u;
	if (w->full || pad > UMTL_MAX_RECORD - at) {
		w->full = 1;
		return NULL;
	}
	memset(w->b + at, 0, pad);
	w->len = at + pad;
	return w->b + at;
}

/* The wire name of a graph whose functionName does not fit the wire (over UMTL_MAX_NAME bytes, or bytes name_ok
   refuses: Core Image's run to 335): "_um_stitched_" and the 64-bit FNV-1a hash of Metal's name in hex. The library
   keeps Metal's name for lookups and -name; the host uses a graph's name only as the entry point of the module it
   makes for the graph (linked functions of stitched libraries are refused there), so no other code sees the alias. */
static char *
sl_strdup(const char *s)
{
	size_t l = strlen(s);
	char *d = malloc(l + 1);
	if (d) {
		memcpy(d, s, l + 1);
	}
	return d;
}

static void
sl_wire_name(const char *full, char *wire, size_t cap)
{
	uint64_t h = 0xcbf29ce484222325ull;
	for (const unsigned char *p = (const unsigned char *)full; *p; p++) {
		h = (h ^ *p) * 0x100000001b3ull;
	}
	snprintf(wire, cap, "_um_stitched_%016llx", (unsigned long long)h);
}

/* One graph into w; NULL, or why it cannot be sent. *kernel: the graph is a kernel. name (ncap > UMTL_MAX_NAME): the
   name sent; *full: Metal's name if it differs from name (malloc'd; the caller frees it, whatever this returns). */
static const char *
sl_graph(struct sl_buf *w, id g, id fns, int *kernel, char *name, size_t ncap, char **full, int log)
{
	static __thread char why[200];
	id nodes = sl_call(g, "nodes"), out = sl_call(g, "outputNode"), fname = sl_call(g, "functionName");
	CFIndex nn = sl_count(nodes);
	int extra = out && sl_find(nodes, out) < 0;   /* an output node outside nodes: sent as one more node */
	CFIndex nt = nn + extra;
	*full = NULL;
	if (!fname) {
		return "a graph without a functionName";
	}
	char *f8 = malloc(UM_FN_NAME_MAX + 1);
	if (!f8) {
		return "out of memory";
	}
	if (!CFStringGetCString((CFStringRef)fname, f8, UM_FN_NAME_MAX + 1, kCFStringEncodingUTF8) || !f8[0]) {
		free(f8);
		snprintf(why, sizeof(why), "a graph's functionName is empty or over %u bytes (%ld UTF-16 units)",
		    UM_FN_NAME_MAX, (long)CFStringGetLength((CFStringRef)fname));
		return why;
	}
	size_t fl = strlen(f8);
	if (fl <= UMTL_MAX_NAME && fl < ncap && name_ok(f8)) {
		memcpy(name, f8, fl + 1);
		free(f8);
	} else {
		sl_wire_name(f8, name, ncap);
		*full = f8;
		if (log) {
			syslog(LOG_NOTICE, "UMMetal: stitched graph \"%.48s...\" (%zu bytes) goes to the host as %s", f8, fl, name);
		}
	}
	if (nt < 1 || nt > (CFIndex)UMTL_MAX_STITCH_NODES) {
		return "a graph without nodes or with more than 256";
	}
	uint32_t at = w->len;
	struct umtl_stitch_graph *gh = sl_put(w, sizeof(*gh));
	uint32_t nl = (uint32_t)strlen(name);
	char *nm = sl_put(w, nl);
	struct umtl_stitch_node *nd = sl_put(w, (uint32_t)(nt * (CFIndex)sizeof(*nd)));
	if (!gh || !nm || !nd) {
		return "stitched library record too large";
	}
	memcpy(nm, name, nl);
	uint16_t flags = 0, narg = 0, ndep = 0;
	CFIndex attrs = sl_count(sl_call(g, "attributes"));
	for (CFIndex i = 0; i < attrs; i++) {
		const char *cn = object_getClassName((id)CFArrayGetValueAtIndex((CFArrayRef)sl_call(g, "attributes"), i));
		if (!strcmp(cn, "MTLFunctionStitchingAttributeKernel")) {
			flags |= UMTL_STITCH_KERNEL;
		} else if (!strcmp(cn, "MTLFunctionStitchingAttributeAlwaysInline")) {
			flags |= UMTL_STITCH_INLINE;
		} else {
			snprintf(why, sizeof(why), "graph %s: attribute %s not understood", name, cn);
			return why;
		}
	}
	char line[1400];
	int ll = log ? snprintf(line, sizeof(line), "stitch %s:", name) : 0;
	/* nodes and their arguments (args after all nodes: two passes over the node list) */
	struct umtl_stitch_arg args[4 * UMTL_MAX_STITCH_NODES];
	uint16_t deps[4 * UMTL_MAX_STITCH_NODES];
	for (CFIndex i = 0; i < nt; i++) {
		id n = i < nn ? (id)CFArrayGetValueAtIndex((CFArrayRef)nodes, i) : out;
		const char *cn = object_getClassName(n);
		int early = !strcmp(cn, "MTLFunctionStitchingEarlyReturnNode");
		int spi_early = !early && responds(n, "isEarlyReturn") &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(n, sel_registerName("isEarlyReturn"));
		nd[i].kind = early ? UMTL_SNODE_EARLY_RETURN : spi_early ? UMTL_SNODE_CALL_EARLY_RETURN : UMTL_SNODE_CALL;
		nd[i].fn = UMTL_STITCH_NONE;
		nd[i].arg0 = narg;
		nd[i].dep0 = ndep;
		char fnm[UMTL_MAX_NAME + 1] = "";
		if (!early) {
			id nname = sl_call(n, "name");
			if (!nname || !CFStringGetCString((CFStringRef)nname, fnm, sizeof(fnm), kCFStringEncodingUTF8)) {
				snprintf(why, sizeof(why), "graph %s: node %ld (%s) without a function name", name, (long)i, cn);
				return why;
			}
			for (CFIndex k = 0; k < sl_count(fns) && nd[i].fn == UMTL_STITCH_NONE; k++) {
				UMMetalFunction *f = (UMMetalFunction *)CFArrayGetValueAtIndex((CFArrayRef)fns, k);
				char a[UMTL_MAX_NAME + 1];
				CFStringRef fnn = f->_as ? f->_as : f->_name;
				if (fnn && CFStringGetCString(fnn, a, sizeof(a), kCFStringEncodingUTF8) && !strcmp(a, fnm)) {
					nd[i].fn = (uint16_t)k;
				}
			}
			if (nd[i].fn == UMTL_STITCH_NONE) {
				snprintf(why, sizeof(why), "graph %s: node function %s is not in the descriptor's functions", name,
				    fnm);
				return why;
			}
		}
		if (log && ll > 0 && (size_t)ll < sizeof(line) - 160) {
			ll += snprintf(line + ll, sizeof(line) - (size_t)ll, " n%ld=%s%s(", (long)i,
			    early ? "return-if" : fnm, spi_early ? "[return-if]" : "");
		}
		id al = early ? nil : sl_call(n, "arguments");
		id cond = early ? sl_call(n, "condition") : nil;
		CFIndex na = early ? 1 : sl_count(al);
		if (na > 255 || narg + na > (CFIndex)(4 * UMTL_MAX_STITCH_NODES)) {
			snprintf(why, sizeof(why), "graph %s: too many arguments", name);
			return why;
		}
		for (CFIndex a = 0; a < na; a++) {
			id x = early ? cond : (id)CFArrayGetValueAtIndex((CFArrayRef)al, a);
			struct umtl_stitch_arg *e = &args[narg++];
			memset(e, 0, sizeof(*e));
			const char *xc = x ? object_getClassName(x) : "nil";
			CFIndex j = sl_find(nodes, x);
			if (j < 0 && x && x == out) {
				j = nn;
			}
			if (j >= 0) {
				e->kind = UMTL_SARG_NODE;
				e->node = (uint16_t)j;
			} else if (!strcmp(xc, "MTLFunctionStitchingInputNode")) {
				e->kind = UMTL_SARG_INPUT;
				e->index = (uint32_t)sl_uint(x, "argumentIndex");
			} else if (!strcmp(xc, "MTLFunctionStitchingInputBuffer")) {
				e->kind = UMTL_SARG_BUFFER;
				e->index = (uint32_t)sl_uint(x, "bindIndex");
			} else if (!strcmp(xc, "MTLFunctionStitchingInputBufferAddress")) {
				e->kind = UMTL_SARG_BUFFER_ADDRESS;
				e->index = (uint32_t)sl_uint(x, "bindIndex");
				e->offset = sl_uint(x, "byteOffset");
				e->flags = responds(x, "dereference") &&
				    ((BOOL (*)(id, SEL))objc_msgSend)(x, sel_registerName("dereference")) ? UMTL_SARG_DEREF : 0;
			} else if (!strcmp(xc, "MTLFunctionStitchingInputTexture")) {
				e->kind = UMTL_SARG_TEXTURE;
				e->index = (uint32_t)sl_uint(x, "bindIndex");
			} else if (!strcmp(xc, "MTLFunctionStitchingInputSampler")) {
				e->kind = UMTL_SARG_SAMPLER;
				e->index = (uint32_t)sl_uint(x, "bindIndex");
			} else if (!strcmp(xc, "MTLFunctionStitchingInputImageblock")) {
				e->kind = UMTL_SARG_IMAGEBLOCK;
				e->index = (uint32_t)sl_uint(x, "bindIndex");
			} else if (!strcmp(xc, "MTLFunctionStitchingBuiltinThreadPositionInGrid")) {
				e->kind = UMTL_SARG_THREAD_POSITION_IN_GRID;
				flags |= UMTL_STITCH_KERNEL;
			} else if (!strcmp(xc, "MTLFunctionStitchingBuiltinThreadPositionInThreadgroup")) {
				e->kind = UMTL_SARG_THREAD_POSITION_IN_THREADGROUP;
				flags |= UMTL_STITCH_KERNEL;
			} else {
				snprintf(why, sizeof(why), "graph %s: node %ld argument %ld is a %s", name, (long)i, (long)a, xc);
				return why;
			}
			if (log && ll > 0 && (size_t)ll < sizeof(line) - 60) {
				static const char *const kn[] = { "?", "n", "in", "buf", "addr", "tex", "smp", "ib", "tpig", "tptg" };
				ll += snprintf(line + ll, sizeof(line) - (size_t)ll, "%s%s", a ? "," : "", kn[e->kind]);
				if (e->kind == UMTL_SARG_NODE) {
					ll += snprintf(line + ll, sizeof(line) - (size_t)ll, "%u", e->node);
				} else if (e->kind == UMTL_SARG_BUFFER_ADDRESS) {
					ll += snprintf(line + ll, sizeof(line) - (size_t)ll, "%u+%llu%s", e->index,
					    (unsigned long long)e->offset, e->flags ? "*" : "");
				} else if (e->kind >= UMTL_SARG_INPUT && e->kind <= UMTL_SARG_IMAGEBLOCK) {
					ll += snprintf(line + ll, sizeof(line) - (size_t)ll, "%u", e->index);
				}
			}
		}
		nd[i].nargs = (uint8_t)na;
		id dl = sl_call(n, "controlDependencies");
		for (CFIndex d = 0; d < sl_count(dl); d++) {
			CFIndex j = sl_find(nodes, (id)CFArrayGetValueAtIndex((CFArrayRef)dl, d));
			if (j < 0 || ndep >= 4 * UMTL_MAX_STITCH_NODES) {
				snprintf(why, sizeof(why), "graph %s: a control dependency of node %ld is no node", name, (long)i);
				return why;
			}
			deps[ndep++] = (uint16_t)j;
		}
		nd[i].ndeps = (uint16_t)(ndep - nd[i].dep0);
		if (log && ll > 0 && (size_t)ll < sizeof(line) - 40) {
			ll += snprintf(line + ll, sizeof(line) - (size_t)ll, ")");
			for (uint16_t d = nd[i].dep0; d < ndep; d++) {
				ll += snprintf(line + ll, sizeof(line) - (size_t)ll, "%sn%u", d == nd[i].dep0 ? "<" : ",", deps[d]);
			}
		}
	}
	void *ap = sl_put(w, (uint32_t)narg * (uint32_t)sizeof(args[0]));
	void *dp = sl_put(w, (uint32_t)ndep * 2u);
	if ((narg && !ap) || (ndep && !dp) || w->full) {
		return "stitched library record too large";
	}
	memcpy(ap, args, (size_t)narg * sizeof(args[0]));
	if (ndep) {
		memcpy(dp, deps, (size_t)ndep * 2u);
	}
	gh = (struct umtl_stitch_graph *)(w->b + at);   /* w->b does not move: one buffer of UMTL_MAX_RECORD */
	gh->size = w->len - at;
	gh->nnode = (uint16_t)nt;
	gh->narg = narg;
	gh->ndep = ndep;
	gh->output = out ? (uint16_t)(extra ? nn : sl_find(nodes, out)) : UMTL_STITCH_NONE;
	gh->flags = flags;
	gh->name_len = (uint16_t)nl;
	*kernel = (flags & UMTL_STITCH_KERNEL) != 0;
	if (log && ll > 0) {
		snprintf(line + ll, sizeof(line) - (size_t)ll, " out=n%d%s", gh->output == UMTL_STITCH_NONE ? -1 :
		    (int)gh->output, *kernel ? " kernel" : " visible");
		syslog(LOG_NOTICE, "UMMetal: %s", line);
	}
	return NULL;
}
/* Sending is on by default (wire 0.7 host, scratch/metal/hbuild/h7). UMMETAL_STITCH=0 (A/B tests) refuses each
   descriptor cleanly after its graphs were read (and logged) */
static int
sl_enabled(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("UMMETAL_STITCH");   /* on by default with a 0.7 host; UMMETAL_STITCH=0: off (test) */
		v = !(e && e[0] == '0');
	}
	return v;
}

id
um_new_stitched_library(id dev, id desc, id *error)
{
	struct umtl_chan *c = um_device_chan(dev);
	if (!c || !desc) {
		um_set_error(error, UM_LIBERR_INTERNAL, c ? "no descriptor" : "no GPU slot");
		return nil;
	}
	id fns = sl_call(desc, "functions"), graphs = sl_call(desc, "functionGraphs");
	CFIndex nf = sl_count(fns), ng = sl_count(graphs);
	if (nf < 1 || nf > (CFIndex)UMTL_MAX_STITCH_FNS || ng < 1 || ng > (CFIndex)UMTL_MAX_STITCH_GRAPHS) {
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "stitched library: %ld functions, %ld graphs not supported",
		    (long)nf, (long)ng);
		return nil;
	}
	for (CFIndex k = 0; k < nf; k++) {
		id f = (id)CFArrayGetValueAtIndex((CFArrayRef)fns, k);
		if (!f || !is_kind(f, [UMMetalFunction class]) || ((UMMetalFunction *)f)->_lib->_chan != c) {
			um_set_error(error, UM_LIBERR_UNSUPPORTED, "stitched library: function %ld is a %s, not a UMMetal "
			    "function of this device", (long)k, f ? object_getClassName(f) : "nil");
			return nil;
		}
		if (((UMMetalFunction *)f)->_lib->_keep) {
			um_set_error(error, UM_LIBERR_UNSUPPORTED, "stitched library: function %ld is itself stitched "
			    "(planned)", (long)k);
			return nil;
		}
	}
	struct sl_buf w = { malloc(UMTL_MAX_RECORD), 0, 0 };
	struct um_fn *ufn = calloc((size_t)ng, sizeof(*ufn));
	if (!w.b || !ufn) {
		free(w.b);
		free(ufn);
		um_set_error(error, UM_LIBERR_INTERNAL, "out of memory");
		return nil;
	}
	struct umtl_stitched_library *r = sl_put(&w, sizeof(*r));
	uint32_t *fh = sl_put(&w, (uint32_t)nf * 4u);
	for (CFIndex k = 0; k < nf; k++) {
		fh[k] = ((UMMetalFunction *)CFArrayGetValueAtIndex((CFArrayRef)fns, k))->_handle;
	}
	static int nlog;
	const char *why = NULL;
	for (CFIndex g = 0; g < ng && !why; g++) {
		char name[UMTL_MAX_NAME + 1];
		int kernel = 0;
		int log = __atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 32;
		char *full = NULL;
		why = sl_graph(&w, (id)CFArrayGetValueAtIndex((CFArrayRef)graphs, g), fns, &kernel, name, sizeof(name), &full,
		    log);
		for (CFIndex k = 0; !why && k < g; k++) {
			if (!strcmp(ufn[k].name, full ? full : name)) {
				why = "two graphs of one name";
			} else if (!strcmp(ufn[k].wire ? ufn[k].wire : ufn[k].name, name)) {
				why = "two graphs of one wire name (a hash collision)";
			}
		}
		if (!why) {
			int alias = full != NULL;
			ufn[g].name = alias ? full : sl_strdup(name);
			ufn[g].wire = alias ? sl_strdup(name) : NULL;
			full = NULL;                    /* ufn owns it now: free_fns frees it on any later refusal */
			ufn[g].type = kernel ? 2 : 4;   /* metallib TYPE: kernel, visible */
			if (!ufn[g].name || (alias && !ufn[g].wire)) {
				why = "out of memory";
			}
		}
		free(full);
	}
	if (!why && !sl_enabled()) {
		why = "stitched libraries are switched off (UMMETAL_STITCH=0)";
	}
	uint32_t h = why ? 0 : umtl_chan_handle_new(c);
	if (!why && !h) {
		why = "out of handles";
	}
	if (why) {
		free(w.b);
		free_fns(ufn, (uint32_t)ng);
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "stitched library refused: %s", why);
		return nil;
	}
	r = (struct umtl_stitched_library *)w.b;
	r->h.op = UMTL_OP_STITCHED_LIBRARY_CREATE;
	r->h.size = w.len;
	r->handle = h;
	r->nfn = (uint16_t)nf;
	r->ngraph = (uint16_t)ng;
	int rc = umtl_chan_push(c, w.b, w.len);
	free(w.b);
	if (rc) {
		free_fns(ufn, (uint32_t)ng);
		um_set_error(error, UM_LIBERR_INTERNAL, "stitched library not sent (%d)", rc);
		return nil;
	}
	UMMetalLibrary *l = [[UMMetalLibrary alloc] init];
	l->_dev = [dev retain];
	l->_chan = c;
	l->_handle = h;
	l->_fns = ufn;
	l->_nfns = (uint32_t)ng;
	l->_up = 1;
	l->_lk = OS_UNFAIR_LOCK_INIT;
	l->_keep = CFArrayCreateCopy(kCFAllocatorDefault, (CFArrayRef)fns);
	UM_LOG("stitched library %#x: %ld graphs over %ld functions", h, (long)ng, (long)nf);
	return l;
}

/* ------------------------------------------------------------------ function */
@implementation UMMetalFunction
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }
+ (void)load
{
	static const char *const pn[1] = { "MTLFunction" };
	um_adopt(self, pn, 1);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[1] = { "MTLFunction" };
	return um_resolve_stub(self, sel, pn, 1) != 0;
}
- (id)device { return _lib->_dev; }
- (id)label { return (id)_label; }
- (void)setLabel:(id)label { set_label(&_label, label); }
- (id)name { return (id)(_as ? _as : _name); }
- (NSUInteger)functionType { return _ftype; }
- (NSUInteger)patchType { return 0; }             /* MTLPatchTypeNone */
- (NSInteger)patchControlPointCount { return 0; }
- (id)vertexAttributes { return nil; }            /* reflection: planned */
- (id)stageInputAttributes { return nil; }
/* Reflection SPI (Core Image's CIKernelReflection reads -arguments and -returnType of a source kernel): for a
   library compiled from source, Metal's own function of the same name answers; otherwise nil, as before. */
static id
fn_refl(UMMetalFunction *f)
{
	void **slot = (void **)&f->_refl;
	id r = (id)__atomic_load_n(slot, __ATOMIC_ACQUIRE);
	if (r || !f->_lib->_refl || !f->_name) {
		return r;
	}
	r = ((id (*)(id, SEL, id))objc_msgSend)(f->_lib->_refl, sel_registerName("newFunctionWithName:"), (id)f->_name);
	void *none = NULL;
	if (r && !__atomic_compare_exchange_n(slot, &none, (void *)r, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		[r release];   /* another thread made it first */
		r = (id)none;
	}
	return r;
}
static id
fn_refl_get(UMMetalFunction *f, const char *sel)
{
	id r = fn_refl(f);
	um_refl_enter();
	id v = r ? ((id (*)(id, SEL))objc_msgSend)(r, sel_registerName(sel)) : nil;
	um_refl_leave();
	static int nlog;
	if (f->_lib->_refl && __atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 8) {
		char n[96] = "?";
		CFStringGetCString(f->_name, n, sizeof(n), kCFStringEncodingUTF8);
		long cnt = v && CFGetTypeID((CFTypeRef)v) == CFArrayGetTypeID() ? (long)CFArrayGetCount((CFArrayRef)v) : -1;
		syslog(LOG_NOTICE, "UMMetal: reflection %s of %s: Metal's function %s, answer %s (%ld)", sel, n,
		    r ? object_getClassName(r) : "nil", v ? object_getClassName(v) : "nil", cnt);
	}
	return v;
}
- (id)arguments { return fn_refl_get(self, "arguments"); }
- (id)returnType { return fn_refl_get(self, "returnType"); }
- (id)importedLibraries
{
	id r = fn_refl(self);
	return r ? ((id (*)(id, SEL))objc_msgSend)(r, sel_registerName("importedLibraries")) : nil;
}
- (id)functionConstantsDictionary
{
	id r = fn_refl(self);
	return r ? ((id (*)(id, SEL))objc_msgSend)(r, sel_registerName("functionConstantsDictionary")) : nil;
}
/* SPI: the AIR's hash (32 bytes, owned by Metal's function, which this one keeps); NULL without one, as before */
- (const void *)bitCodeHash
{
	id r = fn_refl(self);
	return r ? ((const void *(*)(id, SEL))objc_msgSend)(r, sel_registerName("bitCodeHash")) : NULL;
}
- (NSUInteger)options { return 0; }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-missing-super-calls"
- (void)dealloc
{
	if (_handle) {
		umtl_chan_handle_destroy(_lib->_chan, _handle);
	}
	if (_name) {
		CFRelease(_name);
	}
	if (_as) {
		CFRelease(_as);
	}
	if (_refl) {
		[_refl release];
	}
	if (_label) {
		CFRelease(_label);
	}
	[_lib release];
	[super dealloc];
}
#pragma clang diagnostic pop
@end

/* ------------------------------------------------------------------ render pipeline state */
@implementation UMMetalRenderPipelineState
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }
+ (void)load
{
	static const char *const pn[1] = { "MTLRenderPipelineState" };
	um_adopt(self, pn, 1);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[1] = { "MTLRenderPipelineState" };
	return um_resolve_stub(self, sel, pn, 1) != 0;
}
- (id)device { return _dev; }
- (id)label { return (id)_label; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 0; }
- (BOOL)threadgroupSizeMatchesTileSize { return 0; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (BOOL)supportIndirectCommandBuffers { return 0; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ _handle }; }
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

/* ------------------------------------------------------------------ compute pipeline state (0.5) */
@implementation UMMetalComputePipelineState
- (id)forwardingTargetForSelector:(SEL)sel { return um_sink(self, sel); }
+ (void)load
{
	static const char *const pn[1] = { "MTLComputePipelineState" };
	um_adopt(self, pn, 1);
}
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	static const char *const pn[1] = { "MTLComputePipelineState" };
	return um_resolve_stub(self, sel, pn, 1) != 0;
}
- (id)device { return _dev; }
- (id)label { return (id)_label; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _max; }
/* the translator's SIMD-group width (its meta: thread_execution_width 32); simdgroup operations are emulated to it */
- (NSUInteger)threadExecutionWidth { return 32; }
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d { (void)d; return 0; }
- (BOOL)supportIndirectCommandBuffers { return 0; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ _handle }; }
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
um_cpso_handle(id pso, uint32_t *max_threads)
{
	if (!is_kind(pso, [UMMetalComputePipelineState class])) {
		return 0;
	}
	UMMetalComputePipelineState *p = pso;
	if (max_threads) {
		*max_threads = p->_max;
	}
	return p->_handle;
}

/* 0.6: the functions of one stage's MTLLinkedFunctions (functions, privateFunctions, binaryFunctions) appended to
   e[*n] (duplicates dropped, as Metal links a function once). NULL or why the pipeline is refused. groups (call-site
   groups of function pointers) are not sent: planned, logged once. */
/* A function Metal itself made (an _MTLFunctionInternal: RenderBox links custom_fn made that way, boot59) adopted as
   ours: the same function of the same metallib file (filePath; the module found by name, else by its bitcode
   offset, which a specializedName hides), made through this device. The libraries stay loaded per process (path ->
   library); constants are not carried over (refused when it has any). nil, with *why, when it cannot be. */
static id
um_adopt_foreign(id dev, id f, char *why, size_t wcap)
{
	static os_unfair_lock lk = OS_UNFAIR_LOCK_INIT;
	static CFMutableDictionaryRef libs;   /* path (CFString) -> UMMetalLibrary */
	char nm[UMTL_MAX_NAME + 1] = "?", path[1024] = "";
	id fname = sl_call(f, "name"), fpath = sl_call(f, "filePath");
	if (fname) {
		CFStringGetCString((CFStringRef)fname, nm, sizeof(nm), kCFStringEncodingUTF8);
	}
	if (fpath) {
		CFStringGetCString((CFStringRef)fpath, path, sizeof(path), kCFStringEncodingUTF8);
	}
	uint64_t off = sl_uint(f, "bitCodeOffset");
	id fc = sl_call(f, "functionConstantsDictionary");
	id dv = sl_call(f, "device");
	snprintf(why, wcap, "a linked function is not a UMMetal function of this device: %s \"%s\" (file \"%s\", "
	    "bitcode offset %llu, device %s, %ld constants)", object_getClassName(f), nm, path, (unsigned long long)off,
	    dv ? object_getClassName(dv) : "nil", (long)(fc && responds(fc, "count") ?
	    ((NSUInteger (*)(id, SEL))objc_msgSend)(fc, sel_registerName("count")) : 0));
	if (!path[0] || !fname || (fc && responds(fc, "count") &&
	    ((NSUInteger (*)(id, SEL))objc_msgSend)(fc, sel_registerName("count")))) {
		return nil;
	}
	CFStringRef key = (CFStringRef)fpath;
	os_unfair_lock_lock(&lk);
	if (!libs) {
		libs = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
	}
	UMMetalLibrary *l = libs ? (UMMetalLibrary *)CFDictionaryGetValue(libs, key) : nil;
	os_unfair_lock_unlock(&lk);
	if (!libs) {
		return nil;
	}
	if (!l) {
		id err = nil;
		l = um_new_library_file(dev, path, &err);
		if (!l) {
			return nil;
		}
		os_unfair_lock_lock(&lk);
		UMMetalLibrary *o = (UMMetalLibrary *)CFDictionaryGetValue(libs, key);
		if (!o) {
			CFDictionarySetValue(libs, key, l);
		}
		os_unfair_lock_unlock(&lk);
		[l release];               /* the dictionary keeps it (retained), or keeps the other thread's: use that */
		if (o) {
			l = o;
		}
	}
	const struct um_fn *hit = NULL;
	for (uint32_t i = 0; i < l->_nfns && !hit; i++) {
		if (!strcmp(l->_fns[i].name, nm)) {
			hit = &l->_fns[i];
		}
	}
	/* a specializedName: the module at that bitcode offset (section-relative or from the library's start) */
	for (uint32_t i = 0; i < l->_nfns && !hit && off; i++) {
		if (l->_fns[i].bc == off || l->_fns[i].abs == off) {
			hit = &l->_fns[i];
		}
	}
	if (!hit) {
		return nil;
	}
	CFStringRef base = CFStringCreateWithCString(kCFAllocatorDefault, hit->name, kCFStringEncodingUTF8);
	id as = strcmp(hit->name, nm) ? fname : nil;
	id mine = base ? [l umNewFunction:(id)base constants:NULL count:0 flags:as ? UMTL_FN_SPECIALIZED : 0 as:as] : nil;
	if (base) {
		CFRelease(base);
	}
	static int nlog;
	if (mine && __atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 8) {
		syslog(LOG_NOTICE, "UMMetal: adopted Metal's %s \"%s\" as %s of %s", object_getClassName(f), nm, hit->name,
		    path);
	}
	return mine ? [mine autorelease] : nil;
}

static const char *
links_collect(id dev, id lf, uint8_t stage, struct umtl_chan *c, struct umtl_link *e, uint32_t *n)
{
	static const char *const sels[3] = { "functions", "privateFunctions", "binaryFunctions" };
	if (!lf) {
		return NULL;
	}
	for (uint32_t l = 0; l < 3; l++) {
		if (!responds(lf, sels[l])) {
			continue;
		}
		id arr = ((id (*)(id, SEL))objc_msgSend)(lf, sel_registerName(sels[l]));
		CFIndex k = arr ? CFArrayGetCount((CFArrayRef)arr) : 0;
		for (CFIndex i = 0; i < k; i++) {
			id f = (id)CFArrayGetValueAtIndex((CFArrayRef)arr, i);
			if (f && !is_kind(f, [UMMetalFunction class])) {
				static __thread char why[512];
				id mine = um_adopt_foreign(dev, f, why, sizeof(why));
				if (!mine) {
					return why;
				}
				f = mine;
			}
			if (!f || ((UMMetalFunction *)f)->_lib->_chan != c) {
				return "a linked function is not a UMMetal function of this device";
			}
			uint32_t h = ((UMMetalFunction *)f)->_handle;
			int dup = 0;
			for (uint32_t j = 0; j < *n && !dup; j++) {
				dup = e[j].fn == h && e[j].stage == stage && e[j].list == l;
			}
			if (dup) {
				continue;
			}
			if (*n >= UMTL_MAX_LINKS) {
				return "more than 64 linked functions";
			}
			e[(*n)++] = (struct umtl_link){ h, stage, (uint8_t)l, 0 };
			static int nlog;
			if (__atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 24) {
				char a[128] = "?", b[128] = "";
				UMMetalFunction *uf = (UMMetalFunction *)f;
				if (uf->_name) {
					CFStringGetCString(uf->_name, a, sizeof(a), kCFStringEncodingUTF8);
				}
				if (uf->_as) {
					CFStringGetCString(uf->_as, b, sizeof(b), kCFStringEncodingUTF8);
				}
				syslog(LOG_NOTICE, "UMMetal: linked function stage %u list %u: %s%s%s (type %u, constants flag %u)",
				    stage, l, a, b[0] ? "=" : "", b, uf->_ftype, uf->_flags & UMTL_FN_SPECIALIZED);
			}
		}
	}
	if (responds(lf, "groups")) {
		id g = ((id (*)(id, SEL))objc_msgSend)(lf, sel_registerName("groups"));
		if (g && ((NSUInteger (*)(id, SEL))objc_msgSend)(g, sel_registerName("count"))) {
			UM_WARN_ONCE("MTLLinkedFunctions.groups are not sent to the host yet (planned)");
		}
	}
	return NULL;
}

/* One push (atomic on the channel): PSO_LINKS for pso when n > 0, then the create record. */
static int
push_with_links(struct umtl_chan *c, uint32_t pso, const struct umtl_link *e, uint32_t n, const void *rec, uint32_t len)
{
	if (!n) {
		return umtl_chan_push(c, rec, len);
	}
	uint32_t ll = (uint32_t)(sizeof(struct umtl_pso_links) + n * sizeof(*e));
	uint8_t *b = malloc(ll + len);
	if (!b) {
		return -12;
	}
	struct umtl_pso_links *L = (struct umtl_pso_links *)b;
	L->h.op = UMTL_OP_PSO_LINKS;
	L->h.flags = 0;
	L->h.size = ll;
	L->pso = pso;
	L->n = n;
	memcpy(b + sizeof(*L), e, n * sizeof(*e));
	memcpy(b + ll, rec, len);
	int rc = umtl_chan_push(c, b, ll + len);
	free(b);
	return rc;
}

/* Per-pipeline timing to syslog (dev35, diagnostics). One line per render/compute pipeline, for the first
   UM_PSO_LOG_MAX of a process (UMMETAL_PSO_LOG=0: none), and a per-process total every UM_PSO_SUM_EVERY pipelines:
   wall time inside UMMetal (descriptor walk + host reply), the host-reply part, this thread's CPU time over the call
   (guest-side work and the reply poll), the host's translate+build time, and how the host answered (disk cache,
   memory cache, translated). The handle matches metald's "slot N pipeline 0xH" line of the same slot. */
#define UM_PSO_LOG_MAX 300u
#define UM_PSO_SUM_EVERY 50u
static struct {
	os_unfair_lock lk;
	uint32_t n, nr, nc, bad, disk, mem, xl;
	uint64_t wall, reply, cpu, host, wall_max;
} um_pso_t = { OS_UNFAIR_LOCK_INIT, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

static uint64_t
um_thread_cpu_ns(void)
{
	return clock_gettime_nsec_np(UM_CLOCK_THREAD_CPUTIME_ID);
}

static void
pso_timing(int compute, uint32_t h, uint64_t wall, uint64_t reply, uint64_t cpu, int rc,
    const struct umtl_resp_pso *resp)
{
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("UMMETAL_PSO_LOG");
		on = !(e && e[0] == '0');
	}
	int ok = !rc && !resp->status;
	const char *how = !ok ? "refused" : resp->cached == 2 ? "disk cache" : resp->cached ? "memory cache" :
	    "translated";
	os_unfair_lock_lock(&um_pso_t.lk);
	uint32_t n = ++um_pso_t.n;
	if (compute) {
		um_pso_t.nc++;
	} else {
		um_pso_t.nr++;
	}
	um_pso_t.bad += !ok;
	um_pso_t.disk += ok && resp->cached == 2;
	um_pso_t.mem += ok && resp->cached == 1;
	um_pso_t.xl += ok && !resp->cached;
	um_pso_t.wall += wall;
	um_pso_t.reply += reply;
	um_pso_t.cpu += cpu;
	um_pso_t.host += resp->translate_ns;
	if (wall > um_pso_t.wall_max) {
		um_pso_t.wall_max = wall;
	}
	uint32_t nr = um_pso_t.nr, nc = um_pso_t.nc, bad = um_pso_t.bad, disk = um_pso_t.disk, mem = um_pso_t.mem,
	    xl = um_pso_t.xl;
	uint64_t tw = um_pso_t.wall, tr = um_pso_t.reply, tc = um_pso_t.cpu, th = um_pso_t.host, mx = um_pso_t.wall_max;
	os_unfair_lock_unlock(&um_pso_t.lk);
	if (on && n <= UM_PSO_LOG_MAX) {
		syslog(LOG_NOTICE, "UMMetal: pso %s %#x: %.2f ms in UMMetal (host reply %.2f ms, thread CPU %.2f ms); host "
		    "translate+build %.2f ms, %s", compute ? "compute" : "render", h, wall / 1e6, reply / 1e6, cpu / 1e6,
		    resp->translate_ns / 1e6, how);
	}
	if (n % UM_PSO_SUM_EVERY == 0) {
		syslog(LOG_NOTICE, "UMMetal: pso totals: %u render + %u compute; %.1f ms in UMMetal (max %.1f), host reply "
		    "%.1f ms, thread CPU %.1f ms, host translate+build %.1f ms; disk cache %u, memory cache %u, translated "
		    "%u, refused %u; process CPU %.2f s", nr, nc, tw / 1e6, mx / 1e6, tr / 1e6, tc / 1e6, th / 1e6, disk,
		    mem, xl, bad, clock_gettime_nsec_np(UM_CLOCK_PROCESS_CPUTIME_ID) / 1e9);
	}
}

id
um_new_compute_pso(id dev, id fn, id desc, id *error)
{
	struct umtl_chan *c = um_device_chan(dev);
	if (!c || (!fn && !desc)) {
		um_set_error(error, UM_LIBERR_INTERNAL, c ? "no function" : "no GPU slot");
		return nil;
	}
	uint64_t te = umtl_now_ns(), ce = um_thread_cpu_ns();
	NSUInteger max = 0;
	id label = nil;
	struct umtl_link links[UMTL_MAX_LINKS];
	uint32_t nlinks = 0;
	if (desc) {
		id<UMCPSODescAPI> d = desc;
		fn = [d computeFunction];
		max = responds(desc, "maxTotalThreadsPerThreadgroup") ? [d maxTotalThreadsPerThreadgroup] : 0;
		label = [d label];
		id lf = responds(desc, "linkedFunctions") ?
		    ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("linkedFunctions")) : nil;
		const char *why = links_collect(dev, lf, UMTL_STAGE_COMPUTE, c, links, &nlinks);
		if (why) {
			um_set_error(error, UM_LIBERR_UNSUPPORTED, "compute pipeline refused: %s", why);
			return nil;
		}
	}
	if (!fn || !is_kind(fn, [UMMetalFunction class]) || ((UMMetalFunction *)fn)->_ftype != 3 ||
	    ((UMMetalFunction *)fn)->_lib->_chan != c) {
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "compute pipeline refused: not a UMMetal kernel function of "
		    "this device");
		return nil;
	}
	if (!max || max > 1024) {
		max = 1024;
	}
	uint32_t h = umtl_chan_handle_new(c);
	struct umtl_compute_pso_create r = { { UMTL_OP_COMPUTE_PSO_CREATE, 0, sizeof(r) }, h, umtl_chan_cookie(c),
		((UMMetalFunction *)fn)->_handle, (uint32_t)max, 0, 0 };
	uint64_t t0 = umtl_now_ns();
	int rc = h ? push_with_links(c, h, links, nlinks, &r, sizeof(r)) : -12;
	struct umtl_resp_pso resp;
	memset(&resp, 0, sizeof(resp));
	if (!rc) {
		rc = umtl_chan_pso_wait(c, r.cookie, &resp, 60000000000ull);
	}
	uint64_t t1 = umtl_now_ns(), dt = t1 - t0;
	pso_timing(1, h, t1 - te, dt, um_thread_cpu_ns() - ce, rc ? rc : resp.handle != h ? -5 : 0, &resp);
	if (rc || resp.status || resp.handle != h) {
		if (h) {
			umtl_chan_handle_destroy(c, h);
		}
		static int nlog;
		if (__atomic_fetch_add(&nlog, 1, __ATOMIC_RELAXED) < 16) {
			char nm[128] = "?";
			CFStringRef n = ((UMMetalFunction *)fn)->_name;
			if (n) {
				CFStringGetCString(n, nm, sizeof(nm), kCFStringEncodingUTF8);
			}
			syslog(LOG_NOTICE, "UMMetal: compute pipeline %s refused (%d): %s", nm, rc ? rc : resp.status,
			    rc ? "no answer from the host" : resp.msg);
		}
		if (rc) {
			um_set_error(error, UM_LIBERR_INTERNAL, "compute pipeline: no answer from the host (%d)", rc);
		} else {
			um_set_error(error, UM_LIBERR_COMPILE, "compute pipeline refused by the host (%d): %s", resp.status,
			    resp.msg);
		}
		return nil;
	}
	UMMetalComputePipelineState *p = [[UMMetalComputePipelineState alloc] init];
	p->_dev = [dev retain];
	p->_chan = c;
	p->_handle = h;
	p->_max = (uint32_t)max;
	if (label) {
		set_label(&p->_label, label);
	}
	UM_LOG("compute pipeline %#x ready in %.2f ms (%s, host translate+build %.2f ms)", h, dt / 1e6,
	    resp.cached == 2 ? "disk cache" : resp.cached ? "cached" : "translated", resp.translate_ns / 1e6);
	return p;
}

uint32_t
um_pso_handle(id pso, uint32_t *topo)
{
	if (!is_kind(pso, [UMMetalRenderPipelineState class])) {
		return 0;
	}
	UMMetalRenderPipelineState *p = pso;
	if (topo) {
		*topo = p->_topo;
	}
	return p->_handle;
}

/* The descriptor -> RENDER_PSO_CREATE, with every check umtl_decode.c pso_create makes. 0 or a message. */
static const char *
pso_desc(id desc, struct umtl_chan *c, struct umtl_render_pso_create *r)
{
	id<UMPSODescAPI> d = desc;
	id vf = [d vertexFunction], ff = [d fragmentFunction];
	Class fk = [UMMetalFunction class];
	if (!vf || !is_kind(vf, fk) || ((UMMetalFunction *)vf)->_ftype != 1) {
		return "vertexFunction is not a UMMetal vertex function";
	}
	if (ff && (!is_kind(ff, fk) || ((UMMetalFunction *)ff)->_ftype != 2)) {
		return "fragmentFunction is not a UMMetal fragment function";
	}
	if (((UMMetalFunction *)vf)->_lib->_chan != c || (ff && ((UMMetalFunction *)ff)->_lib->_chan != c)) {
		return "functions belong to another device";
	}
	r->vertex_fn = ((UMMetalFunction *)vf)->_handle;
	r->fragment_fn = ff ? ((UMMetalFunction *)ff)->_handle : 0;
	/* color attachments: ncolor = last one with a pixel format, + 1 */
	id<UMIndexed2API> ca = [d colorAttachments];
	for (uint32_t i = 0; ca && i < UMTL_MAX_COLOR; i++) {
		id<UMBlendDescAPI> a = [ca objectAtIndexedSubscript:i];
		NSUInteger pf = a ? [a pixelFormat] : 0;
		if (!pf) {
			continue;
		}
		if (um_pixfmt_kind(pf) != 0) {
			return "color attachment pixel format not supported";
		}
		NSUInteger so = [a rgbBlendOperation], ao = [a alphaBlendOperation], f[4] = { [a sourceRGBBlendFactor],
			[a destinationRGBBlendFactor], [a sourceAlphaBlendFactor], [a destinationAlphaBlendFactor] };
		NSUInteger wm = [a writeMask];
		if (so > 4 || ao > 4 || f[0] > 18 || f[1] > 18 || f[2] > 18 || f[3] > 18 || wm > 0xf) {
			return "blend operation, factor or write mask out of range";
		}
		struct umtl_color_blend *o = &r->color[i];
		o->pixel_format = (uint32_t)pf;
		o->write_mask = (uint8_t)wm;
		o->blend = [a isBlendingEnabled] ? 1 : 0;
		o->rgb_op = (uint8_t)so;
		o->alpha_op = (uint8_t)ao;
		o->src_rgb = (uint8_t)f[0];
		o->dst_rgb = (uint8_t)f[1];
		o->src_alpha = (uint8_t)f[2];
		o->dst_alpha = (uint8_t)f[3];
		r->ncolor = i + 1;
	}
	NSUInteger df = [d depthAttachmentPixelFormat], sf = [d stencilAttachmentPixelFormat];
	int dk = df ? um_pixfmt_kind(df) : 0, sk = sf ? um_pixfmt_kind(sf) : 0;
	if ((df && (dk < 0 || !(dk & 1))) || (sf && (sk < 0 || !(sk & 2)))) {
		return "depth or stencil pixel format not supported";
	}
	r->depth_format = (uint32_t)df;
	r->stencil_format = (uint32_t)sf;
	NSUInteger sc = responds(desc, "rasterSampleCount") ? [d rasterSampleCount] : [d sampleCount];
	if (sc > 1) {
		return "multisampled pipelines are not supported yet (planned)";
	}
	r->sample_count = 1;
	NSUInteger topo = [d inputPrimitiveTopology];
	if (topo > 3) {
		return "inputPrimitiveTopology out of range";
	}
	r->topology_class = (uint32_t)topo;
	r->flags = ([d isAlphaToCoverageEnabled] ? UMTL_PSO_ALPHA_TO_COVERAGE : 0) |
	           ([d isAlphaToOneEnabled] ? UMTL_PSO_ALPHA_TO_ONE : 0) |
	           (responds(desc, "isRasterizationEnabled") && ![d isRasterizationEnabled] ? UMTL_PSO_NO_RASTER : 0);
	/* vertex descriptor: the attributes with a format, and the layouts they use */
	id<UMVtxDescAPI> vd = [d vertexDescriptor];
	id<UMIndexed2API> la = vd ? [vd layouts] : nil, aa = vd ? [vd attributes] : nil;
	uint32_t used = 0;
	for (uint32_t i = 0; aa && i < UMTL_MAX_VBUF; i++) {
		id<UMVtxAttrAPI> a = [aa objectAtIndexedSubscript:i];
		NSUInteger fmt = a ? [a format] : 0;
		if (!fmt) {
			continue;
		}
		NSUInteger off = [a offset], bi = [a bufferIndex];
		if (fmt > 55 || fmt == 43 || fmt == 44 || bi >= UMTL_MAX_VBUF || off > 65536) {
			return "vertex attribute format, offset or buffer index out of range";
		}
		r->attr[r->nattrs++] = (struct umtl_vtx_attr){ i, (uint32_t)fmt, (uint32_t)off, (uint32_t)bi };
		used |= 1u << bi;
	}
	for (uint32_t b = 0; la && b < UMTL_MAX_VBUF; b++) {
		if (!(used & (1u << b))) {
			continue;
		}
		id<UMVtxLayoutAPI> l = [la objectAtIndexedSubscript:b];
		NSUInteger st = l ? [l stride] : 0, fn = l ? [l stepFunction] : 1, rate = l ? [l stepRate] : 1;
		if (st > 65536 || (st & 3) || fn > 4 || rate > (1u << 20)) {
			return "vertex buffer layout stride, step function or step rate out of range";
		}
		r->layout[r->nlayouts++] = (struct umtl_vtx_layout){ b, (uint32_t)st, (uint32_t)fn, (uint32_t)rate };
	}
	if (r->nattrs) {
		r->flags |= UMTL_PSO_VERTEX_DESC;
	}
	return NULL;
}

id
um_new_render_pso(id dev, id desc, id *error)
{
	struct umtl_chan *c = um_device_chan(dev);
	if (!c || !desc) {
		um_set_error(error, UM_LIBERR_INTERNAL, c ? "no descriptor" : "no GPU slot");
		return nil;
	}
	uint64_t te = umtl_now_ns(), ce = um_thread_cpu_ns();
	struct umtl_render_pso_create *r = calloc(1, sizeof(*r));
	if (!r) {
		um_set_error(error, UM_LIBERR_INTERNAL, "out of memory");
		return nil;
	}
	r->h.op = UMTL_OP_RENDER_PSO_CREATE;
	r->h.size = sizeof(*r);
	const char *why = pso_desc(desc, c, r);
	struct umtl_link links[UMTL_MAX_LINKS];
	uint32_t nlinks = 0;
	if (!why) {
		id vl = responds(desc, "vertexLinkedFunctions") ?
		    ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("vertexLinkedFunctions")) : nil;
		id fl = responds(desc, "fragmentLinkedFunctions") ?
		    ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("fragmentLinkedFunctions")) : nil;
		why = links_collect(dev, vl, UMTL_STAGE_VERTEX, c, links, &nlinks);
		if (!why && r->fragment_fn) {
			why = links_collect(dev, fl, UMTL_STAGE_FRAGMENT, c, links, &nlinks);
		}
	}
	if (why) {
		free(r);
		um_set_error(error, UM_LIBERR_UNSUPPORTED, "render pipeline refused: %s", why);
		return nil;
	}
	uint32_t h = umtl_chan_handle_new(c), topo = r->topology_class;
	r->handle = h;
	r->cookie = umtl_chan_cookie(c);
	uint64_t t0 = umtl_now_ns();
	int rc = h ? push_with_links(c, h, links, nlinks, r, sizeof(*r)) : -12;
	struct umtl_resp_pso resp;
	memset(&resp, 0, sizeof(resp));
	if (!rc) {
		rc = umtl_chan_pso_wait(c, r->cookie, &resp, 60000000000ull);
	}
	free(r);
	uint64_t t1 = umtl_now_ns(), dt = t1 - t0;
	pso_timing(0, h, t1 - te, dt, um_thread_cpu_ns() - ce, rc ? rc : resp.handle != h ? -5 : 0, &resp);
	/* Interim (planned to go): a pipeline refused only because it links functions the host does not take yet
	   (MTLLinkedFunctions: RenderBox's custom_fn) still answers a pipeline object. Its draws are skipped and counted
	   by the host, as for any pipeline that failed to build; RenderBox treats a nil pipeline as a precondition failure
	   and aborts, which crash-looped iconservicesagent and WallpaperAgent. UMMETAL_REFUSED_PSO=nil: nil instead. */
	int degrade = 0;
	if (!rc && resp.status == -45 && resp.handle == h && strstr(resp.msg, "LinkedFunction")) {
		const char *e = getenv("UMMETAL_REFUSED_PSO");
		degrade = !(e && !strcmp(e, "nil"));
		if (degrade) {
			UM_LOG("render pipeline %#x refused by the host (%s): kept, its draws are skipped", h, resp.msg);
			UM_WARN_ONCE("pipelines with linked functions are not translated yet: their draws are skipped (planned)");
		}
	}
	if (!degrade && (rc || resp.status || resp.handle != h)) {
		if (h) {
			umtl_chan_handle_destroy(c, h);   /* the handle exists on the host either way */
		}
		if (rc) {
			um_set_error(error, UM_LIBERR_INTERNAL, "render pipeline: no answer from the host (%d)", rc);
		} else {
			um_set_error(error, UM_LIBERR_COMPILE, "render pipeline refused by the host (%d): %s", resp.status,
			    resp.msg);
		}
		return nil;
	}
	UMMetalRenderPipelineState *p = [[UMMetalRenderPipelineState alloc] init];
	p->_dev = [dev retain];
	p->_chan = c;
	p->_handle = h;
	p->_topo = topo;
	id label = [(id<UMPSODescAPI>)desc label];
	if (label) {
		set_label(&p->_label, label);
	}
	UM_LOG("render pipeline %#x ready in %.2f ms (%s, host translate+build %.2f ms)", h, dt / 1e6,
	    resp.cached == 2 ? "disk cache" : resp.cached ? "cached" : "translated", resp.translate_ns / 1e6);
	return p;
}

/* UMMetalDevice.m's source path: Metal's own library of the same AIR answers reflection queries (retained) */
void
um_library_set_reflection(id lib, id apple)
{
	UMMetalLibrary *l = (UMMetalLibrary *)lib;
	if (l && apple && !l->_refl) {
		l->_refl = [apple retain];
	}
}
