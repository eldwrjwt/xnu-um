# xnu-um host: loader + runtime

<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->

`xnu-um` is the Linux ELF program that loads a kernel Mach-O (XNU, or `tests/kernel-smoke`), links it,
and runs it as a user-mode kernel. The kernel talks to the host only through
`include/um/hostops.h` (`struct um_hostops`, `struct um_boot_info`). The primary target is x86_64
on an x86_64 Linux host. arm64/arm64e on an aarch64 host is secondary.

```
make                         # native x86_64 -> build/x86_64/{xnu-um,umld-inspect,test-loader}
make test                    # loader unit tests
make ARCH=aarch64 [test]     # static aarch64 cross build (tests run under qemu-aarch64 -cpu max)

xnu-um --kernel <macho> [--mem 2G] [--cpus 4] [--boot-args '...'] [--kext <macho>]...
       [--fs root=/path] [--phys-base 0x800000000] [--host-mem 64M] [--pac auto|raw|sign]
       [--run-init] [--allow-undefined] [-v] [--<module> key=value,...]...
umld-inspect [-v] [--load] [--sym NAME]... <macho>   # parse, decode fixups; --load also maps + applies
```

## Layout

| path | what |
|---|---|
| `main.c` | command line, PAC setup, kernel/kext loading, boot-args, vCPU 0 entry |
| `loader/` | Mach-O parser, fixups (pure: `fixups.c`), mapping/linking (`load.c`, `apply.c`), PAC (`pac.c`), `umld_inspect.c` |
| `runtime/` | non-SKAS hostops: console, clocks, vCPUs, soft IRQs, timers, kmem, physmem, errno, devices, crash dumps |
| `runtime/x86_64/`, `runtime/arm64/` | arch layer: IRQ trampoline (`irq.S`), context redirect, register dump |
| `runtime/runtime.h` | API for the other host modules (the kernel never sees it) |
| `tests/test_loader.c` | unit tests with crafted Mach-O inputs |

## Host modules: how to plug in

1. Put your code in your own directory (`host/skas/`, `host/backends/<name>/`, `host/display/`, `host/gpu/`).
2. Add a `module.mk` there. `host/Makefile` includes `skas/module.mk backends/*/module.mk
   display/module.mk gpu/module.mk`. It appends to three variables, with paths relative to `host/`:
   ```make
   MODULE_SRCS += backends/foo/foo.c backends/foo/foo_module.c
   MODULE_CFLAGS +=            # optional
   MODULE_LDLIBS += -lfoo      # optional
   ```
   Guard arch-specific modules with `ifeq ($(ARCH),x86_64)`.
3. Register an install function in any of your `.c` files:
   ```c
   #include "runtime/runtime.h"
   static void foo_install(struct um_hostops *ops) { ops->hfs_root = foo_root; /* ... */ }
   UM_HOST_MODULE(foo, 200, foo_install);
   ```
   `main()` collects all modules from the `um_modules` linker section, so there is no central list.
   It sorts them by priority (lowest first) and calls `install(ops)`. By then the runtime has filled
   every slot (real implementations, or `-ENOSYS` = -78 stubs for `as_*`, `uthread_*`, `hfs_*`), and
   physmem, vCPU state and options exist. The kernel is not loaded yet. Override only the slots you own.
   Current modules: `runtime` (0), `skas` (100), `hostfs` (200).
4. Options: unknown `--name value` / `--name=value` arguments are kept for modules. Read them with
   `um_opt_get(name, idx)`, `um_opt_count(name)`, and `um_opt_kv(value, key, buf, len)` for
   `key=value,...` strings. `--fs` is an alias of `--hostfs`.
5. Useful runtime API (`runtime/runtime.h`):
   - `um_physmem_fd()` (memfd, not CLOEXEC), `um_phys_to_host(pa)`, `um_phys_host_alloc()` (host-reserved RAM)
   - `um_irq_raise(cpu, line)`, `um_dev_register()` / `um_dev_irq()` (behind `dev_open` / `dev_notify` / `dev_close`)
   - `um_cpu_self()`, `um_cpu_tid()`, `um_cpu_set_kick_hook()`, `um_add_fault_hook()`
   - `um_errno_linux_to_darwin()` / `um_err()`, `um_boot_append_arg()`, `um_boot_set_device_tree()`, `um_log()`

## Process-wide rules other modules must respect

- Signals `SIGRTMIN+2` (IRQ kick) and `SIGRTMIN+3` (arm64 IRQ return) belong to the runtime. They are
  blocked in every non-vCPU thread created after `um_runtime_init()`. The handlers use
  `SA_ONSTACK|SA_RESTART`, so host syscalls in backends are restarted, but blocking calls
  made on a vCPU thread can still see `EINTR` (e.g. `futex`, `poll` with timeouts) and must retry.
  P-IRQ1: these are realtime signals, so every send queues one more instance. At most one IRQ kick is
  on its way per vCPU (a `kicked` flag, cleared by the handler before it reads `pending`), and the
  handler does not use `SA_NODEFER`. Before this, a vCPU thread the host did not schedule for a while
  got every queued kick at once, nested on its 128 KiB altstack, and the process died of a silent
  SIGSEGV (`tests/test_irq.c` reproduces that). A new realtime signal that others send must coalesce
  the same way.
