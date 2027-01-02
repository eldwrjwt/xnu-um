/*
 * net0's policy table (netpol.h): pure functions, used by the host side and by the NAT helper.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "netpol.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

void umnp_default(struct umnp *p)
{
	memset(p, 0, sizeof(*p));
	p->lan = 1;
}

/* lan=0's IPv4 networks */
static int lan4(uint32_t a)
{
	return (a >> 24) == 10 ||                          /* 10.0.0.0/8 */
	       (a & 0xfff00000u) == 0xac100000u ||           /* 172.16.0.0/12 */
	       (a & 0xffff0000u) == 0xc0a80000u ||           /* 192.168.0.0/16 */
	       (a & 0xffc00000u) == 0x64400000u;             /* 100.64.0.0/10 */
}

int umnp_add_deny(struct umnp *p, const char *cidr)
{
	char b[64];
	unsigned bits = 32;
	if (!cidr || strlen(cidr) >= sizeof(b))
		return -1;
	snprintf(b, sizeof(b), "%s", cidr);
	char *sl = strchr(b, '/');
	if (sl) {
		*sl = 0;
		char *e;
		unsigned long v = strtoul(sl + 1, &e, 10);
		if (!sl[1] || *e || v > 32)
			return -1;
		bits = (unsigned)v;
	}
	struct in_addr a;
	if (inet_pton(AF_INET, b, &a) != 1 || p->ndeny >= UMNP_MAX_DENY)
		return -1;
	uint32_t mask = bits ? ~0u << (32 - bits) : 0;
	p->deny_mask[p->ndeny] = mask;
	p->deny_net[p->ndeny] = ntohl(a.s_addr) & mask;
	p->ndeny++;
	return 0;
}

int umnp_add_own4(struct umnp *p, uint32_t a)
{
	for (uint32_t i = 0; i < p->nown4; i++)
		if (p->own4[i] == a)
			return 0;
	if (p->nown4 >= UMNP_MAX_OWN)
		return -1;
	p->own4[p->nown4++] = a;
	return 0;
}

int umnp_add_own6(struct umnp *p, const uint8_t a[16])
{
	for (uint32_t i = 0; i < p->nown6; i++)
		if (!memcmp(p->own6[i], a, 16))
			return 0;
	if (p->nown6 >= UMNP_MAX_OWN)
		return -1;
	memcpy(p->own6[p->nown6++], a, 16);
	return 0;
}

static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

int umnp_add_host_addrs(struct umnp *p, const char *if6, int *e4, int *e6)
{
	int full = 0;
	*e4 = *e6 = 0;
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	static struct ifreq rq[64];
	struct ifconf ic = { .ifc_len = sizeof(rq), .ifc_req = rq };
	if (s < 0 || ioctl(s, SIOCGIFCONF, &ic)) {
		*e4 = errno ? errno : EIO;
	} else {
		for (int i = 0; i < ic.ifc_len / (int)sizeof(rq[0]); i++) {
			const struct sockaddr_in *a = (const struct sockaddr_in *)(const void *)&rq[i].ifr_addr;
			const uint32_t v = ntohl(a->sin_addr.s_addr);
			if (a->sin_family == AF_INET && umnp_check4(p, v) == UMNP_OK && umnp_add_own4(p, v))
				full |= UMNP_HOST_FULL4;
		}
	}
	if (s >= 0)
		close(s);
	static char b[8192];
	ssize_t n = 0, r = 0;
	const int fd = open(if6 ? if6 : "/proc/net/if_inet6", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		*e6 = errno ? errno : EIO;
		return full;
	}
	while (n < (ssize_t)sizeof(b) - 1 && (r = read(fd, b + n, sizeof(b) - 1 - (size_t)n)) > 0)
		n += r;
	if (r < 0)
		*e6 = errno ? errno : EIO;
	close(fd);
	b[n] = 0;
	/* whole lines only ("20010db8000000000000000000000001 02 40 00 80 eth0\n"): a full buffer may cut the last */
	for (char *l = b, *e; !*e6 && (e = strchr(l, '\n')); l = e + 1) {
		uint8_t a[16];
		int ok = e - l >= 32;
		for (int i = 0; i < 16 && ok; i++) {
			const int h = hexval(l[2 * i]), lo = h < 0 ? -1 : hexval(l[2 * i + 1]);
			ok = h >= 0 && lo >= 0;
			a[i] = (uint8_t)(h << 4 | lo);
		}
		if (ok && umnp_check6(p, a) == UMNP_OK && umnp_add_own6(p, a))
			full |= UMNP_HOST_FULL6;
	}
	return full;
}

