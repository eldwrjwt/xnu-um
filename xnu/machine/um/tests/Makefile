# Host unit tests for the xnu-um machine layer (pure logic). Run: make -C xnu/machine/um/tests
# SPDX-License-Identifier: BSD-2-Clause-Patent
CC      ?= cc
CFLAGS  ?= -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined
CPPFLAGS += -I../../../../include
TESTS = test_pmap_core test_regconv test_text_rewrite test_cpuid test_x2apic
all: run
test_pmap_core: test_pmap_core.c ../um_pmap_core.c ../um_pmap_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_pmap_core.c ../um_pmap_core.c
test_regconv: test_regconv.c ../x86_64/um_regconv.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_regconv.c
test_text_rewrite: test_text_rewrite.c ../arm64/um_text_rewrite.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_text_rewrite.c
test_cpuid: test_cpuid.c ../x86_64/um_cpuid_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_cpuid.c
test_x2apic: test_x2apic.c ../x86_64/um_x2apic_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_x2apic.c
# trap helper: return-to-user loop + FPU layer (x86_64/um_trap_core.h, um_fpu_core.h)
TESTS += test_trap_core test_trap_fpu
test_trap_core: test_trap_core.c ../x86_64/um_trap_core.h ../x86_64/um_regconv.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_trap_core.c
test_trap_fpu: test_trap_fpu.c ../x86_64/um_fpu_core.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_trap_fpu.c
# pmap helper: x86_64 host-op queue, nested ranges, kernel VA layout (x86_64/um_pmap_x86.h)
TESTS += test_pmap_x86
test_pmap_x86: test_pmap_x86.c ../x86_64/um_pmap_x86.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_pmap_x86.c
# P-PERF5 (b) strict run key input (x86_64/um_slide_key.h) vs the host's golden value (SHA-256 from host/slidegen)
TESTS += test_slide_key
test_slide_key: test_slide_key.c ../x86_64/um_slide_key.h ../../../../host/slidegen/sha256.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_slide_key.c ../../../../host/slidegen/sha256.c
run: $(TESTS)
	@for t in $(TESTS); do ./$$t || exit 1; done
clean:
	rm -f $(TESTS)
.PHONY: all run clean
