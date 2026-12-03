#include "codegen/binary/riscv_image.h"

#include "common.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RV_IMAGE_MAX_PIECES 64
#define RV_IMAGE_MAX_SECTIONS 96
#define RV_IMAGE_PAGE 4096u

static const char *g_image_elf;
static int g_image_lines;

void riscv_image_set(const char *elf_path, int lines) {
  g_image_elf = elf_path;
  g_image_lines = lines != 0;
}

const char *riscv_image_elf(void) { return g_image_elf; }

int riscv_image_lines(void) { return g_image_lines; }

static int g_image_crash;

void riscv_image_set_crash(int on) { g_image_crash = on != 0; }

int riscv_image_crash(void) { return g_image_crash; }

static int g_image_crash_bare = 1;
static int g_image_check_trap;
static const char *g_image_crash_map;

void riscv_image_set_crash_level(int table, int check_trap, const char *map) {
  g_image_crash_bare = table != 0;
  g_image_check_trap = check_trap != 0;
  g_image_crash_map = map;
}

int riscv_image_crash_table(void) { return g_image_crash_bare; }

int riscv_image_check_trap(void) { return g_image_check_trap; }

const char *riscv_image_crash_map(void) { return g_image_crash_map; }

static const char *g_image_stack_map;

void riscv_image_set_stack_map(const char *path) { g_image_stack_map = path; }

const char *riscv_image_stack_map(void) { return g_image_stack_map; }

typedef struct {
  const char *name;
  uint32_t flags;
  uint64_t vaddr;
  uint64_t lma;
  size_t file_offset;
  size_t size;
  size_t align;
  int stored;
  size_t section_index;
} RvPiece;

typedef struct {
  RiscvElfSegment segment;
  uint64_t paddr;
} RvSegment;

typedef struct {
  const RvProgram *p;
  const BinaryEmitter *emitter;
  const FlatImage *image;
  int xlen;
  RvPiece pieces[RV_IMAGE_MAX_PIECES];
  size_t piece_count;
  RvSegment segments[RV_IMAGE_MAX_PIECES + 1];
  size_t segment_count;
  RiscvElfSection sections[RV_IMAGE_MAX_SECTIONS];
  size_t section_count;
  size_t piece_section[RV_IMAGE_MAX_PIECES];
  RiscvElfBuffer out;
  RiscvElfBuffer shstrtab;
  RiscvElfBuffer symtab;
  RiscvElfBuffer strtab;
  size_t image_offset;
  size_t attributes_section;
  size_t locals;
} RvElf;

static int rv_image_fail(char *error, size_t size, const char *fmt, ...) {
  va_list args;
  if (error && size) {
    va_start(args, fmt);
    vsnprintf(error, size, fmt, args);
    va_end(args);
  }
  return 0;
}

static uint32_t rv_image_section_flags(BinarySectionKind kind) {
  switch (kind) {
  case BINARY_SECTION_TEXT:
    return RISCV_ELF_SHF_ALLOC | RISCV_ELF_SHF_EXECINSTR;
  case BINARY_SECTION_RDATA:
    return RISCV_ELF_SHF_ALLOC;
  default:
    return RISCV_ELF_SHF_ALLOC | RISCV_ELF_SHF_WRITE;
  }
}

static RvPiece *rv_image_piece(RvElf *w, const char *name, uint32_t flags,
                               size_t file_offset, size_t size) {
  RvPiece *piece;
  if (w->piece_count == RV_IMAGE_MAX_PIECES) {
    return NULL;
  }
  piece = &w->pieces[w->piece_count++];
  memset(piece, 0, sizeof(*piece));
  piece->name = name;
  piece->flags = flags;
  piece->file_offset = file_offset;
  piece->size = size;
  piece->vaddr = w->image->load_base + file_offset;
  piece->lma = piece->vaddr;
  piece->align = 4;
  piece->stored = 1;
  piece->section_index = (size_t)-1;
  return piece;
}

static int rv_image_place_piece(RvElf *w, const FlatPlacement *placed) {
  const BinarySection *section =
      binary_emitter_get_section_const(w->emitter, placed->section_index);
  RvPiece *piece = rv_image_piece(w, section->name,
                                  rv_image_section_flags(section->kind),
                                  placed->file_offset, section->size);
  if (!piece) {
    return 0;
  }
  piece->vaddr = placed->address;
  piece->lma = placed->stored ? w->image->load_base + placed->file_offset
                              : placed->address;
  piece->stored = placed->stored;
  piece->align = section->alignment ? section->alignment : 1;
  piece->section_index = placed->section_index;
  return 1;
}

