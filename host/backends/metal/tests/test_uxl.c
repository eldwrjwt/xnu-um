/*
 * umtl_xlat.c's SHA-256 (the disk cache key and entry checksum) against the FIPS 180-4 / NIST example vectors, and
 * the broker's device profile request (XL_OP_PROFILE) on a minimal translator directory (the translator never runs),
 * and (0.6) linked functions through a stand-in translator (a shell script that reports its arguments and the first
 * bytes of each --link file): the broker's own files, its copies of other libraries, the disk cache key by SHA-256.
 * h11: the translator identity (uxl_xlatid: by content, not path or inode) in the private cache (another
 * translator's entries, format-1 entries and an entry whose header names another identity are misses; a translator
 * rewritten with the same inode, size and mtime is a new identity) and the seed pack (uxl_pack_write, the broker's
 * seed-<xlatid>.m2vpack): hit; another identity's pack ignored; a pack whose header names another identity under
 * this one's name, a writable, truncated or index-damaged pack refused whole; a corrupt or swapped entry a miss; the
 * writer's filter (other identity, other format, damaged) and its refusal of an existing pack; nothing in a seed
 * directory created, changed or renamed by a broker.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../umtl_xlat.h"

void uxl_sha256(const void *p, size_t n, unsigned char out[32]);

static int fails, checks;

static void one(const void *p, size_t n, const char *want)
{
	unsigned char d[32];
	char hex[65];
	uxl_sha256(p, n, d);
	for (int i = 0; i < 32; i++)
		snprintf(hex + 2 * i, 3, "%02x", d[i]);
	checks++;
	if (strcmp(hex, want)) {
		fails++;
		printf("FAIL: sha256 of %zu bytes: %s, want %s\n", n, hex, want);
	}
}

#define EXPECT(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static int put(const char *dir, const char *name, const char *text, int mode)
{
	char p[300];
	snprintf(p, sizeof(p), "%s/%s", dir, name);
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (fd < 0)
		return -1;
	ssize_t n = write(fd, text, strlen(text));
	close(fd);
	return n == (ssize_t)strlen(text) ? 0 : -1;
}

static void profile_op(void)
{
	const char *tmp = getenv("TMPDIR");
	char dir[256];
	snprintf(dir, sizeof(dir), "%s/test-uxl.XXXXXX", tmp && *tmp && strlen(tmp) < 200 ? tmp : "/tmp");
	if (!mkdtemp(dir) || put(dir, "metal2vulkan", "#!/bin/false\n", 0755) ||
	    put(dir, "profile.json", "{\"capabilities\": {\"m2v_vulkan12_required_formats\": {\"formats\": {}}},\n"
	        " \"profiles\": {\"VP_M2V_runtime_floor\": {\"capabilities\": [\"m2v_vulkan12_required_formats\", "
	        "\"other\"]}}}\n", 0644)) {
		EXPECT(0, "cannot make a translator directory under %s", dir);
		return;
	}
	const uint32_t vk[3] = { 127, 129, 130 }, ft[3] = { 0x200 | 0x1, 0x200, 0 };
	char msg[224];
	for (int round = 0; round < 3; round++) {
		struct uxl *x = NULL;
		const char *why = "";
		int rc = uxl_start(dir, NULL, -1, &x, &why);
		EXPECT(!rc && x, "uxl_start: %d (%s)", rc, why);
		if (rc || !x)
			return;
		if (round == 0) {
			rc = uxl_device_formats(x, vk, ft, 3, msg, sizeof(msg));
			EXPECT(rc == 0 && strstr(msg, "2 depth/stencil"), "profile: %d %s", rc, msg);
			rc = uxl_device_formats(x, vk, ft, 3, msg, sizeof(msg));
			EXPECT(rc == -22, "profile twice: %d %s", rc, msg);
		} else if (round == 1) {
			const uint32_t bad[1] = { 44 };   /* a color format: not one the broker adds */
			rc = uxl_device_formats(x, bad, ft, 1, msg, sizeof(msg));
			EXPECT(rc == -22, "color format accepted: %d %s", rc, msg);
		} else {
			const uint32_t dup[2] = { 127, 127 };
			rc = uxl_device_formats(x, dup, ft, 2, msg, sizeof(msg));
			EXPECT(rc == -22, "duplicate accepted: %d %s", rc, msg);
		}
		uxl_stop(x);
	}
}

