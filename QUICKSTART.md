# xnu-um quick start

xnu-um boots the stock macOS 26 x86_64 userland on a user-mode XNU kernel inside a Linux container. This page covers
the three usual ways to run it (the desktop uses the default MEM=2G; the shell-only example uses 1G). Every command below was run once on this host on 23 Dec 2026, then at MEM=1G (rootfs agent,
`scratch/rootfs/qs.q2Xz/`). The full list of knobs is in the header of `tools/run-macos.sh`.

Run everything from `xnu-um/` (here `$K` is `$WORK/`, the parent of `xnu-um/`). Always start a guest through
`tools/bootslot.sh`: it queues the boot until the host has the memory for it. Run one guest at a time. `RUN=NAME`
names your own copy-on-write root (`macos26/ovl/NAME`); reuse the name to keep your changes, or add `OVL_FRESH=1` to
start clean. The container has no published ports and nothing in it listens on TCP.

## 1. Text shell (root zsh on the serial console)

    tools/bootslot.sh env RUN=$USER-shell SHELL=1 MEM=1G tools/run-macos.sh

- On a terminal, the terminal becomes the guest console: zsh line editing, ^C and arrow keys reach the guest.
- Expect the `root@localhost / #` prompt about 10-50 s after the command starts (the kernel log scrolls first).
- Tested (stdin piped, 23 Dec): `sw_vers` gave ProductVersion 26.6.2, BuildVersion 25G83; `uname -m` gave x86_64;
  `shutdown -h now` ended the run with exit code 0 after 86 s in total.

## 2. GUI login window

    tools/bootslot.sh env RUN=$USER-gui GUI=1 OSK=1 SHELL=1 SCREEN_PNG=$K/scratch/$USER/png-gui tools/run-macos.sh

- `OSK=1` needs your own DSMOS key file at `$K/osk.txt` (see OSK in the `run-macos.sh` header). The script only
  passes its path to the host; it never reads or prints the file.
- The login window (Name and Password fields) appears about 80 s after the start. The local account `user` has an
  empty password.
- `SHELL=1` also gives you the root shell on the terminal, which is the clean way to stop the guest (section 5).
- Tested (23 Dec): the login window was in frame 16 of `SCREEN_PNG`; `pgrep` showed loginwindow and WindowServer;
  exit code 0 after 134 s.

## 3. Auto-login desktop

    tools/bootslot.sh env RUN=$USER-desk GUI=1 OSK=1 AUTOLOGIN=1 SHELL=1 SCREEN_PNG=$K/scratch/$USER/png-desk tools/run-macos.sh

- `AUTOLOGIN=1` logs `user` (uid 501) in with macOS's own auto-login (`autoLoginUser` and `/etc/kcpassword` in a
  separate layer). Without it, a boot stops at the login window.
- Finder's desktop and the Dock are up about 60-70 s after the start.
- To start an app as the user from the root shell:

      launchctl asuser 501 sudo -u user open -a Calculator

