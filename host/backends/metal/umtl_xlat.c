/*
 * Translation broker and its client (see umtl_xlat.h).
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umtl_xlat.h"
#include "umtl_json.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <linux/landlock.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define XL_MAGIC     0x584c3031u   /* "XL01" */
#define XL_MAX_REQ   65536u
#define XL_MAX_ARGS  (2u * (UXL_MAX_CONSTS + UXL_MAX_LINK_ARGS) + 32u)   /* --constant, --link* pairs + the rest */
#define XL_MAX_OUT   (16u << 20)
#define XL_TIMEOUT_S 30
#define XL_CPU_S     60

enum { XL_OP_TRANSLATE = 0, XL_OP_PREPARE = 1, XL_OP_BLOB_GET = 2, XL_OP_BLOB_PUT = 3, XL_OP_PROFILE = 4,
       XL_OP_STAGE = 5 };          /* STAGE (0.6): copy a library linked from (lib_id, the attached memfd) */
#define XL_MAX_DEVFMT 16u            /* PROFILE: args "VKFORMAT:FEATURES" (decimal), one per format */
struct xl_req_hdr {
	uint32_t magic, size;
	uint64_t lib_id, lib_len;     /* BLOB_PUT: lib_len = blob bytes in the attached memfd */
	uint32_t nargs, vd_len;       /* then nargs NUL-terminated argument strings, then vd_len bytes of JSON */
	uint32_t op, _pad;            /* XL_OP_*; PREPARE: hash the library now (no reply data); BLOB_*: args[0] = name */
};
#define XL_BLOB_MAX  (64u << 20)
#define XL_BLOB_MAGIC "M2VB0001"
#define XL_REP_DISK  1u
#define XL_REP_SEED  2u              /* h10: with DISK, the answer came from the read-only seed */
struct xl_rep_hdr {
	uint32_t magic, size;
	int32_t  status;
	uint32_t vert_len, frag_len, meta_len;   /* the reply memfd holds vert, frag, meta in this order */
	uint32_t flags, _pad;                    /* XL_REP_* */
	uint64_t ns;
	char     msg[224];
};

struct uxl {
	int sock;
	pid_t pid;
	int dead;
	pthread_mutex_t lk;            /* one request at a time */
	char info[224];                /* the broker's start report (disk cache state) */
	int cache_on;                  /* the private disk cache */
	int keyed;                     /* the private cache or the seed: requests get a cache key */
	uint8_t pkt[XL_MAX_REQ];
};

/* ------------------------------------------------------------------ SHA-256 (FIPS 180-4) */
struct sha256 { uint32_t h[8]; uint64_t n; uint8_t buf[64]; uint32_t bl; };
static const uint32_t sha_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
	0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
	0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
	0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
	0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
	0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
	0xc67178f2,
};
#define ROR(x, r) (((x) >> (r)) | ((x) << (32 - (r))))
#define S0(x) (ROR(x, 2) ^ ROR(x, 13) ^ ROR(x, 22))
#define S1(x) (ROR(x, 6) ^ ROR(x, 11) ^ ROR(x, 25))
/* one round with the working variables renamed instead of moved */
#define RND(a, b, c, d, e, f, g, h, i) do { \
	uint32_t t1_ = h + S1(e) + ((e & f) ^ (~e & g)) + sha_k[i] + w[i]; \
	d += t1_; \
	h = t1_ + S0(a) + ((a & b) ^ (a & c) ^ (b & c)); } while (0)
static void sha_block(struct sha256 *c, const uint8_t *p)
{
	uint32_t w[64];
	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
	for (int i = 0; i < 64; i += 8) {
		RND(a, b, cc, d, e, f, g, h, i);
		RND(h, a, b, cc, d, e, f, g, i + 1);
		RND(g, h, a, b, cc, d, e, f, i + 2);
		RND(f, g, h, a, b, cc, d, e, i + 3);
		RND(e, f, g, h, a, b, cc, d, i + 4);
		RND(d, e, f, g, h, a, b, cc, i + 5);
		RND(cc, d, e, f, g, h, a, b, i + 6);
		RND(b, cc, d, e, f, g, h, a, i + 7);
	}
	c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
	c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}
static void sha_init(struct sha256 *c)
{
	static const uint32_t h0[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c,
	                                0x1f83d9ab, 0x5be0cd19 };
	memcpy(c->h, h0, sizeof(h0));
	c->n = 0;
	c->bl = 0;
}
static void sha_add(struct sha256 *c, const void *data, size_t len)
{
	const uint8_t *p = data;
	c->n += len;
	if (c->bl) {
		size_t k = 64 - c->bl < len ? 64 - c->bl : len;
		memcpy(c->buf + c->bl, p, k);
		c->bl += (uint32_t)k;
		p += k;
		len -= k;
		if (c->bl < 64)
			return;
		sha_block(c, c->buf);
		c->bl = 0;
	}
	for (; len >= 64; p += 64, len -= 64)
		sha_block(c, p);
	memcpy(c->buf, p, len);
	c->bl = (uint32_t)len;
}
static void sha_done(struct sha256 *c, uint8_t out[32])
{
	uint64_t bits = c->n * 8;
	uint8_t pad[72] = { 0x80 };
	size_t pl = (c->bl < 56 ? 56 : 120) - c->bl;
	for (int i = 0; i < 8; i++)
		pad[pl + (size_t)i] = (uint8_t)(bits >> (56 - 8 * i));
	sha_add(c, pad, pl + 8);
	for (int i = 0; i < 8; i++) {
		out[4 * i] = (uint8_t)(c->h[i] >> 24);
		out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
		out[4 * i + 2] = (uint8_t)(c->h[i] >> 8);
		out[4 * i + 3] = (uint8_t)c->h[i];
	}
}

/* test hook (tests/test_metald.c): SHA-256 of a buffer */
void uxl_sha256(const void *p, size_t n, uint8_t out[32]);
void uxl_sha256(const void *p, size_t n, uint8_t out[32])
{
	struct sha256 c;
	sha_init(&c);
	sha_add(&c, p, n);
	sha_done(&c, out);
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ------------------------------------------------------------------ names (Metal's public enumerators) */
static const struct { uint32_t v; const char *n; } pixfmts[] = {   /* h12: every format umtl_decode.c knows */
	{ 1, "A8Unorm" }, { 10, "R8Unorm" }, { 11, "R8Unorm_sRGB" }, { 12, "R8Snorm" }, { 13, "R8Uint" },
	{ 14, "R8Sint" }, { 20, "R16Unorm" }, { 22, "R16Snorm" }, { 23, "R16Uint" }, { 24, "R16Sint" },
	{ 25, "R16Float" }, { 30, "RG8Unorm" }, { 31, "RG8Unorm_sRGB" }, { 32, "RG8Snorm" }, { 33, "RG8Uint" },
	{ 34, "RG8Sint" }, { 53, "R32Uint" }, { 54, "R32Sint" }, { 55, "R32Float" }, { 60, "RG16Unorm" },
	{ 62, "RG16Snorm" }, { 63, "RG16Uint" }, { 64, "RG16Sint" }, { 65, "RG16Float" }, { 70, "RGBA8Unorm" },
	{ 71, "RGBA8Unorm_sRGB" }, { 72, "RGBA8Snorm" }, { 73, "RGBA8Uint" }, { 74, "RGBA8Sint" },
	{ 80, "BGRA8Unorm" }, { 81, "BGRA8Unorm_sRGB" }, { 90, "RGB10A2Unorm" }, { 91, "RGB10A2Uint" },
	{ 92, "RG11B10Float" }, { 93, "RGB9E5Float" }, { 94, "BGR10A2Unorm" }, { 103, "RG32Uint" },
	{ 104, "RG32Sint" }, { 105, "RG32Float" }, { 110, "RGBA16Unorm" }, { 112, "RGBA16Snorm" },
	{ 113, "RGBA16Uint" }, { 114, "RGBA16Sint" }, { 115, "RGBA16Float" }, { 123, "RGBA32Uint" },
	{ 124, "RGBA32Sint" }, { 125, "RGBA32Float" }, { 250, "Depth16Unorm" }, { 252, "Depth32Float" },
	{ 253, "Stencil8" }, { 255, "Depth24Unorm_Stencil8" }, { 260, "Depth32Float_Stencil8" },
};
/* the translator's vertex-descriptor JSON takes its own variant names: Metal's, with _BGRA spelled BGRA */
static const char *const vtxfmts[56] = {
	NULL, "UChar2", "UChar3", "UChar4", "Char2", "Char3", "Char4", "UChar2Normalized", "UChar3Normalized",
	"UChar4Normalized", "Char2Normalized", "Char3Normalized", "Char4Normalized", "UShort2", "UShort3", "UShort4",
	"Short2", "Short3", "Short4", "UShort2Normalized", "UShort3Normalized", "UShort4Normalized", "Short2Normalized",
	"Short3Normalized", "Short4Normalized", "Half2", "Half3", "Half4", "Float", "Float2", "Float3", "Float4", "Int",
	"Int2", "Int3", "Int4", "UInt", "UInt2", "UInt3", "UInt4", "Int1010102Normalized", "UInt1010102Normalized",
	"UChar4NormalizedBGRA", NULL, NULL, "UChar", "Char", "UCharNormalized", "CharNormalized", "UShort", "Short",
	"UShortNormalized", "ShortNormalized", "Half", "FloatRG11B10", "FloatRGB9E5",
};

const char *uxl_pixel_format_name(uint32_t mtl)
{
	for (size_t i = 0; i < sizeof(pixfmts) / sizeof(pixfmts[0]); i++)
		if (pixfmts[i].v == mtl)
			return pixfmts[i].n;
	return NULL;
}

const char *uxl_vertex_format_name(uint32_t mtl)
{
	return mtl < 56 ? vtxfmts[mtl] : NULL;
}

/* ------------------------------------------------------------------ packets with fds */
static int send_fd(int sock, const void *buf, size_t len, int fd)
{
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct iovec iov = { (void *)buf, len };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1 };
	if (fd >= 0) {
		memset(cbuf, 0, sizeof(cbuf));
		mh.msg_control = cbuf;
		mh.msg_controllen = sizeof(cbuf);
		struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(c), &fd, sizeof(int));
	}
	ssize_t n = sendmsg(sock, &mh, MSG_NOSIGNAL);
	return n == (ssize_t)len ? 0 : -1;
}

