# xnu-um kernel-smoke. SPDX-License-Identifier: BSD-2-Clause-Patent
# Run inside the xnu-um-dev image, from tests/kernel-smoke:
#   make            x86_64 images (Debian clang-19 -target x86_64-apple-macos26.0 + cctools ld64)
#   make ARCH=arm64e  arm64e images (xnu-builtin clang -target arm64e-apple-macos26.0 + cctools ld64)
#   make run        build host (native) + run every x86_64 variant
#   make run ARCH=arm64e   run arm64e variants under qemu-aarch64 -cpu max (host built for aarch64)
#
# Image variants (all export _um_kernel_entry and link no libSystem code):
#   smoke-kernel.dylib           MH_DYLIB, LC_DYLD_CHAINED_FIXUPS (x86_64: 64_OFFSET, arm64e: ARM64E_USERLAND24),
#                                two-level + flat binds to host symbols, weak missing import
#   smoke-kernel-dyldinfo.dylib  MH_DYLIB, LC_DYLD_INFO rebase/bind opcodes (-no_fixup_chains)
#   smoke-kernel.kern            MH_EXECUTE -static -kernel -pie (the XNU kernel link model), no imports
#   smoke-kernel-kwin.kern       (x86_64) same, linked at UM_KIMAGE_BASE: mapped at its link address, slide 0
#   smoke-kext.kext              MH_KEXT_BUNDLE bound against smoke-kernel symbols
#   kexts/SmokeLib.kext          bundle org.xnu-um.smoke.lib: C++ class Mid : SmokeBase (kernel), kmod_info
#   kexts/SmokeChild.kext        bundle org.xnu-um.smoke.child (OSBundleLibraries: lib): Child : Mid built
#                                against old headers, needs kxld vtable patching; one unresolved import
#   kext-bundle/UMTestEthernet   (make kext-bundle / kext-bundle-boot) loose bundle on Apple's IONetworkingFamily (KC)
ARCH ?= x86_64
TC := /opt/unixnu-linux
LD := $(TC)/CommandLineTools/usr/bin/ld
B := build/$(ARCH)
ROOT := ../..
HOSTDIR := $(ROOT)/host

ifeq ($(ARCH),x86_64)
CC := clang-19 -target x86_64-apple-macos26.0
LDARCH := x86_64
SW := switch_x86_64.S
ARCHC := arch_x86_64.c
HOSTB := $(HOSTDIR)/build/x86_64
RUNNER :=
KFLAGS := -mkernel
else
CC := $(TC)/llvm/bin/clang -target arm64e-apple-macos26.0
LDARCH := arm64e
SW := switch_arm64.S
ARCHC := arch_arm64.c
HOSTB := $(HOSTDIR)/build/aarch64
RUNNER := qemu-aarch64 -cpu max
KFLAGS := -mkernel
endif

CFLAGS := -O2 -g -ffreestanding -fno-builtin -nostdlib -fno-stack-protector -fno-stack-check -fno-common \
          -I$(ROOT)/include -Wall -Werror
CXXFLAGS := $(CFLAGS) -std=c++20 -fno-exceptions -fno-rtti -nostdinc++
LDFLAGS := -arch $(LDARCH) -platform_version macos 26.0 26.0
SRCS := kernel.c $(ARCHC) cxx.cpp libkern_fake.cpp $(SW)

OBJS := $(patsubst %,$(B)/obj/%.o,$(SRCS))
KOBJS := $(patsubst %,$(B)/kobj/%.o,$(SRCS))

