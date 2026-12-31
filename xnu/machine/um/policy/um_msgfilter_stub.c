/*
 * xnu-um: permissive Mach message filter callbacks, until Sandbox.kext loads.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * On macOS, Sandbox.kext registers the Mach message filter callbacks (mach_msg_filter_register_callback,
 * osfmk/kern/mach_filter.h). Without them, mach_port_is_connection_for_service() fails with
 * KERN_NOT_SUPPORTED (mach_msg_filter_at_least(MACH_MSG_FILTER_CALLBACKS_VERSION_1) is false,
 * osfmk/ipc/mach_port.c). A libxpc listener on a launchd service port asks that for every new peer
 * connection, gets 46, and drops the connection. So cfprefsd stays up but serves nobody, and its
 * clients (sw_vers, every CFPreferences user) block on a full queue with MACH_SEND_TIMED_OUT.
 *
 * These callbacks are permissive:
 *   - a service port gets no sandbox label (alloc returns KERN_SUCCESS with *sblabel = NULL), so
 *     mach_port_is_connection_for_service() takes its "nothing to check" path: KERN_SUCCESS, policy 0;
 *   - fetch_filter_policy allows every message (MACH_MSG_FILTER_POLICY_ALLOW);
 *   - the label callbacks are only reached with a non-NULL label, which never exists here.
 * They are not registered when the boot kernel collection contains com.apple.security.sandbox (the real
 * kext registers its own, and a second registration fails), or with boot-arg um_msgfilter_stub=0.
 */
#include <mach/mach_types.h>
#include <mach/port.h>
#include <kern/startup.h>
#include <os/atomic_private.h>
#include <kern/mach_filter.h>
#include <pexpert/pexpert.h>

extern bool um_kext_present(const char *bundle_id);   /* um_kext.cpp */

uint64_t um_msgfilter_stub_calls[2];    /* service port labels requested, filter policy queries */

static boolean_t
um_msgfilter_fetch_policy(struct task *task __unused, void *portlabel __unused, mach_msg_id_t msgid __unused,
    mach_msg_filter_id *fpid)
{
	os_atomic_inc(&um_msgfilter_stub_calls[1], relaxed);
	*fpid = MACH_MSG_FILTER_POLICY_ALLOW;
	return TRUE;
}

static kern_return_t
um_msgfilter_alloc_sblabel(mach_service_port_info_t info __unused, void **sblabel)
{
	os_atomic_inc(&um_msgfilter_stub_calls[0], relaxed);
	*sblabel = NULL;
	return KERN_SUCCESS;
}

static void
um_msgfilter_dealloc_sblabel(void *sblabel __unused)
{
}

static void *
um_msgfilter_derive_sblabel(void *service_port_sblabel __unused, boolean_t *send_side_filtering)
{
	*send_side_filtering = FALSE;
	return NULL;
}

static kern_return_t
um_msgfilter_conn_policy(void *service_port_sblabel __unused, void *connection_port_sblabel __unused, uint64_t *fpid)
{
	*fpid = 0;
	return KERN_SUCCESS;
}

static void
um_msgfilter_retain_sblabel(void *sblabel __unused)
{
}

static const struct mach_msg_filter_callbacks um_msgfilter_callbacks = {
	.version                          = MACH_MSG_FILTER_CALLBACKS_VERSION_1,
	.fetch_filter_policy              = um_msgfilter_fetch_policy,
	.alloc_service_port_sblabel       = um_msgfilter_alloc_sblabel,
	.dealloc_service_port_sblabel     = um_msgfilter_dealloc_sblabel,
	.derive_sblabel_from_service_port = um_msgfilter_derive_sblabel,
	.get_connection_port_filter_policy = um_msgfilter_conn_policy,
	.retain_sblabel                   = um_msgfilter_retain_sblabel,
};

static void
um_msgfilter_stub_register(void)
{
	int on = 1;
	int err;

	PE_parse_boot_argn("um_msgfilter_stub", &on, sizeof(on));
	if (!on) {
		printf("xnu-um: Mach message filter stand-in disabled by boot-arg\n");
		return;
	}
	if (um_kext_present("com.apple.security.sandbox")) {
		printf("xnu-um: Sandbox kext present; Mach message filter stand-in not registered\n");
		return;
	}
	err = mach_msg_filter_register_callback(&um_msgfilter_callbacks);
	printf("xnu-um: Mach message filter stand-in %s (err %d)\n", err ? "not registered" : "registered", err);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, um_msgfilter_stub_register);
