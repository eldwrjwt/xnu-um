# What a64run is built with besides its own files

Nothing of this lies in the repository except the engine's patch and the licence texts (`../LICENSES`). Builds have no network: fetch once, check, unpack.

| what | from | used for |
|---|---|---|
| engine: dynarmic, x86sim fork, with 6 submodules | `../engine/BASE` | linked, with `../engine/a64run.patch` |
| `boost_1_93_0.tar.bz2` | archives.boost.io, release 1.93.0 | headers only |
| `zig-0.14.1.tar.xz` | ziglang.org, release 0.14.1 | 31 files of libc++, libc++abi and musl (`static.sums`), some of them linked; headers for the compiler |

    bash engine/apply.sh $WORK/download/dynarmic $WORK/ext/engine
    bash ext/unpack.sh $WORK/download $WORK/ext        # checks archives.sums and static.sums
    EXT=$WORK/ext bash build.sh static $WORK/a64run

- `headers.txt` lists the macOS C headers that are used: those whose own text carries a clear open-source licence. The others are left out. Headers are read by the compiler only and are not part of a release.
- Zig itself is not used and nothing of the archive is run. The archive's sum was compared with the published one; its signature was not checked.
- The linker (`LD64` in the Makefile) and clang 19 come from the container image, not from here.
