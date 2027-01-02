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
| `GLASS=1` | with `AUTOLOGIN=1`: macOS's normal glass effects (drawn by the CPU, also with a GPU device in the slot) |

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

**Measuring input lag (`LAT=1`).** With `VIEW=window` and `LAT=1` the host splits the time from a window input to the
first changed frame the window shows into steps: viewer -> host, host -> event ring, ring -> the guest takes it, the
guest's answer -> a change seen at a vblank, -> shown. It logs them as `umdisplay: lat` lines (p50, p90, p99, max)
for all inputs and for each kind (key, button, move, drag, wheel), every 10 s and when the viewer leaves. The answer is
a change of the picture; a move without a button held may also be answered by the pointer moving alone. It is off by
default. `umview --events FILE` plays a timed script (`wait MS`,
`drag X0 Y0 X1 Y1 N MS`, `keys USAGE N MS`) for repeatable runs.

**The picture's lag (`umview --window --lag X,Y`).** This measures what you see. Open a window (a Finder window
is best, as the arrow keys then move its selection) and give a point in its title bar, in the guest's screen pixels;
with `LAT=1` the launcher prints the command. Give the window's box too, `--lag-box L,T,R,B` (its left, top, right
and bottom pixels): macOS holds a window at the screen's edge, and a held window no longer follows the pointer, so a
drag that pushes it there loses that leg. Keep your hands off the window for about 20 s. It has a test in
`tests/gpu` (check-window). umview then:

- first drags 12 pixels and checks that what is there follows: enough points near the grab point must move with the
  pointer. macOS may move a window a pixel less at the first move of a drag, so the window's own move is
  found within 3 pixels of the 12. If too few points move (no window there, or a desktop icon, whose drag image is
  translucent), it stops with one "stopped" line and exit status 1. The points that moved are the ones it looks for
  from then on; the pointer's own place is left out;
- drags the window away and back, 3 s each way at 60 moves a second. With the box, it goes toward where the window
  has more room, at most 300 x 200 pixels, and keeps the window 32 pixels inside the screen. Without it, it goes
  300 x 200 pixels right and down where the pointer stays on the screen, else left and up;
- finds the window's place in each frame it presents, and takes the lag as the time the present call returned minus
  the time the pointer was sent to that place;
- presses the right arrow twice, then the left and right arrows in turn, 20 presses, and times each one to the next
  presented change.

A run that ends early (the connection or the window closed) prints a "stopped" line and exits with status 1.
Otherwise it prints one line: p50/p90/p99/max of the lag (also in frames of 16.7 ms), window places per second, the
longest stand-still, and the keys. The monitor's own delay is not in it. Frames where the window was not found (drawn
half, or covered) are counted on their own. `--lag-save DIR` also writes the picture before and after the 12 pixel
test and the first two frames where the window was not found, as `DIR/lag-*.ppm`.

**Switches against the lag (each off by default).** With `PCI_SLOT` `pic=1` the host looks at the device's scanout at
its own vblank, and the guest draws at the device's vblank; the two grids have no fixed phase. `LOOKMS`, `VBPHASE`,
`HZ` and `FRAMES=1` (below) have not yet been tried in a desktop boot.

- `LOOKMS=N` (1..16): for 250 ms after each window input the host also looks every N ms between its vblanks, and sends
  a change once the next look finds it settled. Each look hashes the whole scanout; its cost is in the
  `umdisplay: look` line.
- `VBPHASE=MS` (1..16): the host's vblank comes MS after each of the guest's, at the guest's rate, when the device
  publishes its vblanks (reims-shell does). Otherwise the host keeps its own grid. It logs a `umdisplay: vbphase` line.
- `HZ=N` (10..240): the host display's refresh. reims-shell keeps its own: `arg=WxH+hz=N` sets the guest's vblank
  rate. Give both, and a viewer on an N Hz monitor, for N Hz end to end.
- **Frame done** (boot-arg `um_framedone=1`): when WindowServer draws in software it writes its picture straight into
  UMFramebuffer's memory, and the host sees a change only at its next vblank. With this switch the kernel tells the
  host when WindowServer has finished drawing a frame, and the host looks then. It is armed only while WindowServer
  draws in software on UMFramebuffer and a viewer is connected, over VNC or with the window (the SDL window counts
  too), and is disarmed when the last one leaves. A trace session in the guest ends it until a viewer comes again. It
  has run in macOS 26 desktop boots; what it gains has not been measured.
  The host's part has no switch. While somebody looks at a picture the guest writes in place, it sets a bit for the
  guest, and looks at once when the guest rings, at most once per 2 ms. It sends the change to the window viewer and
  the SDL window, and to VNC at VNC's own rate. The vblank stays as it is; the guest's ring only adds 1 to an eventfd.
  With frames or buffers from a device, or nobody looking, the bit is clear and rings are only counted. The
  `umdisplay: framedone` line has the counts, the time from the host seeing the ring to the frame sent, and the CPU of
  each look.

**Glass effects.** Blur is expensive without a GPU. The layer for automatic login therefore turns on "Reduce
transparency". WindowServer then needs only a fraction of the CPU time.

## A GPU device's screen

With a GPU device in the PCI slot ([pci-slot.md](pci-slot.md)), macOS draws on the device's display, not on
UMFramebuffer. The slot's `pic=1` key and the display's `pic=1` option bring that picture to the viewers:

```
WindowServer -> GPU device's driver (kext) -> scanout in the device's memory BAR          -> host: VNC, window, PNG
                                           -> device program -> picture memory (memfd) -> host (presented frames)
hidd         <- UMHID (kext)               <- event ring                                 <- host: viewer or script
```

