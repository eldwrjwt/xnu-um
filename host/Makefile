# xnu-um host runtime. SPDX-License-Identifier: BSD-2-Clause-Patent
#
#   make                      native x86_64 build (primary), with the fast-mode host fast/xnu-um
#                                                                  -> build/x86_64/{xnu-um,xnu-um-net,fast/xnu-um,umld-inspect,umld-kextlink,test-loader,test-kmem-lazy,test-helper,test-helper-probe,test-boot-ext,test-kext-vt,test-slideshare,test-opsize}
#   make UM_TESTS=1           test build: with the code behind XNU_UM_TESTS, never for use (give it its own B=)
#   make ARCH=aarch64         cross build, static (secondary)      -> build/aarch64/...
#   make test                 loader unit tests (+ under qemu-aarch64 for ARCH=aarch64), kmem lazy and helper
#                             sandbox tests (native; XNU_UM_TEST_REQUIRE_NS=1 also requires user+net namespaces)
#
# Other host modules plug in with a `module.mk` in their directory (host/user/skas/module.mk,
# host/dev/<name>/module.mk) that appends to MODULE_SRCS (paths relative to host/),
# MODULE_CFLAGS and MODULE_LDLIBS. See README.md.

HOST_ARCH := $(shell uname -m)
ARCH ?= $(HOST_ARCH)
ifeq ($(ARCH),arm64)
override ARCH := aarch64
endif

ifeq ($(ARCH),aarch64)
ifneq ($(HOST_ARCH),aarch64)
CC := aarch64-linux-gnu-gcc
RUN := qemu-aarch64 -cpu max
endif
STATIC := -static
ADIR := arm64
else
CC ?= gcc
STATIC :=
RUN :=
ADIR := x86_64
# (core/hostthread.c): dynamic build, so interpose the thread/signal-mask calls of in-process libraries
INTERPOSE_CFLAGS := -DUM_INTERPOSE_THREADS
INTERPOSE_LDFLAGS := -Wl,--dynamic-list=core/interpose.list
HOSTTHREAD_TEST = $(B)/test-hostthread
endif

B := build/$(ARCH)
CFLAGS_COMMON := -std=c11 -O2 -g -Wall -Wextra -Werror -fno-strict-aliasing -I../include -I. -Icore -Icpu -Iloader -Iuser/fast -Iuser/skas -Iuser/skas/x86_64 \
                 -Iuser/sysrw -Iarch -Idev/hostfs -Itools/slidegen \
                 -fno-omit-frame-pointer
# some distributions' gcc turns _FORTIFY_SOURCE on by itself (Ubuntu): the same code and warnings everywhere
CFLAGS_COMMON += -U_FORTIFY_SOURCE
ifeq ($(ARCH),aarch64)
# host code must not hold PAC-signed return addresses across the PAC-off prctl in main()
CFLAGS_COMMON += -mbranch-protection=none
endif

ifeq ($(UM_TESTS),1)
CFLAGS_COMMON += -DXNU_UM_TESTS=1
endif

MODULE_SRCS :=
MODULE_CFLAGS :=
MODULE_LDLIBS :=
-include user/skas/module.mk dev/display/module.mk dev/hostfs/module.mk dev/net/module.mk dev/smc/module.mk \
  dev/pci/module.mk

LOADER_SRCS := loader/fixups.c loader/macho_parse.c loader/apply.c loader/load.c loader/pac.c loader/plist.c loader/kext.c loader/kc.c loader/memacct.c loader/imgcache.c
RUNTIME_SRCS := core/runtime.c core/abort.c cpu/cpu.c cpu/where.c mem/mem.c mem/swapstate.c mem/memroom.c mem/dax.c core/dev.c core/stubs.c core/errno.c \
                core/crash.c cpu/hstack.c core/helper.c core/bootext.c mem/slideshare.c core/opsize.c mem/memlog.c core/hostthread.c core/exitrep.c arch/$(ADIR)/arch.c arch/$(ADIR)/irq.S \
                arch/$(ADIR)/hstack.S