static int rv_image_pieces(RvElf *w) {
  const FlatImage *image = w->image;
  size_t first = image->size;
  size_t end = 0;
  size_t k;
  for (k = 0; k < image->count; k++) {
    const BinarySection *section = binary_emitter_get_section_const(
        w->emitter, image->places[k].section_index);
    if (image->places[k].stored) {
      size_t stop = image->places[k].file_offset + section->size;
      first = image->places[k].file_offset < first
                  ? image->places[k].file_offset
                  : first;
      end = stop > end ? stop : end;
    }
  }
  if (first > 0 && first != image->size &&
      !rv_image_piece(w, ".mettle.header", RISCV_ELF_SHF_ALLOC, 0, first)) {
    return 0;
  }
  for (k = 0; k < image->count; k++) {
    if (!rv_image_place_piece(w, &image->places[k])) {
      return 0;
    }
  }
  return end >= image->size ||
         rv_image_piece(w, ".mettle.pad", RISCV_ELF_SHF_ALLOC, end,
                        image->size - end) != NULL;
}

static uint32_t rv_image_segment_flags(const RvPiece *piece) {
  return RISCV_ELF_PF_R |
         ((piece->flags & RISCV_ELF_SHF_EXECINSTR) ? RISCV_ELF_PF_X : 0) |
         ((piece->flags & RISCV_ELF_SHF_WRITE) ? RISCV_ELF_PF_W : 0);
}

static int rv_image_joins(const RvSegment *s, const RvPiece *piece,
                          size_t image_offset) {
  uint64_t file_end = s->segment.offset + s->segment.filesz;
  uint64_t at = image_offset + piece->file_offset;
  uint64_t vend = s->segment.vaddr + s->segment.memsz;
  if (s->segment.flags != rv_image_segment_flags(piece)) {
    return 0;
  }
  if (!piece->stored) {
    return s->segment.filesz == 0 && piece->vaddr >= vend;
  }
  return s->segment.filesz == s->segment.memsz && at >= file_end &&
         piece->vaddr >= vend && at - file_end == piece->vaddr - vend &&
         piece->vaddr - piece->lma == s->segment.vaddr - s->paddr;
}

static uint64_t rv_image_align(uint64_t offset, uint64_t vaddr) {
  uint64_t align = RV_IMAGE_PAGE;
  while (align > 1 && (offset - vaddr) % align != 0) {
    align >>= 1;
  }
  return align;
}

static void rv_image_segments(RvElf *w) {
  size_t k;
  for (k = 0; k < w->piece_count; k++) {
    const RvPiece *piece = &w->pieces[k];
    RvSegment *s = w->segment_count ? &w->segments[w->segment_count - 1]
                                    : NULL;
    uint64_t at = w->image_offset +
                  (piece->stored ? piece->file_offset : w->image->size);
    if (s && rv_image_joins(s, piece, w->image_offset)) {
      uint64_t grow = piece->vaddr + piece->size - s->segment.vaddr;
      s->segment.memsz = grow;
      s->segment.filesz = piece->stored ? grow : 0;
      continue;
    }
    s = &w->segments[w->segment_count++];
    memset(s, 0, sizeof(*s));
    s->segment.type = RISCV_ELF_PT_LOAD;
    s->segment.flags = rv_image_segment_flags(piece);
    s->segment.offset = at;
    s->segment.vaddr = piece->vaddr;
    s->paddr = piece->lma;
    s->segment.filesz = piece->stored ? piece->size : 0;
    s->segment.memsz = piece->size;
  }
  for (k = 0; k < w->segment_count; k++) {
    RvSegment *s = &w->segments[k];
    s->segment.align = rv_image_align(s->segment.offset, s->segment.vaddr);
  }
}

static RiscvElfSection *rv_image_section(RvElf *w, const char *name,
                                         uint32_t type) {
  RiscvElfSection *section;
  uint32_t offset = 0;
  if (w->section_count == RV_IMAGE_MAX_SECTIONS ||
      !riscv_elf_buffer_string(&w->shstrtab, name, &offset)) {
    return NULL;
  }
  section = &w->sections[w->section_count++];
  memset(section, 0, sizeof(*section));
  section->name = offset;
  section->type = type;
  section->addralign = 1;
  return section;
}

