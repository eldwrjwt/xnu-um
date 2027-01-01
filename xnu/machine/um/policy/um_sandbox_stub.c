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
 * This policy registers the name "Sandbox" with mpo_policy_syscall (and the end of a process, to free the handles
 * described below), and answers:
 *   - SANDBOX check (2): 0 without writing the result word, which libsystem_sandbox reads as "allowed". With um_os27=1 the
 *     result word is written too, as 0: "allowed", and without an operation "not in a sandbox". It is 8 bytes in macOS 27, its
 *     address is the first word of the argument. A caller there may start from another value (a64run: 1);
 *   - set profile (0), init with parameters (1), note (3): 0, as if the profile had been applied
 *     (nothing is enforced; the system is permissive, like the AMFI stand-in);
 *   - builtin query (0x16): 0, "a builtin profile of that name exists". opendirectoryd asks for its
 *     builtin profile, then looks for /System/Library/Sandbox/Profiles/com.apple.opendirectoryd.sb,
 *     and exits 71 when neither exists;
 *   - with um_sandbox_answers=1 and um_os27=1 (test machines of macOS 27 only, off otherwise): a storage class on a
 *     folder (0x105, 0x108) and sandbox extensions (0x5 issue, 0x6 consume, 0x7 release), see below; and the question
 *     0xc, "may this open file be used for writing" (cfprefsd before it saves): 0, allowed, if the descriptor is an
 *     open file, else EBADF. macOS 27's dirhelper takes a new cache folder away again when 0x105 fails. A process that
 *     was answered 0 to its own call 0 then counts as "in a sandbox" until it ends: a check (2) of its pid that names
 *     no operation gets 1. A check that names one stays "allowed". 0x4b, "register an app container" (secinitd, after
 *     it made the container folder): 0. The call hands nothing back; nothing is recorded or protected. 0x1f, "use this
 *     path pattern from now on" (sandboxd, for the rules about home folders): 0, the same way. Refused, sandboxd sends
 *     the patterns again without end (over a million calls in ten minutes) and grows. Its question for the pattern in use
 *     (0x20) stays refused: there is none. The text security.mac.sandbox.sentinel can be read, see below;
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
#include <sys/file.h>
#include <sys/vnode_internal.h>
#include <sys/uio_internal.h>
#include <sys/xattr.h>
#include <sys/sysctl.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/crypto/crypto_internal.h>
#include <pexpert/pexpert.h>

void um_sandbox_stub_register(void);
void um_stub_call_seen(const char *policy, struct proc *p, int call, int answer);
extern bool um_kext_present(const char *bundle_id);   /* um_kext.cpp */

static struct mac_policy_conf um_sandbox_conf;
static int um_sandbox_stub = 1;
static int um_sandbox_answers = 0;      /* boot-arg um_sandbox_answers=1, only with um_os27=1 */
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

/*
 * um_sandbox_answers only. 0x105: record a storage class on an open folder or file. 0x108: does it have this class?
 *
 * Read from 27's libsystem_sandbox: both take { fd (8 bytes), address of the class name }. rootless_mkdir_protected
 * makes the folder itself (mkdirat), calls 0x105, sets the file flags (fchflags), opens the folder again and calls
 * 0x108; when 0x105 fails it takes the folder away again. So the call's own work is the attribute com.apple.rootless
 * with the class name, without its final 0, the form Apple's own folders have.
 * Set through vn_setxattr as the caller, like fsetxattr: same rights, same errors, 0 only when the file system has
 * stored it.
 * NOT checked: the entitlement com.apple.rootless.storage.CLASS that the real kext asks for; and nothing keeps other
 * programs from writing into the folder, as said of the whole stand-in: made and marked, but not protected.
 */
#define UM_ROOTLESS_XATTR "com.apple.rootless"

