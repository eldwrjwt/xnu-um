/*
 * xnu-um-net: the helper's own socket audit. Every 30 s (and at exit) it lists the helper's sockets (its
 * /proc/self/fd) and looks each up in the kernel's tables (/proc/self/net/{tcp,tcp6,udp,udp6}). The NAT never
 * listens and never binds: a TCP socket in LISTEN, or a UDP socket on a port below the ephemeral range (an explicit
 * bind), is a violation and is reported line by line. All five files are opened before the sandbox locks.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_NET_NATAUDIT_H
#define UM_NET_NATAUDIT_H

#include <stddef.h>

struct nataudit {
	int fd_dir;          /* /proc/self/fd */
	int tab[4];          /* tcp, tcp6, udp, udp6; -1: not there */
};

struct nataudit_result {
	unsigned sockets, tcp, tcp_listen, udp, violations;
};

/* before the lock; 0, or -errno (the audit then reports that it cannot run) */
int nataudit_open(struct nataudit *a);
/* violations; report gets one line per TCP/UDP socket of ours ("VIOLATION " first for a bad one) */
int nataudit_run(const struct nataudit *a, struct nataudit_result *r, char *report, size_t len);
/* one table line ("sl local remote st ..."): 1 parsed (local port, state, inode filled), 0 not a socket line. Pure */
int nataudit_parse_line(const char *line, char *local, size_t llen, unsigned *port, unsigned *state,
                        unsigned long *inode);

#endif
