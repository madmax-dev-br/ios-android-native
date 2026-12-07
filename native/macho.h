// Mach-O definitions used by the native loader (subset of Apple's public <mach-o/loader.h>,
// <mach-o/fixup-chains.h> and <mach-o/fat.h>, written from the published layouts).
#pragma once
#include <stdint.h>

#define MH_MAGIC_64 0xfeedfacfu
#define FAT_MAGIC 0xcafebabeu
#define FAT_MAGIC_64 0xcafebabfu
#define MH_EXECUTE 0x2
#define MH_DYLIB 0x6

#define CPU_TYPE_ARM64 0x0100000c
#define CPU_SUBTYPE_MASK 0x00ffffff
#define CPU_SUBTYPE_ARM64E 2

#define LC_SEGMENT_64 0x19
#define LC_SYMTAB 0x2
#define LC_DYSYMTAB 0xb
#define LC_LOAD_DYLIB 0xc
#define LC_ID_DYLIB 0xd
#define LC_LOAD_WEAK_DYLIB 0x80000018
#define LC_REEXPORT_DYLIB 0x8000001f
#define LC_LAZY_LOAD_DYLIB 0x20
#define LC_LOAD_UPWARD_DYLIB 0x80000023
#define LC_DYLD_INFO 0x22
#define LC_DYLD_INFO_ONLY 0x80000022
#define LC_MAIN 0x80000028
#define LC_ENCRYPTION_INFO_64 0x2c
#define LC_DYLD_EXPORTS_TRIE 0x80000033
#define LC_DYLD_CHAINED_FIXUPS 0x80000034
#define LC_BUILD_VERSION 0x32
#define LC_VERSION_MIN_IPHONEOS 0x25

#define S_ZEROFILL 0x1
#define S_MOD_INIT_FUNC_POINTERS 0x9
#define S_THREAD_LOCAL_REGULAR 0x11
#define S_THREAD_LOCAL_ZEROFILL 0x12
#define S_THREAD_LOCAL_VARIABLES 0x13
#define S_INIT_FUNC_OFFSETS 0x16

#define PLATFORM_IOS 2
#define PLATFORM_IOSSIMULATOR 7

struct mach_header_64 { uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved; };
struct load_command { uint32_t cmd, cmdsize; };
struct segment_command_64 {
  uint32_t cmd, cmdsize; char segname[16];
  uint64_t vmaddr, vmsize, fileoff, filesize;
  int32_t maxprot, initprot; uint32_t nsects, flags;
};
struct section_64 {
  char sectname[16], segname[16];
  uint64_t addr, size; uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};
struct dylib_command { uint32_t cmd, cmdsize, name_off, timestamp, current_version, compat_version; };
struct entry_point_command { uint32_t cmd, cmdsize; uint64_t entryoff, stacksize; };
struct linkedit_data_command { uint32_t cmd, cmdsize, dataoff, datasize; };
struct encryption_info_command_64 { uint32_t cmd, cmdsize, cryptoff, cryptsize, cryptid, pad; };
struct dyld_info_command {
  uint32_t cmd, cmdsize, rebase_off, rebase_size, bind_off, bind_size, weak_bind_off, weak_bind_size,
           lazy_bind_off, lazy_bind_size, export_off, export_size;
};
struct build_version_command { uint32_t cmd, cmdsize, platform, minos, sdk, ntools; };
struct fat_header { uint32_t magic, nfat_arch; };
struct fat_arch { uint32_t cputype, cpusubtype, offset, size, align; };            // big-endian on disk
struct fat_arch_64 { uint32_t cputype, cpusubtype; uint64_t offset, size; uint32_t align, reserved; };

// chained fixups
struct dyld_chained_fixups_header {
  uint32_t fixups_version, starts_offset, imports_offset, symbols_offset, imports_count, imports_format, symbols_format;
};
struct dyld_chained_starts_in_segment {
  uint32_t size; uint16_t page_size, pointer_format; uint64_t segment_offset; uint32_t max_valid_pointer;
  uint16_t page_count, page_start[1];
};
#define DYLD_CHAINED_PTR_START_NONE 0xFFFF
#define DYLD_CHAINED_PTR_ARM64E 1
#define DYLD_CHAINED_PTR_64 2
#define DYLD_CHAINED_PTR_64_OFFSET 6
#define DYLD_CHAINED_PTR_ARM64E_USERLAND 9
#define DYLD_CHAINED_PTR_ARM64E_USERLAND24 12
#define DYLD_CHAINED_IMPORT 1
#define DYLD_CHAINED_IMPORT_ADDEND 2
#define DYLD_CHAINED_IMPORT_ADDEND64 3

// dyld info opcodes
#define REBASE_TYPE_POINTER 1
#define REBASE_OPCODE_MASK 0xF0
#define REBASE_IMMEDIATE_MASK 0x0F
#define REBASE_OPCODE_DONE 0x00
#define REBASE_OPCODE_SET_TYPE_IMM 0x10
#define REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB 0x20
#define REBASE_OPCODE_ADD_ADDR_ULEB 0x30
#define REBASE_OPCODE_ADD_ADDR_IMM_SCALED 0x40
#define REBASE_OPCODE_DO_REBASE_IMM_TIMES 0x50
#define REBASE_OPCODE_DO_REBASE_ULEB_TIMES 0x60
#define REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB 0x70
#define REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB 0x80
#define BIND_OPCODE_MASK 0xF0
#define BIND_IMMEDIATE_MASK 0x0F
#define BIND_OPCODE_DONE 0x00
#define BIND_OPCODE_SET_DYLIB_ORDINAL_IMM 0x10
#define BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB 0x20
#define BIND_OPCODE_SET_DYLIB_SPECIAL_IMM 0x30
#define BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM 0x40
#define BIND_OPCODE_SET_TYPE_IMM 0x50
#define BIND_OPCODE_SET_ADDEND_SLEB 0x60
#define BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB 0x70
#define BIND_OPCODE_ADD_ADDR_ULEB 0x80
#define BIND_OPCODE_DO_BIND 0x90
#define BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB 0xA0
#define BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED 0xB0
#define BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB 0xC0
#define BIND_OPCODE_THREADED 0xD0
#define BIND_SYMBOL_FLAGS_WEAK_IMPORT 0x1
