/* A small vfio-user device server (vfu_server.h), written from the public protocol specification only.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include "vfu_server.h"

#define CFG_CAP_MSIX 0x40u

/* irqfd[] and irqs_dropped: vfu_irq may run on any thread of the device (a library's own); SET_IRQS replaces and
   closes eventfds on the server thread. Both under this lock, so no raise writes to a closed (maybe reused) fd. */
static pthread_mutex_t g_irq_lock = PTHREAD_MUTEX_INITIALIZER;

static const char g_caps[] = "{\"capabilities\":{\"max_msg_fds\":8,\"max_data_xfer_size\":1048576}}";

static int send_all(struct vfu_dev *d, const struct vfu_hdr *h, const void *a, size_t alen, const void *b, size_t blen,
    const int *fds, int nfds)
{
	struct iovec iov[3] = { { (void *)h, sizeof(*h) }, { (void *)a, alen }, { (void *)b, blen } };
	char cbuf[CMSG_SPACE(sizeof(int) * VFU_MAX_FDS)];
	struct msghdr mh = { .msg_iov = iov, .msg_iovlen = 3 };
	size_t left = sizeof(*h) + alen + blen;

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
	while (left > 0) {
		const ssize_t n = sendmsg(d->sock, &mh, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		left -= (size_t)n;
		mh.msg_control = NULL;          /* the fds went with the first byte */
		mh.msg_controllen = 0;
		for (size_t k = (size_t)n; k > 0;) {
			const size_t t = k < mh.msg_iov->iov_len ? k : mh.msg_iov->iov_len;
			mh.msg_iov->iov_base = (char *)mh.msg_iov->iov_base + t;
			mh.msg_iov->iov_len -= t;
			k -= t;
			if (mh.msg_iov->iov_len == 0 && mh.msg_iovlen > 1) {
				mh.msg_iov++;
				mh.msg_iovlen--;
			}
		}
	}
	return 0;
}

static int reply(struct vfu_dev *d, const struct vfu_hdr *req, const void *a, size_t alen, const void *b, size_t blen,
    const int *fds, int nfds)
{
	if (req->flags & VFU_F_NO_REPLY)
		return 0;
	struct vfu_hdr h = { .id = req->id, .cmd = req->cmd, .size = (uint32_t)(sizeof(h) + alen + blen),
		.flags = VFU_F_REPLY };
	return send_all(d, &h, a, alen, b, blen, fds, nfds);
}

static int reply_err(struct vfu_dev *d, const struct vfu_hdr *req, int err)
{
	struct vfu_hdr h = { .id = req->id, .cmd = req->cmd, .size = sizeof(h), .flags = VFU_F_REPLY | VFU_F_ERROR,
		.error = (uint32_t)err };
	if (req->flags & VFU_F_NO_REPLY)
		return 0;
	return send_all(d, &h, NULL, 0, NULL, 0, NULL, 0);
}

/* ---- config space ---- */
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static uint32_t bar_reg(const struct vfu_dev *d, uint32_t i)
{
	/* the upper half of a 64-bit BAR */
	if (i > 0 && (d->bar[i - 1].pci_flags & 0x4) && d->bar[i - 1].size) {
		const uint64_t mask = ~(d->bar[i - 1].size - 1);
		return d->bar_probe[i] & (uint32_t)(mask >> 32);
	}
	if (!d->bar[i].size)
		return 0;
	return (d->bar_probe[i] & (uint32_t)~(d->bar[i].size - 1)) | (d->bar[i].pci_flags & 0xc);
}

static void cfg_view(const struct vfu_dev *d, uint8_t *v)
{
	memcpy(v, d->cfg, 256);
	for (uint32_t i = 0; i < 6; i++)
		put32(v + 0x10 + 4 * i, bar_reg(d, i));
}

static void cfg_write(struct vfu_dev *d, uint64_t off, uint32_t size, uint64_t val)
{
	if (off >= 0x10 && off < 0x28 && size == 4 && !(off & 3)) {
		d->bar_probe[(off - 0x10) / 4] = (uint32_t)val;
	} else if (off == 4 && (size == 2 || size == 4)) {
		put16(d->cfg + 4, (uint16_t)(val & 0x0547));    /* io, memory, bus master, parity, SERR, INTx disable */
	} else if (d->msix_vectors && (off == CFG_CAP_MSIX + 2 || off == CFG_CAP_MSIX) && (size == 2 || size == 4)) {
		const uint16_t v = (uint16_t)(off == CFG_CAP_MSIX ? val >> 16 : val);
		uint16_t ctl;
		memcpy(&ctl, d->cfg + CFG_CAP_MSIX + 2, 2);
		ctl = (uint16_t)((ctl & 0x3fff) | (v & 0xc000));  /* enable, function mask */
		put16(d->cfg + CFG_CAP_MSIX + 2, ctl);
	}
}

int vfu_init(struct vfu_dev *d)
{
	memset(d->cfg, 0, sizeof(d->cfg));
	memset(d->bar_probe, 0, sizeof(d->bar_probe));
	put16(d->cfg + 0x00, d->vendor);
	put16(d->cfg + 0x02, d->device);
	put32(d->cfg + 0x08, d->class_rev);
	put16(d->cfg + 0x2c, d->vendor);
	put16(d->cfg + 0x2e, d->device);
	if (d->msix_vectors) {
		if (d->msix_vectors > VFU_SRV_MAX_VEC || d->msix_bar > 5)
			return -EINVAL;
		put16(d->cfg + 0x06, 0x0010);           /* capability list */
		d->cfg[0x34] = CFG_CAP_MSIX;
		d->cfg[CFG_CAP_MSIX] = 0x11;
		put16(d->cfg + CFG_CAP_MSIX + 2, (uint16_t)(d->msix_vectors - 1));
		put32(d->cfg + CFG_CAP_MSIX + 4, d->msix_table_off | d->msix_bar);
		put32(d->cfg + CFG_CAP_MSIX + 8, d->msix_pba_off | d->msix_bar);
	}
	for (uint32_t i = 0; i < VFU_SRV_MAX_VEC; i++)
		d->irqfd[i] = -1;
	d->irq_index = d->msix_vectors ? VFU_IRQ_MSIX : VFU_IRQ_MSI;
	for (uint32_t i = 0; i < d->nioev; i++) {
		d->ioev[i].fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
		if (d->ioev[i].fd < 0)
			return -errno;
	}
	return 0;
}

int vfu_irq(struct vfu_dev *d, uint32_t v)
{
	const uint64_t one = 1;
	int rc;
	pthread_mutex_lock(&g_irq_lock);
	if (v >= VFU_SRV_MAX_VEC || d->irqfd[v] < 0) {
		d->irqs_dropped++;
		rc = -1;
	} else {
		/* the device's memory stores before this interrupt are visible to whoever takes it */
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		rc = write(d->irqfd[v], &one, sizeof(one)) == sizeof(one) || errno == EAGAIN ? 0 : -1;
	}
	pthread_mutex_unlock(&g_irq_lock);
	return rc;
}

/* ---- region access ---- */
static uint32_t chunk(uint64_t off, uint64_t left)
{
	for (uint32_t s = 8; s > 1; s >>= 1)
		if (!(off & (s - 1)) && left >= s)
			return s;
	return 1;
}

static int region_rw(struct vfu_dev *d, int write, uint32_t region, uint64_t off, uint32_t count, uint8_t *data)
{
	if (region == VFU_REGION_CONFIG) {
		if (off > 256 || count > 256 - off)
			return -EINVAL;
		if (!write) {
			uint8_t v[256];
			cfg_view(d, v);
			memcpy(data, v + off, count);
			return 0;
		}
		uint64_t val = 0;
		if (count > 8)
			return -EINVAL;
		memcpy(&val, data, count);
		cfg_write(d, off, count, val);
		return 0;
	}
	if (region > 5 || !d->bar[region].size || off > d->bar[region].size || count > d->bar[region].size - off)
		return -EINVAL;
	const struct vfu_bar *b = &d->bar[region];
	for (uint64_t done = 0; done < count;) {
		const uint32_t s = chunk(off + done, count - done);
		uint64_t v = 0;
		if (write) {
			memcpy(&v, data + done, s);
			if (b->write)
				b->write(d, region, off + done, s, v);
		} else {
			v = b->read ? b->read(d, region, off + done, s) : 0;
			memcpy(data + done, &v, s);
		}
		done += s;
	}
	return 0;
}

/* ---- one message ---- */
static uint8_t g_buf[VFU_MSG_MAX], g_out[VFU_MAX_XFER];
#define VFU_SRV_STG 4096u
static uint8_t g_stg[VFU_SRV_STG];      /* one bounded recvmsg per readable socket (see vfu_read_batch) */

/* reads exactly n bytes; fds that come with them are kept (up to VFU_MAX_FDS), others closed. 0, 1 on EOF at the
   start, -1 otherwise */
static int read_n(struct vfu_dev *d, uint8_t *p, size_t n, int *fds, int *nfds)
{
	size_t got = 0;
	while (got < n) {
		char cbuf[CMSG_SPACE(sizeof(int) * VFU_MAX_FDS)];
		struct iovec iov = { p + got, n - got };
		struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
		const ssize_t r = recvmsg(d->sock, &mh, MSG_CMSG_CLOEXEC);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0)
			return -1;              /* the control buffer is not filled in then (lockcut) */
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
			if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
				continue;
			const int k = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
			for (int i = 0; i < k; i++) {
				int fd;
				memcpy(&fd, CMSG_DATA(c) + sizeof(int) * (size_t)i, sizeof(int));
				if (*nfds < VFU_MAX_FDS)
					fds[(*nfds)++] = fd;
				else
					close(fd);
			}
		}
		if (r == 0)
			return got == 0 ? 1 : -1;
		if (r < 0)
			return -1;
		got += (size_t)r;
	}
	return 0;
}

