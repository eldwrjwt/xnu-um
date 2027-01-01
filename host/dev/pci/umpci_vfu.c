/* xnu-um host: the slot's vfio-user client (proto=vfio-user), from the public spec (vfu_wire.h).
 * Included by umpci_host.c (shares its slot, turn, deadline and death code); not built alone.
 * One AF_UNIX SOCK_STREAM socketpair per slot: our end here, the device's as its fd 4 (no path, no listening socket).
 * Start (one fixed deadline, start_ms, R6): VERSION, DMA_MAP only with guest RAM (R8), GET_INFO, config space
 * (region 7), GET_REGION_INFO for BARs 0-5, the MSI-X capability, GET_IRQ_INFO, GET_REGION_IO_FDS, SET_IRQS (our
 * eventfds). From that the slot's HELLO is built and checked exactly as our own protocol's (hello_ok), so the kernel
 * side sees no difference.
 * Rules:
 *   R1 a write that matches an ioeventfd goes as a signal only when nothing we posted is unanswered (the last posted
 *      message was sent before the last reply came); otherwise as a REGION_WRITE message;
 *   R2 one sender at a time holds the send lock for a whole message; a deadline in the middle of a message ends the
 *      slot; the receiver checks the size before the body, takes fds with MSG_CMSG_CLOEXEC, closes unexpected ones;
 *   R3 the reader's own sends (refusing DMA) have a deadline; past it the slot is dead;
 *   R4 every eventfd a vCPU writes is O_NONBLOCK; EAGAIN means already signalled; a device's ioeventfd must be a
 *      real eventfd (checked when it arrives), else the device is refused;
 *   R5 config accesses are ordinary accesses (turn, limit); DMA_READ/WRITE are refused (EPERM) while bus mastering is
 *      off, and otherwise too, as there is no DMA path;
 *   R7 umpci_reset: DEVICE_RESET, never also a config FLR; past 2000 ms the slot dies, logged by name;
 *   R8 guest RAM (opts ram_len, off by default; gpu devices only): one DMA_MAP right after VERSION, the RAM file with
 *      it, READ_OK | WRITE_OK and nothing else; a refusal ends the start. It is not a DMA path through the slot:
 *      DMA_READ/WRITE stay refused (R5), and the device reads and writes the pages through its own mapping, whatever
 *      bus mastering says. No DMA_UNMAP: the map lasts as long as the device.
 * Seals (both protocols): a mappable region's fd must carry F_SEAL_SHRINK and F_SEAL_SEAL and neither WRITE nor
 * FUTURE_WRITE, on tmpfs, offset and size guest-page multiples within the file; seals checked again after our map.
 * Otherwise the device is refused. A BAR holding the MSI-X table always traps; the table and PBA are emulated here.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <sys/eventfd.h>
#include <sys/uio.h>
#include "vfu_wire.h"

/* an ioeventfd from the device must be an eventfd (a pipe or socket could raise SIGPIPE in a vCPU's write): its
   /proc/self/fd link is "anon_inode:[eventfd]"; read once, when the fd arrives */
static int vfu_is_eventfd(int fd)
{
	char p[64], l[64];
	snprintf(p, sizeof(p), "/proc/self/fd/%d", fd);
	const ssize_t n = readlink(p, l, sizeof(l) - 1);
	if (n <= 0)
		return 0;
	l[n] = 0;
	return strcmp(l, "anon_inode:[eventfd]") == 0;
}

#define VFU_START_MS_DEFAULT 2000u
#define VFU_RESET_MS 2000u

static const char g_vfu_caps[] = "{\"capabilities\":{\"max_msg_fds\":8,\"max_data_xfer_size\":1048576}}";

static void iov_advance(struct msghdr *mh, size_t k)
{
	while (k > 0 && mh->msg_iovlen > 0) {
		const size_t t = k < mh->msg_iov->iov_len ? k : mh->msg_iov->iov_len;
		mh->msg_iov->iov_base = (char *)mh->msg_iov->iov_base + t;
		mh->msg_iov->iov_len -= t;
		k -= t;
		if (mh->msg_iov->iov_len == 0) {
			mh->msg_iov++;
			mh->msg_iovlen--;
		}
	}
}

/* R2: one whole message under the send lock, by the deadline. 0, or -1 (the slot is dead if any byte went out). */
static int vfu_send(struct umpci_slot *s, uint16_t id, uint16_t cmd, uint32_t flags, uint32_t err, const void *a,
    size_t alen, const void *b, size_t blen, const int *fds, int nfds, const struct timespec *dl)
{
	struct vfu_hdr h = { .id = id, .cmd = cmd, .size = (uint32_t)(sizeof(h) + alen + blen), .flags = flags,
		.error = err };
	struct iovec iov[3] = { { &h, sizeof(h) }, { (void *)a, alen }, { (void *)b, blen } };
	char cbuf[CMSG_SPACE(sizeof(int) * VFU_MAX_FDS)];
	struct msghdr mh = { .msg_iov = iov, .msg_iovlen = 3 };
	size_t left = sizeof(h) + alen + blen, sent = 0;
	int rc = 0;

	if (nfds > VFU_MAX_FDS)
		return -1;
	if (nfds > 0) {
		memset(cbuf, 0, sizeof(cbuf));
		mh.msg_control = cbuf;
		mh.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfds);
		struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfds);
		memcpy(CMSG_DATA(c), fds, sizeof(int) * (size_t)nfds);
	}
	if (lock_by(&s->vsend_lock, dl) != 0)
		return -1;
	/* guest stores before this access are visible to the device before it sees the message */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	while (left > 0) {
		const ssize_t n = sendmsg(s->vsock, &mh, MSG_DONTWAIT | MSG_NOSIGNAL);
		if (n > 0) {
			left -= (size_t)n;
			sent += (size_t)n;
			mh.msg_control = NULL;  /* the fds went with the first byte */
			mh.msg_controllen = 0;
			iov_advance(&mh, (size_t)n);
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		const int lm = ms_left(dl);
		if (n < 0 && errno == EAGAIN && lm > 0) {
			struct pollfd p = { .fd = s->vsock, .events = POLLOUT };
			(void)poll(&p, 1, lm);
			continue;
		}
		rc = -1;
		break;
	}
	pthread_mutex_unlock(&s->vsend_lock);
	if (rc != 0 && sent > 0)
		slot_die(s, "send stopped in the middle of a message", 0, cmd);
	return rc;
}

