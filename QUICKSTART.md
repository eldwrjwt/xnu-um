# Quick start

This page builds xnu-um and boots macOS 26 (x86_64) with it. `$R` is this repository's folder and `$WORK` the folder
that holds it. The repository's folder may have any plain name (letters, digits, `.`, `_`, `+`, `-`): the scripts
mount `$WORK` as `/k` and work in `/k/` plus that name. Run all commands from `$R`.

**Do not run programs you do not trust in a guest.** See [docs/architecture.md](docs/architecture.md#isolation).

The page has not been tried from an empty machine as a whole. If a build step fails, the script named there is right.

## 1. Prepare the host once

- Docker, usable by your user.
- Linux 5.9 or later. Check that `/proc/cpuinfo` lists `fsgsbase`.
- Many memory mappings per process. The desktop does not start below 262144:

      sudo sysctl -w vm.max_map_count=1048576

- Two folders that the tools do not make themselves:

      mkdir -p "$WORK/scratch/locks" "$WORK/scratch/.trash"

- `tools/drun.sh` pins containers to CPUs 6, 7, 14 and 15 unless you choose others. On another machine set, for example:

      export XNU_UM_CPUSET=0-3

  `tools/bootslot.sh` has CPU numbers for its timing lanes too (`XNU_UM_LANE0_CPUS` and so on); see
  [docs/performance.md](docs/performance.md).

## 2. Build the container images

| image | recipe | holds |
|---|---|---|
| `unixnu-linux` | from the UniXNU project | Apple-target compiler and linker |
| `xnu-um-dev` | `docker/Dockerfile` | the above, Linux compilers, qemu; guests run in it |
| `xnu-um-xnubuild` | `xnu/build/llvm/` | the above and a patched x86_64 clang for the kernel |
| `xnu-um-rootfs` | `tools/macos-root/Dockerfile`, built by `mkroot.sh` | unpacking tools |

    docker build -t xnu-um-dev docker

For `xnu-um-xnubuild` follow the comment at the top of `xnu/build/llvm/build-llvm.sh`: it builds clang once, then
`xnu/build/llvm/Dockerfile` copies the result into the image.

## 3. Build the kernel

The kernel build needs a UniXNU checkout in `$WORK/UniXNU`, after UniXNU's own macOS build. It takes the unmodified XNU
source and a set of build headers from there. The exact paths are the variables `PRISTINE`, `UNIXNU_FAKEROOT` and
`LIBDISPATCH` in `xnu/build/env.sh` and `xnu/build/compile.sh`.

    XNU_UM_JOB_MB=8000 tools/bootslot.sh tools/drun.sh -u $(id -u):$(id -g) -e HOME=/tmp \
        -v "$WORK":/k -w "/k/${R##*/}" xnu-um-xnubuild:latest xnu/build/build.sh

`JOBS=N` sets the number of compile jobs (12). The result is `xnu/out/xnu-um.kernel`; logs are in `xnu/out/logs/`.
Apple's source is unpacked and patched in `xnu/src/`, which is not under version control.

## 4. Build the host program

    tools/drun.sh -u $(id -u):$(id -g) -e HOME=/tmp -v "$WORK":/k -w "/k/${R##*/}/host" xnu-um-dev:latest make

The result is `host/build/x86_64/xnu-um`, and `host/build/x86_64/fast/xnu-um` for the fast mode. `make test` in the same place runs its unit tests.

## 5. Build the drivers

A text guest needs no separate driver: the file system is linked into the kernel. For the desktop, network and SMC build
the kexts, after the kernel. The first line builds UMDisplay, UMHID and UMPlatform.

    tools/drun.sh -u $(id -u):$(id -g) -e HOME=/tmp -v "$WORK":/k -w "/k/${R##*/}" xnu-um-xnubuild:latest drivers/UMDisplay/build-kexts.sh
    tools/drun.sh -u $(id -u):$(id -g) -e HOME=/tmp -v "$WORK":/k -w "/k/${R##*/}" xnu-um-xnubuild:latest drivers/UMSMC/build.sh
    tools/drun.sh -u $(id -u):$(id -g) -e HOME=/tmp -v "$WORK":/k -w "/k/${R##*/}" xnu-um-xnubuild:latest drivers/UMNet/build-kext.sh

    tools/kext-publish.sh "$WORK/scratch/gpu/kexts/UMPlatform.kext"
    tools/kext-publish.sh "$WORK/scratch/gpu/kexts/UMDisplay.kext"
    tools/kext-publish.sh "$WORK/scratch/gpu/kexts/UMHID.kext"
    tools/kext-publish.sh "$WORK/scratch/smc/kext/UMSMC.kext"
    tools/kext-publish.sh "$WORK/scratch/net/kexts/UMNet.kext"

## 6. Make the macOS root

This downloads the public macOS 26.6.2 (25G83) installer from Apple and unpacks it into `$WORK/macos26`. Nothing of it
is executed. Details and disk layout: [docs/macos-root.md](docs/macos-root.md).

    XNU_UM_JOB_MB=4000 tools/bootslot.sh tools/macos-root/mkroot.sh     # download, unpack, verify, import
    tools/macos-root/mkroot.sh layer                                    # our small additions as a layer
    tools/macos-root/mkroot.sh warm                                     # one boot; keeps macOS's first-boot work
    tools/macos-root/mkroot.sh lean                                     # hides parts a guest cannot use
    AL_AGENTS=0 tools/macos-root/mkroot.sh autologin                    # only for the automatic desktop login

`warm` and `autologin` boot guests and call `bootslot.sh` themselves. `autologin` needs the SMC key file (below) and
takes several boots. `AL_AGENTS=0` leaves out the clipboard and resize helpers; docs/display.md says how to add them.

## 7. Boot

Always start through `tools/bootslot.sh`. `RUN=NAME` names your own writable layer, `macos26/ovl/NAME`: use the name
again to keep your changes, or add `OVL_FRESH=1` to start clean (the old one is moved aside).

**Text shell** (root zsh; the terminal becomes the guest's console):

    tools/bootslot.sh env RUN=shell1 SHELL=1 MEM=1G tools/run-macos.sh

The prompt `root@localhost / #` comes after 10 to 50 seconds. Stop the guest with `shutdown -h now`.

**One command, without a terminal:**

    tools/bootslot.sh env RUN=job1 CMD='sw_vers; uname -a' tools/run-macos.sh

Its output stands between the `xnu-um-cmd BEGIN` and `END` lines.

**Login window:**

    tools/bootslot.sh env RUN=gui1 GUI=1 OSK=1 SHELL=1 VIEW=1 tools/run-macos.sh

`OSK=1` needs your own SMC key file at `$WORK/osk.txt`, mode 600 (or name it with `XNU_UM_OSK_FILE`). Without it macOS
waits for it for ever and shows no login window. The scripts pass only the path; they never read or print the file. The
login window appears after about 80 seconds. The account `user` has an empty password.

**Desktop with automatic login:**

    tools/bootslot.sh env RUN=desk1 GUI=1 OSK=1 AUTOLOGIN=1 SHELL=1 VIEW=1 tools/run-macos.sh

Dock and Finder are up after about 60 to 70 seconds. Start an application from the root shell with
`launchctl asuser 501 sudo -u user open -a Calculator`. A layer made with `AUTOLOGIN=1` needs `AUTOLOGIN=1` again.

## 8. See and control the screen

- `VIEW=1` serves VNC on the unix socket `$WORK/scratch/NAME/view.sock` (mode 0600, never TCP). From another machine,
  forward it over SSH and connect a VNC client to `localhost:5900`, security type "None":

      ssh -L 127.0.0.1:5900:WORK/scratch/NAME/view.sock HOST

- Without a VNC client: `python3 -I tests/gpu/vnc_client.py SOCKET png:/path/a.png click:224,611 type:'hello\n'`
- `SCREEN_PNG=DIR` (below `$WORK`) writes each changed picture as a PNG, checked every 2 seconds, at most 300 files.
- `INPUT_SCRIPT=FILE` (below `$WORK`) plays keys and mouse moves into the guest. Commands: `wait MS`, `type TEXT`, `tap
  USAGE`, `key USAGE 0|1`, `abs X Y`, `rel DX DY`, `click N`, `button N 0|1`, `scroll DX DY`, `reset`. The clock starts
  early in the boot.

## 9. Settings you may need

| variable | default | meaning |
|---|---|---|
| `MEM` | 1G; 2G with `SHELL=1` or `GUI=1` | guest memory. The container cap is 1 GiB more; for the desktop 2 to 2.5 GiB more |
| `CPUS` | 2; 3 with `GUI=1` | virtual CPUs. A fourth gives no gain |
| `TMO` | 150 s; 360 with `CMD`; none with `SHELL=1` | time limit of the run |
| `NET=1` | off | outgoing network through NAT |
| `FAST=1` | off | the fast mode. **Its isolation is weak**, see [docs/architecture.md](docs/architecture.md#fast-mode-experimental) |
| `LEAN=0` | on | keep the services that a guest cannot use, among them iMessage and FaceTime |
| `GLASS=1` | off | macOS's glass effects; slower, because all drawing is done by the CPU |
| `KERNEL`, `HOSTBIN` | the built files | other kernel or host program |
| `PCI_SLOT=PROGRAM` | none | a device program of yours as one PCI device, see [docs/pci-slot.md](docs/pci-slot.md) |
| `K_RO=1` | off | mount `$WORK` read-only in the container, except what this boot writes |
| `DEBUG=1` | off | periodic process list and hang dump in the log |

All settings are described at the top of `tools/run-macos.sh`.

`docker stop` or the time limit is a hard stop: files the guest had not written yet are lost. The guest cannot sleep;
the launcher turns sleep off.
