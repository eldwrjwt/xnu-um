/*
 * xnu-um: a stand-in for the Quarantine kext's "apply to process" policy call, until Quarantine.kext loads.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 *
 * libquarantine talks to Quarantine.kext through __mac_syscall("Quarantine", call, args). With no
 * policy of that name the kernel returns ENOPOLICY, and _qtn_proc_apply_to_pid() turns that into -2.
 * cfprefsd configures its own process quarantine at startup and treats any failure as fatal:
 *     Failure to configure quarantine: qtn_proc_apply_to_self() failed. Exiting daemon.
 * so it exits with status 254 (-2), launchd respawns it, and every CFPreferences client (sw_vers
 * among them) waits on it forever.
 *
 * This policy registers the name "Quarantine" with only mpo_policy_syscall, and answers:
 *   - proc apply (0x57, called by _qtn_proc_apply_to_pid with a 0x48-byte argument block): 0, as if
 *     the process quarantine label had been set. Nothing is recorded or enforced;
 *   - everything else (the file, mount and tracking calls 0x50-0x53, 0x58, 0x59, 0xb4-0xbb, whose
 *     output buffers a stand-in cannot fill): ENOPOLICY, the same answer as before this policy
 *     existed, which libquarantine reports as "quarantine not available".
 * If another policy named "Quarantine" with a policy syscall is registered later (the real kext),
 * every call is forwarded to it. The stand-in is OFF by default while the real Quarantine.kext is
 * being brought up from the boot KC: it registers only with boot-arg um_quarantine_stub=1, and
 * never when the boot kernel collection contains com.apple.security.quarantine.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <security/mac_policy.h>
#include <security/mac_internal.h>
#include <pexpert/pexpert.h>

void um_quarantine_stub_register(void);
extern void um_stub_call_seen(const char *policy, struct proc *p, int call, int answer);     /* um_sandbox_stub.c */
extern bool um_kext_present(const char *bundle_id);   /* um_kext.cpp */

#define UM_QTN_CALL_PROC_APPLY  0x57

static struct mac_policy_conf um_quarantine_conf;
static int um_quarantine_stub = 0;     /* opt-in for now: boot-arg um_quarantine_stub=1 */
uint64_t um_quarantine_stub_calls[3];   /* pretended proc applies, forwarded, ENOPOLICY */

static const char um_quarantine_name[] = "Quarantine";

/* The real Quarantine policy, if one registered after this one: its mpo_policy_syscall, else NULL. */
static mpo_policy_syscall_t *
um_quarantine_real(void)
{
	mpo_policy_syscall_t *fn = NULL;
	u_int i;

	for (i = 0; i < mac_policy_list.staticmax; i++) {
		struct mac_policy_conf *mpc = mac_policy_list.entries[i].mpc;

		if (mpc != NULL && mpc != &um_quarantine_conf && strcmp(mpc->mpc_name, "Quarantine") == 0 &&
		    mpc->mpc_ops->mpo_policy_syscall != NULL) {
			return mpc->mpc_ops->mpo_policy_syscall;
		}
	}
	if (mac_policy_list_conditional_busy() != 0) {
		for (; i <= mac_policy_list.maxindex && fn == NULL; i++) {
			struct mac_policy_conf *mpc = mac_policy_list.entries[i].mpc;

			if (mpc != NULL && mpc != &um_quarantine_conf && strcmp(mpc->mpc_name, "Quarantine") == 0 &&
			    mpc->mpc_ops->mpo_policy_syscall != NULL) {
				fn = mpc->mpc_ops->mpo_policy_syscall;
			}
		}
		mac_policy_list_unbusy();
	}
	return fn;
}

static int
um_quarantine_policy_syscall(struct proc *p, int call, user_addr_t arg)
{
	mpo_policy_syscall_t *real = um_quarantine_real();

	if (real != NULL) {
		os_atomic_inc(&um_quarantine_stub_calls[1], relaxed);
		return real(p, call, arg);
	}
	if (call == UM_QTN_CALL_PROC_APPLY) {
		os_atomic_inc(&um_quarantine_stub_calls[0], relaxed);
		um_stub_call_seen(um_quarantine_name, p, call, 0);
		return 0;
	}
	os_atomic_inc(&um_quarantine_stub_calls[2], relaxed);
	um_stub_call_seen(um_quarantine_name, p, call, ENOPOLICY);
	return ENOPOLICY;
}

static struct mac_policy_ops um_quarantine_ops = {
	.mpo_policy_syscall = um_quarantine_policy_syscall,
};

static struct mac_policy_conf um_quarantine_conf = {
	.mpc_name            = "Quarantine",
	.mpc_fullname        = "xnu-um Quarantine stand-in",
	.mpc_labelnames      = NULL,
	.mpc_labelname_count = 0,
	.mpc_ops             = &um_quarantine_ops,
	.mpc_loadtime_flags  = 0,
	.mpc_field_off       = NULL,
	.mpc_runtime_flags   = 0,
};

static mac_policy_handle_t um_quarantine_handle;

void
um_quarantine_stub_register(void)
{
	int err;

	PE_parse_boot_argn("um_quarantine_stub", &um_quarantine_stub, sizeof(um_quarantine_stub));
	if (!um_quarantine_stub) {
		printf("xnu-um: Quarantine stand-in off (boot-arg um_quarantine_stub=1 enables it)\n");
		return;
	}
	if (um_kext_present("com.apple.security.quarantine")) {
		printf("xnu-um: Quarantine kext present; Quarantine stand-in not registered\n");
		return;
	}
	err = mac_policy_register(&um_quarantine_conf, &um_quarantine_handle, NULL);
	printf("xnu-um: Quarantine stand-in MACF policy %s (err %d)\n", err ? "not registered" : "registered", err);
}
