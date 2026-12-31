/*
 * xnu-um host: a virtual Apple SMC key table, the equivalent of QEMU's isa-applesmc device with its osk= option
 * (include/um/PROPOSALS.md P-SMC1..3). The kernel side is drivers/UMSMC (an AppleSMC for Apple's own
 * Dont Steal Mac OS X.kext); it reaches this table through the hostops slot smc_read_key.
 *
 * Keys (4 ASCII characters, the first one in the top byte):
 *   OSK0, OSK1  ch8*, 32 bytes each: the two halves of the user's own OSK file (64 printable bytes, optionally one
 *               trailing newline), read once by umsmc_init(). Without a file both answer key-not-found.
 *   #KEY        ui32, big-endian: the number of keys present (read by AppleSMCFamily::smcGetKeyCount)
 *   REV         {rev, 6 bytes: the SMC firmware revision (read by AppleSMCFamily::smcGetVers); QEMU's value
 * Every other key answers key-not-found. The first request of each key *name* is logged; values never are.
 *
 * The OSK bytes live in one private page marked MADV_DONTDUMP (and mlock'ed when allowed), read-only after init.
 * Nothing here prints, logs or copies them except into the caller's buffer of a successful OSK0/OSK1 read.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_BACKENDS_SMC_H
#define UM_BACKENDS_SMC_H
#include <stddef.h>
#include <stdint.h>

#define UMSMC_KEY(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))
#define UMSMC_OSK_LEN 64u

/* Load the table. osk_path NULL or "": no OSK keys. Returns 0, or -(Linux errno) with a message in err (which never
   contains key bytes): ENOENT/EACCES/... from open, EISDIR/EINVAL not a regular file of 64 (65 with '\n') printable
   bytes, ENOMEM. log (may be NULL) gets one-line notes (sizes, file mode warnings; never contents). */
int umsmc_init(const char *osk_path, void (*log)(const char *msg), char *err, size_t errlen);

/* The hostops smc_read_key semantics (P-SMC1): ((uint64_t)type << 32) | size on success, -ENOENT unknown key,
   -EINVAL len != size (unless buf == NULL && len == 0: info only). Lock-free, never blocks. */
int64_t umsmc_read_key(uint32_t key, void *buf, uint32_t len);

/* 1 if the OSK keys are loaded */
int umsmc_has_osk(void);

/* Request statistics, for the verbose exit report: writes "NAME:count ..." (key names only) to buf. */
void umsmc_stats(char *buf, size_t len);

/* Drop the table and wipe the OSK page (tests; also at host exit). */
void umsmc_fini(void);

#endif