static void close_fds(int *fds, int n)
{
	for (int i = 0; i < n; i++)
		if (fds[i] >= 0)
			close(fds[i]);
}

static int set_irqs(struct vfu_dev *d, const struct vfu_hdr *h, const uint8_t *body, uint32_t blen, int *fds,
    int *nfds)
{
	struct vfu_irq_set s;
	if (blen < sizeof(s))
		return -EINVAL;
	memcpy(&s, body, sizeof(s));
	const uint32_t nv = d->msix_vectors ? d->msix_vectors : 1;
	if (s.flags & (VFU_IRQ_SET_ACTION_MASK | VFU_IRQ_SET_ACTION_UNMASK))
		return 0;                       /* masking is the client's (it emulates the table) */
	if (s.index != d->irq_index)
		return s.count == 0 ? 0 : -EINVAL;
	if ((s.flags & VFU_IRQ_SET_DATA_NONE) && s.count == 0) {
		pthread_mutex_lock(&g_irq_lock);
		for (uint32_t i = 0; i < nv; i++) {
			if (d->irqfd[i] >= 0)
				close(d->irqfd[i]);
			d->irqfd[i] = -1;
		}
		pthread_mutex_unlock(&g_irq_lock);
		return 0;
	}
	if (!(s.flags & VFU_IRQ_SET_DATA_EVENTFD) || !(s.flags & VFU_IRQ_SET_ACTION_TRIGGER) || s.start > nv ||
	    s.count > nv - s.start || (int)s.count != *nfds)
		return -EINVAL;
	pthread_mutex_lock(&g_irq_lock);
	for (uint32_t i = 0; i < s.count; i++) {
		if (d->irqfd[s.start + i] >= 0)
			close(d->irqfd[s.start + i]);
		d->irqfd[s.start + i] = fds[i];
		fds[i] = -1;
	}
	pthread_mutex_unlock(&g_irq_lock);
	(void)h;
	*nfds = 0;
	return 0;
}

