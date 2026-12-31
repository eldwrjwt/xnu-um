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
 *   - SANDBOX check (2): 0 without writing the result word, which libsystem_sandbox reads as "allowed". With um_os27=1 the
 *     result word is written too, as 0: "allowed", and without an operation "not in a sandbox". It is 8 bytes in macOS 27, its
 *     address is the first word of the argument. A caller there may start from another value (a64run: 1);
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
 *
 * Every call to this stand-in and to the Quarantine one is listed on the console by policy, number, answer and program: at the first call,
 * and again when the count reaches 10, 100, 1000 and so on. So the last line of a pair is a lower bound of its count.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <security/mac_policy.h>
#include <security/mac_internal.h>
#include <sys/proc_internal.h>
#include <sys/um_os27.h>
#include <kern/locks.h>
#include <pexpert/pexpert.h>

void um_sandbox_stub_register(void);
void um_stub_call_seen(const char *policy, struct proc *p, int call, int answer);
extern bool um_kext_present(const char *bundle_id);   /* um_kext.cpp */

static struct mac_policy_conf um_sandbox_conf;
static int um_sandbox_stub = 1;
uint64_t um_sandbox_stub_calls[4];      /* allowed checks, pretended applies, forwarded, ENOPOLICY */

/* one entry per policy, number, answer and program */
static struct um_stub_pair {
	const char *policy;             /* a literal of the caller, NULL: free */
	int         call;
	int         answer;
	char        comm[MAXCOMLEN + 1];
	uint64_t    count;
	uint64_t    next;               /* the count that is printed next */
} um_stub_pairs[512];
static LCK_GRP_DECLARE(um_stub_grp, "um_stub_calls");
static LCK_SPIN_DECLARE(um_stub_lock, &um_stub_grp);

void
um_stub_call_seen(const char *policy, struct proc *p, int call, int answer)
{
	char comm[MAXCOMLEN + 1];
	uint64_t say = 0;
	bool full = false;
	static bool full_said;
	u_int i;

	strlcpy(comm, p->p_comm, sizeof(comm));
	lck_spin_lock(&um_stub_lock);
	for (i = 0; i < sizeof(um_stub_pairs) / sizeof(um_stub_pairs[0]); i++) {
		struct um_stub_pair *e = &um_stub_pairs[i];

		if (e->policy == NULL) {
			e->policy = policy;
			e->call = call;
			e->answer = answer;
			strlcpy(e->comm, comm, sizeof(e->comm));
			e->next = 1;
		} else if (e->call != call || e->answer != answer || e->policy != policy || strcmp(e->comm, comm) != 0) {
			continue;
		}
		if (++e->count == e->next) {
			say = e->count;
			e->next *= 10;
		}
		break;
	}
	if (i == sizeof(um_stub_pairs) / sizeof(um_stub_pairs[0]) && !full_said) {
		full = full_said = true;
	}
	lck_spin_unlock(&um_stub_lock);
	if (say != 0) {
		printf("xnu-um: %s stand-in: call %#x by %s: answer %d, count %llu\n", policy, call, comm, answer, say);
	}
	if (full) {
		printf("xnu-um: the list of stand-in calls is full: further pairs are not listed\n");
	}
}

static const char um_sandbox_name[] = "Sandbox";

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
	const uint64_t allowed = 0;
	uint64_t result;
	int err = 0;

	if (real != NULL) {
		os_atomic_inc(&um_sandbox_stub_calls[2], relaxed);
		return real(p, call, arg);
	}
	switch (call) {
	case 2:                 /* check: result word left 0 = allowed; macOS 27: written */
		if (um_os27) {
			err = copyin(arg, &result, sizeof(result));
			if (err == 0) {
				err = copyout(&allowed, (user_addr_t)result, sizeof(allowed));
			}
		}
		if (err != 0) {
			um_stub_call_seen(um_sandbox_name, p, call, err);
			return err;
		}
		os_atomic_inc(&um_sandbox_stub_calls[0], relaxed);
		um_stub_call_seen(um_sandbox_name, p, call, 0);
		return 0;
	case 0:                 /* set profile */
	case 1:                 /* init with parameters (builtin profile) */
	case 3:                 /* note */
	case 0x16:              /* builtin query: the named builtin profile exists */
		os_atomic_inc(&um_sandbox_stub_calls[1], relaxed);
		um_stub_call_seen(um_sandbox_name, p, call, 0);
		return 0;
	default:
		os_atomic_inc(&um_sandbox_stub_calls[3], relaxed);
		um_stub_call_seen(um_sandbox_name, p, call, ENOPOLICY);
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
