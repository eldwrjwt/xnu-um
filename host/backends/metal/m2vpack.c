/*
 * m2vpack (h11, make seed): the read-only translation seed for $XNU_UM_METAL_SEED, one immutable pack per translator
 * identity, seed-<xlatid>.m2vpack (umtl_xlat.h uxl_pack_write), from one VM's private pipeline cache.
 *   m2vpack <translator dir> <private cache> <seed dir>   write <seed dir>/seed-<xlatid>.m2vpack (refused if it exists)
 *   m2vpack --xlatid <translator dir>                     print the translator identity and what went into it
 * Run it where the helper runs (the same /usr/bin tools): the identity covers llvm-as and spirv-val found there.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "umtl_xlat.h"

int main(int argc, char **argv)
{
	char msg[1024];
	if (argc == 3 && !strcmp(argv[1], "--xlatid")) {
		uint8_t id[32];
		if (uxl_xlatid(argv[2], id, msg, sizeof(msg))) {
			fprintf(stderr, "m2vpack: %s\n", msg);
			return 1;
		}
		for (int i = 0; i < 32; i++)
			printf("%02x", id[i]);
		printf("  %s\n", msg);
		return 0;
	}
	if (argc != 4 || argv[1][0] == '-') {
		fprintf(stderr, "usage: m2vpack <translator dir> <private cache> <seed dir>\n"
		        "       m2vpack --xlatid <translator dir>\n");
		return 2;
	}
	int n = uxl_pack_write(argv[1], argv[2], argv[3], msg, sizeof(msg));
	if (n <= 0) {
		fprintf(stderr, "m2vpack: %s (%d)\n", msg, n);
		return 1;
	}
	printf("m2vpack: %s\n", msg);
	return 0;
}
