/*
 * xnu-um x86_64: um_a64exec=1|2 (default 0), arm64 programs run by the translator a64run (docs/macos27.md).
 *
 * Exec loads the arm64 program and its arm64 dyld with the stock loader: the process has that file's identity, signature, entitlements, name
 * and flags. Then the loader adds a64run (um_load_a64run in mach_loader.c). A dynamic a64run gets the native dyld too, and the first instruction
 * is that dyld's; a static one starts by itself.
 *
 * What is checked here beyond stock, because this CPU does not run the arm64 pages and so never faults them in for execution:
 *  - every byte of an executable segment of the program and of its dyld lies in a signature the kernel accepted, or the exec fails;
 *  - the load commands the kernel has parsed are those of checked pages;
 *  - a page that fails its hash check is refused to the process, whatever its flags (cs_invalid_page);
 *  - a64run itself runs with the program's rights without being signed by Apple. This is the one named exception. So it has one fixed path,
 *    and file and folders must belong to root and be writable by nobody else;
 *  - in a program that must run signed code only (CS_ENFORCEMENT) exactly two things pass the page check without a signature, the second named
 *    exception: a64run's own executable segments, and one region of fixed size for translated code, which is MAP_JIT memory. Exec makes
 *    both; no call can ask for them. The program's own memory keeps the strict rule. Other programs get neither;
 *  - programs with entitlements are refused unless um_a64ent=1;
 *  - programs that ask for library validation are refused unless um_a64lv=1, the third named exception. CS_NO_UNTRUSTED_HELPERS tells AMFI that
 *    the kernel has loaded no dyld or translator that is not a platform file. a64run is none, so the flag is cleared, and AMFI kills such a
 *    program. With um_a64lv=1 the flag stays for these programs, if every dyld loaded is a platform file: the kernel then tells AMFI "no
 *    untrusted helper" although our unsigned translator is loaded. The libraries of the program are validated as ever;
 *  - a static a64run ends a program whose app sandbox it cannot account for. Exec tells it what the signature asks for, and refuses at once a
 *    program for which that is unclear.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc_internal.h>
#include <sys/vnode_internal.h>
#include <sys/mount_internal.h>
#include <sys/kauth.h>
#include <sys/imgact.h>
#include <sys/ubc_internal.h>
#include <sys/codesign.h>
#include <sys/sysctl.h>
#include <kern/kalloc.h>
#include <kern/mach_loader.h>
#include <kern/startup.h>
#include <kern/task.h>
#include <mach-o/loader.h>
#include <mach/mach_vm.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_kern_xnu.h>
#include "um_a64exec_k.h"
#include "um_a64sr_k.h"

static TUNABLE(uint32_t, um_a64exec_arg, "um_a64exec", 0);
static TUNABLE(bool, um_a64ent, "um_a64ent", false);    /* programs with entitlements too */
static TUNABLE(bool, um_a64lv, "um_a64lv", false);      /* programs that ask for library validation too, see above */
SECURITY_READ_ONLY_LATE(uint32_t) um_a64exec_on = 0;
extern bool um_cs16k;                                   /* ubc_subr.c */
extern void um_cs_validate_fill(struct cs_blob *, memory_object_offset_t, const void *, uint64_t, uint64_t, int *, int *, int *, bool *);

__startup_func
static void
um_a64exec_init(void)
{
	if (um_a64exec_arg == 0) {
		return;
	}
	if (um_a64exec_arg > 2 || um_a64sr_on == 0 || !um_cs16k) {
		printf("um_a64exec=%u: off, it is 1 or 2 and needs um_a64sr=1 um_cs16k=1\n", um_a64exec_arg);
		return;
	}
	um_a64exec_on = um_a64exec_arg;
	if (um_a64lv) {
		printf("um_a64lv=1: AMFI is told \"no untrusted helper\" for arm64 programs with library validation, although a64run is unsigned\n");
	}
}
STARTUP(TUNABLES, STARTUP_RANK_LAST, um_a64exec_init);

