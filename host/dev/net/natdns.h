/*
 * xnu-um-net (the NAT helper): the NAT's DNS address (10.0.2.3 and fd00:10:0:2::3, UDP port 53).
 *
 * The helper answers guest DNS queries itself instead of letting libslirp forward them: libslirp would send them to
 * the host's resolver as the guest's own traffic, and the host's resolver is often on an address the guest may not
 * reach (127.0.0.53, a router on the local network). Here the query goes to a back end, whose sockets are the
 * helper's own and not checked against the guest's rules; the reply goes back to the guest as a UDP frame from the
 * DNS address. DNS over TCP to the DNS address is not answered (libslirp's path for it ends at the guard).
 *
 * A back end is a set of functions, so that another platform can supply its own resolver (e.g. the system's
 * resolver of the active link). natdns_resolvconf (natdns.c) is the Linux one: the nameservers of /etc/resolv.conf,
 * read once at start, over UDP, with its own random query id.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_NET_NATDNS_H
#define UM_NET_NATDNS_H

#include <poll.h>
#include <stddef.h>
#include <stdint.h>

#define NATDNS_MSG_MAX 4096      /* largest DNS message passed either way (EDNS size) */

/* the end of the query given with tag, exactly once for every query the back end took (query() returned 0): a reply
   (the guest's own query id restored), or msg NULL and len 0 when it gave up (no answer, a failed resend) */
typedef void (*natdns_reply_fn)(void *ctx, uint32_t tag, const uint8_t *msg, size_t len);

struct natdns_backend {
	const char *name;
	/* before the sandbox locks (files and sockets are opened here); NULL with a message in err */
	void *(*open)(char *err, size_t errlen);
	/* one query (a whole DNS message); 0, or -errno (the query is then dropped: the guest retries) */
	int (*query)(void *b, uint32_t tag, const uint8_t *msg, size_t len);
	/* the fds to poll (POLLIN): count, at most max */
	int (*pollfds)(void *b, struct pollfd *p, int max);
	/* after a poll: read replies, resend or give up on old queries */
	void (*service)(void *b, int64_t now_ms, natdns_reply_fn reply, void *ctx);
	/* the next time service must run without a reply (ms, CLOCK_MONOTONIC), or -1 */
	int64_t (*next_ms)(void *b);
	/* one line for the log: the servers in use */
	void (*describe)(void *b, char *buf, size_t len);
};

extern const struct natdns_backend natdns_resolvconf;

/* the guest's side of one query, kept to build the reply frame */
struct natdns_peer {
	uint8_t v6;
	uint8_t guest_mac[6], dns_mac[6];
	uint8_t guest_ip[16], dns_ip[16];   /* IPv4: the first 4 bytes */
	uint16_t guest_port;                /* host byte order */
};

/* a guest frame that is a UDP query to the DNS address (no IPv4 fragment, no IPv6 extension header): 1, with the
   peer filled and *msg / *mlen the DNS message inside the frame; else 0 */
int natdns_match(const uint8_t *frame, uint32_t len, struct natdns_peer *peer, const uint8_t **msg, size_t *mlen);
/* the reply frame to the guest (Ethernet, IPv4 or IPv6, UDP with checksum): its length, 0 if cap is too small */
size_t natdns_reply_frame(const struct natdns_peer *peer, const uint8_t *msg, size_t len, uint8_t *out, size_t cap);
/* the nameservers of a resolv.conf text: count (at most max), IPv4 and IPv6 ("%scope" kept as the interface index
   when if_index resolves it). Pure apart from if_index; unit-tested */
struct sockaddr_storage;
int natdns_parse_resolv(const char *text, size_t len, struct sockaddr_storage *out, int max,
                        unsigned (*if_index)(const char *name));

#endif
