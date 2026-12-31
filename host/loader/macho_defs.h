/*
 * Minimal Mach-O file format definitions used by the xnu-um host loader.
 * Written from the public Mach-O format description (values are format facts); no Apple
 * header is included so the host builds with plain glibc on Linux.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_MACHO_DEFS_H
#define UM_MACHO_DEFS_H
#include <stdint.h>

#define MH_MAGIC_64        0xfeedfacfu
#define FAT_MAGIC          0xcafebabeu   /* big-endian on disk */
#define FAT_MAGIC_64       0xcafebabfu

#define CPU_ARCH_ABI64     0x01000000
#define CPU_TYPE_X86_64    (7 | CPU_ARCH_ABI64)
#define CPU_TYPE_ARM64     (12 | CPU_ARCH_ABI64)
#define CPU_SUBTYPE_MASK   0x00ffffffu
#define CPU_SUBTYPE_ARM64E 2

#define MH_OBJECT      0x1
#define MH_EXECUTE     0x2
#define MH_PRELOAD     0x5
#define MH_DYLIB       0x6
#define MH_BUNDLE      0x8
#define MH_KEXT_BUNDLE 0xb
#define MH_FILESET     0xc

#define MH_PIE          0x200000u

#define LC_REQ_DYLD              0x80000000u
#define LC_SYMTAB                0x2
#define LC_UNIXTHREAD            0x5
#define LC_DYSYMTAB              0xb
#define LC_LOAD_DYLIB            0xc
#define LC_ID_DYLIB              0xd
#define LC_LOAD_WEAK_DYLIB       (0x18 | LC_REQ_DYLD)
#define LC_SEGMENT_64            0x19
#define LC_UUID                  0x1b
#define LC_REEXPORT_DYLIB        (0x1f | LC_REQ_DYLD)
#define LC_LAZY_LOAD_DYLIB       0x20
#define LC_DYLD_INFO             0x22
#define LC_DYLD_INFO_ONLY        (0x22 | LC_REQ_DYLD)
#define LC_LOAD_UPWARD_DYLIB     (0x23 | LC_REQ_DYLD)
#define LC_FUNCTION_STARTS       0x26
#define LC_MAIN                  (0x28 | LC_REQ_DYLD)
#define LC_SEGMENT_SPLIT_INFO    0x1e
#define LC_CODE_SIGNATURE        0x1d
#define LC_DATA_IN_CODE          0x29
#define LC_DYLD_EXPORTS_TRIE     (0x33 | LC_REQ_DYLD)
#define LC_DYLD_CHAINED_FIXUPS   (0x34 | LC_REQ_DYLD)
#define LC_FILESET_ENTRY         (0x35 | LC_REQ_DYLD)

struct mach_header_64 {
	uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};
struct load_command { uint32_t cmd, cmdsize; };
struct segment_command_64 {
	uint32_t cmd, cmdsize;
	char segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};
struct section_64 {
	char sectname[16], segname[16];
	uint64_t addr, size;
	uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};
#define S_ATTR_PURE_INSTRUCTIONS 0x80000000u
#define S_ATTR_SOME_INSTRUCTIONS 0x00000400u

#define SECTION_TYPE                  0x000000ffu
#define S_ZEROFILL                    0x1
#define S_MOD_INIT_FUNC_POINTERS      0x9
#define S_GB_ZEROFILL                 0xc
#define S_THREAD_LOCAL_ZEROFILL       0x12
#define S_INIT_FUNC_OFFSETS           0x16

#define VM_PROT_READ    1
#define VM_PROT_WRITE   2
#define VM_PROT_EXECUTE 4

