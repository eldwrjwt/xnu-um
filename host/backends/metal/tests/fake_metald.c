/*
 * P-MTL-KA test helper: speaks the xnu-um-metald protocol (v4) with scripted timing, no GPU. As metald does, it
 * answers slot open and memory import at once (its control thread) and close, release, stats and shutdown one at a
 * time in arrival order (its main thread), each after the delay tests/ka_fake.h sets. Test builds only.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "../metald_proto.h"
#include "ka_fake.h"

static struct ka_ctl *K;

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void send_ack(uint16_t rtype, uint32_t seq, int32_t st, const void *pl, uint32_t plen)
{
	uint8_t b[sizeof(struct mtld_hdr) + 256];
	struct mtld_hdr h = { .type = MTLD_ACK, .nfds = rtype, .size = (uint32_t)sizeof(h) + plen, .seq = seq,
	                      .status = st };
	memcpy(b, &h, sizeof(h));
	if (plen)
		memcpy(b + sizeof(h), pl, plen);
	if (K && rtype < 32)   /* before the send: the launcher may return (and the test read it) as soon as it arrives */
		__atomic_add_fetch(&K->acked[rtype], 1, __ATOMIC_SEQ_CST);
	if (send(MTLD_CTL_FD, b, sizeof(h) + plen, MSG_NOSIGNAL) < 0)
		_exit(3);
}

static ssize_t recv_pkt(void *buf, size_t cap, int *fds, int *nfds)
{
	union { char b[CMSG_SPACE(4 * sizeof(int))]; struct cmsghdr al; } cb;
	struct iovec iov = { buf, cap };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb.b, .msg_controllen = sizeof(cb.b) };
	ssize_t n = recvmsg(MTLD_CTL_FD, &mh, MSG_CMSG_CLOEXEC);
	*nfds = 0;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c))
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
			int k = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
			for (int i = 0; i < k && *nfds < 4; i++)
				memcpy(&fds[(*nfds)++], CMSG_DATA(c) + i * sizeof(int), sizeof(int));
		}
	return n;
}

struct item {
	struct mtld_hdr h;
	uint32_t delay;
	int noack;
	uint32_t id;   /* release: the object */
};

/* model: an import packet as metald's control thread answers it (K->refuse_pkt: as its order guard refuses);
   *stop: the fake is to answer nothing more */
static int32_t model_import(const uint8_t *buf, int *stop)
{
	const struct mtld_mem_import *m = (const void *)buf;
	const uint32_t x = m->id & 63;
	if (K->obj_full[x])
		return -17;
	if (K->refuse_pkt > 1 && K->obj_pkts[x] + 1 == K->refuse_pkt) {
		K->refuse_pkt = 0;
		K->refused++;
		*stop = K->stop_after_refuse != 0;
		return -EBUSY;
	}
	K->obj_pkts[x]++;
	if (!(m->flags & MTLD_MEMF_MORE))
		K->obj_full[x] = 1;
	return 0;
}

static int32_t model_release(uint32_t id)
{
	const uint32_t x = id & 63;
	if (!K->obj_pkts[x])
		return -2;
	if (!K->obj_full[x])
		K->partial_released++;
	K->obj_pkts[x] = 0;
	K->obj_full[x] = 0;
	return 0;
}