/* one packet and at most one fd (more are closed); bytes or -1 */
static ssize_t recv_fd(int sock, void *buf, size_t cap, int *fd)
{
	char cbuf[CMSG_SPACE(4 * sizeof(int))];
	struct iovec iov = { buf, cap };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
	ssize_t n = recvmsg(sock, &mh, MSG_CMSG_CLOEXEC);
	*fd = -1;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
			continue;
		int k = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		for (int i = 0; i < k; i++) {
			int f;
			memcpy(&f, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
			if (*fd < 0)
				*fd = f;
			else
				close(f);
		}
	}
	if (n > 0 && (mh.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
		if (*fd >= 0)
			close(*fd);
		*fd = -1;
		return -1;
	}
	return n;
}

/* ------------------------------------------------------------------ broker */
struct broker {
	int sock;
	char dir[512];         /* translator directory */
	char work[64];         /* private work directory */
	uint64_t lib_id;       /* library currently in work/in.metallib (0: none) */
	/* disk cache (cache_fd < 0: none) */
	char cache[256];
	int cache_fd;          /* O_PATH directory */
	uint64_t cache_bytes;  /* entries' bytes, counted at start and on every store */
	/* h10: the read-only seed (seed_fd < 0: none), consulted after the private cache misses; never written */
	int seed_fd;           /* O_RDONLY directory from the launcher, fd 4 in the broker, until the pack is open */
	/* h11: the seed is one pack, seed-<xlatid>.m2vpack (pack_fd < 0: none), its index read and checked at start */
	int pack_fd;
	uint32_t pack_n, seed_hits, seed_bad;
	struct uxl_pack_ent *pack_idx;
	uint8_t xlatid[32];    /* translator identity (uxl_xlatid): in every entry's header and the pack's */
	uint8_t ident[32];     /* the cache key's translator part: xlatid, then the device profile folded in */
	/* h11: the identity is hashed by a thread of the broker started after the ready report (id_state 1), so the
	   requests that need no key (PROFILE, BLOB_*) are answered meanwhile; every other request joins it first
	   (ident_wait, id_state 2). The thread writes only xlatid, id_ok and the seed/pack fields; it never forks. */
	int id_state, id_thread, id_ok;
	pthread_t idt;
	uint8_t dp_sum[32];    /* SHA-256 of the device profile (XL_OP_PROFILE), have_dp: folded into ident */
	int have_dp;
	int nested;            /* the translator gets its own Landlock domain (the broker's holds the cache or seed) */
	uint64_t hash_id;      /* library whose SHA-256 is lib_hash (0: none) */
	uint8_t lib_hash[32];
	uint32_t hits, stores;
	int used;              /* a library was prepared or translated: the profile is fixed from then on */
	char profile[96];      /* the device profile (XL_OP_PROFILE) in work, or "" for <dir>/profile.json */
	/* 0.6: staged copies of libraries linked from, work/link-<i>.metallib (lib_id 0: empty; the file is truncated
	   when its slot is reused, never left with stale bytes) */
	struct { uint64_t lib_id, len, used; uint8_t sha[32]; int have_sha; } ls[UXL_MAX_LINK_LIBS];
	uint64_t ls_tick, ls_bytes;
};

/* h11: entry format 2 carries the translator identity (format 1, "M2VC0001", had none: those entries are misses) */
#define XL_ENTRY_FORMAT 2u
#define XL_CACHE_MAGIC "M2VC0002"   /* keep UXL_CACHE_FORMAT (umtl_xlat.h, metald --compat) equal to its digit */
/* h11: part of the translator identity. A constant, not metald's build id: the key already covers what metald sends
   (library bytes, every argument, the vertex descriptor, the device profile), so most metald changes need no new
   identity, and a build id would throw away every VM's cache and the seed on each unrelated rebuild. Bump it when the
   broker changes what the translator makes of a request without the key seeing it: run_m2v's fixed arguments or
   environment, how outputs are collected or stored, the device-profile fold. */
#define XL_BROKER_VERSION 1u
struct xl_cache_hdr {          /* <cache>/<key hex>.m2v: this, vert, frag, meta, SHA-256 of all before it */
	char     magic[8];
	uint8_t  key[32];
	uint8_t  xlatid[32];       /* h11: the translator that made it */
	int32_t  status;           /* 0, or -45 with msg (a refusal is as stable as a translation) */
	uint32_t vert_len, frag_len, meta_len;
	char     msg[224];
};

static int write_all(int fd, const void *p, size_t n)
{
	const uint8_t *b = p;
	while (n) {
		ssize_t k = write(fd, b, n);
		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0)
			return -1;
		b += k;
		n -= (size_t)k;
	}
	return 0;
}

static int put_file(const char *path, const void *p, size_t n)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -1;
	int rc = write_all(fd, p, n);
	return close(fd) || rc ? -1 : 0;
}

/* whole file, at most max bytes; NULL if absent, empty or larger */
static uint8_t *get_file(const char *path, uint32_t max, uint32_t *len)
{
	*len = 0;
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return NULL;
	struct stat st;
	uint8_t *b = NULL;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > max ||
	    !(b = malloc((size_t)st.st_size + 1))) {
		close(fd);
		return NULL;
	}
	size_t got = 0;
	while (got < (size_t)st.st_size) {
		ssize_t k = read(fd, b + got, (size_t)st.st_size - got);
		if (k <= 0)
			break;
		got += (size_t)k;
	}
	close(fd);
	if (got != (size_t)st.st_size) {
		free(b);
		return NULL;
	}
	b[got] = 0;
	*len = (uint32_t)got;
	return b;
}

static int copy_fd_to_file(int src, uint64_t len, const char *path)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -1;
	uint8_t buf[65536];
	uint64_t off = 0;
	int rc = 0;
	while (off < len) {
		size_t want = len - off < sizeof(buf) ? (size_t)(len - off) : sizeof(buf);
		ssize_t k = pread(src, buf, want, (off_t)off);
		if (k <= 0 || write_all(fd, buf, (size_t)k)) {
			rc = -1;
			break;
		}
		off += (uint64_t)k;
	}
	return close(fd) || rc ? -1 : 0;
}

#ifndef LANDLOCK_ACCESS_FS_REFER
#define LANDLOCK_ACCESS_FS_REFER (1ULL << 13)
#endif
#ifndef LANDLOCK_ACCESS_FS_TRUNCATE
#define LANDLOCK_ACCESS_FS_TRUNCATE (1ULL << 14)
#endif

static int ll_rule(int rs, const char *path, uint64_t access, uint64_t handled)
{
	int fd = open(path, O_PATH | O_CLOEXEC);
	if (fd < 0)
		return errno == ENOENT ? 0 : -1;   /* an absent /lib64 is fine */
	struct stat st;
	if (fstat(fd, &st)) {
		close(fd);
		return -1;
	}
	if (!S_ISDIR(st.st_mode))   /* a file: only file rights apply */
		access &= LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_READ_FILE |
		          LANDLOCK_ACCESS_FS_TRUNCATE;
	struct landlock_path_beneath_attr pb = { .allowed_access = access & handled, .parent_fd = fd };
	int r = (int)syscall(SYS_landlock_add_rule, rs, LANDLOCK_RULE_PATH_BENEATH, &pb, 0);
	close(fd);
	return r;
}

#define KEYED(b) ((b)->cache_fd >= 0 || (b)->seed_fd >= 0 || (b)->pack_fd >= 0)

/* a rule for a directory the broker already holds (the seed: read only) */
static int ll_rule_fd(int rs, int fd, uint64_t access, uint64_t handled)
{
	struct landlock_path_beneath_attr pb = { .allowed_access = access & handled, .parent_fd = fd };
	return (int)syscall(SYS_landlock_add_rule, rs, LANDLOCK_RULE_PATH_BENEATH, &pb, 0);
}

/* the broker's filesystem view (with_cache), and the translator's (a nested domain without the cache: what the
   translator writes never outlives the boot); 0, or -1 if Landlock is missing or refused */
static int confine(const struct broker *b, int with_cache)
{
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
		return -1;
	long abi = syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
	if (abi < 1)
		return -1;
	uint64_t handled = (1ull << 13) - 1;   /* ABI 1: EXECUTE .. MAKE_SYM */
	if (abi >= 2)
		handled |= LANDLOCK_ACCESS_FS_REFER;
	if (abi >= 3)
		handled |= LANDLOCK_ACCESS_FS_TRUNCATE;
	struct landlock_ruleset_attr a;
	memset(&a, 0, sizeof(a));
	a.handled_access_fs = handled;
	int rs = (int)syscall(SYS_landlock_create_ruleset, &a, offsetof(struct landlock_ruleset_attr, handled_access_net), 0);
	if (rs < 0)
		return -1;
	const uint64_t rx = LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR;
	const uint64_t rw = rx | LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_REMOVE_FILE |
	                    LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_TRUNCATE;
	int bad = ll_rule(rs, "/usr", rx, handled) || ll_rule(rs, "/lib", rx, handled) ||
	          ll_rule(rs, "/lib64", rx, handled) || ll_rule(rs, "/etc/ld.so.cache", rx, handled) ||
	          ll_rule(rs, b->dir, rx, handled) || ll_rule(rs, b->work, rw, handled) ||
	          ll_rule(rs, "/dev/null", LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE, handled) ||
	          (with_cache && b->cache_fd >= 0 && ll_rule(rs, b->cache, rw & ~LANDLOCK_ACCESS_FS_EXECUTE, handled)) ||
	          (with_cache && b->seed_fd >= 0 &&
	           ll_rule_fd(rs, b->seed_fd, LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR, handled));
	int r = bad ? -1 : (int)syscall(SYS_landlock_restrict_self, rs, 0);
	close(rs);
	return r ? -1 : 0;
}

/* run the translator; status 0 or -45 with msg */
static int run_m2v(struct broker *b, char *const *args, uint32_t nargs, char *msg, size_t msgcap, int *cacheable)
{
	*cacheable = 0;
	char exe[600], profile[600], in[96], out[96], meta[96], repro[96], tmpdir[96];
	snprintf(exe, sizeof(exe), "%s/metal2vulkan", b->dir);
	if (b->profile[0])
		snprintf(profile, sizeof(profile), "%s", b->profile);
	else
		snprintf(profile, sizeof(profile), "%s/profile.json", b->dir);
	snprintf(in, sizeof(in), "%s/in.metallib", b->work);
	snprintf(out, sizeof(out), "%s/out.spv", b->work);
	snprintf(meta, sizeof(meta), "%s/meta.json", b->work);
	snprintf(repro, sizeof(repro), "METAL2VULKAN_REPRO_DIR=%s/repro", b->work);
	snprintf(tmpdir, sizeof(tmpdir), "TMPDIR=%s", b->work);
	const char *argv[XL_MAX_ARGS + 16];
	uint32_t n = 0;
	argv[n++] = "metal2vulkan";
	argv[n++] = in;
	argv[n++] = out;
	argv[n++] = "--profile";
	argv[n++] = profile;
	argv[n++] = "--emit-meta";
	argv[n++] = meta;
	argv[n++] = "--timeout-ms";
	argv[n++] = "20000";
	for (uint32_t i = 0; i < nargs && n < XL_MAX_ARGS + 15; i++)
		argv[n++] = args[i];
	argv[n] = NULL;
	char *envp[] = { "PATH=/usr/bin:/bin", "HOME=/nonexistent", "LC_ALL=C", tmpdir, repro, NULL };
	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC)) {
		snprintf(msg, msgcap, "broker: pipe failed");
		return -5;
	}
	pid_t pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		snprintf(msg, msgcap, "broker: fork failed");
		return -5;
	}
	if (pid == 0) {
		int nul = open("/dev/null", O_RDONLY);
		if (nul >= 0)
			dup2(nul, 0);
		dup2(pfd[1], 1);
		dup2(pfd[1], 2);
		struct rlimit rl = { XL_CPU_S, XL_CPU_S };
		setrlimit(RLIMIT_CPU, &rl);
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (b->nested && confine(b, 0))
			_exit(126);
		execve(exe, (char *const *)argv, envp);
		_exit(127);
	}
	close(pfd[1]);
	char text[4096];
	size_t tl = 0;
	uint64_t deadline = now_ns() + (uint64_t)XL_TIMEOUT_S * 1000000000ull;
	int status = 0, done = 0, timed_out = 0;
	for (;;) {
		struct pollfd p = { pfd[0], POLLIN, 0 };
		int64_t left = (int64_t)(deadline - now_ns()) / 1000000;
		if (left <= 0) {
			kill(pid, SIGKILL);
			timed_out = 1;
			break;
		}
		if (poll(&p, 1, left > 1000 ? 1000 : (int)left) > 0) {
			char junk[512];
			ssize_t k = read(pfd[0], tl < sizeof(text) - 1 ? text + tl : junk,
			                 tl < sizeof(text) - 1 ? sizeof(text) - 1 - tl : sizeof(junk));
			if (k <= 0)
				break;   /* EOF: the translator exited (or closed its output) */
			if (tl < sizeof(text) - 1)
				tl += (size_t)k;
		}
	}
	close(pfd[0]);
	while (!done) {
		pid_t w = waitpid(pid, &status, 0);
		if (w == pid || (w < 0 && errno != EINTR))
			done = 1;
	}
	text[tl] = 0;
	if (!timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		*cacheable = 1;
		return 0;
	}
	/* a refusal (the translator exited on its own with a status) is cached; timeouts, signals and spawn failures
	   may not recur */
	*cacheable = !timed_out && WIFEXITED(status) && WEXITSTATUS(status) != 126 && WEXITSTATUS(status) != 127;
	/* first FALLBACK / error line, or the exit status */
	const char *why = strstr(text, "FALLBACK");
	if (!why)
		why = tl ? text : "";
	size_t wl = strcspn(why, "\n");
	if (timed_out)
		snprintf(msg, msgcap, "translator timed out after %d s", XL_TIMEOUT_S);
	else if (wl)
		snprintf(msg, msgcap, "%.*s", (int)(wl < msgcap - 1 ? wl : msgcap - 1), why);
	else
		snprintf(msg, msgcap, "translator exited with status %d", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
	return -45;
}

/* ------------------------------------------------------------------ disk cache (broker side) */
static void hexkey(const uint8_t key[32], char out[80])
{
	for (int i = 0; i < 32; i++)
		snprintf(out + 2 * i, 3, "%02x", key[i]);
	snprintf(out + 64, 16, ".m2v");
}

