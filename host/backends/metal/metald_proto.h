/*
 * xnu-um-metald control protocol, version 1 (planned interface; proposal P-MTL5 in include/um/PROPOSALS.md).
 *
 * Who talks: the xnu-um runtime (the "launcher", host/backends/metal/umtl_launch.c on the gpu backend's MTL hooks)
 * and one xnu-um-metald helper process per VM. Engine-neutral: nothing here names Vulkan, metal2vulkan or Indium.
 *
 * Transport: one AF_UNIX SOCK_SEQPACKET socketpair, created by the launcher, inherited by the helper as fd 3
 * (no listening socket, no path). Each message is one packet: struct mtld_hdr + payload, little endian, fixed
 * layout. File descriptors travel as SCM_RIGHTS on the packets that say so. Requests carry a seq; every request
 * gets exactly one MTLD_ACK with the same seq, and (v4) the request's type in the ACK's nfds field. v4: the launcher
 * may have several requests in flight; the helper answers slot open and memory import on its control thread, the
 * others (close, release, stats, shutdown) in arrival order on its main thread, so those keep their order.
 *
 * Bulk data never crosses the socket: rings, fence pages and guest buffers live in the "GPU memfd", which the helper
 * maps segment by segment, only where the launcher says (DESIGN.md 5.1). Doorbells are eventfds.
 * GPU memfd: an abstract (fd, offset) space. Today it is the guest RAM memfd (offset = pa - ram_phys_base, runtime
 * P-MTL5 answer); planned: a dedicated GPU memory window with its own memfd, so the helper holds no guest RAM. Nothing
 * in the helper depends on which one it is.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef XNU_UM_METALD_PROTO_H
#define XNU_UM_METALD_PROTO_H

#include <stdint.h>

#define MTLD_VERSION    4u   /* 2: mtld_config.xlat_dir, mtld_ready.caps, M3 stats; 3: mtld_config.cache_dir;
                                4 (P-MTL-KA): several requests in flight, ACK nfds = the request's type */
#define MTLD_CTL_FD     3            /* the socketpair end, in the helper */
#define MTLD_MAX_MSG    4096u        /* packet size limit both ways */
#define MTLD_MAX_SEGS   ((MTLD_MAX_MSG - sizeof(struct mtld_mem_import)) / sizeof(struct mtld_seg))

enum mtld_type {
	/* helper -> launcher */
	MTLD_HELLO       = 1,   /* first packet after exec: version, pid */
	MTLD_ACK         = 2,   /* reply to every launcher request */
	MTLD_IRQ_HINT    = 3,   /* optional: helper saw a fatal slot error (the irq itself goes through the eventfd) */
	/* launcher -> helper */
	MTLD_CONFIG      = 16,  /* + SCM_RIGHTS { gpu_memfd, irq_eventfd, irq_page_memfd [, seed_dir] }; helper inits the
	                           engine, warms up, enters its sandbox, then ACKs with struct mtld_ready as payload.
	                           seed_dir only with MTLD_CFG_SEED (a helper before it refuses a fourth fd) */
	MTLD_SLOT_OPEN   = 17,  /* + SCM_RIGHTS { doorbell_eventfd } */
	MTLD_SLOT_CLOSE  = 18,  /* ACK after all GPU work of the slot finished and its mappings are gone */
	MTLD_MEM_IMPORT  = 19,  /* segments of one guest memory object (validated by the launcher) */
	MTLD_MEM_RELEASE = 20,  /* ACK after GPU work using it finished and it is unmapped: the kernel unwires after */
	MTLD_STATS       = 21,  /* ACK payload: struct mtld_stats_reply */
	MTLD_SHUTDOWN    = 22,  /* ACK, then exit(0) */
};

struct mtld_hdr {
	uint16_t type;          /* enum mtld_type */
	uint16_t nfds;          /* SCM_RIGHTS fds attached (checked against what the type expects) */
	uint32_t size;          /* whole packet, header included */
	uint32_t seq;           /* request number; ACK echoes it */
	int32_t  status;        /* ACK: 0 or -Darwin errno (same values as dev_gpu.h DE_*); requests: 0 */
};

struct mtld_hello {
	struct mtld_hdr h;
	uint32_t version;       /* MTLD_VERSION */
	uint32_t pid;
	char     engine[32];    /* informational, e.g. "vkdirect" or "metal2vulkan"; never parsed for policy */
};

#define MTLD_CFG_ROBUST   1u  /* robustBufferAccess2/robustImageAccess2 required (default on) */
#define MTLD_CFG_VALIDATE 2u  /* Vulkan validation layer (debug) */
#define MTLD_CFG_SEED     4u  /* a fourth CONFIG fd: the translation seed directory, O_RDONLY (see cache_dir) */
struct mtld_config {
	struct mtld_hdr h;
	uint64_t mem_size;          /* bytes of the GPU memfd; every mtld_seg.off + len stays below */
	uint32_t nslots;            /* slot indices < nslots */
	uint32_t threads;           /* engine CPU threads (lavapipe: LP_NUM_THREADS), = VM cpus, max 8 */
	uint64_t mem_budget;        /* total device memory the helper may allocate for all slots (private textures,
	                               shadows, staging); the UMTL validator enforces it before allocating */
	uint64_t slot_budget;       /* per slot */
	uint32_t flags;             /* MTLD_CFG_* */
	uint32_t _pad;
	char     device_match[64];  /* substring of the host device name, "" = first; same rule as --gpu device= */
	char     xlat_dir[256];     /* shader translator directory (metal2vulkan + profile.json, umtl_xlat.h); "" = none:
	                               render pipelines are refused with a reason, the M2 surface works */
	char     cache_dir[256];    /* v3: this VM's private pipeline disk cache (umtl_xlat.h uxl_start), "" = none.
	                               Never shared between VMs: it holds driver blobs (VkPipelineCache data; on lavapipe
	                               device addresses are host pointers), and one guest's broker writes what another's
	                               would read (a channel between guests).
	                               The seed (MTLD_CFG_SEED, $XNU_UM_METAL_SEED) is the one shared tier: translator
	                               outputs only (.m2v: SPIR-V, the pipeline description, refusals), never driver blobs
	                               or VkPipelineCache data. h11: a directory of packs, one immutable file per
	                               translator identity (seed-<xlatid>.m2vpack); the host operator builds one from one
	                               VM's private cache (make seed), mode 0444 in a directory nobody can write; no
	                               guest's helper writes, creates or renames anything in it (the launcher passes the
	                               directory O_RDONLY, the broker's Landlock rule for it is read-only, it opens only
	                               its own translator's pack, and reads it only after the private cache misses). Every
	                               entry passes its index SHA-256 and the same checks as a private one (key, translator
	                               identity, header, SHA-256) or is ignored. So it is not a channel between VMs: what
	                               it holds was fixed before any of them ran. */
};

