/*
 * The subset of the libslirp 4.x C ABI that host/backends/net uses, declared here so that the host builds without
 * libslirp-dev (the library itself, libslirp.so.0, is dlopen'ed at run time when --net is given; xnu-um-dev ships
 * libslirp0 4.8.0). Layouts follow libslirp's versioned SlirpConfig/SlirpCb contract: fields are only ever appended,
 * and the library reads no field beyond cfg->version. tests/net/abi_check.c compares every offset with the real
 * <slirp/libslirp.h> (xnu-um-net image).
 *
 * Only outbound use is declared: no hostfwd / guestfwd / exec / unix entry points, so this backend cannot ask the
 * library to open a listening socket (the only libslirp paths that call listen() are hostfwd and the emulation code,
 * which stays disabled: enable_emu = false).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_NET_SLIRP_ABI_H
#define UM_NET_SLIRP_ABI_H

#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct Slirp Slirp;
typedef ssize_t slirp_ssize_t;

enum {
	UMSL_POLL_IN = 1 << 0,
	UMSL_POLL_OUT = 1 << 1,
	UMSL_POLL_PRI = 1 << 2,
	UMSL_POLL_ERR = 1 << 3,
	UMSL_POLL_HUP = 1 << 4,
};

typedef slirp_ssize_t (*umsl_write_cb)(const void *buf, size_t len, void *opaque);
typedef void (*umsl_timer_cb)(void *opaque);
typedef int (*umsl_add_poll_cb)(int fd, int events, void *opaque);
typedef int (*umsl_get_revents_cb)(int idx, void *opaque);
typedef int umsl_timer_id;   /* enum SlirpTimerId (int-sized) */

struct umsl_cb {                         /* SlirpCb */
	umsl_write_cb send_packet;
	void (*guest_error)(const char *msg, void *opaque);
	int64_t (*clock_get_ns)(void *opaque);
	void *(*timer_new)(umsl_timer_cb cb, void *cb_opaque, void *opaque);
	void (*timer_free)(void *timer, void *opaque);
	void (*timer_mod)(void *timer, int64_t expire_time_ms, void *opaque);
	void (*register_poll_fd)(int fd, void *opaque);
	void (*unregister_poll_fd)(int fd, void *opaque);
	void (*notify)(void *opaque);
	/* SlirpConfig version 4 */
	void (*init_completed)(Slirp *slirp, void *opaque);
	void *(*timer_new_opaque)(umsl_timer_id id, void *cb_opaque, void *opaque);
};

struct umsl_config {                     /* SlirpConfig, version 4 */
	uint32_t version;
	/* v1 */
	int restricted;
	bool in_enabled;
	struct in_addr vnetwork;
	struct in_addr vnetmask;
	struct in_addr vhost;
	bool in6_enabled;
	struct in6_addr vprefix_addr6;
	uint8_t vprefix_len;
	struct in6_addr vhost6;
	const char *vhostname;
	const char *tftp_server_name;
	const char *tftp_path;
	const char *bootfile;
	struct in_addr vdhcp_start;
	struct in_addr vnameserver;
	struct in6_addr vnameserver6;
	const char **vdnssearch;
	const char *vdomainname;
	size_t if_mtu;
	size_t if_mru;
	bool disable_host_loopback;
	bool enable_emu;
	/* v2 */
	struct sockaddr_in *outbound_addr;
	struct sockaddr_in6 *outbound_addr6;
	/* v3 */
	bool disable_dns;
	/* v4 */
	bool disable_dhcp;
};
#define UMSL_CONFIG_VERSION 4u

/* the functions, resolved with dlsym */
struct umsl_api {
	Slirp *(*slirp_new)(const struct umsl_config *cfg, const struct umsl_cb *cb, void *opaque);
	void (*slirp_cleanup)(Slirp *slirp);
	void (*slirp_pollfds_fill)(Slirp *slirp, uint32_t *timeout_ms, umsl_add_poll_cb add_poll, void *opaque);
	void (*slirp_pollfds_poll)(Slirp *slirp, int select_error, umsl_get_revents_cb get_revents, void *opaque);
	void (*slirp_input)(Slirp *slirp, const uint8_t *pkt, int pkt_len);
	void (*slirp_handle_timer)(Slirp *slirp, umsl_timer_id id, void *cb_opaque);
	const char *(*slirp_version_string)(void);
};

/* dlopen libslirp.so.0 (or $XNU_UM_LIBSLIRP) once; 0 ok, -1 with a message in err */
int umsl_load(struct umsl_api *api, char *err, size_t errlen);

#endif