static int hash_fd(int fd, uint64_t len, uint8_t out[32])
{
	static uint8_t buf[1u << 16];
	struct sha256 c;
	sha_init(&c);
	for (uint64_t off = 0; off < len;) {
		size_t want = len - off < sizeof(buf) ? (size_t)(len - off) : sizeof(buf);
		ssize_t k = pread(fd, buf, want, (off_t)off);
		if (k <= 0)
			return -1;
		sha_add(&c, buf, (size_t)k);
		off += (uint64_t)k;
	}
	sha_done(&c, out);
	return 0;
}

/* an entry's bytes for key (a private cache file or a pack's entry): format, key, translator identity, lengths and
   checksum; 0 and *h, or -1 */
static int entry_ok(const struct broker *b, const uint8_t *e, uint64_t size, const uint8_t key[32],
                    struct xl_cache_hdr *h)
{
	if (size < sizeof(*h) + 32 || size > sizeof(*h) + XL_MAX_OUT + 32)
		return -1;
	memcpy(h, e, sizeof(*h));
	uint64_t body = (uint64_t)h->vert_len + h->frag_len + h->meta_len;
	uint8_t sum[32];
	if (memcmp(h->magic, XL_CACHE_MAGIC, 8) || memcmp(h->key, key, 32) || memcmp(h->xlatid, b->xlatid, 32) ||
	    body > XL_MAX_OUT || sizeof(*h) + body + 32 != size || (h->status != 0 && h->status != -45) ||
	    (!h->status && (!h->vert_len || !h->meta_len)))
		return -1;
	uxl_sha256(e, sizeof(*h) + body, sum);
	if (memcmp(sum, e + sizeof(*h) + body, 32))
		return -1;
	h->msg[sizeof(h->msg) - 1] = 0;
	return 0;
}

/* the reply for a checked entry: 0, or -1 (no memfd) */
static int entry_reply(const uint8_t *e, const struct xl_cache_hdr *h, struct xl_rep_hdr *rep, int *reply_fd)
{
	memcpy(rep->msg, h->msg, sizeof(rep->msg));
	rep->status = h->status;
	if (!h->status) {
		uint64_t body = (uint64_t)h->vert_len + h->frag_len + h->meta_len;
		int rf = memfd_create("xnu-um-xlat-reply", MFD_CLOEXEC);
		if (rf < 0 || write_all(rf, e + sizeof(*h), (size_t)body)) {
			if (rf >= 0)
				close(rf);
			rep->status = -5;
			return -1;
		}
		*reply_fd = rf;
		rep->vert_len = h->vert_len;
		rep->frag_len = h->frag_len;
		rep->meta_len = h->meta_len;
	}
	return 0;
}

/* the private cache: a hit fills rep (and *reply_fd for a translation); 0, or -1 for a miss (absent, another
   translator's, another format's or corrupt entry: the translation is made again and replaces it) */
static int cache_get(struct broker *b, const uint8_t key[32], struct xl_rep_hdr *rep, int *reply_fd)
{
	char name[80];
	hexkey(key, name);
	int fd = openat(b->cache_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -1;
	struct stat st;
	struct xl_cache_hdr h;
	uint8_t *e = NULL;
	int rc = -1;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size >= sizeof(h) + 32 &&
	    (uint64_t)st.st_size <= sizeof(h) + XL_MAX_OUT + 32 && (e = malloc((size_t)st.st_size)) &&
	    pread(fd, e, (size_t)st.st_size, 0) == (ssize_t)st.st_size && !entry_ok(b, e, (uint64_t)st.st_size, key, &h) &&
	    !entry_reply(e, &h, rep, reply_fd)) {
		rep->flags |= XL_REP_DISK;
		b->hits++;
		rc = 0;
	}
	free(e);
	close(fd);
	return rc;
}

static int pack_cmp(const void *k, const void *e)
{
	return memcmp(k, ((const struct uxl_pack_ent *)e)->key, 32);
}

/* h11: the seed pack, after the private cache missed: the index entry, its bytes' SHA-256, then the private entry's
   checks. An indexed entry that fails one is counted and logged (the operator's pack is damaged) and is a miss. */
static int pack_get(struct broker *b, const uint8_t key[32], struct xl_rep_hdr *rep, int *reply_fd)
{
	const struct uxl_pack_ent *pe = bsearch(key, b->pack_idx, b->pack_n, sizeof(*pe), pack_cmp);
	if (!pe)
		return -1;
	struct xl_cache_hdr h;
	uint8_t sum[32], *e = malloc((size_t)pe->len);
	int rc = -1;
	if (e && pread(b->pack_fd, e, (size_t)pe->len, (off_t)pe->off) == (ssize_t)pe->len) {
		uxl_sha256(e, (size_t)pe->len, sum);
		if (!memcmp(sum, pe->sha, 32) && !entry_ok(b, e, pe->len, key, &h) && !entry_reply(e, &h, rep, reply_fd))
			rc = 0;
	}
	free(e);
	if (!rc) {
		rep->flags |= XL_REP_DISK | XL_REP_SEED;
		b->seed_hits++;
	} else if (b->seed_bad++ < 8) {
		char name[80];
		hexkey(key, name);
		fprintf(stderr, "xnu-um-xlat: seed pack entry %.64s rejected (its bytes, key, translator, header or checksum "
		        "do not match): translated instead\n", name);
	}
	return rc;
}

static void cache_put(struct broker *b, const uint8_t key[32], int32_t status, const char *msg, uint8_t *const data[3],
                      const uint32_t len[3])
{
	uint64_t body = status ? 0 : (uint64_t)len[0] + len[1] + len[2];
	uint64_t total = sizeof(struct xl_cache_hdr) + body + 32;
	if (b->cache_fd < 0 || b->cache_bytes + total > XL_CACHE_MAX)   /* the seed alone: nothing is written */
		return;                        /* full: translations still work, they are just not kept */
	uint8_t *e = malloc((size_t)total);
	if (!e)
		return;
	struct xl_cache_hdr h;
	memset(&h, 0, sizeof(h));
	memcpy(h.magic, XL_CACHE_MAGIC, 8);
	memcpy(h.key, key, 32);
	memcpy(h.xlatid, b->xlatid, 32);
	h.status = status;
	snprintf(h.msg, sizeof(h.msg), "%s", msg);
	uint64_t off = sizeof(h);
	if (!status) {
		h.vert_len = len[0];
		h.frag_len = len[1];
		h.meta_len = len[2];
		for (int i = 0; i < 3; i++)
			if (len[i]) {
				memcpy(e + off, data[i], len[i]);
				off += len[i];
			}
	}
	memcpy(e, &h, sizeof(h));
	uxl_sha256(e, (size_t)off, e + off);
	char name[80], tmp[96];
	hexkey(key, name);
	snprintf(tmp, sizeof(tmp), "%.64s.tmp", name);
	int fd = openat(b->cache_fd, tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd >= 0) {
		int bad = write_all(fd, e, (size_t)total);
		bad |= close(fd);
		/* replace atomically: a reader sees the old entry or the whole new one */
		if (!bad && !renameat(b->cache_fd, tmp, b->cache_fd, name)) {
			b->cache_bytes += total;
			b->stores++;
		}
	}
	free(e);
}

/* named blobs (the engine's own driver caches, e.g. VkPipelineCache data): <cache>/<name>.blob = 16-byte header
   (magic, length), data, SHA-256 of both; one per name, replaced atomically, at most XL_BLOB_MAX bytes */
static int blob_name_ok(const char *n)
{
	size_t l = strlen(n);
	if (!l || l > 96)
		return 0;
	for (size_t i = 0; i < l; i++)
		if (!((n[i] >= 'a' && n[i] <= 'z') || (n[i] >= '0' && n[i] <= '9') || n[i] == '-'))
			return 0;
	return 1;
}

static int blob_get(struct broker *b, const char *name, struct xl_rep_hdr *rep, int *reply_fd)
{
	char fn[128];
	snprintf(fn, sizeof(fn), "%s.blob", name);
	int fd = openat(b->cache_fd, fn, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		snprintf(rep->msg, sizeof(rep->msg), "no blob");
		return -2;
	}
	struct stat st;
	uint8_t *e = NULL;
	int rc = -22;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 48 || (uint64_t)st.st_size > XL_BLOB_MAX + 48u ||
	    !(e = malloc((size_t)st.st_size)) || pread(fd, e, (size_t)st.st_size, 0) != (ssize_t)st.st_size)
		goto out;
	uint64_t len;
	memcpy(&len, e + 8, 8);
	uint8_t sum[32];
	if (memcmp(e, XL_BLOB_MAGIC, 8) || len + 48 != (uint64_t)st.st_size)
		goto out;
	uxl_sha256(e, (size_t)len + 16, sum);
	if (memcmp(sum, e + 16 + len, 32))
		goto out;
	int rf = memfd_create("xnu-um-xlat-blob", MFD_CLOEXEC);
	if (rf < 0 || write_all(rf, e + 16, (size_t)len)) {
		if (rf >= 0)
			close(rf);
		goto out;
	}
	*reply_fd = rf;
	rep->meta_len = (uint32_t)len;
	rc = 0;
out:
	if (rc)
		snprintf(rep->msg, sizeof(rep->msg), "blob unreadable or corrupt");
	free(e);
	close(fd);
	return rc;
}

static int blob_put(struct broker *b, const char *name, int src, uint64_t len)
{
	if (len > XL_BLOB_MAX)
		return -27;
	uint8_t *e = malloc((size_t)len + 48);
	if (!e)
		return -12;
	memcpy(e, XL_BLOB_MAGIC, 8);
	memcpy(e + 8, &len, 8);
	int rc = -5;
	if (pread(src, e + 16, (size_t)len, 0) == (ssize_t)len) {
		uxl_sha256(e, (size_t)len + 16, e + 16 + len);
		char fn[128], tmp[136];
		snprintf(fn, sizeof(fn), "%s.blob", name);
		snprintf(tmp, sizeof(tmp), "%s.tmp", fn);
		int fd = openat(b->cache_fd, tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
		if (fd >= 0) {
			int bad = write_all(fd, e, (size_t)len + 48);
			bad |= close(fd);
			if (!bad && !renameat(b->cache_fd, tmp, b->cache_fd, fn))
				rc = 0;
		}
	}
	free(e);
	return rc;
}

/* at start, before confinement: open the directory, check it is private, count what it holds */
static const char *cache_open(struct broker *b, const char *dir)
{
	b->cache_fd = -1;
	if (!dir || !*dir)
		return NULL;
	if (strlen(dir) >= sizeof(b->cache))
		return "disk cache path too long";
	snprintf(b->cache, sizeof(b->cache), "%s", dir);
	int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	struct stat st;
	if (fd < 0)
		return "disk cache directory missing";
	if (fstat(fd, &st) || st.st_uid != getuid() || (st.st_mode & 077)) {
		close(fd);
		return "disk cache directory is not private (owner and mode 0700 required)";
	}
	DIR *dp = fdopendir(dup(fd));
	for (struct dirent *de; dp && (de = readdir(dp));) {
		size_t l = strlen(de->d_name);
		struct stat es;
		if (l > 4 && !strcmp(de->d_name + l - 4, ".m2v") &&
		    !fstatat(fd, de->d_name, &es, AT_SYMLINK_NOFOLLOW) && S_ISREG(es.st_mode))
			b->cache_bytes += (uint64_t)es.st_size;
	}
	if (dp)
		closedir(dp);
	close(fd);
	b->cache_fd = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (b->cache_fd < 0)
		return "disk cache directory missing";
	return NULL;
}

/* h10: the seed the launcher passed (fd 4 here): a directory nobody can write, owned by this uid or root (h11: of
   seed packs; the broker's is opened once its identity is known, pack_open) */
static const char *seed_open(struct broker *b)
{
	struct stat st;
	if (b->seed_fd < 0)
		return NULL;
	if (fstat(b->seed_fd, &st) || !S_ISDIR(st.st_mode) || (st.st_mode & 0222) ||
	    (st.st_uid != getuid() && st.st_uid != 0)) {
		close(b->seed_fd);
		b->seed_fd = -1;
		return "seed refused (a directory nobody can write required)";
	}
	return NULL;
}

/* ------------------------------------------------------------------ h11: translator identity */
/* SHA-256 of a whole file into c, preceded by a field tag and its length; 0, or -1 (unreadable) */
static int hash_file(struct sha256 *c, const char *tag, const char *path, uint64_t *size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size > UXL_PACK_MAX_BYTES) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	uint64_t len = (uint64_t)st.st_size;
	sha_add(c, tag, strlen(tag) + 1);
	sha_add(c, &len, 8);
	static uint8_t buf[1u << 16];
	int rc = 0;
	for (uint64_t off = 0; off < len && !rc;) {
		size_t want = len - off < sizeof(buf) ? (size_t)(len - off) : sizeof(buf);
		ssize_t k = pread(fd, buf, want, (off_t)off);
		if (k <= 0)
			rc = -1;
		else {
			sha_add(c, buf, (size_t)k);
			off += (uint64_t)k;
		}
	}
	close(fd);
	*size = len;
	return rc;
}

