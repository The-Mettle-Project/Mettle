#include "linker/riscv_link.h"

#include "codegen/binary/riscv_elf.h"
#include "linker/riscv_archive.h"
#include "linker/riscv_hosted.h"
#include "common.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RL_TEXT 0
#define RL_RODATA 1
#define RL_DATA 2
#define RL_BSS 3
#define RL_TDATA 4
#define RL_TBSS 5
#define RL_KINDS 6
#define RL_TLS_RESERVE 64u
#define RL_TLS_ALIGN_MAX 16u
#define RL_TLS_ENTRY "mettle_linux_tls_entry"
#define RL_PIE_ENTRY "mettle_linux_pie_entry"
#define RL_R_RELATIVE 3u
#define RL_R_GPREL_I 47u
#define RL_R_GPREL_S 48u
#define RL_GP_NAME "__global_pointer$"
#define RL_DYNAMIC_ENTRIES 6u
#define RL_SHARED_ENTRIES 22u
#define RL_SHT_INIT_ARRAY_TYPE 14u
#define RL_SHT_PREINIT_ARRAY_TYPE 16u
#define RL_R_JUMP_SLOT 5u
#define RL_PLT_ENTRY 16u
#define RL_GOT_RESERVED 2u
#define RL_NONE (-1)

#define RL_OPCODE_AUIPC 0x17u
#define RL_OPCODE_JALR 0x67u
#define RL_OPCODE_LOAD 0x03u
#define RL_OPCODE_OP_IMM 0x13u

#define RL_RANK_WEAK 0
#define RL_RANK_COMMON 1
#define RL_RANK_STRONG 2

#define RL_R_BRANCH 16u
#define RL_R_JAL 17u
#define RL_R_GOT_HI20 20u
#define RL_R_TLS_GOT_HI20 21u
#define RL_R_HI20 26u
#define RL_R_LO12_I 27u
#define RL_R_LO12_S 28u
#define RL_R_TPREL_HI20 29u
#define RL_R_TPREL_LO12_I 30u
#define RL_R_TPREL_LO12_S 31u
#define RL_R_TPREL_ADD 32u
#define RL_R_ADD8 33u
#define RL_R_ADD16 34u
#define RL_R_ADD32 35u
#define RL_R_ADD64 36u
#define RL_R_SUB8 37u
#define RL_R_SUB16 38u
#define RL_R_SUB32 39u
#define RL_R_SUB64 40u
#define RL_R_ALIGN 43u
#define RL_R_RVC_BRANCH 44u
#define RL_R_RVC_JUMP 45u
#define RL_R_RVC_LUI 46u
#define RL_R_RELAX 51u
#define RL_R_SUB6 52u
#define RL_R_SET6 53u
#define RL_R_SET8 54u
#define RL_R_SET16 55u
#define RL_R_SET32 56u
#define RL_R_32_PCREL 57u
#define RL_STT_COMMON 5u

typedef struct {
  uint64_t offset;
  size_t index;
} RlUpper;

typedef struct {
  const char *path;
  char *owned_path;
  unsigned char *data;
  size_t size;
  RiscvElfHeader header;
  RiscvElfSection *sections;
  size_t section_count;
  const char *section_names;
  size_t section_names_size;
  RiscvElfSymbol *symbols;
  size_t symbol_count;
  const char *strings;
  size_t strings_size;
  int *kind;
  uint64_t *placed;
  uint64_t *address;
  unsigned char *live;
  size_t *rela_of;
} RlObject;

typedef struct {
  const char *name;
  size_t object;
  size_t symbol;
  int rank;
  uint64_t common_size;
  uint64_t common_align;
  uint64_t common_offset;
} RlGlobal;

typedef struct {
  const char *path;
  unsigned char *data;
  size_t size;
  RiscvArchive index;
  uint64_t *taken;
  size_t taken_count;
} RlArchiveFile;

typedef struct {
  const char *name;
  int state;
} RlName;

typedef struct {
  uint64_t size;
  uint64_t alignment;
  uint64_t address;
  uint64_t file_offset;
  unsigned char *bytes;
} RlOutput;

typedef struct {
  const char *name;
  size_t object;
  size_t symbol;
  uint32_t string;
  uint32_t hash;
  int plt;
  int got;
  unsigned char bind;
  unsigned char type;
} RlDynName;

typedef struct {
  const char *path;
  unsigned char *data;
  size_t size;
  const char *soname;
  const char *strings;
  size_t strings_size;
  RiscvElfSymbol *symbols;
  size_t symbol_count;
  int needed;
  uint32_t string;
} RlLibrary;

typedef struct {
  RlObject *objects;
  size_t object_count;
  size_t object_capacity;
  RlArchiveFile *archives;
  size_t archive_count;
  int xlen;
  unsigned flags;
  const char *abi_from;
  uint64_t base;
  const char *entry;
  int strip;
  RlGlobal *globals;
  size_t global_capacity;
  size_t global_count;
  RlOutput out[RL_KINDS];
  uint64_t entry_address;
  size_t segment_count;
  int tls;
  int pie;
  int gp_relax;
  size_t rela_slots;
  size_t rela_used;
  uint64_t rela_offset;
  uint64_t dynamic_offset;
  uint64_t tls_address;
  uint64_t tls_memsz;
  uint64_t tls_align;
  int shared;
  int dynamic;
  int export_dynamic;
  const char *soname;
  const char *interp;
  const char *runpath;
  uint32_t runpath_string;
  uint64_t interp_offset;
  RlLibrary *libs;
  size_t lib_count;
  RlDynName *imports;
  size_t import_count;
  RlDynName *exports;
  size_t export_count;
  size_t plt_count;
  size_t got_count;
  size_t rela_back;
  size_t dynamic_entries;
  uint64_t plt_offset;
  uint64_t got_offset;
  uint64_t relaplt_offset;
  uint64_t dynsym_offset;
  uint64_t dynstr_offset;
  uint64_t hash_offset;
  uint64_t gnuhash_offset;
  RiscvElfBuffer dynstr;
  RiscvElfBuffer hash;
  RiscvElfBuffer gnuhash;
  uint32_t soname_string;
  int failures;
  char *error;
  size_t error_capacity;
  size_t error_used;
} RlLink;

static int rl_fail(RlLink *l, const char *fmt, ...) {
  va_list args;
  int written;
  static const char join[] = "\n       ";
  l->failures++;
  if (!l->error || l->error_used + sizeof(join) >= l->error_capacity) {
    return 0;
  }
  if (l->error_used) {
    memcpy(l->error + l->error_used, join, sizeof(join) - 1);
    l->error_used += sizeof(join) - 1;
  }
  va_start(args, fmt);
  written = vsnprintf(l->error + l->error_used,
                      l->error_capacity - l->error_used, fmt, args);
  va_end(args);
  if (written > 0) {
    l->error_used += (size_t)written;
    if (l->error_used >= l->error_capacity) {
      l->error_used = l->error_capacity - 1;
    }
  }
  return 0;
}

static uint64_t rl_align(uint64_t value, uint64_t alignment) {
  uint64_t past = alignment > 1 ? value % alignment : 0;
  return past ? value + alignment - past : value;
}

static uint64_t rl_word(const RlLink *l) {
  return (uint64_t)l->xlen / 8;
}

static int rl_read_file(RlLink *l, const char *path, unsigned char **data,
                        size_t *size) {
  FILE *file = fopen(path, "rb");
  long length;
  if (!file) {
    return rl_fail(l, "cannot open object '%s'", path);
  }
  if (fseek(file, 0, SEEK_END) != 0 || (length = ftell(file)) < 0 ||
      fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    return rl_fail(l, "cannot read object '%s'", path);
  }
  *size = (size_t)length;
  *data = malloc(*size ? *size : 1);
  if (!*data || fread(*data, 1, *size, file) != *size) {
    fclose(file);
    return rl_fail(l, "cannot read object '%s'", path);
  }
  fclose(file);
  return 1;
}

static int rl_in_file(const RlObject *o, uint64_t offset, uint64_t size) {
  return offset <= o->size && size <= o->size - offset;
}

static const char *rl_string(const char *table, size_t size, uint64_t at) {
  size_t i;
  if (!table || at >= size) {
    return "";
  }
  for (i = (size_t)at; i < size; i++) {
    if (table[i] == '\0') {
      return table + at;
    }
  }
  return "";
}

static const char *rl_section_name(const RlObject *o, size_t index) {
  return rl_string(o->section_names, o->section_names_size,
                   o->sections[index].name);
}

static const char *rl_symbol_name(const RlObject *o, size_t index) {
  return rl_string(o->strings, o->strings_size, o->symbols[index].name);
}

static const char *rl_float_abi_name(unsigned flags, int xlen) {
  switch (flags & RISCV_ELF_FLAG_FLOAT_ABI) {
  case 0x0u:
    return xlen == 32 ? "ilp32" : "lp64";
  case 0x2u:
    return xlen == 32 ? "ilp32f" : "lp64f";
  case 0x4u:
    return xlen == 32 ? "ilp32d" : "lp64d";
  default:
    return "a quad-precision float ABI";
  }
}

static int rl_same_float_abi(RlLink *l, const RlObject *o) {
  unsigned abi = o->header.flags & RISCV_ELF_FLAG_FLOAT_ABI;
  if (abi == RISCV_ELF_FLAG_FLOAT_ABI) {
    return rl_fail(l, "'%s' uses the quad-precision float calling "
                      "convention, which no RISC-V target here has",
                   o->path);
  }
  if (!l->abi_from) {
    l->abi_from = o->path;
    l->flags |= abi;
    return 1;
  }
  if ((l->flags & RISCV_ELF_FLAG_FLOAT_ABI) != abi) {
    char text[512];
    snprintf(text, sizeof(text),
             "'%s' is built for the %s calling convention and '%s' for %s; "
             "floats would be passed where the other does not look",
             o->path, rl_float_abi_name(abi, l->xlen), l->abi_from,
             rl_float_abi_name(l->flags, l->xlen));
    return rl_fail(l, "%s", text);
  }
  return 1;
}

static int rl_check_header(RlLink *l, RlObject *o) {
  int xlen = 0;
  if (!riscv_elf_decode_header(o->data, o->size, &xlen, &o->header)) {
    return rl_fail(l, "'%s' is not a little-endian ELF file", o->path);
  }
  if (o->header.machine != RISCV_ELF_MACHINE) {
    if (o->header.machine == 62u || o->header.machine == 183u) {
      return rl_fail(l, "'%s' is an %s object; a RISC-V link takes RISC-V "
                        "objects",
                     o->path, o->header.machine == 62u ? "x86-64" : "AArch64");
    }
    return rl_fail(l, "'%s' is for machine %u, not RISC-V (243)", o->path,
                   (unsigned)o->header.machine);
  }
  if (o->header.type != RISCV_ELF_ET_REL) {
    return rl_fail(l, "'%s' is not a relocatable object (ELF type %u)",
                   o->path, (unsigned)o->header.type);
  }
  if (l->xlen && l->xlen != xlen) {
    return rl_fail(l, "'%s' is an RV%d object in an RV%d link", o->path, xlen,
                   l->xlen);
  }
  l->xlen = xlen;
  if (!rl_same_float_abi(l, o)) {
    return 0;
  }
  if (o->header.flags & RISCV_ELF_FLAG_RVE) {
    return rl_fail(l, "'%s' is built for RV32E; a riscv32-linux executable "
                      "needs the I base",
                   o->path);
  }
  l->flags |= o->header.flags & RISCV_ELF_FLAG_RVC;
  return 1;
}

static int rl_load_sections(RlLink *l, RlObject *o) {
  size_t entry = riscv_elf_section_size(l->xlen);
  size_t i;
  o->section_count = o->header.shnum;
  if (!rl_in_file(o, o->header.shoff, (uint64_t)o->section_count * entry)) {
    return rl_fail(l, "'%s': the section table runs past the file", o->path);
  }
  o->sections = calloc(o->section_count + 1, sizeof(*o->sections));
  o->kind = calloc(o->section_count + 1, sizeof(*o->kind));
  o->placed = calloc(o->section_count + 1, sizeof(*o->placed));
  if (!o->sections || !o->kind || !o->placed) {
    return rl_fail(l, "out of memory reading '%s'", o->path);
  }
  for (i = 0; i < o->section_count; i++) {
    RiscvElfSection *s = &o->sections[i];
    riscv_elf_decode_section(o->data + o->header.shoff + i * entry, l->xlen,
                             s);
    o->kind[i] = RL_NONE;
    if (s->type != RISCV_ELF_SHT_NOBITS && s->type != RISCV_ELF_SHT_NULL &&
        !rl_in_file(o, s->offset, s->size)) {
      return rl_fail(l, "'%s': section %zu runs past the file", o->path, i);
    }
  }
  if (o->header.shstrndx < o->section_count) {
    const RiscvElfSection *names = &o->sections[o->header.shstrndx];
    o->section_names = (const char *)o->data + names->offset;
    o->section_names_size = (size_t)names->size;
  }
  return 1;
}

static int rl_load_symbols(RlLink *l, RlObject *o) {
  size_t entry = riscv_elf_symbol_size(l->xlen);
  const RiscvElfSection *table = NULL;
  const RiscvElfSection *strings;
  size_t i;
  for (i = 0; i < o->section_count; i++) {
    if (o->sections[i].type != RISCV_ELF_SHT_SYMTAB) {
      continue;
    }
    if (table) {
      return rl_fail(l, "'%s' has more than one symbol table", o->path);
    }
    table = &o->sections[i];
  }
  if (!table) {
    return 1;
  }
  if (table->link >= o->section_count ||
      o->sections[table->link].type != RISCV_ELF_SHT_STRTAB) {
    return rl_fail(l, "'%s': the symbol table names no string table",
                   o->path);
  }
  strings = &o->sections[table->link];
  o->strings = (const char *)o->data + strings->offset;
  o->strings_size = (size_t)strings->size;
  o->symbol_count = (size_t)(table->size / entry);
  o->symbols = calloc(o->symbol_count + 1, sizeof(*o->symbols));
  o->address = calloc(o->symbol_count + 1, sizeof(*o->address));
  if (!o->symbols || !o->address) {
    return rl_fail(l, "out of memory reading '%s'", o->path);
  }
  for (i = 0; i < o->symbol_count; i++) {
    riscv_elf_decode_symbol(o->data + table->offset + i * entry, l->xlen,
                            &o->symbols[i]);
  }
  return 1;
}

static int rl_classify(RlLink *l, RlObject *o, size_t index) {
  const RiscvElfSection *s = &o->sections[index];
  uint64_t flags = s->flags;
  if (s->type == 9) {
    return rl_fail(l, "'%s': section '%s' holds REL relocations; RISC-V "
                      "objects carry RELA",
                   o->path, rl_section_name(o, index));
  }
  if (!(flags & RISCV_ELF_SHF_ALLOC)) {
    return 1;
  }
  if (flags & RISCV_ELF_SHF_TLS) {
    if (s->type != RISCV_ELF_SHT_NOBITS && s->type != RISCV_ELF_SHT_PROGBITS) {
      return rl_fail(l, "'%s': thread-local section '%s' has type %u, which "
                        "is not supported",
                     o->path, rl_section_name(o, index), (unsigned)s->type);
    }
    l->tls = 1;
    o->kind[index] = s->type == RISCV_ELF_SHT_NOBITS ? RL_TBSS : RL_TDATA;
  } else if (s->type == RISCV_ELF_SHT_NOBITS) {
    o->kind[index] = RL_BSS;
  } else if (s->type >= RL_SHT_INIT_ARRAY_TYPE &&
             s->type <= RL_SHT_PREINIT_ARRAY_TYPE) {
    return rl_fail(l, "'%s': section '%s' lists constructors or "
                      "destructors, and nothing runs them: the Mettle "
                      "runtime starts a program itself and a library "
                      "built with --shared has no DT_INIT_ARRAY; export "
                      "an init function and call it from main instead",
                   o->path, rl_section_name(o, index));
  } else if (s->type != RISCV_ELF_SHT_PROGBITS) {
    return rl_fail(l, "'%s': section '%s' has type %u, which is not "
                      "supported",
                   o->path, rl_section_name(o, index), (unsigned)s->type);
  } else if (flags & RISCV_ELF_SHF_EXECINSTR) {
    o->kind[index] = RL_TEXT;
  } else {
    o->kind[index] = (flags & RISCV_ELF_SHF_WRITE) ? RL_DATA : RL_RODATA;
  }
  if (s->addralign & (s->addralign - 1)) {
    return rl_fail(l, "'%s': section '%s' asks for alignment %llu, which is "
                      "not a power of two",
                   o->path, rl_section_name(o, index),
                   (unsigned long long)s->addralign);
  }
  if (s->addralign > RISCV_LINK_PAGE) {
    return rl_fail(l, "'%s': section '%s' asks for alignment %llu, more than "
                      "a page",
                   o->path, rl_section_name(o, index),
                   (unsigned long long)s->addralign);
  }
  return 1;
}

static int rl_parse_object(RlLink *l, RlObject *o) {
  size_t i;
  if (!rl_check_header(l, o) || !rl_load_sections(l, o) ||
      !rl_load_symbols(l, o)) {
    return 0;
  }
  for (i = 0; i < o->section_count; i++) {
    if (!rl_classify(l, o, i)) {
      return 0;
    }
  }
  return 1;
}

static void rl_place_sections(RlLink *l) {
  size_t i;
  size_t k;
  for (i = 0; i < l->object_count; i++) {
    RlObject *o = &l->objects[i];
    for (k = 0; k < o->section_count; k++) {
      RlOutput *out;
      uint64_t alignment = o->sections[k].addralign;
      if (o->kind[k] == RL_NONE) {
        continue;
      }
      out = &l->out[o->kind[k]];
      alignment = alignment ? alignment : 1;
      out->size = rl_align(out->size, alignment);
      o->placed[k] = out->size;
      out->size += o->sections[k].size;
      if (alignment > out->alignment) {
        out->alignment = alignment;
      }
    }
  }
}

static uint64_t rl_hash(const char *name) {
  uint64_t hash = 1469598103934665603ULL;
  while (*name) {
    hash = (hash ^ (unsigned char)*name++) * 1099511628211ULL;
  }
  return hash;
}

static RlGlobal *rl_global_slot(const RlLink *l, const char *name) {
  size_t at = (size_t)(rl_hash(name) % l->global_capacity);
  while (l->globals[at].name && strcmp(l->globals[at].name, name) != 0) {
    at = (at + 1) % l->global_capacity;
  }
  return &l->globals[at];
}

static unsigned rl_binding(const RiscvElfSymbol *symbol) {
  return symbol->info >> 4;
}

static unsigned rl_type(const RiscvElfSymbol *symbol) {
  return symbol->info & 0xFu;
}

static int rl_check_symbol(RlLink *l, const RlObject *o, size_t index) {
  const RiscvElfSymbol *s = &o->symbols[index];
  const char *name = rl_symbol_name(o, index);
  if (rl_binding(s) > RISCV_ELF_STB_WEAK) {
    return rl_fail(l, "'%s': symbol '%s' has binding %u; only local, global "
                      "and weak symbols are supported",
                   o->path, name, rl_binding(s));
  }
  if (rl_type(s) > RL_STT_COMMON && rl_type(s) != RISCV_ELF_STT_TLS) {
    return rl_fail(l, "'%s': symbol '%s' has type %u, which is not supported",
                   o->path, name, rl_type(s));
  }
  if (s->shndx == RISCV_ELF_SHN_COMMON &&
      (s->value & (s->value - 1)) != 0) {
    return rl_fail(l, "'%s': common symbol '%s' asks for alignment %llu, "
                      "which is not a power of two",
                   o->path, name, (unsigned long long)s->value);
  }
  if (s->shndx != RISCV_ELF_SHN_UNDEF && s->shndx != RISCV_ELF_SHN_ABS &&
      s->shndx != RISCV_ELF_SHN_COMMON && s->shndx >= o->section_count) {
    return rl_fail(l, "'%s': symbol '%s' names section %u, which does not "
                      "exist",
                   o->path, name, (unsigned)s->shndx);
  }
  return 1;
}

static int rl_rank(const RiscvElfSymbol *s) {
  if (s->shndx == RISCV_ELF_SHN_COMMON) {
    return RL_RANK_COMMON;
  }
  return rl_binding(s) == RISCV_ELF_STB_WEAK ? RL_RANK_WEAK : RL_RANK_STRONG;
}

static void rl_take_global(RlGlobal *slot, const RlObject *o, size_t object,
                           size_t symbol) {
  const RiscvElfSymbol *s = &o->symbols[symbol];
  slot->object = object;
  slot->symbol = symbol;
  slot->rank = rl_rank(s);
  slot->common_size = s->size;
  slot->common_align = s->value ? s->value : 1;
}

static const unsigned char *rl_object_bytes(const RlObject *o,
                                            const RiscvElfSymbol *s) {
  const RiscvElfSection *section = &o->sections[s->shndx];
  if (section->type == RISCV_ELF_SHT_NOBITS || s->value > section->size ||
      s->size > section->size - s->value) {
    return NULL;
  }
  return o->data + section->offset + s->value;
}

