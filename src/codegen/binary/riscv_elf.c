#include "codegen/binary/riscv_elf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#endif

void riscv_elf_buffer_init(RiscvElfBuffer *buffer) {
  memset(buffer, 0, sizeof(*buffer));
}

void riscv_elf_buffer_free(RiscvElfBuffer *buffer) {
  free(buffer->data);
  memset(buffer, 0, sizeof(*buffer));
}

int riscv_elf_buffer_reserve(RiscvElfBuffer *buffer, size_t extra) {
  size_t need = buffer->size + extra;
  size_t capacity = buffer->capacity ? buffer->capacity : 256;
  unsigned char *grown;
  if (buffer->failed || need < buffer->size) {
    buffer->failed = 1;
    return 0;
  }
  if (need <= buffer->capacity) {
    return 1;
  }
  while (capacity < need) {
    capacity *= 2;
  }
  grown = realloc(buffer->data, capacity);
  if (!grown) {
    buffer->failed = 1;
    return 0;
  }
  buffer->data = grown;
  buffer->capacity = capacity;
  return 1;
}

int riscv_elf_buffer_put(RiscvElfBuffer *buffer, const void *bytes,
                         size_t size) {
  if (!riscv_elf_buffer_reserve(buffer, size)) {
    return 0;
  }
  if (size) {
    memcpy(buffer->data + buffer->size, bytes, size);
  }
  buffer->size += size;
  return 1;
}

int riscv_elf_buffer_zeros(RiscvElfBuffer *buffer, size_t size) {
  if (!riscv_elf_buffer_reserve(buffer, size)) {
    return 0;
  }
  memset(buffer->data + buffer->size, 0, size);
  buffer->size += size;
  return 1;
}

int riscv_elf_buffer_align(RiscvElfBuffer *buffer, size_t alignment) {
  size_t past = alignment > 1 ? buffer->size % alignment : 0;
  return past ? riscv_elf_buffer_zeros(buffer, alignment - past) : 1;
}

int riscv_elf_buffer_string(RiscvElfBuffer *buffer, const char *text,
                            uint32_t *offset) {
  if (buffer->size == 0 && !riscv_elf_buffer_zeros(buffer, 1)) {
    return 0;
  }
  if (!text || !text[0]) {
    *offset = 0;
    return 1;
  }
  *offset = (uint32_t)buffer->size;
  return riscv_elf_buffer_put(buffer, text, strlen(text) + 1);
}

int riscv_elf_buffer_save(const RiscvElfBuffer *buffer, const char *path,
                          int executable) {
  FILE *file;
  int ok;
  if (buffer->failed) {
    return 0;
  }
  remove(path);
  file = fopen(path, "wb");
  if (!file) {
    return 0;
  }
  ok = buffer->size == 0 ||
       fwrite(buffer->data, 1, buffer->size, file) == buffer->size;
  ok = fclose(file) == 0 && ok;
#ifndef _WIN32
  if (ok && executable) {
    ok = chmod(path, 0755) == 0;
  }
#else
  (void)executable;
#endif
  if (!ok) {
    remove(path);
  }
  return ok;
}

uint64_t riscv_elf_read(const unsigned char *bytes, size_t size) {
  uint64_t value = 0;
  size_t i;
  for (i = 0; i < size; i++) {
    value |= (uint64_t)bytes[i] << (8 * i);
  }
  return value;
}

void riscv_elf_write(unsigned char *bytes, uint64_t value, size_t size) {
  size_t i;
  for (i = 0; i < size; i++) {
    bytes[i] = (unsigned char)(value >> (8 * i));
  }
}

size_t riscv_elf_header_size(int xlen) { return xlen == 64 ? 64 : 52; }
size_t riscv_elf_section_size(int xlen) { return xlen == 64 ? 64 : 40; }
size_t riscv_elf_symbol_size(int xlen) { return xlen == 64 ? 24 : 16; }
size_t riscv_elf_rela_size(int xlen) { return xlen == 64 ? 24 : 12; }
size_t riscv_elf_segment_size(int xlen) { return xlen == 64 ? 56 : 32; }

void riscv_elf_encode_header(unsigned char *out, int xlen,
                             const RiscvElfHeader *header) {
  size_t w = xlen == 64 ? 8 : 4;
  unsigned char *p = out + 16;
  memset(out, 0, riscv_elf_header_size(xlen));
  out[0] = 0x7F;
  out[1] = 'E';
  out[2] = 'L';
  out[3] = 'F';
  out[4] = xlen == 64 ? 2 : 1;
  out[5] = 1;
  out[6] = 1;
  riscv_elf_write(p, header->type, 2);
  riscv_elf_write(p + 2, header->machine, 2);
  riscv_elf_write(p + 4, 1, 4);
  p += 8;
  riscv_elf_write(p, header->entry, w);
  riscv_elf_write(p + w, header->phoff, w);
  riscv_elf_write(p + 2 * w, header->shoff, w);
  p += 3 * w;
  riscv_elf_write(p, header->flags, 4);
  riscv_elf_write(p + 4, riscv_elf_header_size(xlen), 2);
  riscv_elf_write(p + 6, header->phnum ? riscv_elf_segment_size(xlen) : 0, 2);
  riscv_elf_write(p + 8, header->phnum, 2);
  riscv_elf_write(p + 10, riscv_elf_section_size(xlen), 2);
  riscv_elf_write(p + 12, header->shnum, 2);
  riscv_elf_write(p + 14, header->shstrndx, 2);
}

