/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * sigtest FILE OFFSET SIZE CDHASH40: src/sig.c as a plain function on one of our own correctly signed programs. The "kernel's" record is
 * made up here: equal, one byte different, other hash type. No file is changed. */
#include "/src/sig.c"
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>

void quit(const char *f, ...) { va_list a; va_start(a, f); vprintf(f, a); exit(2); }
int main(int argc, char **argv)
{
	static const char want[] = "the signature in the file is not the one the kernel holds";
	if (argc != 5)
		return 2;
	int fd = open(argv[1], O_RDONLY), bad = 0;
	uint64_t at = strtoull(argv[2], 0, 0), n = strtoull(argv[3], 0, 0);
	struct code_id k = { 2, { 0 } }, f = { -1, { 0 } };
	bool k16;
	for (int i = 0; i < 20; i++)
		sscanf(argv[4] + 2 * i, "%2hhx", &k.cdhash[i]);
	const char *r = sig_check(fd, at, n, at, &k16, &k, &f);
	printf("equal record: %s\n", r ? r : "accepted");
	bad += r != NULL || memcmp(&k, &f, sizeof k);
	int stopped = 0;
	for (int i = 0; i < 20; i++) {
		k.cdhash[i] ^= 1;
		r = sig_check(fd, at, n, at, &k16, &k, &f);
		stopped += r && !strcmp(r, want);
		k.cdhash[i] ^= 1;
	}
	printf("one byte of the record different: refused %d of 20\n", stopped);
	bad += stopped != 20;
	k.type = 3;
	r = sig_check(fd, at, n, at, &k16, &k, &f);
	printf("other hash type: %s\n", r ? r : "accepted");
	bad += !r || strcmp(r, want);
	puts(bad ? "SIGTEST FAIL" : "SIGTEST PASS");
	return bad != 0;
}
