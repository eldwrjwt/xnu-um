# Licences

Our own files: BSD-2-Clause-Patent, named in the first lines of each file; the text is `LICENSE` at the top of the repository. Nothing here is under the GPL.

| text | belongs to | in the program a64run? |
|---|---|---|
| dynarmic.txt (0BSD) | the engine, and `engine/a64run.patch`, which changes it | yes |
| fmt.txt, mcl.txt, robin-map.txt (MIT) | the engine's libraries | yes |
| zycore.txt, zydis.txt (MIT) | the engine's libraries | yes |
| xbyak.txt (BSD-3-Clause) | the engine's assembler, headers | yes |
| boost.txt (BSL-1.0) | headers | yes, what the compiler takes from them |
| libcxx.txt, libcxxabi.txt (Apache-2.0 with LLVM exception; older parts MIT or NCSA) | libc++ and libc++abi files and headers | yes |
| musl.txt (MIT) | two mathematical functions | yes |

A release of a64run carries all of these texts. `SUMS` has their sha256; each was compared byte for byte with the copy in the checked archive or the untouched checkout.
The macOS C headers of the Zig archive are only read by the compiler; they are not here and not in a release.