void riscv_elf_encode_section(unsigned char *out, int xlen,
                              const RiscvElfSection *section) {
  size_t w = xlen == 64 ? 8 : 4;
  unsigned char *p = out;
  riscv_elf_write(p, section->name, 4);
  riscv_elf_write(p + 4, section->type, 4);
  p += 8;
  riscv_elf_write(p, section->flags, w);
  riscv_elf_write(p + w, section->addr, w);
  riscv_elf_write(p + 2 * w, section->offset, w);
  riscv_elf_write(p + 3 * w, section->size, w);
  p += 4 * w;
  riscv_elf_write(p, section->link, 4);
  riscv_elf_write(p + 4, section->info, 4);
  riscv_elf_write(p + 8, section->addralign, w);
  riscv_elf_write(p + 8 + w, section->entsize, w);
}

void riscv_elf_encode_symbol(unsigned char *out, int xlen,
                             const RiscvElfSymbol *symbol) {
  riscv_elf_write(out, symbol->name, 4);
  if (xlen == 64) {
    out[4] = symbol->info;
    out[5] = symbol->other;
    riscv_elf_write(out + 6, symbol->shndx, 2);
    riscv_elf_write(out + 8, symbol->value, 8);
    riscv_elf_write(out + 16, symbol->size, 8);
    return;
  }
  riscv_elf_write(out + 4, symbol->value, 4);
  riscv_elf_write(out + 8, symbol->size, 4);
  out[12] = symbol->info;
  out[13] = symbol->other;
  riscv_elf_write(out + 14, symbol->shndx, 2);
}

void riscv_elf_encode_rela(unsigned char *out, int xlen,
                           const RiscvElfRela *rela) {
  if (xlen == 64) {
    riscv_elf_write(out, rela->offset, 8);
    riscv_elf_write(out + 8, ((uint64_t)rela->symbol << 32) | rela->type, 8);
    riscv_elf_write(out + 16, (uint64_t)rela->addend, 8);
    return;
  }
  riscv_elf_write(out, rela->offset, 4);
  riscv_elf_write(out + 4, ((uint64_t)rela->symbol << 8) | (rela->type & 0xFFu),
                  4);
  riscv_elf_write(out + 8, (uint64_t)rela->addend, 4);
}

void riscv_elf_encode_segment(unsigned char *out, int xlen,
                              const RiscvElfSegment *segment) {
  riscv_elf_write(out, segment->type, 4);
  if (xlen == 64) {
    riscv_elf_write(out + 4, segment->flags, 4);
    riscv_elf_write(out + 8, segment->offset, 8);
    riscv_elf_write(out + 16, segment->vaddr, 8);
    riscv_elf_write(out + 24, segment->vaddr, 8);
    riscv_elf_write(out + 32, segment->filesz, 8);
    riscv_elf_write(out + 40, segment->memsz, 8);
    riscv_elf_write(out + 48, segment->align, 8);
    return;
  }
  riscv_elf_write(out + 4, segment->offset, 4);
  riscv_elf_write(out + 8, segment->vaddr, 4);
  riscv_elf_write(out + 12, segment->vaddr, 4);
  riscv_elf_write(out + 16, segment->filesz, 4);
  riscv_elf_write(out + 20, segment->memsz, 4);
  riscv_elf_write(out + 24, segment->flags, 4);
  riscv_elf_write(out + 28, segment->align, 4);
}

int riscv_elf_decode_header(const unsigned char *in, size_t size, int *xlen,
                            RiscvElfHeader *header) {
  size_t w;
  const unsigned char *p;
  if (size < 52 || in[0] != 0x7F || in[1] != 'E' || in[2] != 'L' ||
      in[3] != 'F' || in[5] != 1 || (in[4] != 1 && in[4] != 2)) {
    return 0;
  }
  *xlen = in[4] == 2 ? 64 : 32;
  if (size < riscv_elf_header_size(*xlen)) {
    return 0;
  }
  w = *xlen == 64 ? 8 : 4;
  p = in + 16;
  header->type = (uint16_t)riscv_elf_read(p, 2);
  header->machine = (uint16_t)riscv_elf_read(p + 2, 2);
  p += 8;
  header->entry = riscv_elf_read(p, w);
  header->phoff = riscv_elf_read(p + w, w);
  header->shoff = riscv_elf_read(p + 2 * w, w);
  p += 3 * w;
  header->flags = (uint32_t)riscv_elf_read(p, 4);
  header->phnum = (uint16_t)riscv_elf_read(p + 8, 2);
  header->shnum = (uint16_t)riscv_elf_read(p + 12, 2);
  header->shstrndx = (uint16_t)riscv_elf_read(p + 14, 2);
  return riscv_elf_read(p + 10, 2) == riscv_elf_section_size(*xlen) ||
         header->shnum == 0;
}

void riscv_elf_decode_section(const unsigned char *in, int xlen,
                              RiscvElfSection *section) {
  size_t w = xlen == 64 ? 8 : 4;
  const unsigned char *p = in;
  section->name = (uint32_t)riscv_elf_read(p, 4);
  section->type = (uint32_t)riscv_elf_read(p + 4, 4);
  p += 8;
  section->flags = riscv_elf_read(p, w);
  section->addr = riscv_elf_read(p + w, w);
  section->offset = riscv_elf_read(p + 2 * w, w);
  section->size = riscv_elf_read(p + 3 * w, w);
  p += 4 * w;
  section->link = (uint32_t)riscv_elf_read(p, 4);
  section->info = (uint32_t)riscv_elf_read(p + 4, 4);
  section->addralign = riscv_elf_read(p + 8, w);
  section->entsize = riscv_elf_read(p + 8 + w, w);
}

