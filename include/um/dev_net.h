/*
 * xnu-um "net0" device protocol: Ethernet frames between the guest NIC driver (drivers/UMNet) and the host network
 * backend (host/backends/net: a user-mode NAT stack, libslirp, outbound only).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Status: v2.1. Host side: host/backends/net (unit-tested by tests/net). Guest side: drivers/UMNet.
 * v2.1 (vs 2.0, compatible: a 2.0 guest acks nothing and keeps MTU 1500): a large-MTU link (mtu up to 65520, an RX
 * frame spans several pool buffers: UMNET_F_RX_MRG) and checksum offload in both directions (UMNET_F_CSUM). The guest
 * acks the features it uses in guest_features; the host uses one only once the guest has acked it.
 * v2 (vs 1.0): RX buffers are a pool the guest lends to the host through a fill ring (so the guest can hand a filled
 * buffer to its network stack without copying and return it later, in any order), and TX frames may be described by
 * guest-physical segments (UMNET_F_TX_SG) instead of being copied into the slot.
 *
 * The device exists only when the host runs with `--net ...` (networking is off by default). dev_open("net0") fails
 * with ENXIO (-6) otherwise. Single open: a second open returns EBUSY (-16).
 *
 * Shared memory (um_dev_info.shm_pa / shm_size from ops->dev_open("net0"); host-initialised on every open):
 *   0                struct umnet_shm (header, control words, the ring indices)
 *   tx.desc_offset   struct umnet_desc[tx.nslots]   guest-written
 *   rx.desc_offset   struct umnet_desc[rx.nslots]   host-written
 *   fill.desc_offset uint32_t[fill.nslots]          guest-written: RX buffer ids lent to the host
 *   tx.buf_offset    tx.nslots buffers of tx.slot_size bytes; buffer i at buf_offset + i * slot_size
 *   rx.buf_offset    fill.nslots RX buffers of rx.slot_size bytes (the pool; buffer id i at buf_offset + i * slot_size)
 * A buffer holds one Ethernet frame starting at its first byte: destination MAC, source MAC, ethertype, payload.
 * No FCS, no padding requirement (the host pads nothing and accepts runts >= 14 bytes), at most max_frame bytes.
 * A TX frame longer than tx.slot_size must use UMNET_DESC_SG. An RX frame longer than rx.slot_size is delivered only
 * to a guest that acked UMNET_F_RX_MRG (else the host drops it, rx_dropped).
 * All buffers are 16 KiB aligned in guest-physical memory and never straddle a 2 KiB boundary.
 *
 * Rings: prod and cons are free-running uint32 counters; slot = counter & (nslots - 1); the ring is full when
 * prod - cons == nslots, empty when prod == cons. Each side writes only its own counter, with release order after
 * the slot contents, and reads the other side's with acquire order.
 *   TX (guest -> host): the guest fills desc (and buffer) of slot tx.prod, increments tx.prod, then calls
 *       dev_notify(dev_id, UMNET_QUEUE_TX). The host consumes, increments tx.cons, and ORs UMNET_IRQ_TXDONE into
 *       irq_status. A guest that found the ring full enables UMNET_IRQ_TXDONE in irq_mask and waits.
 *       desc.flags 0: the frame is in the slot's buffer. desc.flags UMNET_DESC_SG (only if the host advertises
 *       UMNET_F_TX_SG): the slot's buffer holds desc.nseg struct umnet_seg (1..UMNET_MAX_SEGS) whose guest-physical
 *       ranges, in order, make up the frame; their lengths add up to desc.len. The host copies the frame out of
 *       guest memory before it increments tx.cons, so the guest may free (reuse) that memory once tx.cons has passed
 *       the slot. Segments outside guest RAM make the host drop the frame (tx_dropped).
 *   RX (host -> guest): the guest lends buffers by writing their ids into fill slot fill.prod and incrementing
 *       fill.prod (initially it lends the whole pool). For each frame the host takes the next id from the fill ring
 *       (fill.cons++), writes the frame into that buffer, fills rx desc slot rx.prod (len, buf = id), increments
 *       rx.prod and ORs UMNET_IRQ_RX into irq_status. UMNET_F_RX_MRG (acked): a frame longer than rx.slot_size takes
       k = ceil(len / slot_size) consecutive rx descs, each with its own buffer and the length of its piece; all but
       the last have UMNET_DESC_MORE, and the host moves rx.prod past all k at once (the guest never sees part of a
       frame). The guest consumes rx descs (rx.cons++) right away; the buffer
 *       stays the guest's until it lends it again, in any order. Without a free rx desc or a lent buffer the host
 *       keeps a small backlog and sets rx_need_fill; the guest then calls dev_notify(dev_id, UMNET_QUEUE_RX) after
 *       consuming descs or lending buffers (calling it after every drain is fine).
 * Interrupts: the host raises the device's irq line when it sets a bit in irq_status that was clear and that bit
 *   is enabled in irq_mask. The guest clears bits with an atomic AND (~bits), with a full barrier, and only then
 *   drains the ring, so a frame produced meanwhile raises a new interrupt. After writing irq_mask the guest calls
 *   dev_notify(dev_id, UMNET_QUEUE_CTRL) and rechecks the rings itself.
 * Control: RX frames are delivered only while `enable` == 1 (the guest's interface is up); otherwise the host drops
 *   them (rx_dropped). Write guest_features before enable, then dev_notify(UMNET_QUEUE_CTRL).
 * Checksums (UMNET_F_CSUM, acked): a TX desc with UMNET_DESC_CSUM carries an IPv4 or IPv6 (no extension headers)
 *   TCP or UDP frame whose L4 checksum field holds the folded pseudo-header sum (what BSD stacks leave for checksum
 *   hardware: CSUM_TCP/UDP, CSUM_TCPIPV6/UDPIPV6); the host completes it over the L4 header and payload. The IPv4 header
 *   checksum is always the guest's. RX descs with UMNET_DESC_DATA_VALID (first desc of a frame): the frame was built by
 *   the host's NAT stack, whose IP and TCP/UDP checksums are correct; the guest may skip verifying them.
 */
