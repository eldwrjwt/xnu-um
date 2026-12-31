/*
 * xnu-um: a permissive stand-in for the Sandbox kext's policy system call, until Sandbox.kext loads.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 *
 * libsystem_sandbox talks to Sandbox.kext through __mac_syscall("Sandbox", call, args). With no
 * policy of that name the kernel returns ENOPOLICY, and sandbox_check() returns -1. launchd treats
 * that as a denial: with launchd_log_serial=1 a real macOS 26 boot logs
 *     denied lookup: name = com.apple.SystemConfiguration.configd, flags = 0x8, requestor = configd[35],
 *     error = 159: Sandbox restriction
 * and the client gets BOOTSTRAP_NOT_PRIVILEGED (1100). configd's plugins then run with a NULL
 * SCDynamicStore session and crash on a NULL dispatch queue / run-loop source.
 *
 * This policy registers the name "Sandbox" with only mpo_policy_syscall, and answers:
 *   - SANDBOX check (2): 0 without writing the result word, which libsystem_sandbox reads as "allowed";
 *   - set profile (0), init with parameters (1), note (3): 0, as if the profile had been applied
 *     (nothing is enforced; the system is permissive, like the AMFI stand-in);
 *   - builtin query (0x16): 0, "a builtin profile of that name exists". opendirectoryd asks for its
 *     builtin profile, then looks for /System/Library/Sandbox/Profiles/com.apple.opendirectoryd.sb,
 *     and exits 71 when neither exists;
 *   - everything else: ENOPOLICY, the same answer as before this policy existed.
 * If another policy named "Sandbox" with a policy syscall is registered later (the real kext loaded
 * as a kext), every call is forwarded to it, so this stand-in never shadows the real one. It is not
 * registered at all when the boot kernel collection contains com.apple.security.sandbox, or with
 * boot-arg um_sandbox_stub=0.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <security/mac_policy.h>
#include <security/mac_internal.h>
#include <pexpert/pexpert.h>

void um_sandbox_stub_register(void);
extern bool um_kext_present(const char *bundle_id);   /* um_kext.cpp */

static struct mac_policy_conf um_sandbox_conf;
static int um_sandbox_stub = 1;
uint64_t um_sandbox_stub_calls[4];      /* allowed checks, pretended applies, forwarded, ENOPOLICY */

/* The real Sandbox policy, if one registered after this one: its mpo_policy_syscall, else NULL. */
static mpo_policy_syscall_t *
um_sandbox_real(void)
{
	mpo_policy_syscall_t *fn = NULL;
	u_int i;

	for (i = 0; i < mac_policy_list.staticmax; i++) {
		struct mac_policy_conf *mpc = mac_policy_list.entries[i].mpc;

		if (mpc != NULL && mpc != &um_sandbox_conf && strcmp(mpc->mpc_name, "Sandbox") == 0 &&
		    mpc->mpc_ops->mpo_policy_syscall != NULL) {
			return mpc->mpc_ops->mpo_policy_syscall;
		}
	}
	if (mac_policy_list_conditional_busy() != 0) {
		for (; i <= mac_policy_list.maxindex && fn == NULL; i++) {
			struct mac_policy_conf *mpc = mac_policy_list.entries[i].mpc;

			if (mpc != NULL && mpc != &um_sandbox_conf && strcmp(mpc->mpc_name, "Sandbox") == 0 &&
			    mpc->mpc_ops->mpo_policy_syscall != NULL) {
				fn = mpc->mpc_ops->mpo_policy_syscall;
			}
		}
		mac_policy_list_unbusy();
	}
	return fn;
}

static int
um_sandbox_policy_syscall(struct proc *p, int call, user_addr_t arg)
{
	mpo_policy_syscall_t *real = um_sandbox_real();

	if (real != NULL) {
		os_atomic_inc(&um_sandbox_stub_calls[2], relaxed);
		return real(p, call, arg);
	}
	switch (call) {
	case 2:                 /* check: result word left 0 = allowed */
		os_atomic_inc(&um_sandbox_stub_calls[0], relaxed);
		return 0;
	case 0:                 /* set profile */
	case 1:                 /* init with parameters (builtin profile) */
	case 3:                 /* note */
	case 0x16:              /* builtin query: the named builtin profile exists */
		os_atomic_inc(&um_sandbox_stub_calls[1], relaxed);
		return 0;
	default:
		os_atomic_inc(&um_sandbox_stub_calls[3], relaxed);
		return ENOPOLICY;
	}
}

static struct mac_policy_ops um_sandbox_ops = {
	.mpo_policy_syscall = um_sandbox_policy_syscall,
};

static struct mac_policy_conf um_sandbox_conf = {
	.mpc_name            = "Sandbox",
	.mpc_fullname        = "xnu-um permissive Sandbox stand-in",
	.mpc_labelnames      = NULL,
	.mpc_labelname_count = 0,
	.mpc_ops             = &um_sandbox_ops,
	.mpc_loadtime_flags  = 0,
	.mpc_field_off       = NULL,
	.mpc_runtime_flags   = 0,
};

static mac_policy_handle_t um_sandbox_handle;

void
um_sandbox_stub_register(void)
{
	int err;

	PE_parse_boot_argn("um_sandbox_stub", &um_sandbox_stub, sizeof(um_sandbox_stub));
	if (!um_sandbox_stub) {
		printf("xnu-um: Sandbox stand-in disabled by boot-arg\n");
		return;
	}
	if (um_kext_present("com.apple.security.sandbox")) {
		printf("xnu-um: Sandbox kext present; Sandbox stand-in not registered\n");
		return;
	}
	err = mac_policy_register(&um_sandbox_conf, &um_sandbox_handle, NULL);
	printf("xnu-um: Sandbox stand-in MACF policy %s (err %d)\n", err ? "not registered" : "registered", err);
}
