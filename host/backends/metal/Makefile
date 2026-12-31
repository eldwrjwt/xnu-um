# SPDX-License-Identifier: BSD-2-Clause-Patent
# host/backends/metal: UMTL decoder/validator, tests and fuzzer (host-only; run inside xnu-um-dev).
#   make -C host/backends/metal test            unit tests (gcc, ASan + UBSan)
#   make -C host/backends/metal fuzz            standalone structure-aware fuzzer, FUZZ_ITERS streams
#   make -C host/backends/metal libfuzzer       libFuzzer build (needs compiler-rt: the xnu-um-metal image)
#   make -C host/backends/metal e2e             xnu-um-metald + launcher end to end on the host Vulkan device
#                                               (ASan+UBSan build for correctness, then -O2 for the per-frame numbers)
#   make -C host/backends/metal seed SEED_FROM=<a VM's private cache> SEED_DIR=<seed dir> [M2V_DIR=<translator dir>]
#                                               h11: <seed dir>/seed-<xlatid>.m2vpack for $XNU_UM_METAL_SEED, one
#                                               immutable pack of the translator outputs (never .blob driver data)
#                                               made by this translator (M2V_DIR, default $XNU_UM_M2V_DIR); refused
#                                               if that pack exists. Run it in the image the helper runs in.
# Objects go to $(O) (default $WORK/scratch/metal/hbuild/metal), never into the tree.
O ?= $(abspath $(CURDIR)/../../../../scratch/metal/hbuild/metal)
CC ?= gcc
CFLAGS ?= -std=c11 -O1 -g -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L
SAN ?= -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all
FUZZ_ITERS ?= 200000
SRC = umtl_decode.c
HDR = metald_proto.h umtl_decode.h umtl_vk.h umtl_vk_int.h umtl_launch.h umtl_plan.h umtl_json.h umtl_xlat.h ../../../drivers/UMMetal/wire/umtl.h ../../../include/um/dev_gpu.h tests/umtl_testlib.h

all: test

$(O)/test_umtl_decode: $(SRC) tests/test_umtl_decode.c $(HDR)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) $(SAN) -o $@ $(SRC) tests/test_umtl_decode.c

$(O)/fuzz_umtl: $(SRC) tests/fuzz_umtl.c $(HDR)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) $(SAN) -DUMTL_FUZZ_STANDALONE -o $@ $(SRC) tests/fuzz_umtl.c

$(O)/test_umtl_plan: umtl_plan.c umtl_json.c tests/test_umtl_plan.c umtl_plan.h umtl_json.h
	@mkdir -p $(O)
	$(CC) $(CFLAGS) $(SAN) -o $@ umtl_plan.c umtl_json.c tests/test_umtl_plan.c

$(O)/test_uxl: umtl_xlat.c umtl_json.c tests/test_uxl.c umtl_xlat.h umtl_json.h
	@mkdir -p $(O)
	$(CC) $(CFLAGS) $(SAN) -o $@ umtl_xlat.c umtl_json.c tests/test_uxl.c -pthread

$(O)/m2vpack: m2vpack.c umtl_xlat.c umtl_json.c umtl_xlat.h umtl_json.h
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -O2 -o $@ m2vpack.c umtl_xlat.c umtl_json.c -pthread

PLAN_META ?=
test: $(O)/test_umtl_decode $(O)/test_umtl_plan $(O)/test_uxl $(O)/m2vpack
	$(CC) $(CFLAGS) -fsyntax-only -x c metald_proto.h
	$(CC) $(CFLAGS) -fsyntax-only umtl_xlat.c
	$(CC) $(CFLAGS) -fsyntax-only -I../.. -I../../../include umtl_gpuhook.c
	$(O)/test_umtl_decode
	$(O)/test_umtl_plan $(PLAN_META)
	$(O)/test_uxl

fuzz: $(O)/fuzz_umtl
	$(O)/fuzz_umtl $(FUZZ_ITERS)

libfuzzer: $(SRC) tests/fuzz_umtl.c $(HDR)
	@mkdir -p $(O)
	clang-19 $(CFLAGS) -fsanitize=fuzzer,address,undefined -o $(O)/fuzz_umtl_lf $(SRC) tests/fuzz_umtl.c

