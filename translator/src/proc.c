/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * Starting another program: execve and posix_spawn. A file with arm64 code is started as "a64run -p FILE arguments", everything else
 * goes to the kernel as it is. Whether a file may be started is always the kernel's answer; what the new program may do is looked at
 * again by the new a64run (rights_missing), so there is one place for the refusals. */
#define _GNU_SOURCE
#include "run.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { E_2BIG = 7, E_NAMETOOLONG = 63, CPU_ARM64 = 0x0100000c, CPU_X86_64 = 0x01000007, SCRIPT = 512 };
#define HIDE "A64RUN_"			/* put before DYLD_ names on the way: they are for the program, not for a64run's own dyld */
#define PRIVATE "DYLD_SHARED_REGION="	/* a64run sets it itself for every arm64 program */

static char g_self[1024];
static char **g_opts;
static int g_nopts;

void proc_setup(int nopts, char **opts)
{
	g_opts = calloc((size_t)nopts + 1, sizeof *g_opts);	/* copies: they lie on the main thread's stack */
	for (int i = 0; g_opts && i < nopts; i++)
		if (!(g_opts[i] = strdup(opts[i])))
			quit("out of memory");
	if (!g_opts)
		quit("out of memory");
	g_nopts = nopts;
	if (!host_own_path(g_self))
		g_self[0] = 0;
}

/* -C: a64run's own file is outside the new root folder, and another file may have its name there. look() then stops by name. */
void proc_no_self(void) { g_self[0] = 0; }

/* Everything one call allocates, freed together when the kernel says no. */
struct job { struct block { struct block *next; } *all; };
struct list { uint64_t *v; size_t n, cap; };

static void *take(struct job *j, size_t n)
{
	struct block *b = malloc(sizeof(struct block *) * 2 + n);
	if (!b)
		quit("out of memory");
	b->next = j->all;
	j->all = b;
	return (char *)b + sizeof(struct block *) * 2;
}

static void give_back(struct job *j)
{
	while (j->all) {
		struct block *b = j->all;
		j->all = b->next;
		free(b);
	}
}

static void add(struct job *j, struct list *l, uint64_t v)
{
	if (l->n == l->cap) {
		uint64_t *old = l->v;
		l->cap = l->cap ? l->cap * 2 : 64;
		l->v = take(j, l->cap * sizeof *l->v);
		if (l->n)
			memcpy(l->v, old, l->n * sizeof *l->v);
	}
	l->v[l->n++] = v;
}

/* A string of the program, at most n bytes with its end. 0 or an error. */
static int text(char *to, uint64_t from, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (!a64_copy_in(to + i, from + i, 1))
			return G_EFAULT;
		if (!to[i])
			return 0;
	}
	return E_NAMETOOLONG;
}

static bool begins(uint64_t s, const char *with)
{
	char c;
	for (; *with; with++, s++)
		if (!a64_copy_in(&c, s, 1) || c != *with)
			return false;
	return true;
}

struct target {
	bool arm;
	const char *file;		/* the arm64 file */
	char path[1024];		/* as the program named it */
	char line[SCRIPT + 1];		/* a script's first line, cut into words */
	char *word[SCRIPT / 2 + 1];
	int words;
};

static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* "#!" as exec_shell_imgact reads it: 512 bytes, one line ending in \n or #, the words between blanks. */
static bool script_line(struct target *t, const unsigned char *b)
{
	int i = 2, end;
	while (i < SCRIPT && (b[i] == ' ' || b[i] == '\t'))
		i++;
	for (end = i; end < SCRIPT && b[end] != '\n' && b[end] != '#'; end++)
		;
	if (end == SCRIPT || end == i)
		return false;
	memcpy(t->line, b + i, (size_t)(end - i));
	t->line[end - i] = 0;
	for (char *s = t->line; *s;) {
		while (*s == ' ' || *s == '\t')
			*s++ = 0;
		if (*s)
			t->word[t->words++] = s;
		while (*s && *s != ' ' && *s != '\t')
			s++;
	}
	return t->words > 0;
}

