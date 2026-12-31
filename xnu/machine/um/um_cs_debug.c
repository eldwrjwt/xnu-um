/*
 * xnu-um: code-signing diagnostics (codesign agent). Off unless boot-arg um_cs_log is set.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 *
 * A MACF policy with no decisions of its own (every hook returns 0). It is registered at
 * STARTUP(LOCKDOWN), after mac_policy_initmach() has loaded the security kexts, so it sits behind
 * AMFI and Sandbox in mac_policy_list and its vnode_check_signature hook sees the cs flags AMFI
 * produced.
 *   um_cs_log bit 0x1  every vnode_check_signature: path, cs flags after the earlier policies,
 *                      signer type, platform, team ID, identity, CMS present, cdhash prefix
 *   um_cs_log bit 0x2  every exec: proc name, pid, p_csflags, team ID, identity
 *   um_cs_log bit 0x4  for processes whose name is in um_cs_trace=<name[,name]> (or "*"): ask every other
 *                      policy's vnode_check_open / vnode_check_read / vnode_check_exec / iokit_check_open and
 *                      log each nonzero answer with the policy name and path
 *   um_cs_log bit 0x8  every fcntl(F_ADDSIGS / F_ADDFILESIGS*): proc, path, cmd, the fsignatures fs_file_start
 *                      (which Mach-O slice the signature is for)
 *   um_cs_log bit 0x10 process exit: wait status, exit reason namespace/code, CS_KILLED, the abort reason text;
 *                      for the processes in um_cs_trace, or (no um_cs_trace) every process killed by a signal;
 *                      on a fault/trap also the user pc, its bytes and mapping, and with um_cs_crinfo=<unslid
 *                      address of libsystem_c __DATA,__crash_info> the _os_crash / abort message
 *   um_cs_log bit 0x20 for the processes in um_cs_trace: every path lookup (lookup_preflight: the
 *                      directory it starts from and the path as the caller gave it), an fs_usage stand-in
 * um_cs_path=<substring> limits bits 0x1, 0x8 and 0x20 to paths containing it.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/codesign.h>
#include <sys/reason.h>
#include <sys/bsdtask_info.h>
#include <sys/proc_info.h>
#include <vm/vm_shared_region_internal.h>
#include <sys/ubc_internal.h>
#include <sys/file_internal.h>
#include <kern/cs_blobs.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <security/mac_policy.h>
#include <security/mac_internal.h>
#include <pexpert/pexpert.h>

static int um_cs_log;
static uint64_t um_cs_crinfo;   /* boot-arg um_cs_crinfo=<unslid address of libsystem_c's __DATA,__crash_info> */
static char um_cs_trace[64];
static char um_cs_path[64];
static struct mac_policy_conf um_cs_conf;

static const char *
um_cs_vpath(struct vnode *vp, char *buf, int len)
{
	if (vp == NULL || vn_getpath(vp, buf, &len) != 0) {
		strlcpy(buf, "?", 2);
	}
	return buf;
}

static bool
um_cs_name_traced(const char *name)
{
	const char *s = um_cs_trace;
	size_t n = strlen(name);

	if (s[0] == 0) {
		return false;
	}
	if (s[0] == '*') {
		return true;
	}
	while (*s) {
		const char *e = strchr(s, ',');
		size_t l = e ? (size_t)(e - s) : strlen(s);

		if (l == n && strncmp(s, name, n) == 0) {
			return true;
		}
		s += l + (e ? 1 : 0);
	}
	return false;
}

static bool
um_cs_traced(void)
{
	char name[MAXCOMLEN + 1];

	if (!(um_cs_log & 4)) {
		return false;
	}
	proc_selfname(name, sizeof(name));
	return um_cs_name_traced(name);
}

static int
um_cs_vnode_check_signature(struct vnode *vp, __unused struct label *label, cpu_type_t cpu_type,
    struct cs_blob *blob, unsigned int *cs_flags, unsigned int *signer_type, int flags, unsigned int platform,
    __unused char **ffd, __unused size_t *ffdl)
{
	char *path;
	const uint8_t *cdh;
	const char *team, *ident;
	bool cms;

	if (!(um_cs_log & 1)) {
		return 0;
	}
	path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	if (path == NULL) {
		return 0;
	}
	um_cs_vpath(vp, path, MAXPATHLEN);
	if (um_cs_path[0] == 0 || strnstr(path, um_cs_path, MAXPATHLEN) != NULL) {
		cdh = blob ? blob->csb_cdhash : NULL;
		team = blob ? csblob_get_teamid(blob) : NULL;
		ident = blob ? csblob_get_identity(blob) : NULL;
		cms = blob && csblob_find_blob(blob, CSSLOT_SIGNATURESLOT, CSMAGIC_BLOBWRAPPER) != NULL;
		printf("um_cs: sig %s cpu 0x%x flags 0x%x signer %u platform %u mflags 0x%x team %s ident %s cms %d"
		    " cdhash %02x%02x%02x%02x\n", path, cpu_type, *cs_flags, *signer_type, platform, flags,
		    team ? team : "-", ident ? ident : "-", cms,
		    cdh ? cdh[0] : 0, cdh ? cdh[1] : 0, cdh ? cdh[2] : 0, cdh ? cdh[3] : 0);
	}
	kfree_data(path, MAXPATHLEN);
	return 0;
}

