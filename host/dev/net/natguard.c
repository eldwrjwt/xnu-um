/*
 * xnu-um-net (the NAT helper): the last check before a socket of libslirp reaches an address.
 *
 * The helper executable defines connect, sendto, sendmsg, sendmmsg, bind and listen itself and exports them (-Wl,-E),
 * so libslirp's calls, which the dynamic linker binds by name, come here instead of to the C library. Every address a
 * socket is about to connect or send to is checked against the policy table (netpol.h: loopback, link-local, the
 * metadata service, multicast and the table's own rules) before the system call; a refused one fails with EACCES,
 * whatever the NAT made of the guest's frame, and the first 8 of each reason are logged. bind and listen always fail:
 * the NAT needs no explicit bind (the kernel gives each socket an ephemeral port on its first send) and never listens.
 * The helper's own sockets that may reach the host's resolver (natdns.c) call the system directly (SYS_sendto).
 * Known weakness: this check is code inside the helper. Code that takes over libslirp can make the system call itself
 * and reach 127.0.0.1 or the metadata service; seccomp cannot see socket addresses. A firewall rule or a network
 * namespace of the helper's own would be the real barrier.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "natguard.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

static const struct umnp *g_pol;
static _Atomic unsigned long g_refused;
static _Atomic unsigned g_said[16];   /* log lines so far, per reason (umnp_reason): at most 8 each */

void natguard_set(const struct umnp *p) { g_pol = p; }
unsigned long natguard_refused(void) { return atomic_load(&g_refused); }

/* 0: go on; -1: refused (errno EACCES) */
static int guard(const struct sockaddr *sa, socklen_t len, const char *call)
{
	static const struct umnp none;
	const int r = umnp_check_sa(g_pol ? g_pol : &none, sa, len);
	if (r == UMNP_OK)
		return 0;
	atomic_fetch_add(&g_refused, 1);
	if (atomic_fetch_add(&g_said[(unsigned)r % 16u], 1) < 8) {
		char m[160];
		const int n = snprintf(m, sizeof(m), "xnu-um-net: %s refused: %s (family %d)\n", call, umnp_reason(r),
		                       sa ? sa->sa_family : -1);
		if (n > 0)
			(void)!write(2, m, (size_t)n < sizeof(m) ? (size_t)n : sizeof(m) - 1);
	}
	errno = EACCES;
	return -1;
}

int connect(int fd, const struct sockaddr *sa, socklen_t len)
{
	if (sa && len >= (socklen_t)sizeof(sa->sa_family) && sa->sa_family == AF_UNSPEC)
		return (int)syscall(SYS_connect, fd, sa, len);   /* UDP: dissolve the association */
	if (guard(sa, len, "connect"))
		return -1;
	return (int)syscall(SYS_connect, fd, sa, len);
}

ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *sa, socklen_t len)
{
	if (sa && guard(sa, len, "sendto"))
		return -1;
	return syscall(SYS_sendto, fd, buf, n, flags, sa, len);
}

ssize_t sendmsg(int fd, const struct msghdr *m, int flags)
{
	if (m && m->msg_name && guard(m->msg_name, m->msg_namelen, "sendmsg"))
		return -1;
	return syscall(SYS_sendmsg, fd, m, flags);
}

int sendmmsg(int fd, struct mmsghdr *v, unsigned n, int flags)
{
	for (unsigned i = 0; v && i < n; i++)
		if (v[i].msg_hdr.msg_name && guard(v[i].msg_hdr.msg_name, v[i].msg_hdr.msg_namelen, "sendmmsg"))
			return -1;
	return (int)syscall(SYS_sendmmsg, fd, v, n, flags);
}

int bind(int fd, const struct sockaddr *sa, socklen_t len)
{
	(void)fd;
	(void)sa;
	(void)len;
	atomic_fetch_add(&g_refused, 1);
	errno = EACCES;
	return -1;
}

int listen(int fd, int backlog)
{
	(void)fd;
	(void)backlog;
	atomic_fetch_add(&g_refused, 1);
	errno = EACCES;
	return -1;
}