static int
um_rootless_class(int call, user_addr_t arg)
{
	struct {
		uint64_t    fd;
		user_addr_t name;
	} a;
	char name[256], have[sizeof(name)];
	size_t len, got = 0;
	uio_t uio;
	vnode_t vp;
	int err;

	if ((err = copyin(arg, &a, sizeof(a))) != 0 ||
	    (err = copyinstr(a.name, name, sizeof(name), &len)) != 0) {
		return err;
	}
	len--;                          /* the final 0 */
	if (a.fd > INT_MAX) {
		return EBADF;
	}
	if ((err = file_vnode((int)a.fd, &vp)) != 0) {
		return err;
	}
	if ((err = vnode_getwithref(vp)) != 0) {
		file_drop((int)a.fd);
		return err;
	}
	uio = uio_create(1, 0, UIO_SYSSPACE, call == 0x105 ? UIO_WRITE : UIO_READ);
	if (call == 0x105) {
		uio_addiov(uio, CAST_USER_ADDR_T(name), len);
		err = vn_setxattr(vp, UM_ROOTLESS_XATTR, uio, 0, vfs_context_current());
	} else {
		uio_addiov(uio, CAST_USER_ADDR_T(have), sizeof(have));
		err = vn_getxattr(vp, UM_ROOTLESS_XATTR, uio, &got, 0, vfs_context_current());
		if (err == 0) {
			got = sizeof(have) - (size_t)uio_resid(uio);
			if (got != len || memcmp(have, name, len) != 0) {
				err = EPERM;
			}
		}
	}
	uio_free(uio);
	vnode_put(vp);
	file_drop((int)a.fd);
	return err;
}

/*
 * um_sandbox_answers only: sandbox extensions. An extension says "whoever shows this token may use that file (or
 * service)". No sandbox is in force here, so a token opens nothing that is not open already; but a service that hands
 * one on needs a real one, and its receiver a real handle.
 *
 * Read from 27's libsystem_sandbox (each word 8 bytes):
 *   0x5 issue:   { class, kind, name, flags, address for the token, pid, pid version }. Kind: 0 file, 1 mach service,
 *                2 IOKit class, 3 generic (no name). Flag 0x10000: only for this pid, 0x20000: and only for this
 *                version of it. The library gives 0x3ff0 bytes for the token.
 *   0x6 consume: { token, its length with the final 0, address for the handle (8 bytes) }
 *   0x7 release: { handle, 0, 0 }, or { 0, 0, path } for the caller's own extensions of this file
 * The token is text: 64 hex digits of HMAC-SHA256 over the rest, then kind, flags, pid, version, issuer, a random
 * number, the length of the class, class and name. The key is random, made at the first use after each boot, and
 * never leaves this file. So no list of issued tokens is kept, a token stays good when its issuer ends, and a changed
 * or invented one is refused.
 * Handles are kept in a table of fixed size, per process and token, with a count, as one token may be consumed more
 * than once. Release and the end of the process free them; ENOSPC when the table is full. A child does not inherit
 * them; across exec they live on, as the process stays the same.
 * NOT done: no check whether the issuer may give this extension away (without a sandbox it may), none whether the
 * file exists. The error numbers are our choice, not read from Apple's kext.
 */
#define UM_SBX_TOKEN_MAX        2048
#define UM_SBX_CLASS_MAX        256
#define UM_SBX_CHECK            65      /* the check value and its ';' */
#define UM_SBX_HEAD             75      /* then the fields of fixed width, see um_sbx_issue */
_Static_assert(UM_SBX_CHECK + UM_SBX_HEAD + UM_SBX_CLASS_MAX + MAXPATHLEN <= UM_SBX_TOKEN_MAX, "a token fits");
#define UM_SBX_FOR_PID          0x10000
#define UM_SBX_FOR_VERSION      0x20000