static int rl_same_bytes(const unsigned char *a, const unsigned char *b,
                         uint64_t size) {
  uint64_t i;
  for (i = 0; i < size; i++) {
    if ((a ? a[i] : 0) != (b ? b[i] : 0)) {
      return 0;
    }
  }
  return 1;
}

static void rl_check_fold(RlLink *l, const RlGlobal *slot, size_t object,
                          size_t symbol) {
  const RlObject *held = &l->objects[slot->object];
  const RlObject *o = &l->objects[object];
  const RiscvElfSymbol *a = &held->symbols[slot->symbol];
  const RiscvElfSymbol *b = &o->symbols[symbol];
  if (rl_type(a) != RISCV_ELF_STT_OBJECT ||
      rl_type(b) != RISCV_ELF_STT_OBJECT ||
      a->shndx >= held->section_count || b->shndx >= o->section_count) {
    return;
  }
  if (a->size != b->size) {
    rl_fail(l, "'%s' is %llu bytes in '%s' and %llu bytes in '%s'; the two "
               "objects were built from different versions of its module",
            slot->name, (unsigned long long)a->size, held->path,
            (unsigned long long)b->size, o->path);
  } else if (!rl_same_bytes(rl_object_bytes(held, a), rl_object_bytes(o, b),
                            a->size)) {
    rl_fail(l, "'%s' starts with different values in '%s' and '%s'; the "
               "two objects were built from different versions of its "
               "module",
            slot->name, held->path, o->path);
  }
}

static void rl_offer_global(RlLink *l, size_t object, size_t symbol) {
  const RlObject *o = &l->objects[object];
  const RiscvElfSymbol *s = &o->symbols[symbol];
  RlGlobal *slot = rl_global_slot(l, rl_symbol_name(o, symbol));
  int rank = rl_rank(s);
  if (!slot->name) {
    slot->name = rl_symbol_name(o, symbol);
    rl_take_global(slot, o, object, symbol);
    l->global_count++;
  } else if (rank == RL_RANK_STRONG && slot->rank == RL_RANK_STRONG) {
    rl_fail(l, "'%s' is defined in both '%s' and '%s'", slot->name,
            l->objects[slot->object].path, o->path);
  } else if (rank == RL_RANK_WEAK && slot->rank == RL_RANK_WEAK) {
    rl_check_fold(l, slot, object, symbol);
  } else if (rank == RL_RANK_COMMON && slot->rank == RL_RANK_COMMON) {
    if (s->size > slot->common_size) {
      slot->common_size = s->size;
    }
    if (s->value > slot->common_align) {
      slot->common_align = s->value;
    }
  } else if (rank > slot->rank) {
    rl_take_global(slot, o, object, symbol);
  }
}

static int rl_collect_globals(RlLink *l) {
  size_t total = 0;
  size_t i;
  size_t k;
  for (i = 0; i < l->object_count; i++) {
    total += l->objects[i].symbol_count;
  }
  l->global_capacity = 2 * total + 16;
  l->globals = calloc(l->global_capacity, sizeof(*l->globals));
  if (!l->globals) {
    return rl_fail(l, "out of memory building the symbol table");
  }
  for (i = 0; i < l->object_count; i++) {
    const RlObject *o = &l->objects[i];
    for (k = 1; k < o->symbol_count; k++) {
      const RiscvElfSymbol *s = &o->symbols[k];
      if (!rl_check_symbol(l, o, k)) {
        return 0;
      }
      if (rl_binding(s) == RISCV_ELF_STB_LOCAL ||
          s->shndx == RISCV_ELF_SHN_UNDEF) {
        continue;
      }
      rl_offer_global(l, i, k);
    }
  }
  return l->failures == 0;
}

#define RL_SHT_NOTE 7u
#define RL_SHT_INIT_ARRAY 14u
#define RL_SHT_PREINIT_ARRAY 16u
#define RL_SHF_LINK_ORDER 0x80u
#define RL_SHF_GNU_RETAIN 0x200000u

typedef struct {
  size_t object;
  size_t section;
} RlLive;

typedef struct {
  RlLive *stack;
  size_t count;
  size_t capacity;
  int failed;
} RlSweep;

static void rl_mark(RlLink *l, RlSweep *w, size_t object, size_t section) {
  RlObject *o = &l->objects[object];
  if (section == 0 || section >= o->section_count ||
      o->kind[section] == RL_NONE || o->live[section]) {
    return;
  }
  o->live[section] = 1;
  if (w->count == w->capacity) {
    size_t capacity = w->capacity * 2 + 64;
    RlLive *grown = realloc(w->stack, capacity * sizeof(*grown));
    if (!grown) {
      w->failed = 1;
      return;
    }
    w->stack = grown;
    w->capacity = capacity;
  }
  w->stack[w->count].object = object;
  w->stack[w->count].section = section;
  w->count++;
}

static void rl_mark_global(RlLink *l, RlSweep *w, const char *name) {
  const RlGlobal *slot = rl_global_slot(l, name);
  if (slot->name && slot->rank != RL_RANK_COMMON) {
    const RlObject *o = &l->objects[slot->object];
    rl_mark(l, w, slot->object, o->symbols[slot->symbol].shndx);
  }
}

static void rl_mark_symbol(RlLink *l, RlSweep *w, size_t object,
                           size_t symbol) {
  const RlObject *o = &l->objects[object];
  const RiscvElfSymbol *s;
  if (symbol == 0 || symbol >= o->symbol_count) {
    return;
  }
  s = &o->symbols[symbol];
  if (rl_binding(s) == RISCV_ELF_STB_LOCAL) {
    rl_mark(l, w, object, s->shndx);
  } else {
    rl_mark_global(l, w, rl_symbol_name(o, symbol));
  }
}

static void rl_follow(RlLink *l, RlSweep *w, RlLive at) {
  const RlObject *o = &l->objects[at.object];
  const RiscvElfSection *table;
  size_t count;
  size_t r;
  if (o->rela_of[at.section] == 0) {
    return;
  }
  table = &o->sections[o->rela_of[at.section]];
  count = (size_t)(table->size / riscv_elf_rela_size(l->xlen));
  for (r = 0; r < count; r++) {
    RiscvElfRela rela;
    riscv_elf_decode_rela(o->data + table->offset +
                              r * riscv_elf_rela_size(l->xlen),
                          l->xlen, &rela);
    rl_mark_symbol(l, w, at.object, (size_t)rela.symbol);
  }
}

static int rl_is_kept(const RlObject *o, size_t k) {
  static const char *const names[] = {".init", ".fini", ".ctors", ".dtors",
                                      ".preinit_array", ".note"};
  const RiscvElfSection *s = &o->sections[k];
  const char *name = rl_section_name(o, k);
  size_t i;
  if (s->type == RL_SHT_NOTE ||
      (s->type >= RL_SHT_INIT_ARRAY && s->type <= RL_SHT_PREINIT_ARRAY) ||
      (s->flags & RL_SHF_GNU_RETAIN)) {
    return 1;
  }
  for (i = 0; name && i < sizeof(names) / sizeof(names[0]); i++) {
    if (strncmp(name, names[i], strlen(names[i])) == 0) {
      return 1;
    }
  }
  return 0;
}

static int rl_index_relas(RlLink *l) {
  size_t i;
  size_t k;
  for (i = 0; i < l->object_count; i++) {
    RlObject *o = &l->objects[i];
    o->live = calloc(o->section_count + 1, 1);
    o->rela_of = calloc(o->section_count + 1, sizeof(*o->rela_of));
    if (!o->live || !o->rela_of) {
      return rl_fail(l, "out of memory removing unused sections");
    }
    for (k = 1; k < o->section_count; k++) {
      const RiscvElfSection *s = &o->sections[k];
      if (s->type == RISCV_ELF_SHT_RELA && s->info < o->section_count) {
        o->rela_of[s->info] = k;
      }
    }
  }
  return 1;
}

static int rl_link_ordered(RlLink *l, RlSweep *w) {
  int added = 0;
  size_t i;
  size_t k;
  for (i = 0; i < l->object_count; i++) {
    const RlObject *o = &l->objects[i];
    for (k = 1; k < o->section_count; k++) {
      const RiscvElfSection *s = &o->sections[k];
      if ((s->flags & RL_SHF_LINK_ORDER) && !o->live[k] &&
          o->kind[k] != RL_NONE && s->link < o->section_count &&
          o->live[s->link]) {
        rl_mark(l, w, i, k);
        added = 1;
      }
    }
  }
  return added;
}

static void rl_mark_exports(RlLink *l, RlSweep *w) {
  size_t i;
  for (i = 0; i < l->global_capacity; i++) {
    if (l->globals[i].name) {
      rl_mark_global(l, w, l->globals[i].name);
    }
  }
}

static void rl_mark_roots(RlLink *l, RlSweep *w) {
  size_t i;
  size_t k;
  if (l->shared) {
    rl_mark_exports(l, w);
  } else {
    rl_mark_global(l, w, l->entry);
  }
  if (l->tls) {
    rl_mark_global(l, w, RL_TLS_ENTRY);
  }
  if (l->pie && !l->shared) {
    rl_mark_global(l, w, RL_PIE_ENTRY);
  }
  for (i = 0; i < l->object_count; i++) {
    const RlObject *o = &l->objects[i];
    for (k = 1; k < o->section_count; k++) {
      if (o->kind[k] != RL_NONE && rl_is_kept(o, k)) {
        rl_mark(l, w, i, k);
      }
    }
  }
}

static int rl_sweep(RlLink *l) {
  RlSweep w;
  size_t i;
  size_t k;
  if (!rl_index_relas(l)) {
    return 0;
  }
  memset(&w, 0, sizeof(w));
  rl_mark_roots(l, &w);
  do {
    while (w.count && !w.failed) {
      RlLive at = w.stack[--w.count];
      rl_follow(l, &w, at);
    }
  } while (!w.failed && rl_link_ordered(l, &w));
  free(w.stack);
  if (w.failed) {
    return rl_fail(l, "out of memory removing unused sections");
  }
  for (i = 0; i < l->object_count; i++) {
    RlObject *o = &l->objects[i];
    for (k = 1; k < o->section_count; k++) {
      if (!o->live[k]) {
        o->kind[k] = RL_NONE;
      }
    }
  }
  return 1;
}

static void rl_place_commons(RlLink *l) {
  RlOutput *bss = &l->out[RL_BSS];
  size_t i;
  size_t k;
  for (i = 0; i < l->object_count; i++) {
    const RlObject *o = &l->objects[i];
    for (k = 1; k < o->symbol_count; k++) {
      RlGlobal *slot;
      if (o->symbols[k].shndx != RISCV_ELF_SHN_COMMON ||
          rl_binding(&o->symbols[k]) == RISCV_ELF_STB_LOCAL) {
        continue;
      }
      slot = rl_global_slot(l, rl_symbol_name(o, k));
      if (slot->object != i || slot->symbol != k ||
          slot->rank != RL_RANK_COMMON) {
        continue;
      }
      bss->size = rl_align(bss->size, slot->common_align);
      slot->common_offset = bss->size;
      bss->size += slot->common_size;
      if (slot->common_align > bss->alignment) {
        bss->alignment = slot->common_align;
      }
    }
  }
}

static int rl_has_writable(const RlLink *l) {
  return l->out[RL_DATA].size != 0 || l->out[RL_BSS].size != 0 || l->tls;
}

static size_t rl_segment_count(const RlLink *l) {
  return 2 + (l->out[RL_RODATA].size != 0) + rl_has_writable(l) +
         (l->tls != 0) + (l->pie || l->dynamic) + (l->dynamic != 0);
}

static void rl_layout_tls(RlLink *l) {
  RlOutput *tdata = &l->out[RL_TDATA];
  RlOutput *tbss = &l->out[RL_TBSS];
  tbss->address = rl_align(tdata->size, tbss->alignment);
  l->tls_memsz = tbss->address + tbss->size;
  l->tls_align = tdata->alignment > tbss->alignment ? tdata->alignment
                                                    : tbss->alignment;
  tdata->address = 0;
  tbss->file_offset = tdata->file_offset + tdata->size;
}

static uint32_t rl_pointer_type(const RlLink *l) {
  return l->xlen == 64 ? RISCV_ELF_R_64 : RISCV_ELF_R_32;
}

static void rl_reserve_shared(RlLink *l);

static void rl_reserve_pie(RlLink *l) {
  uint64_t word = rl_word(l);
  RlOutput *rodata = &l->out[RL_RODATA];
  RlOutput *data = &l->out[RL_DATA];
  size_t i;
  size_t k;
  for (i = 0; i < l->object_count; i++) {
    const RlObject *o = &l->objects[i];
    for (k = 0; k < o->section_count; k++) {
      const RiscvElfSection *table = &o->sections[k];
      size_t count;
      size_t r;
      if (table->type != RISCV_ELF_SHT_RELA ||
          table->info >= o->section_count || o->kind[table->info] == RL_NONE) {
        continue;
      }
      count = (size_t)(table->size / riscv_elf_rela_size(l->xlen));
      for (r = 0; r < count; r++) {
        RiscvElfRela rela;
        riscv_elf_decode_rela(o->data + table->offset +
                                  r * riscv_elf_rela_size(l->xlen),
                              l->xlen, &rela);
        l->rela_slots += rela.type == rl_pointer_type(l);
      }
    }
  }
  l->rela_slots += l->got_count;
  rodata->size = rl_align(rodata->size, word);
  l->rela_offset = rodata->size;
  rodata->size += l->rela_slots * riscv_elf_rela_size(l->xlen);
  if (rodata->alignment < word) {
    rodata->alignment = word;
  }
  data->size = rl_align(data->size, word);
  l->dynamic_offset = data->size;
  data->size += l->dynamic_entries * 2 * word;
  if (data->alignment < word) {
    data->alignment = word;
  }
  if (l->shared) {
    rl_reserve_shared(l);
  }
}

static const char *const rl_linker_names[] = {
    "__mettle_image_start", "__mettle_rela_start", "__mettle_rela_end",
    "__mettle_pie_next",    "__mettle_tls_image",  "__mettle_tls_image_end",
    "__mettle_tls_end"};

