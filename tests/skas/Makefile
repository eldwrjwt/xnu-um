# SPDX-License-Identifier: BSD-2-Clause-Patent
# SKAS engine tests (x86_64, native). Run inside xnu-um-dev with ptrace allowed:
#   docker run --rm --cap-add SYS_PTRACE --security-opt seccomp=unconfined \
#     -v $WORK:/k -w /k/xnu-um/tests/skas xnu-um-dev make check
ARCH  ?= $(shell uname -m)
SKAS   = ../../host/user/skas
BUILD ?= $(CURDIR)/build/$(ARCH)
CC    ?= cc
INC    = -I../../include -I$(SKAS) -I$(SKAS)/x86_64 -I../../host/user/sysrw
CFLAGS = -O2 -g -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread $(INC)
LIB    = $(SKAS)/build/$(ARCH)/libumskas.a

all: $(BUILD)/skas_test $(BUILD)/unit_test $(BUILD)/probe_x86_64 $(BUILD)/fp_test $(BUILD)/lifecycle_bench $(BUILD)/stress_test $(BUILD)/discard_bench $(BUILD)/dax_test $(BUILD)/iso_test $(BUILD)/slide_test $(BUILD)/gpu_test $(BUILD)/fault_bench $(BUILD)/pt_test $(BUILD)/kobj_bench $(BUILD)/sys_bench $(BUILD)/nm_test $(BUILD)/track_test $(BUILD)/mt_fault_bench $(BUILD)/nat_test $(BUILD)/as2_test $(BUILD)/slice_test $(BUILD)/dqrace_test $(BUILD)/dx1_test $(BUILD)/pool_test $(BUILD)/bf_test
# skas_test alone links the engine with its TEST ONLY hooks (UM_SKAS_TEST_HOOKS; never in xnu-um)
TLIB   = $(SKAS)/build/$(ARCH)/libumskas-test.a
$(LIB): FORCE
	$(MAKE) -C $(SKAS) CC=$(CC)
$(TLIB): $(LIB)
	$(MAKE) -C $(SKAS) CC=$(CC) test
FORCE:
# P-DQ1 queue-flush race (26 Dec): TEST ONLY hook (flush hold), libumskas-test.a
$(BUILD)/dqrace_blob.bin: dqrace_blob_x86_64.S
	@mkdir -p $(BUILD)
	$(CC) -c $< -o $(BUILD)/dqrace_blob.o
	objcopy -O binary -j .text $(BUILD)/dqrace_blob.o $@
$(BUILD)/dqrace_test: dqrace_test.c $(BUILD)/dqrace_blob.bin $(TLIB)
	$(CC) $(CFLAGS) -DUM_SKAS_TEST_HOOKS -DDQBLOB_PATH='"$(BUILD)/dqrace_blob.bin"' $< $(TLIB) -lpthread -o $@
dqrace: $(BUILD)/dqrace_test
$(BUILD)/blob.bin: darwin_blob_x86_64.S
	@mkdir -p $(BUILD)
	$(CC) -c $< -o $(BUILD)/blob.o
	objcopy -O binary -j .text $(BUILD)/blob.o $@
$(BUILD)/skas_test: skas_test.c $(BUILD)/blob.bin $(TLIB)
	$(CC) $(CFLAGS) -DUM_SKAS_TEST_HOOKS -DBLOB_PATH='"$(BUILD)/blob.bin"' $< $(TLIB) -o $@
$(BUILD)/fp_blob.bin: fp_blob_x86_64.S
	@mkdir -p $(BUILD)
	$(CC) -c $< -o $(BUILD)/fp_blob.o
	objcopy -O binary -j .text $(BUILD)/fp_blob.o $@
$(BUILD)/fp_test: fp_test.c $(BUILD)/fp_blob.bin $(LIB)
	$(CC) $(CFLAGS) -DFPBLOB_PATH='"$(BUILD)/fp_blob.bin"' $< $(LIB) -o $@
$(BUILD)/stress_blob.bin: stress_blob_x86_64.S
	@mkdir -p $(BUILD)
	$(CC) -c $< -o $(BUILD)/stress_blob.o
	objcopy -O binary -j .text $(BUILD)/stress_blob.o $@
$(BUILD)/discard_bench: discard_bench.c
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/stress_test: stress_test.c $(BUILD)/stress_blob.bin $(LIB)
	$(CC) $(CFLAGS) -DSBLOB_PATH='"$(BUILD)/stress_blob.bin"' $< $(LIB) -o $@
