/*
 * display0 live-scanout share, xnu-um side (protocol: umshare.h). A local AF_UNIX socket only: no network
 * listener. One viewer at a time; it must run as the same uid (SO_PEERCRED). The guest RAM memfd goes to the
 * viewer once, read-only unless sharerw=1; afterwards only small FRAME messages flow, never pixels.
 *
 * The socket path must not exist yet (xnu-um never deletes files; use a fresh path per run).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "umdisplay.h"
#include "umshare.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

struct umdisp_share {
	int lfd;                 /* listening AF_UNIX socket */
	int cfd;                 /* connected viewer or -1 */
	int share_fd;            /* guest RAM memfd, reopened O_RDONLY unless rw */
	struct umshare_hello hello;
	char path[108];
};

int umdisp_share_open(const char *path, int rw, int ram_fd, uint64_t ram_size, uint64_t shm_off,
                      uint64_t shm_size, const struct umdisp_shm *s, struct umdisp_share **out)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	if (!path || strlen(path) >= sizeof(sa.sun_path) || ram_fd < 0)
		return -EINVAL;
	struct umdisp_share *sh = calloc(1, sizeof(*sh));
	if (!sh)
		return -ENOMEM;
	sh->cfd = -1;
	sh->lfd = -1;
	snprintf(sh->path, sizeof(sh->path), "%s", path);
	if (rw) {
		sh->share_fd = fcntl(ram_fd, F_DUPFD_CLOEXEC, 3);
	} else {
		char p[64];
		snprintf(p, sizeof(p), "/proc/self/fd/%d", ram_fd);
		sh->share_fd = open(p, O_RDONLY | O_CLOEXEC);   /* same memfd, but the viewer cannot map it writable */
	}
	int err = sh->share_fd < 0 ? -errno : 0;
	if (!err) {
		sh->lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (sh->lfd < 0)
			err = -errno;
	}
	if (!err) {
		memcpy(sa.sun_path, path, strlen(path) + 1);
		if (bind(sh->lfd, (struct sockaddr *)&sa, sizeof(sa)) || chmod(path, 0600) || listen(sh->lfd, 1))
			err = -errno;
	}
	if (err) {
		if (sh->lfd >= 0) close(sh->lfd);
		if (sh->share_fd >= 0) close(sh->share_fd);
		free(sh);
		return err;
	}
	sh->hello = (struct umshare_hello){ .type = UMSHARE_HELLO, .magic = UMSHARE_MAGIC, .version = UMSHARE_VERSION,
		.flags = rw ? UMSHARE_HELLO_RW : 0, .fd_size = ram_size, .shm_off = shm_off, .shm_size = shm_size,
		.fb_offset = s->fb_offset, .fb_size = s->fb_size, .fb_count = s->fb_count, .cursor_offset = s->cursor_offset };
	*out = sh;
	return 0;
}

static void drop(struct umdisp_share *sh, const char *why)
{
	fprintf(stderr, "umdisplay: share viewer disconnected (%s)\n", why);
	close(sh->cfd);
	sh->cfd = -1;
}

static int send_hello(struct umdisp_share *sh)
{
	union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
	struct iovec iov = { &sh->hello, sizeof(sh->hello) };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &sh->share_fd, sizeof(int));
	return sendmsg(sh->cfd, &m, MSG_NOSIGNAL) == (ssize_t)sizeof(sh->hello) ? 0 : -1;
}

int umdisp_share_poll(struct umdisp_share *sh, void (*ack)(void *ctx, const struct umshare_ack *a), void *ctx)
{
	if (sh->cfd < 0) {
		int fd = accept4(sh->lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (fd < 0)
			return 0;
		struct ucred cr;
		socklen_t l = sizeof(cr);
		if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) || cr.uid != geteuid()) {
			fprintf(stderr, "umdisplay: share: rejected a viewer with another uid\n");
			close(fd);
			return 0;
		}
		sh->cfd = fd;
		if (send_hello(sh)) {
			drop(sh, "hello failed");
			return 0;
		}
		fprintf(stderr, "umdisplay: share viewer connected (pid %d), guest RAM fd passed %s\n", (int)cr.pid,
		        sh->hello.flags & UMSHARE_HELLO_RW ? "read-write" : "read-only");
	}
	for (;;) {
		struct umshare_ack a;
		ssize_t n = recv(sh->cfd, &a, sizeof(a), MSG_DONTWAIT);
		if (n == (ssize_t)sizeof(a) && a.type == UMSHARE_ACK) {
			if (ack)
				ack(ctx, &a);
			continue;
		}
		if (n == 0) {
			drop(sh, "eof");
			return 0;
		}
		if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
			drop(sh, strerror(errno));
			return 0;
		}
		break;   /* EAGAIN, or a malformed message (ignored) */
	}
	return 1;
}

int umdisp_share_send(struct umdisp_share *sh, const struct umshare_frame *f, const struct umshare_seg *segs)
{
	if (sh->cfd < 0)
		return -ENOTCONN;
	if (f->nsegs > UMSHARE_MAX_SEGS || (f->nsegs && !segs))
		return -EINVAL;
	/* one SEQPACKET message: the frame, then f->nsegs segments */
	struct iovec iov[2] = { { (void *)f, sizeof(*f) }, { (void *)segs, (size_t)f->nsegs * sizeof(*segs) } };
	struct msghdr m = { .msg_iov = iov, .msg_iovlen = f->nsegs ? 2 : 1 };
	ssize_t want = (ssize_t)(sizeof(*f) + (size_t)f->nsegs * sizeof(*segs));
	if (sendmsg(sh->cfd, &m, MSG_DONTWAIT | MSG_NOSIGNAL) == want)
		return 0;
	if (errno == EAGAIN || errno == EWOULDBLOCK)
		return -EAGAIN;   /* viewer is behind: the caller keeps the damage and retries next vblank */
	drop(sh, strerror(errno));
	return -EPIPE;
}

void umdisp_share_close(struct umdisp_share *sh)
{
	if (!sh)
		return;
	if (sh->cfd >= 0)
		close(sh->cfd);
	close(sh->lfd);
	close(sh->share_fd);
	free(sh);
}
