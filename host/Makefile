# xnu-um host runtime. SPDX-License-Identifier: BSD-2-Clause-Patent
#
#   make                      native x86_64 build (primary)       -> build/x86_64/{xnu-um,umld-inspect,umld-kextlink,test-loader,test-kmem-lazy,test-helper,test-helper-probe,test-boot-ext,test-kext-vt,test-slideshare,test-opsize}
#   make ARCH=aarch64         cross build, static (secondary)      -> build/aarch64/...
#   make test                 loader unit tests (+ under qemu-aarch64 for ARCH=aarch64), kmem lazy and helper
#                             sandbox tests (native; XNU_UM_TEST_REQUIRE_NS=1 also requires user+net namespaces)
#
# Other host modules plug in with a `module.mk` in their directory (host/skas/module.mk,
# host/backends/<name>/module.mk) that appends to MODULE_SRCS (paths relative to host/),
# MODULE_CFLAGS and MODULE_LDLIBS. See README.md.

HOST_ARCH := $(shell uname -m)
ARCH ?= $(HOST_ARCH)
ifeq ($(ARCH),arm64)
override ARCH := aarch64
endif

ifeq ($(ARCH),aarch64)
ifneq ($(HOST_ARCH),aarch64)
CC := aarch64-linux-gnu-gcc
endif
STATIC := -static
RUN := qemu-aarch64 -cpu max
ADIR := arm64
else
CC ?= gcc
STATIC :=
RUN :=
ADIR := x86_64
# P-CR1 (runtime/hostthread.c): dynamic build, so interpose the thread/signal-mask calls of in-process libraries
INTERPOSE_CFLAGS := -DUM_INTERPOSE_THREADS
INTERPOSE_LDFLAGS := -Wl,--dynamic-list=runtime/interpose.list
HOSTTHREAD_TEST = $(B)/test-hostthread
endif

B := build/$(ARCH)
CFLAGS_COMMON := -std=c11 -O2 -g -Wall -Wextra -Werror -fno-strict-aliasing -I../include -I. -Iruntime -Iloader \
                 -fno-omit-frame-pointer
ifeq ($(ARCH),aarch64)
# host code must not hold PAC-signed return addresses across the PAC-off prctl in main()
CFLAGS_COMMON += -mbranch-protection=none
endif

