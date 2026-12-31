/*
 * Unit test for P-PERF5 (b) strict: host/slidegen (cache parsing, slide info v2 page slide, run key, slide amount).
 * A synthetic x86_64 cache file exercises plain chains, NO_REBASE, extras chains, a zero value, the straddling
 * pointer at the page end, and refusals (chain off the page, bad extras index, short page starts, wrong version,
 * mapping outside the file). Expected pages are written out by hand, independent of the implementation; the key
 * golden value comes from scratch/runtime/tools/sgkey.py (Python hashlib).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "../slidegen/slidegen.h"
#include "../slidegen/sha256.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks, failures;
#define CHECK(c, msg)                                                   \
	do {                                                            \
		checks++;                                               \
		if (!(c)) {                                             \
			failures++;                                     \
			fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
		}                                                       \
	} while (0)

static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void w64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void w16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static uint64_t r64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t r32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

#define DM 0x00ffff0000000000ull     /* delta mask of the real caches: delta (bytes) = field << 2 */
#define VA 0x7ff800000000ull
#define ENC(val, step) ((uint64_t)(val) | ((uint64_t)((step) / 4) << 40))

/* file layout: header 0x0..0x400, mapping 1 = 4 pages at 0x1000, slide info at 0x5000 */
#define FSZ 0x6000u
#define RUN_OFF 0x1000u
#define SI_OFF 0x5000u

static uint8_t file[FSZ];

static void make_cache(uint32_t version, uint32_t starts_count, uint16_t page3_entry, uint16_t extra1)
{
	memset(file, 0, sizeof(file));
	memcpy(file, "dyld_v1  x86_64h", 16);
	w32(file + 0x10, 0x140);                          /* mappingOffset */
	for (int i = 0; i < 16; i++)
		file[0x58 + i] = (uint8_t)(0xa0 + i);     /* uuid */
	w64(file + 0xf0, 0x1940c000);                     /* maxSlide */
	w32(file + 0x138, 0x200);                         /* mappingWithSlideOffset */
	w32(file + 0x13c, 2);
	uint8_t *m = file + 0x200;                        /* m0: text, no slide info */
	w64(m, 0x7ff800000000ull), w64(m + 8, 0x1000), w64(m + 16, 0);
	m += 56;                                          /* m1: 4 pages with slide info */
	w64(m, 0x7ff840000000ull), w64(m + 8, 0x4000), w64(m + 16, RUN_OFF), w64(m + 24, SI_OFF), w64(m + 32, 0x100);
	uint8_t *si = file + SI_OFF;
	w32(si, version), w32(si + 4, 4096), w32(si + 8, 0x28), w32(si + 12, starts_count);
	w32(si + 16, 0x30), w32(si + 20, 2), w64(si + 24, DM), w64(si + 32, VA);
	w16(si + 0x28, 0);                                /* page 0: chain from offset 0 */
	w16(si + 0x2a, 0x4000);                           /* page 1: no rebase */
	w16(si + 0x2c, 0x8000);                           /* page 2: extras from index 0 */
	w16(si + 0x2e, page3_entry);                      /* page 3: straddle at 4092 (1023) */
	w16(si + 0x30, 0);                                /* extras[0]: offset 0, more follow */
	w16(si + 0x32, extra1);                           /* extras[1]: offset 64 | END */
	uint8_t *p = file + RUN_OFF;
	w64(p + 0, ENC(0x1000, 16));                      /* page 0: 0 -> 16 -> 24 (zero value) -> end */
	w64(p + 16, ENC(0x2000, 8));
	w64(p + 24, ENC(0, 0));
	w64(p + 40, 0x1111111111111111ull);               /* not on the chain */
	w64(p + 4096 + 0, ENC(0x3000, 0));                /* page 1: looks like a chain but NO_REBASE */
	w64(p + 8192 + 0, ENC(0x10, 0));                  /* page 2: extras chains at 0 and 64 */
	w64(p + 8192 + 64, ENC(0x20, 0));
	w32(p + 12288 + 4092, 0x7ff8);                    /* page 3: low half of a pointer straddling the page end */
}

static int write_file(const char *path)
{
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0 || write(fd, file, sizeof(file)) != (ssize_t)sizeof(file)) {
		perror(path);
		exit(1);
	}
	return fd;
}

