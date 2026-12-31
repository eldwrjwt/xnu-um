# Rules for all agents working on xnu-um

Read `DESIGN.md` and `include/um/hostops.h` first. They are the shared contract.

## SKIP RULE (user, 2026-12-30 evening) - read first
User: "you keep getting stuck on signing and the like, much time was wasted on it; if something does not work, just skip it."
- Applies to the macOS 27 test VMs on x86_64 and the iOS 27 test boots on the arm64 machine. If a signing, trust-cache, entitlement,
  library-validation, launch-constraint, container or sandbox question blocks a program: let the own stand-in answer so the program
  goes on, behind a plain switch (default 0), one log line, and move on. No study of why, no question to the coordinator first.
- If a stand-in answer is not quick (about 30 minutes of work): leave that program or service out and go on with the next one.
- lockcut no longer reads such stand-ins before a test boot. lockcut still reads: memory management and locking changes, generated
  executable code, host code, and everything that is meant for a candidate. One reading, not several rounds.
- Judges do not fail a boot because of a skipped check; the result names in one line what was skipped.
- Unchanged: Apple's files on disk stay as they are; XNU's page hashes, CS_ENFORCEMENT and W+X stay (if one of these really blocks:
  one line to the coordinator, work on something else meanwhile); no network, no real accounts or keys; throwaway roots; never in a
  candidate, image or release; macOS 26 and the main line stay as they are; withdrawn orders stay withdrawn.
- Where older text in this file asks for more questions or readings on these points in these test boots, this rule wins.

## Paths
- `$WORK`: the folder that holds this repo (with macos26/, UniXNU/, refs/ and scratch/ beside it).
- Project root: `$WORK/xnu-um` (below: `$R`).
- XNU source (macOS 27.3, xnu-12377.121.6, UniXNU-patched), READ-ONLY:
  `$WORK/UniXNU/out/turner/macos-27.3-26C5035r/turner_macos/tree/.cache/xnu-work`
  (below: `$XNU`). Never edit it. The xnu-build agent owns the writable copy at `$R/xnu/src`.
- UniXNU framework (build scripts, patches, drivers, kits, docs), READ-ONLY: `$WORK/UniXNU`
- Other UniXNU-based ports, READ-ONLY: `$WORK/refs/*`
- macOS 27.3 kernelcache (Apple proprietary, READ-ONLY, local input only, never copy into $R):
  `$WORK/UniXNU/out/ipsw/26C5035r/kernelcache.decompressed`
- Other agents are working in parallel in `$R`. **Only write inside the paths your task owns.**
  `DESIGN.md`, `AGENTS.md`, `include/um/hostops.h` are coordinator-owned: if you need a contract change,
  append a proposal (what, why, exact diff) to `$R/include/um/PROPOSALS.md` and keep working with a local
  workaround. You may add new headers `include/um/dev_*.h` only if your task says so.

