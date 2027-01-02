#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
#
# run-macos.sh: boot the real macOS 26 (x86_64) userspace on xnu-um.
#
#   tools/bootslot.sh tools/run-macos.sh [--log FILE] [EXTRA BOOT-ARGS...]
#
# Always start it through tools/bootslot.sh (AGENTS.md "Host resources"). The container is
# named $CNAME [xnu-um-run-<run root name>-<pid>].
#
# Runs inside the xnu-um-dev image as the calling user (docker -u). The root is the writable run root built by
# `tools/macos-root/mkroot.sh layout` (a reflink clone of the pristine export plus System/Library/dyld and
# hostfs.fs; see docs/macos-root.md). The pristine export ($M/root) is never mounted or written.
#
# Environment (defaults in brackets):
#   M        macOS work dir outside the repo        [macos26 beside this repo]
#   RUN=NAME the run root, the default way to boot: an overlay root named NAME (= OVL=NAME below) [default]
#            (no clone, one shared page cache)
#   RUNROOT  a classic hostfs root directory instead (e.g. an existing clone $M/run/<task>); set it explicitly
#   OVL=NAME same as RUN=NAME (docs/macos-root.md "Layers"): no clone. The container mounts a Linux overlayfs
#            (unprivileged, tools/macos-root/ovl-exec.sh): lower = $OVL_LAYER [$M/layer/xnu-um, from
#            `mkroot.sh layer`] over the pristine $M/root, shared read-only by all runs (one host page cache);
#            upper/work = $M/ovl/NAME (created empty on first use; the guest's writes, copy-up on first write).
#            OVL_FRESH=1 moves an existing $M/ovl/NAME aside first (a fresh run in O(1)).
#            if $OVL_WARM_LAYER [$M/layer/warm] exists (`mkroot.sh warm`: one booted run's upper, frozen), it is the top lower
#            layer, so fresh runs skip macOS's first-boot work; OVL_WARM=0 leaves it out. An existing upper keeps
#            the layer stack it was made on ($M/ovl/NAME/lowers); OVL_FRESH=1 moves it aside and uses the current one.
#            Versioned layers: $M/layer/xnu-um and $M/layer/warm are symlinks to <name>-<stamp> directories, switched
#            by `mkroot.sh layer|warm` with one rename. Both are resolved once here, at the start, and the resolved
#            paths are what the overlay mounts and $M/ovl/NAME/lowers pins, so a running VM keeps its version.
#            A warm layer with a <warm>.base file (mkroot.sh warm) is used over the xnu-um version it was made on
#            (an upper is only valid over its own lowers), unless OVL_LAYER is set.
#   KERNEL   kernel image: relative to $R, or absolute [xnu/out/xnu-um.kernel]; host and kernel must agree on
#            the host-ops version ("host-ops version mismatch" otherwise)
#   HOSTBIN  host runtime: relative to $R, or absolute [host/build/x86_64/xnu-um] (outside $K: mounted ro at /hbin)
#   SEALED   1: sealed hostfs export (only the user.xnu-um.rw subtrees mklayout.py marks are writable) [1];
#            0: the whole run root is writable
#   FAST=1   [0] the fast mode (docs/architecture.md "Fast mode"): macOS programs share one address space with the
#            kernel and the host program. ISOLATION IS WEAK: run only programs you trust. x86_64 only. It takes the host
#            program FAST_HOSTBIN [host/build/x86_64/fast/xnu-um, from `make -C host`] and sets
#              boot-args       um_shape_b=2 um_inproc=1 um_kb_user=* um_heapf=3 um_sysrw=1 um_pvlock=0 um_ip_prewait=1
#                              um_kb_keep=1 um_kb_light=1 um_spin_yield=1 um_hosted=1 um_lock_one=1
#                              um_lock_sleep=50 um_enter_share=1
#              host variables  XNU_UM_SHAPE_B=1 XNU_UM_INPROC=1 XNU_UM_INPROC_SYSRW=1 XNU_UM_GSBASE_INSN=1
#                              XNU_UM_SLOT_WAKE1=1, and XNU_UM_SYSRW 0 instead of auto
#            Each one can be given another value, a boot-arg as an extra argument, a variable in the environment; any
#            other XNU_UM_INPROC_* variable is passed on too (XNU_UM_INPROC_STATS=20: counters in the log every 20 s).
#            um_hosted=1: programs' private memory is Linux memory and comes on top of MEM; the container may then use
#            80 % of the host's memory (XNU_UM_JOB_MB sets another cap, at least MEM and its extra; where Docker
#            cannot enforce it, the host program keeps to it itself)
#            Works with OS27=1 and NET=1. Refused: arm64, no fast host program or a kernel without the mode, HOSTBIN,
#            another engine than ring, and values that turn the mode itself off
#   XNU_UM_MODE  execution mode [ring]: ring = vCPU threads that spin briefly for a stub (default); coloc = each stub
#            runs on its vCPU's CPU, vCPUs pinned (sets XNU_UM_SKAS_COLOC=1, spins 0/0; opt-in; CPUS defaults to 4 for
#            text boots and is capped at the CPUs available).
#            An explicit SKAS_SPIN / SKAS_SSPIN still wins. Unknown modes are refused.
#   SKAS_RUN | XNU_UM_SKAS_RUN   the SKAS run engine [ring]: ring = `--skas run=ring,spin=$SKAS_SPIN,sspin=$SKAS_SSPIN`
#            (host/user/skas/README.md: no ptrace stop per syscall; spin/sspin in ns [5000 5000]);
#            ptrace = `--skas run=ptrace` (a ptrace stop per syscall). SKAS_OPTS=k=v,... adds more --skas
#            keys (fault=, mm=, spawn=, pool=, check=). The host falls back to ptrace by itself without user FSGSBASE
#   MEM CPUS                                        [1G 2; MEM 2G with SHELL=1 or KC_SYS=1; CPUS 3 with GUI=1]
#            (CPUS: a third vCPU makes login and cold app launches faster; a fourth adds nothing and costs ~0.5 GiB
#            more host memory. Text boots and the suites keep 2. MEM: 1G reaches the root shell as fast as 2G and caps
#            guest RAM at ~950 MiB; interactive/GUI work keeps 2G. The docker cap is MEM + 1024 MiB (GUI=1
#            AUTOLOGIN=1: + 2048, + 2560 at CPUS>=3). Start boots via tools/bootslot.sh)
#   HOST_PIN [1] GUI=1 overlay boots compare the host files listed in the xnu-um and autologin layers' .host (name sha256,
#            next to HOSTBIN) and warn on a mismatch; strict refuses; 0 skips
#   (GPU_PAIR is gone: an autologin layer that carries UMMetal.bundle always boots with its
#            -nogpu whiteout over it, as GPU_PAIR=off did. macOS draws in software; there is no Metal device)
#   GLASS    [0] AUTOLOGIN=1: 1 = macOS's default glass and blur materials. The autologin layer (mkroot.sh autologin
#            builds) sets the user's Accessibility "Reduce transparency"; GLASS=1 mounts the layer's -glass whiteout
#            over it, so the preference is unset. Only on a fresh upper (OVL_FRESH=1 or a new RUN): cfprefsd copies
#            the preference into the upper on the first boot. A layer without -glass is unchanged (no preference)
#   LAT      [0] with VIEW=window: 1 = the host logs input -> shown of the window viewer split into its steps
#            ("umdisplay: lat" lines every 10 s and when the viewer leaves; --display lat=1), and the script prints
#            the umview --lag command (a window dragged there and back: the picture's lag as presented, one line).
#            Measurement only
#   LOOKMS   [0] with PCI_SLOT pic=1 and VIEW=window: N (1..16) = for 250 ms after each input the host also hashes
#            the device's scanout every N ms between the vblanks, and sends a change once it has settled
#            (--display lookms=N); 0 = only at the vblank
#   VBPHASE  [0] with PCI_SLOT pic=1: MS (1..16) = the host's vblank (its look at the scanout) comes MS after each
#            of the guest's vblanks, at the guest's rate, when the device publishes them (reims-shell does);
#            otherwise the host keeps its own grid (--display vbphase=MS); 0 = the host's own grid
#   FRAMES   [0] with PCI_SLOT pic=1: 1 = the device (reims-shell) names each complete frame in the picture memory's
#            ring; the host shows it at once and answers when the viewer showed it (--display frames=1)
#   HZ       [60] the host display's refresh, 10..240 (--display refresh=N). A PCI_SLOT device keeps its own:
#            reims-shell takes arg=WxH+hz=N (the guest's vblanks); give both for N Hz end to end.
#            LOOKMS, VBPHASE, FRAMES, HZ and umview --lag have not yet been tried in a desktop boot
#   LAYERS_ONLY=1  print the overlay stack this run would mount (a pinned upper's own, else the current layers)
#            and stop; nothing is written (tools/macos-root/test_run_macos_layers.py)
#   TMO      seconds before `timeout` stops the run [150; CMD mode 360; SHELL=1 0]; 0 = no timeout
#   DEBUG=1  add the machine layer's diagnostics: um_pslog=60 um_hangdump=60 um_stall=300 (process list,
#            idle thread dump, waits over 0.3 s)
#   PLATFORM_UUID [per run root]  um.uuid=<uuid>: the VM's system-id, so IOPlatformUUID, IOPlatformSerialNumber and
#            kern.bootuuid stay the same across boots (xnu/machine/um/um_identity.c). Default: an
#            overlay run root draws one random identity on its first boot and keeps it in $M/ovl/NAME/platform-uuid
#            (host-side, never in a layer). PLATFORM_UUID=random = the kernel default, random per boot; RUNROOT= boots
#            keep the kernel default
#   XNU_UM_HOSTFS_TRACE_SEALED=1  passed to the host: log each mutation sealed=1 refuses ("hostfs: sealed: EROFS ...")
#   XNU_UM_HOSTFS_TRACE_ERR=1     passed to the host: log each failing hostfs op ("hostfs: err OP = -DARWIN_ERRNO PATH";
#                                 not ENOENT/ENOATTR/EEXIST; =2 all); needs a host built with it (hostfs.c)
#   XNU_UM_HOSTFS_OPSTATS=N       passed to the host unchanged (hostfs per-op statistics; see host/hostfs.c for the
#                                 values); default unset
#   XNU_UM_DAX_GIVEBACK=1         passed to the host: drop mappings of released DAX windows (off by default)
#   XNU_UM_SKAS_COLOC=1 (pins the vCPUs; use with SKAS_SPIN=0 SKAS_SSPIN=0), XNU_UM_PIN_VCPUS=1, XNU_UM_SKAS_ASPIN=1, XNU_UM_SKAS_ASPIN_NS=N, XNU_UM_SKAS_FAULT_SPIN=0|1 (default 1), XNU_UM_CPU_HALTPOLL_NS=N, XNU_UM_SKAS_STATS=1, XNU_UM_SKAS_ALLOC=SEC (host memory census), XNU_UM_HOSTFS_FASTLIST=1, XNU_UM_HOSTFS_FOLD_MAX_KB=N,
#   XNU_UM_SYSRW=0|1|auto         [auto, 1 with the ring engine (not coloc) and a HOSTBIN that supports it; 0 with
#                                 a wrapper HOSTBIN]: libsystem_kernel's system calls jump to the ring instead of trapping (SIGSYS).
#                                 Patched copies live only in host memory; anything not recognised, and a kernel without
#                                 support (the host logs "syscall rewrite: OFF"), takes the ordinary path. Needs the ring engine;
#                                 adds the boot-arg um_sysrw=1
#   um_cow_priv=0 (boot-arg)      turns off private copy-on-write pages; the launcher passes um_cow_priv=1 with the ring
#                                 engine
#   um_flush_defer=0 (boot-arg)   for older kernels, which can lose writes without it (host unmaps sent after the pmap lock
#                                 was dropped). The launcher passes it to every kernel that has the switch; newer
#                                 kernels have none. Remove when no kernel with that default is in use
#   um_pvlock=0 (boot-arg)        turns off parking vCPUs that wait for a kernel lock. The launcher passes um_pvlock=1 with
#                                 the ring engine when the kernel and HOSTBIN (not a wrapper) support it
#   XNU_UM_AS_DEFER=0|1           passed to the host unchanged (queueing of address-space operations); default unset = the
#                                 host's default (on)
#   XNU_UM_DOCKER_ARGS_FILE=FILE  extra `docker run` options for the guest's container, one --name=value per line
#            ALLOWLIST: tools/docker-args-check.sh refuses every option it does not list (privilege, namespaces,
#            caps, devices, users, ports, mounts other than --volume=DIR:/xdv/N). --cpuset-cpus=LIST replaces $XNU_UM_CPUSET
#   XNU_UM_HOST_ARGS="..."  extra host exports after run-macos's own: only `--hostfs root=/k/PATH,id=N[,ro=1]` or
#            `--hostfs root=/xdv/M,id=N[,ro=1]`, N 3..15 (ids 0-2 are run-macos's), PATH of [A-Za-z0-9._/+-] only
#            (no "." or ".." component, no "//": an export is never $K itself)
#   K_RO=1   [0] $K is mounted read-only at /k in the guest's container (isolation: a host process cannot change the
#            sources, kernels, layers or seeds other guests use). Read-write over it only what this boot writes: its
#            run root (OVL: $M/ovl/<run> = upper/ work/; RUNROOT: that directory), SCREEN_PNG, VIEW_SOCK's
#            directory, NET_OPTS pcap='s directory, XNU_UM_HOST_ARGS exports without
#            ro=1, and $K/scratch/imgcache (the host's image snapshots, shared by all VMs; K_RO_IMGCACHE=ro mounts it
#            read-only: existing snapshots are used, new ones are not made and those images map from their files).
#            Masked (empty), with K_RO=0 too: $K/osk.txt unless this boot's OSK=1 uses it (then read-only, for the host's SMC only;
#            never exported to the guest), the SLIDE_SHARE seed files under $K/scratch/rootfs (the seed reaches the
#            host as a boot-arg), and the other run roots under $M/ovl (a tmpfs over $M/ovl, this run's bound back;
#            skipped when a lower layer lies under $M/ovl). Anything else written under /k fails with EROFS.
#   K_RO_RW="DIR ..."  with K_RO=1: more read-write binds (existing host paths under $K), for a HOSTBIN wrapper that
#            writes its own files under /k (sockets, caches, logs)
#
#   KC       [1] the host loads the real AppleImage4 / AMFI / Sandbox / ... (the KEXTS
#            list + OSBundleLibraries closure) from $M/root/System/Library/KernelCollections/BootKernelExtensions.kc
#            with --kc-boot (host/README.md "The loader"). The KC
#            is read from the pristine export (read-only), not from the run root. Needs a kernel with the hostfs root
#            IOMedia, or every /dev open fails with EIO under the
#            real Sandbox. KC=0 opts out (the kernel's stand-ins then act; the stand-in boot-args such as
#            um_quarantine_stub=1 stay, they are inert when the real kexts load). KC unset and no boot KC in $M/root:
#            KC=0 with a note.
#   KC_SYS   SystemKernelExtensions.kc (360 MB, read-only from $M/root) is passed with --kc unless KC_SYS=0, so its
#            kexts can be named in KEXTS/KEXTS_ADD (GUI: KEXTS_ADD="com.apple.iokit.IOGraphicsFamily
#            com.apple.iokit.IOSurface"). KC_SYS=1 also makes MEM default to 2G (GUI runs)
#   KEXTS    KC bundle ids to load, each with its OSBundleLibraries closure [com.apple.security.sandbox
#            com.apple.driver.AppleKeyStore com.apple.security.quarantine com.apple.AppleSystemPolicy
#            com.apple.iokit.EndpointSecurity com.apple.AppleFSCompression.AppleFSCompressionTypeZlib
#            com.apple.AppleFSCompression.AppleFSCompressionTypeDataless com.apple.iokit.IOSerialFamily, and from the
#            System KC com.apple.driver.driverkit.serial (IOUserDockChannelSerial.dext waits for it, the
#            registry then never goes quiet)].
#            Replacing the list drops Sandbox: dirhelper's __mac_syscall("Sandbox", 0x105) then fails, /var/folders is
#            never created and confstr(_CS_DARWIN_USER_*_DIR) returns EIO (kernelmanagerd, WindowServer die). To load
#            more kexts, use KEXTS_ADD.
#   KEXTS_ADD  bundle ids loaded in addition to KEXTS (e.g. com.apple.iokit.IOSurface)
#   LEAN     [1, also under GUI=1] disable the 37 daemons of tools/macos-root/lean-disabled.plist (no job in this VM:
#            radios, audio helpers, accessories, firmware, diagnostics, dasd; WindowServer/loginwindow need none of them,
#            and an auto-login session starts Dock/Finder and opens apps without them). coreaudiod stays on: without it
#            10 session clients retry com.apple.audio.audiohald without end. bluetoothd is off except in AUTOLOGIN=1
#            boots (there ContextStoreAgent retries BTSessionAttach ~2000 times a second without it, which costs more
#            than one CPU; with it on, bluetoothd is almost idle): with no HCI controller it never drops its
#            'Bluetooth-For-SIGTERM' transaction, so shutdown waits 5 s for its SIGKILL (securityd waits on it as a
#            client) and launchd's 2 s shutdown-stall spindump adds 3-9 s more. The lean layer hides coreaudiod's BT
#            HAL plug-in, which reconnects in a loop without bluetoothd. With LEAN=1 the login window comes up sooner
#            and about 60 fewer processes run. The list is written into launchd's
#            private/var/db/com.apple.xpc.launchd/disabled.plist
#            (merged; other keys stay); LEAN=0 takes them out again, also on a run made with LEAN=1. The user agents
#            of tools/macos-root/lean-disabled-user.plist go into uid 501's disabled.501.plist the same way:
#            SoftwareUpdateNotificationManager (only crashes here), appplaceholdersyncd (its "Clear entire cache"
#            wipes the icon store every boot), and the IDS / telephony agents identityservicesd, imagent,
#            callservicesd, CommCenter, StatusKitAgent, IDSRemoteURLConnectionAgent and IMTransferAgent: with apsd off
#            (system list) they only retry it. So with LEAN=1, iMessage, FaceTime and the phone (call relay, SMS)
#            features are off; LEAN=0 brings them back.
#            LEAN_USER_LIST= names another list, to compare.
#            The lean layer also adds the stock cookie files of tools/macos-root/lean-empty.txt
#            (/var/db/.spindump_disable_symbolication: the shutdown-stall spindump skips symbolication).
#            RUN/OVL runs also get the lean layer $OVL_LEAN_LAYER [$M/layer/lean -> lean-<stamp>] (from
#            `mkroot.sh lean`): overlayfs whiteouts that hide the paths of tools/macos-root/lean-hide.txt (the two
#            HighPoint kexts in /Library/Extensions and 21 dexts for hardware the VM lacks), so kernelmanagerd has
#            nothing to validate or have approved before "registry quiet"; and BTAudioHALPlugin.driver (above). It goes under the auto-login layer, only
#            over the warm/xnu-um versions it was made on (lean-<stamp>.base; otherwise it is left out, with a note).
#            LEAN_LAYER=0 leaves it out. Like the other layers it is part of an upper's pinned stack: OVL_FRESH=1 to
#            add or drop it on an existing run
#   HOST_CORE [0] 1: allow host core dumps of the xnu-um processes (docker --ulimit core); 0 = core=1 (with a pipe
#            core_pattern only 1 stops a dump; 0 still pipes it), because a dump reads every page of the shared memory windows and OOM-kills the container at its cap
#   SLIDE_SHARE [0] 1: shared-cache slide sharing (strict: host-made pages only): boot-arg
#            um_slide_fixed=<seed> plus host env XNU_UM_SLIDE_DIR=/slide, always both. The seed is 32 random nonzero
#            bits per host boot, kept 0600 in $XDG_RUNTIME_DIR/xnu-um/slide-seed (else
#            scratch/rootfs/slide-seed.<boot_id>), never a constant. host/build's um-slidegen (SLIDEGEN=FILE under $K)
#            slides the root's dyld cache files at that seed into BASE/<id> (BASE = SLIDE_BASE, else
#            $XDG_RUNTIME_DIR/xnu-um/slide unless tmpfs, else ~/.cache/xnu-um/slide; 0700, outside $K; ~500 MB per
#            id, made once, older ids are reported, never removed); BASE/<id> alone is mounted read-only at /slide
#            (also with K_RO=1: BASE is outside $K). The tool's own container sees only the dyld cache dir and its
#            own dir (read-only) and BASE, runs under SLIDEGEN_TMO [120] s (a second boot waits on BASE/.lock, then
#            reuses), and any failure boots without sharing (neither half) with a note, never fails the boot.
#            VMs of one host boot then share one shared-cache layout and one page-cache copy of its slid pages.
#            0: neither half (a random slide per VM)
#   SYSCTL_CONF=FILE  (a file under $K) installed as /etc/sysctl.conf at every boot, which launchd applies early
#            (stock sysctl.conf(5), e.g. kern.maxvnodes=65536); unset: the file is left as it is (stock: none)
#   UM_CSR   [0x6f] um_csr= for the kernel (csr-active-config); UM_CSR= (empty) gives the kernel's own 0x7f. 0x6f drops only
#            CSR_ALLOW_APPLE_INTERNAL, as no customer Mac has it: dyld then skips ~600 stats per launch. DTrace is
#            untested with it
#   NOSLEEP  [1] no idle system, display or disk sleep (powerd's AC timers 0, the pmset equivalents of sleep 0
#            displaysleep 0 disksleep 0 standby 0 autopoweroff 0 hibernatemode 0), merged into
#            /Library/Preferences/com.apple.PowerManagement.plist at every boot. NOSLEEP=0 leaves the file alone
#   NOSCREENSAVER [1] GUI=1: the user's idle screen saver off (currentHost com.apple.screensaver idleTime 0, in the
#            run root's ByHost file of user `user`, at every boot; needs a stable PLATFORM_UUID). 0 leaves it alone
#   GUI=1    display stack: KC_SYS=1 (so MEM 2G), LEAN stays 1 (LEAN=0 opts out), dk=0x1001 (GUI_DK), KEXTS_ADD += IOGraphicsFamily IOSurface
#            AppleGraphicsDeviceControl AppleGPUWrangler, KEXT_BUNDLES += every published $R/build/kexts/UM*.kext
#            (tools/kext-publish.sh; UMPlatform, UMDisplay and UMHID must exist, then the rest by name; each
#            resolved once at start). Not the ones another switch owns: UMNet (NET=1), UMSMC (OSK=1).
#            GUI_KEXT_DIR=DIR (a directory under $K) [$R/build/kexts]: take the GUI UM*.kext bundles from DIR instead,
#            e.g. a private UMDisplay/UMHID while build/kexts stays frozen for an A/B. UMNet and UMSMC keep their own.
#            GUI_KEXTS_SKIP="UMx UMy" leaves more out. An explicit KC_SYS wins. IOSurface is always in KEXTS_ADD.
#            The host gets `--gpu off=1` (an older host still has the gpu0 backend: no idle Vulkan device).
#            GUI_DK [0x1001] boot-arg dk= (kIODKEnable|kIODKDisableDextLaunch): no DriverKit dext is launched. The only
#            dext that matches here, IOUserDockChannelSerial (DockChannel serial: hardware this VM lacks), hangs in about
#            2 of 3 boots without checking in, and IOKit then stays busy 120 s while WindowServer waits for quiet. The
#            other 21 dexts in System/Library/DriverExtensions are for PCI/USB/Bluetooth devices the VM does not have.
#            GUI_DK= (empty) leaves the boot-arg out; a dk= among the extra arguments also wins
#            DISPLAY=1 (exactly "1"; an X11 value such as ":0" is ignored) is the same as GUI=1
#   SCREEN_PNG=DIR  (a directory under $K) the host's display backend writes changed frames there as PNGs
#            (--display sink=headless,png=...; SCREEN_PNG_MS [2000] ms between checks, SCREEN_PNG_MAX [300] files)
#   VIEW=1   interactive VNC (RFB 3.8) viewer on the unix socket $K/scratch/<RUN>/view.sock (VIEW_SOCK=PATH), mode 0600
#            in a 0700 dir, no TCP; remote: ssh -L 127.0.0.1:5900:<that path> <this host>, VNC client on localhost:5900
#   VIEW=window  a window on this machine's desktop: the screen is shared on $K/scratch/<RUN>/window.sock (same rules)
#            and the script prints the one umview --window command for your desktop session (SDL2 there; both modes)
#   INPUT_SCRIPT=FILE  (a file under $K) keyboard/mouse script the display backend replays into the guest once, timed
#            from host start (wait MS / type TEXT / tap USAGE / abs X Y / click N ...; host/dev/display/inscript.c)
#   OSK=1    Apple SMC with the user's own OSK keys: the host reads the key file
#            XNU_UM_OSK_FILE [$K/osk.txt]; this script passes only its path (docker -e XNU_UM_OSK_FILE=/k/...) and never
#            reads, prints or copies the contents. The file must be under $K but outside $R (the repo) and $M (the
#            guest-visible exports and layers); a group/other-readable file gets a warning. Loads build/kexts/UMSMC.kext
#            and Apple's com.apple.Dont_Steal_Mac_OS_X (boot KC; needs KC=1), and passes the host `--smc osk=PATH`
#            (never `--smc on`: that is an SMC without keys and overrides the env). Never in boot-args. The host needs
#            the smc module (host/dev/smc). A wrong key makes DSMOS panic ("SMC returned incorrect key"). Off by
#            default
#   AUTOLOGIN=1  log `user` (uid 501, guiuser.py) in automatically, with macOS's own auto-login: adds the layer
#            $OVL_AUTOLOGIN_LAYER [$M/layer/autologin -> autologin-<stamp>] on top of the stack (RUN/OVL only). It holds
#            only the user's record with an empty password (dslocal ShadowHash), autoLoginUser in
#            /Library/Preferences/com.apple.loginwindow.plist and /etc/kcpassword (tools/macos-root/autologin.py,
#            built by `mkroot.sh autologin`); no Apple binary or loginwindow behaviour changes. It must have been made
#            on this boot's warm and xnu-um versions (autologin-<stamp>.base). Off by default: without it the boot stops
#            at the login window. An upper made with it needs AUTOLOGIN=1 again (or OVL_FRESH=1), and the other way
#            round. Useful with GUI=1 OSK=1 (loginwindow waits for DSMOS)
#   SETUP_DONE [1] seed the empty private/var/db/.AppleSetupDone and .AppleDiagnosticsSetupDone into a run that
#            lacks them (Setup Assistant finished; otherwise WindowServer runs in MacBuddy mode, no loginwindow)
#   XNU_UM_NAT_MB  size in MiB of the sparse window for native anonymous memory [the host's default: guest RAM size]
#   KEXT_PIN="UMDisplay=<sha> UMHID=<sha>"  the boot is refused unless each named kext of ours is loaded with that sha256
#            (12 or more hex digits, of Info.plist + executable: the suffix kext-publish.sh gives). Every boot log starts
#            with "run-macos: id ..." lines: sha256 of the kernel, the host (and what a wrapper execs) and each such kext
#   KEXT_BUNDLES="a.kext b.kext"  our own kexts (host paths under $K, e.g. drivers/UMNet/.../UMNet.kext), each as
#            --kext-bundle (host/README.md "The loader"). Implies --kc-boot (and --kc unless KC_SYS=0, needed
#            for IOGraphicsFamily) for the families they link against; with KC=0 only the bundles' OSBundleLibraries
#            closure is loaded from the KCs, not the KEXTS list (Sandbox etc.)
#   KEXT_REPORT=-  add --kext-report - (link report on stderr, i.e. in the log)
#   PCI_SLOT=PROGRAM[,key=value,...]  [none] PROGRAM, a device program of yours, plays one PCI device
#            (docs/pci-slot.md). x86_64 only. The host program gets --pci-slot dev=PROGRAM and your keys (listed in
#            host/dev/pci/pcislot_module.c; letters, digits and ._/:+@=- in the values), the kernel um_pcislot=1, and
#            with um_inproc=1 the host also gets XNU_UM_INPROC_PCIMEM=1 (the memory BAR in the fast mode). PROGRAM's
#            file alone is mounted, read-only, at /pci-slot/NAME. The container has no GPU node, except with the key
#            wsl=1 (WSL2 only): it then also gets the device /dev/dxg and /usr/lib/wsl, read-only.
#            Refused: a file that is missing or not executable, the key file, a dev= key, um_pcislot=0, a kernel or host
#            program without the slot, a HOSTBIN wrapper that gives --pci-slot itself. To see the device a guest needs
#            UMPCIBridge.kext and com.apple.iokit.IOPCIFamily. The key pic=1 also gives the host --display pic=1: VIEW,
#            VIEW=window and SCREEN_PNG show the device's screen.
#            Without a cache= key, an overlay run gives the device the run root's own folder $OD/slot-cache (made
#            with mode 0700 if missing, read-write under K_RO=1) as cache=, kept host-side beside upper/ as
#            platform-uuid is: never in the guest's root or a layer, never shared with another run root, moved aside
#            with the root by OVL_FRESH=1. So every later boot of that root finds the device's own cache of the earlier
#            ones (reims' shell keeps Mesa's shader cache there, in mesa/, at most 1 GiB). PCI_CACHE=0 gives none. A
#            RUNROOT= boot, or a folder that is not ours with mode 0700, gets none, with one line
#   NET      guest networking, OFF by default, both host modes. NET=1: host `--net slirp` (host/dev/net: outbound-only
#            user-mode NAT, libslirp in the helper xnu-um-net next to the host program; guest 10.0.2.15 by DHCP,
#            gateway 10.0.2.2, DNS 10.0.2.3; no host listening socket, no port forward, docker publishes nothing), plus
#            the UMNet kext (drivers/UMNet) as a KEXT_BUNDLES entry and com.apple.iokit.IONetworkingFamily from the
#            boot KC (with KC=0: --kc-boot for the families only).
#     NET_OPTS=k=v,...  extra --net options: pcap=FILE (container path, e.g. /k/scratch/...), deny=CIDR[:CIDR], mac=02:..
#                       lan=0 (the guest may not reach 10/8, 172.16/12, 192.168/16, 100.64/10, fc00::/7)
#     NET_NETWORK=NAME  the container's docker network [bridge]; an existing network made with
#                       `docker network create --internal` keeps the guest off the Internet (tests: a server in the
#                       same container or on that network). host and container:... are refused
#     NET_SEED=0        do not seed the default network set into a run that has none; configd then writes it
#                       once IOKit is quiet (or after its 240 s WaitQuietTimeout)
#     UMNET_KEXT=DIR    the UMNet.kext bundle [$R/build/kexts/UMNet.kext, the shared copy that tools/kext-publish.sh
#                       publishes; resolved once at start, so a republish during the boot does not affect it]
#
#   OS27=1   [0] boot macOS 27 (arm64 programs through the translator, docs/macos27.md) instead of macOS 26. For test guests.
#            M becomes $K/macos27, with M/root, M/layer and M/ovl as above. Our own layer ($OVL_LAYER [$M/layer/xnu-um])
#            holds usr/libexec/xnu-um/a64run and the first program usr/appleinternal/sbin/launchd.um;
#            tools/macos-root/mklayer27.py makes it. Always K_RO=1.
#            Refused with it: NET=1, OSK=1, AUTOLOGIN=1, SLIDE_SHARE=1, RUNROOT, K_RO=0.
#            Boot-args: um_os27, um_cs16k, um_a64sr, um_a64exec, um_a64ent, um_a64lv (all 1), um_a64_memadd=64,
#            launchdsuffix=um, disable_exc_resource=1 (launchd's limits are meant for native code), with GUI=1 also
#            um_dtdisp=1, and um_iomfb=1 when UMIOMFB is loaded. The same name among the extra arguments wins. macOS 27
#            was only tested in the fast mode: add FAST=1.
#            Other defaults: MEM 2G (GUI=1: 3G), CPUS 2, TMO 600, XNU_UM_SYSRW 0, no warm and no lean layer. The boot is
#            refused when bootslot.sh's estimate XNU_UM_JOB_MB is below the container's cap: MEM + 1024, GUI=1: MEM + 3584.
#     OS27_LAYERS="a b"  layers between ours and the root, top first: names in $M/layer or paths under $K
#                        [data27 sec27 lang27 desk27 cx27e cx27d cx27 full27]; empty = none.
#                        Give mklayer27.py --layers the same list
#     KC_ROOT=DIR        the root whose kernel collections give the kexts [$K/macos26/root]: macOS 27 has none for x86_64
#     KEXTS              [IOSurface, IOHIDFamily, IOGraphicsFamily, IOPCIFamily]. No Sandbox, AMFI or quarantine kext: the
#                        kernel's stand-ins answer, so no sandbox is in force. KC=0 loads no kext at all
#     KEXT_BUNDLES       with GUI=1 [UMPCIBridge UMDisplay UMIOMFB ReimsGraphics from $GUI_KEXT_DIR, in this order].
#                        ReimsGraphics is not in this tree: without it the boot goes on, with one line
#     LEAN_LIST          [tools/macos-root/os27-disabled.plist] services left out through launchd's own disabled list
#
# Scripted mode: CMD='sw_vers; uname -a; ls -la /'   runs the commands once as root from the launchd job
#            org.xnu-um.cmd (tools/macos-root/mkcmd.py; plist in private/var/db/ManagedConfigurationFiles/
#            BackgroundTaskServices/LaunchDaemons, which launchd bootstraps at boot, + Library/xnu-um/cmd.sh, output
#            to /dev/console), between the console markers "=== xnu-um-cmd BEGIN ===" / "=== xnu-um-cmd END rc=N ==="
#            (N = commands that failed), then shuts the guest down. CMD is cut at top-level newlines only, so each
#            line runs as written (a ';' never cuts: `i=0; while ...; done` runs in one shell); multi-line if/while/
#            quotes stay one piece. Each runs as `/bin/sh -c LINE`, echoed as "+ LINE", with a watchdog. The log (--log FILE, default a
#            new mktemp file) keeps the whole console; the marked section is printed at the end.
#     CMD_TIMEOUT=N   watchdog per line, seconds; 0 = none                      [30]
#     CMD_DELAY=N     sleep N seconds before running (let the rest of the boot settle) [0]
#     CMD_USER=NAME   run each piece as the local user NAME instead of root (`user`, uid 501, from the layer's
#                     tools/macos-root/guiuser.py): `launchctl asuser UID sudo -u NAME -H`, so it gets NAME's per-user
#                     launchd domain (user/UID), HOME, TMPDIR and per-user agents, as a login would. The job and the
#                     shutdown stay root
#     CMD_PTYPE=T     the job's launchd ProcessType: Interactive, Standard or none (key left out)   [Interactive]
#     CMD_HALT        shutdown: /sbin/shutdown -h now, /sbin/halt -q after 30 s if it hangs; halt: sync + halt -q;
#                     none: keep running until TMO                                  [shutdown]
# Interactive mode: SHELL=1 (exactly "1"; any other $SHELL value is the caller's login shell and ignored)
#            launchd job org.xnu-um.shell runs SHELL_BIN [/bin/zsh] -i as root on /dev/console (stdin/out/err
#            opened by the job itself so the console becomes its controlling tty), respawned when it exits. docker
#            gets -i (and -t when stdin is a terminal); the host passes its stdin to the serial console (serial=3).
#            Default TMO is 0 (no timeout) in this mode. SHELL_USER=NAME: the shell runs as NAME, as for CMD_USER.
# Without CMD/SHELL=1 both jobs are rewritten with Disabled=true if a previous run installed them.
#
# Boot-args (each one is needed):
#   -v                        verbose boot: kernel printf and launchd's boot-task output reach the console.
#   debug=0x14e               osfmk/kern/debug.h: DB_PRT 0x2 (panic print to serial) | DB_NMI 0x4 | DB_KPRT 0x8
#                             (kprintf to the console) | DB_ARP 0x40 | 0x100 (obsolete DB_LOG_PI_SCRN); the flag
#                             set every xnu-um boot uses.
#   serial=3                  SERIALMODE_OUTPUT|SERIALMODE_INPUT: serial console in and out, which is the host's
#                             stdout/stdin on xnu-um.
#   rd=hostfs                 root device: UMHostFS export 0. Without it the kernel waits for an IOMedia root.
#   allow_legacy_mach_msg=1   accept the legacy mach_msg_trap (31) next to mach_msg2 (kept
#                             on for our own test binaries; harmless for Apple's libsystem_kernel).
#   ignition_level=1          dyld's libignition (pid 1): run only the dylib_cache stage, which opens the shared
#                             cache from the system volume's System/Library/dyld/. The default (0x5) first mounts
#                             Preboot through APFS role lookups (fsctl APFSIOC_GET_DEV_BY_ROLE), which hostfs does
#                             not have ("failed to lookup preboot: 25") and then finds no cache.
#   um_quarantine_stub=1      machine layer: a stand-in "Quarantine" MACF policy while the real Quarantine.kext is not
#                             loaded (ignored when it is). Without it cfprefsd exits 254 in a loop (its
#                             __mac_syscall("Quarantine", 0x57) gets ENOPOLICY) and every CFPreferences client,
#                             e.g. sw_vers, hangs.
#   panic_on_crash_disabled=1 stock XNU: do not panic when a launchd-critical daemon (e.g. applekeystored, which
#                             aborts on the missing Sandbox policy) exits; for development boots until Sandbox.kext
#                             loads.
# Host options:
#   --hostfs root=$RUNROOT,ci=1,sealed=1
#                                 export 0; ci=1 (spelled out: a bare `ci` parses as 0) makes it case-insensitive
#                                 like APFS on macOS. Not ro=1, because launchd remounts / rw (mount -P 2 runs
#                                 hostfs.fs/Contents/Resources/mount_hostfs -o update) and the Data paths
#                                 (/private, /Library, /Users, /System/Library/Caches, ...) are written during boot.
#                                 sealed=1 (docs/hostfs.md "Safety") keeps everything else
#                                 read-only, like the sealed system volume: mutations outside the directories
#                                 carrying user.xnu-um.rw (every /usr/share/firmlinks target and System/Volumes/*
#                                 except Preboot, set by tools/macos-root/mklayout.py) return EROFS.
#   --hostfs root=$RUNROOT,ci=1,sealed=1,id=1
#                                 export 1, the same tree again: mount_hostfs mounts it at /System/Volumes/Data
#                                 right after mount-phase-2's rw update of / (drivers/UMHostFS/tools/mount_hostfs),
#                                 so the Data volume has a real mount (f_mntfromname hostfs1, nobrowse), which
#                                 applekeystored (keystore-init) and the volume-group lookups need. The firmlinked
#                                 paths (/private, /Library, ...) are the same host files under both mounts; a file
#                                 open through both paths has two vnodes, so their caches are not shared. DATA=0
#                                 leaves it out; it is also left out for run roots whose System/Volumes/Data is a
#                                 symlink to the root instead of a directory.
#   --hostfs root=$RUNROOT/private/var/db/dslocal,ci=1,id=2
#                                 export 2: mount_hostfs mounts it at /private/var/db/dslocal next to the Data
#                                 mount, as f_fstypename apfs from /dev/hostfs2, so opendirectoryd's SecureToken code
#                                 finds an "APFS" volume there (on hostfs it SIGSEGVs after every successful local
#                                 auth). After that mount dslocal is only reached through
#                                 it. A kernel or mount_hostfs without support for it leaves it unused. DSLOCAL=0 (or DATA=0) leaves it out
#   XNU_UM_DUMP_ON_TERM=0|1 [1]   1: the host writes its vCPU registers and backtraces to the log when `timeout`
#                                 terminates the run; 0: no such dump (the variable is not passed to the container).
#   --cap-add SYS_PTRACE --security-opt seccomp=unconfined   the SKAS userspace engine uses ptrace.
set -euo pipefail
case "${1:-}" in -h|--help) sed -n '4,/^set -euo pipefail$/{/^#/{s/^# \{0,1\}//;p}}' "$0"; exit 0;; esac
{   # the whole script is parsed before it runs: editing it while a boot is in progress cannot break that boot
PREP_T0=$EPOCHREALTIME                              # prep time (printed before the guest container starts)
R=$(cd "$(dirname "$0")/.." && pwd -P)              # -P: the masks and binds below compare resolved paths
K=$(dirname "$R")                                   # mounted as /k; $R and $M both live under it
KR=/k/${R##*/}                                      # this tree in the container, under its own folder name
case "${R##*/}" in ''|.*|*[!A-Za-z0-9._+-]*) echo "run-macos: the tree's folder name ${R##*/} must be a plain name (A-Z a-z 0-9 . _ + -)"; exit 1 ;; esac
[ "${OS27:-0}" = 1 ] && M=${M:-$K/macos27}
M=${M:-$K/macos26}
# RUN/OVL (overlay, the default) or an explicit RUNROOT (classic root directory)
if [ -n "${RUNROOT:-}" ]; then
	[ -n "${OVL:-}${RUN:-}" ] && { echo "run-macos: set RUNROOT or RUN/OVL, not both"; exit 1; }
	[ "${AUTOLOGIN:-0}" = 1 ] && { echo "run-macos: AUTOLOGIN=1 is a layer: it needs RUN/OVL, not RUNROOT"; exit 1; }
else
	OVL=${OVL:-${RUN:-default}}
	RUNROOT=
fi
KERNEL=${KERNEL:-xnu/out/xnu-um.kernel}
# FAST=1 (header): checks, host program, boot-args and host variables of the fast mode. With FAST=0 nothing here is used
FASTBA=(); FASTE=()
fastno() { echo "run-macos: FAST=1: $*"; exit 1; }
case "${FAST:-0}" in
0) ;;
1)	[ "$(uname -m)" = x86_64 ] || fastno "x86_64 only, this is $(uname -m)"
	[ -z "${HOSTBIN:-}" ] || fastno "name the host program with FAST_HOSTBIN, not with HOSTBIN"
	[ "${XNU_UM_SKAS_RUN:-${SKAS_RUN:-ring}}/${XNU_UM_MODE:-ring}" = ring/ring ] ||
		fastno "only with the ring engine: leave SKAS_RUN, XNU_UM_SKAS_RUN and XNU_UM_MODE unset"
	for v in XNU_UM_INPROC XNU_UM_SHAPE_B; do
		[ "${!v-1}" = 1 ] || fastno "not possible with $v=${!v}; for the normal mode leave FAST unset"
	done
	for a in "$@"; do case "$a" in
		um_inproc=1|um_shape_b=2|um_pvlock=0|um_kb_user=?*) ;;
		um_inproc=*|um_shape_b=*|um_pvlock=*|um_kb_user=*)
			fastno "not possible with $a; for the normal mode leave FAST unset" ;;
	esac; done
	HOSTBIN=${FAST_HOSTBIN:-host/build/x86_64/fast/xnu-um}
	p=$HOSTBIN; case "$p" in /k/*) p=$K/${p#/k/} ;; /*) ;; *) p=$R/$p ;; esac
	[ -f "$p" ] && [ -x "$p" ] || fastno "no fast host program $p (make -C host builds it; FAST_HOSTBIN names another)"
	[ "$(head -c 2 "$p" | tr -d '\0')" = '#!' ] || grep -aqF 'is not linked at its fixed address' "$p" ||
		fastno "$p is not a fast host program"
	p=$KERNEL; case "$p" in /k/*) p=$K/${p#/k/} ;; /*) ;; *) p=$R/$p ;; esac
	grep -aqF um_inproc "$p" 2>/dev/null || fastno "no fast mode in the kernel $p"
	FASTBA=(um_shape_b=2 um_inproc=1 'um_kb_user=*' um_heapf=3 um_sysrw=1 um_pvlock=0 um_ip_prewait=1 um_kb_keep=1
		um_kb_light=1 um_spin_yield=1 um_hosted=1 um_lock_one=1 um_lock_sleep=50 um_enter_share=1)
	XNU_UM_SHAPE_B=1 XNU_UM_INPROC=1 XNU_UM_INPROC_SYSRW=${XNU_UM_INPROC_SYSRW-1} XNU_UM_SYSRW=${XNU_UM_SYSRW:-0}
	XNU_UM_GSBASE_INSN=${XNU_UM_GSBASE_INSN-1} XNU_UM_SLOT_WAKE1=${XNU_UM_SLOT_WAKE1-1}
	for v in XNU_UM_SHAPE_B XNU_UM_GSBASE_INSN XNU_UM_SLOT_WAKE1 "${!XNU_UM_INPROC@}"; do FASTE+=(-e "$v=${!v}"); done
	HOST_PIN=0      # the layers name the normal host program
	echo "run-macos: FAST=1: WARNING: isolation is WEAK: a guest program can read the memory of the kernel and of the" \
	    "host program, and one made for it can write there. Only for programs you trust." >&2 ;;
*) echo "run-macos: FAST must be 0 or 1"; exit 1 ;;
esac
HOSTBIN=${HOSTBIN:-host/build/x86_64/xnu-um}
SEALED=${SEALED:-1}
USERCMD=${CMD:-}
ISHELL=0; [ "${SHELL:-}" = 1 ] && ISHELL=1
SHELL_BIN=${SHELL_BIN:-/bin/zsh}
[ -n "$USERCMD" ] && [ "$ISHELL" = 1 ] && { echo "run-macos: set CMD or SHELL=1, not both"; exit 1; }
# GUI=1: the display stack. Named GUI, not DISPLAY: X11 exports DISPLAY in many shells
[ "${DISPLAY:-}" = 1 ] && GUI=1   # DISPLAY=1 = GUI=1; X11's DISPLAY (":0", "host:0.0") never equals "1"
# OS27=1 (header): checks and defaults of macOS 27. With OS27=0 nothing here is used
OS27=${OS27:-0}; OS27BA=; OS27LOW=; OS27KC=
case "$OS27" in
0) ;;
1)	for v in NET OSK AUTOLOGIN SLIDE_SHARE; do
		[ "${!v:-0}" = 0 ] || { echo "run-macos: OS27=1: not possible with $v=${!v}"; exit 1; }
	done
	[ -z "$RUNROOT" ] || { echo "run-macos: OS27=1 needs RUN/OVL, not RUNROOT"; exit 1; }
	[ "${K_RO:-1}" = 1 ] || { echo "run-macos: OS27=1 always runs with K_RO=1"; exit 1; }
	K_RO=1
	M=$(realpath -e "$M") && [ -d "$M/root" ] || { echo "run-macos: OS27=1: no macOS 27 root $M/root"; exit 1; }
	OVL_LAYER=${OVL_LAYER:-$M/layer/xnu-um}
	[ -d "$OVL_LAYER" ] || { echo "run-macos: OS27=1: no layer $OVL_LAYER (OVL_LAYER)"; exit 1; }
	for b in ${OS27_LAYERS-data27 sec27 lang27 desk27 cx27e cx27d cx27 full27}; do
		case "$b" in */*) ;; *) b=$M/layer/$b ;; esac
		bp=$(realpath -e "$b") && [ -d "$bp" ] || { echo "run-macos: OS27_LAYERS: no folder $b"; exit 1; }
		case "$bp" in *[:,[:space:]]*) echo "run-macos: OS27_LAYERS: $bp: no colon, comma or space"; exit 1 ;; "$K"/*) ;;
		*) echo "run-macos: OS27_LAYERS: $bp must be under $K"; exit 1 ;; esac
		OS27LOW="$OS27LOW:/k${bp#"$K"}"
	done
	KC=${KC:-1} KC_SYS=${KC_SYS:-1}
	if [ "$KC" = 1 ] || [ -n "${KEXT_BUNDLES:-}" ] || [ "${GUI:-0}" = 1 ]; then
		OS27KC=$(realpath -e "${KC_ROOT:-$K/macos26/root}") || { echo "run-macos: OS27=1: no KC_ROOT"; exit 1; }
		case "$OS27KC" in "$K"/*) ;; *) echo "run-macos: KC_ROOT must be under $K"; exit 1 ;; esac
	fi
	KEXTS=${KEXTS:-com.apple.iokit.IOSurface com.apple.iokit.IOHIDFamily com.apple.iokit.IOGraphicsFamily com.apple.iokit.IOPCIFamily}
	OS27BA="launchdsuffix=um um_os27=1 um_cs16k=1 um_a64sr=1 um_a64exec=1 um_a64ent=1 um_a64lv=1 um_a64_memadd=64"
	OS27BA="$OS27BA disable_exc_resource=1"
	if [ "${GUI:-0}" = 1 ]; then
		if [ -z "${KEXT_BUNDLES:-}" ]; then
			KEXT_BUNDLES=
			for b in UMPCIBridge UMDisplay UMIOMFB ReimsGraphics; do
				b=${GUI_KEXT_DIR:-$R/build/kexts}/$b.kext
				if [ ! -f "$b/Contents/Info.plist" ]; then
					[ "${b##*/}" = ReimsGraphics.kext ] || { echo "run-macos: OS27=1 GUI=1: no $b"; exit 1; }
					echo "run-macos: OS27=1 GUI=1: no $b: going on without a graphics driver" >&2
					continue
				fi
				KEXT_BUNDLES="$KEXT_BUNDLES $b"
			done
		fi
		OS27BA="$OS27BA um_dtdisp=1"
		for b in $KEXT_BUNDLES; do
			case "$(basename "$b")" in UMIOMFB.kext*) OS27BA="$OS27BA um_iomfb=1"; break ;; esac
		done
		MEM=${MEM:-3G} GUI_DK=${GUI_DK-}
	fi
	CPUS=${CPUS:-2} XNU_UM_SYSRW=${XNU_UM_SYSRW:-0} OVL_WARM=0 LEAN_LAYER=0
	LEAN_LIST=${LEAN_LIST:-$R/tools/macos-root/os27-disabled.plist}
	[ "$ISHELL" = 1 ] || TMO=${TMO:-600} ;;