/* Is it a64run's? prefs: posix_spawn's list of processor types, 0 = none. All other files, and all errors, are the kernel's. */
static int look(struct target *t, const char *path, const int32_t prefs[4])
{
	unsigned char b[4096] = { 0 };
	struct stat st;
	if (g_started)		/* then exec starts a64run for the next one too, or refuses it */
		return 0;
	if (stat(path, &st) || !S_ISREG(st.st_mode) || !(st.st_mode & 0111) || faccessat(AT_FDCWD, path, X_OK, AT_EACCESS))
		return 0;
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		if (errno == EMFILE || errno == ENFILE || errno == EINTR)
			return errno == EINTR ? G_EINTR : errno;
		say("%s: may be started but not read; left to the kernel, which starts only its x86_64 code", path);
		return 0;
	}
	ssize_t n = pread(fd, b, sizeof b, 0);
	int q = host_quarantined(fd);
	close(fd);
	if (n < 8)
		return 0;
	if (b[0] == '#' && b[1] == '!') {
		if (t->words || !script_line(t, b))
			return 0;	/* a script does not run a script (kern_exec.c, IMGPF_INTERPRET) */
		int e = look(t, t->word[0], prefs);
		if (e || !t->arm || !q)
			return e;	/* with a native interpreter the kernel sees the script itself */
		say("%s: %s, so it is not started", path, q > 0 ? "this script is marked as downloaded (com.apple.quarantine)" : "the kernel does not say whether this script is marked as downloaded");
		return G_EPERM;
	}
	bool arm = false, x86 = false;
	if (be32(b) == 0xcafebabe) {
		uint32_t k = be32(b + 4);
		for (uint32_t i = 0; i < k && i < 32; i++) {
			arm |= be32(b + 8 + 20 * i) == CPU_ARM64;
			x86 |= be32(b + 8 + 20 * i) == CPU_X86_64;
		}
	} else if (be32(b) == 0xcffaedfe) {
		uint32_t cpu;
		memcpy(&cpu, b + 4, 4);
		arm = cpu == CPU_ARM64;
		x86 = cpu == CPU_X86_64;
	}
	if (prefs && prefs[0]) {	/* the first that is there; 0 ends the list, -1 is "any" */
		int i = 0;
		while (i < 4 && prefs[i] && prefs[i] != -1 && !(prefs[i] == CPU_ARM64 && arm) && !(prefs[i] == CPU_X86_64 && x86))
			i++;
		if (i == 4 || !prefs[i] || prefs[i] == CPU_X86_64)
			arm = false;
	}
	if (arm) {
		if (!g_self[0])
			quit("%s: my own file is not known, so no arm64 program can be started", path);
		t->arm = true;
		t->file = path;
	}
	return 0;
}

/* The new program's arguments and environment. */
static int words(struct job *j, struct target *t, uint64_t argv, uint64_t envp, uint64_t *to_argv, uint64_t *to_envp)
{
	struct list a = { 0 }, e = { 0 };
	uint64_t p;
	if (t->arm) {
		add(j, &a, (uint64_t)"a64run");
		for (int i = 0; i < g_nopts; i++)
			add(j, &a, (uint64_t)g_opts[i]);
		add(j, &a, (uint64_t)"-p");
		add(j, &a, (uint64_t)t->file);
		for (int i = 0; i < t->words; i++)
			add(j, &a, (uint64_t)t->word[i]);
		if (t->words)
			add(j, &a, (uint64_t)t->path);	/* in the place of argv[0] */
		for (uint64_t i = 0; argv; i++) {
			if (!a64_copy_in(&p, argv + 8 * i, 8))
				return G_EFAULT;
			if (!p)
				break;
			if (i > 1 << 20)
				return E_2BIG;
			if (i || !t->words)
				add(j, &a, p);
		}
		add(j, &a, 0);
		*to_argv = (uint64_t)a.v;
	}
	if (!envp)
		return 0;
	for (uint64_t i = 0;; i++) {
		if (!a64_copy_in(&p, envp + 8 * i, 8))
			return G_EFAULT;
		if (!p)
			break;
		if (i > 1 << 20)
			return E_2BIG;
		if (t->arm ? begins(p, PRIVATE) : begins(p, PRIVATE "private"))
			continue;
		if (t->arm && begins(p, "DYLD_")) {
			size_t n = 0, h = strlen(HIDE);
			for (char c = 1; c; n++)
				if (n > 1 << 20)
					return E_2BIG;
				else if (!a64_copy_in(&c, p + n, 1))
					return G_EFAULT;
			char *s = take(j, h + n);
			memcpy(s, HIDE, h);
			if (!a64_copy_in(s + h, p, n))
				return G_EFAULT;
			s[h + n - 1] = 0;
			p = (uint64_t)s;
		}
		add(j, &e, p);
	}
	add(j, &e, 0);
	*to_envp = (uint64_t)e.v;
	return 0;
}