/* Reads at least min and at most max bytes by the deadline (*got: how many); fds with them go to fds[] (up to
   VFU_MAX_FDS, the rest closed). 0, 1 = end of stream before the first byte, -1 = error, deadline or end in the
   middle. */
static int vfu_read_some(struct umpci_slot *s, void *buf, size_t min, size_t max, size_t *got_out, int *fds,
    int *nfds, const struct timespec *dl)
{
	size_t got = 0;
	*got_out = 0;
	while (got < min) {
		char cbuf[CMSG_SPACE(sizeof(int) * VFU_MAX_FDS)];
		struct iovec iov = { (char *)buf + got, max - got };
		struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
		const ssize_t r = recvmsg(s->vsock, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
		if (r > 0 || r == 0) {
			for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
				if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
					continue;
				const size_t k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
				for (size_t i = 0; i < k; i++) {
					int fd;
					memcpy(&fd, CMSG_DATA(c) + sizeof(int) * i, sizeof(int));
					if (*nfds < VFU_MAX_FDS)
						fds[(*nfds)++] = fd;
					else
						close(fd);
				}
			}
		}
		if (r == 0)
			return got == 0 ? 1 : -1;
		if (r > 0) {
			got += (size_t)r;
			*got_out = got;
			continue;
		}
		if (errno == EINTR)
			continue;
		const int lm = ms_left(dl);         /* one deadline for the whole message (R2) */
		if (errno != EAGAIN || lm == 0)
			return -1;
		struct pollfd p = { .fd = s->vsock, .events = POLLIN };
		(void)poll(&p, 1, lm);
	}
	return 0;
}

static int vfu_read_n(struct umpci_slot *s, void *buf, size_t n, int *fds, int *nfds, const struct timespec *dl)
{
	size_t got;
	return vfu_read_some(s, buf, n, n, &got, fds, nfds, dl);
}

static void vfu_close_fds(int *fds, int n)
{
	for (int i = 0; i < n; i++)
		if (fds[i] >= 0)
			close(fds[i]);
}

/* One command. want = 1: waits for its reply (payload copied to rb, at most rmax, *rl its length; fds to rf, at most
   *nrf, *nrf then the count); 0: posted (No_reply). The caller holds the turn (or is the opener, alone).
   0; -EIO for an error reply (s->vfu_err); -1 with *why when the slot must die. */
static int vfu_call(struct umpci_slot *s, uint16_t cmd, int want, const void *a, size_t alen, const void *b,
    size_t blen, const int *fds, int nfds, void *rb, uint32_t rmax, uint32_t *rl, int *rf, int *nrf,
    const struct timespec *dl, const char **why)
{
	pthread_mutex_lock(&s->lock);
	const uint64_t seq = ++s->next_seq;
	if (want) {
		s->want_seq = seq;
		s->want_cmd = cmd;
		s->have_answer = 0;
		s->vrbuf = rb;
		s->vrmax = rmax;
		s->vrlen = 0;
		s->vrerr = 0;
		s->vrf = rf;
		s->vrf_max = rf && nrf ? *nrf : 0;
		s->vnrf = 0;
		/* the exact size of this reply when the protocol fixes it: REGION_READ header + access + count, REGION_WRITE
		   header + access (an error reply is shorter: header only) */
		s->vexp = 0;
		if ((cmd == VFU_CMD_REGION_READ || cmd == VFU_CMD_REGION_WRITE) && alen >= sizeof(struct vfu_region_access)) {
			struct vfu_region_access ra;
			memcpy(&ra, a, sizeof(ra));
			const uint64_t e = sizeof(struct vfu_hdr) + sizeof(ra) + (cmd == VFU_CMD_REGION_READ ? ra.count : 0);
			s->vexp = e <= UMPCI_VFU_STG ? (uint32_t)e : 0;
		}
	}
	pthread_mutex_unlock(&s->lock);
	int rc = vfu_send(s, (uint16_t)seq, cmd, want ? VFU_F_COMMAND : VFU_F_NO_REPLY, 0, a, alen, b, blen, fds, nfds,
	    dl);
	if (rc == 0 && !want) {
		__atomic_store_n(&s->posted_seq, seq, __ATOMIC_RELEASE);
		return 0;
	}
	pthread_mutex_lock(&s->lock);
	if (rc != 0) {
		*why = s->dead ? s->dead_why : "send not done by the deadline";
	} else {
		while (!s->have_answer && !s->dead)
			if (pthread_cond_clockwait(&s->answered, &s->lock, CLOCK_MONOTONIC, dl) == ETIMEDOUT)
				break;
		if (s->have_answer) {
			if (rl)
				*rl = s->vrlen;
			if (nrf)
				*nrf = s->vnrf;
			s->vfu_err = s->vrerr;
			rc = s->vrerr ? -EIO : 0;
		} else {
			*why = s->dead ? s->dead_why : "no answer by the deadline";
			rc = -1;
		}
	}
	if (want) {
		s->want_seq = 0;
		s->vrbuf = NULL;
		s->vrf = NULL;
	}
	pthread_mutex_unlock(&s->lock);
	return rc;
}