#define MTLD_CAP_SHADERS 1u     /* render pipelines: translator running and the device has the shader floor */
struct mtld_ready {             /* ACK payload for MTLD_CONFIG */
	char     device_name[64];
	uint32_t vendor_id, device_id;
	uint64_t device_local_bytes;
	uint32_t caps;              /* MTLD_CAP_* (planned: compute, dma-buf export) */
	uint32_t _pad;
};

/* One slot's own guest range: the status (fence) page and its two rings, exactly the UMGPU slot window
   (dev_gpu.h: slot_offset + s*slot_size). The helper maps [off, off+len) and nothing else of the shm. */
struct mtld_slot_open {
	struct mtld_hdr h;
	uint32_t slot;
	uint32_t pid;               /* guest pid, logs only */
	uint64_t off;               /* GPU memfd offset of the slot window (page aligned) */
	uint64_t len;               /* window length (page multiple) */
	uint32_t cmd_off, resp_off; /* ring headers, from the window start */
	uint32_t cmd_size, resp_size; /* ring data bytes (powers of two); data follows each 256-byte header. Taken from
	                               here, never from the guest-writable ring headers */
};

/* irq_page_memfd: one host-only page (not guest RAM), shared by launcher and helper */
struct mtld_irq_page {
	volatile uint64_t pending;  /* helper: __atomic_fetch_or(1 << slot); launcher: __atomic_exchange(0) */
	volatile uint64_t dead;     /* helper sets 1 before exiting on a fatal engine error */
};

struct mtld_slot_close { struct mtld_hdr h; uint32_t slot; uint32_t _pad; };

struct mtld_seg { uint64_t off; uint64_t len; };   /* page aligned; inside [0, mem_size) */
#define MTLD_MEMF_COHERENT 1u   /* = UMGPU_MEMF_COHERENT */
#define MTLD_MEMF_READONLY 2u   /* = UMGPU_MEMF_READONLY: helper maps PROT_READ */
#define MTLD_MEMF_MORE     0x100u /* more segments of the same object follow in the next MEM_IMPORT */
struct mtld_mem_import {
	struct mtld_hdr h;
	uint32_t slot;
	uint32_t id;                /* the UMGPU memory object id, as UMTL records name it (umtl_buffer_create.mem) */
	uint64_t size;              /* whole object, all packets */
	uint32_t flags;             /* MTLD_MEMF_* */
	uint32_t nsegs;             /* in this packet, <= MTLD_MAX_SEGS */
	struct mtld_seg segs[];
};

struct mtld_mem_release { struct mtld_hdr h; uint32_t slot; uint32_t id; };

struct mtld_stats_reply {       /* ACK payload for MTLD_STATS: sum over slots of struct umtl_stats, plus process */
	uint64_t doorbells, wakeups_idle, records, record_bytes, commits, completions;
	uint64_t host_copy_bytes, gpu_copy_bytes, gpu_busy_ns, gpu_wait_ns, irqs;
	uint64_t mapped_bytes, device_bytes, rss_bytes;
	uint64_t draws, draws_skipped, inline_bytes, xlat_ns, xlat_count;   /* v2 */
};

/*
 * Ordering rules (what makes the guest's kring_done safe):
 *  - SLOT_OPEN is ACKed before the launcher completes the kernel's K_SLOT_OPEN; doorbells before that are dropped.
 *  - MEM_IMPORT is ACKed after the helper mapped every segment; UMTL records naming the id may follow at once.
 *  - MEM_RELEASE and SLOT_CLOSE are ACKed only after the helper's GPU work that may touch the memory completed and
 *    the mappings are gone. The launcher completes the kernel record only after the ACK.
 *  - Completion: the helper stores timeline[i] (seq_cst), then reads the status page's waiters; if nonzero, or on a
 *    slot error, it ORs (1 << slot) into irq_page.pending and then adds 1 to irq_eventfd (a wakeup only: eventfd
 *    counts add, they do not OR). The launcher wakes, exchanges pending with 0, ORs those bits into the shm header's
 *    irq_slots and raises the irq. The helper never maps the shm header.
 *  - The helper consumes the command ring itself: it spins briefly after work, then sets consumer_sleeping and
 *    blocks on the doorbell eventfd (and the control socket).
 *  - If the helper dies, the launcher marks every open MTL slot error = -EIO (status page) and raises their irqs;
 *    guest Metal sees a device-lost error. No restart in v1.
 */

#endif
