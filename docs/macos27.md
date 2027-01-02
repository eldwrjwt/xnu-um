# macOS 27 (arm64 programs) on the x86_64 kernel

macOS 27 exists for arm64 only. The kernel here stays the native x86_64 XNU 12377. The translator
[a64run](../translator/README.md) runs the arm64 programs, and the kernel starts it for them. This page describes the
kernel's part. **It is for test guests only.** Everything is off by default. A macOS 26 guest does not use it.

## State

- **The desktop comes up complete** on an x86_64 host in the fast mode: the test user logs in, and the menu bar, the
  Dock and Finder appear and take the mouse and the keyboard. It is drawn in software. WindowServer's Metal device is
  ReimsGraphics ([contrib/reims](../contrib/reims/README.md)), whose device program runs in the
  [PCI slot](pci-slot.md) on a software Vulkan driver, so the host needs no GPU. The display goes through UMIOMFB
  ([iomfb.md](iomfb.md)).
- Without the fast mode it is not tested.
- `OS27=1 tools/run-macos.sh` starts such a guest. The SMC key file is not used: `OS27=1` refuses `OSK=1`.
- You bring:
  - the root and Apple's part of the layers, which no script in this tree makes yet;
  - a build of `contrib/reims`;
  - the first-start layers, made with `firstlayer.py` from a seed run of your own (below).
- Not working yet:
  - the startup disk's icon on the desktop stays empty;
  - Spotlight finds nothing: no search index is made;
  - extensions do not run.

## How a program starts

1. `launchd` or a shell calls exec for an arm64 file. Without `um_a64exec` the answer is "bad CPU type", as on any Intel
   Mac.
2. XNU loads the program and its arm64 dyld with its normal code. The process has the program's identity, signature,
   entitlements and flags.
3. The loader adds a64run from `/usr/libexec/xnu-um/a64run` high in the address space. The first instruction is
   a64run's.
4. The arm64 shared library cache lies in a second shared region at 0x180000000. The first root process fills it once
   after the start; until then no arm64 program runs. The native region stays beside it.

## Starting a guest

```
FAST=1 OS27=1 RUN=t27 XNU_UM_JOB_MB=3072 tools/bootslot.sh tools/run-macos.sh          # text
FAST=1 OS27=1 GUI=1 RUN=t27 XNU_UM_JOB_MB=8192 tools/bootslot.sh tools/run-macos.sh    # desktop, see below
```

`OS27=1` chooses the root and layers in `$WORK/macos27`, the switches below, four kext families of macOS 26 and the list
of services left out (`tools/macos-root/os27-disabled.plist`). The guest has no network, and the work folder is
read-only for it. The header of the launcher names each default. Add `FAST=1` for the
fast mode, as for macOS 26.

| setting | effect |
|---|---|
| `GUI=1` | loads UMPCIBridge, UMDisplay, UMIOMFB and ReimsGraphics; `KEXT_BUNDLES` names other ones. A missing bundle stops the start, except ReimsGraphics: one line, and the boot goes on without a graphics driver. Sets `um_dtdisp=1`, and `um_iomfb=1` when UMIOMFB is loaded |
| `PCI_SLOT=PROGRAM[,...]` | starts the graphics driver's device program in the [PCI slot](pci-slot.md); off without it |

Our own layer lies on top of the others and holds only files of ours. `tools/macos-root/mklayer27.py` makes it:

```
tools/macos-root/launchd-um/build.sh OUT                    # in the xnu-um-dev image: OUT/launchd.um, the first program
drivers/UMHostFS/tools/mount_hostfs/build.sh OUT            # in the same image: OUT/mount_hostfs
python3 -I tools/macos-root/mklayer27.py $WORK/macos27 --a64run A64RUN --launchd-um OUT/launchd.um \
    --mount-hostfs OUT/mount_hostfs
```

It builds a new `layer/xnu-um-<stamp>` and switches the symlink `layer/xnu-um` to it. `--check` only looks. The first
program turns core dumps off and has a64run fill the arm64 region, then it becomes `/sbin/launchd`.

A fresh root does macOS's first-start work on every boot: LaunchServices registers every bundle, and the test user's
first login migrates its home before loginwindow starts the Dock. `tools/macos-root/firstlayer.py` saves that work in
layers made from one seed run, which is left to become quiet, shut down and never booted again:

```
python3 -I tools/macos-root/firstlayer.py wide SEED_UPPER $WORK/macos27/layer/first --plan --lowers=L1:L2:...
python3 -I tools/macos-root/firstlayer.py wide SEED_UPPER $WORK/macos27/layer/first --write --lowers=L1:L2:...
python3 -I tools/macos-root/firstlayer.py stamps $WORK/macos27/layer/first \
    $WORK/macos27/root/System/Library/CoreServices/SystemVersion.plist $WORK/macos27/layer/stamps --write
python3 -I tools/macos-root/firstlayer.py verify $WORK/macos27/layer/first LAYSHA
```

`wide` copies the seed run's upper without keys, keychains, TCC, authorization, keybags, trust, accounts, pairing,
managed-device and Screen Time state, location, diagnostics, logs, crash reports, core dumps, the translator's hint
store and per-run files; `LAYER.excluded.txt` names each path left out and its rule. What it keeps includes the test
user's usage history (Biome, DuetExpertCenter, IntelligencePlatform). The owner marks, hostfs's large attributes and
the symlinks' owner records go along; an owner record it cannot place stops it. The records are named by inode number
and birth time, so a layer has to be made on the disk where it is used: a copy to another disk or machine loses them,
which `verify` reports. `ls` copies only the LaunchServices stores.
`stamps` writes the test user's last-login version stamps from the guest's `SystemVersion.plist` into their own small
layer above `first`; without them loginwindow runs UserAccountUpdater before the Dock. The lowers are the seed run's
layers, topmost first; the new layers go directly above them, `stamps` above `first`. `verify` reads a layer back
against its list, whose sha256 (LAYSHA) the write prints; the layers are not made read-only on the host, because an
overlay copy-up keeps a lower file's host mode. A layer that is made again is new: its check boot decides.