static _Atomic uint64_t um_a64x_st[UM_A64X_N];

void
um_a64exec_count(int what)
{
	os_atomic_inc(&um_a64x_st[what], relaxed);
}

/* asked for every arm64 file and half before anything is loaded. Changes once, from no to yes: a filled region stays (um_a64sr.c) */
bool
um_a64exec_ready(void)
{
	if (um_a64sr_filled()) {
		return true;
	}
	um_a64exec_count(UM_A64X_NOTFILLED);
	return false;
}

/* an accepted signature for this slice covers the whole file part of seg, and nothing executable is writable or without file */
bool
um_a64exec_segment_signed(struct vnode *vp, const struct mach_header *header, off_t slice, const struct segment_command_64 *seg)
{
	const vm_prot_t both = seg->initprot | seg->maxprot;
	const struct cs_blob *b;

	if ((both & VM_PROT_EXECUTE) == 0) {
		return true;
	}
	if ((both & VM_PROT_WRITE) != 0 || seg->filesize == 0 || seg->fileoff + seg->filesize < seg->fileoff ||
	    seg->filesize > INT64_MAX - (uint64_t)UM_A64_PAGE_MASK ||
	    seg->vmsize > ((seg->filesize + (uint64_t)UM_A64_PAGE_MASK) & ~(uint64_t)UM_A64_PAGE_MASK)) {
		return false;
	}
	for (b = ubc_get_cs_blobs(vp); b != NULL; b = b->csb_next) {
		/* by place and type both: the record the page check will use for these bytes */
		if (b->csb_base_offset == slice && b->csb_cpu_type == header->cputype) {
			return (b->csb_flags & CS_VALID) != 0 && b->csb_start_offset == 0 && b->csb_end_offset > 0 &&
			       seg->fileoff + seg->filesize <= (uint64_t)b->csb_end_offset;
		}
	}
	return false;
}

/* the commands the kernel has parsed, byte for byte, in pages that pass their hash check */
bool
um_a64exec_first_pages(struct vnode *vp, off_t slice, off_t slice_size, const void *cmds, size_t cmds_size, struct ucred *cred, struct proc *p)
{
	struct cs_blob *const blobs = ubc_get_cs_blobs(vp);
	const size_t room = (cmds_size + (size_t)UM_A64_PAGE_MASK) & ~(size_t)UM_A64_PAGE_MASK;
	const size_t n = (size_t)MIN((off_t)room, slice_size);
	uint8_t *data;
	int resid = 0;
	bool ok;

	if (blobs == NULL || (slice & PAGE_MASK) != 0 || cmds_size == 0 || room < cmds_size || room > INT_MAX || slice_size < (off_t)cmds_size) {
		return false;
	}
	data = kalloc_data(room, Z_WAITOK | Z_ZERO);
	if (data == NULL) {
		return false;
	}
	ok = vn_rdwr(UIO_READ, vp, (caddr_t)data, (int)n, slice, UIO_SYSSPACE, 0, cred, &resid, p) == 0 && resid == 0 &&
	    memcmp(data, cmds, cmds_size) == 0;
	for (size_t at = 0; ok && at < n; at += PAGE_SIZE) {
		int v = 0, t = 0, nx = 0;
		bool large;

		um_cs_validate_fill(blobs, (memory_object_offset_t)slice + at, data + at, (uint64_t)slice, (uint64_t)slice + n, &v, &t, &nx, &large);
		ok = v == VMP_CS_ALL_TRUE && t == VMP_CS_ALL_FALSE;
	}
	kfree_data(data, room);
	return ok;
}

/*
 * um_dax.c, for a file page with an SIDT pattern, in every process: is the signature record that covers this page KNOWN to be one of arm64 code?
 * Only then its bytes stay as they are. Everything else, native programs and the native shared cache first of all, is rewritten as without
 * um_a64exec. Known by the record's cpu type; a record a program has registered itself (dyld for the shared caches) has none, then by the header
 * at its start, from a page that passes the same check. A header out of reach or not passing: counted, and rewritten.
 */
