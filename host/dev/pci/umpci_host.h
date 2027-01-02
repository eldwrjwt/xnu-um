/* xnu-um host: the host half of one generic PCI slot, what the pci_mmio / pci_msi_take / pci_slot_info ops call
 * (pcislot_module.c). Device-neutral.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UMPCI_HOST_H
#define UMPCI_HOST_H
#include <pthread.h>
#include <stdint.h>
#include <sys/types.h>
#include "umpci_wire.h"

struct um_helper;                       /* core/um_helper.h (UMPCI_USE_HELPER builds) */
#define UMPCI_PROTO_OURS 0              /* the slot's own protocol (umpci_wire.h); the default */
#define UMPCI_PROTO_VFU  1              /* vfio-user (vfu_wire.h, umpci_vfu.c) */
#define UMPCI_VFU_MAX_IOEV 16
#define UMPCI_VFU_STG 512               /* a reply up to this size is read with one recvmsg (umpci_vfu.c) */
#define UMPCI_VECTOR_GONE 0xffffffffu   /* on_msi's vector when the slot has died (no vector bit is set) */
struct umpci_ioev {                     /* one ioeventfd the device offered (vfio-user) */
	uint32_t bar, size, datamatch;
	uint64_t off, data;
	int fd;
};
struct umpci_slot {
	int sock;                       /* standalone: SOCK_SEQPACKET, our end of the socketpair */
	pid_t pid;                      /* the device process */
	struct um_helper *helper;       /* UMPCI_USE_HELPER: the runtime's sandboxed spawn, its supervisor reads */
	int have_hello, hello_rc;       /* UMPCI_USE_HELPER: HELLO arrived (on the supervisor), its check result */
	pthread_cond_t hello_cv;
	struct umpci_hello hello;
	void *memfd_map;                /* the device's memfd, mapped shared (BAR hello.memfd_bar), or NULL */
	uint64_t memfd_len;
	uint64_t memfd_off;             /* the BAR's offset in the memfd (vfio-user's region offset; 0 for HELLO's) */
	int memfd;                      /* the host's own copy of the device's memfd (close-on-exec), or -1 */
	uint32_t punched;               /* the device ended and the memfd was emptied (set once, after the two below) */
	uint32_t bar2_offered;          /* set by the slot module once the memory BAR is attached and offered */
	uint32_t host_exit;             /* the host is exiting (umpci_slot_end_at_exit): no emptying, no lines */
	uint64_t kib_at_death, kib_after_punch; /* its pages in KiB (st_blocks) just before and just after that */
	uint64_t size_at_death;         /* its st_size then (no GROW seal is required: may exceed the BAR) */
	uint32_t dying;                 /* taken once by the first to mark the slot dead; it writes dead_why, then dead */
	volatile uint32_t dead;         /* set once; then reads are all-ones and writes dropped */
	char dead_why[64];              /* whole once dead is seen */
	uint64_t pending;               /* MSI vectors raised, not taken yet (one bit each, <= 64) */
	uint64_t msi_messages;          /* MSI messages received (before merging into pending) */
	/* the host's kick, after the bit is set; once more with vector UMPCI_VECTOR_GONE, no bit, when the slot dies
	   while the device runs (slot_die), so the guest's bridge finds the slot gone without an access */
	void (*on_msi)(struct umpci_slot *, uint32_t vector, void *ctx);
	void *on_msi_ctx;
	uint32_t limit_ms;              /* one access's limit from its turn (0 = UMPCI_ACCESS_LIMIT_MS); set before use */
	uint64_t max_turn_ns, max_answer_ns;    /* longest turn wait and longest send-to-answer so far (under lock) */
	pthread_t reader;
	/* One access at a time, from its seq to its answer, in arrival order (the condvar wait lets go of `lock`, so
	   `lock` alone would let a second vCPU take over want_seq). A ticket, not a mutex: a plain mutex lets one thread
	   starve past the deadline under 4-way contention and kills a healthy slot. */
	uint64_t ticket_next, ticket_serving;
	pthread_cond_t turn;
	pthread_mutex_t lock;           /* tickets and the answer fields; held only briefly, never across a send */
	pthread_cond_t answered;
	uint64_t next_seq, want_seq, answer_val;
	int have_answer;
	int gpu;                        /* opened with gpu=1: the dummy device's HELLO is refused */
	/* vfio-user (proto UMPCI_PROTO_VFU; umpci_vfu.c). s->hello is built from its start, then checked as ours. */
	int proto;
	int vsock;                      /* SOCK_STREAM, our end (the device's is its fd 4), or -1 */
	int vwake;                      /* eventfd that wakes the reader (its poll set changed, or close) */
	pthread_t vreader;
	int vreader_on;
	pthread_mutex_t vsend_lock;     /* R2: one whole message at a time */
	void *vbuf;                     /* the reader's message buffer (VFU_MSG_MAX) */
	uint8_t vstg[UMPCI_VFU_STG];    /* the reader's first read of a message; vcarry: bytes of the next one left in it */
	uint32_t vcarry;
	uint32_t vexp;                  /* the awaited reply's exact size when known (REGION_READ/WRITE), else 0 */
	uint32_t want_cmd;              /* the outstanding command, with want_seq (its id is the low 16 bits) */
	void *vrbuf;                    /* where its reply payload goes, at most vrmax bytes; vrlen, vrerr: what came */
	uint32_t vrmax, vrlen, vrerr, vfu_err;
	int *vrf, vrf_max, vnrf;        /* fds with the reply */
	uint64_t posted_seq, replied_seq; /* R1: the last posted message, the last message whose reply came */
	int virqfd[UMPCI_MAX_VECTORS];  /* our interrupt eventfds (SET_IRQS); the reader polls them */
	uint32_t virqs;
	struct umpci_ioev ioev[UMPCI_VFU_MAX_IOEV];
	uint32_t nioev;
	uint32_t msix_n, msix_bar, msix_table_off, msix_pba_bar, msix_pba_off;
	uint32_t msix_tab[UMPCI_MAX_VECTORS * 4]; /* the MSI-X table, emulated here (stored; delivery is the pending mask) */
	uint16_t cfg_cmd;               /* the command register as last written (bus master, R5) */
	uint64_t db_eventfd, db_msg;    /* doorbell-shaped writes sent as a signal / as a message (R1 fallback) */
	uint64_t dma_refused;           /* DMA_READ/WRITE the device asked for, refused */
	/* pic=1 (include/um/picture.h): the picture memfd (close-on-exec) and the host's RW shared mapping of it, or -1
	   and NULL. Made before the device starts, given to it as its fd 5; after a good open they stay for the host's
	   lifetime (the display reads the mapping), also when the device ends. pic_efd: the eventfd (close-on-exec,
	   non-blocking) the device wakes the display with, its fd 6, or -1; pic_hefd: the one the display wakes the device
	   with (frames), its fd 7, or -1. */
	int pic_fd, pic_efd, pic_hefd;
	void *pic_map;
	uint64_t ram_given;             /* bytes of guest RAM the device took in its DMA_MAP (opts ram_len), else 0 */
};

