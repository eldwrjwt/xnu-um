# Screen, keyboard, mouse

`GUI=1` gives the guest a screen and input devices. macOS draws the picture in software, unless a GPU device runs in
the PCI slot ([below](#a-gpu-devices-screen)).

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
| `VIEW=window` | a window on this desktop: socket `$WORK/scratch/RUN/window.sock`; the launcher prints the `umview` command |
| `SCREEN_PNG=DIR` | write each changed picture to a folder |
| `INPUT_SCRIPT=FILE` | replay keys and mouse from a file (format: `host/dev/display/inscript.c`) |
| `GLASS=1` | with `AUTOLOGIN=1`: macOS's normal glass effects |

**Who can connect.** The viewer listens only on a unix socket, never on a network port. The socket is readable by you
alone (mode 0600 in a folder with mode 0700), and connections of other users are closed. There is no password. For
remote use forward the socket with `ssh`. Do not put it behind a TCP port that others can reach.

In the fast mode the compressed encoding ZRLE works only if the host program was built with a static `libz.a`; without
it viewers get Hextile. The last line of `make -C host fast` tells which.

**The window (`VIEW=window`, both modes).** The window is a separate program, `umview --window`, in your desktop
session; the host program loads no SDL. Build it once outside the container with
`make -C host/dev/display build/umview`; it needs only a C compiler and, when it runs, `libSDL2-2.0.so.0` (X11 or
Wayland, also WSLg; no GPU). It maps the guest's memory read-only, uploads changed rectangles to one texture and sends
keyboard and pointer back. The socket follows the rules above. Closing the window ends only the viewer, and keys held
at that moment are released in the guest; start the command again to reconnect. Clipboard and window-size changes are
not there yet.

One viewer at a time. It gets changed parts only, at most 30 times a second. An idle viewer costs almost nothing.

**Glass effects.** Blur is expensive without a GPU. The layer for automatic login therefore turns on "Reduce
transparency". WindowServer then needs only a fraction of the CPU time.

## A GPU device's screen

With a GPU device in the PCI slot ([pci-slot.md](pci-slot.md)), macOS draws on the device's display, not on
UMFramebuffer. The slot's `pic=1` key and the display's `pic=1` option bring that picture to the viewers:

```
WindowServer -> GPU device's driver (kext) -> device program -> picture memory (memfd) -> host: VNC, window, PNG
hidd         <- UMHID (kext)               <- event ring                              <- host: viewer or script
```

- `run-macos.sh` gives `--display pic=1` when `PCI_SLOT` has `pic=1`. `VIEW=1`, `VIEW=window` and `SCREEN_PNG` then
  show the device's screen.
- The host tells the guest that UMFramebuffer has no display connected. The device's display is then the guest's only
  one, so the login window and the pointer are both on it.
- The size of the picture, and the range of the pointer, are those of the device's frames. Viewer-driven resizing is
  off.
- The device copies a frame only while a viewer is connected, at most about 60 times a second. The cursor is drawn by
  the viewer, as with UMFramebuffer.
- The window viewer maps the picture memory read-only. It never gets guest memory in this mode.
- The in-process SDL sink (`sink=sdl`) still shows UMFramebuffer.

Without `pic=1` in the slot, `--display pic=1` writes one line and shows the guest framebuffer as before.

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

## macOS 27

macOS 27's WindowServer is arm64 and draws through IOMobileFramebuffer, not IOFramebuffer. Boot it with
`um_iomfb=1` and UMIOMFB.kext (`drivers/UMDisplay/iomfb/build.sh`, see [iomfb.md](iomfb.md)) next to UMDisplay.kext:
UMIOMFB shows each swapped surface through UMFramebuffer. Such a WindowServer also needs a Metal device. That comes
from an external GPU bundle whose device program runs in the PCI slot ([pci-slot.md](pci-slot.md)).

## Tests

`make -C tests/gpu check-vnc` tests the viewer without a guest. `make -C tests/gpu check-pic` tests the picture memory
without a guest: a fake device's frames reach a viewer whole, and bad values are refused. Real pictures from a guest
are the only proof that the desktop works: use `SCREEN_PNG`.
