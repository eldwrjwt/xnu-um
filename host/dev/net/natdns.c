/*
 * xnu-um-net: the DNS address's frames and the Linux resolver back end (natdns.h).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "natdns.h"
#include <sys/syscall.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static const uint8_t dns4[4] = { 10, 0, 2, 3 };
static const uint8_t dns6[16] = { 0xfd, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x02, 0, 0, 0, 0, 0, 0, 0, 3 };

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

static uint32_t sum16(const uint8_t *p, size_t n, uint32_t s)
{
	for (; n > 1; p += 2, n -= 2)
		s += (uint32_t)(p[0] << 8 | p[1]);
	if (n)
		s += (uint32_t)p[0] << 8;
	return s;
}

static uint16_t fold(uint32_t s)
{
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return (uint16_t)~s;
}

int natdns_match(const uint8_t *f, uint32_t len, struct natdns_peer *peer, const uint8_t **msg, size_t *mlen)
{
	if (len < 14 + 20 + 8)
		return 0;
	const uint16_t et = rd16(f + 12);
	const uint8_t *ip = f + 14, *udp;
	uint32_t room = len - 14;
	memset(peer, 0, sizeof(*peer));
	if (et == 0x0800) {
		const uint32_t ihl = (uint32_t)(ip[0] & 15) * 4;
		if ((ip[0] >> 4) != 4 || ihl < 20 || ip[9] != 17 || (rd16(ip + 6) & 0x3fff) || memcmp(ip + 16, dns4, 4))
			return 0;
		const uint32_t tot = rd16(ip + 2);
		if (tot > room || tot < ihl + 8)
			return 0;
		room = tot - ihl;
		udp = ip + ihl;
		memcpy(peer->guest_ip, ip + 12, 4);
		memcpy(peer->dns_ip, dns4, 4);
	} else if (et == 0x86dd) {
		if (room < 48 || (ip[0] >> 4) != 6 || ip[6] != 17 || memcmp(ip + 24, dns6, 16))
			return 0;
		const uint32_t pl = rd16(ip + 4);
		if (pl > room - 40 || pl < 8)
			return 0;
		room = pl;
		udp = ip + 40;
		peer->v6 = 1;
		memcpy(peer->guest_ip, ip + 8, 16);
		memcpy(peer->dns_ip, dns6, 16);
	} else {
		return 0;
	}
	const uint32_t ul = rd16(udp + 4);
	if (rd16(udp + 2) != 53 || ul < 8 + 12 || ul > room || ul - 8 > NATDNS_MSG_MAX)
		return 0;
	memcpy(peer->guest_mac, f + 6, 6);
	memcpy(peer->dns_mac, f, 6);
	peer->guest_port = rd16(udp);
	*msg = udp + 8;
	*mlen = ul - 8;
	return 1;
}

size_t natdns_reply_frame(const struct natdns_peer *p, const uint8_t *msg, size_t len, uint8_t *out, size_t cap)
{
	const size_t iph = p->v6 ? 40 : 20, tot = 14 + iph + 8 + len;
	if (tot > cap || len > NATDNS_MSG_MAX)
		return 0;
	memcpy(out, p->guest_mac, 6);
	memcpy(out + 6, p->dns_mac, 6);
	wr16(out + 12, p->v6 ? 0x86dd : 0x0800);
	uint8_t *ip = out + 14, *udp = ip + iph;
	const uint16_t ul = (uint16_t)(8 + len);
	uint32_t s;
	if (p->v6) {
		memset(ip, 0, 40);
		ip[0] = 0x60;
		wr16(ip + 4, ul);
		ip[6] = 17;
		ip[7] = 64;
		memcpy(ip + 8, p->dns_ip, 16);
		memcpy(ip + 24, p->guest_ip, 16);
		s = sum16(ip + 8, 32, 0);
	} else {
		memset(ip, 0, 20);
		ip[0] = 0x45;
		wr16(ip + 2, (uint16_t)(20 + ul));
		ip[8] = 64;
		ip[9] = 17;
		memcpy(ip + 12, p->dns_ip, 4);
		memcpy(ip + 16, p->guest_ip, 4);
		wr16(ip + 10, fold(sum16(ip, 20, 0)));
		s = sum16(ip + 12, 8, 0);
	}
	s += 17u + ul;
	wr16(udp, 53);
	wr16(udp + 2, p->guest_port);
	wr16(udp + 4, ul);
	wr16(udp + 6, 0);
	memcpy(udp + 8, msg, len);
	uint16_t c = fold(sum16(udp, ul, s));
	wr16(udp + 6, c ? c : 0xffff);
	return tot;
}

int natdns_parse_resolv(const char *text, size_t len, struct sockaddr_storage *out, int max,
                        unsigned (*if_index)(const char *name))
{
	int n = 0;
	size_t i = 0;
	while (i < len && n < max) {
		size_t e = i;
		while (e < len && text[e] != '\n')
			e++;
		char line[256];
		size_t l = e - i < sizeof(line) - 1 ? e - i : sizeof(line) - 1;
		memcpy(line, text + i, l);
		line[l] = 0;
		i = e + 1;
		char key[16], addr[80];
		if (sscanf(line, " %15s %79s", key, addr) != 2 || strcmp(key, "nameserver"))
			continue;
		struct sockaddr_storage *ss = &out[n];
		memset(ss, 0, sizeof(*ss));
		struct sockaddr_in *s4 = (struct sockaddr_in *)ss;
		struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ss;
		char *pct = strchr(addr, '%');
		if (!pct && inet_pton(AF_INET, addr, &s4->sin_addr) == 1) {
			s4->sin_family = AF_INET;
			s4->sin_port = htons(53);
			n++;
			continue;
		}
		if (pct)
			*pct++ = 0;
		if (inet_pton(AF_INET6, addr, &s6->sin6_addr) != 1)
			continue;
		s6->sin6_family = AF_INET6;
		s6->sin6_port = htons(53);
		if (pct) {
			char *end;
			unsigned long v = strtoul(pct, &end, 10);
			s6->sin6_scope_id = *pct && !*end ? (uint32_t)v : if_index ? if_index(pct) : 0;
			if (!s6->sin6_scope_id)
				continue;   /* a scope we cannot name: unusable */
		}
		n++;
	}
	return n;
}

