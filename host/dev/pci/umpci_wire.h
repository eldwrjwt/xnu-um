/* xnu-um host: the slot's own first protocol between the host and one device process (proto unset). Device-neutral.
 * The slot's protocol is vfio-user (umpci_vfu.c); this one stays until it is taken out in a step of its own.
 *
 * Transport: one SOCK_SEQPACKET unix socket per slot, a socketpair the host makes and hands the device as fd 3
 * (no path, no listening socket; a path variant would be 0600 in the run dir). One message = one struct umpci_msg.
 * The device's first message is HELLO, carrying its BAR sizes and, as SCM_RIGHTS, the memfd behind BAR2 (or none).
 * The host never gives the device guest RAM.
 *
 * Host -> device: READ (waits for READ_ANSWER with the same seq), WRITE (to a UMPCI_BAR_WAIT BAR: waits for
 * WRITE_ACK; otherwise posted), BYE.
 * Device -> host: HELLO, READ_ANSWER, WRITE_ACK, MSI (vector; asynchronous, any time after HELLO).
 * A closed socket on either side ends the slot: the host then answers reads all-ones and drops writes.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UMPCI_WIRE_H
#define UMPCI_WIRE_H
#include <stdint.h>

#define UMPCI_WIRE_VERSION 1u
#define UMPCI_BARS 6u
#define UMPCI_MAX_VECTORS 64u      /* one bit each in the host's pending mask; a HELLO asking more is refused */
/* One access's limit runs from the moment its turn is taken and covers
   send to answer only; past it the slot is dead. Waiting for the turn has no deadline of its own: every holder ends
   by answer, limit or death and passes the turn on, and a dead slot wakes every waiter. Default 250 ms; the host
   may set another per slot (fixed for the boot). A build may change the default (tests). */
#ifndef UMPCI_ACCESS_LIMIT_MS
#define UMPCI_ACCESS_LIMIT_MS 250
#endif
#define UMPCI_TURNS_MAX_MS 2000    /* the slot is refused if vCPUs x limit exceeds it (worst sum of turns:
                                      arm64 panics after ~2.3 s with interrupts masked, the x86 fixed-tick lock
                                      timeout is 4 s on a 4 GHz TSC). It covers one access: several register
                                      accesses in one interrupts-off or spin-lock section add up, so drivers must
                                      not poll registers in a loop there. */
/* HELLO limits: every trapped BAR, each aligned to its size, fits one 256 MiB mem32 window; the one memory BAR is at
   most 1 GiB (the pref window). The memfd must carry F_SEAL_SHRINK, or HELLO is refused. */
#define UMPCI_MEM32_SPAN  (256ull << 20)
#define UMPCI_MEMORY_MAX  (1ull << 30)

enum umpci_type {
	UMPCI_HELLO = 1,
	UMPCI_READ = 2,
	UMPCI_READ_ANSWER = 3,
	UMPCI_WRITE = 4,
	UMPCI_MSI = 5,
	UMPCI_BYE = 6,
	UMPCI_WRITE_ACK = 7, /* device -> host: a BAR0 (waiting) write is done; seq as the WRITE's */
};
/* Rule: every write to a BAR flagged UMPCI_BAR_WAIT waits for WRITE_ACK; other trapped writes are posted. */
#define UMPCI_BAR_WAIT 16u

struct umpci_hello {
	uint32_t version;              /* UMPCI_WIRE_VERSION */
	uint16_t vendor, device;       /* PCI ids the slot shows */
	uint32_t class_rev;            /* class << 8 | revision */
	uint32_t msix_vectors;         /* 0 = plain MSI only */
	uint64_t bar_size[UMPCI_BARS]; /* 0 = no BAR; a power of two >= 4 KiB otherwise */
	uint32_t bar_flags[UMPCI_BARS];/* UMPCI_BAR_* */
	uint32_t memfd_bar;            /* the BAR the SCM_RIGHTS memfd backs, or UMPCI_BARS for none */
};

#define UMPCI_BAR_TRAP   1u /* registers: every access is a READ/WRITE message */
#define UMPCI_BAR_MEMORY 2u /* backed by the memfd: the guest maps it, no messages */
#define UMPCI_BAR_PREF   4u /* prefetchable */
#define UMPCI_BAR_64     8u /* 64-bit BAR (still placed below 4 GiB by the slot) */

struct umpci_msg {
	uint32_t type;   /* enum umpci_type */
	uint32_t bar;    /* READ/WRITE: BAR index */
	uint64_t off;    /* READ/WRITE: byte offset in the BAR */
	uint32_t size;   /* READ/WRITE: 1, 2, 4 or 8 */
	uint32_t vector; /* MSI: vector number */
	uint64_t val;    /* WRITE: value; READ_ANSWER: value */
	uint64_t seq;    /* READ / READ_ANSWER: matching number; MSI: device's count, for checks */
	union {
		struct umpci_hello hello;
		uint8_t pad[96];
	} u;
};

#define DUMMY_VENDOR 0x1234 /* our own test device's PCI ids (umpcidev.c) */
#define DUMMY_DEVICE 0x5aa5
/* The dummy device's BAR0 registers (our own test device, PCI 0x1234:0x5aa5). */
#define DUMMY_REG_ID        0x000 /* RO: 0x5aa51234 */
#define DUMMY_REG_SCRATCH   0x008 /* RW: any value */
#define DUMMY_REG_RAISE     0x010 /* WO: raise vector (val & 0xffff), (val >> 16) times */
#define DUMMY_REG_RAISED    0x018 /* RO: MSIs sent so far */
#define DUMMY_REG_DOORBELLS 0x020 /* RO: doorbell writes seen so far */
#define DUMMY_REG_ECHO      0x028 /* RW: nonzero = each doorbell write raises vector (doorbell page % vectors) */
#define DUMMY_REG_BAR2_SUM  0x030 /* RO: sum of the first 4 KiB of BAR2 as 64-bit words (shows the shared memfd) */
#define DUMMY_REG_DIE       0x038 /* WO: the device exits at once (death test) */
#define DUMMY_REG_HANG      0x040 /* WO: the device stops answering, alive (hung-device test) */
#define DUMMY_REG_MSI_NS    0x048 /* RO: host CLOCK_MONOTONIC ns just before the last MSI was sent (latency trace) */
#define DUMMY_DOORBELL_PAGE 0x4000 /* BAR4: one 16 KiB page per doorbell */

#endif