- The runtime never calls `wait()`/`waitpid(-1)` and never touches `SIGCHLD` (SKAS requirement).
- Kick hook: `um_cpu_set_kick_hook(fn)`. `fn(cpu)` runs after every `um_irq_raise` (timer, `cpu_kick`,
  device IRQ), from the raising thread, possibly in signal context. It must be async-signal-safe.
  SKAS installs `um_skas_kick_cpu`, so a vCPU blocked in `uthread_run` returns `UM_UEV_INTERRUPT`.
- Fault hooks (`um_add_fault_hook`) run before the crash dump for SIGSEGV/SIGBUS/SIGILL/SIGTRAP/SIGFPE.
- Debugging aids:
  - The crash dump symbolizes pc, the fault address, the frame chain and, for instruction-fetch
    faults, the immediate `caller`.
  - SIGUSR2 dumps every vCPU (SIGRTMIN+4). With `XNU_UM_DUMP_ON_TERM=1`, SIGTERM does the same and
    then exits 124.
  - `XNU_UM_TRACE_TIMER=N` logs the first N `timer_arm`/`cpu_idle` calls.
  - `XNU_UM_HOSTFS_TRACE_LOOKUP=<file>` logs every hostfs lookup there (`L` lines). Adding
    `XNU_UM_HOSTFS_TRACE_IO=1` also logs every `hfs_read`/`hfs_write` (`R`/`W t_ms dev:ino off len done`)
    and, the first time a node does I/O, its host path (`P dev:ino path`).
- x86_64: nothing else may map inside `[UM_KWIN_BASE, UM_KWIN_END)`. The runtime reserves it at startup.
- Host code never touches `%gs` (x86_64): it is the kernel's per-cpu base (`wrgsbase`, FSGSBASE). glibc uses `%fs`.
- vCPU pinning (off by default): `XNU_UM_PIN_VCPUS=1`, or `XNU_UM_SKAS_COLOC=1`, pins vCPU thread n to the n-th CPU
  of the process's affinity set at startup (`cpu.c`). That set is read once, before the first pin, so later vCPU
  threads do not inherit vCPU 0's single CPU. COLOC also moves each skas stub thread onto its vCPU's CPU (skas README,
  "Ring waits").

## Soft-IRQ model

Each vCPU is one host thread. `pending` bits are set with an atomic OR. The target is then woken:
a futex wake if it sits in `cpu_idle`, otherwise `tgkill(SIGRTMIN+2)`. The signal handler (on the
sigaltstack) delivers only if `irq_enabled` is set and the interrupted pc is kernel text, not host
ELF text or the vdso. It rewrites the signal context so that, after sigreturn, the interrupted kernel
thread enters `um_irq_tramp` on its own stack, below its 128-byte red zone:

- x86_64: a "call" is emulated. The trampoline saves GPRs, rflags and XSAVE state (AMX tiles
  excluded), calls `um_irq_dispatch`, restores everything and does `ret $128`.
- arm64: the handler stores the full frame (x0-x30, sp, pc, pstate, V0-V31, FPSR/FPCR) on the
  kernel stack. The trampoline calls dispatch, then raises `SIGRTMIN+3`, whose handler copies the
  frame back into the signal context. If the frame carries SVE data, the handler writes the V
  values into the low 128 bits of each Z register (sigreturn restores Z, not fpsimd, when SVE data
  is present, e.g. under qemu `-cpu max`).

`um_irq_dispatch` sets `irq_enabled=0` and `in_irq=1`, then calls `irq_entry(cpu, lines)` until
`pending` is empty. So **irq_entry runs in normal context on the interrupted kernel stack and may
switch kernel threads**. This is stronger than the hostops.h comment; see PROPOSALS P-RT1.

If the IRQ hits host text (a hostops call in progress), it stays pending and a retry kick fires 1 ms
later. The kernel should check `pending` after hostops calls made with interrupts enabled.
`irq_poll` drains synchronously.

Preemption (hostops v2, P-M2), when `irq_entry` returns 1 on the trampoline path:

- x86_64: the trampoline leaves into the `set_preempt_trampoline` function as if the interrupted
  instruction were `call fn`: `[rsp]` = interrupted rip, `rsp` = interrupted rsp - 8, and all other
  state as interrupted. The push and fn's frame sit right below the interrupted rsp, so only code
  without a red zone (`-mkernel`) may be preempted this way.
- arm64: the host calls `fn()` as a plain function from the IRQ return path, then restores the
  interrupted state. See P-RT2.
- From `irq_poll`, the return value is ignored.

Timers: one timer thread holds lock-free per-vCPU deadlines (`timer_arm`; `UINT64_MAX` cancels).