/* ---------------- the resolv.conf back end ---------------- */

#define RC_MAX_SRV 4
#define RC_MAX_Q   64
#define RC_WAIT_MS 1500
#define RC_TRIES   4

struct rc_q {
	int used;
	uint32_t tag;
	uint16_t guest_id, our_id;
	int srv, tries;
	int64_t deadline;
	size_t len;
	uint8_t msg[NATDNS_MSG_MAX];
};

struct rc {
	int fd4, fd6;
	struct sockaddr_storage srv[RC_MAX_SRV];
	int nsrv;
	uint16_t ids[64];
	unsigned nids;
	struct rc_q q[RC_MAX_Q];
};

static int64_t now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static socklen_t sa_len(const struct sockaddr_storage *s)
{
	return s->ss_family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
}

static unsigned rc_if_index(const char *name) { return if_nametoindex(name); }

/* the helper's own send to its resolver: the system call itself, not the sendto that natguard.c puts in front of
   libslirp (the resolver may be on an address the guest may not reach) */
static ssize_t raw_sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *sa, socklen_t len)
{
	return syscall(SYS_sendto, fd, buf, n, flags, sa, len);
}

static void *rc_open(char *err, size_t errlen)
{
	struct rc *b = calloc(1, sizeof(*b));
	if (!b) {
		snprintf(err, errlen, "out of memory");
		return NULL;
	}
	const char *path = getenv("XNU_UM_NET_RESOLV");
	if (!path || !*path)
		path = "/etc/resolv.conf";
	char text[8192];
	ssize_t n = -1;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = read(fd, text, sizeof(text));
		close(fd);
	}
	if (n > 0)
		b->nsrv = natdns_parse_resolv(text, (size_t)n, b->srv, RC_MAX_SRV, rc_if_index);
	b->fd4 = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	b->fd6 = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (b->fd4 < 0 && b->fd6 < 0) {
		snprintf(err, errlen, "socket: %s", strerror(errno));
		free(b);
		return NULL;
	}
	return b;
}

static uint16_t rc_id(struct rc *b)
{
	if (!b->nids) {
		if (getrandom(b->ids, sizeof(b->ids), 0) != (ssize_t)sizeof(b->ids))
			for (unsigned i = 0; i < 64; i++)   /* no entropy: still unique per query, only guessable */
				b->ids[i] = (uint16_t)(now_ms() * 2654435761u + i * 40503u);
		b->nids = 64;
	}
	return b->ids[--b->nids];
}

static int rc_send(struct rc *b, struct rc_q *q)
{
	for (int k = 0; k < b->nsrv; k++, q->srv = (q->srv + 1) % b->nsrv) {
		const struct sockaddr_storage *s = &b->srv[q->srv];
		const int fd = s->ss_family == AF_INET6 ? b->fd6 : b->fd4;
		if (fd < 0)
			continue;
		if (raw_sendto(fd, q->msg, q->len, MSG_DONTWAIT, (const struct sockaddr *)s, sa_len(s)) ==
		    (ssize_t)q->len)
			return 0;
	}
	return -ENETUNREACH;
}

