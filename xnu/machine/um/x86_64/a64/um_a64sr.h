/*
 * um_a64sr: a second shared region, for arm64 programs run by the translator.
 * One sysctl, "machdep.um.a64sr": the request goes in as the new value, the reply comes out as the old value.
 *     size_t n = sizeof rep;  sysctlbyname("machdep.um.a64sr", &rep, &n, &req, sizeof req)
 * Always the process that calls. With boot-arg um_a64sr=0 (default) every request fails with ENOTSUP.
 * This file is the same for the kernel and for a64run: fixed-size fields only.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_A64SR_H
#define UM_A64SR_H
#include <stdint.h>

#define UM_A64SR_VERSION  1u
#define UM_A64SR_BASE     0x180000000ull
#define UM_A64SR_SIZE     0x180000000ull
#define UM_A64SR_MAPS     128u          /* a cache with more mappings is refused (EINVAL) */

enum {
	UM_A64SR_ENTER = 1,     /* choose the region and keep its addresses free. Once per process, before the program's first instruction */
	UM_A64SR_CHECK = 2,     /* the program's call 294 with an address */
	UM_A64SR_MAP   = 3,     /* the program's call 536 */
	UM_A64SR_LEAVE = 4,     /* the program's call 294 with a null pointer: the addresses become free, the region is given up */
};

struct um_a64sr_req {
	uint32_t version;       /* UM_A64SR_VERSION */
	uint32_t action;
	int32_t  fd;            /* ENTER: the program, open for reading; else -1. Looked at only for a region with signed pointers */
	uint32_t files_count;   /* MAP: the four arguments of 536 as they are; else 0 */
	uint64_t slice;         /* ENTER: file offset of the arm64 half; else 0 */
	uint64_t files;         /* MAP */
	uint64_t mappings;      /* MAP */
	uint32_t mappings_count;/* MAP */
	uint32_t zero;
};

struct um_a64sr_map {
	uint64_t addr, size;    /* slid address */
	uint32_t prot;          /* what the cache asked for and XNU's checks passed. a64run translates only from ranges with 4 (execute) here. */
	uint32_t max;           /* asked for too, execute included. The mapping in the process itself never has execute, in neither */
};

struct um_a64sr_rep {
	uint32_t version;
	uint32_t nmap;          /* CHECK: filled entries of map */
	uint64_t start;         /* CHECK: the address to give the program for 294 */
	uint32_t slide;         /* CHECK */
	uint32_t signs;         /* ENTER: the form of the region. 0: every pointer is plain (the only form so far). 1: signed with the keys below */
	uint64_t ia[2], da[2];  /* ENTER, with signs 1: low half, high half. Else 0 */
	struct um_a64sr_map map[UM_A64SR_MAPS];
};
#endif
