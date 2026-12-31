# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/gpu: host-only tests (x86_64 or aarch64 Linux). Needs glslangValidator and a Vulkan 1.3 ICD
# (lavapipe: VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json). Run: make check
CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -pthread
# on disk next to the repo (AGENTS.md: /tmp is RAM)
OUT ?= $(abspath ../../../scratch/gpu/build)
R = ../..
LIBGPU = $(OUT)/gpu/libumgpu.a
LIBDISP = $(OUT)/display/libumdisplay.a

all: $(OUT)/test_triangle $(OUT)/test_units $(OUT)/test_share $(OUT)/test_vnc $(OUT)/test_lostwait $(OUT)/test_hang \
     $(OUT)/test_exitsum $(OUT)/test_slowrec $(OUT)/test_kring_async

$(LIBGPU): FORCE
	$(MAKE) -C $(R)/host/backends/gpu OUT=$(OUT)/gpu
$(LIBDISP): FORCE
	$(MAKE) -C $(R)/host/backends/display OUT=$(OUT)/display

$(OUT)/tri_vert.h: shaders/tri.vert
	@mkdir -p $(OUT)
	glslangValidator -V --vn tri_vert -o $@ $<
$(OUT)/tri_frag.h: shaders/tri.frag
	@mkdir -p $(OUT)
	glslangValidator -V --vn tri_frag -o $@ $<

$(OUT)/test_triangle: test_triangle.c $(OUT)/tri_vert.h $(OUT)/tri_frag.h $(LIBGPU) $(LIBDISP)
	$(CC) $(CFLAGS) -I$(OUT) $< $(LIBGPU) $(LIBDISP) -ldl -o $@
$(OUT)/test_units: test_units.c $(LIBGPU) $(LIBDISP)
	$(CC) $(CFLAGS) $< $(LIBGPU) $(LIBDISP) -ldl -o $@
# failed GPU waits answered -EIO (fake vkWaitSemaphores swapped in by the test binary only)
$(OUT)/test_lostwait: test_lostwait.c $(LIBGPU)
	$(CC) $(CFLAGS) $< $(LIBGPU) -ldl -o $@
# held work: waits not yet signalled never reach the shared queue (umgpu_core.c, "held work")
$(OUT)/test_hang: test_hang.c $(LIBGPU)
	$(CC) $(CFLAGS) $< $(LIBGPU) -ldl -o $@
# P-EX1 exit summary line: the real gpu_module.c glue and runtime/exitrep.c (other runtime calls stubbed in the test)
$(OUT)/test_exitsum: test_exitsum.c $(R)/host/backends/gpu/gpu_module.c $(R)/host/runtime/exitrep.c $(LIBGPU)
	$(CC) $(CFLAGS) -I$(R)/host -I$(R)/include $< $(R)/host/backends/gpu/gpu_module.c $(R)/host/runtime/exitrep.c \
		$(LIBGPU) -ldl -o $@
# P-MTLT1 slow kernel record line: one slow and one fast MTL import (fake metal hooks in the test)
$(OUT)/test_slowrec: test_slowrec.c $(LIBGPU)
	$(CC) $(CFLAGS) $< $(LIBGPU) -ldl -o $@
# prom24 async kernel answers: out-of-order answers by tag, per-slot order, helper death, bad tags/cookies (fake hooks)
$(OUT)/test_kring_async: test_kring_async.c $(LIBGPU)
	$(CC) $(CFLAGS) $< $(LIBGPU) -ldl -o $@

$(OUT)/test_share: test_share.c $(LIBDISP)
	$(CC) $(CFLAGS) $< $(LIBDISP) -ldl -o $@

# RFB viewer socket (vnc.c): policy checks; `test_vnc OUTDIR SECONDS` serves a synthetic screen for vnc_client.py
$(OUT)/test_vnc: test_vnc.c $(LIBDISP)
	$(CC) $(CFLAGS) $< $(LIBDISP) -ldl -o $@
check-vnc: $(OUT)/test_vnc
	$(OUT)/test_vnc $(OUT)/out-vnc --policy
	mkdir -p $(OUT)/out-vnc
	sh check_zrle.sh $(OUT)
	sh check_clip.sh $(OUT)
	sh check_resize.sh $(OUT)

# P0 zero-copy live scanout: display0 share= socket + umview Vulkan host-pointer import (lavapipe), and the CPU viewer
check-share: $(OUT)/test_share $(LIBDISP)
	mkdir -p $(OUT)/out-share
	VK_ICD_FILENAMES=$${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json} $(OUT)/test_share $(OUT)/out-share $(OUT)/display/umview
	$(OUT)/test_share $(OUT)/out-share $(OUT)/display/umview --check

$(OUT)/test_metal_open: test_metal_open.c $(R)/drivers/UMMetal/bundle/umtl_chan.c $(R)/drivers/UMMetal/bundle/umtl_chan.h \
                        $(R)/drivers/UMMetal/include/umsdk.h $(R)/drivers/UMMetal/wire/umtl.h $(R)/include/um/dev_gpu.h \
                        $(R)/drivers/UMGPU/umgpu_uc.h $(R)/drivers/UMGPU/user/umgpu_ring.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -ffreestanding -ffunction-sections -fdata-sections -Wl,--gc-sections -I$(R)/drivers/UMMetal/include $< -o $@

check-metal-open: $(OUT)/test_metal_open
	$(OUT)/test_metal_open
	python3 -B test_windowserver_metal.py

check: all check-share check-metal-open
	mkdir -p $(OUT)/out $(OUT)/out-shadow
	$(OUT)/test_units $(OUT)/out/unit.png
	python3 check_png.py $(OUT)/out/unit.png 16 8
	VK_ICD_FILENAMES=$${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json} $(OUT)/test_triangle $(OUT)/out
	VK_ICD_FILENAMES=$${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json} UMGPU_FORCE_SHADOW=1 $(OUT)/test_triangle $(OUT)/out-shadow
	mkdir -p $(OUT)/out-window
	VK_ICD_FILENAMES=$${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json} UMGPU_TEST_WINDOW=1 $(OUT)/test_triangle $(OUT)/out-window
	python3 check_png.py $(OUT)/out/frame-000000.png 64 64
	VK_ICD_FILENAMES=$${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json} $(OUT)/test_lostwait
	VK_ICD_FILENAMES=$${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json} $(OUT)/test_hang
	VK_ICD_FILENAMES=$${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json} $(OUT)/test_exitsum
	VK_ICD_FILENAMES=$${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json} $(OUT)/test_slowrec
	VK_ICD_FILENAMES=$${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json} $(OUT)/test_kring_async

clean:
	rm -rf $(OUT)
FORCE:
.PHONY: all check check-share check-vnc check-metal-open clean FORCE