KEXTB := $(B)/kexts
# C++ bundle kexts: x86_64 only. ld64 links arm64e kexts with LC_DYLD_CHAINED_FIXUPS (no classic relocations), and
# the host's vtable patching / unresolved-import stubs work on classic relocations (the kxld model, x86_64 only).
ifeq ($(ARCH),x86_64)
BUNDLES := $(KEXTB)/SmokeLib.kext/Contents/MacOS/SmokeLib $(KEXTB)/SmokeChild.kext/Contents/MacOS/SmokeChild
KEXT_RUNARGS = --kext-dir $(KEXTB) --kext org.xnu-um.smoke.child --kext-report $(B)/kext-report-$$k.txt
else
BUNDLES :=
KEXT_RUNARGS =
endif
IMAGES := $(B)/smoke-kernel.dylib $(B)/smoke-kernel-dyldinfo.dylib $(B)/smoke-kernel.kern $(B)/smoke-kext.kext $(BUNDLES)
ifeq ($(ARCH),x86_64)
IMAGES += $(B)/smoke-kernel-kwin.kern
KERNELS_EXTRA := smoke-kernel-kwin.kern
endif
all: $(IMAGES)

$(B)/obj/%.c.o: %.c smoke.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/obj/%.cpp.o: %.cpp smoke.h kexts/smoke_libkern.h
	@mkdir -p $(dir $@)
	$(CC) -x c++ $(CXXFLAGS) -c $< -o $@
$(B)/obj/%.S.o: %.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@
# kernel-model objects: -mkernel, no imports
$(B)/kobj/%.c.o: %.c smoke.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(KFLAGS) -DSMOKE_NO_IMPORTS -c $< -o $@
$(B)/kobj/%.cpp.o: %.cpp smoke.h kexts/smoke_libkern.h
	@mkdir -p $(dir $@)
	$(CC) -x c++ $(CXXFLAGS) $(KFLAGS) -fapple-kext -DSMOKE_NO_IMPORTS -c $< -o $@
$(B)/kobj/%.S.o: %.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@

# stub dylibs to satisfy ld64 (libSystem) and to give two-level binds a provider (libumhost);
# their code is never loaded: the host resolves these symbols from its own table.
$(B)/stubs/stub.o: stubs.c
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@
# ld64.lld-19 cannot emit arm64e: link as arm64, then set cpusubtype = CPU_SUBTYPE_ARM64E | PTRAUTH_ABI
# (0x80000002, header offset 8) so cctools ld accepts the stub for an arm64e link.
ifeq ($(LDARCH),arm64e)
STUB_LLD_ARCH := arm64
STUB_FIX = printf '\002\000\000\200' | dd of=$@ bs=1 seek=8 conv=notrunc 2>/dev/null
else
STUB_LLD_ARCH := $(LDARCH)
STUB_FIX = true
endif
$(B)/stubs/libSystem.dylib: $(B)/stubs/stub.o
	ld64.lld-19 -arch $(STUB_LLD_ARCH) -dylib -platform_version macos 26.0 26.0 -install_name /usr/lib/libSystem.B.dylib -o $@ $<
	$(STUB_FIX)
$(B)/stubs/libumhost.dylib: $(B)/stubs/stub.o
	ld64.lld-19 -arch $(STUB_LLD_ARCH) -dylib -platform_version macos 26.0 26.0 -install_name /xnu-um/libumhost.dylib -o $@ $<
	$(STUB_FIX)

STUBS := $(B)/stubs/libSystem.dylib $(B)/stubs/libumhost.dylib
DYLIB_LDFLAGS := $(LDFLAGS) -dylib -install_name /xnu-um/smoke-kernel.dylib -U _um_host_test_value -U _um_missing_weak

$(B)/smoke-kernel.dylib: $(OBJS) $(STUBS)
	$(LD) $(DYLIB_LDFLAGS) -o $@ $(OBJS) $(STUBS) 2>&1 | grep -v 'directory not found' || true
	@test -f $@
$(B)/smoke-kernel-dyldinfo.dylib: $(OBJS) $(STUBS)
	$(LD) $(DYLIB_LDFLAGS) -no_fixup_chains -o $@ $(OBJS) $(STUBS) 2>&1 | grep -v 'directory not found' || true
	@test -f $@
$(B)/smoke-kernel.kern: $(KOBJS)
	$(LD) $(LDFLAGS) -static -kernel -pie -e _um_kernel_entry -pagezero_size 0 -o $@ $(KOBJS) 2>&1 | grep -v 'directory not found' || true
	@test -f $@