struct symtab_command { uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize; };
struct dysymtab_command {
	uint32_t cmd, cmdsize;
	uint32_t ilocalsym, nlocalsym, iextdefsym, nextdefsym, iundefsym, nundefsym;
	uint32_t tocoff, ntoc, modtaboff, nmodtab, extrefsymoff, nextrefsyms;
	uint32_t indirectsymoff, nindirectsyms, extreloff, nextrel, locreloff, nlocrel;
};
struct dyld_info_command {
	uint32_t cmd, cmdsize;
	uint32_t rebase_off, rebase_size, bind_off, bind_size, weak_bind_off, weak_bind_size;
	uint32_t lazy_bind_off, lazy_bind_size, export_off, export_size;
};
struct linkedit_data_command { uint32_t cmd, cmdsize, dataoff, datasize; };
struct dylib_command { uint32_t cmd, cmdsize, name_offset, timestamp, current_version, compat_version; };
struct fileset_entry_command { uint32_t cmd, cmdsize; uint64_t vmaddr, fileoff; uint32_t entry_id, reserved; };
struct uuid_command { uint32_t cmd, cmdsize; uint8_t uuid[16]; };

struct nlist_64 { uint32_t n_strx; uint8_t n_type, n_sect; uint16_t n_desc; uint64_t n_value; };
#define N_STAB 0xe0
#define N_PEXT 0x10
#define N_TYPE 0x0e
#define N_EXT  0x01
#define N_UNDF 0x0
#define N_ABS  0x2
#define N_SECT 0xe
#define N_INDR 0xa
#define N_WEAK_REF 0x0040
#define GET_LIBRARY_ORDINAL(d) ((int)(((d) >> 8) & 0xff))
#define SELF_LIBRARY_ORDINAL   0x0
#define DYNAMIC_LOOKUP_ORDINAL 0xfe
#define EXECUTABLE_ORDINAL     0xff

/* relocation_info: r_address:32 | r_symbolnum:24, r_pcrel:1, r_length:2, r_extern:1, r_type:4 */
struct relocation_info { int32_t r_address; uint32_t r_info; };
#define R_SYMBOLNUM(i) ((i) & 0x00ffffffu)
#define R_PCREL(i)     (((i) >> 24) & 1u)
#define R_LENGTH(i)    (((i) >> 25) & 3u)
#define R_EXTERN(i)    (((i) >> 27) & 1u)
#define R_TYPE(i)      (((i) >> 28) & 0xfu)
#define R_SCATTERED    0x80000000u
#define R_ABS 0

enum { X86_64_RELOC_UNSIGNED, X86_64_RELOC_SIGNED, X86_64_RELOC_BRANCH, X86_64_RELOC_GOT_LOAD,
       X86_64_RELOC_GOT, X86_64_RELOC_SUBTRACTOR, X86_64_RELOC_SIGNED_1, X86_64_RELOC_SIGNED_2,
       X86_64_RELOC_SIGNED_4, X86_64_RELOC_TLV };
enum { ARM64_RELOC_UNSIGNED, ARM64_RELOC_SUBTRACTOR, ARM64_RELOC_BRANCH26, ARM64_RELOC_PAGE21,
       ARM64_RELOC_PAGEOFF12, ARM64_RELOC_GOT_LOAD_PAGE21, ARM64_RELOC_GOT_LOAD_PAGEOFF12,
       ARM64_RELOC_POINTER_TO_GOT, ARM64_RELOC_TLVP_LOAD_PAGE21, ARM64_RELOC_TLVP_LOAD_PAGEOFF12,
       ARM64_RELOC_ADDEND, ARM64_RELOC_AUTHENTICATED_POINTER };

/* dyld info opcodes */
#define REBASE_TYPE_POINTER         1
#define REBASE_TYPE_TEXT_ABSOLUTE32 2
#define REBASE_OPCODE_MASK 0xf0
#define REBASE_IMMEDIATE_MASK 0x0f
#define REBASE_OPCODE_DONE                               0x00
#define REBASE_OPCODE_SET_TYPE_IMM                       0x10
#define REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB        0x20
#define REBASE_OPCODE_ADD_ADDR_ULEB                      0x30
#define REBASE_OPCODE_ADD_ADDR_IMM_SCALED                0x40
#define REBASE_OPCODE_DO_REBASE_IMM_TIMES                0x50
#define REBASE_OPCODE_DO_REBASE_ULEB_TIMES               0x60
#define REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB            0x70
#define REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB 0x80