/* ---- the reader thread: replies, interrupts (our eventfds), the device's own commands ---- */
static void vfu_raise(struct umpci_slot *s, uint32_t v, uint64_t count)
{
	__atomic_fetch_add(&s->msi_messages, count, __ATOMIC_RELAXED);
	const uint64_t old = __atomic_fetch_or(&s->pending, 1ull << v, __ATOMIC_SEQ_CST);
	void (*fn)(struct umpci_slot *, uint32_t, void *) = __atomic_load_n(&s->on_msi, __ATOMIC_ACQUIRE);
	if (old == 0 && fn)
		fn(s, v, s->on_msi_ctx);
}

/* One whole message from the device. 0 to go on, -1 once the slot is dead.
   The stream is read so that a reply of known size costs one recvmsg:
   - a message starts with what the last read left over (s->vstg, s->vcarry bytes), then comes from the socket;
   - while a REGION_READ/WRITE reply is awaited, the first read asks for at most that reply's exact size counted from
     the start of this message (s->vexp), never more; otherwise for the header only;
   - if this message is smaller (an error reply, a request of the device's), what came of the next message stays in
     s->vstg for the next call (the reader calls again before it polls); a longer one has its rest read exactly;
   - short reads go on under the same deadline; size, id, command and error flag are checked before the body is used.
   fds: all that come with this message's reads stay with it. A read that also brought the next message's first bytes
   is only made while a REGION_READ/WRITE reply is awaited; such replies carry no fds, nor does any message the device
   starts, so an fd there is one no message may carry and is closed (R2). Only the reader touches vstg/vcarry. */
static int vfu_read_msg(struct umpci_slot *s)
{
	struct vfu_hdr h;
	int fds[VFU_MAX_FDS], nf = 0;
	const struct timespec dl = deadline_in(s->limit_ms ? s->limit_ms : UMPCI_ACCESS_LIMIT_MS);
	const char *why = NULL;

	pthread_mutex_lock(&s->lock);
	const uint32_t exp = s->want_seq && !s->have_answer ? s->vexp : 0;
	pthread_mutex_unlock(&s->lock);
	size_t have = s->vcarry;
	s->vcarry = 0;
	if (have < sizeof(h)) {
		const size_t ask = exp > sizeof(h) ? exp : sizeof(h);
		size_t got = 0;
		const int rc = vfu_read_some(s, s->vstg + have, sizeof(h) - have, ask - have, &got, fds, &nf, &dl);
		if (rc == 1 && have == 0)
			why = "device closed its socket";
		else if (rc != 0)
			why = "message cut off or broken";
		have += got;
	}
	if (!why) {
		memcpy(&h, s->vstg, sizeof(h));
		if (h.size < sizeof(h) || h.size > VFU_MSG_MAX)
			why = "message size out of range";      /* checked before the body (R2) */
	}
	const uint32_t blen = why ? 0 : h.size - (uint32_t)sizeof(h);
	if (!why && have >= h.size) {
		memcpy(s->vbuf, s->vstg + sizeof(h), blen);
		s->vcarry = (uint32_t)(have - h.size);    /* the next message's first bytes, if any */
		if (s->vcarry)
			memmove(s->vstg, s->vstg + h.size, s->vcarry);
	} else if (!why) {
		const size_t part = have - sizeof(h);
		memcpy(s->vbuf, s->vstg + sizeof(h), part);
		if (vfu_read_n(s, (char *)s->vbuf + part, blen - part, fds, &nf, &dl) != 0)
			why = "message body cut off";
	}
	if (why) {
		vfu_close_fds(fds, nf);
		slot_die(s, why, 0, 0);
		return -1;
	}
	const uint32_t type = h.flags & VFU_F_TYPE_MASK;
	if (type == VFU_F_REPLY) {
		int matched = 0;
		pthread_mutex_lock(&s->lock);
		if (s->want_seq && (uint16_t)s->want_seq == h.id && s->want_cmd == h.cmd && !s->have_answer) {
			matched = 1;
			if (h.flags & VFU_F_ERROR) {
				s->vrerr = h.error ? h.error : EIO;
			} else if (blen > s->vrmax) {
				s->vrerr = EMSGSIZE;
			} else {
				if (blen)
					memcpy(s->vrbuf, s->vbuf, blen);
				s->vrlen = blen;
			}
			for (int i = 0; i < nf; i++) {
				if (!s->vrerr && s->vnrf < s->vrf_max) {
					s->vrf[s->vnrf++] = fds[i];
					fds[i] = -1;
				}
			}
			__atomic_store_n(&s->replied_seq, s->want_seq, __ATOMIC_RELEASE);
			s->have_answer = 1;
			pthread_cond_signal(&s->answered);
		}
		pthread_mutex_unlock(&s->lock);
		vfu_close_fds(fds, nf);                 /* fds nobody asked for (R2) */
		if (!matched) {
			slot_die(s, "reply to no outstanding command", 0, h.cmd);
			return -1;
		}
		return 0;
	}
	vfu_close_fds(fds, nf);
	if (type == VFU_F_COMMAND && (h.cmd == VFU_CMD_DMA_READ || h.cmd == VFU_CMD_DMA_WRITE)) {
		/* R5: no DMA path (and none while bus mastering is off): refused, logged once */
		if (__atomic_fetch_add(&s->dma_refused, 1, __ATOMIC_RELAXED) == 0)
			fprintf(stderr, "umpci: the device asked for DMA (%s): refused, the slot has no DMA path yet%s\n",
			    h.cmd == VFU_CMD_DMA_READ ? "read" : "write", s->cfg_cmd & 4 ? "" : " (bus mastering is off)");
		if (h.flags & VFU_F_NO_REPLY)
			return 0;
		const struct timespec rd = deadline_in(s->limit_ms ? s->limit_ms : UMPCI_ACCESS_LIMIT_MS);
		if (vfu_send(s, h.id, h.cmd, VFU_F_REPLY | VFU_F_ERROR, EPERM, NULL, 0, NULL, 0, NULL, 0, &rd) != 0) {
			slot_die(s, "reply to the device not sent by the deadline", 0, h.cmd);   /* R3 */
			return -1;
		}
		return 0;
	}
	slot_die(s, "unexpected command from the device", 0, h.cmd);
	return -1;
}

