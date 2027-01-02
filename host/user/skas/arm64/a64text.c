/*
 * xnu-um arm64: changed copies of user text pages (thread register instructions).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * XNU checks and keeps the original page. When a signed page of a file has passed that check and holds one of the
 * thread register instructions, the kernel hands over the page as it must look (text_copy). Here it is compared with
 * the file itself: every word is the original one or what the word table (um_text_rewrite.h) makes of it, else it is
 * refused. So whatever the kernel's reading of the file says, a copy never holds any other instruction. An executable
 * mapping of the page then shows the copy, every other mapping, and XNU, the original.
 *
 * The copies live in a memfd of their own. They are written with pwrite and mapped from a second, read-only opening, so
 * no writable mapping of a copy can exist. Key: window address of the page. A copy goes when the host gives the file's
 * extent back (um_dax_gone, before the address can be used again); its slot is punched out of the file before it is
 * used again. A copy that was replaced meanwhile, because the file changed in place, is no longer handed out but stays
 * until then: a mapping may show it. The kernel keeps the last page of a file in guest RAM if the file does not cover
 * it. Such a page is handled the same way, with its RAM address as the key and RAM as the original; its copy goes when
 * the kernel says so (page NULL), with all mappings gone. Lock order: dax.c's lock, then g_lk.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "runtime_int.h"
#include "a64text.h"
#include "um_text_rewrite.h"

#define PG 16384u
#define NHASH 1024u

struct copy { struct copy *next; uint64_t pa; uint32_t slot, old; };   /* old: replaced, waits for the extent to go */

static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static struct copy *g_h[NHASH];
static uint32_t *g_free, g_nfree, g_nslot;      /* free slots, all punched */
static int g_wfd = -1, g_rfd = -1;
static _Atomic uint32_t g_n;                    /* copies in use */

static struct copy **find(uint64_t pa)
{
	struct copy **p = &g_h[(pa / PG) % NHASH];
	while (*p && ((*p)->pa != pa || (*p)->old))
		p = &(*p)->next;
	return p;
}

static int open_files(void)
{
	char path[40];
	if (g_rfd >= 0)
		return 0;
	if (g_wfd < 0 && (g_wfd = memfd_create("xnu-um-text", MFD_CLOEXEC)) < 0)
		return errno;
	snprintf(path, sizeof(path), "/proc/self/fd/%d", g_wfd);
	g_rfd = open(path, O_RDONLY | O_CLOEXEC);
	return g_rfd < 0 ? errno : 0;
}

static void slot_put(uint32_t s)
{
	uint32_t *f = realloc(g_free, (g_nfree + 1) * sizeof(*f));
	if (f)
		g_free = f;
	/* a slot that cannot be emptied or noted is never used again */
	if (f && fallocate(g_wfd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)s * PG, PG) == 0)
		g_free[g_nfree++] = s;
}

static void copy_drop(struct copy **p)
{
	struct copy *c = *p;
	*p = c->next;
	slot_put(c->slot);
	free(c);
	atomic_fetch_sub(&g_n, 1);
}

/* page as given, from the file: 0, or an errno */
static int read_all(int fd, uint8_t *b, off_t off)
{
	for (size_t n = 0; n < PG;) {
		const ssize_t r = pread(fd, b + n, PG - n, off + (off_t)n);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0)
			return errno;
		if (r == 0) {
			memset(b + n, 0, PG - n);       /* the end of the file: a mapping shows zeros */
			break;
		}
		n += (size_t)r;
	}
	return 0;
}

static int in_ram(uint64_t pa)
{
	return pa >= um_physmem_base() && pa - um_physmem_base() < um_physmem_size();
}

/* every word of want is the original one or what the table makes of it; *changed counts the second kind */
static int fits(const uint8_t *orig, const uint8_t *want, uint32_t *changed)
{
	for (uint32_t i = 0; i < PG; i += 4) {
		uint32_t o, w;
		memcpy(&o, orig + i, 4);
		memcpy(&w, want + i, 4);
		if (w != o) {
			if (w != um_a64_rewrite_insn(o))
				return 0;
			++*changed;
		}
	}
	return 1;
}