void riscv_elf_decode_symbol(const unsigned char *in, int xlen,
                             RiscvElfSymbol *symbol) {
  symbol->name = (uint32_t)riscv_elf_read(in, 4);
  if (xlen == 64) {
    symbol->info = in[4];
    symbol->other = in[5];
    symbol->shndx = (uint16_t)riscv_elf_read(in + 6, 2);
    symbol->value = riscv_elf_read(in + 8, 8);
    symbol->size = riscv_elf_read(in + 16, 8);
    return;
  }
  symbol->value = riscv_elf_read(in + 4, 4);
  symbol->size = riscv_elf_read(in + 8, 4);
  symbol->info = in[12];
  symbol->other = in[13];
  symbol->shndx = (uint16_t)riscv_elf_read(in + 14, 2);
}

void riscv_elf_decode_rela(const unsigned char *in, int xlen,
                           RiscvElfRela *rela) {
  uint64_t info;
  if (xlen == 64) {
    rela->offset = riscv_elf_read(in, 8);
    info = riscv_elf_read(in + 8, 8);
    rela->symbol = (uint32_t)(info >> 32);
    rela->type = (uint32_t)info;
    rela->addend = (int64_t)riscv_elf_read(in + 16, 8);
    return;
  }
  rela->offset = riscv_elf_read(in, 4);
  info = riscv_elf_read(in + 4, 4);
  rela->symbol = (uint32_t)(info >> 8);
  rela->type = (uint32_t)(info & 0xFFu);
  rela->addend = (int32_t)riscv_elf_read(in + 8, 4);
}

const char *riscv_elf_relocation_name(uint32_t type) {
  static const char *const names[] = {
      "R_RISCV_NONE",         "R_RISCV_32",           "R_RISCV_64",
      "R_RISCV_RELATIVE",     "R_RISCV_COPY",         "R_RISCV_JUMP_SLOT",
      "R_RISCV_TLS_DTPMOD32", "R_RISCV_TLS_DTPMOD64", "R_RISCV_TLS_DTPREL32",
      "R_RISCV_TLS_DTPREL64", "R_RISCV_TLS_TPREL32",  "R_RISCV_TLS_TPREL64",
      "R_RISCV_TLSDESC",      NULL,                   NULL,
      NULL,                   "R_RISCV_BRANCH",       "R_RISCV_JAL",
      "R_RISCV_CALL",         "R_RISCV_CALL_PLT",     "R_RISCV_GOT_HI20",
      "R_RISCV_TLS_GOT_HI20", "R_RISCV_TLS_GD_HI20",  "R_RISCV_PCREL_HI20",
      "R_RISCV_PCREL_LO12_I", "R_RISCV_PCREL_LO12_S", "R_RISCV_HI20",
      "R_RISCV_LO12_I",       "R_RISCV_LO12_S",       "R_RISCV_TPREL_HI20",
      "R_RISCV_TPREL_LO12_I", "R_RISCV_TPREL_LO12_S", "R_RISCV_TPREL_ADD",
      "R_RISCV_ADD8",         "R_RISCV_ADD16",        "R_RISCV_ADD32",
      "R_RISCV_ADD64",        "R_RISCV_SUB8",         "R_RISCV_SUB16",
      "R_RISCV_SUB32",        "R_RISCV_SUB64",        "R_RISCV_GOT32_PCREL",
      NULL,                   "R_RISCV_ALIGN",        "R_RISCV_RVC_BRANCH",
      "R_RISCV_RVC_JUMP",     NULL,                   NULL,
      NULL,                   NULL,                   NULL,
      "R_RISCV_RELAX",        "R_RISCV_SUB6",         "R_RISCV_SET6",
      "R_RISCV_SET8",         "R_RISCV_SET16",        "R_RISCV_SET32",
      "R_RISCV_32_PCREL",     "R_RISCV_IRELATIVE",    "R_RISCV_PLT32",
      "R_RISCV_SET_ULEB128",  "R_RISCV_SUB_ULEB128"};
  if (type < sizeof(names) / sizeof(names[0]) && names[type]) {
    return names[type];
  }
  return "an unassigned relocation type";
}

static int64_t riscv_elf_upper(int64_t displacement) {
  int64_t biased = displacement + 0x800;
  return biased >= 0 ? biased >> 12 : -((-biased + 4095) >> 12);
}

int riscv_elf_patch_upper(unsigned char *site, int64_t displacement) {
  uint32_t word = (uint32_t)riscv_elf_read(site, 4);
  int64_t upper = riscv_elf_upper(displacement);
  if (displacement < -2147483648LL - 0x800LL ||
      displacement > 2147483647LL - 0x800LL) {
    return 0;
  }
  word = (word & 0xFFFu) | (((uint32_t)upper & 0xFFFFFu) << 12);
  riscv_elf_write(site, word, 4);
  return 1;
}