static void *vfu_reader(void *arg)
{
	struct umpci_slot *s = arg;

	for (;;) {
		struct pollfd p[2 + UMPCI_MAX_VECTORS];
		const uint32_t nv = __atomic_load_n(&s->virqs, __ATOMIC_ACQUIRE);
		p[0] = (struct pollfd){ .fd = s->vsock, .events = POLLIN };
		p[1] = (struct pollfd){ .fd = s->vwake, .events = POLLIN };
		for (uint32_t i = 0; i < nv; i++)
			p[2 + i] = (struct pollfd){ .fd = s->virqfd[i], .events = POLLIN };
		const int n = poll(p, 2 + nv, -1);
		if (n < 0 && errno == EINTR)
			continue;
		if (s->dead || n < 0)
			break;
		uint64_t c;
		if (p[1].revents & POLLIN)
			(void)!read(s->vwake, &c, sizeof(c));
		for (uint32_t i = 0; i < nv; i++)
			if ((p[2 + i].revents & POLLIN) && read(s->virqfd[i], &c, sizeof(c)) == sizeof(c))
				vfu_raise(s, i, c);
		int gone = 0;
		if (p[0].revents & (POLLIN | POLLHUP | POLLERR))
			gone = vfu_read_msg(s) != 0;
		while (!gone && s->vcarry)              /* bytes already here: no poll would report them */
			gone = vfu_read_msg(s) != 0;
		if (gone)
			break;
	}
#ifndef UMPCI_USE_HELPER
	/* standalone: the device is ended here, off the vCPUs; then the memory is emptied (in this order) */
	if (s->pid > 0) {
		kill(s->pid, SIGKILL);
		waitpid(s->pid, NULL, 0);
		s->pid = 0;
	}
	punch_memfd(s);
#endif
	return NULL;
}

/* buffers, the wake eventfd, the reader. 0 or -errno */
static int vfu_begin(struct umpci_slot *s)
{
	s->vbuf = malloc(VFU_MSG_MAX);
	s->vwake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (!s->vbuf || s->vwake < 0)
		return -ENOMEM;
	const int rc = pthread_create(&s->vreader, NULL, vfu_reader, s);
	if (rc != 0)
		return -rc;
	s->vreader_on = 1;
	return 0;
}

/* after the device is stopped (or the slot dead): the reader joined, every fd closed */
static void vfu_end(struct umpci_slot *s)
{
	if (s->vsock >= 0)
		shutdown(s->vsock, SHUT_RDWR);
	if (s->vreader_on) {
		const uint64_t one = 1;
		(void)!write(s->vwake, &one, sizeof(one));
		pthread_join(s->vreader, NULL);
		s->vreader_on = 0;
	}
	for (uint32_t i = 0; i < s->virqs; i++)
		close(s->virqfd[i]);
	s->virqs = 0;
	for (uint32_t i = 0; i < s->nioev; i++)
		close(s->ioev[i].fd);
	s->nioev = 0;
	if (s->vwake >= 0)
		close(s->vwake);
	s->vwake = -1;
	if (s->vsock >= 0)
		close(s->vsock);
	s->vsock = -1;
	free(s->vbuf);
	s->vbuf = NULL;
}

/* ---- the start ---- */
static uint32_t cfg32(const uint8_t *c, uint32_t off)
{
	uint32_t v;
	memcpy(&v, c + off, 4);
	return v;
}

/* the MSI-X capability: 1 and its fields if present (walk bounded, ids checked) */
static int find_msix(const uint8_t *c, uint32_t *nvec, uint32_t *tbar, uint32_t *toff, uint32_t *pbar, uint32_t *poff)
{
	if (!(c[6] & 0x10))
		return 0;
	uint32_t p = c[0x34] & 0xfc;
	for (int hops = 0; p >= 0x40 && p <= 0xf4 && hops < 48; hops++) {
		if (c[p] == 0x11) {
			uint16_t ctl;
			memcpy(&ctl, c + p + 2, 2);
			*nvec = (ctl & 0x7ffu) + 1;
			const uint32_t t = cfg32(c, p + 4), b = cfg32(c, p + 8);
			*tbar = t & 7;
			*toff = t & ~7u;
			*pbar = b & 7;
			*poff = b & ~7u;
			return 1;
		}
		p = c[p + 1] & 0xfc;
	}
	return 0;
}

static int map_memfd(struct umpci_slot *s, int memfd, uint64_t len, uint64_t off);

/* R8: guest RAM is given only to a vfio-user GPU device, as whole host pages of a file that holds them; otherwise the
   open is refused with one line */
