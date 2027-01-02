/*
 * xnu-um host runtime: sandboxed helper processes (the tests' test-helper-probe). Two halves:
 *   - runtime side (helper.c, linked into xnu-um): spawn, fd hand-over, rlimits, namespaces, supervision;
 *   - helper side (sandbox.c, linked into the helper executable): um_sandbox_early() / um_sandbox_lock().
 * The helper is a separate executable (it may contain GPL code); only these BSD files are shared with it.
 *
 * File descriptors in the helper (fixed; everything else is closed before execve):
 *   0 /dev/null, 1 and 2 the runtime's stderr (helper log lines go to the VM log),
 *   3 control socket, SOCK_SEQPACKET (UM_HELPER_FD_CTL):
 *     one message per packet, SCM_RIGHTS allowed both ways. This is how the RAM memfd, eventfds etc. normally travel.
 *   4.. cfg->fds[0..nfds) in order (optional).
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

/* Optional minimal root (the PCI slot's device process; NULL in cfg->root: the helper sees the host's own
   files).
   In the child, after the namespaces: the mounts are made private, a 1 MiB tmpfs (nosuid, nodev, noexec) becomes the
   new root (pivot_root, the old one detached), and only these exist in it:
     - the executable (cfg path, resolved), bound read-only at its resolved path;
     - each ro[] entry that exists: a directory or regular file bound read-only (nosuid, nodev; every mount below it
       too, mount_setattr AT_RECURSIVE) at its resolved path,
       or, when the entry itself is a symlink (merged /usr: /lib64 -> usr/lib64), the same symlink (at its resolved
       directory);
     - each links[] entry only when it is a symlink on the host (/lib on merged /usr); a real directory there is
       never bound through this list;
     - /dev/null, and each dev[] entry (a character device; the caller checks which kind), bound at its path with
       nosuid and noexec, read-write;
     - rw_dir (optional, NULL: none): one directory, bound read-write, nosuid, nodev, noexec at rw_at (absolute). It
       must be ours (the runtime's uid) with mode 0700 exactly, on a mount that is not read-only;
     - ro_dir (optional, NULL: none): one directory, bound read-only, nosuid, nodev (not noexec: it may hold
       libraries) at its own path. It must not be "/" or the root of a mount, nor writable by group or others.
     Both are given as plain paths: absolute, no symlink in any component, no "." or ".." component, no "//", no
     slash at the end. The parent checks each once (an open without following any symlink, then owner, mode and
     kind on that descriptor) and keeps its device and inode; the child opens the path again the same way, takes
     only that same directory, checks owner and mode again on its own descriptor, binds from that descriptor
     (open_tree, mount_setattr, move_mount) and reads the flags back from the new mount: any difference, or a flag
     not in force, fails the spawn. With neither given the root is exactly as without these fields;
   then the root tmpfs is remounted read-only. No /proc, /sys, /tmp, /home, and nothing writable but the devices
   and rw_dir.
   Entries that do not exist are left out and named in one log line (never replaced by a wider bind). Fails closed:
   any mount step failing, or the switch of the root, ends the child before execve and fails the spawn. Refused
   (-EPERM) when the runtime runs as uid 0: with the identity uid map the helper would keep its capabilities. */
#define UM_HELPER_ROOT_MAX_RO  16
#define UM_HELPER_ROOT_MAX_DEV 3      /* the PCI slot's render node, /dev/udmabuf and (wsl=1) /dev/dxg */
struct um_helper_root {
	const char *const *ro;        /* NULL-terminated, absolute paths, at most UM_HELPER_ROOT_MAX_RO */
	const char *const *dev;       /* NULL-terminated, absolute paths, at most UM_HELPER_ROOT_MAX_DEV, may be NULL */
	const char *const *links;     /* NULL-terminated, absolute paths, at most UM_HELPER_ROOT_MAX_RO, may be NULL */
	const char *rw_dir;           /* NULL, or one read-write directory (above), bound at rw_at */
	const char *rw_at;            /* where rw_dir appears in the root, e.g. "/cache"; needed with rw_dir */
	const char *ro_dir;           /* NULL, or one more read-only directory (above), at its own path */
};

struct um_helper_cfg {
	const char *name;             /* argv[0] and log prefix, e.g. "test-helper-probe" */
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
	int keep_net;                 /* 1: stay in the host's network namespace (only the NAT helper xnu-um-net, whose
	                                 sockets reach the outside); 0 (every other helper): a new, empty one */
	const struct um_helper_root *root; /* NULL: none; else the minimal root above (needs the namespaces: implies
	                                 require_ns) */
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
/* 1 if the helper runs in its own user+net+ipc+mount namespaces (user+ipc+mount with keep_net) */
int   um_helper_isolated(const struct um_helper *h);
/* SIGKILL the helper (if alive), join the supervisor, close everything. on_exit runs before this returns. */
void  um_helper_stop(struct um_helper *h);
/* SIGKILL the helper through its pidfd, without waiting: never another process, even once it was reaped (then
   -ESRCH). on_exit follows on the supervisor thread as for any exit. 0 or -errno. Any thread, until um_helper_stop. */
int   um_helper_kill(struct um_helper *h);
/* spawned helpers not yet stopped, for the memory logger. 1 and pid/name if slot i is in use. Any thread. */
#define UM_HELPER_LIVE_MAX 8
int   um_helper_live(int i, pid_t *pid, char *name, size_t namesz);

/* ---------------- helper side (sandbox.c) ---------------- */
struct um_sandbox_cfg {
	int drm_fd;        /* fd on which ioctl is allowed (render node), -1: ioctl is refused everywhere */
	int allow_exec;    /* 1: PROT_EXEC without PROT_WRITE is allowed (LLVM's W^X JIT); W+X is always refused */
	int trap_unknown;  /* 1: a syscall outside the allowlist raises SIGSYS (debug) instead of returning EPERM */
	int net;           /* 1: the NAT helper's profile (sandbox.c): IPv4/IPv6 sockets, outbound TCP, no bind or listen;
	                      needs drm_fd -1 */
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