# Fast mode (inproc's in-process mode). The in-process sources, per architecture: IP_SRCS. Only `make fast` can run
# it: UM_FAST makes um_ip_on a variable (user/fast/inproc.h) and adds user/fast/ipsync.c (shared locks and malloc). The
# normal xnu-um has um_ip_on as the constant 0, so the compiler drops every fast-mode branch; it still links the
# fast-mode sources for the skas in-process backend's entry points, which nothing reaches (um_ip_self stays NULL).
# The normal arm64 build has no process layer and links none of them.
# `make fast` builds the fast-mode host (static-pie, own entry point) into $(B)/fast/xnu-um, where the launcher's FAST=1
# looks for it. Plain `make` does it too on x86_64.
IP_SRCS := user/fast/inproc.c user/fast/ipload.c arch/$(ADIR)/ipentry.S arch/$(ADIR)/inproc_arch.c
ifneq ($(UM_FAST),)
IP_SRCS += user/fast/ipsync.c
CFLAGS_COMMON += -DUM_FAST=1
endif
ifneq ($(filter x86_64,$(ARCH))$(UM_FAST),)
RUNTIME_SRCS += $(IP_SRCS)
endif
# arm64: the current-thread slot must be the first thread-local object, so its file is first on the link line
ifeq ($(ARCH),aarch64)
TLS_FIRST := arch/arm64/a64tls.c
CFLAGS_COMMON += -I../xnu/machine/um/arm64/trap -Iuser/skas/arm64
endif
XNU_UM_SRCS := $(TLS_FIRST) main.c $(RUNTIME_SRCS) $(LOADER_SRCS) $(MODULE_SRCS)

obj = $(patsubst %,$(B)/obj/%.o,$(1))

all: $(B)/xnu-um $(B)/xnu-um-net $(B)/umld-inspect $(B)/umld-kextlink $(B)/test-loader $(B)/test-kmem-lazy $(B)/test-helper \
     $(B)/test-helper-probe $(B)/test-boot-ext $(B)/test-kext-vt $(B)/test-slideshare $(B)/test-opsize $(B)/test-hostfit $(B)/test-native \
     $(B)/test-memlog $(B)/test-irq $(B)/test-slots $(B)/test-abort $(B)/test-exitrep $(B)/test-swapstate $(B)/test-memroom $(B)/test-where $(B)/test-falloc $(B)/test-pkey $(B)/test-ipdrop $(B)/test-iphf $(B)/test-iphfc $(B)/test-iphfa $(B)/test-iplate $(B)/test-ippages $(B)/test-linuxmem $(HOSTTHREAD_TEST) $(B)/um-slidegen $(B)/test-slidegen $(B)/test-dax $(B)/test-vfudma
ifeq ($(ARCH),x86_64)
all: fast $(B)/test-xstate
test: $(B)/test-xstate
endif

$(B)/obj/%.c.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_COMMON) $(MODULE_CFLAGS) $(INTERPOSE_CFLAGS) -MMD -MP -c $< -o $@

# -MMD: .S files #include headers (stub.S: stub_layout.h); without the .d file a header-only change would keep the old stub
$(B)/obj/%.S.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_COMMON) -MMD -MP -MF $(@:.o=.d) -c $< -o $@

$(B)/xnu-um: $(call obj,$(XNU_UM_SRCS))
	$(CC) $(STATIC) $(INTERPOSE_LDFLAGS) -o $@.tmp $^ -lpthread $(MODULE_LDLIBS) && mv -f $@.tmp $@

# the NAT helper of net0 (dev/net/natmain.c), for both host modes: always a dynamic program (it loads libslirp), and
# it exports only its connect/send guard (dev/net/natguard.list), so that libslirp's calls bind to it
$(B)/xnu-um-net: $(call obj,$(NET_HELPER_SRCS)) dev/net/natguard.list
	$(CC) -Wl,--dynamic-list=dev/net/natguard.list -o $@.tmp $(filter %.o,$^) -ldl && mv -f $@.tmp $@

$(B)/umld-inspect: $(call obj,tools/umld_inspect.c $(LOADER_SRCS))
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@
$(B)/umld-kextlink: $(call obj,tools/umld_kextlink.c $(LOADER_SRCS))
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