static struct um_sbx_handle {
	uint64_t    owner;              /* proc_uniqueid; the entry is free when count is 0 */
	uint64_t    handle;
	uint32_t    count;
	uint32_t    kind;
	uint8_t     token[32];          /* HMAC of the token's fields */
	uint8_t     name[32];           /* HMAC of the name, to release by path */
} um_sbx_handles[1024];
#define UM_SBX_HANDLES          (sizeof(um_sbx_handles) / sizeof(um_sbx_handles[0]))
static LCK_SPIN_DECLARE(um_sbx_lock, &um_stub_grp);
static LCK_MTX_DECLARE(um_sbx_key_lock, &um_stub_grp);
static uint8_t um_sbx_key[32];
static bool um_sbx_key_made;
static uint64_t um_sbx_next = 1;        /* the next handle; never 0 */
static uint32_t um_sbx_used;            /* entries in use */
extern void read_random(void *buffer, u_int numBytes);

static void
um_sbx_mac(const void *data, size_t len, uint8_t mac[32])
{
	lck_mtx_lock(&um_sbx_key_lock);
	if (!um_sbx_key_made) {
		read_random(um_sbx_key, sizeof(um_sbx_key));
		um_sbx_key_made = true;
	}
	lck_mtx_unlock(&um_sbx_key_lock);
	g_crypto_funcs->cchmac_fn(g_crypto_funcs->ccsha256_di, sizeof(um_sbx_key), um_sbx_key, len, data, mac);
}

static void
um_sbx_hex(const uint8_t mac[32], char to[64])
{
	for (int i = 0; i < 32; i++) {
		to[2 * i] = "0123456789abcdef"[mac[i] >> 4];
		to[2 * i + 1] = "0123456789abcdef"[mac[i] & 15];
	}
}

/* a field of our own making: small hex digits only */
static uint32_t
um_sbx_field(const char *t, int digits)
{
	uint32_t v = 0;

	for (; digits > 0; digits--, t++) {
		v = v << 4 | (uint32_t)(*t <= '9' ? *t - '0' : *t - 'a' + 10);
	}
	return v;
}

static int
um_sbx_issue(struct proc *p, user_addr_t arg)
{
	struct {
		user_addr_t class;
		uint64_t    kind;
		user_addr_t name;
		uint64_t    flags;
		user_addr_t token;
		uint64_t    pid;
		uint64_t    version;
	} a;
	char head[UM_SBX_HEAD + 1];
	char *token, *body, *class;
	size_t clen, nlen = 1;          /* both with the final 0 */
	uint64_t nonce;
	uint8_t mac[32];
	int err;

	if ((err = copyin(arg, &a, sizeof(a))) != 0) {
		return err;
	}
	if (a.kind > 3 || a.class == 0 || a.token == 0 || (a.name == 0) != (a.kind == 3) ||
	    a.flags > UINT32_MAX || ((a.flags & UM_SBX_FOR_PID) != 0 && a.pid > UINT32_MAX) ||
	    ((a.flags & UM_SBX_FOR_VERSION) != 0 && a.version > UINT32_MAX)) {
		return EINVAL;          /* the token has 32 bits for each: nothing is cut off */
	}
	token = kalloc_data(UM_SBX_TOKEN_MAX, Z_WAITOK | Z_ZERO);
	body = token + UM_SBX_CHECK;
	class = body + UM_SBX_HEAD;
	if ((err = copyinstr(a.class, class, UM_SBX_CLASS_MAX, &clen)) != 0 ||
	    (a.kind != 3 && (err = copyinstr(a.name, class + clen, MAXPATHLEN, &nlen)) != 0)) {
		goto out;
	}
	class[clen - 1] = ';';
	read_random(&nonce, sizeof(nonce));
	snprintf(head, sizeof(head), "%08x;%08x;%08x;%08x;%016llx;%016llx;%04x;", (uint32_t)a.kind,
	    (uint32_t)a.flags, (uint32_t)a.pid, (uint32_t)a.version, proc_uniqueid(p), nonce, (uint32_t)(clen - 1));
	memcpy(body, head, UM_SBX_HEAD);
	um_sbx_mac(body, UM_SBX_HEAD + clen + nlen - 1, mac);
	um_sbx_hex(mac, token);
	token[UM_SBX_CHECK - 1] = ';';
	err = copyout(token, a.token, UM_SBX_CHECK + UM_SBX_HEAD + clen + nlen);
out:
	kfree_data(token, UM_SBX_TOKEN_MAX);
	return err;
}