HELPER_SRC = metald.c umtl_vk.c umtl_vk_pso.c umtl_decode.c umtl_plan.c umtl_json.c umtl_xlat.c ../../runtime/sandbox.c
RT = ../../runtime/helper.c
E2E_FRAMES ?= 300

$(O)/xnu-um-metald: $(HELPER_SRC) $(HDR)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -O2 -o $@ $(HELPER_SRC) -lvulkan -pthread

$(O)/xnu-um-metald-san: $(HELPER_SRC) $(HDR)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) $(SAN) -o $@ $(HELPER_SRC) -lvulkan -pthread

# Not for install. -relwide (test builds): reads XNU_UM_METALD_REL_WIDE (the old device-wide release and close
# waits, the A/B baseline of h28 and P-MTL-KA); test_metald is built to pass it through. -rq (P-MTLT1 measurement):
# run-queue delay from /proc/self/task/*/schedstat on the slow-command-buffer lines (files opened before the sandbox).
$(O)/xnu-um-metald-relwide: $(HELPER_SRC) $(HDR)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -O2 -DUMTL_TEST_REL_WIDE=1 -o $@ $(HELPER_SRC) -lvulkan -pthread

$(O)/xnu-um-metald-rq: $(HELPER_SRC) $(HDR)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -O2 -DUMTL_RQ_SAMPLE=1 -o $@ $(HELPER_SRC) -lvulkan -pthread

# Not for install. -live-san (test builds, ASan): counts live VkSamplers and VkImageViews and prints them with the
# queued garbage on each STATS (XNU_UM_TEST_CTL=bidx compares them with the start)
$(O)/xnu-um-metald-live-san: $(HELPER_SRC) $(HDR)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) $(SAN) -DUMTL_TEST_LIVE=1 -o $@ $(HELPER_SRC) -lvulkan -pthread

# h12: hand-written integer-output shaders (AIR bitcode, which the translator reads like a metallib)
$(O)/int_rt.air: tests/int_rt.ll
	@mkdir -p $(O)
	llvm-as-19 -o $@ tests/int_rt.ll

$(O)/test_metald: tests/test_metald.c tests/ctlthr.inc.c umtl_launch.c $(RT) $(HDR)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) $(SAN) -DUMTL_TEST_REL_WIDE=1 -I../../../include -I../../runtime -o $@ tests/test_metald.c \
		umtl_launch.c $(RT) -pthread -lvulkan

# P-MTL-CTMO: requests the helper does not acknowledge (it is stopped), through the gpu backend's MTL hooks. Test
# build only: short ACK timeout and reap bound, and the hook that withholds the reap (the backstop cases).
#   $(O)/test_ctmo <rounds> [close|release|import|wedge|stats|all] <- XNU_UM_METALD_PATH, XNU_UM_M2V_DIR; root with
#   CAP_SYS_PTRACE (the helper's /proc/<pid>/maps). CTMO_TIMEOUT_MS / CTMO_REAP_MS: the bounds of this build.
CTMO_TIMEOUT_MS ?= 3000
CTMO_REAP_MS ?= 2000
$(O)/test_ctmo: tests/test_ctmo.c umtl_gpuhook.c umtl_launch.c $(RT) $(HDR) ../gpu/umgpu_backend.h ../../runtime/um_helper.h
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -DMTLD_ACK_TIMEOUT_MS=$(CTMO_TIMEOUT_MS) -DMTLD_REAP_MS=$(CTMO_REAP_MS) -DMTLD_TEST_HOOKS=1 \
		-I../.. -I../../runtime -I../../../include -o $@ tests/test_ctmo.c umtl_gpuhook.c umtl_launch.c $(RT) -pthread