void riscv_elf_patch_lower(unsigned char *site, int64_t displacement,
                           int store_form) {
  uint32_t word = (uint32_t)riscv_elf_read(site, 4);
  uint32_t lower =
      (uint32_t)(displacement - riscv_elf_upper(displacement) * 4096) & 0xFFFu;
  if (store_form) {
    word = (word & 0x01FFF07Fu) | ((lower >> 5) << 25) |
           ((lower & 0x1Fu) << 7);
  } else {
    word = (word & 0x000FFFFFu) | (lower << 20);
  }
  riscv_elf_write(site, word, 4);
}

typedef struct {
  size_t section;
  size_t start;
  size_t end;
  const char *symbol;
} RoPiece;

typedef struct {
  const BinaryEmitter *emitter;
  const RiscvElfBuffer *attributes;
  int xlen;
  unsigned flags;
  int split;
  RoPiece *pieces;
  size_t piece_count;
  size_t *first_piece;
  char *error;
  size_t error_capacity;
  RiscvElfBuffer out;
  RiscvElfBuffer symtab;
  RiscvElfBuffer strtab;
  RiscvElfBuffer shstrtab;
  RiscvElfBuffer *relas;
  RiscvElfSection *sections;
  size_t section_count;
  uint32_t *symbol_index;
  const char **undefined;
  uint32_t *undefined_index;
  size_t undefined_count;
  uint32_t symbol_count;
  uint32_t first_global;
  unsigned label_id;
} RiscvObject;

static int ro_fail(RiscvObject *o, const char *fmt, ...) {
  va_list args;
  if (o->error && o->error_capacity) {
    va_start(args, fmt);
    vsnprintf(o->error, o->error_capacity, fmt, args);
    va_end(args);
  }
  return 0;
}

static uint64_t ro_section_flags(BinarySectionKind kind) {
  switch (kind) {
  case BINARY_SECTION_TEXT:
    return RISCV_ELF_SHF_ALLOC | RISCV_ELF_SHF_EXECINSTR;
  case BINARY_SECTION_RDATA:
    return RISCV_ELF_SHF_ALLOC;
  case BINARY_SECTION_DATA:
  case BINARY_SECTION_BSS:
    return RISCV_ELF_SHF_ALLOC | RISCV_ELF_SHF_WRITE;
  default:
    return 0;
  }
}

static int ro_add_symbol(RiscvObject *o, const char *name, uint64_t value,
                         uint64_t size, unsigned bind, unsigned type,
                         uint16_t shndx, uint32_t *index) {
  unsigned char entry[24];
  RiscvElfSymbol symbol;
  memset(&symbol, 0, sizeof(symbol));
  if (!riscv_elf_buffer_string(&o->strtab, name, &symbol.name)) {
    return 0;
  }
  symbol.value = value;
  symbol.size = size;
  symbol.info = (unsigned char)((bind << 4) | (type & 0xFu));
  symbol.shndx = shndx;
  riscv_elf_encode_symbol(entry, o->xlen, &symbol);
  if (index) {
    *index = o->symbol_count;
  }
  o->symbol_count++;
  return riscv_elf_buffer_put(&o->symtab, entry,
                              riscv_elf_symbol_size(o->xlen));
}

static unsigned ro_symbol_type(const RiscvObject *o, const BinarySymbol *s) {
  const BinarySection *section = &o->emitter->sections[s->section_index];
  return section->kind == BINARY_SECTION_TEXT ? RISCV_ELF_STT_FUNC
                                              : RISCV_ELF_STT_OBJECT;
}

static int ro_symbol_is_defined(const RiscvObject *o, const BinarySymbol *s) {
  return s->binding != BINARY_SYMBOL_EXTERNAL &&
         s->section_index < o->emitter->section_count;
}

static unsigned ro_symbol_binding(const BinarySymbol *s) {
  if (s->binding == BINARY_SYMBOL_LOCAL) {
    return RISCV_ELF_STB_LOCAL;
  }
  return s->binding == BINARY_SYMBOL_WEAK ? RISCV_ELF_STB_WEAK
                                          : RISCV_ELF_STB_GLOBAL;
}

static size_t ro_piece_of(const RiscvObject *o, size_t section,
                          size_t offset) {
  size_t k = o->first_piece[section];
  while (k + 1 < o->piece_count && o->pieces[k + 1].section == section &&
         o->pieces[k + 1].start <= offset) {
    k++;
  }
  return k;
}

static int ro_emit_defined(RiscvObject *o, int local) {
  size_t i;
  for (i = 0; i < o->emitter->symbol_count; i++) {
    const BinarySymbol *s = &o->emitter->symbols[i];
    if (!ro_symbol_is_defined(o, s) ||
        (s->binding == BINARY_SYMBOL_LOCAL) != local) {
      continue;
    }
    size_t piece = ro_piece_of(o, s->section_index, s->value);
    if (!ro_add_symbol(o, s->name, s->value - o->pieces[piece].start, s->size,
                       ro_symbol_binding(s), ro_symbol_type(o, s),
                       (uint16_t)(piece + 1), &o->symbol_index[i])) {
      return 0;
    }
  }
  return 1;
}

static int ro_emit_declared(RiscvObject *o) {
  size_t i;
  for (i = 0; i < o->emitter->symbol_count; i++) {
    const BinarySymbol *s = &o->emitter->symbols[i];
    if (ro_symbol_is_defined(o, s)) {
      continue;
    }
    if (!ro_add_symbol(o, s->name, 0, 0, RISCV_ELF_STB_GLOBAL,
                       RISCV_ELF_STT_NOTYPE, RISCV_ELF_SHN_UNDEF,
                       &o->symbol_index[i])) {
      return 0;
    }
  }
  return 1;
}