static int ram_opts_ok(const struct umpci_slot *s, const struct umpci_open_opts *o)
{
	const uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
	struct stat st;
	const char *why = NULL;

	if (s->proto != UMPCI_PROTO_VFU || !s->gpu)
		why = "only for a vfio-user device with gpu=1";
	else if (o->ram_fd < 0 || fstat(o->ram_fd, &st) != 0 || !S_ISREG(st.st_mode))
		why = "no guest RAM file";
	else if ((o->ram_pa | o->ram_off | o->ram_len) & (pg - 1) || o->ram_pa + o->ram_len < o->ram_pa ||
	    o->ram_off + o->ram_len < o->ram_off || (uint64_t)st.st_size < o->ram_off + o->ram_len)
		why = "the range is not whole pages of the file";
	if (why)
		fprintf(stderr, "umpci: guest RAM for the device refused: %s; device not started\n", why);
	return why == NULL;
}

static int vfu_handshake(struct umpci_slot *s, const struct umpci_open_opts *o)
{
	const uint32_t start_ms = o ? o->start_ms : 0;
	const struct timespec dl = deadline_in(start_ms ? start_ms : VFU_START_MS_DEFAULT);
	const char *why = NULL;
	uint8_t rb[4096];                       /* the VERSION reply's capability text (room for long ones) */
	uint32_t rl = 0;
	int rc;

	/* VERSION */
	struct vfu_version v = { VFU_VERSION_MAJOR, VFU_VERSION_MINOR };
	rc = vfu_call(s, VFU_CMD_VERSION, 1, &v, sizeof(v), g_vfu_caps, sizeof(g_vfu_caps), NULL, 0, rb, sizeof(rb), &rl,
	    NULL, NULL, &dl, &why);
	if (rc != 0 || rl < sizeof(v)) {
		fprintf(stderr, "umpci: vfio-user: VERSION failed (%s)\n", rc == -EIO ? "refused" : why ? why : "short reply");
		return -EPROTO;
	}
	memcpy(&v, rb, sizeof(v));
	if (v.major != VFU_VERSION_MAJOR) {
		fprintf(stderr, "umpci: vfio-user: the device speaks version %u.%u, not %u.x\n", v.major, v.minor,
		    VFU_VERSION_MAJOR);
		return -EPROTO;
	}
	/* R8: guest RAM, before anything else of the device is asked (a device builds its GPU side with it) */
	if (o && o->ram_len) {
		struct vfu_dma_map m = { sizeof(m), VFU_DMA_READ_OK | VFU_DMA_WRITE_OK, o->ram_off, o->ram_pa, o->ram_len };
		const int fd = o->ram_fd;
		rc = vfu_call(s, VFU_CMD_DMA_MAP, 1, &m, sizeof(m), NULL, 0, &fd, 1, NULL, 0, &rl, NULL, NULL, &dl, &why);
		if (rc != 0) {
			fprintf(stderr, "umpci: vfio-user: DMA_MAP of guest RAM %s: device not started\n",
			    rc == -EIO ? "refused by the device (it takes no guest RAM)" : why ? why : "failed");
			return -EPROTO;
		}
		s->ram_given = o->ram_len;
	}
	/* GET_INFO */
	struct vfu_dev_info di = { sizeof(di), 0, 0, 0 };
	rc = vfu_call(s, VFU_CMD_DEVICE_GET_INFO, 1, &di, sizeof(di), NULL, 0, NULL, 0, &di, sizeof(di), &rl, NULL, NULL,
	    &dl, &why);
	if (rc != 0 || rl < sizeof(di) || !(di.flags & VFU_DEV_FLAG_PCI) || di.num_regions <= VFU_REGION_CONFIG) {
		fprintf(stderr, "umpci: vfio-user: GET_INFO failed or not a PCI device with config space\n");
		return -EPROTO;
	}
	/* config space, 256 bytes */
	struct vfu_region_access ra = { 0, VFU_REGION_CONFIG, 256 };
	rc = vfu_call(s, VFU_CMD_REGION_READ, 1, &ra, sizeof(ra), NULL, 0, NULL, 0, rb, sizeof(rb), &rl, NULL, NULL, &dl,
	    &why);
	if (rc != 0 || rl != sizeof(ra) + 256) {
		fprintf(stderr, "umpci: vfio-user: config space read failed\n");
		return -EPROTO;
	}
	uint8_t cfg[256];
	memcpy(cfg, rb + sizeof(ra), 256);
	struct umpci_hello *hh = &s->hello;
	memset(hh, 0, sizeof(*hh));
	hh->version = UMPCI_WIRE_VERSION;
	memcpy(&hh->vendor, cfg + 0, 2);
	memcpy(&hh->device, cfg + 2, 2);
	hh->class_rev = cfg32(cfg, 8);
	hh->memfd_bar = UMPCI_BARS;
	if ((cfg[0x0e] & 0x7f) != 0) {
		fprintf(stderr, "umpci: vfio-user: config header type %u is not a plain device\n", cfg[0x0e] & 0x7f);
		return -EPROTO;
	}
	s->cfg_cmd = (uint16_t)cfg32(cfg, 4);
	uint32_t nvec = 0, tbar = 0, toff = 0, pbar = 0, poff = 0;
	const int msix = find_msix(cfg, &nvec, &tbar, &toff, &pbar, &poff);
	if (msix && (nvec > UMPCI_MAX_VECTORS || tbar > 5 || pbar > 5)) {
		fprintf(stderr, "umpci: vfio-user: MSI-X with %u vectors or a table outside BARs 0-5: refused\n", nvec);
		return -EPROTO;
	}
	/* BARs */
	int mapfd[UMPCI_BARS];
	uint64_t mapoff[UMPCI_BARS];
	for (uint32_t b = 0; b < UMPCI_BARS; b++)
		mapfd[b] = -1;                  /* all before the loop: "fail" closes only fds we took */
	for (uint32_t b = 0; b < UMPCI_BARS; b++) {
		const uint32_t reg = cfg32(cfg, 0x10 + 4 * b);
		struct vfu_region_info ri = { sizeof(ri), 0, b, 0, 0, 0 };
		int rf[VFU_MAX_FDS], nrf = VFU_MAX_FDS;
		rc = vfu_call(s, VFU_CMD_DEVICE_GET_REGION_INFO, 1, &ri, sizeof(ri), NULL, 0, NULL, 0, &ri, sizeof(ri), &rl,
		    rf, &nrf, &dl, &why);
		if (rc != 0 || rl < sizeof(ri) || ri.index != b) {
			vfu_close_fds(rf, rc == 0 ? nrf : 0);
			fprintf(stderr, "umpci: vfio-user: region info for BAR%u failed\n", b);
			goto fail;
		}
		if (ri.size == 0) {
			vfu_close_fds(rf, nrf);
			continue;
		}
		if (reg & 1) {
			vfu_close_fds(rf, nrf);
			fprintf(stderr, "umpci: vfio-user: BAR%u is an I/O BAR: refused (not offered yet)\n", b);
			goto fail;
		}
		hh->bar_size[b] = ri.size;
		hh->bar_flags[b] = UMPCI_BAR_TRAP | ((reg & 8) ? UMPCI_BAR_PREF : 0) | (((reg >> 1) & 3) == 2 ? UMPCI_BAR_64 : 0);
		/* mapped only whole and at file offset 0: a region with capabilities may be partly mappable (sparse; not
		   parsed), and the guest's window maps the file from offset 0 (um_pcimem_attach). Otherwise it traps. */
		if ((ri.flags & VFU_REGION_MMAP) && nrf == 1 && !(ri.flags & VFU_REGION_CAPS) && ri.offset == 0) {
			mapfd[b] = rf[0];
			mapoff[b] = ri.offset;
		} else {
			if (ri.flags & VFU_REGION_MMAP)
				fprintf(stderr, "umpci: vfio-user: BAR%u is mappable but %s: it traps instead\n", b,
				    nrf != 1 ? "came with no fd or more than one" : (ri.flags & VFU_REGION_CAPS) ?
				    "only in parts (sparse, not parsed yet)" : "at a nonzero file offset");
			vfu_close_fds(rf, nrf);
		}
	}
	/* one memory BAR at most: the first mappable one that holds no MSI-X table; its fd must pass the seal rule */
	for (uint32_t b = 0; b < UMPCI_BARS; b++) {
		if (mapfd[b] < 0)
			continue;
		if (hh->memfd_bar == UMPCI_BARS && !(msix && (b == tbar || b == pbar))) {
			rc = map_memfd(s, mapfd[b], hh->bar_size[b], mapoff[b]);
			if (rc < 0)
				goto fail;
			hh->memfd_bar = b;
			hh->bar_flags[b] = (hh->bar_flags[b] & ~UMPCI_BAR_TRAP) | UMPCI_BAR_MEMORY;
		}
		close(mapfd[b]);
		mapfd[b] = -1;
	}
	if (msix) {
		hh->msix_vectors = nvec;
		s->msix_bar = tbar;
		s->msix_table_off = toff;
		s->msix_pba_bar = pbar;
		s->msix_pba_off = poff;
		s->msix_n = nvec;
		if (hh->bar_size[tbar] < (uint64_t)toff + 16ull * nvec ||
		    hh->bar_size[pbar] < (uint64_t)poff + 8ull * ((nvec + 63) / 64)) {
			fprintf(stderr, "umpci: vfio-user: the MSI-X table or PBA lies outside its BAR\n");
			return -EPROTO;
		}
	}
	if (!hello_ok(hh)) {
		fprintf(stderr, "umpci: vfio-user: the device's BARs are out of the slot's rules\n");
		return -EPROTO;
	}
	if (s->gpu && hh->vendor == DUMMY_VENDOR && hh->device == DUMMY_DEVICE) {
		fprintf(stderr, "umpci: device refused (gpu=1 is for the real GPU device only, not the dummy device)\n");
		return -EPROTO;
	}
	/* interrupts: MSI-X, else one MSI vector */
	const uint32_t index = msix ? VFU_IRQ_MSIX : VFU_IRQ_MSI;
	struct vfu_irq_info ii = { sizeof(ii), 0, index, 0 };
	rc = vfu_call(s, VFU_CMD_DEVICE_GET_IRQ_INFO, 1, &ii, sizeof(ii), NULL, 0, NULL, 0, &ii, sizeof(ii), &rl, NULL,
	    NULL, &dl, &why);
	const uint32_t want = msix ? nvec : 1;
	if (rc != 0 || rl < sizeof(ii) || !(ii.flags & VFU_IRQ_INFO_EVENTFD) || ii.count < want) {
		if (msix || (rc == 0 && ii.count != 0)) {
			fprintf(stderr, "umpci: vfio-user: the device offers no eventfd interrupts for its %u vector(s)\n", want);
			return -EPROTO;
		}
	} else {
		for (uint32_t i = 0; i < want; i++) {
			s->virqfd[i] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
			if (s->virqfd[i] < 0) {
				for (uint32_t k = 0; k < i; k++)
					close(s->virqfd[k]);
				return -errno;
			}
		}
		for (uint32_t st = 0; st < want; st += VFU_MAX_FDS) {
			const uint32_t cnt = want - st < VFU_MAX_FDS ? want - st : VFU_MAX_FDS;
			struct vfu_irq_set is = { sizeof(is), VFU_IRQ_SET_DATA_EVENTFD | VFU_IRQ_SET_ACTION_TRIGGER, index, st,
				cnt };
			rc = vfu_call(s, VFU_CMD_DEVICE_SET_IRQS, 1, &is, sizeof(is), NULL, 0, s->virqfd + st, (int)cnt, NULL, 0,
			    &rl, NULL, NULL, &dl, &why);
			if (rc != 0) {
				for (uint32_t k = 0; k < want; k++)
					close(s->virqfd[k]);
				fprintf(stderr, "umpci: vfio-user: SET_IRQS failed\n");
				return -EPROTO;
			}
		}
		__atomic_store_n(&s->virqs, want, __ATOMIC_RELEASE);
		const uint64_t one = 1;
		(void)!write(s->vwake, &one, sizeof(one));      /* the reader polls them from now on */
	}
	/* ioeventfds for the trapped BARs (a device may offer none) */
	for (uint32_t b = 0; b < UMPCI_BARS; b++) {
		if (!(hh->bar_flags[b] & UMPCI_BAR_TRAP))
			continue;
		struct { struct vfu_region_io_fds_req q; struct vfu_ioeventfd e[VFU_MAX_FDS]; } io;
		memset(&io, 0, sizeof(io));
		io.q = (struct vfu_region_io_fds_req){ sizeof(io), 0, b, 0 };
		int rf[VFU_MAX_FDS], nrf = VFU_MAX_FDS;
		rc = vfu_call(s, VFU_CMD_DEVICE_GET_REGION_IO_FDS, 1, &io.q, sizeof(io.q), NULL, 0, NULL, 0, &io, sizeof(io),
		    &rl, rf, &nrf, &dl, &why);
		if (rc == -EIO)
			continue;               /* none for this BAR */
		if (rc != 0) {
			fprintf(stderr, "umpci: vfio-user: GET_REGION_IO_FDS failed (%s)\n", why ? why : "?");
			return -EPROTO;
		}
		const uint32_t ne = rl >= sizeof(io.q) ? (rl - (uint32_t)sizeof(io.q)) / (uint32_t)sizeof(io.e[0]) : 0;
		for (uint32_t i = 0; i < ne && i < io.q.count; i++) {
			const struct vfu_ioeventfd *e = &io.e[i];
			const int ok = e->type == VFU_IOFD_TYPE_IOEVENTFD && !(e->flags & ~VFU_IOFD_DATAMATCH) &&
			    e->fd_index < (uint32_t)nrf && (e->size == 1 || e->size == 2 || e->size == 4 || e->size == 8) &&
			    e->offset < hh->bar_size[b] && e->size <= hh->bar_size[b] - e->offset && !(e->offset & (e->size - 1)) &&
			    s->nioev < UMPCI_VFU_MAX_IOEV;
			if (!ok)
				continue;
			const int fd = fcntl(rf[e->fd_index], F_DUPFD_CLOEXEC, 3);
			if (fd < 0)
				continue;
			if (!vfu_is_eventfd(fd)) {
				fprintf(stderr, "umpci: vfio-user: device refused (BAR%u's ioeventfd is not an eventfd)\n", b);
				close(fd);
				vfu_close_fds(rf, nrf);
				return -EPROTO;
			}
			(void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);   /* R4 */
			s->ioev[s->nioev++] = (struct umpci_ioev){ .bar = b, .size = (uint32_t)e->size, .off = e->offset,
				.datamatch = !!(e->flags & VFU_IOFD_DATAMATCH), .data = e->datamatch, .fd = fd };
		}
		vfu_close_fds(rf, nrf);
	}
	fprintf(stderr, "umpci: vfio-user %u.%u: %04x:%04x, %u vector(s), %u ioeventfd(s), memory BAR %s\n", v.major,
	    v.minor, hh->vendor, hh->device, s->virqs, s->nioev, hh->memfd_bar < UMPCI_BARS ? "mapped" : "none");
	return 0;
fail:
	for (uint32_t b = 0; b < UMPCI_BARS; b++)
		if (mapfd[b] >= 0)
			close(mapfd[b]);
	return -EPROTO;
}

