/*
 * xnu-um: machdep.um.fs* (um_fs.c): file mappings that belong to Linux. Test builds only (XNU_UM_TESTS=1); a product kernel has none of them.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/kauth.h>
#include <sys/vnode_internal.h>
#include <sys/file_internal.h>
#include <kern/kalloc.h>

#if XNU_UM_TESTS
int um_fs_stats(char *buf, size_t len);
int um_fs_check_run(char *buf, size_t len);
uint64_t um_fs_file(struct vnode *vp);
SYSCTL_DECL(_machdep_um);

/* arg2: 0 the figures; 1 the checker, once: "bad 0" is what it must say. It prints addresses, so root only */
static int
um_sysctl_fs SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1)
	if (arg2 != 0 && !kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	const size_t len = 3072;        /* always all of it: a text that grows between the caller's two calls would come out empty */
	char *buf = kalloc_data(len, Z_WAITOK | Z_NOFAIL | Z_ZERO);
	(void)(arg2 ? um_fs_check_run(buf, len) : um_fs_stats(buf, len));
	const int error = SYSCTL_OUT(req, buf, len);

	kfree_data(buf, len);
	return error;
}
SYSCTL_PROC(_machdep_um, OID_AUTO, fs, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, um_sysctl_fs, "A",
    "file mappings that belong to Linux: figures");
SYSCTL_PROC(_machdep_um, OID_AUTO, fs_check, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED, 0, 1, um_sysctl_fs, "A",
    "file mappings that belong to Linux: check now");

/* machdep.um.fs_file (new value: an open descriptor of the caller): the file's state (um_fs_file) */
static int
um_sysctl_fs_file SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	vnode_t vp = NULL;
	uint64_t v = 0;
	int fd = -1, error;

	if (req->newptr == USER_ADDR_NULL) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, &fd, sizeof(fd));
	if (error == 0) {
		error = file_vnode(fd, &vp);
	}
	if (error != 0) {
		return error;
	}
	error = vnode_getwithref(vp);
	if (error == 0) {
		v = um_fs_file(vp);
		(void)vnode_put(vp);
	}
	(void)file_drop(fd);
	return error != 0 ? error : SYSCTL_OUT(req, &v, sizeof(v));
}
SYSCTL_PROC(_machdep_um, OID_AUTO, fs_file, CTLTYPE_QUAD | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED, 0, 0, um_sysctl_fs_file, "QU",
    "file mappings that belong to Linux: state of one open file");
#endif /* XNU_UM_TESTS */