$(B)/test-loader: $(call obj,tests/test_loader.c $(LOADER_SRCS))
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# kext vtable slot binding: the test includes loader/kext.c (its static vtable code), so it links the rest
$(B)/test-kext-vt: $(call obj,tests/test_kext_vt.c $(filter-out loader/kext.c,$(LOADER_SRCS)))
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# lazy kernel mappings: the real mem/mem.c on a small guest RAM memfd (userfaultfd; native runs only)
$(B)/test-kmem-lazy: $(call obj,tests/test_kmem_lazy.c mem/mem.c mem/swapstate.c mem/dax.c core/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# shared slid pages, strict variant: slideshare.c read-only lookups over the real mem.c/dax.c windows
$(B)/test-slideshare: $(call obj,tests/test_slideshare.c mem/slideshare.c mem/mem.c mem/swapstate.c mem/dax.c core/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# DAX window indexes: the real dax.c (inode hash, slot table, first-fit hint) against a model, plus 4 threads
$(B)/test-dax: $(call obj,tests/test_dax.c mem/mem.c mem/swapstate.c mem/dax.c core/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# host-reserved RAM fit: the real mem.c (host allocations from the top, um_phys_host_fit)
$(B)/test-hostfit: $(call obj,tests/test_hostfit.c mem/mem.c mem/swapstate.c mem/dax.c core/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# guest RAM for a vfio-user device (the slot's guestram=1): the slot's real host half, standalone transport, against
# a fake device (the test program again)
$(B)/test-vfudma: $(call obj,tests/test_vfudma.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# native window: the real mem.c (nat_alloc/free/discard/mincore, a forked child maps the memfd as a stub)
$(B)/test-native: $(call obj,tests/test_native.c mem/mem.c mem/swapstate.c mem/dax.c core/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# per-memfd memory logger: the real memlog.c over the real mem.c windows
$(B)/test-memlog: $(call obj,tests/test_memlog.c mem/memlog.c mem/mem.c mem/swapstate.c mem/dax.c core/errno.c core/helper.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# guest aborts: the real abort.c, several vCPUs aborting at once through one shared panic buffer
$(B)/test-abort: $(call obj,tests/test_abort.c core/abort.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# exit reports (pure): once each, in order, a full table refuses
$(B)/test-exitrep: $(call obj,tests/test_exitrep.c core/exitrep.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# nat_swap_state rules (pure): fixture text for every outcome, plus truncated and empty files
$(B)/test-swapstate: $(call obj,tests/test_swapstate.c mem/swapstate.c)
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# which pages a process has (user/fast/ippages.h)
$(B)/test-ippages: $(call obj,tests/test_ippages.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# mappings given back at Linux's limit (user/fast/ipdrop.h)
$(B)/test-ipdrop: $(call obj,tests/test_ipdrop.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# a long wait for another process's helper (user/fast/iplate.h)
$(B)/test-iplate: $(call obj,tests/test_iplate.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# the vector state of a traced thread, also with AMX (user/skas/x86_64/xstate.h)
$(B)/test-xstate: $(call obj,tests/test_xstate.c)
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# the heap file made by 2 MiB chunk (user/fast/iphfc.h)
$(B)/test-iphfc: $(call obj,tests/test_iphfc.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# page tables of the heap file filled ahead (user/fast/iphfa.h)
$(B)/test-iphfa: $(call obj,tests/test_iphfa.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# built here, run by tools/ci/unit.sh in a cgroup of its own: it needs a memory limit and swap
all: $(B)/test-swapseek
$(B)/test-swapseek: $(call obj,tests/test_swapseek.c mem/mem.c mem/swapstate.c mem/dax.c core/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# what um_fs and um_cfile ask of Linux under memory pressure, on the Linux at hand
$(B)/test-linuxmem: $(call obj,tests/test_linuxmem.c)
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# the heap file's ranges mapped again while one is in use (user/fast/iphf.h)
$(B)/test-iphf: $(call obj,tests/test_iphf.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# a signal while a protection key is closed (arch/x86_64/inproc_pkey.h)
$(B)/test-pkey: $(call obj,tests/test_pkey.c)
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# fallocate while signals arrive (core/um_falloc.h, a header)
$(B)/test-falloc: $(call obj,tests/test_falloc.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

$(B)/test-memroom: $(call obj,tests/test_memroom.c mem/memroom.c)
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# what the threads with a slot do, for the record of long waits
$(B)/test-where: $(call obj,tests/test_where.c cpu/where.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# IRQ kicks: the real cpu.c (stubs for the rest), a flooded vCPU must not nest kicks; no lost wakeup
$(B)/test-slots: $(call obj,tests/test_slots.c cpu/cpu.c cpu/where.c core/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@
$(B)/test-irq: $(call obj,tests/test_irq.c cpu/cpu.c cpu/where.c core/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# every host thread can report a crash: the interposers, linked like xnu-um (dynamic builds only)
$(B)/test-hostthread: $(call obj,tests/test_hostthread.c core/hostthread.c)
	$(CC) $(INTERPOSE_LDFLAGS) -o $@.tmp $^ -lpthread -ldl && mv -f $@.tmp $@

# hostops table size rules (appended ops optional both ways): pure
$(B)/test-opsize: $(call obj,tests/test_opsize.c core/opsize.c)
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# helper spawn (core/helper.c) and the helper-side sandbox (core/sandbox.c, linked into helper programs
# (test-helper-probe), never into xnu-um); the probe must sit next to test-helper
$(B)/test-helper: $(call obj,tests/test_helper.c core/helper.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@
$(B)/test-helper-probe: $(call obj,tests/helper_probe.c core/sandbox.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# boot_ext builder (pure)
$(B)/test-boot-ext: $(call obj,tests/test_boot_ext.c core/bootext.c)
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# strict: host-side slid shared-region runs from the dyld cache files (pure parser and slider, a
# separate host tool; nothing of it links into xnu-um)
SLIDEGEN_SRCS := tools/slidegen/slidegen.c tools/slidegen/sha256.c
$(B)/um-slidegen: $(call obj,tools/slidegen/um_slidegen.c $(SLIDEGEN_SRCS))
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@
$(B)/test-slidegen: $(call obj,tests/test_slidegen.c $(SLIDEGEN_SRCS))
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

XNU_UM_TEST_REQUIRE_NS ?= 0
test: $(B)/test-loader $(B)/test-kmem-lazy $(B)/test-helper $(B)/test-helper-probe $(B)/test-boot-ext $(B)/test-kext-vt $(B)/test-slideshare $(B)/test-opsize $(B)/test-slots $(B)/test-hostfit $(B)/test-native $(B)/test-memlog $(B)/test-irq $(B)/test-abort $(B)/test-exitrep $(B)/test-swapstate $(B)/test-memroom $(B)/test-where $(B)/test-falloc $(B)/test-pkey $(B)/test-ipdrop $(B)/test-iphf $(B)/test-iphfc $(B)/test-iphfa $(B)/test-iplate $(B)/test-ippages $(B)/test-linuxmem $(HOSTTHREAD_TEST) $(B)/test-slidegen $(B)/test-dax $(B)/test-vfudma
	$(RUN) $(abspath $(B))/test-loader
	$(RUN) $(abspath $(B))/test-slidegen
	$(RUN) $(abspath $(B))/test-abort
	$(RUN) $(abspath $(B))/test-exitrep
	$(RUN) $(abspath $(B))/test-swapstate
	$(RUN) $(abspath $(B))/test-memroom
	$(RUN) $(abspath $(B))/test-where
	$(RUN) $(abspath $(B))/test-falloc
	$(RUN) $(abspath $(B))/test-pkey
	$(RUN) $(abspath $(B))/test-opsize
	$(RUN) $(abspath $(B))/test-kext-vt
	$(RUN) $(abspath $(B))/test-irq
	$(RUN) $(abspath $(B))/test-slots
	$(RUN) $(abspath $(B))/test-boot-ext
ifeq ($(ARCH),$(HOST_ARCH))
	$(abspath $(B))/test-kmem-lazy
	$(abspath $(B))/test-slideshare
	$(abspath $(B))/test-dax
	$(abspath $(B))/test-vfudma
	$(abspath $(B))/test-ipdrop
	$(if $(filter x86_64,$(ARCH)),$(abspath $(B))/test-xstate)
	$(abspath $(B))/test-iplate
	$(abspath $(B))/test-iphf
	$(abspath $(B))/test-iphfc
	$(abspath $(B))/test-iphfa
	$(abspath $(B))/test-ippages
	$(abspath $(B))/test-linuxmem $(abspath $(B))
	$(abspath $(B))/test-hostfit
	$(abspath $(B))/test-native
	$(abspath $(B))/test-memlog
	$(if $(HOSTTHREAD_TEST),$(abspath $(HOSTTHREAD_TEST)))
	XNU_UM_TEST_REQUIRE_NS=$(XNU_UM_TEST_REQUIRE_NS) $(abspath $(B))/test-helper
else
	@echo "test-kmem-lazy, test-helper: built, not run under emulation (userfaultfd, seccomp)"
endif

clean:
	rm -rf build

-include $(shell find $(B) -name '*.d' 2>/dev/null)
.PHONY: all test clean

$(B)/obj/user/fast/ipsync.c.o: CFLAGS_COMMON += -fno-builtin

# fast mode: inproc's module set (hostfs, smc, skas, display, net), objects in their own
# directory (-fPIC, ipsync.h forced in)
# This host program loads no shared library at run time: one would be mapped in the main process only, not in the guest
# processes that use the same memory. The viewer's ZRLE encoding needs zlib: the compiler's static libz.a is linked in
# when there is one, without it ZRLE is off. net0's NAT runs in the helper $(B)/xnu-um-net, which fast/ names by a
# symlink (the helper is found next to the host program).
FAST_ZLIB := $(filter /%,$(shell $(CC) -print-file-name=libz.a))
FAST_ZDEF := $(if $(FAST_ZLIB),-DUM_ZLIB)
# what the fast-mode objects (and zlib) call outside themselves
FAST_NM = find $(B)/fast/obj $(FAST_ZLIB) -name '*.[oa]' -exec nm -u {} +
ifeq ($(ARCH),aarch64)
FAST_SKAS := $(addprefix user/skas/arm64/,skas_arm64.c a64inproc.c a64text.c a64entry.S)
else
FAST_SKAS := user/skas/x86_64/skas_x86_64.c user/skas/x86_64/stub.S user/skas/skas_module.c
endif
FAST_MODULES := dev/pci/pcislot_module.c dev/pci/pcislot_host.c dev/hostfs/hostfs.c dev/hostfs/hostfs_util.c dev/hostfs/hostfs_module.c dev/smc/smc.c \
	dev/smc/smc_module.c $(FAST_SKAS) \
	dev/display/display.c \
	dev/display/input.c dev/display/png.c dev/display/edid.c dev/display/inscript.c \
	dev/display/sdl.c dev/display/share.c dev/display/vnc.c dev/display/uhp.c \
	dev/display/display_module.c \
	dev/net/umnet.c dev/net/netpol.c dev/net/net_module.c
fast: $(B)/xnu-um-net
	$(MAKE) B=$(B)/fast UM_FAST=1 "MODULE_SRCS=$(FAST_MODULES)" "MODULE_LDLIBS=$(FAST_ZLIB) -pthread" \
	  MODULE_CFLAGS='-fPIC -include user/fast/ipsync.h $(FAST_ZDEF)' INTERPOSE_CFLAGS= \
	  INTERPOSE_LDFLAGS='-Wl,-e,um_ip_start,-z,norelro,-z,noexecstack' STATIC=-static-pie HOSTTHREAD_TEST= \
	  $(B)/fast/xnu-um $(FAST_EXTRA)
	ln -sfn ../xnu-um-net $(B)/fast/.xnu-um-net.new && mv -Tf $(B)/fast/.xnu-um-net.new $(B)/fast/xnu-um-net
	@# guest processes share these locks: no fast-mode object may call the C library's own (process-private) ones
	@if $(FAST_NM) | grep -E ' U (pthread_(cond|mutex|rwlock|once)|sem_)'; then \
	  echo "fast: the objects above call the C library's locks, not user/fast/ipsync.c's" >&2; exit 1; fi
	@echo "fast: lock check ok (nm -u: no pthread_cond/mutex/rwlock/once or sem_ calls)"
	@# the calls that load libraries, also the ones the C library does inside (character sets, users, host names)
	@if $(FAST_NM) | grep -E ' U (dlopen|dlmopen|iconv_open|getaddrinfo|gethostby|getpw|getgr|initgroups)'; then \
	  echo "fast: the calls above load shared libraries" >&2; exit 1; fi
	@echo "fast: no shared libraries ok; ZRLE $(if $(FAST_ZLIB),with $(FAST_ZLIB),off (no static libz.a))"
.PHONY: fast

# arm64 tests of the guest-process engine: make a64-tests, then run $(B)/fast/a64-* (see each file's head).
# space, text: each takes the place of main.c in the fast-mode host, because the engine needs that program's entry
# point. ret, inproc: ordinary programs with the real arch.c.
ifeq ($(ARCH),aarch64)
A64_TESTS := space text ret inproc
a64-tests:
	$(MAKE) fast FAST_EXTRA="$(A64_TESTS:%=$(B)/fast/a64-%)"
.PHONY: a64-tests
A64_HOST := $(filter-out main.c $(TLS_FIRST),$(XNU_UM_SRCS))
$(B)/a64-space $(B)/a64-text: $(B)/a64-%: $(call obj,$(TLS_FIRST) tests/arm64/%.c $(A64_HOST))
	$(CC) $(STATIC) $(INTERPOSE_LDFLAGS) -o $@.tmp $^ -lpthread $(MODULE_LDLIBS) && mv -f $@.tmp $@
$(B)/a64-ret: $(TLS_FIRST) tests/arm64/ret.c arch/arm64/arch.c arch/arm64/irq.S tests/arm64/ret_regs.S
	$(CC) $(CFLAGS_COMMON) -static -o $@.tmp $^ -lpthread && mv -f $@.tmp $@
$(B)/a64-inproc: $(TLS_FIRST) tests/arm64/inproc.c \
  $(filter-out %/skas_arm64.c,$(FAST_SKAS)) arch/arm64/arch.c core/errno.c
	$(CC) $(CFLAGS_COMMON) -static -o $@.tmp $^ -lpthread && mv -f $@.tmp $@
endif