int64_t um_a64_text_copy(uint64_t pa, const void *page)
{
	_Alignas(8) uint8_t orig[PG], want[PG];
	uint32_t changed = 0;
	struct um_dax_ref x;
	int e = 0;

	if (!pa && !page)
		return atomic_load(&g_n);
	const int ram = in_ram(pa);
	if ((pa & (PG - 1)) || (!ram && um_dax_lookup(pa, PG, &x)))
		return -UM_DARWIN_EINVAL;
	if (ram && !page) {
		pthread_mutex_lock(&g_lk);
		for (struct copy **p = &g_h[(pa / PG) % NHASH]; *p;)
			if ((*p)->pa == pa)
				copy_drop(p);
			else
				p = &(*p)->next;
		pthread_mutex_unlock(&g_lk);
		return 0;
	}
	if (!page) {
		/* Somebody read the page in without XNU accepting it, or it has no site. Another pager of the same file may have
		   got it accepted before: a copy that still is what the table makes of the file stays. */
		e = read_all(x.fd, orig, (off_t)x.foff);
		pthread_mutex_lock(&g_lk);
		struct copy *c = *find(pa);
		if (c && (e || read_all(g_rfd, want, (off_t)c->slot * PG) || !fits(orig, want, &changed)))
			c->old = 1;
		pthread_mutex_unlock(&g_lk);
		return 0;
	}
	memcpy(want, page, PG);
	if (ram)
		memcpy(orig, um_phys_to_host(pa), PG);
	else if ((e = read_all(x.fd, orig, (off_t)x.foff)))
		return um_err(e);
	if (!fits(orig, want, &changed))
		return um_err(EPERM);
	pthread_mutex_lock(&g_lk);
	struct copy **p, *c = *find(pa);
	e = 0;
	if (c && (e = read_all(g_rfd, orig, (off_t)c->slot * PG)) == 0 && memcmp(orig, want, PG) == 0) {
		pthread_mutex_unlock(&g_lk);
		return 0;
	}
	/* a copy that is not the right one is never written over */
	if (c)
		c->old = 1;
	if (changed && (e = open_files()) == 0) {
		struct copy *n = calloc(1, sizeof(*n));
		if (!n)
			e = ENOMEM;
		else {
			n->pa = pa;
			n->slot = g_nfree ? g_free[--g_nfree] : g_nslot++;
			const ssize_t w = pwrite(g_wfd, want, PG, (off_t)n->slot * PG);
			if (w != (ssize_t)PG) {
				e = w < 0 ? errno : ENOSPC;
				slot_put(n->slot);
				free(n);
			} else {
				p = &g_h[(pa / PG) % NHASH];
				n->next = *p;
				*p = n;
				atomic_fetch_add(&g_n, 1);
			}
		}
	}
	pthread_mutex_unlock(&g_lk);
	return e ? um_err(e) : 0;
}

uint64_t um_a64_text_run(uint64_t pa, uint64_t size, int *fd, uint64_t *off)
{
	uint64_t n = 0;
	if (atomic_load(&g_n) == 0)
		return size;
	pthread_mutex_lock(&g_lk);
	const struct copy *c = *find(pa);
	if (c) {
		*fd = g_rfd;
		*off = (uint64_t)c->slot * PG;
		n = PG;
	} else {
		while (n < size && !*find(pa + n))
			n += PG;
	}
	pthread_mutex_unlock(&g_lk);
	return n;
}

int um_a64_text_has(uint64_t pa)
{
	int fd;
	uint64_t off = UINT64_MAX;
	if (atomic_load(&g_n))
		um_a64_text_run(pa, PG, &fd, &off);
	return off != UINT64_MAX;
}

/* dax.c, under its lock: the extent goes, all its mappings are gone already */
static void text_gone(uint64_t pa, uint64_t size)
{
	if (atomic_load(&g_n) == 0)
		return;
	pthread_mutex_lock(&g_lk);
	for (uint32_t i = 0; i < NHASH; i++)
		for (struct copy **p = &g_h[i]; *p;) {
			if ((*p)->pa - pa < size)
				copy_drop(p);
			else
				p = &(*p)->next;
		}
	pthread_mutex_unlock(&g_lk);
}

uint32_t um_a64_text_count(void) { return atomic_load(&g_n); }

/* Site lists of dyld cache files: XNU_UM_TEXT_SITES=DIR, files DIR/<uuid, 32 hex digits>-<size>.sites, made by
   a64sites.py: this
 * header, then n file offsets / 4. Everything is little endian. The kernel checks the offsets. */
struct sites { char magic[8]; uint8_t uuid[16]; uint64_t size; uint32_t n, left; };
_Static_assert(sizeof(struct sites) == 40, "file format");
static const char *g_sites;

int64_t um_a64_text_sites(const uint8_t uuid[16], uint64_t size, uint32_t *site, uint32_t n)
{
	char path[4096], hex[33];
	struct sites h;
	struct stat st;
	int64_t r;

	if (!g_sites)
		return um_err(ENOENT);
	for (int i = 0; i < 16; i++)
		snprintf(hex + 2 * i, 3, "%02x", uuid[i]);
	if (snprintf(path, sizeof(path), "%s/%s-%llu.sites", g_sites, hex, (unsigned long long)size) >= (int)sizeof(path))
		return um_err(ENAMETOOLONG);
	const int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return um_err(errno);
	if (pread(fd, &h, sizeof(h), 0) != (ssize_t)sizeof(h) || fstat(fd, &st) || memcmp(h.magic, "UMA64SIT", 8) ||
	    memcmp(h.uuid, uuid, 16) || h.size != size || (uint64_t)st.st_size != sizeof(h) + 4ull * h.n)
		r = um_err(EINVAL);
	else if (h.n > n || h.n == 0)
		r = h.n;
	else {
		size_t got = 0, all = 4ull * h.n;
		ssize_t k = 1;
		while (got < all && (k = pread(fd, (char *)site + got, all - got, (off_t)(sizeof(h) + got))) > 0)
			got += (size_t)k;
		r = got == all ? (int64_t)h.n : um_err(k < 0 ? errno : EIO);
	}
	close(fd);
	return r;
}

void um_a64_text_init(struct um_hostops *ops)
{
	g_sites = getenv("XNU_UM_TEXT_SITES");
	ops->text_sites = um_a64_text_sites;
	um_dax_gone = text_gone;
	ops->text_copy = um_a64_text_copy;
}
