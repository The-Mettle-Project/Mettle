#include "codegen/binary/riscv_dwarf.h"
#include "codegen/binary/riscv_dwarf_types.h"

#include <stdlib.h>
#include <string.h>

#define RV_DWARF_LANGUAGE 0x000cu

typedef struct {
  const char **names;
  size_t count;
  size_t capacity;
} RvDwarfFiles;

typedef struct {
  const RvDwarfInput *in;
  RvDwarfOutput *out;
  RvDwarfFiles files;
  RiscvElfBuffer program;
  size_t file_state;
  int64_t line_state;
  size_t address_size;
  uint64_t *type_at;
  int first;
  uint64_t info_at;
} RvDwarfUnit;

int rv_dwarf_uleb(RiscvElfBuffer *b, uint64_t value) {
  do {
    unsigned char byte = (unsigned char)(value & 0x7fu);
    value >>= 7;
    if (value) {
      byte |= 0x80u;
    }
    if (!riscv_elf_buffer_put(b, &byte, 1)) {
      return 0;
    }
  } while (value);
  return 1;
}

int rv_dwarf_sleb(RiscvElfBuffer *b, int64_t value) {
  int more = 1;
  while (more) {
    unsigned char byte = (unsigned char)(value & 0x7f);
    int sign = byte & 0x40;
    value >>= 7;
    if ((value == 0 && !sign) || (value == -1 && sign)) {
      more = 0;
    } else {
      byte |= 0x80u;
    }
    if (!riscv_elf_buffer_put(b, &byte, 1)) {
      return 0;
    }
  }
  return 1;
}

int rv_dwarf_word(RiscvElfBuffer *b, uint64_t value, size_t size) {
  unsigned char bytes[8];
  riscv_elf_write(bytes, value, size);
  return riscv_elf_buffer_put(b, bytes, size);
}

static int rv_dwarf_byte(RiscvElfBuffer *b, unsigned value) {
  unsigned char byte = (unsigned char)value;
  return riscv_elf_buffer_put(b, &byte, 1);
}

static int rv_dwarf_strp(RvDwarfUnit *u, const char *text) {
  uint64_t at = u->out->str.size;
  const char *value = text ? text : "";
  return riscv_elf_buffer_put(&u->out->str, value, strlen(value) + 1) &&
         rv_dwarf_word(&u->out->info, at, 4);
}

