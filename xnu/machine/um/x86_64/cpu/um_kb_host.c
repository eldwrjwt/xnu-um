/*
 * xnu-um x86_64: a native thread has no slot while it is in a file call to the host.
 *
 * A call to the host's file system can sleep in Linux for as long as it likes: it waits for a disk, or for another
 * thread that changes the same folder. There are at most 64 slots for all threads of the system. If the callers kept
 * theirs, as many sleeping file calls as there are slots would stop every other thread. So the rule of um_kb_block,
 * whoever sleeps gives the slot back, holds for these calls too: each one runs between um_kb_host_begin and
 * um_kb_host_end. That is around the whole call: when the thread waits for a slot again it has no lock of the host.
 *
 * Boot-arg um_kb_host=1 (0/absent = off): um_ops is replaced by a copy of the host's table in which the hfs_* entries
 * go through here. The drivers see no difference. With um_stall=MS and without um_kb_host=1 the copy is used as well,
 * but the thread keeps its slot and only leaves a mark for the stall record.
 *
 * A thread that may not sleep (preemption off, interrupts masked) and a thread on a vCPU make the call as before.
 * The opening of a file that Linux maps for programs (um_fs=1) is not in this table; um_fs.c gives the slot back itself.
 * Calls that keep the slot although they can sleep: the work on page maps, which runs under spin locks, and the
 * giving back of memory.
 * A caller that keeps the address of a call from before the change goes past the copy: take it from um_ops each time.
 *
 * Not done: the CPU time of these calls is charged to nobody, so a program that works on files looks idle.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 */
#include <mach/mach_types.h>
#include <kern/kern_types.h>
#include <kern/misc_protos.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "um_private.h"
#include "um_kb.h"
#include "um_hostops_d.h"

static struct um_hostops_x um_kb_host_table;       /* what um_ops points to, with the calls of um_hostops_d.h */
#define um_kb_host_ops um_kb_host_table.u.b
static const struct um_hostops *um_kb_host_to;     /* the host's own table */

#define UM_KB_HOST_CALL(name, params, args) \
static int64_t \
um_kb_host_ ## name params \
{ \
	struct um_kb_pair *p = um_kb_host_begin(__builtin_frame_address(0)); \
	const int64_t r = um_kb_host_to->name args; \
\
	um_kb_host_end(p); \
	return r; \
}

UM_KB_HOST_CALL(hfs_root, (uint32_t id, um_hfd_t *out), (id, out))
UM_KB_HOST_CALL(hfs_lookup, (um_hfd_t dir, const char *name, uint32_t flags, um_hfd_t *out, struct um_hfs_attr *attr),
    (dir, name, flags, out, attr))
UM_KB_HOST_CALL(hfs_getattr, (um_hfd_t f, struct um_hfs_attr *attr), (f, attr))
UM_KB_HOST_CALL(hfs_setattr, (um_hfd_t f, const struct um_hfs_attr *attr, uint32_t mask), (f, attr, mask))
UM_KB_HOST_CALL(hfs_read, (um_hfd_t f, uint64_t off, void *buf, uint64_t len), (f, off, buf, len))
UM_KB_HOST_CALL(hfs_write, (um_hfd_t f, uint64_t off, const void *buf, uint64_t len), (f, off, buf, len))
UM_KB_HOST_CALL(hfs_create, (um_hfd_t dir, const char *name, uint32_t mode, uint32_t type, const char *target,
    um_hfd_t *out, struct um_hfs_attr *attr), (dir, name, mode, type, target, out, attr))
UM_KB_HOST_CALL(hfs_remove, (um_hfd_t dir, const char *name, uint32_t is_dir), (dir, name, is_dir))
UM_KB_HOST_CALL(hfs_rename, (um_hfd_t fromdir, const char *from, um_hfd_t todir, const char *to, uint32_t flags),
    (fromdir, from, todir, to, flags))
UM_KB_HOST_CALL(hfs_link, (um_hfd_t f, um_hfd_t todir, const char *to), (f, todir, to))
UM_KB_HOST_CALL(hfs_readlink, (um_hfd_t f, char *buf, uint64_t len), (f, buf, len))
UM_KB_HOST_CALL(hfs_readdir, (um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len), (dir, cookie, buf, len))
UM_KB_HOST_CALL(hfs_getxattr, (um_hfd_t f, const char *name, void *buf, uint64_t len), (f, name, buf, len))
UM_KB_HOST_CALL(hfs_setxattr, (um_hfd_t f, const char *name, const void *buf, uint64_t len, uint32_t flags),
    (f, name, buf, len, flags))
