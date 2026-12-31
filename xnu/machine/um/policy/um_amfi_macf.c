/*
 * xnu-um: the one AppleMobileFileIntegrity MACF hook the exec path depends on.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 *
 * The kernel never sets CS_SIGNED itself: AMFI's vnode_check_signature hook does it once it has
 * accepted a code directory. Without it, process_signature() (kern_exec.c) treats every image as
 * unsigned and, when the parent task has a task access port, sends find_code_signature to taskgated
 * and waits uninterruptibly for the reply. launchd installs that port for itself, so every daemon it
 * spawns inherits it. On a real macOS 26 boot this left 70 children stuck in posix_spawn ->
 * process_signature -> find_code_signature, waiting for a taskgated that would have to be spawned
 * the same way.
 *
 * This stand-in accepts what ubc_cs_blob_add() has already validated (code directory hashes, CS_VALID)
 * and adds what AMFI would add without a trust cache:
 *   - CS_SIGNED on every blob;
 *   - CS_PLATFORM_BINARY when the signature is not ad hoc and has no team ID (Apple's own signing);
 *   - the signature's XML entitlements as the blob's OSEntitlements object (um_amfi_ent.cpp).
 * It does not check certificates or entitlements. It is registered only when the real AMFI kext is
 * absent (see um_amfi_shim.c).
 *
 * With um_amfi_met=1 and um_os27=1 (test machines of macOS 27 only, off otherwise) a second policy takes the
 * name "AMFI" and answers one call of __mac_syscall("AMFI", call, args): 0x66, "does this process meet this
 * requirement", with 0, which libxpc reads as "met". NOTHING IS CHECKED, so every process passes for every other.
 * Without a policy of that name the answer is ENOPOLICY, and libxpc ends the asking service with a failed
 * assertion. Every other call still hears ENOPOLICY; dyld's own call (0x5a) depends on that.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/codesign.h>
#include <sys/ubc_internal.h>
#include <sys/errno.h>
#include <sys/um_os27.h>
#include <kern/cs_blobs.h>
#include <libkern/OSByteOrder.h>
#include <security/mac_policy.h>
#include <pexpert/pexpert.h>

void um_amfi_macf_register(void);
extern void um_ent_attach(struct cs_blob *blob);        /* um_amfi_ent.cpp */
extern void um_stub_call_seen(const char *policy, struct proc *p, int call, int answer);     /* um_sandbox_stub.c */

#define UM_AMFI_CALL_MATCHES    0x66

static int um_amfi_macf_platform = 1;   /* boot-arg um_amfi_platform=0 turns the platform-binary rule off */

static bool
um_amfi_has_teamid(struct cs_blob *blob)
{
	const CS_CodeDirectory *cd = blob ? blob->csb_cd : NULL;

	if (cd == NULL) {
		return false;
	}
	return ntohl(cd->version) >= CS_SUPPORTSTEAMID && cd->teamOffset != 0;
}

static int
um_amfi_vnode_check_signature(__unused struct vnode *vp, __unused struct label *label,
    __unused cpu_type_t cpu_type, struct cs_blob *cs_blob, unsigned int *cs_flags,
    __unused unsigned int *signer_type, __unused int flags, __unused unsigned int platform,
    __unused char **fatal_failure_desc, __unused size_t *fatal_failure_desc_len)
{
	*cs_flags |= CS_SIGNED;
	if (cs_blob != NULL) {
		um_ent_attach(cs_blob);         /* entitlements for amfi->OSEntitlements and csops */
	}
	if (um_amfi_macf_platform && !(*cs_flags & CS_ADHOC) && !um_amfi_has_teamid(cs_blob)) {
		*cs_flags |= CS_PLATFORM_BINARY;
	}
	return 0;
}

static struct mac_policy_ops um_amfi_ops = {
	.mpo_vnode_check_signature = um_amfi_vnode_check_signature,
};

static struct mac_policy_conf um_amfi_conf = {
	.mpc_name            = "um_amfi",
	.mpc_fullname        = "xnu-um AppleMobileFileIntegrity stand-in",
	.mpc_labelnames      = NULL,
	.mpc_labelname_count = 0,
	.mpc_ops             = &um_amfi_ops,
	.mpc_loadtime_flags  = 0,
	.mpc_field_off       = NULL,
	.mpc_runtime_flags   = 0,
};

static mac_policy_handle_t um_amfi_handle;

static int um_amfi_met = 0;             /* boot-arg um_amfi_met=1, only with um_os27=1 */
static const char um_amfi_met_name[] = "AMFI";

static int
um_amfi_met_policy_syscall(struct proc *p, int call, __unused user_addr_t arg)
{
	if (call != UM_AMFI_CALL_MATCHES) {
		return ENOPOLICY;
	}
	um_stub_call_seen(um_amfi_met_name, p, call, 0);
	return 0;
}

static struct mac_policy_ops um_amfi_met_ops = {
	.mpo_policy_syscall = um_amfi_met_policy_syscall,
};

static struct mac_policy_conf um_amfi_met_conf = {
	.mpc_name            = um_amfi_met_name,
	.mpc_fullname        = "xnu-um stand-in for one AMFI call",
	.mpc_labelnames      = NULL,
	.mpc_labelname_count = 0,
	.mpc_ops             = &um_amfi_met_ops,
	.mpc_loadtime_flags  = 0,
	.mpc_field_off       = NULL,
	.mpc_runtime_flags   = 0,
};

static mac_policy_handle_t um_amfi_met_handle;

void
um_amfi_macf_register(void)
{
	int err;

	PE_parse_boot_argn("um_amfi_platform", &um_amfi_macf_platform, sizeof(um_amfi_macf_platform));
	err = mac_policy_register(&um_amfi_conf, &um_amfi_handle, NULL);
	printf("xnu-um: AMFI stand-in MACF policy %s (err %d, platform rule %s)\n",
	    err ? "not registered" : "registered", err, um_amfi_macf_platform ? "on" : "off");
	PE_parse_boot_argn("um_amfi_met", &um_amfi_met, sizeof(um_amfi_met));
	if (um_amfi_met == 1 && um_os27) {
		err = mac_policy_register(&um_amfi_met_conf, &um_amfi_met_handle, NULL);
		printf("xnu-um: um_amfi_met=1: every process counts as meeting every code requirement (call 0x66), "
		    "nothing is checked; policy %s (err %d)\n", err ? "not registered" : "registered", err);
	}
}
