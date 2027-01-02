/*
 * The network policy of net0 as one small table, shared by the host side (umnet.c, on the guest's frames) and the NAT
 * helper (xnu-um-net, on the addresses its sockets are about to reach). A start option fills it today (--net ...,
 * passed to the helper as one argument); a control message could fill the same table later.
 *
 * Always refused, whatever the table says (the guest must never reach the host's loopback, the cloud's metadata or a
 * multicast group; the host's own interface addresses, the container's gateway and the local network are NOT in
 * this list: they are reachable like any other address unless the table refuses them):
 *   IPv4 0.0.0.0/8, 127.0.0.0/8, 169.254.0.0/16 (link-local and the instance-metadata service), 224.0.0.0/4 and
 *   240.0.0.0/4 (multicast, reserved, 255.255.255.255);
 *   IPv6 ::/128, ::1/128, fe80::/10, fd00:ec2::254 (the metadata service's IPv6 address), ff00::/8 (multicast);
 *   an IPv4 address inside ::ffff:0:0/96 (IPv4-mapped) or 64:ff9b::/96 (NAT64) is checked as that IPv4 address.
 * The table adds:
 *   deny=   IPv4 networks (a.b.c.d/n).
 * Frames that stay on the guest's own link (10.0.2.0/24, DHCP to 255.255.255.255, fe80::/10, ff02::/16 and
 * fd00:10:0:2::/64: ARP, DHCP, neighbour discovery, the gateway and the DNS address) are not checked by the host:
 * they do not leave the NAT as they are. What the NAT makes of them is checked again in the helper.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_NET_NETPOL_H
#define UM_NET_NETPOL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#define UMNP_MAX_DENY 16

struct umnp {
	uint32_t ndeny;
	uint32_t deny_net[UMNP_MAX_DENY], deny_mask[UMNP_MAX_DENY];   /* host byte order */
};

/* why a destination is refused */
enum {
	UMNP_OK = 0,
	UMNP_LOOPBACK,                   /* 127/8, ::1 */
	UMNP_UNSPEC,                     /* 0/8, :: */
	UMNP_LINKLOCAL,                  /* 169.254/16, fe80::/10 */
	UMNP_METADATA,                   /* 169.254.169.254, fd00:ec2::254 */
	UMNP_DENY,                       /* a deny= network */
	UMNP_MULTICAST,                  /* 224/4, 240/4 (255.255.255.255 with it), ff00::/8 */
};

void umnp_default(struct umnp *p);
/* "a.b.c.d/n": 0, or -1 (bad syntax, list full) */
int  umnp_add_deny(struct umnp *p, const char *cidr);
/* destination checks: UMNP_OK or the reason */
int  umnp_check4(const struct umnp *p, uint32_t a);               /* host byte order */
int  umnp_check6(const struct umnp *p, const uint8_t a[16]);
/* AF_INET / AF_INET6; any other family or a short address: UMNP_UNSPEC */
int  umnp_check_sa(const struct umnp *p, const struct sockaddr *sa, socklen_t len);
/* the host's check of a guest frame's IP destination (the guest's own link is not checked): UMNP_OK or the reason */
int  umnp_frame_check(const struct umnp *p, const uint8_t *frame, uint32_t len);
const char *umnp_reason(int r);

/* the table as one argument for the helper ("deny=a.b.c.d/n+a.b.c.d/n") and back. 0, or -1 */
int  umnp_to_arg(const struct umnp *p, char *buf, size_t len);
int  umnp_from_arg(struct umnp *p, const char *arg);

#endif
