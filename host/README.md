<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# The host program

`xnu-um` loads the kernel image and runs it. The kernel reaches Linux only through the functions this program gives it
(`include/um/hostops.h`). Read [docs/architecture.md](../docs/architecture.md) first.

```
make                          # build/x86_64/{xnu-um,fast/xnu-um,umld-inspect,umld-kextlink} and the unit tests
make test                     # unit tests
make fast                     # only the host half of the fast mode: build/x86_64/fast/xnu-um
make ARCH=aarch64 [test]      # static build for arm64, tests under qemu
make a64-tests                # on arm64: fast/xnu-um and the tests of its user processes, fast/a64-*
```

Run `xnu-um` without arguments for its options. Normally `tools/run-macos.sh` starts it.

| folder | content |
|---|---|
| `main.c` | options, start |
| `core/` | module list, logging, errors, crash reports, helper processes |
| `cpu/` | virtual CPUs, interrupts, timers |
| `mem/` | guest memory, kernel mappings, file window, slide window |
| `loader/` | Mach-O, Apple's kernel collections, kexts, pointer signing |
| `arch/` | code that depends on the CPU |
| `user/skas/` | user processes of the normal mode, see [its README](user/skas/README.md) |
| `user/sysrw/` | system call rewrite |
| `user/fast/` | fast mode |
| `dev/` | file system, display and input, network, SMC, PCI slot |
| `tools/`, `tests/` | tools without a boot; unit tests |

## Adding a module

Put the code into its own folder with a `module.mk` that appends to `MODULE_SRCS`, `MODULE_CFLAGS` and
`MODULE_LDLIBS`. Then register a function:

```c
static void foo_install(struct um_hostops *ops) { ops->hfs_root = foo_root; }
UM_HOST_MODULE(foo, 200, foo_install);      /* lower numbers are installed first */
```

Set only the functions you own. Unknown options `--foo key=value,...` are kept for the module: read them with
`um_opt_get` and `um_opt_kv`. `core/runtime.h` lists what modules may call.

## Rules inside this process

- **The kernel's code runs in this process.** It uses `%gs` for its CPU data on x86_64. Host code never touches `%gs`.
- **Nothing may be mapped into the kernel window** except by the loader and `kmem_*`.
- **Signals** `SIGRTMIN+2` to `SIGRTMIN+4` belong to the CPU code. A system call on a CPU thread can return `EINTR`:
  repeat it. At most one signal per CPU may be on its way.
- **Never call back into the kernel with a host lock held.** Many functions are called while the kernel holds a spin
  lock with interrupts off: keep them short.
- **Never use `wait(-1)`** and leave `SIGCHLD` alone: the user processes are children of this program.
- **Everything a user process or the guest can write is untrusted.** Read it once into a local variable, check it, use
  the copy.
- **Host functions run on a large stack of their own.** `cpu/hstack.c` switches to it, since kernel stacks are small.

## The loader

- **Kexts from Apple's collections:** `--kc-boot FILE`, `--kc FILE`, `--kext ID`. The host loads the kext and
  everything it depends on.
- **Our kexts:** `--kext-bundle DIR`.
- A missing symbol becomes a stub that panics with its name. `--kext-report -` lists them.
- **Snapshots:** the kernel and the kexts are mapped from copies in `scratch/imgcache`, so replacing a file does not
  harm a running guest, and several guests share the pages. Copies that no guest uses are removed after three days or
  beyond 1 GiB (`XNU_UM_IMGCACHE_MB`). `XNU_UM_IMGCACHE=0` turns the cache off.
- **Pointer signing (arm64 only):** `--pac sign` signs the kernel's pointers with the keys of this process, `raw`
  leaves them unsigned.