# P-MTL-KA: several requests in flight (mtld_slot_close_start, mtld_mem_release_start), against a scripted helper
# (tests/fake_metald.c: no GPU). Test build only: short ACK timeout and reap bound, the withhold-exit hook. Once with
# ASan + UBSan, once with TSan.
#   make test_ka   (root, as test_ctmo: the helper's sandbox)
KA_TIMEOUT_MS ?= 1500
KA_REAP_MS ?= 1000
KA_DEFS = -DMTLD_ACK_TIMEOUT_MS=$(KA_TIMEOUT_MS) -DMTLD_REAP_MS=$(KA_REAP_MS) -DMTLD_TEST_HOOKS=1
KA_SRC = tests/test_ka.c umtl_launch.c $(RT)
KA_DEP = $(KA_SRC) tests/ka_fake.h $(HDR) ../../runtime/um_helper.h
$(O)/fake_metald: tests/fake_metald.c tests/ka_fake.h metald_proto.h
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -I../../../include -o $@ tests/fake_metald.c
$(O)/test_ka: $(KA_DEP)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) $(SAN) $(KA_DEFS) -I../.. -I../../runtime -I../../../include -o $@ $(KA_SRC) -pthread
$(O)/test_ka-tsan: $(KA_DEP)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -fsanitize=thread -fno-omit-frame-pointer $(KA_DEFS) -I../.. -I../../runtime -I../../../include \
		-o $@ $(KA_SRC) -pthread
test_ka: $(O)/fake_metald $(O)/test_ka $(O)/test_ka-tsan
	$(O)/test_ka $(O)/fake_metald
	TSAN_OPTIONS=halt_on_error=1 $(O)/test_ka-tsan $(O)/fake_metald

# Two helper lifetimes on one fresh pipeline disk cache (what two boots of a VM see): the sanitizer run translates
# and stores (EXPECT_CACHE=0), the -O2 run must answer its first pipeline from disk (EXPECT_CACHE=2). h10: a third
# (sanitizer build) frees unused pipelines with the slot open (age TRIM_MS) and rebuilds them from that cache; a
# fourth gets a fresh private cache and a seed made from the first one (make seed) and must answer from the seed.
# The cache directories stay under $(O) (mcache.*; h11: the seed directory mcache.*.packs and its pack are read-only):
# remove old ones by hand.
# Without XNU_UM_TEST_METALLIB the runs skip M3.
TRIM_MS ?= 3000
e2e: $(O)/xnu-um-metald $(O)/xnu-um-metald-san $(O)/test_metald $(O)/m2vpack $(O)/int_rt.air
	@export XNU_UM_TEST_INT_LIB=$(O)/int_rt.air && c=$$(mktemp -d $(O)/mcache.XXXXXX) && \
	echo "e2e: pipeline disk cache $$c" && \
	XNU_UM_METAL_CACHE=$$c XNU_UM_TEST_EXPECT_CACHE=0 METALD_NO_RLIMIT=1 ASAN_OPTIONS=detect_leaks=0 \
		$(O)/test_metald $(O)/xnu-um-metald-san 40 && \
	XNU_UM_METAL_CACHE=$$c XNU_UM_TEST_EXPECT_CACHE=2 $(O)/test_metald $(O)/xnu-um-metald $(E2E_FRAMES) && \
	echo "e2e: unused pipelines freed after $(TRIM_MS) ms with the slot open" && \
	XNU_UM_METAL_CACHE=$$c XNU_UM_METALD_PSO_AGE_MS=$(TRIM_MS) XNU_UM_TEST_TRIM=$(TRIM_MS) METALD_NO_RLIMIT=1 \
		ASAN_OPTIONS=detect_leaks=0 $(O)/test_metald $(O)/xnu-um-metald-san 4 && \
	$(MAKE) --no-print-directory seed SEED_FROM=$$c SEED_DIR=$$c.packs && p=$$(mktemp -d $(O)/mcache.XXXXXX) && \
	echo "e2e: fresh private cache $$p and the seed directory $$c.packs" && \
	XNU_UM_METAL_CACHE=$$p XNU_UM_METAL_SEED=$$c.packs XNU_UM_TEST_EXPECT_CACHE=2 XNU_UM_TEST_EXPECT_SEED=1 \
		$(O)/test_metald $(O)/xnu-um-metald 20 && \
	ls -l $$c $$c.packs $$p && \
	sh tests/e2e_base.sh $(O) $$c

# h11: one immutable file per translator identity, written atomically by m2vpack (umtl_xlat.h uxl_pack_write) from
# the private cache's entries this translator made; the broker opens only its own identity's pack and checks every
# entry again when it reads it (index SHA-256, key, identity, header, checksum): a damaged pack is a miss.
M2V_DIR ?= $(XNU_UM_M2V_DIR)
seed: $(O)/m2vpack
	@test -n "$(SEED_FROM)" && test -n "$(SEED_DIR)" && test -n "$(M2V_DIR)" || \
		{ echo "usage: make seed SEED_FROM=<private cache> SEED_DIR=<seed dir> [M2V_DIR=<translator dir>]"; exit 2; }
	$(O)/m2vpack "$(M2V_DIR)" "$(SEED_FROM)" "$(SEED_DIR)"