*) echo "run-macos: OS27 must be 0 or 1"; exit 1 ;;
esac
GPUO=
case "${GPU_PAIR:-off}" in off) ;; *) echo "run-macos: GPU_PAIR is gone, ignored: GPU_PAIR=$GPU_PAIR" >&2 ;; esac
if [ "${GUI:-0}" = 1 ] && [ "$OS27" = 0 ]; then
	KC_SYS=${KC_SYS:-1}
	KEXTS_ADD="${KEXTS_ADD:+$KEXTS_ADD }com.apple.iokit.IOGraphicsFamily com.apple.iokit.IOSurface com.apple.AppleGraphicsDeviceControl com.apple.AppleGPUWrangler"
	# every published UM*.kext (tools/kext-publish.sh): the three the display stack needs first, then the rest
	# by name. UMNet and UMSMC belong to NET=1 and OSK=1
	GKD=$(realpath -e "${GUI_KEXT_DIR:-$R/build/kexts}") && [ -d "$GKD" ] ||
		{ echo "run-macos: GUI_KEXT_DIR ${GUI_KEXT_DIR:-}: not a directory"; exit 1; }
	case "$GKD" in "$K"/*) ;; *) echo "run-macos: GUI_KEXT_DIR must be under $K"; exit 1 ;; esac
	[ -n "${GUI_KEXT_DIR:-}" ] && echo "run-macos: GUI=1: kexts from GUI_KEXT_DIR $GKD" >&2
	GK=
	for b in UMPlatform UMDisplay UMHID; do
		[ -f "$GKD/$b.kext/Contents/Info.plist" ] ||
			{ echo "run-macos: GUI=1: no $GKD/$b.kext (publish it with tools/kext-publish.sh)"; exit 1; }
		GK="$GK $b"
	done
	for p in "$GKD"/UM*.kext; do
		b=$(basename "$p" .kext)
		# UMGPU is not part of the display stack: a UMGPU.kext still published in $GKD is not loaded
		case " UMPlatform UMDisplay UMHID UMNet UMSMC UMGPU ${GUI_KEXTS_SKIP:-} " in *" $b "*) continue ;; esac
		[ -f "$p/Contents/Info.plist" ] || { echo "run-macos: GUI=1: $p has no Contents/Info.plist, skipped" >&2; continue; }
		GK="$GK $b"
	done
	for b in $GK; do KEXT_BUNDLES="${KEXT_BUNDLES:+$KEXT_BUNDLES }$GKD/$b.kext"; done
	GPUO="--gpu off=1"   # older hosts still have the gpu0 backend: off keeps Vulkan closed
	echo "run-macos: GUI=1: kexts$GK; $GPUO" >&2
fi
# PCI_SLOT (header): the checks; the boot-arg, the mount and the fast mode's variable follow below
PCIF=; PCIO=; PCIE=(); PCIG=()
pcino() { echo "run-macos: PCI_SLOT: $*"; exit 1; }
if [ -n "${PCI_SLOT:-}" ]; then
	[ "$(uname -m)" = x86_64 ] || pcino "x86_64 only, this is $(uname -m)"
	PCIF=$(realpath -e "${PCI_SLOT%%,*}" 2>/dev/null) && [ -f "$PCIF" ] || pcino "no file ${PCI_SLOT%%,*}"
	[ -x "$PCIF" ] || pcino "$PCIF is not executable"
	for f in "$K/osk.txt" "${XNU_UM_OSK_FILE:-$K/osk.txt}" "$K"/scratch/rootfs/slide-seed.* \
	    "${XDG_RUNTIME_DIR:-/run}/xnu-um/slide-seed"; do
		[ ! "$PCIF" -ef "$f" ] || pcino "refused (holds a secret): $PCIF"
	done
	case "$PCIF" in *[,\"$'\n']*) pcino "$PCIF: no comma, quote or line break" ;; esac
	[[ ${PCIF##*/} =~ ^[A-Za-z0-9._+-]+$ ]] || pcino "${PCIF##*/}: only letters, digits and ._+- in the name"
	PCIO="--pci-slot dev=/pci-slot/${PCIF##*/}"
	case "$PCI_SLOT" in *,*)
		o=${PCI_SLOT#*,}
		kv='[a-z0-9_]+=[A-Za-z0-9._/:+@=-]+'
		[[ $o =~ ^$kv(,$kv)*$ ]] || pcino "not key=value,...: $o"
		case ",$o" in *,dev=*) pcino "the program comes first, without dev=: $o" ;; esac
		case ",$o," in *,wsl=1,*)      # WSL2's GPU: the host program gives it on to the device (docs/pci-slot.md)
			[ -c /dev/dxg ] || pcino "wsl=1: no character device /dev/dxg on this host"
			for f in lib drivers; do [ -d "/usr/lib/wsl/$f" ] || pcino "wsl=1: no folder /usr/lib/wsl/$f on this host"; done
			PCIG=(--device /dev/dxg --mount "type=bind,src=/usr/lib/wsl,dst=/usr/lib/wsl,readonly") ;;
		esac
		PCIO="$PCIO,$o" ;;
	esac
	case " $* " in *" um_pcislot=0 "*) pcino "not possible with um_pcislot=0" ;; esac
	for f in "um_pcislot $KERNEL" "pci-slot $HOSTBIN"; do
		p=${f#* }; case "$p" in /k/*) p=$K/${p#/k/} ;; /*) ;; *) p=$R/$p ;; esac
		if [ "$(head -c 2 "$p" 2>/dev/null | tr -d '\0')" = "#!" ]; then
			! grep -qF -e --pci-slot "$p" || pcino "the wrapper $p gives --pci-slot itself"
		else
			grep -aqF "${f%% *}" "$p" 2>/dev/null || pcino "$p has no PCI slot"
		fi
	done
	case " ${KEXT_BUNDLES:-} " in *UMPCIBridge.kext*) ;;
	*) echo "run-macos: PCI_SLOT: UMPCIBridge.kext is not loaded: no driver will see the device" >&2 ;; esac