static void
um_cs_proc_notify_exec_complete(struct proc *p)
{
	const char *team, *ident;

	if (!(um_cs_log & 2)) {
		return;
	}
	team = csproc_get_teamid(p);
	ident = cs_identity_get(p);
	printf("um_cs: exec %s[%d] csflags 0x%x platform %d team %s ident %s\n", proc_best_name(p), proc_getpid(p),
	    proc_getcsflags(p), (proc_getcsflags(p) & CS_PLATFORM_BINARY) ? 1 : 0,
	    team ? team : "-", ident ? ident : "-");
}

/*
 * Bit 0x10: why did a process die? For processes in um_cs_trace (or every process killed by a signal
 * when um_cs_trace is empty): wait status, exit reason namespace/code (OS_REASON_CODESIGNING = 3 is a
 * code-signing kill), CS_KILLED, and the reason's user description (abort_with_payload/abort_with_reason).
 */
extern user_addr_t get_useraddr(void);                 /* osfmk/i386/pcb.c: current thread's user pc */
extern int fill_procregioninfo(task_t t, uint64_t arg, struct proc_regioninfo_internal *pinfo, uintptr_t *vp,
    uint32_t *vid);

/* for a fault/trap death: the user pc, the bytes there, and the file + offset that maps it */
static void
um_cs_exit_pc(struct proc *p)
{
	struct proc_regioninfo_internal ri;
	uintptr_t vp = 0;
	uint32_t vid = 0;
	uint8_t b[8] = {0};
	user_addr_t pc = get_useraddr();
	int cerr = copyin(pc, b, sizeof(b));
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	mach_vm_offset_t first = 0;
	vm_shared_region_t sr = vm_shared_region_get(proc_task(p));

	if (sr != NULL) {
		if (vm_shared_region_start_address(sr, &first) != KERN_SUCCESS) {
			first = 0;
		}
		vm_shared_region_deallocate(sr);
	}

	bzero(&ri, sizeof(ri));
	if (fill_procregioninfo(proc_task(p), pc, &ri, &vp, &vid) != 0 && path) {
		if (vp != 0) {
			um_cs_vpath((struct vnode *)vp, path, MAXPATHLEN);
		}
	}
	printf("um_cs: exit %s[%d] pc 0x%llx bytes%s %02x %02x %02x %02x %02x %02x %02x %02x region 0x%llx+0x%llx"
	    " file off 0x%llx %s shared cache first mapping 0x%llx\n", p->p_comm, proc_getpid(p), (unsigned long long)pc, cerr ? "(copyin failed)" : "",
	    b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], ri.pri_address, ri.pri_size, ri.pri_offset,
	    (path && path[0]) ? path : "-", (unsigned long long)first);
	if (um_cs_crinfo != 0 && first != 0 && path) {
		/* crashreporter_annotations_t: version, message, signature_string, backtrace, message2, ...
		 * (the shared cache's first mapping is its unslid base 0x7ff800000000 on x86_64) */
		uint64_t cr[5] = {0};
		user_addr_t a = (user_addr_t)(um_cs_crinfo - 0x7ff800000000ULL + first);
		size_t done;
		if (copyin(a, cr, sizeof(cr)) == 0) {
			for (int k = 1; k <= 4; k += 3) {
				int e = cr[k] ? copyinstr((user_addr_t)cr[k], path, MAXPATHLEN, &done) : EFAULT;
				path[MAXPATHLEN - 1] = 0;
				if (e == 0 || e == ENAMETOOLONG) {
					printf("um_cs: exit %s[%d] crash info %s: %s\n", p->p_comm, proc_getpid(p),
					    k == 1 ? "message" : "message2", path);
				}
			}
		}
	}
	if (path) {
		kfree_data(path, MAXPATHLEN);
	}
}