/* One use less of a handle (all == false), or none left. Called with the lock held. */
static void
um_sbx_drop(struct um_sbx_handle *h, bool all)
{
	h->count = all ? 0 : h->count - 1;
	if (h->count == 0) {
		um_sbx_used--;
	}
}

static int
um_sbx_consume(struct proc *p, user_addr_t arg)
{
	struct {
		user_addr_t token;
		uint64_t    len;
		user_addr_t handle;
	} a;
	struct um_sbx_handle *h, *room = NULL;
	char *token, *body, *name, want[64];
	uint8_t mac[32], nmac[32];
	uint64_t me = proc_uniqueid(p), handle = 0;
	uint32_t kind, flags, clen;
	static bool full_said;
	bool say = false;
	int err;

	if ((err = copyin(arg, &a, sizeof(a))) != 0) {
		return err;
	}
	/* the check value, the fields, a class of any length with its ';', and the final 0 */
	if (a.len < UM_SBX_CHECK + UM_SBX_HEAD + 2 || a.len > UM_SBX_TOKEN_MAX) {
		return EINVAL;
	}
	token = kalloc_data(UM_SBX_TOKEN_MAX, Z_WAITOK | Z_ZERO);
	body = token + UM_SBX_CHECK;
	if ((err = copyin(a.token, token, (size_t)a.len)) != 0) {
		goto out;
	}
	if (token[a.len - 1] != 0) {
		err = EINVAL;
		goto out;
	}
	um_sbx_mac(body, (size_t)a.len - 1 - UM_SBX_CHECK, mac);
	um_sbx_hex(mac, want);
	if (timingsafe_bcmp(want, token, sizeof(want)) != 0 || token[UM_SBX_CHECK - 1] != ';') {
		err = EINVAL;           /* not made here, not made in this boot, or changed */
		goto out;
	}
	/* from here on the text is our own */
	kind = um_sbx_field(body, 8);
	flags = um_sbx_field(body + 9, 8);
	clen = um_sbx_field(body + UM_SBX_HEAD - 5, 4);
	if (((flags & UM_SBX_FOR_PID) != 0 && um_sbx_field(body + 18, 8) != (uint32_t)proc_getpid(p)) ||
	    ((flags & UM_SBX_FOR_VERSION) != 0 && um_sbx_field(body + 27, 8) != (uint32_t)proc_pidversion(p))) {
		err = EPERM;            /* made for another process */
		goto out;
	}
	name = body + UM_SBX_HEAD + clen + 1;
	um_sbx_mac(name, strlen(name), nmac);

	lck_spin_lock(&um_sbx_lock);
	for (h = um_sbx_handles; h < um_sbx_handles + UM_SBX_HANDLES; h++) {
		if (h->count == 0) {
			room = room ? room : h;
		} else if (h->owner == me && memcmp(h->token, mac, sizeof(mac)) == 0) {
			break;
		}
	}
	if (h < um_sbx_handles + UM_SBX_HANDLES) {
		if (h->count == UINT32_MAX) {
			err = ENOSPC;
		} else {
			h->count++;
			handle = h->handle;
		}
	} else if (room != NULL) {
		h = room;
		h->owner = me;
		h->handle = handle = um_sbx_next++;
		h->count = 1;
		h->kind = kind;
		memcpy(h->token, mac, sizeof(mac));
		memcpy(h->name, nmac, sizeof(nmac));
		um_sbx_used++;
	} else {
		err = ENOSPC;
		say = !full_said;
		full_said = true;
	}
	lck_spin_unlock(&um_sbx_lock);
	if (say) {
		printf("xnu-um: Sandbox stand-in: the table of consumed extensions is full\n");
	}
	if (err == 0 && (err = copyout(&handle, a.handle, sizeof(handle))) != 0) {
		lck_spin_lock(&um_sbx_lock);
		if (h->count != 0 && h->owner == me && h->handle == handle) {
			um_sbx_drop(h, false);
		}
		lck_spin_unlock(&um_sbx_lock);
	}
out:
	kfree_data(token, UM_SBX_TOKEN_MAX);
	return err;
}