static int handle(struct vfu_dev *d, const struct vfu_hdr *h, uint8_t *body, uint32_t blen, int *fds, int *nfds)
{
	switch (h->cmd) {
	case VFU_CMD_VERSION: {
		struct vfu_version v;
		if (blen < sizeof(v))
			return reply_err(d, h, EINVAL);
		memcpy(&v, body, sizeof(v));
		if (v.major != VFU_VERSION_MAJOR)
			return reply_err(d, h, ENOTSUP);
		v.minor = v.minor < VFU_VERSION_MINOR ? v.minor : VFU_VERSION_MINOR;
		return reply(d, h, &v, sizeof(v), g_caps, sizeof(g_caps), NULL, 0);
	}
	case VFU_CMD_DEVICE_GET_INFO: {
		struct vfu_dev_info i = { sizeof(i), VFU_DEV_FLAG_PCI | VFU_DEV_FLAG_RESET, VFU_REGIONS, VFU_IRQS };
		return reply(d, h, &i, sizeof(i), NULL, 0, NULL, 0);
	}
	case VFU_CMD_DEVICE_GET_REGION_INFO: {
		struct vfu_region_info r;
		if (blen < sizeof(r))
			return reply_err(d, h, EINVAL);
		memcpy(&r, body, sizeof(r));
		if (r.index >= VFU_REGIONS)
			return reply_err(d, h, EINVAL);
		r.argsz = sizeof(r);
		r.cap_offset = 0;
		r.offset = 0;
		r.flags = 0;
		r.size = 0;
		int fd = -1;
		if (r.index == VFU_REGION_CONFIG) {
			r.size = 256;
			r.flags = VFU_REGION_READ | VFU_REGION_WRITE;
		} else if (r.index < 6 && d->bar[r.index].size) {
			r.size = d->bar[r.index].size;
			r.flags = VFU_REGION_READ | VFU_REGION_WRITE;
			if (d->bar[r.index].fd >= 0) {
				r.flags |= VFU_REGION_MMAP;
				r.offset = d->bar[r.index].fd_offset;
				fd = d->bar[r.index].fd;
			}
		}
		return reply(d, h, &r, sizeof(r), NULL, 0, fd >= 0 ? &fd : NULL, fd >= 0);
	}
	case VFU_CMD_DEVICE_GET_REGION_IO_FDS: {
		struct vfu_region_io_fds_req q;
		struct vfu_ioeventfd e[VFU_SRV_MAX_IOEV];
		int efd[VFU_SRV_MAX_IOEV];
		uint32_t n = 0;
		if (blen < sizeof(q))
			return reply_err(d, h, EINVAL);
		memcpy(&q, body, sizeof(q));
		if (q.index >= VFU_REGIONS)
			return reply_err(d, h, EINVAL);
		for (uint32_t i = 0; i < d->nioev; i++) {
			if (d->ioev[i].bar != q.index)
				continue;
			e[n] = (struct vfu_ioeventfd){ .offset = d->ioev[i].off, .size = d->ioev[i].size, .fd_index = n,
				.type = VFU_IOFD_TYPE_IOEVENTFD, .flags = d->ioev[i].datamatch ? VFU_IOFD_DATAMATCH : 0,
				.datamatch = d->ioev[i].data };
			efd[n++] = d->ioev[i].fd;
		}
		const uint32_t need = (uint32_t)(sizeof(q) + n * sizeof(e[0]));
		const int fit = q.argsz >= need;
		q.argsz = need;
		q.count = n;
		q.flags = 0;
		return reply(d, h, &q, sizeof(q), fit ? e : NULL, fit ? n * sizeof(e[0]) : 0, fit ? efd : NULL,
		    fit ? (int)n : 0);
	}
	case VFU_CMD_DEVICE_GET_IRQ_INFO: {
		struct vfu_irq_info i;
		if (blen < sizeof(i))
			return reply_err(d, h, EINVAL);
		memcpy(&i, body, sizeof(i));
		if (i.index >= VFU_IRQS)
			return reply_err(d, h, EINVAL);
		i.argsz = sizeof(i);
		i.flags = VFU_IRQ_INFO_EVENTFD | VFU_IRQ_INFO_NORESIZE;
		i.count = i.index == d->irq_index ? (d->msix_vectors ? d->msix_vectors : 1) : 0;
		return reply(d, h, &i, sizeof(i), NULL, 0, NULL, 0);
	}
	case VFU_CMD_DEVICE_SET_IRQS: {
		const int rc = set_irqs(d, h, body, blen, fds, nfds);
		return rc ? reply_err(d, h, -rc) : reply(d, h, NULL, 0, NULL, 0, NULL, 0);
	}
	case VFU_CMD_REGION_READ: {
		struct vfu_region_access a;
		if (blen < sizeof(a))
			return reply_err(d, h, EINVAL);
		memcpy(&a, body, sizeof(a));
		if (a.count > VFU_MAX_XFER)
			return reply_err(d, h, EINVAL);
		const int rc = region_rw(d, 0, a.region, a.offset, a.count, g_out);
		return rc ? reply_err(d, h, -rc) : reply(d, h, &a, sizeof(a), g_out, a.count, NULL, 0);
	}
	case VFU_CMD_REGION_WRITE: {
		struct vfu_region_access a;
		if (blen < sizeof(a))
			return reply_err(d, h, EINVAL);
		memcpy(&a, body, sizeof(a));
		if (a.count != blen - sizeof(a))
			return reply_err(d, h, EINVAL);
		const int rc = region_rw(d, 1, a.region, a.offset, a.count, body + sizeof(a));
		a.count = rc ? 0 : a.count;
		return rc ? reply_err(d, h, -rc) : reply(d, h, &a, sizeof(a), NULL, 0, NULL, 0);
	}
	case VFU_CMD_DEVICE_RESET:
		if (d->reset)
			d->reset(d);
		return reply(d, h, NULL, 0, NULL, 0, NULL, 0);
	case VFU_CMD_DMA_MAP:
	case VFU_CMD_DMA_UNMAP:
		return reply_err(d, h, ENOTSUP);
	default:
		return reply_err(d, h, ENOSYS);
	}
}