fi
# SCREEN_PNG=DIR (under $K): the display backend saves each changed frame as a PNG there (host --display png=;
# SCREEN_PNG_MS [2000] between checks, SCREEN_PNG_MAX [300] files). Off by default (headless does no pixel work)
DISPO=
if [ -n "${SCREEN_PNG:-}" ]; then
	mkdir -p "$SCREEN_PNG"; SPD=$(realpath -e "$SCREEN_PNG")
	case "$SPD" in "$K"/*) ;; *) echo "run-macos: SCREEN_PNG must be under $K"; exit 1 ;; esac
	DISPO="--display sink=headless,png=/k${SPD#"$K"},pngms=${SCREEN_PNG_MS:-2000},pngmax=${SCREEN_PNG_MAX:-300}"
	echo "run-macos: SCREEN_PNG: frames to $SPD" >&2
fi
# INPUT_SCRIPT=FILE (under $K): the display backend replays it into the guest's keyboard/mouse (input0, UMHID) once,
# timed from host start (host/dev/display/inscript.c: wait MS, type TEXT, tap USAGE, key USAGE 0|1, abs X Y,
# rel DX DY, button N 0|1, click N, scroll DX DY, reset). Nothing listens; it is a file read at start
if [ -n "${INPUT_SCRIPT:-}" ]; then
	ISF=$(realpath -e "$INPUT_SCRIPT") && [ -f "$ISF" ] || { echo "run-macos: INPUT_SCRIPT $INPUT_SCRIPT: no such file"; exit 1; }
	case "$ISF" in "$K"/*) ;; *) echo "run-macos: INPUT_SCRIPT must be under $K"; exit 1 ;; esac
	case "$ISF" in *[[:space:],]*) echo "run-macos: INPUT_SCRIPT $ISF: no spaces or commas"; exit 1 ;; esac
	if [ -n "$DISPO" ]; then DISPO="$DISPO,input=/k${ISF#"$K"}"; else DISPO="--display sink=headless,input=/k${ISF#"$K"}"; fi
	echo "run-macos: INPUT_SCRIPT: $ISF replayed into input0" >&2
fi
# VIEW=1: interactive viewer (host/dev/display/vnc.c). The display backend serves RFB 3.8 (VNC) on a
# filesystem unix socket only (no TCP listener at all): mode 0600 in a 0700 directory, peers of another uid refused.
# VIEW_SOCK overrides the path [$K/scratch/<RUN>/view.sock]. Remote use: your own SSH local forward,
#   ssh -L 127.0.0.1:5900:<socket path> <this host>
# then a VNC client on localhost:5900. Keyboard and pointer go to the guest (input0).
if [ "${VIEW:-0}" = 1 ]; then
	VS=${VIEW_SOCK:-$K/scratch/${OVL:-view}/view.sock}; VD=$(dirname "$VS"); VSC=/k${VS#"$K"}
	case "$VS" in "$K"/*) ;; *) echo "run-macos: VIEW_SOCK must be under $K"; exit 1 ;; esac
	case "$VS" in *[[:space:],]*) echo "run-macos: VIEW_SOCK $VS: no spaces or commas"; exit 1 ;; esac
	[ ${#VS} -lt 104 ] || { echo "run-macos: VIEW_SOCK $VS: too long for a unix socket path"; exit 1; }
	mkdir -p "$VD" && chmod 0700 "$VD" || { echo "run-macos: VIEW: cannot make $VD mode 0700"; exit 1; }
	if [ -e "$VS" ] || [ -L "$VS" ]; then "$R/tools/trash.sh" "$VS" >&2 || exit 1; fi   # never deleted, moved aside
	if [ -n "$DISPO" ]; then DISPO="$DISPO,vnc=$VSC"; else DISPO="--display sink=headless,vnc=$VSC"; fi
	echo "run-macos: VIEW: VNC viewer on unix socket $VS (mode 0600, same uid only; no TCP)" >&2
	echo "run-macos: VIEW: from your laptop: ssh -L 127.0.0.1:5900:$VS $(hostname -f 2>/dev/null || hostname)   then a VNC client on localhost:5900" >&2
fi
# VIEW=window: the guest's screen in a window of this machine's desktop (host/dev/display/umview.c --window, SDL2 from
# the desktop session). The display backend shares the screen on a filesystem unix socket only (share=; no TCP
# listener at all): mode 0600 in a 0700 directory, peers of another uid refused. The viewer maps guest RAM read-only
# (no pixel is copied by the host) and sends keyboard and pointer back (share v3). Nothing graphical starts here or in
# the container: this prints the one command to run in your desktop session. VIEW_SOCK overrides the path
# [$K/scratch/<RUN>/window.sock]. Closing the window ends only the viewer; the same command connects again.
if [ "${VIEW:-0}" = window ]; then
	VS=${VIEW_SOCK:-$K/scratch/${OVL:-view}/window.sock}; VD=$(dirname "$VS"); VSC=/k${VS#"$K"}
	case "$VS" in "$K"/*) ;; *) echo "run-macos: VIEW_SOCK must be under $K"; exit 1 ;; esac
	case "$VS" in *[[:space:],]*) echo "run-macos: VIEW_SOCK $VS: no spaces or commas"; exit 1 ;; esac
	[ ${#VS} -lt 104 ] || { echo "run-macos: VIEW_SOCK $VS: too long for a unix socket path"; exit 1; }
	mkdir -p "$VD" && chmod 0700 "$VD" || { echo "run-macos: VIEW: cannot make $VD mode 0700"; exit 1; }
	if [ -e "$VS" ] || [ -L "$VS" ]; then "$R/tools/trash.sh" "$VS" >&2 || exit 1; fi   # never deleted, moved aside
	if [ -n "$DISPO" ]; then DISPO="$DISPO,share=$VSC"; else DISPO="--display sink=headless,share=$VSC"; fi
	UV=$R/host/dev/display/build/umview
	echo "run-macos: VIEW=window: screen shared on unix socket $VS (mode 0600, same uid only; no TCP)" >&2
	[ -x "$UV" ] ||
		echo "run-macos: VIEW=window: build the viewer once, outside the container: make -C $R/host/dev/display build/umview" >&2
	echo "run-macos: VIEW=window: in your desktop session on this machine: $UV --window $VS" >&2
	[ "${LAT:-0}" = 1 ] &&
		echo "run-macos: LAT=1: picture lag (X,Y: a window's title bar; L,T,R,B: that window's box):" \
			"$UV --window --lag X,Y --lag-box L,T,R,B $VS" >&2
fi
case "${VIEW:-0}" in 0|1|window) ;; *) echo "run-macos: VIEW=$VIEW: 0, 1 (VNC) or window"; exit 1 ;; esac
# PCI_SLOT with pic=1: the device's picture memory is the picture of the viewers and of SCREEN_PNG (--display pic=1);
# the guest framebuffer is then reported disconnected (docs/display.md)
case ",${PCI_SLOT:-}," in *,pic=1,*)
	if [ -n "$DISPO" ]; then DISPO="$DISPO,pic=1"; else DISPO="--display sink=headless,pic=1"; fi
	echo "run-macos: PCI_SLOT pic=1: the viewers show the device's screen" >&2 ;;
esac
# LAT=1 (measurement): the host splits input -> shown of the window viewer into its steps (--display lat=1)
if [ "${LAT:-0}" = 1 ] && [ -n "$DISPO" ]; then DISPO="$DISPO,lat=1"; fi
# LOOKMS=N (1..16): after the window's input the host also looks at the device's scanout every N ms (--display lookms=N)
case "${LOOKMS:-0}" in
	0) ;;
	[1-9]|1[0-6]) if [ -n "$DISPO" ]; then DISPO="$DISPO,lookms=$LOOKMS"; fi ;;
	*) echo "run-macos: LOOKMS=$LOOKMS: 0..16"; exit 1 ;;
esac
# VBPHASE=MS (1..16): the host's vblank MS after the guest's, as the PCI_SLOT device publishes it (--display vbphase=MS)
case "${VBPHASE:-0}" in
	0) ;;
	[1-9]|1[0-6]) if [ -n "$DISPO" ]; then DISPO="$DISPO,vbphase=$VBPHASE"; fi ;;
	*) echo "run-macos: VBPHASE=$VBPHASE: 0..16"; exit 1 ;;
esac
# FRAMES=1: the PCI_SLOT device names complete frames, shown at once and answered when shown (--display frames=1)
case "${FRAMES:-0}" in
	0) ;;
	1) if [ -n "$DISPO" ]; then DISPO="$DISPO,frames=1"; fi ;;
	*) echo "run-macos: FRAMES=$FRAMES: 0 or 1"; exit 1 ;;
esac
# HZ=N (10..240): the host display's refresh (--display refresh=N); a slot device keeps its own (reims-shell: +hz=N)
case "${HZ:-}" in
	'') ;;
	[1-9][0-9]|1[0-9][0-9]|2[0-3][0-9]|240)
		if [ -n "$DISPO" ]; then DISPO="$DISPO,refresh=$HZ"; else DISPO="--display sink=headless,refresh=$HZ"; fi
		case ",${PCI_SLOT:-}" in *,arg=*+hz="$HZ"*|'') ;;
		*) echo "run-macos: HZ=$HZ: the slot device keeps its own refresh (reims-shell: arg=WxH+hz=$HZ)" >&2 ;; esac ;;
	*) echo "run-macos: HZ=$HZ: 10..240"; exit 1 ;;
esac
OSKE=()      # OSK=1: only the key file's path goes to the host; its contents are never touched here
SMCO=
if [ "${OSK:-0}" = 1 ]; then
	OSKF=$(realpath -e "${XNU_UM_OSK_FILE:-$K/osk.txt}" 2>/dev/null) && [ -f "$OSKF" ] ||
		{ echo "run-macos: OSK=1: no key file ${XNU_UM_OSK_FILE:-$K/osk.txt} (set XNU_UM_OSK_FILE)"; exit 1; }
	case "$OSKF" in "$K"/*) ;; *) echo "run-macos: OSK=1: $OSKF must be under $K (the container sees only $K)"; exit 1 ;; esac
	case "$OSKF" in "$R"/*|"$(realpath -e "$M")"/*)
		echo "run-macos: OSK=1: keep the key file outside $R and $M (repository / guest-visible trees)"; exit 1 ;; esac
	case "$OSKF" in *[[:space:]]*) echo "run-macos: OSK=1: $OSKF: no spaces"; exit 1 ;; esac
	case "$(stat -c %a "$OSKF")" in ?00) ;; *) echo "run-macos: OSK=1: warning: $OSKF is readable by group/others (chmod 600)" >&2 ;; esac
	[ "${KC:-1}" = 1 ] || { echo "run-macos: OSK=1 needs KC=1 (com.apple.Dont_Steal_Mac_OS_X comes from the boot KC)"; exit 1; }
	[ -f "$R/build/kexts/UMSMC.kext/Contents/Info.plist" ] ||
		{ echo "run-macos: OSK=1: no $R/build/kexts/UMSMC.kext (publish it with tools/kext-publish.sh)"; exit 1; }
	KEXT_BUNDLES="${KEXT_BUNDLES:+$KEXT_BUNDLES }$R/build/kexts/UMSMC.kext"
	KEXTS_ADD="${KEXTS_ADD:+$KEXTS_ADD }com.apple.Dont_Steal_Mac_OS_X"
	# the host must have the smc module, or DSMOS just waits ("Waiting for DSMOS"); a wrapper script is trusted
	HB=$HOSTBIN; case "$HB" in /*) ;; *) HB=$R/$HB ;; esac
	if [ -f "$HB" ] && [ "$(head -c 2 "$HB")" != "#!" ] && ! grep -a -q 'smc: Apple SMC present' "$HB"; then
		echo "run-macos: OSK=1: $HOSTBIN has no smc module (host/dev/smc); build the host again or" \
		    "name another one with HOSTBIN"; exit 1
	fi
	OSKE=(-e "XNU_UM_OSK_FILE=/k${OSKF#"$K"}")
	SMCO="--smc osk=/k${OSKF#"$K"}"
	echo "run-macos: OSK=1: SMC key file $OSKF (path only)" >&2
fi
if [ -z "${MEM:-}" ]; then MEM=1G; { [ "${SHELL:-}" = 1 ] || [ "${KC_SYS:-0}" = 1 ]; } && MEM=2G; fi
if [ -z "${CPUS:-}" ]; then CPUS=2; [ "${XNU_UM_MODE:-}" = coloc ] && CPUS=4; [ "${GUI:-0}" = 1 ] && CPUS=3; fi   # an explicit CPUS= wins
# ring mode by default (host/user/skas/README.md); SKAS_RUN/XNU_UM_SKAS_RUN=ptrace switches back
SKASRUN=${XNU_UM_SKAS_RUN:-${SKAS_RUN:-ring}}
case "${XNU_UM_MODE:-ring}" in
ring) ;;
coloc)
	[ "$SKASRUN" = ring ] || { echo "run-macos: XNU_UM_MODE=coloc needs SKAS_RUN=ring"; exit 1; }
	XNU_UM_SKAS_COLOC=1; SKAS_SPIN=${SKAS_SPIN:-0}; SKAS_SSPIN=${SKAS_SSPIN:-0}
	# vCPU n is pinned to the n-th CPU of the set and wraps, so more vCPUs than CPUs would share one host CPU
	NCPUSET=$(taskset -c "${XNU_UM_CPUSET:-$(taskset -cp $$ | sed 's/.*: //')}" nproc)
	if [ "$CPUS" -gt "$NCPUSET" ]; then
		echo "run-macos: coloc: CPUS $CPUS -> $NCPUSET (CPUs available)" >&2; CPUS=$NCPUSET
	fi ;;
*) echo "run-macos: XNU_UM_MODE must be ring or coloc"; exit 1 ;;
esac
case "$SKASRUN" in
ring) SKASO="--skas run=ring,spin=${SKAS_SPIN:-5000},sspin=${SKAS_SSPIN:-5000}${SKAS_OPTS:+,$SKAS_OPTS}" ;;
ptrace) SKASO="--skas run=ptrace${SKAS_OPTS:+,$SKAS_OPTS}" ;;
*) echo "run-macos: SKAS_RUN/XNU_UM_SKAS_RUN must be ring or ptrace"; exit 1 ;;
esac
SRWE=()
SRW=${XNU_UM_SYSRW:-auto}
if [ "$SRW" = auto ]; then
	SRW=0; HB=$HOSTBIN; case "$HB" in /*) ;; *) HB=$R/$HB ;; esac
	if [ "$SKASRUN" = ring ] && [ "${XNU_UM_MODE:-}" != coloc ] && [ "$(head -c 2 "$HB" 2>/dev/null)" != '#!' ] &&
	    grep -aqF 'syscall rewrite: %s' "$HB" 2>/dev/null; then SRW=1; fi
fi
case "$SRW" in
0) ;;
1)	[ "$SKASRUN" = ring ] || { echo "run-macos: XNU_UM_SYSRW=1 needs SKAS_RUN=ring"; exit 1; }
	HB=$HOSTBIN; case "$HB" in /*) ;; *) HB=$R/$HB ;; esac
	if [ "$(head -c 2 "$HB" 2>/dev/null)" = '#!' ]; then
		echo "run-macos: XNU_UM_SYSRW=1: HOSTBIN is a wrapper, support not checked (look for \"syscall rewrite:\" in the log)" >&2
	elif ! grep -aqF 'syscall rewrite: %s' "$HB"; then   # also refuses hosts with the rewrite but no kernel-support guard
		echo "run-macos: XNU_UM_SYSRW=1: $HOSTBIN has no guarded syscall rewrite"; exit 1
	fi
	SRWE=(-e XNU_UM_SYSRW=1 -e XNU_UM_SYSRW_LIB=1) ;;
*) echo "run-macos: XNU_UM_SYSRW must be 0, 1 or auto"; exit 1 ;;
esac
# um_pvlock=1 (header) needs both halves; a wrapper HOSTBIN is not looked into, so it stays off there
PVL=0; HB=$HOSTBIN; case "$HB" in /*) ;; *) HB=$R/$HB ;; esac
if [ "$SKASRUN" = ring ] && [ "$(head -c 2 "$HB" 2>/dev/null)" != '#!' ] && grep -aqF op_lock_park "$HB" 2>/dev/null; then PVL=1; fi
if [ "$ISHELL" = 1 ]; then TMO=${TMO:-0}; elif [ -n "$USERCMD" ]; then TMO=${TMO:-360}; else TMO=${TMO:-150}; fi
LOG=
if [ "${1:-}" = "--log" ]; then LOG=$2; shift 2; fi
[ -n "$USERCMD" ] && [ -z "$LOG" ] && mkdir -p "$K/scratch/run-macos" && LOG=$(mktemp "$K/scratch/run-macos/cmd.XXXXXX.log")
OVLW=()      # OVL=<name>: argv prefix that mounts the overlay inside the container (tools/macos-root/ovl-exec.sh)
if [ -n "${OVL:-}" ]; then
	# no run root clone. lower = $OVL_LAYER (xnu-um additions) over the pristine export $M/root, shared
	# read-only by every run; upper/work = $M/ovl/$OVL (the guest's writes, copy-up on first write)
	case "$OVL" in */*|.*|"") echo "run-macos: OVL must be a plain name"; exit 1 ;; esac
	OD=$M/ovl/$OVL
	if [ "${OVL_FRESH:-0}" = 1 ] && [ -e "$OD" ]; then
		mv "$OD" "$OD.old-$(date +%Y%m%d-%H%M%S)"; echo "run-macos: moved the old $OD aside; clean up with: tools/trash.sh $OD.old-<time>" >&2
	fi
	# an upper is only valid over the lower layers it was made on (overlayfs records their origins): $OD/lowers
	# pins them. An existing run takes its whole stack from there, before any current layer symlink or .base pairing
	# is looked at, so rebuilding or switching a layer (even in the middle of an A/B) never breaks a pinned upper.
	# A non-empty upper with no file was made on layer:root. OVL_FRESH=1 starts over on the current one
	OLDL=; LOWERS=
	if [ -d "$OD/upper" ] && [ -n "$(ls -A "$OD/upper")" ]; then OLDL=$(cat "$OD/lowers" 2>/dev/null || true); fi
	WARMD=; LND=; ALD=
	if [ -z "$OLDL" ]; then
		LAYERL=${OVL_LAYER:-$M/layer/xnu-um}
		# the warm layer (tools/macos-root/mkwarm.py, `mkroot.sh warm`): a booted run's frozen upper, so a fresh
		# run starts with the first-boot work (LaunchServices database, logd uuidtext, ...) already done.
		# Versioned layers: every symlink is resolved here, once; the rest of the boot uses only the resolved paths
		WARMD=
		WARML=${OVL_WARM_LAYER:-$M/layer/warm}
		if [ "${OVL_WARM:-1}" = 1 ] && [ -d "$WARML" ]; then WARMD=$(realpath -e "$WARML"); fi
		if [ -n "$WARMD" ] && [ -z "${OVL_LAYER:-}" ] && [ -f "$WARMD.base" ]; then
			WB=$(sed -n 1p "$WARMD.base")   # line 1: the layer it was made on; line 2 (mkroot.sh): the boot-args
			case "$WB" in */*|.*|"") echo "run-macos: $WARMD.base: '$WB' is not a layer name"; exit 1 ;; esac
			LAYERL=$M/layer/$WB
			[ "$(realpath -e "$M/layer/xnu-um" 2>/dev/null)" = "$(realpath -e "$LAYERL" 2>/dev/null)" ] ||
				echo "run-macos: warm layer $(basename "$WARMD") was made on $WB, so that is the layer under it" \
				    "($M/layer/xnu-um -> $(readlink "$M/layer/xnu-um" 2>/dev/null); tools/macos-root/mkroot.sh warm pairs a new one)" >&2
		fi
		LAYERD=$(realpath -e "$LAYERL" 2>/dev/null) && [ -e "$LAYERD/Library/Filesystems/hostfs.fs/Contents/Resources/mount_hostfs" ] ||
			{ echo "run-macos: no overlay layer $LAYERL; build it with: tools/macos-root/mkroot.sh layer"; exit 1; }
		LOWERS="${WARMD:+/k${WARMD#"$K"}:}/k${LAYERD#"$K"}:/k${M#"$K"}/root"
		# LEAN=1: the lean layer (overlayfs whiteouts, `mkroot.sh lean`) over warm, only over the warm/xnu-um
		# versions it was made on (lean-<stamp>.base); otherwise the boot goes on without it (disabled overrides only)
		LND=
		if [ "${LEAN:-1}" = 1 ] && [ "${LEAN_LAYER:-1}" != 0 ]; then
			LNL=${OVL_LEAN_LAYER:-$M/layer/lean}
			if LND=$(realpath -e "$LNL" 2>/dev/null) && [ -d "$LND" ]; then
				LB=$(sed -n 1p "$LND.base" 2>/dev/null || true)
				LH="$(basename "${WARMD:-no-warm}") $(basename "$LAYERD")"
				if [ "$LB" = "$LH" ]; then
					LOWERS="/k${LND#"$K"}:$LOWERS"
					echo "run-macos: LEAN=1: layer $(basename "$LND") hides the paths of tools/macos-root/lean-hide.txt" >&2
				else
					echo "run-macos: LEAN=1: $(basename "$LND") was made on '$LB', this boot's layers are '$LH': not used" \
					    "(rebuild it with: tools/macos-root/mkroot.sh lean)" >&2
					LND=
				fi
			else
				LND=
				echo "run-macos: LEAN=1: no lean layer $LNL (tools/macos-root/mkroot.sh lean): disabled overrides only" >&2
			fi
		fi
		# AUTOLOGIN=1: the auto-login layer on top, only over the warm/xnu-um versions it was made on
		ALD=
		if [ "${AUTOLOGIN:-0}" = 1 ]; then
			ALL=${OVL_AUTOLOGIN_LAYER:-$M/layer/autologin}
			ALD=$(realpath -e "$ALL" 2>/dev/null) && [ -f "$ALD/private/var/db/dslocal/nodes/Default/users/user.plist" ] ||
				{ echo "run-macos: AUTOLOGIN=1: no auto-login layer $ALL; build it with: tools/macos-root/mkroot.sh autologin"; exit 1; }
			AB=$(sed -n 1p "$ALD.base" 2>/dev/null || true)
			AH="$(basename "${WARMD:-no-warm}") $(basename "$LAYERD")"
			[ "$AB" = "$AH" ] || { echo "run-macos: AUTOLOGIN=1: $(basename "$ALD") was made on '$AB', this boot's layers are" \
			    "'$AH'; rebuild it with: tools/macos-root/mkroot.sh autologin"; exit 1; }
			if [ -e "$ALD/private/etc/kcpassword" ]; then
				echo "run-macos: AUTOLOGIN=1: layer $(basename "$ALD"): user (uid 501) logs in automatically" >&2
			else
				echo "run-macos: AUTOLOGIN=1: layer $(basename "$ALD") has no /etc/kcpassword (a build boot or an" \
				    "incomplete build): login window only" >&2
			fi
			LOWERS="/k${ALD#"$K"}:$LOWERS"
		fi
	fi
	# OS27=1: ours, then OS27_LAYERS, then the root. An existing upper keeps the stack it was made on
	if [ "$OS27" = 1 ] && [ -n "$OLDL" ]; then
		for d in ${OLDL//:/ }; do
			[ -d "$K${d#/k}" ] || { echo "run-macos: $OD was made over $OLDL; $K${d#/k} is gone: use OVL_FRESH=1"; exit 1; }
		done
		echo "run-macos: $OD keeps the layers it was made on ($OLDL); OVL_FRESH=1 for the current ones" >&2
		LOWERS=$OLDL; LAYERD=${OLDL%%:*}; LAYERD=$K${LAYERD#/k}
	elif [ "$OS27" = 1 ]; then
		[ ! -d "$OD/upper" ] || [ -z "$(ls -A "$OD/upper")" ] ||
			{ echo "run-macos: $OD does not say which layers it was made on: use OVL_FRESH=1"; exit 1; }
		LOWERS="/k${LAYERD#"$K"}$OS27LOW:/k${M#"$K"}/root"
	fi
	if [ "$OS27" = 1 ]; then
		for f in usr/libexec/xnu-um/a64run usr/appleinternal/sbin/launchd.um; do
			[ -f "$LAYERD/$f" ] || { echo "run-macos: OS27=1: layer $LAYERD has no $f"; exit 1; }
		done
	fi
	if [ -d "$OD/upper" ] && [ -n "$(ls -A "$OD/upper")" ]; then
		[ -n "$OLDL" ] || OLDL="/k${LAYERD#"$K"}:/k${M#"$K"}/root"
		if [ "$OLDL" != "$LOWERS" ]; then
			for d in $(echo "$OLDL" | tr ':' ' '); do
				[ -d "$K${d#/k}" ] || { echo "run-macos: $OD was made over $OLDL; $K${d#/k} is gone: use OVL_FRESH=1"; exit 1; }
			done
			# AUTOLOGIN is part of the stack: an upper keeps it or its absence, never silently
			case "$OLDL" in
			/k*/layer/autologin-*:*) [ "${AUTOLOGIN:-0}" = 1 ] || { echo "run-macos: $OD was made with AUTOLOGIN=1 ($OLDL):" \
			    "set AUTOLOGIN=1, or OVL_FRESH=1 for a run that stops at the login window"; exit 1; } ;;
			*) [ "${AUTOLOGIN:-0}" != 1 ] || { echo "run-macos: $OD was made without AUTOLOGIN ($OLDL): use OVL_FRESH=1"; exit 1; } ;;
			esac
			echo "run-macos: $OD keeps the layers it was made on ($OLDL; $OD/lowers); OVL_FRESH=1 for the current ones" >&2
			LOWERS=$OLDL
			WARMD=; LND=; OLR=$OLDL
			case "$OLDL" in /k*/layer/autologin-*:*) ALD=${OLDL%%:*}; ALD=$K${ALD#/k}; OLR=${OLDL#*:} ;; esac
			case "$OLR" in /k*/layer/lean-*:*) LND=${OLR%%:*}; LND=$K${LND#/k}; OLR=${OLR#*:} ;; esac
			case "$OLR" in /k*/layer/warm-*:*) WARMD=${OLR%%:*}; WARMD=$K${WARMD#/k} ;; esac
			LAYERD=${OLDL%:*}; LAYERD=${LAYERD##*:}; LAYERD=$K${LAYERD#/k}    # the pinned xnu-um layer (next to last)
			[ -e "$LAYERD/Library/Filesystems/hostfs.fs/Contents/Resources/mount_hostfs" ] ||
				{ echo "run-macos: $OD is pinned to $LAYERD, which has no mount_hostfs: use OVL_FRESH=1"; exit 1; }
			[ -z "$ALD" ] || [ -e "$ALD/private/etc/kcpassword" ] ||
				echo "run-macos: AUTOLOGIN=1: pinned layer $(basename "$ALD") has no /etc/kcpassword: login window only" >&2
			# an older pin may lack the cryptex links: loginwindow aborts ("Library not loaded:
			# /usr/lib/libLaunchServicesSupport.dylib") and launchd respawns it every 10 s
			[ -L "$LAYERD/usr/lib/libLaunchServicesSupport.dylib" ] ||
				echo "run-macos: WARNING: $OD is pinned to $(basename "$LAYERD"), which lacks the cryptex links" \
				    "(usr/lib/libLaunchServicesSupport.dylib ...): GUI boots crash loginwindow; use OVL_FRESH=1" >&2
		fi
	fi
	# An older autologin layer carries UMMetal.bundle, which is not used: this boot mounts its -nogpu whiteout over it
	# (no Metal device); upper and $OD/lowers are unchanged. Keep the wording of the lines below (log checkers read
	# them)
	MNTL=$LOWERS
	if [ -n "$ALD" ] && [ -d "$ALD/Library/GPUBundles/UMMetal.bundle" ]; then
		[ -d "$ALD-nogpu" ] || { echo "run-macos: GPU_PAIR=off: there is no $ALD-nogpu (mkroot.sh autologin)"; exit 1; }
		echo "run-macos: GPU pair: GPU_PAIR=off: this boot runs without UMMetal.bundle ($(basename "$ALD")-nogpu)" >&2
		MNTL=${LOWERS/"/k${ALD#"$K"}:"/"/k${ALD#"$K"}-nogpu:/k${ALD#"$K"}:"}
	fi
	# GLASS=1: hide the autologin layer's Reduce transparency preference ($ALD-glass, a whiteout; mkroot.sh autologin)
	if [ -n "$ALD" ] && [ "${GLASS:-0}" = 1 ]; then
		if [ -d "$ALD-glass" ]; then
			MNTL=${MNTL/"/k${ALD#"$K"}:"/"/k${ALD#"$K"}-glass:/k${ALD#"$K"}:"}
			echo "run-macos: GLASS=1: $(basename "$ALD")-glass over the layer: default glass and blur" >&2
		else
			echo "run-macos: GLASS=1: $(basename "$ALD") has no -glass layer (no Reduce transparency preference): unchanged" >&2
		fi
	fi
	# LAYERS_ONLY=1: print the resolved stack and stop (nothing written; tools/macos-root/test_run_macos_layers.py)
	[ "${LAYERS_ONLY:-0}" = 1 ] && { echo "run-macos: lowers $MNTL"; exit 0; }
	# $OD itself and the log keep the caller's umask; what goes into the guest root must be readable for its non-root
	# users (a caller's umask 077 made / private, and launchd retried every non-root daemon for ever)
	mkdir -p "$OD"
	[ -z "$LOG" ] || : >> "$LOG"
	umask 022
	mkdir -p "$OD/upper" "$OD/work"
	[ -e "$OD/lowers" ] || printf '%s\n' "$LOWERS" > "$OD/lowers"
	# an upper directory made by hand (not by copy-up) without user.xnu-um.rw hides the lowers' writable mark, and the
	# sealed export then makes that whole subtree read-only (an upper/Library: /Library). tools/macos-root/rwmarks.py
	# copies the mark back before the mount (~50 ms; skipped for an empty upper)
	if [ -n "$(ls -A "$OD/upper")" ]; then
		IFS=: read -r -a RWL <<< "$(sed "s#^/k/#$K/#; s#:/k/#:$K/#g" "$OD/lowers")"
		python3 -I -B "$R/tools/macos-root/rwmarks.py" "$OD/upper" "${RWL[@]}" >&2
	fi
	for d in "$LAYERD" "$M/root" "$OD" ${WARMD:+"$WARMD"} ${ALD:+"$ALD"} ${LND:+"$LND"}; do
		case "$d" in "$K"/*) ;; *) echo "run-macos: $d must be under $K"; exit 1 ;; esac
	done
	RWROOT=$OD/upper            # where this run's own files are, host side
	MARKS=$LAYERD/private
	CROOT=/tmp/xnu-um-ovl       # the merged view, inside the container
	OVLW=(sh "/k${R#"$K"}/tools/macos-root/ovl-exec.sh" "$MNTL" "/k${OD#"$K"}/upper"
	    "/k${OD#"$K"}/work" "$CROOT")
	RNAME=$OVL
else
	case "$RUNROOT" in "$K"/*) ;; *) echo "run-macos: RUNROOT must be under $K"; exit 1 ;; esac
	[ -e "$RUNROOT/System/Library/dyld/dyld_shared_cache_x86_64h" ] ||
		{ echo "run-macos: $RUNROOT is not a run root; build it with: tools/macos-root/mkroot.sh layout"; exit 1; }
	[ -e "$RUNROOT/Library/Filesystems/hostfs.fs/Contents/Resources/mount_hostfs" ] ||
		{ echo "run-macos: $RUNROOT has no hostfs.fs; run: tools/macos-root/mkroot.sh layout"; exit 1; }
	RWROOT=$RUNROOT
	MARKS=$RUNROOT/private
	CROOT=/k${RUNROOT#"$K"}
	RNAME=$(basename "$RUNROOT")
fi
# Host pin: $LAYERD.host (written when the layer is made) lists host files next to HOSTBIN and the sha256 the layer
# was built and checked against. GUI=1 overlay boots check it and warn on a mismatch (a private host build is allowed); HOST_PIN=strict
# refuses, HOST_PIN=0 skips. A wrapper script as HOSTBIN picks its own host and is not checked
if [ -n "${OVL:-}" ] && [ "${GUI:-0}" = 1 ] && [ "${HOST_PIN:-1}" != 0 ]; then
	HB=$HOSTBIN; case "$HB" in /*) ;; *) HB=$R/$HB ;; esac
	if [ "$(head -c 2 "$HB" 2>/dev/null)" != "#!" ]; then
		for PINF in "$LAYERD.host" ${ALD:+"$ALD.host"}; do
			[ -f "$PINF" ] || continue
			while read -r hn hs _; do
				case "$hn" in ''|'#'*) continue ;; esac
				hf=$(dirname "$HB")/$hn; hv=$(sha256sum "$hf" 2>/dev/null) && hv=${hv%% *}
				[ "$hv" = "$hs" ] && continue
				echo "run-macos: layer $(basename "${PINF%.host}") is pinned to $hn ${hs:0:12} ($PINF); $hf is" \
				    "$(printf %.12s "${hv:-missing}")" >&2
				[ "${HOST_PIN:-1}" = strict ] && exit 1
			done < "$PINF"
		done
	fi
fi
# sealed=1 needs mklayout.py's user.xnu-um.rw marks: without them every Data path (/private/etc, /private/var, ...)
# is read-only and the boot panics in tzinit ("Unlink of zoneinfo symlink failed: Read-only file system")
if [ "$SEALED" = 1 ] && ! python3 -I -B -c 'import os, sys; os.getxattr(sys.argv[1], "user.xnu-um.rw")' \
    "$MARKS" 2>/dev/null; then
	echo "run-macos: $MARKS has no user.xnu-um.rw marks (sealed=1 would make it all read-only);" \
	    "run: tools/macos-root/mkroot.sh layout (RUN=...) or layer   (or SEALED=0)"; exit 1
fi
# launchd jobs for CMD / SHELL=1 (or disable leftovers) and the seeds, written by mkcmd.py into the run root. The
# calls are queued here and run in the guest's own container, under the same overlay mount, just before the host
# (MKPRE, prefixed to HCMD): a separate `docker run` per call cost about 1 s each in prep. The CMD text reaches it
# through the environment (XNU_UM_MKCMD_IN), never the container's stdin (SHELL=1 needs that for the console).
# A failing mkcmd.py stops the container before the host starts ("run-macos: mkcmd.py failed").
MKPRE=
shq() { printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"; }   # POSIX sh single-quoting
mkcmd() {   # mkcmd [--stdin-cmd] ARG...: queue one mkcmd.py call
	local inp="< /dev/null" a c
	[ "$1" = --stdin-cmd ] && { inp=; shift; }
	c="python3 -I -B $(shq "/k${R#"$K"}/tools/macos-root/mkcmd.py") $(shq "$CROOT")"
	for a in "$@"; do c="$c $(shq "$a")"; done
	[ -z "$inp" ] && c="printf '%s\\n' \"\$XNU_UM_MKCMD_IN\" | $c" || c="$c $inp"
	MKPRE="$MKPRE$c && "
}
XNU_UM_MKCMD_IN=
if [ -n "$USERCMD" ]; then
	XNU_UM_MKCMD_IN=$USERCMD
	mkcmd --stdin-cmd --cmd-file /dev/stdin --timeout "${CMD_TIMEOUT:-30}" --delay "${CMD_DELAY:-0}" \
	    --halt "${CMD_HALT:-shutdown}" --process-type "${CMD_PTYPE:-Interactive}" ${CMD_USER:+--as "$CMD_USER"}
elif [ "$ISHELL" = 1 ]; then
	# the guest's TERM: the caller's, when the run root has its terminfo entry (else vt100)
	GTERM=vt100
	case "${TERM:-}" in ""|*/*|.*) ;; *) [ -t 0 ] && [ -e "$M/root/usr/share/terminfo/$(printf %x "'$TERM")/$TERM" ] &&
		GTERM=$TERM ;; esac
	mkcmd --shell "$SHELL_BIN" --term "$GTERM" --process-type "${CMD_PTYPE:-Interactive}" ${SHELL_USER:+--as "$SHELL_USER"}
else
	# no CMD/SHELL: move any leftover xnu-um job out of launchd's way (an old CMD job would run and shut the guest
	# down)
	for j in private/var/db/ManagedConfigurationFiles/BackgroundTaskServices/LaunchDaemons/org.xnu-um.cmd.plist \
	    private/var/db/ManagedConfigurationFiles/BackgroundTaskServices/LaunchDaemons/org.xnu-um.shell.plist \
	    Library/LaunchDaemons/org.xnu-um.cmd.plist Library/LaunchDaemons/org.xnu-um.shell.plist; do
		if [ -e "$RWROOT/$j" ] || [ -L "$RWROOT/$j" ]; then mkcmd --off; break; fi
	done
fi
KCO=
KCD=System/Library/KernelCollections
NETO=
SEEDA=()     # mkcmd.py --put/--seed SRC REL: files installed through the run root (LEAN)
if [ "${NET:-0}" = 1 ]; then
	case "${NET_NETWORK:-bridge}" in
	host|container:*|*[!A-Za-z0-9_.-]*|"") echo "run-macos: NET_NETWORK=$NET_NETWORK: a docker network name, not host or container:..."; exit 1 ;;
	esac
	UMNET_KEXT=${UMNET_KEXT:-$R/build/kexts/UMNet.kext}
	[ -f "$UMNET_KEXT/Contents/Info.plist" ] ||
		{ echo "run-macos: NET=1: no $UMNET_KEXT (drivers/UMNet/build-kext.sh, then tools/kext-publish.sh)"; exit 1; }
	UMNET_KEXT=$(realpath -e "$UMNET_KEXT")   # pin the published version (build/kexts/UMNet.kext is a symlink)
	KEXT_BUNDLES="${KEXT_BUNDLES:+$KEXT_BUNDLES }$UMNET_KEXT"
	NETO="--net slirp${NET_OPTS:+,$NET_OPTS} --kext com.apple.iokit.IONetworkingFamily"
	# a fresh root's SystemConfiguration preferences hold no network set. configd writes one only once IOKit is
	# quiet, which it never is on xnu-um (kernelmanagerd), or after its 240 s WaitQuietTimeout, so en0 stays
	# down for the first 4 minutes. Seed the default set configd would write (en0: IPv4 DHCP, IPv6 automatic) unless
	# the run already has a set (the run's own copy; with OVL the one the overlay shows).
	NETP=Library/Preferences/SystemConfiguration/preferences.plist
	NETC=$RWROOT/$NETP
	if [ -n "${OVL:-}" ] && [ ! -e "$NETC" ]; then
		for d in ${WARMD:+"$WARMD"} "$LAYERD" "$M/root"; do NETC=$d/$NETP; [ -e "$NETC" ] && break; done
	fi
	if [ "${NET_SEED:-1}" = 1 ] && ! grep -qs '<key>CurrentSet</key>' "$NETC"; then
		# NET_SEED=0: no seed (to see configd write the set itself once IOKit is quiet). Written by mkcmd.py through the run root (overlay), so /Library keeps its metadata and sealed=1 rw mark
		SEEDA+=(--put "/k${R#"$K"}/drivers/UMNet/guest/preferences.plist" "$NETP")
		echo "run-macos: NET=1: seeding /$NETP (default network set: en0 DHCP)" >&2
	fi
