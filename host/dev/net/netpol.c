/*
 * net0's policy table (netpol.h): pure functions, used by the host side and by the NAT helper.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "netpol.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void umnp_default(struct umnp *p)
{
	memset(p, 0, sizeof(*p));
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
	                                 "deny= network", "multicast or broadcast" };
	return r >= 0 && r < (int)(sizeof(n) / sizeof(n[0])) ? n[r] : "?";
}

int umnp_to_arg(const struct umnp *p, char *buf, size_t len)
{
	size_t o = 0;
	int n = snprintf(buf, len, "deny=");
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
	return 0;
}

int umnp_from_arg(struct umnp *p, const char *arg)
{
	umnp_default(p);
	char b[1024];
	if (!arg || strlen(arg) >= sizeof(b))
		return -1;
	snprintf(b, sizeof(b), "%s", arg);
	char *save = NULL;
	for (char *kv = strtok_r(b, ";", &save); kv; kv = strtok_r(NULL, ";", &save)) {
		if (!strncmp(kv, "deny=", 5)) {
			char *s2 = NULL;
			for (char *t = strtok_r(kv + 5, "+", &s2); t; t = strtok_r(NULL, "+", &s2))
				if (umnp_add_deny(p, t))
					return -1;
		} else {
			return -1;
		}
	}
	return 0;
}
