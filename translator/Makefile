# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# Makefile: a64run. Output: the current directory (a64run, map, o/). Normally started by build.sh, inside the build container.
#   T=static  the product: one static x86_64 macOS program without dyld, libSystem and libc++.dylib (default)
#   T=linux   the same translator as a Linux program, with src/host_linux.c in the kernel's place: for tests/ only
#   TEST=1    only with T=static, never in a candidate, an image or a release:
#             A64_FIRST_DIES  one line on the console when a program dies by a signal or ends itself by one
#             A64_SAY_TIME    each program says on the console how long it has translated
#             A64_MAP_TEST    with root's empty file "map-test" in the folder of saved translations they run in place instead of being copied
#             WORKER=0u       the helper's worker keeps root's number: the static program can not ask whether another number is free.
#   SAVED=    1: with saved translations and their helper (default for linux and with TEST=1). 0: without, src/nosave.c takes the place of save.c and help.c (default for
#             the product, which does not link with 1: docs/AOT.md, last section)
#   PAGES=    empty: guest addresses are host addresses, the product. 1: a64_config can name a table (src/pages.h; the engine with engine/pages.patch), for tests/pages.
#             same: every access goes through a table that changes no address, to measure what the lookup costs. No store of saved translations fits it.
#   ND=       with the engine's own assertions (default for linux); static is built with -DNDEBUG
# The compiler puts paths into assertions and file names into objects, so the folders keep these names in every build:
DYN ?= /dyn
SRC ?= /src
AS = /as
THR ?= /thr
INCL ?= /inc
BOOST ?= /boost
ZLIB ?= /zlib
HDR ?= /hdr
CXXABI ?= /cxxabi
# DYN: engine/apply.sh's output. AS, THR: static/as, static/thr.  (AS with "=": make has a value of its own for this name, and "?=" would keep that.) INCL: include. The rest: ext/unpack.sh's output.
T ?= static
TEST ?= 0
SAVED ?= $(if $(filter linux,$(T))$(filter 1,$(TEST)),1,0)
save := $(if $(filter 1,$(SAVED)),save help,nosave)
LD64 ?= /opt/unixnu-linux/CommandLineTools/usr/bin/ld

D := $(DYN)/src/dynarmic
E := $(DYN)/externals

common := backend/block_range_information backend/exception_handler_posix common/crypto/aes common/crypto/crc32 common/crypto/qarma \
 common/crypto/sm4 common/fp/fused $(addprefix common/fp/op/,FPCompare FPConvert FPMulAdd FPRecipEstimate FPRecipExponent \
 FPRecipStepFused FPRoundInt FPRSqrtEstimate FPRSqrtStepFused FPToFixed) common/fp/process_exception common/fp/process_nan \
 common/fp/unpacked common/llvm_disassemble common/math_util common/memory_pool common/u128 \
 common/spin_lock_x64 common/x64_disassemble frontend/A32/a32_types frontend/A64/a64_types frontend/imm \
 $(addprefix ir/,basic_block ir_emitter location_descriptor microinstruction opcodes type value) \
 $(addprefix ir/opt/,constant_propagation_pass dead_code_elimination_pass identity_removal_pass naming_pass polyfill_pass \
 verification_pass a64_callback_config_pass a64_get_set_elimination_pass a64_merge_interpret_blocks a64_stub_link_pass) \
 frontend/A64/a64_ir_emitter frontend/A64/a64_location_descriptor frontend/A64/translate/a64_translate