static int str_cmp(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* llvm-as's LLVM: the shared objects libLLVM*.so* in <its real directory>/../lib, by name, size and mtime (129 MB:
   hashing the bytes would cost ~0.5 s at every start; a package upgrade changes size or mtime). Their count. */
static unsigned hash_libllvm(struct sha256 *c, const char *tool)
{
	char real[4096], lib[4200];
	if (!realpath(tool, real))
		return 0;
	char *slash = strrchr(real, '/');
	if (!slash)
		return 0;
	*slash = 0;
	snprintf(lib, sizeof(lib), "%s/../lib", real);
	DIR *d = opendir(lib);
	char *names[64];
	unsigned n = 0;
	for (struct dirent *de; d && (de = readdir(d));)
		if (!strncmp(de->d_name, "libLLVM", 7) && strstr(de->d_name, ".so") && n < 64 &&
		    (names[n] = strdup(de->d_name)))
			n++;
	if (d)
		closedir(d);
	qsort(names, n, sizeof(names[0]), str_cmp);
	for (unsigned i = 0; i < n; i++) {
		char p[4500];
		struct stat st;
		snprintf(p, sizeof(p), "%s/%s", lib, names[i]);
		uint64_t v[3] = { 0, 0, 0 };
		if (!stat(p, &st)) {
			v[0] = (uint64_t)st.st_size;
			v[1] = (uint64_t)st.st_mtim.tv_sec;
			v[2] = (uint64_t)st.st_mtim.tv_nsec;
		}
		sha_add(c, names[i], strlen(names[i]) + 1);
		sha_add(c, v, sizeof(v));
		free(names[i]);
	}
	return n;
}

int uxl_xlatid(const char *dir, uint8_t out[32], char *desc, size_t desccap)
{
	struct sha256 c;
	char path[600], d[512];
	size_t dl = 0;
	uint64_t sz = 0;
	const uint32_t ver[2] = { XL_ENTRY_FORMAT, XL_BROKER_VERSION };
	sha_init(&c);
	sha_add(&c, "xnu-um-m2v-xlatid-v1", 21);
	sha_add(&c, ver, sizeof(ver));
	static const char *const own[2] = { "metal2vulkan", "profile.json" };
	for (int i = 0; i < 2; i++) {
		snprintf(path, sizeof(path), "%s/%s", dir, own[i]);
		if (hash_file(&c, own[i], path, &sz)) {
			if (desc && desccap)
				snprintf(desc, desccap, "%s unreadable", path);
			return -1;
		}
		dl += (size_t)snprintf(d + dl, sizeof(d) - dl, "%s%s %llu B", i ? ", " : "", own[i], (unsigned long long)sz);
	}
	/* what metal2vulkan runs from the broker's PATH (/usr/bin:/bin): the first of each name found decides */
	static const char *const tools[3] = { "llvm-as", "llvm-as-19", "spirv-val" }, *const bins[2] = { "/usr/bin", "/bin" };
	for (int t = 0; t < 3; t++) {
		int found = 0;
		for (int k = 0; k < 2 && !found; k++) {
			snprintf(path, sizeof(path), "%s/%s", bins[k], tools[t]);
			struct stat st;
			if (stat(path, &st) || !S_ISREG(st.st_mode) || access(path, X_OK))
				continue;
			found = 1;
			if (hash_file(&c, tools[t], path, &sz)) {
				if (desc && desccap)
					snprintf(desc, desccap, "%s unreadable", path);
				return -1;
			}
			unsigned nl = t < 2 ? hash_libllvm(&c, path) : 0;
			if (dl < sizeof(d))
				dl += (size_t)snprintf(d + dl, sizeof(d) - dl, ", %s %llu B%s", path, (unsigned long long)sz,
				                       nl ? " + libLLVM by stat" : "");
		}
		if (!found) {
			sha_add(&c, tools[t], strlen(tools[t]) + 1);
			sha_add(&c, "absent", 7);
			if (dl < sizeof(d))
				dl += (size_t)snprintf(d + dl, sizeof(d) - dl, ", no %s", tools[t]);
		}
	}
	sha_done(&c, out);
	if (desc && desccap)
		snprintf(desc, desccap, "%s", d);
	return 0;
}

static void hex32(const uint8_t v[32], char out[65])
{
	for (int i = 0; i < 32; i++)
		snprintf(out + 2 * i, 3, "%02x", v[i]);
}

static void pack_name(const uint8_t xlatid[32], char out[96])
{
	char h[65];
	hex32(xlatid, h);
	snprintf(out, 96, "seed-%s.m2vpack", h);
}

/* the cache key's translator part: the identity and the device profile (once known) */
static void ident_fold(struct broker *b)
{
	struct sha256 c;
	sha_init(&c);
	sha_add(&c, "m2v-key-v2", 11);
	sha_add(&c, b->xlatid, 32);
	if (b->have_dp) {
		sha_add(&c, "device-profile", 15);
		sha_add(&c, b->dp_sum, 32);
	}
	sha_done(&c, b->ident);
}

/* h11: seed-<xlatid>.m2vpack from the seed directory, its header and index checked once (a damaged or foreign pack
   is refused whole; an entry is checked again when it is read). The directory fd is closed: the pack is all the
   broker reads there. Logged once either way. */
static void pack_open(struct broker *b)
{
	if (b->seed_fd < 0)
		return;
	uint64_t t0 = now_ns();
	char name[96];
	pack_name(b->xlatid, name);
	int fd = openat(b->seed_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	int err = errno;
	close(b->seed_fd);
	b->seed_fd = -1;
	if (fd < 0) {
		fprintf(stderr, "xnu-um-xlat: no %s in the seed directory (%s): no seed for this translator\n", name,
		        err == ENOENT ? "none built for it" : strerror(err));
		return;
	}
	struct stat st;
	struct uxl_pack_hdr h;
	struct uxl_pack_ent *ix = NULL;
	const char *why = NULL;
	uint64_t ib = 0;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode))
		why = "not a regular file";
	else if (st.st_mode & 0222)
		why = "writable (a pack is made read-only: mode 0444)";
	else if (st.st_uid != getuid() && st.st_uid != 0)
		why = "owned by another user";
	else if ((uint64_t)st.st_size < sizeof(h) || (uint64_t)st.st_size > UXL_PACK_MAX_BYTES)
		why = "size out of range";
	else if (pread(fd, &h, sizeof(h), 0) != (ssize_t)sizeof(h))
		why = "header unreadable";
	else if (memcmp(h.magic, UXL_PACK_MAGIC, 8) || h.version != UXL_PACK_VERSION)
		why = "not a seed pack of this format";
	else if (memcmp(h.xlatid, b->xlatid, 32))
		why = "its header names another translator identity";
	else if (h.file_size != (uint64_t)st.st_size)
		why = "truncated or extended since it was written";
	else if (!h.count || h.count > UXL_PACK_MAX_N || h.index_off < sizeof(h) ||
	         h.index_off > h.file_size || (ib = (uint64_t)h.count * sizeof(*ix)) > h.file_size - h.index_off)
		why = "index out of range";
	else if (!(ix = malloc((size_t)ib)) || pread(fd, ix, (size_t)ib, (off_t)h.index_off) != (ssize_t)ib)
		why = "index unreadable";
	if (!why) {
		struct sha256 c;
		uint8_t want[32], sum[32];
		memcpy(want, h.sum, 32);
		memset(h.sum, 0, 32);
		sha_init(&c);
		sha_add(&c, &h, sizeof(h));
		sha_add(&c, ix, (size_t)ib);
		sha_done(&c, sum);
		if (memcmp(sum, want, 32))
			why = "header or index checksum mismatch";
		uint64_t lo = h.index_off + ib;
		for (uint32_t i = 0; i < h.count && !why; i++) {
			if (i && memcmp(ix[i - 1].key, ix[i].key, 32) >= 0)
				why = "index not sorted by key";
			else if (ix[i].off < lo || ix[i].off > h.file_size || ix[i].len > h.file_size - ix[i].off ||
			         ix[i].len < sizeof(struct xl_cache_hdr) + 32 ||
			         ix[i].len > sizeof(struct xl_cache_hdr) + XL_MAX_OUT + 32)
				why = "an index entry is out of range";
		}
	}
	if (why) {
		fprintf(stderr, "xnu-um-xlat: seed pack %s refused: %s; no seed\n", name, why);
		free(ix);
		close(fd);
		return;
	}
	b->pack_fd = fd;
	b->pack_idx = ix;
	b->pack_n = h.count;
	fprintf(stderr, "xnu-um-xlat: seed pack %s: %u entries, %llu bytes, header and index checked in %.2f ms\n", name,
	        h.count, (unsigned long long)h.file_size, (double)(now_ns() - t0) / 1e6);
}

/* the identity thread (or inline if no thread starts): hash the translator, then open this identity's pack */
static void *ident_thread(void *arg)
{
	struct broker *b = arg;
	uint64_t t0 = now_ns();
	char desc[512], hx[65];
	if (b->id_thread)                  /* behind metald's own start (Vulkan init, warm-up) where they compete */
		setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
	if (uxl_xlatid(b->dir, b->xlatid, desc, sizeof(desc))) {
		fprintf(stderr, "xnu-um-xlat: translator identity unreadable (%s): disk cache and seed off\n", desc);
		return NULL;
	}
	b->id_ok = 1;
	hex32(b->xlatid, hx);
	fprintf(stderr, "xnu-um-xlat: translator identity %s (%s) in %.1f ms\n", hx, desc, (double)(now_ns() - t0) / 1e6);
	pack_open(b);
	return NULL;
}

/* before anything that uses the key, the private cache's entries or the seed: the identity is known. Unreadable: no
   cache and no seed (a translation keyed by a guess could be another translator's) */
static void ident_wait(struct broker *b)
{
	if (b->id_state != 1)
		return;
	if (b->id_thread)
		pthread_join(b->idt, NULL);
	b->id_state = 2;
	if (!b->id_ok) {
		if (b->cache_fd >= 0)
			close(b->cache_fd);
		if (b->seed_fd >= 0)
			close(b->seed_fd);
		b->cache_fd = b->seed_fd = -1;
	}
	ident_fold(b);
}

/* ------------------------------------------------------------------ h11: writing a seed pack (make seed) */
struct pk_in { uint8_t key[32]; uint8_t *e; uint64_t len; };

static int pk_cmp(const void *a, const void *b)
{
	return memcmp(((const struct pk_in *)a)->key, ((const struct pk_in *)b)->key, 32);
}

static int unhex32(const char *s, uint8_t out[32])
{
	for (int i = 0; i < 64; i++) {
		char ch = s[i];
		int v = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
		if (v < 0)
			return -1;
		if (i & 1)
			out[i / 2] |= (uint8_t)v;
		else
			out[i / 2] = (uint8_t)(v << 4);
	}
	return 0;
}

