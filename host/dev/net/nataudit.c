/*
 * xnu-um-net: the helper's socket audit (nataudit.h). No stdio streams and no new files after the lock: it reads
 * the fds opened by nataudit_open with lseek + read, getdents64 and readlinkat.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "nataudit.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MAX_SOCKS 256

int nataudit_open(struct nataudit *a)
{
	static const char *const tabs[4] = { "/proc/self/net/tcp", "/proc/self/net/tcp6", "/proc/self/net/udp",
	                                     "/proc/self/net/udp6" };
	a->fd_dir = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	for (int i = 0; i < 4; i++)
		a->tab[i] = open(tabs[i], O_RDONLY | O_CLOEXEC);
	return a->fd_dir < 0 || a->tab[0] < 0 ? -ENOENT : 0;
}

int nataudit_parse_line(const char *line, char *local, size_t llen, unsigned *port, unsigned *state,
                        unsigned long *inode)
{
	char la[64], ra[64];
	unsigned st;
	unsigned long ino;
	if (sscanf(line, "%*d: %63s %63s %x %*s %*s %*s %*d %*d %lu", la, ra, &st, &ino) != 4)
		return 0;
	const char *c = strrchr(la, ':');
	unsigned p = 0;
	if (!c || sscanf(c + 1, "%x", &p) != 1)
		return 0;
	snprintf(local, llen, "%s", la);
	*port = p;
	*state = st;
	*inode = ino;
	return 1;
}

/* the socket inodes among our fds */
static unsigned our_sockets(const struct nataudit *a, unsigned long *inos)
{
	unsigned n = 0;
	if (a->fd_dir < 0 || lseek(a->fd_dir, 0, SEEK_SET) < 0)
		return 0;
	char buf[4096];
	long got;
	while ((got = syscall(SYS_getdents64, a->fd_dir, buf, sizeof(buf))) > 0) {
		for (long off = 0; off < got;) {
			struct dirent64 *de = (struct dirent64 *)(buf + off);
			off += de->d_reclen;
			char t[64];
			ssize_t l = readlinkat(a->fd_dir, de->d_name, t, sizeof(t) - 1);
			unsigned long ino;
			if (l <= 0)
				continue;
			t[l] = 0;
			if (sscanf(t, "socket:[%lu]", &ino) == 1 && n < MAX_SOCKS)
				inos[n++] = ino;
		}
	}
	return n;
}

static void add_line(char *report, size_t len, size_t *used, const char *fmt, const char *tab, const char *la,
                     unsigned st, int bad, int listen)
{
	if (!report || *used + 1 >= len)
		return;
	int n = snprintf(report + *used, len - *used, fmt, bad ? "VIOLATION " : "", tab, la, st, listen ? " (LISTEN)" : "");
	if (n > 0)
		*used += (size_t)n < len - *used ? (size_t)n : len - *used - 1;
}

int nataudit_run(const struct nataudit *a, struct nataudit_result *r, char *report, size_t len)
{
	static const char *const names[4] = { "tcp", "tcp6", "udp", "udp6" };
	memset(r, 0, sizeof(*r));
	if (report && len)
		report[0] = 0;
	size_t used = 0;
	unsigned long inos[MAX_SOCKS];
	const unsigned ni = our_sockets(a, inos);
	r->sockets = ni;
	static char buf[65536];
	for (int t = 0; t < 4 && ni; t++) {
		if (a->tab[t] < 0 || lseek(a->tab[t], 0, SEEK_SET) < 0)
			continue;
		size_t have = 0;
		int first = 1, eof = 0;
		while (!eof) {
			ssize_t n = read(a->tab[t], buf + have, sizeof(buf) - 1 - have);
			if (n <= 0)
				eof = 1;
			else
				have += (size_t)n;
			buf[have] = 0;
			char *s = buf, *nl;
			while ((nl = memchr(s, '\n', have - (size_t)(s - buf))) || (eof && *s)) {
				if (nl)
					*nl = 0;
				char la[64];
				unsigned port, st;
				unsigned long ino;
				if (!first && nataudit_parse_line(s, la, sizeof(la), &port, &st, &ino)) {
					int mine = 0;
					for (unsigned i = 0; i < ni && !mine; i++)
						mine = inos[i] == ino && ino;
					if (mine) {
						const int tcp = t < 2, listen = tcp && st == 0x0a;
						const int bad = listen || (!tcp && port && port < 32768);
						if (tcp) {
							r->tcp++;
							r->tcp_listen += (unsigned)listen;
						} else {
							r->udp++;
						}
						r->violations += (unsigned)bad;
						add_line(report, len, &used, "%s%s local %s state %02x%s\n", names[t], la, st, bad, listen);
					}
				}
				first = 0;
				if (!nl) {
					s += strlen(s);
					break;
				}
				s = nl + 1;
			}
			have -= (size_t)(s - buf);
			memmove(buf, s, have);
			if (have >= sizeof(buf) - 1)
				have = 0;   /* a line longer than the buffer: not a table line */
		}
	}
	return (int)r->violations;
}