/* 0.6: a stand-in metal2vulkan: argv and the first 8 bytes of every --link FILE into the meta, a 4-byte module */
static const char fake_m2v[] =
	"#!/bin/sh\n"
	"w=${2%/*}\n"
	"printf 'SPV!' > \"$w/out.spv\"\n"
	"{\n"
	"printf '{\"args\":\"'\n"
	"for a in \"$@\"; do printf '%s|' \"$a\"; done\n"
	"printf '\",\"linked\":\"'\n"
	"prev=\n"
	"for a in \"$@\"; do\n"
	"  if [ \"$prev\" = \"--link\" ]; then f=${a#*:*:*:}; head -c 8 \"$f\"; printf '|'; fi\n"
	"  prev=$a\n"
	"done\n"
	"printf '\"}'\n"
	"} > \"$w/meta.json\"\n";

static int lib_fd(const char *bytes)
{
	int fd = memfd_create("test-uxl-lib", MFD_CLOEXEC);
	if (fd >= 0 && write(fd, bytes, strlen(bytes)) != (ssize_t)strlen(bytes)) {
		close(fd);
		fd = -1;
	}
	return fd;
}

static void links_op(void)
{
	const char *tmp = getenv("TMPDIR");
	char dir[256], cache[256];
	snprintf(dir, sizeof(dir), "%s/test-uxl-link.XXXXXX", tmp && *tmp && strlen(tmp) < 200 ? tmp : "/tmp");
	snprintf(cache, sizeof(cache), "%s/test-uxl-cache.XXXXXX", tmp && *tmp && strlen(tmp) < 200 ? tmp : "/tmp");
	if (!mkdtemp(dir) || !mkdtemp(cache) || put(dir, "metal2vulkan", fake_m2v, 0755) ||
	    put(dir, "profile.json", "{}\n", 0644)) {
		EXPECT(0, "cannot make a translator directory under %s", dir);
		return;
	}
	int fm = lib_fd("MAINLIB0 main library"), f2 = lib_fd("LINKLIB2 other library"),
	    f3 = lib_fd("LINKLIB3 changed bytes");
	EXPECT(fm >= 0 && f2 >= 0 && f3 >= 0, "memfd");
	for (int with_cache = 0; with_cache < 2; with_cache++) {
		struct uxl *x = NULL;
		const char *why = "";
		int rc = uxl_start(dir, with_cache ? cache : NULL, -1, &x, &why);
		EXPECT(!rc && x, "uxl_start: %d (%s)", rc, why);
		if (rc || !x)
			return;
		struct uxl_link lk[2] = { { "fragment:functions:fa=custom_fn", fm, 21, 1 },
		                          { "vertex:private:fb", f2, 22, 2 } };
		static const char opts[] = "--link-constant\0fa=custom_fn:0:UInt:0x5\0--link-specialized\0fb";
		struct uxl_req rq = { .lib_fd = fm, .lib_len = 21, .lib_id = 1, .vfn = "v", .ffn = "f", .links = lk,
		                      .nlinks = 2, .link_opts = opts, .nlink_opts = 4 };
		struct uxl_out o;
		rc = uxl_translate(x, &rq, &o);
		EXPECT(rc == 0 && o.meta, "linked translation: %d %s", rc, o.msg);
		if (!rc) {
			EXPECT(strstr(o.meta, "\"linked\":\"MAINLIB0|LINKLIB2|\""), "linked files: %s", o.meta);
			EXPECT(strstr(o.meta, "|--link|fragment:functions:fa=custom_fn:/") &&
			       strstr(o.meta, "/in.metallib|--link|vertex:private:fb:/") && strstr(o.meta, "/link-") &&
			       !strchr(o.meta, '@'), "broker paths: %s", o.meta);
			EXPECT(strstr(o.meta, "|--link-constant|fa=custom_fn:0:UInt:0x5|--link-specialized|fb|"),
			       "link options: %s", o.meta);
			EXPECT(!o.disk_hit, "first translation from the disk cache");
		}
		uxl_out_free(&o);
		/* the same bytes under another id: copied again; with the cache, the same key (SHA-256, not the id) */
		lk[1].lib_id = 3;
		rc = uxl_translate(x, &rq, &o);
		EXPECT(rc == 0 && o.disk_hit == (uint32_t)with_cache, "same bytes, new id: %d disk %u %s", rc, o.disk_hit,
		       o.msg);
		uxl_out_free(&o);
		/* other bytes: another key */
		lk[1].lib_fd = f3;
		lk[1].lib_id = 4;
		rc = uxl_translate(x, &rq, &o);
		EXPECT(rc == 0 && !o.disk_hit && o.meta && strstr(o.meta, "MAINLIB0|LINKLIB3|"), "other bytes: %d %u %s",
		       rc, o.disk_hit, o.meta ? o.meta : o.msg);
		uxl_out_free(&o);
		/* malformed link (stage), too many other libraries */
		lk[0].what = "geometry:functions:fa";
		rc = uxl_translate(x, &rq, &o);
		EXPECT(rc == -5 && strstr(o.msg, "bad request"), "bad stage: %d %s", rc, o.msg);
		uxl_out_free(&o);
		lk[0].what = "fragment:functions:fa";
		struct uxl_link many[UXL_MAX_LINK_LIBS + 1];
		for (uint32_t i = 0; i <= UXL_MAX_LINK_LIBS; i++)
			many[i] = (struct uxl_link){ "fragment:functions:fa", f2, 22, 100 + i };
		rq.links = many;
		rq.nlinks = UXL_MAX_LINK_LIBS + 1;
		rq.nlink_opts = 0;
		rc = uxl_translate(x, &rq, &o);
		EXPECT(rc == -45 && strstr(o.msg, "other libraries"), "too many libraries: %d %s", rc, o.msg);
		uxl_out_free(&o);
		/* UXL_MAX_LINK_LIBS of them work (every slot used; the oldest replaced on the next) */
		rq.nlinks = UXL_MAX_LINK_LIBS;
		rc = uxl_translate(x, &rq, &o);
		EXPECT(rc == 0 && o.meta && strstr(o.meta, "LINKLIB2|LINKLIB2|LINKLIB2|LINKLIB2|LINKLIB2|LINKLIB2|LINKLIB2|LINKLIB2|"),
		       "eight libraries: %d %s", rc, o.meta ? o.meta : o.msg);
		uxl_out_free(&o);
		uxl_stop(x);
	}
	close(fm);
	close(f2);
	close(f3);
}