bool
um_a64exec_arm64_record(struct cs_blob *blobs, struct vnode *vp, uint64_t off, const uint8_t *kva, uint64_t win_first, uint64_t win_end)
{
	const struct cs_blob *const b = ubc_cs_blob_get(vp, -1, -1, (off_t)off);
	static _Atomic uint32_t far;
	union { uint32_t w[2]; char s[17]; } h = { };
	int v = 0, t = 0, nx = 0;
	bool large;

	if (b == NULL) {
		return false;
	}
	if (b->csb_cpu_type != CPU_TYPE_ANY) {
		return b->csb_cpu_type == CPU_TYPE_ARM64;
	}
	const uint64_t first = (uint64_t)b->csb_base_offset;
	if (first < win_first || first >= win_end || PAGE_SIZE > win_end - first || (first & PAGE_MASK) != 0) {
		um_a64exec_count(UM_A64X_SIDT_FAR);
		if (os_atomic_inc_orig(&far, relaxed) < 16) {
			printf("um_a64exec: \"%s\" off 0x%llx: header not in this extent, SIDT site rewritten\n", vp->v_name, off);
		}
		return false;
	}
	const uint8_t *const head = kva - off + first;
	um_cs_validate_fill(blobs, first, head, win_first, win_end, &v, &t, &nx, &large);
	if (v != VMP_CS_ALL_TRUE || t != VMP_CS_ALL_FALSE) {
		um_a64exec_count(UM_A64X_SIDT_BAD);
		return false;
	}
	memcpy(h.s, head, 16);
	if (h.w[0] == MH_MAGIC_64) {
		return h.w[1] == (uint32_t)CPU_TYPE_ARM64;
	}
	return strncmp(h.s, "dyld_v1", 7) == 0 && strnstr(h.s, "arm64", 16) != NULL;
}

/* root's, and nobody else may write: owner, mode, no access list, on a mount that keeps owners and allows such programs */
static bool
um_a64_roots_own(struct vnode *vp, enum vtype type, struct vfs_context *ctx)
{
	struct vnode_attr va;
	bool ok;

	if (vnode_vtype(vp) != type || vp->v_mount == NULL || (vp->v_mount->mnt_flag & (MNT_IGNORE_OWNERSHIP | MNT_NOSUID | MNT_NOEXEC)) != 0) {
		return false;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_uid);
	VATTR_WANTED(&va, va_mode);
	VATTR_WANTED(&va, va_acl);
	if (vnode_getattr(vp, &va, ctx) != 0) {
		return false;
	}
	ok = VATTR_IS_SUPPORTED(&va, va_uid) && va.va_uid == 0 && VATTR_IS_SUPPORTED(&va, va_mode) && (va.va_mode & (S_IWGRP | S_IWOTH)) == 0;
	if (VATTR_IS_SUPPORTED(&va, va_acl) && va.va_acl != NULL) {
		ok = false;
		kauth_acl_free(va.va_acl);
	}
	return ok;
}

/*
 * The vnode a64run is about to be loaded from: the one real file, at the fixed path of the system's root, in the root's own mount (so nothing
 * mounted over a folder passes), and root's own up to the root of the tree. get_macho_vnode looks it up from the system's root for every process,
 * so a process under chroot gets this file too, and a copy in its root folder is never looked at.
 */