- An upper made with `AUTOLOGIN=1` needs `AUTOLOGIN=1` again, or `OVL_FRESH=1`.
- Each run root is one machine: its first boot draws a platform UUID and later boots reuse it. Avoid
  `PLATFORM_UUID=random` for desktops you boot more than once. Every boot then looks like a new Mac to the user's
  session: ControlCenter keeps one more set of its controls per boot, and chronod's and ControlCenter's login CPU grows
  with them (perf's root after 70 boots: chronod 8 CPU-s to the desktop). run-macos.sh warns about this.
- Autologin layers built after 24 Dec 17:30 turn on the user's Accessibility "Reduce transparency". This gives an
  opaque menu bar and Dock, and is much cheaper for our software compositor. `GLASS=1` boots with macOS's default
  glass and blur instead.
- The desktop picture is the stock still `Solid Colors/Electric Blue.png` (set in the auto-login layer's wallpaper
  store, not the aerial video), and the Dock draws its icons through our UMMetal.bundle. On the first login of a
  fresh upper the desktop stayed grey, with no Dock bar, for the 5 min of the test on a loaded host (the picture
  was ready after 20 s; the Dock had not drawn). From the second login on (same `RUN=`, no `OVL_FRESH`), the blue
  picture and the Dock icons were on screen within about 5 min in one of two tests (24 Dec, runs wpC1 and wpD1,
  second boots; in the other the picture was ready but the Dock had not drawn yet).
- Tested (23 Dec, fresh upper, timing lane: `XNU_UM_BOOT_TIMED=1 ... OVL_FRESH=1`): pgrep showed Dock, Finder and
  Calculator; with the input example of section 4, Calculator showed `12+30` and `42` in the PNG; exit code 0 after
  230 s. On a busy host (load 11-14, no lane) a second boot of the same upper had not drawn the desktop after 5 min:
  give a loaded host more time, or use the lane.

## 4. Watching the screen and sending input

**The screen.** `SCREEN_PNG=DIR` writes each changed frame as `DIR/frame-NNNNNN.png`, at 1280x800.
- The directory must be under `$K`.
- Frames are checked every 2 s (`SCREEN_PNG_MS`), and at most 300 files are written (`SCREEN_PNG_MAX`).
- Open the newest file with any image viewer while the guest runs: `ls -t DIR | head -1`.

**Interactive viewer (VNC; GPU agent, host-verified in its boot118; runtime agent at the 24 Dec 00:00 host
promotion; not yet run by the rootfs agent).** Add `VIEW=1` to any GUI boot. The shared host has it since that
promotion, so no `HOSTBIN` is needed.
- The display backend serves VNC (RFB 3.8) on a unix socket only, `$K/scratch/<RUN>/view.sock` (`VIEW_SOCK=` changes
  it); run-macos prints the path. Nothing listens on TCP:
  - the socket is mode 0600 in a 0700 directory;
  - a peer with another uid is refused.
- From your laptop, forward the socket over your own SSH connection. This binds loopback on the laptop only:

      ssh -L 127.0.0.1:5900:<folder that holds this repo>/scratch/<RUN>/view.sock <this host>

  Then point a VNC client at localhost:5900, with security "None"; the socket's file permission is the access
  control.
- Keyboard (US layout; Command is the Super/Meta key), the absolute pointer, buttons and wheel go to the guest.
  `user` has natural scrolling off (layers from 24 Dec 04:13), so the wheel scrolls the way the viewer's host
  does. Kernel k119 or later is needed: older kernels abort an app on its first wheel event.
- One viewer at a time: a new connection replaces the old one.
- Updates are damage-only, at most 30 per second (`vncms=`). The cursor is sent as a shape, so moving the mouse costs
  no frames.
- Host CPU cost (GPU agent, boots 120-121 on the current layers):
  - an attached, idle viewer costs about 10-11 ms/s on a static screen, and about 27 ms/s with a blinking caret;
  - with no viewer attached it is about 1 ms/s.
- A client running as another uid gets EACCES on connect.
- Scripted use without a VNC client:

      python3 -I tests/gpu/vnc_client.py SOCK png:/path/a.png click:224,611 type:'hello\n' key:Super_L+s

  The docstring lists all actions.
- The code is in `host/backends/display/vnc.c`, and its status is in `host/backends/gpu/STATUS.md`, round 13.

**Keyboard and mouse.** `INPUT_SCRIPT=FILE` replays a script into the guest's keyboard and mouse (input0, UMHID) once.
- The file must be under `$K`, and its path must have no spaces or commas.
- The script's clock starts when the guest opens input0, early in the boot. Pad the first `wait` past the login or
  app launch you need.
- One command per line; `#` starts a comment:

  | command | what it does |
  |---|---|
  | `wait MS` | sleep MS milliseconds |
  | `type TEXT` | US-layout key taps (a-z A-Z 0-9 space and punctuation) |
  | `tap USAGE` | press and release one HID keyboard usage (0x28 Return, 0x29 Escape) |
  | `key USAGE 0\|1` | key up or down |
  | `abs X Y` | move the pointer to display pixels |
  | `rel DX DY` | move the pointer by DX, DY |
  | `click N` | press and release button N (0 left, 1 right, 2 middle) |
  | `button N 0\|1` | button up or down |
  | `scroll DX DY` | scroll, in 1/120 notches |
  | `reset` | release everything |

- Example, tested with the desktop command above plus `INPUT_SCRIPT=$K/scratch/$USER/calc.txt`. Calculator was opened
  from the shell 100 s after the start, and the keys went to it:

      wait 170000
      type 12+30=

- Window positions move with window state, so clicks are fragile. Prefer keys, and opening apps from the shell.
- Full syntax: `host/backends/display/inscript.c`.

**Text.** With `SHELL=1` the terminal is the guest's serial console, and the kernel log goes there too. Without a
terminal (stdin piped), each line on stdin is typed into the root shell.

## 5. Memory, time and stopping

| mode | container cap | measured peak | first useful screen |
|---|---|---|---|
| text shell | 2048 MiB (MEM + 1024) | well under the cap | prompt at 10-50 s |
| GUI login window | 2048 MiB | about 1.5 GiB | login window at about 80 s |
| auto-login desktop | 3584 MiB (MEM + 2560 at the default 3 vCPUs; MEM + 2048 with CPUS=2) | 2.8-3.0 GiB including page cache (cgroup reclaims it); working set about 1.9 GiB | Dock at 60-70 s |

- Times are for an idle 8-core host. They grow under load.
- **vCPUs:** GUI boots (`GUI=1`, with or without `AUTOLOGIN=1`) get 3 vCPUs by default, text boots 2. Three is the
  sweet spot (perf, 24 Dec: from 2 to 3, login completes 20% sooner and cold app launches are 34-37% faster);
  4 does not help and costs about 0.5 GiB more host memory. `CPUS=N` overrides it.
- The first boot of a new `RUN` name has no extra cost: the upper starts empty.
- **Stop cleanly:** type `shutdown -h now` in the guest's root shell. The run exits with code 0 after macOS's own
  shutdown, which takes 10-20 s in a desktop session.
- `TMO=N` stops the run after N seconds; with `SHELL=1` the default is 0 (no limit).
- `docker stop` on the container (`xnu-um-run-NAME-PID`), or a timeout, is a hard stop. The host first writes a
  state dump into the log. The root survives (it is a host directory), but files the guest had not yet written are
  lost.
- Sleep is turned off (`NOSLEEP=1`, the default), because the kernel cannot wake from system sleep yet.
