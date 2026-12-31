/*
 * um_a64exec: arm64 programs run by the translator a64run, inside the kernel: hooks of bsd/kern/{mach_loader,kern_exec,kern_cs}.c into
 * machine/um/x86_64/a64/um_a64exec.c. Two equal copies of this file: bsd/kern (for the core build) and machine/um/x86_64/a64.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_A64EXEC_K_H
#define UM_A64EXEC_K_H
#include <stdint.h>
#include <stdbool.h>
#include <mach/mach_types.h>

/* boot-arg um_a64exec, default 0. 1: a file runs as arm64 only when it has no native half, or when an arm64 program (P_AFFINITY) starts it;
 * 2: its arm64 half first. 0 too without um_a64sr and um_cs16k */
extern uint32_t um_a64exec_on;

#define UM_A64_PAGE_MASK        0x3fffll                /* arm64 programs know only 16 KiB pages */
#define UM_A64RUN_PATH          "/usr/libexec/xnu-um/a64run"
#define UM_A64RUN_BASE          0x7FF600000000ull       /* a64run, then the native dyld if it needs one: under the stack, outside the host's part of the space (fast mode) */

#define UM_A64_CODE_SIZE        0x8004000ull            /* CS_ENFORCEMENT only: the region for translated code, above a64run and the native dyld */

enum { UM_A64X_STARTED, UM_A64X_UNSIGNED, UM_A64X_TRANSLATOR, UM_A64X_SPACE, UM_A64X_NOTVALID, UM_A64X_ENFORCED, UM_A64X_ENTITLED, UM_A64X_NOTFILLED, UM_A64X_SIDT_FAR, UM_A64X_SIDT_BAD, UM_A64X_LIBRARY, UM_A64X_SANDBOX, UM_A64X_N };
void um_a64exec_count(int what);
bool um_a64exec_ready(void);             /* kern_machdep.c: the shared arm64 region is filled; before that no arm64 file runs */

struct image_params;
struct mach_header;
struct segment_command_64;
struct _load_result;
struct vfs_context;
struct vnode;
struct proc;
struct ucred;

/* mach_loader.c */
bool um_a64exec_segment_signed(struct vnode *vp, const struct mach_header *header, off_t slice, const struct segment_command_64 *seg);
bool um_a64exec_first_pages(struct vnode *vp, off_t slice, off_t slice_size, const void *cmds, size_t cmds_size, struct ucred *cred, struct proc *p);
bool um_a64exec_may_start(struct vnode *vp, off_t slice, uint32_t csflags);
bool um_a64exec_lv(uint32_t csflags);   /* um_a64lv=1 and this program asks for library validation: a64run does not clear the helper flag */
/* fills um_a64app_sandbox and um_a64app_inherit of res, which has the program's platform; NULL: both are yes or no, else why one is not */
const char *um_a64exec_sandbox_facts(struct vnode *vp, off_t slice, struct _load_result *res);
const char *um_a64exec_fact(uint8_t value);     /* its name, for messages */
bool um_a64exec_file_ok(struct vnode *vp, struct vfs_context *ctx);
bool um_a64exec_file_id(struct vnode *vp, struct vfs_context *ctx, uint32_t *fsid, uint64_t *fileid);
/* kern_exec.c */
int  um_a64exec_enter(struct image_params *imgp, const struct _load_result *res, task_t task, vm_map_t map, void *root_dir);
void um_a64exec_env(char *strings, int count);
const char *um_a64exec_apple(void);     /* one more string for apple[]: started by exec */
bool um_a64exec_flags_ok(struct proc *p);
/* um_dax.c */
struct cs_blob;
bool um_a64exec_arm64_record(struct cs_blob *blobs, struct vnode *vp, uint64_t off, const uint8_t *kva, uint64_t win_first, uint64_t win_end);
/* vm_map.c: the mark. Only exec sets it, on a map nobody else has yet; fork copies it; nothing takes it away */
void um_a64_map_mark(vm_map_t map);
bool um_a64_map_marked(vm_map_t map);
/* programs with CS_ENFORCEMENT only, the second exception in um_a64exec.c: a64run's executable segments in [start, end) pass the page check */
bool um_a64_map_translator(vm_map_t map, vm_map_offset_t start, vm_map_offset_t end);
bool um_a64_map_enforceable(vm_map_t map);
#endif