fi
# LEAN=1 (default): the labels of tools/macos-root/lean-disabled.plist are merged into launchd's system-domain
# disabled list: telemetry, update, iCloud/push/location and Apple-silicon-only daemons stay off.
# LEAN=0 takes exactly those labels out again (also on a run booted with LEAN=1 before)
case "${LEAN:-1}" in 1) LEANM=on ;; 0) LEANM=off ;; *) echo "run-macos: LEAN must be 0 or 1"; exit 1 ;; esac
# LEAN_LIST=FILE (a plist under $K) replaces the list, for trying a new one; LEAN=0 with it takes out that file's labels
LEANL=${LEAN_LIST:-$R/tools/macos-root/lean-disabled.plist}
LEANL=$(realpath -e "$LEANL") || { echo "run-macos: LEAN_LIST $LEAN_LIST: no such file"; exit 1; }
case "$LEANL" in "$K"/*) ;; *) echo "run-macos: LEAN_LIST must be under $K"; exit 1 ;; esac
SEEDA+=(--lean "/k${LEANL#"$K"}" private/var/db/com.apple.xpc.launchd/disabled.plist $LEANM)
# SETUP_DONE=1 (default): mark Setup Assistant as done, as a finished install does. Without /var/db/.AppleSetupDone
# WindowServer runs in "MacBuddy" mode and loginwindow is not started. Seeded only if absent
if [ "${SETUP_DONE:-1}" = 1 ]; then
	SEEDA+=(--seed /dev/null private/var/db/.AppleSetupDone --seed /dev/null private/var/db/.AppleDiagnosticsSetupDone)
fi
# vsdbutil: com.apple.vsdbutil is KeepAlive while /var/db/volinfo.database is missing, and `vsdbutil -i`
# exits without writing it here, so launchd reruns it every 10 s. An empty database (no volume has owners enabled, as
# on a stock install that never ran `vsdbutil -a`) stops the loop. Seeded only if absent
SEEDA+=(--seed /dev/null private/var/db/volinfo.database)
# NOSLEEP=1 (default): powerd's AC timers off, as `pmset -a sleep 0 displaysleep 0 disksleep 0 standby 0 autopoweroff 0
# hibernatemode 0` writes them (tools/macos-root/power-nosleep.plist merged into /Library/Preferences/
# com.apple.PowerManagement.plist; powerd's other keys stay). Stock defaults are 10 min: a logged-in guest idle-sleeps
# and halts ~12 min after login. NOSLEEP=0 leaves the file alone (it does not put the timers back)
case "${NOSLEEP:-1}" in
	1) SEEDA+=(--merge "/k${R#"$K"}/tools/macos-root/power-nosleep.plist" Library/Preferences/com.apple.PowerManagement.plist) ;;
	0) ;;
	*) echo "run-macos: NOSLEEP must be 0 or 1"; exit 1 ;;
esac
if [ -n "${SYSCTL_CONF:-}" ]; then
	SCF=$(realpath -e "$SYSCTL_CONF") || { echo "run-macos: SYSCTL_CONF $SYSCTL_CONF: no such file"; exit 1; }
	case "$SCF" in "$K"/*) ;; *) echo "run-macos: SYSCTL_CONF must be under $K"; exit 1 ;; esac
	SEEDA+=(--put "/k${SCF#"$K"}" private/etc/sysctl.conf)
fi
[ ${#SEEDA[@]} -gt 0 ] && mkcmd "${SEEDA[@]}"
# bluetoothd (in the LEAN list) may only be off where the lean layer hides coreaudiod's BT HAL plug-in, which
# otherwise reconnects to it in a loop: an upper pinned to an older lean layer, LEAN_LAYER=0 and RUNROOT boots keep it
# on (tools/macos-root/lean-btaudio.plist is taken out again after the merge above). AUTOLOGIN=1 boots keep it on too:
# without it the session's ContextStoreAgent retries BTSessionAttach ~2000/s from ~508 s on. bluetoothd misses the 5 s
# SIGTERM, which AUTOLOGIN shutdowns wait for anyway. Login-window and text boots: off
BTON=
if [ "$LEANM" = on ] && [ -z "${LEAN_LIST:-}" ]; then
	if [ "${AUTOLOGIN:-0}" = 1 ]; then
		BTON="AUTOLOGIN=1: bluetoothd stays on (ContextStoreAgent's BTSessionAttach loop without it)"
	elif ! { [ -n "${LND:-}" ] && [ -c "$LND/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver" ]; }; then
		BTON="no lean layer that hides BTAudioHALPlugin.driver: bluetoothd stays on"
	fi
fi
if [ -n "$BTON" ]; then
	echo "run-macos: LEAN=1: $BTON" >&2
	mkcmd --lean "/k${R#"$K"}/tools/macos-root/lean-btaudio.plist" private/var/db/com.apple.xpc.launchd/disabled.plist off
fi
# softwareupdated stays on in AUTOLOGIN=1 boots: with it off Safari's SUAppStoreUpdateController keeps failing its
# lookup and now and then uses a freed proxy object (SIGSEGV in objc_msgSend). It starts on the first request only
# (about 17 MiB resident afterwards). su-noauto.plist turns the automatic checks and downloads off, so a NET=1 guest
# does not fetch updates by itself. Login-window and text boots: off
if [ "$LEANM" = on ] && [ -z "${LEAN_LIST:-}" ] && [ "${AUTOLOGIN:-0}" = 1 ]; then
	echo "run-macos: LEAN=1: AUTOLOGIN=1: softwareupdated stays available (Safari crashes without it), automatic updates off" >&2
	mkcmd --lean "/k${R#"$K"}/tools/macos-root/lean-su.plist" private/var/db/com.apple.xpc.launchd/disabled.plist off
	mkcmd --merge "/k${R#"$K"}/tools/macos-root/su-noauto.plist" Library/Preferences/com.apple.SoftwareUpdate.plist
fi
# LEAN=1 in headless boots (GUI=0) also disables tools/macos-root/lean-headless.plist: corebrightnessd, which with no
# display stays busy and keeps mds/loginwindow/launchd/logd busy too. GUI=1 boots and LEAN=0 take it out again (a run
# root reused across modes); a LEAN_LIST A/B leaves it alone
LHM=$LEANM; [ "${GUI:-0}" = 1 ] && LHM=off
[ -z "${LEAN_LIST:-}" ] && mkcmd --lean "/k${R#"$K"}/tools/macos-root/lean-headless.plist" \
	private/var/db/com.apple.xpc.launchd/disabled.plist $LHM
# LEAN=1, GUI=0 and no OSK=1: also tools/macos-root/lean-nodsmos.plist, mds and loginwindow. Their __TEXT is
# DSMOS-encrypted (SG_PROTECTED_VERSION_1); without the DSMOS hook (OSK=1) the first fetch from it faults into the
# apple-protect pager, which fails and retries every 10 ms in an uninterruptible wait (vm_apple_protect.c), forever:
# two threads in U state (load average 2.0), ~0.8% of a CPU each, and `sample` on them hangs.
# GUI=1, OSK=1 and LEAN=0 take them out again; a LEAN_LIST A/B leaves them alone
LNM=$LHM; [ "${OSK:-0}" = 1 ] && LNM=off
[ -z "${LEAN_LIST:-}" ] && mkcmd --lean "/k${R#"$K"}/tools/macos-root/lean-nodsmos.plist" \
	private/var/db/com.apple.xpc.launchd/disabled.plist $LNM
# LEAN=1 in uid 501's launchd domain (gui/501, disabled.501.plist): tools/macos-root/lean-disabled-user.plist, the
# agents that only crash here. SoftwareUpdateNotificationManager (softwareupdated is in the system list) dies on
# SIGSEGV ~30 s after each login and wakes ReportCrash. LEAN=0 takes them out again
# LEAN_USER_LIST=FILE (a plist under $K) replaces that user list, for trying a new one (as LEAN_LIST does for the system one)
LEANU=${LEAN_USER_LIST:-$R/tools/macos-root/lean-disabled-user.plist}
LEANU=$(realpath -e "$LEANU") || { echo "run-macos: LEAN_USER_LIST $LEAN_USER_LIST: no such file"; exit 1; }
case "$LEANU" in "$K"/*) ;; *) echo "run-macos: LEAN_USER_LIST must be under $K"; exit 1 ;; esac
[ -n "${LEAN_USER_LIST:-}" ] && echo "run-macos: LEAN_USER_LIST: $LEANU (gui/501)" >&2
mkcmd --lean "/k${LEANU#"$K"}" private/var/db/com.apple.xpc.launchd/disabled.501.plist $LEANM
if [ -z "${KC:-}" ]; then
	KC=1
	[ -f "$M/root/$KCD/BootKernelExtensions.kc" ] || { KC=0; echo "run-macos: no $M/root/$KCD/BootKernelExtensions.kc: KC=0" >&2; }
fi
case "${XNU_UM_NAT_MB:-0}" in *[!0-9]*) echo "run-macos: XNU_UM_NAT_MB: give a number of MiB"; exit 1 ;; esac
KCM=$M/root; [ "$OS27" = 0 ] || KCM=$OS27KC     # the root whose kernel collections are used
BOOTID=; KPSEEN=" "
if [ "$KC" = 1 ] || [ -n "${KEXT_BUNDLES:-}" ]; then
	[ -f "$KCM/$KCD/BootKernelExtensions.kc" ] || { echo "run-macos: KC=1/KEXT_BUNDLES: no $KCM/$KCD/BootKernelExtensions.kc"; exit 1; }
	case "$M" in "$K"/*) ;; *) echo "run-macos: M must be under $K for the KC boot"; exit 1 ;; esac
	KCR=/k${KCM#"$K"}/$KCD
	KCO="--kc-boot $KCR/BootKernelExtensions.kc"
	# the System KC is a source too unless KC_SYS=0: com.apple.driver.driverkit.serial (default KEXTS) is only there.
	# Read-only and mapped from the pristine export, so its pages are the host's shared page cache
	[ "${KC_SYS:-}" != 0 ] && [ -f "$KCM/$KCD/SystemKernelExtensions.kc" ] && KCO="$KCO --kc $KCR/SystemKernelExtensions.kc"
	KBSEEN=" "
	for b in ${KEXT_BUNDLES:-}; do     # our own kexts (host/README.md "The loader"); families come from the KCs
		bp=$(realpath -e "$b" 2>/dev/null) && [ -d "$bp" ] || { echo "run-macos: KEXT_BUNDLES: $b: not a .kext directory"; exit 1; }
		case "$KBSEEN" in *" $bp "*) continue ;; esac    # each bundle once (GUI=1, NET=1, OSK=1 and KEXT_BUNDLES may overlap)
		KBSEEN="$KBSEEN$bp "
		case "$bp" in "$K"/*) ;; *) echo "run-macos: KEXT_BUNDLES: $bp must be under $K"; exit 1 ;; esac
		case "$bp" in *[[:space:]]*) echo "run-macos: KEXT_BUNDLES: $bp: no spaces"; exit 1 ;; esac
		KCO="$KCO --kext-bundle /k${bp#"$K"}"
		bn=$(basename "$b"); bn=${bn%%.kext*}; bs=$(cat "$bp/Contents/Info.plist" "$bp"/Contents/MacOS/* | sha256sum) || exit 1
		BOOTID="${BOOTID}run-macos: id kext $bn ${bs%% *} $bp"$'\n'
		for x in ${KEXT_PIN:-}; do
			[ "${x%%=*}" = "$bn" ] || continue
			case "${x#*=}" in ????????????*) ;; *) echo "run-macos: KEXT_PIN: $x: give 12 or more digits"; exit 1 ;; esac
			case "${bs%% *}" in "${x#*=}"*) KPSEEN="$KPSEEN$bn " ;;
			*) echo "run-macos: KEXT_PIN: $bn is ${bs:0:12} ($bp), the test names ${x#*=}"; exit 1 ;; esac
		done
	done
fi
for x in ${KEXT_PIN:-}; do
	case "$KPSEEN" in *" ${x%%=*} "*) ;; *) echo "run-macos: KEXT_PIN: ${x%%=*} is not loaded in this boot"; exit 1 ;; esac
done
if [ "$KC" = 1 ]; then
	# IOSerialFamily + driverkit.serial: IOUserDockChannelSerial.dext matches on IOUserResources and waits for
	# driverkit.serial; without it the registry never goes quiet and IOKit waiters (configd, ...) sit out 240 s
	DEFK="com.apple.security.sandbox com.apple.driver.AppleKeyStore com.apple.security.quarantine \
	    com.apple.AppleSystemPolicy com.apple.iokit.EndpointSecurity com.apple.AppleFSCompression.AppleFSCompressionTypeZlib \
	    com.apple.AppleFSCompression.AppleFSCompressionTypeDataless com.apple.iokit.IOSerialFamily"
	case "$KCO" in *SystemKernelExtensions.kc*) DEFK="$DEFK com.apple.driver.driverkit.serial" ;;
	*) echo "run-macos: no System KC (KC_SYS=0): com.apple.driver.driverkit.serial not loaded; IOUserDockChannelSerial.dext then keeps the IOKit registry busy" >&2 ;; esac
	for x in ${KEXTS:-$DEFK} ${KEXTS_ADD:-}; do KCO="$KCO --kext $x"; done
fi
[ -n "$KCO" ] && [ "${KEXT_REPORT:-}" = - ] && KCO="$KCO --kext-report -"
KERNEL_H=$KERNEL   # host-side path, kept for the um_pvlock check below
KMNT=()      # a kernel image outside $K (e.g. a scratch build in /tmp) is mounted read-only at /kimg
case "$KERNEL" in
/k/*) ;;
"$K"/*) KERNEL=/k${KERNEL#"$K"} ;;
/*) KMNT=(-v "$(dirname "$KERNEL")":/kimg:ro); KERNEL=/kimg/$(basename "$KERNEL") ;;
esac
HOSTBIN_H=$HOSTBIN   # host-side path, kept before the container rewrite below (the id lines read it)
case "$HOSTBIN" in
/k/*) ;;
"$K"/*) HOSTBIN=/k${HOSTBIN#"$K"} ;;
/*) KMNT+=(-v "$(dirname "$HOSTBIN")":/hbin:ro); HOSTBIN=/hbin/$(basename "$HOSTBIN") ;;
esac
if [ -n "$PCIF" ]; then
	KMNT+=(--mount "type=bind,src=$PCIF,dst=/pci-slot/${PCIF##*/},readonly" "${PCIG[@]}")
	BOOTID="${BOOTID}run-macos: id pci-slot $(sha256sum < "$PCIF" | cut -c1-64) $PCIF"$'\n'