$(BUILD)/pool_test: pool_test.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
$(BUILD)/lifecycle_bench: lifecycle_bench.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
$(BUILD)/iso_blob.bin: iso_blob_x86_64.S
	@mkdir -p $(BUILD)
	$(CC) -c $< -o $(BUILD)/iso_blob.o
	objcopy -O binary -j .text $(BUILD)/iso_blob.o $@
$(BUILD)/iso_test: iso_test.c $(BUILD)/iso_blob.bin $(LIB)
	$(CC) $(CFLAGS) -DISOBLOB_PATH='"$(BUILD)/iso_blob.bin"' $< $(LIB) -o $@
# RS_MMD test (P-MBX1): TEST ONLY hooks, like skas_test; built on request (make mmd), not part of all/check
$(BUILD)/mmd_blob.bin: mmd_blob_x86_64.S
	@mkdir -p $(BUILD)
	$(CC) -c $< -o $(BUILD)/mmd_blob.o
	objcopy -O binary -j .text $(BUILD)/mmd_blob.o $@
$(BUILD)/mmd_test: mmd_test.c $(BUILD)/mmd_blob.bin $(TLIB)
	$(CC) $(CFLAGS) -DUM_SKAS_TEST_HOOKS -DMMDBLOB_PATH='"$(BUILD)/mmd_blob.bin"' $< $(TLIB) -o $@
mmd: $(BUILD)/mmd_test
# forged-stop test (26 Dec): TEST ONLY hook (slot address), built on request (make fstop)
$(BUILD)/fstop_blob.bin: fstop_blob_x86_64.S
	@mkdir -p $(BUILD)
	$(CC) $(INC) -c $< -o $(BUILD)/fstop_blob.o
	objcopy -O binary -j .text $(BUILD)/fstop_blob.o $@
$(BUILD)/fstop_test: fstop_test.c $(BUILD)/fstop_blob.bin $(TLIB)
	$(CC) $(CFLAGS) -DUM_SKAS_TEST_HOOKS -DFSBLOB_PATH='"$(BUILD)/fstop_blob.bin"' $< $(TLIB) -o $@
fstop: $(BUILD)/fstop_test
# row C test (26 Dec): an honest task killed while in user mode; TEST ONLY hook (fail_next), built on request
$(BUILD)/rowc_test: rowc_test.c $(BUILD)/fstop_blob.bin $(TLIB)
	$(CC) $(CFLAGS) -DUM_SKAS_TEST_HOOKS -DFSBLOB_PATH='"$(BUILD)/fstop_blob.bin"' $< $(TLIB) -lpthread -o $@
rowc: $(BUILD)/rowc_test
$(BUILD)/slide_test: slide_test.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
$(BUILD)/gpu_test: gpu_test.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
$(BUILD)/nat_test: nat_test.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
$(BUILD)/track_test: track_test.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
$(BUILD)/fault_blob.bin: fault_blob_x86_64.S
	@mkdir -p $(BUILD)
	$(CC) -c $< -o $(BUILD)/fault_blob.o
	objcopy -O binary -j .text $(BUILD)/fault_blob.o $@
$(BUILD)/fault_bench: fault_bench.c $(BUILD)/fault_blob.bin $(LIB)
	$(CC) $(CFLAGS) -DFAULTBLOB_PATH='"$(BUILD)/fault_blob.bin"' $< $(LIB) -o $@
$(BUILD)/mt_fault_bench: mt_fault_bench.c $(BUILD)/fault_blob.bin $(LIB)
	$(CC) $(CFLAGS) -DFAULTBLOB_PATH='"$(BUILD)/fault_blob.bin"' $< $(LIB) -o $@
$(BUILD)/slice_test: slice_test.c $(BUILD)/fault_blob.bin $(LIB)
	$(CC) $(CFLAGS) -DFAULTBLOB_PATH='"$(BUILD)/fault_blob.bin"' $< $(LIB) -o $@
$(BUILD)/as2_test: as2_test.c $(BUILD)/fault_blob.bin $(LIB)
	$(CC) $(CFLAGS) -DFAULTBLOB_PATH='"$(BUILD)/fault_blob.bin"' $< $(LIB) -o $@
$(BUILD)/nm_blob.bin: nm_blob_x86_64.S
	@mkdir -p $(BUILD)
	$(CC) -c $< -o $(BUILD)/nm_blob.o
	objcopy -O binary -j .text $(BUILD)/nm_blob.o $@
$(BUILD)/nm_test: nm_test.c $(BUILD)/nm_blob.bin $(LIB)
	$(CC) $(CFLAGS) -DNMBLOB_PATH='"$(BUILD)/nm_blob.bin"' $< $(LIB) -o $@
