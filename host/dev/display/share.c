/*
 * display0 live-scanout share, xnu-um side (protocol: umshare.h). A local AF_UNIX socket only: no network
 * listener. The socket's directory must be ours with mode 0700 (as for vnc=), the socket is mode 0600. One viewer at
 * a time; it must run as the same uid (SO_PEERCRED). The guest RAM memfd goes to the
 * viewer once, read-only unless sharerw=1; afterwards only small FRAME messages flow, never pixels.
 *
 * The socket path must not exist yet (xnu-um never deletes files; use a fresh path per run).
 *
 * v3 input (umshare.h): the viewer's INPUT messages go into input0 (umin_push, as vnc.c does), on the thread that
 * polls the share (the vsync thread). Every message is checked field by field; anything else closes the connection.
 * What the viewer holds down is tracked, and released in the guest when it says "release all" or goes away.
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
#include <time.h>
#include <unistd.h>

struct umdisp_share {
	int lfd;                 /* listening AF_UNIX socket */
	int cfd;                 /* connected viewer or -1 */
	int share_fd;            /* guest RAM memfd (pic=1: the memory BAR's), reopened O_RDONLY unless rw */
	int share_fd2;           /* the second fd (pic=1: the picture memory), reopened as share_fd, or -1 */
	struct umshare_hello hello;
	char path[108];
	struct umin_dev *input;  /* input0 for the viewer's INPUT messages, or NULL (atomic: set from another thread) */
	uint32_t mode_w, mode_h; /* the mode of the last frame sent: the pointer is clamped to it */
	uint32_t keys[8];        /* keyboard usages the viewer holds down in the guest */
	uint32_t buttons;        /* buttons it holds down (bit = button index) */
	uint64_t inputs;         /* INPUT messages taken from this viewer */
	/* lat=1: the first input since the last umdisp_share_lat_take (vsync thread only, as the poll) */
	int lat_on, lat_have;
	uint64_t lat_send, lat_recv, cur_send;
	uint32_t lat_idx, lat_kind;
};

/* the viewer's own fd for fd: O_RDWR dup with rw, else the same file reopened read-only (the viewer cannot map it
   writable). -1 on failure */
static int viewer_fd(int fd, int rw)
{
	if (rw)
		return fcntl(fd, F_DUPFD_CLOEXEC, 3);
	char p[64];
	snprintf(p, sizeof(p), "/proc/self/fd/%d", fd);
	return open(p, O_RDONLY | O_CLOEXEC);
}

int umdisp_share_fd(const struct umdisp_share *sh)
{
	return !sh ? -1 : sh->cfd >= 0 ? sh->cfd : sh->lfd;
}

uint64_t umdisp_share_inputs(const struct umdisp_share *sh)
{
	return sh ? sh->inputs : 0;
}

