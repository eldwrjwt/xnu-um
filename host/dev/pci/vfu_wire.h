/* xnu-um host: vfio-user wire constants and layouts, written from the public protocol specification
 * (docs/devel/vfio-user.rst in QEMU; no code copied). Used by the slot's client (umpci_vfu.c); a device's server may
 * use it too. Little-endian, packed as the spec lays them out; every struct is checked by size below.
 * Transport: one AF_UNIX SOCK_STREAM socketpair (no path, no listening socket); fds travel as SCM_RIGHTS attached to the
 * first byte of the message they belong to.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef VFU_WIRE_H
#define VFU_WIRE_H
#include <stdint.h>

#define VFU_VERSION_MAJOR 0
#define VFU_VERSION_MINOR 2
#define VFU_MAX_FDS       8          /* max_msg_fds both sides offer */
#define VFU_MAX_XFER      (1u << 20) /* max_data_xfer_size */
#define VFU_MSG_MAX       (VFU_MAX_XFER + 4096u) /* largest whole message either side accepts (header included) */

enum vfu_cmd {
	VFU_CMD_VERSION = 1,
	VFU_CMD_DMA_MAP = 2,
	VFU_CMD_DMA_UNMAP = 3,
	VFU_CMD_DEVICE_GET_INFO = 4,
	VFU_CMD_DEVICE_GET_REGION_INFO = 5,
	VFU_CMD_DEVICE_GET_REGION_IO_FDS = 6,
	VFU_CMD_DEVICE_GET_IRQ_INFO = 7,
	VFU_CMD_DEVICE_SET_IRQS = 8,
	VFU_CMD_REGION_READ = 9,
	VFU_CMD_REGION_WRITE = 10,
	VFU_CMD_DMA_READ = 11,
	VFU_CMD_DMA_WRITE = 12,
	VFU_CMD_DEVICE_RESET = 13,
};

/* header flags */
#define VFU_F_TYPE_MASK 0xfu
#define VFU_F_COMMAND   0x0u
#define VFU_F_REPLY     0x1u
#define VFU_F_NO_REPLY  0x10u
#define VFU_F_ERROR     0x20u

struct vfu_hdr {
	uint16_t id;      /* the reply carries the command's id */
	uint16_t cmd;
	uint32_t size;    /* the whole message, header included */
	uint32_t flags;
	uint32_t error;   /* errno in an error reply */
};

struct vfu_version {
	uint16_t major, minor;
	/* followed by a NUL-terminated JSON object */
};

/* GET_INFO */
#define VFU_DEV_FLAG_RESET 1u
#define VFU_DEV_FLAG_PCI   2u
struct vfu_dev_info {
	uint32_t argsz, flags, num_regions, num_irqs;
};

/* region indices (PCI) */
#define VFU_REGION_BAR0   0u
#define VFU_REGION_ROM    6u
#define VFU_REGION_CONFIG 7u
#define VFU_REGION_VGA    8u
#define VFU_REGIONS       9u
#define VFU_REGION_READ   1u
#define VFU_REGION_WRITE  2u
#define VFU_REGION_MMAP   4u
#define VFU_REGION_CAPS   8u
struct vfu_region_info {
	uint32_t argsz, flags, index, cap_offset;
	uint64_t size, offset;    /* offset: into the fd sent with the reply (MMAP) */
};

/* GET_REGION_IO_FDS */
#define VFU_IOFD_TYPE_IOEVENTFD 0u
#define VFU_IOFD_DATAMATCH      1u
#define VFU_IOFD_PIO            2u
struct vfu_region_io_fds_req {
	uint32_t argsz, flags, index, count;
};
struct vfu_ioeventfd {
	uint64_t offset, size;
	uint32_t fd_index, type, flags, pad;
	uint64_t datamatch;
};

/* IRQs */
#define VFU_IRQ_INTX 0u
#define VFU_IRQ_MSI  1u
#define VFU_IRQ_MSIX 2u
#define VFU_IRQ_ERR  3u
#define VFU_IRQ_REQ  4u
#define VFU_IRQS     5u
#define VFU_IRQ_INFO_EVENTFD    1u
#define VFU_IRQ_INFO_MASKABLE   2u
#define VFU_IRQ_INFO_AUTOMASKED 4u
#define VFU_IRQ_INFO_NORESIZE   8u
struct vfu_irq_info {
	uint32_t argsz, flags, index, count;
};
#define VFU_IRQ_SET_DATA_NONE      0x01u
#define VFU_IRQ_SET_DATA_BOOL      0x02u
#define VFU_IRQ_SET_DATA_EVENTFD   0x04u
#define VFU_IRQ_SET_ACTION_MASK    0x08u
#define VFU_IRQ_SET_ACTION_UNMASK  0x10u
#define VFU_IRQ_SET_ACTION_TRIGGER 0x20u
struct vfu_irq_set {
	uint32_t argsz, flags, index, start, count;
};

/* REGION_READ / REGION_WRITE: this, then the data (write request, read reply) */
struct vfu_region_access {
	uint64_t offset;
	uint32_t region, count;
};

/* DMA_READ / DMA_WRITE (server -> client): this, then the data (write request, read reply) */
struct vfu_dma_access {
	uint64_t address, count;
};

/* DMA_MAP / DMA_UNMAP */
#define VFU_DMA_READ_OK  1u
#define VFU_DMA_WRITE_OK 2u
struct vfu_dma_map {
	uint32_t argsz, flags;
	uint64_t offset, address, size;
};

_Static_assert(sizeof(struct vfu_hdr) == 16 && sizeof(struct vfu_dev_info) == 16 &&
    sizeof(struct vfu_region_info) == 32 && sizeof(struct vfu_region_io_fds_req) == 16 &&
    sizeof(struct vfu_ioeventfd) == 40 && sizeof(struct vfu_irq_info) == 16 && sizeof(struct vfu_irq_set) == 20 &&
    sizeof(struct vfu_region_access) == 16 && sizeof(struct vfu_dma_access) == 16 &&
    sizeof(struct vfu_dma_map) == 32, "vfio-user layouts as the spec");

#endif