/* ---- accesses ---- */
/* the MSI-X table and PBA, emulated here (never sent): 1 when the access was one of them */
static int vfu_msix_local(struct umpci_slot *s, const struct umpci_msg *m, uint64_t *val)
{
	if (!s->msix_n)
		return 0;
	const uint64_t tend = s->msix_table_off + 16ull * s->msix_n,
	    pend = s->msix_pba_off + 8ull * ((s->msix_n + 63) / 64);
	if (m->bar == s->msix_bar && m->off >= s->msix_table_off && m->off < tend) {
		const uint64_t w = (m->off - s->msix_table_off) / 4;
		if ((m->size != 4 && m->size != 8) || (m->off & (m->size - 1)))
			return 1;               /* not a dword or qword: dropped, reads give zero */
		if (m->type == UMPCI_WRITE) {
			__atomic_store_n(&s->msix_tab[w], (uint32_t)m->val, __ATOMIC_RELAXED);
			if (m->size == 8)
				__atomic_store_n(&s->msix_tab[w + 1], (uint32_t)(m->val >> 32), __ATOMIC_RELAXED);
		} else if (val) {
			*val = __atomic_load_n(&s->msix_tab[w], __ATOMIC_RELAXED);
			if (m->size == 8)
				*val |= (uint64_t)__atomic_load_n(&s->msix_tab[w + 1], __ATOMIC_RELAXED) << 32;
		}
		return 1;
	}
	if (m->bar == s->msix_pba_bar && m->off >= s->msix_pba_off && m->off < pend) {
		if (m->type != UMPCI_WRITE && val) {
			const uint64_t sh = (m->off - s->msix_pba_off) * 8;
			const uint64_t p = __atomic_load_n(&s->pending, __ATOMIC_RELAXED);
			*val = sh < 64 ? p >> sh : 0;
		}
		return 1;
	}
	return 0;
}