UM_KB_HOST_CALL(hfs_listxattr, (um_hfd_t f, char *buf, uint64_t len), (f, buf, len))
UM_KB_HOST_CALL(hfs_removexattr, (um_hfd_t f, const char *name), (f, name))
UM_KB_HOST_CALL(hfs_fsync, (um_hfd_t f), (f))
UM_KB_HOST_CALL(hfs_statfs, (um_hfd_t f, struct um_hfs_statfs *st), (f, st))
UM_KB_HOST_CALL(hfs_close, (um_hfd_t f), (f))
UM_KB_HOST_CALL(hfs_dax_map, (um_hfd_t f, uint64_t off, uint64_t size, uint64_t *pa), (f, off, size, pa))
UM_KB_HOST_CALL(hfs_dax_unmap, (uint64_t pa, uint64_t size), (pa, size))
UM_KB_HOST_CALL(hfs_readdirplus, (um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len), (dir, cookie, buf, len))
UM_KB_HOST_CALL(hfs_setattr2, (um_hfd_t f, const struct um_hfs_attr *attr, uint32_t mask, struct um_hfs_attr *out),
    (f, attr, mask, out))
UM_KB_HOST_CALL(hfs_write2, (um_hfd_t f, uint64_t off, const void *buf, uint64_t len, struct um_hfs_attr *out),
    (f, off, buf, len, out))
UM_KB_HOST_CALL(hfs_readdirplusx, (um_hfd_t dir, uint64_t *cookie, void *buf, uint64_t len), (dir, cookie, buf, len))
UM_KB_HOST_CALL(hfs_fsync2, (um_hfd_t f, uint32_t how), (f, how))

/* an entry that the host does not have stays absent */
#define UM_KB_HOST_SET(name) do { \
	if (um_kb_host_ops.name != NULL) { \
		um_kb_host_ops.name = um_kb_host_ ## name; \
	} \
} while (0)

void
um_kb_host_enable(void)
{
	uint32_t on = 0, mark = 0, size;

	(void)PE_parse_boot_argn("um_kb_host", &on, sizeof(on));
	(void)PE_parse_boot_argn("um_stall", &mark, sizeof(mark));
	if (on == 0 && mark == 0) {
		return;
	}
	size = um_ops->size < sizeof(um_kb_host_table) ? (uint32_t)um_ops->size : (uint32_t)sizeof(um_kb_host_table);
	um_kb_host_to = um_ops;
	memcpy(&um_kb_host_table, um_ops, size);
	um_kb_host_ops.size = size;
	UM_KB_HOST_SET(hfs_root);
	UM_KB_HOST_SET(hfs_lookup);
	UM_KB_HOST_SET(hfs_getattr);
	UM_KB_HOST_SET(hfs_setattr);
	UM_KB_HOST_SET(hfs_read);
	UM_KB_HOST_SET(hfs_write);
	UM_KB_HOST_SET(hfs_create);
	UM_KB_HOST_SET(hfs_remove);
	UM_KB_HOST_SET(hfs_rename);
	UM_KB_HOST_SET(hfs_link);
	UM_KB_HOST_SET(hfs_readlink);
	UM_KB_HOST_SET(hfs_readdir);
	UM_KB_HOST_SET(hfs_getxattr);
	UM_KB_HOST_SET(hfs_setxattr);
	UM_KB_HOST_SET(hfs_listxattr);
	UM_KB_HOST_SET(hfs_removexattr);
	UM_KB_HOST_SET(hfs_fsync);
	UM_KB_HOST_SET(hfs_statfs);
	UM_KB_HOST_SET(hfs_close);
	UM_KB_HOST_SET(hfs_dax_map);
	UM_KB_HOST_SET(hfs_dax_unmap);
	UM_KB_HOST_SET(hfs_readdirplus);
	UM_KB_HOST_SET(hfs_setattr2);
	UM_KB_HOST_SET(hfs_write2);
	UM_KB_HOST_SET(hfs_readdirplusx);
	UM_KB_HOST_SET(hfs_fsync2);
	um_kb_host_gives = on != 0;
	um_ops = &um_kb_host_ops;       /* x86 stores in order: who sees the new table sees it filled */
	printf("xnu-um: file calls of native threads to the host: the slot is %s\n", on != 0 ? "given back" : "kept");
}
