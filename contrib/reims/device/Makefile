# reims-shell, the device program (reims_shell.c, vfu_server.c). Built by ../build.sh inside the build image; by hand:
#   make RV=<reims-vgpu's dist folder> OUT=<output folder>
# RV is what `cargo xtask dist --out RV` wrote: include/reims_vgpu.h, lib/libreims_vgpu.a, lib/pkgconfig.
# The vfio-user wire header is the slot's own (host/dev/pci/vfu_wire.h), the picture memory's
# include/um/picture.h; both by -I.
# SPDX-License-Identifier: BSD-2-Clause-Patent
RV ?= $(error RV= the folder `cargo xtask dist --out` wrote)
OUT ?= .
CC ?= gcc
TOP := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../../..)
PKG := PKG_CONFIG_PATH=$(RV)/lib/pkgconfig pkg-config
CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Werror -pthread -std=c11 -I. -I$(TOP)/host/dev/pci -I$(TOP)/include/um

all: $(OUT)/reims-shell

$(OUT)/reims-shell: reims_shell.c vfu_server.c vfu_server.h $(TOP)/host/dev/pci/vfu_wire.h $(TOP)/include/um/picture.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) $$($(PKG) --cflags reims-vgpu) -o $@.new reims_shell.c vfu_server.c \
		-Wl,--gc-sections $$($(PKG) --static --libs reims-vgpu)
	mv $@.new $@

.PHONY: all
