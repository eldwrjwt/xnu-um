# a64run: arm64 macOS programs on the x86_64 kernel

a64run is an ordinary x86_64 user program in the guest. It loads an arm64 program, translates its code while it runs (engine: dynarmic) and turns its system calls into calls to the native x86_64 XNU.
The kernel, the files on disk and the signature checks stay what they are. Native x86_64 programs never meet it.

| folder | what |
|---|---|
| `src/` | the translator: Mach-O, memory, signals, processes, the shared region, saved translations |
| `static/` | what takes the place of dyld, libSystem and libc++.dylib, so that a64run is one static file; `check/` looks at the linked file |
| `engine/` | our patch to the engine, its exact base, and the check of the result. The engine itself is not here |
| `ext/` | how to get the other sources that are needed |
| `tests/` | tests on Linux, all programs built from source |
| `docs/` | `DESIGN.md`, `AOT.md` (saved translations), `JIT.md` (programs that make code) |
| `LICENSES/` | licence texts |

## Build

    bash engine/apply.sh $WORK/download/dynarmic $WORK/ext/engine      # ends with "engine OK"
    bash ext/unpack.sh $WORK/download $WORK/ext               # ends with "ext OK"
    EXT=$WORK/ext bash build.sh static $WORK/a64run              # the product, without saved translations
    EXT=$WORK/ext bash build.sh static $WORK/a64run-test TEST=1       # with the test lines and test switches, see Makefile. Never in a candidate, an image or a release

Everything is compiled in one container without network. `$WORK` is any folder outside the repository; the scripts take it from their arguments and from `EXT`, and find their own files from where they lie. a64run stays unsigned.

## Test

    EXT=$WORK/ext bash tests/build.sh $WORK/tests                 # our arm64 test programs, a64run for Linux, and its test builds
    EXT=$WORK/ext bash tests/all.sh $WORK/tests $WORK/results               # one line for each part; tests/run.sh runs a single one

The engine can also find guest memory through a page table instead of using guest addresses as host addresses (`src/pages.h`). That is an experiment: no a64run is built with it. It needs a second patch to the engine:

    bash engine/apply-pages.sh $WORK/ext/engine $WORK/ext/engine-pages
    EXT=$WORK/ext bash tests/pages/run.sh $WORK/pages          # build, test, and times against the engine as it is

On Linux `src/host_linux.c` stands in for the kernel. So these tests show the translator's own work, not what XNU, AMFI or a sandbox answer. `tests/programs/guest` has programs for a test VM; they need Apple's own arm64 files.

## State

- The test build (`TEST=1`) is the program that the macOS 27 test VMs run.
- The product build (without `TEST=1`) has no saved translations: every program translates its code itself, and `-A`, `-L`, `-H` and `-F` end with a message. `docs/AOT.md` lists what is missing for them. It has not run in a macOS VM yet; its Linux form (`SAVED=0 bash tests/build.sh`) is what the basic tests check.
- The kernel's part (starting a64run at exec, the second shared region, 16 KiB signature pages) is described in [docs/macos27.md](../docs/macos27.md).
- `src/host_darwin.c` belongs to an older form that used the native libSystem. No target here builds it.
- The bridge for arm64 kexts is not here: it is for test VMs only.
