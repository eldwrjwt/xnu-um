/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * The root helper for saved translations (AOT.md section 10), step 1. Programs leave hints: which file, where blocks start. Here:
 *   hint_write  in every program at its end, and when a file's code is unmapped: one hint for each of its files that has enough blocks which root's folder does not have;
 *   keeper      a64run -F, root, started by launchd: takes hints, opens the files, writes what a worker gives it;
 *   worker      a child of the keeper without its rights: checks and maps one file as for a program, translates, never runs any of it.
 * A hint is data from anybody. A wrong start gives a right translation of bytes nobody jumps to; everything else that is wrong with it: ignored.
 * Known limit: owner and mode keep other users out of the folder, not other processes of root. */
#ifdef __linux__
#define _GNU_SOURCE	/* O_PATH */
#endif
#include "run.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef ROOT
#define ROOT 0u
#endif
#ifndef WORKER		/* a user and group of its own; the same as ROOT only in tests that are not root */
#define WORKER 451u
#endif
#ifdef __APPLE__
#define ENTER O_SEARCH		/* others may put things into the folder for hints, but not read it */
#else
#define ENTER O_PATH
#endif
#define MOST (sizeof(struct hint) + 1024 + 4 * (size_t)STARTS)	/* bytes of a hint */
#ifndef MOST_FILE		/* less only in a test */
#define MOST_FILE (64u << 20)		/* bytes of a file of translations: 32 MiB of code and its tables */
#endif
#define HALF ".new"			/* the end of the name of a hint that is being written */
#define HALF_LONG 60			/* seconds: older than that, its program is gone */
#define MOST_HINTED ((size_t)256 << 20)	/* bytes of hints that are in memory at once */
#ifndef MOST_TIME		/* less only in a test */
#define MOST_TIME 120
#endif				/* seconds of processor time for one hint; four times as long on the clock */

struct hint {
	char magic[8];
	uint32_t version, count;	/* count: block starts behind the path, (address - base) / 4 */
	uint32_t path_size;	/* with its zeros at the end, a multiple of 4 */
	uint32_t signs, region;		/* 0 or 1: pointer signing on; the shared cache, which the program at path uses */
	uint64_t slice, off;		/* of the file: its arm64 half, the code that was mapped */
	uint32_t sig, sig_size;		/* where the file's signature lies, from slice on */
	uint8_t what[32];		/* code hash, slice and offset, or the shared cache's header: as one hash */
};
static const char MAGIC[8] = "A64HINT";
static const char *g_hints;		/* the folder */
static struct hint *g_work;		/* in a worker: what it is for */
static unsigned g_pieces;		/* the files that its image has */
static bool g_joined;			/* they are what the worker before this one made */
static int g_file = -1, g_answer = -1;	/* and its two descriptors */

void hint_folder(const char *dir) { g_hints = dir; }
bool hint_wanted(void) { return g_hints != NULL; }
bool hint_there(void) { return g_hints && !access(g_hints, F_OK); }	/* else nobody collects them: the usual case once the files are made */
void hint_fixed(void)
{
	if (g_hints && strcmp(g_hints, HINT_FOLDER))
		g_hints = NULL;
}

/* ---- in the program ---- */

static void one_hint(const char *path, uint64_t slice, uint64_t off, const struct code_id *id, const uint8_t what[32], bool region, bool signs, const uint32_t *starts, size_t n)
{
	struct hint h = { .version = 1, .signs = signs, .slice = slice, .off = off, .region = region, .sig = id->at, .sig_size = id->size };
	struct stat st;
	char name[40], temp[48];
	uint64_t r[2];
	size_t len = (strlen(path) + 4) & ~(size_t)3;
	if (!n || path[0] != '/' || len > 1024)
		return;
	size_t size = sizeof h + len + 4 * n;
	if (!save_fits(size))
		return;
	char *b = calloc(1, size);
	int d = save_open(AT_FDCWD, g_hints, ENTER | O_DIRECTORY | O_NOFOLLOW, true);
	if (b && d >= 0 && !fstat(d, &st) && st.st_uid == ROOT) {
		memcpy(h.magic, MAGIC, 8);
		memcpy(h.what, what, 32);
		h.count = (uint32_t)n;
		h.path_size = (uint32_t)len;
		memcpy(b, &h, sizeof h);
		strcpy(b + sizeof h, path);
		memcpy(b + sizeof h + len, starts, 4 * n);
		host_random(r, sizeof r);
		snprintf(name, sizeof name, "%016llx%016llx", (unsigned long long)r[0], (unsigned long long)r[1]);
		snprintf(temp, sizeof temp, "%s" HALF, name);	/* the keeper leaves it alone until it is whole */
		int f = save_open(d, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, true);
		if (f >= 0) {
			const bool whole = write(f, b, size) == (ssize_t)size;
			close(f);
			if (!whole || renameat(d, temp, d, name))
				unlinkat(d, temp, 0);
		}
	}
	if (d >= 0)
		close(d);
	free(b);
}