static int vfu_ioev_match(const struct umpci_slot *s, const struct umpci_msg *m)
{
	for (uint32_t i = 0; i < s->nioev; i++) {
		const struct umpci_ioev *e = &s->ioev[i];
		if (e->bar == m->bar && e->off == m->off && e->size == m->size &&
		    (!e->datamatch || e->data == (m->val & ones(m->size))))
			return e->fd;
	}
	return -1;
}

static int vfu_access(struct umpci_slot *s, struct umpci_msg *m, int wait, uint64_t *val)
{
	if (s->dead)
		return -1;
	if (val)
		*val = 0;
	if (vfu_msix_local(s, m, val))
		return 0;
	uint64_t t0, t1;
	if (turn_take(s, &t0, &t1) != 0)
		return -1;
	const struct timespec dl = deadline_in(s->limit_ms ? s->limit_ms : UMPCI_ACCESS_LIMIT_MS);
	const char *why = NULL;
	struct vfu_region_access a = { m->off, m->bar, m->size };
	if (m->type == UMPCI_WRITE) {
		const int fd = wait ? -1 : vfu_ioev_match(s, m);
		int done = 0;
		if (fd >= 0) {
			const uint64_t ps = __atomic_load_n(&s->posted_seq, __ATOMIC_ACQUIRE),
			    rs = __atomic_load_n(&s->replied_seq, __ATOMIC_ACQUIRE);
			if (ps == 0 || rs > ps) {       /* R1: nothing posted is unanswered */
				const uint64_t one = 1;
				__atomic_thread_fence(__ATOMIC_SEQ_CST);
				const ssize_t r = write(fd, &one, sizeof(one));
				done = r == (ssize_t)sizeof(one) || (r < 0 && errno == EAGAIN);  /* R4 */
			}
			__atomic_fetch_add(done ? &s->db_eventfd : &s->db_msg, 1, __ATOMIC_RELAXED);
		}
		if (!done) {
			struct vfu_region_access ack;   /* a waited write's reply echoes offset, region, count */
			const int rc = vfu_call(s, VFU_CMD_REGION_WRITE, wait, &a, sizeof(a), &m->val, m->size, NULL, 0, &ack,
			    sizeof(ack), NULL, NULL, NULL, &dl, &why);
			(void)rc;               /* an error reply to a waited write: the device refused it; the slot lives */
		}
	} else {
		struct { struct vfu_region_access a; uint64_t v; } rep;
		uint32_t rl = 0;
		const int rc = vfu_call(s, VFU_CMD_REGION_READ, 1, &a, sizeof(a), NULL, 0, NULL, 0, &rep, sizeof(rep), &rl,
		    NULL, NULL, &dl, &why);
		if (rc == 0 && (rl != sizeof(a) + m->size || rep.a.count != m->size))
			why = "read reply of the wrong length";
		else if (rc == 0 && val)
			*val = rep.v & ones(m->size);
		else if (rc == -EIO && val)
			*val = ones(m->size);   /* the device refused the read: all-ones, the slot lives */
	}
	turn_give(s, why, m->bar, m->off, t0, t1);
	return why ? -1 : 0;
}