static int rv_image_content(RvElf *w, const char *name, uint32_t type,
                            const RiscvElfBuffer *bytes, size_t align) {
  RiscvElfSection *section = rv_image_section(w, name, type);
  if (!section || !riscv_elf_buffer_align(&w->out, align)) {
    return 0;
  }
  section->offset = w->out.size;
  section->size = bytes->size;
  section->addralign = align;
  return riscv_elf_buffer_put(&w->out, bytes->data, bytes->size);
}

static int rv_image_piece_sections(RvElf *w) {
  size_t k;
  for (k = 0; k < w->piece_count; k++) {
    const RvPiece *piece = &w->pieces[k];
    RiscvElfSection *section = rv_image_section(
        w, piece->name,
        piece->stored ? RISCV_ELF_SHT_PROGBITS : RISCV_ELF_SHT_NOBITS);
    if (!section) {
      return 0;
    }
    w->piece_section[k] = w->section_count - 1;
    section->flags = piece->flags;
    section->addr = piece->vaddr;
    section->offset = w->image_offset +
                      (piece->stored ? piece->file_offset : w->image->size);
    section->size = piece->size;
    section->addralign = piece->align;
  }
  return 1;
}

static int rv_image_put_bound(RvElf *w, const char *name, uint64_t value,
                              uint64_t size, unsigned info, uint16_t shndx) {
  unsigned char bytes[24];
  RiscvElfSymbol symbol;
  memset(&symbol, 0, sizeof(symbol));
  if (!riscv_elf_buffer_string(&w->strtab, name, &symbol.name)) {
    return 0;
  }
  symbol.value = value;
  symbol.size = size;
  symbol.info = (unsigned char)info;
  symbol.shndx = shndx;
  riscv_elf_encode_symbol(bytes, w->xlen, &symbol);
  return riscv_elf_buffer_put(&w->symtab, bytes,
                              riscv_elf_symbol_size(w->xlen));
}

static int rv_image_put_symbol(RvElf *w, const char *name, uint64_t value,
                               uint64_t size, unsigned type, uint16_t shndx) {
  return rv_image_put_bound(w, name, value, size,
                            (RISCV_ELF_STB_GLOBAL << 4) | type, shndx);
}

static uint16_t rv_image_shndx(const RvElf *w, size_t section_index) {
  size_t k;
  for (k = 0; k < w->piece_count; k++) {
    if (w->pieces[k].section_index == section_index) {
      return (uint16_t)w->piece_section[k];
    }
  }
  return RISCV_ELF_SHN_ABS;
}

static int rv_image_symbol_table(RvElf *w, const RvImageSymbol *symbols,
                                 size_t count) {
  size_t k;
  int ok = riscv_elf_buffer_zeros(&w->symtab, riscv_elf_symbol_size(w->xlen)) &&
           riscv_elf_buffer_zeros(&w->strtab, 1);
  for (k = 0; ok && k < count; k++) {
    const char *dot = strrchr(symbols[k].name, '.');
    if (symbols[k].function && dot && symbols[k].link &&
        strcmp(dot + 1, symbols[k].link) == 0) {
      ok = rv_image_put_bound(w, symbols[k].link, symbols[k].address,
                              symbols[k].size, RISCV_ELF_STT_FUNC,
                              rv_image_shndx(w, symbols[k].section));
      w->locals++;
    }
  }
  for (k = 0; ok && k < count; k++) {
    ok = rv_image_put_symbol(
        w, symbols[k].name, symbols[k].address, symbols[k].size,
        symbols[k].function ? RISCV_ELF_STT_FUNC : RISCV_ELF_STT_OBJECT,
        rv_image_shndx(w, symbols[k].section));
  }
  for (k = 0; ok && k < FLAT_SYMBOL_COUNT; k++) {
    ok = rv_image_put_symbol(w, flat_layout_symbol_name((FlatLayoutSymbol)k),
                             w->image->symbols[k], 0, RISCV_ELF_STT_NOTYPE,
                             RISCV_ELF_SHN_ABS);
  }
  return ok;
}