int main(void)
{
	struct mtld_hello he = { .h = { .type = MTLD_HELLO, .size = sizeof(he) }, .version = MTLD_VERSION,
	                         .pid = (uint32_t)getpid() };
	strcpy(he.engine, "fake");
	if (send(MTLD_CTL_FD, &he, sizeof(he), MSG_NOSIGNAL) < 0)
		return 2;
	static uint8_t buf[MTLD_MAX_MSG];
	int fds[4], nfds;
	ssize_t n = recv_pkt(buf, sizeof(buf), fds, &nfds);
	struct mtld_config cf;
	if (n != (ssize_t)sizeof(cf) || nfds < 3)
		return 2;
	memcpy(&cf, buf, sizeof(cf));
	K = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
	if (K == MAP_FAILED || K->magic != KA_MAGIC)
		return 2;
	for (int i = 0; i < nfds; i++)
		close(fds[i]);
	const uint32_t prev = __atomic_load_n(&K->last_seq, __ATOMIC_SEQ_CST);
	memset(K->obj_pkts, 0, sizeof(K->obj_pkts));   /* a new helper maps nothing yet */
	memset(K->obj_full, 0, sizeof(K->obj_full));
	const uint32_t nth = __atomic_add_fetch(&K->starts, 1, __ATOMIC_SEQ_CST);
	__atomic_store_n(&K->pid, (uint32_t)getpid(), __ATOMIC_SEQ_CST);
	struct mtld_ready r;
	memset(&r, 0, sizeof(r));
	strcpy(r.device_name, "fake");
	send_ack(MTLD_CONFIG, cf.h.seq, 0, &r, sizeof(r));
	if (K->exit_after_config && nth == K->exit_after_config)
		_exit(3);   /* dies between its CONFIG ACK and the launcher marking it up (or right after) */
	if (K->stale_ack && prev)
		send_ack(MTLD_SLOT_CLOSE, prev, 0, NULL, 0);   /* the previous generation's seq: must match nothing */
	static struct item q[256];
	unsigned qh = 0, qn = 0;
	uint64_t head_t = 0;
	for (;;) {
		const uint64_t t = now_ms();
		/* the "main thread": the head runs for its delay, then the next starts */
		while (qn && !q[qh % 256].noack && t >= head_t + q[qh % 256].delay) {
			const struct item *it = &q[qh % 256];
			if (K->junk_acks) {
				send_ack(it->h.type, it->h.seq + 100000, 0, NULL, 0);
				send_ack((uint16_t)(it->h.type == MTLD_STATS ? MTLD_SLOT_CLOSE : MTLD_STATS), it->h.seq, 0, NULL, 0);
			}
			struct mtld_stats_reply sr;
			memset(&sr, 0, sizeof(sr));
			const int st = it->h.type == MTLD_STATS;
			const int32_t status = K->model && it->h.type == MTLD_MEM_RELEASE ? model_release(it->id) : 0;
			for (int d = 0; d < (K->dup_acks ? 2 : 1); d++)
				send_ack(it->h.type, it->h.seq, status, st ? &sr : NULL, st ? (uint32_t)sizeof(sr) : 0);
			if (it->h.type == MTLD_SHUTDOWN)
				return 0;
			qh++;
			qn--;
			head_t = t;
		}
		int to = -1;
		if (qn && !q[qh % 256].noack) {
			const uint64_t due = head_t + q[qh % 256].delay;
			to = due > t ? (int)(due - t) : 0;
		}
		struct pollfd p = { .fd = MTLD_CTL_FD, .events = POLLIN };
		if (poll(&p, 1, to) <= 0)
			continue;
		n = recv_pkt(buf, sizeof(buf), fds, &nfds);
		if (n < (ssize_t)sizeof(struct mtld_hdr))
			return 0;   /* the launcher is gone */
		for (int i = 0; i < nfds; i++)
			close(fds[i]);
		struct mtld_hdr h;
		memcpy(&h, buf, sizeof(h));
		if (h.type < 32)
			__atomic_add_fetch(&K->got[h.type], 1, __ATOMIC_SEQ_CST);
		__atomic_store_n(&K->last_seq, h.seq, __ATOMIC_SEQ_CST);
		if (h.type == MTLD_SLOT_OPEN || h.type == MTLD_MEM_IMPORT) {   /* the control thread */
			int stop = 0;
			const int32_t status = K->model && h.type == MTLD_MEM_IMPORT && n >= (ssize_t)sizeof(struct mtld_mem_import)
			                       ? model_import(buf, &stop) : 0;
			send_ack(h.type, h.seq, status, NULL, 0);
			while (stop)
				pause();   /* stuck: the launcher's deadline kills it */
			continue;
		}
		struct item it = { .h = h };
		if (h.type == MTLD_SLOT_CLOSE) {
			const uint32_t slot = ((const struct mtld_slot_close *)(const void *)buf)->slot;
			it.delay = slot < 64 ? K->close_delay_ms[slot] : 0;
			it.noack = K->noack_close && K->noack_close == slot + 1;
		} else if (h.type == MTLD_MEM_RELEASE) {
			it.delay = K->release_delay_ms;
			it.id = ((const struct mtld_mem_release *)(const void *)buf)->id;
		} else if (h.type == MTLD_STATS) {
			it.delay = K->stats_delay_ms;
		}
		if (qn == 256)
			return 4;
		if (!qn)
			head_t = now_ms();
		q[(qh + qn++) % 256] = it;
	}
}