fi
# PCI_SLOT without cache= (header): the run root's own slot-cache folder, kept across its boots; PCI_CACHE=0 none.
# $OD is under $K (checked above) and bound read-write under K_RO=1, so the folder is at its /k path in the container.
if [ -n "$PCIF" ] && [ "${PCI_CACHE:-1}" != 0 ] && [[ ",$PCIO," != *,cache=* ]]; then
	SCD=${OD:+$OD/slot-cache}; SCW=
	if [ -z "$SCD" ]; then
		SCW="a RUNROOT= boot has no run root folder of its own"
	elif ! [[ ${SCD#"$K"} =~ ^[A-Za-z0-9._/+-]+$ ]]; then
		SCW="only letters, digits and ._/+- in its path: $SCD"
	elif ! mkdir -p -m 0700 "$SCD"; then
		SCW="$SCD cannot be made"
	elif [ -L "$SCD" ] || [ ! -O "$SCD" ] || [ "$(stat -c %a "$SCD")" != 700 ]; then
		SCW="$SCD is not our own folder with mode 0700"
	fi
	if [ -n "$SCW" ]; then
		echo "run-macos: PCI_SLOT: no cache folder for the device ($SCW)" >&2
	else
		PCIO="$PCIO,cache=/k${SCD#"$K"}"
		echo "run-macos: PCI_SLOT: the device's cache is $SCD, the run root's own (PCI_CACHE=0: none)" >&2
	fi
fi
HOPT="root=$CROOT,ci=1"
[ "$SEALED" = 1 ] && HOPT="$HOPT,sealed=1"
HDSL=
HDATA=     # export 1 = the run root again, mounted at /System/Volumes/Data by mount_hostfs (see Host options)
if [ "${DATA:-1}" != 0 ]; then
	if [ -n "${OVL:-}" ] || { [ -d "$RUNROOT/System/Volumes/Data" ] && [ ! -L "$RUNROOT/System/Volumes/Data" ]; }; then
		HDATA="--hostfs $HOPT,id=1"
		# export 2 (see Host options): not sealed; everything in dslocal is data
		if [ "${DSLOCAL:-1}" != 0 ] && { [ -n "${OVL:-}" ] || [ -d "$RUNROOT/private/var/db/dslocal" ]; }; then
			HDSL="--hostfs root=$CROOT/private/var/db/dslocal,ci=1,id=2"; HDATA="$HDATA $HDSL"
		fi
	fi
fi
BA="-v debug=0x14e serial=3 rd=hostfs allow_legacy_mach_msg=1 ignition_level=1 panic_on_crash_disabled=1"
BA="$BA um_quarantine_stub=1"
# PLATFORM_UUID default: one machine identity per run root. The first boot of an overlay run root draws a random UUID
# and keeps it host-side in $OD/platform-uuid; every later boot of that root reuses it, so a returning user is the
# same machine (ByHost prefs, Keychains/<UUID>, IndexSettings' per-host status: a new identity per boot leaves a new
# set each time). Never shared: each run root draws its own; layers are made from upper/ only, so the file never
# reaches a layer; OVL_FRESH=1 moves the root aside with it (a fresh upper is a new machine). PLATFORM_UUID=random
# gives a new identity every boot; RUNROOT= boots have no file.
if [ -z "${PLATFORM_UUID:-}" ] && [ -n "${OD:-}" ] && [ -d "$OD" ]; then
	if [ ! -s "$OD/platform-uuid" ]; then
		tr 'a-f' 'A-F' < /proc/sys/kernel/random/uuid > "$OD/platform-uuid.new" && mv "$OD/platform-uuid.new" "$OD/platform-uuid"
		echo "run-macos: PLATFORM_UUID: new machine identity for $(basename "$OD") ($OD/platform-uuid)" >&2
	fi
	PLATFORM_UUID=$(cat "$OD/platform-uuid" 2>/dev/null) || { echo "run-macos: PLATFORM_UUID: cannot keep a machine identity in $OD/platform-uuid (write failed); PLATFORM_UUID=random boots without one"; exit 1; }
fi
# PLATFORM_UUID=random on an overlay root under GUI=1: every boot is a new machine to the user session, and the
# session's per-host state grows with each one: ByHost sets, and ControlCenter's chrono-controls config gains one
# instance of each control per boot, which chronod, ControlCenter and localizationswitcherd walk at login. Warn, with
# the count
if [ "${PLATFORM_UUID:-}" = random ] && [ "${GUI:-0}" = 1 ] && [ -n "${OD:-}" ] && [ -d "$OD" ]; then
	# set -euo pipefail: find fails on a root with no ByHost dir yet; the count must never stop the boot
	NBH=0
	if [ -d "$OD/upper/Users/user/Library/Preferences/ByHost" ]; then
		NBH=$(find "$OD/upper/Users/user/Library/Preferences/ByHost" -maxdepth 1 -name 'com.apple.controlcenter.bentoboxes.*.plist' 2>/dev/null | wc -l) || NBH=0
	fi
	echo "run-macos: PLATFORM_UUID=random: a new machine identity every boot; $(basename "$OD") already has $NBH (ByHost sets), and login CPU grows with them (chronod, ControlCenter). Leave PLATFORM_UUID unset for one per run root" >&2
fi
[ "${PLATFORM_UUID:-}" = random ] && PLATFORM_UUID=
if [ -n "${PLATFORM_UUID:-}" ]; then
	case "$PLATFORM_UUID" in
	[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f])
		BA="$BA um.uuid=$PLATFORM_UUID"; echo "run-macos: PLATFORM_UUID: um.uuid=$PLATFORM_UUID" >&2 ;;
	*) echo "run-macos: PLATFORM_UUID $PLATFORM_UUID is not a UUID (8-4-4-4-12 hex)"; exit 1 ;;
	esac
fi
# NOSCREENSAVER=1 (default, GUI=1 boots): the user's idle screen saver off, the stock currentHost preference
# `defaults -currentHost write com.apple.screensaver idleTime -int 0` writes (tools/macos-root/screensaver-idle0.plist
# merged into ~user/Library/Preferences/ByHost/com.apple.screensaver.<IOPlatformUUID>.plist, owned by the user, 0600;
# the file's other keys stay). Stock starts it after 20 min idle, and WallpaperAerialsExtension then decodes video.
# Per boot in the run root, never in a layer (ByHost files stay out of layers). mkcmd.py derives the IOPlatformUUID
# from PLATFORM_UUID as the kernel does, so it needs a stable one: PLATFORM_UUID=random and RUNROOT= boots keep the
# screen saver. No user `user` with a home yet: nothing written. NOSCREENSAVER=0 leaves the file alone
case "${NOSCREENSAVER:-1}" in
	1) if [ "${GUI:-0}" = 1 ]; then
		if [ -n "${PLATFORM_UUID:-}" ]; then
			mkcmd --byhost "$PLATFORM_UUID" --merge-user user "/k${R#"$K"}/tools/macos-root/screensaver-idle0.plist" \
			    "Library/Preferences/ByHost/com.apple.screensaver.@BYHOST@.plist"
		else
			echo "run-macos: NOSCREENSAVER: no PLATFORM_UUID (random or RUNROOT=), the screen saver stays on" >&2
		fi
	fi ;;
	0) ;;
	*) echo "run-macos: NOSCREENSAVER must be 0 or 1"; exit 1 ;;
