# Screen, keyboard, mouse

`GUI=1` gives the guest a screen and input devices. macOS draws the picture in software; there is no GPU device.

```
WindowServer -> UMFramebuffer (kext) -> frame buffer in guest memory -> host: PNG files or VNC viewer
hidd         <- UMHID (kext)         <- event ring                   <- host: viewer or script
```

- **UMFramebuffer** (`drivers/UMDisplay/UMFramebuffer.cpp`) is a frame buffer driver for Apple's IOGraphicsFamily. The
  picture lives in memory shared with the host, so no copy is needed. The driver also reports which rectangles changed.
  The host draws the mouse pointer.
- **UMHID** (`drivers/UMDisplay/hid`) looks to macOS like a USB keyboard and mouse.
- The shared layouts are in `include/um/dev_display.h` and `include/um/dev_input.h`. The host side is
  `host/dev/display`.

`drivers/UMDisplay/build-kexts.sh` builds both kexts. Publish them with `tools/kext-publish.sh`.

## Seeing and using the desktop

| setting of `run-macos.sh` | effect |
|---|---|
| `VIEW=1` | VNC viewer on the socket `$WORK/scratch/RUN/view.sock`; the launcher prints the `ssh` line for remote use |
| `SCREEN_PNG=DIR` | write each changed picture to a folder |
| `INPUT_SCRIPT=FILE` | replay keys and mouse from a file (format: `host/dev/display/inscript.c`) |
| `GLASS=1` | with `AUTOLOGIN=1`: macOS's normal glass effects |

**Who can connect.** The viewer listens only on a unix socket, never on a network port. The socket is readable by you
alone (mode 0600 in a folder with mode 0700), and connections of other users are closed. There is no password. For
remote use forward the socket with `ssh`. Do not put it behind a TCP port that others can reach.

One viewer at a time. It gets changed parts only, at most 30 times a second. An idle viewer costs about 1% of a CPU
(December 2026).

**Glass effects.** Blur is expensive without a GPU. The layer for automatic login therefore turns on "Reduce
transparency". While typing, WindowServer then used 120 ms of CPU per second instead of 575 (December 2026).

## Clipboard and window size

Two small programs run in the user's session, built from `drivers/UMDisplay/clip`:

- `umclipd` copies text between the guest and the viewer, at most 1 MiB each way, only while a viewer is connected.
  `clip=0` turns it off.
- `umresize` changes the screen size when the viewer's window changes, up to 2560x1600.

They are not part of the repo's build of the root. To add them:

1. Run `drivers/UMDisplay/clip/build.sh DIR`.
2. Put the results under the names that `mkroot.sh` lists (search for `AL_AGENTS`) into
   `$WORK/scratch/rootfs/agents`, or name another folder below `$WORK` with `AL_AGENTS_DIR`.
3. `mkroot.sh` checks each file against a checksum in the script. A new build needs new checksums there.
4. Run `tools/macos-root/mkroot.sh autologin`. `AL_AGENTS=0` leaves them out.

## Tests

`make -C tests/gpu check-vnc` tests the viewer without a guest. Real pictures from a guest are the only proof that the
desktop works: use `SCREEN_PNG`.