# h24: the read-only llvmpipe base, <SEED_DIR>/mesa/{llvmpipe.foz,llvmpipe_idx.foz,manifest}: only from the operator's
# own fresh boot of the stock image (SEED_LLVMPIPE = that VM's <cache dir>/llvmpipe, never a user VM's), files 0400
# in a 0500 dir. The manifest records the boot, the host sha, Mesa's pipeline cache uuid and both sha256; metald
# checks them before it uses the base. An existing mesa/ is never replaced: make a new seed dir to reseed.
SEED_LEAF = $(wildcard $(SEED_LLVMPIPE)/mesa_shader_cache_sf/*/llvmpipe)
seed-mesa: $(O)/xnu-um-metald
	@test -n "$(SEED_LLVMPIPE)" && test -n "$(SEED_DIR)" && test -n "$(SEED_BOOT)" && test -n "$(SEED_HOST)" || \
		{ echo "usage: make seed-mesa SEED_LLVMPIPE=<VM cache>/llvmpipe SEED_DIR=<seed dir> SEED_BOOT=<boot id> SEED_HOST=<host sha> [SEED_CPUS=<the seeding metald's CPU count>]"; exit 2; }
	@test "$(words $(SEED_LEAF))" = 1 && test -s "$(SEED_LEAF)/foz_cache.foz" && test -s "$(SEED_LEAF)/foz_cache_idx.foz" || \
		{ echo "seed-mesa: not one mesa_shader_cache_sf/*/llvmpipe/foz_cache{,_idx}.foz in $(SEED_LLVMPIPE)"; exit 1; }
	@test -d "$(SEED_DIR)" && test ! -e "$(SEED_DIR)/mesa" || { echo "seed-mesa: $(SEED_DIR) missing or has mesa/ already"; exit 1; }
	@u=$$($(O)/xnu-um-metald --probe | sed -n 's/^metald probe: pipeline cache uuid \([0-9a-f]*\) driver version \(.*\)$$/\1 driver \2/p') && \
	test -n "$$u" || { echo "seed-mesa: metald --probe gave no pipeline cache uuid"; exit 1; }; \
	m=$$(stat -c %a "$(SEED_DIR)") && chmod u+w "$(SEED_DIR)" && t="$(SEED_DIR)/mesa.new" && mkdir -m 0700 "$$t" && \
	cp "$(SEED_LEAF)/foz_cache.foz" "$$t/llvmpipe.foz" && cp "$(SEED_LEAF)/foz_cache_idx.foz" "$$t/llvmpipe_idx.foz" && \
	{ echo "xnu-um-mesa-base 1"; echo "boot $(SEED_BOOT)"; echo "host $(SEED_HOST)"; echo "mesa $$u"; echo "mesa_shader_cache_sf $$(basename $$(dirname $(SEED_LEAF)))"; \
	  echo "made $$(date -u +%Y-%m-%dT%H:%M:%SZ)"; \
	  if [ -n "$(SEED_CPUS)" ]; then echo "cpus $(SEED_CPUS)"; \
	    echo "note the llvmpipe entries match only metalds whose cpuset has $(SEED_CPUS) CPUs (llvmpipe's cache id hashes the CPU count)"; fi; \
	  echo "sha256 $$(sha256sum "$$t/llvmpipe.foz" | cut -c1-64) llvmpipe.foz"; \
	  echo "sha256 $$(sha256sum "$$t/llvmpipe_idx.foz" | cut -c1-64) llvmpipe_idx.foz"; } > "$$t/manifest" && \
	chmod 0400 "$$t/llvmpipe.foz" "$$t/llvmpipe_idx.foz" "$$t/manifest" && chmod 0500 "$$t" && \
	mv "$$t" "$(SEED_DIR)/mesa" && chmod "$$m" "$(SEED_DIR)" && chmod a-w "$(SEED_DIR)" && cat "$(SEED_DIR)/mesa/manifest"

.PHONY: all test fuzz libfuzzer e2e seed seed-mesa test_ka