static int rc_query(void *vb, uint32_t tag, const uint8_t *msg, size_t len)
{
	struct rc *b = vb;
	if (!b->nsrv)
		return -ENOENT;
	if (len < 12 || len > NATDNS_MSG_MAX)
		return -EINVAL;
	struct rc_q *q = NULL;
	for (int i = 0; i < RC_MAX_Q && !q; i++)
		if (!b->q[i].used)
			q = &b->q[i];
	if (!q)
		return -EBUSY;
	q->used = 1;
	q->tag = tag;
	q->len = len;
	memcpy(q->msg, msg, len);
	q->guest_id = rd16(msg);
	q->our_id = rc_id(b);
	wr16(q->msg, q->our_id);
	q->srv = 0;
	q->tries = 1;
	q->deadline = now_ms() + RC_WAIT_MS;
	if (rc_send(b, q)) {
		q->used = 0;
		return -ENETUNREACH;
	}
	return 0;
}

static int rc_pollfds(void *vb, struct pollfd *p, int max)
{
	struct rc *b = vb;
	int n = 0;
	if (b->fd4 >= 0 && n < max)
		p[n++] = (struct pollfd){ .fd = b->fd4, .events = POLLIN };
	if (b->fd6 >= 0 && n < max)
		p[n++] = (struct pollfd){ .fd = b->fd6, .events = POLLIN };
	return n;
}

static int same_server(const struct sockaddr_storage *a, const struct sockaddr_storage *from)
{
	if (a->ss_family != from->ss_family)
		return 0;
	if (a->ss_family == AF_INET) {
		const struct sockaddr_in *x = (const void *)a, *y = (const void *)from;
		return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
	}
	const struct sockaddr_in6 *x = (const void *)a, *y = (const void *)from;
	return x->sin6_port == y->sin6_port && !memcmp(&x->sin6_addr, &y->sin6_addr, 16);
}

static void rc_service(void *vb, int64_t now, natdns_reply_fn reply, void *ctx)
{
	struct rc *b = vb;
	static uint8_t buf[NATDNS_MSG_MAX];
	const int fds[2] = { b->fd4, b->fd6 };
	for (int f = 0; f < 2; f++) {
		for (int guard = 0; fds[f] >= 0 && guard < 256; guard++) {
			struct sockaddr_storage from;
			socklen_t fl = sizeof(from);
			ssize_t n = recvfrom(fds[f], buf, sizeof(buf), MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
			if (n < 0)
				break;
			if (n < 12)
				continue;
			const uint16_t id = rd16(buf);
			for (int i = 0; i < RC_MAX_Q; i++) {
				struct rc_q *q = &b->q[i];
				if (!q->used || q->our_id != id || !same_server(&b->srv[q->srv], &from))
					continue;
				wr16(buf, q->guest_id);
				q->used = 0;
				reply(ctx, q->tag, buf, (size_t)n);
				break;
			}
		}
	}
	for (int i = 0; i < RC_MAX_Q; i++) {
		struct rc_q *q = &b->q[i];
		if (!q->used || q->deadline > now)
			continue;
		if (q->tries >= RC_TRIES) {
			q->used = 0;   /* no answer: the guest's resolver times out as it would on a real network */
			reply(ctx, q->tag, NULL, 0);
			continue;
		}
		q->tries++;
		q->srv = (q->srv + 1) % b->nsrv;
		q->deadline = now + RC_WAIT_MS;
		if (rc_send(b, q)) {
			q->used = 0;
			reply(ctx, q->tag, NULL, 0);
		}
	}
}

static int64_t rc_next_ms(void *vb)
{
	struct rc *b = vb;
	int64_t t = -1;
	for (int i = 0; i < RC_MAX_Q; i++)
		if (b->q[i].used && (t < 0 || b->q[i].deadline < t))
			t = b->q[i].deadline;
	return t;
}

static void rc_describe(void *vb, char *buf, size_t len)
{
	struct rc *b = vb;
	size_t u = 0;
	buf[0] = 0;
	for (int i = 0; i < b->nsrv && u + 1 < len; i++) {
		char a[INET6_ADDRSTRLEN] = "?";
		const struct sockaddr_storage *s = &b->srv[i];
		if (s->ss_family == AF_INET)
			inet_ntop(AF_INET, &((const struct sockaddr_in *)s)->sin_addr, a, sizeof(a));
		else
			inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)s)->sin6_addr, a, sizeof(a));
		int n = snprintf(buf + u, len - u, "%s%s", i ? " " : "", a);
		if (n > 0)
			u += (size_t)n < len - u ? (size_t)n : len - u - 1;
	}
	if (!b->nsrv)
		snprintf(buf, len, "none (no nameserver in resolv.conf: guest DNS queries go unanswered)");
}

const struct natdns_backend natdns_resolvconf = {
	.name = "resolv.conf",
	.open = rc_open,
	.query = rc_query,
	.pollfds = rc_pollfds,
	.service = rc_service,
	.next_ms = rc_next_ms,
	.describe = rc_describe,
};