int uxl_pack_write(const char *xlat_dir, const char *from, const char *seed_dir, char *msg, size_t msgcap)
{
	struct broker b;                   /* only xlatid: entry_ok's identity check */
	memset(&b, 0, sizeof(b));
	char desc[512], name[96];
	if (uxl_xlatid(xlat_dir, b.xlatid, desc, sizeof(desc))) {
		snprintf(msg, msgcap, "translator identity: %s", desc);
		return -2;
	}
	pack_name(b.xlatid, name);
	if (mkdir(seed_dir, 0700) && errno != EEXIST) {
		snprintf(msg, msgcap, "cannot create %s: %s", seed_dir, strerror(errno));
		return -errno;
	}
	int sd = open(seed_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	struct stat st;
	if (sd < 0 || fstat(sd, &st)) {
		snprintf(msg, msgcap, "%s: not a directory", seed_dir);
		if (sd >= 0)
			close(sd);
		return -20;
	}
	if (!fstatat(sd, name, &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT) {
		snprintf(msg, msgcap, "%s/%s exists (a pack is immutable: this translator's is built once)", seed_dir, name);
		close(sd);
		return -17;
	}
	int fd = open(from, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	DIR *dp = fd >= 0 ? fdopendir(fd) : NULL;
	if (!dp) {
		snprintf(msg, msgcap, "%s: not a directory", from);
		if (fd >= 0)
			close(fd);
		close(sd);
		return -20;
	}
	struct pk_in *in = NULL;
	uint32_t n = 0, cap = 0, foreign = 0, other = 0, bad = 0;
	uint64_t bytes = 0;
	int rc = 0;
	for (struct dirent *de; (de = readdir(dp)) && !rc;) {
		uint8_t key[32];
		if (strlen(de->d_name) != 68 || strcmp(de->d_name + 64, ".m2v") || unhex32(de->d_name, key))
			continue;
		int ef = openat(fd, de->d_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		struct stat es;
		struct xl_cache_hdr h;
		uint8_t *e = NULL;
		if (ef < 0 || fstat(ef, &es) || !S_ISREG(es.st_mode) || es.st_size < 8 ||   /* sizes: entry_ok's */
		    (uint64_t)es.st_size > sizeof(h) + XL_MAX_OUT + 32 || !(e = malloc((size_t)es.st_size)) ||
		    pread(ef, e, (size_t)es.st_size, 0) != (ssize_t)es.st_size) {
			bad++;
		} else if (memcmp(e, XL_CACHE_MAGIC, 8)) {
			other++;                   /* format 1 (before h11) or not an entry */
		} else if ((uint64_t)es.st_size >= sizeof(h) &&
		           memcmp(((struct xl_cache_hdr *)(void *)e)->xlatid, b.xlatid, 32)) {
			foreign++;
		} else if (entry_ok(&b, e, (uint64_t)es.st_size, key, &h)) {
			bad++;
		} else if (n == UXL_PACK_MAX_N || bytes + (uint64_t)es.st_size > UXL_PACK_MAX_BYTES / 2) {
			rc = -27;
		} else {
			if (n == cap) {
				struct pk_in *g = realloc(in, (cap ? 2 * cap : 256) * sizeof(*in));
				if (!g) {
					rc = -12;
					free(e);
					if (ef >= 0)
						close(ef);
					break;
				}
				in = g;
				cap = cap ? 2 * cap : 256;
			}
			memcpy(in[n].key, key, 32);
			in[n].e = e;
			in[n].len = (uint64_t)es.st_size;
			bytes += in[n].len;
			n++;
			e = NULL;
		}
		free(e);
		if (ef >= 0)
			close(ef);
	}
	closedir(dp);
	char skipped[160];
	snprintf(skipped, sizeof(skipped), "skipped: %u from another translator, %u of another format, %u damaged",
	         foreign, other, bad);
	if (!rc && !n) {
		snprintf(msg, msgcap, "no entry of this translator in %s (%s)", from, skipped);
		rc = -61;
	} else if (rc) {
		snprintf(msg, msgcap, rc == -27 ? "too many entries for one pack" : "out of memory");
	}
	struct uxl_pack_hdr ph;
	struct uxl_pack_ent *ix = NULL;
	if (!rc) {
		qsort(in, n, sizeof(*in), pk_cmp);
		memset(&ph, 0, sizeof(ph));
		memcpy(ph.magic, UXL_PACK_MAGIC, 8);
		ph.version = UXL_PACK_VERSION;
		ph.count = n;
		memcpy(ph.xlatid, b.xlatid, 32);
		ph.index_off = sizeof(ph);
		uint64_t off = sizeof(ph) + (uint64_t)n * sizeof(*ix);
		if (!(ix = calloc(n, sizeof(*ix)))) {
			rc = -12;
			snprintf(msg, msgcap, "out of memory");
		}
		for (uint32_t i = 0; i < n && !rc; i++) {
			memcpy(ix[i].key, in[i].key, 32);
			ix[i].off = off;
			ix[i].len = in[i].len;
			uxl_sha256(in[i].e, (size_t)in[i].len, ix[i].sha);
			off += in[i].len;
		}
		ph.file_size = off;
		struct sha256 c;
		sha_init(&c);
		sha_add(&c, &ph, sizeof(ph));
		sha_add(&c, ix, (size_t)n * sizeof(*ix));
		sha_done(&c, ph.sum);
	}
	/* the directory writable for as long as it takes (O_TMPFILE needs it), then left a-w once the pack is in it */
	struct stat ds;
	mode_t dmode = !fstat(sd, &ds) ? ds.st_mode & 07777 : 0500;
	int added_w = 0, tf = -1;
	if (!rc && !(dmode & S_IWUSR)) {
		if (fchmod(sd, dmode | S_IWUSR)) {
			rc = -errno;
			snprintf(msg, msgcap, "cannot make %s writable to add the pack: %s", seed_dir, strerror(errno));
		}
		added_w = !rc;
	}
	if (!rc && (tf = openat(sd, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600)) < 0) {
		rc = -errno;
		snprintf(msg, msgcap, "cannot create an unnamed file in %s: %s", seed_dir, strerror(errno));
	}
	if (!rc) {
		char proc[64];
		snprintf(proc, sizeof(proc), "/proc/self/fd/%d", tf);
		int w = write_all(tf, &ph, sizeof(ph)) || write_all(tf, ix, (size_t)n * sizeof(*ix));
		for (uint32_t i = 0; i < n && !w; i++)
			w = write_all(tf, in[i].e, (size_t)in[i].len);
		if (w || fchmod(tf, 0444) || fsync(tf)) {
			rc = -5;
			snprintf(msg, msgcap, "cannot write the pack in %s: %s", seed_dir, strerror(errno));
		} else if (linkat(AT_FDCWD, proc, sd, name, AT_SYMLINK_FOLLOW)) {
			rc = errno == EEXIST ? -17 : -errno;
			snprintf(msg, msgcap, "cannot name the pack %s/%s: %s", seed_dir, name, strerror(errno));
		} else {
			fsync(sd);
			snprintf(msg, msgcap, "%s/%s: %u entries, %llu bytes (%s)", seed_dir, name, n,
			         (unsigned long long)ph.file_size, skipped);
		}
	}
	if (tf >= 0)
		close(tf);
	if (!rc)
		fchmod(sd, dmode & ~0222u);   /* frozen: the launcher refuses a seed directory anyone can write */
	else if (added_w)
		fchmod(sd, dmode);
	close(sd);
	for (uint32_t i = 0; i < n; i++)
		free(in[i].e);
	free(in);
	free(ix);
	return rc ? rc : (int)n;
}

/* ------------------------------------------------------------------ device profile (XL_OP_PROFILE) */
/* The translator refuses a pipeline whose attachment formats its profile does not list with the usage the pipeline
   needs. profile.json is the runtime floor (Vulkan 1.2's required formats); depth/stencil attachment formats beyond
   D16 are optional in Vulkan, so metald reports what its device has and the broker adds those formats to the floor
   profile as one more capability, in a copy in its work directory. Only formats and features named here pass. */
static const struct { uint32_t vk; const char *n; } devfmts[] = {
	{ 124, "VK_FORMAT_D16_UNORM" }, { 125, "VK_FORMAT_X8_D24_UNORM_PACK32" }, { 126, "VK_FORMAT_D32_SFLOAT" },
	{ 127, "VK_FORMAT_S8_UINT" }, { 128, "VK_FORMAT_D16_UNORM_S8_UINT" }, { 129, "VK_FORMAT_D24_UNORM_S8_UINT" },
	{ 130, "VK_FORMAT_D32_SFLOAT_S8_UINT" },
};
static const struct { uint32_t bit; const char *n; } devfeats[] = {
	{ 0x1, "VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT" }, { 0x200, "VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT" },
	{ 0x400, "VK_FORMAT_FEATURE_BLIT_SRC_BIT" }, { 0x800, "VK_FORMAT_FEATURE_BLIT_DST_BIT" },
	{ 0x1000, "VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT" }, { 0x4000, "VK_FORMAT_FEATURE_TRANSFER_SRC_BIT" },
	{ 0x8000, "VK_FORMAT_FEATURE_TRANSFER_DST_BIT" },
};
#define DP_CAP "m2v_device_formats"
#define DP_KEY "\"m2v_vulkan12_required_formats\": {"     /* the floor's format capability (inserted before it) */
#define DP_REF "\"m2v_vulkan12_required_formats\","       /* its name in the floor profile's capability list */

static const char *find_once(const char *s, size_t n, const char *pat)
{
	size_t pl = strlen(pat);
	const char *a = memmem(s, n, pat, pl);
	if (!a || memmem(a + 1, n - (size_t)(a + 1 - s), pat, pl))
		return NULL;
	return a;
}

static int has_str(const struct ujs *arr, const char *str)
{
	for (const struct ujs *e = arr && arr->type == UJS_ARR ? arr->child : NULL; e; e = e->next)
		if (ujs_is(e, str))
			return 1;
	return 0;
}

static int device_profile(struct broker *b, char *const *args, uint32_t na, char *msg, size_t cap)
{
	if (b->used || b->profile[0]) {
		snprintf(msg, cap, "device profile: only once, before the first library");
		return -22;
	}
	char ins[4096];
	size_t n = 0;
	uint32_t seen = 0, nf = 0;
#define DPUT(...) do { int k_ = snprintf(ins + n, sizeof(ins) - n, __VA_ARGS__); \
	if (k_ < 0 || (size_t)k_ >= sizeof(ins) - n) { goto toolong; } n += (size_t)k_; } while (0)
	DPUT("\"" DP_CAP "\": {\n      \"formats\": {");
	for (uint32_t i = 0; i < na; i++) {
		char *e1 = NULL, *e2 = NULL;
		unsigned long vk = strtoul(args[i], &e1, 10), ft = 0;
		if (e1 != args[i] && *e1 == ':')
			ft = strtoul(e1 + 1, &e2, 10);
		size_t k = 0;
		while (k < sizeof(devfmts) / sizeof(devfmts[0]) && devfmts[k].vk != vk)
			k++;
		if (!e2 || e2 == e1 + 1 || *e2 || args[i][0] < '0' || args[i][0] > '9' || e1[1] < '0' || e1[1] > '9' || k == sizeof(devfmts) / sizeof(devfmts[0]) ||
		    (seen & (1u << k))) {
			snprintf(msg, cap, "device profile: bad entry %.40s", args[i]);
			return -22;
		}
		seen |= 1u << k;
		uint32_t nb = 0;
		for (size_t j = 0; j < sizeof(devfeats) / sizeof(devfeats[0]); j++)
			if (ft & devfeats[j].bit) {
				if (!nb++)
					DPUT("%s\n        \"%s\": {\"VkFormatProperties\": {\"optimalTilingFeatures\": [", nf ? "," : "",
					     devfmts[k].n);
				DPUT("%s\"%s\"", nb > 1 ? ", " : "", devfeats[j].n);
			}
		if (nb) {
			DPUT("]}}");
			nf++;
		}
	}
	DPUT("\n      }\n    },\n    ");
#undef DPUT
	if (!nf) {
		snprintf(msg, cap, "device profile: no format to add (floor profile kept)");
		return 0;
	}
	char path[600];
	snprintf(path, sizeof(path), "%s/profile.json", b->dir);
	uint32_t bl = 0;
	uint8_t *base = get_file(path, 1u << 20, &bl);
	const char *bs = (const char *)base;
	const char *key = base ? find_once(bs, bl, DP_KEY) : NULL, *ref = base ? find_once(bs, bl, DP_REF) : NULL;
	if (!key || !ref || ref < key) {
		free(base);
		snprintf(msg, cap, "device profile: profile.json has no unique floor format capability");
		return -22;
	}
	size_t rl = strlen("\"" DP_CAP "\", ");
	size_t ol = bl + n + rl;
	char *out = malloc(ol + 1);
	if (!out) {
		free(base);
		snprintf(msg, cap, "device profile: out of memory");
		return -12;
	}
	size_t a = (size_t)(key - bs), r = (size_t)(ref - bs), o = 0;
	memcpy(out, bs, a);
	o = a;
	memcpy(out + o, ins, n);
	o += n;
	memcpy(out + o, bs + a, r - a);
	o += r - a;
	memcpy(out + o, "\"" DP_CAP "\", ", rl);
	o += rl;
	memcpy(out + o, bs + r, bl - r);
	o += bl - r;
	out[o] = 0;
	free(base);
	/* the result must still be a profile whose floor names the new capability, and the capability must be there */
	struct ujs_doc doc = { 0 };
	const char *err = "?";
	int ok = !ujs_parse(out, o, &doc, &err);
	if (ok) {
		const struct ujs *fl = ujs_get(ujs_get(doc.root, "profiles"), "VP_M2V_runtime_floor");
		const struct ujs *cf = ujs_get(ujs_get(ujs_get(doc.root, "capabilities"), DP_CAP), "formats");
		ok = has_str(ujs_get(fl, "capabilities"), DP_CAP) && cf && cf->type == UJS_OBJ && cf->n == nf;
		err = "capability not where expected";
		ujs_free(&doc);
	}
	char dp[96];
	snprintf(dp, sizeof(dp), "%s/device-profile.json", b->work);
	if (!ok || put_file(dp, out, o)) {
		free(out);
		snprintf(msg, cap, "device profile: %s", ok ? "cannot write it" : err);
		return -22;
	}
	/* translations made for the floor profile are not this translator's any more (ident_fold) */
	uxl_sha256(out, o, b->dp_sum);
	b->have_dp = 1;
	if (b->id_state == 2)
		ident_fold(b);
	free(out);
	snprintf(b->profile, sizeof(b->profile), "%s", dp);
	snprintf(msg, cap, "device profile: %u depth/stencil format(s) added to the floor", nf);
	return 0;
toolong:
	snprintf(msg, cap, "device profile: too long");
	return -22;
}

/* ------------------------------------------------------------------ linked libraries (broker side) */
static void link_path(const struct broker *b, unsigned i, char *out, size_t cap)
{
	snprintf(out, cap, "%s/link-%u.metallib", b->work, i);
}

static void link_evict(struct broker *b, unsigned i)
{
	char path[128];
	if (!b->ls[i].lib_id)
		return;
	link_path(b, i, path, sizeof(path));
	put_file(path, "", 0);           /* the space goes back now */
	b->ls_bytes -= b->ls[i].len;
	memset(&b->ls[i], 0, sizeof(b->ls[i]));
}

/* XL_OP_STAGE: the library (lib_id) in a slot, copied now unless it is there already; 0, -45 or -5 */
static int link_stage(struct broker *b, int fd, uint64_t len, uint64_t id, char *msg, size_t cap)
{
	for (unsigned i = 0; i < UXL_MAX_LINK_LIBS; i++)
		if (b->ls[i].lib_id == id && b->ls[i].len == len) {
			b->ls[i].used = ++b->ls_tick;
			return 0;
		}
	if (len > UXL_LINK_BYTES) {
		snprintf(msg, cap, "linked library of %llu bytes: more than %llu", (unsigned long long)len,
		         (unsigned long long)UXL_LINK_BYTES);
		return -45;
	}
	/* an empty slot or the least recently used one; then the oldest others until the bytes fit (the libraries of
	   the translation being prepared were staged last: metald sends at most UXL_LINK_BYTES of them) */
	unsigned v = 0;
	for (unsigned i = 0; i < UXL_MAX_LINK_LIBS; i++)
		if (!b->ls[i].lib_id || (b->ls[v].lib_id && b->ls[i].used < b->ls[v].used))
			v = i;
	link_evict(b, v);
	while (b->ls_bytes + len > UXL_LINK_BYTES) {
		unsigned o = UXL_MAX_LINK_LIBS;
		for (unsigned i = 0; i < UXL_MAX_LINK_LIBS; i++)
			if (b->ls[i].lib_id && (o == UXL_MAX_LINK_LIBS || b->ls[i].used < b->ls[o].used))
				o = i;
		if (o == UXL_MAX_LINK_LIBS)
			break;
		link_evict(b, o);
	}
	char path[128];
	link_path(b, v, path, sizeof(path));
	if (copy_fd_to_file(fd, len, path)) {
		put_file(path, "", 0);
		snprintf(msg, cap, "broker: cannot stage a linked library");
		return -5;
	}
	b->ls[v].have_sha = KEYED(b) && !hash_fd(fd, len, b->ls[v].sha);
	b->ls[v].lib_id = id;
	b->ls[v].len = len;
	b->ls[v].used = ++b->ls_tick;
	b->ls_bytes += len;
	return 0;
}

/* a --link value from metald, "STAGE:LIST:NAME[=AS]:@ID", as the translator's (FILE: the broker's copy of library
   ID, or the pipeline's own) and as the cache key's (the library by SHA-256 and length, or "self"); 0, -1 malformed,
   -2 library not staged. *keyed: 0 when the library has no SHA-256 (no disk cache) */
static int link_arg(const struct broker *b, const char *v, uint64_t own_id, char *run, size_t rcap, char *key,
                    size_t kcap, int *keyed)
{
	static const char *const st[] = { "kernel:", "vertex:", "fragment:" }, *const li[] = { "functions:", "private:" };
	const char *p = v;
	int ok = 0;
	for (int i = 0; i < 3 && !ok; i++)
		if (!strncmp(p, st[i], strlen(st[i]))) {
			p += strlen(st[i]);
			ok = 1;
		}
	for (int i = 0; i < 2 && ok == 1; i++)
		if (!strncmp(p, li[i], strlen(li[i]))) {
			p += strlen(li[i]);
			ok = 2;
		}
	const char *at = ok == 2 ? strchr(p, ':') : NULL;   /* NAME[=AS] holds no ':' */
	if (!at || at == p || at[1] != '@' || !at[2] || strspn(at + 2, "0123456789") != strlen(at + 2) ||
	    strlen(at + 2) > 19)
		return -1;
	size_t head = (size_t)(at - v) + 1;   /* "STAGE:LIST:NAME[=AS]:" */
	uint64_t id = strtoull(at + 2, NULL, 10);
	char path[128];
	char hex[80] = "self";
	if (id == own_id) {
		snprintf(path, sizeof(path), "%s/in.metallib", b->work);
	} else {
		unsigned i = 0;
		while (i < UXL_MAX_LINK_LIBS && b->ls[i].lib_id != id)
			i++;
		if (!id || i == UXL_MAX_LINK_LIBS)
			return -2;
		link_path(b, i, path, sizeof(path));
		if (b->ls[i].have_sha) {
			for (int k = 0; k < 32; k++)
				snprintf(hex + 2 * k, 3, "%02x", b->ls[i].sha[k]);
			snprintf(hex + 64, sizeof(hex) - 64, "/%llu", (unsigned long long)b->ls[i].len);
		} else {
			*keyed = 0;
		}
	}
	int n1 = snprintf(run, rcap, "%.*s%s", (int)head, v, path), n2 = snprintf(key, kcap, "%.*s%s", (int)head, v, hex);
	return n1 > 0 && (size_t)n1 < rcap && n2 > 0 && (size_t)n2 < kcap ? 0 : -1;
}

static void broker_serve(struct broker *b)
{
	static uint8_t buf[XL_MAX_REQ];
	for (;;) {
		int fd;
		ssize_t n = recv_fd(b->sock, buf, sizeof(buf), &fd);
		if (n <= 0)
			return;                    /* metald gone */
		struct xl_rep_hdr rep;
		memset(&rep, 0, sizeof(rep));
		rep.magic = XL_MAGIC;
		rep.size = sizeof(rep);
		rep.status = -5;
		struct xl_req_hdr h;
		int reply_fd = -1;
		uint64_t t0 = now_ns();
		if ((size_t)n < sizeof(h)) {
			snprintf(rep.msg, sizeof(rep.msg), "broker: bad request");
			goto reply;
		}
		memcpy(&h, buf, sizeof(h));
		int blob = h.op == XL_OP_BLOB_GET || h.op == XL_OP_BLOB_PUT, prof = h.op == XL_OP_PROFILE;
		if (h.magic != XL_MAGIC || h.size != (uint32_t)n || h.nargs > XL_MAX_ARGS || h.vd_len > XL_MAX_REQ ||
		    h.op > XL_OP_STAGE || (h.op != XL_OP_BLOB_GET && !prof && (fd < 0 || h.lib_len == 0)) ||
		    (h.op == XL_OP_STAGE && (h.nargs || h.vd_len || !h.lib_id)) ||
		    h.lib_len > (blob ? XL_BLOB_MAX : (64u << 20)) || (blob && (h.vd_len || h.nargs != 1)) ||
		    (prof && (fd >= 0 || h.lib_len || h.vd_len || !h.nargs || h.nargs > XL_MAX_DEVFMT))) {
			snprintf(rep.msg, sizeof(rep.msg), "broker: bad request");
			goto reply;
		}
		/* arguments: NUL-terminated strings inside the packet */
		char *args[XL_MAX_ARGS + 2];
		char *p = (char *)buf + sizeof(h), *end = (char *)buf + n - h.vd_len;
		if (end < p) {
			snprintf(rep.msg, sizeof(rep.msg), "broker: bad request");
			goto reply;
		}
		uint32_t na = 0;
		for (; na < h.nargs; na++) {
			char *z = memchr(p, 0, (size_t)(end - p));
			if (!z)
				break;
			args[na] = p;
			p = z + 1;
		}
		char vd[128];
		snprintf(vd, sizeof(vd), "%s/vd.json", b->work);
		if (na != h.nargs || p != end || (h.vd_len && put_file(vd, end, h.vd_len))) {
			snprintf(rep.msg, sizeof(rep.msg), "broker: bad request");
			goto reply;
		}
		if (blob) {
			if (b->cache_fd < 0 || !blob_name_ok(args[0])) {
				rep.status = -22;
				snprintf(rep.msg, sizeof(rep.msg), "no disk cache or bad blob name");
			} else {
				rep.status = h.op == XL_OP_BLOB_GET ? blob_get(b, args[0], &rep, &reply_fd) :
				             blob_put(b, args[0], fd, h.lib_len);
			}
			goto reply;
		}
		if (prof) {
			rep.status = device_profile(b, args, na, rep.msg, sizeof(rep.msg));
			goto reply;
		}
		ident_wait(b);
		b->used = 1;
		if (h.op == XL_OP_STAGE) {
			rep.status = link_stage(b, fd, h.lib_len, h.lib_id, rep.msg, sizeof(rep.msg));
			goto reply;
		}
		/* the library's SHA-256, once per library (PREPARE: ahead of its first pipeline) */
		if (KEYED(b) && h.lib_id != b->hash_id) {
			b->hash_id = 0;
			if (!hash_fd(fd, h.lib_len, b->lib_hash))
				b->hash_id = h.lib_id;
		}
		if (h.op == XL_OP_PREPARE) {
			rep.status = 0;
			goto reply;
		}
		/* 0.6: --link values name libraries by id: the translator gets the broker's files, the key their SHA-256 */
		static char lrun[UXL_MAX_LINKS][768], lkey[UXL_MAX_LINKS][768];
		char *kargs[XL_MAX_ARGS + 2];
		uint32_t nl = 0;
		int keyed = 1, lbad = 0;
		for (uint32_t i = 0; i < na; i++) {
			kargs[i] = args[i];
			if (strcmp(args[i], "--link"))
				continue;
			if (i + 1 == na || nl == UXL_MAX_LINKS) {
				lbad = -1;
				break;
			}
			int r = link_arg(b, args[i + 1], h.lib_id, lrun[nl], sizeof(lrun[nl]), lkey[nl], sizeof(lkey[nl]), &keyed);
			if (r) {
				lbad = r;
				break;
			}
			kargs[i + 1] = lkey[nl];
			args[++i] = lrun[nl++];
		}
		if (lbad) {
			snprintf(rep.msg, sizeof(rep.msg), lbad == -2 ? "broker: linked library not staged" : "broker: bad request");
			goto reply;
		}
		/* the cache key: translator, library bytes, every argument (linked libraries by SHA-256), the vertex
		   descriptor's bytes */
		uint8_t key[32];
		int have_key = 0;
		if (KEYED(b) && keyed) {
			if (b->hash_id == h.lib_id) {
				struct sha256 c;
				sha_init(&c);
				sha_add(&c, b->ident, 32);
				sha_add(&c, b->lib_hash, 32);
				sha_add(&c, &h.lib_len, 8);
				sha_add(&c, &na, 4);
				for (uint32_t i = 0; i < na; i++)
					sha_add(&c, kargs[i], strlen(kargs[i]) + 1);
				sha_add(&c, &h.vd_len, 4);
				sha_add(&c, end, h.vd_len);
				sha_done(&c, key);
				have_key = 1;
				if (b->cache_fd >= 0 && !cache_get(b, key, &rep, &reply_fd))
					goto reply;
				if (b->pack_fd >= 0 && !pack_get(b, key, &rep, &reply_fd))
					goto reply;   /* not copied into the private cache: the seed's bytes are the same for all */
			}
		}
		if (h.vd_len) {
			args[na++] = "--vertex-descriptor";
			args[na++] = vd;
		}
		char path[128];
		snprintf(path, sizeof(path), "%s/in.metallib", b->work);
		if (h.lib_id != b->lib_id) {
			b->lib_id = 0;
			if (copy_fd_to_file(fd, h.lib_len, path)) {
				snprintf(rep.msg, sizeof(rep.msg), "broker: cannot stage the library");
				goto reply;
			}
			b->lib_id = h.lib_id;
		}
		/* outputs from an earlier request must not be mistaken for this one's (a kernel writes out.spv) */
		const char *outs[4] = { "out.vert.spv", "out.frag.spv", "meta.json", "out.spv" };
		for (int i = 0; i < 4; i++) {
			snprintf(path, sizeof(path), "%s/%s", b->work, outs[i]);
			put_file(path, "", 0);
		}
		int cacheable = 0;
		rep.status = run_m2v(b, args, na, rep.msg, sizeof(rep.msg), &cacheable);
		if (rep.status) {
			if (have_key && cacheable && rep.status == -45)
				cache_put(b, key, rep.status, rep.msg, NULL, NULL);
			goto reply;
		}
		uint32_t len[3];
		uint8_t *data[3];
		for (int i = 0; i < 3; i++) {
			snprintf(path, sizeof(path), "%s/%s", b->work, outs[i]);
			data[i] = get_file(path, XL_MAX_OUT, &len[i]);
		}
		if (!data[0] && !data[1]) {   /* a kernel's one module: carried as the vertex module */
			snprintf(path, sizeof(path), "%s/%s", b->work, outs[3]);
			data[0] = get_file(path, XL_MAX_OUT, &len[0]);
		}
		if (!data[0] || !data[2]) {
			rep.status = -5;
			snprintf(rep.msg, sizeof(rep.msg), "translator wrote no %s", data[0] ? "meta" : "vertex module");
		} else {
			reply_fd = memfd_create("xnu-um-xlat-reply", MFD_CLOEXEC);
			if (reply_fd < 0 || write_all(reply_fd, data[0], len[0]) || (data[1] && write_all(reply_fd, data[1], len[1])) ||
			    write_all(reply_fd, data[2], len[2])) {
				rep.status = -5;
				snprintf(rep.msg, sizeof(rep.msg), "broker: reply memfd failed");
			} else {
				rep.vert_len = len[0];
				rep.frag_len = data[1] ? len[1] : 0;
				rep.meta_len = len[2];
				if (have_key && cacheable) {
					uint32_t cl[3] = { len[0], data[1] ? len[1] : 0, len[2] };
					cache_put(b, key, 0, rep.msg, data, cl);
				}
			}
		}
		for (int i = 0; i < 3; i++)
			free(data[i]);
	reply:
		rep.ns = now_ns() - t0;
		if (fd >= 0)
			close(fd);
		if (send_fd(b->sock, &rep, sizeof(rep), rep.status ? -1 : reply_fd))
			return;
		if (reply_fd >= 0)
			close(reply_fd);
	}
}

int uxl_start(const char *dir, const char *cache_dir, int seed_fd, struct uxl **out, const char **why)
{
	*out = NULL;
	*why = "translator directory";
	if (!dir || !*dir || strlen(dir) >= 512)
		return -22;
	char exe[600];
	snprintf(exe, sizeof(exe), "%s/metal2vulkan", dir);
	if (access(exe, X_OK))
		return -2;
	snprintf(exe, sizeof(exe), "%s/profile.json", dir);
	if (access(exe, R_OK))
		return -2;
	int sv[2];
	*why = "socketpair";
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv))
		return -errno;
	struct uxl *x = calloc(1, sizeof(*x));
	if (!x) {
		close(sv[0]);
		close(sv[1]);
		return -12;
	}
	pid_t parent = getpid();
	pid_t pid = fork();
	if (pid < 0) {
		*why = "fork";
		close(sv[0]);
		close(sv[1]);
		free(x);
		return -errno;
	}
	if (pid == 0) {
		/* broker: keep only its socket and the standard streams */
		struct broker b;
		memset(&b, 0, sizeof(b));
		b.sock = sv[1];
		snprintf(b.dir, sizeof(b.dir), "%s", dir);
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (getppid() != parent)
			_exit(0);
		prctl(PR_SET_NAME, "xnu-um-xlat");
		/* h11: both moved above 4 first, so neither is lost when the other lands on 3 or 4 (a caller's seed fd
		   could be 3; in metald fd 3 is its control socket) */
		int hs = fcntl(sv[1], F_DUPFD_CLOEXEC, 5), hseed = seed_fd >= 0 ? fcntl(seed_fd, F_DUPFD_CLOEXEC, 5) : -1;
		if (hs < 0 || dup2(hs, 3) != 3)
			_exit(1);
		b.sock = 3;
		b.seed_fd = b.pack_fd = -1;
		if (hseed >= 0 && dup2(hseed, 4) == 4) {
			b.seed_fd = 4;
			fcntl(4, F_SETFD, FD_CLOEXEC);   /* never the translator's */
		}
		syscall(SYS_close_range, b.seed_fd >= 0 ? 5u : 4u, ~0u, 0u);
		fcntl(3, F_SETFD, FD_CLOEXEC);
		const char *tmp = getenv("TMPDIR");
		snprintf(b.work, sizeof(b.work), "%s/xnu-um-xlat.XXXXXX", tmp && *tmp && strlen(tmp) < 32 ? tmp : "/tmp");
		const char *cwhy = cache_open(&b, cache_dir);
		const char *swhy = seed_open(&b);
		b.nested = KEYED(&b);
		const char *bad = !mkdtemp(b.work) ? "cannot create its work directory" :
		                  confine(&b, 1) ? "cannot confine itself (no_new_privs/Landlock)" : NULL;
		if (bad) {
			struct xl_rep_hdr rep = { .magic = XL_MAGIC, .size = sizeof(rep), .status = -1 };
			snprintf(rep.msg, sizeof(rep.msg), "translation broker %s", bad);
			send_fd(b.sock, &rep, sizeof(rep), -1);
			_exit(1);
		}
		struct xl_rep_hdr ready = { .magic = XL_MAGIC, .size = sizeof(ready), .status = 0 };
		ready.flags = (b.cache_fd >= 0 ? XL_REP_DISK : 0) | (b.seed_fd >= 0 ? XL_REP_SEED : 0);
		char sinfo[96] = "";
		if (b.seed_fd >= 0 || swhy)
			snprintf(sinfo, sizeof(sinfo), "%s%s", cwhy || b.cache_fd >= 0 ? "; " : "", swhy ? swhy : "");
		if (b.seed_fd >= 0)
			snprintf(sinfo + strlen(sinfo), sizeof(sinfo) - strlen(sinfo), "read-only seed directory on");
		snprintf(ready.msg, sizeof(ready.msg), "%s%s", cwhy ? cwhy : b.cache_fd >= 0 ? "disk cache on" : "", sinfo);
		if (send_fd(b.sock, &ready, sizeof(ready), -1))
			_exit(1);
		/* h11: the identity hashes the translator (18 MB, ~100 ms): in a thread, after the report, while metald
		   brings up Vulkan and loads its driver cache; the first request that needs the key waits for it. Then
		   this translator's seed pack, if the directory has one. */
		if (KEYED(&b)) {
			b.id_state = 1;
			b.id_thread = 1;           /* set before the thread reads it */
			if (pthread_create(&b.idt, NULL, ident_thread, &b)) {
				b.id_thread = 0;
				ident_thread(&b);
			}
		}
		broker_serve(&b);
		_exit(0);
	}
	close(sv[1]);
	x->sock = sv[0];
	x->pid = pid;
	pthread_mutex_init(&x->lk, NULL);
	struct xl_rep_hdr r;
	int fd = -1;
	*why = "broker did not start";
	struct pollfd p = { x->sock, POLLIN, 0 };
	ssize_t n = poll(&p, 1, 5000) > 0 ? recv_fd(x->sock, &r, sizeof(r), &fd) : -1;
	if (fd >= 0)
		close(fd);
	if (n != (ssize_t)sizeof(r) || r.magic != XL_MAGIC || r.status) {
		static char reason[256];
		if (n == (ssize_t)sizeof(r)) {
			snprintf(reason, sizeof(reason), "%.*s", (int)sizeof(r.msg), r.msg);
			*why = reason;
		}
		uxl_stop(x);
		return -5;
	}
	r.msg[sizeof(r.msg) - 1] = 0;
	memcpy(x->info, r.msg, sizeof(x->info));
	x->cache_on = !!(r.flags & XL_REP_DISK);
	x->keyed = !!(r.flags & (XL_REP_DISK | XL_REP_SEED));
	*out = x;
	*why = NULL;
	return 0;
}

const char *uxl_info(struct uxl *x) { return x ? x->info : ""; }
int uxl_cache_on(struct uxl *x) { return x && x->cache_on; }

static int add_arg(char *buf, size_t cap, size_t *len, uint32_t *n, const char *a);

/* one non-translation request (x->lk held): 0 or the broker's status; *out_fd: the reply memfd (status 0) */
static int simple_call(struct uxl *x, uint32_t op, const char *name, int fd, uint64_t len, uint64_t lib_id,
                       struct xl_rep_hdr *rep, int *out_fd)
{
	struct xl_req_hdr h = { .magic = XL_MAGIC, .lib_id = lib_id, .lib_len = len, .op = op };
	size_t pl = sizeof(h);
	*out_fd = -1;
	if (name && add_arg((char *)x->pkt, sizeof(x->pkt), &pl, &h.nargs, name))
		return -22;
	h.size = (uint32_t)pl;
	memcpy(x->pkt, &h, sizeof(h));
	if (x->dead || send_fd(x->sock, x->pkt, pl, fd) ||
	    recv_fd(x->sock, rep, sizeof(*rep), out_fd) != (ssize_t)sizeof(*rep) || rep->magic != XL_MAGIC) {
		if (*out_fd >= 0)
			close(*out_fd);
		*out_fd = -1;
		x->dead = 1;
		return -5;
	}
	if (rep->status && *out_fd >= 0) {
		close(*out_fd);
		*out_fd = -1;
	}
	return rep->status;
}

int uxl_prepare(struct uxl *x, int lib_fd, uint64_t lib_len, uint64_t lib_id)
{
	if (!x || !x->keyed)
		return 0;
	struct xl_rep_hdr rep;
	int fd;
	pthread_mutex_lock(&x->lk);
	int rc = simple_call(x, XL_OP_PREPARE, NULL, lib_fd, lib_len, lib_id, &rep, &fd);
	pthread_mutex_unlock(&x->lk);
	return rc;
}

int uxl_blob_get(struct uxl *x, const char *name, uint8_t **data, uint64_t *len)
{
	*data = NULL;
	*len = 0;
	if (!x || !x->cache_on)
		return -2;
	struct xl_rep_hdr rep;
	int fd;
	pthread_mutex_lock(&x->lk);
	int rc = simple_call(x, XL_OP_BLOB_GET, name, -1, 0, 0, &rep, &fd);
	pthread_mutex_unlock(&x->lk);
	if (rc)
		return rc;
	struct stat st;
	if (fd < 0 || fstat(fd, &st) || (uint64_t)st.st_size != rep.meta_len || !rep.meta_len ||
	    !(*data = malloc(rep.meta_len)) || pread(fd, *data, rep.meta_len, 0) != (ssize_t)rep.meta_len) {
		free(*data);
		*data = NULL;
		if (fd >= 0)
			close(fd);
		return -5;
	}
	close(fd);
	*len = rep.meta_len;
	return 0;
}

int uxl_blob_put(struct uxl *x, const char *name, const void *data, uint64_t len)
{
	if (!x || !x->cache_on)
		return -2;
	if (!len || len > XL_BLOB_MAX)
		return -27;
	int mfd = memfd_create("umtl-blob", MFD_CLOEXEC);
	if (mfd < 0)
		return -12;
	if (write_all(mfd, data, (size_t)len)) {
		close(mfd);
		return -5;
	}
	struct xl_rep_hdr rep;
	int fd;
	pthread_mutex_lock(&x->lk);
	int rc = simple_call(x, XL_OP_BLOB_PUT, name, mfd, len, 0, &rep, &fd);
	pthread_mutex_unlock(&x->lk);
	close(mfd);
	return rc;
}

int uxl_device_formats(struct uxl *x, const uint32_t *vkfmt, const uint32_t *features, uint32_t n, char *msg,
                       size_t msgcap)
{
	if (msgcap)
		msg[0] = 0;
	if (!x)
		return -22;
	if (!n || n > XL_MAX_DEVFMT)
		return -22;
	struct xl_req_hdr h = { .magic = XL_MAGIC, .op = XL_OP_PROFILE };
	struct xl_rep_hdr rep;
	size_t pl = sizeof(h);
	char a[32];
	int rc = 0, fd = -1;
	pthread_mutex_lock(&x->lk);
	for (uint32_t i = 0; i < n && !rc; i++) {
		snprintf(a, sizeof(a), "%u:%u", vkfmt[i], features[i]);
		rc = add_arg((char *)x->pkt, sizeof(x->pkt), &pl, &h.nargs, a) ? -22 : 0;
	}
	if (!rc) {
		h.size = (uint32_t)pl;
		memcpy(x->pkt, &h, sizeof(h));
		if (x->dead || send_fd(x->sock, x->pkt, pl, -1) ||
		    recv_fd(x->sock, &rep, sizeof(rep), &fd) != (ssize_t)sizeof(rep) || rep.magic != XL_MAGIC) {
			x->dead = 1;
			rc = -5;
		} else {
			rc = rep.status;
			if (msgcap)
				snprintf(msg, msgcap, "%.*s", (int)sizeof(rep.msg), rep.msg);
		}
		if (fd >= 0)
			close(fd);
	}
	pthread_mutex_unlock(&x->lk);
	return rc;
}

void uxl_stop(struct uxl *x)
{
	if (!x)
		return;
	close(x->sock);
	if (x->pid > 0) {
		kill(x->pid, SIGKILL);
		while (waitpid(x->pid, NULL, 0) < 0 && errno == EINTR)
			;
	}
	pthread_mutex_destroy(&x->lk);
	free(x);
}

/* ------------------------------------------------------------------ client (metald, sandboxed) */
static int add_arg(char *buf, size_t cap, size_t *len, uint32_t *n, const char *a)
{
	size_t l = strlen(a) + 1;
	if (*len + l > cap)
		return -1;
	memcpy(buf + *len, a, l);
	*len += l;
	(*n)++;
	return 0;
}

/* 0.6: the libraries linked from that are not the pipeline's own, sent to the broker ahead of the request (it keeps
   copies: one already there is not copied again); 0, -45 or -5 with msg */
static int stage_links(struct uxl *x, const struct uxl_req *r, struct uxl_out *o)
{
	uint64_t seen[UXL_MAX_LINK_LIBS], bytes = 0;
	uint32_t ns = 0;
	if (r->nlinks > UXL_MAX_LINKS || r->nlinks + r->nlink_opts / 2 > UXL_MAX_LINK_ARGS || (r->nlink_opts & 1)) {
		snprintf(o->msg, sizeof(o->msg), "too many linked functions");
		return -45;
	}
	for (uint32_t i = 0; i < r->nlinks; i++) {
		const struct uxl_link *l = &r->links[i];
		uint32_t k = 0;
		while (k < ns && seen[k] != l->lib_id)
			k++;
		if (l->lib_id == r->lib_id || k < ns)
			continue;
		bytes += l->lib_len;
		if (ns == UXL_MAX_LINK_LIBS || bytes > UXL_LINK_BYTES) {
			snprintf(o->msg, sizeof(o->msg), "linked functions from more than %u other libraries or %llu MiB",
			         UXL_MAX_LINK_LIBS, (unsigned long long)(UXL_LINK_BYTES >> 20));
			return -45;
		}
		seen[ns++] = l->lib_id;
	}
	for (uint32_t k = 0; k < ns; k++) {
		const struct uxl_link *l = r->links;
		while (l->lib_id != seen[k])
			l++;
		struct xl_rep_hdr rep;
		memset(&rep, 0, sizeof(rep));
		int fd;
		int rc = simple_call(x, XL_OP_STAGE, NULL, l->lib_fd, l->lib_len, l->lib_id, &rep, &fd);
		if (fd >= 0)
			close(fd);
		if (rc) {
			rep.msg[sizeof(rep.msg) - 1] = 0;
			snprintf(o->msg, sizeof(o->msg), "%s", rc == -5 && x->dead ? "shader translator gone" : rep.msg);
			return rc == -45 ? -45 : -5;
		}
	}
	return 0;
}

static int translate(struct uxl *x, const struct uxl_req *r, struct uxl_out *o)
{
	int lrc = r->nlinks ? stage_links(x, r, o) : 0;
	if (lrc)
		return lrc;
	uint8_t *pkt = x->pkt;
	const size_t pkt_cap = sizeof(x->pkt);
	struct xl_req_hdr h = { .magic = XL_MAGIC, .lib_id = r->lib_id, .lib_len = r->lib_len };
	size_t len = sizeof(h);
	char tmp[64];
	int bad = add_arg((char *)pkt, pkt_cap, &len, &h.nargs, "--function") ||
	          add_arg((char *)pkt, pkt_cap, &len, &h.nargs, r->vfn);
	if (r->stitched)
		bad |= add_arg((char *)pkt, pkt_cap, &len, &h.nargs, "--stitched");
	if (r->ffn)
		bad |= add_arg((char *)pkt, pkt_cap, &len, &h.nargs, "--fragment") ||
		       add_arg((char *)pkt, pkt_cap, &len, &h.nargs, r->ffn);
	for (uint32_t i = 0; i < r->ncolor && i < 8; i++) {
		if (!r->color_fmt[i])
			continue;
		const char *nm = uxl_pixel_format_name(r->color_fmt[i]);
		if (!nm) {
			snprintf(o->msg, sizeof(o->msg), "pixel format %u has no translator name", r->color_fmt[i]);
			return -45;
		}
		snprintf(tmp, sizeof(tmp), "%u:%s", i, nm);
		bad |= add_arg((char *)pkt, pkt_cap, &len, &h.nargs, "--color-format") ||
		       add_arg((char *)pkt, pkt_cap, &len, &h.nargs, tmp);
	}
	if (r->depth_fmt)
		bad |= add_arg((char *)pkt, pkt_cap, &len, &h.nargs, "--depth-format") ||
		       add_arg((char *)pkt, pkt_cap, &len, &h.nargs, uxl_pixel_format_name(r->depth_fmt));
	if (r->stencil_fmt)
		bad |= add_arg((char *)pkt, pkt_cap, &len, &h.nargs, "--stencil-format") ||
		       add_arg((char *)pkt, pkt_cap, &len, &h.nargs, uxl_pixel_format_name(r->stencil_fmt));
	if (r->nconsts > UXL_MAX_CONSTS) {
		snprintf(o->msg, sizeof(o->msg), "too many function constants (%u)", r->nconsts);
		return -45;
	}
	for (uint32_t i = 0, at = 0; i < r->nconsts && !bad; i++) {
		bad |= add_arg((char *)pkt, pkt_cap, &len, &h.nargs, "--constant") ||
		       add_arg((char *)pkt, pkt_cap, &len, &h.nargs, r->consts + at);
		at += (uint32_t)strlen(r->consts + at) + 1;
	}
	for (uint32_t i = 0; i < r->nlinks && !bad; i++) {   /* the broker turns "@ID" into its file of that library */
		char v[640];
		int k = snprintf(v, sizeof(v), "%s:@%llu", r->links[i].what, (unsigned long long)r->links[i].lib_id);
		bad |= k <= 0 || (size_t)k >= sizeof(v) || add_arg((char *)pkt, pkt_cap, &len, &h.nargs, "--link") ||
		       add_arg((char *)pkt, pkt_cap, &len, &h.nargs, v);
	}
	for (uint32_t i = 0, at = 0; i < r->nlink_opts && !bad; i++) {
		const char *a = r->link_opts + at;
		if (!(i & 1) && strcmp(a, "--link-constant") && strcmp(a, "--link-specialized")) {
			snprintf(o->msg, sizeof(o->msg), "bad linked function option");
			return -45;
		}
		bad |= add_arg((char *)pkt, pkt_cap, &len, &h.nargs, a);
		at += (uint32_t)strlen(a) + 1;
	}
	size_t vl = r->vertex_desc_json ? strlen(r->vertex_desc_json) : 0;
	if (bad || len + vl > pkt_cap) {
		snprintf(o->msg, sizeof(o->msg), "translation request too large");
		return -45;
	}
	memcpy(pkt + len, r->vertex_desc_json ? r->vertex_desc_json : "", vl);
	len += vl;
	h.vd_len = (uint32_t)vl;
	h.size = (uint32_t)len;
	memcpy(pkt, &h, sizeof(h));
	uint64_t t0 = now_ns();
	struct xl_rep_hdr rep;
	int fd = -1;
	if (send_fd(x->sock, pkt, len, r->lib_fd) || recv_fd(x->sock, &rep, sizeof(rep), &fd) != (ssize_t)sizeof(rep) ||
	    rep.magic != XL_MAGIC) {
		if (fd >= 0)
			close(fd);
		x->dead = 1;
		snprintf(o->msg, sizeof(o->msg), "shader translator gone");
		return -5;
	}
	o->ns = now_ns() - t0;
	o->disk_hit = (rep.flags & XL_REP_SEED) ? 2u : !!(rep.flags & XL_REP_DISK);
	rep.msg[sizeof(rep.msg) - 1] = 0;
	memcpy(o->msg, rep.msg, sizeof(o->msg));
	if (rep.status) {
		if (fd >= 0)
			close(fd);
		return rep.status == -45 ? -45 : -5;
	}
	uint64_t total = (uint64_t)rep.vert_len + rep.frag_len + rep.meta_len;
	struct stat st;
	if (fd < 0 || !rep.vert_len || !rep.meta_len || total > XL_MAX_OUT || fstat(fd, &st) ||
	    (uint64_t)st.st_size != total || (rep.vert_len % 4) || (rep.frag_len % 4)) {
		if (fd >= 0)
			close(fd);
		snprintf(o->msg, sizeof(o->msg), "malformed translator reply");
		return -5;
	}
	o->vert = malloc(rep.vert_len);
	o->frag = rep.frag_len ? malloc(rep.frag_len) : NULL;
	o->meta = malloc(rep.meta_len + 1);
	int ok = o->vert && o->meta && (!rep.frag_len || o->frag) &&
	         pread(fd, o->vert, rep.vert_len, 0) == (ssize_t)rep.vert_len &&
	         (!rep.frag_len || pread(fd, o->frag, rep.frag_len, rep.vert_len) == (ssize_t)rep.frag_len) &&
	         pread(fd, o->meta, rep.meta_len, (off_t)rep.vert_len + rep.frag_len) == (ssize_t)rep.meta_len;
	close(fd);
	if (!ok) {
		uxl_out_free(o);
		snprintf(o->msg, sizeof(o->msg), "translator reply unreadable");
		return -5;
	}
	o->meta[rep.meta_len] = 0;
	o->vert_len = rep.vert_len;
	o->frag_len = rep.frag_len;
	o->meta_len = rep.meta_len;
	return 0;
}

int uxl_translate(struct uxl *x, const struct uxl_req *r, struct uxl_out *o)
{
	memset(o, 0, sizeof(*o));
	if (!x) {
		snprintf(o->msg, sizeof(o->msg), "no shader translator");
		return -45;
	}
	pthread_mutex_lock(&x->lk);
	int rc = x->dead ? -45 : translate(x, r, o);
	if (x->dead && rc == -45 && !o->msg[0])
		snprintf(o->msg, sizeof(o->msg), "no shader translator");
	pthread_mutex_unlock(&x->lk);
	return rc;
}

void uxl_out_free(struct uxl_out *o)
{
	free(o->vert);
	free(o->frag);
	free(o->meta);
	o->vert = o->frag = NULL;
	o->meta = NULL;
}