#ifndef UM_DEV_NET_H
#define UM_DEV_NET_H

#include <stdint.h>

#define UMNET_DEV_TYPE     0x3054454eu  /* 'NET0' */
#define UMNET_MAGIC        0x54454e55u  /* "UNET" */
#define UMNET_VERSION      0x00020001u  /* 2.1 */
#define UMNET_SLOT_SIZE    2048u
#define UMNET_MAX_FRAME    1514u        /* 14-byte header + MTU 1500, no FCS (the frame limit without UMNET_F_RX_MRG) */
#define UMNET_MTU_MAX      65520u       /* largest mtu a host advertises (libslirp's if_mtu limit is 65521) */
#define UMNET_MAX_FRAME_MAX (UMNET_MTU_MAX + 14u)
#define UMNET_MIN_FRAME    14u

/* dev_notify queues */
#define UMNET_QUEUE_TX     0u           /* guest produced TX frames */
#define UMNET_QUEUE_RX     1u           /* guest freed RX slots */
#define UMNET_QUEUE_CTRL   2u           /* guest changed enable / irq_mask */
#define UMNET_NQUEUES      3u

/* irq_status / irq_mask bits */
#define UMNET_IRQ_RX       1u
#define UMNET_IRQ_TXDONE   2u
#define UMNET_IRQ_LINK     4u           /* link_status changed */

/* link_status bits */
#define UMNET_LINK_UP      1u

/* features (host-advertised in features; the guest acks the ones it uses in guest_features); no TSO, no VLAN tags */
#define UMNET_F_NONE       0u
#define UMNET_F_TX_SG      1u           /* TX descs may use UMNET_DESC_SG (needs no ack) */
#define UMNET_F_RX_MRG     2u           /* v2.1: RX frames up to max_frame over several descs (UMNET_DESC_MORE) */
#define UMNET_F_CSUM       4u           /* v2.1: UMNET_DESC_CSUM on TX, UMNET_DESC_DATA_VALID on RX */