/* ------------------------------------------------------------------ h11: identity and the seed pack */
/* the entry format (umtl_xlat.c struct xl_cache_hdr): magic[8] at 0, key at 8, xlatid at 40, 312-byte header; the
   last 32 bytes are the SHA-256 of everything before them */
#define E_KEY 8
#define E_ID  40

static int count_m2v(const char *dir, char first[80])
{
	int n = 0;
	DIR *d = opendir(dir);
	for (struct dirent *de; d && (de = readdir(d));)
		if (strlen(de->d_name) == 68 && !strcmp(de->d_name + 64, ".m2v")) {
			if (first && !n)
				snprintf(first, 80, "%.68s", de->d_name);
			n++;
		}
	if (d)
		closedir(d);
	return n;
}

static int count_files(const char *dir)
{
	int n = 0;
	DIR *d = opendir(dir);
	for (struct dirent *de; d && (de = readdir(d));)
		n += de->d_name[0] != '.';
	if (d)
		closedir(d);
	return n;
}

static unsigned char *slurp(const char *path, size_t *len)
{
	int fd = open(path, O_RDONLY);
	struct stat st;
	unsigned char *b = NULL;
	*len = 0;
	if (fd >= 0 && !fstat(fd, &st) && st.st_size > 0 && (b = malloc((size_t)st.st_size)) &&
	    read(fd, b, (size_t)st.st_size) == st.st_size)
		*len = (size_t)st.st_size;
	if (fd >= 0)
		close(fd);
	if (!*len) {
		free(b);
		b = NULL;
	}
	return b;
}

static int spit(const char *path, const void *b, size_t len, int mode)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (fd < 0)
		return -1;
	int bad = write(fd, b, len) != (ssize_t)len;
	bad |= close(fd);
	return bad || chmod(path, (mode_t)mode) ? -1 : 0;
}

static void hex(const unsigned char v[32], char out[65])
{
	for (int i = 0; i < 32; i++)
		snprintf(out + 2 * i, 3, "%02x", v[i]);
}

/* broker stderr while a test runs (the broker inherits fd 2) */
static char blog[16384], logpath[300];
static int log_begin(void)
{
	fflush(stderr);
	int saved = dup(2), lf = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (lf >= 0) {
		dup2(lf, 2);
		close(lf);
	}
	return saved;
}

static void log_end(int saved)
{
	fflush(stderr);
	dup2(saved, 2);
	close(saved);
	int fd = open(logpath, O_RDONLY);
	ssize_t n = fd >= 0 ? read(fd, blog, sizeof(blog) - 1) : 0;
	blog[n > 0 ? n : 0] = 0;
	if (fd >= 0)
		close(fd);
}