/* One command message, exactly (before vfu_run the client sends each command in one sendmsg and waits for its
   reply, so nothing follows it in the stream yet). 0, or -1 (end, error, past wait_ms, a size out of range) */
static int read_one(struct vfu_dev *d, struct vfu_hdr *h, uint32_t *blen, int *fds, int *nfds, int wait_ms)
{
	struct pollfd p = { .fd = d->sock, .events = POLLIN };
	if (poll(&p, 1, wait_ms) != 1 || read_n(d, (uint8_t *)h, sizeof(*h), fds, nfds) != 0)
		return -1;
	if (h->size < sizeof(*h) || h->size > VFU_MSG_MAX || (h->flags & VFU_F_TYPE_MASK) != VFU_F_COMMAND)
		return -1;
	*blen = h->size - (uint32_t)sizeof(*h);
	return *blen == 0 || read_n(d, g_buf, *blen, fds, nfds) == 0 ? 0 : -1;
}

int vfu_take_dma(struct vfu_dev *d, struct vfu_dma *m, int wait_ms)
{
	struct vfu_hdr h;
	uint32_t blen = 0;
	int fds[VFU_MAX_FDS], nfds = 0;

	/* VERSION, answered as vfu_run does */
	if (read_one(d, &h, &blen, fds, &nfds, wait_ms) != 0 || h.cmd != VFU_CMD_VERSION) {
		close_fds(fds, nfds);
		return -EPROTO;
	}
	const int vr = handle(d, &h, g_buf, blen, fds, &nfds);
	close_fds(fds, nfds);
	nfds = 0;
	if (vr != 0)
		return -EPROTO;
	/* then the DMA_MAP */
	if (read_one(d, &h, &blen, fds, &nfds, wait_ms) != 0) {
		close_fds(fds, nfds);
		return -EPROTO;
	}
	struct vfu_dma_map q;
	struct stat st;
	const uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
	int ok = h.cmd == VFU_CMD_DMA_MAP && blen >= sizeof(q) && nfds == 1;
	if (ok) {
		memcpy(&q, g_buf, sizeof(q));
		ok = q.argsz >= sizeof(q) && q.flags == (VFU_DMA_READ_OK | VFU_DMA_WRITE_OK) && q.size != 0 &&
		    !((q.address | q.offset | q.size) & (pg - 1)) && q.address + q.size > q.address &&
		    q.offset + q.size > q.offset && fstat(fds[0], &st) == 0 && S_ISREG(st.st_mode) &&
		    (uint64_t)st.st_size >= q.offset + q.size;
	}
	if (!ok) {
		(void)reply_err(d, &h, EINVAL);
		close_fds(fds, nfds);
		return -EPROTO;
	}
	if (reply(d, &h, NULL, 0, NULL, 0, NULL, 0) != 0) {
		close_fds(fds, nfds);
		return -EPIPE;
	}
	*m = (struct vfu_dma){ .fd = fds[0], .flags = q.flags, .address = q.address, .size = q.size,
		.offset = q.offset };
	return 0;
}