/*
 * um_sandbox_answers only: who has entered its sandbox. No sandbox stands behind it; programs that end when the kernel
 * does not confirm their own entry go on. An entry of the table above with a kind of its own and handle 0, so no
 * release finds it; the end of the process frees it. It lives on across exec; a child starts without it. When the table
 * is full, the process does not count as entered.
 */
#define UM_SBX_ENTERED          UINT32_MAX

static struct um_sbx_handle *
um_sbx_entry(uint64_t owner, struct um_sbx_handle **room)
{
	for (struct um_sbx_handle *h = um_sbx_handles; h < um_sbx_handles + UM_SBX_HANDLES; h++) {
		if (h->count == 0) {
			*room = *room ? *room : h;
		} else if (h->owner == owner && h->kind == UM_SBX_ENTERED) {
			return h;
		}
	}
	return NULL;
}

static void
um_sbx_enter(struct proc *p)
{
	uint64_t me = proc_uniqueid(p);
	struct um_sbx_handle *room = NULL;

	lck_spin_lock(&um_sbx_lock);
	if (um_sbx_entry(me, &room) == NULL && room != NULL) {
		memset(room, 0, sizeof(*room));
		room->owner = me;
		room->kind = UM_SBX_ENTERED;
		room->count = 1;
		um_sbx_used++;
	}
	lck_spin_unlock(&um_sbx_lock);
}

/*
 * The argument of a check: { address for the answer, pid, the operation and what belongs to it }. Only the first two
 * words are known; so the answer is 1 only when the next six are all 0, as in a question without an operation. For a
 * question with one, 1 would mean "denied".
 */
static uint64_t
um_sbx_entered(user_addr_t arg)
{
	struct um_sbx_handle *room = NULL;
	uint64_t q[8], who;
	struct proc *of;
	bool in;

	if (!um_sandbox_answers || copyin(arg, q, sizeof(q)) != 0 || q[1] == 0 || q[1] > INT_MAX ||
	    (q[2] | q[3] | q[4] | q[5] | q[6] | q[7]) != 0 || (of = proc_find((int)q[1])) == NULL) {
		return 0;
	}
	who = proc_uniqueid(of);
	proc_rele(of);
	lck_spin_lock(&um_sbx_lock);
	in = um_sbx_entry(who, &room) != NULL;
	lck_spin_unlock(&um_sbx_lock);
	return in;
}

static int
um_sbx_release(struct proc *p, user_addr_t arg)
{
	struct {
		uint64_t    handle;
		uint64_t    zero;
		user_addr_t path;
	} a;
	uint64_t me = proc_uniqueid(p);
	uint8_t nmac[32];
	int err;

	if ((err = copyin(arg, &a, sizeof(a))) != 0) {
		return err;
	}
	if ((a.handle == 0) == (a.path == 0)) {
		return EINVAL;
	}
	if (a.path != 0) {
		char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
		size_t len;

		err = copyinstr(a.path, path, MAXPATHLEN, &len);
		if (err == 0) {
			um_sbx_mac(path, len - 1, nmac);
		}
		kfree_data(path, MAXPATHLEN);
		if (err != 0) {
			return err;
		}
	}
	err = EINVAL;                   /* the caller has no such extension */
	lck_spin_lock(&um_sbx_lock);
	for (struct um_sbx_handle *h = um_sbx_handles; h < um_sbx_handles + UM_SBX_HANDLES; h++) {
		if (h->count == 0 || h->owner != me) {
			continue;
		}
		if (a.path != 0 ? h->kind == 0 && memcmp(h->name, nmac, sizeof(nmac)) == 0 : h->handle == a.handle) {
			um_sbx_drop(h, a.path != 0);
			err = 0;
		}
	}
	lck_spin_unlock(&um_sbx_lock);
	return err;
}

