/*
 * Unit test for P-BI1 boot_ext (runtime/bootext.c): field copy, UM_BOOTEXT_HAVE_GPU, and the tunables block
 * (user um_*=v words only, first copy of a key wins, NUL-separated, double-NUL terminated, overflow drops whole words).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_int.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

int um_verbose;
void um_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static int g_checks, g_fail;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

/* the block as "a|b||" (| for each NUL, the final extra NUL included); -1 if it runs past the end */
static int render(const struct um_boot_ext *e, char *out, size_t n)
{
	size_t i = 0, o = 0;
	while (i < sizeof(e->tunables) && e->tunables[i]) {
		size_t l = strnlen(e->tunables + i, sizeof(e->tunables) - i);
		if (i + l >= sizeof(e->tunables) || o + l + 2 >= n)
			return -1;
		memcpy(out + o, e->tunables + i, l);
		o += l;
		out[o++] = '|';
		i += l + 1;
	}
	if (i >= sizeof(e->tunables))
		return -1;
	out[o++] = '|';
	out[o] = 0;
	return (int)o;
}

int main(void)
{
	struct um_boot_ext e;
	char r[2048];
	unsigned drop = 99;

	/* fields, flags */
	struct um_boot_ext_src s = { .kext_info = 0xffffff8000123000ull, .dax_base = 0x840000000ull, .dax_size = 1ull << 36,
	                             .slide_base = 0x1840000000ull, .slide_size = 1ull << 30,
	                             .gpu_base = 0x1880000000ull, .gpu_size = 1ull << 30,
	                             .user_bootargs = "-v um_a=1 debug=0x14e um_b=x\tum_a=2 um_=3 um_c\num_d=e=f" };
	int n = um_boot_ext_build(&e, &s, &drop);
	CHECK(e.size == UM_BOOTEXT_BASE_SIZE && e.size == 1152, "size %u (base only, no slots)", e.size);
	CHECK(e.nslots == 0 && e.allow_cpus == 0 && e.slot_ops == NULL, "slot fields zero");
	CHECK(e.kext_info == s.kext_info && e.dax_base == s.dax_base && e.dax_size == s.dax_size &&
	      e.slide_base == s.slide_base && e.slide_size == s.slide_size && e.gpu_base == s.gpu_base &&
	      e.gpu_size == s.gpu_size, "fields copied");
	CHECK(e.flags == UM_BOOTEXT_HAVE_GPU, "flags %#x", e.flags);
	int zero = 1;
	for (unsigned i = 0; i < sizeof(e.reserved) / sizeof(e.reserved[0]); i++)
		zero &= e.reserved[i] == 0;
	CHECK(zero, "reserved zero");
	CHECK(n == 3 && drop == 0, "3 tunables (got %d, dropped %u)", n, drop);
	CHECK(render(&e, r, sizeof r) > 0 && !strcmp(r, "um_a=1|um_b=x|um_d=e=f||"), "block '%s'", r);

	/* windows off: base ignored, no GPU flag; no user args: empty block (two NULs) */
	struct um_boot_ext_src s0 = { .dax_base = 0x1234, .gpu_base = 0x5678, .user_bootargs = NULL };
	n = um_boot_ext_build(&e, &s0, &drop);
	CHECK(n == 0 && e.flags == 0 && e.dax_base == 0 && e.gpu_base == 0 && e.tunables[0] == 0 &&
	      render(&e, r, sizeof r) == 1, "empty");

	/* overflow: whole words only, the block stays double-NUL terminated inside 1024 bytes */
	static char big[64 * 1024];
	size_t o = 0;
	for (int i = 0; i < 40; i++) {
		o += (size_t)snprintf(big + o, sizeof(big) - o, "um_k%02d=", i);
		for (int j = 0; j < 40; j++)
			big[o++] = 'v';
		big[o++] = ' ';
	}
	big[o] = 0;
	s0.user_bootargs = big;
	n = um_boot_ext_build(&e, &s0, &drop);
	int len = render(&e, r, sizeof r);
	/* each word is 47 bytes + NUL = 48; 1023 usable -> 21 words (1008 bytes) */
	CHECK(n == 21 && drop == 19, "overflow: %d kept, %u dropped", n, drop);
	CHECK(len > 0 && e.tunables[21 * 48] == 0 && e.tunables[sizeof(e.tunables) - 1] == 0, "terminated");
	CHECK(!memcmp(e.tunables + 20 * 48, "um_k20=", 7), "last kept word is um_k20");

	/* a long word that does not fit is dropped, a later short one still fits */
	static char b2[4096];
	memset(b2, 'w', sizeof b2);
	memcpy(b2, "um_big=", 7);
	strcpy(b2 + 2000, " um_small=1");
	s0.user_bootargs = b2;
	n = um_boot_ext_build(&e, &s0, &drop);
	CHECK(n == 1 && drop == 1 && render(&e, r, sizeof r) > 0 && !strcmp(r, "um_small=1||"), "long dropped: '%s'", r);

	/* the process-wide copy behind ops->boot_ext */
	CHECK(um_boot_ext_init(&s) == 3 && um_boot_ext_get()->gpu_size == s.gpu_size, "init/get");
	printf("test_boot_ext: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail != 0;
}
