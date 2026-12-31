/*
 * xnu-um x86_64 wrapper TU: unmodified bsd/kern/kern_descrip.c. While a thread is in an fcntl command that can add a signature, every vnode this thread
 * takes an iocount on here is told to um_fs.c first: it leaves Linux's hands for good, before the stock code looks at the file's signature. That
 * is the vnode the command itself uses (F_ADDFILESUPPL: both), also when another thread changes the descriptor meanwhile. Vnodes that other
 * threads use at that moment are left alone: only this thread adds. The signature functions themselves are called by the stock code as always;
 * nothing here sees, delays or changes them. xnu/machine/um/tools/um-fs-callers.sh checks that no other caller exists.
 * With um_fs off each wrapper is the stock function and one compare. Replaces kern_descrip.o.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: bsd
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode_internal.h>
#include <sys/sysproto.h>
#include <sys/fcntl.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include "um_fs.h"

/* the threads in such a command, each on its own stack: linked before the command starts, unlinked when it has returned */
struct um_fs_signer {
	struct um_fs_signer *next;
	thread_t thread;
};
static LCK_GRP_DECLARE(um_fs_sign_grp, "um_fs_sign");
static LCK_SPIN_DECLARE(um_fs_sign_lock, &um_fs_sign_grp);
static struct um_fs_signer *um_fs_signers;      /* um_fs_sign_lock */
static _Atomic uint32_t um_fs_signing;          /* how many: a thread always sees its own */

static void
um_fs_sign_begin(struct um_fs_signer *s)
{
	s->thread = current_thread();
	lck_spin_lock(&um_fs_sign_lock);
	s->next = um_fs_signers;
	um_fs_signers = s;
	lck_spin_unlock(&um_fs_sign_lock);
	__c11_atomic_fetch_add(&um_fs_signing, 1, __ATOMIC_RELAXED);
}

static void
um_fs_sign_end(struct um_fs_signer *s)
{
	__c11_atomic_fetch_sub(&um_fs_signing, 1, __ATOMIC_RELAXED);
	lck_spin_lock(&um_fs_sign_lock);
	for (struct um_fs_signer **q = &um_fs_signers; *q != NULL; q = &(*q)->next) {
		if (*q == s) {
			*q = s->next;
			break;
		}
	}
	lck_spin_unlock(&um_fs_sign_lock);
}

static bool
um_fs_sign_mine(void)
{
	const thread_t self = current_thread();
	bool mine = false;

	if (__probable(__c11_atomic_load(&um_fs_signing, __ATOMIC_RELAXED) == 0)) {
		return false;
	}
	lck_spin_lock(&um_fs_sign_lock);
	for (const struct um_fs_signer *s = um_fs_signers; s != NULL && !mine; s = s->next) {
		mine = s->thread == self;
	}
	lck_spin_unlock(&um_fs_sign_lock);
	return mine;
}

static inline int
um_fs_getwithref(vnode_t vp)
{
	const int error = vnode_getwithref(vp);

	if (__improbable(um_fs_on) && error == 0 && um_fs_sign_mine()) {
		um_fs_never(vp, UM_FW_SIGN);
	}
	return error;
}
#define vnode_getwithref(vp) um_fs_getwithref(vp)
#define sys_fcntl_nocancel um_real_sys_fcntl_nocancel
#define sys_fcntl um_real_sys_fcntl
int sys_fcntl_nocancel(proc_t p, struct fcntl_nocancel_args *uap, int32_t *retval);
int sys_fcntl(proc_t p, struct fcntl_args *uap, int32_t *retval);
#include "src/bsd/kern/kern_descrip.c"
#undef vnode_getwithref
#undef sys_fcntl_nocancel
#undef sys_fcntl

static bool
um_fs_signs(int cmd)
{
	switch (cmd) {
	case F_ADDSIGS:
	case F_ADDFILESIGS:
	case F_ADDFILESIGS_FOR_DYLD_SIM:
	case F_ADDFILESIGS_RETURN:
	case F_ADDFILESIGS_INFO:
	case F_ADDSIGS_MAIN_BINARY:
	case F_ADDFILESUPPL:
		return um_fs_on;
	default:
		return false;
	}
}

int
sys_fcntl_nocancel(proc_t p, struct fcntl_nocancel_args *uap, int32_t *retval)
{
	const bool s = um_fs_signs(uap->cmd);
	struct um_fs_signer me;

	if (__improbable(s)) {
		um_fs_sign_begin(&me);
	}
	const int error = um_real_sys_fcntl_nocancel(p, uap, retval);
	if (__improbable(s)) {
		um_fs_sign_end(&me);
	}
	return error;
}

int
sys_fcntl(proc_t p, struct fcntl_args *uap, int32_t *retval)
{
	const bool s = um_fs_signs(uap->cmd);
	struct um_fs_signer me;

	if (__improbable(s)) {
		um_fs_sign_begin(&me);
	}
	const int error = um_real_sys_fcntl(p, uap, retval);
	if (__improbable(s)) {
		um_fs_sign_end(&me);
	}
	return error;
}