# x86_64: the XNU link model at the kernel-window base (hostops v2: mapped at its link address, slide 0)
$(B)/smoke-kernel-kwin.kern: $(KOBJS)
	$(LD) $(LDFLAGS) -static -kernel -pie -e _um_kernel_entry -pagezero_size 0 -image_base 0x10000000000 -o $@ $(KOBJS) 2>&1 | grep -v 'directory not found' || true
	@test -f $@
$(B)/kext.o: kext.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(KFLAGS) -c $< -o $@
$(B)/smoke-kext.kext: $(B)/kext.o
	$(LD) $(LDFLAGS) -kext -o $@ $< 2>&1 | grep -v 'directory not found' || true
	@test -f $@

# C++ bundle kexts (kxld model: -mkernel -fapple-kext, ld -kext, Info.plist next to Contents/MacOS)
$(KEXTB)/obj/%.o: kexts/%.cpp kexts/smoke_libkern.h
	@mkdir -p $(dir $@)
	$(CC) -x c++ $(CXXFLAGS) $(KFLAGS) -fapple-kext -c $< -o $@
$(KEXTB)/SmokeLib.kext/Contents/MacOS/SmokeLib: $(KEXTB)/obj/smoke_lib.o kexts/SmokeLib.Info.plist
	@mkdir -p $(dir $@)
	cp kexts/SmokeLib.Info.plist $(KEXTB)/SmokeLib.kext/Contents/Info.plist
	$(LD) $(LDFLAGS) -kext -o $@ $< 2>&1 | grep -v 'directory not found' || true
	@test -f $@
$(KEXTB)/SmokeChild.kext/Contents/MacOS/SmokeChild: $(KEXTB)/obj/smoke_child.o kexts/SmokeChild.Info.plist
	@mkdir -p $(dir $@)
	cp kexts/SmokeChild.Info.plist $(KEXTB)/SmokeChild.kext/Contents/Info.plist
	$(LD) $(LDFLAGS) -kext -o $@ $< 2>&1 | grep -v 'directory not found' || true
	@test -f $@

# kpi-probe (x86_64): link kexts/kpi_probe.c against the real kernel image and list what it does not export.
# real-kexts (x86_64): link the first real Apple targets from a macOS 26 Intel Boot KC (offline, umld-kextlink),
# if one is present (BOOT_KC, default: the first */System/Library/KernelCollections/BootKernelExtensions.kc under
# ../../../macos26). Skips when absent. Each id pulls in its OSBundleLibraries closure.
XNU_KERNEL ?= $(ROOT)/xnu/out/xnu-um.kernel
KEXTLINK := $(HOSTB)/umld-kextlink
BOOT_KC ?= $(shell find $(ROOT)/../macos26 -maxdepth 8 -path '*/System/Library/KernelCollections/BootKernelExtensions.kc' 2>/dev/null | head -1)
REAL_KEXTS ?= com.apple.kext.AppleMatch com.apple.security.sandbox com.apple.driver.AppleMobileFileIntegrity
$(KEXTB)/kpi_probe.kext: kexts/kpi_probe.c
	@mkdir -p $(KEXTB)/obj
	$(CC) $(CFLAGS) $(KFLAGS) -c $< -o $(KEXTB)/obj/kpi_probe.o
	$(LD) $(LDFLAGS) -kext -o $@ $(KEXTB)/obj/kpi_probe.o 2>&1 | grep -v 'directory not found' || true
	@test -f $@
kpi-probe: $(KEXTB)/kpi_probe.kext host
	@if [ ! -f $(XNU_KERNEL) ]; then echo "kpi-probe: SKIP ($(XNU_KERNEL) not built)"; exit 0; fi; \
	$(KEXTLINK) --kernel $(XNU_KERNEL) $(KEXTB)/kpi_probe.kext
