/*
 * mount_hostfs: the mount(8) helper for the xnu-um hostfs (UMHostFS).
 *
 * mount(8) execs /Library/Filesystems/hostfs.fs/Contents/Resources/mount_hostfs [-o opts] [-u] [-w|-r] [-f]
 * special node, for example `mount_hostfs -o update hostfs /` from launchd's `mount -P 2` (the boot task
 * that remounts / read-write).
 *  - Update (-u / -o update): MNT_UPDATE with the requested rw/ro flags; UMHostFS follows the VFS flags.
 *  - New mount: `-o export=N[,fstype=apfs][,devname]` (or special "hostfsN") mounts host export N (`--hostfs ...,id=N` on the host
 *    side) at node, passing struct umhostfs_args (drivers/UMHostFS/umhostfs.h).
 *  - Data volume: after the read-write update of / (launchd's mount-phase-2 boot task, which runs before
 *    keystore-init and the other early boot tasks), host export 1, if the host has one, is mounted at
 *    /System/Volumes/Data (MNT_NOFOLLOW so a symlink there is never followed onto /; browsable, see below). Its
 *    f_mntfromname is "hostfs1" and its f_fstypename "apfs" (UMHOSTFS_ARGS_F_FSTYPE_APFS: applekeystored
 *    only accepts the Data volume's device name from an apfs statfs). tools/run-macos.sh exports the run root a second time as id=1 for this:
 *    what looks up the Data volume by its mount (applekeystored, the volume group, diskutil) finds one, and
 *    the firmlinked paths (/private, /Library, ...) are the same host files under both mounts.
 *    Not nobrowse: CacheDelete maps "/" to /System/Volumes/Data and accepts a nobrowse volume only if it is an APFS
 *    volume with the Data role (an AppleAPFSVolume IORegistry entry's RoleValue), which a hostfs volume is not.
 *    With nobrowse, +[CacheDeleteVolume volumeWithPath:@"/"] is nil and WallpaperAerialsExtension crash-loops in
 *    CacheDeleteRegisterVolumePurgeNotification (grey desktop; PROPOSALS.md, rootfs agent, 2026-12-23).
 *    fseventsd: the Data mount's root is the run root, sealed like "/", so /System/Volumes/Data/.fseventsd cannot be
 *    created there. The mount passes args version 3 with fsevparent "System/Volumes/Data" (the writable directory
 *    the Data mount covers in "/"'s namespace), which keeps the Data volume's own .fseventsd there
 *    (drivers/UMHostFS/umhostfs.h). If the kernel refuses version 3 (EINVAL), the mount is retried with version 1.
 *    Then /System/Volumes/Data/.fseventsd is created (0700, if missing). fseventsd tries <mnt>/.fseventsd, then
 *    <mnt>/private/var/db/fseventsd, and only mkdirs the first when both are missing. On this layout the second is
 *    "/"'s own store (the same host directory), so without the mkdir both volumes would share one store.
 *  - dslocal (P-H5): right after the Data mount, host export 2, if the host has one, is mounted the same way at
 *    /private/var/db/dslocal, with f_fstypename "apfs" and f_mntfromname "/dev/hostfs2" (UMHOSTFS_ARGS_F_DEVNAME).
 *    opendirectoryd sets up SecureToken only when dslocal's statfs says "apfs" (libodaccesstoken), and then takes
 *    strrchr(f_mntfromname, '/') + 1 as an IOKit BSD name, so the name needs a '/'. This runs in launchd's
 *    mount-phase-2 boot task, before opendirectoryd starts (/etc/fstab entries are not mounted by `mount -P 2`).
 *    Without export 2 (the default) the mount fails with ENXIO, which is reported and ignored: nothing else changes.
 *    New mounts also take `-o devname` for the same from-name.
 *  - Preboot (P-PERF11): first, the root's own export is mounted a second time at /System/Volumes/Preboot, rooted
 *    at its System/Volumes/Preboot directory (struct umhostfs_args2, UMHOSTFS_ARGS_F_ROOTEXPORT; nobrowse, MNT_NOFOLLOW),
 *    so that directory is a volume of its own as on macOS. CarbonCore's FSNode universe init registers the volumes of
 *    statfs("/") and statfs("/System/Volumes/Preboot/") and aborts ("FileIDTree: volume for device id ... already
 *    exists": init_featureflags, ctkd) when both are the same mount. Same host files, so nothing else changes;
 *    from-name "hostfs:/System/Volumes/Preboot". A root without that directory fails the mount (reported, ignored).
 *    New mounts take `-o subdir=PATH` (a directory path inside the export) and `-o rootexport` (the root's export).
 * Static x86_64 Mach-O on the tests/userland runtime (raw syscalls, no libSystem); built by build.sh.
 * Origin: scratch tool of the xnu-machine agent (/tmp/xnu-um-machine/tools/mount_hostfs), moved here and
 * extended with new mounts.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "lib/sys.h"
#define SYS_mount_ 167
#define MNT_RDONLY_ 0x1
#define MNT_NOSUID_ 0x8
#define MNT_NODEV_ 0x10
#define MNT_UPDATE_ 0x10000
#define MNT_FORCE_ 0x80000
#define MNT_DONTBROWSE_ 0x100000
#define MNT_NOFOLLOW_ 0x08000000
#define DATA_EXPORT 1u
#define DATA_NODE "/System/Volumes/Data"
#define DSLOCAL_EXPORT 2u
#define DSLOCAL_NODE "/private/var/db/dslocal"
#define UMHOSTFS_ARGS_VERSION_ 1u   /* drivers/UMHostFS/umhostfs.h */
#define UMHOSTFS_ARGS_F_FSTYPE_APFS_ 0x1u
#define UMHOSTFS_ARGS_F_DEVNAME_ 0x2u
#define UMHOSTFS_ARGS_F_ROOTEXPORT_ 0x4u
#define UMHOSTFS_ARGS_VERSION2_ 2u
#define UMHOSTFS_SUBDIR_MAX_ 256
#define UMHOSTFS_ARGS_VERSION3_ 3u
#define EINVAL_ 22
#define EEXIST_ 17
#define PREBOOT_NODE "/System/Volumes/Preboot"

