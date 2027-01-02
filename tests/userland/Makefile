# xnu-um tests/userland: Darwin x86_64 conformance suite. SPDX-License-Identifier: BSD-2-Clause-Patent
# Run inside the xnu-um-dev image (or anywhere clang-19 and cctools ld are installed):
#   make          build/launchd and build/hello: static x86_64 MH_EXECUTE, LC_UNIXTHREAD, no dylibs;
#                 build/dyld (our own MH_DYLINKER), build/libumtest.dylib, build/dyntest (PIE, LC_MAIN,
#                 LC_LOAD_DYLINKER /usr/lib/dyld, one LC_LOAD_DYLIB), build/mkcache (host tool: synthetic
#                 shared cache for vm.shared_region)
#                 build/swap: a launchd of its own that fills and compares swap (tools/ci/kernel/boots.sh OUT swap)
#   make check    otool -l / -L checks and the xnu-um loader's own Mach-O parser (umld-inspect)
#   ./build.sh    build + populate the hostfs root tests/userland/root/
#   then: host/build/x86_64/xnu-um --kernel xnu/out/xnu-um.kernel --hostfs root=tests/userland/root ...
TC := /opt/unixnu-linux
LD := $(TC)/CommandLineTools/usr/bin/ld
OTOOL := $(TC)/CommandLineTools/usr/bin/otool
INSPECT ?= ../../host/build/x86_64/umld-inspect
CC := clang-19 -target x86_64-apple-macos26.0
CFLAGS := -O2 -g -ffreestanding -fno-builtin -nostdlib -static -fno-stack-protector -fno-stack-check -fno-pic \
          -mno-red-zone -fno-asynchronous-unwind-tables -Wall -Wextra -Werror -I.
B := build
LIBOBJS := $(B)/lib/start.o $(B)/lib/sys.o
PROGS := $(B)/launchd $(B)/hello $(B)/swap
DYN := $(B)/dyld $(B)/libumtest.dylib $(B)/dyntest
# Position-independent variants: the kernel slides the dylinker (load_dylinker: "slide it by the independent
# DYLD ASLR offset regardless of the PIE-ness") and the PIE main executable; nothing rebases the dylinker,
# so it must contain no absolute pointers (hidden visibility keeps every reference RIP-relative).
PICFLAGS := $(filter-out -fno-pic -static,$(CFLAGS)) -fPIC
HIDDEN := -fvisibility=hidden
PICLIB := $(B)/pic/start.o $(B)/pic/sys.o
LDARCH := -arch x86_64 -platform_version macos 26.0 26.0
HOSTCC ?= clang-19
# ld64 refuses dylibs/dynamic executables without libSystem; ld64.lld does not, so the dynamic test set
# links only against our own libumtest.dylib.
LLD := ld64.lld-19
OBJDUMP := llvm-objdump-19
LLDARCH := -arch x86_64 -platform_version macos 26.0 26.0 -fixup_chains

all: $(PROGS) $(DYN) $(B)/mkcache

$(B)/lib/%.o: lib/%.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@
$(B)/lib/%.o: lib/%.c lib/sys.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/%.o: %.c lib/sys.h
	@mkdir -p $(B)
	$(CC) $(CFLAGS) -c $< -o $@

# -static: MH_EXECUTE without MH_DYLDLINK and with LC_UNIXTHREAD (XNU mach_loader: "x86_64 static
# binaries allowed"; LC_MAIN would need dyld). Default __PAGEZERO satisfies the hard-pagezero check.
$(B)/launchd: $(B)/init.o $(LIBOBJS)
	$(LD) -arch x86_64 -platform_version macos 26.0 26.0 -static -e _start -o $@ $^ 2>&1 | grep -v 'directory not found' || true
	@test -f $@
$(B)/hello $(B)/swap: $(B)/%: $(B)/%.o $(LIBOBJS)
	$(LD) -arch x86_64 -platform_version macos 26.0 26.0 -static -e _start -o $@ $^ 2>&1 | grep -v 'directory not found' || true
	@test -f $@

$(B)/pic/start.o: lib/start.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@
$(B)/pic/sys.o: lib/sys.c lib/sys.h
	@mkdir -p $(dir $@)
	$(CC) $(PICFLAGS) $(HIDDEN) -c $< -o $@
$(B)/pic/dyld.o: dyld/dyld.c lib/sys.h
	@mkdir -p $(dir $@)
	$(CC) $(PICFLAGS) $(HIDDEN) -c $< -o $@
$(B)/pic/dyld_start.o: dyld/dyld_start.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@
$(B)/pic/libumtest.o: dyld/libumtest.c
	@mkdir -p $(dir $@)
	$(CC) $(PICFLAGS) -c $< -o $@
$(B)/pic/dyntest.o: dyld/dyntest.c lib/sys.h
	@mkdir -p $(dir $@)
	$(CC) $(PICFLAGS) -c $< -o $@