static void
um_cs_proc_notify_exit(struct proc *p)
{
	os_reason_t r;
	const char *desc = NULL;
	int desclen = 0;

	if (!(um_cs_log & 0x10)) {
		return;
	}
	if (um_cs_trace[0] ? !um_cs_name_traced(p->p_comm) : (p->p_xstat & 0x7f) == 0) {
		return;
	}
	r = p->p_exit_reason;
	if (r != OS_REASON_NULL && r->osr_kcd_buf != NULL && r->osr_bufsize > 16) {
		/* kcdata items: {uint32 type, uint32 size, uint64 flags} + payload; EXIT_REASON_USER_DESC = 0x1002 */
		uint32_t off = 0;
		while (off + 16 <= r->osr_bufsize) {
			uint32_t t = *(uint32_t *)(void *)(r->osr_kcd_buf + off);
			uint32_t sz = *(uint32_t *)(void *)(r->osr_kcd_buf + off + 4);
			if (sz > r->osr_bufsize - off - 16) {
				break;
			}
			if (t == 0x1002 && sz > 0) {
				desc = r->osr_kcd_buf + off + 16;
				desclen = (int)strnlen(desc, sz);
				break;
			}
			if (t == 0xF19158ED /* KCDATA_TYPE_BUFFER_END */) {
				break;
			}
			off += 16 + sz;
		}
	}
	printf("um_cs: exit %s[%d] xstat 0x%x (sig %d) reason ns %u code 0x%llx flags 0x%llx csflags 0x%x%s%s%.*s\n",
	    p->p_comm, proc_getpid(p), p->p_xstat, p->p_xstat & 0x7f,
	    r ? r->osr_namespace : 0, r ? r->osr_code : 0ULL, r ? r->osr_flags : 0ULL, proc_getcsflags(p),
	    (proc_getcsflags(p) & CS_KILLED) ? " CS_KILLED" : "", desc ? " desc: " : "", desclen, desc ? desc : "");
	switch (p->p_xstat & 0x7f) {
	case SIGILL: case SIGTRAP: case SIGFPE: case SIGBUS: case SIGSEGV:
		um_cs_exit_pc(p);
		break;
	default:
		break;
	}
}

/* Ask every other policy; log the nonzero answers. */
#define UM_CS_PROBE(hook, what, desc, ...) do {                                                    \
	u_int i_;                                                                                  \
	for (i_ = 0; i_ <= mac_policy_list.maxindex; i_++) {                                       \
	        struct mac_policy_conf *mpc_ = mac_policy_list.entries[i_].mpc;                    \
	        int e_;                                                                            \
	        if (mpc_ == NULL || mpc_ == &um_cs_conf || mpc_->mpc_ops->mpo_ ## hook == NULL) {  \
	                continue;                                                                  \
	        }                                                                                  \
	        e_ = mpc_->mpc_ops->mpo_ ## hook(__VA_ARGS__);                                     \
	        if (e_ != 0) {                                                                     \
	                char *p_ = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);                     \
	                char n_[MAXCOMLEN + 1];                                                    \
	                proc_selfname(n_, sizeof(n_));                                             \
	                printf("um_cs: %s[%d] csflags 0x%x: %s %s %s -> %d\n", n_, proc_selfpid(), \
	                    proc_getcsflags(current_proc()), mpc_->mpc_name, what,                 \
	                    p_ ? (desc) : "?", e_);                                                \
	                if (p_) {                                                                  \
	                        kfree_data(p_, MAXPATHLEN);                                        \
	                }                                                                          \
	        }                                                                                  \
	}                                                                                          \
} while (0)

static int
um_cs_vnode_check_open(kauth_cred_t cred, struct vnode *vp, struct label *label, int acc_mode)
{
	if (um_cs_traced()) {
		UM_CS_PROBE(vnode_check_open, "open", um_cs_vpath(vp, p_, MAXPATHLEN), cred, vp, label, acc_mode);
	}
	return 0;
}

static int
um_cs_vnode_check_read(kauth_cred_t acred, kauth_cred_t fcred, struct vnode *vp, struct label *label)
{
	if (um_cs_traced()) {
		UM_CS_PROBE(vnode_check_read, "read", um_cs_vpath(vp, p_, MAXPATHLEN), acred, fcred, vp, label);
	}
	return 0;
}

static int
um_cs_vnode_check_exec(kauth_cred_t cred, struct vnode *vp, struct vnode *scriptvp, struct label *vl,
    struct label *sl, struct label *el, struct componentname *cnp, u_int *csflags, void *attr, size_t attrlen)
{
	if (um_cs_traced()) {
		u_int f = *csflags;
		UM_CS_PROBE(vnode_check_exec, "exec", um_cs_vpath(vp, p_, MAXPATHLEN), cred, vp, scriptvp, vl, sl, el, cnp, &f, attr, attrlen);
	}
	return 0;
}

static int
um_cs_iokit_check_open(kauth_cred_t cred, io_object_t user_client, unsigned int user_client_type)
{
	if (um_cs_traced()) {
		UM_CS_PROBE(iokit_check_open, "iokit-open", (snprintf(p_, MAXPATHLEN, "user client %p type %u",
		    (void *)user_client, user_client_type), p_), cred, user_client, user_client_type);
	}
	return 0;
}