static int rl_linker_defines(const char *name) {
  size_t i;
  if (riscv_elf_is_linux_layout_symbol(name)) {
    return 1;
  }
  for (i = 0; i < sizeof(rl_linker_names) / sizeof(rl_linker_names[0]); i++) {
    if (strcmp(name, rl_linker_names[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static RlDynName *rl_import_named(const RlLink *l, const char *name) {
  size_t i;
  for (i = 0; i < l->import_count; i++) {
    if (strcmp(l->imports[i].name, name) == 0) {
      return &l->imports[i];
    }
  }
  return NULL;
}

static int rl_library_of(const RlLink *l, const char *name);
static int rl_library_wants(const RlLink *l, const char *name);
static const char *rl_library_string(const RlLibrary *lib, uint64_t at);

static int rl_unbound(const RlLink *l, const RlObject *o, size_t k) {
  const RiscvElfSymbol *s = &o->symbols[k];
  const char *name = rl_symbol_name(o, k);
  return (l->shared || l->dynamic) && k != 0 &&
         s->shndx == RISCV_ELF_SHN_UNDEF &&
         rl_binding(s) != RISCV_ELF_STB_LOCAL && name[0] &&
         !rl_global_slot((RlLink *)l, name)->name && !rl_linker_defines(name);
}

static int rl_import_candidate(const RlLink *l, const RlObject *o, size_t k) {
  return rl_unbound(l, o, k) &&
         (l->shared || rl_library_of(l, rl_symbol_name(o, k)) >= 0);
}

static int rl_is_import(const RlLink *l, const RlObject *o, size_t k) {
  return rl_unbound(l, o, k) &&
         rl_import_named(l, rl_symbol_name(o, k)) != NULL;
}

static RlDynName *rl_add_import(RlLink *l, const RlObject *o, size_t k) {
  const char *name = rl_symbol_name(o, k);
  RlDynName *found = rl_import_named(l, name);
  RlDynName *grown;
  if (found) {
    if (rl_binding(&o->symbols[k]) != RISCV_ELF_STB_WEAK) {
      found->bind = RISCV_ELF_STB_GLOBAL;
    }
    return found;
  }
  grown = realloc(l->imports, (l->import_count + 1) * sizeof(*grown));
  if (!grown) {
    rl_fail(l, "out of memory listing the imported symbols");
    return NULL;
  }
  l->imports = grown;
  found = &l->imports[l->import_count++];
  memset(found, 0, sizeof(*found));
  found->name = name;
  found->plt = -1;
  found->got = -1;
  found->bind = (unsigned char)rl_binding(&o->symbols[k]);
  return found;
}

static void rl_take_library_type(RlLink *l, RlDynName *im) {
  int at = rl_library_of(l, im->name);
  RlLibrary *lib;
  size_t k;
  if (at < 0) {
    return;
  }
  lib = &l->libs[at];
  lib->needed = 1;
  for (k = 1; k < lib->symbol_count; k++) {
    const RiscvElfSymbol *s = &lib->symbols[k];
    if (s->shndx != RISCV_ELF_SHN_UNDEF &&
        strcmp(rl_library_string(lib, s->name), im->name) == 0) {
      im->type = (unsigned char)(s->info & 15u);
      return;
    }
  }
}

static int rl_note_import(RlLink *l, const RlObject *o,
                          const RiscvElfRela *rela) {
  RlDynName *im;
  if (rela->symbol >= o->symbol_count ||
      !rl_import_candidate(l, o, rela->symbol)) {
    return 1;
  }
  im = rl_add_import(l, o, rela->symbol);
  if (!im) {
    return 0;
  }
  if (l->dynamic || l->shared) {
    rl_take_library_type(l, im);
  }
  if ((rela->type == RISCV_ELF_R_CALL || rela->type == RISCV_ELF_R_CALL_PLT) &&
      im->plt < 0) {
    im->plt = (int)l->plt_count++;
  } else if (rela->type == RL_R_GOT_HI20 && im->got < 0) {
    im->got = (int)l->got_count++;
  }
  return 1;
}

static int rl_find_imports(RlLink *l) {
  size_t width = riscv_elf_rela_size(l->xlen);
  size_t i;
  size_t k;
  for (i = 0; i < l->object_count; i++) {
    const RlObject *o = &l->objects[i];
    for (k = 1; k < o->section_count; k++) {
      const RiscvElfSection *table;
      size_t r;
      if (o->kind[k] == RL_NONE || !o->rela_of[k]) {
        continue;
      }
      table = &o->sections[o->rela_of[k]];
      for (r = 0; r < table->size / width; r++) {
        RiscvElfRela rela;
        riscv_elf_decode_rela(o->data + table->offset + r * width, l->xlen,
                              &rela);
        if (!rl_note_import(l, o, &rela)) {
          return 0;
        }
      }
    }
  }
  return 1;
}

static int rl_exported(const RlLink *l, const RlGlobal *slot) {
  const RlObject *o = &l->objects[slot->object];
  const RiscvElfSymbol *s = &o->symbols[slot->symbol];
  unsigned visibility = s->other & 3u;
  if (l->dynamic && !l->export_dynamic && !rl_library_wants(l, slot->name)) {
    return 0;
  }
  if (l->shared && (strncmp(slot->name, "mettle_", 7) == 0 ||
                    strncmp(slot->name, "__mettle", 8) == 0)) {
    return 0;
  }
  if (visibility == 1u || visibility == 2u || slot->name[0] == '\0' ||
      (slot->name[0] == '.' && slot->name[1] == 'L') ||
      rl_type(s) == RISCV_ELF_STT_TLS) {
    return 0;
  }
  if (slot->rank == RL_RANK_COMMON || s->shndx == RISCV_ELF_SHN_ABS) {
    return 1;
  }
  return s->shndx < o->section_count && o->kind[s->shndx] != RL_NONE;
}

static uint32_t rl_gnu_hash(const char *name) {
  uint32_t h = 5381;
  while (*name) {
    h = h * 33u + (unsigned char)*name++;
  }
  return h;
}

static uint32_t rl_elf_hash(const char *name) {
  uint32_t h = 0;
  while (*name) {
    uint32_t g;
    h = (h << 4) + (unsigned char)*name++;
    g = h & 0xF0000000u;
    if (g) {
      h ^= g >> 24;
    }
    h &= ~g;
  }
  return h;
}

static uint32_t rl_gnu_buckets(const RlLink *l) {
  return (uint32_t)(l->export_count / 4 + 1);
}

static int rl_compare_buckets(const void *a, const void *b) {
  const RlDynName *x = a;
  const RlDynName *y = b;
  if (x->plt != y->plt) {
    return x->plt < y->plt ? -1 : 1;
  }
  return strcmp(x->name, y->name);
}

static int rl_find_exports(RlLink *l) {
  uint32_t buckets;
  size_t i;
  l->exports = calloc(l->global_count + 1, sizeof(*l->exports));
  if (!l->exports) {
    return rl_fail(l, "out of memory listing the exported symbols");
  }
  for (i = 0; i < l->global_capacity; i++) {
    const RlGlobal *slot = &l->globals[i];
    RlDynName *e;
    if (!slot->name || !rl_exported(l, slot)) {
      continue;
    }
    e = &l->exports[l->export_count++];
    e->name = slot->name;
    e->object = slot->object;
    e->symbol = slot->symbol;
    e->hash = rl_gnu_hash(slot->name);
    e->got = -1;
  }
  buckets = rl_gnu_buckets(l);
  for (i = 0; i < l->export_count; i++) {
    l->exports[i].plt = (int)(l->exports[i].hash % buckets);
  }
  qsort(l->exports, l->export_count, sizeof(*l->exports), rl_compare_buckets);
  return 1;
}

static size_t rl_dynsym_count(const RlLink *l) {
  return 1 + l->import_count + l->export_count;
}

static const char *rl_dynsym_name(const RlLink *l, size_t index) {
  if (index == 0) {
    return "";
  }
  if (index <= l->import_count) {
    return l->imports[index - 1].name;
  }
  return l->exports[index - 1 - l->import_count].name;
}

static int rl_put_u32(RiscvElfBuffer *b, uint32_t value) {
  unsigned char bytes[4];
  riscv_elf_write(bytes, value, 4);
  return riscv_elf_buffer_put(b, bytes, 4);
}

static int rl_build_hash(RlLink *l) {
  uint32_t count = (uint32_t)rl_dynsym_count(l);
  uint32_t buckets = count / 2 + 1;
  uint32_t *table = calloc((size_t)buckets + count + 1, sizeof(uint32_t));
  uint32_t i;
  int ok;
  if (!table) {
    return rl_fail(l, "out of memory building .hash");
  }
  for (i = 1; i < count; i++) {
    uint32_t b = rl_elf_hash(rl_dynsym_name(l, i)) % buckets;
    table[buckets + i] = table[b];
    table[b] = i;
  }
  ok = rl_put_u32(&l->hash, buckets) && rl_put_u32(&l->hash, count);
  for (i = 0; ok && i < buckets + count; i++) {
    ok = rl_put_u32(&l->hash, table[i]);
  }
  free(table);
  return ok || rl_fail(l, "out of memory building .hash");
}

static uint32_t rl_bloom_words(const RlLink *l) {
  uint32_t words = 1;
  while ((uint64_t)words * (uint64_t)l->xlen < 2u * l->export_count) {
    words *= 2;
  }
  return words;
}

static int rl_put_word(RiscvElfBuffer *b, const RlLink *l, uint64_t value) {
  unsigned char bytes[8];
  riscv_elf_write(bytes, value, (size_t)rl_word(l));
  return riscv_elf_buffer_put(b, bytes, (size_t)rl_word(l));
}

static int rl_gnu_chains(RlLink *l, uint32_t buckets, uint32_t offset) {
  int ok = 1;
  uint32_t b;
  size_t i;
  for (b = 0; ok && b < buckets; b++) {
    uint32_t first = 0;
    for (i = 0; i < l->export_count && !first; i++) {
      if ((uint32_t)l->exports[i].plt == b) {
        first = offset + (uint32_t)i;
      }
    }
    ok = rl_put_u32(&l->gnuhash, first);
  }
  for (i = 0; ok && i < l->export_count; i++) {
    int last = i + 1 == l->export_count ||
               l->exports[i + 1].plt != l->exports[i].plt;
    ok = rl_put_u32(&l->gnuhash, (l->exports[i].hash & ~1u) | (last ? 1u : 0u));
  }
  return ok;
}

static int rl_build_gnu_hash(RlLink *l) {
  uint32_t buckets = rl_gnu_buckets(l);
  uint32_t words = rl_bloom_words(l);
  uint32_t offset = (uint32_t)(1 + l->import_count);
  uint32_t bits = (uint32_t)l->xlen;
  uint64_t *bloom = calloc(words, sizeof(uint64_t));
  size_t i;
  int ok;
  if (!bloom) {
    return rl_fail(l, "out of memory building .gnu.hash");
  }
  for (i = 0; i < l->export_count; i++) {
    uint32_t h = l->exports[i].hash;
    bloom[(h / bits) & (words - 1)] |=
        ((uint64_t)1 << (h % bits)) | ((uint64_t)1 << ((h >> 26) % bits));
  }
  ok = rl_put_u32(&l->gnuhash, buckets) && rl_put_u32(&l->gnuhash, offset) &&
       rl_put_u32(&l->gnuhash, words) && rl_put_u32(&l->gnuhash, 26);
  for (i = 0; ok && i < words; i++) {
    ok = rl_put_word(&l->gnuhash, l, bloom[i]);
  }
  free(bloom);
  ok = ok && rl_gnu_chains(l, buckets, offset);
  return ok || rl_fail(l, "out of memory building .gnu.hash");
}

static int rl_build_dynstr(RlLink *l) {
  size_t i;
  int ok = riscv_elf_buffer_string(&l->dynstr, NULL, &l->soname_string) &&
           (!l->soname ||
            riscv_elf_buffer_string(&l->dynstr, l->soname, &l->soname_string));
  for (i = 0; ok && i < l->import_count; i++) {
    ok = riscv_elf_buffer_string(&l->dynstr, l->imports[i].name,
                                 &l->imports[i].string);
  }
  for (i = 0; ok && i < l->export_count; i++) {
    ok = riscv_elf_buffer_string(&l->dynstr, l->exports[i].name,
                                 &l->exports[i].string);
  }
  return ok || rl_fail(l, "out of memory building .dynstr");
}

static int rl_build_needed(RlLink *l) {
  size_t i;
  int ok = 1;
  for (i = 0; ok && i < l->lib_count; i++) {
    ok = !l->libs[i].needed ||
         riscv_elf_buffer_string(&l->dynstr, l->libs[i].soname,
                                 &l->libs[i].string);
  }
  ok = ok && (!l->runpath ||
              riscv_elf_buffer_string(&l->dynstr, l->runpath,
                                      &l->runpath_string));
  return ok || rl_fail(l, "out of memory building .dynstr");
}

static int rl_prepare_shared(RlLink *l) {
  if (l->tls && l->shared) {
    return rl_fail(l, "a shared library holds no thread-local storage: a "
                      "thread-local is reached at a fixed offset from the "
                      "thread pointer, and only a program knows that "
                      "offset; link the object with the thread-local into "
                      "the program instead");
  }
  if (l->tls) {
    return rl_fail(l, "a program that ld.so loads gets its thread-local "
                      "storage from ld.so, and the Mettle runtime sets its "
                      "own; link the objects with thread-locals statically");
  }
  return rl_find_imports(l) && rl_find_exports(l) && rl_build_dynstr(l) &&
         rl_build_needed(l) && rl_build_hash(l) && rl_build_gnu_hash(l);
}

static void rl_reserve_shared(RlLink *l) {
  uint64_t word = rl_word(l);
  RlOutput *text = &l->out[RL_TEXT];
  RlOutput *rodata = &l->out[RL_RODATA];
  RlOutput *data = &l->out[RL_DATA];
  text->size = rl_align(text->size, RL_PLT_ENTRY);
  l->plt_offset = text->size;
  text->size += l->plt_count * RL_PLT_ENTRY;
  rodata->size = rl_align(rodata->size, word);
  l->relaplt_offset = rodata->size;
  rodata->size += l->plt_count * riscv_elf_rela_size(l->xlen);
  l->dynsym_offset = rodata->size;
  rodata->size += rl_dynsym_count(l) * riscv_elf_symbol_size(l->xlen);
  l->dynstr_offset = rodata->size;
  rodata->size += l->dynstr.size;
  rodata->size = rl_align(rodata->size, word);
  l->hash_offset = rodata->size;
  rodata->size += l->hash.size;
  rodata->size = rl_align(rodata->size, word);
  l->gnuhash_offset = rodata->size;
  rodata->size += l->gnuhash.size;
  l->got_offset = data->size;
  data->size += (RL_GOT_RESERVED + l->plt_count + l->got_count) * word;
}

static void rl_reserve_dynamic(RlLink *l) {
  uint64_t word = rl_word(l);
  RlOutput *rodata = &l->out[RL_RODATA];
  RlOutput *data = &l->out[RL_DATA];
  l->rela_slots = l->got_count;
  l->interp_offset = rodata->size;
  rodata->size += strlen(l->interp) + 1;
  rodata->size = rl_align(rodata->size, word);
  l->rela_offset = rodata->size;
  rodata->size += l->rela_slots * riscv_elf_rela_size(l->xlen);
  if (rodata->alignment < word) {
    rodata->alignment = word;
  }
  data->size = rl_align(data->size, word);
  l->dynamic_offset = data->size;
  data->size += l->dynamic_entries * 2 * word;
  if (data->alignment < word) {
    data->alignment = word;
  }
  rl_reserve_shared(l);
}

static void rl_start_segment(int present, uint64_t *file, uint64_t *addr,
                             uint64_t alignment) {
  if (!present) {
    return;
  }
  *file = rl_align(*file, alignment ? alignment : 1);
  *addr = rl_align(*addr, RISCV_LINK_PAGE) + *file % RISCV_LINK_PAGE;
}

static void rl_layout(RlLink *l) {
  uint64_t file;
  uint64_t addr;
  uint64_t writable = l->out[RL_DATA].alignment;
  size_t k;
  for (k = 0; k < RL_KINDS; k++) {
    if (!l->out[k].alignment) {
      l->out[k].alignment = 1;
    }
  }
  l->segment_count = rl_segment_count(l);
  file = riscv_elf_header_size(l->xlen) +
         l->segment_count * riscv_elf_segment_size(l->xlen);
  file = rl_align(file, l->out[RL_TEXT].alignment);
  l->out[RL_TEXT].file_offset = file;
  l->out[RL_TEXT].address = l->base + file;
  file += l->out[RL_TEXT].size;
  addr = l->base + file;
  rl_start_segment(l->out[RL_RODATA].size != 0, &file, &addr,
                   l->out[RL_RODATA].alignment);
  l->out[RL_RODATA].file_offset = file;
  l->out[RL_RODATA].address = addr;
  file += l->out[RL_RODATA].size;
  addr += l->out[RL_RODATA].size;
  if (l->out[RL_BSS].alignment > writable) {
    writable = l->out[RL_BSS].alignment;
  }
  if (l->out[RL_TDATA].alignment > writable) {
    writable = l->out[RL_TDATA].alignment;
  }
  rl_start_segment(rl_has_writable(l), &file, &addr, writable);
  l->out[RL_TDATA].file_offset = file;
  l->tls_address = addr;
  if (l->tls) {
    uint64_t gap;
    file += l->out[RL_TDATA].size;
    addr += l->out[RL_TDATA].size;
    gap = rl_align(addr, l->out[RL_DATA].alignment) - addr;
    file += gap;
    addr += gap;
    rl_layout_tls(l);
  }
  l->out[RL_DATA].file_offset = file;
  l->out[RL_DATA].address = addr;
  file += l->out[RL_DATA].size;
  addr += l->out[RL_DATA].size;
  l->out[RL_BSS].file_offset = file;
  l->out[RL_BSS].address = rl_align(addr, l->out[RL_BSS].alignment);
}

static uint64_t rl_section_address(const RlLink *l, const RlObject *o,
                                   size_t section) {
  return l->out[o->kind[section]].address + o->placed[section];
}

static int rl_defined_address(RlLink *l, const RlObject *o, size_t index,
                              uint64_t *address) {
  const RiscvElfSymbol *s = &o->symbols[index];
  if (s->shndx == RISCV_ELF_SHN_ABS) {
    *address = s->value;
    return 1;
  }
  if (o->kind[s->shndx] == RL_NONE && o->live && !o->live[s->shndx] &&
      (o->sections[s->shndx].flags & RISCV_ELF_SHF_ALLOC)) {
    *address = 0;
    return 1;
  }
  if (o->kind[s->shndx] == RL_NONE) {
    return rl_fail(l, "'%s': symbol '%s' lives in section '%s', which the "
                      "image does not load",
                   o->path, rl_symbol_name(o, index),
                   rl_section_name(o, s->shndx));
  }
  *address = rl_section_address(l, o, s->shndx) + s->value;
  return 1;
}

static const char *rl_undefined_note(const char *name) {
  static const char *const loaders[] = {"dlopen", "dlsym", "dlerror",
                                        "dlclose"};
  static const char *const formats[] = {
      "printf", "fprintf", "sprintf", "snprintf", "vprintf",
      "vfprintf", "vsprintf", "vsnprintf", "scanf", "fscanf",
      "sscanf", "vscanf", "vfscanf", "vsscanf"};
  static const char *const support[] = {"sf3", "df3", "tf3", "si3", "di3",
                                        "ti3", "sf2", "df2", "tf2"};
  size_t length;
  size_t i;
  for (i = 0; name && i < sizeof(loaders) / sizeof(loaders[0]); i++) {
    if (strcmp(name, loaders[i]) == 0) {
      return ": the executable is static and nothing in it loads a shared "
             "library";
    }
  }
  if (name && strcmp(name, "std_c_va_native_needs_types_on_rv32") == 0) {
    return ": an RV32 va_list packs 4-byte and 8-byte slots by type, and "
           "the slots of a Mettle `name: ..` parameter do not record types";
  }
  if (riscv_hosted_c_name_narrow(name)) {
    return ": on riscv32 the runtime's version takes a 64-bit integer where "
           "a C caller passes 32 bits, so a C object brings its own";
  }
  for (i = 0; name && i < sizeof(formats) / sizeof(formats[0]); i++) {
    if (strcmp(name, formats[i]) == 0) {
      return ": the RISC-V runtime gives the C formatted functions to "
             "Mettle code and to the C objects of a Linux program, and a "
             "board program or an archive member brings its own";
    }
  }
  if (name && strcmp(name, "__tls_get_addr") == 0) {
    return ": the general-dynamic thread-local model needs a dynamic linker; "
           "build with -ftls-model=initial-exec or local-exec";
  }
  length = name ? strlen(name) : 0;
  if (length >= 6 && name[0] == '_' && name[1] == '_') {
    for (i = 0; i < sizeof(support) / sizeof(support[0]); i++) {
      if (strcmp(name + length - 3, support[i]) == 0) {
        return ": it is a compiler support routine; the linker takes no "
               "libgcc, so define it in an object of your own (docs/riscv.md, "
               "C objects and archives)";
      }
    }
  }
  return "";
}

static int rl_global_address(RlLink *l, const RlGlobal *global,
                             uint64_t *address) {
  if (global->rank == RL_RANK_COMMON) {
    *address = l->out[RL_BSS].address + global->common_offset;
    return 1;
  }
  return rl_defined_address(l, &l->objects[global->object], global->symbol,
                            address);
}

static int rl_is_winner(const RlLink *l, size_t object, size_t symbol) {
  const RlObject *o = &l->objects[object];
  const RlGlobal *global = rl_global_slot(l, rl_symbol_name(o, symbol));
  return global->name && global->object == object &&
         global->symbol == symbol;
}

static int rl_pie_symbol(RlLink *l, const char *name,
                         uint64_t *address) {
  if (!l->pie || !name) {
    return 0;
  }
  if (strcmp(name, "__mettle_image_start") == 0) {
    *address = l->base;
  } else if (strcmp(name, "__mettle_rela_start") == 0) {
    *address = l->out[RL_RODATA].address + l->rela_offset;
  } else if (strcmp(name, "__mettle_rela_end") == 0) {
    *address = l->out[RL_RODATA].address + l->rela_offset +
               l->rela_slots * riscv_elf_rela_size(l->xlen);
  } else if (strcmp(name, "__mettle_pie_next") == 0) {
    const RlGlobal *next =
        rl_global_slot(l, l->tls ? RL_TLS_ENTRY : "_start");
    *address = 0;
    return next->name ? rl_global_address(l, next, address) : 0;
  } else {
    return 0;
  }
  return 1;
}

static uint64_t rl_gp_address(const RlLink *l) {
  return l->out[RL_DATA].address + 0x800u;
}

static int rl_tls_symbol(RlLink *l, const char *name,
                         uint64_t *address) {
  if (rl_pie_symbol(l, name, address)) {
    return 1;
  }
  if (name && strcmp(name, RL_GP_NAME) == 0) {
    *address = rl_gp_address(l);
    return 1;
  }
  if (!l->tls || !name) {
    return 0;
  }
  if (strcmp(name, "__mettle_tls_image") == 0) {
    *address = l->tls_address;
  } else if (strcmp(name, "__mettle_tls_image_end") == 0) {
    *address = l->tls_address + l->out[RL_TDATA].size;
  } else if (strcmp(name, "__mettle_tls_end") == 0) {
    *address = l->tls_address + l->tls_memsz;
  } else {
    return 0;
  }
  return 1;
}

static int rl_resolve_undefined(RlLink *l, RlObject *o, size_t k) {
  const RlGlobal *global = rl_global_slot(l, rl_symbol_name(o, k));
  if (global->name) {
    return rl_global_address(l, global, &o->address[k]);
  }
  if (rl_tls_symbol(l, rl_symbol_name(o, k), &o->address[k])) {
    return 1;
  }
  if (rl_is_import(l, o, k)) {
    o->address[k] = 0;
    return 1;
  }
  if (rl_binding(&o->symbols[k]) == RISCV_ELF_STB_WEAK) {
    o->address[k] = 0;
    return 1;
  }
  if (l->failures < 12) {
    rl_fail(l, "'%s' is not defined by any object (referenced by '%s')%s",
            rl_symbol_name(o, k), o->path,
            rl_undefined_note(rl_symbol_name(o, k)));
  } else {
    l->failures++;
  }
  return 1;
}

static int rl_resolve_object(RlLink *l, size_t object) {
  RlObject *o = &l->objects[object];
  size_t k;
  for (k = 1; k < o->symbol_count; k++) {
    const RiscvElfSymbol *s = &o->symbols[k];
    if (rl_type(s) == RISCV_ELF_STT_FILE) {
      continue;
    }
    if (s->shndx == RISCV_ELF_SHN_UNDEF ||
        (rl_binding(s) != RISCV_ELF_STB_LOCAL &&
         !rl_is_winner(l, object, k)) ||
        s->shndx == RISCV_ELF_SHN_COMMON) {
      if (!rl_resolve_undefined(l, o, k)) {
        return 0;
      }
      continue;
    }
    if (s->shndx != RISCV_ELF_SHN_ABS && o->kind[s->shndx] == RL_NONE) {
      continue;
    }
    if (!rl_defined_address(l, o, k, &o->address[k])) {
      return 0;
    }
  }
  return 1;
}

static int rl_resolve(RlLink *l) {
  const RlGlobal *entry;
  size_t i;
  for (i = 0; i < l->object_count; i++) {
    if (!rl_resolve_object(l, i)) {
      return 0;
    }
  }
  if (l->failures) {
    return 0;
  }
  if (l->tls) {
    if (l->tls_align > RL_TLS_ALIGN_MAX) {
      return rl_fail(l, "thread-local data asks for alignment %llu; at most "
                        "%u is supported",
                     (unsigned long long)l->tls_align, RL_TLS_ALIGN_MAX);
    }
    if (!rl_global_slot(l, RL_TLS_ENTRY)->name) {
      return rl_fail(l, "an object has thread-local storage, and the "
                        "program has no start code for it: give the object "
                        "itself to --link-arg, not inside an archive");
    }
    l->entry = RL_TLS_ENTRY;
  }
  if (l->shared) {
    l->entry_address = 0;
    return 1;
  }
  if (l->pie) {
    if (!rl_global_slot(l, RL_PIE_ENTRY)->name) {
      return rl_fail(l, "a position-independent executable needs the "
                        "runtime's relocation code, which the program does "
                        "not have");
    }
    l->entry = RL_PIE_ENTRY;
  }
  entry = rl_global_slot(l, l->entry);
  if (!entry->name) {
    return rl_fail(l, "the entry symbol '%s' is not defined by any object",
                   l->entry);
  }
  return rl_global_address(l, entry, &l->entry_address);
}

static int rl_copy_sections(RlLink *l) {
  size_t i;
  size_t k;
  for (k = 0; k < RL_KINDS; k++) {
    if (k == RL_BSS || k == RL_TBSS) {
      continue;
    }
    l->out[k].bytes = calloc((size_t)l->out[k].size + 1, 1);
    if (!l->out[k].bytes) {
      return rl_fail(l, "out of memory building the image");
    }
  }
  for (i = 0; i < l->object_count; i++) {
    const RlObject *o = &l->objects[i];
    for (k = 0; k < o->section_count; k++) {
      if (o->kind[k] == RL_NONE || o->kind[k] == RL_BSS ||
          o->kind[k] == RL_TBSS) {
        continue;
      }
      memcpy(l->out[o->kind[k]].bytes + o->placed[k],
             o->data + o->sections[k].offset, (size_t)o->sections[k].size);
    }
  }
  return 1;
}

typedef struct {
  RlLink *l;
  const RlObject *o;
  size_t target;
  const unsigned char *relas;
  size_t count;
  RlUpper *uppers;
  size_t upper_count;
  unsigned char *bytes;
  uint64_t address;
} RlPatch;

static int rl_compare_uppers(const void *a, const void *b) {
  const RlUpper *x = a;
  const RlUpper *y = b;
  if (x->offset != y->offset) {
    return x->offset < y->offset ? -1 : 1;
  }
  return 0;
}

static void rl_read_rela(const RlPatch *p, size_t index, RiscvElfRela *rela) {
  riscv_elf_decode_rela(p->relas + index * riscv_elf_rela_size(p->l->xlen),
                        p->l->xlen, rela);
}

static int rl_index_uppers(RlPatch *p) {
  size_t i;
  p->uppers = calloc(p->count + 1, sizeof(*p->uppers));
  if (!p->uppers) {
    return rl_fail(p->l, "out of memory applying relocations");
  }
  for (i = 0; i < p->count; i++) {
    RiscvElfRela rela;
    rl_read_rela(p, i, &rela);
    if (rela.type == RISCV_ELF_R_PCREL_HI20 || rela.type == RL_R_GOT_HI20 ||
        rela.type == RL_R_TLS_GOT_HI20) {
      p->uppers[p->upper_count].offset = rela.offset;
      p->uppers[p->upper_count].index = i;
      p->upper_count++;
    }
  }
  qsort(p->uppers, p->upper_count, sizeof(*p->uppers), rl_compare_uppers);
  return 1;
}

static int rl_where(const RlPatch *p, const RiscvElfRela *rela, size_t width) {
  const RiscvElfSection *s = &p->o->sections[p->target];
  if (rela->symbol >= p->o->symbol_count) {
    return rl_fail(p->l, "'%s': a relocation in '%s' names symbol %u, which "
                         "does not exist",
                   p->o->path, rl_section_name(p->o, p->target),
                   (unsigned)rela->symbol);
  }
  if (rela->offset > s->size || width > s->size - rela->offset) {
    return rl_fail(p->l, "'%s': a relocation at offset 0x%llx runs past "
                         "section '%s'",
                   p->o->path, (unsigned long long)rela->offset,
                   rl_section_name(p->o, p->target));
  }
  return 1;
}

static uint64_t rl_got_slot(const RlLink *l, size_t slot) {
  return l->out[RL_DATA].address + l->got_offset +
         (RL_GOT_RESERVED + slot) * rl_word(l);
}

static uint64_t rl_import_target(const RlLink *l, const RlDynName *im,
                                 uint32_t type) {
  if (type == RL_R_GOT_HI20) {
    return rl_got_slot(l, l->plt_count + (size_t)im->got);
  }
  return l->out[RL_TEXT].address + l->plt_offset +
         (uint64_t)im->plt * RL_PLT_ENTRY;
}

static const RlDynName *rl_import_of(const RlPatch *p, size_t symbol) {
  if (!(p->l->shared || p->l->dynamic) || symbol >= p->o->symbol_count ||
      !rl_is_import(p->l, p->o, symbol)) {
    return NULL;
  }
  return rl_import_named(p->l, rl_symbol_name(p->o, symbol));
}

static int64_t rl_displacement(const RlPatch *p, const RiscvElfRela *rela) {
  const RlDynName *im = rl_import_of(p, rela->symbol);
  uint64_t value = im ? rl_import_target(p->l, im, rela->type)
                      : p->o->address[rela->symbol] + (uint64_t)rela->addend;
  uint64_t place = p->address + rela->offset;
  if (p->l->xlen == 32) {
    return (int32_t)(uint32_t)(value - place);
  }
  return (int64_t)(value - place);
}

static int rl_out_of_reach(const RlPatch *p, const RiscvElfRela *rela) {
  return rl_fail(p->l, "'%s': '%s' is out of reach of the %s at 0x%llx: an "
                       "auipc pair reaches 2 GiB either way",
                 p->o->path, rl_symbol_name(p->o, rela->symbol),
                 riscv_elf_relocation_name(rela->type),
                 (unsigned long long)(p->address + rela->offset));
}

static int rl_patch_upper(const RlPatch *p, const RiscvElfRela *rela,
                          int64_t displacement) {
  unsigned char *site = p->bytes + rela->offset;
  if ((riscv_elf_read(site, 4) & 0x7Fu) != RL_OPCODE_AUIPC) {
    return rl_fail(p->l, "'%s': the %s at offset 0x%llx of '%s' is not on an "
                         "auipc",
                   p->o->path, riscv_elf_relocation_name(rela->type),
                   (unsigned long long)rela->offset,
                   rl_section_name(p->o, p->target));
  }
  if (p->l->xlen == 32 && displacement > 2147483647LL - 0x800LL) {
    displacement -= 4294967296LL;
  }
  return riscv_elf_patch_upper(site, displacement) ? 1
                                                   : rl_out_of_reach(p, rela);
}

static int rl_apply_call(const RlPatch *p, const RiscvElfRela *rela) {
  int64_t displacement;
  unsigned char *site = p->bytes + rela->offset;
  if (!rl_where(p, rela, 8)) {
    return 0;
  }
  if ((riscv_elf_read(site + 4, 4) & 0x7Fu) != RL_OPCODE_JALR) {
    return rl_fail(p->l, "'%s': the %s at offset 0x%llx of '%s' is not on an "
                         "auipc and jalr pair",
                   p->o->path, riscv_elf_relocation_name(rela->type),
                   (unsigned long long)rela->offset,
                   rl_section_name(p->o, p->target));
  }
  displacement = rl_displacement(p, rela);
  if (!rl_patch_upper(p, rela, displacement)) {
    return 0;
  }
  riscv_elf_patch_lower(site + 4, displacement, 0);
  return 1;
}

static int rl_find_upper(const RlPatch *p, const RiscvElfRela *lower,
                         RiscvElfRela *upper) {
  const RiscvElfSymbol *label = &p->o->symbols[lower->symbol];
  RlUpper key;
  const RlUpper *found;
  if (label->shndx != p->target) {
    return rl_fail(p->l, "'%s': the %s at offset 0x%llx of '%s' refers to "
                         "'%s', which is not a label in the same section",
                   p->o->path, riscv_elf_relocation_name(lower->type),
                   (unsigned long long)lower->offset,
                   rl_section_name(p->o, p->target),
                   rl_symbol_name(p->o, lower->symbol));
  }
  key.offset = label->value;
  key.index = 0;
  found = bsearch(&key, p->uppers, p->upper_count, sizeof(*p->uppers),
                  rl_compare_uppers);
  if (!found) {
    return rl_fail(p->l, "'%s': the %s at offset 0x%llx of '%s' refers to "
                         "'%s', which has no R_RISCV_PCREL_HI20, "
                         "R_RISCV_GOT_HI20 or R_RISCV_TLS_GOT_HI20",
                   p->o->path, riscv_elf_relocation_name(lower->type),
                   (unsigned long long)lower->offset,
                   rl_section_name(p->o, p->target),
                   rl_symbol_name(p->o, lower->symbol));
  }
  rl_read_rela(p, found->index, upper);
  return 1;
}

static int rl_got_to_address(const RlPatch *p, const RiscvElfRela *rela,
                             uint32_t upper) {
  unsigned char *site = p->bytes + rela->offset;
  uint32_t word = (uint32_t)riscv_elf_read(site, 4);
  uint32_t width = p->l->xlen == 64 ? 3u : 2u;
  if (rela->type != RISCV_ELF_R_PCREL_LO12_I ||
      (word & 0x7Fu) != RL_OPCODE_LOAD || ((word >> 12) & 7u) != width) {
    return rl_fail(p->l, "'%s': the %s at offset 0x%llx of '%s' pairs with "
                         "an %s but is not a load of an address",
                   p->o->path, riscv_elf_relocation_name(rela->type),
                   (unsigned long long)rela->offset,
                   rl_section_name(p->o, p->target),
                   riscv_elf_relocation_name(upper));
  }
  word = (word & ~0x707Fu) | RL_OPCODE_OP_IMM;
  riscv_elf_write(site, word, 4);
  return 1;
}

static int rl_bad_site(const RlPatch *p, const RiscvElfRela *rela,
                       const char *what) {
  return rl_fail(p->l, "'%s': the %s against '%s' at offset 0x%llx of '%s' "
                       "%s",
                 p->o->path, riscv_elf_relocation_name(rela->type),
                 rl_symbol_name(p->o, rela->symbol),
                 (unsigned long long)rela->offset,
                 rl_section_name(p->o, p->target), what);
}

static int rl_lo12_fits(uint32_t word, int store_form) {
  uint32_t opcode = word & 0x7Fu;
  if (store_form) {
    return opcode == 0x23u || opcode == 0x27u;
  }
  return opcode == RL_OPCODE_LOAD || opcode == 0x07u ||
         opcode == RL_OPCODE_OP_IMM || opcode == 0x1Bu ||
         opcode == RL_OPCODE_JALR;
}

static int rl_is_tls_symbol(const RlPatch *p, size_t symbol) {
  const RiscvElfSymbol *s = &p->o->symbols[symbol];
  if (rl_type(s) == RISCV_ELF_STT_TLS) {
    return 1;
  }
  return s->shndx != RISCV_ELF_SHN_UNDEF && s->shndx < p->o->section_count &&
         (p->o->kind[s->shndx] == RL_TDATA || p->o->kind[s->shndx] == RL_TBSS);
}

static int rl_tp_offset(const RlPatch *p, const RiscvElfRela *rela,
                        int64_t *offset) {
  if (!rl_is_tls_symbol(p, rela->symbol)) {
    return rl_fail(p->l, "'%s': the %s at offset 0x%llx of '%s' names '%s', "
                         "which is not thread-local",
                   p->o->path, riscv_elf_relocation_name(rela->type),
                   (unsigned long long)rela->offset,
                   rl_section_name(p->o, p->target),
                   rl_symbol_name(p->o, rela->symbol));
  }
  *offset = (int64_t)(RL_TLS_RESERVE + p->o->address[rela->symbol] +
                      (uint64_t)rela->addend);
  return 1;
}

static int rl_apply_tls_upper(const RlPatch *p, const RiscvElfRela *rela) {
  unsigned char *site = p->bytes + rela->offset;
  uint32_t want = rela->type == RL_R_TLS_GOT_HI20 ? RL_OPCODE_AUIPC : 0x37u;
  int64_t offset;
  if (!rl_where(p, rela, 4) || !rl_tp_offset(p, rela, &offset)) {
    return 0;
  }
  if ((riscv_elf_read(site, 4) & 0x7Fu) != want) {
    return rl_bad_site(p, rela, want == 0x37u ? "is not on a lui"
                                              : "is not on an auipc");
  }
  riscv_elf_write(site, (riscv_elf_read(site, 4) & ~0x7Fu) | 0x37u, 4);
  if (!riscv_elf_patch_upper(site, offset)) {
    return rl_bad_site(p, rela, "is out of reach of a lui");
  }
  return 1;
}

static int rl_apply_tls_lower(const RlPatch *p, const RiscvElfRela *rela) {
  int store_form = rela->type == RL_R_TPREL_LO12_S;
  int64_t offset;
  if (!rl_where(p, rela, 4) || !rl_tp_offset(p, rela, &offset)) {
    return 0;
  }
  if (!rl_lo12_fits((uint32_t)riscv_elf_read(p->bytes + rela->offset, 4),
                    store_form)) {
    return rl_bad_site(p, rela, store_form ? "is not on a store"
                                           : "is not on an instruction with "
                                             "a 12-bit immediate");
  }
  riscv_elf_patch_lower(p->bytes + rela->offset, offset, store_form);
  return 1;
}

static int rl_apply_tls_add(const RlPatch *p, const RiscvElfRela *rela) {
  int64_t offset;
  return rl_where(p, rela, 4) && rl_tp_offset(p, rela, &offset);
}

static int rl_apply_lower(const RlPatch *p, const RiscvElfRela *rela) {
  RiscvElfRela upper;
  if (!rl_where(p, rela, 4)) {
    return 0;
  }
  if (rela->addend != 0) {
    return rl_fail(p->l, "'%s': the %s at offset 0x%llx of '%s' carries an "
                         "addend, which the psABI leaves unused",
                   p->o->path, riscv_elf_relocation_name(rela->type),
                   (unsigned long long)rela->offset,
                   rl_section_name(p->o, p->target));
  }
  if (!rl_find_upper(p, rela, &upper) || !rl_where(p, &upper, 4)) {
    return 0;
  }
  if ((upper.type == RL_R_GOT_HI20 || upper.type == RL_R_TLS_GOT_HI20) &&
      !rl_import_of(p, upper.symbol) &&
      !rl_got_to_address(p, rela, upper.type)) {
    return 0;
  }
  if (upper.type == RL_R_TLS_GOT_HI20) {
    int64_t offset;
    if (!rl_tp_offset(p, &upper, &offset)) {
      return 0;
    }
    riscv_elf_patch_lower(p->bytes + rela->offset, offset, 0);
    return 1;
  }
  riscv_elf_patch_lower(p->bytes + rela->offset, rl_displacement(p, &upper),
                        rela->type == RISCV_ELF_R_PCREL_LO12_S);
  return 1;
}

static int rl_moves(const RlPatch *p, size_t symbol) {
  const RiscvElfSymbol *s = &p->o->symbols[symbol];
  const RlGlobal *global;
  if (s->shndx == RISCV_ELF_SHN_ABS) {
    return 0;
  }
  if (s->shndx != RISCV_ELF_SHN_UNDEF) {
    return 1;
  }
  global = rl_global_slot(p->l, rl_symbol_name(p->o, symbol));
  if (!global->name) {
    return riscv_elf_is_linux_layout_symbol(rl_symbol_name(p->o, symbol));
  }
  return global->rank == RL_RANK_COMMON ||
         p->l->objects[global->object].symbols[global->symbol].shndx !=
             RISCV_ELF_SHN_ABS;
}

static int rl_add_relative(const RlPatch *p, const RiscvElfRela *rela,
                           uint64_t value) {
  RlLink *l = p->l;
  RiscvElfRela out;
  uint64_t place = p->address + rela->offset;
  if (p->o->kind[p->target] == RL_TEXT) {
    return rl_fail(l, "'%s': the %s against '%s' in '%s' puts an address in "
                      "code, which cannot move in a position-independent "
                      "executable",
                   p->o->path, riscv_elf_relocation_name(rela->type),
                   rl_symbol_name(p->o, rela->symbol),
                   rl_section_name(p->o, p->target));
  }
  if (p->o->kind[p->target] == RL_TDATA) {
    place += l->tls_address;
  }
  if (l->rela_used + l->rela_back >= l->rela_slots) {
    return rl_fail(l, "more run-time relocations than were counted");
  }
  memset(&out, 0, sizeof(out));
  out.offset = place;
  out.type = RL_R_RELATIVE;
  out.addend = (int64_t)value;
  riscv_elf_encode_rela(l->out[RL_RODATA].bytes + l->rela_offset +
                            l->rela_used * riscv_elf_rela_size(l->xlen),
                        l->xlen, &out);
  l->rela_used++;
  return 1;
}

static uint32_t rl_dynsym_of(const RlLink *l, const RlDynName *im) {
  return (uint32_t)(1 + (size_t)(im - l->imports));
}

static int rl_put_dynamic_rela(RlLink *l, uint64_t place, uint32_t type,
                               uint32_t symbol, int64_t addend) {
  RiscvElfRela out;
  size_t at;
  if (l->rela_used + l->rela_back >= l->rela_slots) {
    return rl_fail(l, "more run-time relocations than were counted");
  }
  at = l->rela_slots - 1 - l->rela_back++;
  out.offset = place;
  out.type = type;
  out.symbol = symbol;
  out.addend = addend;
  riscv_elf_encode_rela(l->out[RL_RODATA].bytes + l->rela_offset +
                            at * riscv_elf_rela_size(l->xlen),
                        l->xlen, &out);
  return 1;
}

static int rl_apply_import(const RlPatch *p, const RiscvElfRela *rela,
                           const RlDynName *im, size_t width) {
  if (width != rl_word(p->l)) {
    return rl_bad_site(p, rela, "holds the address of an imported symbol in "
                                "fewer bytes than a pointer");
  }
  if (p->o->kind[p->target] == RL_TEXT) {
    return rl_bad_site(p, rela, "puts the address of an imported symbol in "
                                "code, which the loader does not write");
  }
  riscv_elf_write(p->bytes + rela->offset, 0, width);
  return rl_put_dynamic_rela(p->l, p->address + rela->offset,
                             rl_pointer_type(p->l), rl_dynsym_of(p->l, im),
                             rela->addend);
}

static int rl_apply_absolute(const RlPatch *p, const RiscvElfRela *rela,
                             size_t width) {
  const RlDynName *im = rl_import_of(p, rela->symbol);
  uint64_t value;
  if (!rl_where(p, rela, width)) {
    return 0;
  }
  if (im) {
    return rl_apply_import(p, rela, im, width);
  }
  value = p->o->address[rela->symbol] + (uint64_t)rela->addend;
  if (p->l->pie && rl_moves(p, rela->symbol)) {
    if (width != rl_word(p->l)) {
      return rl_bad_site(p, rela, "holds an address narrower than a "
                                  "pointer, which cannot move in a "
                                  "position-independent executable");
    }
    if (!rl_add_relative(p, rela, value)) {
      return 0;
    }
  }
  if (width == 4 && p->l->xlen == 64 && value > 0xFFFFFFFFu &&
      (int64_t)value != (int32_t)value) {
    return rl_fail(p->l, "'%s': the address of '%s' does not fit the "
                         "R_RISCV_32 at offset 0x%llx of '%s'",
                   p->o->path, rl_symbol_name(p->o, rela->symbol),
                   (unsigned long long)rela->offset,
                   rl_section_name(p->o, p->target));
  }
  riscv_elf_write(p->bytes + rela->offset, value, width);
  return 1;
}

static const char *rl_unsupported_note(uint32_t type) {
  if ((type >= 6u && type <= 12u) || type == 22u ||
      (type >= 62u && type <= 65u)) {
    return ": this thread-local storage model needs a dynamic linker; build "
           "with -ftls-model=initial-exec or local-exec";
  }
  if (type == 3u || type == 4u || type == 5u || type == 58u) {
    return ": it belongs in an executable or shared object, not an object "
           "file";
  }
  return "";
}

static uint64_t rl_value(const RlPatch *p, const RiscvElfRela *rela) {
  return p->o->address[rela->symbol] + (uint64_t)rela->addend;
}

static int rl_apply_gprel(const RlPatch *p, const RiscvElfRela *rela) {
  int64_t distance;
  if (!rl_where(p, rela, 4)) {
    return 0;
  }
  distance = (int64_t)(rl_value(p, rela) - rl_gp_address(p->l));
  if (p->l->xlen == 32) {
    distance = (int64_t)(int32_t)(uint32_t)distance;
  }
  if (distance < -2048 || distance > 2047) {
    return rl_bad_site(p, rela, "is too far from the global pointer");
  }
  riscv_elf_patch_lower(p->bytes + rela->offset, distance,
                        rela->type == RL_R_GPREL_S);
  return 1;
}

static int rl_fixed_address(const RlPatch *p, const RiscvElfRela *rela) {
  if (p->l->pie && rl_moves(p, rela->symbol)) {
    return rl_bad_site(p, rela, "is an absolute address, which cannot move "
                                "in a position-independent executable; "
                                "build the object with -fPIE");
  }
  return 1;
}

static int rl_apply_hi20(const RlPatch *p, const RiscvElfRela *rela) {
  unsigned char *site = p->bytes + rela->offset;
  int64_t value = (int64_t)rl_value(p, rela);
  if (!rl_where(p, rela, 4) || !rl_fixed_address(p, rela)) {
    return 0;
  }
  if ((riscv_elf_read(site, 4) & 0x7Fu) != 0x37u) {
    return rl_bad_site(p, rela, "is not on a lui");
  }
  if (p->l->xlen == 32) {
    value = (int64_t)(uint32_t)value;
    if (value > 2147483647LL - 0x800LL) {
      value -= 4294967296LL;
    }
  }
  if (!riscv_elf_patch_upper(site, value)) {
    return rl_bad_site(p, rela, "needs an address in the lowest or highest "
                                "2 GiB, which a lui reaches");
  }
  return 1;
}

static int rl_apply_rvc_lui(const RlPatch *p, const RiscvElfRela *rela) {
  unsigned char *site = p->bytes + rela->offset;
  int64_t value = (int64_t)rl_value(p, rela);
  int64_t upper;
  uint32_t word;
  if (!rl_where(p, rela, 2) || !rl_fixed_address(p, rela)) {
    return 0;
  }
  word = (uint32_t)riscv_elf_read(site, 2);
  if ((word & 0xE003u) != 0x6001u) {
    return rl_bad_site(p, rela, "is not on a c.lui");
  }
  if (p->l->xlen == 32) {
    value = (int64_t)(int32_t)(uint32_t)value;
  }
  upper = (value + 0x800) >> 12;
  if (upper == 0 || upper < -32 || upper > 31) {
    return rl_bad_site(p, rela, "needs an address that a c.lui reaches");
  }
  word = (word & ~0x107Cu) | ((((uint32_t)upper >> 5) & 1u) << 12) |
         (((uint32_t)upper & 31u) << 2);
  riscv_elf_write(site, word, 2);
  return 1;
}

static int rl_apply_lo12(const RlPatch *p, const RiscvElfRela *rela,
                         int store_form) {
  if (!rl_where(p, rela, 4) || !rl_fixed_address(p, rela)) {
    return 0;
  }
  if (!rl_lo12_fits((uint32_t)riscv_elf_read(p->bytes + rela->offset, 4),
                    store_form)) {
    return rl_bad_site(p, rela, store_form ? "is not on a store"
                                           : "is not on an instruction with "
                                             "a 12-bit immediate");
  }
  riscv_elf_patch_lower(p->bytes + rela->offset, (int64_t)rl_value(p, rela),
                        store_form);
  return 1;
}

static uint32_t rl_bits(uint64_t value, int low, int width, int at) {
  return (uint32_t)((value >> low) & ((1u << width) - 1u)) << at;
}

static uint32_t rl_jump_field(uint32_t type, uint64_t v, uint32_t *keep) {
  switch (type) {
  case RL_R_BRANCH:
    *keep = 0x01FFF07Fu;
    return rl_bits(v, 12, 1, 31) | rl_bits(v, 5, 6, 25) | rl_bits(v, 1, 4, 8) |
           rl_bits(v, 11, 1, 7);
  case RL_R_JAL:
    *keep = 0x00000FFFu;
    return rl_bits(v, 20, 1, 31) | rl_bits(v, 1, 10, 21) |
           rl_bits(v, 11, 1, 20) | rl_bits(v, 12, 8, 12);
  case RL_R_RVC_BRANCH:
    *keep = 0xE383u;
    return rl_bits(v, 8, 1, 12) | rl_bits(v, 3, 2, 10) | rl_bits(v, 6, 2, 5) |
           rl_bits(v, 1, 2, 3) | rl_bits(v, 5, 1, 2);
  default:
    *keep = 0xE003u;
    return rl_bits(v, 11, 1, 12) | rl_bits(v, 4, 1, 11) |
           rl_bits(v, 8, 2, 9) | rl_bits(v, 10, 1, 8) | rl_bits(v, 6, 1, 7) |
           rl_bits(v, 7, 1, 6) | rl_bits(v, 1, 3, 3) | rl_bits(v, 5, 1, 2);
  }
}

static int64_t rl_jump_reach(uint32_t type) {
  switch (type) {
  case RL_R_BRANCH:
    return 4096;
  case RL_R_JAL:
    return 1048576;
  case RL_R_RVC_BRANCH:
    return 256;
  default:
    return 2048;
  }
}

static int rl_jump_fits(uint32_t type, uint32_t word, int xlen) {
  uint32_t quadrant = word & 3u;
  uint32_t funct3 = (word >> 13) & 7u;
  switch (type) {
  case RL_R_BRANCH:
    return (word & 0x7Fu) == 0x63u;
  case RL_R_JAL:
    return (word & 0x7Fu) == 0x6Fu;
  case RL_R_RVC_BRANCH:
    return quadrant == 1u && (funct3 == 6u || funct3 == 7u);
  default:
    return quadrant == 1u && (funct3 == 5u || (funct3 == 1u && xlen == 32));
  }
}

static int rl_apply_jump(const RlPatch *p, const RiscvElfRela *rela) {
  size_t width =
      rela->type == RL_R_BRANCH || rela->type == RL_R_JAL ? 4u : 2u;
  int64_t reach = rl_jump_reach(rela->type);
  unsigned char *site = p->bytes + rela->offset;
  int64_t displacement;
  uint32_t keep;
  uint32_t field;
  if (!rl_where(p, rela, width)) {
    return 0;
  }
  if (!rl_jump_fits(rela->type, (uint32_t)riscv_elf_read(site, width),
                    p->l->xlen)) {
    return rl_bad_site(p, rela, "is not on the instruction it relocates");
  }
  displacement = rl_displacement(p, rela);
  if (displacement < -reach || displacement >= reach) {
    return rl_bad_site(p, rela, "cannot reach its target");
  }
  if (displacement & 1) {
    return rl_bad_site(p, rela, "has an odd target");
  }
  field = rl_jump_field(rela->type, (uint64_t)displacement, &keep);
  riscv_elf_write(site, (riscv_elf_read(site, width) & keep) | field, width);
  return 1;
}

static size_t rl_data_width(uint32_t type) {
  switch (type) {
  case RL_R_ADD16:
  case RL_R_SUB16:
  case RL_R_SET16:
    return 2;
  case RL_R_ADD32:
  case RL_R_SUB32:
  case RL_R_SET32:
  case RL_R_32_PCREL:
    return 4;
  case RL_R_ADD64:
  case RL_R_SUB64:
    return 8;
  default:
    return 1;
  }
}

static uint64_t rl_data_result(uint32_t type, uint64_t old, uint64_t value) {
  switch (type) {
  case RL_R_ADD8:
  case RL_R_ADD16:
  case RL_R_ADD32:
  case RL_R_ADD64:
    return old + value;
  case RL_R_SUB8:
  case RL_R_SUB16:
  case RL_R_SUB32:
  case RL_R_SUB64:
    return old - value;
  case RL_R_SUB6:
    return (old & 0xC0u) | ((old - value) & 0x3Fu);
  case RL_R_SET6:
    return (old & 0xC0u) | (value & 0x3Fu);
  default:
    return value;
  }
}

static int rl_apply_data(const RlPatch *p, const RiscvElfRela *rela) {
  size_t width = rl_data_width(rela->type);
  unsigned char *site = p->bytes + rela->offset;
  uint64_t value;
  if (!rl_where(p, rela, width)) {
    return 0;
  }
  value = rl_value(p, rela);
  if (rela->type == RL_R_32_PCREL) {
    int64_t displacement = rl_displacement(p, rela);
    if (displacement != (int32_t)displacement) {
      return rl_bad_site(p, rela, "cannot reach its target");
    }
    value = (uint64_t)displacement;
  }
  riscv_elf_write(site,
                  rl_data_result(rela->type, riscv_elf_read(site, width),
                                 value),
                  width);
  return 1;
}

static int rl_apply_align(const RlPatch *p, const RiscvElfRela *rela) {
  if (rela->addend < 0) {
    return rl_bad_site(p, rela, "has a negative size");
  }
  return rl_where(p, rela, (size_t)rela->addend);
}

static int rl_relative_reaches(const RlPatch *p, const RiscvElfRela *rela) {
  if (p->l->pie && !rl_moves(p, rela->symbol)) {
    return rl_bad_site(p, rela, "reaches a fixed address from code that "
                                "moves, which a position-independent "
                                "executable cannot do");
  }
  return 1;
}

static int rl_apply_known(const RlPatch *p, const RiscvElfRela *rela,
                          int *known) {
  *known = 1;
  switch (rela->type) {
  case RISCV_ELF_R_NONE:
  case RL_R_RELAX:
    return 1;
  case RL_R_ALIGN:
    return rl_apply_align(p, rela);
  case RISCV_ELF_R_32:
    return rl_apply_absolute(p, rela, 4);
  case RISCV_ELF_R_CALL:
  case RISCV_ELF_R_CALL_PLT:
    return rl_apply_call(p, rela);
  case RISCV_ELF_R_PCREL_HI20:
  case RL_R_GOT_HI20:
    return rl_where(p, rela, 4) &&
           (rl_import_of(p, rela->symbol) || rl_relative_reaches(p, rela)) &&
           rl_patch_upper(p, rela, rl_displacement(p, rela));
  case RISCV_ELF_R_PCREL_LO12_I:
  case RISCV_ELF_R_PCREL_LO12_S:
    return rl_apply_lower(p, rela);
  case RL_R_GPREL_I:
  case RL_R_GPREL_S:
    return rl_apply_gprel(p, rela);
  case RL_R_HI20:
    return rl_apply_hi20(p, rela);
  case RL_R_RVC_LUI:
    return rl_apply_rvc_lui(p, rela);
  case RL_R_LO12_I:
  case RL_R_LO12_S:
    return rl_apply_lo12(p, rela, rela->type == RL_R_LO12_S);
  case RL_R_BRANCH:
  case RL_R_JAL:
  case RL_R_RVC_BRANCH:
  case RL_R_RVC_JUMP:
    return rl_apply_jump(p, rela);
  case RL_R_TPREL_HI20:
  case RL_R_TLS_GOT_HI20:
    return rl_apply_tls_upper(p, rela);
  case RL_R_TPREL_LO12_I:
  case RL_R_TPREL_LO12_S:
    return rl_apply_tls_lower(p, rela);
  case RL_R_TPREL_ADD:
    return rl_apply_tls_add(p, rela);
  default:
    *known = 0;
    return 0;
  }
}

static int rl_is_tls_type(uint32_t type) {
  return type == RL_R_TLS_GOT_HI20 || type == RL_R_TPREL_HI20 ||
         type == RL_R_TPREL_LO12_I || type == RL_R_TPREL_LO12_S ||
         type == RL_R_TPREL_ADD || type == RISCV_ELF_R_NONE ||
         type == RL_R_RELAX || (type >= 6u && type <= 12u) || type == 22u ||
         (type >= 62u && type <= 65u);
}

static int rl_is_data_type(uint32_t type) {
  return (type >= RL_R_ADD8 && type <= RL_R_SUB64) ||
         (type >= RL_R_SUB6 && type <= RL_R_32_PCREL);
}

static int rl_import_reached(const RlLink *l, uint32_t type) {
  return type == RISCV_ELF_R_CALL || type == RISCV_ELF_R_CALL_PLT ||
         type == RL_R_GOT_HI20 || type == RISCV_ELF_R_NONE ||
         type == RL_R_RELAX ||
         (l->shared && type == rl_pointer_type(l));
}

static int rl_apply(const RlPatch *p, const RiscvElfRela *rela) {
  int known = 0;
  int ok;
  if (rela->symbol >= p->o->symbol_count) {
    return rl_where(p, rela, 0);
  }
  if (rl_import_of(p, rela->symbol) && !rl_import_reached(p->l, rela->type)) {
    return rl_bad_site(
        p, rela,
        p->l->shared
            ? "reaches a symbol the library imports, which only a call, a GOT "
              "load or a pointer in data can do; a variable from another "
              "module is not reached by address: call a function of that "
              "module that reads or writes it"
        : rl_import_of(p, rela->symbol)->type == RISCV_ELF_STT_FUNC
            ? "takes the address of a shared library's function, which the "
              "program can only call: have the library return the pointer"
            : "reaches a variable of a shared library, which would need a "
              "copy relocation, and the library keeps using its own copy: "
              "call a library function that reads or writes it");
  }
  if (rela->symbol != 0 && rl_is_tls_symbol(p, rela->symbol) &&
      !rl_is_tls_type(rela->type)) {
    return rl_fail(p->l, "'%s': relocation %s against the thread-local '%s' "
                         "in '%s' is not supported",
                   p->o->path, riscv_elf_relocation_name(rela->type),
                   rl_symbol_name(p->o, rela->symbol),
                   rl_section_name(p->o, p->target));
  }
  ok = rl_apply_known(p, rela, &known);
  if (known) {
    return ok;
  }
  if (rl_is_data_type(rela->type)) {
    return rl_apply_data(p, rela);
  }
  if (rela->type == RISCV_ELF_R_64 && p->l->xlen == 64) {
    return rl_apply_absolute(p, rela, 8);
  }
  return rl_fail(p->l, "'%s': relocation %s (type %u) against '%s' in '%s' "
                       "is not supported%s",
                 p->o->path, riscv_elf_relocation_name(rela->type),
                 (unsigned)rela->type, rl_symbol_name(p->o, rela->symbol),
                 rl_section_name(p->o, p->target),
                 rl_unsupported_note(rela->type));
}

static int rl_relocate_section(RlLink *l, const RlObject *o, size_t index) {
  const RiscvElfSection *table = &o->sections[index];
  RlPatch p;
  size_t i;
  int ok = 1;
  memset(&p, 0, sizeof(p));
  p.l = l;
  p.o = o;
  p.target = table->info;
  if (p.target >= o->section_count) {
    return rl_fail(l, "'%s': '%s' relocates a section that does not exist",
                   o->path, rl_section_name(o, index));
  }
  if (o->kind[p.target] == RL_NONE) {
    return 1;
  }
  if (o->kind[p.target] == RL_BSS || o->kind[p.target] == RL_TBSS) {
    return rl_fail(l, "'%s': '%s' relocates a section with no bytes", o->path,
                   rl_section_name(o, index));
  }
  p.relas = o->data + table->offset;
  p.count = (size_t)(table->size / riscv_elf_rela_size(l->xlen));
  p.bytes = l->out[o->kind[p.target]].bytes + o->placed[p.target];
  p.address = rl_section_address(l, o, p.target);
  if (!rl_index_uppers(&p)) {
    return 0;
  }
  for (i = 0; ok && i < p.count; i++) {
    RiscvElfRela rela;
    rl_read_rela(&p, i, &rela);
    ok = rl_apply(&p, &rela);
  }
  free(p.uppers);
  return ok;
}

static int rl_relocate(RlLink *l) {
  size_t i;
  size_t k;
  for (i = 0; i < l->object_count; i++) {
    const RlObject *o = &l->objects[i];
    for (k = 0; k < o->section_count; k++) {
      if (o->sections[k].type == RISCV_ELF_SHT_RELA &&
          !rl_relocate_section(l, o, k)) {
        return 0;
      }
    }
  }
  return 1;
}

typedef struct {
  RiscvElfBuffer image;
  RiscvElfBuffer symtab;
  RiscvElfBuffer strtab;
  RiscvElfBuffer shstrtab;
  uint32_t first_global;
  uint32_t symbol_count;
} RlImage;

static int rl_put_symbol(RlLink *l, RlImage *image, const RlObject *o,
                         size_t index) {
  const RiscvElfSymbol *s = &o->symbols[index];
  RiscvElfSymbol out = *s;
  unsigned char entry[24];
  if (!riscv_elf_buffer_string(&image->strtab, rl_symbol_name(o, index),
                               &out.name)) {
    return 0;
  }
  out.value = o->address[index];
  if (s->shndx == RISCV_ELF_SHN_COMMON) {
    out.shndx = RL_BSS + 1;
    out.info = (unsigned char)((s->info & 0xF0u) | RISCV_ELF_STT_OBJECT);
  } else {
    out.shndx = s->shndx == RISCV_ELF_SHN_ABS
                    ? RISCV_ELF_SHN_ABS
                    : (uint16_t)(o->kind[s->shndx] + 1);
  }
  riscv_elf_encode_symbol(entry, l->xlen, &out);
  image->symbol_count++;
  return riscv_elf_buffer_put(&image->symtab, entry,
                              riscv_elf_symbol_size(l->xlen));
}

static int rl_symbol_is_kept(const RlLink *l, size_t object, size_t index,
                             unsigned bind) {
  const RlObject *o = &l->objects[object];
  const RiscvElfSymbol *s = &o->symbols[index];
  const char *name = rl_symbol_name(o, index);
  unsigned own = rl_binding(s) == RISCV_ELF_STB_WEAK ? RISCV_ELF_STB_GLOBAL
                                                     : rl_binding(s);
  if (own != bind || s->shndx == RISCV_ELF_SHN_UNDEF ||
      rl_type(s) == RISCV_ELF_STT_SECTION ||
      rl_type(s) == RISCV_ELF_STT_FILE) {
    return 0;
  }
  if (bind == RISCV_ELF_STB_GLOBAL && !rl_is_winner(l, object, index)) {
    return 0;
  }
  if (s->shndx == RISCV_ELF_SHN_COMMON) {
    return 1;
  }
  if (s->shndx != RISCV_ELF_SHN_ABS && o->kind[s->shndx] == RL_NONE) {
    return 0;
  }
  return !(name[0] == '.' && name[1] == 'L') && name[0] != '\0';
}

static int rl_build_symbols(RlLink *l, RlImage *image) {
  unsigned char zero[24];
  unsigned bind;
  size_t i;
  size_t k;
  memset(zero, 0, sizeof(zero));
  if (!riscv_elf_buffer_string(&image->strtab, NULL, &image->first_global) ||
      !riscv_elf_buffer_put(&image->symtab, zero,
                            riscv_elf_symbol_size(l->xlen))) {
    return 0;
  }
  image->symbol_count = 1;
  for (bind = RISCV_ELF_STB_LOCAL; bind <= RISCV_ELF_STB_GLOBAL; bind++) {
    if (bind == RISCV_ELF_STB_GLOBAL) {
      image->first_global = image->symbol_count;
    }
    for (i = 0; i < l->object_count; i++) {
      const RlObject *o = &l->objects[i];
      for (k = 1; k < o->symbol_count; k++) {
        if (rl_symbol_is_kept(l, i, k, bind) &&
            !rl_put_symbol(l, image, o, k)) {
          return 0;
        }
      }
    }
  }
  return 1;
}

static int rl_put_segment(RlLink *l, RlImage *image, size_t index,
                          const RiscvElfSegment *segment) {
  size_t at = riscv_elf_header_size(l->xlen) +
              index * riscv_elf_segment_size(l->xlen);
  if (at + riscv_elf_segment_size(l->xlen) > image->image.size) {
    return 0;
  }
  riscv_elf_encode_segment(image->image.data + at, l->xlen, segment);
  return 1;
}

static int rl_write_segments(RlLink *l, RlImage *image) {
  RiscvElfSegment s;
  size_t index = 0;
  memset(&s, 0, sizeof(s));
  if (l->dynamic) {
    s.type = 3u;
    s.flags = RISCV_ELF_PF_R;
    s.offset = l->out[RL_RODATA].file_offset + l->interp_offset;
    s.vaddr = l->out[RL_RODATA].address + l->interp_offset;
    s.filesz = strlen(l->interp) + 1;
    s.memsz = s.filesz;
    s.align = 1;
    if (!rl_put_segment(l, image, index++, &s)) {
      return 0;
    }
    memset(&s, 0, sizeof(s));
  }
  s.type = RISCV_ELF_PT_LOAD;
  s.align = RISCV_LINK_PAGE;
  s.flags = RISCV_ELF_PF_R | RISCV_ELF_PF_X;
  s.offset = 0;
  s.vaddr = l->base;
  s.filesz = l->out[RL_TEXT].file_offset + l->out[RL_TEXT].size;
  s.memsz = s.filesz;
  if (!rl_put_segment(l, image, index++, &s)) {
    return 0;
  }
  if (l->out[RL_RODATA].size) {
    s.flags = l->pie ? RISCV_ELF_PF_R | RISCV_ELF_PF_W : RISCV_ELF_PF_R;
    s.offset = l->out[RL_RODATA].file_offset;
    s.vaddr = l->out[RL_RODATA].address;
    s.filesz = l->out[RL_RODATA].size;
    s.memsz = s.filesz;
    if (!rl_put_segment(l, image, index++, &s)) {
      return 0;
    }
  }
  if (rl_has_writable(l)) {
    s.flags = RISCV_ELF_PF_R | RISCV_ELF_PF_W;
    s.offset = l->tls ? l->out[RL_TDATA].file_offset
                      : l->out[RL_DATA].file_offset;
    s.vaddr = l->tls ? l->tls_address : l->out[RL_DATA].address;
    s.filesz = l->out[RL_DATA].file_offset + l->out[RL_DATA].size - s.offset;
    s.memsz = l->out[RL_BSS].address + l->out[RL_BSS].size - s.vaddr;
    if (!rl_put_segment(l, image, index++, &s)) {
      return 0;
    }
  }
  if (l->tls) {
    s.type = RISCV_ELF_PT_TLS;
    s.flags = RISCV_ELF_PF_R;
    s.offset = l->out[RL_TDATA].file_offset;
    s.vaddr = l->tls_address;
    s.filesz = l->out[RL_TDATA].size;
    s.memsz = l->tls_memsz;
    s.align = l->tls_align;
    if (!rl_put_segment(l, image, index++, &s)) {
      return 0;
    }
  }
  if (l->pie || l->dynamic) {
    s.type = RISCV_ELF_PT_DYNAMIC;
    s.flags = RISCV_ELF_PF_R | RISCV_ELF_PF_W;
    s.offset = l->out[RL_DATA].file_offset + l->dynamic_offset;
    s.vaddr = l->out[RL_DATA].address + l->dynamic_offset;
    s.filesz = l->dynamic_entries * 2 * rl_word(l);
    s.memsz = s.filesz;
    s.align = rl_word(l);
    if (!rl_put_segment(l, image, index++, &s)) {
      return 0;
    }
  }
  memset(&s, 0, sizeof(s));
  s.type = RISCV_ELF_PT_GNU_STACK;
  s.flags = RISCV_ELF_PF_R | RISCV_ELF_PF_W;
  s.align = 16;
  return rl_put_segment(l, image, index, &s);
}

static int rl_write_contents(RlLink *l, RlImage *image) {
  size_t k;
  size_t headers = riscv_elf_header_size(l->xlen) +
                   l->segment_count * riscv_elf_segment_size(l->xlen);
  if (!riscv_elf_buffer_zeros(&image->image, headers)) {
    return 0;
  }
  static const int order[] = {RL_TEXT, RL_RODATA, RL_TDATA, RL_DATA};
  for (k = 0; k < sizeof(order) / sizeof(order[0]); k++) {
    const RlOutput *out = &l->out[order[k]];
    if (order[k] == RL_TDATA && !l->tls) {
      continue;
    }
    if (image->image.size > out->file_offset ||
        !riscv_elf_buffer_zeros(&image->image, (size_t)out->file_offset -
                                                   image->image.size) ||
        !riscv_elf_buffer_put(&image->image, out->bytes, (size_t)out->size)) {
      return 0;
    }
  }
  return 1;
}

static int rl_table(RlLink *l, RlImage *image, RiscvElfSection *section,
                    const char *name, uint32_t type,
                    const RiscvElfBuffer *content) {
  memset(section, 0, sizeof(*section));
  section->type = type;
  section->addralign = type == RISCV_ELF_SHT_SYMTAB ? (uint64_t)l->xlen / 8 : 1;
  if (!riscv_elf_buffer_string(&image->shstrtab, name, &section->name) ||
      !riscv_elf_buffer_align(&image->image, (size_t)section->addralign)) {
    return 0;
  }
  section->offset = image->image.size;
  section->size = content->size;
  return content == &image->shstrtab ||
         riscv_elf_buffer_put(&image->image, content->data, content->size);
}

static int rl_pie_sections(RlLink *l, RlImage *image,
                           RiscvElfSection *sections, size_t *count) {
  RiscvElfSection *rela = &sections[(*count)++];
  RiscvElfSection *dynamic = &sections[(*count)++];
  if (!riscv_elf_buffer_string(&image->shstrtab, ".rela.dyn", &rela->name) ||
      !riscv_elf_buffer_string(&image->shstrtab, ".dynamic",
                               &dynamic->name)) {
    return 0;
  }
  rela->type = RISCV_ELF_SHT_RELA;
  rela->flags = RISCV_ELF_SHF_ALLOC;
  rela->addr = l->out[RL_RODATA].address + l->rela_offset;
  rela->offset = l->out[RL_RODATA].file_offset + l->rela_offset;
  rela->size = l->rela_slots * riscv_elf_rela_size(l->xlen);
  rela->addralign = rl_word(l);
  rela->entsize = riscv_elf_rela_size(l->xlen);
  dynamic->type = RISCV_ELF_SHT_DYNAMIC;
  dynamic->flags = RISCV_ELF_SHF_ALLOC | RISCV_ELF_SHF_WRITE;
  dynamic->addr = l->out[RL_DATA].address + l->dynamic_offset;
  dynamic->offset = l->out[RL_DATA].file_offset + l->dynamic_offset;
  dynamic->size = l->dynamic_entries * 2 * rl_word(l);
  dynamic->addralign = rl_word(l);
  dynamic->entsize = 2 * rl_word(l);
  return 1;
}

static RiscvElfSection *rl_dyn_section(RlImage *image,
                                       RiscvElfSection *sections,
                                       size_t *count, const char *name,
                                       uint32_t type) {
  RiscvElfSection *s = &sections[(*count)++];
  memset(s, 0, sizeof(*s));
  s->type = type;
  s->flags = RISCV_ELF_SHF_ALLOC;
  if (!riscv_elf_buffer_string(&image->shstrtab, name, &s->name)) {
    return NULL;
  }
  return s;
}

static void rl_dyn_place(const RlLink *l, RiscvElfSection *s, int kind,
                         uint64_t offset, uint64_t size, uint64_t align) {
  s->addr = l->out[kind].address + offset;
  s->offset = l->out[kind].file_offset + offset;
  s->size = size;
  s->addralign = align;
}

static int rl_interp_section(RlLink *l, RlImage *image,
                             RiscvElfSection *sections, size_t *count) {
  RiscvElfSection *s = rl_dyn_section(image, sections, count, ".interp",
                                      RISCV_ELF_SHT_PROGBITS);
  if (!s) {
    return 0;
  }
  rl_dyn_place(l, s, RL_RODATA, l->interp_offset, strlen(l->interp) + 1, 1);
  return 1;
}

static int rl_shared_tables(RlLink *l, RlImage *image,
                            RiscvElfSection *sections, size_t *count) {
  uint64_t word = rl_word(l);
  uint32_t dynsym = (uint32_t)*count;
  RiscvElfSection *s;
  if (!(s = rl_dyn_section(image, sections, count, ".dynsym", 11u))) {
    return 0;
  }
  rl_dyn_place(l, s, RL_RODATA, l->dynsym_offset,
               rl_dynsym_count(l) * riscv_elf_symbol_size(l->xlen), word);
  s->entsize = riscv_elf_symbol_size(l->xlen);
  s->link = dynsym + 1;
  s->info = 1;
  if (!(s = rl_dyn_section(image, sections, count, ".dynstr",
                           RISCV_ELF_SHT_STRTAB))) {
    return 0;
  }
  rl_dyn_place(l, s, RL_RODATA, l->dynstr_offset, l->dynstr.size, 1);
  if (!(s = rl_dyn_section(image, sections, count, ".hash", 5u))) {
    return 0;
  }
  rl_dyn_place(l, s, RL_RODATA, l->hash_offset, l->hash.size, 4);
  s->entsize = 4;
  s->link = dynsym;
  if (!(s = rl_dyn_section(image, sections, count, ".gnu.hash",
                           0x6ffffff6u))) {
    return 0;
  }
  rl_dyn_place(l, s, RL_RODATA, l->gnuhash_offset, l->gnuhash.size, word);
  s->link = dynsym;
  sections[dynsym - 2].link = dynsym;
  sections[dynsym - 1].link = dynsym + 1;
  return 1;
}

static int rl_shared_plt(RlLink *l, RlImage *image, RiscvElfSection *sections,
                         size_t *count) {
  uint64_t word = rl_word(l);
  uint32_t dynsym = (uint32_t)*count - 4;
  RiscvElfSection *s;
  if (l->plt_count) {
    if (!(s = rl_dyn_section(image, sections, count, ".rela.plt",
                             RISCV_ELF_SHT_RELA))) {
      return 0;
    }
    rl_dyn_place(l, s, RL_RODATA, l->relaplt_offset,
                 l->plt_count * riscv_elf_rela_size(l->xlen), word);
    s->flags |= 0x40u;
    s->entsize = riscv_elf_rela_size(l->xlen);
    s->link = dynsym;
    s->info = (uint32_t)*count + 1;
    if (!(s = rl_dyn_section(image, sections, count, ".plt",
                             RISCV_ELF_SHT_PROGBITS))) {
      return 0;
    }
    s->flags |= RISCV_ELF_SHF_EXECINSTR;
    rl_dyn_place(l, s, RL_TEXT, l->plt_offset, l->plt_count * RL_PLT_ENTRY,
                 RL_PLT_ENTRY);
  }
  if (!(s = rl_dyn_section(image, sections, count, ".got",
                           RISCV_ELF_SHT_PROGBITS))) {
    return 0;
  }
  s->flags |= RISCV_ELF_SHF_WRITE;
  rl_dyn_place(l, s, RL_DATA, l->got_offset,
               (RL_GOT_RESERVED + l->plt_count + l->got_count) * word, word);
  s->entsize = word;
  return 1;
}

static int rl_write_sections(RlLink *l, RlImage *image,
                             RiscvElfHeader *header) {
  static const char *const names[RL_KINDS] = {
      ".text", ".rodata", ".data", ".bss", ".tdata", ".tbss"};
  static const uint64_t flags[RL_KINDS] = {
      RISCV_ELF_SHF_ALLOC | RISCV_ELF_SHF_EXECINSTR, RISCV_ELF_SHF_ALLOC,
      RISCV_ELF_SHF_ALLOC | RISCV_ELF_SHF_WRITE,
      RISCV_ELF_SHF_ALLOC | RISCV_ELF_SHF_WRITE,
      RISCV_ELF_SHF_ALLOC | RISCV_ELF_SHF_WRITE | RISCV_ELF_SHF_TLS,
      RISCV_ELF_SHF_ALLOC | RISCV_ELF_SHF_WRITE | RISCV_ELF_SHF_TLS};
  size_t kinds = l->tls ? RL_KINDS : RL_TDATA;
  RiscvElfSection sections[RL_KINDS + 14];
  unsigned char encoded[64];
  size_t count = 1;
  size_t k;
  memset(sections, 0, sizeof(sections));
  if (!riscv_elf_buffer_string(&image->shstrtab, NULL, &sections[0].name)) {
    return 0;
  }
  for (k = 0; k < kinds; k++) {
    RiscvElfSection *s = &sections[count++];
    if (!riscv_elf_buffer_string(&image->shstrtab, names[k], &s->name)) {
      return 0;
    }
    s->type = k == RL_BSS || k == RL_TBSS ? RISCV_ELF_SHT_NOBITS
                                          : RISCV_ELF_SHT_PROGBITS;
    s->flags = flags[k];
    s->addr = l->out[k].address + (k >= RL_TDATA ? l->tls_address : 0);
    s->offset = l->out[k].file_offset;
    s->size = l->out[k].size;
    s->addralign = l->out[k].alignment;
    if (l->pie && k == RL_RODATA) {
      s->size = l->rela_offset;
    } else if (l->dynamic && k == RL_RODATA) {
      s->size = l->interp_offset;
    } else if ((l->pie || l->dynamic) && k == RL_DATA) {
      s->size = l->dynamic_offset;
    } else if ((l->shared || l->dynamic) && k == RL_TEXT) {
      s->size = l->plt_offset;
    }
  }
  if (l->dynamic && !rl_interp_section(l, image, sections, &count)) {
    return 0;
  }
  if ((l->pie || l->dynamic) &&
      !rl_pie_sections(l, image, sections, &count)) {
    return 0;
  }
  if ((l->shared || l->dynamic) &&
      (!rl_shared_tables(l, image, sections, &count) ||
       !rl_shared_plt(l, image, sections, &count))) {
    return 0;
  }
  if (!l->strip) {
    if (!rl_table(l, image, &sections[count], ".symtab", RISCV_ELF_SHT_SYMTAB,
                  &image->symtab)) {
      return 0;
    }
    sections[count].entsize = riscv_elf_symbol_size(l->xlen);
    sections[count].link = (uint32_t)count + 1;
    sections[count].info = image->first_global;
    count++;
    if (!rl_table(l, image, &sections[count++], ".strtab",
                  RISCV_ELF_SHT_STRTAB, &image->strtab)) {
      return 0;
    }
  }
  if (!rl_table(l, image, &sections[count], ".shstrtab", RISCV_ELF_SHT_STRTAB,
                &image->shstrtab)) {
    return 0;
  }
  sections[count].size = image->shstrtab.size;
  if (!riscv_elf_buffer_put(&image->image, image->shstrtab.data,
                            image->shstrtab.size) ||
      !riscv_elf_buffer_align(&image->image, (size_t)l->xlen / 8)) {
    return 0;
  }
  header->shstrndx = (uint16_t)count;
  header->shnum = (uint16_t)(count + 1);
  header->shoff = image->image.size;
  for (k = 0; k <= count; k++) {
    riscv_elf_encode_section(encoded, l->xlen, &sections[k]);
    if (!riscv_elf_buffer_put(&image->image, encoded,
                              riscv_elf_section_size(l->xlen))) {
      return 0;
    }
  }
  return 1;
}

static void rl_fill_dynamic(RlLink *l) {
  uint64_t word = rl_word(l);
  uint64_t entries[RL_DYNAMIC_ENTRIES][2];
  unsigned char *at = l->out[RL_DATA].bytes + l->dynamic_offset;
  size_t k;
  entries[0][0] = 7;
  entries[0][1] = l->out[RL_RODATA].address + l->rela_offset;
  entries[1][0] = 8;
  entries[1][1] = l->rela_slots * riscv_elf_rela_size(l->xlen);
  entries[2][0] = 9;
  entries[2][1] = riscv_elf_rela_size(l->xlen);
  entries[3][0] = 0x6ffffff9u;
  entries[3][1] = l->rela_used;
  entries[4][0] = 0x6ffffffbu;
  entries[4][1] = 0x08000000u;
  entries[5][0] = 0;
  entries[5][1] = 0;
  for (k = 0; k < RL_DYNAMIC_ENTRIES; k++) {
    riscv_elf_write(at + 2 * k * word, entries[k][0], (size_t)word);
    riscv_elf_write(at + (2 * k + 1) * word, entries[k][1], (size_t)word);
  }
}

static void rl_put_dynamic(RlLink *l, size_t *count, uint64_t tag,
                           uint64_t value) {
  uint64_t word = rl_word(l);
  unsigned char *at = l->out[RL_DATA].bytes + l->dynamic_offset +
                      2 * (*count) * word;
  if (*count + 1 >= l->dynamic_entries) {
    return;
  }
  riscv_elf_write(at, tag, (size_t)word);
  riscv_elf_write(at + word, value, (size_t)word);
  (*count)++;
}

static void rl_fill_needed(RlLink *l, size_t *n) {
  size_t i;
  for (i = 0; i < l->lib_count; i++) {
    if (l->libs[i].needed) {
      rl_put_dynamic(l, n, 1, l->libs[i].string);
    }
  }
  if (l->runpath) {
    rl_put_dynamic(l, n, 29, l->runpath_string);
  }
  rl_put_dynamic(l, n, 21, 0);
}

static void rl_fill_shared_dynamic(RlLink *l) {
  uint64_t rodata = l->out[RL_RODATA].address;
  size_t n = 0;
  size_t i;
  if (l->soname) {
    rl_put_dynamic(l, &n, 14, l->soname_string);
  }
  if (l->shared) {
    for (i = 0; i < l->lib_count; i++) {
      if (l->libs[i].needed) {
        rl_put_dynamic(l, &n, 1, l->libs[i].string);
      }
    }
    rl_put_dynamic(l, &n, 16, 0);
  } else {
    rl_fill_needed(l, &n);
  }
  rl_put_dynamic(l, &n, 4, rodata + l->hash_offset);
  rl_put_dynamic(l, &n, 0x6ffffef5u, rodata + l->gnuhash_offset);
  rl_put_dynamic(l, &n, 5, rodata + l->dynstr_offset);
  rl_put_dynamic(l, &n, 6, rodata + l->dynsym_offset);
  rl_put_dynamic(l, &n, 10, l->dynstr.size);
  rl_put_dynamic(l, &n, 11, riscv_elf_symbol_size(l->xlen));
  rl_put_dynamic(l, &n, 7, rodata + l->rela_offset);
  rl_put_dynamic(l, &n, 8, l->rela_slots * riscv_elf_rela_size(l->xlen));
  rl_put_dynamic(l, &n, 9, riscv_elf_rela_size(l->xlen));
  rl_put_dynamic(l, &n, 0x6ffffff9u, l->rela_used);
  if (l->plt_count) {
    rl_put_dynamic(l, &n, 3, rl_got_slot(l, 0) - RL_GOT_RESERVED * rl_word(l));
    rl_put_dynamic(l, &n, 2, l->plt_count * riscv_elf_rela_size(l->xlen));
    rl_put_dynamic(l, &n, 20, 7);
    rl_put_dynamic(l, &n, 23, rodata + l->relaplt_offset);
  }
  rl_put_dynamic(l, &n, 30, l->shared ? 0x2u | 0x8u : 0x8u);
  rl_put_dynamic(l, &n, 0x6ffffffbu, 0x1u);
}

static int rl_put_dynsym(RlLink *l, size_t index, const RlDynName *d,
                         int defined) {
  RiscvElfSymbol out;
  unsigned char *at = l->out[RL_RODATA].bytes + l->dynsym_offset +
                      index * riscv_elf_symbol_size(l->xlen);
  memset(&out, 0, sizeof(out));
  out.name = d->string;
  out.info = (unsigned char)((d->bind << 4) | d->type);
  if (defined) {
    const RlObject *o = &l->objects[d->object];
    const RiscvElfSymbol *s = &o->symbols[d->symbol];
    const RlGlobal *slot = rl_global_slot(l, d->name);
    unsigned type = rl_type(s);
    if (!rl_global_address(l, slot, &out.value)) {
      return 0;
    }
    out.size = slot->rank == RL_RANK_COMMON ? slot->common_size : s->size;
    if (slot->rank == RL_RANK_COMMON) {
      type = RISCV_ELF_STT_OBJECT;
      out.shndx = RL_BSS + 1;
    } else {
      out.shndx = s->shndx == RISCV_ELF_SHN_ABS
                      ? RISCV_ELF_SHN_ABS
                      : (uint16_t)(o->kind[s->shndx] + 1);
    }
    out.info = (unsigned char)((rl_binding(s) << 4) | type);
    out.other = s->other & 3u;
    if (l->shared && type == RISCV_ELF_STT_OBJECT) {
      out.other = 3u;
    }
  }
  riscv_elf_encode_symbol(at, l->xlen, &out);
  return 1;
}

static void rl_put_plt(RlLink *l, size_t index) {
  unsigned char *site = l->out[RL_TEXT].bytes + l->plt_offset +
                        index * RL_PLT_ENTRY;
  uint64_t stub = l->out[RL_TEXT].address + l->plt_offset +
                  index * RL_PLT_ENTRY;
  int64_t reach = (int64_t)(rl_got_slot(l, index) - stub);
  uint32_t load = l->xlen == 64 ? 0x000E3E03u : 0x000E2E03u;
  if (l->xlen == 32) {
    reach = (int32_t)(uint32_t)reach;
  }
  riscv_elf_write(site, 0x00000E17u, 4);
  riscv_elf_write(site + 4, load, 4);
  riscv_elf_write(site + 8, 0x000E0367u, 4);
  riscv_elf_write(site + 12, 0x00000013u, 4);
  riscv_elf_patch_upper(site, reach);
  riscv_elf_patch_lower(site + 4, reach, 0);
}

static int rl_fill_imports(RlLink *l) {
  size_t i;
  for (i = 0; i < l->import_count; i++) {
    const RlDynName *im = &l->imports[i];
    if (!rl_put_dynsym(l, 1 + i, im, 0)) {
      return 0;
    }
    if (im->plt >= 0) {
      RiscvElfRela out;
      out.offset = rl_got_slot(l, (size_t)im->plt);
      out.type = RL_R_JUMP_SLOT;
      out.symbol = (uint32_t)(1 + i);
      out.addend = 0;
      riscv_elf_encode_rela(l->out[RL_RODATA].bytes + l->relaplt_offset +
                                (size_t)im->plt *
                                    riscv_elf_rela_size(l->xlen),
                            l->xlen, &out);
      rl_put_plt(l, (size_t)im->plt);
    }
    if (im->got >= 0 &&
        !rl_put_dynamic_rela(l, rl_got_slot(l, l->plt_count + (size_t)im->got),
                             rl_pointer_type(l), (uint32_t)(1 + i), 0)) {
      return 0;
    }
  }
  return 1;
}

static int rl_fill_shared(RlLink *l) {
  unsigned char *rodata = l->out[RL_RODATA].bytes;
  size_t i;
  if (l->dynamic) {
    memcpy(rodata + l->interp_offset, l->interp, strlen(l->interp) + 1);
  }
  memcpy(rodata + l->dynstr_offset, l->dynstr.data, l->dynstr.size);
  memcpy(rodata + l->hash_offset, l->hash.data, l->hash.size);
  memcpy(rodata + l->gnuhash_offset, l->gnuhash.data, l->gnuhash.size);
  for (i = 0; i < l->export_count; i++) {
    if (!rl_put_dynsym(l, 1 + l->import_count + i, &l->exports[i], 1)) {
      return 0;
    }
  }
  if (!rl_fill_imports(l)) {
    return 0;
  }
  rl_fill_shared_dynamic(l);
  return 1;
}

static int rl_write(RlLink *l, const char *output) {
  RlImage image;
  RiscvElfHeader header;
  int ok;
  memset(&image, 0, sizeof(image));
  memset(&header, 0, sizeof(header));
  header.type = l->pie ? RISCV_ELF_ET_DYN : RISCV_ELF_ET_EXEC;
  if ((l->shared || l->dynamic) && !rl_fill_shared(l)) {
    return 0;
  }
  if (l->pie && !l->shared) {
    rl_fill_dynamic(l);
  }
  header.machine = RISCV_ELF_MACHINE;
  header.entry = l->entry_address;
  header.flags = l->flags;
  header.phoff = riscv_elf_header_size(l->xlen);
  header.phnum = (uint16_t)l->segment_count;
  ok = rl_write_contents(l, &image) && rl_write_segments(l, &image) &&
       (l->strip || rl_build_symbols(l, &image)) &&
       rl_write_sections(l, &image, &header);
  if (ok) {
    riscv_elf_encode_header(image.image.data, l->xlen, &header);
    ok = riscv_elf_buffer_save(&image.image, output, 1);
  }
  if (!ok && !l->failures) {
    rl_fail(l, "cannot write the executable '%s'", output);
  }
  riscv_elf_buffer_free(&image.image);
  riscv_elf_buffer_free(&image.symtab);
  riscv_elf_buffer_free(&image.strtab);
  riscv_elf_buffer_free(&image.shstrtab);
  return ok;
}

static int rl_check_span(RlLink *l) {
  uint64_t end = l->out[RL_BSS].address + l->out[RL_BSS].size;
  if (l->base % RISCV_LINK_PAGE) {
    return rl_fail(l, "the image base 0x%llx is not on a 4 KiB boundary",
                   (unsigned long long)l->base);
  }
  if (end < l->base || (l->xlen == 32 && end > 0xFFFFFFFFu)) {
    return rl_fail(l, "the image does not fit the address space above 0x%llx",
                   (unsigned long long)l->base);
  }
  return 1;
}

static void rl_release(RlLink *l) {
  size_t i;
  for (i = 0; i < l->object_count; i++) {
    RlObject *o = &l->objects[i];
    free(o->owned_path);
    free(o->data);
    free(o->sections);
    free(o->symbols);
    free(o->kind);
    free(o->placed);
    free(o->address);
    free(o->live);
    free(o->rela_of);
  }
  for (i = 0; i < RL_KINDS; i++) {
    free(l->out[i].bytes);
  }
  for (i = 0; i < l->archive_count; i++) {
    riscv_archive_close(&l->archives[i].index);
    free(l->archives[i].data);
    free(l->archives[i].taken);
  }
  free(l->archives);
  free(l->objects);
  free(l->globals);
  for (i = 0; i < l->lib_count; i++) {
    free(l->libs[i].data);
    free(l->libs[i].symbols);
  }
  free(l->libs);
  free(l->imports);
  free(l->exports);
  riscv_elf_buffer_free(&l->dynstr);
  riscv_elf_buffer_free(&l->hash);
  riscv_elf_buffer_free(&l->gnuhash);
}

static RlObject *rl_new_object(RlLink *l) {
  if (l->object_count == l->object_capacity) {
    size_t capacity = l->object_capacity * 2 + 8;
    RlObject *grown = realloc(l->objects, capacity * sizeof(*grown));
    if (!grown) {
      return NULL;
    }
    memset(grown + l->object_capacity, 0,
           (capacity - l->object_capacity) * sizeof(*grown));
    l->objects = grown;
    l->object_capacity = capacity;
  }
  return &l->objects[l->object_count++];
}

static int rl_add_archive(RlLink *l, const char *path, unsigned char *data,
                          size_t size) {
  RlArchiveFile *grown =
      realloc(l->archives, (l->archive_count + 1) * sizeof(*grown));
  RlArchiveFile *a;
  const char *problem = "";
  if (!grown) {
    free(data);
    return rl_fail(l, "out of memory reading '%s'", path);
  }
  l->archives = grown;
  a = &l->archives[l->archive_count++];
  memset(a, 0, sizeof(*a));
  a->path = path;
  a->data = data;
  a->size = size;
  if (!riscv_archive_open(&a->index, data, size, &problem)) {
    return rl_fail(l, "'%s' %s", path, problem);
  }
  a->taken = calloc(a->index.symbol_count + 1, sizeof(*a->taken));
  return a->taken ? 1 : rl_fail(l, "out of memory reading '%s'", path);
}

static const char *rl_library_string(const RlLibrary *lib, uint64_t at) {
  return at < lib->strings_size ? lib->strings + at : "";
}

static int rl_library_tables(RlLink *l, RlLibrary *lib,
                             const RiscvElfHeader *h, int xlen,
                             uint64_t *dynamic, uint64_t *dynamic_size) {
  size_t entry = riscv_elf_section_size(xlen);
  size_t i;
  size_t k;
  for (i = 0; i < h->shnum; i++) {
    RiscvElfSection s;
    RiscvElfSection names;
    if (h->shoff + (i + 1) * entry > lib->size) {
      return rl_fail(l, "'%s': the section table runs past the file",
                     lib->path);
    }
    riscv_elf_decode_section(lib->data + h->shoff + i * entry, xlen, &s);
    if (s.type == RISCV_ELF_SHT_DYNAMIC) {
      *dynamic = s.offset;
      *dynamic_size = s.size;
    }
    if (s.type != 11u || s.link >= h->shnum ||
        s.offset + s.size > lib->size) {
      continue;
    }
    riscv_elf_decode_section(lib->data + h->shoff + s.link * entry, xlen,
                             &names);
    if (names.offset + names.size > lib->size) {
      return rl_fail(l, "'%s': .dynstr runs past the file", lib->path);
    }
    lib->strings = (const char *)lib->data + names.offset;
    lib->strings_size = (size_t)names.size;
    lib->symbol_count = (size_t)(s.size / riscv_elf_symbol_size(xlen));
    lib->symbols = calloc(lib->symbol_count + 1, sizeof(*lib->symbols));
    if (!lib->symbols) {
      return rl_fail(l, "out of memory reading '%s'", lib->path);
    }
    for (k = 0; k < lib->symbol_count; k++) {
      riscv_elf_decode_symbol(lib->data + s.offset +
                                  k * riscv_elf_symbol_size(xlen),
                              xlen, &lib->symbols[k]);
    }
  }
  return lib->symbols != NULL ||
         rl_fail(l, "'%s' has no dynamic symbol table", lib->path);
}

static int rl_library_needs(RlLink *l, RlLibrary *lib, int xlen,
                            uint64_t dynamic, uint64_t size) {
  uint64_t word = (uint64_t)xlen / 8;
  uint64_t at;
  for (at = dynamic; at + 2 * word <= dynamic + size && at + 2 * word <=
                                                            lib->size;
       at += 2 * word) {
    uint64_t tag = riscv_elf_read(lib->data + at, (size_t)word);
    uint64_t value = riscv_elf_read(lib->data + at + word, (size_t)word);
    const char *name = rl_library_string(lib, value);
    if (tag == 0) {
      break;
    }
    if (tag == 14) {
      lib->soname = name;
    } else if (tag == 1 && (strncmp(name, "libc.", 5) == 0 ||
                            strncmp(name, "libc-", 5) == 0)) {
      return rl_fail(l, "'%s' needs '%s'; a Mettle program owns its start, "
                        "its heap (brk) and the thread pointer, so the C "
                        "library cannot be loaded beside it",
                     lib->path, name);
    }
  }
  if (lib->soname && (strncmp(lib->soname, "libc.", 5) == 0 ||
                      strncmp(lib->soname, "libc-", 5) == 0)) {
    return rl_fail(l, "'%s' is the C library; a Mettle program owns its "
                      "start, its heap (brk) and the thread pointer, so the "
                      "C library cannot be loaded beside it",
                   lib->path);
  }
  return 1;
}

static int rl_add_library(RlLink *l, const char *path, unsigned char *data,
                          size_t size) {
  RiscvElfHeader h;
  RlLibrary *grown;
  RlLibrary *lib;
  uint64_t dynamic = 0;
  uint64_t dynamic_size = 0;
  int xlen = 0;
  grown = realloc(l->libs, (l->lib_count + 1) * sizeof(*grown));
  if (!grown) {
    free(data);
    return rl_fail(l, "out of memory");
  }
  l->libs = grown;
  lib = &l->libs[l->lib_count++];
  memset(lib, 0, sizeof(*lib));
  lib->path = path;
  lib->data = data;
  lib->size = size;
  if (!riscv_elf_decode_header(data, size, &xlen, &h) ||
      h.machine != RISCV_ELF_MACHINE) {
    return rl_fail(l, "'%s' is not a RISC-V shared library", path);
  }
  if (l->xlen && l->xlen != xlen) {
    return rl_fail(l, "'%s' is an RV%d library in an RV%d link", path, xlen,
                   l->xlen);
  }
  if (!rl_library_tables(l, lib, &h, xlen, &dynamic, &dynamic_size) ||
      !rl_library_needs(l, lib, xlen, dynamic, dynamic_size)) {
    return 0;
  }
  if (!lib->soname) {
    lib->soname = mettle_path_base(path);
  }
  l->dynamic = !l->shared;
  return 1;
}

static int rl_library_of(const RlLink *l, const char *name) {
  size_t i;
  size_t k;
  for (i = 0; i < l->lib_count; i++) {
    const RlLibrary *lib = &l->libs[i];
    for (k = 1; k < lib->symbol_count; k++) {
      const RiscvElfSymbol *s = &lib->symbols[k];
      if (s->shndx != RISCV_ELF_SHN_UNDEF &&
          (s->info >> 4) != RISCV_ELF_STB_LOCAL &&
          strcmp(rl_library_string(lib, s->name), name) == 0) {
        return (int)i;
      }
    }
  }
  return -1;
}

static int rl_library_wants(const RlLink *l, const char *name) {
  size_t i;
  size_t k;
  for (i = 0; i < l->lib_count; i++) {
    const RlLibrary *lib = &l->libs[i];
    for (k = 1; k < lib->symbol_count; k++) {
      if (lib->symbols[k].shndx == RISCV_ELF_SHN_UNDEF &&
          strcmp(rl_library_string(lib, lib->symbols[k].name), name) == 0) {
        return 1;
      }
    }
  }
  return 0;
}

static int rl_load_path(RlLink *l, const char *path) {
  unsigned char *data = NULL;
  size_t size = 0;
  RlObject *o;
  if (!rl_read_file(l, path, &data, &size)) {
    free(data);
    return 0;
  }
  if (riscv_archive_is(data, size)) {
    return rl_add_archive(l, path, data, size);
  }
  if (size > 18 && data[0] == 0x7F && data[16] == RISCV_ELF_ET_DYN) {
    return rl_add_library(l, path, data, size);
  }
  o = rl_new_object(l);
  if (!o) {
    free(data);
    return rl_fail(l, "out of memory");
  }
  o->path = path;
  o->data = data;
  o->size = size;
  return rl_parse_object(l, o);
}

static RlName *rl_name_slot(RlName *table, size_t capacity,
                            const char *name) {
  size_t at = (size_t)(rl_hash(name) % capacity);
  while (table[at].name && strcmp(table[at].name, name) != 0) {
    at = (at + 1) % capacity;
  }
  return &table[at];
}

static RlName *rl_name_table(const RlLink *l, size_t *capacity) {
  RlName *table;
  size_t total = 0;
  size_t i;
  size_t k;
  for (i = 0; i < l->object_count; i++) {
    total += l->objects[i].symbol_count;
  }
  *capacity = 2 * total + 16;
  table = calloc(*capacity, sizeof(*table));
  for (i = 0; table && i < l->object_count; i++) {
    const RlObject *o = &l->objects[i];
    for (k = 1; k < o->symbol_count; k++) {
      const RiscvElfSymbol *s = &o->symbols[k];
      const char *name = rl_symbol_name(o, k);
      RlName *slot;
      if (rl_binding(s) == RISCV_ELF_STB_LOCAL || !name[0]) {
        continue;
      }
      slot = rl_name_slot(table, *capacity, name);
      slot->name = name;
      if (s->shndx != RISCV_ELF_SHN_UNDEF) {
        slot->state = 2;
      } else if (rl_binding(s) == RISCV_ELF_STB_GLOBAL && !slot->state) {
        slot->state = 1;
      }
    }
  }
  return table;
}

static int rl_member_taken(const RlArchiveFile *a, uint64_t offset) {
  size_t i;
  for (i = 0; i < a->taken_count; i++) {
    if (a->taken[i] == offset) {
      return 1;
    }
  }
  return 0;
}

static int rl_load_member(RlLink *l, RlArchiveFile *a, uint64_t offset) {
  const unsigned char *bytes = NULL;
  size_t size = 0;
  char name[256];
  RlObject *o;
  if (!riscv_archive_member(&a->index, offset, &bytes, &size, name,
                            sizeof(name))) {
    return rl_fail(l, "'%s': the symbol table points at offset %llu, where "
                      "there is no member",
                   a->path, (unsigned long long)offset);
  }
  a->taken[a->taken_count++] = offset;
  o = rl_new_object(l);
  if (!o) {
    return rl_fail(l, "out of memory");
  }
  o->owned_path = malloc(strlen(a->path) + strlen(name) + 3);
  o->data = malloc(size ? size : 1);
  if (!o->owned_path || !o->data) {
    return rl_fail(l, "out of memory reading '%s'", a->path);
  }
  sprintf(o->owned_path, "%s(%s)", a->path, name);
  memcpy(o->data, bytes, size);
  o->path = o->owned_path;
  o->size = size;
  return rl_parse_object(l, o);
}

static int rl_pull_pass(RlLink *l, int *changed) {
  size_t capacity = 0;
  RlName *table = rl_name_table(l, &capacity);
  size_t i;
  size_t k;
  if (!table) {
    return rl_fail(l, "out of memory reading archives");
  }
  for (i = 0; i < l->archive_count; i++) {
    RlArchiveFile *a = &l->archives[i];
    for (k = 0; k < a->index.symbol_count; k++) {
      RlName *slot =
          rl_name_slot(table, capacity, a->index.symbol_names[k]);
      if (!slot->name || slot->state != 1 ||
          rl_member_taken(a, a->index.symbol_members[k])) {
        continue;
      }
      if (!rl_load_member(l, a, a->index.symbol_members[k])) {
        free(table);
        return 0;
      }
      slot->state = 2;
      *changed = 1;
    }
  }
  free(table);
  return 1;
}

static int rl_load_all(RlLink *l, const char *const *objects, size_t count) {
  size_t i;
  int changed = 1;
  for (i = 0; i < count; i++) {
    if (!rl_load_path(l, objects[i])) {
      return 0;
    }
  }
  while (changed && l->archive_count) {
    changed = 0;
    if (!rl_pull_pass(l, &changed)) {
      return 0;
    }
  }
  return 1;
}

typedef struct {
  uint64_t offset;
  uint64_t count;
} RlCut;

typedef struct {
  RlLink *l;
  RlObject *o;
  size_t section;
  RiscvElfRela *relas;
  size_t count;
  RlCut *cuts;
  size_t cut_count;
  uint32_t *was;
  int rvc;
  int changed;
} RlRelax;

static unsigned char *rl_relax_site(const RlRelax *r, uint64_t offset) {
  return r->o->data + r->o->sections[r->section].offset + offset;
}

static int rl_relax_room(const RlRelax *r, uint64_t offset, uint64_t size) {
  return offset + size <= r->o->sections[r->section].size;
}

static void rl_relax_cut(RlRelax *r, uint64_t offset, uint64_t count) {
  if (count) {
    r->cuts[r->cut_count].offset = offset;
    r->cuts[r->cut_count].count = count;
    r->cut_count++;
  }
  r->changed = 1;
}

static int rl_fits(int64_t value, int bits) {
  int64_t limit = (int64_t)1 << (bits - 1);
  return value >= -limit && value < limit;
}

static int64_t rl_signed(const RlLink *l, uint64_t value) {
  return l->xlen == 32 ? (int64_t)(int32_t)(uint32_t)value : (int64_t)value;
}

static int rl_fixed_symbol(const RlLink *l, const RlObject *o, size_t k) {
  const RiscvElfSymbol *s = &o->symbols[k];
  const RlGlobal *slot;
  if (rl_binding(s) == RISCV_ELF_STB_LOCAL || s->shndx == RISCV_ELF_SHN_ABS) {
    return s->shndx == RISCV_ELF_SHN_ABS;
  }
  slot = rl_global_slot(l, rl_symbol_name(o, k));
  if (!slot->name) {
    return rl_binding(s) == RISCV_ELF_STB_WEAK;
  }
  return slot->rank != RL_RANK_COMMON &&
         l->objects[slot->object].symbols[slot->symbol].shndx ==
             RISCV_ELF_SHN_ABS;
}

static int rl_relaxed_by(const RlRelax *r, size_t i) {
  return i + 1 < r->count && r->relas[i + 1].type == RL_R_RELAX &&
         r->relas[i + 1].offset == r->relas[i].offset;
}

static void rl_relax_done(RlRelax *r, size_t i, uint32_t type) {
  r->relas[i].type = type;
  r->relas[i + 1].type = RISCV_ELF_R_NONE;
}

static void rl_relax_call(RlRelax *r, size_t i) {
  const RiscvElfRela *rela = &r->relas[i];
  const RlOutput *text = &r->l->out[RL_TEXT];
  unsigned char *site = rl_relax_site(r, rela->offset);
  uint64_t target;
  uint32_t auipc;
  uint32_t jalr;
  unsigned rd;
  int64_t distance;
  if (rela->symbol >= r->o->symbol_count ||
      !rl_relax_room(r, rela->offset, 8)) {
    return;
  }
  auipc = (uint32_t)riscv_elf_read(site, 4);
  jalr = (uint32_t)riscv_elf_read(site + 4, 4);
  if ((auipc & 0x7Fu) != RL_OPCODE_AUIPC || (jalr & 0x707Fu) != 0x67u ||
      ((jalr >> 15) & 31u) != ((auipc >> 7) & 31u)) {
    return;
  }
  target = r->o->address[rela->symbol] + (uint64_t)rela->addend;
  if (target < text->address || target >= text->address + text->size) {
    return;
  }
  rd = (jalr >> 7) & 31u;
  distance = (int64_t)(target - (rl_section_address(r->l, r->o, r->section) +
                                 rela->offset));
  if (r->rvc && rl_fits(distance, 12) &&
      (rd == 0 || (rd == 1 && r->l->xlen == 32))) {
    riscv_elf_write(site, rd == 0 ? 0xA001u : 0x2001u, 2);
    rl_relax_done(r, i, RL_R_RVC_JUMP);
    rl_relax_cut(r, rela->offset + 2, 6);
  } else if (rl_fits(distance, 21)) {
    riscv_elf_write(site, 0x6Fu | (rd << 7), 4);
    rl_relax_done(r, i, RL_R_JAL);
    rl_relax_cut(r, rela->offset + 4, 4);
  }
}

static int rl_gp_reach(const RlRelax *r, uint64_t value) {
  const RlLink *l = r->l;
  int64_t distance;
  if (!l->gp_relax || value < l->out[RL_DATA].address ||
      value >= l->out[RL_BSS].address + l->out[RL_BSS].size) {
    return 0;
  }
  distance = (int64_t)(value - rl_gp_address(l));
  return distance >= -2048 && distance < 2048;
}

static int rl_lo12_users_reach(const RlRelax *r, uint32_t symbol) {
  size_t k;
  for (k = 0; k < r->count; k++) {
    const RiscvElfRela *rela = &r->relas[k];
    if ((r->was[k] != RL_R_LO12_I && r->was[k] != RL_R_LO12_S) ||
        rela->symbol != symbol) {
      continue;
    }
    if (!rl_relaxed_by(r, k) ||
        !rl_gp_reach(r, r->o->address[symbol] + (uint64_t)rela->addend)) {
      return 0;
    }
  }
  return 1;
}

static int rl_small_fixed(const RlRelax *r, const RiscvElfRela *rela) {
  return rela->symbol < r->o->symbol_count &&
         rl_fixed_symbol(r->l, r->o, rela->symbol) &&
         rl_fits(rl_signed(r->l, r->o->address[rela->symbol] +
                                     (uint64_t)rela->addend),
                 12);
}

static void rl_relax_hi20(RlRelax *r, size_t i) {
  const RiscvElfRela *rela = &r->relas[i];
  unsigned char *site = rl_relax_site(r, rela->offset);
  uint64_t value;
  int64_t upper;
  uint32_t lui;
  unsigned rd;
  if (rela->symbol >= r->o->symbol_count ||
      !rl_relax_room(r, rela->offset, 4)) {
    return;
  }
  lui = (uint32_t)riscv_elf_read(site, 4);
  rd = (lui >> 7) & 31u;
  if ((lui & 0x7Fu) != 0x37u) {
    return;
  }
  value = r->o->address[rela->symbol] + (uint64_t)rela->addend;
  if (rl_small_fixed(r, rela) ||
      (rl_gp_reach(r, value) && rl_lo12_users_reach(r, rela->symbol))) {
    rl_relax_done(r, i, RISCV_ELF_R_NONE);
    rl_relax_cut(r, rela->offset, 4);
    return;
  }
  upper = rl_signed(r->l, value + 0x800u) >> 12;
  if (!r->rvc || rd == 0 || rd == 2 || r->l->pie || upper < 1 ||
      upper > 31 - RISCV_LINK_PAGE / 0x1000 ||
      value < r->l->out[RL_TEXT].size + 0x800u) {
    return;
  }
  riscv_elf_write(site, 0x6001u | (rd << 7), 2);
  rl_relax_done(r, i, RL_R_RVC_LUI);
  rl_relax_cut(r, rela->offset + 2, 2);
}

static void rl_relax_gp_base(RlRelax *r, size_t i, int store) {
  unsigned char *site = rl_relax_site(r, r->relas[i].offset);
  uint32_t word = (uint32_t)riscv_elf_read(site, 4);
  riscv_elf_write(site, (word & ~(31u << 15)) | (3u << 15), 4);
  r->relas[i].type = store ? RL_R_GPREL_S : RL_R_GPREL_I;
  r->relas[i + 1].type = RISCV_ELF_R_NONE;
  r->changed = 1;
}

static void rl_relax_lo12(RlRelax *r, size_t i) {
  const RiscvElfRela *rela = &r->relas[i];
  unsigned char *site = rl_relax_site(r, rela->offset);
  if (!rl_relax_room(r, rela->offset, 4) ||
      rela->symbol >= r->o->symbol_count) {
    return;
  }
  if (rl_gp_reach(r, r->o->address[rela->symbol] + (uint64_t)rela->addend) &&
      !rl_small_fixed(r, rela)) {
    rl_relax_gp_base(r, i, rela->type == RL_R_LO12_S);
    return;
  }
  if (!rl_small_fixed(r, rela)) {
    return;
  }
  riscv_elf_write(site, riscv_elf_read(site, 4) & ~(31u << 15), 4);
  r->relas[i + 1].type = RISCV_ELF_R_NONE;
  r->changed = 1;
}

static int rl_pcrel_hi_at(const RlRelax *r, size_t label, size_t *at) {
  const RiscvElfSymbol *s = &r->o->symbols[label];
  size_t k;
  if (s->shndx != r->section || rl_type(s) == RISCV_ELF_STT_SECTION) {
    return 0;
  }
  for (k = 0; k < r->count; k++) {
    if (r->relas[k].offset == s->value &&
        r->was[k] == RISCV_ELF_R_PCREL_HI20) {
      *at = k;
      return 1;
    }
  }
  return 0;
}

static int rl_pcrel_users_relax(const RlRelax *r, uint64_t offset) {
  size_t k;
  for (k = 0; k < r->count; k++) {
    const RiscvElfRela *rela = &r->relas[k];
    const RiscvElfSymbol *s;
    if ((r->was[k] != RISCV_ELF_R_PCREL_LO12_I &&
         r->was[k] != RISCV_ELF_R_PCREL_LO12_S) ||
        rela->symbol >= r->o->symbol_count) {
      continue;
    }
    s = &r->o->symbols[rela->symbol];
    if (s->shndx == r->section && s->value == offset &&
        rl_type(s) != RISCV_ELF_STT_SECTION && !rl_relaxed_by(r, k)) {
      return 0;
    }
  }
  return 1;
}

static void rl_relax_pcrel_hi(RlRelax *r, size_t i) {
  const RiscvElfRela *rela = &r->relas[i];
  unsigned char *site = rl_relax_site(r, rela->offset);
  if (rela->symbol >= r->o->symbol_count ||
      !rl_relax_room(r, rela->offset, 4) ||
      (riscv_elf_read(site, 4) & 0x7Fu) != RL_OPCODE_AUIPC ||
      !rl_gp_reach(r, r->o->address[rela->symbol] + (uint64_t)rela->addend) ||
      !rl_pcrel_users_relax(r, rela->offset)) {
    return;
  }
  rl_relax_done(r, i, RISCV_ELF_R_NONE);
  rl_relax_cut(r, rela->offset, 4);
}

static void rl_relax_pcrel_lo(RlRelax *r, size_t i) {
  RiscvElfRela *rela = &r->relas[i];
  const RiscvElfRela *hi;
  size_t at = 0;
  if (rela->symbol >= r->o->symbol_count ||
      !rl_relax_room(r, rela->offset, 4) ||
      !rl_pcrel_hi_at(r, rela->symbol, &at) ||
      r->relas[at].symbol >= r->o->symbol_count) {
    return;
  }
  hi = &r->relas[at];
  if (!rl_gp_reach(r, r->o->address[hi->symbol] + (uint64_t)hi->addend)) {
    return;
  }
  rela->symbol = hi->symbol;
  rela->addend = hi->addend;
  rl_relax_gp_base(r, i, rela->type == RISCV_ELF_R_PCREL_LO12_S);
}

static int rl_relax_tls_symbol(const RlRelax *r, size_t k) {
  const RiscvElfSymbol *s = &r->o->symbols[k];
  const RlGlobal *slot;
  if (rl_binding(s) == RISCV_ELF_STB_LOCAL || s->shndx != 0) {
    return rl_type(s) == RISCV_ELF_STT_TLS;
  }
  slot = rl_global_slot(r->l, rl_symbol_name(r->o, k));
  return slot->name && slot->rank != RL_RANK_COMMON &&
         rl_type(&r->l->objects[slot->object].symbols[slot->symbol]) ==
             RISCV_ELF_STT_TLS;
}

static int rl_relax_near_tp(const RlRelax *r, const RiscvElfRela *rela) {
  return rela->symbol < r->o->symbol_count &&
         rl_relax_tls_symbol(r, rela->symbol) &&
         rl_fits((int64_t)(RL_TLS_RESERVE + r->o->address[rela->symbol] +
                           (uint64_t)rela->addend),
                 12);
}

static void rl_relax_tls(RlRelax *r, size_t i) {
  const RiscvElfRela *rela = &r->relas[i];
  unsigned char *site = rl_relax_site(r, rela->offset);
  uint32_t word;
  if (!rl_relax_room(r, rela->offset, 4) || !rl_relax_near_tp(r, rela)) {
    return;
  }
  word = (uint32_t)riscv_elf_read(site, 4);
  if (rela->type == RL_R_TPREL_HI20 && (word & 0x7Fu) == 0x37u) {
    rl_relax_done(r, i, RISCV_ELF_R_NONE);
    rl_relax_cut(r, rela->offset, 4);
  } else if (rela->type == RL_R_TPREL_ADD &&
             (word & 0xFE00707Fu) == 0x33u &&
             ((word >> 20) & 31u) == 4u) {
    rl_relax_done(r, i, RISCV_ELF_R_NONE);
    rl_relax_cut(r, rela->offset, 4);
  } else if (rela->type == RL_R_TPREL_LO12_I ||
             rela->type == RL_R_TPREL_LO12_S) {
    riscv_elf_write(site, (word & ~(31u << 15)) | (4u << 15), 4);
    r->relas[i + 1].type = RISCV_ELF_R_NONE;
    r->changed = 1;
  }
}

static uint64_t rl_alignment_of(int64_t padding) {
  uint64_t alignment = 1;
  while (alignment <= (uint64_t)padding) {
    alignment <<= 1;
  }
  return alignment;
}

static int rl_relax_align(RlRelax *r, size_t i) {
  const RiscvElfRela *rela = &r->relas[i];
  uint64_t padding = (uint64_t)rela->addend;
  uint64_t alignment = rl_alignment_of(rela->addend);
  uint64_t moved = 0;
  uint64_t need;
  uint64_t k;
  unsigned char *site = rl_relax_site(r, rela->offset);
  for (k = 0; k < r->cut_count; k++) {
    moved += r->cuts[k].count;
  }
  need = (alignment - (rela->offset - moved) % alignment) % alignment;
  if (need > padding || (need & 1u) || ((need & 2u) && !r->rvc)) {
    return rl_fail(r->l, "'%s': the alignment at 0x%llx of '%s' cannot be "
                         "kept once calls are shortened",
                   r->o->path, (unsigned long long)rela->offset,
                   rl_section_name(r->o, r->section));
  }
  for (k = 0; k + 4 <= need; k += 4) {
    riscv_elf_write(site + k, 0x13u, 4);
  }
  if (k < need) {
    riscv_elf_write(site + k, 0x1u, 2);
  }
  r->relas[i].type = RISCV_ELF_R_NONE;
  rl_relax_cut(r, rela->offset + need, padding - need);
  return 1;
}

static uint64_t rl_map(const RlRelax *r, uint64_t x) {
  uint64_t moved = 0;
  size_t k;
  for (k = 0; k < r->cut_count; k++) {
    const RlCut *cut = &r->cuts[k];
    if (x >= cut->offset + cut->count) {
      moved += cut->count;
    } else if (x > cut->offset) {
      return cut->offset - moved;
    } else {
      break;
    }
  }
  return x - moved;
}

static void rl_relax_squeeze(RlRelax *r) {
  RiscvElfSection *section = &r->o->sections[r->section];
  unsigned char *bytes = r->o->data + section->offset;
  uint64_t from = 0;
  uint64_t to = 0;
  size_t k;
  for (k = 0; k <= r->cut_count; k++) {
    uint64_t end = k < r->cut_count ? r->cuts[k].offset : section->size;
    memmove(bytes + to, bytes + from, (size_t)(end - from));
    to += end - from;
    from = k < r->cut_count ? end + r->cuts[k].count : end;
  }
  section->size = to;
}

static void rl_relax_symbols(RlRelax *r) {
  size_t k;
  for (k = 1; k < r->o->symbol_count; k++) {
    RiscvElfSymbol *s = &r->o->symbols[k];
    uint64_t end;
    if (s->shndx != r->section || rl_type(s) == RISCV_ELF_STT_SECTION) {
      continue;
    }
    end = rl_map(r, s->value + s->size);
    s->value = rl_map(r, s->value);
    s->size = end - s->value;
  }
}

static void rl_relax_addends(RlRelax *r) {
  size_t t;
  size_t k;
  size_t width = riscv_elf_rela_size(r->l->xlen);
  for (t = 1; t < r->o->section_count; t++) {
    const RiscvElfSection *table = &r->o->sections[t];
    if (table->type != RISCV_ELF_SHT_RELA || table->info == r->section) {
      continue;
    }
    for (k = 0; k < table->size / width; k++) {
      unsigned char *at = r->o->data + table->offset + k * width;
      RiscvElfRela rela;
      riscv_elf_decode_rela(at, r->l->xlen, &rela);
      if (rela.symbol < r->o->symbol_count && rela.addend >= 0 &&
          rl_type(&r->o->symbols[rela.symbol]) == RISCV_ELF_STT_SECTION &&
          r->o->symbols[rela.symbol].shndx == r->section) {
        rela.addend = (int64_t)rl_map(r, (uint64_t)rela.addend);
        riscv_elf_encode_rela(at, r->l->xlen, &rela);
      }
    }
  }
}

static void rl_relax_store(RlRelax *r, size_t table) {
  const RiscvElfSection *t = &r->o->sections[table];
  size_t width = riscv_elf_rela_size(r->l->xlen);
  size_t k;
  for (k = 0; k < r->count; k++) {
    RiscvElfRela *rela = &r->relas[k];
    if (rela->symbol < r->o->symbol_count && rela->addend >= 0 &&
        rl_type(&r->o->symbols[rela->symbol]) == RISCV_ELF_STT_SECTION &&
        r->o->symbols[rela->symbol].shndx == r->section) {
      rela->addend = (int64_t)rl_map(r, (uint64_t)rela->addend);
    }
    rela->offset = rl_map(r, rela->offset);
    riscv_elf_encode_rela(r->o->data + t->offset + k * width, r->l->xlen,
                          rela);
  }
}

static int rl_relax_wanted(const RlRelax *r) {
  uint64_t alignment = r->o->sections[r->section].addralign;
  int wanted = 0;
  size_t k;
  for (k = 0; k < r->count; k++) {
    const RiscvElfRela *rela = &r->relas[k];
    if (k && rela->offset < r->relas[k - 1].offset) {
      return 0;
    }
    if (rela->type == RL_R_ALIGN &&
        (rela->addend < 0 || rl_alignment_of(rela->addend) > alignment)) {
      return 0;
    }
    wanted |= rela->type == RL_R_RELAX || rela->type == RL_R_ALIGN;
  }
  return wanted;
}

static int rl_relax_pass(RlRelax *r) {
  size_t k;
  for (k = 0; k < r->count && !r->l->failures; k++) {
    uint32_t type = r->relas[k].type;
    if (type == RL_R_ALIGN) {
      rl_relax_align(r, k);
    } else if (!rl_relaxed_by(r, k)) {
      continue;
    } else if (type == RISCV_ELF_R_CALL || type == RISCV_ELF_R_CALL_PLT) {
      rl_relax_call(r, k);
    } else if (type == RL_R_HI20) {
      rl_relax_hi20(r, k);
    } else if (type == RL_R_LO12_I || type == RL_R_LO12_S) {
      rl_relax_lo12(r, k);
    } else if (type == RISCV_ELF_R_PCREL_HI20) {
      rl_relax_pcrel_hi(r, k);
    } else if (type == RISCV_ELF_R_PCREL_LO12_I ||
               type == RISCV_ELF_R_PCREL_LO12_S) {
      rl_relax_pcrel_lo(r, k);
    } else if (type == RL_R_TPREL_HI20 || type == RL_R_TPREL_ADD ||
               type == RL_R_TPREL_LO12_I || type == RL_R_TPREL_LO12_S) {
      rl_relax_tls(r, k);
    }
  }
  return !r->l->failures;
}

static int rl_relax_section(RlLink *l, size_t object, size_t section,
                            int *changed) {
  RlRelax r;
  RlObject *o = &l->objects[object];
  size_t table = o->rela_of[section];
  size_t width = riscv_elf_rela_size(l->xlen);
  size_t k;
  int ok;
  memset(&r, 0, sizeof(r));
  r.l = l;
  r.o = o;
  r.section = section;
  r.rvc = (o->header.flags & RISCV_ELF_FLAG_RVC) != 0;
  r.count = (size_t)(o->sections[table].size / width);
  r.relas = calloc(r.count + 1, sizeof(*r.relas));
  r.cuts = calloc(r.count + 1, sizeof(*r.cuts));
  r.was = calloc(r.count + 1, sizeof(*r.was));
  if (!r.relas || !r.cuts || !r.was) {
    free(r.relas);
    free(r.cuts);
    free(r.was);
    return rl_fail(l, "out of memory shortening calls");
  }
  for (k = 0; k < r.count; k++) {
    riscv_elf_decode_rela(o->data + o->sections[table].offset + k * width,
                          l->xlen, &r.relas[k]);
    r.was[k] = r.relas[k].type;
  }
  ok = !rl_relax_wanted(&r) || rl_relax_pass(&r);
  if (ok && r.changed) {
    rl_relax_squeeze(&r);
    rl_relax_symbols(&r);
    rl_relax_addends(&r);
    rl_relax_store(&r, table);
    *changed = 1;
  }
  free(r.relas);
  free(r.cuts);
  free(r.was);
  return ok;
}

static int rl_gp_loaded(const RlLink *l) {
  size_t i;
  size_t k;
  for (i = 0; i < l->object_count; i++) {
    const RlObject *o = &l->objects[i];
    for (k = 1; k < o->symbol_count; k++) {
      if (o->symbols[k].shndx == RISCV_ELF_SHN_UNDEF &&
          strcmp(rl_symbol_name(o, k), RL_GP_NAME) == 0) {
        return 1;
      }
    }
  }
  return 0;
}

static int rl_relax(RlLink *l, int *changed) {
  size_t i;
  size_t k;
  l->gp_relax = !l->pie && !l->shared && !l->dynamic && rl_gp_loaded(l);
  for (i = 0; i < l->object_count; i++) {
    RlObject *o = &l->objects[i];
    for (k = 1; k < o->section_count; k++) {
      if (o->kind[k] == RL_TEXT && o->rela_of[k] &&
          !rl_relax_section(l, i, k, changed)) {
        return 0;
      }
    }
  }
  return 1;
}

static void rl_unplace(RlLink *l) {
  size_t k;
  for (k = 0; k < RL_KINDS; k++) {
    l->out[k].size = 0;
    l->out[k].alignment = 0;
    l->out[k].address = 0;
    l->out[k].file_offset = 0;
  }
  l->rela_slots = 0;
}

static int rl_arrange(RlLink *l) {
  rl_place_sections(l);
  rl_place_commons(l);
  if (l->pie) {
    rl_reserve_pie(l);
  } else if (l->dynamic) {
    rl_reserve_dynamic(l);
  }
  rl_layout(l);
  return rl_check_span(l) && rl_resolve(l);
}

static int rl_dynamic_mode(RlLink *l) {
  l->dynamic = l->dynamic || (l->export_dynamic && !l->shared);
  l->dynamic_entries = l->shared || l->dynamic
                           ? RL_SHARED_ENTRIES + l->lib_count
                           : RL_DYNAMIC_ENTRIES;
  if (l->dynamic && l->pie) {
    return rl_fail(l, "a position-independent executable relocates itself "
                      "and is not loaded by ld.so; build without --pie to "
                      "link a shared library or to use --export-dynamic");
  }
  if (l->dynamic && !l->interp) {
    return rl_fail(l, "no dynamic linker is known for this ABI; name one "
                      "with --dynamic-linker");
  }
  return 1;
}

int riscv_link_executable(const char *const *objects, size_t object_count,
                          const char *output, const RiscvLinkOptions *options,
                          char *error, size_t error_capacity) {
  RlLink l;
  int relaxed = 0;
  int ok;
  memset(&l, 0, sizeof(l));
  l.error = error;
  l.error_capacity = error_capacity;
  if (error && error_capacity) {
    error[0] = '\0';
  }
  if (!objects || !object_count || !output) {
    return rl_fail(&l, "nothing to link");
  }
  l.base = options && options->image_base ? options->image_base
                                          : RISCV_LINK_DEFAULT_BASE;
  l.entry = options && options->entry ? options->entry : "_start";
  l.strip = options && options->strip_symbols;
  l.shared = options && options->shared;
  l.soname = options ? options->soname : NULL;
  l.export_dynamic = options && options->export_dynamic;
  l.interp = options ? options->interp : NULL;
  l.runpath = options ? options->runpath : NULL;
  l.pie = (options && options->pie) || l.shared;
  riscv_elf_buffer_init(&l.dynstr);
  riscv_elf_buffer_init(&l.hash);
  riscv_elf_buffer_init(&l.gnuhash);
  if (l.pie) {
    l.base = 0;
  }
  ok = rl_load_all(&l, objects, object_count) && rl_dynamic_mode(&l) &&
       rl_collect_globals(&l) && rl_sweep(&l) &&
       (!(l.shared || l.dynamic) || rl_prepare_shared(&l)) &&
       rl_arrange(&l) && rl_relax(&l, &relaxed);
  if (ok && relaxed) {
    rl_unplace(&l);
    ok = rl_arrange(&l);
  }
  ok = ok && rl_copy_sections(&l) && rl_relocate(&l) && rl_write(&l, output);
  rl_release(&l);
  return ok;
}

int riscv_link_library_wants(const char *library, char ***names,
                             size_t *count, char *error,
                             size_t error_capacity) {
  RlLink l;
  const RlLibrary *lib;
  size_t k;
  int ok;
  memset(&l, 0, sizeof(l));
  l.error = error;
  l.error_capacity = error_capacity;
  *names = NULL;
  *count = 0;
  ok = rl_load_all(&l, &library, 1);
  if (ok && l.lib_count != 1) {
    ok = rl_fail(&l, "'%s' is not a shared library", library);
  }
  lib = ok ? &l.libs[0] : NULL;
  if (ok) {
    *names = calloc(lib->symbol_count + 1, sizeof(**names));
    ok = *names != NULL || rl_fail(&l, "out of memory");
  }
  for (k = 1; ok && k < lib->symbol_count; k++) {
    const char *name = rl_library_string(lib, lib->symbols[k].name);
    if (lib->symbols[k].shndx != RISCV_ELF_SHN_UNDEF || !name[0]) {
      continue;
    }
    (*names)[*count] = mettle_strdup(name);
    ok = (*names)[(*count)++] != NULL || rl_fail(&l, "out of memory");
  }
  if (!ok) {
    riscv_link_free_names(*names, *count);
    *names = NULL;
    *count = 0;
  }
  rl_release(&l);
  return ok;
}

void riscv_link_free_names(char **names, size_t count) {
  size_t i;
  for (i = 0; names && i < count; i++) {
    free(names[i]);
  }
  free(names);
}

int riscv_link_undefined_names(const char *object, char ***names,
                               size_t *count, char *error,
                               size_t error_capacity) {
  RlLink l;
  const RlObject *o;
  size_t k;
  int ok;
  memset(&l, 0, sizeof(l));
  l.error = error;
  l.error_capacity = error_capacity;
  *names = NULL;
  *count = 0;
  if (error && error_capacity) {
    error[0] = '\0';
  }
  ok = rl_load_all(&l, &object, 1);
  if (ok && l.object_count != 1) {
    ok = rl_fail(&l, "'%s' is an archive, not an object", object);
  }
  o = ok ? &l.objects[0] : NULL;
  if (ok) {
    *names = calloc(o->symbol_count + 1, sizeof(**names));
    ok = *names != NULL || rl_fail(&l, "out of memory");
  }
  for (k = 1; ok && k < o->symbol_count; k++) {
    if (o->symbols[k].shndx != RISCV_ELF_SHN_UNDEF ||
        !rl_symbol_name(o, k)[0]) {
      continue;
    }
    (*names)[*count] = mettle_strdup(rl_symbol_name(o, k));
    if (!(*names)[*count]) {
      ok = rl_fail(&l, "out of memory");
      break;
    }
    (*count)++;
  }
  if (ok && l.tls) {
    (*names)[*count] = mettle_strdup(RL_TLS_ENTRY);
    ok = (*names)[*count] != NULL || rl_fail(&l, "out of memory");
    *count += ok ? 1 : 0;
  }
  if (!ok) {
    riscv_link_free_names(*names, *count);
    *names = NULL;
    *count = 0;
  }
  rl_release(&l);
  return ok;
}