int64_t umpci_cfg_read(struct umpci_slot *s, uint32_t off, uint32_t size, uint64_t *val)
{
	struct umpci_msg m = { .type = UMPCI_READ, .bar = VFU_REGION_CONFIG, .off = off, .size = size };
	*val = ones(size);
	if (s->proto != UMPCI_PROTO_VFU)
		return -ENOTSUP;
	if ((size != 1 && size != 2 && size != 4) || off >= 256 || size > 256 - off)
		return -EINVAL;
	if (vfu_access(s, &m, 1, val) != 0) {
		*val = ones(size);              /* died during the access: all-ones, as for a BAR read */
		return -UMPCI_ENXIO;
	}
	return 0;
}

int64_t umpci_cfg_write(struct umpci_slot *s, uint32_t off, uint32_t size, uint64_t val)
{
	struct umpci_msg m = { .type = UMPCI_WRITE, .bar = VFU_REGION_CONFIG, .off = off, .size = size, .val = val };
	if (s->proto != UMPCI_PROTO_VFU)
		return -ENOTSUP;
	if ((size != 1 && size != 2 && size != 4) || off >= 256 || size > 256 - off)
		return -EINVAL;
	if (off <= 4 && off + size > 4)
		__atomic_store_n(&s->cfg_cmd, (uint16_t)(val >> (8 * (4 - off))), __ATOMIC_RELAXED);  /* bus master: R5 */
	return vfu_access(s, &m, 1, NULL) != 0 ? -UMPCI_ENXIO : 0;  /* config writes wait for their reply */
}

int64_t umpci_reset(struct umpci_slot *s)
{
	if (s->proto != UMPCI_PROTO_VFU)
		return -ENOTSUP;
	uint64_t t0, t1;
	if (s->dead || turn_take(s, &t0, &t1) != 0)
		return -UMPCI_ENXIO;
	const struct timespec dl = deadline_in(VFU_RESET_MS);
	const char *why = NULL;
	const int rc = vfu_call(s, VFU_CMD_DEVICE_RESET, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, NULL, NULL, &dl, &why);
	if (why && strcmp(why, "no answer by the deadline") == 0)
		why = "device reset not done within 2000 ms";   /* R7 */
	turn_give(s, why, 0, 0, t0, t1);
	return why ? -UMPCI_ENXIO : rc == -EIO ? -EIO : 0;
}