static int ro_find_undefined(const RiscvObject *o, const char *name,
                             size_t *slot) {
  size_t i;
  for (i = 0; i < o->undefined_count; i++) {
    if (strcmp(o->undefined[i], name) == 0) {
      *slot = i;
      return 1;
    }
  }
  return 0;
}

static int ro_collect_undefined(RiscvObject *o) {
  size_t i;
  size_t slot;
  for (i = 0; i < o->emitter->relocation_count; i++) {
    const char *name = o->emitter->relocations[i].symbol_name;
    if (binary_emitter_find_symbol(o->emitter, name) ||
        ro_find_undefined(o, name, &slot)) {
      continue;
    }
    o->undefined[o->undefined_count++] = name;
  }
  for (i = 0; i < o->undefined_count; i++) {
    if (!ro_add_symbol(o, o->undefined[i], 0, 0, RISCV_ELF_STB_GLOBAL,
                       RISCV_ELF_STT_NOTYPE, RISCV_ELF_SHN_UNDEF,
                       &o->undefined_index[i])) {
      return 0;
    }
  }
  return 1;
}

static int ro_is_pair(BinaryRelocationKind kind) {
  return kind == BINARY_RELOCATION_RISCV_PCREL_I ||
         kind == BINARY_RELOCATION_RISCV_PCREL_S;
}

static int ro_emit_labels(RiscvObject *o, uint32_t *labels) {
  size_t i;
  char name[32];
  for (i = 0; i < o->emitter->relocation_count; i++) {
    const BinaryRelocation *r = &o->emitter->relocations[i];
    if (!ro_is_pair(r->kind)) {
      continue;
    }
    size_t piece = ro_piece_of(o, r->section_index, r->offset);
    snprintf(name, sizeof(name), ".Lpcrel_hi%u", o->label_id++);
    if (!ro_add_symbol(o, name, r->offset - o->pieces[piece].start, 0,
                       RISCV_ELF_STB_LOCAL, RISCV_ELF_STT_NOTYPE,
                       (uint16_t)(piece + 1), &labels[i])) {
      return 0;
    }
  }
  return 1;
}

static int ro_build_symbols(RiscvObject *o, uint32_t *labels) {
  return ro_add_symbol(o, NULL, 0, 0, 0, 0, 0, NULL) &&
         ro_emit_defined(o, 1) && ro_emit_labels(o, labels) &&
         ((o->first_global = o->symbol_count), 1) && ro_emit_defined(o, 0) &&
         ro_emit_declared(o) && ro_collect_undefined(o);
}

static uint32_t ro_target_index(const RiscvObject *o, const char *name) {
  const BinarySymbol *s = binary_emitter_find_symbol(o->emitter, name);
  size_t slot = 0;
  if (s) {
    return o->symbol_index[s - o->emitter->symbols];
  }
  return ro_find_undefined(o, name, &slot) ? o->undefined_index[slot] : 0;
}

static int ro_put_rela(RiscvObject *o, size_t section, uint64_t offset,
                       uint32_t symbol, uint32_t type, int64_t addend) {
  unsigned char entry[24];
  RiscvElfRela rela;
  rela.offset = offset;
  rela.symbol = symbol;
  rela.type = type;
  rela.addend = addend;
  riscv_elf_encode_rela(entry, o->xlen, &rela);
  return riscv_elf_buffer_put(&o->relas[section], entry,
                              riscv_elf_rela_size(o->xlen));
}

static int ro_emit_relocation(RiscvObject *o, const BinaryRelocation *r,
                              uint32_t label) {
  uint32_t target = ro_target_index(o, r->symbol_name);
  size_t s = ro_piece_of(o, r->section_index, r->offset);
  uint64_t offset = r->offset - o->pieces[s].start;
  if (!target) {
    return ro_fail(o, "relocation against '%s' has no symbol",
                   r->symbol_name);
  }
  switch (r->kind) {
  case BINARY_RELOCATION_ADDR64:
    return o->xlen == 64
               ? ro_put_rela(o, s, offset, target, RISCV_ELF_R_64, r->addend)
               : ro_fail(o, "a 64-bit address of '%s' in an RV32 object",
                         r->symbol_name);
  case BINARY_RELOCATION_ADDR32NB:
    return ro_put_rela(o, s, offset, target, RISCV_ELF_R_32, r->addend);
  case BINARY_RELOCATION_RISCV_CALL:
    return ro_put_rela(o, s, offset, target, RISCV_ELF_R_CALL_PLT,
                       r->addend);
  case BINARY_RELOCATION_RISCV_JAL:
    return ro_put_rela(o, s, offset, target, RISCV_ELF_R_JAL, r->addend);
  case BINARY_RELOCATION_RISCV_PCREL_I:
  case BINARY_RELOCATION_RISCV_PCREL_S:
    return ro_put_rela(o, s, offset, target, RISCV_ELF_R_PCREL_HI20,
                       r->addend) &&
           ro_put_rela(o, s, offset + 4, label,
                       r->kind == BINARY_RELOCATION_RISCV_PCREL_S
                           ? RISCV_ELF_R_PCREL_LO12_S
                           : RISCV_ELF_R_PCREL_LO12_I,
                       0);
  default:
    return ro_fail(o, "relocation kind %d against '%s' has no RISC-V ELF "
                      "relocation type",
                   (int)r->kind, r->symbol_name);
  }
}