/* the end of a process: its handles go */
static void
um_sandbox_proc_exit(struct proc *p)
{
	uint64_t me = proc_uniqueid(p);

	if (os_atomic_load(&um_sbx_used, relaxed) == 0) {
		return;                 /* its own entries it would see: it made them itself */
	}
	lck_spin_lock(&um_sbx_lock);
	for (struct um_sbx_handle *h = um_sbx_handles; h < um_sbx_handles + UM_SBX_HANDLES; h++) {
		if (h->count != 0 && h->owner == me) {
			um_sbx_drop(h, true);
		}
	}
	lck_spin_unlock(&um_sbx_lock);
}

/* 0xc: { descriptor, access }. No sandbox stands behind the question: allowed, if the descriptor is an open file */
static int
um_sandbox_passthrough(user_addr_t arg)
{
	struct {
		int64_t     fd;
		uint64_t    access;
	} a;
	vnode_t vp;
	int err;

	if ((err = copyin(arg, &a, sizeof(a))) != 0) {
		return err;
	}
	if (a.fd < 0 || a.fd > INT_MAX || file_vnode((int)a.fd, &vp) != 0) {
		return EBADF;
	}
	file_drop((int)a.fd);
	return 0;
}

/*
 * 0x4b: { one number, 8 bytes, from an int }, read from 27's libsystem_sandbox (sandbox_register_app_container);
 * the library takes only success or errno from it. No sandbox stands behind it, so there is nothing to register.
 * NOT checked: what the number names, and whether the caller may register it.
 */
static int
um_sandbox_app_container(user_addr_t arg)
{
	int64_t number;

	return copyin(arg, &number, sizeof(number));
}

/*
 * 0x1f: { which pattern, its address or 0 for none, its length }, read from 27's sandboxd (sandcastle_pattern_set), which
 * takes only success or errno from it. No rule uses a pattern here, so nothing is kept.
 * NOT checked: which pattern it is, what is in it, and whether the caller may set it.
 */
static int
um_sandbox_pattern_set(user_addr_t arg)
{
	uint64_t q[3];

	return copyin(arg, q, sizeof(q));
}

static int
um_sandbox_policy_syscall(struct proc *p, int call, user_addr_t arg)
{
	mpo_policy_syscall_t *real = um_sandbox_real();
	uint64_t answer = 0;            /* allowed; without an operation: not in a sandbox */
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
				answer = um_sbx_entered(arg);
				err = copyout(&answer, (user_addr_t)result, sizeof(answer));
			}
		}
		if (err != 0) {
			um_stub_call_seen(um_sandbox_name, p, call, err);
			return err;
		}
		os_atomic_inc(&um_sandbox_stub_calls[0], relaxed);
		um_stub_call_seen(um_sandbox_name, p, call, (int)answer);       /* 1: "in a sandbox" */
		return 0;
	case 0:                 /* set profile */
		if (um_sandbox_answers) {
			um_sbx_enter(p);
		}
		OS_FALLTHROUGH;
	case 1:                 /* init with parameters (builtin profile) */
	case 3:                 /* note */
	case 0x16:              /* builtin query: the named builtin profile exists */
		os_atomic_inc(&um_sandbox_stub_calls[1], relaxed);
		um_stub_call_seen(um_sandbox_name, p, call, 0);
		return 0;
	case 0x5:               /* issue an extension */
	case 0x6:               /* consume one */
	case 0x7:               /* release one */
	case 0xc:               /* may this open file be used for writing */
	case 0x1f:              /* set a path pattern */
	case 0x4b:              /* register an app container */
	case 0x105:
	case 0x108:
		if (um_sandbox_answers) {
			err = call == 0x5 ? um_sbx_issue(p, arg) : call == 0x6 ? um_sbx_consume(p, arg) :
			    call == 0x7 ? um_sbx_release(p, arg) : call == 0xc ? um_sandbox_passthrough(arg) :
			    call == 0x1f ? um_sandbox_pattern_set(arg) :
			    call == 0x4b ? um_sandbox_app_container(arg) :
			    um_rootless_class(call, arg);
			um_stub_call_seen(um_sandbox_name, p, call, err);
			return err;
		}
		OS_FALLTHROUGH;
	default:
		os_atomic_inc(&um_sandbox_stub_calls[3], relaxed);
		um_stub_call_seen(um_sandbox_name, p, call, ENOPOLICY);
		return ENOPOLICY;
	}
}