/* Every device runs in a minimal root (the runtime's um_helper_root: its executable, the library directories,
   /etc/ld.so.cache, the Vulkan ICD directory, drirc.d, /dev/null; nothing else). gpu = 1 is the real GPU device only:
   it adds one render node /dev/dri/renderD<N> (DRM major 226, minor >= 128; never card* or KMS) and /dev/udmabuf (misc
   major 10) when the host has them, RLIMIT_NOFILE 4096 instead of 64, and that node's sysfs entries read-only:
   /sys/dev/char/226:<N>, the PCI device directory it resolves to, /sys/class/drm/renderD<N>. Off by default; never
   for the dummy device. */
struct umpci_open_opts {
	int gpu;
	const char *render;             /* gpu only: the render node; NULL: the lowest /dev/dri/renderD<N> present */
	int proto;                      /* UMPCI_PROTO_OURS (0) or UMPCI_PROTO_VFU */
	uint32_t start_ms;              /* vfio-user: the whole start's deadline (R6); 0 = 2000 */
	const char *cache;              /* NULL, or the device's one writable directory (um_helper.h rw_dir), at /cache */
	const char *drv;                /* NULL, or one more read-only directory (um_helper.h ro_dir), at its own path */
	int wsl;                        /* gpu only: WSL2's /dev/dxg and its two library folders (umpci_wsl.h); 0: off */
	int pic;                        /* vfio-user only: the picture memory as the device's fd 5 (picture.h); 0: off */
	/* Guest RAM for the device (off: ram_len 0, the default). vfio-user with gpu only, else the open is refused
	   (-EINVAL). The start sends one DMA_MAP right after VERSION: guest-physical [ram_pa, ram_pa + ram_len) is file
	   ram_fd from ram_off, readable and writable, never executable (flags READ_OK | WRITE_OK, nothing else), with
	   ram_fd itself. The device holds that file from then on: it can read and write everything in it. A device that
	   refuses the map ends the start (-EPROTO). No DMA_UNMAP is ever sent; the map ends with the device. */
	int ram_fd;
	uint64_t ram_pa, ram_off, ram_len;
};

