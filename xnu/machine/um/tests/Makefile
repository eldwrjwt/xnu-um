# Host unit tests for the xnu-um machine layer (pure logic). Run: make -C xnu/machine/um/tests
# SPDX-License-Identifier: BSD-2-Clause-Patent
CC      ?= cc
CFLAGS  ?= -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined
# the machine layer's headers and the page table core, in whatever subfolder they lie
HDIRS := $(sort $(dir $(shell find .. -name tests -prune -o -name 'um_*.h' -print)))
PMAP_CORE := $(shell find .. -name um_pmap_core.c)
CPPFLAGS += -I../../../../include $(addprefix -iquote,$(HDIRS))
vpath %.h $(HDIRS)
TESTS = test_pmap_core test_text_rewrite test_cpuid test_x2apic test_hash test_aes
# these use the x86_64 form of struct um_uregs
X86_TESTS = test_regconv test_trap_core test_trap_fpu test_fpu_state
ifneq ($(filter x86_64%,$(shell $(CC) -dumpmachine)),)
TESTS += $(X86_TESTS)
else
LEFT_OUT = $(X86_TESTS)
endif
all: run
test_pmap_core: test_pmap_core.c $(PMAP_CORE) um_pmap_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_pmap_core.c $(PMAP_CORE)
test_regconv: test_regconv.c um_regconv.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_regconv.c
test_text_rewrite: test_text_rewrite.c um_text_rewrite.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_text_rewrite.c
test_cpuid: test_cpuid.c um_cpuid_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_cpuid.c
# SHA-1, MD5 and SHA-384's start values of a kernel without corecrypto (policy/um_hash_core.h)
test_hash: test_hash.c um_hash_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_hash.c
# AES and XTS, from the same kernel (policy/um_aes_core.h)
test_aes: test_aes.c um_aes_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_aes.c
test_x2apic: test_x2apic.c um_x2apic_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_x2apic.c
# trap helper: return-to-user loop + FPU layer (x86_64/um_trap_core.h, um_fpu_core.h)
test_trap_core: test_trap_core.c um_trap_core.h um_regconv.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_trap_core.c
test_trap_fpu: test_trap_fpu.c um_fpu_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_trap_fpu.c
# the kernel's own text of these functions, each with the line before it (its type)
FPU_CUT = fp_state_size fp_avx512_get fpu_allzeroes init_fpu fpu_set_fxstate fpu_get_fxstate fpu_dup_fxstate
um_fpu_cut.inc: ../x86_64/generated/um_fpu.c Makefile
	awk -v names="$(FPU_CUT)" 'BEGIN { want = split(names, a, " "); for (i in a) w[a[i]] = 1 } \
		/^struct fp_avx512 \{/ { s = 1 } /^static struct um_fpu_avx512_off / { print } \
		!on && match($$0, /^[a-z0-9_]+\(/) && (substr($$0, 1, RLENGTH - 1) in w) && $$0 !~ /;$$/ { on = 1; n++; print prev } \
		on || s { print } /^}/ { on = s = 0 } { prev = $$0 } END { exit n != want }' $< > $@.new
	mv $@.new $@
test_fpu_state: test_fpu_state.c um_fpu_cut.inc um_fpu_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -iquote . -o $@ test_fpu_state.c
# pmap helper: x86_64 host-op queue, nested ranges, kernel VA layout (x86_64/um_pmap_x86.h)
TESTS += test_mmio_dec_x86
test_mmio_dec_x86: test_mmio_dec_x86.c um_mmio_dec.h um_mmio_op.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_mmio_dec_x86.c

TESTS += test_pmap_x86
test_pmap_x86: test_pmap_x86.c um_pmap_x86.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_pmap_x86.c
# slide share: strict run key input (x86_64/um_slide_key.h) vs the host's golden value (SHA-256 from host/tools/slidegen)
TESTS += test_slide_key
test_slide_key: test_slide_key.c um_slide_key.h ../../../../host/tools/slidegen/sha256.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -I../../../../host/tools/slidegen -o $@ test_slide_key.c ../../../../host/tools/slidegen/sha256.c
# pmap_map_block over a range, old against new; the functions are cut out of x86_64/um_pmap.c
TESTS += test_map_block
UM_PMAP_X86 := $(shell find .. -name um_pmap.c -path '*x86_64*')
test_map_block: test_map_block.c cut_src.py $(PMAP_CORE) um_pmap_core.h um_pmap_x86.h $(UM_PMAP_X86)
	python3 -I cut_src.py $(UM_PMAP_X86) test_map_block.c test_map_block.inc
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_map_block.c $(PMAP_CORE)
all-tests: $(TESTS)
run: $(TESTS)
	@bad=0; for t in $(TESTS); do ./$$t || { echo "FAIL $$t"; bad=1; }; done; exit $$bad
	@for t in $(LEFT_OUT); do echo "$$t: SKIP, x86_64 only"; done
clean:
	rm -f $(TESTS) um_fpu_cut.inc um_fpu_cut.inc.new test_map_block.inc
.PHONY: all all-tests run clean