esac
[ "${DEBUG:-0}" = 1 ] && BA="$BA um_pslog=60 um_hangdump=60 um_stall=300"
# SHELL=1 on a terminal (docker -it): the guest console is this terminal (tests/tty).
#  - boot-arg um_console_tty (xnu/machine/um/x86_64/um_serial.c): 1 = console tty bytes pass unchanged (zsh's line
#    editor redraws with CR, curses with escape sequences); 2 = the same, and kernel printf is not shown (panics are).
#  - um_tty_rows / um_tty_cols: this terminal's size, the console's initial TIOCGWINSZ (um_tty.c).
#  - the container's pty is put in raw mode around the host, so keys reach the guest's line discipline unchanged:
#    ^C/^Z/^\ signal guest processes, arrow keys reach zsh, and there is one echo (the guest's), not two.
#  - `timeout --foreground`: plain timeout puts the host in a background process group of that pty, and its first
#    read of stdin stops it with SIGTTIN (the guest then hangs for good, and so does `timeout`).
TTYI=0; [ "$ISHELL" = 1 ] && [ -t 0 ] && TTYI=1
if [ "$TTYI" = 1 ]; then
	BA="$BA um_console_tty=${CONSOLE_TTY:-2}"
	read -r TR TC < <(stty size 2>/dev/null) || true
	[ "${TR:-0}" -gt 0 ] 2>/dev/null && [ "${TC:-0}" -gt 0 ] && BA="$BA um_tty_rows=$TR um_tty_cols=$TC"