const char *proc_env(const char *s, bool no_dyld_names)
{
	if (!strncmp(s, HIDE "DYLD_", sizeof HIDE + 4))
		s += sizeof HIDE - 1;
	return no_dyld_names && !strncmp(s, "DYLD_", 5) ? NULL : s;
}

/* AMFI's answer to dyld is about a64run, which is unsigned and may use all DYLD_ variables. A program that stock would keep them from must
 * not get them here: a platform program, or one marked CS_RESTRICT, CS_REQUIRE_LV or CS_RUNTIME (cs_blobs.h). */
bool dyld_names_off(uint32_t flags, uint32_t platform)
{
	return platform || (flags & (0x800 | 0x2000 | 0x10000));
}

int proc_exec(const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending)
{
	struct target t = { 0 };
	struct job j = { 0 };
	uint64_t b[8];
	int e = text(t.path, a[0], sizeof t.path);
	if (!e)
		e = look(&t, t.path, NULL);
	memcpy(b, a, sizeof b);
	if (!e)
		e = words(&j, &t, a[1], a[2], &b[1], &b[2]);
	if (!e) {
		b[0] = (uint64_t)(t.arm ? g_self : t.path);
		save_exec();
		e = host_call(59, b, r, pending);
	}
	give_back(&j);
	return e;
}

/* posix_spawn(pid, path, description, argv, envp). The description names blocks, each as size and address (spawn_internal.h). Only the
 * processor types are changed, in a copy: they chose the file's code here, and a64run itself is x86_64. */
int proc_spawn(const uint64_t a[8], uint64_t r[2], const volatile uint32_t *pending)
{
	enum { ATTR = 192, PREFS = 16, ACTION = 1040, CHDIR = 5, FCHDIR = 6 };	/* attributes up to psa_ports; psa_binprefs */
	struct { uint64_t size, at; } d[9] = { 0 };
	unsigned char attr[ATTR] = { 0 };
	int32_t prefs[4] = { 0 }, head[2] = { 0 };
	struct target t = { 0 };
	struct job j = { 0 };
	uint64_t b[8];
	int e = text(t.path, a[1], sizeof t.path);
	if (e)
		return e;
	if (a[2] && !a64_copy_in(d, a[2], sizeof d))
		return G_EFAULT;
	if (d[0].size) {
		if (!a64_copy_in(attr, d[0].at, sizeof attr))
			return G_EFAULT;
		memcpy(prefs, attr + PREFS, sizeof prefs);
	}
	if (d[1].size && !a64_copy_in(head, d[1].at, sizeof head))
		return G_EFAULT;
	for (uint64_t i = 0; head[1] > 0 && i < (uint64_t)head[1] && 8 + (i + 1) * ACTION <= d[1].size; i++) {
		int32_t kind;
		if (!a64_copy_in(&kind, d[1].at + 8 + i * ACTION, 4))
			return G_EFAULT;
		if (!g_started && (kind == CHDIR || kind == FCHDIR) && t.path[0] != '/')
			quit("the program starts %s and changes the directory on the way: not supported yet for a path that does not begin with /", t.path);
	}
	e = look(&t, t.path, prefs);
	memcpy(b, a, sizeof b);
	if (!e)
		e = words(&j, &t, a[3], a[4], &b[3], &b[4]);
	if (!e) {
		b[1] = (uint64_t)(t.arm ? g_self : t.path);
		if (t.arm && d[0].size) {
			memset(attr + PREFS, 0, sizeof prefs);
			d[0].at = (uint64_t)attr;
			b[2] = (uint64_t)d;
		}
		if (d[0].size && (attr[0] & 0x40))	/* POSIX_SPAWN_SETEXEC: the new program takes this process */
			save_exec();
		e = host_call(244, b, r, pending);
	}
	give_back(&j);
	return e;
}

/* What the kernel would give this program at its start and can not give it here, because it started a64run. Such a program is not run
 * without it. index: the numbers of the signature's parts (cs_blobs.h). */
const char *rights_missing(uint32_t mode, bool other_user, bool other_group, const uint32_t *index, uint32_t n)
{
	if ((mode & S_ISUID) && other_user)
		return "it is set-uid: it would run without its owner's rights";
	if ((mode & S_ISGID) && other_group)
		return "it is set-gid: it would run without its group's rights";
	for (uint32_t i = 0; i < n; i++) {
		if (index[i] == 5 || index[i] == 7)
			return "it has entitlements, which the kernel would not give it here";
		if (index[i] >= 8 && index[i] <= 11)
			return "it has launch constraints, which the kernel would not check here";
	}
	return NULL;
}
