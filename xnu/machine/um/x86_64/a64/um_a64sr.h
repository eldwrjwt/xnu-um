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
#define UM_A64SR_SIZE27   0x200000000ull        /* with boot-arg um_os27=1. The size in force is um_a64_who.sr_size */
#define UM_A64SR_MAPS     128u          /* a cache with more mappings is refused (EINVAL) */

enum {
	UM_A64SR_ENTER = 1,     /* choose the region and keep its addresses free. Once per process, before the program's first instruction */
	UM_A64SR_CHECK = 2,     /* the program's call 294 with an address */
	UM_A64SR_MAP   = 3,     /* the program's call 536. Only root (EPERM), and only until it has worked once since boot (EEXIST) */
	UM_A64SR_LEAVE = 4,     /* the program's call 294 with a null pointer: the addresses become free, the region is given up */
	UM_A64SR_WHO   = 5,     /* started by exec (um_a64exec)? start: the address of struct um_a64_who; else EINVAL. ENTER is then already done */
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
	uint64_t start;         /* CHECK: the address to give the program for 294. WHO: see there */
	uint32_t slide;         /* CHECK */
	uint32_t signs;         /* ENTER: the form of the region. 0: every pointer is plain (the only form so far). 1: signed with the keys below */
	uint64_t ia[2], da[2];  /* ENTER, with signs 1: low half, high half. Else 0 */
	struct um_a64sr_map map[UM_A64SR_MAPS];
};

/*
 * um_a64exec: what exec tells a64run, so that it asks for nothing at its start: a program in a sandbox may not use the sysctl above.
 * That the page is there says a string of the kernel, UM_A64_WHO_APPLE, among the apple[] strings and only for programs exec starts through
 * a64run. Nobody can give it as argument or environment variable. a64run keeps it from the arm64 program.
 * The page: only the kernel has written it; nobody can make it writable, but the process can put something else
 * there, so a64run reads it once, before the first translated instruction.
 * UM_A64_HELD..+SIZE is kept free: 16 KiB for each of the two arm64 commpages, this page between them. The two outer ones have no rights;
 * a64run maps its own over them (fixed, overwrite).
 */
#define UM_A64_HELD             0xFFFFF4000ull
#define UM_A64_HELD_SIZE        0xC000ull
#define UM_A64_WHO              0xFFFFF8000ull
#define UM_A64_WHO_SIZE         0x4000ull
#define UM_A64_WHO_VERSION      1u
#define UM_A64_WHO_APPLE        "um_a64who=0xfffff8000"        /* the whole string; the number is UM_A64_WHO */

struct um_a64_file {
	uint64_t header;        /* address of its Mach-O header in this process; cpusubtype is there */
	uint64_t slice;         /* file offset of the arm64 half */
	uint64_t fileid;        /* st_ino */
	uint32_t fsid;          /* st_dev */
	uint32_t zero;
};
struct um_a64_who {
	uint32_t version;       /* UM_A64_WHO_VERSION */
	uint32_t size;          /* of this structure: longer in later kernels, never changed */
	struct um_a64_file program, dyld;       /* dyld: the arm64 one */
	uint64_t a64run;        /* address of a64run's own header */
	uint64_t code_addr;     /* a region for translated code, already mapped read, write and execute; 0: a64run allocates it itself */
	uint64_t code_size;
	/*
	 * The shared arm64 region: ENTER and CHECK as exec has done them for this process. sr_in 1: it has the filled region, and these are CHECK's
	 * answers; the kernel is to be asked again after the program's first call 536. sr_in 0: it has none, all of this is 0 and the addresses are
	 * free. Only a process with a root folder of its own gets that, because nobody can fill a second region.
	 */
	uint32_t sr_in;
	uint32_t sr_signs;      /* meant as um_a64sr_rep.signs. No kernel fills it so far: every region is plain. Exec must fill it before any region
	                         * has signed pointers: a64run knows the form only from here */
	uint64_t sr_start;
	uint32_t sr_slide;
	uint32_t sr_nmap;
	struct um_a64sr_map sr_map[UM_A64SR_MAPS];
	/*
	 * From the kernel's own lookup in the program's accepted signature: UM_A64_UNCLEAR, UM_A64_NO or UM_A64_YES. A structure that ends before
	 * these fields says nothing about them: unclear.
	 */
	uint32_t app_sandbox;   /* com.apple.security.app-sandbox */
	uint32_t app_inherit;   /* com.apple.security.inherit */
	/* size of the arm64 region from UM_A64SR_BASE on, filled or not. A structure that ends before this field: UM_A64SR_SIZE */
	uint64_t sr_size;
};
enum { UM_A64_UNCLEAR = 0, UM_A64_NO = 1, UM_A64_YES = 2 };
#endif