struct umhostfs_args_ {             /* layout of struct umhostfs_args */
	unsigned int version, export_id, flags, reserved;
};
struct umhostfs_args2_ {            /* layout of struct umhostfs_args2 */
	struct umhostfs_args_ hdr;
	char subdir[UMHOSTFS_SUBDIR_MAX_];
};
static struct umhostfs_args2_ args2;
struct umhostfs_args3_ {            /* layout of struct umhostfs_args3 */
	struct umhostfs_args_ hdr;
	char subdir[UMHOSTFS_SUBDIR_MAX_];
	char fsevparent[UMHOSTFS_SUBDIR_MAX_];
};
static struct umhostfs_args3_ args3;
static int have_subdir;

static long export_id = -1;
static unsigned int export_flags;

static long num(const char *s)
{
	long v = 0;
	if (!*s) return -1;
	for (; *s; s++) {
		if (*s < '0' || *s > '9') return -1;
		v = v * 10 + (*s - '0');
	}
	return v;
}

static void opt(const char *o, long *fl)
{
	while (*o) {
		const char *e = o;
		while (*e && *e != ',') e++;
		long n = e - o;
#define IS(s) (n == (long)sizeof(s) - 1 && !memcmp(o, s, n))
		if (IS("ro") || IS("rdonly")) *fl |= MNT_RDONLY_;
		else if (IS("rw")) *fl &= ~MNT_RDONLY_;
		else if (IS("update")) *fl |= MNT_UPDATE_;
		else if (IS("force")) *fl |= MNT_FORCE_;
		else if (IS("nobrowse")) *fl |= MNT_DONTBROWSE_;
		else if (IS("nosuid")) *fl |= MNT_NOSUID_;
		else if (IS("nodev")) *fl |= MNT_NODEV_;
		else if (IS("fstype=apfs")) export_flags |= UMHOSTFS_ARGS_F_FSTYPE_APFS_;
		else if (IS("devname")) export_flags |= UMHOSTFS_ARGS_F_DEVNAME_;
		else if (IS("rootexport")) export_flags |= UMHOSTFS_ARGS_F_ROOTEXPORT_;
		else if (n > 7 && !memcmp(o, "subdir=", 7)) {
			long l = n - 7 < UMHOSTFS_SUBDIR_MAX_ - 1 ? n - 7 : UMHOSTFS_SUBDIR_MAX_ - 1;
			memcpy(args2.subdir, o + 7, l);
			args2.subdir[l] = 0;
			have_subdir = 1;
		}
		else if (n > 7 && !memcmp(o, "export=", 7)) {
			char b[16];
			long l = n - 7 < 15 ? n - 7 : 15;
			memcpy(b, o + 7, l);
			b[l] = 0;
			export_id = num(b);
		}
		/* other options (e.g. those mount(8) passes through from fstab) are ignored */
		o = *e ? e + 1 : e;
	}
}