static size_t rv_dwarf_file(RvDwarfFiles *files, const char *name) {
  const char *wanted = name ? name : "";
  size_t i;
  for (i = 0; i < files->count; i++) {
    if (strcmp(files->names[i], wanted) == 0) {
      return i + 1;
    }
  }
  if (files->count == files->capacity) {
    size_t capacity = files->capacity ? files->capacity * 2 : 8;
    const char **grown = realloc(files->names, capacity * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    files->names = grown;
    files->capacity = capacity;
  }
  files->names[files->count++] = wanted;
  return files->count;
}

static int rv_dwarf_set_address(RvDwarfUnit *u, uint64_t address) {
  return rv_dwarf_byte(&u->program, 0) &&
         rv_dwarf_uleb(&u->program, 1 + u->address_size) &&
         rv_dwarf_byte(&u->program, 2) &&
         rv_dwarf_word(&u->program, address, u->address_size);
}

static int rv_dwarf_row(RvDwarfUnit *u, uint64_t address, const char *file,
                        size_t line, size_t column) {
  size_t index = rv_dwarf_file(&u->files, file);
  if (index == 0 || !rv_dwarf_set_address(u, address)) {
    return 0;
  }
  if (index != u->file_state) {
    if (!rv_dwarf_byte(&u->program, 4) || !rv_dwarf_uleb(&u->program, index)) {
      return 0;
    }
    u->file_state = index;
  }
  if ((int64_t)line != u->line_state) {
    if (!rv_dwarf_byte(&u->program, 3) ||
        !rv_dwarf_sleb(&u->program, (int64_t)line - u->line_state)) {
      return 0;
    }
    u->line_state = (int64_t)line;
  }
  return rv_dwarf_byte(&u->program, 5) && rv_dwarf_uleb(&u->program, column) &&
         rv_dwarf_byte(&u->program, 1);
}

static size_t rv_dwarf_first_row(const RvDwarfInput *in, uint64_t address) {
  size_t low = 0;
  size_t high = in->row_count;
  while (low < high) {
    size_t mid = low + (high - low) / 2;
    if (in->rows[mid].address < address) {
      low = mid + 1;
    } else {
      high = mid;
    }
  }
  return low;
}

static int rv_dwarf_sequence(RvDwarfUnit *u, const RvDwarfFunction *f) {
  size_t k = rv_dwarf_first_row(u->in, f->start);
  int ok = 1;
  u->file_state = 1;
  u->line_state = 1;
  if (k >= u->in->row_count || u->in->rows[k].address != f->start) {
    ok = rv_dwarf_row(u, f->start, f->file, f->line, 0);
  }
  for (; ok && k < u->in->row_count && u->in->rows[k].address < f->end; k++) {
    const RvDwarfRow *r = &u->in->rows[k];
    ok = rv_dwarf_row(u, r->address, r->file, r->line, r->column);
  }
  return ok && rv_dwarf_set_address(u, f->end) &&
         rv_dwarf_byte(&u->program, 0) && rv_dwarf_uleb(&u->program, 1) &&
         rv_dwarf_byte(&u->program, 1);
}

static int rv_dwarf_line_header(RvDwarfUnit *u, RiscvElfBuffer *header) {
  static const unsigned char lengths[12] = {0, 1, 1, 1, 1, 0,
                                            0, 0, 1, 0, 0, 1};
  size_t i;
  int ok = rv_dwarf_byte(header, 1) && rv_dwarf_byte(header, 1) &&
           rv_dwarf_byte(header, 1) &&
           rv_dwarf_byte(header, (unsigned char)-5) &&
           rv_dwarf_byte(header, 14) && rv_dwarf_byte(header, 13) &&
           riscv_elf_buffer_put(header, lengths, sizeof(lengths)) &&
           rv_dwarf_byte(header, 0);
  for (i = 0; ok && i < u->files.count; i++) {
    ok = riscv_elf_buffer_put(header, u->files.names[i],
                              strlen(u->files.names[i]) + 1) &&
         rv_dwarf_uleb(header, 0) && rv_dwarf_uleb(header, 0) &&
         rv_dwarf_uleb(header, 0);
  }
  return ok && rv_dwarf_byte(header, 0);
}

static int rv_dwarf_line_unit(RvDwarfUnit *u) {
  RiscvElfBuffer header;
  RiscvElfBuffer *line = &u->out->line;
  int ok;
  riscv_elf_buffer_init(&header);
  ok = rv_dwarf_line_header(u, &header) &&
       rv_dwarf_word(line, 2u + 4u + header.size + u->program.size, 4) &&
       rv_dwarf_word(line, 4, 2) && rv_dwarf_word(line, header.size, 4) &&
       riscv_elf_buffer_put(line, header.data, header.size) &&
       riscv_elf_buffer_put(line, u->program.data, u->program.size);
  riscv_elf_buffer_free(&header);
  return ok;
}

static int rv_dwarf_same_file(const char *a, const char *b) {
  return strcmp(a ? a : "", b ? b : "") == 0;
}

static unsigned rv_dwarf_subprogram_abbrev(const RvDwarfFunction *f) {
  if (f->variables || f->inline_count) {
    return f->result ? RV_DWARF_ABBREV_SCOPE_TYPED : RV_DWARF_ABBREV_SCOPE;
  }
  return f->result ? RV_DWARF_ABBREV_LEAF_TYPED : RV_DWARF_ABBREV_LEAF;
}

static int rv_dwarf_abstracts(RvDwarfUnit *u, const RvDwarfFunction *f,
                              uint64_t *at) {
  RiscvElfBuffer *info = &u->out->info;
  size_t k;
  size_t j;
  int ok = 1;
  for (k = 0; ok && k < f->inline_count; k++) {
    for (j = 0; j < k; j++) {
      if (strcmp(f->inlines[j].callee, f->inlines[k].callee) == 0) {
        break;
      }
    }
    if (j < k) {
      at[k] = at[j];
      continue;
    }
    at[k] = info->size - u->info_at;
    ok = rv_dwarf_uleb(info, RV_DWARF_ABBREV_ABSTRACT) &&
         rv_dwarf_strp(u, f->inlines[k].callee) && rv_dwarf_byte(info, 1);
  }
  return ok;
}

static int rv_dwarf_inline(RvDwarfUnit *u, const RvDwarfFunction *f,
                           size_t k, const uint64_t *at, int depth) {
  RiscvElfBuffer *info = &u->out->info;
  const RvDwarfInline *in = &f->inlines[k];
  size_t file = rv_dwarf_file(&u->files,
                              in->call_file ? in->call_file : f->file);
  size_t r;
  size_t j;
  int ok = file != 0 && depth < 64 &&
           rv_dwarf_uleb(info, RV_DWARF_ABBREV_INLINED) &&
           rv_dwarf_word(info, at[k], 4) &&
           rv_dwarf_word(info, u->out->ranges.size, 4) &&
           rv_dwarf_uleb(info, file) && rv_dwarf_uleb(info, in->call_line);
  for (r = 0; ok && r < in->range_count; r++) {
    ok = rv_dwarf_word(&u->out->ranges, in->ranges[r * 2], u->address_size) &&
         rv_dwarf_word(&u->out->ranges, in->ranges[r * 2 + 1],
                       u->address_size);
  }
  ok = ok && rv_dwarf_word(&u->out->ranges, 0, u->address_size) &&
       rv_dwarf_word(&u->out->ranges, 0, u->address_size);
  if (ok && in->variables) {
    RvDwarfPlace place;
    place.loc = &u->out->loc;
    place.start = f->start;
    place.address_size = u->address_size;
    ok = rv_dwarf_types_locals(info, &u->out->str, u->in->types, u->type_at,
                               in->first_variable, in->variables, &place);
  }
  for (j = 0; ok && j < f->inline_count; j++) {
    if (f->inlines[j].parent == k) {
      ok = rv_dwarf_inline(u, f, j, at, depth + 1);
    }
  }
  return ok && rv_dwarf_byte(info, 0);
}

static int rv_dwarf_inlines(RvDwarfUnit *u, const RvDwarfFunction *f,
                            const uint64_t *at) {
  size_t k;
  int ok = 1;
  for (k = 0; ok && k < f->inline_count; k++) {
    if (f->inlines[k].parent == (size_t)-1) {
      ok = rv_dwarf_inline(u, f, k, at, 0);
    }
  }
  return ok;
}

static int rv_dwarf_subprogram(RvDwarfUnit *u, const RvDwarfFunction *f,
                               const uint64_t *at) {
  RiscvElfBuffer *info = &u->out->info;
  size_t file = rv_dwarf_file(&u->files, f->file);
  const RvDwarfTypes *t = u->in->types;
  int ok = file != 0 && rv_dwarf_uleb(info, rv_dwarf_subprogram_abbrev(f)) &&
           rv_dwarf_strp(u, f->name) && rv_dwarf_uleb(info, file) &&
           rv_dwarf_uleb(info, f->line) &&
           rv_dwarf_word(info, f->start, u->address_size) &&
           rv_dwarf_word(info, f->end, u->address_size) &&
           rv_dwarf_uleb(info, 1) && rv_dwarf_byte(info, 0x9c) &&
           (!f->result || rv_dwarf_types_ref(info, t, u->type_at, f->result));
  if (ok && f->variables) {
    RvDwarfPlace place;
    place.loc = &u->out->loc;
    place.start = f->start;
    place.address_size = u->address_size;
    ok = rv_dwarf_types_locals(info, &u->out->str, t, u->type_at,
                               f->first_variable, f->variables, &place);
  }
  if (ok && (f->variables || f->inline_count)) {
    ok = rv_dwarf_inlines(u, f, at) && rv_dwarf_byte(info, 0);
  }
  return ok;
}

static int rv_dwarf_ranges(RvDwarfUnit *u, const char *file) {
  size_t i;
  for (i = 0; i < u->in->function_count; i++) {
    const RvDwarfFunction *f = &u->in->functions[i];
    if (rv_dwarf_same_file(f->file, file) &&
        !(rv_dwarf_word(&u->out->ranges, f->start, u->address_size) &&
          rv_dwarf_word(&u->out->ranges, f->end, u->address_size))) {
      return 0;
    }
  }
  return rv_dwarf_word(&u->out->ranges, 0, u->address_size) &&
         rv_dwarf_word(&u->out->ranges, 0, u->address_size);
}

static int rv_dwarf_aranges(RvDwarfUnit *u, const char *file,
                            uint64_t info_at) {
  RiscvElfBuffer *a = &u->out->aranges;
  size_t start = a->size;
  size_t i;
  int ok = rv_dwarf_word(a, 0, 4) && rv_dwarf_word(a, 2, 2) &&
           rv_dwarf_word(a, info_at, 4) &&
           rv_dwarf_byte(a, (unsigned)u->address_size) && rv_dwarf_byte(a, 0);
  while (ok && (a->size - start) % (2 * u->address_size) != 0) {
    ok = rv_dwarf_byte(a, 0);
  }
  for (i = 0; ok && i < u->in->function_count; i++) {
    const RvDwarfFunction *f = &u->in->functions[i];
    if (rv_dwarf_same_file(f->file, file)) {
      ok = rv_dwarf_word(a, f->start, u->address_size) &&
           rv_dwarf_word(a, f->end - f->start, u->address_size);
    }
  }
  ok = ok && rv_dwarf_word(a, 0, u->address_size) &&
       rv_dwarf_word(a, 0, u->address_size);
  if (ok) {
    riscv_elf_write(a->data + start, a->size - start - 4, 4);
  }
  return ok;
}

static int rv_dwarf_unit_head(RvDwarfUnit *u, const char *file,
                              uint64_t line_at, uint64_t ranges_at) {
  RiscvElfBuffer *info = &u->out->info;
  return rv_dwarf_word(info, 0, 4) && rv_dwarf_word(info, 4, 2) &&
         rv_dwarf_word(info, 0, 4) &&
         rv_dwarf_byte(info, (unsigned)u->address_size) &&
         rv_dwarf_uleb(info, 1) && rv_dwarf_strp(u, u->in->producer) &&
         rv_dwarf_word(info, RV_DWARF_LANGUAGE, 2) &&
         rv_dwarf_strp(u, file) && rv_dwarf_strp(u, u->in->directory) &&
         rv_dwarf_word(info, 0, u->address_size) &&
         rv_dwarf_word(info, ranges_at, 4) && rv_dwarf_word(info, line_at, 4);
}

static int rv_dwarf_unit(RvDwarfUnit *u, const char *file) {
  RiscvElfBuffer *info = &u->out->info;
  uint64_t info_at = info->size;
  uint64_t line_at = u->out->line.size;
  uint64_t ranges_at = u->out->ranges.size;
  size_t i;
  int ok;
  u->info_at = info_at;
  ok = rv_dwarf_file(&u->files, file) != 0 &&
       rv_dwarf_unit_head(u, file, line_at, ranges_at) &&
       rv_dwarf_ranges(u, file) &&
       rv_dwarf_types_emit(info, &u->out->str, u->in->types, info_at,
                           u->type_at) &&
       (!u->first ||
        rv_dwarf_types_globals(info, &u->out->str, u->in->types, u->type_at,
                               u->address_size));
  for (i = 0; ok && i < u->in->function_count; i++) {
    const RvDwarfFunction *f = &u->in->functions[i];
    if (rv_dwarf_same_file(f->file, file)) {
      uint64_t *at = calloc(f->inline_count + 1, sizeof(*at));
      ok = at && rv_dwarf_sequence(u, f) && rv_dwarf_abstracts(u, f, at) &&
           rv_dwarf_subprogram(u, f, at);
      free(at);
    }
  }
  ok = ok && rv_dwarf_byte(info, 0) && rv_dwarf_line_unit(u) &&
       rv_dwarf_aranges(u, file, info_at);
  if (ok) {
    riscv_elf_write(info->data + info_at, info->size - info_at - 4, 4);
  }
  return ok;
}

static int rv_dwarf_abbrev(RiscvElfBuffer *abbrev) {
  static const unsigned char table[] = {
      0x01, 0x11, 0x01, 0x25, 0x0e, 0x13, 0x05, 0x03, 0x0e, 0x1b, 0x0e, 0x11,
      0x01, 0x55, 0x17, 0x10, 0x17, 0x00, 0x00, 0x02, 0x2e, 0x00, 0x03, 0x0e,
      0x3a, 0x0f, 0x3b, 0x0f, 0x11, 0x01, 0x12, 0x01, 0x40, 0x18, 0x3f, 0x19,
      0x00, 0x00, 0x03, 0x2e, 0x01, 0x03, 0x0e, 0x3a, 0x0f, 0x3b, 0x0f, 0x11,
      0x01, 0x12, 0x01, 0x40, 0x18, 0x3f, 0x19, 0x00, 0x00, 0x04, 0x2e, 0x01,
      0x03, 0x0e, 0x3a, 0x0f, 0x3b, 0x0f, 0x11, 0x01, 0x12, 0x01, 0x40, 0x18,
      0x3f, 0x19, 0x49, 0x13, 0x00, 0x00, 0x05, 0x2e, 0x00, 0x03, 0x0e, 0x3a,
      0x0f, 0x3b, 0x0f, 0x11, 0x01, 0x12, 0x01, 0x40, 0x18, 0x3f, 0x19, 0x49,
      0x13, 0x00, 0x00, 0x06, 0x05, 0x00, 0x03, 0x0e, 0x49, 0x13, 0x00, 0x00,
      0x07, 0x34, 0x00, 0x03, 0x0e, 0x49, 0x13, 0x00, 0x00, 0x08, 0x34, 0x00,
      0x03, 0x0e, 0x49, 0x13, 0x3f, 0x19, 0x02, 0x18, 0x00, 0x00, 0x09, 0x24,
      0x00, 0x03, 0x0e, 0x3e, 0x0b, 0x0b, 0x0f, 0x00, 0x00, 0x0a, 0x0f, 0x00,
      0x0b, 0x0b, 0x49, 0x13, 0x00, 0x00, 0x0b, 0x0f, 0x00, 0x0b, 0x0b, 0x00,
      0x00, 0x0c, 0x13, 0x01, 0x03, 0x0e, 0x0b, 0x0f, 0x00, 0x00, 0x0d, 0x0d,
      0x00, 0x03, 0x0e, 0x49, 0x13, 0x38, 0x0f, 0x00, 0x00, 0x0e, 0x01, 0x01,
      0x49, 0x13, 0x00, 0x00, 0x0f, 0x21, 0x00, 0x37, 0x0f, 0x00, 0x00, 0x10,
      0x04, 0x01, 0x03, 0x0e, 0x0b, 0x0f, 0x00, 0x00, 0x11, 0x28, 0x00, 0x03,
      0x0e, 0x1c, 0x0d, 0x00, 0x00, 0x12, 0x13, 0x00, 0x03, 0x0e, 0x0b, 0x0f,
      0x3c, 0x19, 0x00, 0x00, 0x13, 0x04, 0x00, 0x03, 0x0e, 0x0b, 0x0f, 0x00,
      0x00, 0x14, 0x05, 0x00, 0x03, 0x0e, 0x49, 0x13, 0x1c, 0x0d, 0x00, 0x00,
      0x15, 0x05, 0x00, 0x03, 0x0e, 0x49, 0x13, 0x02, 0x17, 0x00, 0x00, 0x16,
      0x34, 0x00, 0x03, 0x0e, 0x49, 0x13, 0x02, 0x17, 0x00, 0x00, 0x17,
      0x2e, 0x00, 0x03, 0x0e, 0x20, 0x0b, 0x00, 0x00, 0x18, 0x1d, 0x01,
      0x31, 0x13, 0x55, 0x17, 0x58, 0x0f, 0x59, 0x0f, 0x00, 0x00, 0x00};
  return riscv_elf_buffer_put(abbrev, table, sizeof(table));
}

static int rv_dwarf_seen_file(const RvDwarfInput *in, size_t upto) {
  size_t i;
  for (i = 0; i < upto; i++) {
    if (rv_dwarf_same_file(in->functions[i].file, in->functions[upto].file)) {
      return 1;
    }
  }
  return 0;
}

int rv_dwarf_build(const RvDwarfInput *in, RvDwarfOutput *out) {
  size_t i;
  int ok;
  memset(out, 0, sizeof(*out));
  ok = rv_dwarf_abbrev(&out->abbrev);
  for (i = 0; ok && i < in->function_count; i++) {
    RvDwarfUnit u;
    if (rv_dwarf_seen_file(in, i)) {
      continue;
    }
    memset(&u, 0, sizeof(u));
    u.in = in;
    u.out = out;
    u.address_size = (size_t)in->xlen / 8;
    u.first = i == 0;
    u.type_at = calloc(in->types ? in->types->type_count + 1 : 1,
                       sizeof(*u.type_at));
    ok = u.type_at && rv_dwarf_unit(&u, in->functions[i].file);
    free(u.type_at);
    free(u.files.names);
    riscv_elf_buffer_free(&u.program);
  }
  return ok && rv_dwarf_frames(in, &out->frame) && !out->abbrev.failed &&
         !out->info.failed && !out->line.failed && !out->aranges.failed &&
         !out->ranges.failed && !out->str.failed && !out->frame.failed &&
         !out->loc.failed;
}

void rv_dwarf_free(RvDwarfOutput *out) {
  riscv_elf_buffer_free(&out->abbrev);
  riscv_elf_buffer_free(&out->info);
  riscv_elf_buffer_free(&out->line);
  riscv_elf_buffer_free(&out->aranges);
  riscv_elf_buffer_free(&out->ranges);
  riscv_elf_buffer_free(&out->str);
  riscv_elf_buffer_free(&out->frame);
  riscv_elf_buffer_free(&out->loc);
}