impl := $(patsubst $(D)/%.cpp,%,$(wildcard $(D)/frontend/A64/translate/impl/*.cpp))
x64 := $(filter-out backend/x64/a32_% backend/x64/exception_handler_windows,$(patsubst $(D)/%.cpp,%,$(wildcard $(D)/backend/x64/*.cpp)))
dyn := $(common) $(impl) $(x64)
zyd := $(patsubst $(E)/%.c,%,$(wildcard $(E)/zydis/src/*.c)) $(addprefix zycore/src/,Allocator Bitset Format List String Vector Zycore API/Memory)

DEF := -DXBYAK_STRICT_CHECK_MEM_REG_SIZE=0 -DFMT_USE_USER_DEFINED_LITERALS=1 -DDYNARMIC_ENABLE_CPU_FEATURE_DETECTION=1 \
 -DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD
INC := -I$(DYN)/src -isystem $(BOOST) -isystem $(E)/fmt/include -isystem $(E)/mcl/include -isystem $(E)/robin-map/include \
 -isystem $(E)/xbyak -isystem $(E)/xbyak/xbyak -isystem $(E)/zydis/include -isystem $(E)/zycore/include
DEP = -MMD -MP

ifeq ($(T),linux)
CC := clang-19
CXX := clang-19
OPT := -O2 -g1 -fno-strict-aliasing -fbracket-depth=1024
ours_c := run prof proc mem sig $(save) macho arm host_linux region place
own :=
LINK = clang++-19 -pthread -Wl,--build-id=sha1 -o $@ $^
else ifeq ($(T),static)
mac := clang-19 -target x86_64-apple-macos26.0
all := -fno-stack-protector -D_FORTIFY_SOURCE=0 -femulated-tls -fvisibility=hidden -g0
# After the compiler's own headers, so that its stdint.h, limits.h and stddef.h come first, as with an SDK.
late := -nostdlibinc -idirafter $(INCL) -idirafter $(HDR)/c
CC := $(mac) $(late) $(all)
CXX := $(mac) -nostdinc++ -isystem $(HDR)/cxx -isystem $(CXXABI) $(late) -D_LIBCPP_ABI_VERSION=1 -D_LIBCPP_ABI_NAMESPACE=__1 \
 -D_LIBCPP_HARDENING_MODE_DEFAULT=_LIBCPP_HARDENING_MODE_NONE -D_LIBCPP_PSTL_BACKEND_SERIAL -D_LIBCPP_DISABLE_AVAILABILITY \
 -DFMT_USE_LOCALE=0 -fno-exceptions -fno-rtti -include $(AS)/spre.h $(all)
OPT := $(if $(filter 1,$(TEST)),-DA64_FIRST_DIES -DA64_SAY_TIME -DA64_MAP_TEST) -O2 -fno-strict-aliasing -fbracket-depth=1024
ND ?= -DNDEBUG
ours_c := run proc mem sig $(save) macho arm region place
own := $(addprefix o/as/,st.o slibc.o ssave.o shost.o entry.o scxx.o) $(addprefix o/lib/,string.o memory.o hash.o algorithm.o scalbn.o ldexp.o)
# The 4 GiB at zero: XNU then gives this process nothing below 4 GiB, by hand too, as an arm64 process. Swift takes a pointer below that for "nothing there".
LINK = $(LD64) -arch x86_64 -platform_version macos 26.0 26.0 -static -pie -e start -pagezero_size 0x100000000 -image_base 0x100000000 -dead_strip -map map -o $@ $^
else
$(error T is static or linux)
endif

ifneq ($(PAGES),)
ours_c += pages
OPT += -DA64_PAGES $(if $(filter same,$(PAGES)),-DA64_PAGES_SAME)
endif

obj := $(addprefix o/dyn/,$(addsuffix .o,$(dyn))) $(addprefix o/ext/,$(addsuffix .o,$(zyd) mcl/src/assert fmt/src/format)) \
 $(addprefix o/our/,$(addsuffix .o,$(ours_c) engine_dyn soft guard call))

a64run: $(obj) $(own)
	$(LINK)

o/dyn/%.o: $(D)/%.cpp
	@mkdir -p $(@D)
	$(CXX) -std=c++20 $(OPT) $(DEF) $(ND) $(INC) $(DEP) -Wall -Wno-unused-function -c $< -o $@
o/ext/%.o: $(E)/%.c
	@mkdir -p $(@D)
	$(CC) -O2 $(DEF) $(DEP) -isystem $(E)/zydis/include -isystem $(E)/zycore/include -I$(E)/zydis/src -c $< -o $@
o/ext/%.o: $(E)/%.cpp
	@mkdir -p $(@D)
	$(CXX) -std=c++20 $(OPT) $(DEF) $(INC) $(DEP) -c $< -o $@
o/ext/%.o: $(E)/%.cc
	@mkdir -p $(@D)
	$(CXX) -std=c++20 $(OPT) $(DEF) $(INC) $(DEP) -c $< -o $@
o/our/%.o: $(SRC)/%.c
	@mkdir -p $(@D)
	$(CC) -std=gnu17 $(OPT) $(DEP) -Wall -Wextra -c $< -o $@
o/our/%.o: $(SRC)/%.cc
	@mkdir -p $(@D)
	$(CXX) -std=c++20 $(OPT) $(DEF) $(INC) $(DEP) -Wall -Wextra -c $< -o $@
o/our/%.o: $(SRC)/%.S
	@mkdir -p $(@D)
	$(CC) -c $< -o $@

ifeq ($(T),static)
# Our own files know that they are in the static program: the app sandbox's one entry (entry.c).
# run.c's and help.c's fork and thread end go through slibc.c, which has locks and destructors of its own.
$(addprefix o/our/,$(addsuffix .o,$(ours_c))): override OPT += -DA64_STATIC
o/our/run.o: override OPT += -Dfork=as_fork -Dpthread_exit=as_thread_exit
o/our/help.o: override OPT += -Dfork=as_fork $(if $(filter 1,$(TEST)),-DWORKER=0u)

o/as/st.o: $(THR)/st.c
	@mkdir -p $(@D)
	$(CC) -std=gnu11 -O2 -fno-builtin -ffreestanding -Wall -Wextra -c $< -o $@
o/as/slibc.o: $(AS)/slibc.c
	@mkdir -p $(@D)
	$(CC) -std=gnu17 -O2 -fno-builtin -Wall -Wextra -Wno-c23-extensions -c $< -o $@
o/as/ssave.o: $(AS)/ssave.c
	@mkdir -p $(@D)
	$(CC) -std=gnu17 -O2 -fno-builtin -Wall -Wextra -c $< -o $@
o/as/shost.o: $(AS)/shost.c
	@mkdir -p $(@D)
	$(CC) -std=gnu17 -O2 -I$(SRC) -I$(AS) -Wall -Wextra -c $< -o $@
o/as/entry.o: $(AS)/entry.c
	@mkdir -p $(@D)
	$(CC) -std=gnu17 -O2 -DA64_STATIC -I$(SRC) -I$(AS) -Wall -Wextra -c $< -o $@
o/as/scxx.o: $(AS)/scxx.cc
	@mkdir -p $(@D)
	$(CXX) -std=c++20 -O2 -Wall -Wextra -c $< -o $@
o/lib/%.o: $(ZLIB)/libcxx/src/%.cpp
	@mkdir -p $(@D)
	$(CXX) -std=c++23 -O2 -D_LIBCPP_BUILDING_LIBRARY -I$(ZLIB)/libcxx/src -c $< -o $@
o/lib/%.o: $(ZLIB)/libc/musl/src/math/%.c
	@mkdir -p $(@D)
	$(CC) -std=gnu11 -O2 -fno-builtin -c $< -o $@
endif

-include $(shell find o -name '*.d' 2>/dev/null)