fi
if [ "${GUI:-0}" = 1 ] && [ -n "${GUI_DK-0x1001}" ]; then
	case " $* " in *" dk="*) ;; *) BA="$BA dk=${GUI_DK-0x1001}" ;; esac   # see GUI_DK in the header
fi
# UM_CSR (header): the SIP flags the booter would pass; an explicit um_csr= argument wins
UM_CSR=${UM_CSR-0x6f}
if [ -n "$UM_CSR" ]; then case " $* " in *" um_csr="*) ;; *) BA="$BA um_csr=$UM_CSR" ;; esac; fi
for a in "${FASTBA[@]}"; do case " $* " in *" ${a%%=*}="*) ;; *) BA="$BA $a" ;; esac; done     # FAST=1; an explicit one wins
# private copy-on-write pages (header: um_cow_priv) and the syscall rewrite's kernel half. Ring only; an
# explicit argument wins; kernels without them ignore both
if [ "$SKASRUN" = ring ]; then
	case " $* " in *" um_cow_priv="*) ;; *) BA="$BA um_cow_priv=1" ;; esac
	KH=$KERNEL_H; case "$KH" in /k/*) KH=$K${KH#/k} ;; /*) ;; *) KH=$R/$KH ;; esac
	# for older kernels (header); remove when no kernel with that default is in use
	if grep -aqF um_flush_defer "$KH" 2>/dev/null; then
		case " $BA $* " in *" um_flush_defer="*) ;; *) BA="$BA um_flush_defer=0" ;; esac
	fi
	if [ "$PVL" = 1 ] && grep -aqF um_pvlock_park "$KH" 2>/dev/null; then
		# not in-process / native threads: lock_park's futexes are process-private, so a wake would be lost there
		case " $BA $* " in *" um_pvlock="*|*" um_inproc="[1-9]*|*" um_shape_b="[1-9]*) ;; *) BA="$BA um_pvlock=1" ;; esac
	fi
	if [ ${#SRWE[@]} -gt 0 ]; then case " $BA $* " in *" um_sysrw="*) ;; *) BA="$BA um_sysrw=1" ;; esac; fi
fi
for a in $OS27BA; do case " $* " in *" ${a%%=*}="*) ;; *) BA="$BA $a" ;; esac; done     # OS27=1; an explicit one wins
if [ -n "$PCIF" ]; then case " $* " in *" um_pcislot="*) ;; *) BA="$BA um_pcislot=1" ;; esac; fi
# TRUST_BUNDLES (colon/space-separated Mach-O or .bundle paths) / TRUST_CDHASH (comma-separated 40-hex CDHashes):
# populate the kernel's static trust cache (/chosen/memory-map/TrustCache via um_trust_cdhash=).
# When TRUST_BUNDLES is unset and PCI_SLOT is active, auto-include reims-graphics.bundle if present in the overlay.
case " $* " in *" um_trust_cdhash="*) ;; *)
	TB_LIST=${TRUST_BUNDLES-}
	if [ -z "${TRUST_BUNDLES+x}" ] && [ -n "$PCIF" ] && [ -n "${OD:-}" ]; then
		_RG="$OD/upper/Library/GPUBundles/reims-graphics.bundle/Contents/MacOS/reims-graphics"
		[ -f "$_RG" ] && TB_LIST=$_RG
	fi
	if [ "$TB_LIST" != none ] && { [ -n "$TB_LIST" ] || [ -n "${TRUST_CDHASH:-}" ]; }; then
		TC_HASHES=$(python3 - "$TB_LIST" "${TRUST_CDHASH:-}" <<'PY'
import hashlib, os, plistlib, re, struct, sys

def extract_macho_cdhashes(data):
    out = []
    if len(data) < 32:
        return out
    magic, = struct.unpack_from('<I', data, 0)
    if magic == 0xfeedfacf:
        ncmds = struct.unpack_from('<I', data, 16)[0]
        off = 32
        for _ in range(ncmds):
            if off + 8 > len(data):
                break
            cmd, cmdsize = struct.unpack_from('<II', data, off)
            if cmdsize < 8 or off + cmdsize > len(data):
                break
            if cmd == 0x1d and cmdsize >= 16:
                doff, dsize = struct.unpack_from('<II', data, off + 8)
                sb = data[doff:doff + dsize]
                if len(sb) >= 12:
                    smag, slen, scnt = struct.unpack_from('>III', sb, 0)
                    if smag == 0xfade0cc0:
                        for i in range(scnt):
                            if 12 + (i + 1) * 8 > len(sb):
                                break
                            btype, boff = struct.unpack_from('>II', sb, 12 + i * 8)
                            if boff + 40 > len(sb):
                                continue
                            cmag, clen = struct.unpack_from('>II', sb, boff)
                            if cmag == 0xfade0c02 and boff + clen <= len(sb):
                                htype = sb[boff + 37]
                                if htype == 2:
                                    out.append(hashlib.sha256(sb[boff:boff + clen]).hexdigest()[:40])
            off += cmdsize
    return out

def macho_cdhashes(path):
    if os.path.isdir(path):
        plist_p = os.path.join(path, 'Contents', 'Info.plist')
        if os.path.isfile(plist_p):
            try:
                info = plistlib.load(open(plist_p, 'rb'))
                exe = info.get('CFBundleExecutable')
                if exe:
                    path = os.path.join(path, 'Contents', 'MacOS', exe)
            except Exception:
                return []
    if not os.path.isfile(path):
        return []
    data = open(path, 'rb').read()
    if len(data) < 8:
        return []
    bemag, = struct.unpack_from('>I', data, 0)
    if bemag in (0xcafebabe, 0xcafebabf):
        narch, = struct.unpack_from('>I', data, 4)
        out = []
        for i in range(narch):
            if bemag == 0xcafebabe:
                base = 8 + i * 20
                if base + 20 > len(data):
                    break
                _, _, foff, fsz, _ = struct.unpack_from('>IIIII', data, base)
            else:
                base = 8 + i * 32
                if base + 32 > len(data):
                    break
                _, _, foff, fsz, _, _ = struct.unpack_from('>IIQQII', data, base)
            out.extend(extract_macho_cdhashes(data[foff:foff + fsz]))
        return out
    return extract_macho_cdhashes(data)

hashes = []
for raw in re.split(r'[:\s]+', sys.argv[1].strip()):
    if raw:
        for h in macho_cdhashes(raw):
            if h not in hashes:
                hashes.append(h)
for raw in re.split(r'[,\s]+', sys.argv[2].strip()):
    h = raw.lower()
    if re.fullmatch(r'[0-9a-f]{40}', h) and h not in hashes:
        hashes.append(h)
print(','.join(hashes))
PY
)
		if [ -n "$TC_HASHES" ]; then
			BA="$BA um_trust_cdhash=$TC_HASHES"
			echo "run-macos: TRUST_BUNDLES: um_trust_cdhash=$TC_HASHES" >&2
		fi
	fi
	;;
esac
BA="$BA $*"
# um_pvlock=1 is refused with um_inproc / um_shape_b (lock_park's futexes are process-private, so wakes between guest
# processes would be lost). The last value given counts.
pv_=0 ip_=0 sb_=0
for a_ in $BA; do case $a_ in um_pvlock=*) pv_=${a_#*=} ;; um_inproc=*) ip_=${a_#*=} ;; um_shape_b=*) sb_=${a_#*=} ;; esac; done
if [ "$pv_" != 0 ] && { [ "$ip_" != 0 ] || [ "$sb_" != 0 ]; }; then
	echo "run-macos: um_pvlock=$pv_ must not be used with um_inproc=$ip_ um_shape_b=$sb_ (lost lock wakes); use um_pvlock=0" >&2
	exit 2
fi
if [ -n "$PCIF" ] && [ "$ip_" != 0 ]; then PCIE=(-e XNU_UM_INPROC_PCIMEM=1); fi
# SLIDE_SHARE=1: both halves or neither. The seed file is made once per host boot (umask 077,
# temp + mv); the boot-arg is masked in run-macos's own echo of the boot-args
SLSE=; BAE=$BA; SLV=()
if [ "${SLIDE_SHARE:-0}" = 1 ]; then
	if [ -n "${XDG_RUNTIME_DIR:-}" ] && [ -d "$XDG_RUNTIME_DIR" ]; then SLF=$XDG_RUNTIME_DIR/xnu-um/slide-seed
	else SLF=$K/scratch/rootfs/slide-seed.$(cat /proc/sys/kernel/random/boot_id); fi
	if [ ! -s "$SLF" ]; then
		(umask 077; mkdir -p "$(dirname "$SLF")"; sd=0
		 while [ "$sd" = 0 ]; do sd=$(od -An -N4 -tu4 /dev/urandom | tr -d ' '); done
		 printf '%s\n' "$sd" > "$SLF.$$" && mv "$SLF.$$" "$SLF") || { echo "run-macos: SLIDE_SHARE: cannot write $SLF"; exit 1; }
	fi
	SLS=$(cat "$SLF"); case "$SLS" in ''|0|*[!0-9]*) echo "run-macos: SLIDE_SHARE: bad seed in $SLF"; exit 1 ;; esac
	# strict variant: um-slidegen slides the runs on the host from the guest's own dyld cache files into
	# SLB/<id> (made once per seed and cache set, checked against its MANIFEST on the first use per host boot);
	# only that dir is mounted, read-only, at /slide. The guest kernel only looks runs up; it never publishes pages.
	# Anything that stops it (shadowed cache files, no tool, generation failed or over SLIDEGEN_TMO s) boots this VM
	# without sharing (neither half), with a note; it never fails the boot.
	SLW=; SLD=System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld
	SLR=$M/root; [ -n "${RUNROOT:-}" ] && SLR=$RUNROOT
	if [ -z "${RUNROOT:-}" ]; then   # a layer or the upper with its own cache files would make the keys lie
		for d in "$LAYERD" "$OD/upper" ${WARMD:+"$WARMD"} ${ALD:+"$ALD"} ${LND:+"$LND"}; do
			[ -e "$d/$SLD" ] && { SLW="$d has its own $SLD"; break; }
		done
	fi
	SLC=(); for f in "$SLR/$SLD"/dyld_shared_cache_x86_64h "$SLR/$SLD"/dyld_shared_cache_x86_64h.[0-9][0-9]; do
		[ -f "$f" ] && SLC+=("/dyld/${f##*/}"); done
	[ -n "$SLW" ] || [ ${#SLC[@]} -gt 0 ] || SLW="no x86_64h dyld cache under $SLR/$SLD"
	# BASE: on disk, outside $K, 0700: $XDG_RUNTIME_DIR only when it is not tmpfs (the runs are ~500 MB)
	SLB=${SLIDE_BASE:-}
	if [ -z "$SLB" ] && [ -n "${XDG_RUNTIME_DIR:-}" ] && [ -d "$XDG_RUNTIME_DIR" ] &&
	   [ "$(stat -f -c %T "$XDG_RUNTIME_DIR")" != tmpfs ]; then SLB=$XDG_RUNTIME_DIR/xnu-um/slide; fi
	[ -n "$SLB" ] || SLB=${XDG_CACHE_HOME:-$HOME/.cache}/xnu-um/slide
	SLG=${SLIDEGEN:-$R/host/build/x86_64/um-slidegen}
	if [ -z "$SLW" ]; then
		case "$(realpath -m "$SLB")/" in "$(realpath -m "$K")"/*) SLW="$SLB is under $K (BASE must be outside)" ;; esac
	fi
	[ -n "$SLW" ] || (umask 077; mkdir -p "$SLB") || SLW="cannot make $SLB"
	if [ -z "$SLW" ]; then
		case "$SLG" in "$K"/*) [ -x "$SLG" ] || SLW="no $SLG (host/Makefile builds it)" ;; *) SLW="SLIDEGEN must be under $K" ;; esac
	fi
	if [ -z "$SLW" ]; then
		# runs before this boot's container starts, inside the same bootslot slot. A new seed (the first boot after a
		# host restart) makes a new ~500 MB generation: say so, it takes seconds; a reuse checks sizes only
		echo "run-macos: SLIDE_SHARE: um-slidegen (seed of this host boot; a new one is generated once, ~500 MB in $SLB)" >&2
		# (set -e: a failed or killed generation must not end run-macos, hence the "|| SGR=$?" and "|| true"s)
		SGR=0; SGO=$("$R/tools/drun.sh" --network=none --name "xnu-um-slidegen-$$" --memory=1024m --memory-swap=1024m \
		    -u "$(id -u):$(id -g)" -v "$SLR/$SLD":/dyld:ro -v "$(dirname "$SLG")":/slidegen:ro -v "$SLB":/slidebase xnu-um-dev:latest \
		    timeout -s KILL "${SLIDEGEN_TMO:-120}" "/slidegen/${SLG##*/}" --seed "$SLS" --out /slidebase "${SLC[@]}" 2>&1) || SGR=$?
		printf '%s\n' "$SGO" | sed -n 's#^um-slidegen: /slidebase/#run-macos: SLIDE_SHARE: #p; s#^bad: /slidebase/#run-macos: SLIDE_SHARE: damaged generation moved aside: '"$SLB"'/#p' >&2
		printf '%s\n' "$SGO" | sed -n "s#^old: /slidebase/#run-macos: SLIDE_SHARE: unused older slide dir (not removed): $SLB/#p" >&2
		SLI=$(printf '%s\n' "$SGO" | sed -n 's#^dir: /slidebase/\([0-9a-f]\{64\}\)$#\1#p')
		if [ "$SGR" != 0 ] || [ -z "$SLI" ] || [ ! -d "$SLB/$SLI" ]; then
			printf '%s\n' "$SGO" | grep -v '^um-slidegen: /slidebase/\|^dir: \|^old: ' | tail -n 5 >&2 || true
			SLW="um-slidegen rc=$SGR"; [ "$SGR" != 137 ] || SLW="$SLW (killed after SLIDEGEN_TMO=${SLIDEGEN_TMO:-120} s)"
		fi
	fi
	if [ -n "$SLW" ]; then
		echo "run-macos: SLIDE_SHARE=1: $SLW; this VM boots WITHOUT slide sharing (no um_slide_fixed, no /slide)" >&2
	else
		SLV=(-v "$SLB/$SLI":/slide:ro)
		BA="$BA um_slide_fixed=$SLS"; BAE="$BAE um_slide_fixed=<seed of this host boot>"; SLSE=XNU_UM_SLIDE_DIR=/slide
		echo "run-macos: SLIDE_SHARE=1: shared-cache slide shared with this host boot's other VMs (seed file $SLF, runs $SLB/$SLI)" >&2
	fi
fi
T=; [ "$TMO" != 0 ] && T="timeout $TMO"
[ "$TTYI" = 1 ] && [ -n "$T" ] && T="timeout --foreground $TMO"
# after EXIT=: the container's own cgroup (private cgroupns): memory.peak, memory.max and memory.events, so an
# EXIT=137 (SIGKILL) says whether the OOM killer did it (oom_kill > 0) or something else (timeout -s KILL, docker kill)
# allowlisted extra docker options and hostfs exports; unset = nothing changes
DXA=(); CSA=${XNU_UM_CPUSET:+--cpuset-cpus=$XNU_UM_CPUSET}
if [ -n "${XNU_UM_DOCKER_ARGS_FILE:-}" ]; then
	bash "$R/tools/docker-args-check.sh" "$XNU_UM_DOCKER_ARGS_FILE" || { echo "run-macos: XNU_UM_DOCKER_ARGS_FILE refused"; exit 1; }
	mapfile -t DXA < "$XNU_UM_DOCKER_ARGS_FILE"
	for a in "${DXA[@]}"; do case $a in --cpuset-cpus=*) CSA= ;; esac; done
