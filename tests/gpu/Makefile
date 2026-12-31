# SPDX-License-Identifier: BSD-2-Clause-Patent
# tests/gpu: host-only display tests (x86_64 or aarch64 Linux). check-share needs a Vulkan 1.3 ICD
# (lavapipe: VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json). Run: make check
CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -pthread -I$(R)/host/backends/display
# on disk next to the repo (AGENTS.md: /tmp is RAM)
OUT ?= $(abspath ../../../scratch/gpu/build)
R = ../..
LIBDISP = $(OUT)/display/libumdisplay.a

all: $(OUT)/test_share $(OUT)/test_vnc

$(LIBDISP): FORCE
	$(MAKE) -C $(R)/host/backends/display OUT=$(OUT)/display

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

check: all check-share

clean:
	rm -rf $(OUT)
FORCE:
.PHONY: all check check-share check-vnc clean FORCE