static int rv_image_tables(RvElf *w) {
  RiscvElfSection *symtab;
  RiscvElfSection *strtab;
  uint32_t shstrtab_name = 0;
  if (!rv_image_content(w, ".symtab", RISCV_ELF_SHT_SYMTAB, &w->symtab,
                        (size_t)w->xlen / 8)) {
    return 0;
  }
  symtab = &w->sections[w->section_count - 1];
  symtab->entsize = riscv_elf_symbol_size(w->xlen);
  symtab->link = (uint32_t)w->section_count;
  symtab->info = (uint32_t)(1 + w->locals);
  if (!rv_image_content(w, ".strtab", RISCV_ELF_SHT_STRTAB, &w->strtab, 1) ||
      !riscv_elf_buffer_string(&w->shstrtab, ".shstrtab", &shstrtab_name)) {
    return 0;
  }
  strtab = &w->sections[w->section_count++];
  memset(strtab, 0, sizeof(*strtab));
  strtab->name = shstrtab_name;
  strtab->type = RISCV_ELF_SHT_STRTAB;
  strtab->addralign = 1;
  strtab->offset = w->out.size;
  strtab->size = w->shstrtab.size;
  return riscv_elf_buffer_put(&w->out, w->shstrtab.data, w->shstrtab.size);
}

static int rv_image_debug(RvElf *w, const RvDwarfOutput *d) {
  return rv_image_content(w, ".debug_abbrev", RISCV_ELF_SHT_PROGBITS,
                          &d->abbrev, 1) &&
         rv_image_content(w, ".debug_info", RISCV_ELF_SHT_PROGBITS, &d->info,
                          1) &&
         rv_image_content(w, ".debug_line", RISCV_ELF_SHT_PROGBITS, &d->line,
                          1) &&
         rv_image_content(w, ".debug_aranges", RISCV_ELF_SHT_PROGBITS,
                          &d->aranges, 1) &&
         rv_image_content(w, ".debug_ranges", RISCV_ELF_SHT_PROGBITS,
                          &d->ranges, 1) &&
         rv_image_content(w, ".debug_str", RISCV_ELF_SHT_PROGBITS, &d->str,
                          1) &&
         (d->loc.size == 0 ||
          rv_image_content(w, ".debug_loc", RISCV_ELF_SHT_PROGBITS, &d->loc,
                           1)) &&
         rv_image_content(w, ".debug_frame", RISCV_ELF_SHT_PROGBITS,
                          &d->frame, (size_t)w->xlen / 8);
}

static void rv_image_headers(RvElf *w, uint64_t shoff) {
  RiscvElfHeader header;
  size_t phsize = riscv_elf_segment_size(w->xlen);
  size_t at = riscv_elf_header_size(w->xlen);
  size_t paddr = w->xlen == 64 ? 24 : 12;
  size_t k;
  memset(&header, 0, sizeof(header));
  header.type = RISCV_ELF_ET_EXEC;
  header.machine = RISCV_ELF_MACHINE;
  header.entry = w->image->entry;
  header.phoff = at;
  header.shoff = shoff;
  header.flags = rv_image_flags(w->p);
  header.phnum = (uint16_t)(w->segment_count + 1);
  header.shnum = (uint16_t)w->section_count;
  header.shstrndx = (uint16_t)(w->section_count - 1);
  riscv_elf_encode_header(w->out.data, w->xlen, &header);
  for (k = 0; k < w->segment_count; k++) {
    unsigned char *slot = w->out.data + at + k * phsize;
    riscv_elf_encode_segment(slot, w->xlen, &w->segments[k].segment);
    riscv_elf_write(slot + paddr, w->segments[k].paddr, (size_t)w->xlen / 8);
  }
  {
    const RiscvElfSection *a = &w->sections[w->attributes_section];
    RiscvElfSegment segment;
    memset(&segment, 0, sizeof(segment));
    segment.type = RV_IMAGE_PT_ATTRIBUTES;
    segment.flags = RISCV_ELF_PF_R;
    segment.offset = a->offset;
    segment.filesz = a->size;
    segment.align = 1;
    riscv_elf_encode_segment(w->out.data + at + k * phsize, w->xlen, &segment);
  }
}

