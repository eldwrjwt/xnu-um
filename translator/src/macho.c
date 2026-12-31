/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Load an arm64 or arm64e Mach-O main program, or the dynamic linker it asks for. Every page comes in through the host's ordinary file mapping, with the
 * file's own signature registered first, so the kernel's page checks apply before anything is translated. */
#include "run.h"
#include "um_a64sr.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct mh { uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved; };
struct lc { uint32_t cmd, cmdsize; };
struct seg {
	uint32_t cmd, cmdsize;
	char name[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};
enum { LC_SEGMENT_64 = 0x19, LC_UNIXTHREAD = 5, LC_LOAD_DYLINKER = 0xe, LC_CODE_SIGNATURE = 0x1d, LC_MAIN = 0x80000028u };

static uint32_t be32(const unsigned char *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void need(int fd, void *to, size_t n, uint64_t off, const char *path)
{
	if (pread(fd, to, n, (off_t)off) != (ssize_t)n)
		quit("%s: cannot read %zu bytes at %llu", path, n, (unsigned long long)off);
}

/* The main program only: may this user start it, and would it need something from the kernel that a64run can not give it. */
static void allowed(int fd, const char *path, const struct stat *st, uint64_t at, uint32_t size, struct image *im)
{
	unsigned char b[12 + 8 * 32];
	uint32_t index[32], n = 0;
	if (faccessat(AT_FDCWD, path, X_OK, AT_EACCESS))
		quit("%s: the kernel does not allow to start it", path);
	need(fd, b, 12, at, path);
	n = be32(b + 8);
	if (size < 12 || be32(b) != 0xfade0cc0 || n > 32 || size < 12 + 8 * n)
		quit("%s: its signature has a bad index", path);
	need(fd, b, 12 + 8 * n, at, path);
	for (uint32_t i = 0; i < n; i++) {
		unsigned char d[40];		/* a code directory: flags at 12, platform at 38 */
		uint32_t off = be32(b + 16 + 8 * i);
		index[i] = be32(b + 12 + 8 * i);
		if (index[i] && (index[i] < 0x1000 || index[i] > 0x1005))
			continue;
		if (size < sizeof d || off > size - sizeof d)
			quit("%s: its signature has a bad index", path);
		need(fd, d, sizeof d, at + off, path);
		im->no_dyld_names |= dyld_names_off(be32(d + 12), d[38]);
		im->saved = save_kind(im->saved, be32(d + 12));
	}
	if (g_check)
		say("check: %s: DYLD_ variables %s", path, im->no_dyld_names ? "are kept from it" : "are for it");
	const char *why = rights_missing((uint32_t)st->st_mode, st->st_uid != geteuid(), st->st_gid != getegid(), index, n);
	if (why)
		quit("%s: %s, so it is not run", path, why);
}

/* A place for the whole image, taken without access rights. Returns the distance from the addresses in the file. */
static uint64_t place(const char *path, struct image *im, uint32_t type, bool movable)
{
	uint64_t want = im->lo, size = im->hi - im->lo, first = im->lo;
	int e = 0;
	if (type == M_DYLD) {
		e = host_reserve(0, size, GPAGE, &want);
		if (!e)
			e = host_protect(want, size, 0);
	} else {
		for (int i = 0; i < 16; i++) {	/* a random place in the first GiB after the usual one */
			uint64_t r = 0;
			if (movable)
				host_random(&r, 2);
			want = first + r * GPAGE;
			e = host_claim(want, size);
			if (!e || !movable)
				break;
		}
	}
	if (e)
		quit("%s: the addresses from %#llx, %#llx bytes, %s (error %d)", path, (unsigned long long)want, (unsigned long long)size,
			e == G_ENOMEM ? "are in use" : "are refused by the kernel", e);
	im->lo = want;
	im->hi = want + size;
	return want - first;
}

/* LC_MAIN's stack size; the kernel refuses the same ones (mach_loader.c, load_main). */
static uint64_t stack_size(const struct lc *c, const char *path)
{
	uint64_t n;
	memcpy(&n, (const char *)(c + 1) + 8, 8);
	if (n > UINT64_MAX - 4 * GPAGE)
		quit("%s: asks for a main stack of %#llx bytes", path, (unsigned long long)n);
	return n;
}

void macho_load(const char *path, uint32_t type, struct image *im)
{
	static _Alignas(16) unsigned char buf[0x10000];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	uint64_t slice = 0, slide = 0;
	struct stat st;
	if (fd < 0 || fstat(fd, &st))
		quit("%s: cannot open: error %d", path, errno);
	need(fd, buf, 32, 0, path);
	if (be32(buf) == 0xcafebabe) {
		uint32_t n = be32(buf + 4);
		if (n > 32)
			quit("%s: bad fat header", path);
		need(fd, buf, 8 + 20 * n, 0, path);
		for (uint32_t i = 0; i < n; i++) {
			const unsigned char *a = buf + 8 + 20 * i;
			if (be32(a) == 0x0100000c && (!slice || (be32(a + 4) & 0xffffff) == 2))	/* arm64e first, as XNU grades them */
				slice = be32(a + 8);
		}
		if (!slice)
			quit("%s: no arm64 code in it", path);
		need(fd, buf, 32, slice, path);
	}
	struct mh *h = (struct mh *)buf;
	if (h->magic != 0xfeedfacf || h->cputype != 0x0100000c)
		quit("%s: not an arm64 program", path);
	if (h->filetype != type || h->sizeofcmds > sizeof buf - 32)
		quit("%s: file type %u with %u bytes of load commands; expected type %u", path, h->filetype, h->sizeofcmds, type);
	uint32_t ncmds = h->ncmds, total = h->sizeofcmds;
	bool movable = h->flags & 0x200000; /* MH_PIE */
	struct { uint64_t lo, hi; } code[8];
	int ncode = 0;
	bool is_signed = false;
	const char *names[NFIG];
	int64_t before[NFIG], mapped[NFIG], touched[NFIG];
	if (g_check)
		host_figures(names, before);
	need(fd, buf, 32 + total, slice, path);

	memset(im, 0, sizeof *im);
	im->arm64e = (h->cpusubtype & 0xffffff) == 2;
	im->dev = (uint64_t)st.st_dev;
	im->ino = (uint64_t)st.st_ino;
	im->lo = ~0ull;
	/* Pass 0: check everything, register the signature. Pass 1: map. */
	for (int pass = 0; pass < 2; pass++) {
		uint32_t at = 32;
		if (pass == 1) {
			if (im->lo >= im->hi)
				quit("%s: no segments", path);
			if (type == M_PROGRAM && !is_signed)
				quit("%s: not signed", path);
			if (type == M_PROGRAM && im->dyld[0])
				region_enter(fd, slice, im->arm64e);
			slide = place(path, im, type, movable);
		}
		for (uint32_t i = 0; i < ncmds; i++) {
			struct lc *c = (struct lc *)(buf + at);
			if (at + 8 > 32 + total || c->cmdsize < 8 || c->cmdsize > 32 + total - at)
				quit("%s: bad load command", path);
			at += c->cmdsize;
			struct seg *s = c->cmd == LC_SEGMENT_64 && c->cmdsize >= sizeof *s ? (struct seg *)c : NULL;
			if (s && (!s->vmsize || (!s->initprot && !s->filesize)))
				continue; /* __PAGEZERO */
			if (pass == 0) {
				uint32_t *d = (uint32_t *)(c + 1);
				if (c->cmd == LC_CODE_SIGNATURE && c->cmdsize >= 16) {
					uint64_t end = 0;
					struct code_id id;
					int e = host_register_code(fd, slice, d[0], d[1], &end, &id);
					if (e)
						quit("%s: the kernel refused its code signature: fcntl(F_ADDFILESIGS_INFO), error %d, covered up to %#llx of %#x",
							path, e, (unsigned long long)end, d[0]);
					is_signed = true;
					if (type == M_PROGRAM)
						allowed(fd, path, &st, slice + d[0], d[1], im);
					mem_signed(fd, slice, d[0], d[1]);
					if (g_check)
						say("check: %s: fcntl(F_ADDFILESIGS_INFO) = 0, covered up to %#llx, code ends at %#x", path,
							(unsigned long long)end, d[0]);
				} else if (c->cmd == LC_LOAD_DYLINKER) {
					if (type != M_PROGRAM || c->cmdsize < 13 || d[0] >= c->cmdsize || c->cmdsize - d[0] > sizeof im->dyld
						|| ((char *)c)[c->cmdsize - 1])
						quit("%s: bad dynamic linker command", path);
					memcpy(im->dyld, (char *)c + d[0], c->cmdsize - d[0]);
				} else if (s) {
					if (s->filesize > s->vmsize || s->vmsize > 1ull << 32 || s->vmaddr >> 40 || (s->vmaddr & (GPAGE - 1))
						|| (s->fileoff & (GPAGE - 1)))
						quit("%s: segment %.16s is not laid out for 16 KiB pages", path, s->name);
					if (s->vmaddr < im->lo)
						im->lo = s->vmaddr;
					if (s->vmaddr + GROUND(s->vmsize) > im->hi)
						im->hi = s->vmaddr + GROUND(s->vmsize);
				}
				continue;
			}
			if (s) {
				uint64_t to = s->vmaddr + slide, a = to, flen = GROUND(s->filesize);
				int e = 0;
				if (GROUND(s->vmsize) > flen) {
					a += flen;
					e = mem_map(&a, GROUND(s->vmsize) - flen, (int)s->initprot & 3, G_MAP_PRIVATE | G_MAP_ANON | G_MAP_FIXED, -1, 0);
				}
				a = to;
				if (!e && s->filesize)
					e = mem_map(&a, s->filesize, (int)s->initprot, G_MAP_PRIVATE | G_MAP_FIXED, fd, slice + s->fileoff);
				if (e)
					quit("%s: the kernel refused segment %.16s: mmap, protection %u, error %d", path, s->name, s->initprot, e);
				if (s->filesize && (s->initprot & 4)) {
					if (ncode == 8)
						quit("%s: more than 8 code segments", path);
					code[ncode].lo = to;
					code[ncode++].hi = to + s->filesize;
				}
				if (s->filesize && (s->initprot & 2)) {
					/* the rest of the last page is zero, whatever follows in the file */
					uint64_t end = to + s->filesize;
					memset((void *)end, 0, GROUND(end) - end);
				}
				if (s->fileoff == 0 && s->filesize >= 32 + total)
					im->header = to;
			} else if (c->cmd == LC_UNIXTHREAD) {
				uint32_t *d = (uint32_t *)(c + 1); /* flavour, count, then x0..x28 fp lr sp pc cpsr */
				if (c->cmdsize < 16 + 68 * 4 || d[0] != 6)
					quit("%s: unknown thread state", path);
				memcpy(&im->entry, d + 2 + 64, 8);
				im->entry += slide;
			} else if (c->cmd == LC_MAIN && c->cmdsize >= 24) {
				memcpy(&im->entry, c + 1, 8);
				im->entry_is_main = true;
				im->stack = stack_size(c, path);
			}
		}
	}
	if (!im->header)
		quit("%s: its header is not in a segment", path);
	if (im->entry_is_main)
		im->entry += im->header;
	if (!im->entry)
		quit("%s: no entry point", path);
	/* What was mapped must be what was checked: the file again, against the mapping. */
	need(fd, buf, 32 + total, slice, path);
	if (memcmp(buf, (void *)im->header, 32 + total))
		quit("%s: the mapped header differs from the file", path);
	close(fd);
	if (!g_check)
		return;
	say("check: %s: %s, %#llx to %#llx, entry %#llx", path, im->arm64e ? "arm64e" : "arm64", (unsigned long long)im->lo, (unsigned long long)im->hi,
		(unsigned long long)im->entry);
	/* Read one byte of every code page through the executable mapping: each first read is a page fault in the kernel. */
	unsigned pages = 0;
	host_figures(names, mapped);
	for (int i = 0; i < ncode; i++)
		for (uint64_t a = code[i].lo; a < code[i].hi; a += 0x1000, pages++)
			(void)*(volatile const unsigned char *)a;
	host_figures(names, touched);
	say("check: %s: %s, %u code pages of 4 KiB read through the executable mapping", path, is_signed ? "signed" : "NOT signed", pages);
	for (int i = 0; i < NFIG; i++)
		if (touched[i] >= 0)
			say("check: %-32s start %lld, mapped +%lld, pages read +%lld", names[i], (long long)before[i], (long long)(mapped[i] - before[i]),
				(long long)(touched[i] - mapped[i]));
}

void macho_code(int fd, const char *path, uint64_t slice, uint64_t off)
{
	static _Alignas(16) unsigned char buf[0x10000];
	struct mh *h = (struct mh *)buf;
	struct stat st;
	uint64_t a = 1ull << 32, end = 0;	/* a: a wish; where programs lie. Below 4 GiB the engine writes addresses as short numbers, which can not be saved */
	const struct seg *code = NULL;
	const uint32_t *sig = NULL;
	struct code_id id;
	if (fstat(fd, &st) || (slice & (GPAGE - 1)) || slice > off)
		quit("%s: not as the hint says", path);
	need(fd, buf, 32, slice, path);
	if (h->magic != 0xfeedfacf || h->cputype != 0x0100000c || h->sizeofcmds > sizeof buf - 32)
		quit("%s: no arm64 code at %#llx", path, (unsigned long long)slice);
	const uint32_t total = h->sizeofcmds;
	need(fd, buf, 32 + total, slice, path);
	for (uint32_t i = 0, at = 32; i < h->ncmds; i++) {
		const struct lc *c = (const struct lc *)(buf + at);
		if (at + 8 > 32 + total || c->cmdsize < 8 || c->cmdsize > 32 + total - at || (c->cmdsize & 3))
			quit("%s: bad load command", path);
		at += c->cmdsize;
		const struct seg *s = c->cmd == LC_SEGMENT_64 && c->cmdsize >= sizeof *s ? (const struct seg *)c : NULL;
		if (s && (s->initprot & 6) == 4 && s->fileoff == off - slice && s->filesize && s->filesize <= s->vmsize && s->vmsize <= 1ull << 32)
			code = s;
		if (c->cmd == LC_CODE_SIGNATURE && c->cmdsize >= 16)
			sig = (const uint32_t *)(c + 1);
	}
	if (!code || !sig)
		quit("%s: no signed code at %#llx", path, (unsigned long long)off);
	int e = host_register_code(fd, slice, sig[0], sig[1], &end, &id);
	if (e)
		quit("%s: the kernel refused its code signature: error %d", path, e);
	mem_signed(fd, slice, sig[0], sig[1]);
	region_enter(fd, slice, (h->cpusubtype & 0xffffff) == 2);	/* only for a hint about the shared cache */
	e = mem_map(&a, code->filesize, 5, G_MAP_PRIVATE, fd, off);
	if (e)
		quit("%s: the kernel refused to map its code: error %d", path, e);
}

/* Exec has loaded it: the kernel checked the signature, that it covers all code, and the pages with the load commands; every page is checked again when it
 * comes in. Read here: where its parts are, for the lists in mem.c, and where the dynamic linker starts. */
void macho_adopt(const struct um_a64_file *f, uint32_t type, struct image *im)
{
	const char *path = type == M_PROGRAM ? g_path : "the arm64 dynamic linker";
	const struct mh *h = (const struct mh *)f->header;
	uint64_t slide = 0, blob[2] = { 0, 0 }, end = host_region_end(f->header);
	if (end < f->header + 32 || h->magic != 0xfeedfacf || h->cputype != 0x0100000c || h->filetype != type || h->sizeofcmds > end - f->header - 32)
		quit("%s: no arm64 program of type %u at %#llx", path, type, (unsigned long long)f->header);
	memset(im, 0, sizeof *im);
	im->arm64e = (h->cpusubtype & 0xffffff) == 2;
	im->header = f->header;
	im->dev = (uint64_t)(dev_t)f->fsid;
	im->ino = f->fileid;
	im->lo = ~0ull;
	for (int pass = 0; pass < 2; pass++) {	/* 0: how far it was moved */
		uint32_t at = 32, total = h->sizeofcmds;
		bool found = false;
		for (uint32_t i = 0; i < h->ncmds; i++) {
			const struct lc *c = (const struct lc *)(f->header + at);
			if (at + 8 > 32 + total || c->cmdsize < 8 || c->cmdsize > 32 + total - at)
				quit("%s: bad load command", path);
			at += c->cmdsize;
			const struct seg *s = c->cmd == LC_SEGMENT_64 && c->cmdsize >= sizeof *s ? (const struct seg *)c : NULL;
			const uint32_t *d = (const uint32_t *)(c + 1);
			if (s && (!s->vmsize || (!s->initprot && !s->filesize)))
				continue;	/* __PAGEZERO */
			if (pass == 0) {
				if (s && !s->fileoff && s->filesize >= 32 + total && !found) {
					slide = f->header - s->vmaddr;
					found = true;
				}
				continue;
			}
			if (s) {
				uint64_t to = s->vmaddr + slide;
				if (to & (GPAGE - 1))
					quit("%s: segment %.16s is not laid out for 16 KiB pages", path, s->name);
				mem_adopt(to, s->vmsize, s->initprot & 4 ? s->filesize : 0);
				if (to < im->lo)
					im->lo = to;
				if (to + GROUND(s->vmsize) > im->hi)
					im->hi = to + GROUND(s->vmsize);
			} else if (c->cmd == LC_CODE_SIGNATURE && c->cmdsize >= 16) {
				blob[0] = d[0];
				blob[1] = d[1];
			} else if (c->cmd == LC_LOAD_DYLINKER) {
				if (type != M_PROGRAM || c->cmdsize < 13 || d[0] >= c->cmdsize || c->cmdsize - d[0] > sizeof im->dyld || ((const char *)c)[c->cmdsize - 1])
					quit("%s: bad dynamic linker command", path);
				memcpy(im->dyld, (const char *)c + d[0], c->cmdsize - d[0]);
			} else if (c->cmd == LC_MAIN && c->cmdsize >= 24) {
				im->stack = stack_size(c, path);
			} else if (c->cmd == LC_UNIXTHREAD) {
				if (c->cmdsize < 16 + 68 * 4 || d[0] != 6)
					quit("%s: unknown thread state", path);
				memcpy(&im->entry, d + 2 + 64, 8);
				im->entry += slide;
			}
		}
		if (pass == 0 && !found)
			quit("%s: its header is not in a segment", path);
	}
	if (!blob[1])
		quit("%s: not signed", path);
	if (type == M_PROGRAM ? !im->dyld[0] : !im->entry)
		quit("%s: %s", path, type == M_PROGRAM ? "names no dynamic linker" : "no entry point");
	mem_known(im->dev, im->ino, f->slice, blob[0], blob[1]);
	im->sig = (uint32_t)blob[0];
	im->sig_size = (uint32_t)blob[1];
}

/* The kernel is asked what it holds for the file at path, and only if that is the file exec loaded: volume, number, half. What the program uses later is compared
 * with the code in memory anyway. */
void macho_saved(const struct um_a64_file *f, const char *path, const struct image *im)
{
	const struct mh *h = (const struct mh *)f->header;
	struct stat st;
	struct code_id id;
	uint64_t slide = 0, end;
	int fd = save_open(AT_FDCWD, path, O_RDONLY | O_NONBLOCK, false);
	if (fd < 0)
		return;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_dev == im->dev && (uint64_t)st.st_ino == im->ino
			&& !host_register_code(fd, f->slice, im->sig, im->sig_size, &end, &id)) {
		id.at = im->sig;
		id.size = im->sig_size;
		if (h->filetype == M_PROGRAM)
			region_program(fd, f->slice);
		for (int pass = 0; pass < 2; pass++) {	/* macho_adopt has checked the commands */
			uint64_t at = f->header + 32;
			for (uint32_t i = 0; i < h->ncmds; i++, at += ((const struct lc *)at)->cmdsize) {
				const struct seg *s = (const struct seg *)at;
				if (s->cmd != LC_SEGMENT_64 || s->cmdsize < sizeof *s || !s->filesize)
					continue;
				if (!pass && !s->fileoff && !slide)
					slide = f->header - s->vmaddr;
				if (pass && (s->initprot & 6) == 4)
					save_code(fd, s->vmaddr + slide, GROUND(s->filesize), f->slice + s->fileoff, f->slice, &id);
			}
		}
	}
	close(fd);
}