static int ro_build_relocations(RiscvObject *o, const uint32_t *labels) {
  size_t i;
  for (i = 0; i < o->emitter->relocation_count; i++) {
    const BinaryRelocation *r = &o->emitter->relocations[i];
    if (r->section_index >= o->emitter->section_count) {
      return ro_fail(o, "a relocation names a section that does not exist");
    }
    if (!ro_emit_relocation(o, r, labels[i])) {
      return 0;
    }
  }
  return 1;
}

static RiscvElfSection *ro_new_section(RiscvObject *o, const char *name,
                                       uint32_t type) {
  RiscvElfSection *section = &o->sections[o->section_count++];
  memset(section, 0, sizeof(*section));
  section->type = type;
  section->addralign = 1;
  if (!riscv_elf_buffer_string(&o->shstrtab, name, &section->name)) {
    return NULL;
  }
  return section;
}

static int ro_place(RiscvObject *o, RiscvElfSection *section,
                    const RiscvElfBuffer *content) {
  if (!riscv_elf_buffer_align(&o->out, (size_t)section->addralign)) {
    return 0;
  }
  section->offset = o->out.size;
  section->size = content->size;
  return riscv_elf_buffer_put(&o->out, content->data, content->size);
}

static size_t ro_piece_alignment(const RiscvObject *o, const RoPiece *piece) {
  size_t alignment = o->emitter->sections[piece->section].alignment;
  alignment = alignment ? alignment : 1;
  while (piece->start % alignment != 0) {
    alignment /= 2;
  }
  return alignment;
}

static RiscvElfSection *ro_piece_section(RiscvObject *o,
                                         const RoPiece *piece, int nobits) {
  const char *base = o->emitter->sections[piece->section].name;
  char *name;
  RiscvElfSection *section;
  if (!piece->symbol) {
    return ro_new_section(o, base, nobits ? RISCV_ELF_SHT_NOBITS
                                          : RISCV_ELF_SHT_PROGBITS);
  }
  name = malloc(strlen(base) + strlen(piece->symbol) + 2);
  if (!name) {
    return NULL;
  }
  sprintf(name, "%s.%s", base, piece->symbol);
  section = ro_new_section(o, name, nobits ? RISCV_ELF_SHT_NOBITS
                                           : RISCV_ELF_SHT_PROGBITS);
  free(name);
  return section;
}

static int ro_content_sections(RiscvObject *o) {
  size_t i;
  for (i = 0; i < o->piece_count; i++) {
    const RoPiece *piece = &o->pieces[i];
    const BinarySection *in = &o->emitter->sections[piece->section];
    int nobits = in->kind == BINARY_SECTION_BSS;
    RiscvElfSection *section = ro_piece_section(o, piece, nobits);
    if (!section) {
      return 0;
    }
    section->flags = ro_section_flags(in->kind);
    section->addralign = ro_piece_alignment(o, piece);
    if (!riscv_elf_buffer_align(&o->out, (size_t)section->addralign)) {
      return 0;
    }
    section->offset = o->out.size;
    section->size = piece->end - piece->start;
    if (!nobits && piece->start < in->size &&
        !riscv_elf_buffer_put(&o->out, in->data + piece->start,
                              (piece->end < in->size ? piece->end
                                                     : in->size) -
                                  piece->start)) {
      return 0;
    }
    if (!nobits && piece->symbol &&
        !riscv_elf_buffer_zeros(&o->out, section->offset +
                                             (piece->end - piece->start) -
                                             o->out.size)) {
      return 0;
    }
    if (!nobits) {
      section->size = o->out.size - section->offset;
    }
  }
  return 1;
}

static int ro_rela_sections(RiscvObject *o, uint32_t symtab_index) {
  size_t i;
  char name[512];
  for (i = 0; i < o->piece_count; i++) {
    RiscvElfSection *section;
    const char *base = o->emitter->sections[o->pieces[i].section].name;
    if (o->relas[i].size == 0) {
      continue;
    }
    if (o->pieces[i].symbol) {
      snprintf(name, sizeof(name), ".rela%s.%s", base, o->pieces[i].symbol);
    } else {
      snprintf(name, sizeof(name), ".rela%s", base);
    }
    section = ro_new_section(o, name, RISCV_ELF_SHT_RELA);
    if (!section) {
      return 0;
    }
    section->flags = 0x40;
    section->addralign = o->xlen / 8;
    section->entsize = riscv_elf_rela_size(o->xlen);
    section->link = symtab_index;
    section->info = (uint32_t)(i + 1);
    if (!ro_place(o, section, &o->relas[i])) {
      return 0;
    }
  }
  return 1;
}

static size_t ro_rela_section_count(const RiscvObject *o) {
  size_t count = 0;
  size_t i;
  for (i = 0; i < o->piece_count; i++) {
    count += o->relas[i].size != 0;
  }
  return count;
}