# MH_DYLINKER with LC_UNIXTHREAD (mach_loader requires LC_UNIXTHREAD at depth 2), no fixups of its own
# (ld64 -dylinker; with -static ld64 silently produces MH_EXECUTE instead).
$(B)/dyld: $(B)/pic/dyld_start.o $(B)/pic/dyld.o $(PICLIB)
	$(LD) $(LDARCH) -dylinker -dylinker_install_name /usr/lib/dyld -e __dyld_start -o $@ $^ 2>&1 | grep -v 'directory not found' || true
	@test -f $@
$(B)/libumtest.dylib: $(B)/pic/libumtest.o
	$(LLD) $(LLDARCH) -dylib -install_name /usr/lib/libumtest.dylib -o $@ $^
$(B)/dyntest: $(B)/pic/dyntest.o $(PICLIB) $(B)/libumtest.dylib
	$(LLD) $(LLDARCH) -execute -pie -e _main -dylinker_install_name /usr/lib/dyld -o $@ $(B)/pic/dyntest.o $(PICLIB) $(B)/libumtest.dylib
$(B)/mkcache: tools/mkcache.c
	@mkdir -p $(B)
	$(HOSTCC) -O2 -Wall -Wextra -Werror -o $@ $<

check: $(PROGS) $(DYN)
	@for p in $(PROGS); do \
	  echo "== $$p"; \
	  $(OTOOL) -hl $$p > $(B)/otool.txt || exit 1; \
	  $(OTOOL) -hv $$p | grep -q MH_MAGIC_64 || { echo "not MH_MAGIC_64"; exit 1; }; \
	  $(OTOOL) -hv $$p | grep -q EXECUTE || { echo "not MH_EXECUTE"; exit 1; }; \
	  ! $(OTOOL) -hv $$p | grep -q DYLDLINK || { echo "unexpected MH_DYLDLINK"; exit 1; }; \
	  grep -q 'cmd LC_UNIXTHREAD' $(B)/otool.txt || { echo "no LC_UNIXTHREAD"; exit 1; }; \
	  ! grep -q 'cmd LC_LOAD_DYLINKER\|cmd LC_LOAD_DYLIB\|cmd LC_MAIN' $(B)/otool.txt || { echo "dyld/dylib/LC_MAIN present"; exit 1; }; \
	  grep -A3 'segname __PAGEZERO' $(B)/otool.txt | grep -q 'vmaddr 0x0000000000000000' || { echo "no __PAGEZERO at 0"; exit 1; }; \
	  grep -E 'cmd LC_|segname' $(B)/otool.txt | tr -s ' ' | paste -sd' ' | cut -c1-200; \
	  if [ -x $(INSPECT) ]; then $(INSPECT) $$p > $(B)/inspect.txt 2>&1 || { cat $(B)/inspect.txt; exit 1; }; head -3 $(B)/inspect.txt; fi; \
	done
	@echo "== dynamic set"; \
	$(OTOOL) -hl $(B)/dyld > $(B)/otool.txt; \
	$(OTOOL) -hv $(B)/dyld | grep -q DYLINKER || { echo "dyld: not MH_DYLINKER"; exit 1; }; \
	grep -q 'cmd LC_UNIXTHREAD' $(B)/otool.txt || { echo "dyld: no LC_UNIXTHREAD"; exit 1; }; \
	! grep -q 'cmd LC_LOAD_DYLIB\|cmd LC_DYLD_INFO' $(B)/otool.txt || { echo "dyld: has dylibs / opcode fixups"; exit 1; }; \
	! $(OBJDUMP) --macho --dyld-info $(B)/dyld | grep -q 'rebase\|bind' || { echo "dyld: has chained fixups (it cannot rebase itself)"; exit 1; }; \
	$(OBJDUMP) --macho --dyld-info $(B)/dyntest | tail -n +4; \
	$(OTOOL) -hv $(B)/libumtest.dylib | grep -q DYLIB || { echo "libumtest: not MH_DYLIB"; exit 1; }; \
	$(OTOOL) -hl $(B)/dyntest > $(B)/otool.txt; \
	$(OTOOL) -hv $(B)/dyntest | grep -q 'EXECUTE.*PIE\|PIE' || { echo "dyntest: not PIE"; exit 1; }; \
	grep -A2 'cmd LC_LOAD_DYLINKER' $(B)/otool.txt | grep -q '/usr/lib/dyld' || { echo "dyntest: no LC_LOAD_DYLINKER /usr/lib/dyld"; exit 1; }; \
	grep -q 'cmd LC_MAIN' $(B)/otool.txt || { echo "dyntest: no LC_MAIN"; exit 1; }; \
	test "$$(grep -c 'cmd LC_LOAD_DYLIB' $(B)/otool.txt)" = 1 || { echo "dyntest: want exactly one LC_LOAD_DYLIB"; exit 1; }; \
	$(OTOOL) -L $(B)/dyntest | tail -n +2; \
	grep -q 'cmd LC_DYLD_CHAINED_FIXUPS' $(B)/otool.txt || { echo "dyntest: no LC_DYLD_CHAINED_FIXUPS (dylinker only handles chained fixups)"; exit 1; }
	@echo "userland check: OK"

clean:
	rm -rf $(B) root
.PHONY: all check clean
