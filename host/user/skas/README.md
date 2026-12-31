# host/skas: SKAS engine (Darwin user code in Linux stub processes)

SPDX-License-Identifier: BSD-2-Clause-Patent

This library implements the `as_*` and `uthread_*` hostops from `include/um/hostops.h`.
x86_64 is implemented and host-verified (see `STATUS.md`). arm64 is planned (`arm64/NOTES.md`).

```
make -C host/skas            # -> host/skas/build/x86_64/libumskas.a   (inside xnu-um-dev)
#include "host/skas/um_skas.h"
```

## API that host/runtime calls

```c
struct um_skas_config cfg = {
    .size = sizeof cfg,
    .phys_base = bi.phys_base,         /* pa of byte 0 of the physmem memfd */
    .phys_size = bi.phys_size,
    .cpu_self  = NULL,                 /* NULL: uses ops->cpu_self (read on every uthread_run) */
    .errno_to_darwin = um_errno_linux_to_darwin,  /* optional: NULL uses the built-in table */
    .fault_mode = UM_SKAS_FAULT_PRECISE,          /* default */
    .mm_mode    = UM_SKAS_MM_MAILBOX,             /* default */
    .spin_ns    = 0,                              /* default; spinning was slower on a loaded host */
    .spawn_mode = UM_SKAS_SPAWN_ZYGOTE,           /* default; UM_SKAS_SPAWN_FORK = old fork-of-the-host */
    .pool       = 0,                              /* 0 = default (2 ready address spaces), -1 = off, max 16 */
};
int rc = um_skas_install(&ops, physmem_memfd, &cfg);   /* 0 or -(Linux errno) */
```

* `um_skas_install` fills `ops->as_create … ops->uthread_kick` (10 entries). Call it once, before any vCPU
  uses those ops. `physmem_memfd` stays owned by the runtime and must stay open. The engine dups it
  into every stub as fd 3. It starts helper threads (stub spawner, reaper, pool filler) and one
  helper process (the zygote). Runtime option `--skas fault=precise|heuristic,mm=mailbox|ptrace,spin=<ns>,
  spawn=zygote|fork,pool=<n>|-1` (skas_module.c).
* `XNU_UM_SKAS_STATS=1` (environment, read at install) wraps the ops with timers and prints per-op
  counts / total / mean to stderr at exit. The runtime leaves with `_exit()`, so use `=<seconds>` (>= 2)
  to also print every n seconds while the numbers change. `um_skas_stats_dump()` prints on demand.
* `um_skas_get_info()` also reports the spawn mode in effect, the zygote pid, pool target/ready and
  `teardown_pending` (background destroy work still running).
* **Free-page reporting host side (P-S5, hostops v6 `phys_discard`; implemented, host-verified by make check).**
  Unless `XNU_UM_PHYS_DISCARD=0`, install puts `skas_phys_discard` into the named v6 slot `ops->phys_discard`
  (only when the slot is still NULL). It punches a hole in the RAM memfd (`fallocate(PUNCH_HOLE|KEEP_SIZE)`), so
  the host physmap and every stub read zeroes there and the host allocates a fresh page at the next write.
  Unaligned or out-of-RAM ranges get -EINVAL. Counters are in `um_skas_info.phys_discard_*` and on the stats line
  `phys_discard`. Kernel side: machine/um `um_freerep.c` (boot-arg `um_free_report=<s>`). The slot lies before
  `reserved`, so runtime/hstack.c wraps it onto the host stack like every other op. Under a v5 header copy
  (`UM_HOSTOPS_VERSION < 6`) the install line compiles out.
* **DAX window pages (P-S4; engine implemented and host-verified by make check `dax_test`; end to end on a scratch
  kernel + host, see include/um/PROPOSALS.md P-S4 update).** `um_skas_set_dax(win_pa, win_size, lookup)` (called by
  skas_module.c when runtime.h defines `UM_HAVE_DAX` and the runtime has a window) makes as_map of a window pa mmap
  the host *file* in the stub (read-only, MAP_SHARED) instead of the RAM memfd. The stub opens each extent once via
  `/proc/<host pid>/fd/<fd>` (an openat op on the mailbox path `MB_PATH`; the mm seccomp filter allows openat and close
  from stub code) and keeps up to 256 fds per address space (clock eviction). UM_PROT_WRITE on a window pa: -EACCES.
  A stub load past a host file's EOF comes back as EXCEPTION SIGBUS/BUS_ADRERR (the kernel turns it into SIGBUS for
  that task). Counters: `um_skas_info.dax_*`. Without a window nothing changes.
* **Slide window pages (P-S9; engine implemented and host-verified by make check `slide_test`; the runtime and kernel
  halves are not built yet).** `um_skas_set_slide(win_pa, win_size, memfd_off)` is called by skas_module.c when
  runtime.h defines `UM_HAVE_SLIDE` and `um_slide_window()` reports a window.
  - It declares a guest-physical window backed by the RAM memfd at `memfd_off`, past guest RAM. as_map of a window pa
    mmaps the RAM memfd at `memfd_off + (pa - win_pa)`.
  - The kernel keeps each slid shared-region mapping in one contiguous run there, so a task's slid pages merge into one
    VMA per mapping instead of one per page. 8 shuffled single-page maps give 1 VMA, and a batch is 1 mmap.
  - The pages are shared by every task: UM_PROT_WRITE on a window pa gives -EACCES, so a task copies on write.
  - Check mode does not shadow window ops (as for DAX). Counter: `um_skas_info.slide_maps`.
* **GPU window pages (P-G8; implemented, host-verified by make check `gpu_test` and the userland suite).**
  `um_skas_set_gpu(win_pa, win_size, memfd)` is called by skas_module.c *before* um_skas_install (the zygote takes
  the fd at its start; a later call is ignored with a log line), from `um_gpu_window()`.
  - Every stub holds the GPU memfd as `STUB_FD_GPU` (6). as_map of a window pa mmaps it MAP_SHARED at `pa - win_pa`,
    read/write, never executable (-EINVAL), and never past the window end. The RAM memfd is not involved.
  - Contiguous window ops coalesce like RAM ops. Check mode does not shadow them. Counter: `um_skas_info.gpu_maps`.
* **Batch coalescing (implemented, host-verified by make check).** In one as_batch, a map op that continues the
  previous encoded mmap (same fd, prot, flags; contiguous va and file offset) extends it: one mmap call and one VMA,
  for RAM and DAX pages alike. This matters on overlay roots, where Linux never merges a later adjacent mmap of an
  overlayfs file (vm_file is swapped to the real file). Off in check mode. Counter: `um_skas_info.as_coalesced`.