static int ro_table_sections(RiscvObject *o) {
  RiscvElfSection *section = ro_new_section(o, ".symtab", RISCV_ELF_SHT_SYMTAB);
  uint32_t strtab_name = 0;
  uint32_t shstrtab_name = 0;
  if (!section) {
    return 0;
  }
  section->addralign = o->xlen / 8;
  section->entsize = riscv_elf_symbol_size(o->xlen);
  section->link = (uint32_t)o->section_count;
  section->info = o->first_global;
  if (!ro_place(o, section, &o->symtab) ||
      !riscv_elf_buffer_string(&o->shstrtab, ".strtab", &strtab_name) ||
      !riscv_elf_buffer_string(&o->shstrtab, ".shstrtab", &shstrtab_name)) {
    return 0;
  }
  section = &o->sections[o->section_count++];
  memset(section, 0, sizeof(*section));
  section->name = strtab_name;
  section->type = RISCV_ELF_SHT_STRTAB;
  section->addralign = 1;
  if (!ro_place(o, section, &o->strtab)) {
    return 0;
  }
  section = &o->sections[o->section_count++];
  memset(section, 0, sizeof(*section));
  section->name = shstrtab_name;
  section->type = RISCV_ELF_SHT_STRTAB;
  section->addralign = 1;
  return ro_place(o, section, &o->shstrtab);
}

static int ro_layout(RiscvObject *o) {
  RiscvElfSection *note;
  uint32_t symtab_index;
  if (!riscv_elf_buffer_zeros(&o->out, riscv_elf_header_size(o->xlen)) ||
      !ro_new_section(o, NULL, RISCV_ELF_SHT_NULL)) {
    return 0;
  }
  o->sections[0].addralign = 0;
  if (!ro_content_sections(o)) {
    return 0;
  }
  note = ro_new_section(o, ".note.GNU-stack", RISCV_ELF_SHT_PROGBITS);
  if (!note) {
    return 0;
  }
  note->offset = o->out.size;
  if (o->attributes) {
    RiscvElfSection *attributes =
        ro_new_section(o, ".riscv.attributes", 0x70000003u);
    if (!attributes || !ro_place(o, attributes, o->attributes)) {
      return 0;
    }
  }
  symtab_index = (uint32_t)(o->section_count + ro_rela_section_count(o));
  return ro_rela_sections(o, symtab_index) && ro_table_sections(o);
}

static int ro_finish(RiscvObject *o, const char *path) {
  RiscvElfHeader header;
  unsigned char encoded[64];
  size_t i;
  memset(&header, 0, sizeof(header));
  if (!riscv_elf_buffer_align(&o->out, (size_t)o->xlen / 8)) {
    return 0;
  }
  header.type = RISCV_ELF_ET_REL;
  header.machine = RISCV_ELF_MACHINE;
  header.flags = o->flags;
  header.shoff = o->out.size;
  header.shnum = (uint16_t)o->section_count;
  header.shstrndx = (uint16_t)(o->section_count - 1);
  for (i = 0; i < o->section_count; i++) {
    riscv_elf_encode_section(encoded, o->xlen, &o->sections[i]);
    if (!riscv_elf_buffer_put(&o->out, encoded,
                              riscv_elf_section_size(o->xlen))) {
      return 0;
    }
  }
  riscv_elf_encode_header(o->out.data, o->xlen, &header);
  if (!riscv_elf_buffer_save(&o->out, path, 0)) {
    return ro_fail(o, "cannot write '%s'", path);
  }
  return 1;
}

static int ro_compare_sizes(const void *a, const void *b) {
  size_t x = *(const size_t *)a;
  size_t y = *(const size_t *)b;
  return x < y ? -1 : x > y;
}

static int ro_splits(const BinarySection *section) {
  return section->kind == BINARY_SECTION_TEXT ||
         section->kind == BINARY_SECTION_RDATA ||
         section->kind == BINARY_SECTION_DATA ||
         section->kind == BINARY_SECTION_BSS;
}

static size_t ro_section_end(const BinarySection *section) {
  return section->size > section->virtual_size ? section->size
                                               : section->virtual_size;
}

static const char *ro_cut_name(const RiscvObject *o, size_t section,
                               size_t value) {
  const char *best = NULL;
  size_t i;
  for (i = 0; i < o->emitter->symbol_count; i++) {
    const BinarySymbol *s = &o->emitter->symbols[i];
    if (!ro_symbol_is_defined(o, s) || s->section_index != section ||
        s->value != value) {
      continue;
    }
    if (!best || s->binding != BINARY_SYMBOL_LOCAL) {
      best = s->name;
    }
  }
  return best;
}

static size_t ro_cuts(const RiscvObject *o, size_t section, size_t *cuts) {
  size_t count = 1;
  size_t kept = 1;
  size_t i;
  cuts[0] = 0;
  for (i = 0; i < o->emitter->symbol_count; i++) {
    const BinarySymbol *s = &o->emitter->symbols[i];
    if (ro_symbol_is_defined(o, s) && s->section_index == section) {
      cuts[count++] = s->value;
    }
  }
  qsort(cuts, count, sizeof(*cuts), ro_compare_sizes);
  for (i = 1; i < count; i++) {
    if (cuts[i] != cuts[kept - 1]) {
      cuts[kept++] = cuts[i];
    }
  }
  return kept;
}

static int ro_reach_inside(const RiscvObject *o, size_t section,
                           const size_t *cuts, size_t count) {
  size_t i;
  for (i = 0; i < o->emitter->relocation_count; i++) {
    const BinaryRelocation *r = &o->emitter->relocations[i];
    const BinarySymbol *s =
        binary_emitter_find_symbol(o->emitter, r->symbol_name);
    size_t k = 0;
    int64_t target;
    size_t end;
    if (!s || !ro_symbol_is_defined(o, s) || s->section_index != section) {
      continue;
    }
    while (k + 1 < count && cuts[k + 1] <= s->value) {
      k++;
    }
    end = k + 1 < count ? cuts[k + 1]
                        : ro_section_end(&o->emitter->sections[section]);
    target = (int64_t)s->value + r->addend;
    if (target < (int64_t)cuts[k] || target > (int64_t)end) {
      return 0;
    }
  }
  return 1;
}