static int
um_cs_file_check_fcntl(__unused kauth_cred_t cred, struct fileglob *fg, __unused struct label *label, int cmd,
    user_long_t arg)
{
	struct { int64_t file_start; uint64_t blob_start; uint64_t blob_size; } fs = { -1, 0, 0 };
	char name[MAXCOMLEN + 1];
	char *path;

	/* F_ADDSIGS 59, F_ADDFILESIGS 61, F_ADDFILESIGS_FOR_DYLD_SIM 83, F_ADDFILESIGS_RETURN 97, F_ADDFILESIGS_INFO 103 */
	if (!(um_cs_log & 8) || (cmd != 59 && cmd != 61 && cmd != 83 && cmd != 97 && cmd != 103)) {
		return 0;
	}
	path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	if (path == NULL) {
		return 0;
	}
	um_cs_vpath(fg_get_vnode(fg), path, MAXPATHLEN);
	if (um_cs_path[0] == 0 || strnstr(path, um_cs_path, MAXPATHLEN) != NULL) {
		(void)copyin((user_addr_t)arg, &fs, sizeof(fs));
		proc_selfname(name, sizeof(name));
		printf("um_cs: fcntl %s[%d] cmd %d %s file_start 0x%llx blob 0x%llx+0x%llx\n", name, proc_selfpid(), cmd,
		    path, fs.file_start, fs.blob_start, fs.blob_size);
	}
	kfree_data(path, MAXPATHLEN);
	return 0;
}

static int
um_cs_vnode_check_lookup_preflight(__unused kauth_cred_t cred, struct vnode *dvp, __unused struct label *dlabel,
    const char *path, size_t pathlen)
{
	char name[MAXCOMLEN + 1];
	char *dir;

	if (!(um_cs_log & 0x20)) {
		return 0;
	}
	proc_selfname(name, sizeof(name));
	if (!um_cs_name_traced(name)) {
		return 0;
	}
	/* pathlen is the caller's cn_namelen, not yet set on the first call: measure the path ourselves */
	pathlen = strnlen(path, MAXPATHLEN);
	if (um_cs_path[0] != 0 && strnstr(path, um_cs_path, pathlen) == NULL) {
		return 0;
	}
	dir = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	if (dir == NULL) {
		return 0;
	}
	printf("um_cs: lookup %s[%d] tid %llu at %s: %.*s\n", name, proc_selfpid(), thread_tid(current_thread()),
	    path[0] == '/' ? "/" : um_cs_vpath(dvp, dir, MAXPATHLEN), (int)MIN(pathlen, 1024), path);
	kfree_data(dir, MAXPATHLEN);
	return 0;
}

static struct mac_policy_ops um_cs_ops = {
	.mpo_vnode_check_lookup_preflight = um_cs_vnode_check_lookup_preflight,
	.mpo_file_check_fcntl           = um_cs_file_check_fcntl,
	.mpo_vnode_check_signature      = um_cs_vnode_check_signature,
	.mpo_proc_notify_exec_complete  = um_cs_proc_notify_exec_complete,
	.mpo_proc_notify_exit           = um_cs_proc_notify_exit,
	.mpo_vnode_check_open           = um_cs_vnode_check_open,
	.mpo_vnode_check_read           = um_cs_vnode_check_read,
	.mpo_vnode_check_exec           = um_cs_vnode_check_exec,
	.mpo_iokit_check_open           = um_cs_iokit_check_open,
};

static struct mac_policy_conf um_cs_conf = {
	.mpc_name            = "um_cs_debug",
	.mpc_fullname        = "xnu-um code-signing diagnostics",
	.mpc_ops             = &um_cs_ops,
	.mpc_loadtime_flags  = MPC_LOADTIME_FLAG_UNLOADOK,
};

static mac_policy_handle_t um_cs_handle;

static void
um_cs_debug_register(void)
{
	int err;

	PE_parse_boot_argn("um_cs_crinfo", &um_cs_crinfo, sizeof(um_cs_crinfo));
	if (!PE_parse_boot_argn("um_cs_log", &um_cs_log, sizeof(um_cs_log)) || um_cs_log == 0) {
		return;
	}
	PE_parse_boot_arg_str("um_cs_trace", um_cs_trace, sizeof(um_cs_trace));
	PE_parse_boot_arg_str("um_cs_path", um_cs_path, sizeof(um_cs_path));
	err = mac_policy_register(&um_cs_conf, &um_cs_handle, NULL);
	printf("um_cs: diagnostics policy %s (err %d), um_cs_log 0x%x, trace '%s', path '%s'\n",
	    err ? "not registered" : "registered", err, um_cs_log, um_cs_trace, um_cs_path);
}
STARTUP(LOCKDOWN, STARTUP_RANK_LAST, um_cs_debug_register);