bool
um_a64exec_file_ok(struct vnode *vp, struct vfs_context *ctx)
{
	char *path = zalloc(ZV_NAMEI);
	size_t len = MAXPATHLEN;
	bool ok = vp->v_mount == rootvnode->v_mount && um_a64_roots_own(vp, VREG, ctx) &&
	    vn_getpath_ext(vp, NULLVP, path, &len, VN_GETPATH_NO_PROCROOT) == 0 && strcmp(path, UM_A64RUN_PATH) == 0;
	struct vnode *dir;

	zfree(ZV_NAMEI, path);
	if (!ok) {
		return false;
	}
	dir = vnode_getparent(vp);
	for (int depth = 0; dir != NULLVP && depth < 32; depth++) {
		struct vnode *up = NULLVP;

		ok = um_a64_roots_own(dir, VDIR, ctx);
		if (ok && dir == rootvnode) {
			vnode_put(dir);
			return true;
		}
		if (ok && !vnode_isvroot(dir)) {
			up = vnode_getparent(dir);
		}
		vnode_put(dir);
		dir = up;
	}
	if (dir != NULLVP) {
		vnode_put(dir);
	}
	return false;                   /* not seen up to the root */
}

bool
um_a64exec_file_id(struct vnode *vp, struct vfs_context *ctx, uint32_t *fsid, uint64_t *fileid)
{
	struct vnode_attr va;

	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_fsid);
	VATTR_WANTED(&va, va_fileid);
	if (vnode_getattr(vp, &va, ctx) != 0 || !VATTR_IS_SUPPORTED(&va, va_fsid) || !VATTR_IS_SUPPORTED(&va, va_fileid)) {
		return false;
	}
	*fsid = (uint32_t)va.va_fsid;
	*fileid = va.va_fileid;
	return true;
}

/*
 * The second exception, only for CS_ENFORCEMENT: the region for translated code, then the marks on a64run's segments. Eager copies at fork are the stock rule for
 * MAP_JIT memory: only pages in use are copied. Failing means the exec fails.
 */
static bool
um_a64_code_region(const struct _load_result *res, vm_map_t map, struct um_a64_who *who)
{
	mach_vm_offset_t at = (res->um_a64native_end + 0x3fffff) & ~0x1fffffull;       /* 2 MiB or more free below it */

	if (mach_vm_map_kernel(map, &at, UM_A64_CODE_SIZE, 0, VM_MAP_KERNEL_FLAGS_FIXED(.vmkf_map_jit = true), IPC_PORT_NULL, 0, FALSE,
	    VM_PROT_ALL, VM_PROT_ALL, VM_INHERIT_DEFAULT) != KERN_SUCCESS) {
		printf("um_a64exec: no room for the region for translated code\n");
		return false;
	}
	if (!um_a64_map_translator(map, res->um_a64run_header, res->um_a64run_end)) {
		printf("um_a64exec: a64run's segments cannot be marked: a hole between them, or code that can be written\n");
		return false;
	}
	who->code_addr = at;
	who->code_size = UM_A64_CODE_SIZE;
	return true;
}