## Kernel page faults (hostops v4, P-M6)

- `set_kfault_entry(kfault)` registers the upcall. A SIGSEGV/SIGBUS on a vCPU thread qualifies when
  the interrupted pc is kernel code (a loaded image, or kernel VA such as generated code) and not host
  text, and the fault address is kernel VA. On x86_64 kernel VA is the window; on arm64 it is any
  `kmem_reserve` range.
- The host then rewrites the signal context so the kernel thread enters `um_kfault_tramp`
  128 bytes below its sp.
  - The trampoline saves every register and the XSAVE/FP state, and calls
    `kfault(cpu, addr, access, pc)` in normal context with `irq_enabled` as it was at the fault.
  - x86_64 returns with `ret $152`. arm64 returns through the UM_SIG_IRET frame, like an IRQ.
- kfault may block, context-switch, take IRQs, or fault again on another page; a nested fault just
  nests on the kernel stack.
- On return 0 the faulting instruction is retried. On nonzero the instruction is retried once with
  the upcall disabled for that (pc, addr), and the second fault produces the normal crash dump
  ("kfault returned nonzero").
- If the interrupted stack is not writable, the host skips the upcall and dumps directly.

### Lazy kernel mappings (P-M11; v6 extension slots, BOOTLOG B25)

- `kmem_map_lazy(va, pa, size, prot)` maps guest RAM like `kmem_map_phys`, but with no page present. It is one
  VMA registered with a userfaultfd (MISSING|MINOR, SIGBUS mode).
- Any access to a page that was never installed raises SIGBUS. That is a normal kernel fault for the rule
  above, so it reaches kfault.
