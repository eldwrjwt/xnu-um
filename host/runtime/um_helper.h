/*
 * xnu-um host runtime: sandboxed helper processes (P-MTL2: xnu-um-metald). Two halves:
 *   - runtime side (helper.c, linked into xnu-um): spawn, fd hand-over, rlimits, namespaces, supervision;
 *   - helper side (sandbox.c, linked into the helper executable): um_sandbox_early() / um_sandbox_lock().
 * The helper is a separate executable (it may contain GPL code); only these BSD files are shared with it.
 *
 * File descriptors in the helper (fixed; everything else is closed before execve):
 *   0 /dev/null, 1 and 2 the runtime's stderr (helper log lines go to the VM log),
 *   3 control socket, SOCK_SEQPACKET (UM_HELPER_FD_CTL; = MTLD_CTL_FD of host/backends/metal/metald_proto.h):
 *     one message per packet, SCM_RIGHTS allowed both ways. This is how the RAM memfd, eventfds etc. normally travel.
 *   4.. cfg->fds[0..nfds) in order (optional; metald uses none).
 * Environment: cfg->env, then HOME=/nonexistent and MESA_SHADER_CACHE_DISABLE=1 (unless cfg->env sets them), then,
 * only with pass_host_env, the host's VK_*, MESA_*, LP_*, GALLIUM_*, XNU_UM_*, LD_LIBRARY_PATH and TZ (debugging).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_HELPER_H
#define UM_HELPER_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define UM_HELPER_FD_CTL   3
#define UM_HELPER_FD_FIRST 4      /* cfg->fds[0] */
#define UM_HELPER_MAX_FDS  4
#define UM_HELPER_MSG_MAX  65536  /* largest control message either side sends */

struct um_helper_cfg {
	const char *name;             /* argv[0] and log prefix, e.g. "xnu-um-metald" */
	const char *path;             /* NULL: $XNU_UM_<NAME>_PATH (name without "xnu-um-", upper case, '-' -> '_'),
	                                 else <directory of the running xnu-um>/<name> */
	const char *const *argv;      /* extra arguments (NULL-terminated), may be NULL */
	const char *const *env;       /* "K=V" (NULL-terminated), may be NULL */
	int pass_host_env;            /* 1: also pass the host variables listed above */
	const int *fds;               /* inherited as 4, 5, ... (not closed by the spawn), may be NULL */
	int nfds;                     /* <= UM_HELPER_MAX_FDS */
	int watch_fd;                 /* runtime-side eventfd the supervisor polls (e.g. the helper's irq eventfd, whose
	                                 other end went to the helper over the socket); -1: none. It is read (reset)
	                                 by the supervisor before on_event runs. Not closed by um_helper_stop. */
	uint64_t rlimit_data;         /* RLIMIT_DATA bytes; 0 = unlimited */
	uint32_t rlimit_nofile;       /* 0: 64 */
	int oom_score_adj;            /* written to the helper's oom_score_adj (1..1000; raising needs no privilege) */
	int require_ns;               /* 1: fail if the user+net+ipc+mount namespaces cannot be created */
	/* callbacks run on the helper's supervisor thread (never a vCPU) */
	void (*on_event)(void *ctx, uint64_t count);  /* watch_fd became readable; count = the eventfd value read */
	void (*on_msg)(void *ctx, const void *buf, size_t len, const int *fds, int nfds); /* fds are closed after */
	void (*on_exit)(void *ctx, int wstatus); /* the helper is gone (wait status); no more callbacks follow */
	void *ctx;
};

struct um_helper;

/* Spawns the helper from a dedicated supervisor thread (so PR_SET_PDEATHSIG is tied to a thread that lives as long
   as the helper). Returns 0 or -errno; *why gets a static reason on failure. */
int   um_helper_spawn(const struct um_helper_cfg *cfg, struct um_helper **out, const char **why);
/* One control message (and up to 8 fds, which stay open in the caller). Never blocks: -EAGAIN if the socket is
   full. Any thread. Doorbells are eventfds the runtime created and sent this way; it writes them directly. */
int   um_helper_send(struct um_helper *h, const void *buf, size_t len, const int *fds, int nfds);
pid_t um_helper_pid(const struct um_helper *h);
/* 1 if the helper runs in its own user+net+ipc+mount namespaces */
int   um_helper_isolated(const struct um_helper *h);
/* SIGKILL the helper (if alive), join the supervisor, close everything. on_exit runs before this returns. */
void  um_helper_stop(struct um_helper *h);
/* SIGKILL the helper through its pidfd, without waiting: never another process, even once it was reaped (then
   -ESRCH). on_exit follows on the supervisor thread as for any exit. 0 or -errno. Any thread, until um_helper_stop. */
int   um_helper_kill(struct um_helper *h);
/* P-ML1: spawned helpers not yet stopped, for the memory logger. 1 and pid/name if slot i is in use. Any thread. */
#define UM_HELPER_LIVE_MAX 8
int   um_helper_live(int i, pid_t *pid, char *name, size_t namesz);

/* ---------------- helper side (sandbox.c) ---------------- */
struct um_sandbox_cfg {
	int drm_fd;        /* fd on which ioctl is allowed (render node), -1: ioctl is refused everywhere */
	int allow_exec;    /* 1: PROT_EXEC without PROT_WRITE is allowed (LLVM's W^X JIT); W+X is always refused */
	int trap_unknown;  /* 1: a syscall outside the allowlist raises SIGSYS (debug) instead of returning EPERM */
};
/* First thing in main(), single-threaded: checks fds 0..2 and that fd 3 is the SEQPACKET control socket,
   PR_SET_DUMPABLE 0, fails if the runtime is already gone. Returns 0 or -errno. */
int um_sandbox_early(void);
/* After device init and a warm-up draw, before reading any guest data: no_new_privs, Landlock (no filesystem
   access, no TCP, abstract-unix and signal scoping; calling thread and threads created later), and the seccomp
   allowlist on every thread (TSYNC). Returns 0 or -errno; *what gets the step that failed. */
int um_sandbox_lock(const struct um_sandbox_cfg *cfg, const char **what);
/* landlock ABI the kernel offers (0: none); valid after um_sandbox_lock */
int um_sandbox_landlock_abi(void);

#endif