/* Starts `argv[0]` with the slot's socket as fd 3, takes its HELLO and memfd. 0, or -errno (slot left empty; also when
   the slot died between a good HELLO and the return). The memfd: sealed F_SEAL_SHRINK and F_SEAL_SEAL, not
   F_SEAL_WRITE or F_SEAL_FUTURE_WRITE, on tmpfs (no hugetlbfs), at least the BAR's size. A good one is kept (s->memfd)
   until close. When the device has ended (exited and reaped, never before: a live device would write pages back), the
   reader (standalone) or the helper's supervisor empties the whole file (punch, its size at that moment): every mapping
   then reads zeros, nothing is unmapped, no SIGBUS. Never on a vCPU. */
int umpci_slot_open(struct umpci_slot *s, char *const argv[]);
/* The same with options (o NULL: as umpci_slot_open). A render= that is not a render node refuses the open. */
int umpci_slot_open_opts(struct umpci_slot *s, char *const argv[], const struct umpci_open_opts *o);
/* Register read: from its turn, waits at most the slot's limit; all-ones on a dead slot or past it (which kills it). */
uint64_t umpci_read(struct umpci_slot *s, uint32_t bar, uint64_t off, uint32_t size);
/* Posted register or doorbell write; dropped on a dead slot. */
void umpci_write(struct umpci_slot *s, uint32_t bar, uint64_t off, uint32_t size, uint64_t val);
/* pci_mmio's form: one access; 0, or -UMPCI_ENXIO on a dead slot (this access included: a read then gives
   all-ones in *val, a write is dropped). write = 1: *val is the value to write. */
#define UMPCI_ENXIO 6           /* Darwin and Linux agree */
int64_t umpci_mmio(struct umpci_slot *s, uint32_t bar, uint64_t off, uint32_t size, uint64_t *val, int write);
/* vfio-user only (else -ENOTSUP): config space, 256 bytes, an access like any other (turn, limit; R5); writes wait.
   0, -EINVAL (size or offset), -UMPCI_ENXIO (dead). */
int64_t umpci_cfg_read(struct umpci_slot *s, uint32_t off, uint32_t size, uint64_t *val);
int64_t umpci_cfg_write(struct umpci_slot *s, uint32_t off, uint32_t size, uint64_t val);
/* vfio-user only: DEVICE_RESET (R7: never together with a config FLR). Past 2000 ms the slot dies, logged by name.
   0, -EIO (the device refused), -UMPCI_ENXIO (dead). */
int64_t umpci_reset(struct umpci_slot *s);
/* The start check: 1 when limit_ms is 1..UMPCI_TURNS_MAX_MS and ncpus x limit_ms <= UMPCI_TURNS_MAX_MS. */
int umpci_limit_ok(uint32_t ncpus, uint32_t limit_ms);
/* The pending vectors, cleared in one atomic exchange. The kick (on_msi) fires only when a bit lands in an empty mask,
   so the consumer MUST take once right after EVERY registration of its line handler (also after a stop and restart):
   a kick that found no handler leaves the mask nonzero, and no later vector kicks until somebody takes. Once the
   slot is dead every take answers 0, so the take after the death kick (UMPCI_VECTOR_GONE) is empty. */
uint64_t umpci_msi_take(struct umpci_slot *s);
/* The memfd's pages in KiB now (st_blocks), 0 without one. Note that reading a hole through a shared mapping
   allocates the page. */
uint64_t umpci_mem_kib(const struct umpci_slot *s);
/* Ends the slot: BYE, close, reap. Safe on a dead slot. Install time (or test) only: never while a vCPU may still be in
   umpci_read/write/mmio or the host may call umpci_msi_take (the slot memory and the helper go away). */
void umpci_slot_close(struct umpci_slot *s);
/* UMPCI_USE_HELPER, at host exit (the slot module's exit report): marks the slot dead, tells the device to leave
   (BYE, or the end of the vfio-user stream) and waits up to wait_ms for it to end by itself. Nothing is freed or
   unmapped and the memory BAR is not emptied: vCPUs may still touch it until _exit, and the host's memory goes
   with it. 2: the device had ended before; 1: it ended in time; 0: not in time (PDEATHSIG ends it with the host);
   -1: no device. */
int umpci_slot_end_at_exit(struct umpci_slot *s, uint32_t wait_ms);

/* ---- pci_slot_info (hostops.h) ---- */
#include <um/hostops.h>
/* The host's full info from the slot's HELLO and the host's own placement (windows below 4 GiB, its irq line). */
void umpci_info_build(const struct umpci_slot *s, uint64_t mem32_base, uint64_t mem32_len, uint64_t pref_base,
    uint64_t pref_len, uint64_t memfd_pa, uint32_t irq_line, struct um_pci_slot_info *out);
/* The size rule: out->size is the caller's buffer; below 144 -> -EINVAL (nothing written); else copies
   min(out->size, sizeof(*src)) bytes and sets out->size to that many. 0 or -EINVAL. */
int64_t umpci_info_copy(const struct um_pci_slot_info *src, struct um_pci_slot_info *out);
#endif
