/*
 * xnu-um platform identity and NVRAM backing store (um_identity.c).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef _UM_IDENTITY_H_
#define _UM_IDENTITY_H_

#include <stdint.h>
#include <stdbool.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

#define UM_NVRAM_BANK 0x10000u      /* one CHRP bank, 64 KiB */

struct um_identity {
	char           model[48];
	char           board_id[48];
	char           manufacturer[48];
	char           serial[24];
	uint8_t        system_id[16];    /* /efi/platform system-id */
	char           system_id_str[37];
	const char    *system_id_source;
	bool           system_id_stored; /* read from the NVRAM file trailer */
	bool           have_boot_uuid;
	char           boot_uuid[37];    /* /chosen boot-uuid = apfs-preboot-uuid */
	bool           nvram_persistent; /* backed by a hostfs file */
	char           nvram_desc[300];
	const uint8_t *nvram_image;      /* initial bank contents (/chosen nvram-proxy-data) */
	uint32_t       nvram_size;
};

/* decided once, at the first call (device-tree build); random64 seeds a missing system-id */
const struct um_identity *um_identity_get(uint64_t (*random64)(void));

/* "xnu-um: ..." lines about bad boot-args / NVRAM file problems found at entry ("" if none) */
const char *um_identity_notes(void);

/* the single NVRAM bank, for UMNVRAMController; writes go through to the backing file */
int  um_nvram_store_read(uint64_t off, void *buf, uint64_t len);
int  um_nvram_store_write(uint64_t off, const void *buf, uint64_t len);
void um_nvram_store_sync(void);

__END_DECLS

#endif /* _UM_IDENTITY_H_ */