int umnp_add_own(struct umnp *p, const char *addr)
{
	struct in_addr a4;
	struct in6_addr a6;
	if (addr && inet_pton(AF_INET, addr, &a4) == 1)
		return umnp_add_own4(p, ntohl(a4.s_addr));
	if (addr && inet_pton(AF_INET6, addr, &a6) == 1)
		return umnp_add_own6(p, a6.s6_addr);
	return -1;
}

int umnp_check4(const struct umnp *p, uint32_t a)
{
	if ((a >> 24) == 0)
		return UMNP_UNSPEC;
	if ((a >> 24) == 127)
		return UMNP_LOOPBACK;
	if (a == 0xa9fea9feu)                     /* 169.254.169.254 */
		return UMNP_METADATA;
	if ((a & 0xffff0000u) == 0xa9fe0000u)     /* 169.254.0.0/16 */
		return UMNP_LINKLOCAL;
	if ((a >> 28) >= 0xe)                      /* 224.0.0.0/4 multicast, 240.0.0.0/4 with 255.255.255.255 */
		return UMNP_MULTICAST;
	for (uint32_t i = 0; i < p->nown4 && i < UMNP_MAX_OWN; i++)
		if (a == p->own4[i])
			return UMNP_OWN;
	if (!p->lan && lan4(a))
		return UMNP_LAN;
	for (uint32_t i = 0; i < p->ndeny && i < UMNP_MAX_DENY; i++)
		if ((a & p->deny_mask[i]) == p->deny_net[i])
			return UMNP_DENY;
	return UMNP_OK;
}

