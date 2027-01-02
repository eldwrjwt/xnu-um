# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# The engine of ../../Makefile (T=linux) without a64run around it, and host.c instead. DYN=/dynp and PAGES=1: with the table; else the engine as it is.
include /Makefile
override DEF += $(if $(PAGES),-DA64_PAGES)
eng := $(addprefix o/dyn/,$(addsuffix .o,$(dyn))) $(addprefix o/ext/,$(addsuffix .o,$(zyd) mcl/src/assert fmt/src/format)) $(addprefix o/our/,engine_dyn.o soft.o guard.o call.o) $(if $(PAGES),o/our/pages.o)
host: $(eng) o/host.o
	clang++-19 -pthread -o $@ $^
o/host.o: /m/pages/host.c
	@mkdir -p $(@D)
	$(CC) -std=gnu17 -O2 $(if $(PAGES),-DA64_PAGES) -I$(SRC) -Wall -Wextra $(DEP) -c $< -o $@
.DEFAULT_GOAL := host