$(BUILD)/pt_test: pt_test.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
$(BUILD)/kobj_bench: kobj_bench.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
$(BUILD)/sys_bench: sys_bench.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
# TEST ONLY hook (forced bad DAX open, UM_BOOTEXT_STUB_GONE): libumskas-test.a
# P-DX1 (28 Dec): a DAX fd eviction never closes an fd an unsent op of the same batch names; plain engine
$(BUILD)/dx1_test: dx1_test.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
# P-BF1 (28 Dec): a failed queued batch lets no thread of the task run user code (TEST ONLY hooks: libumskas-test.a)
$(BUILD)/bf_test: bf_test.c $(TLIB)
	$(CC) $(CFLAGS) -DUM_SKAS_TEST_HOOKS $< $(TLIB) -lpthread -o $@
$(BUILD)/dax_test: dax_test.c $(TLIB)
	$(CC) $(CFLAGS) -DUM_SKAS_TEST_HOOKS $< $(TLIB) -lpthread -o $@
$(BUILD)/unit_test: unit_test.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
$(BUILD)/probe_x86_64: probe_x86_64.c
	$(CC) $(CFLAGS) $< -o $@
check: all
	$(BUILD)/unit_test
	$(BUILD)/skas_test precise mailbox
	cd $(BUILD) && ./dax_test
	cd $(BUILD) && ./dx1_test
	cd $(BUILD) && XNU_UM_SKAS_RUN=ring ./dx1_test
	XNU_UM_SKAS_RUN=ring XNU_UM_SKAS_PTTRIM=0 $(BUILD)/bf_test
	XNU_UM_SKAS_RUN=ring XNU_UM_SKAS_PTTRIM=0 XNU_UM_SKAS_NM=1 $(BUILD)/bf_test
	$(BUILD)/slide_test
	$(BUILD)/gpu_test
	$(BUILD)/nat_test
	# P-G7 window write tracking (userfaultfd WP_ASYNC; 77 = skipped), both mm-op paths and both run modes
	$(BUILD)/track_test mailbox
	$(BUILD)/track_test ptrace
	XNU_UM_SKAS_RUN=ring $(BUILD)/track_test mailbox
	$(BUILD)/fp_test precise keep 8000
	$(BUILD)/fp_test heuristic keep 8000
	XNU_UM_SKAS_CHECK=1 $(BUILD)/stress_test 4 8 4 1000
	$(BUILD)/skas_test precise mailbox ring 20000 sspin=5000
	$(BUILD)/iso_test
	$(BUILD)/iso_test ring spin=20000 sspin=20000
	XNU_UM_SKAS_RUN=ring $(BUILD)/stress_test 8 1 4 2000
	XNU_UM_SKAS_RUN=ring $(BUILD)/stress_test 4 2 4 1000
	$(BUILD)/fault_bench ring spin=5000 sspin=5000 pages=2048
	# P-PERF3 queueing is on by default in ring + mailbox mode; the same runs with it off
	XNU_UM_SKAS_DEFER=0 $(BUILD)/skas_test precise mailbox ring 20000 sspin=5000
	XNU_UM_SKAS_DEFER=0 $(BUILD)/iso_test ring spin=20000 sspin=20000
	XNU_UM_SKAS_RUN=ring XNU_UM_SKAS_DEFER=0 $(BUILD)/stress_test 8 1 4 2000
	XNU_UM_SKAS_RUN=ring XNU_UM_SKAS_DEFER=0 $(BUILD)/stress_test 4 2 4 1000
	XNU_UM_SKAS_DEFER=0 $(BUILD)/fault_bench ring spin=5000 sspin=5000 pages=2048
	# P-DQ1: a resume during a queue flush waits for its ops (TEST ONLY flush hold; n/a with queueing off)
	$(BUILD)/dqrace_test 100 5000
	XNU_UM_SKAS_DEFER=0 $(BUILD)/dqrace_test 10 2000
	# P-PT1 page-table trim (on by default, 10 s): explicit trims (both run modes), background trims every 10 ms under
	# churn, and a run with it off
	$(BUILD)/pt_test
	XNU_UM_SKAS_RUN=ring $(BUILD)/pt_test
	XNU_UM_SKAS_RUN=ring XNU_UM_SKAS_PTTRIM=0.01 $(BUILD)/stress_test 8 1 4 2000
	XNU_UM_SKAS_RUN=ring XNU_UM_SKAS_PTTRIM=0.01 $(BUILD)/stress_test 4 2 4 1000
	XNU_UM_SKAS_PTTRIM=0.01 $(BUILD)/stress_test 4 2 4 1000
	XNU_UM_SKAS_PTTRIM=0.01 $(BUILD)/skas_test precise mailbox ring 20000 sspin=5000
	XNU_UM_SKAS_RUN=ring XNU_UM_SKAS_PTTRIM=0 $(BUILD)/stress_test 8 1 4 2000
	XNU_UM_SKAS_RUN=ring XNU_UM_SKAS_PTTRIM=0.01 XNU_UM_SKAS_PTEVICT=0.02 $(BUILD)/stress_test 8 1 4 2000
	XNU_UM_SKAS_PTTRIM=0.01 XNU_UM_SKAS_PTEVICT=0.02 $(BUILD)/stress_test 4 2 4 1000
	XNU_UM_SKAS_PTTRIM=0.01 XNU_UM_SKAS_PTEVICT=0.02 $(BUILD)/skas_test precise mailbox ring 20000 sspin=5000
	# N:M ring uthreads (opt-in XNU_UM_SKAS_NM=1; 0 = one stub thread per uthread): 16 and 40 uthreads of one
	# task on 3 vCPUs, the same 1:1 and without the NAP hint, and the ring tests above that create, destroy and run
	# many uthreads, 1:1
	XNU_UM_SKAS_NM=0 $(BUILD)/nm_test 16 3 100000 mixed
	XNU_UM_SKAS_NM=1 XNU_UM_SKAS_NM_STEAL_US=0 $(BUILD)/nm_test 16 3 100000 keep
	XNU_UM_SKAS_NM=1 XNU_UM_SKAS_NM_STEAL_US=0 $(BUILD)/nm_test 40 3 100000 mixed
	XNU_UM_SKAS_NM=1 XNU_UM_SKAS_NM_STEAL_US=0 XNU_UM_SKAS_NAP=0 $(BUILD)/nm_test 16 3 100000 mixed
	XNU_UM_SKAS_NM=1 $(BUILD)/nm_test 16 3 100000 mixed
	XNU_UM_SKAS_NM=1 XNU_UM_SKAS_RUN=ring $(BUILD)/stress_test 4 8 4 1000
	XNU_UM_SKAS_NM=1 $(BUILD)/iso_test ring spin=20000 sspin=20000
	XNU_UM_SKAS_NM=0 $(BUILD)/skas_test precise mailbox ring 20000 sspin=5000
	XNU_UM_SKAS_NM=0 $(BUILD)/iso_test ring spin=20000 sspin=20000
	XNU_UM_SKAS_NM=0 XNU_UM_SKAS_RUN=ring $(BUILD)/stress_test 4 8 4 1000
	XNU_UM_SKAS_NM=0 XNU_UM_SKAS_RUN=ring XNU_UM_SKAS_CHECK=1 $(BUILD)/stress_test 8 4 4 1000 fork
	XNU_UM_SKAS_NM=0 XNU_UM_SKAS_RUN=ring $(BUILD)/pt_test
	# P-AS2 as_batch2 entry barrier: a sibling resumed inside the take-to-enter window (stalled 200 ms) sees the
	# batch's unmap; as_destroy waits for the call; the control run without the barrier must show the stale mapping
	XNU_UM_AS_DEFER=1 XNU_UM_AS2_TEST_STALL_US=200000 $(BUILD)/as2_test 3
	XNU_UM_AS_DEFER=check XNU_UM_AS2_TEST_STALL_US=200000 $(BUILD)/as2_test 3
	XNU_UM_AS_DEFER=1 XNU_UM_AS2_TEST_STALL_US=200000 XNU_UM_AS2_TEST_NOBARRIER=1 $(BUILD)/as2_test 3 control
	$(BUILD)/slice_test 300000; r=$$?; [ $$r = 0 ] || [ $$r = 77 ]
	$(BUILD)/slice_test 0
	# pool of ready address spaces: off after 8 failed refills in a row (fd limit), backoff 1 s .. 60 s, on again
	$(BUILD)/pool_test
clean:
	rm -rf $(CURDIR)/build
.PHONY: all check clean FORCE

# B5: the syscall rewrite; built on request
$(BUILD)/sysrw_blob.bin: sysrw_blob_x86_64.S
	@mkdir -p $(BUILD)
	$(CC) -c $< -o $(BUILD)/sysrw_blob.o
	objcopy -O binary -j .text $(BUILD)/sysrw_blob.o $@
$(BUILD)/sysrw_test: sysrw_test.c $(BUILD)/sysrw_blob.bin $(LIB)
	$(CC) $(CFLAGS) -DBLOB='"$(BUILD)/sysrw_blob.bin"' $< $(LIB) -o $@

$(BUILD)/liblink_test: liblink_test.c $(LIB)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