- `run-macos.sh` gives `--display pic=1` when `PCI_SLOT` has `pic=1`. `VIEW=1`, `VIEW=window` and `SCREEN_PNG` then
  show the device's screen.
- The host tells the guest that UMFramebuffer has no display connected. The device's display is then the guest's only
  one, so the login window and the pointer are both on it.
- The size of the picture, and the range of the pointer, are those of the device's frames. Viewer-driven resizing is
  off.
- **The scanout, in place.** While the device's display shows the guest's scanout, the device only says where it is
  in its memory BAR (offset, size, stride). The host reads the pixels there itself, as it reads UMFramebuffer's frame
  buffer, and finds the changed rows by hashing them. Nothing is drawn or copied for it, and no GPU work is done. The
  host checks that the whole scanout lies inside the BAR; anything else shows nothing. The guest writes the scanout
  with no signal, so a frame can be torn, as with UMFramebuffer.
- **Presented frames.** While the display shows a surface the guest presented, the device draws it and copies it into
  the picture memory, only when the display changed and at most about 60 times a second, and only while a viewer is
  connected.
- **Wake.** The device wakes the host with an eventfd after each frame and each change of what it shows; the host then
  sends the frame at once instead of at its next vertical blank. The host also takes the viewer's input and
  acknowledgements as they come.
- **Complete frames** (`--display frames=1`, `FRAMES=1`, off by default; devices that do not use it work as before;
  not yet tried in a desktop boot). The device says "frame N is complete, in surface S" in a ring in the picture
  memory; S lies in the memory BAR or in the picture memory's buffers. reims-shell uses it for the surfaces the guest
  presents; a scanout the guest writes itself is still read at the host's vblank. The host sends the newest frame to
  the viewer at once, from where it is, with no copy and no hashing: all of it counts as changed, so a frame dropped
  before it loses nothing. It then answers in a second ring: SHOWN with the time the viewer's present call returned
  (the window system has the picture; this is not the time light leaves the screen), and FREE when the host and its
  viewers let go of the surface. A frame waiting behind the one being sent is dropped when a newer one comes, so the
  host holds at most two. A viewer that leaves holds nothing; one that does not answer for 500 ms is passed over, and
  that one frame may tear. VNC keeps its own copy, as before. The viewer sends SHOWN after each present when the host
  asks for it. With no such viewer (VNC, PNG or nobody), the host says SHOWN itself when a frame becomes the picture,
  so the guest's presents are answered. When the display shows the guest's scanout again, reims-shell sets the source
  back to the scanout: the host lets go of every frame and reads the scanout at its vblank. The display's log has a
  `umdisplay: frames` line with the counts and the time from the guest's done to the viewer's present.
- The cursor is drawn by the viewer as its own plane, as with UMFramebuffer. The window viewer draws it at its own
  pointer as soon as the mouse moves, with the guest's hot spot.
- **What the window viewer sees.** It gets two fds, both read-only: the device's memory BAR (where the scanout is) and
  the picture memory. The BAR holds all of the device's memory, so the viewer can read the guest's other GPU surfaces
  too, not only the screen. It never gets the guest's RAM in this mode. Without a memory BAR it gets the picture
  memory alone, and a scanout is not shown.
- The in-process SDL sink (`sink=sdl`) still shows UMFramebuffer.

The window viewer (`umview --window`) presents without waiting for the screen's refresh and acknowledges a frame as
soon as it is in its texture. When a newer frame is already waiting it skips the older one and uploads both frames'
changes with the newer one. At the end it prints the time from an input event to the first frame that changed the
picture (`input->changed frame: ... p50 ... p90 ... p99 ... max`) and how many frames it skipped.

Without `pic=1` in the slot, `--display pic=1` writes one line and shows the guest framebuffer as before.

## A UHP host

`--display uhp=PATH` lets a program that speaks OSPrism's Unified Host Protocol (UHP, v1-draft revision 4) show the
screen and send keyboard and pointer. It is off by default and works beside the other viewers.

- PATH is a unix socket with the same rules as the viewers' sockets: mode 0600, in a folder of yours with mode 0700,
  connections of other users closed, never a network port. The path must not exist yet. The host program connects to
  it, and can leave and come back.
- The host gives three shared buffers. Changed tiles are copied into a free one at the vblank, or when the guest says
  that a frame is complete. Without a free buffer the changes wait for the next vblank; the guest never waits.
- The mouse pointer is a plane of its own, or drawn into the picture for a host without one.
- The screen keeps the guest's size (the width cut to a multiple of 8, the height to one of 2); a host that wants
  another size is told ours. There is no clipboard, no resizing and no GPU buffer yet.
- Known weaknesses, so connect only a host program you trust. It can take the memory of its buffers away while xnu-um
  writes to them (by punching holes in the file), and xnu-um then needs that memory again, which can end the guest when
  none is left. Memory taken for its buffers counts as xnu-um's until it closes the files, also after they are no longer
  used, so a host that configures again and again and keeps the old files open can use up the container's limit.

The protocol's header is OSPrism's (Apache-2.0), see `host/dev/display/third_party/uhp/SOURCES.md`. Both sides need the
same draft revision.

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
without a guest: a fake device's frames reach a viewer whole and woken in a few milliseconds, a scanout in a fake
memory BAR is shown in place, and bad values are refused. `make -C tests/gpu check-uhp` tests the UHP connection against
a small host; `tests/gpu/check_uhp_ref.sh` runs it against OSPrism's `uhp-ref-host`. Real pictures from a guest
are the only proof that the desktop works: use `SCREEN_PNG`.