static int ro_add_piece(RiscvObject *o, size_t section, size_t start,
                        size_t end, const char *symbol) {
  RoPiece *piece = &o->pieces[o->piece_count++];
  piece->section = section;
  piece->start = start;
  piece->end = end;
  piece->symbol = symbol;
  return 1;
}

static int ro_section_pieces(RiscvObject *o, size_t section, size_t *cuts) {
  const BinarySection *in = &o->emitter->sections[section];
  size_t count;
  size_t k;
  o->first_piece[section] = o->piece_count;
  if (!o->split || !ro_splits(in)) {
    return ro_add_piece(o, section, 0, ro_section_end(in), NULL);
  }
  count = ro_cuts(o, section, cuts);
  if (!ro_reach_inside(o, section, cuts, count)) {
    return ro_add_piece(o, section, 0, ro_section_end(in), NULL);
  }
  for (k = 0; k < count; k++) {
    size_t end = k + 1 < count ? cuts[k + 1] : ro_section_end(in);
    if (!ro_add_piece(o, section, cuts[k], end,
                      ro_cut_name(o, section, cuts[k]))) {
      return 0;
    }
  }
  return 1;
}

static int ro_make_pieces(RiscvObject *o) {
  size_t sections = o->emitter->section_count;
  size_t *cuts = calloc(o->emitter->symbol_count + 2, sizeof(*cuts));
  size_t i;
  o->pieces = calloc(sections + o->emitter->symbol_count + 1,
                     sizeof(*o->pieces));
  o->first_piece = calloc(sections + 1, sizeof(*o->first_piece));
  if (!cuts || !o->pieces || !o->first_piece) {
    free(cuts);
    return 0;
  }
  for (i = 0; i < sections; i++) {
    if (!ro_section_pieces(o, i, cuts)) {
      free(cuts);
      return 0;
    }
  }
  free(cuts);
  return 1;
}

static int ro_allocate(RiscvObject *o, uint32_t **labels) {
  size_t sections = o->piece_count;
  size_t relocations = o->emitter->relocation_count;
  size_t i;
  o->relas = calloc(sections + 1, sizeof(*o->relas));
  o->sections = calloc(2 * sections + 7, sizeof(*o->sections));
  o->symbol_index = calloc(o->emitter->symbol_count + 1, sizeof(uint32_t));
  o->undefined = calloc(relocations + 1, sizeof(*o->undefined));
  o->undefined_index = calloc(relocations + 1, sizeof(uint32_t));
  *labels = calloc(relocations + 1, sizeof(uint32_t));
  if (!o->relas || !o->sections || !o->symbol_index || !o->undefined ||
      !o->undefined_index || !*labels) {
    return 0;
  }
  for (i = 0; i < sections; i++) {
    riscv_elf_buffer_init(&o->relas[i]);
  }
  return 1;
}

static void ro_release(RiscvObject *o, uint32_t *labels) {
  size_t i;
  for (i = 0; o->relas && i < o->piece_count; i++) {
    riscv_elf_buffer_free(&o->relas[i]);
  }
  free(o->relas);
  free(o->pieces);
  free(o->first_piece);
  free(o->sections);
  free(o->symbol_index);
  free(o->undefined);
  free(o->undefined_index);
  free(labels);
  riscv_elf_buffer_free(&o->out);
  riscv_elf_buffer_free(&o->symtab);
  riscv_elf_buffer_free(&o->strtab);
  riscv_elf_buffer_free(&o->shstrtab);
}

int riscv_elf_write_object(const BinaryEmitter *emitter, int xlen,
                           unsigned flags, const RiscvElfBuffer *attributes,
                           int split, const char *path, char *error,
                           size_t error_capacity) {
  RiscvObject o;
  uint32_t *labels = NULL;
  int ok;
  memset(&o, 0, sizeof(o));
  o.emitter = emitter;
  o.attributes = attributes;
  o.xlen = xlen;
  o.flags = flags;
  o.split = split;
  o.error = error;
  o.error_capacity = error_capacity;
  if (!emitter || !path || (xlen != 32 && xlen != 64)) {
    return ro_fail(&o, "no emitter, output path or width for the object");
  }
  ok = ro_make_pieces(&o) && ro_allocate(&o, &labels) &&
       ro_build_symbols(&o, labels) &&
       ro_build_relocations(&o, labels) && ro_layout(&o) &&
       ro_finish(&o, path);
  if (!ok && error && error_capacity && !error[0]) {
    ro_fail(&o, "out of memory writing the object");
  }
  ro_release(&o, labels);
  return ok;
}

int riscv_elf_is_linux_layout_symbol(const char *name) {
  static const char *const names[] = {
      "__mettle_tls_image",   "__mettle_tls_image_end", "__mettle_tls_end",
      "__mettle_image_start", "__mettle_rela_start",    "__mettle_rela_end",
      "__mettle_pie_next",    "__global_pointer$"};
  size_t i;
  for (i = 0; name && i < sizeof(names) / sizeof(names[0]); i++) {
    if (strcmp(name, names[i]) == 0) {
      return 1;
    }
  }
  return 0;
}