* With `XNU_UM_SKAS_STATS`, the profile also counts EXCEPTION events by host signal and si_code, with the first rip
  of each kind. The hostfs ops and cpu_idle are timed once the `skasprof` module (priority 900, after every other
  module) has wrapped them. The runtime copies the ops table into the kernel-facing table after the modules, so
  wrapping lazily at the first uthread_run never took effect.
* `um_skas_kick_cpu(cpu)` is async-signal-safe. The runtime must call it whenever it sets an
  IRQ pending bit for `cpu` (timer expiry, `cpu_kick`, device IRQ). If that vCPU is inside
  `uthread_run`, the call returns `UM_UEV_INTERRUPT`. If not, the next `uthread_run` on that vCPU
  returns INTERRUPT straight away. The engine tracks "who runs where" through `cpu_self`.
* `um_skas_cpu_in_user(cpu)` is async-signal-safe. It returns 1 while vCPU `cpu` is inside
  `uthread_run`. The runtime's IRQ signal handler can use it to avoid calling `irq_entry`
  while the vCPU thread is blocked on behalf of a user thread. The kernel normally runs
  `uthread_run` with soft IRQs masked anyway.
* Errno translation: hostops results are `-(Darwin errno)`. The engine uses
  `cfg.errno_to_darwin` when set, else `um_skas_errno_l2d()` (Linux 1-34 are identical except
  EAGAIN; ENOSYS, ETIMEDOUT and similar are remapped).

### Requirements on the runtime process
1. **Never `wait()`/`waitpid(-1)` or `__WALL` on all children.** Stub processes and their traced
   threads are children/tracees of runtime threads, so a wildcard wait would steal ptrace stops.
   Wait on specific pids, or use pidfds.
2. Leave SIGCHLD at its default disposition, or install it with `SA_NOCLDSTOP`. Each ptrace stop
   raises SIGCHLD in the tracer's process. A handler without `SA_RESTART` causes spurious EINTRs,
   which the engine tolerates but which cost time.
3. ptrace must be allowed between the runtime and its own children. Yama scope 0 or 1 both work
   (the stub is a descendant). No capabilities are needed: tested as uid 1000 with CapEff=0
   under Docker's default seccomp profile.
4. Signal `SIGURG` is used only *inside the stubs* as the kick signal. It is never sent to the runtime.
5. The runtime must not map anything at `[0x7fffffe02000, 0x7ffffff06000)` itself. It does not
   matter much, because the zygote (and, in fork mode, each stub) is created by fork-like clone and
   that range is overwritten in the child.
6. `as_destroy` and `uthread_destroy` return before the stub (thread) is gone; the reaper / the
   uthread's own tracer finish in the background (`teardown_pending`). The handle is invalid at once.

## Design (x86_64)