- `kmem_pte_install` makes pages present: UFFDIO_CONTINUE, or UFFDIO_ZEROPAGE for memfd holes.
- `kmem_pte_zap` removes them again (MADV_DONTNEED). The contents stay in the memfd.
- Install and zap take no host lock.
- When userfaultfd is not usable (for example docker's default seccomp: EPERM) or `XNU_UM_KMEM_LAZY=0`, the ops
  return -ENOTSUP and the kernel uses `kmem_map_phys`.
- `UFFD_USER_MODE_ONLY` (Linux 5.11+) lets this work unprivileged with `vm.unprivileged_userfaultfd = 0`.
  MINOR_SHMEM needs Linux 5.14.
- A host syscall that touches an absent page gets EFAULT, so only present pages may be passed to hostops.

## Kernel traps (hostops v5, P-M9)

- `set_ktrap_entry(ktrap)` registers the upcall for kernel-mode synchronous exceptions other than #PF.
  The vector is passed as trapno: SIGILL (ud2/ud1) is 6 (#UD), SIGTRAP from int3 is 3 (#BP), SIGFPE is
  0 (#DE).
- It qualifies only on a vCPU thread with a kernel pc. x86_64 redirects the thread to `um_ktrap_tramp`
  below its sp, like kfault. The trampoline builds a `struct um_uregs` from the SAVE_ALL frame and calls
  `ktrap(cpu, trapno, regs)`.
- On return 0 the thread resumes with *regs: rip, rflags (only the arithmetic, TF, DF and IF bits) and
  the GPRs. For int3 the reported rip is already past the instruction.
- On nonzero the trap is re-raised with the upcall disabled for that pc, and the normal crash dump runs.
- arm64 keeps the crash path; its `set_ktrap_entry` stores the pointer but never calls it.
- Tested by kernel-smoke `[ktrap]` (ud2, ud1, int3 resumed) and `make ktrap-fatal` (refused trap, exit 132).

## Hostops host stacks (BOOTLOG B17)

The kernel calls hostops on whatever kernel stack its current thread uses. XNU kernel stacks are 16 KiB, so the
kernel-facing table (`g_kops`) is wrapped by `runtime/hstack.c`.

- **Thunks.** Every non-NULL entry except `irq_poll` points to a 16-byte thunk in `runtime/<arch>/hstack.S`. The
  thunk switches to the calling vCPU thread's host stack, calls the real function, and switches back.
  - The stack is 256 KiB with a PROT_NONE guard page below it. `XNU_UM_HSTACK_KB` changes the size.
  - If the thread is already on the host stack (`um_hst_depth` != 0) or has no host stack, the thunk calls the
    function directly.
  - The thunk writes a frame record on the new stack, so backtraces continue into the kernel.
  - x86_64 copies the first stack argument too (`hfs_create` has 7 arguments).
- **Why `irq_poll` is not wrapped.** It calls `irq_entry`, which may context-switch kernel threads. Kernel code must
  never run on a host stack, so `irq_poll` runs on the caller's kernel stack.
- **Why upcalls cannot collide.** IRQ and kfault upcalls only fire when the interrupted pc is kernel text. A hostop,
  thunk included, is host text, so the upcall is never taken in the middle of a hostop.
- **What this means for blocking.** A hostop that blocks (`cpu_idle`, `uthread_run`) blocks the vCPU host thread and
  holds its host stack until it returns. The kernel thread can only be switched or migrated to another vCPU after
  that return.
- **Debugging.** A fault in the guard page prints `hostops host stack overflow`. `XNU_UM_HSTACK=0` disables the
  thunks.
- **Rule for host code.** Keep large buffers off the stack anyway (hostfs.c does).

## Memory

- RAM is one memfd (`xnu-um-ram`), mapped RW at `boot_info.physmap`. "Physical" addresses start at
  `--phys-base` (default 0x800000000):
  - `[phys_base, phys_free)`: kernel and kexts (bump allocator; images are memfd-backed, so their pages are real RAM)
  - `[phys_free, phys_avail_end)`: free for the kernel
  - `[phys_avail_end, end)`: host-reserved (`--host-mem`, 64 MiB), used for device shared windows
- The kernel learns these values from appended boot-args (P-RT4):
  `um_kernel_va= um_kernel_pa= um_kernel_size= um_kernel_slide= um_kernel_mh= um_kext<N>= um_phys_free= um_phys_avail_end=`.
- x86_64 kernel window (P-B1, P-M5): `[UM_KWIN_BASE, UM_KWIN_END)` = `[0x00ff80000000, 0x018000000000)`
  is reserved PROT_NONE with `MAP_FIXED_NOREPLACE` at startup.
  - `[UM_KWIN_BASE, UM_KIMAGE_BASE)` is the 2 GiB kext basement. The host never places anything there,
    so the kernel's first `kmem_reserve` (pmap_bootstrap) gets it at `UM_KWIN_BASE`.
  - An image linked inside `[UM_KIMAGE_BASE, UM_KWIN_END)` (XNU, at `UM_KIMAGE_BASE` = 0x010000000000)
    is mapped exactly at its link address, with slide 0. The load fails if that range is taken.
  - Images linked elsewhere (test kernels linked at 0) are slid to `UM_KIMAGE_BASE`.
  - Host-loaded kexts are first fit just above the image. Every `kmem_reserve` is first fit from
    `UM_KWIN_BASE`. Nothing is released (there is no `kmem_release`).
- `kmem_map_phys`/`kmem_unmap`/`kmem_protect` act only inside `kmem_reserve` ranges or image ranges.
  `icache_sync` = `__builtin___clear_cache`.

### Slide window (P-S9; BOOTLOG B26)

- The guest-physical layout is `[RAM][DAX window][slide window]`.
- The slide window, default 512 MiB (P-ML2; was 1 GiB), `XNU_UM_SLIDE_MB`, off with `XNU_UM_SLIDE=0`, is backed by the RAM memfd
  past the RAM (offset = RAM size). It is sparse, and it is mapped RW in the physmap right after the DAX window's
  VA, so phystokv stays linear.
- The kernel learns it from `um_slide_base`/`um_slide_size`, and skas from `um_slide_window()`. skas maps window
  pages read-only into tasks.
- A kernel that does not use it never touches it.

### GPU memory window (P-G8; BOOTLOG B28)

- The guest-physical layout is `[RAM][DAX window][slide window][GPU window kernel part][GPU host part]`.
- The window is backed by its own memfd, `xnu-um-gpu`: sparse, sealed against shrinking, not CLOEXEC. The memfd
  offset is `pa - window start`, and the window is mapped RW linearly in the physmap.
- Sizes: `XNU_UM_GPU_MB` for the kernel part (default 512, 0 = off; boot230: peak 60 MiB of a 64 MiB cap, 39 graceful fails) and `XNU_UM_GPU_HOST_MB` for the host part
  (default 32).
- The kernel learns the kernel part from `boot_ext.gpu_base/gpu_size` (`UM_BOOTEXT_HAVE_GPU`); there is no boot-arg.
- Device backends with `shm_where = UM_DEV_SHM_GPU` get their shm from the host part.
- `kmem_map_phys` accepts window pa RW. `phys_discard` on window pa punches the GPU memfd; main.c routes it, and RAM
  pa still go to skas.
- This memfd is the only guest memory a GPU helper (xnu-um-metald) may receive.

### boot_ext (P-BI1)

- `ops->boot_ext()` returns `struct um_boot_ext`, built by `runtime/bootext.c`. It holds kext_info, the DAX, slide
  and GPU windows, and the tunables.
- Tunables: every `um_<key>=<value>` word of `--boot-args`, in order. The first copy of a key wins, and words that do
  not fit in 1024 bytes are left out with a log line.
- Since 12-23, the host no longer emits um_kernel_va/pa/size/slide/mh, um_kext<N>, um_phys_free or um_phys_avail_end:
  no kernel reads them, and boot_info carries the same values.
- `um_kext_info`, `um_dax_*` and `um_slide_*` stay in boot-args until the boot_ext kernel side is promoted.
- `smc_read_key` is filled only when `XNU_UM_OSK_FILE` is set (main.c clears it otherwise).

### Sandboxed helper processes (P-MTL2/P-MTL5, xnu-um-metald; BOOTLOG B27)

- `runtime/um_helper.h` is the whole interface. `um_helper_spawn()` starts a helper from its own supervisor
  thread with a fixed fd layout: 0 /dev/null, 1-2 stderr, 3 a SEQPACKET control socket, 4.. `cfg->fds`. Nothing else
  is inherited. The helper runs in new user+net+ipc+mount namespaces, with RLIMIT_DATA, NOFILE 64, no core dumps,
  oom_score_adj and PDEATHSIG. Its environment is `cfg->env` plus HOME=/nonexistent and MESA_SHADER_CACHE_DISABLE=1.
- The path is `cfg->path`, else `$XNU_UM_<NAME>_PATH` (for xnu-um-metald: `XNU_UM_METALD_PATH`), else next to xnu-um.
- Callbacks run on the supervisor thread: `on_msg` (packets and SCM_RIGHTS fds), `on_event` (cfg->watch_fd, an
  eventfd, e.g. the irq eventfd), `on_exit`. `um_helper_send()` never blocks.
- The helper links `runtime/sandbox.c` (BSD) and calls `um_sandbox_early()` first, then `um_sandbox_lock()` after its
  device init and warm-up, before it reads guest data: no_new_privs, Landlock (no filesystem, no TCP, scoped signals
  and abstract sockets), and a seccomp allowlist on every thread (W^X, threads only, no open/socket/exec/ioctl except
  `drm_fd`). User namespaces need docker `--security-opt seccomp=unconfined`; `require_ns=0` runs without them.

### Sharing images across VMs, host sources (BOOTLOG B21, PROPOSALS P-K4)

- **Kernel read-only segments are file-backed.** After fixups, every whole page of a segment without
  VM_PROT_WRITE (`__TEXT`, `__LINKEDIT`) that still equals the file's bytes is remapped `MAP_PRIVATE` from the
  kernel file at the image VA (`um_load_opts.share_file`, loader/load.c). The physmap alias of those boot-range
  pages maps the same file bytes read-only, and their memfd pages are punched out (`um_phys_alias_file`,
  runtime/mem.c). This is safe because the boot range is never managed by the kernel VM: ml_static_mfree keeps
  image pages. The page cache then holds one copy for every VM booting the same kernel file. A page the kernel
  later writes (static_if patching) becomes a private copy. Turn it off with `XNU_UM_SHARE_KERNEL=0`.
- **Host sources are not guest RAM.** These bytes are read by the kernel only while it copies them at boot:
  - KC entry bytes: a private mapping of the KC file when the layout allows (otherwise anonymous memory plus a
    copy), so only pages that fixups touch become private;
  - call islands, panic stubs and branch stubs/GOTs;
  - bundles linked for the kext basement;
  - the P-K1 table.
  They live in host memory that is anonymous or file-backed (`um_src_alloc`/`um_src_add`, loader/kext.c). The
  first `as_create` hostop releases them (`um_kext_release_sources`: PROT_NONE reservations, so a late reader
  faults at a recognizable address). By then readPrelinkedExtensions (IOKit start) has copied everything. Keep them
  with `XNU_UM_KEEP_SOURCES=1`. P-K4 proposes an explicit signal for this.
- After `um_kext_build_info`, `um_kc_release()` frees the KC `__PRELINK_INFO` trees and symbol indexes. The KC and
  kernel file mappings get `MADV_DONTNEED`: they stay mapped, and crash-report symbol names refault from the page
  cache.
- **Snapshot cache (loader/imgcache.c).** The kernel, KCs and loose kexts are mapped from read-only snapshots, not
  from the files given on the command line:
  - The snapshot is `<cache>/<name>-<dev>-<ino>-<mtime>-<size>`. It is reflinked once per source version
    (FICLONE, falling back to a copy), set to mode 0444, and published with link(), so an entry another VM published
    first is never replaced.
  - Every VM on the same file version maps the same inode, so the page cache stays shared. Rewriting the original
    in place (cp onto xnu/out) cannot SIGBUS running VMs.
  - Cache dir: `XNU_UM_IMGCACHE=DIR`, or `=0` for off. The default is `<d>/scratch/imgcache` for the nearest ancestor
    `d` of the kernel file, or of the executable, that has a `scratch/` directory (the work tree, `/k` in
    containers).
  - If a SIGBUS still lands in a file-backed image range (cache off, or the snapshot itself was damaged), the host
    prints "kernel image file truncated/replaced under running VM: FILE" and exits with status 75. It is not
    reported as a guest fault.
  - **Eviction (in the host).** Each host process holds a shared `flock` on every entry it maps, from creation or
    reuse until it exits. Reusing an entry refreshes its mtime. After inserting a new entry, the host goes through
    the other entries oldest first. For each one it tries a non-blocking exclusive lock, and unlinks the entry only if
    the lock succeeds and the entry is either unused for more than 3 days or the cache is over its cap.
    - The cap is `XNU_UM_IMGCACHE_MB`, default 1024.
    - Every eviction logs one line: `xnu-um: imgcache: evicted PATH (N KiB, unused H h, REASON)`.
    - A locked entry is never evicted. Host builds from before the locking hold no locks, so their entries can be
      evicted. Their VMs keep running, because an unlinked inode stays mapped, but later VMs no longer share it.
- **hostops v6 (host side, built only when include/um/hostops.h is v6):**
  - `console_winsize` (P-T2): one TIOCGWINSZ ioctl per call;
  - `boot_phase(UM_BOOT_KEXTS_COPIED)` (P-K4) releases the host sources; the first as_create remains the fallback;
  - `phys_discard` (P-S5) moves from the skas module's `reserved[0]` into its named slot;
  - `ops->version` and `boot_info.version` are UM_HOSTOPS_VERSION. `XNU_UM_HOSTOPS_VERSION=5` reports 5 instead,
    for kernels that check one exact version.
  - **Appended ops are optional on both sides** (runtime/opsize.c, tests/test_opsize.c). Ops past `reserved[1]`
    (slide_share, slide_share_commit) grow the struct. The host reports `size = sizeof` and fills every slot. An older
    kernel reads only the prefix it knows. A newer kernel treats a slot at or past `ops->size`, or NULL, as absent.
    `XNU_UM_HOSTOPS_SIZE=<bytes>` (a multiple of 8, at least `offsetof(slide_share)`) makes this host look older:
    the size is cut there and later slots are cleared. The hostops host-stack thunks and the arm64e IA signing
    cover the whole struct.
  - **Shared slid pages (P-PERF5 b, runtime/slideshare.c, tests/test_slideshare.c):** these are opt-in with
    `XNU_UM_SLIDE_SHARE=1`. They also need the image cache dir, the DAX window and the slide window, and the
    kernel's `um_slide_fixed` boot-arg. Without them, `slide_share`/`slide_share_commit` stay NULL.
    - A committed run is the named cache entry `<imgcache>/slide-<64 hex digits of the kernel's key>`. It is mode
      0444, copied from the slide window (copy_file_range from the RAM memfd) into a temp file, and published with
      link(). link() never replaces, so the first writer wins. A later commit gets the existing entry. A size
      mismatch gives EINVAL.
    - A hit maps the entry read-only into the DAX window. Entries are held with a shared flock and evicted like
      snapshots.
    - The host checks every request: a nonzero key; a size that is a nonzero multiple of 4 KiB and at most 4 GiB;
      and, for a commit, a page-aligned range inside the slide window.
    - At exit the host logs `slide share (P-PERF5 b): H hits, M misses, C commits, ...`.
- **Measuring.** `XNU_UM_MEMSTAT=FILE|-` writes a report "before boot", at the first as_create and at host exit
  (`XNU_UM_MEMSTAT_AFTER=N` adds one N s after boot). The report has:
  - per loader category: virt, present (anon / file+shared), incore;
  - `XNU_UM_MEMSTAT_RANGES=1`: the same for every range;
  - the guest RAM memfd allocation (st_blocks);
  - /proc/self/status and smaps_rollup (Pss);
  - Rss/Pss per backing object from /proc/self/smaps.

## Loader

- Image types: MH_EXECUTE, MH_DYLIB, MH_KEXT_BUNDLE, MH_FILESET (entries become sub-images), and fat files.
- Load commands are bounds-checked. `LC_SEGMENT_SPLIT_INFO` is ignored.
- Segment protections: the union of the segment protections per host page; the island is RX.
- Fixups are applied in priority order:
  1. `LC_DYLD_CHAINED_FIXUPS`: formats 1, 2, 6-14, including 64_KERNEL_CACHE (8) and
     X86_64_KERNEL_CACHE (11).
  2. `LC_DYLD_INFO` rebase/bind/lazy-bind opcodes, including threaded binds. Lazy binds are applied
     eagerly; `dyld_stub_binder` resolves to a trap.
  3. `LC_DYSYMTAB` local and external relocations:
     - x86_64: UNSIGNED, SIGNED*, BRANCH, GOT_LOAD, GOT, SUBTRACTOR (kxld semantics). The reloc base
       is the first writable segment for `-static -kernel` executables, otherwise segs[0].
     - arm64: UNSIGNED, AUTHENTICATED_POINTER, BRANCH26.
- Symbol lookup: export trie (including re-exports) and an FNV hash over the symtab.
- Binds:
  - two-level: install name to a loaded image, then the host symbol table
    (`um_loader_add_hostsyms`), then flat lookup
  - flat: all loaded images
  - weak missing imports become 0
- `__mod_init_func`: never run for the kernel; `--run-init` runs it for test kexts only.
- Out-of-range x86_64 BRANCH/GOT relocations go through island stubs (`jmp *0(%rip)`) and GOT
  slots. An out-of-range SIGNED relocation fails the load.

### Apple kernel collections (`--kc-boot`, `--kc`; loader/kc.c, P-G5, P-R1, P-M8, P-K2)

```
xnu-um --kernel xnu/out/xnu-um.kernel ... \
    --kc-boot $M/root/System/Library/KernelCollections/BootKernelExtensions.kc \
    [--kc     $M/root/System/Library/KernelCollections/SystemKernelExtensions.kc] \
    [--kext-builtins xnu/config/builtin-kexts.json] \
    --kext com.apple.security.sandbox --kext com.apple.driver.AppleKeyStore [--kext ID ...] \
    [--kext-report FILE]
```

- Each `--kext ID` found in an open KC loads ID and its OSBundleLibraries closure, dependencies first.
  Entries with code are linked; codeless dicts are listed. P-B2 builtins and `com.apple.kpi.*` come from
  our kernel image and are skipped.
- `--kext-builtins` defaults to `<kernel dir>/../config/builtin-kexts.json`.
- The kexts are Apple binaries. Read them from the macOS root; never copy them into the repo.
- Placement:
  - one slide per collection; the run addresses lie in the kext basement below 0xffe0000000;
  - the boot KC block ends there, and the system KC block goes 16 MiB below it;
  - the bytes are host sources (see "Sharing images across VMs, host sources"), never in the basement or in
    guest RAM. The kernel kext_alloc()s the run range and copies them (P-M8: Source != Load).
- Pointer fixups (`X86_64_KERNEL_CACHE`, format 11):
  - location = header vmaddr + segment_offset. The header is the KC's for top-level chains and the entry's
    own for per-entry chains (system KC);
  - target = cache-level KC base + target, where the base is the lowest segment vmaddr.
  - A target inside a loaded entry or the KC's `__BRANCH_STUBS`/`__BRANCH_GOTS` is slid. Any other target
    is rebound by name: Apple's KC symbol at that address → our kernel export of the same name.
  - Unresolved names get a per-name panic stub and are reported per kext, grouped by subsystem.
- Direct rel32 calls from boot KC code into the kernel (P-R1) go through a **jump island**: an r-x
  region over each Apple kernel/builtin code segment, filled with int3. Each Apple symbol start holds
  `jmp rel32` to our function of the same name, or to its panic stub.
- Header handed to OSKext:
  - run vmaddrs;
  - `__LINKEDIT`, `__LINKINFO` and the linkedit-data commands dropped;
  - symtab and dysymtab zeroed;
  - `MH_DYLIB_IN_CACHE` cleared.
  OSKext skips the symtab slide and the `__LINKEDIT` jettison when there is none.
- Handoff: the P-K1 table (`um_kext_info`). Its `prelink_xml` holds each entry's KC Info.plist dict, with
  new `_Prelink*` addresses, and `_UMPrelinkRegions` lists the island, stub and branch-GOT regions.
- Offline check, no boot: `umld-kextlink --kernel K --kc-boot BOOT.kc [--kc SYS.kc] ID...` prints the
  same report. `--vtdiff all|SUBSTR` compares Apple kernel vtables with ours by slot name.
  `tests/kernel-smoke: make real-kexts` runs it for AppleMatch, Sandbox and AMFI, and skips if no KC is
  present.
- Builtin policy (P-B2): an id the kernel image provides is never loaded from a KC; dependencies on it
  bind to our image, and its Apple code is only shadowed by the jump island. The authority is the image's
  own `um_builtin_kexts[]` table (drivers/UMBuiltinKexts), read by the host. `--kext-builtins` / the default
  `<kernel dir>/../config/builtin-kexts.json` only add ids. Loading a KC copy too would register a second
  set of OSMetaClasses for the same classes (machine agent's real52: IOStorageFamily, with the kernel at
  /kimg/k31.kernel, so no json was found).
- The AppleImage4 `/options` workaround (`XNU_UM_KC_EXP_HIDE_OPTIONS`) is removed: kernels from k30 on
  publish /options after the security extensions (P-K2, BOOTLOG B18).

### Loose kext bundles (`--kext-bundle`; loader/kext.c, P-M7, P-M8)

Ordinary `MH_KEXT_BUNDLE` kexts built against KPI headers (e.g. drivers/UMNet, drivers/UMDisplay), linked at boot
against our kernel plus Apple family kexts taken from the kernel collections:

```
xnu-um --kernel xnu/out/xnu-um.kernel ... \
    --kc-boot $M/root/System/Library/KernelCollections/BootKernelExtensions.kc \
    [--kc     $M/root/System/Library/KernelCollections/SystemKernelExtensions.kc] \
    --kext-bundle path/to/UMNet.kext [--kext-bundle path/to/UMDisplay.kext ...] [--kext ID ...] [--kext-report FILE]
```

- `--kext-bundle X.kext` (repeatable) is `--kext` restricted to a bundle directory (Contents/Info.plist +
  Contents/MacOS/<CFBundleExecutable>; a flat Info.plist works too). `umld-kextlink` takes it as well (offline check).
- Dependencies: every OSBundleLibraries id that is not a builtin (P-B2, `com.apple.kpi.*`) and not an indexed bundle
  (`--kext-dir`, `--kext`) is pulled from the open KCs with its own closure, before the bundles link. Families in the
  system KC need `--kc` (IOGraphicsFamily, which also pulls IOPCIFamily from the boot KC); IONetworkingFamily is in the
  boot KC. A dependency found nowhere is reported; its symbols become trap stubs.
- Order: KC entries are placed and fixed up first, then the bundles link against them (kxld semantics): symbols from
  the bundle's whole dependency closure (KC entries by their exported symtab names, at run addresses), then the kernel.
  C++ vtables are patched against the parent's slots read from the KC entry's fixed-up bytes, so a bundle built
  against older family headers gets the parent's real methods in its pad slots (UMTestEthernet: 4 slots).
- Placement (kernels with the P-M7 prelink path, `_um_kext_prelink_section`): each bundle is linked to run in the
  kext basement from 0xffe0000000 up (2 MiB steps, above the KC block, rel32 reach to kernel text), while its bytes
  stay in host memory above the kernel. The kernel kext_alloc()s the run range and OSKext copies it (Load != Source,
  like KC entries). The host copy stays rw-; it is the source OSKext edits (slidePrelinkedExecutable). Other kernels
  (tests/kernel-smoke) keep running bundles where they are mapped.
- Protections: the relocation island (branch stubs, GOT slots, unresolved-import stubs) goes over as an r-x
  `_UMPrelinkRegion`. The run copy's segments are not protected one by one: stock OSKext leaves prelinked kexts as
  loaded (`setVMAttributes(protect = !isPrelinked())`), the same as KC entries. Per-segment protection needs the
  kernel side (PROPOSALS.md P-K3); host-side regions per segment do not work because OSKext rewrites the header.
- Start: the Info.plist (with `_Prelink*` keys) goes into the P-K1 prelink XML, so IOKitPersonalities reach the
  catalogue and the kext starts through normal IOKit matching.
- Test: tests/kernel-smoke/kext-bundle (UMTestEthernet: IOEthernetController subclass). Build it with
  `kext-bundle/build.sh` in xnu-um-xnubuild, then `make -C tests/kernel-smoke kext-bundle` (offline link) and
  `tools/bootslot.sh ... make -C tests/kernel-smoke kext-bundle-boot` (boot; expects
  `UMTestEthernet: started: superclass IOEthernetController, max packet 1518, hw 02:75:6d:00:00:01`).

### Kernel link and code model (x86_64)

- Link the kernel as `ld -static -kernel -pie -e _um_kernel_entry -pagezero_size 0` (XNU's own
  model): MH_EXECUTE with LC_DYSYMTAB local relocations and no imports. Alternatively link it as an
  MH_DYLIB with chained fixups.
- With `-image_base 0x10000000000` it is mapped unslid (`tests/kernel-smoke` `smoke-kernel-kwin.kern`).
- Code model: the default small PIC model with rip-relative addressing (clang `-mkernel` gives
  `-mno-red-zone` and GOT loads for externals). **Not `-mcmodel=kernel`**, which requires the image
  in the top 2 GiB.
- Kexts (`ld -kext`, MH_KEXT_BUNDLE) are placed right after the kernel in the window, so rel32
  stays within ±2 GiB.
- Per-cpu data: `%gs` base via `wrgsbase`.

### PAC (arm64e) policy

- `main()` calls `prctl(PR_PAC_SET_ENABLED_KEYS, IA|IB|DA|DB, 0)` before any other thread exists.
  On a real arm64 Linux kernel this works, all PAC instructions become identity operations, and
  auth fixups are written raw. Host-verified in `tools/vmrun.sh`.
- qemu-aarch64 user mode rejects that prctl with EINVAL. In that case auth fixups are signed with
  the process keys (pacia/pacib/pacda/pacdb, with address diversity blended like
  `__builtin_ptrauth_blend_discriminator`).
- Also in that case, the hostops table handed to an arm64e kernel is IA-signed (discriminator 0,
  matching `blraaz`).
- Kernel function pointers given to the host (`cpu_start` entry, `irq_entry`, preempt trampoline)
  are stripped with `xpaci`.
- Host code is built with `-mbranch-protection=none`. `--pac raw|sign` forces a mode.
- The kernel must not write `TPIDR_EL0`, which is glibc's TLS. Per-cpu data comes from
  `cpu_self()` or the kernel's own registers.

## Exit and errors

- `host_abort("um-exit:N")` exits cleanly with `_exit(N)`. Any other message is a kernel panic: the
  runtime prints it with the caller's symbol and exits with 134. A proper `host_exit` op is
  proposed in P-RT3.
- Fatal host signals print registers and a symbolized frame walk across kernel images.
- Errno: `runtime/errno.c` maps Linux errno to Darwin errno. Codes 1-34 are identical except
  EAGAIN (35). Unknown codes map to EIO. ENODATA maps to 96; xattr backends map it to ENOATTR (93)
  themselves.
