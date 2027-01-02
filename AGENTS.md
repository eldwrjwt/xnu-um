# Rules for contributors

These rules hold for everyone who changes this repository, people and coding agents alike. `$WORK` is the folder that
holds this repository. The repository's folder may have any plain name (letters, digits, `.`, `_`, `+`, `-`); the
scripts take it from their own location.

## Safety rules

1. **Apple's files.** The XNU source tree, the macOS root and Apple's kernel collections are read-only inputs. They stay
   outside the repository. Apple's files on disk are never changed; what must differ goes into a layer above them.
   Never commit an Apple binary, header without an open licence, key, log or crash dump. Never upload or share them.
2. **Keys.** `$WORK/osk.txt` is the user's own key file. Never open, print, copy or log it. Only the host program reads
   it, at run time, when `OSK=1` is given. Keep it at mode 600.
3. **Network.** Nothing listens for connections from outside: no published ports (`docker -p`), no TCP or UDP server.
   Guests have no network unless `NET=1`, and then only outgoing NAT. Containers run with `--network none` unless a job
   really needs to download. The VNC view is a unix socket with mode 0600.
4. **The guest is untrusted input to the host.** Whatever a guest program can write (registers, shared slots, ring
   descriptors) is read once, copied, checked, and only then used. A bad value may end that guest process, never the
   host.
5. **The fast mode has weak isolation.** Do not run untrusted programs in it, and do not describe it as safe.
6. **Do not delete.** Use `tools/trash.sh PATH`, which moves things to `$WORK/scratch/.trash`. Scripts and build steps
   never delete user data. Look at the target before you move it.
7. **Replace files atomically.** Kernels, host programs, kexts, layers and scripts may be in use by a running guest.
   Write a temporary file beside the target and rename it (`mv -T`).
8. **Debuggers** attach only to processes you started. No `gdbserver`. Output that holds guest memory gets mode 600 and
   is not committed.

## Host resources

- Start every guest and every heavy job through `tools/bootslot.sh`. It waits until the job fits below 80% of the host's
  memory.
- Start containers through `tools/drun.sh`. It adds a memory cap, CPUs and `--network none`, hides the key file and
  cleans up.
- Every container has a hard memory cap and every boot a time limit.
- Large or temporary output goes to `$WORK/scratch/`, not to `/tmp` (often in memory) and not into the repository.
- Use your own run root (`RUN=NAME`) for each task. Never write to the clean root `macos26/root` or to a shared layer.

## Build

| part | command | output |
|---|---|---|
| kernel | `xnu/build/build.sh` in image `xnu-um-xnubuild` | `xnu/out/xnu-um.kernel` |
| host program | `make -C host` in image `xnu-um-dev` | `host/build/x86_64/xnu-um` |
| fast-mode host | the same, or alone: `make -C host fast` | `host/build/x86_64/fast/xnu-um` |
| drivers as kexts | `drivers/*/build*.sh`, then `tools/kext-publish.sh` | `build/kexts/` |

The full command lines are in [QUICKSTART.md](QUICKSTART.md). A kernel and a host program are a pair when the
interface headers change: rebuild both.

## Test

Run the smallest test that covers your change first, then one boot. `tools/ci/unit.sh` runs all unit tests that need only
a plain Linux host; its first lines name the packages. `.github/workflows/unit.yml` runs it on x86_64 and arm64.
`tools/ci/kernel.sh DIR` builds the kernel from public sources and starts it with `tests/kernel-smoke` and
`tests/userland`, without any file of macOS; `.github/workflows/kernel.yml` runs it.

| change | test |
|---|---|
| `host/` loader, memory, CPUs | `make -C host test`; `make -C tests/kernel-smoke run` (own small kernel, traps, faults) |
| `host/user/` | `make -C tests/skas check` (needs `--cap-add SYS_PTRACE --security-opt seccomp=unconfined`) |
| `host/dev/hostfs`, `tools/hostfs-import` | `make -C tests/hostfs` |
| `host/dev/display` | `make -C tests/gpu check-vnc`; `check` also tests frame sharing and needs a Vulkan driver |
| `host/dev/net` | `make -C tests/net test` (needs the `tests/net/Dockerfile` image and `--security-opt seccomp=unconfined`) |
| `host/dev/smc` | `make -C host/dev/smc test` |
| `xnu/machine/um` | `make -C xnu/machine/um/tests run`; then `tests/userland` and a text boot |
| anything the desktop uses | one `GUI=1` boot: look at the picture, the log and the memory |

Tests must run without network and must not read the user's key.

## Code

- C11 with `-Wall -Wextra -Werror` in `host/` and `tests/`; Apple's own style and flags in kernel code. Tabs, lines of
  at most 120 characters.
- Every new file starts with `SPDX-License-Identifier: BSD-2-Clause-Patent`. Files from others keep their notices and
  are listed in a `SOURCES.md` with origin, version and licence. Code under BSD, MIT, APSL or Apache-2.0 may be used
  that way. From GPL code take facts only, no text.
- Changes to Apple's source are patches in `xnu/patches/um/`, listed in `xnu/patches/series`, one subject each. Prefer a
  file in `xnu/machine/um` over a patch.
- Generated files (`xnu/machine/um/*/generated`) come from `xnu/machine/um/tools/gen-*.py`. Change
  the generator and the file together.
- Comments and documents say what is true now and why, in simple English. No dates, no diary, no measured times of a
  single change, no names of people or roles, no build numbers.
- Names: `um_` for functions, boot arguments and sysctls (`machdep.um.*`), `XNU_UM_` for environment variables of the
  host.
- A new behaviour gets one plain switch at most, off until it is measured. No automatic switching, no lists of program
  names, no guessing. Remove the switch once the decision is made.
- Use inclusive terms: primary/replica, allowlist/denylist.

## The interface

`include/um/hostops.h` is the only boundary between kernel and host; see [docs/interface.md](docs/interface.md).

- Fixed-width types and plain structs only; results are `>= 0` or `-(Darwin errno)`.
- New functions go at the end of the table with a `UM_HOSTOPS_*` feature macro, and both sides check for them, so that
  an older partner still works. Any other layout change raises `UM_HOSTOPS_VERSION`.
- Say for each function from which context it may be called and which locks may be held.

## Who may use what

| layer | folder | may use |
|---|---|---|
| interface | `include/um` | nothing else |
| kernel machine layer | `xnu/machine/um` | XNU, `include/um` |
| drivers | `drivers` | XNU's driver interfaces, the few machine-layer functions named in `docs/drivers.md`, `include/um` |
| host core | `host/{core,cpu,mem,loader,arch}` | Linux, `include/um` |
| host user processes | `host/user` | host core headers |
| host devices | `host/dev/*` | host core through the module interface; no device uses another device |

XNU headers never enter `host/`, and Linux headers never enter `xnu/` or `drivers/`. x86_64 and arm64 code lies in
folders of that name; code outside them must build for both.

## Measuring and reporting

- Write only what you measured or read in the code. Say "estimate" for an estimate and "not tested" for what you did not
  test. Results with date, setup and number of runs belong in the commit message or a report, not in documents or
  comments.
- How to measure is in [docs/performance.md](docs/performance.md). Compare on the same CPUs, one change at a time.
- A change may not add a memory leak or steady growth. More memory needs a clear gain in speed.
- Fixed bugs leave [docs/known-issues.md](docs/known-issues.md) in the same commit; new ones enter it.

## Commits

One subject per commit. The message says what changed, why, and how it was tested. No personal paths, user names, host
names or internal labels in code, documents or messages.