#define BIND_TYPE_POINTER 1
#define BIND_SPECIAL_DYLIB_SELF            0
#define BIND_SPECIAL_DYLIB_MAIN_EXECUTABLE (-1)
#define BIND_SPECIAL_DYLIB_FLAT_LOOKUP     (-2)
#define BIND_SPECIAL_DYLIB_WEAK_LOOKUP     (-3)
#define BIND_SYMBOL_FLAGS_WEAK_IMPORT         0x1
#define BIND_SYMBOL_FLAGS_NON_WEAK_DEFINITION 0x8
#define BIND_OPCODE_MASK      0xf0
#define BIND_IMMEDIATE_MASK   0x0f
#define BIND_OPCODE_DONE                             0x00
#define BIND_OPCODE_SET_DYLIB_ORDINAL_IMM            0x10
#define BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB           0x20
#define BIND_OPCODE_SET_DYLIB_SPECIAL_IMM            0x30
#define BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM    0x40
#define BIND_OPCODE_SET_TYPE_IMM                     0x50
#define BIND_OPCODE_SET_ADDEND_SLEB                  0x60
#define BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB      0x70
#define BIND_OPCODE_ADD_ADDR_ULEB                    0x80
#define BIND_OPCODE_DO_BIND                          0x90
#define BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB            0xa0
#define BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED      0xb0
#define BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB 0xc0
#define BIND_OPCODE_THREADED                         0xd0
#define BIND_SUBOPCODE_THREADED_SET_BIND_ORDINAL_TABLE_SIZE_ULEB 0x00
#define BIND_SUBOPCODE_THREADED_APPLY                            0x01

#define EXPORT_SYMBOL_FLAGS_KIND_MASK        0x03
#define EXPORT_SYMBOL_FLAGS_KIND_REGULAR     0x00
#define EXPORT_SYMBOL_FLAGS_KIND_THREAD_LOCAL 0x01
#define EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE    0x02
#define EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION  0x04
#define EXPORT_SYMBOL_FLAGS_REEXPORT         0x08
#define EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER 0x10

/* chained fixups (see dyld's mach-o/fixup-chains.h for the bitfield diagrams) */
struct dyld_chained_fixups_header {
	uint32_t fixups_version, starts_offset, imports_offset, symbols_offset;
	uint32_t imports_count, imports_format, symbols_format;
};
/* starts_in_image: uint32 seg_count; uint32 seg_info_offset[seg_count] */
/* starts_in_segment (packed, read field by field):
 *   uint32 size; uint16 page_size; uint16 pointer_format; uint64 segment_offset;
 *   uint32 max_valid_pointer; uint16 page_count; uint16 page_start[page_count] */
#define DYLD_CHAINED_PTR_START_NONE  0xffff
#define DYLD_CHAINED_PTR_START_MULTI 0x8000
#define DYLD_CHAINED_PTR_START_LAST  0x8000

enum {
	DYLD_CHAINED_PTR_ARM64E              = 1,
	DYLD_CHAINED_PTR_64                  = 2,
	DYLD_CHAINED_PTR_32                  = 3,
	DYLD_CHAINED_PTR_32_CACHE            = 4,
	DYLD_CHAINED_PTR_32_FIRMWARE         = 5,
	DYLD_CHAINED_PTR_64_OFFSET           = 6,
	DYLD_CHAINED_PTR_ARM64E_KERNEL       = 7,
	DYLD_CHAINED_PTR_64_KERNEL_CACHE     = 8,
	DYLD_CHAINED_PTR_ARM64E_USERLAND     = 9,
	DYLD_CHAINED_PTR_ARM64E_FIRMWARE     = 10,
	DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE = 11,
	DYLD_CHAINED_PTR_ARM64E_USERLAND24   = 12,
	DYLD_CHAINED_PTR_ARM64E_SHARED_CACHE = 13,
	DYLD_CHAINED_PTR_ARM64E_SEGMENTED    = 14,
};
enum { DYLD_CHAINED_IMPORT = 1, DYLD_CHAINED_IMPORT_ADDEND = 2, DYLD_CHAINED_IMPORT_ADDEND64 = 3 };

#endif
