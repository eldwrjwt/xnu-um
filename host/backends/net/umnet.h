/*
 * xnu-um host network backend core: the "net0" ring device (include/um/dev_net.h) on top of a libslirp user-mode
 * NAT stack. No dependency on host/runtime, so tests/net drives it with a memfd "guest RAM" and a fake guest.
 *
 * Network seen by the guest (libslirp defaults): 10.0.2.0/24, gateway/host 10.0.2.2, DNS forwarder 10.0.2.3 (to the
 * host's resolver from /etc/resolv.conf), DHCP pool from 10.0.2.15. IPv6 (when the host has IPv6 connectivity, or
 * ipv6=on): router advertisements for the ULA prefix fd00:10:0:2::/64 (SLAAC), gateway fd00:10:0:2::2, DNS
 * fd00:10:0:2::3; libslirp maps the guest's flows onto host IPv6 sockets (NAT66). A ULA source makes the guest prefer
 * IPv4 for dual-stack destinations (RFC 6724), so IPv6 is used where only IPv6 exists.
 *
 * Security policy (outbound only):
 *  - no host listening socket and no inbound forward: this backend never calls slirp_add_hostfwd/guestfwd/exec
 *    (slirp_abi.h does not even declare them), libslirp's emulation code is disabled (enable_emu = false);
 *  - libslirp's host sockets: TCP socket()+connect() outbound; UDP and ICMP (ping) sockets are not bound explicitly,
 *    so the kernel binds them to an ephemeral port on the first sendto() (replies come back there);
 *  - the guest cannot reach the host's loopback through 10.0.2.2 (disable_host_loopback = true);
 *  - guest IPv4 traffic to denied networks (default 169.254.0.0/16: link-local and the cloud instance-metadata
 *    service) is dropped before it reaches libslirp; `deny=` adds networks.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_NET_UMNET_H
#define UM_NET_UMNET_H

#include <stddef.h>
#include <stdint.h>
#include "slirp_abi.h"

struct umnet_env {
	void    *shm;                    /* host VA of the device window (guest RAM) */
	uint64_t shm_size;
	/* all of guest RAM, for TX scatter-gather (UMNET_F_TX_SG); ram == NULL: not offered */
	void    *ram;                    /* host VA of guest-physical ram_pa */
	uint64_t ram_pa, ram_size;
	void   (*raise_irq)(void *ctx);  /* raise the device's interrupt line; any host thread */
	void   (*log)(void *ctx, const char *msg);  /* optional */
	void    *ctx;
};

#define UMNET_MAX_DENY 16
struct umnet_cfg {
	uint8_t  mac[6];                 /* guest MAC; all-zero = 52:54:00:12:34:56 (the libslirp/qemu default) */
	uint32_t tx_slots, rx_slots;     /* descriptors; 0 = 256 each (rx: 1024 with an MTU above 1500) */
	uint32_t rx_bufs;                /* RX buffer pool; 0 = 2 * rx_slots */
	const char *pcap_path;           /* optional: every frame, both directions, LINKTYPE_ETHERNET */
	uint32_t ndeny;                  /* IPv4 networks the guest may not send to (host byte order) */
	uint32_t deny_net[UMNET_MAX_DENY], deny_mask[UMNET_MAX_DENY];
	int      no_default_deny;        /* 1: do not add 169.254.0.0/16 (and fd00:ec2::254) */
	int      ipv6;                   /* UMNET_IPV6_*: guest IPv6 (ULA fd00:10:0:2::/64 behind libslirp's NAT66) */
	int      verbose;
	int      prof;                   /* 1: latency histograms + rates every 5 s; host ns in each RX buffer's last 8 bytes */
	uint32_t mtu;                    /* link MTU, 1280..UMNET_MTU_MAX; 0 = UMNET_MTU_DEFAULT (a 2.0 guest stays at 1500) */
	int      no_csum;                /* 1: do not offer checksum offload (UMNET_F_CSUM) */
};

#define UMNET_IPV6_AUTO 0                /* default: on when the host has an IPv6 default route */
#define UMNET_IPV6_ON   1
#define UMNET_IPV6_OFF  2

/* Default link MTU (mtu= overrides, up to UMNET_MTU_MAX). xnu keys its delayed-ACK and receive window-update
   thresholds on the connection's t_maxseg, which is the guest's own MSS (MTU - 40), and libslirp sends from a 128 KiB
   buffer in segments of up to min(MTU - 40, 32768) whatever MSS the guest offers. With MTU 32768 or more, downloads
   stall at 1-2 MB/s on 100 ms delayed-ACK and persist timers. 16384 keeps 16 KiB TCP segments both ways (downloads as
   fast as at 1500, uploads several times faster). Measured: drivers/UMNet/STATUS.md. */
#define UMNET_MTU_DEFAULT 16384u

struct umnet_dev;

/* default config (fills the default deny list) */
void umnet_cfg_default(struct umnet_cfg *cfg);
/* "a.b.c.d/n" -> appended to cfg->deny_*; 0 ok, -1 bad syntax or list full */
int umnet_cfg_add_deny(struct umnet_cfg *cfg, const char *cidr);
uint64_t umnet_shm_size(const struct umnet_cfg *cfg);
/* initialises the shm, creates the slirp instance and the "xnu-um-net" thread. 0 or -errno */
int umnet_create(const struct umnet_env *env, const struct umnet_cfg *cfg, const struct umsl_api *api,
                 struct umnet_dev **out);
/* doorbell (UMNET_QUEUE_*); cheap and non-blocking (one eventfd write); callable from vCPU threads */
void umnet_notify(struct umnet_dev *d, uint32_t queue);
void umnet_destroy(struct umnet_dev *d);

struct umnet_stats {
	uint64_t tx_frames, tx_dropped, tx_denied, rx_frames, rx_dropped, rx_backlogged, tx_csum;
};
void umnet_get_stats(struct umnet_dev *d, struct umnet_stats *st);

/* Policy self-check over the whole host process (/proc/self/fd + /proc/net/{tcp,udp,tcp6,udp6}): counts its
   sockets; a TCP socket in LISTEN state or a UDP socket bound to a port below 32768 (an explicit bind, not the
   kernel's ephemeral choice) is a violation. Each socket is described in report (one line each, truncated to len).
   The net thread runs it every 30 s and at shutdown and logs any violation. Returns the number of violations. */
struct umnet_audit { unsigned sockets, tcp, tcp_listen, udp, violations; };
int umnet_socket_audit(struct umnet_audit *a, char *report, size_t len);

/* pure helpers (unit-tested) */
/* 1 if an Ethernet frame carries IPv4 to a denied destination, or IPv6 to fd00:ec2::254 (the instance-metadata
   service's IPv6 address; dropped unless no_default_deny) */
int umnet_frame_denied(const struct umnet_cfg *cfg, const uint8_t *frame, uint32_t len);
/* UMNET_DESC_CSUM: complete the TCP/UDP checksum of an IPv4/IPv6 frame (the field holds the pseudo-header sum);
   1 done, 0 not such a frame (unchanged) */
int umnet_tx_csum(uint8_t *frame, uint32_t len);

#endif
