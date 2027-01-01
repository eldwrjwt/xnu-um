# hostfs host-side tests. SPDX-License-Identifier: BSD-2-Clause-Patent
# make            native (x86_64) build + run
# make aarch64    static aarch64 build (run with qemu-aarch64 or tools/vmrun.sh)
R      ?= ../..
B      ?= /tmp/xnu-um-hostfs/build
SRC     = $(R)/host/dev/hostfs/hostfs.c $(R)/host/dev/hostfs/hostfs_util.c \
          $(R)/include/um/hostops.h $(wildcard $(R)/host/dev/hostfs/hostfs*.h)
# -I host/user/fast: hostfs.c includes "inproc.h"
CFLAGS  = -std=c11 -O2 -g -Wall -Wextra -Werror -D_FILE_OFFSET_BITS=64 -I$(R)/include -I$(R)/host/user/fast -I$(R)/host/dev/hostfs -I$(R)/host/core
CC     ?= cc
XCC    ?= aarch64-linux-gnu-gcc

all: run

$(B)/x86_64/test_pure: test_pure.c $(SRC)
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -o $@ test_pure.c $(R)/host/dev/hostfs/hostfs_util.c
$(B)/x86_64/test_hostfs: test_hostfs.c $(SRC)
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -pthread -o $@ test_hostfs.c $(filter %.c,$(SRC))
$(B)/aarch64/test_pure: test_pure.c $(SRC)
	mkdir -p $(dir $@); $(XCC) $(CFLAGS) -static -o $@ test_pure.c $(R)/host/dev/hostfs/hostfs_util.c
$(B)/aarch64/test_hostfs: test_hostfs.c $(SRC)
	mkdir -p $(dir $@); $(XCC) $(CFLAGS) -static -pthread -o $@ test_hostfs.c $(filter %.c,$(SRC))

# the fd reserve: exact handle fd count, ENFILE at the cap, the reserve stays free, recovery (needs a hard
# RLIMIT_NOFILE >= 5000, else that part reports SKIP)
$(B)/x86_64/test_fdres: test_fdres.c $(SRC)
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -pthread -o $@ test_fdres.c $(filter %.c,$(SRC))

# a host read that fails after some bytes fails the call (never a short count, which callers zero-fill);
# the fault hook exists only with -DHOSTFS_TEST_FAULT, i.e. only in this test binary
$(B)/x86_64/test_rdfault: test_rdfault.c $(SRC)
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -DHOSTFS_TEST_FAULT -pthread -o $@ test_rdfault.c $(filter %.c,$(SRC))

# a regular file keeps one fd
$(B)/x86_64/test_fdone: test_fdone.c $(SRC)
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -pthread -o $@ test_fdone.c $(filter %.c,$(SRC))

# copy-up calls under a storm of signals (host/core/um_sighold.h); needs an overlay mount: run cpup.sh, not `make run`.
# test_cpup_off is the same without the hold (shows what the host does)
$(B)/x86_64/test_cpup: test_cpup.c $(SRC) $(R)/host/core/um_sighold.h
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -pthread -o $@ test_cpup.c $(filter %.c,$(SRC))
$(B)/x86_64/test_cpup_off: test_cpup.c $(SRC) $(R)/host/core/um_sighold.h
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -DUM_SIGHOLD_TEST_OFF -pthread -o $@ test_cpup.c $(filter %.c,$(SRC))

# owner, mode and flags of symbolic links
$(B)/x86_64/test_linkmeta: test_linkmeta.c $(SRC)
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -pthread -o $@ test_linkmeta.c $(filter %.c,$(SRC))

# large xattrs of a file whose names come and go at the same time
$(B)/x86_64/test_lastname: test_lastname.c $(SRC)
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -pthread -o $@ test_lastname.c $(filter %.c,$(SRC))

# large xattrs of files with two names in the lower layer of an overlay
$(B)/x86_64/test_lowstore: test_lowstore.c $(SRC)
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -pthread -o $@ test_lowstore.c $(filter %.c,$(SRC))

# what a private mapping shows after another descriptor wrote the file: plain, and in an overlay's lower layer
$(B)/x86_64/test_privstale: test_privstale.c
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -o $@ test_privstale.c

# many writers in one folder: files per second against the folder's size; by hand, not part of `make run`
$(B)/x86_64/bench_names: bench_names.c $(SRC)
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -pthread -o $@ bench_names.c $(filter %.c,$(SRC))

$(B)/x86_64/hfsls: hfsls.c $(SRC)
	mkdir -p $(dir $@); $(CC) $(CFLAGS) -pthread -o $@ hfsls.c $(filter %.c,$(SRC))

native: $(B)/x86_64/test_pure $(B)/x86_64/test_hostfs $(B)/x86_64/test_fdres $(B)/x86_64/test_rdfault $(B)/x86_64/test_fdone $(B)/x86_64/test_linkmeta $(B)/x86_64/test_lastname $(B)/x86_64/test_lowstore $(B)/x86_64/test_privstale $(B)/x86_64/hfsls
aarch64: $(B)/aarch64/test_pure $(B)/aarch64/test_hostfs

run: native
	$(B)/x86_64/test_pure
	$(B)/x86_64/test_hostfs $(TESTDIR)
	$(B)/x86_64/test_fdres $(or $(TESTDIR),/tmp)
	$(B)/x86_64/test_rdfault $(or $(TESTDIR),/tmp)
	$(B)/x86_64/test_fdone $(or $(TESTDIR),/tmp)
	bash linkmeta.sh $(B)/x86_64/test_linkmeta $(or $(TESTDIR),/tmp)
	bash linkmeta.sh $(B)/x86_64/test_lastname $(or $(TESTDIR),/tmp)
	bash lowstore.sh $(B)/x86_64/test_lowstore $(or $(TESTDIR),/tmp)
	bash privstale.sh $(B)/x86_64/test_privstale $(or $(TESTDIR),/tmp)
	python3 -I test_import.py $(B)/x86_64/hfsls $(R)/tools/hostfs-import $(or $(TESTDIR),/tmp)
	bash sealed.sh $(abspath $(R)) $(abspath $(B)) $(or $(TESTDIR),/tmp)

# the fast listing path on a sealed export, XNU_UM_HOSTFS_FASTLIST off and on (needs gcov; see sealed.sh)
sealed:
	bash sealed.sh $(abspath $(R)) $(abspath $(B)) $(or $(TESTDIR),/tmp)

run-aarch64: aarch64
	qemu-aarch64 -cpu max $(B)/aarch64/test_pure
	qemu-aarch64 -cpu max $(B)/aarch64/test_hostfs $(TESTDIR)

# guest-side check (boots the kernel; needs docker and xnu-um-dev): read-only workloads write nothing to the host,
# written pages are not written back twice, F_GETPATH through hostfs and devfs. KERNEL=/HOSTBIN= absolute paths.
guest:
	./guest/run.sh

clean:
	rm -rf $(B)
.PHONY: all native aarch64 run run-aarch64 sealed guest clean