static struct mac_policy_ops um_sandbox_ops = {
	.mpo_policy_syscall = um_sandbox_policy_syscall,
	.mpo_proc_notify_exit = um_sandbox_proc_exit,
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

/*
 * um_sandbox_answers only: security.mac.sandbox.sentinel, a text the kext makes once per boot: ".sb-" and eight hex
 * digits. libsystem_sandbox builds the name of a temporary file from it (NAME.sb-xxxxxxxx-XXXXXX). Without the text it
 * gives no name, and the Security library, which writes every new keychain to such a file first, makes none. The text
 * is part of a name and gives no right to anything.
 */
static LCK_MTX_DECLARE(um_sbx_sentinel_lock, &um_stub_grp);

static int
um_sysctl_sbx_sentinel SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static char text[sizeof(".sb-XXXXXXXX")];
	uint32_t r;

	lck_mtx_lock(&um_sbx_sentinel_lock);
	if (text[0] == 0) {
		read_random(&r, sizeof(r));
		snprintf(text, sizeof(text), ".sb-%08x", r);
	}
	lck_mtx_unlock(&um_sbx_sentinel_lock);
	return SYSCTL_OUT(req, text, sizeof(text));
}

/* not SYSCTL_NODE and SYSCTL_PROC: these would be there without the switch too, and beside the real kext's */
static struct sysctl_oid_list um_sbx_sysctl_children;
static struct sysctl_oid um_sbx_sysctl_node = SYSCTL_STRUCT_INIT(_security_mac, OID_AUTO, sandbox,
    CTLTYPE_NODE | CTLFLAG_RD | CTLFLAG_LOCKED, &um_sbx_sysctl_children, 0, NULL, "N", "Sandbox stand-in");
static struct sysctl_oid um_sbx_sysctl_sentinel = {
	.oid_parent  = &um_sbx_sysctl_children,
	.oid_number  = OID_AUTO,
	.oid_kind    = (int)(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2),
	.oid_name    = "sentinel",
	.oid_handler = um_sysctl_sbx_sentinel,
	.oid_fmt     = "A",
	.oid_descr   = "part of the names of temporary files",
	.oid_version = SYSCTL_OID_VERSION,
};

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
	PE_parse_boot_argn("um_sandbox_answers", &um_sandbox_answers, sizeof(um_sandbox_answers));
	um_sandbox_answers = um_sandbox_answers == 1 && um_os27;
	err = mac_policy_register(&um_sandbox_conf, &um_sandbox_handle, NULL);
	printf("xnu-um: Sandbox stand-in MACF policy %s (err %d)\n", err ? "not registered" : "registered", err);
	if (um_sandbox_answers) {
		sysctl_register_oid(&um_sbx_sysctl_node);
		sysctl_register_oid(&um_sbx_sysctl_sentinel);
		printf("xnu-um: um_sandbox_answers=1: storage classes, sandbox extensions, the sentinel and "
		    "\"in a sandbox\" are answered, "
		    "no sandbox is in force\n");
	}
}