void hint_write(const char *path, uint64_t slice, uint64_t off, const struct code_id *id, const uint8_t what[32], bool region, bool signs, const uint32_t *starts, size_t n)
{
	for (size_t at = 0; at < n; at += STARTS)
		one_hint(path, slice, off, id, what, region, signs, starts + at, n - at < STARTS ? n - at : STARTS);
}

/* ---- the keeper ---- */

/* NULL: not a hint. Only its form is looked at. */
static struct hint *take(int d, const char *name)
{
	struct stat st;
	struct hint *h = NULL;
	int f = openat(d, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (f >= 0 && !fstat(f, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 && st.st_size > (off_t)sizeof *h && st.st_size <= (off_t)MOST) {
		size_t size = (size_t)st.st_size;
		h = malloc(size);
		if (h && (pread(f, h, size, 0) != (ssize_t)size || memcmp(h->magic, MAGIC, 8) || h->version != 1 || h->signs > 1 || h->region > 1 || !h->count || h->count > STARTS
				|| h->path_size < 4 || h->path_size > 1024 || (h->path_size & 3) || size != sizeof *h + h->path_size + 4 * (size_t)h->count
				|| ((char *)(h + 1))[0] != '/' || ((char *)(h + 1))[h->path_size - 1])) {
			free(h);
			h = NULL;
		}
	}
	if (f >= 0)
		close(f);
	for (const char *p = h ? (char *)(h + 1) : ""; *p; p++)
		if ((unsigned char)*p < 32 || *p == 127) {	/* the path is printed */
			free(h);
			h = NULL;
			break;
		}
	if (unlinkat(d, name, 0))
		unlinkat(d, name, AT_REMOVEDIR);
	return h;
}

/* Once, before the first hint: the worker's number belongs to nobody else, and the keeper has no groups but that one, so that a file opened with the
 * worker's rights is not reached through one of root's groups. */
static void own_number(void)
{
	static char b[16384];
	struct passwd pw, *u = NULL;
	struct group gr, *g = NULL;
	gid_t only = WORKER;
	if (WORKER == ROOT)
		return;
	if (getpwuid_r(WORKER, &pw, b, sizeof b, &u) || u || getgrgid_r(WORKER, &gr, b, sizeof b, &g) || g)
		quit("helper: the number %u is in use, or nobody can tell", WORKER);
	if (setgroups(1, &only) || setegid(0))
		quit("helper: cannot give up root's groups: %s", strerror(errno));
}

/* The program's file, opened with the worker's rights: what not everybody can reach is not translated for everybody. Only root's own files: the
 * name of the result comes from the hint, so nobody else may choose what the worker reads. */
static int open_file(const char *path)
{
	struct stat st;
	if (WORKER != ROOT && (setegid(WORKER) || seteuid(WORKER)))
		quit("helper: cannot take the worker's user number: %s", strerror(errno));
	int f = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (WORKER != ROOT && (seteuid(ROOT) || setegid(0)))
		quit("helper: cannot take back root: %s", strerror(errno));
	if (f >= 0 && (fstat(f, &st) || !S_ISREG(st.st_mode) || st.st_uid != ROOT || (st.st_mode & 022) || !(st.st_mode & 004))) {
		close(f);
		f = -1;
	}
	return f;
}

/* Is the file at f the one that the hint, and with it the result, is named after? The kernel says what it holds for this descriptor; the worker is
 * not asked. For the shared cache only the worker can tell: known limit of step 1. */
static bool right_name(int f, const struct hint *h)
{
	struct code_id id = { .type = -1 };
	uint64_t end = 0;
	uint8_t what[32];
	if (h->region)
		return true;
	if (host_register_code(f, h->slice, h->sig, h->sig_size, &end, &id) || id.type < 0)
		return false;
	save_what(what, &id, h->slice, h->off);
	return !memcmp(what, h->what, 32);
}

/* In the child, before it looks at the hint: root is given up for good. */
static void become_worker(void)
{
	const struct rlimit time = { MOST_TIME, MOST_TIME }, none = { 0, 0 };
	if (WORKER != ROOT) {
		gid_t g = WORKER;
		if (setgroups(1, &g) || setgid(WORKER) || setuid(WORKER) || getuid() != WORKER || geteuid() != WORKER || getgid() != WORKER || getegid() != WORKER
				|| !setuid(ROOT) || !seteuid(ROOT) || !setgid(0) || !setegid(0))
			_exit(1);
		gid_t l[64];
		int n = getgroups(64, l);
		for (int i = 0; i < n; i++)
			if (l[i] != WORKER)
				_exit(1);
		if (n < 0)
			_exit(1);
		if (g_check)
			say("check: helper: worker is user %u, group %u, %d groups, all its own; root refused", getuid(), getgid(), n);
	}
	setrlimit(RLIMIT_CPU, &time);
	setrlimit(RLIMIT_FSIZE, &none);
	setrlimit(RLIMIT_CORE, &none);
	setsid();
	signal(SIGXFSZ, SIG_IGN);	/* a message into a file: lost, not the end */
}

enum { NOTHING_NEW = 0, WRONG = 1, TOO_LARGE = 3, NO_JOIN = 4, JOIN_TOO_LARGE = 5 };	/* how a worker ends */

/* All that the worker sends, if it ends well. NULL: why says it, and is empty if there was nothing new to write. */
static uint8_t *listen_to(int from, pid_t child, size_t *size, char *why, size_t room)
{
	uint8_t *b = malloc(MOST_FILE);
	size_t n = 0;
	bool ok = b != NULL;
	int status = 0;
	const uint64_t until = host_counter() + 4 * MOST_TIME * (uint64_t)host_counter_hz();
	while (ok) {
		struct pollfd p = { from, POLLIN, 0 };
		ssize_t k = -1;
		if (host_counter() > until)
			ok = false;
		else if (n == MOST_FILE) {
			ok = false;
			snprintf(why, room, "the file would have more than %u bytes", MOST_FILE);
		}
		else if (poll(&p, 1, 1000) > 0) {
			k = read(from, b + n, MOST_FILE - n);
			if (k > 0)
				n += (size_t)k;
			else if (k == 0)
				break;
			else if (errno != EINTR)
				ok = false;
		}
	}
	close(from);
	for (siginfo_t s; ok; poll(NULL, 0, 2)) {	/* it may have closed the pipe and gone on: the same end of time */
		memset(&s, 0, sizeof s);
		if (!waitid(P_PID, (id_t)child, &s, WEXITED | WNOHANG | WNOWAIT) && s.si_pid == child)
			break;
		ok = host_counter() <= until;
	}
	if (!ok)
		kill(child, SIGKILL);
	siginfo_t s;
	while (waitid(P_PID, (id_t)child, &s, WEXITED | WNOWAIT) && errno == EINTR)
		;
	kill(-child, SIGKILL);		/* whatever it left behind in its session; before its number can be given to another */
	while (waitpid(child, &status, 0) < 0 && errno == EINTR)
		;
	if (!ok || !WIFEXITED(status) || WEXITSTATUS(status) || !n) {
		if (*why)
			;
		else if (!b)
			snprintf(why, room, "out of memory");
		else if (!ok)
			snprintf(why, room, "%s", host_counter() > until ? "the worker took too long" : "the worker could not be read");
		else if (WIFSIGNALED(status))
			snprintf(why, room, "the worker ended by signal %d after %zu bytes%s", WTERMSIG(status), n, WTERMSIG(status) == SIGXCPU ? " (its CPU time was used up)" : "");
		else if (WEXITSTATUS(status) == TOO_LARGE)
			snprintf(why, room, "the file would have more than 32 MiB of code");
		else if (WEXITSTATUS(status) == NO_JOIN || WEXITSTATUS(status) == JOIN_TOO_LARGE)
			snprintf(why, room, "its files can not be joined into one%s: from now on nothing is added to them", WEXITSTATUS(status) == NO_JOIN ? "" : ", it would have more than 32 MiB of code");
		else if (WEXITSTATUS(status))
			snprintf(why, room, "the worker ended with %d after %zu bytes", WEXITSTATUS(status), n);
		free(b);
		return NULL;
	}
	*size = n;
	return b;
}

struct entry { char name[256]; uid_t uid; uint32_t turn; };
static int by_turn(const void *a, const void *b)
{
	const struct entry *x = a, *y = b;
	return x->turn != y->turn ? (x->turn < y->turn ? -1 : 1) : strcmp(x->name, y->name);
}

/* Up to 1024 names, the users in turn. */
static size_t list(int d, struct entry *e)
{
	struct stat st;
	size_t n = 0;
	int f = openat(d, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	DIR *l = f < 0 ? NULL : fdopendir(f);
	if (!l)
		return 0;
	for (struct dirent *x; n < 1024 && (x = readdir(l));) {
		if (!strcmp(x->d_name, ".") || !strcmp(x->d_name, "..") || strlen(x->d_name) > 255 || fstatat(d, x->d_name, &st, AT_SYMLINK_NOFOLLOW))
			continue;
		if (S_ISDIR(st.st_mode)) {	/* never a hint; one that is not empty must not take a place here */
			unlinkat(d, x->d_name, AT_REMOVEDIR);
			continue;
		}
		const size_t len = strlen(x->d_name);
		if (len > sizeof HALF - 1 && !strcmp(x->d_name + len - (sizeof HALF - 1), HALF) && st.st_mtime <= time(NULL) && st.st_mtime + HALF_LONG > time(NULL))	/* a time in the future is no young file */
			continue;
		strcpy(e[n].name, x->d_name);
		e[n].uid = st.st_uid;
		e[n].turn = 0;
		n++;
	}
	closedir(l);
	qsort(e, n, sizeof *e, by_turn);		/* by name: the order in the folder does not count */
	for (size_t i = 0; i < n; i++)
		for (size_t j = 0; j < i; j++)
			e[i].turn += e[j].uid == e[i].uid;
	qsort(e, n, sizeof *e, by_turn);
	return n;
}

static const char *which(const struct hint *h)		/* for messages */
{
	static char b[80] = "";
	if (h->region)
		snprintf(b, sizeof b, " (shared cache, the %u MiB from +%#llx on)", SAVE_STRETCH >> 20, (unsigned long long)*(const uint32_t *)((const char *)(h + 1) + h->path_size) * 4 / SAVE_STRETCH * SAVE_STRETCH);
	return h->region ? b : "";
}

/* One worker for this hint; `joined`: it had one before that only joined the image's files. AGAIN: that is what this one did, so the hint itself is still to be
 * served. IN_WORKER: the caller is the worker. d: the folder of hints, f: the program's file. */
enum served { JUST_DONE, AGAIN, IN_WORKER };
static enum served serve(int d, int f, struct hint *h, bool joined, size_t *made, size_t *dropped)
{
	uint8_t key[32], *b = NULL;
	size_t size = 0;
	int p[2];
	bool again = false;
	char why[160] = "";
	if (pipe(p)) {
		say("helper: DROPPED: a hint with %u block starts: no pipe: %s", h->count, strerror(errno));
		++*dropped;
		return JUST_DONE;
	}
	save_name(key, h->what, h->signs);
	const unsigned pieces = save_pieces(key);
	fflush(NULL);
	pid_t c = fork();
	if (!c) {
		close(p[0]);
		close(d);
		become_worker();
		g_work = h;
		g_pieces = pieces;
		g_joined = joined;
		g_file = f;
		g_answer = p[1];
		fcntl(g_answer, F_SETFD, FD_CLOEXEC);
		g_path = strdup((char *)(h + 1));
		g_region = h->region;
		g_exact = h->signs;
		return IN_WORKER;
	}
	close(p[1]);
	if (c < 0)
		snprintf(why, sizeof why, "no worker: %s", strerror(errno));
	b = c > 0 ? listen_to(p[0], c, &size, why, sizeof why) : (close(p[0]), NULL);
	if (b && (size <= 1 || b[0] > 1))	/* the first byte: does it replace all pieces */
		snprintf(why, sizeof why, "the worker's answer is not one");
	else if (b && !right_name(f, h))
		snprintf(why, sizeof why, "the file is not the one that the hint names");
	else if (b && !save_put(key, pieces, b[0], b + 1, size - 1))
		snprintf(why, sizeof why, "%zu bytes could not be written as piece %u", size - 1, b[0] ? 0 : pieces);
	else if (b && b[0] && joined)
		snprintf(why, sizeof why, "its files had to be joined twice");
	else if (b) {
		++*made;
		again = b[0];
	}
	*dropped += *why != 0;
	for (char *c = *why ? (char *)(h + 1) : NULL; c && *c; c++)	/* anybody may have named it: no line ends or other signs in our output */
		if (*c < 0x20 || *c > 0x7e)
			*c = '?';
	if (*why)	/* never without a word: a program would translate the same code at every start */
		say("helper: DROPPED: the hint for %s%s with %u block starts: %s", (char *)(h + 1), which(h), h->count, why);
	free(b);
	return again ? AGAIN : JUST_DONE;
}

/* Hints for the same code, from many programs: they are joined first, so that each start is translated once. The order is that of their names, not of who wrote them. */
static int by_what(const void *a, const void *b)
{
	const struct hint *x = *(struct hint *const *)a, *y = *(struct hint *const *)b;
	const int c = memcmp(x->what, y->what, sizeof x->what);
	return c ? c : x->signs != y->signs ? (x->signs < y->signs ? -1 : 1) : x->region != y->region ? (x->region < y->region ? -1 : 1) :
		x->slice != y->slice ? (x->slice < y->slice ? -1 : 1) : x->off != y->off ? (x->off < y->off ? -1 : 1) :
		x->sig != y->sig ? (x->sig < y->sig ? -1 : 1) : x->sig_size != y->sig_size ? (x->sig_size < y->sig_size ? -1 : 1) : 0;
}

static int by_start(const void *a, const void *b)
{
	const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return (x > y) - (x < y);
}

static uint32_t *all_starts(struct hint **h, size_t n, size_t *starts)	/* each once, by address */
{
	size_t all = 0, k = 0;
	for (size_t i = 0; i < n; i++)
		all += h[i]->count;
	uint32_t *s = malloc(all * sizeof *s);
	if (!s)
		quit("out of memory");
	for (size_t i = 0; i < n; k += h[i++]->count)
		memcpy(s + k, (const char *)(h[i] + 1) + h[i]->path_size, 4 * (size_t)h[i]->count);
	qsort(s, all, sizeof *s, by_start);
	for (size_t i = k = 0; i < all; i++)
		if (!i || s[i] != s[i - 1])
			s[k++] = s[i];
	*starts = k;
	return s;
}

static struct hint *part(const struct hint *of, const uint32_t *s, size_t n)
{
	struct hint *h = malloc(sizeof *h + of->path_size + 4 * n);
	if (!h)
		quit("out of memory");
	memcpy(h, of, sizeof *h + of->path_size);
	h->count = (uint32_t)n;
	memcpy((char *)(h + 1) + h->path_size, s, 4 * n);
	return h;
}

/* Ends when no hint is left. Returns only in a worker. */
void keeper(void)
{
	static struct entry e[1024];
	struct stat st;
	size_t n, done = 0, made = 0, dropped = 0, ignored = 0;
	if (geteuid() != ROOT || getuid() != ROOT)
		quit("helper: not started by root");
	umask(022);
	if (!save_helper() || !g_hints)
		return (void)(say("helper: off: no folder"), exit(0));
	int d = open(g_hints, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (d < 0)
		exit(0);		/* off */
	if (fstat(d, &st) || st.st_uid != ROOT || ((st.st_mode & 022) && !(st.st_mode & 01000)))
		quit("helper: the folder for hints has the wrong owner or mode");
	own_number();
	while ((n = list(d, e))) {
		struct hint **all = NULL;
		size_t have = 0, bytes = 0, before = done;
		const size_t from = done;
		do {		/* all that are there, as far as the memory for them goes */
			before = done;
			for (size_t i = 0; i < n && bytes < MOST_HINTED; i++) {
				struct hint *h = take(d, e[i].name);
				done += faccessat(d, e[i].name, F_OK, AT_SYMLINK_NOFOLLOW) != 0;
				if (!h) {
					ignored++;
					continue;
				}
				if (!(have & 255) && !(all = realloc(all, (have + 256) * sizeof *all)))
					quit("out of memory");
				all[have++] = h;
				bytes += sizeof *h + h->path_size + 4 * (size_t)h->count;
			}
		} while (done != before && bytes < MOST_HINTED && (n = list(d, e)));
		if (!have)	/* only things that can not be removed */
			break;
		qsort(all, have, sizeof *all, by_what);
		for (size_t i = 0, end; i < have; i = end) {
			size_t starts, at = 0;
			int f = -1;
			const struct hint *first = NULL;	/* any of them whose file is there: a program that uses the shared cache, or the file itself */
			for (end = i; end < have && !by_what(&all[i], &all[end]); end++)
				if (f < 0 && (f = open_file((char *)(all[end] + 1))) >= 0)
					first = all[end];
			if (f < 0) {
				ignored += end - i;
				continue;
			}
			uint32_t *s = all_starts(all + i, end - i, &starts);
			for (; at < starts; at += STARTS) {
				struct hint *h = part(first, s + at, starts - at < STARTS ? starts - at : STARTS);
				enum served r = serve(d, f, h, false, &made, &dropped);
				if (r == AGAIN)
					r = serve(d, f, h, true, &made, &dropped);
				if (r == IN_WORKER)
					return;
				free(h);
			}
			free(s);
			close(f);
		}
		for (size_t i = 0; i < have; i++)
			free(all[i]);
		free(all);
		if (done == from)	/* none of them can be removed */
			break;
	}
	say("helper: %zu hints taken, %zu files written, %zu dropped, %zu ignored (not a hint, or for no file of root's that all can read)", done, made, dropped, ignored);
	exit(0);
}

/* ---- the worker ---- */

bool worker(void) { return g_work != NULL; }
bool worker_signs(void) { return g_work->signs; }

/* Before the engine starts: the file's checks, and its code in memory. Ends the process when something is not as the hint says. */
void worker_map(void)
{
	macho_code(g_file, g_path, g_work->slice, g_work->off);
}

/* Each 4 KiB page of arm64 code is read once, after the kernel's check; block and comparison sum both come from this copy. So a file that changes
 * meanwhile can not give code of one version with the sum of another. */
static uint64_t g_lo, g_hi;
static uint8_t **g_copies;
bool worker_read(uint64_t a, void *to, size_t n)
{
	while (n) {
		const size_t in = a & 4095, k = n < 4096 - in ? n : 4096 - in;
		if (a < g_lo || a >= g_hi)
			return false;
		uint8_t **c = &g_copies[(a >> 12) - (g_lo >> 12)];
		if (!*c) {
			uint8_t *b = mem_page_ok(a & ~4095ull) ? malloc(4096) : NULL;
			if (!b || !a64_copy_in(b, a & ~4095ull, 4096)) {
				free(b);
				return false;
			}
			*c = b;
		}
		memcpy(to, *c + in, k);
		to = (char *)to + k;
		a += k;
		n -= k;
	}
	return true;
}

_Noreturn void worker_run(void)
{
	if (g_work->region && (!region_in() || region_list()))
		quit("helper: the shared cache is not there");
	const uint32_t *starts = (const uint32_t *)((const char *)(g_work + 1) + g_work->path_size);
	if (!save_find(g_work->what, g_work->region, starts[0], &g_lo, &g_hi))
		quit("helper: %s is not what the hint names", g_path);
	g_copies = calloc((g_hi >> 12) - (g_lo >> 12) + 1, sizeof *g_copies);
	if (!g_copies)
		quit("out of memory");
	size_t size = 0, at = 0;
	enum save_end end;
	uint8_t *b = save_translate(starts, g_work->count, g_pieces, g_joined, &size, &end);
	if (!b && end != SAVE_NOTHING_NEW)
		_exit(end == SAVE_NO_JOIN ? NO_JOIN : g_pieces == SAVE_PIECES ? JOIN_TOO_LARGE : TOO_LARGE);
#ifdef TEST_SLEEP		/* never in a real build: a worker that closes the pipe and stays */
	if (write(g_answer, "x", 1) == 1 && !close(g_answer))
		for (;;)
			pause();
#endif
	const uint8_t first = end == SAVE_JOINED;
	if (b && write(g_answer, &first, 1) != 1)
		_exit(1);
	while (b && at < size) {
		ssize_t n = write(g_answer, b + at, size - at);
		if (n > 0)
			at += (size_t)n;
		else if (errno != EINTR)
			_exit(1);
	}
	struct rusage u;
	if (g_check && !getrusage(RUSAGE_SELF, &u))	/* KiB on Linux, bytes on macOS */
		say("check: helper: this worker: most memory at once %ld, %ld ms of processor time", u.ru_maxrss, (long)((u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1000));
	_exit(NOTHING_NEW);	/* if nothing was sent */
}