/* one translation of the stand-in translator through a broker with (cache, seed dir); its disk_hit, -1 on error;
   the broker's report in *info, its stderr in blog */
static int seed_translate(const char *dir, const char *cache, const char *seed, const char *fn, int fm,
                          const char **info)
{
	int sfd = seed ? open(seed, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
	struct uxl *x = NULL;
	const char *why = "";
	int saved = log_begin();
	int rc = uxl_start(dir, cache, sfd, &x, &why);
	if (sfd >= 0)
		close(sfd);                    /* the broker keeps its own copy */
	static char inf[224];
	snprintf(inf, sizeof(inf), "%s", x ? uxl_info(x) : "");
	if (info)
		*info = inf;
	int hit = -1;
	struct uxl_out o;
	memset(&o, 0, sizeof(o));
	if (!rc && x) {
		struct uxl_req rq = { .lib_fd = fm, .lib_len = 21, .lib_id = 1, .vfn = fn, .ffn = "f" };
		rc = uxl_translate(x, &rq, &o);
		hit = rc || !o.meta || !strstr(o.meta, "\"args\":") ? -1 : (int)o.disk_hit;
		uxl_out_free(&o);
		uxl_stop(x);
	}
	log_end(saved);
	EXPECT(hit >= 0, "pack: translation %s: %d %s (%s)", fn, rc, o.msg, why);
	return hit;
}

static int make_dir(char *out, size_t cap, const char *t, const char *name)
{
	snprintf(out, cap, "%s/%s.XXXXXX", t, name);
	return mkdtemp(out) ? 0 : -1;
}

/* a copy of pack src as <dir>/<name> (dir created 0700, then 0500), damaged by fix (may be NULL), with mode */
static int copy_pack(const char *src, const char *dir, const char *name, int mode,
                     void (*fix)(unsigned char *, size_t *, const void *), const void *arg)
{
	size_t len;
	unsigned char *b = slurp(src, &len);
	char p[700];
	if (!b || mkdir(dir, 0700)) {
		free(b);
		return -1;
	}
	if (fix)
		fix(b, &len, arg);
	snprintf(p, sizeof(p), "%s/%s", dir, name);
	int rc = spit(p, b, len, mode) || chmod(dir, 0500) ? -1 : 0;
	free(b);
	return rc;
}

static void pack_sum(unsigned char *b)
{
	struct uxl_pack_hdr h;
	memcpy(&h, b, sizeof(h));
	memset(h.sum, 0, 32);
	size_t n = sizeof(h) + (size_t)h.count * sizeof(struct uxl_pack_ent);
	unsigned char *t = malloc(n);
	memcpy(t, &h, sizeof(h));
	memcpy(t + sizeof(h), b + sizeof(h), n - sizeof(h));
	uxl_sha256(t, n, h.sum);
	memcpy(b, &h, sizeof(h));
	free(t);
}

/* damage: flip a body byte of the entry with key arg */
static void fix_flip(unsigned char *b, size_t *len, const void *arg)
{
	(void)len;
	struct uxl_pack_hdr h;
	memcpy(&h, b, sizeof(h));
	for (uint32_t i = 0; i < h.count; i++) {
		struct uxl_pack_ent e;
		memcpy(&e, b + h.index_off + i * sizeof(e), sizeof(e));
		if (!memcmp(e.key, arg, 32))
			b[e.off + e.len - 40] ^= 1;
	}
}

/* damage: index entries 0 and 1 exchange (off, len, sha), keys and order kept, header sum recomputed: each key now
   names the other's intact bytes (only the stored key tells) */
static void fix_swap(unsigned char *b, size_t *len, const void *arg)
{
	(void)len;
	(void)arg;
	struct uxl_pack_hdr h;
	memcpy(&h, b, sizeof(h));
	struct uxl_pack_ent e0, e1, t;
	memcpy(&e0, b + h.index_off, sizeof(e0));
	memcpy(&e1, b + h.index_off + sizeof(e0), sizeof(e1));
	t = e0;
	memcpy(e0.key, e1.key, 32);
	memcpy(e1.key, t.key, 32);
	memcpy(b + h.index_off, &e1, sizeof(e1));
	memcpy(b + h.index_off + sizeof(e1), &e0, sizeof(e0));
	pack_sum(b);
}

static void fix_trunc(unsigned char *b, size_t *len, const void *arg)
{
	(void)b;
	(void)arg;
	*len -= 10;
}

/* an entry file rewritten: header identity id (or NULL), magic m (or NULL), the checksum made right again */
static unsigned char *recraft(const char *path, const unsigned char *id, const char *m, size_t *len)
{
	unsigned char *e = slurp(path, len);
	if (!e)
		return NULL;
	if (id)
		memcpy(e + E_ID, id, 32);
	if (m)
		memcpy(e, m, 8);
	uxl_sha256(e, *len - 32, e + *len - 32);
	return e;
}

static void pack_op(void)
{
	const char *tmp = getenv("TMPDIR");
	const char *t = tmp && *tmp && strlen(tmp) < 200 ? tmp : "/tmp";
	char A[256], A2[256], B[256], R[256], c1[256], c2[256], c3[256], cB[256], cR[256], cH[256], cM[256], sd1[300],
	     sdB[300], sdN[300], sdM[300], base[256];
	static const char tailA[] = "# translator A\n", tailB[] = "# translator B\n";
	char m2a[sizeof(fake_m2v) + 32], m2b[sizeof(fake_m2v) + 32];
	snprintf(m2a, sizeof(m2a), "%s%s", fake_m2v, tailA);
	snprintf(m2b, sizeof(m2b), "%s%s", fake_m2v, tailB);
	if (make_dir(base, sizeof(base), t, "test-uxl-pack") || make_dir(A, sizeof(A), base, "A") ||
	    make_dir(A2, sizeof(A2), base, "A2") || make_dir(B, sizeof(B), base, "B") || make_dir(R, sizeof(R), base, "R") ||
	    make_dir(c1, sizeof(c1), base, "c1") || make_dir(c2, sizeof(c2), base, "c2") ||
	    make_dir(c3, sizeof(c3), base, "c3") || make_dir(cB, sizeof(cB), base, "cB") ||
	    make_dir(cR, sizeof(cR), base, "cR") || make_dir(cH, sizeof(cH), base, "cH") ||
	    make_dir(cM, sizeof(cM), base, "cM") || put(A, "metal2vulkan", m2a, 0755) ||
	    put(A2, "metal2vulkan", m2a, 0755) || put(B, "metal2vulkan", m2b, 0755) || put(R, "metal2vulkan", m2a, 0755) ||
	    put(A, "profile.json", "{}\n", 0644) || put(A2, "profile.json", "{}\n", 0644) ||
	    put(B, "profile.json", "{}\n", 0644) || put(R, "profile.json", "{}\n", 0644)) {
		EXPECT(0, "pack: cannot make the directories under %s", t);
		return;
	}
	snprintf(logpath, sizeof(logpath), "%s/broker.log", base);
	/* identity: by content (A and its copy A2 agree), and B differs */
	unsigned char ia[32], ia2[32], ib[32];
	char ha[65], hb[65], desc[512], na[96], nb[96];
	EXPECT(!uxl_xlatid(A, ia, desc, sizeof(desc)) && !uxl_xlatid(A2, ia2, NULL, 0) && !uxl_xlatid(B, ib, NULL, 0),
	       "pack: uxl_xlatid failed (%s)", desc);
	EXPECT(!memcmp(ia, ia2, 32) && memcmp(ia, ib, 32), "pack: identity not by content");
	printf("test_uxl: identity of a stand-in translator: %s\n", desc);
	hex(ia, ha);
	hex(ib, hb);
	snprintf(na, sizeof(na), "seed-%s.m2vpack", ha);
	snprintf(nb, sizeof(nb), "seed-%s.m2vpack", hb);
	unsigned char bogus[32] = { 0 };
	EXPECT(uxl_xlatid(c1, bogus, desc, sizeof(desc)) == -1 && strstr(desc, "unreadable"),
	       "pack: identity of a directory without a translator: %s", desc);

	int fm = lib_fd("MAINLIB0 main library");
	/* a VM's private cache with two entries (functions va, vb), and va's entry name (key) from a cache of its own */
	EXPECT(seed_translate(A, c1, NULL, "va", fm, NULL) == 0, "pack: first translation from disk");
	char want[200];
	snprintf(want, sizeof(want), "translator identity %s (", ha);
	EXPECT(strstr(blog, want) != NULL, "pack: the broker did not log its identity: %s", blog);
	EXPECT(seed_translate(A, c1, NULL, "vb", fm, NULL) == 0, "pack: second translation from disk");
	EXPECT(seed_translate(A, c1, NULL, "va", fm, NULL) == 1, "pack: the private cache misses");
	EXPECT(count_m2v(c1, NULL) == 2, "pack: private cache entries %d", count_m2v(c1, NULL));
	char ea[80] = "";
	EXPECT(seed_translate(A, c3, NULL, "va", fm, NULL) == 0 && count_m2v(c3, ea) == 1, "pack: va's entry");
	unsigned char ka[32];
	for (int i = 0; i < 32; i++) {
		unsigned v = 0;
		sscanf(ea + 2 * i, "%2x", &v);
		ka[i] = (unsigned char)v;
	}

	/* the writer: a new directory, the pack 0444 and the directory a-w; a second run refused */
	char msg[512], pa[700], pb[700];
	snprintf(sd1, sizeof(sd1), "%s/sd1", base);
	int n = uxl_pack_write(A, c1, sd1, msg, sizeof(msg));
	printf("test_uxl: %s\n", msg);
	snprintf(pa, sizeof(pa), "%s/%s", sd1, na);
	struct stat st, st2;
	EXPECT(n == 2 && !stat(pa, &st) && (st.st_mode & 07777) == 0444 && !stat(sd1, &st2) &&
	       !(st2.st_mode & 0222), "pack: write %d (%s), mode %o, dir %o", n, msg, st.st_mode & 07777,
	       st2.st_mode & 07777);
	size_t l1;
	unsigned char *before = slurp(pa, &l1), s_before[32], s_after[32];
	if (before)
		uxl_sha256(before, l1, s_before);
	n = uxl_pack_write(A, c1, sd1, msg, sizeof(msg));
	EXPECT(n == -17 && strstr(msg, "exists"), "pack: an existing pack was not refused: %d %s", n, msg);

	/* hit; a miss goes to the private cache only; the seed alone */
	const char *info = "";
	EXPECT(seed_translate(A, c2, sd1, "va", fm, &info) == 2, "pack: hit expected (%s; %s)", info, blog);
	snprintf(want, sizeof(want), "seed pack %s: 2 entries", na);
	EXPECT(strstr(info, "disk cache on") && strstr(info, "read-only seed directory on") && strstr(blog, want),
	       "pack: start report %s / log %s", info, blog);
	const char *ms = strstr(blog, "checked in ");
	printf("test_uxl: pack open: %.*s\n", ms ? (int)strcspn(ms, "\n") : 0, ms ? ms : "");
	EXPECT(count_m2v(c2, NULL) == 0, "pack: a seed hit was copied into the private cache");
	EXPECT(seed_translate(A, c2, sd1, "vc", fm, NULL) == 0, "pack: miss expected");
	EXPECT(count_m2v(c2, NULL) == 1 && count_files(sd1) == 1, "pack: a miss is stored privately only");
	EXPECT(seed_translate(A, NULL, sd1, "vb", fm, &info) == 2, "pack: seed without a private cache (%s)", info);
	EXPECT(seed_translate(A, NULL, sd1, "vd", fm, NULL) == 0 && count_files(sd1) == 1,
	       "pack: without a private cache a miss writes nothing");

	/* another identity's pack: not opened (no pack for A), not an error; both in one directory: each its own */
	EXPECT(seed_translate(B, cB, NULL, "va", fm, NULL) == 0, "pack: B translation");
	snprintf(sdB, sizeof(sdB), "%s/sdB", base);
	EXPECT(uxl_pack_write(B, cB, sdB, msg, sizeof(msg)) == 1, "pack: B write %s", msg);
	snprintf(pb, sizeof(pb), "%s/%s", sdB, nb);
	EXPECT(seed_translate(A, NULL, sdB, "va", fm, NULL) == 0, "pack: another identity's pack was used");
	snprintf(want, sizeof(want), "no %s in the seed directory", na);
	EXPECT(strstr(blog, want) && !strstr(blog, "refused"), "pack: no-pack log: %s", blog);
	EXPECT(uxl_pack_write(A, c1, sdB, msg, sizeof(msg)) == 2 && !stat(sdB, &st2) && !(st2.st_mode & 0222),
	       "pack: second pack into a frozen directory: %s", msg);
	EXPECT(seed_translate(A, NULL, sdB, "va", fm, NULL) == 2, "pack: A's pack beside B's: %s", blog);
	EXPECT(seed_translate(B, NULL, sdB, "va", fm, NULL) == 2, "pack: B's pack beside A's: %s", blog);

	/* refused whole: B's pack under A's name, writable, truncated, a damaged index */
	char d[300];
	snprintf(d, sizeof(d), "%s/sdX", base);
	EXPECT(!copy_pack(pb, d, na, 0444, NULL, NULL), "pack: copy");
	EXPECT(seed_translate(A, NULL, d, "va", fm, NULL) == 0 && strstr(blog, "refused: its header names another"),
	       "pack: a pack with another identity in its header was used: %s", blog);
	snprintf(d, sizeof(d), "%s/sdW", base);
	EXPECT(!copy_pack(pa, d, na, 0644, NULL, NULL), "pack: copy");
	EXPECT(seed_translate(A, NULL, d, "va", fm, NULL) == 0 && strstr(blog, "refused: writable"),
	       "pack: a writable pack was used: %s", blog);
	snprintf(d, sizeof(d), "%s/sdT", base);
	EXPECT(!copy_pack(pa, d, na, 0444, fix_trunc, NULL), "pack: copy");
	EXPECT(seed_translate(A, NULL, d, "va", fm, NULL) == 0 && strstr(blog, "refused: truncated"),
	       "pack: a truncated pack was used: %s", blog);
	snprintf(d, sizeof(d), "%s/sdI", base);
	EXPECT(!copy_pack(pa, d, na, 0444, fix_flip, ka), "pack: copy");   /* entry damage, header intact: next */
	/* an index byte changed without its sum: refused */
	char d2[300];
	snprintf(d2, sizeof(d2), "%s/sdJ", base);
	{
		size_t len;
		unsigned char *b = slurp(pa, &len);
		EXPECT(b && !mkdir(d2, 0700), "pack: copy");
		if (b) {
			b[sizeof(struct uxl_pack_hdr) + 40] ^= 1;   /* entry 0's length */
			char p[700];
			snprintf(p, sizeof(p), "%s/%s", d2, na);
			EXPECT(!spit(p, b, len, 0444) && !chmod(d2, 0500), "pack: write");
			free(b);
		}
	}
	EXPECT(seed_translate(A, NULL, d2, "va", fm, NULL) == 0 && strstr(blog, "refused: header or index checksum"),
	       "pack: a damaged index was used: %s", blog);

	/* a corrupt entry is a miss (the other still hits); swapped entries are misses (stored key) */
	EXPECT(seed_translate(A, NULL, d, "va", fm, NULL) == 0 && strstr(blog, "rejected"),
	       "pack: a flipped entry byte was trusted: %s", blog);
	EXPECT(seed_translate(A, NULL, d, "vb", fm, NULL) == 2, "pack: the intact entry beside a corrupt one");
	snprintf(d, sizeof(d), "%s/sdS", base);
	EXPECT(!copy_pack(pa, d, na, 0444, fix_swap, NULL), "pack: copy");
	EXPECT(seed_translate(A, NULL, d, "va", fm, NULL) == 0 && strstr(blog, "rejected"),
	       "pack: another key's entry under this key was trusted: %s", blog);
	EXPECT(seed_translate(A, NULL, d, "vb", fm, NULL) == 0, "pack: another key's entry under this key was trusted");

	/* a writable seed directory: refused by the broker as by the launcher */
	EXPECT(!chmod(sd1, 0700), "pack: chmod");
	EXPECT(seed_translate(A, NULL, sd1, "vb", fm, &info) == 0 && strstr(info, "seed refused"),
	       "pack: a writable seed directory was used (%s)", info);
	EXPECT(!chmod(sd1, 0500), "pack: chmod");

	/* the private cache: a translator rewritten in place with the same size, inode and mtime is another identity
	   (h10's key, by stat, would have served the old translations) */
	EXPECT(seed_translate(R, cR, NULL, "va", fm, NULL) == 0 && seed_translate(R, cR, NULL, "va", fm, NULL) == 1,
	       "pack: R cache");
	char rp[300];
	snprintf(rp, sizeof(rp), "%s/metal2vulkan", R);
	struct stat r0, r1;
	int rf = open(rp, O_WRONLY);
	char m2r[sizeof(m2a)];
	snprintf(m2r, sizeof(m2r), "%s", m2a);
	m2r[strlen(m2r) - 2] = 'Z';            /* "# translator Z\n": same length */
	struct timespec ts[2];
	EXPECT(!stat(rp, &r0) && rf >= 0 && write(rf, m2r, strlen(m2r)) == (ssize_t)strlen(m2r), "pack: rewrite");
	ts[0] = r0.st_atim;
	ts[1] = r0.st_mtim;
	EXPECT(rf >= 0 && !futimens(rf, ts) && !close(rf) && !stat(rp, &r1) && r1.st_ino == r0.st_ino &&
	       r1.st_size == r0.st_size && r1.st_mtim.tv_sec == r0.st_mtim.tv_sec &&
	       r1.st_mtim.tv_nsec == r0.st_mtim.tv_nsec && r1.st_dev == r0.st_dev, "pack: same stat");
	EXPECT(seed_translate(R, cR, NULL, "va", fm, NULL) == 0, "pack: a changed translator served old translations");
	EXPECT(seed_translate(R, cR, NULL, "va", fm, NULL) == 1, "pack: the new translator's entry");

	/* an entry under the right key whose header names another identity, and a format-1 entry: misses */
	char ep[700], hp[700];
	snprintf(ep, sizeof(ep), "%s/%s", c3, ea);
	snprintf(hp, sizeof(hp), "%s/%s", cH, ea);
	size_t el;
	unsigned char *e = recraft(ep, ib, NULL, &el);
	EXPECT(e && !spit(hp, e, el, 0600), "pack: craft");
	free(e);
	EXPECT(seed_translate(A, cH, NULL, "va", fm, NULL) == 0, "pack: an entry of another identity was used");
	EXPECT(seed_translate(A, cH, NULL, "va", fm, NULL) == 1, "pack: replaced by this translator's");
	char cV[256];
	EXPECT(!make_dir(cV, sizeof(cV), base, "cV"), "pack: mkdtemp");
	snprintf(hp, sizeof(hp), "%s/%s", cV, ea);
	e = recraft(ep, NULL, "M2VC0001", &el);
	EXPECT(e && !spit(hp, e, el, 0600), "pack: craft");
	free(e);
	EXPECT(seed_translate(A, cV, NULL, "va", fm, NULL) == 0, "pack: a format-1 entry was used");

	/* the writer's filter: this identity's two, B's one, a format-1 entry, an entry under another key's name */
	DIR *dp = opendir(c1);
	for (struct dirent *de; dp && (de = readdir(dp));)
		if (strlen(de->d_name) == 68) {
			char s1[700], s2[700];
			snprintf(s1, sizeof(s1), "%s/%s", c1, de->d_name);
			snprintf(s2, sizeof(s2), "%s/%s", cM, de->d_name);
			size_t len;
			unsigned char *b = slurp(s1, &len);
			EXPECT(b && !spit(s2, b, len, 0600), "pack: copy");
			free(b);
		}
	if (dp)
		closedir(dp);
	char eb[80] = "";
	count_m2v(cB, eb);
	{
		char s1[700], s2[700];
		size_t len;
		snprintf(s1, sizeof(s1), "%s/%s", cB, eb);
		snprintf(s2, sizeof(s2), "%s/%s", cM, eb);
		unsigned char *b = slurp(s1, &len);
		EXPECT(b && !spit(s2, b, len, 0600), "pack: copy");
		free(b);
		snprintf(s2, sizeof(s2), "%s/%064d.m2v", cM, 1);
		b = recraft(ep, NULL, "M2VC0001", &len);
		EXPECT(b && !spit(s2, b, len, 0600), "pack: craft");
		free(b);
		snprintf(s2, sizeof(s2), "%s/%064d.m2v", cM, 2);
		b = slurp(ep, &len);
		EXPECT(b && !spit(s2, b, len, 0600), "pack: craft");
		free(b);
	}
	snprintf(sdM, sizeof(sdM), "%s/sdM", base);
	n = uxl_pack_write(A, cM, sdM, msg, sizeof(msg));
	EXPECT(n == 2 && strstr(msg, "1 from another translator, 1 of another format, 1 damaged"), "pack: filter %d %s",
	       n, msg);
	snprintf(sdN, sizeof(sdN), "%s/sdN", base);
	n = uxl_pack_write(A, cB, sdN, msg, sizeof(msg));
	EXPECT(n == -61 && strstr(msg, "no entry of this translator") && count_files(sdN) == 0,
	       "pack: nothing to write: %d %s", n, msg);

	/* no broker changed the pack */
	size_t l2;
	unsigned char *after = slurp(pa, &l2);
	if (after)
		uxl_sha256(after, l2, s_after);
	EXPECT(before && after && l1 == l2 && !memcmp(s_before, s_after, 32) && count_files(sd1) == 1,
	       "pack: the seed changed");
	free(before);
	free(after);
	close(fm);
}

int main(void)
{
	profile_op();
	links_op();
	pack_op();
	one("", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
	one("abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
	one("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56,
	    "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
	one("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrst"
	    "nopqrstu", 112, "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
	char *a = malloc(1000000);
	if (!a)
		return 2;
	memset(a, 'a', 1000000);
	one(a, 1000000, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
	free(a);
	printf("test_uxl: %d checks, %d failures\n", checks, fails);
	return fails ? 1 : 0;
}
