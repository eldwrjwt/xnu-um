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

  Without root rights leave it as it is. A text guest starts with a warning. For the desktop add `XNU_UM_LOW_MAPS=1` to
  the environment of `tools/run-macos.sh`. The risk: when the guest reaches the limit, a program is killed or the whole
  guest crashes, and files it had not written yet are lost.

- A memory limit that works. Docker drops `--memory` with no more than a warning when Linux does not offer the memory
  controller for cgroups. Check it:

      docker info --format '{{.MemoryLimit}}'

  `false` (or the line `WARNING: No memory limit support` in `docker info`) means that **no guest and no build has a
  cap**. `tools/bootslot.sh` then still checks the free memory before a start, but it cannot see how much running guests
  will still grow. Run one guest or build at a time and watch the free memory of the host.

- Disk space, all sizes about:

  | what | size |
  |---|---|
  | the four container images, together | 4 GB, plus Docker's build cache |
  | clang for `xnu-um-xnubuild`, source and build folder | 4 GB, not needed after the image is built |
  | making the macOS root, all steps in one go | 130 GB |
  | making the macOS root, inputs removed between the steps | 55 GB |
  | the finished macOS root | 27 GB |

  Kernel build, layers and guests come on top. Docker keeps its images in its own folder, which can be on another disk:
  `docker info --format '{{.DockerRootDir}}'`. How to make the root in little space:
  [docs/macos-root.md](docs/macos-root.md#disk-space).

- Two folders that the tools do not make themselves:

      mkdir -p "$WORK/scratch/locks" "$WORK/scratch/.trash"

- CPUs. The scripts use CPUs 6, 7, 14 and 15 unless you choose others. On another machine set all three, for example:

      export XNU_UM_GEN_CPUS=0-3 XNU_UM_CPUSET=0-3 XNU_UM_NO_OVERFLOW=1

  `XNU_UM_GEN_CPUS` counts for everything that starts through `tools/bootslot.sh`, which overwrites `XNU_UM_CPUSET` with
  it. `XNU_UM_CPUSET` alone counts only for `tools/drun.sh` without `bootslot.sh`. `XNU_UM_NO_OVERFLOW=1` keeps jobs off
  the CPUs of the timing lanes when all places are taken; these have numbers of their own (`XNU_UM_LANE0_CPUS` and so
  on), see [docs/performance.md](docs/performance.md).

## 2. Build the container images

| image | recipe | holds |
|---|---|---|
| `unixnu-linux` | `docker/unixnu-linux.Dockerfile`, runs UniXNU's own script | Apple-target compiler and linker |
| `xnu-um-dev` | `docker/Dockerfile` | the above, Linux compilers, qemu; guests run in it |
| `xnu-um-xnubuild` | `xnu/build/llvm/` | the above and a patched x86_64 clang for the kernel |
| `xnu-um-rootfs` | `tools/macos-root/Dockerfile`, built by `mkroot.sh` | unpacking tools |

Each image is built from the one above it, `xnu-um-rootfs` from `xnu-um-dev`. The first two:

    git clone https://github.com/UniXNU/UniXNU "$WORK/UniXNU"
    git -C "$WORK/UniXNU" checkout 733ec93c4b6e41e9b08eef71c7062a9f4758418f
    docker build -t unixnu-linux -f docker/unixnu-linux.Dockerfile "$WORK/UniXNU/scripts"
    docker build -t xnu-um-dev docker

The Debian packages in these images are not fixed to a version, so your images are not byte-identical to ours.

`xnu-um-xnubuild` needs a clang that knows XNU's allocation types. Fetch its source on the host, then build it in a
container without network:

    export V="$WORK/scratch/llvm"
    mkdir -p "$V/ctx"
    git init "$V/llvm-project"
    git -C "$V/llvm-project" fetch --depth 1 https://github.com/llvm/llvm-project 58c46bae21181fb4240cf964461bea738d96d50e
    git -C "$V/llvm-project" checkout FETCH_HEAD
    git -C "$V/llvm-project" apply "$WORK/UniXNU/scripts/linux/llvm-xnu-builtin-type.patch"

    XNU_UM_JOB_MB=20000 tools/bootslot.sh tools/drun.sh -u $(id -u):$(id -g) -e HOME=/tmp -e JOBS=14 \
        -v "$V":/v -v "$R/xnu/build/llvm":/s:ro -v "$WORK/UniXNU/scripts/linux":/p:ro \
        unixnu-linux:latest bash /s/build-llvm.sh

    cp -a "$V/install" "$V/ctx/llvm"
    docker build -t xnu-um-xnubuild -f xnu/build/llvm/Dockerfile "$V/ctx"

`XNU_UM_JOB_MB` is the memory cap in MiB, `JOBS` the number of compile jobs. On a host with less memory lower both:
`bootslot.sh` waits until the job fits below 80% of the host's memory.

## 3. Build the kernel

The build has no network. It reads these inputs from `$WORK`:

| input | expected at | variable |
|---|---|---|
| Apple's XNU, commit `ac9718fb`, a git checkout | `UniXNU/out/feeds/xnu-3199e8bc` | `PRISTINE` |
| Apple's libdispatch 1542.100.32, commit `701f4d1a` | `UniXNU/out/turner/macos-27.3-26C5035r/turner_macos/tree/.cache/libdispatch-work` | `LIBDISPATCH` |
| a folder of build headers ("fakeroot"), see below | `UniXNU/out/turner/macos-27.3-26C5035r/turner_macos/tree/.cache/fakeroot` | `UNIXNU_FAKEROOT` |
| UniXNU's `scripts/pbxproj.py`, reads corecrypto's project file | `UniXNU` | `UNIXNU` |
| Apple's corecrypto, commit `11fba65b`, a git checkout; optional | `cache/unixnu-out-macos/feeds/corecrypto-2023-c0651bae` | `CORECRYPTO_SRC` |

To use another place, give the variable to the container (`-e PRISTINE=/k/...`; `$WORK` is `/k` there).

**XNU and libdispatch** are open source. Put the addresses of their published git repositories in `XNU_GIT` and
`LIBDISPATCH_GIT`:

    export S="$WORK/UniXNU/out/feeds/xnu-3199e8bc"
    export C="$WORK/UniXNU/out/turner/macos-27.3-26C5035r/turner_macos/tree/.cache"
    git init "$S"
    git -C "$S" fetch --depth 1 "$XNU_GIT" ac9718fb1af618d5ce8678d0dc6e8a58f252216f
    git -C "$S" checkout FETCH_HEAD
    git init "$C/libdispatch-work"
    git -C "$C/libdispatch-work" fetch --depth 1 "$LIBDISPATCH_GIT" \
        701f4d1a24ae9c6863901bbbb22624b7d1b87321
    git -C "$C/libdispatch-work" checkout FETCH_HEAD

**The fakeroot** holds the few build headers that are not XNU's own: `availability.pl` and the headers of
AvailabilityVersions, headers of libplatform and libdispatch, and a `TargetConditionals.h`. A script fetches their sources
by commit and puts them together, in the image `xnu-um-dev`:

    export F="$WORK/scratch/fakeroot"
    tools/ci/kernel/fetch.sh "$F/src" sources
    tools/drun.sh -u $(id -u):$(id -g) -e HOME=/tmp -v "$WORK":/k -w "/k/${R##*/}" xnu-um-dev:latest \
        tools/ci/kernel/fakeroot.sh /k/scratch/fakeroot/src /k/scratch/fakeroot/root

Then give `-e UNIXNU_FAKEROOT=/k/scratch/fakeroot/root` to the build below. `$F/src` also has XNU and libdispatch at the
commits above, for `PRISTINE` and `LIBDISPATCH`.

**corecrypto** is under Apple's internal-use licence. Read
[drivers/UMCoreCrypto/README.md](drivers/UMCoreCrypto/README.md) before you fetch it, and never pass on a kernel image
that contains it. Without it the kernel is linked with a small set of our own, and the kernel faults if macOS asks for
an algorithm that is missing there. The build accepts exactly this commit, unchanged:

    export D="$WORK/cache/unixnu-out-macos/feeds/corecrypto-2023-c0651bae"
    git init "$D"
    git -C "$D" fetch --depth 1 https://github.com/ONLYA/corecrypto-2023 11fba65b12d8830630e248dfa8344caf8b065f26
    git -C "$D" checkout FETCH_HEAD

Then build:

    XNU_UM_JOB_MB=8000 tools/bootslot.sh tools/drun.sh -u $(id -u):$(id -g) -e HOME=/tmp \
        -v "$WORK":/k -w "/k/${R##*/}" xnu-um-xnubuild:latest xnu/build/build.sh

`JOBS=N` sets the number of compile jobs (12). The result is `xnu/out/xnu-um.kernel`; logs are in `xnu/out/logs/`.
Apple's source is unpacked and patched in `xnu/src/`, which is not under version control.

**Only to see it start, without macOS:** `tools/ci/kernel.sh DIR` does all of sections 2 to 4 by itself in the folder
`DIR`, with a smaller image of its own and without corecrypto, and starts the kernel with our own test programs. Its
compile of clang takes most of the time and is done once.

## 4. Build the host program

    tools/drun.sh -u $(id -u):$(id -g) -e HOME=/tmp -v "$WORK":/k -w "/k/${R##*/}/host" xnu-um-dev:latest make

The result is `host/build/x86_64/xnu-um`, and `host/build/x86_64/fast/xnu-um` for the fast mode. `make test` in the same
place runs its unit tests.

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

    # download, unpack, verify, import
    XNU_UM_JOB_MB=4000 tools/bootslot.sh tools/macos-root/mkroot.sh \
        image catalog download pkg dmg zip system cryptex apfs mtree verify import

    tools/macos-root/mkroot.sh layer                                    # our small additions as a layer
    tools/macos-root/mkroot.sh warm                                     # one boot; keeps macOS's first-boot work
    tools/macos-root/mkroot.sh lean                                     # hides parts a guest cannot use
    AL_AGENTS=0 tools/macos-root/mkroot.sh autologin                    # only for the automatic desktop login

In one go this needs about 130 GB of disk. The steps can also be run one by one, with the inputs removed in between; see
[docs/macos-root.md](docs/macos-root.md#disk-space). `image` comes first because even the download runs in the image
`xnu-um-rootfs`, which is built from `xnu-um-dev` (section 2).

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

- `VIEW=window` shows the screen in a window on the same machine, in both modes. Build the viewer once outside the
  container (`make -C host/dev/display build/umview`, needs `libSDL2` at run time); the launcher prints the
  `umview --window SOCKET` command to start in your desktop session. Closing the window leaves the guest running.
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