/*
 * One read at a time (the client side has the same rule for replies): when poll reports the socket, ONE recvmsg of
 * up to VFU_SRV_STG bytes, then every whole message in it is handled in order; a message the read ends inside is
 * completed with exact reads (read_n) and handled too. So each call consumes whole messages only, nothing is carried
 * to the next poll, and an ioeventfd signal is never handled before a message the client sent ahead of it.
 * Fds: Linux ends a stream read right after the data of a write that carried fds (unix_stream_read_generic), and the
 * client sends each message with one sendmsg, so fds that come with a read belong to the message holding the read's
 * last byte. That message gets them; any it does not take are closed after it. 0 ok, 1 EOF, <0 error.
 */
static int vfu_read_batch(struct vfu_dev *d)
{
	int fds[VFU_MAX_FDS], nfds = 0, none = 0;
	char cbuf[CMSG_SPACE(sizeof(int) * VFU_MAX_FDS)];
	struct iovec iov = { g_stg, sizeof(g_stg) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
	const ssize_t r = recvmsg(d->sock, &mh, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
	if (r < 0)
		return errno == EINTR || errno == EAGAIN ? 0 : -EPROTO;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
			continue;
		const int k = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		for (int i = 0; i < k; i++) {
			int fd;
			memcpy(&fd, CMSG_DATA(c) + sizeof(int) * (size_t)i, sizeof(int));
			if (nfds < VFU_MAX_FDS)
				fds[nfds++] = fd;
			else
				close(fd);
		}
	}
	if (r == 0) {
		close_fds(fds, nfds);
		return 1;
	}
	const size_t len = (size_t)r;
	size_t pos = 0;
	while (pos < len) {
		struct vfu_hdr h;
		const size_t have = len - pos;
		int whole = 0;
		if (have < sizeof(h)) {                /* the read ends inside a header: the rest exactly */
			memcpy(&h, g_stg + pos, have);
			if (read_n(d, (uint8_t *)&h + have, sizeof(h) - have, fds, &nfds) != 0)
				goto bad;
		} else {
			memcpy(&h, g_stg + pos, sizeof(h));
		}
		if (h.size < sizeof(h) || h.size > VFU_MSG_MAX || (h.flags & VFU_F_TYPE_MASK) != VFU_F_COMMAND)
			goto bad;
		const uint32_t blen = h.size - (uint32_t)sizeof(h);
		uint8_t *body;
		if (have >= h.size) {
			body = g_stg + pos + sizeof(h);       /* whole in this read */
			whole = 1;
		} else {                                /* the read ends inside it: copy what came, read the rest exactly */
			const size_t got = have > sizeof(h) ? have - sizeof(h) : 0;
			memcpy(g_buf, g_stg + pos + sizeof(h), got);
			if (blen > got && read_n(d, g_buf + got, blen - got, fds, &nfds) != 0)
				goto bad;
			body = g_buf;
		}
		/* the fds belong to the message holding the read's last byte (or completed by read_n: the last one) */
		const int last = !whole || pos + h.size == len;
		const int rc = last ? handle(d, &h, body, blen, fds, &nfds) : handle(d, &h, body, blen, NULL, &none);
		if (last) {
			close_fds(fds, nfds);           /* any not taken */
			nfds = 0;
		}
		if (rc != 0)
			return -EPIPE;
		pos = whole ? pos + h.size : len;
	}
	close_fds(fds, nfds);
	return 0;
bad:
	close_fds(fds, nfds);
	return -EPROTO;
}

int vfu_run(struct vfu_dev *d)
{
	struct pollfd p[1 + VFU_SRV_MAX_IOEV];

	for (;;) {
		p[0] = (struct pollfd){ .fd = d->sock, .events = POLLIN };
		for (uint32_t i = 0; i < d->nioev; i++)
			p[1 + i] = (struct pollfd){ .fd = d->ioev[i].fd, .events = POLLIN };
		const int n = poll(p, 1 + d->nioev, -1);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return -errno;
		/* the socket first: an ioeventfd signal written after a message was sent must not overtake it (the client
		   signals one only when nothing it posted is still unanswered: R1, so this order is a second guard) */
		if (p[0].revents) {
			const int rc = vfu_read_batch(d);  /* whole messages only */
			if (rc == 1)
				return 0;
			if (rc < 0)
				return rc;
			continue;
		}
		for (uint32_t i = 0; i < d->nioev; i++) {
			uint64_t c;
			if ((p[1 + i].revents & POLLIN) && read(d->ioev[i].fd, &c, sizeof(c)) == sizeof(c) && d->fire)
				d->fire(d, i, c);
		}
	}
}