int umdisp_share_open(const char *path, int rw, int ram_fd, uint64_t ram_size, uint64_t shm_off,
                      uint64_t shm_size, const struct umdisp_shm *s, int fd2, uint64_t fd2_size,
                      struct umdisp_share **out)
{
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	if (!path || !*path || strlen(path) >= sizeof(sa.sun_path) || ram_fd < 0)
		return -EINVAL;
	/* the directory is the access gate, as for vnc=: ours, 0700 */
	char dir[sizeof(sa.sun_path)];
	snprintf(dir, sizeof(dir), "%s", path);
	char *sl = strrchr(dir, '/');
	if (sl == dir)
		sl[1] = 0;
	else if (sl)
		*sl = 0;
	else
		snprintf(dir, sizeof(dir), ".");
	struct stat st;
	if (stat(dir, &st) || !S_ISDIR(st.st_mode)) {
		fprintf(stderr, "umdisplay: share: socket directory %s is missing\n", dir);
		return -ENOENT;
	}
	if (st.st_uid != geteuid() || (st.st_mode & 077)) {
		fprintf(stderr, "umdisplay: share: socket directory %s must be owned by uid %u with mode 0700 "
		        "(is uid %u, %03o)\n", dir, (unsigned)geteuid(), (unsigned)st.st_uid, (unsigned)(st.st_mode & 0777));
		return -EPERM;
	}
	struct umdisp_share *sh = calloc(1, sizeof(*sh));
	if (!sh)
		return -ENOMEM;
	sh->cfd = -1;
	sh->lfd = -1;
	sh->share_fd2 = -1;
	snprintf(sh->path, sizeof(sh->path), "%s", path);
	sh->share_fd = viewer_fd(ram_fd, rw);
	int err = sh->share_fd < 0 ? -errno : 0;
	if (!err && fd2 >= 0 && (sh->share_fd2 = viewer_fd(fd2, rw)) < 0)
		err = -errno;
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
		if (sh->share_fd2 >= 0) close(sh->share_fd2);
		free(sh);
		return err;
	}
	sh->hello = (struct umshare_hello){ .type = UMSHARE_HELLO, .magic = UMSHARE_MAGIC, .version = UMSHARE_VERSION,
		.flags = (rw ? UMSHARE_HELLO_RW : 0) | UMSHARE_HELLO_INPUT | UMSHARE_HELLO_INTIME | UMSHARE_HELLO_SHOWN |
		         (sh->share_fd2 >= 0 ? UMSHARE_HELLO_FD2 : 0),
		.fd_size = ram_size, .fd2_size = sh->share_fd2 >= 0 ? fd2_size : 0, .shm_off = shm_off,
		.shm_size = shm_size, .fb_offset = s->fb_offset, .fb_size = s->fb_size, .fb_count = s->fb_count,
		.cursor_offset = s->cursor_offset };
	*out = sh;
	return 0;
}

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* one event and its SYNC into input0 (none attached: the event is dropped, the state is still tracked) */
static void push(struct umdisp_share *sh, uint16_t type, uint32_t code, int32_t value, int32_t x, int32_t y)
{
	struct umin_dev *in = __atomic_load_n(&sh->input, __ATOMIC_ACQUIRE);
	if (!in)
		return;
	struct umin_event e = { .type = type, .code = code, .value = value, .x = x, .y = y, .time_ns = mono_ns() };
	/* lat=1 kinds: a pointer move with a button held is a drag */
	const uint32_t kind = type == UMIN_EV_KEY ? UMDISP_LAT_KEY : type == UMIN_EV_BUTTON ? UMDISP_LAT_BUTTON :
	                      type == UMIN_EV_ABS ? (sh->buttons ? UMDISP_LAT_DRAG : UMDISP_LAT_MOVE) :
	                      type == UMIN_EV_SCROLL ? UMDISP_LAT_WHEEL : UMDISP_LAT_NKIND;
	if (sh->lat_on && !sh->lat_have && kind < UMDISP_LAT_NKIND) {
		sh->lat_have = 1;
		sh->lat_kind = kind;
		sh->lat_send = sh->cur_send;
		sh->lat_recv = e.time_ns;
		sh->lat_idx = umin_head(in);
	}
	umin_push(in, &e);
	struct umin_event sync = { .type = UMIN_EV_SYNC, .time_ns = e.time_ns };
	umin_push(in, &sync);
}

/* nothing stays pressed in the guest: a key left down would auto-repeat there for ever */
static void release_all(struct umdisp_share *sh)
{
	int held = sh->buttons != 0;
	for (int i = 0; i < 8; i++)
		held |= sh->keys[i] != 0;
	if (held)
		push(sh, UMIN_EV_RESET, 0, 0, 0, 0);
	memset(sh->keys, 0, sizeof(sh->keys));
	sh->buttons = 0;
}

static int is_bit(int32_t v)
{
	return v == 0 || v == 1;
}

/* one INPUT message, checked field by field (umshare.h): 0 taken, -1 invalid */
static int take_input(struct umdisp_share *sh, const struct umshare_input *m)
{
	switch (m->kind) {
	case UMSHARE_IN_KEY:
		if (m->code < UMSHARE_IN_KEY_MIN || m->code > UMSHARE_IN_KEY_MAX || !is_bit(m->value) || m->x || m->y)
			return -1;
		if (m->value)
			sh->keys[m->code / 32] |= 1u << (m->code % 32);
		else
			sh->keys[m->code / 32] &= ~(1u << (m->code % 32));
		push(sh, UMIN_EV_KEY, 0x07u << 16 | m->code, m->value, 0, 0);
		return 0;
	case UMSHARE_IN_POINTER: {
		if (m->code || m->value || m->x < 0 || m->y < 0 || m->x > UMSHARE_IN_COORD_MAX || m->y > UMSHARE_IN_COORD_MAX)
			return -1;
		int32_t x = m->x, y = m->y;
		if (sh->mode_w && x >= (int32_t)sh->mode_w)
			x = (int32_t)sh->mode_w - 1;
		if (sh->mode_h && y >= (int32_t)sh->mode_h)
			y = (int32_t)sh->mode_h - 1;
		push(sh, UMIN_EV_ABS, 0, 0, x, y);
		return 0;
	}
	case UMSHARE_IN_BUTTON:
		if (m->code > UMSHARE_IN_BUTTON_MAX || !is_bit(m->value) || m->x || m->y)
			return -1;
		if (m->value)
			sh->buttons |= 1u << m->code;
		else
			sh->buttons &= ~(1u << m->code);
		push(sh, UMIN_EV_BUTTON, m->code, m->value, 0, 0);
		return 0;
	case UMSHARE_IN_WHEEL:
		if (m->code || m->value || m->x < -UMSHARE_IN_WHEEL_MAX || m->x > UMSHARE_IN_WHEEL_MAX ||
		    m->y < -UMSHARE_IN_WHEEL_MAX || m->y > UMSHARE_IN_WHEEL_MAX)
			return -1;
		push(sh, UMIN_EV_SCROLL, 0, 0, m->x, m->y);
		return 0;
	case UMSHARE_IN_RELEASE_ALL:
		if (m->code || m->value || m->x || m->y)
			return -1;
		release_all(sh);
		return 0;
	default:
		return -1;
	}
}

