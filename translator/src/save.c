/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Saved translations: which files of translated code this process uses (AOT.md). Off without -A. The folder is root's, for every program; only the
 * root helper (help.c) writes there. A saved file is protected by the rights of folder and file and by checksums, not by a signature.
 * Whatever is wrong with a file: it is not used, and the code is translated as always.
 * The shared cache is not one image but one for each SAVE_STRETCH bytes of its addresses, opened when a block of it is first needed: a program
 * pays for the ones it uses, and all programs add to the same ones.
 * An image has up to SAVE_PIECES files, each complete in itself: what was found later is a further one. There is one when there is LEAST bytes
 * of new code; when all places are taken, the helper joins them into one. Files that others take the place of are renamed (".old"): nobody opens them any
 * more, who has them mapped keeps them, they count in the limit and leave first.
 * A file is either copied (its code goes into the code cache) or mapped: its code then runs from the file, from one shared mapping without write. That
 * needs a file that nobody can change any more; how_used says which files are. On the sealed volume there is no way from one to the other: a file that
 * should be mapped and can not be is not used, and the code is translated as always. These conditions guard against mistakes. They do not keep a program
 * out that wants to run code of its own: stock XNU lets every program without CS_ENFORCEMENT map an unsigned file like this.
 * TEST ONLY (A64_MAP_TEST, and a file "map-test" of root's in the folder; for test VMs, never in a real build): files of an ordinary folder are mapped too.
 * Our own tools never write to a file that has its name, they only put another one in its place. KNOWN WEAKNESS: any program of root's can write to it
 * all the same, and then every process that has it mapped runs what was written. If the kernel, AMFI or the sandbox says no to a mapping, that
 * is final: this process maps no file any more and copies them as without the switch. Linux' -X stands for this. */
#include "run.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "um_a64sr.h"
#ifdef __APPLE__
#include <mach-o/loader.h>
#include <sys/mount.h>
#include "umhostfs_a64sys.h"
#else
#include <elf.h>
#include <link.h>
#endif

#ifndef ROOT
#define ROOT 0u		/* our own tests, which are not root, build with their own number */
#endif
#define NAME 71		/* 64 hexadecimal digits, the piece, ".a64" */
#ifndef LEAST		/* less only in a test */
#define LEAST 65536	/* bytes of new code that are worth a further file, and the helper's work */
#endif

#ifndef MOST_HINTS		/* less only in a test */
#define MOST_HINTS 256		/* that one process leaves */
#endif
#ifndef SAVE_AFTER		/* less only in a test */
#define SAVE_AFTER 60		/* seconds after its second thread began a process leaves hints once, if it still runs */
#endif
#define STRETCHES (UM_A64SR_SIZE27 / SAVE_STRETCH)	/* the larger of the two */

#define SPACE ((size_t)512 << 20)	/* address space for the code of mapped files */
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

struct code {			/* one mapping of code from a signed file, or all of the shared region's */
	struct a64_saved_image im;
	bool region;
	char *path;		/* for hints: the file, its arm64 half, what the kernel says it is */
	uint64_t slice, off;
	struct code_id id;
	uint8_t what[32];	/* the same as a number: the file's name without this build and its options */
	unsigned files;		/* that it uses */
	bool damaged;		/* one is there that is wrong in itself */
#ifdef A64_SAY_TIME
	unsigned from;		/* FROM_... */
#endif
	bool aside;		/* one is there that is in order but could not be mapped: what is new is not known, so no hint */
};
static struct code *g_codes;
static size_t g_ncodes;
#ifdef A64_SAY_TIME
enum { FROM_NOWHERE, FROM_CACHE, FROM_LINKER, FROM_PROGRAM, FROM_FILE };
static _Atomic bool g_runs;	/* the first block was asked for */
#endif
static pthread_mutex_t g_save_lock = PTHREAD_MUTEX_INITIALIZER;	/* after g_busy, before the engine's locks */
static const char *g_dir;
static uint64_t g_limit = 2048ull << 20;
static bool g_on;		/* save_start found that this process may use it */
static bool g_ready;
#if !defined __APPLE__ || defined A64_MAP_TEST
#define MAY_COPY_INSTEAD
static bool g_map;		/* -X, or the test's own file is there: map files of an ordinary folder */
#endif
static _Atomic bool g_no_map;	/* a mapping was refused: this process copies from then on */
static _Atomic unsigned g_mapped, g_map_refused;
static _Atomic int g_map_error;	/* of the first refusal */
static _Atomic bool g_off;	/* a program was refused one of our files: from then on it does without files and hints, and so do its children of fork */
static _Atomic bool g_no_hints;	/* it was refused a hint: no more of those, but files are still used */
static _Atomic unsigned g_opens;
static bool g_signs;
static uint8_t g_build[32];
static uint64_t g_attached, g_refused, g_hints_left, g_hint_blocks;

/* The whole shared cache, not an image itself: what is the same for all its stretches. Written once, before g_cache_there. */
static struct code g_cache;
static _Atomic bool g_cache_there;
static _Atomic uint8_t g_asked[STRETCHES];	/* a stretch is asked for once in a process, whatever came of it */
static _Atomic unsigned g_stretches, g_stretches_lost;	/* asked for; asked for when or after the system had refused a file */

bool save_option(char which, const char *value)
{
	char *end;
	if (which == 'L') {
		uint64_t mb = strtoull(value, &end, 10);
		if (!*value || *end || mb > 1u << 20)
			return false;
		g_limit = mb << 20;
		return true;
	}
#ifndef __APPLE__
	if (which == 'X')
		return g_map = true;
#endif
	if (value[0] != '/')
		return false;
	g_dir = value;
	return true;
}

bool save_wanted(void) { return g_dir || hint_wanted(); }

/* What the linker wrote into a64run to tell one build from another. False: this build has no such number. */
#ifdef __APPLE__
extern const struct mach_header_64 _mh_execute_header;
static bool build_number(void)
{
	const struct mach_header_64 *h = &_mh_execute_header;
	const char *p = (const char *)(h + 1);
	for (uint32_t i = 0; i < h->ncmds; i++) {
		const struct load_command *c = (const struct load_command *)p;
		if (c->cmd == LC_UUID) {
			memcpy(g_build, ((const struct uuid_command *)c)->uuid, 16);
			return true;
		}
		p += c->cmdsize;
	}
	return false;
}
#else
extern const ElfW(Ehdr) __ehdr_start;
static bool build_number(void)
{
	const ElfW(Phdr) *p = (const ElfW(Phdr) *)((const char *)&__ehdr_start + __ehdr_start.e_phoff);
	for (int i = 0; i < __ehdr_start.e_phnum; i++) {
		if (p[i].p_type != PT_NOTE)
			continue;
		const char *n = (const char *)&__ehdr_start + p[i].p_offset, *end = n + p[i].p_memsz;
		while (n + 12 <= end) {
			const uint32_t *w = (const uint32_t *)n;	/* name size, size, type */
			const char *d = n + 12 + ((w[0] + 3) & ~3u);
			if (w[2] == 3 && w[0] == 4 && !memcmp(n + 12, "GNU", 4) && w[1] >= 16) {
				memcpy(g_build, d, w[1] < 32 ? w[1] : 32);
				return true;
			}
			n = d + ((w[1] + 3) & ~3u);
		}
	}
	return false;
}
#endif

/* ---- folders and files ---- */

static bool rights(const struct stat *st) { return st->st_uid == ROOT && !(st->st_mode & 022); }	/* nobody else writes */

/* Every open a program does for us. The first that the system refuses is the last, a refused hint the last for hints (threads already inside another one
 * finish it): no second try, by no other way. What is in use stays in use. Any other error is about this one file. The caller's errno is not touched. */
int save_open(int d, const char *name, int flags, bool hint)
{
	const bool program = g_on && !worker();
	int e = errno;
	if (program && (atomic_load(&g_off) || (hint && atomic_load(&g_no_hints))))
		return -1;
	atomic_fetch_add(&g_opens, 1);
	int f = openat(d, name, flags | O_CLOEXEC, 0600);
	if (f < 0 && program && (errno == EPERM || errno == EACCES))
		atomic_store(hint ? &g_no_hints : &g_off, true);
	errno = e;
	return f;
}

static int folder(void)		/* never made here: without it nothing is saved */
{
	struct stat st;
	int d = g_dir ? save_open(AT_FDCWD, g_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, false) : -1;
	if (d >= 0 && (fstat(d, &st) || !rights(&st))) {
		close(d);
		d = -1;
	}
	return d;
}

static void file_name(char name[NAME + 1], const uint8_t key[32], unsigned piece)
{
	for (int i = 0; i < 32; i++)
		snprintf(name + 2 * i, 3, "%02x", key[i]);
	snprintf(name + 64, NAME + 1 - 64, ".%u.a64", piece % 10);
}

/* May this program use saved translations now? The kernel's own answers, asked again before each file that is to be mapped. */
#ifdef __APPLE__
static bool may_load(void)
{
	uint32_t flags = 0;
	return !issetugid() && !host_setid() && !host_sign_flags(&flags) && !(flags & 0x1000);	/* CS_ENFORCEMENT: the kernel may end it at the first page of an unsigned file */
}
#endif

/* What may be done with this open file, which is regular, root's and written by nobody else. Everything is asked of the kernel about the open
 * descriptor, never about a path. An error or an unknown answer: not used. */
enum use { NOT_USED, COPIED, MAPPED };
static enum use how_used(int f, const struct stat *st)
{
#ifdef __APPLE__
	struct statfs v;
	if (fstatfs(f, &v))
		return NOT_USED;
	if (strcmp(v.f_fstypename, "umhostfs") || v.f_fssubtype != UMHFS_FSSUBTYPE_A64SYS)
#ifdef A64_MAP_TEST
		return g_map && !atomic_load(&g_no_map) && !worker() && g_started && may_load() ? MAPPED : COPIED;
#else
		return COPIED;		/* an ordinary volume: somebody may still change it */
#endif
	if (!(st->st_flags & UMHFS_SF_SEALED))
		return NOT_USED;	/* its writer still has it open */
	if (worker())
		return COPIED;		/* runs nothing of it */
	return g_started && may_load() ? MAPPED : NOT_USED;	/* by hand the kernel has not marked this process: never there */
#else
	(void)f, (void)st;
	return g_map && !atomic_load(&g_no_map) && !worker() ? MAPPED : COPIED;
#endif
}

size_t save_space(void)
{
#ifdef __APPLE__
	return g_started && !worker() && save_wanted() ? SPACE : 0;
#else
	return g_map && !worker() ? SPACE : 0;
#endif
}

/* Address space of ours stays ours: nothing of the program may come to lie where a thread could still be. */
static void unmap_code(void *at, uint64_t size)
{
	if (mmap(at, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
		quit("the address space for saved translations at %p can not be kept: error %d", at, errno);
}

/* The one place where a file's code is made executable: shared, never with write. The kernel asks AMFI and the sandbox as for every file, and a no is
 * final: no other kind of mapping is tried. On the sealed volume no other file is used after EPERM or EACCES; else no other one is mapped, only copied. arg: the descriptor that how_used asked about. */
static bool map_code(void *arg, void *code, uint64_t from, uint64_t size, void *table, uint64_t table_size)
{
	const int before = errno;
	int e = 0;
	if (mmap(code, size, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, *(const int *)arg, (off_t)from) == MAP_FAILED)
		e = errno ? errno : EINVAL;
	else if (table_size && mmap(table, table_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
		e = errno ? errno : EINVAL;
	if (!e) {
		atomic_fetch_add(&g_mapped, 1);
		return true;
	}
	unmap_code(code, (uint64_t)((char *)table - (char *)code) + table_size);
	if (!atomic_fetch_add(&g_map_refused, 1))
		atomic_store(&g_map_error, e);
#ifdef MAY_COPY_INSTEAD
	if (g_map)
		atomic_store(&g_no_map, true);
	else
#endif
	if (e == EPERM || e == EACCES)
		atomic_store(&g_off, true);
	if (g_check)
		say("check: saved translations: the kernel does not map a file's code: error %d", e);
	errno = before;
	return false;
}

static bool used_long_ago(const struct stat *st)
{
#ifdef __APPLE__
	return time(NULL) - st->st_mtimespec.tv_sec > 86400;	/* once a day: a write to the file's times at each start of a program costs more than the order is worth */
#else
	(void)st;
	return true;
#endif
}

/* The file, mapped to be read. It stays as it is: files are replaced whole, never written to. If somebody with the right to does it all the same,
 * reading it fails or a sum is wrong. fd, if not NULL: the open file if its code is to be mapped too, else -1. */
static const void *get(int d, const uint8_t key[32], unsigned piece, size_t *size, int *fd)
{
	if (fd)
		*fd = -1;
	char name[NAME + 1];
	struct stat st;
	void *p = NULL;
	enum use use = NOT_USED;
	file_name(name, key, piece);
	int f = save_open(d, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW, false);
	if (f < 0)
		return NULL;
	if (!fstat(f, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 && rights(&st) && st.st_size > 0 && st.st_size < 1 << 30 && (use = how_used(f, &st)) != NOT_USED) {
		*size = (size_t)st.st_size;
		p = mmap(NULL, *size, PROT_READ, MAP_PRIVATE, f, 0);
		if (p == MAP_FAILED)
			p = NULL;
		if (p && st.st_uid == geteuid() && used_long_ago(&st))
			futimens(f, NULL);		/* used last now; what was used longest ago goes first */
	}
	if (p && use == MAPPED && fd)
		*fd = f;
	else
		close(f);
	return p;
}

static void give_back(const uint8_t *p, size_t size) { munmap((void *)(uintptr_t)p, size); }

/* Only names of our own form are counted or removed: finished files, and what an interrupted write left. */
static bool own_name(const char *s)
{
	size_t n = strspn(s, "0123456789abcdef");
	return n == 64 && (!strcmp(s + n, ".new") || !strcmp(s + n, ".old") || (s[n] == '.' && s[n + 1] >= '0' && s[n + 1] <= '9' && !strcmp(s + n + 2, ".a64")));
}

static void keep_limit(int d)
{
	for (;;) {
		char oldest[NAME + 1] = "";
		bool replaced = false;	/* a file that nobody opens any more goes before all others */
		struct timespec when = { 0 };
		uint64_t all = 0;
		struct stat st;
		int e = openat(d, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		DIR *l = e < 0 ? NULL : fdopendir(e);
		if (!l) {
			if (e >= 0)
				close(e);
			return;
		}
		for (struct dirent *n; (n = readdir(l));) {
			if (!own_name(n->d_name) || fstatat(d, n->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode))
				continue;
#ifdef __APPLE__
			struct timespec t = st.st_mtimespec;
#else
			struct timespec t = st.st_mtim;
#endif
			all += (uint64_t)st.st_size;
			const bool r = !strcmp(n->d_name + 64, ".old"), older = t.tv_sec < when.tv_sec || (t.tv_sec == when.tv_sec && t.tv_nsec < when.tv_nsec);
			if (!oldest[0] || (r == replaced ? older : r)) {
				strcpy(oldest, n->d_name);
				replaced = r;
				when = t;
			}
		}
		closedir(l);
		if (all <= g_limit || !oldest[0] || unlinkat(d, oldest, 0))
			return;
	}
}

/* Writing more than the process may would end it with a signal. */
bool save_fits(size_t size)
{
	struct rlimit l;
	return getrlimit(RLIMIT_FSIZE, &l) || l.rlim_cur == RLIM_INFINITY || l.rlim_cur >= size;
}

static void other_name(char name[NAME + 1], const char *end)
{
	uint8_t r[32];
	host_random(r, sizeof r);
	file_name(name, r, 0);
	strcpy(name + 64, end);
}

/* All files of an image get a name that nobody opens; from the end, as those before are found without the ones behind. Interrupted here, or before
 * the new file has its name: the image has fewer files or none, and what they held is translated and saved again. */
static bool retire(int d, const uint8_t key[32])
{
	char name[NAME + 1], other[NAME + 1];
	for (unsigned i = SAVE_PIECES; i--;) {
		file_name(name, key, i);
		other_name(other, ".old");
		if (renameat(d, name, d, other) && errno != ENOENT)
			return false;
	}
	return true;
}

/* What was written is read once more, all of it, before the file gets its name: who maps it does not sum up its code. */
static bool in_order(int d, const char *temp, const uint8_t key[32], size_t size)
{
	struct stat st;
	const char *why = "it can not be read";
	int f = openat(d, temp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (f < 0)
		return false;
	void *p = fstat(f, &st) || st.st_size != (off_t)size ? MAP_FAILED : mmap(NULL, size, PROT_READ, MAP_PRIVATE, f, 0);
	close(f);
	if (p != MAP_FAILED) {
		why = a64_saved_check(p, size, key);
		munmap(p, size);
	}
	if (why)
		say("saved translations: a new file is not in order and gets no name: %s", why);
	return !why;
}

/* all: it takes the place of all files of its image */
static bool put(const uint8_t key[32], unsigned piece, bool all, const uint8_t *p, size_t size)
{
	char name[NAME + 1], temp[NAME + 1];
	size_t at = 0;
	if (!save_fits(size) || size > g_limit)
		return false;
	int d = folder();
	if (d < 0)
		return false;
	file_name(name, key, piece);
#ifdef TEST_SPOIL		/* never in a real build: the last 64 bytes, the end of the code, are written wrong */
	uint8_t *wrong = malloc(size);
	if (!wrong)
		quit("out of memory");
	memcpy(wrong, p, size);
	for (size_t i = 1; i <= 64; i++)
		wrong[size - i] ^= 1;
	p = wrong;
#endif
	other_name(temp, ".new");
	int f = openat(d, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	bool ok = f >= 0;
	while (ok && at < size) {
		ssize_t n = write(f, p + at, size - at);
		if (n > 0)
			at += (size_t)n;
		else if (n == 0 || errno != EINTR)
			ok = false;
	}
	ok = ok && !fchmod(f, 0644);
	if (f >= 0 && close(f))
		ok = false;
	ok = ok && in_order(d, temp, key, size);
	if (ok && ((all && !retire(d, key)) || renameat(d, temp, d, name)))
		ok = false;
	if (!ok && f >= 0)
		unlinkat(d, temp, 0);
	if (ok)
		keep_limit(d);
	close(d);
	return ok;
}

/* ---- images ---- */

static void attach(struct code *c)
{
	if (worker())
		a64_saved_keep(&c->im);
	int d = folder();
	if (d < 0)
		return;
	for (unsigned i = 0; i < SAVE_PIECES; i++) {
		size_t size;
		int f;
		const void *p = get(d, c->im.key, i, &size, &f);
		if (!p)
			break;
		bool fine = false;
		const struct a64_saved_map map = { map_code, &f, unmap_code, &fine };
		const char *why = a64_saved_attach(&c->im, p, size, give_back, f >= 0 ? &map : NULL);
		if (f >= 0)
			close(f);
		if (why && f >= 0 && atomic_load(&g_no_map)) {	/* the same file once more: get now says that it is to be copied */
			i--;
			continue;
		}
		if (why) {
			*(fine ? &c->aside : &c->damaged) = true;
			g_refused++;
			if (g_check)
				say("check: saved translations: file %u for %#llx is not used: %s", i, (unsigned long long)c->im.lo, why);
		} else {
			c->files++;
			g_attached++;
		}
	}
	close(d);
}

static void forget(uint64_t lo, uint64_t hi)
{
	size_t n = 0;
	for (size_t i = 0; i < g_ncodes; i++)
		if (g_codes[i].im.lo >= hi || g_codes[i].im.hi <= lo)
			g_codes[n++] = g_codes[i];
		else {
			if (g_check)
				say("check: saved translations: %#llx to %#llx leaves the list, %#llx to %#llx changed, by call %d (%#llx %#llx %#llx %#llx %#llx %#llx)",
					(unsigned long long)g_codes[i].im.lo, (unsigned long long)g_codes[i].im.hi, (unsigned long long)lo, (unsigned long long)hi, t_now.nr,
					(unsigned long long)t_now.a[0], (unsigned long long)t_now.a[1], (unsigned long long)t_now.a[2], (unsigned long long)t_now.a[3],
					(unsigned long long)t_now.a[4], (unsigned long long)t_now.a[5]);
			free(g_codes[i].path);
		}
	if (n != g_ncodes && g_ready)
		a64_saved_detach(lo, hi);
	g_ncodes = n;
}

static void add(struct code *c)
{
	pthread_mutex_lock(&g_save_lock);
	if (g_on || !g_ready) {
		forget(c->im.lo, c->im.hi);
		if (!(g_ncodes & 7))
			g_codes = realloc(g_codes, (g_ncodes + 8) * sizeof *g_codes);
		if (!g_codes)
			quit("out of memory");
		g_codes[g_ncodes++] = *c;
		if (g_check)
			say("check: saved translations: %#llx to %#llx is on the list", (unsigned long long)c->im.lo, (unsigned long long)c->im.hi);
		if (g_on)
			attach(&g_codes[g_ncodes - 1]);
	}
	pthread_mutex_unlock(&g_save_lock);
}

static void name_key(uint8_t key[32], const void *what, size_t n)	/* the rest of the name is added by save_start's part, the same for all */
{
	a64_hash(what, n, key);
}

/* What the program is now: this build, and what was chosen for this process that changes the code it makes */
static void finish_key_for(uint8_t key[32], bool signs)
{
	struct { uint8_t what[32], build[32], engine[32]; } k;
	memcpy(k.what, key, 32);
	memcpy(k.build, g_build, 32);
	a64_saved_config_for(!signs, host_counter_hz(), k.engine);
	a64_hash(&k, sizeof k, key);
}

static void finish_key(uint8_t key[32])
{
	struct { uint8_t what[32], build[32], engine[32]; } k;
	memcpy(k.what, key, 32);
	memcpy(k.build, g_build, 32);
	a64_saved_config(k.engine);
	a64_hash(&k, sizeof k, key);
}

static void file_key(uint8_t key[32], const struct code_id *id, uint64_t slice, uint64_t off)
{
	struct { char form[8]; int64_t type; uint8_t cdhash[24]; uint64_t slice, off; } w = { "file", id->type, { 0 }, slice, off };
	memcpy(w.cdhash, id->cdhash, 20);
	name_key(key, &w, sizeof w);
}

void save_code(int fd, uint64_t at, uint64_t len, uint64_t off, uint64_t slice, const struct code_id *id)
{
	char path[1024];
	struct code c = { 0 };
	if (!save_wanted())
		return;
	if (id->type < 0 || (slice & (GPAGE - 1)) || off - slice > at) {
		if (g_check)
			say("check: saved translations: %#llx is not put on the list: type %d, half at %#llx, code at %#llx", (unsigned long long)at, (int)id->type,
				(unsigned long long)slice, (unsigned long long)off);
		return;
	}
	file_key(c.im.key, id, slice, off);
	c.slice = slice;
	c.off = off;
	c.id = *id;
	if (hint_wanted() && host_fd_path(fd, path))
		c.path = strdup(path);
#ifdef A64_SAY_TIME
	const char *name = c.path ? strrchr(c.path, '/') : NULL;
	c.from = name && !strcmp(name, "/dyld") ? FROM_LINKER : atomic_load(&g_runs) ? FROM_FILE : FROM_PROGRAM;
#endif
	memcpy(c.what, c.im.key, 32);
	c.im.base = at - (off - slice);
	c.im.lo = at;
	c.im.hi = at + len;
	c.im.all_lo = c.im.lo;
	c.im.all_hi = c.im.hi;
	if (g_ready)
		finish_key(c.im.key);
	add(&c);
}

/* The shared cache of the kernel's region: its header names it (UUID, the place of its signature, the UUIDs of its parts). Every page used is
 * compared with what the saved code was made from, as for all files. Nothing is opened here: save_stretch does that. */
void save_region(uint64_t start, uint64_t lo, uint64_t hi, const char *program, uint64_t slice)
{
	struct { char form[8]; uint8_t head[0x1000]; } *w = calloc(1, sizeof *w);
	if (w && g_on && !atomic_load(&g_cache_there) && lo >= start && hi > start && hi - start <= region_size() && !(start & (GPAGE - 1)) && a64_copy_in(w->head, start, sizeof w->head) && !memcmp(w->head, "dyld_v1", 7)) {
		memcpy(w->form, "cache", 6);
		struct code c = { .region = true };
		name_key(c.what, w, sizeof *w);
		c.path = program ? strdup(program) : NULL;	/* the worker enters the region with the same program */
		c.slice = c.off = slice;	/* its first segment is code */
		c.im.base = start;
		c.im.lo = c.im.all_lo = lo;
		c.im.hi = c.im.all_hi = hi;
		g_cache = c;
		atomic_store(&g_cache_there, true);
	}
	free(w);
}

static struct code one_stretch(uint64_t number)
{
	struct { char form[8]; uint8_t cache[32]; uint64_t bytes, number; } w = { "stretch", { 0 }, SAVE_STRETCH, number };
	struct code c = g_cache;
	const uint64_t lo = c.im.base + number * SAVE_STRETCH, hi = lo + SAVE_STRETCH;
	memcpy(w.cache, g_cache.what, 32);
	name_key(c.what, &w, sizeof w);
	memcpy(c.im.key, c.what, 32);
	finish_key(c.im.key);
	c.path = c.path ? strdup(c.path) : NULL;
	c.im.lo = lo > c.im.all_lo ? lo : c.im.all_lo;
	c.im.hi = hi < c.im.all_hi ? hi : c.im.all_hi;
	return c;
}

/* The thread that needs the block opens the files, with no lock of the engine; another one that needs the same stretch meanwhile translates. It is asked
 * for once: what is missing, damaged or refused is not asked for again. After chroot or in a sandbox the folder may be out of reach: then as well. */
void save_stretch(uint64_t pc)
{
	if (!atomic_load_explicit(&g_cache_there, memory_order_acquire) || pc < g_cache.im.lo || pc >= g_cache.im.hi)
		return;
	const uint64_t number = (pc - g_cache.im.base) / SAVE_STRETCH;
	if (atomic_load_explicit(&g_asked[number], memory_order_relaxed) || atomic_exchange(&g_asked[number], 1))
		return;
	const int e = errno;
	atomic_fetch_add(&g_stretches, 1);
	if (!atomic_load(&g_off)) {
		struct code c = one_stretch(number);
		add(&c);
	}
	if (atomic_load(&g_off))
		atomic_fetch_add(&g_stretches_lost, 1);
	errno = e;
}

#ifdef A64_SAY_TIME
/* For measuring: the blocks translated here, by whose code it is and why no file served them. The source is looked up before the engine's lock is
 * taken, on the thread that translates; the program and its linker are what is on the list before the first block is asked for. */
enum { LIST_BUSY = 5, SOURCES = 6, REASONS = 6 };
static _Atomic uint64_t g_made[SOURCES][REASONS];
static _Thread_local unsigned t_source;
void save_missing(uint64_t pc)
{
	atomic_store(&g_runs, true);
	save_stretch(pc);
	if (atomic_load(&g_cache_there) && pc >= g_cache.im.lo && pc < g_cache.im.hi) {
		t_source = FROM_CACHE;
		return;
	}
	t_source = LIST_BUSY;
	if (pthread_mutex_trylock(&g_save_lock))	/* never wait here: this would change the times it is there for */
		return;
	t_source = FROM_NOWHERE;
	for (size_t i = 0; i < g_ncodes; i++)
		if (pc >= g_codes[i].im.lo && pc < g_codes[i].im.hi)
			t_source = g_codes[i].from;
	pthread_mutex_unlock(&g_save_lock);
}

void save_made(uint64_t pc, unsigned why)
{
	(void)pc;
	if (why < REASONS)
		atomic_fetch_add_explicit(&g_made[t_source][why], 1, memory_order_relaxed);
}

size_t save_made_text(char *b, size_t size, const struct a64_saved_use *u)
{
	static const char *const source[SOURCES] = { "on no list", "shared cache", "linker", "program", "other files", "list busy" };
	static const char *const reason[REASONS] = { "other state", "no file", "page not in a file", "other start", "kept out", "not used" };
	size_t n = (size_t)snprintf(b, size, "a64run: made: process %d: files mapped %u, refused %u (first error %d); units %llu us of own time, %llu page faults; record %llu us, arm64 pages %llu us, code %llu us, rest %llu us; translated here:", (int)getpid(), atomic_load(&g_mapped), atomic_load(&g_map_refused), atomic_load(&g_map_error),
		(unsigned long long)u->own / 1000, (unsigned long long)u->faults, (unsigned long long)u->part[0] / 1000, (unsigned long long)u->part[1] / 1000, (unsigned long long)u->part[2] / 1000,
		(unsigned long long)u->part[3] / 1000);
	for (unsigned s = 0; s < SOURCES; s++)
		for (unsigned r = 0; r < REASONS; r++) {
			const uint64_t k = atomic_load(&g_made[s][r]);
			if (k && n < size)
				n += (size_t)snprintf(b + n, size - n, " %s, %s %llu;", source[s], reason[r], (unsigned long long)k);
		}
	n = n < size - 1 ? n : size - 2;
	b[n++] = '\n';
	return n;
}
#endif

/* A child of fork gets a whole list and a lock nobody holds. */
static atomic_flag g_later = ATOMIC_FLAG_INIT;	/* the thread for hints while the program runs was made, or is not wanted */
static bool g_child;		/* its blocks are its parent's, who leaves the hint for them */
void save_fork_before(void) { pthread_mutex_lock(&g_save_lock); }
void save_fork_after(bool child)
{
	if (child)
		g_save_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER, g_child = true, atomic_flag_clear(&g_later);
	else
		pthread_mutex_unlock(&g_save_lock);
#ifdef A64_SAY_TIME
	for (unsigned i = 0; child && i < SOURCES * REASONS; i++)
		atomic_store(&g_made[i / REASONS][i % REASONS], 0);
#endif
}

/* What is new of a file whose blocks go: at the end, or when its code is unmapped, as dyld does with its own file. NULL: no hint. One for each file, so that
 * a program that maps and unmaps in a loop leaves no more than one that does not; a child of fork has the list of its parent. Called with save.c's lock. */
static bool hints_on(void) { return hint_wanted() && !atomic_load(&g_off) && !atomic_load(&g_no_hints); }

static unsigned g_ndone;	/* files that a hint was left for */
static uint32_t *whats_new(const struct code *c, const struct a64_saved_list *l, size_t *n)
{
	static uint8_t done[MOST_HINTS][32];
	uint64_t bytes = 0;
	bool damaged = false;	/* a unit; c->damaged: a whole file */
	*n = 0;
	if (!hints_on() || !c->path || c->aside)
		return NULL;
	for (unsigned i = 0; i < g_ndone; i++)
		if (!memcmp(done[i], c->what, 32))
			return NULL;
	size_t first = 0;
	for (size_t end = l->n; first < end;) {	/* by address: the first in this image */
		const size_t m = first + (end - first) / 2;
		if (l->block[m].pc < c->im.lo)
			first = m + 1;
		else
			end = m;
	}
	for (; first + *n < l->n && l->block[first + *n].pc < c->im.hi; ++*n)
		bytes += l->block[first + *n].bytes;
	for (size_t i = 0; i < l->n_damaged; i++)
		damaged |= l->damaged[i] == c->im.lo;
	const bool worth = *n && (!c->files || c->damaged || damaged || bytes >= LEAST);
	if (g_check)
		say("check: saved translations: %#llx: %u files, %zu blocks not in them, %llu bytes: %s", (unsigned long long)c->im.lo, c->files, *n, (unsigned long long)bytes,
			worth ? "a hint" : "no hint");
	const uint64_t hints = (*n + STARTS - 1) / STARTS;
	if (worth && g_hints_left + hints > MOST_HINTS) {
		if (g_check)
			say("check: saved translations: CUT: no hint for %#llx with %zu blocks: a process leaves %u hints at most", (unsigned long long)c->im.lo, *n, MOST_HINTS);
		return NULL;
	}
	uint32_t *starts = worth ? malloc(*n * sizeof *starts) : NULL;
	if (!starts)
		return NULL;
	for (size_t i = 0; i < *n; i++)
		starts[i] = (uint32_t)((l->block[first + i].pc - c->im.base) / 4);
	memcpy(done[g_ndone++], c->what, 32);
	g_hints_left += hints;
	g_hint_blocks += *n;
	return starts;
}

struct left { struct left *next; struct code c; uint32_t *starts; size_t n; };
static _Thread_local struct left *t_left;

/* Code at [lo, hi) is about to go, its blocks are still there. Only when all of a file's code goes. The hint is written by save_left. */
void save_leaving(uint64_t lo, uint64_t hi)
{
	if (!hint_wanted() || worker())
		return;
	pthread_mutex_lock(&g_save_lock);
	struct a64_saved_list all = { 0 };
	bool have = false;
	for (size_t i = 0; g_on && hints_on() && i < g_ncodes; i++) {
		const struct code *c = &g_codes[i];
		size_t n = 0;
		if (lo > c->im.lo || hi < c->im.hi)
			continue;
		if (!have && !(have = a64_saved_here(lo, hi, &all)))
			break;		/* another thread keeps the engine's lock */
		uint32_t *starts = whats_new(c, &all, &n);
		struct left *l = starts ? malloc(sizeof *l) : NULL;
		if (l) {
			*l = (struct left){ t_left, *c, starts, n };
			l->c.path = strdup(c->path);
			t_left = l;
		} else
			free(starts);
	}
	free(all.block);
	free(all.damaged);
	pthread_mutex_unlock(&g_save_lock);
}

/* The same thread, when the change of memory is done and it has no lock of ours */
void save_left(void)
{
	int e = errno;
	for (struct left *l; (l = t_left); free(l)) {
		t_left = l->next;
		if (l->c.path)
			hint_write(l->c.path, l->c.slice, l->c.off, &l->c.id, l->c.what, l->c.region, g_signs, l->starts, l->n);
		free(l->c.path);
		free(l->starts);
	}
	errno = e;
}

void save_gone(uint64_t lo, uint64_t hi)
{
	if (!save_wanted())
		return;
	pthread_mutex_lock(&g_save_lock);
	forget(lo, hi);
	if (atomic_load(&g_cache_there))	/* a stretch that is not all of the cache's any more is not asked for either */
		for (uint64_t a = lo > g_cache.im.lo ? lo : g_cache.im.lo; a < hi && a < g_cache.im.hi; a = (a - g_cache.im.base) / SAVE_STRETCH * SAVE_STRETCH + SAVE_STRETCH + g_cache.im.base)
			atomic_store(&g_asked[(a - g_cache.im.base) / SAVE_STRETCH], 1);
	pthread_mutex_unlock(&g_save_lock);
}

int save_kind(int kind, uint32_t flags)
{
	enum { FORCED_LV = 0x10, HARD = 0x100, KILL = 0x200, RESTRICT = 0x800, ENFORCEMENT = 0x1000, REQUIRE_LV = 0x2000, RUNTIME = 0x10000 };	/* cs_blobs.h */
	const int k = flags & (FORCED_LV | HARD | KILL | RESTRICT | ENFORCEMENT | REQUIRE_LV | RUNTIME) ? SAVE_FIXED : SAVE_ANY;
	return k > kind ? k : kind;
}

/* Exec started a64run for the program. The kernel says what this process is: asked once, before anything is opened. No answer, or not exactly the expected
 * one, means nothing. Entitlements and the other flags do not count (user, 31 Dec): what is loaded is data for the translator, and what the kernel grants the program
 * stays as it is. Programs write hints only, never code; root's helper writes the files. KNOWN WEAKNESS: a block's checks show which code
 * it was made from, not that the translation is right. For the shared cache the helper takes the file's name from its worker unchecked (right_name), and every process of root can write there.
 * Only the two fixed folders, and without root's nothing else is looked at. */
int save_by_exec(void)
{
	uint32_t flags = 0;
	if (host_setid() || host_sign_flags(&flags))
		return SAVE_NOTHING;
	g_dir = SAVE_FOLDER;
	int d = folder();
	if (d >= 0) {
		close(d);
		hint_folder(HINT_FOLDER);
	} else {
		g_dir = NULL;
	}
	return SAVE_FIXED;
}

/* A program that never ends by itself leaves hints as well: every process does it once, SAVE_AFTER seconds after it made its
 * second thread, in a thread that then goes. Not before: XNU lets a program register its restartable ranges only while it has one thread, and libobjc stops the program
 * if that fails. What is translated later may give each file one more hint, at the end. A program that never has a second thread leaves hints only at its end. */
static void *later(void *a)
{
	struct timespec t = { SAVE_AFTER, 0 };
	while (nanosleep(&t, &t) && errno == EINTR)
		;
	const uint64_t from = host_counter();
	save_end(false);
	const uint64_t us = (host_counter() - from) * 1000000 / host_counter_hz();
	pthread_mutex_lock(&g_save_lock);
	g_ndone = 0;
	pthread_mutex_unlock(&g_save_lock);
	if (g_check)
		say("check: saved translations: hints while it runs: %llu us, waiting for the lock and holding it", (unsigned long long)us);
	return a;
}

/* Called by each thread that the program made, before it runs anything, with no lock of ours. */
void save_more_threads(void)
{
	pthread_t p;
	sigset_t all, old;
	if (!g_on || atomic_flag_test_and_set(&g_later) || !hint_there())
		return;
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);	/* the program's signals never go to this thread */
	if (!pthread_create(&p, NULL, later, NULL))
		pthread_detach(p);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
}

#if defined __APPLE__ && defined A64_MAP_TEST
static bool map_test(void)
{
	struct stat st;
	struct statfs v;	/* the sealed volume keeps its own rule: never copied instead */
	int d = folder();
	const bool yes = d >= 0 && !fstatfs(d, &v) && (strcmp(v.f_fstypename, "umhostfs") || v.f_fssubtype != UMHFS_FSSUBTYPE_A64SYS) &&
		!fstatat(d, "map-test", &st, AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode) && st.st_nlink == 1 && rights(&st);
	if (d >= 0)
		close(d);
	return yes;
}
#endif

/* The program and its linker are mapped, the engine is ready, nothing has run. A program with other rights than its user's uses nothing.
 * A worker runs no program and has given up root, which looks like set-id. */
void save_start(bool signs, int kind)
{
#ifdef __APPLE__
	if (issetugid())
		kind = SAVE_NOTHING;
#endif
	if (getuid() != geteuid() || getgid() != getegid())
		kind = SAVE_NOTHING;
	if (kind == SAVE_FIXED && !worker()) {	/* a folder that somebody named does not count, and is not looked at */
		if (g_dir && strcmp(g_dir, SAVE_FOLDER))
			kind = SAVE_NOTHING;
		hint_fixed();
	}
	g_signs = signs;
	pthread_mutex_lock(&g_save_lock);
	g_ready = true;
	g_on = save_wanted() && (worker() || kind != SAVE_NOTHING) && build_number();
#if defined __APPLE__ && defined A64_MAP_TEST
	g_map = g_on && !worker() && map_test();
#endif
	for (size_t i = 0; g_on && i < g_ncodes; i++) {
		finish_key(g_codes[i].im.key);
		attach(&g_codes[i]);
	}
	pthread_mutex_unlock(&g_save_lock);
	if (g_check && g_dir)
		say("check: saved translations: %s; folder %s", g_on ? "on" : "off", g_dir);
}

#ifdef TEST_HOLD		/* never in a real build: a thread that keeps the engine's lock for ever */
static void hold(const uint8_t *p, size_t size) { for (;;) pause(); (void)p, (void)size; }
static void *holder(void *a)
{
	static const uint8_t junk[4096];
	a64_saved_attach(&g_codes[0].im, junk, sizeof junk, hold, NULL);	/* refused, and given back under the lock */
	return a;
}
#endif

/* The program ends. Other threads may still run; they only wait when they want something translated. */
void save_end(bool figures)
{
	uint64_t t = host_counter();
	bool free_lock = true;
	if (!g_on) {
		if (g_check && save_wanted())
			say("check: saved translations: %u opens; not for this program", atomic_load(&g_opens));
		return;
	}
#ifdef TEST_HOLD
	pthread_t p;
	if (g_ncodes && !pthread_create(&p, NULL, holder, NULL))
		usleep(100000);
	t = host_counter();
#endif
	for (int i = 0; pthread_mutex_trylock(&g_save_lock); i++) {
		if (i == 1000)
			return;		/* a stopped thread has it */
		usleep(200);
	}
	struct a64_saved_list all = { 0 };
	uint64_t lo = ~0ull, hi = 0;
	for (size_t i = 0; i < g_ncodes; i++) {
		lo = g_codes[i].im.lo < lo ? g_codes[i].im.lo : lo;
		hi = g_codes[i].im.hi > hi ? g_codes[i].im.hi : hi;
	}
	const bool hints = hints_on() && g_ncodes;
	if (hints)
		free_lock = a64_saved_here(lo, hi, &all);
	for (size_t i = 0; hints && free_lock && i < g_ncodes; i++) {
		const struct code *c = &g_codes[i];
		size_t n = 0;
		uint32_t *starts = whats_new(c, &all, &n);
		if (starts)
			hint_write(c->path, c->slice, c->off, &c->id, c->what, c->region, g_signs, starts, n);
		free(starts);
	}
	free(all.block);
	free(all.damaged);
	if ((g_check || figures) && atomic_load(&g_cache_there)) {
		unsigned with = 0;
		for (size_t i = 0; i < g_ncodes; i++)
			with += g_codes[i].region && g_codes[i].files;
		say("saved translations: shared cache: %u stretches asked for, %u with files; stretches refused: %u", atomic_load(&g_stretches), with, atomic_load(&g_stretches_lost));
	}
	if (g_check)
		say("check: saved translations: %u opens%s%s", atomic_load(&g_opens), atomic_load(&g_no_hints) ? "; a hint was refused, no hint after it" : "",
			atomic_load(&g_off) ? "; one was refused, none after it" : "");
	struct a64_saved_use u;
	if (figures && (!free_lock || !a64_saved_figures(&u)))
		say("saved translations: no figures and no more hints: another thread keeps the engine's lock (%llu us)", (unsigned long long)((host_counter() - t) * 1000000 / host_counter_hz()));
	else if (figures) {
		say("saved translations: %llu files used, %llu not usable; %llu units, %llu blocks, %llu bytes taken from them in %llu us, %llu units dropped later",
			(unsigned long long)g_attached, (unsigned long long)g_refused, (unsigned long long)u.units, (unsigned long long)u.blocks, (unsigned long long)u.bytes,
			(unsigned long long)u.ns / 1000, (unsigned long long)u.dropped);
		say("saved translations: %llu of these blocks were looked up", (unsigned long long)u.asked);
		say("saved translations: files mapped: %u, mappings that the kernel refused: %u", atomic_load(&g_mapped), atomic_load(&g_map_refused));
		say("saved translations: units not used: %llu page may not run, %llu page differs, %llu damaged, %llu files without room; hints: %llu, for %llu blocks, in %llu us",
			(unsigned long long)u.no_page, (unsigned long long)u.other_page, (unsigned long long)u.bad, (unsigned long long)u.no_room, (unsigned long long)g_hints_left,
			(unsigned long long)g_hint_blocks, (unsigned long long)((host_counter() - t) * 1000000 / host_counter_hz()));
		say("saved translations: arm64 pages compared: %llu, with a sum made for it %llu, with one kept from before %llu", (unsigned long long)(u.hashed + u.known), (unsigned long long)u.hashed,
			(unsigned long long)u.known);
		say("saved translations: closed files that had been used: %llu given back, %llu with a thread that may still be in them (%llu bytes); places in the code memory used again: %llu",
			(unsigned long long)u.freed, (unsigned long long)u.waiting, (unsigned long long)u.waiting_bytes, (unsigned long long)u.again);
		say("saved translations: engine's lock held: %llu closes %llu us, longest %llu us; %llu give-backs %llu us, longest %llu us, with up to %llu links looked at in one go",
			(unsigned long long)u.closes, (unsigned long long)u.close_ns / 1000, (unsigned long long)u.close_most / 1000, (unsigned long long)u.gives, (unsigned long long)u.give_ns / 1000,
			(unsigned long long)u.give_most / 1000, (unsigned long long)u.links);
		say("saved translations: engine's lock held: %llu files opened %llu us, longest %llu us; longest for a unit's first use %llu us; more than 1 ms: %llu opened, %llu units, %llu closes, %llu give-backs",
			(unsigned long long)u.opens, (unsigned long long)u.open_ns / 1000, (unsigned long long)u.open_most / 1000, (unsigned long long)u.load_most / 1000, (unsigned long long)u.open_over,
			(unsigned long long)u.load_over, (unsigned long long)u.close_over, (unsigned long long)u.give_over);
	}
	pthread_mutex_unlock(&g_save_lock);
}

void save_exec(void)
{
	const int e = errno;
	if (!g_child && !worker() && hint_wanted())
		save_end(false);
	errno = e;
}

/* ---- for the root helper (help.c) ---- */

bool save_helper(void)
{
	int d = folder();
	if (d >= 0)
		close(d);
	return d >= 0 && build_number();
}

void save_what(uint8_t what[32], const struct code_id *id, uint64_t slice, uint64_t off) { file_key(what, id, slice, off); }

void save_name(uint8_t key[32], const uint8_t what[32], bool signs)
{
	memcpy(key, what, 32);
	finish_key_for(key, signs);
}

unsigned save_pieces(const uint8_t key[32])
{
	char name[NAME + 1];
	unsigned n = 0;
	int d = folder();
	for (; d >= 0 && n < SAVE_PIECES; n++) {
		file_name(name, key, n);
		if (faccessat(d, name, F_OK, AT_SYMLINK_NOFOLLOW))
			break;
	}
	if (d >= 0)
		close(d);
	return n;
}

bool save_put(const uint8_t key[32], unsigned pieces, bool all, const uint8_t *p, size_t size)
{
	return all ? put(key, 0, true, p, size) : pieces < SAVE_PIECES && put(key, pieces, false, p, size);
}

/* What the hint is for, if it is here. first: a block start of the hint; it tells which stretch of the cache is meant, and `what` whether that is so.
 * lo, hi: where arm64 code may be read, for the cache all of it. */
static const struct code *g_the;
bool save_find(const uint8_t what[32], bool region, uint32_t first, uint64_t *lo, uint64_t *hi)
{
	const uint64_t number = 4 * (uint64_t)first / SAVE_STRETCH;
	if (region && atomic_load(&g_cache_there) && number <= (g_cache.im.hi - 1 - g_cache.im.base) / SAVE_STRETCH) {
		struct code c = one_stretch(number);
		if (c.im.lo < c.im.hi && !memcmp(c.what, what, 32))
			add(&c);
	}
	for (size_t i = 0; i < g_ncodes; i++)
		if (g_codes[i].region == region && !memcmp(g_codes[i].what, what, 32)) {
			g_the = &g_codes[i];
			*lo = g_the->im.all_lo;
			*hi = g_the->im.all_hi;
			return true;
		}
	return false;
}

/* One of two things, never both in one worker, so that it does not need the memory for both: the pieces joined into one, if their places are all taken or
 * one is damaged; else a file with the blocks at these starts that the pieces do not have. joined: a worker before this one has done the first for
 * the same hint; then everything new is worth a file. NULL: *end says why. */
uint8_t *save_translate(const uint32_t *starts, size_t n, unsigned pieces, bool joined, size_t *size, enum save_end *end)
{
	const struct a64_saved_image *im = &g_the->im;
	struct a64_saved_made m = { 0 };
	struct a64_saved_file old[SAVE_PIECES];
	size_t k = 0;
	int d = pieces ? folder() : -1;
	for (; d >= 0 && k < pieces && k < SAVE_PIECES; k++)
		if (!(old[k].at = get(d, im->key, (unsigned)k, &old[k].size, NULL)))
			old[k].size = 0;	/* damaged */
	if (d >= 0)
		close(d);
	const bool must = k == SAVE_PIECES;
	uint8_t *file = k ? a64_saved_join(im, old, k, must, size, &m) : NULL;
	if (file || must || m.damaged) {
		*end = file ? SAVE_JOINED : m.too_large ? SAVE_TOO_LARGE : SAVE_NO_JOIN;
		if (g_check)
			say("check: helper: %s: %zu files%s, %s: %llu units, mapped at %#llx", g_path, k, m.damaged ? ", one is damaged" : "", file ? "joined into one" : "can not be joined",
				(unsigned long long)m.units, (unsigned long long)im->lo);
		return file;
	}
	struct a64_cpu *cpu = a64_cpu_new();
	for (size_t i = 0; cpu && i < n; i++) {
		uint64_t pc = im->base + 4 * (uint64_t)starts[i];
		if (pc >= im->lo && pc < im->hi)
			a64_translate(cpu, pc);
	}
	file = cpu ? a64_saved_make(im, old, k, joined ? 1 : LEAST, size, &m) : NULL;
	*end = file ? SAVE_NEW : m.too_large ? SAVE_TOO_LARGE : SAVE_NOTHING_NEW;
	if (cpu && g_check)
		say("check: helper: %s: %zu starts, %zu files, %llu blocks not in them, %llu of them kept out (%s), %llu units, %s, mapped at %#llx", g_path, n, k, (unsigned long long)m.blocks,
			(unsigned long long)m.kept_out, m.why, (unsigned long long)m.units, file ? "a further file" : "nothing written", (unsigned long long)im->lo);
	return file;
}