real-kexts: host
	@if [ -z "$(BOOT_KC)" ] || [ ! -f "$(BOOT_KC)" ]; then \
	  echo "real-kexts: SKIP (no macOS 26 BootKernelExtensions.kc; set BOOT_KC)"; exit 0; fi; \
	if [ ! -f $(XNU_KERNEL) ]; then echo "real-kexts: SKIP ($(XNU_KERNEL) not built)"; exit 0; fi; \
	for id in $(REAL_KEXTS); do echo "=== $$id"; \
	  $(KEXTLINK) --kernel $(XNU_KERNEL) --kext-builtins $(ROOT)/xnu/config/builtin-kexts.json \
	    --kc-boot "$(BOOT_KC)" $$id; echo "rc=$$?"; done

# kext-bundle (x86_64): the loose-bundle path (xnu-um --kext-bundle). kext-bundle/UMTestEthernet.kext subclasses
# IOEthernetController from Apple's IONetworkingFamily in the boot KC; build it first with kext-bundle/build.sh in
# xnu-um-xnubuild. `kext-bundle` links it offline (umld-kextlink) and checks: run address in the kext basement, vtable
# patched without errors, no unresolved imports. `kext-bundle-boot` boots the tests/userland root with it under the
# real kernel and checks its start() lines (a guest boot: run it through tools/bootslot.sh). Both skip without a KC.
KB_KEXT := $(B)/../kext-bundle/UMTestEthernet.kext
kext-bundle: host
	@if [ -z "$(BOOT_KC)" ] || [ ! -f "$(BOOT_KC)" ]; then echo "kext-bundle: SKIP (no BootKernelExtensions.kc; set BOOT_KC)"; exit 0; fi; \
	if [ ! -f $(XNU_KERNEL) ]; then echo "kext-bundle: SKIP ($(XNU_KERNEL) not built)"; exit 0; fi; \
	if [ ! -d $(KB_KEXT) ]; then echo "kext-bundle: SKIP ($(KB_KEXT) not built: run kext-bundle/build.sh in xnu-um-xnubuild)"; exit 0; fi; \
	$(KEXTLINK) --kernel $(XNU_KERNEL) --kc-boot "$(BOOT_KC)" --kext-bundle $(KB_KEXT) > $(B)/kext-bundle.txt 2>&1; rc=$$?; \
	if [ $$rc -eq 0 ] && grep -q "UMTestEthernet 1.0.0: linked .*runs at 0xffe.*errors 0), unresolved 0" $(B)/kext-bundle.txt; then \
	  echo "kext-bundle: PASS ($$(grep 'UMTestEthernet 1.0.0' $(B)/kext-bundle.txt))"; \
	else echo "kext-bundle: FAIL (rc=$$rc)"; cat $(B)/kext-bundle.txt; exit 1; fi
kext-bundle-boot: host
	@if [ -z "$(BOOT_KC)" ] || [ ! -f "$(BOOT_KC)" ] || [ ! -f $(XNU_KERNEL) ] || [ ! -d $(KB_KEXT) ] || \
	    [ ! -x $(ROOT)/tests/userland/root/sbin/launchd ]; then \
	  echo "kext-bundle-boot: SKIP (needs BOOT_KC, $(XNU_KERNEL), $(KB_KEXT) and tests/userland/build.sh)"; exit 0; fi; \
	timeout 200 $(XNU_UM) --kernel $(XNU_KERNEL) --mem 2G --cpus 2 --hostfs root=$(ROOT)/tests/userland/root \
	  --kc-boot "$(BOOT_KC)" --kext-bundle $(KB_KEXT) \
	  --boot-args "-v debug=0x14e serial=3 rd=hostfs allow_legacy_mach_msg=1" > $(B)/kext-bundle-boot.log 2>&1; \
	if grep -q "UMTestEthernet: started: superclass IOEthernetController" $(B)/kext-bundle-boot.log; then \
	  echo "kext-bundle-boot: PASS ($$(grep -a 'UMTestEthernet: started' $(B)/kext-bundle-boot.log))"; \
	else echo "kext-bundle-boot: FAIL (log: $(B)/kext-bundle-boot.log)"; grep -a -i "UMTestEthernet\|panic\|fatal" $(B)/kext-bundle-boot.log | head; exit 1; fi