static int rv_image_section_headers(RvElf *w, uint64_t *shoff) {
  size_t size = riscv_elf_section_size(w->xlen);
  size_t k;
  if (!riscv_elf_buffer_align(&w->out, 8)) {
    return 0;
  }
  *shoff = w->out.size;
  for (k = 0; k < w->section_count; k++) {
    unsigned char bytes[64];
    riscv_elf_encode_section(bytes, w->xlen, &w->sections[k]);
    if (!riscv_elf_buffer_put(&w->out, bytes, size)) {
      return 0;
    }
  }
  return 1;
}

static int rv_image_lay_out(RvElf *w, const RvImageSymbol *symbols,
                            size_t count, const RvDwarfOutput *dwarf) {
  RiscvElfBuffer attributes;
  size_t head = riscv_elf_header_size(w->xlen) +
                (w->segment_count + 1) * riscv_elf_segment_size(w->xlen);
  int ok;
  riscv_elf_buffer_init(&attributes);
  ok = head <= w->image_offset &&
       riscv_elf_buffer_zeros(&w->out, w->image_offset) &&
       riscv_elf_buffer_put(&w->out, w->image->image, w->image->size) &&
       rv_image_section(w, NULL, RISCV_ELF_SHT_NULL) != NULL &&
       rv_image_piece_sections(w) && rv_image_attributes(w->p, &attributes) &&
       rv_image_content(w, ".riscv.attributes", RV_IMAGE_SHT_ATTRIBUTES,
                        &attributes, 1);
  w->attributes_section = w->section_count - 1;
  riscv_elf_buffer_free(&attributes);
  ok = ok && (!dwarf || rv_image_debug(w, dwarf)) &&
       rv_image_symbol_table(w, symbols, count) && rv_image_tables(w);
  return ok;
}

static int rv_image_write(RvElf *w, const RvImageSymbol *symbols,
                          size_t count, const RvDwarfOutput *dwarf,
                          char *error, size_t error_size) {
  size_t head;
  uint64_t shoff = 0;
  if (!rv_image_pieces(w)) {
    return rv_image_fail(error, error_size,
                         "the image has more sections than an ELF file "
                         "written beside it can describe");
  }
  head = riscv_elf_header_size(w->xlen) +
         (w->piece_count + 2) * riscv_elf_segment_size(w->xlen);
  w->image_offset = (head + RV_IMAGE_PAGE - 1) / RV_IMAGE_PAGE * RV_IMAGE_PAGE;
  rv_image_segments(w);
  if (!rv_image_lay_out(w, symbols, count, dwarf) ||
      !rv_image_section_headers(w, &shoff)) {
    return rv_image_fail(error, error_size, "out of memory writing '%s'",
                         riscv_image_elf());
  }
  rv_image_headers(w, shoff);
  if (!riscv_elf_buffer_save(&w->out, riscv_image_elf(), 1)) {
    return rv_image_fail(error, error_size, "could not write '%s'",
                         riscv_image_elf());
  }
  return 1;
}

int rv_image_sink(void *context, const BinaryEmitter *emitter,
                  const FlatImage *image, char *error, size_t error_size) {
  const RvImageContext *c = (const RvImageContext *)context;
  RvElf *w = calloc(1, sizeof(*w));
  RvImageSymbol *symbols = NULL;
  RvDwarfOutput dwarf;
  size_t count = 0;
  int lines = riscv_image_lines();
  int ok;
  memset(&dwarf, 0, sizeof(dwarf));
  if (!w) {
    return rv_image_fail(error, error_size, "out of memory");
  }
  w->p = c->p;
  w->emitter = emitter;
  w->image = image;
  w->xlen = c->p->xlen;
  ok = rv_image_symbols(c->p, emitter, image, &symbols, &count) &&
       (!lines || rv_image_dwarf(c, image, symbols, count, &dwarf));
  ok = ok ? rv_image_write(w, symbols, count, lines ? &dwarf : NULL, error,
                           error_size)
          : rv_image_fail(error, error_size,
                          "out of memory building the ELF file '%s'",
                          riscv_image_elf());
  rv_dwarf_free(&dwarf);
  rv_image_symbols_free(symbols, count);
  riscv_elf_buffer_free(&w->out);
  riscv_elf_buffer_free(&w->shstrtab);
  riscv_elf_buffer_free(&w->symtab);
  riscv_elf_buffer_free(&w->strtab);
  free(w);
  return ok;
}