MODULE_SRCS :=
MODULE_CFLAGS :=
MODULE_LDLIBS :=
-include $(wildcard skas/module.mk backends/*/module.mk display/module.mk gpu/module.mk)

LOADER_SRCS := loader/fixups.c loader/macho_parse.c loader/apply.c loader/load.c loader/pac.c loader/plist.c loader/kext.c loader/kc.c loader/memacct.c loader/imgcache.c
RUNTIME_SRCS := runtime/runtime.c runtime/abort.c runtime/cpu.c runtime/mem.c runtime/swapstate.c runtime/dax.c runtime/dev.c runtime/stubs.c runtime/errno.c \
                runtime/crash.c runtime/hstack.c runtime/helper.c runtime/bootext.c runtime/slideshare.c runtime/opsize.c runtime/memlog.c runtime/hostthread.c runtime/exitrep.c runtime/$(ADIR)/arch.c runtime/$(ADIR)/irq.S \
                runtime/$(ADIR)/hstack.S
XNU_UM_SRCS := main.c $(RUNTIME_SRCS) $(LOADER_SRCS) $(MODULE_SRCS)

obj = $(patsubst %,$(B)/obj/%.o,$(1))

all: $(B)/xnu-um $(B)/umld-inspect $(B)/umld-kextlink $(B)/test-loader $(B)/test-kmem-lazy $(B)/test-helper \
     $(B)/test-helper-probe $(B)/test-boot-ext $(B)/test-kext-vt $(B)/test-slideshare $(B)/test-opsize $(B)/test-hostfit $(B)/test-native \
     $(B)/test-memlog $(B)/test-irq $(B)/test-abort $(B)/test-exitrep $(B)/test-swapstate $(HOSTTHREAD_TEST) $(B)/um-slidegen $(B)/test-slidegen $(B)/test-dax

$(B)/obj/%.c.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_COMMON) $(MODULE_CFLAGS) $(INTERPOSE_CFLAGS) -MMD -MP -c $< -o $@

# -MMD: .S files #include headers (stub.S: stub_layout.h); without the .d file a header-only change kept the old stub
$(B)/obj/%.S.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_COMMON) -MMD -MP -MF $(@:.o=.d) -c $< -o $@

$(B)/xnu-um: $(call obj,$(XNU_UM_SRCS))
	$(CC) $(STATIC) $(INTERPOSE_LDFLAGS) -o $@.tmp $^ -lpthread $(MODULE_LDLIBS) && mv -f $@.tmp $@

$(B)/umld-inspect: $(call obj,loader/umld_inspect.c $(LOADER_SRCS))
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@
$(B)/umld-kextlink: $(call obj,loader/umld_kextlink.c $(LOADER_SRCS))
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

$(B)/test-loader: $(call obj,tests/test_loader.c $(LOADER_SRCS))
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# P-G9 kext vtable slot binding: the test includes loader/kext.c (its static vtable code), so it links the rest
$(B)/test-kext-vt: $(call obj,tests/test_kext_vt.c $(filter-out loader/kext.c,$(LOADER_SRCS)))
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# P-M11 lazy kernel mappings: the real runtime/mem.c on a small guest RAM memfd (userfaultfd; native runs only)
$(B)/test-kmem-lazy: $(call obj,tests/test_kmem_lazy.c runtime/mem.c runtime/swapstate.c runtime/dax.c runtime/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# P-PERF5 (b) shared slid pages, strict variant: slideshare.c read-only lookups over the real mem.c/dax.c windows
$(B)/test-slideshare: $(call obj,tests/test_slideshare.c runtime/slideshare.c runtime/mem.c runtime/swapstate.c runtime/dax.c runtime/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# P-S4 DAX window indexes: the real dax.c (inode hash, slot table, first-fit hint) against a model, plus 4 threads
$(B)/test-dax: $(call obj,tests/test_dax.c runtime/mem.c runtime/swapstate.c runtime/dax.c runtime/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# P-PERF20 host-reserved RAM fit: the real mem.c (host allocations from the top, um_phys_host_fit)
$(B)/test-hostfit: $(call obj,tests/test_hostfit.c runtime/mem.c runtime/swapstate.c runtime/dax.c runtime/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# P-G1 native window: the real mem.c (nat_alloc/free/discard/mincore, a forked child maps the memfd as a stub)
$(B)/test-native: $(call obj,tests/test_native.c runtime/mem.c runtime/swapstate.c runtime/dax.c runtime/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# P-ML1 per-memfd memory logger: the real memlog.c over the real mem.c windows
$(B)/test-memlog: $(call obj,tests/test_memlog.c runtime/memlog.c runtime/mem.c runtime/swapstate.c runtime/dax.c runtime/errno.c runtime/helper.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# P-CR2 guest aborts: the real abort.c, several vCPUs aborting at once through one shared panic buffer
$(B)/test-abort: $(call obj,tests/test_abort.c runtime/abort.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# P-EX1 exit reports (pure): once each, in order, a full table refuses
$(B)/test-exitrep: $(call obj,tests/test_exitrep.c runtime/exitrep.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# P-G1S nat_swap_state rules (pure): fixture text for every outcome, plus truncated and empty files
$(B)/test-swapstate: $(call obj,tests/test_swapstate.c runtime/swapstate.c)
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# P-IRQ1 IRQ kicks: the real cpu.c (stubs for the rest), a flooded vCPU must not nest kicks; no lost wakeup
$(B)/test-irq: $(call obj,tests/test_irq.c runtime/cpu.c runtime/errno.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# P-CR1 every host thread can report a crash: the interposers, linked like xnu-um (dynamic builds only)
$(B)/test-hostthread: $(call obj,tests/test_hostthread.c runtime/hostthread.c)
	$(CC) $(INTERPOSE_LDFLAGS) -o $@.tmp $^ -lpthread -ldl && mv -f $@.tmp $@

# hostops table size rules (appended ops optional both ways): pure
$(B)/test-opsize: $(call obj,tests/test_opsize.c runtime/opsize.c)
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# P-MTL2 helper spawn (runtime/helper.c) and the helper-side sandbox (runtime/sandbox.c, linked into helper programs
# (today only test-helper-probe), never into xnu-um); the probe must sit next to test-helper
$(B)/test-helper: $(call obj,tests/test_helper.c runtime/helper.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@
$(B)/test-helper-probe: $(call obj,tests/helper_probe.c runtime/sandbox.c)
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@

# P-BI1 boot_ext builder (pure)
$(B)/test-boot-ext: $(call obj,tests/test_boot_ext.c runtime/bootext.c)
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

# P-PERF5 (b) strict: host-side slid shared-region runs from the dyld cache files (pure parser and slider, a
# separate host tool; nothing of it links into xnu-um)
SLIDEGEN_SRCS := slidegen/slidegen.c slidegen/sha256.c
$(B)/um-slidegen: $(call obj,slidegen/um_slidegen.c $(SLIDEGEN_SRCS))
	$(CC) $(STATIC) -o $@.tmp $^ -lpthread && mv -f $@.tmp $@
$(B)/test-slidegen: $(call obj,tests/test_slidegen.c $(SLIDEGEN_SRCS))
	$(CC) $(STATIC) -o $@.tmp $^ && mv -f $@.tmp $@

XNU_UM_TEST_REQUIRE_NS ?= 0
test: $(B)/test-loader $(B)/test-kmem-lazy $(B)/test-helper $(B)/test-helper-probe $(B)/test-boot-ext $(B)/test-kext-vt $(B)/test-slideshare $(B)/test-opsize $(B)/test-hostfit $(B)/test-native $(B)/test-memlog $(B)/test-irq $(B)/test-abort $(B)/test-exitrep $(B)/test-swapstate $(HOSTTHREAD_TEST) $(B)/test-slidegen $(B)/test-dax
	$(RUN) $(abspath $(B))/test-loader
	$(RUN) $(abspath $(B))/test-slidegen
	$(RUN) $(abspath $(B))/test-abort
	$(RUN) $(abspath $(B))/test-exitrep
	$(RUN) $(abspath $(B))/test-swapstate
	$(RUN) $(abspath $(B))/test-opsize
	$(RUN) $(abspath $(B))/test-kext-vt
	$(RUN) $(abspath $(B))/test-irq
	$(RUN) $(abspath $(B))/test-boot-ext
ifeq ($(ARCH),$(HOST_ARCH))
	$(abspath $(B))/test-kmem-lazy
	$(abspath $(B))/test-slideshare
	$(abspath $(B))/test-dax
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