host:
	$(MAKE) -C $(HOSTDIR) ARCH=$(if $(filter x86_64,$(ARCH)),x86_64,aarch64)

XNU_UM := $(HOSTB)/xnu-um
RUNARGS := --cpus 4 --mem 512M --boot-args "smoke=1 -v"
run: all $(if $(NOHOST),,host)
	@for k in smoke-kernel.dylib smoke-kernel-dyldinfo.dylib smoke-kernel.kern $(KERNELS_EXTRA); do \
	  echo "=== $(ARCH) $$k"; \
	  $(RUNNER) $(XNU_UM) --kernel $(B)/$$k --kext $(B)/smoke-kext.kext $(KEXT_RUNARGS) $(RUNARGS) || exit 1; \
	done
	@echo "=== $(ARCH) smoke-kernel.dylib smoke_kfault_fatal=1 (expect the host crash dump)"; \
	$(RUNNER) $(XNU_UM) --kernel $(B)/smoke-kernel.dylib --cpus 2 --mem 512M --boot-args "smoke=1 smoke_kfault_fatal=1" \
	  >$(B)/kfault-fatal.log 2>&1; rc=$$?; \
	if [ $$rc -ne 0 ] && grep -q "kfault returned nonzero" $(B)/kfault-fatal.log && grep -q "fatal signal" $(B)/kfault-fatal.log; then \
	  echo "kfault-fatal: PASS (rc=$$rc, crash dump produced)"; else echo "kfault-fatal: FAIL (rc=$$rc)"; cat $(B)/kfault-fatal.log; exit 1; fi
ifeq ($(ARCH),x86_64)
	@echo "=== $(ARCH) smoke-kernel.dylib smoke_ktrap_fatal=1 (expect the host crash dump)"; \
	$(RUNNER) $(XNU_UM) --kernel $(B)/smoke-kernel.dylib --cpus 2 --mem 512M --boot-args "smoke=1 smoke_ktrap_fatal=1" \
	  >$(B)/ktrap-fatal.log 2>&1; rc=$$?; \
	if [ $$rc -ne 0 ] && grep -q "ktrap returned nonzero" $(B)/ktrap-fatal.log && grep -q "fatal signal 4" $(B)/ktrap-fatal.log; then \
	  echo "ktrap-fatal: PASS (rc=$$rc, crash dump produced)"; else echo "ktrap-fatal: FAIL (rc=$$rc)"; cat $(B)/ktrap-fatal.log; exit 1; fi
	@echo "=== $(ARCH) smoke-kernel.dylib smoke_ktrap_nested=1 (expect the host crash dump)"; \
	$(RUNNER) $(XNU_UM) --kernel $(B)/smoke-kernel.dylib --cpus 2 --mem 512M --boot-args "smoke=1 smoke_ktrap_nested=1" \
	  >$(B)/ktrap-nested.log 2>&1; rc=$$?; \
	if [ $$rc -ne 0 ] && grep -q "ud2 inside ktrap" $(B)/ktrap-nested.log && ! grep -q UNEXPECTED $(B)/ktrap-nested.log && \
	    grep -q "fatal signal 4" $(B)/ktrap-nested.log; then \
	  echo "ktrap-nested: PASS (rc=$$rc, crash dump produced)"; else echo "ktrap-nested: FAIL (rc=$$rc)"; cat $(B)/ktrap-nested.log; exit 1; fi
	@echo "=== $(ARCH) smoke-kernel.dylib XNU_UM_HSTACK=0 (kernel traps without a hostops stack)"; \
	XNU_UM_HSTACK=0 $(RUNNER) $(XNU_UM) --kernel $(B)/smoke-kernel.dylib --cpus 2 --mem 512M --boot-args "smoke=1 smoke_no_hstack=1" || exit 1
endif

clean:
	rm -rf build
.PHONY: all host run clean kpi-probe real-kexts kext-bundle kext-bundle-boot