static uint32_t get32(const uint8_t *b)
{
	return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

int umnp_check6(const struct umnp *p, const uint8_t a[16])
{
	static const uint8_t zero[16], one[16] = { [15] = 1 };
	static const uint8_t mapped[12] = { [10] = 0xff, [11] = 0xff };                  /* ::ffff:0:0/96 */
	static const uint8_t nat64[12] = { 0x00, 0x64, 0xff, 0x9b };                     /* 64:ff9b::/96 */
	static const uint8_t imds6[16] = { 0xfd, 0x00, 0x0e, 0xc2, [15] = 0x54 };        /* fd00:ec2::254 */
	static const uint8_t nat64l[6] = { 0x00, 0x64, 0xff, 0x9b, 0x00, 0x01 };          /* 64:ff9b:1::/48 */
	if (!memcmp(a, zero, 16))
		return UMNP_UNSPEC;
	if (!memcmp(a, one, 16))
		return UMNP_LOOPBACK;
	if (a[0] == 0xfe && (a[1] & 0xc0) == 0x80)
		return UMNP_LINKLOCAL;
	if (a[0] == 0xff)                          /* ff00::/8 */
		return UMNP_MULTICAST;
	if (!memcmp(a, imds6, 16))
		return UMNP_METADATA;
	if (!memcmp(a, mapped, 12) || !memcmp(a, nat64, 12))
		return umnp_check4(p, get32(a + 12));
	if (!memcmp(a, zero, 12) || !memcmp(a, nat64l, 6) || (a[0] == 0x20 && a[1] == 0x02))
		return UMNP_V4IN6;
	for (uint32_t i = 0; i < p->nown6 && i < UMNP_MAX_OWN; i++)
		if (!memcmp(a, p->own6[i], 16))
			return UMNP_OWN;
	if (!p->lan && (a[0] & 0xfe) == 0xfc)      /* fc00::/7 */
		return UMNP_LAN;
	return UMNP_OK;
}

int umnp_check_sa(const struct umnp *p, const struct sockaddr *sa, socklen_t len)
{
	if (!sa)
		return UMNP_UNSPEC;
	if (sa->sa_family == AF_INET && len >= (socklen_t)sizeof(struct sockaddr_in)) {
		struct sockaddr_in s;
		memcpy(&s, sa, sizeof(s));
		return umnp_check4(p, ntohl(s.sin_addr.s_addr));
	}
	if (sa->sa_family == AF_INET6 && len >= (socklen_t)sizeof(struct sockaddr_in6)) {
		struct sockaddr_in6 s;
		memcpy(&s, sa, sizeof(s));
		return umnp_check6(p, s.sin6_addr.s6_addr);
	}
	return UMNP_UNSPEC;
}

int umnp_frame_check(const struct umnp *p, const uint8_t *f, uint32_t len)
{
	if (len < 14)
		return UMNP_OK;
	const uint16_t et = (uint16_t)(f[12] << 8 | f[13]);
	const uint8_t *ip = f + 14;
	if (et == 0x0800) {
		if (len < 14 + 20 || (ip[0] >> 4) != 4)
			return UMNP_OK;   /* not IPv4 as it says: the NAT drops it */
		const uint32_t dst = get32(ip + 16);
		if ((dst & 0xffffff00u) == 0x0a000200u)   /* the guest's own net: gateway, DNS, the guest itself */
			return UMNP_OK;
		if (dst == 0xffffffffu) {               /* broadcast: only DHCP to the NAT's server */
			const uint32_t ihl = (ip[0] & 15u) * 4;
			if (ip[9] == 17 && ihl >= 20 && len >= 14 + ihl + 4 && (ip[ihl + 2] << 8 | ip[ihl + 3]) == 67)
				return UMNP_OK;
		}
		return umnp_check4(p, dst);
	}
	if (et == 0x86dd) {
		if (len < 14 + 40 || (ip[0] >> 4) != 6)
			return UMNP_OK;
		const uint8_t *dst = ip + 24;
		static const uint8_t own[8] = { 0xfd, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x02 };   /* fd00:10:0:2::/64 */
		if ((dst[0] == 0xfe && (dst[1] & 0xc0) == 0x80) || (dst[0] == 0xff && dst[1] == 0x02) || !memcmp(dst, own, 8))
			return UMNP_OK;
		return umnp_check6(p, dst);
	}
	return UMNP_OK;   /* ARP and anything else: not routed by the NAT */
}

const char *umnp_reason(int r)
{
	static const char *const n[] = { "allowed", "loopback", "unspecified address", "link-local", "metadata service",
	                                 "deny= network", "multicast or broadcast", "the host's own address",
	                                 "IPv4 inside IPv6", "local network" };
	return r >= 0 && r < (int)(sizeof(n) / sizeof(n[0])) ? n[r] : "?";
}

int umnp_to_arg(const struct umnp *p, char *buf, size_t len)
{
	size_t o = 0;
	int n = snprintf(buf, len, "lan=%u;deny=", p->lan ? 1u : 0u);
	if (n < 0 || (size_t)n >= len)
		return -1;
	o = (size_t)n;
	for (uint32_t i = 0; i < p->ndeny && i < UMNP_MAX_DENY; i++) {
		unsigned bits = 0;
		for (uint32_t m = p->deny_mask[i]; m; m <<= 1)
			bits++;
		const uint32_t a = p->deny_net[i];
		n = snprintf(buf + o, len - o, "%s%u.%u.%u.%u/%u", i ? "+" : "", a >> 24, (a >> 16) & 255, (a >> 8) & 255,
		             a & 255, bits);
		if (n < 0 || (size_t)n >= len - o)
			return -1;
		o += (size_t)n;
	}
	n = snprintf(buf + o, len - o, ";own=");
	if (n < 0 || (size_t)n >= len - o)
		return -1;
	o += (size_t)n;
	for (uint32_t i = 0; i < p->nown4 + p->nown6; i++) {
		char t[INET6_ADDRSTRLEN];
		if (i < p->nown4) {
			const struct in_addr a = { htonl(p->own4[i]) };
			inet_ntop(AF_INET, &a, t, sizeof(t));
		} else {
			inet_ntop(AF_INET6, p->own6[i - p->nown4], t, sizeof(t));
		}
		n = snprintf(buf + o, len - o, "%s%s", i ? "+" : "", t);
		if (n < 0 || (size_t)n >= len - o)
			return -1;
		o += (size_t)n;
	}
	return 0;
}

int umnp_from_arg(struct umnp *p, const char *arg)
{
	umnp_default(p);
	char b[UMNP_ARG_MAX];
	if (!arg || strlen(arg) >= sizeof(b))
		return -1;
	snprintf(b, sizeof(b), "%s", arg);
	char *save = NULL;
	for (char *kv = strtok_r(b, ";", &save); kv; kv = strtok_r(NULL, ";", &save)) {
		if (!strcmp(kv, "lan=0") || !strcmp(kv, "lan=1")) {
			p->lan = kv[4] == '1';
		} else if (!strncmp(kv, "deny=", 5)) {
			char *s2 = NULL;
			for (char *t = strtok_r(kv + 5, "+", &s2); t; t = strtok_r(NULL, "+", &s2))
				if (umnp_add_deny(p, t))
					return -1;
		} else if (!strncmp(kv, "own=", 4)) {
			char *s2 = NULL;
			for (char *t = strtok_r(kv + 4, "+", &s2); t; t = strtok_r(NULL, "+", &s2))
				if (umnp_add_own(p, t))
					return -1;
		} else {
			return -1;
		}
	}
	return 0;
}
