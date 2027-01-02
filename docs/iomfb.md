# UMIOMFB: an IOMobileFramebuffer display for arm64 WindowServers

macOS 27 has no x86_64 WindowServer. Its arm64 WindowServer draws only through QuartzCore's IOMFBServer, which
opens a service of class `IOMobileFramebuffer` and drives its user client. No x86_64 kernel collection has that
class. UMIOMFB (`drivers/UMDisplay/iomfb`, bundle `org.xnu-um.UMIOMFB`) publishes one on the x86_64 kernel, with the
smallest call list the library needs, and shows each swap through UMFramebuffer's scanout hook
(`drivers/UMDisplay/umfb_scanout.h`). The same driver serves any arm64 system on the x86_64 kernel that draws
through IOMobileFramebuffer.

It is off by default. The service starts only with the boot-arg `um_iomfb=1` (the launcher gives it with `OS27=1
GUI=1`), and it needs UMDisplay.kext: it takes the one display mode from UMFramebuffer (`UMDisplayGetMode`). Without
UMFramebuffer within 10 s, or with a mode of no size or rate, it does not start, and it says so.

## Where the call list comes from

- The call shapes (selector, scalar counts, struct sizes) come from reading macOS 27's own arm64e
  IOMobileFramebuffer library and QuartzCore, cross-checked with 26's. No Apple code is copied and no Apple file is
  changed: only the class names the library matches and the call shapes it uses are taken.
- A few display calls, properties and the swap record's layout are another project's published reading (facts only,
  no code). They are marked OTHER in `umiomfb_calls.c`, and each is logged the first time it is used.
- A count or size the reading did not resolve is UMIOMFB_UNREAD: the call takes any value there and logs it once.

## What it answers

| Call | Answer |
|---|---|
| open (any user-client type) | accepted; the type is logged once. Only the task that opened the connection may call. |
| display size, main display, dot pitch and area, power state, power on, set digital-out mode | from the one host mode (dot pitch and area only if the host knows the physical size) |
| registry properties | one timing element and one colour element (id 1), from the host's own blanking, both preferred and current |
| SwapBegin (4) | a swap id from the client's own counter |
| SwapEnd (5) | the record is read (`umiomfb_swap.h`); then a read-only CPU lock of layer 0's IOSurface waits for the GPU's pending writes to it, as any CPU reader's lock does, with no time limit, and only then is the surface shown zero-copy (`umiomfb_surface.cpp`); a kind the scanout cannot show is refused by name. Half-float `RGhA` is converted to 8-bit BGRX with integers only, once, after that wait. SwapEnd returns once the frame is on screen. "No time limit" includes a GPU device whose process has died: the GPU driver is not told, so the wait ends only when the swapping process is killed, as every other CPU lock of a surface the GPU still writes. Swaps are shown in the order they began: one whose wait ends after a newer swap is on screen is not shown and answers success. |
| SwapWait (6) | success once this client's swaps are on screen (waits for a SwapEnd running on another thread, as long as it takes) |
| SwapSetColorMatrix (69) | accepted and not applied; its bytes are logged at first use and when they change |
| notices (selector 72) | vsync is sent every refresh interval while a client has it on. Hot plug, power, need-swap and DCP reset are accepted and stay silent (none of those events happens on the one fixed display). Types with something to report (frame info, CRC, relbuf info, the unnamed ones) answer kIOReturnUnsupported. There is no swap-done message: SwapWait is it. |
| everything else | kIOReturnUnsupported or kIOReturnBadArgument, logged once per selector, call shape and memory type |

The log names the process, the selector, counts and sizes, the registry keys read (names only) and, for the first
swaps, ids, layer masks, surface ids and rectangle sizes. It never shows other scalar values, struct contents,
addresses or guest memory.

## Building and testing

`drivers/UMDisplay/iomfb/build.sh` (inside xnu-um-xnubuild, with `OUT=` the output folder) compiles and links the
kext, checks that it imports only kernel KPI names and IOSurface.kext's (no graphics family), links it with
`umld-kextlink`, and runs the host tests in `tests/gpu/umiomfb_*_test.c`: the call table, the scanout (checked as a
PNG by `tests/gpu/check_png.py`), the mode, the surface kinds, the half-float conversion and the notices. It also
checks that the conversion uses no vector registers.

## Open points

- The user-client type the library opens with is not known; every type is accepted and logged.
- Finished-swap reports (frame info) are not offered.
- A present through an external GPU device can replace the "pages" present op (`umiomfb_present.h`) without touching
  the user client.
