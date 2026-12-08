#include "codegen/binary/riscv_ir_internal.h"

#include <stdio.h>
#include <string.h>

typedef struct {
  RvProgram *p;
  const IRModuleSymbol *symbol;
  size_t section;
  size_t offset;
  char *error;
  size_t error_capacity;
} RvGlobalOut;

static int rv_data_fail(RvGlobalOut *g, const char *what) {
  if (g->error && g->error_capacity) {
    const char *why = binary_emitter_get_error(g->p->emitter);
    snprintf(g->error, g->error_capacity, "global '%s': %s%s%s",
             g->symbol->name, what, why ? ": " : "", why ? why : "");
  }
  return 0;
}

static const char *rv_target_name(RvProgram *p, const char *name) {
  const IRModuleSymbol *symbol = ir_program_lookup_symbol(p->prog, name);
  return symbol ? rv_link_name(symbol) : name;
}

static int rv_string_chars(RvProgram *p, const char *text, size_t length,
                           char *symbol, size_t capacity) {
  size_t offset = 0;
  snprintf(symbol, capacity, ".Lrv.str.%u", p->string_id++);
  return binary_emitter_append_bytes(p->emitter, p->rodata, text ? text : "",
                                     length + 1, &offset) &&
         binary_emitter_define_symbol(p->emitter, symbol, BINARY_SYMBOL_LOCAL,
                                      p->rodata, offset, length + 1);
}

static size_t rv_word(const RvProgram *p) { return (size_t)p->word; }

static void rv_encode_word(unsigned char *out, uint64_t value, size_t word) {
  size_t i;
  for (i = 0; i < word; i++) {
    out[i] = (unsigned char)(value >> (8 * i));
  }
}

static int rv_string_record(RvProgram *p, const char *chars, size_t length,
                            char *symbol, size_t capacity) {
  size_t offset = 0;
  size_t w = RV_SLOT;
  BinarySection *rodata;
  snprintf(symbol, capacity, ".Lrv.str.%u", p->string_id++);
  if (!binary_emitter_align_section(p->emitter, p->rodata, w, 0) ||
      !binary_emitter_append_zeros(p->emitter, p->rodata, 2 * w, &offset) ||
      !binary_emitter_define_symbol(p->emitter, symbol, BINARY_SYMBOL_LOCAL,
                                    p->rodata, offset, 2 * w) ||
      !binary_emitter_add_relocation(p->emitter, p->rodata, offset,
                                     p->addr_reloc, chars, 0)) {
    return 0;
  }
  rodata = binary_emitter_get_section(p->emitter, p->rodata);
  if (!rodata || !rodata->data || offset + 2 * w > rodata->size) {
    return 0;
  }
  rv_encode_word(rodata->data + offset + w, (uint64_t)length, w);
  return 1;
}

int rv_type_is_cstring(const MtlcType *type) {
  if (!type || type->kind != MTLC_TYPE_POINTER) {
    return 0;
  }
  if (type->name && strcmp(type->name, "cstring") == 0) {
    return 1;
  }
  return type->base_type && type->base_type->name &&
         (strcmp(type->base_type->name, "uint8") == 0 ||
          strcmp(type->base_type->name, "int8") == 0);
}

int rv_string_literal(RvFunc *f, const IROperand *op, int chars_only,
                      int rd) {
  char chars[48];
  char record[48];
  size_t length = op->name ? ir_operand_string_length(op) : 0;
  if (!rv_string_chars(f->p, op->name, length, chars, sizeof(chars))) {
    return rv_fail(f, "cannot place a string literal in .rodata");
  }
  if (chars_only) {
    return riscv_emit_symbol_address(f->e, rd, chars, 0);
  }
  if (!rv_string_record(f->p, chars, length, record, sizeof(record))) {
    return rv_fail(f, "cannot place a string literal's record in .rodata");
  }
  return riscv_emit_symbol_address(f->e, rd, record, 0);
}