static void drop(struct umdisp_share *sh, const char *why)
{
	fprintf(stderr, "umdisplay: share viewer disconnected (%s), %llu input events from it\n", why,
	        (unsigned long long)sh->inputs);
	close(sh->cfd);
	sh->cfd = -1;
	release_all(sh);
	sh->inputs = 0;
}

void umdisp_share_set_input(struct umdisp_share *sh, struct umin_dev *input)
{
	if (sh)
		__atomic_store_n(&sh->input, input, __ATOMIC_RELEASE);
}

void umdisp_share_set_lat(struct umdisp_share *sh, int on)
{
	if (sh)
		sh->lat_on = on != 0;
}

int umdisp_share_lat_take(struct umdisp_share *sh, uint64_t *send_ns, uint64_t *recv_ns, uint32_t *idx,
                          uint32_t *kind)
{
	if (!sh || !sh->lat_have)
		return 0;
	*send_ns = sh->lat_send;
	*recv_ns = sh->lat_recv;
	*idx = sh->lat_idx;
	*kind = sh->lat_kind;
	sh->lat_have = 0;
	return 1;
}

static int send_hello(struct umdisp_share *sh)
{
	union { char buf[CMSG_SPACE(2 * sizeof(int))]; struct cmsghdr align; } u;
	const int fds[2] = { sh->share_fd, sh->share_fd2 };
	const size_t nb = (sh->share_fd2 >= 0 ? 2 : 1) * sizeof(int);
	struct iovec iov = { &sh->hello, sizeof(sh->hello) };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = CMSG_SPACE(nb) };
	memset(&u, 0, sizeof(u));
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(nb);
	memcpy(CMSG_DATA(c), fds, nb);
	return sendmsg(sh->cfd, &m, MSG_NOSIGNAL) == (ssize_t)sizeof(sh->hello) ? 0 : -1;
}

enum { SHARE_POLL_MAX = 256 };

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
		fprintf(stderr, "umdisplay: share viewer connected (pid %d), pixel fd passed %s\n", (int)cr.pid,
		        sh->hello.flags & UMSHARE_HELLO_RW ? "read-write" : "read-only");
	}
	/* at most SHARE_POLL_MAX messages per call (the caller holds the display lock): a viewer that sends faster than
	   we read cannot hold the vsync thread here; the rest waits in the socket for the next vblank */
	for (int k = 0; k < SHARE_POLL_MAX; k++) {
		/* MSG_TRUNC: n is the message's real length, so an oversized one is seen as such */
		union { struct umshare_ack a; struct umshare_input in; struct umshare_input_t it; uint8_t raw[64]; } m;
		ssize_t n = recv(sh->cfd, &m, sizeof(m), MSG_DONTWAIT | MSG_TRUNC);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			drop(sh, strerror(errno));
			return 0;
		}
		if (n == 0) {
			drop(sh, "eof");
			return 0;
		}
		/* an ACK, or a SHOWN (the same size; the callback tells them apart by type) */
		if (n == (ssize_t)sizeof(m.a) && (m.a.type == UMSHARE_ACK || m.a.type == UMSHARE_SHOWN)) {
			if (ack)
				ack(ctx, &m.a);
			continue;
		}
		if ((n == (ssize_t)sizeof(m.in) || n == (ssize_t)sizeof(m.it)) && m.in.type == UMSHARE_INPUT) {
			sh->cur_send = n == (ssize_t)sizeof(m.it) ? m.it.send_ns : 0;
			const int r = take_input(sh, &m.in);
			sh->cur_send = 0;
			if (r == 0) {
				sh->inputs++;
				continue;
			}
		}
		char why[96];
		snprintf(why, sizeof(why), "malformed message: %zd bytes, type %u", n, n >= 4 ? m.a.type : 0u);
		drop(sh, why);
		return 0;
	}
	return 1;
}

int umdisp_share_send(struct umdisp_share *sh, const struct umshare_frame *f, const struct umshare_seg *segs)
{
	if (sh->cfd < 0)
		return -ENOTCONN;
	if (f->nsegs > UMSHARE_MAX_SEGS || (f->nsegs && !segs))
		return -EINVAL;
	sh->mode_w = f->width;
	sh->mode_h = f->height;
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
	if (sh->share_fd2 >= 0)
		close(sh->share_fd2);
	free(sh);
}
