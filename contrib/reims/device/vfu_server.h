/* A small vfio-user device server, written from the public protocol specification (vfu_wire.h, the slot's own
 * header in host/dev/pci); not libvfio-user. One thread: vfu_run() polls the socket and the ioeventfds and calls the
 * device's callbacks; nothing else in the device may send on the socket.
 * What it serves: VERSION 0.2, DEVICE_GET_INFO (PCI, reset), DEVICE_GET_REGION_INFO (with the fd of a mappable
 * region), DEVICE_GET_REGION_IO_FDS, DEVICE_GET_IRQ_INFO, DEVICE_SET_IRQS (MSI-X or MSI eventfds, trigger),
 * REGION_READ/WRITE (No_reply honoured), DEVICE_RESET. DMA_MAP and DMA_UNMAP are answered ENOTSUP by vfu_run; a
 * device that takes guest RAM takes its one DMA_MAP before, with vfu_take_dma. Config space (region 7, 256 bytes) is
 * emulated here: ids, class, command/status, BAR sizing, one MSI-X capability.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef VFU_SERVER_H
#define VFU_SERVER_H
#include <stdint.h>
#include "vfu_wire.h"

#define VFU_SRV_MAX_IOEV 8u
#define VFU_SRV_MAX_VEC  64u

struct vfu_dev;
/* one BAR (index 0..5). size 0: none. Accesses are 1, 2, 4 or 8 bytes, aligned (larger requests are split). */
struct vfu_bar {
	uint64_t size;
	uint32_t pci_flags;     /* the BAR register's low bits: 0x8 prefetchable, 0x4 64-bit (memory BARs only) */
	int fd;                 /* >= 0: mappable (MMAP), the fd sent with its region info, at fd_offset */
	uint64_t fd_offset;
	uint64_t (*read)(struct vfu_dev *d, uint32_t bar, uint64_t off, uint32_t size);   /* may be NULL: zeros */
	void (*write)(struct vfu_dev *d, uint32_t bar, uint64_t off, uint32_t size, uint64_t val); /* may be NULL */
};
/* one ioeventfd the server creates and offers: a write of `size` bytes at `off` in `bar` (and, with datamatch, of
   value `data`) may come as a signal on it instead of a REGION_WRITE; fire() then runs with the count read */
struct vfu_ioev {
	uint32_t bar;
	uint64_t off;
	uint32_t size;
	int datamatch;
	uint64_t data;
	int fd;                 /* filled by vfu_init */
};
struct vfu_dev {
	int sock;                               /* the stream socket (the device's end) */
	void *ctx;
	uint16_t vendor, device;
	uint32_t class_rev;                     /* class << 8 | revision */
	struct vfu_bar bar[6];
	uint32_t msix_vectors;                  /* 0: none; else an MSI-X capability, table and PBA in msix_bar */
	uint32_t msix_bar, msix_table_off, msix_pba_off;
	struct vfu_ioev ioev[VFU_SRV_MAX_IOEV];
	uint32_t nioev;
	void (*fire)(struct vfu_dev *d, uint32_t ioev, uint64_t count);
	void (*reset)(struct vfu_dev *d);       /* DEVICE_RESET; may be NULL */
	/* state (vfu_init) */
	uint8_t cfg[256];
	uint32_t bar_probe[6];                  /* the BAR registers as the client last wrote them */
	int irqfd[VFU_SRV_MAX_VEC];
	uint32_t irq_index;                     /* which index the eventfds belong to (MSI-X or MSI) */
	uint64_t irqs_dropped;                  /* vfu_irq with no eventfd set */
};

/* Guest RAM from the client: its DMA_MAP. Before vfu_init, with d->sock set: answers VERSION, then takes the next
   message, which must be one DMA_MAP with flags exactly READ_OK | WRITE_OK and one fd, a regular file holding
   [offset, offset + size), all page multiples; answers it and fills *m (the fd is the caller's from then on).
   Anything else first, or a bad map: answered with an error where it is a command, then -EPROTO (the caller does not
   start). Waits at most wait_ms for each message. 0 or -errno. */
struct vfu_dma {
	int fd;
	uint32_t flags;
	uint64_t address, size, offset;
};
int vfu_take_dma(struct vfu_dev *d, struct vfu_dma *m, int wait_ms);
/* Builds config space and the ioeventfds. 0 or -errno. */
int vfu_init(struct vfu_dev *d);
/* Serves until the client closes: 0; a broken or unknown message: -EPROTO; a socket error: -errno. */
int vfu_run(struct vfu_dev *d);
/* Signals vector v (its eventfd). 0, or -1 when the client set none (counted in irqs_dropped). The one call that
   may come from any thread (a library's own): it and SET_IRQS share a lock. */
int vfu_irq(struct vfu_dev *d, uint32_t v);
#endif