### Stub process
* **Zygote (default, `UM_SKAS_SPAWN_ZYGOTE`).** At install the spawner thread clones one *zygote*
  (same child setup as below, then `um_skas_stub_zygote` in stub.S). The zygote unmaps everything but
  the stub window, ignores SIGCHLD (auto-reap) and loops on `recvmsg` over a SOCK_SEQPACKET pair.
  `as_create` sends it 1 byte + `SCM_RIGHTS {mailbox memfd, done-pipe write end}`. The zygote forks
  (its address space is ~3 pages, so the fork is cheap whatever the host's size), replies with the
  child pid and closes its copies. The child sets PDEATHSIG (zygote) and checks getppid, dup2s the pipe
  to fd 4, maps its mailbox, resets SIGCHLD and becomes a normal stub (`um_skas_stub_entry`).
  The host opens a pidfd for the stub before the empty-batch handshake (race-free: the handshake proves
  the stub was alive). `as_destroy` waits on the pidfd instead of waitpid. Chain of PDEATHSIGs: host
  spawner thread → zygote → stubs; the control socket's EOF also ends the zygote. If the zygote cannot
  start or breaks, the engine falls back to fork mode.
  Measured: as_create 125 us (fork mode 270 us) with a small host; with 1 GiB of touched host memory
  130 us vs 28-44 ms; in the real runtime 4 us (pool) vs 1289 us (STATUS.md).
* **Pool.** A background thread keeps `pool` (default 2) blank address spaces ready, each with its first
  uthread already created, seized and parked. `as_create` pops one (after a pidfd liveness check) and
  `uthread_create` on it returns the pre-made thread. Empty pool → created on demand.
* **Fork mode (`UM_SKAS_SPAWN_FORK`, old behaviour).** `as_create` sends a request to the spawner thread. The spawner does a raw
  `clone(flags=0)` (fork semantics, exit_signal 0: no SIGCHLD).
  The spawner thread is long-lived, so the child's `PR_SET_PDEATHSIG(SIGKILL)` is stable.
* Child setup, raw syscalls only:
  1. setsid, so ^C never reaches stubs.
  2. Unregister the inherited glibc rseq area. It must be unregistered with length 32:
     glibc 2.41 reports `__rseq_size`=20 but registered 32. Without this, the stub got random SIGSEGVs.
  3. Reset all signal dispositions and the mask; set RLIMIT_CORE=1 (no piped core dump; 0 is ignored for pipes) and NO_NEW_PRIVS.
  4. Keep exactly fd 3 (physmem) and fd 4 (completion pipe, write end).
  5. Map the stub window, install the SIGSEGV handler, and jump to the stub blob.
* The stub blob (`x86_64/stub.S`) is position independent. It uses no stack and no writable
  memory except the result page. First it runs `munmap(0, STUB_BASE)` and
  `munmap(STUB_END, 0x7ffffffff000-STUB_END)`, which removes the copied host image, vdso, vvar and
  stacks. Then it installs the mm seccomp filter and loops on the mailbox.
* The resulting stub address space, quoted from `/proc/<stub>/maps` in the test (the Darwin
  mappings are the test's):
  ```
  7fffffe00000-7fffffe02000 r--s ... /memfd:physmem      <- Darwin commpage (kernel's as_map)
  7fffffe02000-7fffffe04000 r-xs ... /memfd:um-skas-stub  code + BPF programs (sealed memfd)
  7fffffe04000-7fffffe05000 r--s ... /memfd:um-skas-mbox  requests (stub: read-only)
  7fffffe05000-7fffffe06000 rw-s ... /memfd:um-skas-mbox  results
  7fffffe06000-7ffffff06000 rw-p                          64 x 16 KiB signal scratch slots
  ffffffffff600000-ffffffffff601000 --xp [vsyscall]       cannot be unmapped (see below)
  ```

### Address-space operations (`as_map/unmap/protect/batch`)
* The host validates every op: page-aligned, inside `[0, 0x7fffffe02000)`, pa inside physmem, prot ⊆ RWX.
  It encodes each op as a raw syscall `{nr, a0..a5}`: `mmap(va, size, prot, MAP_SHARED|MAP_FIXED, 3, pa-phys_base)`,
  `munmap`, or `mprotect`. UM_PROT_* bits equal Linux PROT_* bits.
* **Mailbox (default).** The calling vCPU thread writes up to 72 ops into the request page. That
  page is read-only in the stub, so Darwin threads cannot forge requests. The caller bumps `seq`,
  issues a futex wake, and does a blocking `read()` on the completion pipe. The stub mm thread
  executes the ops in order, writes results, and writes 1 byte to the pipe. An op error does
  not stop the batch: every op is attempted, so a later unmap is never dropped.
  Darwin code cannot issue syscalls, so it can never fake a completion. It can only scribble
  over the result values, which hurts only its own task. A stub death gives EOF, which maps to -ESRCH.
* **ptrace injection (`UM_SKAS_MM_PTRACE`, for comparison).** A per-AS tracer thread seizes the
  mm thread and, for each op, does `SETREGS`(rip = `syscall; int3` gadget) + `CONT` + wait
  (SIGTRAP) + `GETREGS`. Measured about 2x slower per single op and about 5x slower per batched op
  (see STATUS.md).

* **Batch semantics.** Ops run in the given order. Invalid ops (bad alignment or range) are
  skipped, every valid op is executed even after an earlier error, and the first error is returned.
  Batches on one AS are serialized under the AS lock, and each batch is complete when the call
  returns. The host logs the first 20 failures as `skas: as_batch on pid N: ... first error E`.
  ENOMEM usually means the stub hit `vm.max_map_count` (65530): per-page physmem mappings with
  unrelated pa do not merge, and a munmap/mprotect that splits a VMA then fails.
* **Handles.** `um_as_t` / `um_uthread_t` are `generation << 32 | slot + 1` in two handle tables
  (65535 live objects each), not pointers. malloc soon hands a freed object's memory to the next one,
  so with pointer handles a caller that kept a destroyed handle would act on the new address space or
  thread. A stale handle never matches a live object: the call returns EINVAL and the first 20 are
  logged as `skas: <call> on a stale or unknown handle` (`um_skas_info.stale_handles`). Kicks on stale
  handles are silently ignored.
* **One run at a time.** A second `uthread_run` on a uthread whose previous run has not returned
  is refused with EBUSY and logged (`busy_runs`). Two such runs would share the tracer's regs/event
  pointers, and one caller would get the other's registers.
* **Stub kill.** Stubs are killed through their pidfd (`pidfd_send_signal`). Zygote children are
  reaped at once, so a plain `kill(pid)` could hit a reused pid (for example the next pool stub).

### Check mode (debug): shadow of all `as_*` ops vs `/proc/<pid>/maps`
`XNU_UM_SKAS_CHECK=<bits>` or `--skas check=<bits>` (also `um_skas_config.check`) keeps a per-AS
shadow interval map of every map/unmap/protect the kernel asked for, and compares it with the
stub's `/proc/<pid>/maps` below the stub window. Physmem mappings are matched by dev/ino and offset.
* bit 1: compare on every fault event; bit 2: on every event (doubles syscall cost);
  bit 4: after every batch. Any mode also checks a fresh AS right after `as_create`.
* With any bit set, every SYSCALL event checks that its instruction address is mapped executable in
  the shadow, and every data fault and EXCEPTION checks rip. For SYSCALL and EXCEPTION events,
  `rsp-8` must be mapped in the shadow; if not, it prints `skas check: ... rsp ... on a page the kernel has
  not mapped` and compares the whole map. If the host has the page, that is a stale mapping; if not, the
  registers are suspect (`check_rsp_unmapped`).
* A mismatch prints `skas check: MISMATCH pid P (why, tid T, addr A): host has N runs, kernel asked
  for M`, then the `host only` / `kernel only` / `differ` runs (20 reports per AS at most). More than
  60000 VMAs in a stub prints a `close to vm.max_map_count` warning.
* Counters go to `um_skas_get_info` (`check_runs`, `check_mismatches`, `check_exec_bad`).
* `XNU_UM_SKAS_FAULTINJ=<n>` (test of the tests) drops every n-th unmap op while the shadow still
  records it. `tests/skas/stress_test ... expect-detect` uses it to prove the checks fire.

### Threads (`uthread_*`)
* `uthread_create` starts a host **tracer thread** for the new uthread. Linux accepts ptrace
  requests only from the tracing thread, and XNU threads migrate between vCPUs, so each
  uthread gets its own tracer. The tracer:
  1. Sends a `clone(CLONE_VM|CLONE_THREAD|…)` op through the mailbox.
  2. Gets the child tid. The child runs `seccomp(SET_MODE_FILTER, darwin_filter)`, bumps the
     `MR_PARKED` counter in the result page + FUTEX_WAKE (the `ready` gadget), and then parks
     in `futex_wait` on a constant 0.
  3. Calls `PTRACE_SEIZE(EXITKILL|TRACESYSGOOD)`, futex-waits for `MR_PARKED` to change (1 ms
     timeout; the counter is only a hint), then `PTRACE_INTERRUPT`s until `rip` is inside
     [ready, park end]. That guarantees the filter is installed. (Was: usleep(50) polling.)
  PTRACE_O_TRACECLONE is *not* used: auto-attach would make the wrong thread the tracer.
* `uthread_run` (vCPU thread) passes the request to the tracer through two futex counters (optional
  spin first). The tracer:
  1. `SETREGS` with the full GPRs, `orig_rax = -1` (so no syscall restart can rewrite rip/rax),
     and `gs_base` = Darwin TSD.
  2. `SETREGSET NT_X86_XSTATE`, but only if the XSAVE image changed since the last read.
  3. `PTRACE_SYSEMU`, then `waitpid`.
  4. `GETREGS` + `GETREGSET` xstate.
  The cs/ss/ds/es/fs/gs selectors are always Linux's; `um_uregs.cs/fs/gs` are reported but ignored on input.
* Stop decoding:
  * SYSEMU stop (`SIGTRAP|0x80`): rax reads -ENOSYS, and the Darwin number is `orig_rax`.
    `rcx == rip` identifies `syscall`; otherwise the engine peeks the bytes at rip-2.
    * `0f 05` → `SYSCALL imm16=0`.
    * `cd 80` → `SYSCALL imm16=0x80`. Linux's ia32 gate truncates `orig_rax` to 32 bits
      (measured: `0x1234567800000014` → `0x14`).
    * Anything else (sysenter) → EXCEPTION SIGILL.
    * `ev.addr` is the address of the instruction; rip is after it.
  * `int $0x81/0x82` → #GP → SIGSEGV `SI_KERNEL` → EXCEPTION (addr = rip = the instruction).
  * SIGSEGV with MAPERR/ACCERR/PKUERR → FAULT (below). SIGILL/SIGFPE/SIGBUS/SIGTRAP/SIGSYS → EXCEPTION
    (addr = rip, `esr` = si_addr).
  * SIGURG from the host (`SI_TKILL`, `si_pid` == host) → INTERRUPT. Any other signal is suppressed → INTERRUPT.
  * Exit or kill → DEAD. A tracee disappearing unexpectedly kills the whole task.
* Faults, `UM_SKAS_FAULT_PRECISE` (default, matches the hostops contract):
  1. The tracer saves the regs and XSAVE state, points rsp at a free 16 KiB scratch slot in
     the stub window, and resumes with SIGSEGV.
  2. The kernel builds the sigframe there and enters the stub handler, whose first instruction
     is a `syscall`. That is a SYSEMU stop, so it is never executed.
  3. The tracer reads `uc_mcontext.gregs[REG_ERR, REG_TRAPNO, REG_CR2]` with `process_vm_readv`.
  4. It reports `esr = (trapno << 32) | err`, `access` = I→X / W→W / else R, `not_present = !(err & P)`,
     and `addr = cr2`.
  The handler runs with SA_NODEFER and an empty mask, so the signal mask never changes. The FPU state
  is restored on the next run, because signal delivery resets it.
* Faults, `UM_SKAS_FAULT_HEURISTIC`: no extra stop. `not_present` comes from MAPERR. Access is
  X if `addr - rip < 16`; W if ACCERR and the page reads fine via `process_vm_readv`; else R. As a
  result, every first-touch write is reported as R (measured: 2000/2000), which costs XNU a
  second fault whenever it maps read-only first.
* Kicks: `uthread_kick`/`um_skas_kick_cpu` set a flag, then `tgkill(stub, tid, SIGURG)` if the
  thread is running. A Dekker-style flag check in run and in the tracer means no kick is lost. A
  kick that arrives while nothing runs makes the next `uthread_run` return INTERRUPT. Spurious
  INTERRUPTs are possible and harmless.
* `uthread_destroy`: marks the handle dead, detaches the tracer thread and returns. The tracer then
  sets rip = stub exit gadget, `PTRACE_CONT` (the Darwin filter allows `exit` only at that IP), reaps,
  frees itself and drops its AS reference.
* `as_destroy`: `SIGKILL` the stub and return; the final teardown (wait for exit via pidfd or waitpid,
  close fds, free) runs on the reaper thread once the last reference is gone. Leftover uthreads return
  DEAD and can still be destroyed.
* FP contract: after every event the returned XSAVE image is what is live in the stub thread, so a
  following `xsave_size = 0` ("keep") resumes exactly that state. Two bugs broke this (fixed, see
  STATUS.md): the precise-fault handler resets the FPU and "keep" did not restore it; and a pending kick
  made `uthread_run` return INTERRUPT before the input image was applied. Pending kicks are now consumed
  by the tracer after regs + FP are applied; a SIGURG whose kick was already consumed is dropped.

### Ring mode (P-S7): `uthread_run` without ptrace (`--skas run=ring`, `XNU_UM_SKAS_RUN=ring`)
Status: implemented, host-verified (engine tests and macOS boots, see STATUS.md); default is still ptrace.
Measured on this host (EC2 VM, Xeon 8275CL), the ptrace path costs 25-31 us per null syscall. About 20 us
of that is four cross-thread wakeups (vCPU to tracer, tracer to tracee, tracee to tracer, tracer to vCPU),
at about 5 us each here, plus ptrace stop handling and GETREGS/GETREGSET/SETREGS. Ring mode has no tracer
thread and no ptrace stop on the run path:
* Each ring uthread owns a slot (8 KiB) of the AS mailbox memfd. The memfd is mapped RW at
  `STUB_RING_OFF` in the stub and in the host. The slot is a header (`RS_*` in stub_layout.h) plus
  the thread's **sigaltstack**.
* The ring threads' own Darwin filter (`STUB_DWR_*`) TRAPs every syscall except the handler's futex
  calls and its rt_sigreturn. Seccomp then delivers SIGSYS with rax rolled back to the number.
  Faults, exceptions and the kick arrive as signals too. All of them run `um_skas_stub_sig` on the
  altstack, so the sigframe the kernel builds is inside the slot. It holds the GPRs, the XSAVE image,
  siginfo, and the `#PF` error code and cr2, so precise fault classification comes for free.
* The handler then:
  1. stores fs/gs base (`rdfsbase`/`rdgsbase`; ring mode needs user FSGSBASE);
  2. bumps `RS_EV`, and does FUTEX_WAKE only if the host sleeps;
  3. spins `RS_SPIN` pause iterations on `RS_RUN`, then FUTEX_WAITs;
  4. loads the bases and returns through rt_sigreturn.
* The vCPU thread does all of the host side itself. `uthread_run` writes the registers into the frame
  in place. It skips the XSAVE area when the image is unchanged and forces `uc_sigmask = 0`, the
  altstack and the selectors. Then it bumps `RS_RUN` and waits for `RS_EV` (`spin` ns, then a futex
  with a 20 ms timeout) and reads the frame. Each field is read once and checked. Offsets must lie
  inside the slot, with fx_sw magic and size. A bad frame kills the task (`ring_broken`). An XSAVE
  image XRSTOR would reject gives EINVAL, as PTRACE_SETREGSET does.
* Classification is the same as with ptrace:
  * SIGSYS(SYS_SECCOMP) with `si_call_addr == rip` → SYSCALL. A non-x86_64 `si_arch` means int $0x80:
    the 2 bytes are read to set imm16, and sysenter becomes EXCEPTION SIGILL.
  * Other SIGSYS, for example from the vsyscall page, → EXCEPTION.
  * Faults and kicks decode as in ptrace mode, and a stale kick is dropped.
* Thread lifecycle:
  * Creation: a `clone(…|CLONE_CHILD_SETTID|CLONE_CHILD_CLEARTID, ctid = &slot[RS_TID])` mailbox op.
    The child sets its altstack and installs the ring filter, then runs `ud2`. That boot event is
    checked: SIGILL at `um_skas_stub_ring_boot`.
  * Destroy: the thread is not ended. It stays parked in its handler, and the task's next
    `uthread_create` reuses it (no clone; its FP image is reset to a fresh thread's). With N:M (opt-in, see
    below) a uthread owns no thread; the first uthread of a task makes one at create time, the rest at a run that
    finds every stub thread of the task busy.
  * The stub's mm thread keeps the kick signal blocked, so new threads inherit that mask. A ring
    thread's first resume clears it. Traced fallback threads have it cleared by their tracer, which
    also clears the mask that the ring sigaction leaves after a precise-fault injection.
  * A task with more than `RING_NSLOTS` (124) live threads gets traced threads for the rest. Both
    kinds coexist in one stub: ptrace intercepts a traced thread's signals before any handler runs.
* Death and abuse:
  * `as_destroy` wakes the vCPUs waiting on the task's slots. A stub that dies otherwise is seen by
    the 20 ms timed wait (pidfd).
  * A ring thread could block the kick, or move its altstack, with a forged rt_sigreturn. A thread
    that leaves a kick unanswered for 5 s gets its task killed, so a task cannot hold a vCPU. While it
    waits, the host re-sends the kick every 20 ms.
* Spin: `spin=` (host) and `sspin=` (stub) are in ns. The stub value is calibrated to pause
  iterations at install. Spinning on both sides is what removes the wakeups. See STATUS.md for
  boot numbers per setting.

### Ring waits: where the transport time goes, NAP hint, COLOC (opt-in)
* **Measured** with `tests/skas/sys_bench` (host-verified, timing lane). Its blob is `syscall; jmp`, and the host
  busy-waits `work=` ns per event to stand in for XNU:
  * XNU work shorter than the stub spin: about 2.1 us of transport per syscall.
  * Longer: +5 to 8 us. The stub gave up spinning and sleeps in FUTEX_WAIT, and its wakeup is an IPI to a CPU idling
    in HLT (the host has no cpuidle driver, `intel_idle.max_cstate=0`).
  * No spin, threads on different CPUs: 13.5-16.5 us. No spin, stub on the vCPU thread's CPU: a flat 5.3-6.6 us
    with about 3.6 us of stub CPU. Spin and co-location together are bad (15 us): the spinning stub and the vCPU
    take turns on one CPU.
* **NAP hint** (`XNU_UM_SKAS_NAP=<ns>`, default 15000, 0 = off, at most 100 ms). The host keeps a moving average of how long
  a stub thread waits after it hands an event of each class to XNU, until the next resume of that thread: the Darwin syscall (class and number) or fault / exception / interrupt.
  Each sample is capped at 2 x NAP so one outlier cannot flip the class, with weight 1/8. When the class average is
  above NAP, the host sets `RS_NAP` in the slot after reading the event. The stub's spin loop checks it and
  FUTEX_WAITs at once, so it does not burn its spin on a syscall that will take long anyway. The host zeroes it at
  every resume. A forged value only makes the task's own thread sleep early.
* **WSPIN** (`XNU_UM_SKAS_WSPIN=<ns>`, default 0, at most 1 ms): the vCPU spins this much longer after it had to
  wake a sleeping stub thread. Mixed results; it hurts when the stub shares the vCPU's CPU.
* **COLOC** (`XNU_UM_SKAS_COLOC=1`, off by default): every resume moves the stub thread onto the CPU its vCPU
  thread runs on (`sched_setaffinity` only when that changed), and host/runtime pins vCPU n to the n-th CPU of the
  process's affinity set. Use it with `spin=0,sspin=0`. `XNU_UM_PIN_VCPUS=1` pins the vCPUs alone.
* The profile (`XNU_UM_SKAS_STATS=2`) prints the ring counters (resumes, stub wakeups, host sleeps, NAP hints) and
  the 12 busiest answer-time classes.

### N:M ring uthreads (ring mode, opt-in `XNU_UM_SKAS_NM=1`)
* A Linux thread costs about 35 KiB of host kernel memory whether it runs or not (kernel stack, task struct,
  seccomp; kobj_bench). Most Darwin threads wait in XNU. With N:M a ring uthread owns no stub thread. Each
  `uthread_run` leases one of its task's stub threads (slots), so a task has as many as it ever ran at once
  (about one per vCPU), not one per Darwin thread.
* This works because between events a stub thread holds only the frame of its last event, and the caller keeps
  the registers: `ring_apply` writes all of them into the frame. The FP image is the exception. XNU passes it only
  when it changed it (`xsave_size` 0 = keep), so the frame is where it lives. Taking over another uthread's
  idle slot first copies the owner's image to its `fpsave`. The owner gets it back on the next slot it runs on.
* Lease: a CAS on its own slot (the usual case: its FP image is still in the frame). Otherwise, under the task
  lock, in this order:
  1. a slot without an owner;
  2. the slot idle longest, if it has been idle at least `XNU_UM_SKAS_NM_STEAL_US` (default 1000 us), saving the
     owner's image;
  3. a new stub thread (clone);
  4. only when the task has no slot left, the slot idle longest.
  A slot is marked busy from its allocation until the new thread's boot event, so no other uthread leases it early.
* Why step 2 has a threshold (12-24): taking the first idle slot also took slots whose owner was only in a short
  syscall. The owner then took another slot on its next run, a ping-pong with an FP copy and a stub wakeup each
  time. `XNU_UM_SKAS_NM_STEAL_US=0` restores the old "any idle slot" policy, which `make check` still runs for
  takeover coverage.
  * The cost: uthreads that are never idle that long keep a stub thread each. With the default, nm_test uses
    16 + 2 stub threads, not 3.
  * Whether the threshold fixes the slower cold app launches seen with N:M (host/BOOTLOG.md B34) is planned to be
    decided by a lane A/B (n=3 per arm, with a thread and kernel-memory census). N:M stays opt-in until then.
* `uthread_destroy` leaves the stub thread with the task, unowned. Kicks: `uthread_kick` signals a uthread only
  while it is in `uthread_run`, which is also when it holds its slot.
* Tests: `tests/skas/nm_test` runs 16 or 40 uthreads of one task, each with its own canaries in ymm0-13 (both
  lanes), MXCSR and r12, on 3 vCPU threads in random order. It also destroys and recreates uthreads and kicks at
  random. Results (host-verified; first table not on the timing lane, B34 has lane runs):

  | nm_test | stub threads | takeovers | per run |
  |---|---|---|---|
  | 16 uthreads, 1:1 | 18 | 122 | 22.6 us |
  | 16 uthreads, N:M | 3 | 239,968 | 6.6 us |
  | 40 uthreads, 1:1 | 42 | 144 | 20.8 us |
  | 40 uthreads, N:M | 3 | 275,732 | 6.8 us |

  All canary checks passed. N:M is faster here because three warm stub threads take every run. In 1:1 mode each
  run mostly wakes a thread that has gone to sleep. A fault-injected build that skips the FP restore fails
  (130,090 bad in-guest checks). These numbers are from the "any idle slot" policy (now `XNU_UM_SKAS_NM_STEAL_US=0`).
  `make check` runs nm_test with both policies, and runs skas_test, iso_test, stress_test and pt_test with N:M off and
  on.

### mm thread spin (opt-in `XNU_UM_SKAS_MMSPIN_NS=N`, at most 1000000)
* The host writes MB_SPIN, the pause iterations for N ns measured at startup, into each request. The request page
  is read-only to the stub. After a batch, the mm thread spins on MB_SEQ that long before its FUTEX_WAIT. The next
  batch of a faulting task often comes within microseconds, and then the futex wake latency is gone.
* The spin is adaptive. After MM_MISS_MAX (4) spins in a row ran out, the mm thread blocks without spinning. It
  spins again once a sleep ends within two spin lengths (it measures with rdtsc). The state (MR_MMISS, MR_MSPC,
  MR_MT) is in the task-writable result page. A forged value only changes how this task's own mm thread waits, and
  each spin stays bounded by the host's MB_SPIN.
* Measured (host/BOOTLOG.md B31): fault_bench with queueing went from 24.5-26.6 to 18.0-20.9 us per fault (20 us
  spin). Whole boot, 2 boots per arm (off -> 20 us): pass2 11.75/10.81 -> 7.86/7.75 us, fork 5295/5164 -> 4230/4510
  us, spawn 20241/20618 -> 19084/18176 us per op. Host CPU per boot (text KC boot + 120 s at the shell, cgroup
  usage) went from 81-103 to 112-113 CPU-s. The least busy minute was 2.9-6.9 vs 7.0 CPU-s. So it stays opt-in,
  because the busy-time CPU is not free on a host shared by many VMs.

### Contended as_batch spin (P-PERF17, mailbox mode, on by default; `XNU_UM_SKAS_CSPIN_NS=N`, 0 = off, at most 100000)
* `as_batch` holds `as->lock` across the whole mailbox round trip, so the vCPUs that fault one task at once queue
  behind each other's trips. The trip was 21-24 us, of which the stub's own work (mmap) was only about 4 us. The rest
  is the handoff: the futex wake of the mm thread and the completion pipe read. mmap_lock was not the cost.
* A caller that had to wait for `as->lock` counts itself in `lkw` and, once it has the lock, sets `hot` = 32
  (CSPIN_HOT). A batch posted while `lkw` > 0 or `hot` > 0 (which then counts down) gets two bounded spins of N ns
  (default 20000):
  * The host sets MB_SPIN in the request, so the stub's mm thread spins for the next batch (the adaptive spin above).
  * The caller spins on the advisory MR_DONE, then polls the pipe a few times without sleeping. MR_DONE is
    task-writable, so it only ends the spin. Completion is still the pipe byte.
* Tasks that are never contended (most, and every single-thread task) never spin, so the idle-host CPU cost of the
  opt-in spin does not apply. `XNU_UM_SKAS_MBSPIN_NS=N` makes the caller spin unconditional (for tests).
* Measured with `tests/skas/mt_fault_bench` (K threads of one task each fault their own 1024 pages, ring mode, the
  general slots, 5 interleaved runs, medians, host/BOOTLOG.md B35). Arms: CSPIN=0, the default, and the unconditional
  MMSPIN+MBSPIN 20 us.

  | K | as_batch (us) | lock wait (us) | trip (us) | faults/s |
  |---|---|---|---|---|
  | 2 | 27.2 / 11.8 / 10.9 | 5.7 / 2.9 / 2.9 | 21.0 / 8.7 / 7.8 | 32.4k / 45.0k / 49.4k |
  | 4 | 84.8 / 17.6 / 18.6 | 60.6 / 10.2 / 11.0 | 23.5 / 7.3 / 7.0 | 32.4k / 65.2k / 70.7k |

  K=1 (batches queued for the resume, no contention) is unchanged.
* `mt_fault_bench [ring] [spin=] [sspin=] [pages=] [threads=K] [shared|tasks]`: `tasks` gives each thread its own
  task, which gives the no-lock bound (as_map 0.6-0.9 us). With `XNU_UM_SKAS_STATS`, the profile's as_batch section
  splits a batch into the wait for `as->lock`, the time under it, the mailbox trip, and the stub's own time (TSC
  stamps MR_T0/T1 when MR_PROF is set). It also gives each syscall's cycles by class (MR_OPC) and counts those over
  20 us, which are waits for the stub's mmap_lock.

### Adaptive vCPU spin (P-PERF18, ring mode, opt-in `XNU_UM_SKAS_ASPIN=1` until the CPUS=2/4 boots)
* After a resume, the vCPU thread spins `spin=` ns (run-macos: 5000) for the uthread's next event, then sleeps. perf
  measured 22-24% of vCPU-thread time in that spin at CPUS=2 while other guest work was runnable. A spin that runs
  out keeps a host CPU from the stub thread running the user code and from the other vCPUs' guest code.
* Each uthread keeps a moving average (1/8 weight, samples capped at 4x the spin) of resume-to-event time. Once it is
  above twice the spin, the vCPU sleeps at once. A resume that wakes a sleeping stub thread keeps its spin and is not
  sampled, since that wait is the stub's wakeup.
* The profile prints `ring vCPU spin: N spins, S s spun (mean), M ran out, K skipped`.
* tests/skas/sys_bench `user=<iters>` runs a pause loop before each syscall. Host-verified, general slots, ASPIN 0 -> 1:
  * user=500 (about 16 us user run): vCPU CPU 10.55 -> 7.59 us per call, call 20.05 -> 21.54 us.
  * user=0 and 100: unchanged within noise (3.81 -> 3.03 and 4.84 -> 4.71 us per call).

### Queued as ops (P-PERF3, ring + mailbox mode, on by default; `XNU_UM_SKAS_DEFER=0` turns it off)
* Default since the whole-boot A/B in host/BOOTLOG.md B30 (pass2 15.4 -> 11.5 us, fork 8.0 -> 5.5 ms,
  spawn 29.4 -> 22.8 ms per op). `make -C tests/skas check` runs the ring tests both ways.
* Without it, a user page fault costs two host round trips: the fault event, then `as_batch` to the
  stub's mm thread (futex wake, mmap, completion pipe byte back to the vCPU).
* With it, `as_batch` on a task whose only uthread is stopped (in the kernel) only encodes the ops
  into a per-AS queue (`dq`, up to `MB_MAXOPS`, coalesced). Nothing runs in the stub that could
  see a mapping until that uthread is resumed, so the order the kernel sees is kept.
* The next resume of a uthread of the task posts the queue to the mm thread (`MB_CHAIN` = its slot)
  and resumes the ring thread at the same time, with `RS_CMD` = the batch's mailbox seq. After the
  ops the mm thread stores the seq in the slot's `RS_MMD` (and wakes it if `RS_MSLEEP`). The ring
  handler waits for that (spin, then 1 ms futex waits on its own slot from one more allowed
  instruction, about 5 s at most), then returns to the task. The vCPU waits once, for the next
  event. (A first version waited with a bounded spin only: under load the spin ran out and the task
  faulted again, which stress_test reports as faults on kernel-mapped pages.)
* Any other use of the mailbox (another `as_batch` while the thread runs, uthread_create's clone,
  DAX opens, a traced run) first applies the queue. The completion byte of a batch sent with a
  resume is read before the next mailbox use; a stub-side error kills the task, as before.
* A task that has, or had, a second uthread is not queued (`sole` is cleared), nor in check mode.
* Security: `RS_CMD`, `RS_MMD` and `RS_MSLEEP` are task-writable. A forged value only makes the
  thread wait (at most about 5 s; then the kick watchdog may kill the task) or return early and
  fault again. Darwin code gains one more futex WAIT gadget on its own ring, like the existing one;
  the mm thread still applies every op.
* Counters: `um_skas_info.defer_ops/defer_chains/defer_flushes`; the stats dump prints "queued as ops".
* `tests/skas/fault_bench` measures the fault path of the engine alone (STATUS.md).

### Page-table trim (P-PT1, on by default: `XNU_UM_SKAS_PTTRIM=<idle seconds>` [10], 0 = off; mailbox mode, not with check mode)
* Why: a stub's host page tables are mostly for the shared region's file mappings (DAX text, slide window, LINKEDIT:
  about 96% of the PTE pages of a measured text boot, host/BOOTLOG.md B32). They are the same in every task, but
  Linux 6.12 cannot share or reclaim them: no read-only file THP here (`CONFIG_READ_ONLY_THP_FOR_FS` off,
  `FilePmdMapped` stays 0), no shmem THP, no hugetlb pages, and MADV_DONTNEED keeps the page-table page (freed only
  from 6.14). A page-table page goes only when no VMA is left in its 2 MiB.
* What: the engine keeps the shadow of every as op (the check-mode one, adjacent runs merged, so about as long as the
  stub's VMA list). A trim thread wakes every idle/2 (10 ms to 2 s). A task that has been idle that long (no uthread
  ran) and has run or got new mappings since its last trim is trimmed: under `as->lock`, while no uthread of it is in
  user mode, one mailbox batch munmaps every run it can restore and then mmaps them all again from the shadow (RAM,
  DAX file, slide window; same prot, MAP_SHARED|MAP_FIXED). The VMAs are as before, the page tables are gone, and the
  task's next touches refill only what it uses, by ordinary host minor faults: no event reaches the kernel, whose view
  of the task does not change. Kept: GPU-window runs, and DAX runs whose file has no stub fd while the stub's fd
  table is full (an open would evict an fd that the batch may still name).
* Under memory pressure (our cgroup's `memory.current` above 90% of `memory.max`), a task idle for one pass is trimmed.
* Gating: `run_enter`/`run_leave` count uthreads in user mode (`as->run_n`); a trim sets `as->trimming` and backs off
  (-EBUSY) if the count is not 0, a resume that sees `trimming` waits for `as->lock`. All seq_cst (Dekker).
* Cost: shadow upkeep about 0.15 us per as_map (fault_bench 27.6-29.7 us per fault either way). A trim of a task is
  one batch of 2 ops per run, a few ms for large tasks, on the trim thread.
* `um_skas_pt_trim(as)` trims one task now (tests). Counters `um_skas_info.pt_*`; the stats dump prints
  "page-table trim". Tests: `tests/skas/pt_test` (VmPTE drop, same maps, data, resume without an event, a kernel
  unmap kept, 20000 runs against parallel trims), and `make check` runs the stress tests with 10 ms trims.

### VMA eviction (P-PT2, `XNU_UM_SKAS_PTEVICT=<idle seconds>` [60], 0 = off; needs the page-table trim)
* Why: in a logged-in 2G GUI session the host kernel's unreclaimable slab is about 190 MiB, and most of it is VMAs:
  566k VMAs in 411 stubs (guest RAM pages scattered in the memfd do not merge), about 230 bytes each on 6.12
  (`tests/skas/kobj_bench`: VMA, maple-tree share, VMA lock). Most tasks are idle at any time.
* What: a task idle that long is evicted. The trim pass runs, but only its munmaps (the same runs a trim would
  remap; GPU runs and DAX runs without a free stub fd stay mapped). The shadow is then the only record of those runs.
  Before anything else touches the stub's mappings they are mapped again in one mailbox batch: `run_enter` does it
  before a uthread resumes (under `as->lock`, after the Dekker check), `skas_as_batch` before a kernel op. So while a
  task is evicted no op reaches its stub: its shadow and its DAX fd table do not change, and the restore maps exactly
  what the eviction unmapped. Page tables refill by host minor faults as after a trim. A failed restore kills the
  task (its kernel view says the pages are mapped). Under memory pressure (as for the trim) a task idle for the trim
  time is evicted.
* Host-verified (host/BOOTLOG.md B33, logged-in 2G session at BEGIN+600 s): VMAs 578k -> 134k, slab_unreclaimable
  189 -> 86 MiB, same host CPU. The guest's pageout keeps unmapping pages of idle tasks (824k such ops in 7 min).
  So unmaps, protects and RAM maps on a task whose eviction kept nothing only change the shadow, and the next restore
  maps the shadow as it is then.
* Cost: a restore is one batch of about one mmap per shadow run (mean 5.7-6.0 ms, max 15.8 ms measured), on the
  resuming vCPU thread (counters
  `pt_restores`, `pt_restore_ns`, `pt_restore_max_ns`, `pt_sh_only_ops`; the stats dump prints "VMA eviction").
* `um_skas_pt_evict(as)` evicts one task now, `um_skas_pt_evicted(as)` tells. Tests: `tests/skas/pt_test` (the GPU
  run stays, a resume restores the same maps first, a kernel unmap/protect restores and then applies, shadow-only ops
  on a task without kept runs, 20000 runs against parallel evictions).

### Window write tracking (P-G7, x86_64): `um_phys_track` / `um_phys_dirty_pages`
* The display registers its VRAM window once with `um_phys_track(pa, len)`. Each frame it asks
  `um_phys_dirty_pages` which bytes of the window tasks wrote since the last call. WindowServer draws into its own
  mapping of VRAM, so the kernel never sees those writes.
* `as_batch` records which VA runs of each task map the window (at most 64 runs per task; more gives -E2BIG).
* The tracker is the caller, the display's vsync thread:
  * Once per task, it has the stub call `userfaultfd(O_CLOEXEC|O_NONBLOCK|UFFD_USER_MODE_ONLY)` as one mm op. It
    takes the fd with pidfd_getfd and closes the stub's copy.
  * Every ioctl runs in the host: UFFDIO_API (WP_ASYNC), UFFDIO_REGISTER(MODE_WP), UFFDIO_WRITEPROTECT and
    PAGEMAP_SCAN on `/proc/<stub>/pagemap` with WP_MATCHING and CHECK_WPASYNC.
  * A write to a protected page costs the writer one minor fault per page per frame. There is no message and no stop.
  * A run whose VMA was replaced fails the scan, so it is armed again and reported whole. Before arming, the task's
    queued P-PERF3 ops are applied, so an arm never lands on a VMA they are about to replace.
* The fd number comes back through the task-writable result page, so it is checked like a DAX open result:
  * Before the host takes it, it must be a userfaultfd of the stub. Afterwards the stub must hold none.
  * An error result while the stub holds a userfaultfd counts as forged.
  * A forged result kills the task (`stub_op_kills`).
  * Any other failure makes only that task "not exact" (-EOPNOTSUPP) while it maps the window, and the display
    scans. Tracking is never turned off globally.
* Writes by the host process itself (the video console) are not seen; the display keeps a slow hash pass for those.
* Tests:
  * `tests/skas/track_test` runs in both mm-op paths and both run modes. It checks the exact pages, the re-arm
    after a remap, that no userfaultfd is left in the stub, and that a task's own userfaultfd never executes, whether
    called directly or by jumping to the mm syscall instruction.
  * iso_test [uffd] has tasks forge the result page with 3, 0, -1 and -14.

### What Darwin code can and cannot reach
* Every `syscall`/`int $0x80` is a SYSEMU stop, so no Linux syscall runs. That includes jumping
  into the stub's own syscall gadgets, which the test checks.
* **vsyscall page** (0xffffffffff600000) cannot be unmapped. Linux *emulates* calls to it in the
  page-fault path, which **bypasses ptrace/SYSEMU** (probe D: Linux executed `time()` for the
  tracee). Seccomp still runs there. The inherited mm filter TRAPs any syscall whose IP is outside
  the stub code, so the call becomes SIGSYS → EXCEPTION, and nothing executes. This is the reason
  the seccomp filters are mandatory, not optional defense in depth.
* Filters:
  * The mm filter allows only write/mmap/mprotect/munmap/clone/exit/exit_group/futex/seccomp/restart_syscall,
    openat/close (P-S4 DAX fds), rt_sigreturn/sigaltstack (ring threads), and only from the stub code page.
    It also allows userfaultfd (P-G7), but only from the two mm-op syscall instructions (the mailbox syscall and the
    ptrace-mode injection gadget) and only with flags exactly `O_CLOEXEC|O_NONBLOCK|UFFD_USER_MODE_ONLY`. Any other
    form fails with EPERM.
  * The Darwin filter, stacked on top, allows only futex at the park and ready IPs and exit at the exit-gadget IP.
  * The zygote runs without a filter (no Darwin code ever runs in it); each stub installs the mm filter itself.
  * Both return TRAP, not KILL, for disallowed calls, because stacked filters take the strictest action.
* Writable memory that Darwin threads can reach in the stub window: the result page, the scratch
  slots and (ring mode) the ring slots. Completion is authenticated (the done pipe, which only the
  mm thread can write), but **every value in the result page is untrusted** (fixed in the isolation
  review, 2026-12-22):
  * A clone result (new thread's tid) is accepted only if `tgkill(stub pid, tid, 0)` says it is a
    thread of this stub. For ptrace it is checked before and again after PTRACE_SEIZE. Before this
    fix a forged tid could make the tracer seize a thread of *another* task's stub.
  * A DAX open result (stub fd number) is accepted only if `/proc/<stub>/fd/<n>` is the same
    dev/inode as the host fd. Before this fix a forged fd 3 (the RAM memfd) would have mapped
    guest-physical memory into the task.
  * A stub-side op error never reaches the kernel, which panics on any as_batch error. A dead stub
    (-ESRCH) needs no ops, so 0 is returned. Any other stub-reported failure, forged or real (e.g.
    the stub's own VMA limit), kills just that task (`stub_op_kills`). Only the host's own
    validation errors (EINVAL, EACCES) are returned.
* The mailbox memfd is sealed at its size (F_SEAL_SHRINK|GROW), so the host's mapping of it can
  never SIGBUS.
* Ring mode changes these points:
  * Syscalls are trapped by seccomp, not stopped by SYSEMU. The ring filter (`build_dwr_filter`) allows,
    from the exact instructions only:
    * futex with op exactly FUTEX_WAKE (wake insn) or FUTEX_WAIT (wait insn), with uaddr inside this
      stub's ring area, which is its own mailbox memfd;
    * restart_syscall (wait insn);
    * rt_sigreturn (sigreturn insn).
    A Darwin thread that jumps there can only cause a spurious wakeup or a wait on its own ring, or
    load registers, signal mask and altstack of its own choosing. It cannot exit the thread, requeue,
    use PI futexes, touch any other futex, or call anything else.
  * The sigframe XSAVE layout and a fresh thread's FP image come from a signal the host process
    takes itself at install (`ring_layout_init`), not from any stub frame. No task-written value
    feeds state that other tasks use.
  * The ring slots are writable by the task. They hold only that task's own register state, and the
    host validates and copies before use.
  * What abuse can do is bounded: a broken frame, a blocked kick or a moved altstack ends with the
    task killed (`ring_broken`). None of it reaches the host or another task.