## Switches

| switch | default | effect |
|---|---|---|
| `um_cs16k` | 0 | check page hashes made over 16 KiB, as arm64 files have them |
| `um_a64sr` | 0 | the second shared region |
| `um_a64exec` | 0 | 1: a file runs as arm64 if it has no native half, or if an arm64 program starts it. 2: the arm64 half first. Needs the two switches above. |
| `um_a64ent` | 0 | also programs with entitlements |
| `um_a64lv` | 0 | also programs that ask for library validation |
| `um_os27` | 0 | system calls and records of macOS 27 |
| `um_a64hw` | as `um_os27` | the machine names itself as a macOS virtual machine on Apple silicon |
| `um_sandbox_answers` | 0 | test machines only: further answers of the Sandbox stand-in, see [Stand-ins](#stand-ins). Needs `um_os27=1`. |
| `um_quarantine_none` | 0 | test machines only: further answers of the quarantine stand-in |
| `um_amfi_met` | 0 | test machines only: one answer in place of the AMFI kext. Needs `um_os27=1`. |
| `um_iomfb` | 0 | UMIOMFB offers its display, see [iomfb.md](iomfb.md) |
| `um_pcislot` | 0 | the kernel's part of the PCI slot, see [pci-slot.md](pci-slot.md) |
| `um_dtdisp` | 0 | a display node in the device tree, which the framebuffer library of macOS 27 counts |
| `um_a64_memadd` | 0 | MiB added to each memory limit of an arm64 program, for the translator's own memory |

Logs: `um_nofilelog`, `um_iokitlog`, `um_pslog_cpu` and `um_pslog_who`, see [debugging.md](debugging.md).

## Exceptions from macOS's rules

The checks of XNU stay on: page hashes, enforcement of signed code, write-xor-execute. The arm64 pages are never
executed by this CPU, so exec and the page check test them explicitly. With the switches on there are three exceptions.
All three concern arm64 programs only:

1. **a64run is not signed by Apple** and runs with the rights of the program. It has one fixed path. The file and each
   folder above it must belong to root, and nobody else may be able to write to them.
2. **In a program that must run signed code only,** two things pass the page check without a signature: a64run's own
   code, and one region of fixed size for translated code. Exec makes both; no call can ask for them. The program's own
   memory keeps the strict rule.
3. **With `um_a64lv=1`** the kernel tells AMFI "no untrusted helper was loaded" although a64run is one. The libraries of
   the program are validated as usual.

The arm64 cache holds plain pointers where Apple's file asks for signed ones, because translated programs run without
pointer signing.

## Stand-ins

Where Apple's Sandbox or quarantine kext is absent, our stand-ins (`xnu/machine/um/policy`) answer for them. No sandbox
and no quarantine is in force then. The Sandbox stand-in answers "allowed" to a check (call 2; with `um_os27=1` it also
writes the result word) and pretends success for "set profile" (0), "init" (1), "note" (3) and "builtin profile exists"
(0x16). The quarantine stand-in (`um_quarantine_stub=1`) pretends success for "apply to process" (0x57). Every other
call gets "no such policy". The log names each new pair of program and call.

Three switches add answers for test machines of macOS 27. All are off by default, and none belongs in a release:

- `um_sandbox_answers=1` stores and compares the storage class of a folder (0x105, 0x108), issues, consumes and releases
  sandbox extensions (0x5, 0x6, 0x7), allows writing to a file that is open already (0xc), and answers 0 when secinitd
  registers an app container (0x4b) and when sandboxd sets a path pattern (0x1f), without recording or protecting
  anything. Without 0x1f sandboxd sends its patterns again without end. It also gives the text
  `security.mac.sandbox.sentinel`, a part of temporary file names; without it no keychain can be created, and the
  desktop shows "Keychain Not Found". Without the switch dirhelper cannot make the
  cache and temporary folders of a service. The services that need one before they enter their sandbox then end,
  WindowServer among them. An extension is a real token with a check value, but no sandbox stands behind it.
  A process that asked to enter its sandbox (0) counts as being in one until it ends: a check without an operation (2)
  says so. Programs of the app sandbox end without that answer. They run without any limit then.
- `um_quarantine_none=1` says that a process has no quarantine data (0x54) and accepts the name of a responsible process
  (0xb5) without recording it. Without it xpcproxy cannot start some XPC services.
- `um_amfi_met=1` answers "met" when a program asks AMFI whether another process meets a code requirement (0x66).
  Nothing is checked. Without it libxpc ends the asking service, analyticsd among them.

Call 0x4 of the Sandbox kext stays unanswered in every case. Many services make it and go on after the error.

## Open points

- It is not shown that no x86_64 code has a signature over 16 KiB blocks. If one has, its CPU number instruction is not
  rewritten.
- The right value of `um_a64_memadd` is not known; the launcher gives 64.
- `um_a64exec_k.h` exists twice, in `bsd/kern` (by patch) and in `xnu/machine/um/x86_64/a64`. Change both together.
- `um_a64sr.h` is shared with `translator/src`. Change both together.