static int rv_record_length(RvGlobalOut *g, const IRInitReloc *reloc,
                            size_t length) {
  BinarySection *section =
      binary_emitter_get_section(g->p->emitter, g->section);
  size_t at = g->offset + reloc->offset + RV_SLOT;
  if (!section || !section->data || at + RV_SLOT > section->size) {
    return 0;
  }
  rv_encode_word(section->data + at, (uint64_t)length, RV_SLOT);
  return 1;
}

static int rv_reloc_target(RvGlobalOut *g, const IRInitReloc *reloc,
                           char *symbol, size_t capacity) {
  size_t length = reloc->string ? reloc->string_length : 0;
  if (reloc->symbol) {
    snprintf(symbol, capacity, "%s", rv_target_name(g->p, reloc->symbol));
    return 1;
  }
  if (!rv_string_chars(g->p, reloc->string, length, symbol, capacity)) {
    return 0;
  }
  return !reloc->string_wants_record || rv_record_length(g, reloc, length);
}

static int rv_place(RvGlobalOut *g, size_t section, size_t alignment,
                    const void *bytes, size_t size) {
  g->section = section;
  if (!binary_emitter_align_section(g->p->emitter, section, alignment, 0)) {
    return 0;
  }
  if (bytes) {
    return binary_emitter_append_bytes(g->p->emitter, section, bytes, size,
                                       &g->offset);
  }
  return binary_emitter_append_zeros(g->p->emitter, section, size,
                                     &g->offset);
}

static size_t rv_init_section(RvGlobalOut *g, int has_data) {
  if (!has_data) {
    return g->p->bss;
  }
  return g->symbol->is_immutable ? g->p->rodata : g->p->data;
}

static int rv_add_reloc_at(RvGlobalOut *g, size_t at, const char *target,
                           long long addend) {
  return binary_emitter_add_relocation(g->p->emitter, g->section,
                                       g->offset + at, g->p->addr_reloc,
                                       target, (int32_t)addend);
}

static int rv_add_reloc(RvGlobalOut *g, size_t at, const char *target) {
  return rv_add_reloc_at(g, at, target, 0);
}

static int rv_emit_aggregate(RvGlobalOut *g, size_t size, size_t alignment) {
  const IRModuleSymbol *s = g->symbol;
  size_t i;
  int has_data = s->init_bytes && s->init_bytes_size > 0 &&
                 (s->init_reloc_count > 0 || !ir_init_image_is_all_zero(s));
  if (!rv_place(g, rv_init_section(g, has_data), alignment,
                has_data ? s->init_bytes : NULL,
                has_data ? s->init_bytes_size : size)) {
    return 0;
  }
  if (has_data && s->init_bytes_size < size &&
      !binary_emitter_append_zeros(g->p->emitter, g->section,
                                   size - s->init_bytes_size, NULL)) {
    return 0;
  }
  for (i = 0; i < s->init_reloc_count; i++) {
    char target[160];
    if (!rv_reloc_target(g, &s->init_relocs[i], target, sizeof(target)) ||
        !rv_add_reloc_at(g, s->init_relocs[i].offset, target,
                         s->init_relocs[i].addend)) {
      return 0;
    }
  }
  return 1;
}

static int rv_emit_string_global(RvGlobalOut *g) {
  const IRModuleSymbol *s = g->symbol;
  char chars[48];
  unsigned char record[2 * RV_SLOT];
  size_t w = RV_SLOT;
  int has = s->has_initializer && s->init_string;
  memset(record, 0, sizeof(record));
  rv_encode_word(record + w, (uint64_t)s->init_string_length, w);
  if (!has) {
    return rv_place(g, g->p->bss, w, NULL, 2 * w);
  }
  return rv_string_chars(g->p, s->init_string, s->init_string_length, chars,
                         sizeof(chars)) &&
         rv_place(g, rv_init_section(g, 1), w, record, 2 * w) &&
         rv_add_reloc(g, 0, chars);
}

