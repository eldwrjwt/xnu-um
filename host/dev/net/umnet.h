/*
 * xnu-um host network device: the "net0" ring device (include/um/dev_net.h) on one side, a link to a back end on the
 * other. No dependency on host/core, so tests/net drives it with a memfd "guest RAM" and a fake guest.
 *
 * The link (one interface for every back end and both host modes): an AF_UNIX SOCK_SEQPACKET socket, one Ethernet
 * frame per packet in each direction (no FCS, 14..max_frame bytes, max_frame = mtu + 14). The back end today is the
 * NAT helper xnu-um-net (natmain.c: libslirp in its own process, loaded at run time); a TAP bridge or a NAT that
 * another program provides would be other peers of the same link. When the peer goes away (the socket reads end of
 * file or fails), the device reports link down to the guest and drops what the guest still sends; the guest goes on.
 *
 * Network seen by the guest (the NAT's): 10.0.2.0/24, gateway 10.0.2.2, DNS 10.0.2.3, DHCP pool from 10.0.2.15; IPv6
 * (when the host has an IPv6 default route, or ipv6=on) the ULA prefix fd00:10:0:2::/64, gateway fd00:10:0:2::2, DNS
 * fd00:10:0:2::3.
 *
 * Security policy (outbound only; the rules are netpol.h's table):
 *  - the host copies each TX frame out of guest RAM first, completes its checksum and checks its IP destination
 *    against the table on that copy (umnp_frame_check), so the guest cannot change a frame after the check; refused
 *    frames never reach the link;
 *  - the helper checks every address its sockets connect or send to against the same table again (natguard.c), so a
 *    redirect inside the NAT cannot get around it; it opens no listening socket, and its own socket audit (nataudit.c)
 *    reports any;
 *  - the helper runs as its own process: its fds are the link and the control socket only, it keeps the host's
 *    network namespace but gets its own user, IPC and mount namespaces when the host allows them, and after start it
 *    runs under Landlock (no file access) and a seccomp allowlist (no exec, no new files, IPv4/IPv6 sockets only).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_NET_UMNET_H
#define UM_NET_UMNET_H

#include <stddef.h>
#include <stdint.h>
#include "netpol.h"

struct umnet_env {
	void    *shm;                    /* host VA of the device window (guest RAM) */
	uint64_t shm_size;
	/* all of guest RAM, for TX scatter-gather (UMNET_F_TX_SG); ram == NULL: not offered */
	void    *ram;                    /* host VA of guest-physical ram_pa */
	uint64_t ram_pa, ram_size;
	/* optional: copy len bytes of guest memory at pa outside [ram_pa, ram_pa + ram_size) into dst; 0, or -1 (not
	   guest memory the device may read: the frame is dropped). The fast mode's kernel heap lives there (net_module.c) */
	int    (*read_pa)(void *ctx, uint64_t pa, void *dst, uint32_t len);
	void   (*raise_irq)(void *ctx);  /* raise the device's interrupt line; any host thread */
	void   (*log)(void *ctx, const char *msg);  /* optional */
	void    *ctx;
};

struct umnet_cfg {
	uint8_t  mac[6];                 /* guest MAC; all-zero = 52:54:00:12:34:56 (the libslirp/qemu default) */
	uint32_t tx_slots, rx_slots;     /* descriptors; 0 = 256 each (rx: 1024 with an MTU above 1500) */
	uint32_t rx_bufs;                /* RX buffer pool; 0 = 2 * rx_slots */
	const char *pcap_path;           /* optional: every frame, both directions, LINKTYPE_ETHERNET */
	struct umnp pol;                 /* the policy table (netpol.h) */
	int      verbose;
	int      prof;                   /* 1: latency histograms + rates every 5 s; host ns in each RX buffer's last 8 bytes */
	uint32_t mtu;                    /* link MTU, 1280..UMNET_MTU_MAX; 0 = UMNET_MTU_DEFAULT (a 2.0 guest stays at 1500) */
	int      no_csum;                /* 1: do not offer checksum offload (UMNET_F_CSUM) */
	const char *peer_name;           /* shown in the device header, e.g. "slirp 4.8.0" */
};

/* Default link MTU (mtu= overrides, up to UMNET_MTU_MAX). xnu keys its delayed-ACK and receive window-update
   thresholds on the connection's t_maxseg, which is the guest's own MSS (MTU - 40), and libslirp sends from a 128 KiB
   buffer in segments of up to min(MTU - 40, 32768) whatever MSS the guest offers. With MTU 32768 or more, downloads
   stall at 1-2 MB/s on 100 ms delayed-ACK and persist timers. 16384 keeps 16 KiB TCP segments both ways (downloads as
   fast as at 1500, uploads several times faster). */
#define UMNET_MTU_DEFAULT 16384u

struct umnet_dev;

void umnet_cfg_default(struct umnet_cfg *cfg);
uint64_t umnet_shm_size(const struct umnet_cfg *cfg);
/* initialises the shm and starts the "xnu-um-net" thread on link_fd (see above; the caller keeps it and closes it
   after umnet_destroy). link_fd < 0: the link is down from the start. 0 or -errno */
int umnet_create(const struct umnet_env *env, const struct umnet_cfg *cfg, int link_fd, struct umnet_dev **out);
/* doorbell (UMNET_QUEUE_*); cheap and non-blocking (one eventfd write); callable from vCPU threads */
void umnet_notify(struct umnet_dev *d, uint32_t queue);
/* the back end is gone (e.g. its process exited): link down, as if the link had ended; why goes into the one log
   line (none if the link was already down). Any thread */
void umnet_link_down(struct umnet_dev *d, const char *why);
void umnet_destroy(struct umnet_dev *d);

struct umnet_stats {
	uint64_t tx_frames, tx_dropped, tx_denied, rx_frames, rx_dropped, rx_held, tx_csum, link_full;
	int link_up;
};
void umnet_get_stats(struct umnet_dev *d, struct umnet_stats *st);

/* UMNET_DESC_CSUM: complete the TCP/UDP checksum of an IPv4/IPv6 frame (the field holds the pseudo-header sum);
   1 done, 0 not such a frame (unchanged). Pure, unit-tested */
int umnet_tx_csum(uint8_t *frame, uint32_t len);

#endif