/* desc.flags */
#define UMNET_DESC_SG      1u           /* TX: the slot buffer holds desc.nseg struct umnet_seg */
#define UMNET_DESC_MORE    2u           /* RX (UMNET_F_RX_MRG): the frame continues in the next desc */
#define UMNET_DESC_CSUM    4u           /* TX (UMNET_F_CSUM): the host completes the L4 checksum */
#define UMNET_DESC_DATA_VALID 8u        /* RX (UMNET_F_CSUM): IP and L4 checksums are known to be correct */

#define UMNET_MAX_SEGS     128u         /* v2.0: 64; a 2 KiB TX slot holds 128 segments */

struct umnet_desc {
	uint32_t len;                    /* frame length in bytes */
	uint16_t flags;                  /* UMNET_DESC_* */
	uint16_t nseg;                   /* TX with UMNET_DESC_SG: number of segments */
	uint32_t buf;                    /* RX: id of the pool buffer holding the frame */
	uint32_t _reserved;
};                                   /* 16 bytes */

struct umnet_seg {
	uint64_t pa;                     /* guest-physical address */
	uint32_t len;
	uint32_t _reserved;
};

struct umnet_ring {
	/* host-initialised, read-only for the guest */
	uint32_t nslots;                 /* power of two */
	uint32_t slot_size;              /* UMNET_SLOT_SIZE (fill: 4) */
	uint32_t desc_offset;            /* shm offset of struct umnet_desc[nslots] (fill: uint32_t[nslots]) */
	uint32_t buf_offset;             /* shm offset of buffer 0 (fill: 0) */
	uint32_t _pad0[12];
	volatile uint32_t prod;          /* TX, fill: guest-written; RX: host-written */
	uint32_t _pad1[15];
	volatile uint32_t cons;          /* TX, fill: host-written; RX: guest-written */
	uint32_t _pad2[15];
};                                   /* 192 bytes: the counters sit in separate 64-byte lines */

struct umnet_shm {
	/* host-initialised, read-only for the guest */
	uint32_t magic, version, header_size, shm_size;
	uint8_t  mac[6];                 /* the guest NIC's address (locally administered) */
	uint16_t mtu;                    /* the link MTU (1500 .. UMNET_MTU_MAX); above 1500 needs UMNET_F_RX_MRG acked */
	uint32_t max_frame;              /* mtu + 14 */
	uint32_t features;               /* UMNET_F_* */
	uint32_t _pad0[8];
	char     name[32];               /* backend name, e.g. "slirp 4.8.0" */
	uint32_t _pad_name[8];

	/* guest-written (offset 128) */
	volatile uint32_t enable;        /* 1: deliver RX frames */
	volatile uint32_t irq_mask;      /* UMNET_IRQ_* the guest wants as interrupts */
	volatile uint32_t guest_features;/* v2.1: UMNET_F_* the guest uses (0 from a 2.0 guest) */
	uint32_t _pad1[13];

	/* host-written (offset 192) */
	volatile uint32_t irq_status;    /* UMNET_IRQ_* pending (guest clears with atomic AND) */
	volatile uint32_t link_status;   /* UMNET_LINK_* */
	volatile uint64_t rx_frames, rx_dropped;   /* delivered / dropped (disabled, backlog full) */
	volatile uint64_t tx_frames, tx_dropped;   /* consumed / dropped (malformed, policy filter) */
	volatile uint32_t rx_need_fill;  /* 1: frames are waiting for rx descs / lent buffers (backlog) */
	uint32_t _pad2[5];

	struct umnet_ring tx;            /* offset 256 */
	struct umnet_ring rx;            /* offset 448 */
	struct umnet_ring fill;          /* offset 640: RX buffer ids lent by the guest */
	uint64_t reserved[8];
};                                   /* 896 bytes */

#endif /* UM_DEV_NET_H */