static int rv_emit_pointer_init(RvGlobalOut *g) {
  const IRModuleSymbol *s = g->symbol;
  char chars[48];
  const char *target = chars;
  unsigned char zero[8];
  memset(zero, 0, sizeof(zero));
  if (s->init_string) {
    if (!rv_string_chars(g->p, s->init_string, s->init_string_length, chars,
                         sizeof(chars))) {
      return 0;
    }
  } else {
    target = rv_target_name(g->p, s->init_symbol_ref);
  }
  return rv_place(g, rv_init_section(g, 1), rv_word(g->p), zero,
                  rv_word(g->p)) &&
         rv_add_reloc_at(g, 0, target,
                         s->init_string ? 0 : s->init_symbol_addend);
}

static int rv_emit_scalar(RvGlobalOut *g, size_t size, size_t alignment) {
  const IRModuleSymbol *s = g->symbol;
  unsigned char bytes[8];
  uint64_t bits = (uint64_t)s->init_bits;
  memset(bytes, 0, sizeof(bytes));
  if (s->init_is_float && s->type->kind == MTLC_TYPE_FLOAT32) {
    double value;
    float narrowed;
    uint32_t single;
    memcpy(&value, &s->init_bits, sizeof(value));
    narrowed = (float)value;
    memcpy(&single, &narrowed, sizeof(single));
    bits = single;
  }
  rv_encode_word(bytes, bits, size);
  if (!s->has_initializer || bits == 0) {
    return rv_place(g, g->p->bss, alignment, NULL, size);
  }
  return rv_place(g, rv_init_section(g, 1), alignment, bytes, size);
}

static int rv_emit_global(RvGlobalOut *g) {
  const IRModuleSymbol *s = g->symbol;
  const MtlcType *type = s->type;
  int word = g->p->word;
  size_t size;
  size_t alignment;
  if (s->has_unfoldable_initializer) {
    return rv_data_fail(g, "its initializer needs code at startup");
  }
  if (!type) {
    return rv_data_fail(g, "it has no type");
  }
  size = (size_t)rv_type_size(type, word);
  alignment = (size_t)rv_type_alignment(type, RV_SLOT);
  if (type->kind == MTLC_TYPE_STRING) {
    return rv_emit_string_global(g) || rv_data_fail(g, "cannot place it");
  }
  if (rv_type_is_aggregate(type)) {
    size_t padded = (size + RV_SLOT - 1) / RV_SLOT * RV_SLOT;
    return rv_emit_aggregate(g, padded ? padded : (size_t)RV_SLOT,
                             alignment < (size_t)word ? (size_t)word
                                                      : alignment) ||
           rv_data_fail(g, "cannot place it");
  }
  if ((s->has_initializer && s->init_string) ||
      (s->init_symbol_ref && s->init_symbol_ref[0])) {
    return rv_emit_pointer_init(g) || rv_data_fail(g, "cannot place it");
  }
  if (size == 0 || size > RV_SLOT) {
    return rv_data_fail(g, "its size is not a scalar size");
  }
  return rv_emit_scalar(g, size, alignment ? alignment : size) ||
         rv_data_fail(g, "cannot place it");
}

int rv_emit_globals(RvProgram *p, char *error, size_t error_capacity) {
  size_t i;
  for (i = 0; i < p->global_count; i++) {
    RvGlobalOut g;
    const IRModuleSymbol *s = p->globals[i].symbol;
    if (!p->globals[i].referenced || s->is_extern) {
      continue;
    }
    memset(&g, 0, sizeof(g));
    g.p = p;
    g.symbol = s;
    g.error = error;
    g.error_capacity = error_capacity;
    if (!rv_emit_global(&g)) {
      return 0;
    }
    if (!binary_emitter_define_symbol(p->emitter, rv_link_name(s),
                                      BINARY_SYMBOL_GLOBAL, g.section, g.offset,
                                      (size_t)rv_type_size(s->type, p->word))) {
      return rv_data_fail(&g, "cannot define its symbol");
    }
    p->globals[i].placed = 1;
    p->globals[i].section = g.section;
    p->globals[i].offset = g.offset;
  }
  return 1;
}