int um_main(int argc, char **argv, char **envp)
{
	(void)envp;
	long fl = 0;
	const char *node = 0, *special = 0;
	um_out_fd = 2;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (a[0] == '-' && a[1] == 'o' && a[2] == 0 && i + 1 < argc) opt(argv[++i], &fl);
		else if (a[0] == '-' && a[1] == 'o') opt(a + 2, &fl);
		else if (!strcmp(a, "-u")) fl |= MNT_UPDATE_;
		else if (!strcmp(a, "-w")) fl &= ~MNT_RDONLY_;
		else if (!strcmp(a, "-r")) fl |= MNT_RDONLY_;
		else if (!strcmp(a, "-f")) fl |= MNT_FORCE_;
		else if (a[0] != '-') { special = node; node = a; }   /* operands: [special] node */
	}
	if (!node) {
		um_printf("usage: mount_hostfs [-o opts] [-u] [-r|-w] [special] node\n");
		return 64;
	}
	long r;
	if (fl & MNT_UPDATE_) {
		r = sys4(SYS_mount_, "hostfs", node, fl, 0);
	} else {
		if (export_id < 0 && special && !memcmp(special, "hostfs", 6)) export_id = num(special + 6);
		if (export_id < 0 && (export_flags & UMHOSTFS_ARGS_F_ROOTEXPORT_)) export_id = 0;
		if (export_id < 0) {
			um_printf("mount_hostfs: a new mount needs -o export=N, -o rootexport (or special hostfsN)\n");
			return 64;
		}
		struct umhostfs_args_ args = { UMHOSTFS_ARGS_VERSION_, (unsigned int)export_id, export_flags, 0 };
		if (have_subdir) {
			args2.hdr = args;
			args2.hdr.version = UMHOSTFS_ARGS_VERSION2_;
			r = sys4(SYS_mount_, "hostfs", node, fl, &args2);
		} else {
			r = sys4(SYS_mount_, "hostfs", node, fl, &args);
		}
	}
	um_printf("mount_hostfs: mount(hostfs, %s, 0x%lx%s) = %ld\n", node, fl, (fl & MNT_UPDATE_) ? "" : ", export", r);
	if (r >= 0 && (fl & MNT_UPDATE_) && !(fl & MNT_RDONLY_) && !strcmp(node, "/")) {
		/* errors are reported, not fatal: without export 1 (older host command lines) the boot goes on */
		long dl = MNT_DONTBROWSE_ | MNT_NOFOLLOW_;
		struct umhostfs_args2_ *pa = &args2;
		memset(pa, 0, sizeof(*pa));
		pa->hdr.version = UMHOSTFS_ARGS_VERSION2_;
		pa->hdr.flags = UMHOSTFS_ARGS_F_ROOTEXPORT_;
		memcpy(pa->subdir, &PREBOOT_NODE[1], sizeof(PREBOOT_NODE) - 1);   /* "System/Volumes/Preboot" + NUL */
		long d = sys4(SYS_mount_, "hostfs", PREBOOT_NODE, dl, pa);
		um_printf("mount_hostfs: mount(hostfs, %s, 0x%lx, root export) = %ld\n", PREBOOT_NODE, dl, d);
		long datafl = MNT_NOFOLLOW_;   /* browsable: see "Not nobrowse" above */
		struct umhostfs_args3_ *p3 = &args3;   /* .fseventsd in System/Volumes/Data: see "fseventsd" above */
		memset(p3, 0, sizeof(*p3));
		p3->hdr.version = UMHOSTFS_ARGS_VERSION3_;
		p3->hdr.export_id = DATA_EXPORT;
		p3->hdr.flags = UMHOSTFS_ARGS_F_FSTYPE_APFS_;
		memcpy(p3->fsevparent, &DATA_NODE[1], sizeof(DATA_NODE) - 1);   /* "System/Volumes/Data" + NUL */
		d = sys4(SYS_mount_, "hostfs", DATA_NODE, datafl, p3);
		if (d == -EINVAL_) {   /* a kernel without args version 3 */
			struct umhostfs_args_ args = { UMHOSTFS_ARGS_VERSION_, DATA_EXPORT, UMHOSTFS_ARGS_F_FSTYPE_APFS_, 0 };
			d = sys4(SYS_mount_, "hostfs", DATA_NODE, datafl, &args);
		}
		um_printf("mount_hostfs: mount(hostfs, %s, 0x%lx, export %u) = %ld\n", DATA_NODE, datafl, DATA_EXPORT, d);
		if (d >= 0) {
			/* fseventsd only mkdirs it when <mnt>/private/var/db/fseventsd (here: "/"'s store) is missing too */
			long m = sys2(SYS_mkdir, DATA_NODE "/.fseventsd", 0700);
			if (m < 0 && m != -EEXIST_) um_printf("mount_hostfs: mkdir %s/.fseventsd = %ld\n", DATA_NODE, m);
		}
		struct umhostfs_args_ dargs = { UMHOSTFS_ARGS_VERSION_, DSLOCAL_EXPORT,
			                        UMHOSTFS_ARGS_F_FSTYPE_APFS_ | UMHOSTFS_ARGS_F_DEVNAME_, 0 };
		d = sys4(SYS_mount_, "hostfs", DSLOCAL_NODE, dl, &dargs);
		um_printf("mount_hostfs: mount(hostfs, %s, 0x%lx, export %u) = %ld\n", DSLOCAL_NODE, dl, DSLOCAL_EXPORT, d);
	}
	return r < 0 ? 71 : 0;   /* EX_OSERR */
}
