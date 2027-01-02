# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/gpu: host-only display tests (x86_64 or aarch64 Linux). check-share needs a Vulkan 1.3 ICD
# (lavapipe: VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json). Run: make check
CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -pthread -I$(R)/host/dev/display
# on disk next to the repo (AGENTS.md: /tmp is RAM)
OUT ?= $(abspath ../../../scratch/gpu/build)
R = ../..
LIBDISP = $(OUT)/display/libumdisplay.a

all: $(OUT)/test_share $(OUT)/test_vnc $(OUT)/test_window $(OUT)/test_pic $(OUT)/test_framedone $(OUT)/test_uhp

$(LIBDISP): FORCE
	$(MAKE) -C $(R)/host/dev/display OUT=$(OUT)/display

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

# share v3 input and umview --window (SDL2 dummy video driver; the window part is skipped without libSDL2)
$(OUT)/test_window: test_window.c $(LIBDISP)
	$(CC) $(CFLAGS) $< $(LIBDISP) -ldl -o $@
check-window: $(OUT)/test_window $(LIBDISP)
	mkdir -p $(OUT)/out-window
	$(OUT)/test_window $(OUT)/out-window $(OUT)/display/umview

# picture memory (include/um/picture.h, --display pic=1): a fake device's frames reach the viewer whole, bad
# values refused
$(OUT)/test_pic: test_pic.c $(LIBDISP)
	$(CC) $(CFLAGS) $< $(LIBDISP) -ldl -o $@
check-pic: $(OUT)/test_pic $(LIBDISP)
	mkdir -p $(OUT)/out-pic
	$(OUT)/test_pic $(OUT)/out-pic

# frame done (dev_display.h 1.4): the guest's ring on queue 1 brings its frame to the viewer between vblanks
$(OUT)/test_framedone: test_framedone.c $(LIBDISP)
	$(CC) $(CFLAGS) $< $(LIBDISP) -ldl -o $@
check-framedone: $(OUT)/test_framedone $(LIBDISP)
	mkdir -p $(OUT)/out-framedone
	$(OUT)/test_framedone $(OUT)/out-framedone

# UHP host connection (uhp.c): a small host in C checks the protocol, damage, cursor, input and bad values.
# check_uhp_ref.sh runs the same display against OSPrism's uhp-ref-host
$(OUT)/test_uhp: test_uhp.c $(LIBDISP)
	$(CC) $(CFLAGS) $< $(LIBDISP) -ldl -o $@
check-uhp: $(OUT)/test_uhp
	mkdir -p $(OUT)/out-uhp
	$(OUT)/test_uhp $(OUT)/out-uhp

# the plain C parts of the macOS 27 display driver (drivers/UMDisplay/iomfb): call table, half floats, surface kinds,
# modes and swap records, notices, and a surface written as a PNG
IOMFB = $(R)/drivers/UMDisplay/iomfb
IOMFB_T = $(OUT)/iomfb
$(IOMFB_T)/calls: $(IOMFB)/umiomfb_calls.c
$(IOMFB_T)/half: $(IOMFB)/umiomfb_half.c
$(IOMFB_T)/kind: $(IOMFB)/umiomfb_kind.c $(IOMFB)/umiomfb_scanout.c
$(IOMFB_T)/mode: $(IOMFB)/umiomfb_mode.c $(IOMFB)/umiomfb_swap.c
$(IOMFB_T)/notice: $(IOMFB)/umiomfb_notice.c
$(IOMFB_T)/scanout: $(IOMFB)/umiomfb_scanout.c $(R)/host/dev/display/png.c
IOMFB_TESTS = $(addprefix $(IOMFB_T)/,calls half kind mode notice scanout)
$(IOMFB_TESTS): $(IOMFB_T)/%: umiomfb_%_test.c $(wildcard $(IOMFB)/*.h)
	@mkdir -p $(IOMFB_T)
	$(CC) $(CFLAGS) -I$(IOMFB) $(filter %.c,$^) -lm -o $@
check-iomfb: $(IOMFB_TESTS)
	$(IOMFB_T)/calls
	$(IOMFB_T)/half
	$(IOMFB_T)/kind
	$(IOMFB_T)/mode
	$(IOMFB_T)/notice
	$(IOMFB_T)/scanout $(IOMFB_T)/scanout.png
	python3 -I check_png.py $(IOMFB_T)/scanout.png 40 30

check: all check-share check-window check-pic check-framedone check-uhp check-iomfb

clean:
	rm -rf $(OUT)
FORCE:
.PHONY: all check check-iomfb check-share check-vnc check-window check-pic check-framedone check-uhp clean FORCE