fi
HXA=; hx=0; set -f
for a in ${XNU_UM_HOST_ARGS:-}; do
	if [ "$hx" = 0 ]; then [ "$a" = --hostfs ] || { echo "run-macos: XNU_UM_HOST_ARGS: refused: $a"; exit 1; }; hx=1; continue; fi
	case $a in *..*|*//*|root=/k/.,*|root=/k/./*|*/./*|*/.,*|root=/k/,*) echo "run-macos: XNU_UM_HOST_ARGS: refused: $a"; exit 1 ;; esac
	[[ $a =~ ^root=(/k/[A-Za-z0-9._/+-]+|/xdv/[0-9]+),id=([3-9]|1[0-5])(,ro=1)?$ ]] || { echo "run-macos: XNU_UM_HOST_ARGS: refused: $a"; exit 1; }
	case $a in root=/k/*)      # the resolved path: never $K, outside $K, or a directory holding the OSK key or a slide seed
		hp=${a#root=/k/}; hp=$(realpath -m "$K/${hp%%,*}")
		case "$hp" in "$K"/*) ;; *) echo "run-macos: XNU_UM_HOST_ARGS: refused (resolves outside $K or to it): $a"; exit 1 ;; esac
		set +f; hs=("$K/osk.txt" "${XNU_UM_OSK_FILE:-$K/osk.txt}" "$K"/scratch/rootfs/slide-seed.*); set -f
		for h in "${hs[@]}"; do
			case "$(realpath -m "$h")" in "$hp"|"$hp"/*) echo "run-macos: XNU_UM_HOST_ARGS: refused (holds a secret): $a"; exit 1 ;; esac
		done ;;
	esac
	HXA="$HXA --hostfs $a"; hx=0
done
set +f
[ "$hx" = 0 ] || { echo "run-macos: XNU_UM_HOST_ARGS: --hostfs without a value"; exit 1; }
HCMD="$T $HOSTBIN -v --kernel $KERNEL $KCO $NETO $GPUO${PCIO:+ $PCIO} $DISPO $SMCO $SKASO --mem $MEM --cpus $CPUS --hostfs $HOPT $HDATA$HXA --boot-args \"$BA\"; echo EXIT=\$?; echo \"run-macos: container memory at exit: peak \$((\$(cat /sys/fs/cgroup/memory.peak 2>/dev/null || echo 0) / 1048576)) MiB of \$((\$(cat /sys/fs/cgroup/memory.max 2>/dev/null || echo 0) / 1048576)) MiB; \$(tr '\\n' ' ' < /sys/fs/cgroup/memory.events 2>/dev/null)\""
[ "$TTYI" = 1 ] && HCMD="S=\$(stty -g); stty raw -echo; $HCMD; stty \"\$S\""
[ -n "$MKPRE" ] && HCMD="{ ${MKPRE}true; } || { echo 'run-macos: mkcmd.py failed' >&2; exit 1; }; $HCMD"
export XNU_UM_MKCMD_IN
DI=()        # SHELL=1: the guest console reads the host's stdin
if [ "$ISHELL" = 1 ]; then DI=(-i); [ -t 0 ] && DI+=(-t); fi
echo "run-macos: root ${OVL:+overlay $OVL = $OD over $MNTL}$RUNROOT ($HOPT${HDATA:+; Data: export 1}${HDSL:+; dslocal: export 2}), host $HOSTBIN $SKASO, kernel $KERNEL${KCO:+ $KCO}${NETO:+ $NETO}${GPUO:+ $GPUO}${PCIO:+ $PCIO}${SMCO:+ $SMCO}, boot-args: $BAE" >&2
# Hard cgroup memory cap (AGENTS.md "Host resources"): guest RAM + 1024 MiB host overhead, or + 2048 MiB for a
# logged-in session (GUI=1 AUTOLOGIN=1), at least XNU_UM_JOB_MB (set by tools/bootslot.sh). At MEM=1G a GUI=1
# login-window boot peaks at about 1.5 GiB (memory.peak) and a desktop session at up to 2.6 GiB; at a lower cap the
# session can be SIGKILLed (EXIT=137). Part of the peak is reclaimable page cache. bootslot's default estimate uses
# the same rule; a note is printed when XNU_UM_JOB_MB is lower than the cap
case "$MEM" in *G|*g) MEMMB=$(( ${MEM%[Gg]} * 1024 ));; *M|*m) MEMMB=${MEM%[Mm]};; *) MEMMB=$(( MEM / 1048576 ));; esac
HOVMB=1024
[ "${GUI:-0}" = 1 ] && [ "${AUTOLOGIN:-0}" = 1 ] && HOVMB=2048
# CPUS >= 3 (the GUI default): the desktop can peak above 3 GiB at MEM=1G: MEM + 2560
[ "$HOVMB" = 2048 ] && [ "$CPUS" -ge 3 ] 2>/dev/null && HOVMB=2560
# OS27=1 GUI=1: the graphics program and the translated programs' own memory (3G guest: a peak of 5.3 GiB in all)
[ "$OS27" = 1 ] && [ "${GUI:-0}" = 1 ] && HOVMB=3584
CAPMB=$(( MEMMB + HOVMB ))
if [ "$OS27" = 1 ] && [ "${XNU_UM_JOB_MB:-0}" -lt "$CAPMB" ]; then
	echo "run-macos: OS27=1: this boot may use $CAPMB MiB; start it as XNU_UM_JOB_MB=$CAPMB tools/bootslot.sh ..." >&2
	exit 1
fi
if [ "$HOVMB" -gt 1024 ] && [ -n "${XNU_UM_JOB_MB:-}" ] && [ "$XNU_UM_JOB_MB" -lt "$CAPMB" ]; then
	echo "run-macos: GUI=1 AUTOLOGIN=1: container cap $CAPMB MiB is above bootslot's estimate $XNU_UM_JOB_MB MiB;" \
	    "start such boots as XNU_UM_JOB_MB=$CAPMB tools/bootslot.sh ..." >&2
fi
[ "${XNU_UM_JOB_MB:-0}" -gt "$CAPMB" ] && CAPMB=$XNU_UM_JOB_MB
SWAPMB=${CAPMB}m
# um_hosted=1: the programs' private memory is Linux memory and comes on top of MEM, so MEM says nothing about its size.
# The cap is then 80 % of the host's memory, and the host's swap may be used; XNU ends the largest program before the
# cap is reached. A cap given by hand as XNU_UM_JOB_MB stays; the mere estimate of tools/bootslot.sh does not count.
# The host program gets the cap as XNU_UM_JOB_MB as well: where Docker cannot enforce it (Linux without the memory
# controller for cgroups), XNU counts its own use against it (host/mem/memroom.c).
case " $BA " in *" um_hosted=1 "*)
	if [ -z "${XNU_UM_JOB_MB:-}" ] || [ "${XNU_UM_JOB_EST:-0}" = 1 ]; then
		HMB=$(awk '/^MemTotal:/ {print int($2 / 1024 * 8 / 10)}' /proc/meminfo)
		[ "$HMB" -gt "$CAPMB" ] && CAPMB=$HMB
		SWAPMB=-1
	fi ;;
esac
echo "run-macos: container memory cap ${CAPMB} MiB" >&2
PREP_T1=$EPOCHREALTIME
echo "run-macos: prep $(awk -v a="$PREP_T0" -v b="$PREP_T1" 'BEGIN{printf "%.2f", b-a}') s" >&2
# RLIMIT_CORE 1 unless HOST_CORE=1 (1, not 0: for a pipe core_pattern the kernel skips the dump only at 1, and 0 still
# pipes it; with a file pattern 1 byte is no core either): a host core dump of a crashing xnu-um/stub process reads
# every page of the shared memfd windows it maps (guest RAM + slide, GPU, skas mbox), and reading a shmem hole
# allocates it, charged to this cgroup: 1-1.9 GiB more within seconds, enough for an OOM kill at the cap (core_pattern
# pipes to systemd-coredump). Crash state still comes from XNU_UM_DUMP_ON_TERM=1
COREUL=1; [ "${HOST_CORE:-0}" = 1 ] && COREUL=-1
# XNU_UM_DUMP_ON_TERM (header): the host dumps when the variable exists at all, so 0 leaves it out of the container
case "${XNU_UM_DUMP_ON_TERM:-1}" in
1) DOTE=(-e XNU_UM_DUMP_ON_TERM=1) ;;
0) DOTE=() ;;
*) echo "run-macos: XNU_UM_DUMP_ON_TERM must be 0 or 1"; exit 1 ;;
esac
# K_RO=1 (header): $K read-only at /k, read-write binds for this boot's own outputs, secrets masked
KV=(-v "$K":/k); KROL=
kmask() { # kmask HOSTFILE: an empty read-only file over it
	local p; p=$(realpath -e "$1" 2>/dev/null) || return 0
	case "$p" in "$K"/*) ;; *) return 0 ;; esac
	case "$p" in *,*) echo "run-macos: K_RO: $p: no commas" >&2; exit 1 ;; esac
	KV+=(--mount "type=bind,src=/dev/null,dst=/k${p#"$K"},readonly"); KROL="$KROL mask:${p#"$K"/}"
}
if [ "${K_RO:-0}" = 1 ]; then
	KV=(-v "$K":/k:ro)
	krw() {   # krw HOSTPATH: bind the existing HOSTPATH read-write at its /k path (paths outside $K: nothing to do)
		local p; p=$(realpath -e "$1" 2>/dev/null) || { echo "run-macos: K_RO: $1 does not exist" >&2; exit 1; }
		case "$p" in "$K") echo "run-macos: K_RO: refusing $K itself read-write" >&2; exit 1 ;; "$K"/*) ;; *) return 0 ;; esac
		case "$p" in *,*) echo "run-macos: K_RO: $p: no commas" >&2; exit 1 ;; esac
		KV+=(--mount "type=bind,src=$p,dst=/k${p#"$K"}"); KROL="$KROL rw:${p#"$K"/}"
	}
	MR=$(realpath -e "$M")
	if [ -n "${OVL:-}" ]; then
		case ":$MNTL:" in *":/k${MR#"$K"}/ovl/"*) krw "$OD" ;;       # a lower under $M/ovl: no tmpfs over it
		*) KV+=(--mount "type=tmpfs,dst=/k${MR#"$K"}/ovl,tmpfs-size=1m,tmpfs-mode=0755"); KROL="$KROL tmpfs:${MR#"$K"/}/ovl"
		   krw "$OD" ;;
		esac
	else
		krw "$RUNROOT"
	fi
	[ -n "${SPD:-}" ] && krw "$SPD"
	[ -n "${VD:-}" ] && { mkdir -p "$VD"; krw "$VD"; }
	case ",${NET_OPTS:-}," in *,pcap=/k/*)
		PCP=${NET_OPTS#*pcap=/k/}; PCP=$K/${PCP%%,*}; krw "$(dirname "$PCP")" ;;
	esac
	for a in $HXA; do
		case $a in root=/k/*,ro=1) ;; root=/k/*) a=${a#root=/k/}; krw "$K/${a%%,*}" ;; esac
	done
	for d in ${K_RO_RW:-}; do krw "$d"; done      # a harness's own output dirs (host paths under $K)
	if [ "${K_RO_IMGCACHE:-rw}" = rw ]; then mkdir -p "$K/scratch/imgcache" && krw "$K/scratch/imgcache"; fi
fi
# With or without K_RO: files with secrets that this boot does not use are hidden from the container
[ "${OSK:-0}" = 1 ] && [ "$OSKF" = "$(realpath -e "$K/osk.txt" 2>/dev/null)" ] || kmask "$K/osk.txt"
[ "${OSK:-0}" = 1 ] || [ -z "${XNU_UM_OSK_FILE:-}" ] || kmask "$XNU_UM_OSK_FILE"
for f in "$K"/scratch/rootfs/slide-seed.*; do [ -f "$f" ] && kmask "$f"; done
if [ -e "$K/osk.txt" ] && ! { [ "${OSK:-0}" = 1 ] && [ "$OSKF" = "$(realpath -e "$K/osk.txt")" ]; }; then
	case "$KROL " in *" mask:osk.txt "*) ;; *) echo "run-macos: the key file $K/osk.txt could not be hidden from the container" >&2; exit 1 ;; esac
fi
if [ "${K_RO:-0}" = 1 ]; then echo "run-macos: K_RO=1: /k read-only;$KROL" >&2; else echo "run-macos: hidden in /k:$KROL" >&2; fi
# The guest dies when the host refuses another mapping (peaks of ~76k at 1G with the GUI; the Linux default is 65530).
# A GUI start is refused below 262144; XNU_UM_LOW_MAPS=1 starts it anyway.
mmc=; read -r mmc 2>/dev/null < "${XNU_UM_MMC_FILE:-/proc/sys/vm/max_map_count}"
case $mmc in ''|*[!0-9]*) ;; *) if [ "$mmc" -lt 262144 ]; then
	if [ "${GUI:-0}" = 1 ] && [ "${XNU_UM_LOW_MAPS:-0}" != 1 ]; then
		echo "run-macos: vm.max_map_count is $mmc, too low for the GUI: macOS would crash. Raise it: sudo sysctl -w vm.max_map_count=1048576 (XNU_UM_LOW_MAPS=1 starts anyway)" >&2
		exit 2
	fi
	echo "run-macos: WARNING: vm.max_map_count is $mmc; a busy guest can hit it and crash. Raise it: sudo sysctl -w vm.max_map_count=1048576" >&2
fi ;; esac
# RLIMIT_NICE 20 (shape D): processes may lower their nice back to 0, never below 0; no privilege beyond
# the default, and it saves the shape-D stub re-creations
run() {
	# no container network unless the guest has one (NET=1)
	local cnet=--network=none; [ "${NET:-0}" = 1 ] && cnet=--network=${NET_NETWORK:-bridge}
	case " ${DXA[*]:-} " in *" --network=none "*) cnet= ;; esac    # the options file already says it
	docker run --rm $cnet --memory=${CAPMB}m --memory-swap=$SWAPMB --ulimit nice=20:20 --ulimit nofile=262144:262144 --ulimit core=$COREUL $CSA "${DXA[@]}" --name "${CNAME:-xnu-um-run-$RNAME-$$}" "${DI[@]}" -u "$(id -u):$(id -g)" \
	    -e HOME=/tmp -e XNU_UM_JOB_MB="$CAPMB" "${DOTE[@]}" -e PYTHONDONTWRITEBYTECODE=1 -e XNU_UM_MKCMD_IN "${OSKE[@]}" "${SRWE[@]}" "${PCIE[@]}" "${FASTE[@]}" \
	    ${SLSE:+-e "$SLSE"} ${XNU_UM_HOSTFS_TRACE_SEALED:+-e XNU_UM_HOSTFS_TRACE_SEALED=1} ${XNU_UM_HOSTFS_TRACE_ERR:+-e XNU_UM_HOSTFS_TRACE_ERR=$XNU_UM_HOSTFS_TRACE_ERR} ${XNU_UM_HOSTFS_OPSTATS:+-e XNU_UM_HOSTFS_OPSTATS=$XNU_UM_HOSTFS_OPSTATS} ${XNU_UM_DAX_GIVEBACK:+-e XNU_UM_DAX_GIVEBACK=$XNU_UM_DAX_GIVEBACK} \
	    ${XNU_UM_SKAS_COLOC:+-e XNU_UM_SKAS_COLOC=$XNU_UM_SKAS_COLOC} ${XNU_UM_PIN_VCPUS:+-e XNU_UM_PIN_VCPUS=$XNU_UM_PIN_VCPUS} ${XNU_UM_SKAS_ASPIN:+-e XNU_UM_SKAS_ASPIN=$XNU_UM_SKAS_ASPIN} ${XNU_UM_SKAS_FAULT_SPIN:+-e XNU_UM_SKAS_FAULT_SPIN=$XNU_UM_SKAS_FAULT_SPIN} ${XNU_UM_SKAS_ASPIN_NS:+-e XNU_UM_SKAS_ASPIN_NS=$XNU_UM_SKAS_ASPIN_NS} ${XNU_UM_CPU_HALTPOLL_NS:+-e XNU_UM_CPU_HALTPOLL_NS=$XNU_UM_CPU_HALTPOLL_NS} ${XNU_UM_SKAS_STATS:+-e XNU_UM_SKAS_STATS=$XNU_UM_SKAS_STATS} ${XNU_UM_SKAS_ALLOC:+-e XNU_UM_SKAS_ALLOC=$XNU_UM_SKAS_ALLOC} ${XNU_UM_HOSTFS_FASTLIST:+-e XNU_UM_HOSTFS_FASTLIST=$XNU_UM_HOSTFS_FASTLIST} ${XNU_UM_HOSTFS_FOLD_MAX_KB:+-e XNU_UM_HOSTFS_FOLD_MAX_KB=$XNU_UM_HOSTFS_FOLD_MAX_KB} ${XNU_UM_AS_DEFER:+-e XNU_UM_AS_DEFER=$XNU_UM_AS_DEFER} ${XNU_UM_NAT_MB:+-e XNU_UM_NAT_MB=$XNU_UM_NAT_MB} \
	    --cap-add SYS_PTRACE --security-opt seccomp=unconfined \
	    "${KV[@]}" "${KMNT[@]}" "${SLV[@]}" -w "$KR" xnu-um-dev:latest "${OVLW[@]}" sh -c "$HCMD"
}
bootid() {
	local f t
	for f in "kernel $KERNEL_H" "host $HOSTBIN_H"; do
		t=${f#* }; case "$t" in /k/*) t=$K/${t#/k/} ;; /*) ;; *) t=$R/$t ;; esac
		printf 'run-macos: id %s %s %s\n' "${f%% *}" "$(sha256sum < "$t" | cut -c1-64)" "$t"
	done
	if [ "$(head -c 2 "$t" | tr -d '\0')" = "#!" ]; then     # a wrapper: the hosts it can exec
		for f in $(sed -n 's/.*exec \(\/k\/[^ ]*\).*/\1/p' "$t" | sort -u); do
			f=$K/${f#/k/}; printf 'run-macos: id host-exec %s %s\n' "$(sha256sum < "$f" | cut -c1-64)" "$f"
		done
	fi
	for f in "lean ${LEANL:-}" "lean-user ${LEANU:-}"; do     # the daemon lists (LEAN=1)
		t=${f#* }; [ -f "$t" ] || continue
		printf 'run-macos: id %s %s %s\n' "${f%% *}" "$(sha256sum < "$t" | cut -c1-64)" "$t"
	done
	printf 'run-macos: id layers %s\n%s' "${MNTL:-none (RUNROOT)}" "$BOOTID"
}
if [ -n "$LOG" ]; then { bootid; run; } > "$LOG" 2>&1; else bootid; run; fi
if [ -n "$USERCMD" ]; then
	# the marked section; console lines end in CR LF, kernel printf may interleave
	echo "run-macos: log $LOG; xnu-um-cmd output:"
	# markers matched anywhere in a line: a kernel message without a newline may precede them
	tr -d '\r' < "$LOG" | sed -n '/=== xnu-um-cmd BEGIN ===/,/=== xnu-um-cmd END rc=[0-9]* ===/p'
	grep -a '^EXIT=' "$LOG" | tail -1   || :   # no EXIT= line (host killed, TMO): go on to the END-marker check and its message
	# not `grep -q`: under pipefail its early exit SIGPIPEs tr (141) and a present marker read as missing
	tr -d '\r' < "$LOG" | grep -a '=== xnu-um-cmd END rc=' > /dev/null || { echo "run-macos: no END marker (job did not finish)"; exit 1; }
fi
exit 0
}