int main(int argc, char **argv)
{
	uint8_t d[32];
	char err[256];
	static const uint8_t abc_sha[32] = { 0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
		                             0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
		                             0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad };
	sg_sha256("abc", 3, d);
	CHECK(!memcmp(d, abc_sha, 32), "sha256(abc)");
	{
		/* 1 MiB of 'a' fed in odd pieces equals one call */
		static uint8_t big[1 << 20];
		uint8_t d2[32];
		struct sg_sha256 c;
		memset(big, 'a', sizeof(big));
		sg_sha256(big, sizeof(big), d);
		sg_sha256_init(&c);
		for (size_t o = 0; o < sizeof(big);) {
			size_t k = (o * 7 + 13) % 1000 + 1;
			if (k > sizeof(big) - o)
				k = sizeof(big) - o;
			sg_sha256_add(&c, big + o, k);
			o += k;
		}
		sg_sha256_done(&c, d2);
		CHECK(!memcmp(d, d2, 32), "sha256 incremental == one shot");
	}

	/* key golden: python3 -I sgkey.py 000102030405060708090a0b0c0d0e0f 26bf4000 3520000 1234000 */
	uint8_t u[16], key[32];
	char kh[65];
	for (int i = 0; i < 16; i++)
		u[i] = (uint8_t)i;
	sg_key(u, 0x26bf4000, 0x3520000, 0x1234000, key);
	for (int i = 0; i < 32; i++)
		snprintf(kh + 2 * i, 3, "%02x", key[i]);
	CHECK(!strcmp(kh, "6744c6018869863d6b0feb2fa46916a2f3bee6d71e4fd4eebfddb840caa22fed"), "run key golden (sgkey.py)");

	/* slide amount, as the um_slide_fixed patch computes it (sgkey.py) */
	CHECK(sg_slide_amount(1, 0x1940c000) == 0xedf3000, "slide amount seed 1");
	CHECK(sg_slide_amount(0x12345678, 0x1940c000) == 0x7b2b000, "slide amount seed 0x12345678");
	CHECK(sg_slide_amount(5, 0) == 0, "max_slide 0: no slide");

	char pbuf[512];
	snprintf(pbuf, sizeof(pbuf), "%s.cache", argc > 0 ? argv[0] : "test-slidegen");   /* next to the binary, not /tmp */
	const uint32_t slide = 0x7b2b000;

	/* good cache */
	make_cache(2, 4, 1023, 0x8000 | 16);
	int fd = write_file(pbuf);
	struct sg_cache c;
	CHECK(sg_parse(fd, &c, err, sizeof(err)) == 0, "parse good cache");
	CHECK(c.nruns == 1 && c.runs[0].index == 1 && c.runs[0].file_off == RUN_OFF && c.runs[0].size == 0x4000,
	      "one run: mapping 1");
	CHECK(c.max_slide == 0x1940c000 && c.uuid[0] == 0xa0 && c.uuid[15] == 0xaf, "uuid and maxSlide");
	uint8_t out[0x4000];
	CHECK(sg_slide_run(fd, &c, &c.runs[0], slide, out, err, sizeof(err)) == 0, "slide good run");
	uint8_t exp[0x4000];
	memcpy(exp, file + RUN_OFF, sizeof(exp));
	w64(exp + 0, 0x1000 + VA + slide);
	w64(exp + 16, 0x2000 + VA + slide);
	w64(exp + 24, 0);                                    /* zero value: delta bits cleared, no slide */
	w64(exp + 8192 + 0, 0x10 + VA + slide);
	w64(exp + 8192 + 64, 0x20 + VA + slide);
	w32(exp + 12288 + 4092, 0x7ff8 + slide);
	CHECK(!memcmp(out, exp, 4096), "page 0: chain slid, delta bits cleared, off-chain word untouched");
	CHECK(!memcmp(out + 4096, exp + 4096, 4096), "page 1: NO_REBASE untouched");
	CHECK(!memcmp(out + 8192, exp + 8192, 4096), "page 2: both extras chains");
	CHECK(!memcmp(out + 12288, exp + 12288, 4096), "page 3: straddling low half gets the slide");
	CHECK(r64(out + 40) == 0x1111111111111111ull && r32(out + 12288 + 4092) == 0x7ff8 + slide, "spot values");
	close(fd);

	/* refusals */
	make_cache(2, 4, 1020, 0x8000 | 16);                /* page 3 chain at 4080: delta 0 there -> ok? set step */
	w64(file + RUN_OFF + 12288 + 4080, ENC(0x5, 16));   /* 4080 + 16 = 4096: past the page, not the straddle case */
	fd = write_file(pbuf);
	CHECK(sg_parse(fd, &c, err, sizeof(err)) == 0 &&
	      sg_slide_run(fd, &c, &c.runs[0], slide, out, err, sizeof(err)) != 0, "chain off the page: refused");
	close(fd);
	make_cache(2, 4, 1023, 0x8000 | 0x10 | 0);          /* extras[1] END bit set, then extras index 2 never read */
	w16(file + SI_OFF + 0x32, 16);                      /* extras[1] without END: index 2 >= count 2 */
	fd = write_file(pbuf);
	CHECK(sg_parse(fd, &c, err, sizeof(err)) == 0 &&
	      sg_slide_run(fd, &c, &c.runs[0], slide, out, err, sizeof(err)) != 0, "extras index out of range: refused");
	close(fd);
	make_cache(2, 3, 1023, 0x8000 | 16);                /* page starts shorter than the run */
	fd = write_file(pbuf);
	CHECK(sg_parse(fd, &c, err, sizeof(err)) == 0 &&
	      sg_slide_run(fd, &c, &c.runs[0], slide, out, err, sizeof(err)) != 0, "short page starts: refused");
	close(fd);
	make_cache(3, 4, 1023, 0x8000 | 16);                /* wrong version */
	fd = write_file(pbuf);
	CHECK(sg_parse(fd, &c, err, sizeof(err)) == 0 &&
	      sg_slide_run(fd, &c, &c.runs[0], slide, out, err, sizeof(err)) != 0, "slide info v3: refused");
	close(fd);
	make_cache(2, 4, 1023, 0x8000 | 16);                /* 32-bit delta mask */
	w64(file + SI_OFF + 24, 0xc0000000ull);
	fd = write_file(pbuf);
	CHECK(sg_parse(fd, &c, err, sizeof(err)) == 0 &&
	      sg_slide_run(fd, &c, &c.runs[0], slide, out, err, sizeof(err)) != 0, "32-bit delta mask: refused");
	close(fd);
	make_cache(2, 4, 1023, 0x8000 | 16);                /* mapping past the end of the file */
	w64(file + 0x200 + 56 + 8, 0x100000);
	fd = write_file(pbuf);
	CHECK(sg_parse(fd, &c, err, sizeof(err)) != 0, "mapping outside the file: parse refused");
	close(fd);
	make_cache(2, 4, 1023, 0x8000 | 16);                /* slide info past the end */
	w64(file + 0x200 + 56 + 24, FSZ - 0x10);
	fd = write_file(pbuf);
	CHECK(sg_parse(fd, &c, err, sizeof(err)) != 0, "slide info outside the file: parse refused");
	close(fd);
	make_cache(2, 4, 1023, 0x8000 | 16);                /* absurd mapping count */
	w32(file + 0x13c, 1000);
	fd = write_file(pbuf);
	CHECK(sg_parse(fd, &c, err, sizeof(err)) != 0, "mapping count 1000: parse refused");
	close(fd);
	make_cache(2, 4, 1023, 0x8000 | 16);                /* not a cache */
	memcpy(file, "MZ", 2);
	fd = write_file(pbuf);
	CHECK(sg_parse(fd, &c, err, sizeof(err)) != 0, "bad magic: parse refused");
	close(fd);
	make_cache(2, 4, 1023, 0x8000 | 16);                /* page starts table outside the slide info */
	w32(file + SI_OFF + 8, 0xfffffff0u);
	fd = write_file(pbuf);
	CHECK(sg_parse(fd, &c, err, sizeof(err)) == 0 &&
	      sg_slide_run(fd, &c, &c.runs[0], slide, out, err, sizeof(err)) != 0, "page starts offset overflow: refused");
	close(fd);

	printf("test-slidegen: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