## TARGET (updated 2026-12-21)
PRIMARY = **macOS 26 x86_64 userspace on Linux x86_64 (this machine), native**. See the top of DESIGN.md.
Both architectures are targets, side by side (user, 29 Dec 2026): macOS x86_64 on Linux x86_64 and macOS arm64 on Linux aarch64.
Keep code arch-neutral (page size, memory order, thread registers), put arch specifics in `x86_64/` and `arm64/` subdirs. x86_64 is further along; arm64 work is in scratch/arm64/, the user runs the tests on real arm64 hardware.
Graphics (user, 29 Dec 2026): our own line (UMMetal, metald, m2v) ends, no new work on it, also
no comparisons or new boots with it (user, later the same day: switch fully to reims-vgpu). The default is macOS's own
software drawing (no Metal device, GPU_PAIR=off) since 03:45 UTC, 29 Dec: desktop dsn0 passed (launcher d10032098757774e,
previous: scratch/coord/run-macos.pre-gfxoff.sh; GPU_PAIR=1 is only for the removal work). For a GPU, xnu-um offers a generic PCI slot that the
open-source reims-vgpu project can use; nothing specific to it here. Old code is removed only after that, by the coordinator.
Exception, iOS 27 arm64 test boots only (coordinator, 30 Dec 2026, under the user's order "get iOS 27 to the desktop, mock whatever
blocks"): iOS has no drawing path without a Metal device, so an own small Metal device is allowed there: built-in display and
accelerator services (um_ios_iomfb, um_ios_accel, default 0). Drawing: reims-vgpu for iOS too (user, 30 Dec 2026, evening), with
Mesa's lavapipe on the arm64 machine (no GPU there); no own CPU drawing backend. A reims copy under ~/xnu-um-a64 is allowed.
Kernels with these services take Apple's class names: they are separate from kernels that load IOGPUFamily or IOMobileGraphicsFamily.
Not for macOS, never in a candidate, image or release. UMMetal, metald and m2v stay ended.
Disk rule (30 Dec 2026, user: "do not hold the disk so tight"): 40 GiB free to start a job, 30 GiB to stop one; older numbers are void.
x86_64 Apple-target compiler: Debian `clang-19 -target x86_64-apple-macos26.0` (xnu-um-dev image; also `unixnu-linux-llvm21`
image has llvm 21). The xnu-builtin `/opt/unixnu-linux/llvm/bin/clang` is AArch64-only. cctools `ld -arch x86_64` works
(link with `-undefined error -nostdlib` / `-static` or against the SDK libSystem .tbd as appropriate); `ld64.lld-19` also works.
x86_64 host code runs natively: ptrace/seccomp tests can run directly in the container (add `--cap-add SYS_PTRACE
--security-opt seccomp=unconfined` to docker run if ptrace is denied) — no VM needed.

## Design principle: punch holes through XNU (user direction 2026-12-24)
The goal is running macOS userland in user mode on Linux, fast and lean. XNU is our way to get maximum
compatibility, not a constraint. **Bypass XNU wherever that buys performance or memory and userland-visible
semantics stay compatible.** Let Linux do what Linux does well: page faults and CoW, scheduling, page cache, I/O, fork.
Keep XNU as the bookkeeper and the fallback path: demote to the XNU path whenever an exact semantic needs it.
Examples: native anon memory (NATIVE-VM G1), Linux-scheduled user mode (shape D), native fork, file I/O passthrough
without double caching, DAX, GPU passthrough. Propose holes boldly, with numbers. Two limits stay as they are:
- no AMFI, trust-cache or entitlement work; code signing: only "XNU checks a page once, then Linux maps it read-only", fast mode, off by default;
  (approved by the user, 29 Dec; own switch, off by default: checked pages of private, non-executable data segments may be mapped private writable; code stays read-only)
  (approved by the user, 29 Dec, arm64 only: after XNU has checked the original page, the thread register instructions
  (tpidrro_el0 / tpidr_el0) may be rewritten in a memory copy, in any library or program; nothing else, never on disk)
  (approved by the user, 29 Dec, arm64 only: the first instruction of sys_icache_invalidate may become a branch to our routine, in a
  memory copy after XNU's check of the original; the routine rewrites the same thread register instructions in newly made MAP_JIT code)
  (strict JIT mode, asked for by the user as a plain switch, 29 Dec, arm64 only: the same rewrite of the same thread register instructions
  in MAP_JIT memory may also happen at the page fault before a page first runs; one switch for the whole VM, no automatic changes,
  no program lists; svc in JIT code is only counted, not rewritten)
  (approved by the user, 29 Dec, arm64 only: the same thread register instructions may also be rewritten in private changed code pages
  (unsigned test programs, debugger breakpoints), only in pages XNU itself has already allowed to run; XNU's decision is not changed)
  (approved by the user, 29 Dec, arm64 only: our own kernel build does not ask the root file system for the "sealed" state
  (FSIOC_KERNEL_ROOTAUTH in bsd_init.c), as the x86_64 kernel never does; the root is a Linux directory and has no seal. UMHostFS
  must not answer that request and nothing may report the root as sealed or authenticated. Code signing checks are not touched.)
  (approved by the user, 29 Dec, arm64 only: in our own kernel build, when no AMFI is registered (the function table is empty), the trust
  cache question in shared_region_map_and_slide_setup (vm_unix.c) is answered "not in the trust cache", and the stock root-owner check and
  everything after it run unchanged, as on x86_64. No list is loaded and no file is reported as trusted. If a cache file still fails, stop
  and report which check failed: the user said "then answer yes" as a fallback, but a yes only skips the root-owner check, so the
  coordinator goes back to the user first. Every further place that misses AMFI on arm64 is asked separately.
  NOT NEEDED, 29 Dec: um_amfi_shim.c already registers a table on arm64 whose query answers "not found"; no patch is written.)
  (approved by the user, 29 Dec, arm64 only: the existing AMFI stand-in (um_amfi_shim.c, um_amfi_macf.c, um_amfi_ent.cpp) may stay, unchanged,
  in our arm64 kernel when Apple programs run, on the user's own arm64 test machine. Known and accepted: for signatures XNU has validated it
  trusts the entitlements without checking certificates and marks some programs as platform binaries. So only original, unmodified Apple
  files and our own test programs run there, nothing of unknown origin. No further loosening. Goal: Apple's real AMFI later, as on x86_64.)
  (approved by the user, 29 Dec, x86_64 only: our kernel may also check code signatures that hash 16 KiB blocks (Apple's arm64 programs), for
  the arm64 translator. One hash is checked over its four 4 KiB pages together; every byte is checked; no page counts as good before the whole
  block matched; nothing is skipped or loosened; 4 KiB signatures keep today's path; other block sizes stay refused. Own switch, default 0.
  AMFI, trust cache, entitlements, library validation and enforcement flags are not touched, no Apple file is changed.)
  (user, 29 Dec, asked about the arm64 translator and the kernel support for it: "don't stop to ask me, signing doesn't matter, you decide".
  Code-signing questions there are decided by the coordinator, without waiting for the user, who is told afterwards. This changes no limit by
  itself: every limit above stays until the coordinator changes it by name, here, before anything is built. An agent that is blocked by a
  signing rule stops that run and sends the coordinator file, call, errno and the smallest fix. Stock rules are kept where they do not block;
  otherwise the smallest change, own switch, default 0, native x86_64 and arm64 paths unchanged. Not covered: DRM/App Store decryption,
  changing Apple files, publishing or shipping them.)
  (coordinator, 29 Dec, under the line above; x86_64 only, own switch, default 0, for the shared arm64e system cache of the translator:
  1. the kernel signs the pointers in the shared pages with ONE common key pair and gives that pair (IA, DA) to the calling process, because
  the translator checks pointers in software. Given up: the keys are not secret, any local process can ask for them. Signing there catches
  wrong pointers inside a program and is no barrier against another process; docs must say so. Only files without team ID and entitlements.
  2. that region may use the 16 KiB hash check above (um_cs16k) for the cache files. The cache file rules stay stock (owner, folder, every
  mapping covered by the registered signature). No other check changes. Not in a candidate, image or release.)
  (coordinator, 29 Dec, after the user asked why a translator needs pointer signing at all: translated programs run with arm64e POINTER
  signing off by default. Sign and authenticate instructions leave the pointer as it is, strip works as in hardware, and the kernel writes
  plain pointers into the shared arm64e pages, so item 1 above (common keys) is needed only for the optional exact mode. One plain switch
  for the whole VM, no program lists. Given up: a corrupted or forged pointer inside a translated program is not caught; docs must say so.
  This is not code signing: every check of files and pages stays as it is.)
  (coordinator, 29 Dec, after the user asked for the desktop with a translated userland; x86_64 only, own switch um_a64exec, default 0:
  the kernel may load our UNSIGNED translator into the process of an arm64 program, which then runs with that program's own identity and
  entitlements, system programs included. Fixed path, root-owned, not writable by others, else the exec fails. Given up: whoever can replace
  that one file as root speaks for every arm64 program, and a forged pointer inside an entitled program is not caught; docs must say so.
  Unchanged: AMFI, trust cache, entitlement, library validation and launch constraint decisions, every process's flags, all page hash checks.
  If one of them refuses an arm64 file, the program does not start and nothing goes round it. Programs with CS_ENFORCEMENT are refused in
  the first version. Not in a candidate, image or release.)
  (coordinator, 29 Dec: with um_a64exec the kernel refuses a page that failed its hash check to every translated process, one line in
  cs_invalid_page. Stock does so only for CS_HARD and CS_KILL processes. This is stricter than stock, changes no process flag, and does
  nothing for native programs.)
  (user, 29 Dec, about programs with CS_ENFORCEMENT: "of course they must be supported". With um_a64exec, in a CS_ENFORCEMENT process, two
  ranges count for the page check as MAP_JIT memory does: the translator's own file segments and one code region of fixed size that the
  kernel makes at exec, like stock's mark for Rosetta. Only exec sets the mark; no call can ask for it. The program's own memory keeps the
  strict rule. This replaces "refused in the first version" above; it may come after the first boots.)
  (coordinator, 29 Dec: saved translations, own switch, default 0; with um_a64exec the folder is the switch: a64run never
  creates it, missing means off. Programs that are entitled, hardened, use library validation or are set-id load only from
  /private/var/db/xnu-um/a64sys, written by the root helper alone, which translates from pages XNU checked in its own mapping and takes no
  translated code from anyone; until the helper exists they load nothing. Entitled and set-id programs load nothing until the kernel also
  makes sure that only the helper wrote the file, because root:wheel alone does not. Folders filled by translated programs themselves, root's
  /private/var/db/xnu-um/a64 included, serve only the other programs: a program can change what it saves. Run-time (JIT) code is never saved. XNU's check of the original pages is not skipped by a saved
  translation. Docs must say that saved code is protected by file rights and a checksum, not by a signature.)
  (coordinator, 30 Dec, measured on a native desktop: the kernel puts the hardened runtime flag and CS_RESTRICT on all 296 Apple processes,
  whatever their files say. So neither of these two flags alone, nor both, keeps a program from loading saved translations; such a program
  loads only from a64sys, never from any other folder. Entitled, library-validation, CS_ENFORCEMENT and set-id programs, hard or kill, and any
  unclear answer: nothing until step 2's marks work. The kernel's flags decide, not the file's.)
  (coordinator, 29 Dec: how the kernel makes sure of that, design in scratch/slimxnu/aot/AOT.md section 11, own switch, default 0. a64sys is
  its own hostfs volume, option helper=1, given by the host only. The kernel alone sets two marks, at the exec of a native a64run that meets
  every condition there: "guarded" (keeper, and by fork its worker: nobody, root included, gets its ports, debugs it or reads or writes its
  memory) and "writer" (keeper only, not passed on by fork: may change that volume). Both end at exec. They only take rights away from other
  processes and give the keeper no right outside that volume; no signature, entitlement, sandbox or AMFI decision changes. If a condition is
  unclear: no marks. In fast mode this holds against ordinary ways in, not against a program crafted to reach another one's memory; docs must
  say so. Order: step 1 works first, part B's first boots come first, then this. Entitled programs load only after its tests pass.)
  (user, 30 Dec: the kernel may let a saved translation be executed straight from its file without a signature; it is generated code like
  JIT code, only kept in a file. Coordinator's reading, own switch, default 0, x86_64 only, not in a candidate, image or release until
  tested: XNU may give a shared, read-only and executable mapping of a file, highest rights without write, if ALL hold: the file lies on
  the helper=1 volume (asked of the kernel's own mount record, never by path), was written by the root helper, is complete and is never
  changed in place afterwards (a new version is a new file and a rename); the process is a translated one that exec itself marked; and
  the rules above let this program load saved translations at all. Every other file and every other process keeps stock's answer. The
  mapping gets no "checked" mark, no signature and no entry in a trust cache; the arm64 pages are still asked of XNU and compared before
  their translation is used. Links and tables that change live in private memory, never in the file. No fallback to a looser mapping: if
  the conditions do not hold, the program translates as today. Design first, lockcut reads design and diff, then the first boot.)
  (coordinator, 30 Dec, two points of the rule above: "complete" means the helper volume's driver seals a file for good when its creator
  closes it, the keeper included, and a64run checks size and checksums before it uses any of it. mmap asks AMFI and the sandbox about this
  mapping as about every other file; a no is final for that program, which then translates as today. The call is not skipped, and its
  answer is not changed. If the answer is no for ordinary programs too, stop and report call and errno to the coordinator.)
  (coordinator, 30 Dec, after boot pbq1: stock XNU grants this mapping to programs without CS_ENFORCEMENT by itself. So there is no kernel
  piece for it and no exception in mmap: where the rule above says XNU gives the mapping only if all conditions hold, a64run checks them
  itself on the open file, from the kernel's own answers (helper volume, sealed, this program may load), plus size and checksums, before it
  maps; anything unclear means it translates as today. The seal, the one writer and "no shared mapping that may write" stay rules of the
  kernel. CS_ENFORCEMENT programs do not use such a mapping; that would need its own line here. Docs must say that these conditions guard
  against mistakes, not against a hostile program, which stock lets map an unsigned file too.)
  (coordinator, 29 Dec, part B: every refusal that the file or its signature already shows happens before exec's point of no return, with
  errno 86 as with um_a64exec=0. A native program takes no changed path beyond the question "is this file arm64". Arm64 programs start only
  while the shared arm64 region is filled, before that errno 86: a precondition, no timer and no list.)
  (coordinator, 30 Dec, set-id arm64 files under um_a64exec: the kernel's own exec starts them, and stock exec_handle_sugid gives them the
  file owner's rights from the arm64 file, as for a native program (ps, top, sudo, login). x86_64 test VMs only. Plainly: our unsigned a64run
  then runs with raised rights on behalf of an ordinary user, so a fault in it that this user can reach is a way to root; docs must say so.
  a64run takes no switch, path or output file from the caller's environment or arguments in such a process, and tells the caller no more
  than its name. Unchanged: a64run started by hand refuses set-id files, and saved translations stay closed to them. Before any candidate,
  image or release: a review of a64run as set-id code, or these files are refused with errno 86.)
  (coordinator, 29 Dec, own test programs for part B, throwaway roots only: they may ask for STRICTER treatment than an ordinary program,
  to show that the strict rules still hold under translation: the flags hard, kill, enforcement and (30 Dec) library, and the one entitlement
  com.apple.security.app-sandbox. Correct hashes, no identity, team, platform flag or any other entitlement, never an Apple file.
  30 Dec, for the static a64run's two sandbox facts only, four more forms: app-sandbox false; app-sandbox with a string as value; an empty
  entitlement dictionary; app-sandbox true with com.apple.security.inherit true. None of them gives a right. Same limits as above.
  30 Dec, for the real security_config in a64run only: com.apple.security.hardened-process true, nothing else beside it. It asks for stricter
  treatment (guard_objects) and gives no right. First as an ordinary process, then as process 1. If AMFI refuses it on an ad hoc file, that is
  the result: file, call, errno to the coordinator, no workaround. com.apple.security.script-restrictions is NOT included.
  30 Dec: a boot judge may treat AMFI's three known log lines (no CMS blob, Unrecoverable CT signature issue, validation failed; exactly
  these, in this order, same path) as expected for our own two files hp and hp.hard, each at its one path, only in the small as62f boot. This
  concerns the judge only, no check in the system changes. Any other such line, or a refusal to start the file, stops the boot.
  After pbs27h: for hp.hard (signed by our tool, flags 0x2) the expected lines are instead exactly "is adhoc signed." and "code signature
  validation failed.", in this order, same path, also in later small boots with hp.hard. Judge only; the file has to start normally.
  The same holds in that boot for hrun27, our extended small27 at small27's path: own source, correct hashes, no entitlement, no extra flag.
  After pbs27h: hp, hrun27 and fmap's read-only memory measuring program keep this entry in later small boots (first as62g), also when
  rebuilt from own source: one path each, the boot script names the new sum, lockcut has read source and script. Not for launchd boots.)
  30 Dec: stkraise and stkbig (xlat's main stack tests, from round 72 on) join hp and hrun27 in that entry, on the same terms.
  30 Dec, own test program enf27: ad hoc, flags exactly 0x1002 (CS_ENFORCEMENT, stricter, gives no right), correct hashes, no entitlement,
  identity, team, platform, hard or kill flag. One small boot after pbs27k: kb15, macOS 27, no launchd, only at
  /usr/appleinternal/sbin/enf27 in our own layer. Expected lines, judge only: "is adhoc signed." and "code signature validation failed.", in
  this order. Any other AMFI line or a refusal stops the boot and goes to the coordinator; the file is not changed until it passes.
  Also expected, exactly once: XNU's "CODE SIGNING: N[enf27] vm_map_enter: curprot cannot be write+execute. failing" (N = its pid), the
  refusal of its one W+X request. Judge only. Any other CODE SIGNING line, or this one missing, fails the boot.
  Correction after pbs27m (FAIL on record: the two AMFI lines above were a wrong expectation, taken from hp.hard): for enf27 the expected
  lines are AMFI's three known ones (no CMS blob, Unrecoverable CT signature issue, validation failed), exactly, once each, in this order,
  instead of the two. pbs27m's existing log may be judged again with the corrected judge once lockcut has read it; both verdicts are kept.
  enf27 may run once more, same file and same lines, in the small boot with the static round 72 build (as72), stkraise and stkbig.
  30 Dec, own test program sb27t: ad hoc by the linker, correct hashes, no entitlement, identity, team, platform or enforcement flag; only at
  /usr/appleinternal/sbin/sb27t in our own layer, started once per boot in the two small macOS 27 sandbox boots (um_sb27open=1 and =0,
  no launchd). It enters sandboxes with its own harmless profiles and prints the results. Expected, judge only: AMFI's three known lines
  for this path, exactly, once each, in order. Any other AMFI or CODE SIGNING line, or a refusal to start it, stops the boot and goes to
  the coordinator; the file is not changed until it passes. The boot script names its sum; lockcut has read source and script.
  (user, 29 Dec: "booting comes first; if it really does not work otherwise, relax checks for now", said about the desktop with a translated
  userland. Coordinator's reading: try with stock checks first. If one refuses an unmodified arm64 Apple file or our translator, bring file,
  call and errno; the coordinator then names the smallest exception here: x86_64 test VMs only, own switch, default 0, not in a candidate,
  image or release. Not covered: page hash checks of file contents, changed Apple files, App Store decryption, the native paths.)
  (coordinator, 30 Dec, first exception under the user's sentence above. Boot pbu1: AMFI killed the unmodified arm64 UserEventAgent at exec,
  "dyld signature cannot be verified". Read in XNU: exec clears CS_NO_UNTRUSTED_HELPERS because a64run is unsigned; that this is why AMFI
  refuses is inferred. Own switch um_a64lv, default 0, needs um_a64exec, x86_64 test VMs only, not in a candidate, image or release.
  0: an arm64 program that asks for library validation is refused with errno 86 before the point of no return.
  1: for such programs only, exec leaves the flag set if both dylds are platform files by stock's own answer and a64run, at its fixed
  root-owned path, is the only file that is not. Plainly: the kernel then tells AMFI "no untrusted helper" although our unsigned translator
  is loaded; docs must say so. All other arm64 programs keep the cleared, true flag. Unchanged: AMFI itself, library validation of every
  library the program loads, trust cache, entitlements, launch constraints, page hashes, native programs. If AMFI still refuses: stop and
  report, no second exception without a new line here.)
  (coordinator, 30 Dec, sandbox profiles with "deny dynamic-code-generation", 318 of Apple's 511, WindowServer's among them: under
  um_a64exec a64run may keep and refill the one code region the kernel made at exec, or, where exec makes none, the one a64run asked for at
  its start and was granted through the ordinary path, before the program entered its sandbox. If that request is refused, the program does
  not run: no fallback, no second way. Nothing is
  skipped: no profile, hook or answer changes, and every later request for executable memory, the program's own included, goes to the
  sandbox and its no is final. If the sandbox refuses the use of that region itself, stop and report. Plainly: the profile's purpose, no new
  code in this process, is not met for translated code, because the translator writes some; docs must say so. x86_64 test VMs only, not in
  a candidate, image or release.)
  (coordinator, 30 Dec, 16 KiB pages of an arm64 program on our 4 KiB kernel. Boot r12: XNU's memory guard kGUARD_EXC_DEALLOC_GAP ended the
  arm64 Finder; suspected, not shown: the kernel placed less than 16 KiB and the program freed the whole block, which an arm64 kernel has
  mapped. a64run may leave out of a program's free exactly the unmapped rest of a 16 KiB block whose first part is mapped, and nothing else:
  a wholly unmapped block and every other hole go to the kernel unchanged and raise the guard. Each such case is counted, and printed in
  measuring builds. The guard is not switched off, softened or answered; a kernel line under um_a64exec=1 may print a fatal guard of an
  arm64 process: print only. Docs: the rest of such a block is not memory, vm_protect over it fails where an arm64 kernel succeeds.)
  (coordinator, 30 Dec, same rule for madvise and mincore, a64run only. A program's madvise may leave out exactly the unmapped rest of a
  16 KiB block whose first part is mapped, and nothing else; a wholly unmapped block and every other hole go to the kernel unchanged and
  its answer is the program's. Counted, and printed in measuring builds. Never advise more than the program asked for. mincore is answered
  in 16 KiB steps, one byte per 16 KiB, because the kernel's byte per 4 KiB overwrites the program's memory. mprotect and vm_protect: no
  change.)
  (coordinator, 30 Dec, one app-sandbox entry. Boot r8: programs with the app sandbox end before main, because the native libSystem that
  a64run loads and the arm64 libSystem both enter, and the sandbox refuses the second. Under um_a64exec a64run therefore becomes a static
  program without native dyld and libSystem; only the arm64 libSystem enters, at its usual place, with check, profile and answer stock.
  Not allowed: patching or interposing Apple's libraries, hiding or changing the entitlement or an answer, a flag that switches the entry
  off, a change to the sandbox call. Fail closed: exec tells a64run from the kernel's own lookup whether the program asks for the app
  sandbox and whether it asks to inherit one (com.apple.security.inherit). Sandbox without inherit: a64run ends it unless it saw the
  program's own entry return 0. With inherit: ends it unless the process was already in an application sandbox when a64run started. Unclear
  means end. It checks before every call, trap and fault once dyld says libSystem's initializer is done. Accepted: between that mark and the
  next of these the program can compute but reach nothing outside its process. Until this passes its tests, such programs stay x86_64.
  The um_a64lv line above then reads "the arm64 dyld is a platform file" instead of "both dylds"; nothing else in it changes.
  libc++, libc++abi and single musl files (permissive licences) may be built from the Zig 0.14.1 archive already here, into a64run only:
  container without network, sources read first, list of files with sums and licence texts kept; not in xnu-um, an image or a release.)
  (coordinator, 29 Dec, same authority; translator only, own switch, default 0: a64run may translate code that has no signature because the
  program wrote it at run time, but only from memory XNU itself granted as MAP_JIT, only in programs that are neither hardened nor entitled,
  never from memory shared with another process. XNU decides on the MAP_JIT request; its no is final. No kernel change. Plain memory switched
  from writable to executable stays refused. a64run says truthfully that the machine has no per-thread JIT write protection; docs say that a
  wrong write or jump there gives no fault. Code from files still needs an accepted signature.)
  (one user-approved exception, 25 Dec: a single lvtest run root with library validation relaxed through Apple's own
  developer settings, only by the agent the coordinator names; everything else stays stock; HALTED 25 Dec, nobody resumes it unless the coordinator says so)
- reims guest kexts (user, 29 Dec 2026): the author's full, unmodified prebuilt set (Graft, ReimsGraphics, RgfxGate, in that order) may be
  loaded in the user's own VM, as an ordinary user of that project would, through `KEXT_BUNDLES`. Known and accepted: RgfxGate answers the
  kernel's signature and library-validation checks for its own Metal bundle only (by hash and folder); every other binary keeps the stock
  checks. Off by default, only with the GPU option, never in our releases or images. We don't change, port, copy or imitate these kexts, don't
  set their "bound" mark ourselves. Approved by the user (29 Dec, after being told what it means): with the GPU option on, and only then,
  our kernel gives loaded kexts what a real Mac kernel gives them: (1) a boot kernel collection view in which kexts loaded at boot are
  found, (2) a cr0 write that clears WP is accepted, (3) kernel text can be written, in a private memory copy, never on disk. One plain
  switch, default 0; with it off nothing changes and kernel text stays read-only. Generic: no code that names these kexts. Nothing else is
  loosened: our own code changes no signature, library-validation, AMFI or kext-approval check. If they need more, stop and tell the user.
- GPU device process (user, 29 Dec 2026): the reims device process may map all of guest RAM, like QEMU's device does, replacing the
  earlier "never gets the guest RAM fd". It then can read and write everything in macOS, so: only when the GPU option is on, the process
  stays separate, non-root, without network and with no other files or fds; docs say it plainly.
  (approved by the user, 29 Dec: on a machine with a GPU the real reims device process may also open one render node
  (/dev/dri/renderD*, never card*/KMS), /dev/udmabuf, and the Vulkan driver files read-only, with RLIMIT_NOFILE 4096. Nothing else;
  never for the dummy device.)
  (approved by the user, 29 Dec: also the /sys entries of that one GPU, read-only, so the Vulkan drivers can find the card.)
  (user, 29 Dec: the GPU driver / reims process is trusted; do not over-defend. No syscall filter and no further hardening against it;
  that it runs as the same user and could stop the host program is accepted. The simple separation above stays as it is.)
- PCI slot (user, 29 Dec): generic, no device-specific code in the kernel or slot layer, as compatible with QEMU-standard devices as
  possible. Device processes speak vfio-user; reims gets a thin shell of ours around its library's C API, reims itself unpatched.
  (approved by the user, 29 Dec: official QEMU, with the libvfio-user its device server needs, may be downloaded and built, to run only as
  a separate device process without network. Device processes other than reims may also map all of guest RAM, like real PCI cards; same
  simple separation as the GPU device process, only for a card the user plugs in, and the docs say it plainly.)
- arm64 real-hardware test package (approved by the user, 29 Dec): it may contain our compiled arm64 kernel image, which links Apple
  corecrypto objects (internal-use licence). Only for the user's own machine: not forwarded, not published, not in any release or
  docker image; the package README says so.
- arm64 test machine (user, 29 Dec 2026; GONE since 31 Dec, rules kept for a next one): reached by ssh, the user's own; use it for arm64
  builds, tests and measurements instead of QEMU on the main host. Missing distribution packages may be installed with sudo; sudo for
  nothing else (no sysctl, security, service or kernel changes). Our files stay in ~/xnu-um-a64 (0700). No listening sockets there. Never
  copy osk.txt, snapshots, credentials or logs with guest memory to it; Apple system files only after the coordinator says so. Keep its
  memory below 80% too, and leave nothing running when a job ends.
- iOS line (user, 30 Dec 2026): iOS userland first natively on the arm64 test machine, then translated on x86_64.
  - Files: one unmodified iOS system image from Apple's own servers (26.5 full update package, readable without any key) may lie on the arm64
    machine, only in ~/xnu-um-a64/ios (0700). Never changed, published, put into images or releases. No keys for encrypted images, no DRM
    removal, no App Store programs. This is the exception to "no Apple files" on that machine; nothing else of Apple's goes there.
  - Kernel (user: "能不能去掉规则 我们这个内核同时支持两个系统"): one kernel serves macOS and iOS side by side, no switch. The program's own
    platform decides: an iOS program needs no caller that names iOS at exec; its shared cache follows the iOS rule of Apple's source (root
    or preboot volume) instead of the SIP flag. Root ownership and page hashes of the cache stay. macOS programs keep the macOS rules. A
    program never gets the other system's cache.
  - User: "如果只是纯限制的话 我觉得无所谓 但是如果背后有逻辑 那就可以加option": a platform check that only forbids the other system may go
    without a switch, reported and read by the reviewer; where real logic stands behind the difference, both stay and one plain option chooses.
  - Not covered: signature checks, AMFI, trust cache ("not found" stays the answer), library validation, entitlements, sandbox. A refusal
    there comes to the coordinator. Docs: our iOS is looser than a real one, which enforces signatures and library validation everywhere.
  - EXCEPTION (user, 30 Dec: "先直接回答是吧 这样快一点"): the AMFI stand-in may answer "platform program: yes" for an ad hoc signed program
    whose platform is iOS, so that iOS launchd accepts its boot tasks. One plain switch, um_ios_plat, default 0, arm64 test boots only,
    never in releases; each boot result names it. Signature format, page hashes, enforcement flags, entitlements, library validation, launch
    constraints and the sandbox stay as they are; macOS programs (26, 27) stay as they are; no Apple file is changed. Apple's own list
    from the image may replace it later. If more than this is refused: stop and report.
  - Sandbox stand-in, one true answer (coordinator, 30 Dec): call 67 "is a container expected?" from a program whose platform is iOS gets
    "no" (both words 0, return 0), because the stand-in never puts a program into a container. A program whose signed entitlements ask for
    a container or a sandbox, or whose entitlements cannot be read, keeps today's refusal, so nothing that should be confined starts
    unconfined. Nothing else in the sandbox changes; macOS programs as today; arm64 test kernels only.
  - iOS PROGRAMS WITHOUT THEIR SANDBOX PROFILE (USER, night of 30 Dec, asked about the 244 programs whose entitlements name a sandbox profile,
    securityd, trustd and lockdownd among them: "run without it first; an empty reply is fine as long as it starts normally"): for such a
    program call 67 also gets "no" and it starts without the profile. One plain switch, um_ios_noprof, default 0, arm64 iOS test boots
    only, never in a release; one kernel log line per program, and each boot result says "iOS sandbox profiles not in force" with the count.
    Still refused as before: programs asking for a container or the app sandbox (406), embedded profiles (235), unreadable entitlements.
    If the start needs one of those, it is named to the coordinator first. Signatures, page hashes and AMFI as in the entries above; no
    network; only unmodified Apple files and own tests. Removed or replaced by real rules before anything becomes a default.
  - Temporary data volume (coordinator, 30 Dec): iOS test boots may set the device tree property /chosen/ephemeral-storage = 1, which Apple's
    published XNU reads (hw.ephemeral_storage) and for which unmodified keybagd skips its system bag. One plain switch, default 0, arm64
    test boots only, and only with a throwaway root, because only there it is true. No keybag is made or faked, no key store stub, and data
    protection stays absent: each boot result says so.
- iOS 27 WITH ITS ORIGINAL KEXTS ON THE arm64 MACHINE (USER, night of 30 Dec: "run iOS 27 directly on our arm machine, with our patches,
  and then use the original kexts"): replaces iOS 26.5 as the goal of the iOS line; 26.5 only as a comparison.
  - System: iPadOS or iOS 27, the version UniXNU's patches are made for if Apple still serves it, downloaded from Apple's own server, files
    only in ~/xnu-um-a64/ios (0700), unmodified, never copied to another machine.
  - Kexts: Apple's own from that version's kernelcache, native arm64, no translation. Only a memory copy is linked, by name, against our kernel
    (method as UniXNU's); no file changed, no instruction changed. A missing name or another layout stops with its name; no invented value.
    Own switch um_ioskext, default 0, arm64 test boots only.
  - Where an original security kext runs (Sandbox, AMFI, CoreTrust), it decides, and our stand-in for it is off in that boot. AMFI then gets
    Apple's own trust cache of the same version, unmodified. Its refusals stand: they are reported, not worked around.
  - Hardware kexts (Secure Enclave, display, GPU, baseband) have no hardware here; they stay out, our own versions or honest errors instead.
  - No network, throwaway root, no App Store decryption, as before.
  - GOAL AND STAND-INS (USER, later that night: "get iOS 27 running on the arm machine, into the desktop; if there are obstacles of any
    kind, mock them and skip"): the Home Screen is the goal. In these iOS 27 test boots our own stand-in may answer in place of whatever
    blocks the way: missing hardware, Secure Enclave and key store, services, and AMFI, trust cache or Sandbox where the original refuses
    or cannot run. This replaces "its refusals stand" above for this line.
    How: in our own kernel code or an own small program, one plain switch per stand-in, default 0, arm64 iOS test boots only. Each is written
    down in scratch/arm64/IOS27-MOCKS.md (what it answers, instead of what, what is lost) and named in the boot result.
    Unchanged: Apple's files on disk; XNU's own page hashes, CS_ENFORCEMENT and W+X rules (if one of these blocks, it comes to the
    coordinator); throwaway root, no network, only Apple's files and own tests; never in a release, candidate or other machine. No real
    account, password or key is used.
- UniXNU's PATCHES (USER, night of 30 Dec: "then we copy his and add them to ours"): UniXNU runs macOS 27.3 on a patched XNU 12377, our kernel
  generation. Its patches for 27's kernel interface may be taken over into our tree.
  - Licence per file: BSD-2-Clause-Patent and APSL parts with their notice, copyright line and source (repo, commit, file) kept in our file
    or patch, and an entry in our notices. MIT likewise. GPL files are not copied: facts only.
  - One small patch per difference, each read by the reviewer. Behaviour only 27 needs sits behind um_os27 (default 0), so macOS 26 boots
    stay as they are. No test answers invented to please a program: an answer is true for our kernel or stays an honest error.
  - NOT covered by this order: patches that loosen page hashes, CS_ENFORCEMENT, W+X, signatures, trust caches, library validation, sandbox or
    task-port rules, or that change Apple's files. They are listed by name with their effect; the coordinator asks the user first.
  - Nothing of theirs is run on the host; no contact with the project.
- reims may be changed (user, 30 Dec: "先跑起来吧 下一步在做reims 我觉得我们可以帮他改 甚至可以反过去提pr"): replaces "no patch".
  - Order: macOS 27 command line and launchd first, reims after that; until then only reading, design and
    this one build (coordinator, 30 Dec): x86_64 RgfxGate with the fat bundle, patches 1 6293dc16, 2 e7b8085e, 3 7434d978, compiled
    in a container without network, non-root, only the working copy writable; the patched pack-payload.py runs only in there. No load,
    no boot. Loading the result needs the user's plain yes: patch 1 admits more slices (by exact hash) than the approved unmodified set.
  - LOADING OUR OWN ReimsGraphics (USER, night of 30 Dec, asked about our modified, self-compiled build without RgfxGate and Graft: "load
    it"): it may be loaded in the macOS 27 x86_64 test VMs, through KEXT_BUNDLES, off by default, never in a candidate, image or release,
    guest without network. The boot script names patches and sums; the reviewer reads the patches, and the link must show nothing
    unresolved, before the first load. RgfxGate and Graft are not part of it and are not loaded. The reims process rules (separate device
    process, no network, only its named files) stay; guest RAM mapping and render node as approved on 29 Dec.
  - Changes only in our working copy under scratch/ext-reims/build, as small separate patches in the project's own style; the original
    tree stays read-only. Goal: x86_64 kexts that also carry and serve the arm64 Metal bundle (translated programs on an x86_64 kernel).
  - Nothing goes upstream (issue, fork, push, PR, contact) before the user has seen the exact text and diff and said yes to that one.
  - Its containers without network, its process rules and the separate goes for loading its kexts stay as they are.
- macOS 27 files (coordinator, 30 Dec): only under $WORK/macos27/, unmodified, x86_64 host only; same limits as for the macOS 26 cache.
  Apple's own decoder (UpdateBrainLibrary) may be called unchanged by our decoder program, as an ordinary user, without network; the libimg4
  stand-in beside it only traps and never answers. um_os27 (default 0, x86_64 test VMs only): honest errors, no invented success.
  - launchd boot of 27 (coordinator, 30 Dec; plan in scratch/fmap/XLAT-KERNEL.md from line 638; TEST ONLY): macos27/root is the system's root,
    frozen, with own layers above it. um_os27=1 covers this boot too. Process 1 may be our own small static x86_64 starter (boot-arg
    launchdsuffix, only in our layer): it fills the arm64 region once with a64run, then execs 27's unmodified /sbin/launchd; if the fill or the
    exec fails it ends, no fallback. The known AMFI lines of an ad hoc file are allowed for that one path. The kext collection comes from
    macos26/root through a launcher copy; without a collection (no AMFI, no Sandbox kext) the boot must not start. Kernel, AMFI, trust caches,
    entitlements, launch constraints and sandbox unchanged; no SEP stub, no plist edits. A refusal ends the boot and goes to the coordinator.
    (30 Dec, after boot pbd27a, sandbox set-up errors only: 27 has 204 sandbox operations, 26's kext 198. These are RECORDED with program,
    call and errno and do not fail the boot, as long as launchd itself goes on: a refused profile (kernel line "204 vs 198", or, since that
    line does not reach the console, the program's own "sandbox initialization failed" / "Failed to enter sandbox" with errno 22, cause
    then written as "likely, not shown"), and launchd's boot task sandbox-enable-root-translation with errno 22 (cause not known; it hands
    the kernel no profile, so the operation count is not the likely one). The caller gets the honest
    error; nothing answers success in its place. Any other errno, any sandbox DENIAL that ends a boot task, and every signature or AMFI
    refusal still ends it and goes to the coordinator.)
  - OWN EMPTY SANDBOX FOR 27, replaces the two sandbox entries below as the way forward (USER, evening of 30 Dec, on hearing that 27 boots
    with 26's kexts: "that won't do, we must be able to boot self-contained; first make an empty implementation after the user-mode
    interface, then fill it in white-box later"). Goal: 27 boots without any file of 26. First step: our own stand-in um_sandbox_stub.c
    (already in the kernel, registers itself when com.apple.security.sandbox is not loaded) answers 27's sandbox calls; 26's Sandbox kext
    is left out of the load, no Apple file changed. It enforces nothing, so set-up calls answer "applied" and checks answer "allowed".
    This is the one named exception to "no invented success"; calls it does not know keep their honest error and are listed.
    Limits: x86_64 test VMs with um_os27=1, guest without network, never in a candidate, image or release; macOS 26 boots keep 26's real
    kext. Every boot result says "no sandbox in force, SIP file rules of the Sandbox kext included" and counts the calls. The kernel says
    at start that the stand-in is registered. This boot is no longer void for the missing Sandbox kext.
    AMFI TOO (USER, evening of 30 Dec: "replace AMFI with ours"): on x86_64, for 27 only, our stand-in (um_amfi_shim.c, um_amfi_macf.c,
    um_amfi_ent.cpp) may take the place of 26's AMFI, CoreTrust and AppleImage4, so that no collection of 26 is needed. Told to the user and
    accepted: certificates are not checked, claimed entitlements are believed, some programs count as platform programs. Unchanged: XNU's
    own checks, i.e. signature format, every page hash (4 and 16 KiB), CS_ENFORCEMENT/hard/kill, W+X refusal. The stand-in is taken as it
    is; any further loosening is named to the coordinator first. Only unmodified Apple files of 27 and our own test programs run. Same
    limits as above: um_os27=1, no network, never in a candidate, image or release; macOS 26 boots keep 26's real AMFI. Each result says
    "own AMFI stand-in: no certificate check, entitlements believed". The rule that a 27 boot without a collection must not start is
    lifted for these boots; the kernel's lines that both stand-ins are registered are required instead.
    Also gone with 26's AMFI (coordinator: part of replacing it; the user added "normal programs aren't affected, we only handle normal
    programs", and is told this list): library validation, launch constraints, AMFI's own decisions and added flags at exec, its rules on
    other processes' task ports, anonymous executable memory and dyld's environment variables. So in these boots um_a64lv's sentence "the
    libraries of the program are validated as ever" does not hold, and each result adds "no library validation, no launch constraints".
    Nothing beyond this list may drop out unnamed. The stand-ins register whenever the real kexts are absent, as before (old macOS 26
    boots with KC=0 need that); for 27 the boot script and the judge demand um_os27=1.
    um_sb27open, kb18, as73's fixed table, boot26s and sb27t are stopped.
    26's quarantine, AppleSystemPolicy and EndpointSecurity cannot load without the Sandbox kext, so they stay out of these boots too
    (coordinator: follows from the user's "self-contained"; told to the user). No symbols are invented to load them. Our quarantine
    stand-in may answer 0x57 with success as it does today; system policy and EndpointSecurity get honest "not available" answers. Where
    26's AMFI is still used (first small boot), it is named explicitly in KEXTS. Every result also says: no quarantine, no system policy, no EndpointSecurity in force.
    Same limits as above; no downloaded or third-party program runs in these VMs.
    26's KEXTS FOR THE DESKTOP, FOR NOW (USER, later the same evening: "let's use 26's kexts first, otherwise it's a lot to write"): for 27's
    desktop 26's unmodified IOSurface, IOHIDFamily, IOGraphicsFamily, IOPCIFamily and what they need may be loaded from macos26/root, as
    before, only in the user's own test VMs. Sandbox and AMFI stay our own stand-ins: 26's Sandbox does not fit 27 (204 vs 198), and the
    user chose ours for AMFI. Own versions of the families come after the desktop runs; the self-contained boot stays the later goal.
    Test program for these boots (coordinator): /usr/appleinternal/sbin/iosurf27, our own source, ad hoc, no entitlements, run as root, in
    the boots with 26's seven kexts only. It starts itself again for each part (six starts), 90 s per part, 400 s in all, writes no file and
    prints no address; it switches HID events on briefly in the guest and off again. A FAILED step is recorded; a refused signature, other
    exec flags than those written down before, a panic or a killed program fails the boot. It proves only that 27's libraries and 26's kexts
    agree on these calls.
    User plug-ins in kext folders (coordinator, 30 Dec): 27's layers may hold the user-space plug-in bundles under
    /System/Library/Extensions that 27's own libraries open (first IOHIDFamily's two), unmodified from 27's payload. Only these bundles and the
    folders above them; no kernel binary, no Info.plist of the kext itself. They run as ordinary translated libraries under XNU's checks.
    27's OWN arm64 KEXTS, TRANSLATED (USER, night of 30 Dec: "just let our translator support kexts; we'll reimplement them ourselves later"):
    work on running 27's own arm64 kexts, unmodified, through our translator inside the x86_64 kernel. Own switch um_a64kext, default 0,
    x86_64 test VMs with um_os27=1 only, never in a candidate, image or release. The kext comes from 27's kernelcache under macos27/, named
    by its sum in the boot script; only a memory copy is linked and translated, no file is changed. An unknown instruction, a missing
    import or a structure whose layout does not match stops with its name; no invented value stands in for it. The native kernel, native
    kexts and user-mode translation stay as they are. Translated 27 Sandbox or AMFI may replace our stand-ins only after the coordinator's
    word. The boot with 26's seven kexts goes on beside it until translation carries the desktop. First trial: a small kext without
    structure reads; each further one is named to the coordinator.
    App sandbox (coordinator): the stand-in cannot restrict such programs either. So in these VMs only unmodified Apple files of 27 and our
    own test programs run, no third-party apps. a64run's own refusal of app-sandbox programs stays as it is; if 27's boot needs one of
    Apple's, it is named to the coordinator first.
  - Sandbox of 27, FIRST STEP, comes before the entry below (USER, later on 30 Dec: "if it doesn't match, replace it with empty rules, as
    long as it runs normally"): one rule, no list of programs. When a program of 27 hands the kernel a compiled profile with 27's operation
    count (204), a64run hands over one fixed table instead: "(version 1) (allow default)", compiled once by 26's unmodified libsandbox. The
    call itself stays real: the unmodified kext checks and applies the table, and its answer goes back unchanged. So the program is in a
    sandbox that forbids nothing by itself; the kext's own platform rules, file rights, signatures, AMFI and entitlements stay as they are.
    Limits: own switch, default 0, x86_64 test VMs with um_os27=1 only, guest without network, never in a candidate, image or release. One
    log line per replacement (program, profile name if known). Not for macOS 26 programs, iOS, or third-party apps with the app sandbox
    (com.apple.security.app-sandbox: as today). Every other sandbox error stays as today. Each boot result says "27's sandbox rules not in
    force" and gives the count. No test result from such a boot may be called a statement about 27's sandbox.
    Form (design B.27 in XLAT-KERNEL.md): the switch is the kernel boot-arg um_sb27open; the kernel prints and counts each replacement
    (program and pid, no profile name). If 27's table has another type than expected, nothing is replaced and it comes back to the
    coordinator. Profiles given by NAME (launchd, xpcproxy, sandbox_init with a name) are not covered: they fail as today and are listed.
    The entry below is the later improvement (real rules); where it says "no allow-all profile" it means that later form.
  - Sandbox profiles of 27 on 26's kext (USER, 30 Dec: "rules it doesn't know are simply ignored", after the losses had been explained):
    27's own .sb text, with the caller's own parameters, may be compiled by 26's unmodified libsandbox instead of 27's, and the result is
    handed to the kernel in the ordinary call. Only what 26's compiler does not know is left out: the single operation or filter if the rest
    of the rule can stay exactly as it is, else the whole rule. Known so far: 15 rules in 12 files (10 deny, 5 allow); six operations 26's
    kext cannot refuse at all. Each omission is logged (profile, rule text, deny or allow).
    Limits: own switch, default 0, x86_64 test VMs with um_os27=1 only; never in a candidate, image or release. The kext, its checks and
    Apple's files stay unchanged. No empty or allow-all profile, no false success, no skipped sandbox call: any other compile error, or a
    refusal by the kext, reaches the caller as today. No profile gets rules that 27's text does not have. A helper only turns text into a
    table; it gets no right over other processes and enters no sandbox for them. macOS 26 programs, the container/app sandbox path and
    iOS are not covered. Each boot result names the switch and the count of omitted rules.
- Translator builds may be compiled on the arm64 machine and linked here (proven byte-identical, round 53); symbol lists made from Apple
  files stay here.
- no inbound network exposure.

## Build and test environment
- Docker image `xnu-um-dev:latest` (no root/sudo on the host; docker works). Mount: `-v $WORK:/k -w /k/xnu-um`.
  It contains:
  - Apple-target toolchain: `/opt/unixnu-linux/llvm/bin/clang` (clang 24, xnu-builtin, targets `arm64e-apple-macos`),
    cctools/ld64 at `/opt/unixnu-linux/CommandLineTools/usr/bin` (`ld`, `otool`, `nm`, `mig`, `libtool`, `codesign_allocate`),
    `iig` at `/opt/unixnu-linux/XcodeDefault.xctoolchain/usr/bin`, MacOSX SDK at `/opt/unixnu-linux/CommandLineTools/SDKs/MacOSX.sdk`.
    Look at `UniXNU/scripts/` and `UniXNU/unixnu` for how UniXNU invokes them (`UNIXNU_TOOLCHAIN=/opt/unixnu-linux`).
  - Linux aarch64 cross toolchain: `aarch64-linux-gnu-gcc/g++` (glibc, use `-static` for anything run in the VM).
  - Host x86_64 gcc/clang 19 for pure-logic unit tests.
  - `qemu-aarch64 -cpu max` for single-process aarch64 tests (threads, signals ok; **no ptrace/seccomp**).
  - `tools/vmrun.sh <dir> '<cmd>' [timeout]`: boots a real arm64 Linux 6.12 kernel (qemu-system TCG, `-cpu max`, PAC, 48-bit VA)
    with `<dir>` copied to `/t`, runs `<cmd>` as root, prints output, returns its exit code. ~10 s boot. Static binaries only.
    `run_as_user <cmd>` inside runs as uid 1000. Env: `VMRUN_CPUS`, `VMRUN_MEM`.
  - Vulkan: `libvulkan-dev`, `mesa-vulkan-drivers` (lavapipe), `glslang-tools`, `spirv-tools` (x86_64 host side).
  - `python3-capstone`.
- If you need more packages, build a derived image `FROM xnu-um-dev:latest` named `xnu-um-<yourtask>`; don't retag xnu-um-dev.
- Put scratch files under `$WORK/scratch/<yourtask>/` (on disk), not in `$R`.
  Don't put them in `/tmp`: it is a RAM-backed tmpfs, already 73% full. Existing `/tmp/xnu-um-*` paths still work.

## Running in parallel (updated 2026-12-22)
About 9 agents boot xnu-um at the same time on 16 cores and 30 GB of RAM. Isolate everything:
- **Your own run root.** Use `RUN=<yourtask> tools/run-macos.sh` (same as `OVL=<yourtask>`). It boots an overlay:
  the pristine export is the shared lower layer, and your writes go to `$M/ovl/<yourtask>`
  (`M=$WORK/macos26`). Setup takes about 3 s, and every VM shares one host inode and page cache
  per file. Don't make reflink clones: each has its own inode and so its own copy in the host page cache.
  Never boot another agent's run root. Overlay `work/` dirs are root-owned, so ask the coordinator to clean them up.
- **Your own kernel and host builds** when you change kernel or host code. Link into your scratch dir
  (`UM_LINK_WORK`/`UM_LINK_IMAGE`) and boot with `KERNEL=...`. Only the owner writes the shared outputs:
  the machine agent owns `xnu/out/xnu-um.kernel`, the runtime agent owns `host/build/*`.
- **Memory (MANDATORY).** The host ran out of RAM twice on 2026-12-22, and the user had to reboot it.
  User rule: **keep host memory use below 80%; otherwise queue.**
  - Every guest boot and every heavy job (kernel link, big compile, KC tooling, GPU tests) goes through
    `tools/bootslot.sh`. Example: `tools/bootslot.sh env RUN=<task> tools/run-macos.sh` (MEM=1G is the default).
    - bootslot's default estimate is now the container cap run-macos.sh will apply. It reads MEM, GUI and AUTOLOGIN from
      the environment or from `env K=V` args, and works out MEM+1024, or for GUI+AUTOLOGIN MEM+2560 at CPUS>=3
      (the GUI default is now CPUS=3) and MEM+2048 at CPUS=2. It also reads CPUS.
      Set XNU_UM_JOB_MB only to override it.
    - **Timing runs** (any boot whose wall-clock, boot-time or CPU numbers you report or A/B): run them with
      `XNU_UM_BOOT_TIMED=1 tools/bootslot.sh ...`. `XNU_UM_BOOT_EXCLUSIVE=1` is an alias.
      - There are **three timing lanes** (lane 2 added 2026-12-24 12:15): lane 0 is physical cores 0-1 (cpus 0,1,8,9),
        lane 1 is cores 2-3 (cpus 2,3,10,11), lane 2 is cores 4-5 (cpus 4,5,12,13).
        Each runs one timing job at a time, the lanes share one FIFO, and they don't wait for the general slots.
      - All other jobs are pinned to cores 6-7 (cpus 6,7,14,15), using taskset and `docker --cpuset-cpus` via `XNU_UM_CPUSET`.
      - **Lanes are NOT identical** (correction 2026-12-24 13:30): lane 1's cpu 11 takes the nvme interrupts, and
        lanes 1 and 2 differed by ~20% on one workload. Run every arm of an A/B on the same lane: set
        `XNU_UM_BOOT_LANE=0|1|2` (with TIMED=1) to wait for that lane only. Report the lane number next to your numbers.
        Results from earlier A/Bs that mixed lanes are indicative only.
      - `XNU_UM_BOOT_TIMED=wide` takes both lanes at once (cores 0-3, cpus 0-3,8-11). Use it only for CPUS=3/4 timing runs.
        It blocks every other timing job while it waits and while it runs, so keep these runs few and short.
      - Numbers from unpinned boots that ran alongside other guests are not valid for A/B comparisons.
      - **Settle before measuring** (2026-12-25): a CLI boot's guest command starts at uptime ~12 s, while launchd
        and the daemons are still starting. Microbenchmarks run then read 10-20x slow (getppid 42-63 us vs 3.5 us
        settled). Sleep at least 90 s in the guest first (or wait for the idle check), and say so with your numbers.
      - Start your own `docker run` with `${XNU_UM_CPUSET:+--cpuset-cpus=$XNU_UM_CPUSET}` so it stays in its lane.
    - Heavy non-boot jobs set a measured estimate (incremental kernel build+link peaks at about 400 MiB, so use `XNU_UM_JOB_MB=800`;
      a 2-VM 768M suite run peaks at about 400 MiB, so use 1024). Size estimates from memory.peak, not guesses: with about 21.5 GB of
      baseline use on the host, a job estimated at 4000 MB never fits.
    - A job starts only if used memory plus its estimate stays within 80% of RAM. Waiting in the queue is normal;
      never bypass it.
  - Every `docker run` gets a hard cgroup cap: `--memory=${XNU_UM_JOB_MB:-2048}m --memory-swap=${XNU_UM_JOB_MB:-2048}m`.
    The default guest is `MEM=1G`, so the cap is MEM+1 GiB (run-macos.sh sets it). If you set `MEM=2G`, also set `XNU_UM_JOB_MB=3072`.
  - The coordinator runs its own memory watcher (kept outside this repo). Above 88% it kills the newest xnu-um container.
  - Run one guest at a time per agent (coordinator default, not a user rule; shape B may run two while bootslot admits them, 25 Dec), and always set a timeout (`TMO=`).
  - Start containers with `tools/drun.sh` (auto-cleanup; see the command-line rule below) and name them `--name xnu-um-<yourtask>-<n>`.
    drun.sh hides $WORK/osk.txt (empty, read-only) in every container that mounts the work root or above (06:40 UTC, 27 Dec;
    undo scratch/coord/drun.pre-mask.sh). New scripts still mount only the folders they need, read-only where possible, with --network none.
    A direct `docker run` is not covered: use drun.sh.
    Never use a bare `docker run`, and never hard-code a cpuset. drun adds `--cpuset-cpus=$XNU_UM_CPUSET` (or the general
    cpus 6,7,14,15) and a `--memory` cap when you leave them out (2026-12-24: unpinned and stale-cpuset containers were
    found on timing lane 2 and skewed other agents' A/Bs).
    Pitfall: `tools/bootslot.sh tools/drun.sh ${XNU_UM_CPUSET:+--cpuset-cpus=$XNU_UM_CPUSET} ...` typed on the command
    line expands in YOUR shell before bootslot sets the variable, so it is always empty. Do the expansion inside the
    bootslot child: `tools/bootslot.sh bash /path/your-launcher.sh ...` with the docker call in that script, or just
    call `tools/bootslot.sh tools/drun.sh ...` with no cpuset flag and let drun add it.
  - /tmp is RAM and was wiped by the reboot: anything you had in `/tmp/xnu-um-*` is gone. Keep everything in
    `$WORK/scratch/<task>/`.
- **Network.** Containers get no published ports (`-p`). Guest networking must be outbound-only user-mode NAT, with no
  host listening sockets and no inbound port forwards; inbound access needs explicit user approval.
- **Keep the shared tree buildable.** Source files in `$R` must always compile with `-Wall -Wextra -Werror`,
  because owners rebuild the shared outputs from the live tree at any time. Do experimental or half-done edits
  in a scratch copy, or behind a flag that still compiles cleanly.
- **Replace shared images atomically; never overwrite them in place.** The host maps kernel images, KCs, kexts
  and (with DAX) hostfs files straight from the file, so every running VM shares the same page cache. Using
  `cp`, `cat >`, `dd` or an in-place link output on such a file truncates the inode, and every VM that has it
  mapped dies with SIGBUS (boot17, 2026-12-22). This applies to any kernel or kext a VM might be running,
  including your own scratch ones.
  - Write a temp file in the same directory, then `mv` it over the target. A running VM keeps the old inode.
  - Make link scripts follow the same rule: link to a temp file, then rename it.
- **Cross-area fixes.** If the fix lives in another agent's files, don't edit them. Write the finding (evidence,
  suspected cause, proposed diff) to `include/um/PROPOSALS.md` or `host/BOOTLOG.md`, and say so in your report.
  The coordinator routes it.
- **Never delete anything yourself. Move it to the trash with `tools/trash.sh <path>...`** (user direction 2026-12-23:
  every rm prompt interrupts the user). trash.sh only uses `mv` into `scratch/.trash/`, and the coordinator empties the
  trash. That also covers scripts, test harnesses and cleanup steps: no `rm`, `rm -rf`, `find -delete`, `shutil.rmtree`,
  `os.remove`/`unlink` loops or `git clean`. For temporary files, write into a fresh `mktemp -d` under your scratch dir
  and leave it in place, or call trash.sh on it afterwards. trash.sh also handles root-owned paths (overlay `work/`)
  by renaming them as root in a throwaway container, so you never need anyone else to clean up.
- **Never put `rm` inside a long or compound shell command** (`&&`/`;` chains, pipes, loops, `sh -c`/`docker run ... sh -c`,
  heredocs, `$VAR` or glob paths). The tool harness blocks those as a possibly dangerous removal and stalls the work.
  If you must delete something, look at the target first, then run a standalone `rm -rf /exact/literal/path` as its
  own command. Better still, write to a fresh `mktemp -d` directory or overwrite in place, so that nothing needs deleting.
  **This includes scripts.** Inline python/bash heredocs, `sh -c` strings, and script files you write and then run
  (`rm`, `rm -rf $DIR`, `find -delete`, `shutil.rmtree`, `os.remove` loops) also get stopped for user confirmation.
  Don't delete from scripts at all: write each run into a new uniquely named dir (`mktemp -d` under your scratch)
  and leave old ones in place. If cleanup is really needed, list the exact paths in your report; the coordinator
  or the user deletes them.
- **No removal-looking text on any command line at all** (user direction 2026-12-24: the harness can't tell a
  harmless token from a real deletion and stops for the user's confirmation). That means no `rm`, `rmdir`, `unlink`,
  `-delete`, `shred`, `truncate`, `git clean`, `docker rm`/`docker rmi`, and **no `docker run --rm`**: use
  `tools/drun.sh <docker run args...>` instead (it adds the flag inside the script). Use `tools/trash.sh` to remove
  things and `docker stop` for containers (drun containers clean themselves up).
- **Keep command lines simple.** No zsh-only expansions either (`${(f)X}`, `${=X}`, glob qualifiers): even a read-only search with one
  prompts the user (29 Dec 2026). Literal paths, separate calls, or a script file; also for command strings sent over ssh. Long chains with heredocs, `for`/`until` loops, `$(...)` and `sh -c` strings are
  what the harness can't parse confidently. Put that logic in a script file under your scratch dir (written with the
  file tool) and run it as `bash /exact/path/script.sh args`. Inline python goes in a `.py` file run with `python3 -I`.

## Honesty
- Mark every claim `planned`, `implemented` (compiles), or `host-verified` (you ran a real command and saw the result; quote it).
- Never invent measurements, addresses or offsets. If something is unknown, say how to find it.

## Code
- C11 for host code (`-Wall -Wextra -Werror`), XNU-style C/C++ for kernel-side code. License header
  `SPDX-License-Identifier: BSD-2-Clause-Patent`, keep Apple APSL headers on anything derived from XNU sources.
- Prefer reusing proven code from UniXNU/refs (keep notices) over rewriting.
- Add unit tests for pure logic and run them.
- Do not git commit, push, or download Apple proprietary binaries (IPSWs, dyld caches) anywhere.

## Finish
Write `<your dir>/STATUS.md`: what exists (paths), what is host-verified (commands + quoted results), what is
blocked and why, interface proposals you made, and the next concrete steps. Your final message: a ≤25-line summary of the same.

## Memory gate (user rule, 2026-12-25)

High memory use and leaks are not acceptable. This is a release gate, on par with correctness:
- Every kernel, host or metald promotion, and every shape B stage, reports host memory (anon + shmem of the VM's cgroup,
  shared parts counted once) against the live version, same workload and MEM. More than 5% higher (and above
  run-to-run noise) blocks it.
- Leak check, at milestones only (user, 2026-12-25): once on the final candidate of a promotion, once per finished shape B
  stage, and before anything becomes default. Not per build or per fix. One boot, compared with one stored baseline.
  How: repeat the same workload (process spawn/exit, thread create/exit, app open/quit) until it levels off. Host
  memory, host threads, fds, mappings and guest zone / wired pages must stop growing. Any steady growth blocks it.
- Per-thread and per-process costs (host stacks, stubs, slots) are stated as numbers and freed on exit.

## Desktop boot validity (2026-12-26)

A desktop boot whose host log has `xnu-um-metald unavailable` is void for any timing, CPU share or count, unless the run
was meant to have no Metal: Metal clients abort and relaunch in a loop. run-macos.sh cannot catch every case (a wrapper
HOSTBIN can pass its check and still exec a host binary with no metald beside it). So every desktop driver:
- stops the set at the first boot with that line, and on repeated SIGABRT relaunches of the same service;
- reports, with its results, that the line was absent and how many aborts each boot had.
This has now voided nthreads' shape B desktop boots (25 Dec) and b5's s6, g1-0 and g1-1 (26 Dec).

## Launcher default change: UM_CSR=0x6f (2026-12-26 09:5x UTC)

tools/run-macos.sh now passes um_csr=0x6f by default (was the kernel's own 0x7f): it drops only CSR_ALLOW_APPLE_INTERNAL.
Program launches get faster (`/usr/bin/true` -32%), so launch-heavy times from before this change are not comparable with
times after it. Timed sets pin UM_CSR explicitly and state the value. UM_CSR= (empty) restores the old behaviour.

## Launcher default change: update service available in desktop boots (2026-12-26 16:25)
- AUTOLOGIN=1 boots with LEAN=1 no longer disable com.apple.softwareupdated (it starts on first use, about 17 MiB); automatic
  update checks and downloads are switched off (tools/macos-root/lean-su.plist, su-noauto.plist). Reason: Safari died with
  SIGSEGV in 3 of 10 launches without the service and 0 of 10 with it (scratch/b5/sysrw, u1-d and u2-e). A Safari SIGSEGV in
  older desktop boots does not by itself count against the change under test. A LEAN_LIST boot is unaffected.
- Compare desktop memory only between boots started by the same launcher version.

## Kernel promotion: k128c (2026-12-26 19:52 UTC, machine agent)
- xnu/out/xnu-um.kernel = k128c, sha256 69f9a0d93d5646b7cba99763ead310f98b496a211e1e933330306126bef6e9df (was k126b
  3ff04639edbbc6bcce64c7c3b91b1182ccf445a0cd0e69a4b7e080adbf8c8b8d). xnu/machine/um matches the k128c source.
- Changes from k126b. The gate covered all of them together:
  1. P-COWPRIV in osfmk/vm/vm_fault.c (patches vm-fault-um-cow-private{,-2}.patch). Boot-arg um_cow_priv, default 0
     (off). The off path only increments counters (vm_um_cowp_st; this kernel has no sysctl for them).
  2. b5 syscall-rewrite kernel support (um_trap.c, um_fpu.c, um_pmap.c, um_pmap_x86.h). Boot-arg um_sysrw, default 0.
     At 0 the run path is k126b's, and the host prints "syscall rewrite: OFF: this kernel does not support it".
     um_sysrw=1 needs a host with XNU_UM_SYSRW=1.
  3. UMHostFS name-cache guard: the driver plus vfs-cache-enter-if-gen.patch, with sysctl debug.umhfs_nc.
  4. The shared-region pager test hooks (um_srp_t_*) are gone from um_srp_window_page. They were in k126b and are in no
     patch.
- Gate:
  - Lane 0, back to back, ABBA (k126b, k128c, k128c, k126b): Dock 44/43/41/39 s and CPU to the last snap
    494/496/460/469 s. Guest RAM was equal, and settled total memory was +2.5% and -1.9%, the gap coming from metald
    anon and the widget mix.
  - Average over 3 pairs: settled about +1.9%, peak about +1.7%. No first-boot effect.
  - All gate desktops: EXIT 0, 0 panics, GPU pair line present, Safari opened by path.
  - Also passed: fptest v3 and cowtest, and b5's smoke with um_sysrw=0.
  - On general slots, k128c was about 2.5x later to the Dock in 3 boots. That came from host load: the lane boots
    showed no gap.
- Rollback:
  `cp scratch/xnu-machine/work/promo/k126b/xnu-um.kernel xnu/out/.k && mv xnu/out/.k xnu/out/xnu-um.kernel`, plus the
  4 machine files from scratch/xnu-machine/work/promo/k126b/x86_64/ (copy each to a temporary file, then mv).
- Next kernel after k128c will carry the timer_call lock-order fix (inproc,
  scratch/inproc/s3/timer-fix/um_w_timer_call.c). Its timer_queue_shutdown part has never been exercised.
- Launcher default since 20:22:28 UTC: um_cow_priv=1 with the ring engine (coordinator change; tools/run-macos.sh
  beb4a78497b1abe2, was 7879e96e1d22287d; backup scratch/coord/run-macos.sh.pre-cowpriv). To turn it off, pass
  um_cow_priv=0 explicitly; an explicit value wins. Each boot reads the launcher when it starts. Runs meant to match
  older default-off runs (the tf2 loops, for example) need um_cow_priv=0. XNU_UM_SYSRW=1 now also adds um_sysrw=1; the
  rewrite itself stays off by default.
  - Gate for the default: fprun k128c cp1 (um_cow_priv=1): EXIT 0, 0 panics. fptest v3 bad 0 at 4 and 8 threads,
    fptest-ctl ok, cowtest fails 0. cowtest F prints bad x 10 + children, so "pass bad 8" means 0 bad and 8 children
    forked: a clean pass. Lane desktop xd-k128c-cp1: settled -3.6% and peak -1.1% against the k128c lane mean, Safari ok.
- Launcher default since 22:27:31 UTC: XNU_UM_SYSRW=auto (coordinator; run-macos.sh 19bea5cd167c4e05, backup
  scratch/coord/run-macos.sh.pre-sysrw). auto = 1 with the ring engine (not coloc) and a HOSTBIN binary that has the
  guarded rewrite; 0 with a wrapper HOSTBIN. XNU_UM_SYSRW=0 turns it off. Pin it in both arms of every pair.
  - Gate: desktop pair (TAL 56.7 -> 57.1 s, CPU to TAL 278 -> 275 s, timer p99 4.20 -> 4.24 ms), tf2 120/120, 25 min
    leak run with no growth. Page tables level +20% (+3.9 MiB, constant) FAILED the 2% bar; waived by the coordinator.
    b5 still has to find where it comes from; if it grows with processes or time, the default goes back to 0.
  - Smoke with the default (22:47): SMOKEOK, EXIT 0, 512 sites in 13 pages, 0 panics.
- 22:46 UTC: run-macos.sh ce9abeb86bc8f5f3 passes XNU_UM_SKAS_FAULT_SPIN into the container (before, it was dropped, so
  earlier launcher boots with a non-wrapper host never had it on). Backup run-macos.sh.pre-fspin.

## Kernel promotion: k129a (2026-12-26 21:41 UTC, machine agent)
- xnu/out/xnu-um.kernel = k129a, sha256 7b208019ebf0ccb5b6b4f332d6bbc3d3c2149b701966789b126d70703c2b51a1 (was k128c
  69f9a0d93d5646b7…). xnu/machine/um matches the k129a source.
- One change from k128c: inproc's timer_call lock-order fix, the new file xnu/machine/um/um_w_timer_call.c. It is a
  wrapper TU, and the link auto-excludes the stock osfmk timer_call.o. timer_call_enqueue_deadline_unlocked and
  timer_longterm_enqueue_unlocked now release tc_lock before the queue lock, so expiry can no longer lose a timer
  between the two. timer_queue_shutdown gets the same swap; that path has still never been exercised.
- Gate:
  - CLI on the pinned host c2e98baf, with the TEST ONLY build k129t (forced 3 ms pause between the two releases):
    - new order: 466 short-queue and 186 long-term pauses, 0 timers lost, no sleep loop stuck;
    - stock order: 419 and 187 pauses, also 0 lost. Inproc's earlier run lost 1+1 in 399, so on ring this gate only
      shows the fix does no harm.
    - k129a smoke: tf2, fptest and cowtest all clean.
  - Lane 1 desktops, ABBA k128c, k129a, k129a, k128c, p13y host, um_cow_priv=1 default in both arms:
    - settled memory -0.9% and -0.6%, peak -1.2% and -0.1%;
    - Dock 39 vs 39 s in the clean pair;
    - UI timer p99 8.2-8.5 vs 8.5-8.8 ms. The first k128c boot is void for timing (falcon-sensor load, nthreads).
    - All 4 boots: EXIT 0, 0 panics, Safari ok, metald ok, 0 aborts.
  - Check boot on the live prom16 host with launcher defaults: EXIT 0, 0 panics.
- Open: the tf2 stall (a whole-guest pause of up to several seconds in ptt2w tf2, seen on k128c/k128d with the rewrite
  on and off) is NOT fixed by k129a, and k129a is not known to change it. b5's finding: a ticket lock handed to a vCPU
  that is off its host CPU; um_pvlock=1 removed it in b5's test. The follow-up is in the next candidate (k130).
- Rollback: `cp scratch/xnu-machine/work/promo/k128c/xnu-um.kernel xnu/out/.k && mv xnu/out/.k xnu/out/xnu-um.kernel`,
  and move xnu/machine/um/um_w_timer_call.c to the trash (tools/trash.sh) so the live tree matches k128c again.

## Host promotion: prom23 = p23b (2026-12-28 08:05 UTC, runtime agent) - base of the live host, see P-DX1 and P-DX3
- host x86_64 27f42260c67634de, aarch64 56e69db46b791739; metald d2a4e2938eed33f0 and um-slidegen 6de97c06aa24ee61 unchanged.
- include/um/hostops.h is now 1402d7cc9cf533f8: nat_swap_state added at the end (optional; check ops->size and NULL). Older kernels run unchanged.
- Contents: GPU close-timeout fix (no respawn or slot reuse before the old helper is confirmed gone; a stats timeout no longer kills it),
  host swap report for native memory, ring fix rdf4, slow-record log.
- Gate: CLI + desktop with k134a (1284 s after the Dock, 0 panics, GPU counters all 0), 4 loaded skas checks clean, mirrored perfbench
  pair: no operation >3% worse in both halves; live CLI boot PASS.
- latecheck stays part of every desktop gate until prom24 (one slow close can still hold up other programs' GPU requests).
- Pin: $WORK/scratch/runtime/hb/p23.Dowb. Log: scratch/runtime/runs/k131ugate-k134ad-p23b.log.
- Rollback: `bash $WORK/scratch/runtime/scripts/unprom23.sh $WORK/scratch/runtime/hb/prom23-bak.raau`

## Host promotion: prom22 = p22f (2026-12-28 06:29 UTC, runtime agent) - replaced by prom23
- host x86_64 2ae6da83fb03f67d, aarch64 3667fbb19a3c605f; metald d2a4e2938eed33f0 and um-slidegen 6de97c06aa24ee61 unchanged. hostops.h unchanged.
- Fixes only: complete waits for stub teardown (host race: stale or freed pages under load), GPU exit-summary line at platform halt, slow-record log.
- Gate: 16 loaded + 4 near-quiet skas checks clean, ABBA +1.0% CPU to the Dock (parity), joint CLI + desktop with k131u 1293 s after the Dock,
  exit summary and guest GPU counters all 0, 0 panics.
- Pin: $WORK/scratch/runtime/hb/p22.Ahek. Log: scratch/runtime/runs/k131ugate-p22f.log.
- Rollback: `bash $WORK/scratch/runtime/scripts/unprom22.sh $WORK/scratch/runtime/hb/prom22-bak.GYhM`

## Host promotion: prom21 = p21c (2026-12-27 15:38 UTC, runtime agent) - replaced by prom22
- host/build x86_64 70ad3a1bf485d2a2, aarch64 2363d8fe9d08a8f8 (was prom20 58594ad1). metald d2a4e2938eed33f0 and um-slidegen
  6de97c06aa24ee61 unchanged. Kernel stays k131e. Pin: scratch/runtime/hb/p21.bQOY.
- Two ABBA desktop sets: CPU, Dock, login and memory level with prom20, 0 panics. CLI and desktop smokes passed; the desktop
  smoke ran on a loaded machine and was slow (Dock 141 s), so its times say nothing.
- The host now sets the STUB_GONE boot bit; km6a and later pick zero mode 2 from it. k131e ignores it.
- Rollback: bash $WORK/scratch/runtime/scripts/unprom21.sh $WORK/scratch/runtime/hb/prom21-bak.xtKj
- Launcher since 16:03 UTC: tools/run-macos.sh 37e170fbf81ddf25. New: KEXT_PIN="UMGPU=<sha> ..." (refuses a boot whose kexts differ),
  "run-macos: id ..." lines at the top of every boot log, XNU_UM_NAT_MB (native window size, MiB). Previous: scratch/coord/run-macos.pre-kextid.sh.
- include/um/hostops.h since 16:04 UTC has UM_HFS_LOOKUP_DIRHINT and nat_resident (optional, at the end of the table). The live host
  does not implement them yet; the next host batch does. Callers check ops->size and NULL.

## Host promotion: prom25 (2026-12-28 20:24 UTC, runtime agent) - LIVE
- Host x86_64 e40c3a4a, aarch64 ee71bfd9. Unchanged: metald e8cfd53c, tools/run-macos.sh 8d7ff0cf, KEXT_PIN 41e918d7, hostops.h 1402d7cc.
  Sources: host/runtime/dax.c 65542ec8, host/Makefile 3499904f, host/tests/test_dax.c e41359b2 (new). Pin scratch/runtime/hb/p25.8FbL.
- Change: DAX extent indexes ((dev, ino) hash for reuse, per-2 MiB slot table, first-fit hint); same behaviour. Microbenchmark at 2000 extents:
  hit 16.5 -> 1.05 us, own map 20.7 -> 4.2 us, miss 37.4 -> 10.8 us. No timed desktop A/B.
- Gate with k135sa: CLI + full desktop PASS (Dock 66 s, 0 panics), settled memory 2353 / 2132 MiB (k135sa gate 2392 / 2156); TSan and ASan
  0 reports; live CLI check PASS. Log: scratch/runtime/runs/p25gate-g1.log.
- Fast mode must NOT take this dax.c as it is (needs shared-heap slots and 64 KiB entries): separate diff, lockcut reads it first.
- Rollback (before k135sa and prom24 if several go): `bash $WORK/scratch/runtime/scripts/unprom25.sh $WORK/scratch/runtime/hb/prom25-bak.MSTj`

## Host promotion: prom24 (2026-12-28 19:24 UTC, runtime agent) - replaced by prom25
- Host x86_64 f7944873, aarch64 41d964be, metald e8cfd53c, tools/run-macos.sh 8d7ff0cf, UMGPU.kext KEXT_PIN 41e918d7;
  um-slidegen 6de97c06 and hostops.h 1402d7cc unchanged. 41 changed + 11 new sources from pin scratch/runtime/hb/p24.zX2G.
- Fixes: P-BF1 (no thread runs user code before the results of its batch are read), two metald / bundle fixes (ka-fix2, uwb2), P-DX3 base.
- Gate with k135s: CLI + full desktop (Dock 71 s, 0 panics) + both umgpu_ka arms PASS; ASan 0 reports; live CLI check PASS.
  Log: scratch/runtime/runs/p24g2run-1.log.
- Desktop gates now expect metald e8cfd53c. Private hosts rebase on this pin before any correctness verdict.
- Rollback (k135sa first if both go): `bash $WORK/scratch/runtime/scripts/unprom24.sh $WORK/scratch/runtime/hb/prom24-bak.JsJJ`

## Host hotfix: P-DX3 (2026-12-28 16:01 UTC, runtime agent) - replaced by prom24
- Host = P-DX1 host + the P-DX3 fix (a map operation that crosses a split DAX range no longer fails). x86_64 31459493,
  aarch64 0b28494f; hostops.h 1402d7cc, metald d2a4e293 and um-slidegen 6de97c06 unchanged. Patch scratch/runtime/runs/dx3.diff f5773f25.
- Gate: make check 46 OK, reproducer fails on edc2e9b9 and passes here, CLI + full desktop with k135b (Dock 67 s, 0 panics), live CLI check.
- Pin: scratch/runtime/hb/dx3.YwWQ. Private hosts rebase on it before any correctness verdict.
- Rollback: `bash $WORK/scratch/runtime/scripts/unpromdx3.sh $WORK/scratch/runtime/hb/promdx3-bak.Be5f`

## Host hotfix: P-DX1 (2026-12-28 09:47 UTC, runtime agent) - replaced by P-DX3
- Host = prom23 + the P-DX1 fix only. x86_64 edc2e9b9ad19a3f4, aarch64 8de6c0fb0c64beef; hostops.h 1402d7cc, metald
  d2a4e2938eed and um-slidegen 6de97c06 unchanged. Pin $WORK/scratch/runtime/hb/dx1.1MgG
- Bug fixed: with 256 DAX files in a stub, one batch could close a file still named by an unsent map request, and the
  wrong file was mapped. Every host built from p23b or older has it: repeat wrong-content failures on this host, and
  rebase private hosts before a correctness verdict. Fast-mode processes have it only when they fall back to ring mode.
- Gate with k135b: CLI + full desktop PASS (Dock at 63 s, 1291 s after it, 0 panics, latecheck 0/0, wallpaper ok, GPU
  counters clean). The case itself did not come up in these boots (0 skips); only the stress test reproduces it.
- Live CLI boot PASS. Timed pair against prom23 still to run.
- Rollback: `bash $WORK/scratch/runtime/scripts/unpromdx1.sh $WORK/scratch/runtime/hb/promdx1-bak.fpa2`

## Kernel promotion: kfr1 (2026-12-29 08:54 UTC, machine agent) - LIVE
- xnu/out/xnu-um.kernel = kfr1, sha256 b4808ef2440de7c3c8062d7914402b6ed9543d24433ae36843a5f17d2f903a44 = k135sa + live-frnomark.diff
  d8b90c0d: free pages are no longer marked "reads as zero" at boot (measured: 2 of 237,901 marked pages held old data). Changed:
  um_freerep.c, um_sysctl.c (marked_early leaves machdep.um.freerep).
- Gate against k135sa on the same launcher: CLI + full desktop PASS (Dock 62 vs 64 s, login 103.3 vs 100.8 s, 0 panics), memory
  2117 / 1977 vs 2183 / 1963 MiB. One pair only.
- Open: CLI boot 30.4 vs 28.4 s, not settled (outside load in the kfr1 run); 4 alternating repeats per kernel are queued. Live smoke boot
  still to run.
- Rollback (this one before prom25): `bash $WORK/scratch/xnu-machine/work/s9/frn/unkfr1.sh $WORK/scratch/runtime/kbak/k135sa-fr1.t3LI`

## Kernel promotion: k135sa (2026-12-28 19:27 UTC, runtime agent) - replaced by kfr1
- xnu/out/xnu-um.kernel = k135sa, sha256 cbbb90571cbc3559b7ec5299f5c0ba281ff9d95689cb8512fc6a099ee57dd787 = k135s + the alias guard
  (alias.diff 40134349): two vnodes of one host file are recognised again whatever their extent sizes. Changed: um_dax.c, um_sysctl.c.
- Gate on host 31459493: CLI + full desktop PASS (Dock 68 s, 0 panics), both vnode orders tested (ha1, ha2), settled memory level with
  k135s; live CLI check PASS on the prom24 host. Log: scratch/runtime/runs/k135sagate-k135sa.log.
- Cost: one more host map + unmap (about 39 us) for about 35-50 % of new pagers, about 36 ms over a desktop boot (microbenchmark x count).
- Known open: live DAX pagers keep rising (976 / 1218 / 1916), cap k135u4 booted twice (CLI), parked, see RETEST.md; t22 case 6 (known limit).
- Rollback: `bash $WORK/scratch/runtime/scripts/unk135sa.sh $WORK/scratch/runtime/kbak/k135s-sa.r39J`

## Kernel promotion: k135s (2026-12-28 18:17 UTC, runtime agent) - replaced by k135sa
- xnu/out/xnu-um.kernel = k135s, sha256 ac7d4263831e11c46b4f0b3124ee8e575abf5097ec46fb31966db62a806944ec = k135p + the file-growth fix
  (683f0b6b, package scratch/slimxnu/pm/rel-k135s/): access past a file's old end works after it grew. Changed: um_sysctl.c,
  um_dax.c, umhostfs_vnops.c, umhostfs.h.
- Gate on host 31459493: CLI + full desktop PASS (Dock 69 s, 0 panics), live CLI check PASS. Log: scratch/runtime/runs/k135sgate-k135s.log.
  Settled anon+shmem 2398 MiB, k135p 2346 (+2.2 %, one boot each); 600 grow rounds give everything back.
- Known open: live DAX pagers keep rising over a desktop run (856 / 1202 / 1872, one host fd each; not from this fix), cap planned;
  t22 case 6 (known limit).
- Rollback: `bash $WORK/scratch/runtime/scripts/unk135s.sh $WORK/scratch/runtime/kbak/k135p-s.3Kol`

## Kernel promotion: k135p (2026-12-28 17:02 UTC, runtime agent) - replaced by k135s
- xnu/out/xnu-um.kernel = k135p, sha256 a448096d090fec48141b7b4f9b2731ff6e7902720b0c2eec641b69e534489fa7 = k135g + the push fix
  (scratch/slimxnu/pm/st/hp-push2.diff 0805510d): a mapping made after a write(2) no longer shows old bytes. Changed: um_sysctl.c,
  um_dax.c, umhostfs_vnops.c, umhostfs.h.
- Gate on host 31459493: CLI + full desktop PASS (Dock 69 s), live CLI check PASS. Log: scratch/runtime/runs/k135pgate-k135p.log.
- Cost: write(2) to a file with cached pages 177-221 us, was 28-33 us (retest row in scratch/coord/RETEST.md).
- Known open: t22 case 6 (known limit); access past a file's old end after it grew (fixed in k135s).
- Rollback: `bash $WORK/scratch/runtime/scripts/unk135p.sh $WORK/scratch/runtime/kbak/k135g-p.4E02`

## Kernel promotion: k135g (2026-12-28 16:26 UTC, runtime agent) - replaced by k135p
- xnu/out/xnu-um.kernel = k135g, sha256 ae59c775c329babfe5e4fc882b7eefd48733988d484bd56a4be4f675a714cfd9 = k135b + three file-write
  fixes (lost page after a refused page-out and two page-in/page-out fixes, slimxnu A + P + D). Changed: um_dax.c, um_sysctl.c,
  umhostfs_vnops.c, vm_pageout.c (patches/um/vm-upl-err-free.patch).
- Gate on host 31459493: CLI + full desktop PASS (Dock 63 s, 1286 s after it, 0 panics, GPU counters clean); CLI on edc2e9b9; live CLI check.
  Log: scratch/runtime/runs/k135ggate-k135g-dx3.log.
- Known open: a mapping made after a write(2) can show old bytes (fixed in k135p); access past a file's old end after it grew
  (fix = k135s, not booted).
- Rollback: `bash $WORK/scratch/runtime/scripts/unk135g.sh $WORK/scratch/runtime/kbak/k135b-g.003l`

## Kernel promotion: k135b (2026-12-28 09:07 UTC, runtime agent) - replaced by k135g
- xnu/out/xnu-um.kernel = k135b, sha256 a6bdd047bfa050a493e808ce68d43cf1d03bb4eb498d8aed9bfe4878cba822e4 = k134a + one panic fix
  + read-only node machdep.um.nest_around.
- Bug fixed: when the host runs out of file descriptors, fork no longer panics ("as_create failed").
- Shared-region window stays 64 pages (um_nest_around=64). 512 was tested and not taken: Safari first launch
  11.3 / 15.1 / 14.1 / 11.2 s for 64/512/512/64, about +29 MiB, although shared-region faults fell 53-56%.
- Gate: private smoke and fd-limit test PASS, live CLI boot PASS, 0 panics. First desktop boot: together
  with the P-DX1 host fix, PASS (see above).
- Also live (09:14 UTC): xnu/build/corecrypto/build-corecrypto.py 1057ac7f, which no longer rewrites unchanged files.
  Rollback: `bash $WORK/scratch/runtime/scripts/ccprom.sh --rollback $WORK/scratch/runtime/kbak/ccpy.v4Sk`
- Rollback: `bash $WORK/scratch/runtime/scripts/unk135.sh $WORK/scratch/runtime/kbak/k134a.AGKf`

## Kernel promotion: k134a (2026-12-28 07:58 UTC, runtime agent) - replaced by k135b
- xnu/out/xnu-um.kernel = k134a, sha256 f2b6df6c57db047fa54d6f9530a60bb69a3660a90932c3dd665501a178dd8731 = k131u + one panic fix
  (um_pmap.c, um_sysctl.c; diff scratch/slimxnu/pm/fa/k134a.diff be9f9019). No new switch, no check changed.
- Bug fixed: any program could panic the kernel (mlock on a PROT_NONE range, mprotect rw, touch, mprotect none, munmap):
  pmap_change_wiring panicked on a page that is no longer mapped. It now counts it: machdep.um.chwire_absent (read-only).
- Gate: 7 cases x 200 rounds as root and uid 501, 0 panics, per-task wired back to 0; wired growth right after boot also
  appears with no test running (about +9,500 pages in the first minute, then flat); joint CLI + desktop with p23b
  1284 s after the Dock, 0 panics, same wired curve as k131u; live CLI boot PASS.
- Not reached by any test: the branch for a page with no page-table slot at all (checked by reading only).
- Known bug, fixed in k135: when the host runs out of file descriptors, fork panics ("as_create failed").
- Private links: only through scratch/slimxnu/pm/klinkm.sh (live tree read-only). Older private link scripts rewrote
  files under xnu/out/x86_64/corecrypto.
- Rollback: `bash $WORK/scratch/runtime/scripts/unk134a.sh $WORK/scratch/runtime/kbak/k131u.RUB5`

## Kernel promotion: k131u (2026-12-27 21:03 UTC, runtime agent) - replaced by k134a
- xnu/out/xnu-um.kernel = k131u, sha256 532312adf18bc1976f8c5437229128ee6a7cde6c2a6e212bf47b480f469562ac = k131e + two forced-unmount
  fixes, one file (um_dax.c, diff scratch/slimxnu/pm/fa/k131u.diff e6bc48f87abe). No new switch, no check changed.
- Fixes: a file still mapped when its volume is force-unmounted: the touch now gets SIGBUS (was: page handed out unchecked), and the last
  unmap no longer releases a null vnode (was: kernel crash). Counter: machdep.um.dax_fill_novp.
- Gate: correctness set 0 bad, ABBA -3.1% CPU to the Dock (no gain claimed), CLI smoke, desktop 1313 s after the Dock, clean shutdown, 0 panics.
- Fast mode forced unmount: PASS (28 Dec). Together with host p22f: PASS (28 Dec). Forced unmount under load: PASS 6/6 (28 Dec).
- Rollback: `bash $WORK/scratch/runtime/scripts/unk131u.sh $WORK/scratch/runtime/kbak/k131e.dvIy`

## Kernel promotion: k131e (2026-12-27 10:41 UTC, runtime agent) - replaced by k131u
- xnu/out/xnu-um.kernel = k131e, sha256 a4ed934ff82bd26b52f7a4fa5283659b4879a028bd900081955fdf76d8a0f1e4 (was k130c
  01894da6). Host stays prom20 58594ad1. Relinked from a fresh tree: 42 sections, 0 different from the tested image.
- Fixes the stale read / lost write on shared mmap files under msync, fsync and truncate (hostfs driver kc5).
- Gates: csync, fsync/msync and new-page tests 0 bad; truncate 0 bad in 267,574 rounds, k130c 26 in 152,706; fast-mode
  hostfs set 0 bad (kf132, same driver); 6-boot login set: Dock 61.5 s against 64.5 s, CPU not resolved (repeats 5.01%
  apart), accepted; 12-round desktop/leak pair: no growth beyond k130c. CLI and desktop smoke on live defaults passed.
- NOT proven: heavy pageout ran with 0 bad pages on k131e AND on k130c, so that test does not show the fix matters there.
- Open, same on both kernels: host fds grow by about 200 per 12 desktop rounds (total ~47,000); being checked.
- Rollback: `bash $WORK/scratch/runtime/scripts/unk131.sh $WORK/scratch/runtime/kbak/k130c.ENkL`
- After the promotion hostops.h got one additive line, UM_BOOTEXT_STUB_GONE (undo: scratch/coord/hostops.pre-stubgone.h).
  No live host sets it yet (planned for prom21); an in-process build must not set it without its teardown check.

## Kernel promotion: k130c (2026-12-27 00:47 UTC, machine agent)
- xnu/out/xnu-um.kernel = k130c, sha256 01894da61ddee788f2a8a231bceb58b27aaed2eeade980e4547a92d7a6ba4ce3 (was k129a
  7b208019ebf0ccb5…). xnu/machine/um matches the k130c source. Built against include/um/hostops.h with the lock_park
  hunk (P-PVL H2, sha256 dd72b1db…, applied by the coordinator; backup scratch/coord/hostops.h.pre-lockpark).
- Changes from k129a (3 files):
  1. um_vm_init.c pmap_next_page_hi (inproc): the up-to-511-page piece above the last 2 MiB page (the end of
     vm_pages[]) is handed out as one ascending block. Ring smoke: about 430-490 fewer server host mappings, memory
     equal.
  2. Lost cpu_wake token fixes (b5 + machine):
     - um_lock_pv.c: a ticket-lock park inside an interrupt handler gives its cpu a token back;
     - um_intr.c um_pal_hlt: skips the halt whenever the processor is runnable after the enable.
  3. um_lock_pv.c (b5): with um_pvlock=1 and a host whose hostops has lock_park (ops->size covers it, pointer set),
     a waiter parks on its own word (lock_park) instead of cpu_idle. Without lock_park it falls back to the cpu_idle
     park. um_pvlock stays 0 by default; any launcher default is the coordinator's.
  - Never run this kernel with um_pvlock=1 on an old shape D host built with uevq_open in the slot after cpu_wake.
- Gate:
  - CLI smokes at um_pvlock=0 and 1 on pinned c2e98baf and on prom16 (no lock_park, the fallback): all EXIT 0,
    tf2 ok, no sleep loop stuck, fptest bad 0, cowtest fails 0.
  - Lane 2 throughput, k129a/k130a/k130b: no regression.
  - Leak check (leakcli 10 rounds, um_pvlock=1, XNU_UM_SYSRW=1, prom16): levels off. anon flat from r3, shmem 468-474,
    memfds 90, fds about 25900, guest wired +0.2 MiB. This also covers k129a, which was promoted without one.
  - Lane 1 desktops, ABBA k129a, k130c, k130c, k129a, pinned prom16 in all 4 boots, XNU_UM_SYSRW=1, um_pvlock=1 in
    the k130c arm: settled +0.2% / +0.3%, peak +0.3% / +2.5%, Dock 35/38 vs 36/36 s, UI timer p99 equal. All EXIT 0,
    0 panics, Safari ok, metald ok, 0 aborts. On prom16 the park is the cpu_idle fallback, so this pair is no
    lock_park verdict (that is b5's pair).
  - Check boot on the live prom17b host (8dbb26de): EXIT 0, 0 panics, launcher defaults (um_cow_priv=1, um_sysrw=1).
- Open: the tf2 stall. b5 found ticket-lock handoff to an off-CPU vCPU; um_pvlock=1 and lock_park remove it in b5's
  tests. It is fixed in practice only once um_pvlock=1 is the default and the lock_park host is live.
- Rollback: `cp scratch/xnu-machine/work/promo/k129a/xnu-um.kernel xnu/out/.k && mv xnu/out/.k xnu/out/xnu-um.kernel`
  plus the 3 files from scratch/xnu-machine/work/promo/k129a/x86_64/ (temp file + mv each, then touch them). The
  header hunk can stay: k129a ignores lock_park.
- After promotion (01:03 UTC): the post-promotion smoke on the live pair passed: EXIT 0, 0 panics, fptest bad 0,
  cowtest fails 0. The coordinator regenerated arm64/um_hostops_fields.h for lock_park (77 function pointers, sha
  4c85ef64). um_hostops_pac.c compiles for arm64e (UniXNU clang 24, -Werror) against the live hostops.h (dd72b1db),
  so the static assert holds. Negative control: the pre-lock_park fields header fails the assert.

## Debugger: gdb on a live guest (2026-12-27, coordinator; user approved the gdb install)
XNU and the host program are one ordinary Linux process, so gdb can attach to it. Image `xnu-um-dbg:latest` (local
only, never pushed: gdb 16.3, strace, perf). Attach was tested on a plain process in another container; attaching to a
running guest and loading XNU symbols is not tested yet.
- `bash scratch/coord/dbgimg/attach.sh CONTAINER PID -ex 'info threads' -ex 'thread apply all bt 12' -ex detach`
  (absolute path: $WORK/scratch/coord/dbgimg/attach.sh). PID is the pid inside the container.
- The target's binary isn't found across containers: load symbols yourself with `-ex 'file HOSTBIN'` (exact same build)
  and the kernel's symbol file at its load address.
- All guest signals pass through without stopping. The process stops while gdb is attached: never on a timed run, never
  on another agent's guest without asking, never leave it attached.
- No gdbserver, no network. Saved output can hold addresses and guest memory: 0600, not quoted, trashed when done.
- Debugging only: don't use it to change policy checks or their results.
Why something is SLOW is a job for the wait tracer (b5, scratch/b5/wt/), not for gdb.

## Launcher default change: um_pvlock=1 (2026-12-27 01:57 UTC, coordinator)
prom18 is live (x86_64 b6c6a321423b41d2; postp18 PASS 01:54). run-macos.sh is now d88443551e4bf57e. With the ring
engine it passes um_pvlock=1 when the kernel has `um_pvlock_park` (k130c+) and HOSTBIN is a binary with `op_lock_park`
(prom18+). Wrapper scripts, older pinned hosts and older kernels stay off.
- Why: ticket-lock handoff to a vCPU without a host CPU froze the guest for up to 2.9 s; with it on, no gap over 150 ms
  in 24 of 24 stress runs. Desktop pair and the 16-block in-boot timer test show no cost (default p99 11.0 -> 10.4 ms,
  UI p99 10.8 -> 11.6 ms, blocks overlap; worst wakeup not settled, noise 1.85 CPUs).
- Off: boot-arg um_pvlock=0. Never use um_pvlock=1 with um_inproc or um_shape_b: lock_park uses process-private futexes, so
  wakes would be lost across guest processes (the launcher skips it there since 02:35 UTC, run-macos.sh sha below). Never with an
  old shape D host whose lock_park slot holds uevq_open either.
- Comparisons must pin um_pvlock in every arm, like XNU_UM_SYSRW: pinned prom18 + k130c sets now get 1 by default.
- Undo: scratch/coord/run-macos.sh.pre-pvlock (cc1dc45824d9591f).
- 05:2x UTC 27 Dec: run-macos.sh ed882047b039ff11 exits 2 when um_pvlock is not 0 together with um_inproc or um_shape_b. Fast boots run that
  way before (lockcut f1 i1 i3 i4 r1 w1 x1 z2, slimxnu cm-fast-l1) don't show fast mode's waits or speed. Undo: run-macos.pre-pvlguard.sh.
- FIXED in k131e (live since 10:41 UTC 27 Dec, see that section); history of the bug on k130c: 05:2x UTC 27 Dec: BUG on the then live default (k130c, ring, um_flush_defer=0): one stale read() of a shared mmap file under memory
  pressure + truncate (lockcut p7). Reproduced by lockcut's csync test on k130c when another process loops msync on the same
  mapped file: read() stale 12/6,016; write() reported success but the older value stayed (REAL LOSS) 1/2,368 (xr1: 13/6,016
  and 3/2,304). Read cause recorded (page already "cleaning" by another writer is skipped by the push); write() cause recorded too (cs5 on
  xr2 = k130c + recorder, first pass: 90 lost of 35,968 writes with the msync looper, 0 of 32,896 without; same skipped page).
  fsync() too (lockcut fy1, k130c, msync looper): 1/1,779 calls returned success while the host file still had the older value.
  Fix under test: P-C1 (hostfs, kernel kc4; kc2 early evidence only). No promotion and no layer rebuild until csync, p7's load, the four arms and fp0
  are clean on P-C1 with k130c failing beside it.
- prom18 rollback: `bash $WORK/scratch/runtime/scripts/unprom18.sh $WORK/scratch/runtime/hb/prom18-bak.siJT`
  (back to prom17b; the launcher then leaves um_pvlock off by itself). aarch64 eac8dbe9f7a397fc, metald unchanged.
- Smoke of the um_pvlock default (scratch/coord/smoke-pvlock.sh, 3 CLI boots, all EXIT=0, 0 panics): default passes
  um_pvlock=1; explicit um_pvlock=0 is kept; pinned prom16 host gets no um_pvlock argument.
- In-process guard added 2026-12-27: run-macos.sh 98237567cd8c7073; undo scratch/coord/run-macos.pre-pvlinproc.sh.

## Lean user list: 7 IDS/telephony agents off (2026-12-27 03:06 UTC, coordinator)
lean-disabled-user.plist is now 5c68b3ce8dc03b82; run-macos.sh 6bc9eef0451b2316 (comments only). Agents and reasons are in
the launcher's LEAN text. Under LEAN=1 iMessage, FaceTime and phone features are off; LEAN=0 brings them back.
- Evidence: one lane-1 pair (rf-bwA/rf-bwB): guest CPU to the desktop 267.6 -> 246.6 s, 394 -> 362 processes, no
  crashes. Single boots per arm: claim only 10-12 CPU-s.
- Existing LEAN=1 roots get the labels at their next boot. Comparisons started on the old list must pin
  LEAN_USER_LIST=.../tools/macos-root/lean-disabled-user-20261225.plist in every arm. Log the list sha per boot.
- Undo: copy the 20261225 list over the live one (temp + mv); launcher backup scratch/coord/run-macos.pre-lean27.sh.

- 2026-12-27: run-macos.sh is now 8398b94db3dd3226. The PLATFORM_UUID=random warning no longer stops the boot silently on a GUI=1 overlay
  root without a ByHost dir (found by the hostfs/SMC agent; affected runs 20261227-022358-warmup, 20261227-023801-ring-prof-1).
  Undo: scratch/coord/run-macos.pre-nbh.sh. Rule: run launcher edits once under set -euo pipefail, incl. missing paths.
- 2026-12-27: run-macos.sh is now fa4a1aa658ac1332: a CMD run whose log has no EXIT= line now reaches the END-marker message, and an
  unwritable run root names the platform-uuid problem. Undo: reverse scratch/rootfs/is.P4m2/bw/pf.diff.

## bootslot: separate queue for small jobs (2026-12-27 03:30 UTC, coordinator)
A 4.6 GB desktop boot at the head of the one queue waited 18+ min for memory while three slots and 14 small jobs sat idle.
- Estimate (XNU_UM_JOB_MB) <= 1600 MiB: own FIFO, slots 0 and 1, and slot 2 while no big job waits (04:17 UTC); may overflow onto idle lane 1 (04:46 UTC), urgent jobs onto idle lanes 1 and 0. Bigger jobs: as before.
- XNU_UM_SOAK=1 (04:17 UTC): for untimed runs longer than 20 min (leak soaks). Own FIFO, own two slots, same memory rule. Such runs
  must not use the general slots: a 67 min pair starved the small queue. Same cores 6,7,14,15. Undo: scratch/coord/bootslot.pre-soak.sh.
- Kernel links (05:06 UTC): own FIFO and own slot (link0), automatic when the container name has klink/flink, else XNU_UM_LINK=1. Set
  XNU_UM_JOB_MB=1500. Jobs queued before that keep the old rules. Undo: scratch/coord/bootslot.pre-link.sh.
- XNU_UM_URGENT=1: own FIFO, all slots. Only with the coordinator's go (now: the lost-write/stale-read tests).
- All general queues serve in real arrival order (06:19 UTC, ticket files; flock alone let newer jobs overtake a 35 min waiter).
  Jobs queued before that keep the old rules. Leave waiting jobs alone: a restart loses the place. Undo: scratch/coord/bootslot.pre-fifo.sh.
- Set XNU_UM_JOB_MB to what the job really needs (kernel links peak near 400 MiB: 1500 is plenty). Never understate it.
- Analysis scripts count too: two python analyses held 3.7 GB at 03:25. One at a time per agent, pinned to 6,7,14,15, stream the
  data instead of loading it, and go through bootslot when one needs more than 1 GB.
- Undo: scratch/coord/bootslot.pre-small.sh (temp + mv).

## Launcher default change: um_flush_defer=0, stopgap for a data-loss gap (2026-12-27 03:34 UTC, coordinator)
**Update 05:02 UTC: permanent default in ring** (now for every kernel with the switch, settle kernels too: pin it explicitly in tests).
Shipping setup, k130c + prom18: 0 lost nothing (k4: reused page 0/40,000, msync 0/16,728), 1 did (k5: 5/12,000, 284/7,371); in slimxnu's
cm-ring-l1 neither hybrid nor settle was measurably faster. In-process: 0 as well, verdict open. Undo: scratch/coord/run-macos.pre-fdperm.sh.
run-macos.sh 581e9ffef2295d34 passes um_flush_defer=0 (ring and in-process) to every kernel that has the switch but not um_pg_settle.
- Gap: with um_flush_defer=1 the kernel drops a mapping's record under the pmap lock and sends the host unmap after the
  lock. A page-wide operation in between finds nothing to wait for; a late write through the old mapping is lost, or lands
  in a page that already has a new owner. Shown on gs1 (live kernel + test switches) at default timing: 2 of 1,389 rounds
  (reused page). With um_flush_defer=0: 0 of 3,736. k130c itself and in-process mode: not run yet, same code.
- Cost not measured yet (more waiting on the pmap lock). Real fix: scratch/slimxnu/pm/st/ (um_pg_settle), then this goes away.
- Pin um_flush_defer in every arm of every comparison and log it. um_flush_defer=1 is for tests on scratch roots only.
- Undo: scratch/coord/run-macos.pre-flushdefer.sh (temp + mv).
- 2026-12-27 ~04:0x UTC, proof on the unchanged live kernel k130c (ring, 3 vCPUs, no added delay, back-to-back boots k2/k3):
  um_flush_defer=1 lost msync writes in 113 of 6,895 rounds and wrote into a reused page in 8 of 12,000; um_flush_defer=0:
  0 of 6,486 and 0 of 12,000. Not covered yet: in-process, fork, pageout, truncate during msync. Launcher smoke test passed
  (scratch/coord/smoke-fd.sh). Files written by guests on the old default through shared mappings may have lost writes.
- 2026-12-27: run-macos.sh is now a5534d6090f47be3: layer .base files are matched on line 1 only (line 2 = boot-args the layer was built
  with, from mkroot.sh). Undo: scratch/coord/run-macos.pre-base2.sh, only together with rootfs's mkba.diff.
