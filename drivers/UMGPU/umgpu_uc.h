/*
 * UMGPUUserClient interface (IOServiceOpen(UMGPUAccelerator, task, 0, &c)), shared by the kext and the
 * guest Metal driver bundle.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMGPU_UC_H
#define UMGPU_UC_H

/* IOConnectMapMemory64 types */
enum {
	kUMGPUMemStatus = 0,   /* struct umgpu_slot_status (read-only): timeline mirrors, errors */
	kUMGPUMemRings  = 1,   /* slot from slot_cmd_offset: command ring, response ring (read-write) */
	kUMGPUMemHeader = 2,   /* struct umgpu_shm_header (read-only) */
};

/* IOConnectCallScalarMethod selectors */
enum {
	kUMGPUMethodGetInfo        = 0, /* out: slot, slot_size, cmd_off, resp_off, caps, version (6 scalars) */
	kUMGPUMethodDoorbell       = 1, /* after publishing the command ring head */
	kUMGPUMethodImportMemory   = 2, /* in: va, len (page aligned), UMGPU_MEMF_*; out: memory object id */
	kUMGPUMethodReleaseMemory  = 3, /* in: id; returns after the GPU stopped using it */
	kUMGPUMethodWaitTimeline   = 4, /* in: fence_index, value, timeout_ns */
	kUMGPUMethodImportIOSurface= 5, /* in: IOSurfaceID, UMGPU_MEMF_*; out: memory object id, byte length, [nsegs],
	                                   [bytes copied]. The surface's own pages (bytes copied 0), except for an MTL slot
	                                   with the GPU window on and a surface in guest RAM: then a bounded copy (<= 64 MiB)
	                                   into a window buffer, kept in step with SyncIOSurface. The caller's task must be
	                                   allowed to look the surface up (IOSurfaceLookup rules). Released with
	                                   ReleaseMemory. */
	kUMGPUMethodAllocMemory    = 6, /* in: len (multiple of kUMGPUAllocChunk), UMGPU_MEMF_*; out: va, memory object id,
	                                   [nsegs]. Zeroed 2 MiB chunks, physically contiguous and 2 MiB aligned when the
	                                   kernel has such runs (else page-scattered: nsegs > len / 2 MiB), mapped
	                                   write-back cached into the task; release: ReleaseMemory */
	kUMGPUMethodSyncIOSurface  = 7, /* in: memory id (from ImportIOSurface), offset, length (0 = to the end),
	                                   direction (1 = surface -> GPU copy, after CPU writes; 2 = GPU copy -> surface,
	                                   after WaitTimeline for the GPU writes); out: bytes copied (0 for a zero-copy
	                                   import, which needs no sync) */
	kUMGPUMethodGetCounters    = 8, /* out (up to 11): surface copies, bytes copied at import, bytes synced to GPU,
	                                   bytes synced from GPU, window bytes held by copies now, sync calls; then the
	                                   "UMGPUWindow" IOSurface region: surfaces in it now, window bytes they hold,
	                                   allocations it refused (too small, window full); then import records held
	                                   now (every client) and slot closes so far (teardown leak check) */
};

/* IOServiceOpen type: kUMGPUOpenTypeVK / kUMGPUOpenTypeMTL ('UMG' 00/01), which select slot class (dev_gpu.h 1.1)
   UMGPU_SLOT_CLASS_VK (0) / UMGPU_SLOT_CLASS_MTL (1). The bare classes 0 / 1 are still accepted (they collide with
   Apple's accelerator client types, e.g. CoreDisplay's kIOAccelSurfaceClientType 0) until all clients have moved.
   GetInfo returns the class as a 7th scalar when the caller asks for 7. */
#define kUMGPUOpenTypeVK  0x554d4700u
#define kUMGPUOpenTypeMTL 0x554d4701u
#define kUMGPUAllocChunk (2u << 20)

#endif
