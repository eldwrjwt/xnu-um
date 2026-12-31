/*
 * Private declarations shared by UMMetalDevice.m and UMMetalObjects.m (no Apple SDK: include/umsdk.h).
 * Metal value types are declared from Metal's public API (field order and widths as documented).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMMETAL_H
#define UMMETAL_H

#include "umsdk.h"
#include "umtl_chan.h"

typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef struct { NSUInteger x, y, z; } MTLOrigin;
typedef struct { NSUInteger width, height, depth; } MTLSize;
typedef struct { MTLOrigin origin; MTLSize size; } MTLRegion;
typedef struct { NSUInteger size, align; } MTLSizeAndAlign;
typedef struct { double red, green, blue, alpha; } MTLClearColor;
typedef struct { NSUInteger location, length; } NSRange;
typedef struct { uint8_t red, green, blue, alpha; } MTLTextureSwizzleChannels;
typedef struct { double originX, originY, width, height, znear, zfar; } MTLViewport;
typedef struct { NSUInteger x, y, width, height; } MTLScissorRect;
typedef struct { uint64_t _impl; } MTLResourceID;

/* MTLResourceOptions layout (public): cpu cache mode bits 0-3, storage mode bits 4-7, hazard tracking bits 8-9 */
#define UM_RES_STORAGE(o) (((o) >> 4) & 0xfu)
#define UM_RES_CACHE(o)   ((o) & 0xfu)
#define UM_RES_HAZARD(o)  (((o) >> 8) & 0x3u)

__attribute__((objc_root_class))
@interface NSObject {
	Class isa;
}
+ (id)alloc;
+ (Class)class;
- (id)init;
- (id)retain;
- (oneway void)release;
- (id)autorelease;
- (void)dealloc;
@end
@interface _MTLDevice : NSObject
@end
@interface MTLIOAccelDevice : _MTLDevice
@end

int um_verbose(void);
#define UM_LOG(...) do { \
	if (um_verbose()) { fprintf(stderr, "UMMetal[%d %s]: ", getpid(), getprogname()); fprintf(stderr, __VA_ARGS__); \
	    fprintf(stderr, "\n"); } \
} while (0)
/* once per call site: syslog + UMMETAL_LOG */
#define UM_WARN_ONCE(...) do { \
	static int um_once_; \
	if (!__atomic_exchange_n(&um_once_, 1, __ATOMIC_RELAXED)) { \
		char um_m_[256]; snprintf(um_m_, sizeof(um_m_), __VA_ARGS__); \
		syslog(LOG_NOTICE, "UMMetal: %s", um_m_); UM_LOG("%s", um_m_); } \
} while (0)

/* once per call site: "UMMetal: entry TAG" and the caller's stack to syslog (which inherited Metal path an app takes) */
#define UM_ENTRY_ONCE(tag) do { \
	static int um_once_; \
	if (!__atomic_exchange_n(&um_once_, 1, __ATOMIC_RELAXED)) { \
		syslog(LOG_NOTICE, "UMMetal: entry %s", tag); um_log_stack(tag); } \
} while (0)

/* um_surfwin.c: CAMetalLayer drawables allocated in the UMGPU window (see the file comment) */
void um_surfwin_install(void);
void um_surfwin_stats(uint64_t out[7]);   /* slots retargeted, tagged, too small, tagged create failed, IOSurfaceCreate
                                           calls through the slot, of them inside nextDrawable, nextDrawable wrapped */

/* UMMetalDevice.m */
struct umtl_chan *um_device_chan(id device);
int um_device_sample_count_ok(struct umtl_chan *c, NSUInteger n);   /* UMMetalObjects.m: 0.9 sample mask */    /* opens the slot on first use; NULL if the host has no MTL */
/* Bring-up aid shared by every UMMetal class: a required method of one of the protocols named in pn that the class
   does not implement gets a logged 0-returning stub if its return type fits a register; 1 if installed. */
int um_resolve_stub(Class cls, SEL sel, const char *const *pn, int n);
/* adopt the protocols by name (Metal's own protocol objects); returns 0 if one is missing */
int um_adopt(Class cls, const char *const *pn, int n);
/* Last resort for a selector none of our classes implement and the resolver did not stub (SPI outside the
   protocols, or optional methods sent without a respondsToSelector: probe): the message is forwarded to a shared
   sink whose methods return 0 / nil / NO, logged once per selector. A system client then degrades instead of
   aborting with "unrecognized selector". -respondsToSelector: is unaffected (forwarding is not consulted). */
id um_sink(id receiver, SEL sel);

/* UMMetalObjects.m: what UMMetalDevice's factory methods call */
id um_new_queue(id device);
id um_new_buffer(id device, NSUInteger length, NSUInteger options, const void *bytes);
id um_new_heap(id device, id desc);
MTLSizeAndAlign um_heap_buffer_size(NSUInteger length);
MTLSizeAndAlign um_heap_texture_size(id desc);
id um_new_buffer_nocopy(id device, void *pointer, NSUInteger length, NSUInteger options, void (^deallocator)(void *, NSUInteger));
id um_new_texture(id device, id descriptor);
/* MTLDevice newTextureWithDescriptor:iosurface:plane: (surface: an IOSurfaceRef) */
id um_new_texture_iosurface(id device, id descriptor, void *surface, NSUInteger plane);
id um_new_texture_bytes(id device, id descriptor, void *bytes, NSUInteger length, NSUInteger offset,
    NSUInteger bytes_per_row);
id um_new_sampler(id device, id descriptor);
id um_new_depth_stencil(id device, id descriptor);
uint32_t um_sampler_handle(id sampler);   /* 0: not a UMMetal sampler */
/* MTLPixelFormat kind as umtl_decode.c knows it: 0 color, 1 depth, 2 stencil, 3 depth+stencil; -1 unknown */
int um_pixfmt_kind(NSUInteger mtl);

/* UMMetalPipeline.m (M3). error: NSError ** (an autoreleased CFError), may be NULL. */
id um_new_library_file(id device, const char *path, id *error);
id um_new_library_data(id device, dispatch_data_t data, id *error);
void um_library_set_reflection(id library, id apple_library);
void um_refl_enter(void);   /* UMMetalDevice.m: -compiler answers Metal's MTLCompiler on this thread until leave */
void um_refl_leave(void);   /* source libraries: Metal's own answers reflection */
id um_new_stitched_library(id device, id desc, id *error);   /* 0.7 */
id um_new_render_pso(id device, id descriptor, id *error);
/* the handle of a UMMetal render pipeline state (0: pso is not one) and its MTLPrimitiveTopologyClass */
uint32_t um_pso_handle(id pso, uint32_t *topology_class);
/* 0.5 compute: function (an MTLFunction) or descriptor (an MTLComputePipelineDescriptor), exactly one set */
id um_new_compute_pso(id device, id function, id descriptor, id *error);
uint32_t um_cpso_handle(id pso, uint32_t *max_threads);   /* 0: not a UMMetal compute pipeline state */
void um_set_error(id *error, long code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void um_log_stack(const char *tag);   /* caller backtrace to syslog (UMMetalDevice.m) */
/* IOSurface write-backs (UMMetalObjects.m): claims, waits that waited, wait timeouts, untracked claims, longest wait
   (ns), failed syncs */
void um_wb_stats(uint64_t out[6]);
/* MTLLibraryError (public values) */
enum { UM_LIBERR_UNSUPPORTED = 1, UM_LIBERR_INTERNAL = 2, UM_LIBERR_COMPILE = 3, UM_LIBERR_NOTFOUND_FN = 5,
       UM_LIBERR_FILE_NOT_FOUND = 6 };

#endif