/* the shared arm64 region: entered, and what a64run would ask about it */
static int
um_a64_region_facts(task_t task, vm_map_t map, void *root_dir, struct um_a64_who *who)
{
	struct um_a64sr_rep *rep = kalloc_type(struct um_a64sr_rep, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	bool in = false;
	const int error = um_a64sr_exec(task, map, root_dir, rep, &in);

	if (error == 0 && in) {
		who->sr_in = 1;
		who->sr_start = rep->start;
		who->sr_slide = rep->slide;
		who->sr_nmap = rep->nmap;
		memcpy(who->sr_map, rep->map, rep->nmap * sizeof(rep->map[0]));
	}
	kfree_type(struct um_a64sr_rep, rep);
	return error;
}

/*
 * The new map holds program, its dyld, a64run (if dynamic, with the native dyld) and the native shared region;
 * no thread runs in it yet. Everything done here is in that map or
 * is the new task's entry in um_a64sr.c, so a failure needs no undo: exec gives up map and task.
 */
static int
um_a64_enter(struct image_params *imgp, const struct _load_result *res, task_t task, vm_map_t map, void *root_dir, struct um_a64_who *who)
{
	mach_vm_offset_t at = UM_A64_HELD;
	vm_map_switch_context_t sw;
	kern_return_t kr;
	int error;

	_Static_assert(sizeof(*who) <= UM_A64_WHO_SIZE, "one page for all of it");
	who->version = UM_A64_WHO_VERSION;
	who->size = sizeof(*who);
	who->program = (struct um_a64_file){ .header = res->mach_header, .slice = (uint64_t)imgp->ip_arch_offset };
	who->dyld = (struct um_a64_file){ .header = res->dynlinker_mach_header, .slice = (uint64_t)res->um_a64dyld_slice,
		                         .fsid = res->um_a64dyld_fsid, .fileid = res->um_a64dyld_fileid };
	who->a64run = res->um_a64run_header;
	who->app_sandbox = res->um_a64app_sandbox;
	who->app_inherit = res->um_a64app_inherit;
	who->sr_size = UM_A64SR_SIZE_NOW;
	if (!um_a64exec_file_id(imgp->ip_vp, imgp->ip_vfs_context, &who->program.fsid, &who->program.fileid)) {
		return EACCES;
	}
	/* from the file and from the parent's CS_EXEC_SET_ENFORCEMENT, as the process will get it; um_a64exec_flags_ok looks at the final flags */
	if ((imgp->ip_csflags & CS_ENFORCEMENT) != 0 && !um_a64_code_region(res, map, who)) {
		printf("um_a64exec: \"%s\" may run signed code only: not started, see the line before\n", imgp->ip_vp->v_name);
		um_a64exec_count(UM_A64X_ENFORCED);
		return ENOMEM;
	}

	error = um_a64_region_facts(task, map, root_dir, who);
	if (error != 0) {
		printf("um_a64exec: \"%s\": no room for the arm64 cache: %d\n", imgp->ip_vp->v_name, error);
		um_a64exec_count(UM_A64X_SPACE);
		return error;
	}
	/* where arm64 programs have their commpages. The page between them is ours; a64run puts its own pages over the two outer ones */
	kr = mach_vm_allocate_kernel(map, &at, UM_A64_HELD_SIZE, VM_MAP_KERNEL_FLAGS_FIXED());
	if (kr == KERN_SUCCESS) {
		sw = vm_map_switch_to(map);
		error = copyout(who, UM_A64_WHO, sizeof(*who));
		vm_map_switch_back(sw);
		if (error != 0) {
			return error;
		}
		kr = mach_vm_protect(map, UM_A64_WHO, UM_A64_WHO_SIZE, TRUE, VM_PROT_READ);
	}
	if (kr == KERN_SUCCESS) {
		kr = mach_vm_protect(map, UM_A64_HELD, UM_A64_WHO - UM_A64_HELD, FALSE, VM_PROT_NONE);
	}
	if (kr == KERN_SUCCESS) {
		kr = mach_vm_protect(map, UM_A64_WHO + UM_A64_WHO_SIZE, UM_A64_HELD + UM_A64_HELD_SIZE - UM_A64_WHO - UM_A64_WHO_SIZE, FALSE, VM_PROT_NONE);
	}
	if (kr != KERN_SUCCESS) {
		printf("um_a64exec: \"%s\": no room for the fixed pages: %d\n", imgp->ip_vp->v_name, kr);
		um_a64exec_count(UM_A64X_SPACE);
		return ENOMEM;
	}
	um_a64exec_count(UM_A64X_STARTED);
	return 0;
}

int
um_a64exec_enter(struct image_params *imgp, const struct _load_result *res, task_t task, vm_map_t map, void *root_dir)
{
	struct um_a64_who *who = kalloc_type(struct um_a64_who, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	const int error = um_a64_enter(imgp, res, task, map, root_dir, who);

	kfree_type(struct um_a64_who, who);
	return error;
}

const char *
um_a64exec_apple(void)
{
	_Static_assert(UM_A64_WHO == 0xfffff8000ull, "UM_A64_WHO_APPLE names it");
	return UM_A64_WHO_APPLE;
}

/* the native dyld must not take the program's DYLD_ variables for its own: their first letter becomes 1 (never in a name), a64run puts it back */
void
um_a64exec_env(char *s, int count)
{
	for (; count > 0; count--, s += strlen(s) + 1) {
		if (strncmp(s, "DYLD_", 5) == 0) {
			s[0] = 1;
		}
	}
}

/* unreadable counts as present */
static bool
um_a64_entitled(struct cs_blob *b)
{
	const CS_GenericBlob *der = NULL;
	void *xml = NULL;
	size_t n = 0;

	return b == NULL || csblob_get_entitlements(b, &xml, &n) != 0 || xml != NULL || csblob_get_der_entitlements(b, &der, &n) != 0 || der != NULL;
}

extern bool um_a64_entitlements(struct cs_blob *, const char *const key[2], uint8_t value[2]);     /* IOKitBSDInit.cpp */

const char *
um_a64exec_fact(uint8_t value)
{
	return value == UM_A64_YES ? "yes" : value == UM_A64_NO ? "no" : "unclear";
}

/* libsecinit's rule is known for programs of macOS and Mac Catalyst: the same one. NULL for these two */
static const char *
um_a64_other_platform(uint32_t platform)
{
	switch (platform) {
	case PLATFORM_MACOS:
	case PLATFORM_MACCATALYST:
		return NULL;
	case PLATFORM_IOS:
		return "a program for iOS";
	case PLATFORM_TVOS:
		return "a program for tvOS";
	case PLATFORM_WATCHOS:
		return "a program for watchOS";
	case PLATFORM_BRIDGEOS:
		return "a program for bridgeOS";
	case PLATFORM_XROS:
		return "a program for visionOS";
	case PLATFORM_IOSSIMULATOR:
		return "a program for the iOS simulator";
	case PLATFORM_TVOSSIMULATOR:
		return "a program for the tvOS simulator";
	case PLATFORM_WATCHOSSIMULATOR:
		return "a program for the watchOS simulator";
	case PLATFORM_XROSSIMULATOR:
		return "a program for the visionOS simulator";
	case PLATFORM_DRIVERKIT:
		return "a DriverKit driver";
	default:
		return "a program that names no known platform";
	}
}

/*
 * Does the program ask for the app sandbox, does it ask to inherit one? Only what the kernel has found in the signature it accepted for this
 * slice; nothing is parsed here, and nothing is decided for the program. What cannot be told is unclear, never no.
 */
const char *
um_a64exec_sandbox_facts(struct vnode *vp, off_t slice, struct _load_result *res)
{
	static const char *const key[2] = { "com.apple.security.app-sandbox", "com.apple.security.inherit" };
	const char *const other = um_a64_other_platform(res->ip_platform);
	struct cs_blob *const b = csvnode_get_blob(vp, slice);
	uint8_t value[2] = { UM_A64_UNCLEAR, UM_A64_UNCLEAR };

	res->um_a64app_sandbox = res->um_a64app_inherit = UM_A64_UNCLEAR;
	if (other != NULL) {
		return other;
	}
	if (b == NULL || (b->csb_flags & CS_VALID) == 0) {
		return "no valid signature for this part of the file";
	}
	if (!um_a64_entitlements(b, key, value)) {
		/*
		 * No dictionary. csb_entitlements says nothing here: AMFI makes that object for a signature without entitlements too. "No" needs
		 * both of XNU's queries to succeed and to find nothing. They look at the signature itself, not at AMFI's object made into text (as
		 * csops 7 does, which answers 0 when that fails). For a valid signature they do so only if it has neither an XML nor a DER blob
		 * (cs_validate_csblob notes every one; reconstitution may drop the XML blob, but not its hash) and the code directory has no hash
		 * of one: a blob without a hash or a hash without its blob is EBADEXEC. That, and a blob without a dictionary, stays unclear.
		 */
		if (um_a64_entitled(b)) {
			return "the signature has entitlements, but the kernel has no dictionary of them";
		}
		value[0] = value[1] = UM_A64_NO;
	}
	res->um_a64app_sandbox = value[0];
	res->um_a64app_inherit = value[1];
	return value[0] == UM_A64_UNCLEAR || value[1] == UM_A64_UNCLEAR ? "the entitlement's value is not true or false" : NULL;
}

/*
 * The one test for "asks for library validation": CS_REQUIRE_LV in the flags of the program's accepted signature. CS_FORCED_LV cannot be there,
 * a file's flags are cut to CS_ALLOWED_MACHO; AMFI alone sets it, after the load.
 */
static bool
um_a64_asks_lv(uint32_t csflags)
{
	return (csflags & CS_REQUIRE_LV) != 0;
}

bool
um_a64exec_lv(uint32_t csflags)
{
	return um_a64lv && um_a64_asks_lv(csflags);
}

/*
 * While loading, before anything of the caller has changed: what is known from the signature the kernel has just accepted for this slice. false
 * makes exec and posix_spawn return EBADARCH, as without the translator. um_a64exec_flags_ok looks again at the process itself.
 */
bool
um_a64exec_may_start(struct vnode *vp, off_t slice, uint32_t csflags)
{
	const char *why;
	int what;

	if ((csflags & CS_VALID) == 0) {
		what = UM_A64X_NOTVALID;
		why = "has no valid signature";
	} else if (!um_a64lv && um_a64_asks_lv(csflags)) {
		what = UM_A64X_LIBRARY;
		why = "asks for library validation, needs um_a64lv=1";
	} else if (!um_a64ent && um_a64_entitled(csvnode_get_blob(vp, slice))) {
		what = UM_A64X_ENTITLED;
		why = "has entitlements, needs um_a64ent=1";
	} else {
		return true;
	}
	printf("um_a64exec: \"%s\" is arm64 and %s: not started\n", vp->v_name, why);
	um_a64exec_count(what);
	return false;
}

/* on the process's final flags, before it runs. They are only read. A refusal here kills: only for what AMFI or the parent decides after the load */
bool
um_a64exec_flags_ok(struct proc *p)
{
	const uint64_t f = proc_getcsflags(p);
	static _Atomic uint32_t said;
	const char *why;
	int what;

	if ((f & (CS_VALID | CS_SIGNED)) != (CS_VALID | CS_SIGNED)) {
		what = UM_A64X_NOTVALID;
		why = "has no valid signature";
	} else if ((f & CS_ENFORCEMENT) != 0 && !um_a64_map_enforceable(get_task_map(proc_task(p)))) {
		what = UM_A64X_ENFORCED;
		why = "may run signed code only, decided after its map was made without a region for translated code";
	} else if (!um_a64ent && um_a64_entitled(csproc_get_blob(p))) {
		what = UM_A64X_ENTITLED;
		why = "has entitlements, needs um_a64ent=1";
	} else {
		if (os_atomic_inc_orig(&said, relaxed) < 256) {
			printf("um_a64exec: started %s[%d] flags %#llx\n", p->p_comm, proc_getpid(p), f);
		}
		return true;
	}
	printf("um_a64exec: %s[%d] is arm64 and %s (flags %#llx)\n", p->p_comm, proc_getpid(p), why, f);
	um_a64exec_count(what);
	return false;
}

SYSCTL_DECL(_machdep_um);
static int
um_sysctl_a64exec_st SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static const char *const name[UM_A64X_N] = { "started", "unsigned", "translator", "space", "not_valid", "enforced", "entitled",
		                                          "not_filled", "sidt_far", "sidt_bad", "library", "sandbox" };
	char buf[480];
	int n = scnprintf(buf, sizeof(buf), "um_a64exec %u", um_a64exec_on);

	for (int i = 0; i < UM_A64X_N; i++) {
		n += scnprintf(buf + n, sizeof(buf) - (size_t)n, " %s %llu", name[i], os_atomic_load(&um_a64x_st[i], relaxed));
	}
	n += scnprintf(buf + n, sizeof(buf) - (size_t)n, " um_a64lv %u", um_a64lv);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_machdep_um, OID_AUTO, a64exec_st, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
    0, 0, um_sysctl_a64exec_st, "A", "um_a64exec: arm64 programs started and refused, by reason");
