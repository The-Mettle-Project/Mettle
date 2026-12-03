#include "codegen/binary/riscv_dwarf_types.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  RiscvElfBuffer *info;
  RiscvElfBuffer *str;
  const RvDwarfTypes *t;
  uint64_t unit;
  uint64_t *at;
  size_t *fix_at;
  int *fix_type;
  size_t fixes;
} RvDwarfTypeOut;

static int rv_dt_byte(RiscvElfBuffer *b, unsigned value) {
  unsigned char byte = (unsigned char)value;
  return riscv_elf_buffer_put(b, &byte, 1);
}

int rv_dwarf_types_strp(RiscvElfBuffer *info, RiscvElfBuffer *str,
                        const char *text) {
  uint64_t at = str->size;
  const char *value = text ? text : "";
  return riscv_elf_buffer_put(str, value, strlen(value) + 1) &&
         rv_dwarf_word(info, at, 4);
}

static int rv_dt_ref(RvDwarfTypeOut *o, int type) {
  o->fix_at[o->fixes] = o->info->size;
  o->fix_type[o->fixes++] = type;
  return rv_dwarf_word(o->info, 0, 4);
}

static int rv_dt_members(RvDwarfTypeOut *o, const RvDwarfType *ty) {
  size_t k;
  int ok = 1;
  for (k = 0; ok && k < ty->members; k++) {
    const RvDwarfMember *m = &o->t->members[ty->first + k];
    if (ty->kind == RV_DWARF_ENUM) {
      ok = rv_dwarf_uleb(o->info, RV_DWARF_ABBREV_ENUMERATOR) &&
           rv_dwarf_types_strp(o->info, o->str, m->name) &&
           rv_dwarf_sleb(o->info, m->value);
    } else {
      ok = rv_dwarf_uleb(o->info, RV_DWARF_ABBREV_MEMBER) &&
           rv_dwarf_types_strp(o->info, o->str, m->name) &&
           rv_dt_ref(o, m->type) &&
           rv_dwarf_uleb(o->info, (uint64_t)m->value);
    }
  }
  return ok && rv_dt_byte(o->info, 0);
}

static int rv_dt_one(RvDwarfTypeOut *o, const RvDwarfType *ty) {
  RiscvElfBuffer *info = o->info;
  switch (ty->kind) {
  case RV_DWARF_BASE:
    return rv_dwarf_uleb(info, RV_DWARF_ABBREV_BASE) &&
           rv_dwarf_types_strp(info, o->str, ty->name) &&
           rv_dt_byte(info, ty->encoding) && rv_dwarf_uleb(info, ty->size);
  case RV_DWARF_POINTER:
    if (!ty->base) {
      return rv_dwarf_uleb(info, RV_DWARF_ABBREV_VOID_POINTER) &&
             rv_dt_byte(info, (unsigned)ty->size);
    }
    return rv_dwarf_uleb(info, RV_DWARF_ABBREV_POINTER) &&
           rv_dt_byte(info, (unsigned)ty->size) && rv_dt_ref(o, ty->base);
  case RV_DWARF_ARRAY:
    return rv_dwarf_uleb(info, RV_DWARF_ABBREV_ARRAY) &&
           rv_dt_ref(o, ty->base) &&
           rv_dwarf_uleb(info, RV_DWARF_ABBREV_SUBRANGE) &&
           rv_dwarf_uleb(info, ty->count) && rv_dt_byte(info, 0);
  case RV_DWARF_STRUCT:
  case RV_DWARF_ENUM:
    if (ty->members == 0) {
      return rv_dwarf_uleb(info, ty->kind == RV_DWARF_ENUM
                                     ? RV_DWARF_ABBREV_EMPTY_ENUM
                                     : RV_DWARF_ABBREV_OPAQUE) &&
             rv_dwarf_types_strp(info, o->str, ty->name) &&
             rv_dwarf_uleb(info, ty->size);
    }
    return rv_dwarf_uleb(info, ty->kind == RV_DWARF_ENUM
                                   ? RV_DWARF_ABBREV_ENUM
                                   : RV_DWARF_ABBREV_STRUCT) &&
           rv_dwarf_types_strp(info, o->str, ty->name) &&
           rv_dwarf_uleb(info, ty->size) && rv_dt_members(o, ty);
  case RV_DWARF_OPAQUE:
  default:
    return rv_dwarf_uleb(info, RV_DWARF_ABBREV_OPAQUE) &&
           rv_dwarf_types_strp(info, o->str, ty->name) &&
           rv_dwarf_uleb(info, ty->size);
  }
}

static size_t rv_dt_refs(const RvDwarfTypes *t) {
  return t->type_count * 2 + t->member_count + 1;
}

int rv_dwarf_types_emit(RiscvElfBuffer *info, RiscvElfBuffer *str,
                        const RvDwarfTypes *t, uint64_t unit, uint64_t *at) {
  RvDwarfTypeOut o;
  size_t k;
  int ok = 1;
  if (!t || t->type_count == 0) {
    return 1;
  }
  memset(&o, 0, sizeof(o));
  o.info = info;
  o.str = str;
  o.t = t;
  o.unit = unit;
  o.at = at;
  o.fix_at = calloc(rv_dt_refs(t), sizeof(*o.fix_at));
  o.fix_type = calloc(rv_dt_refs(t), sizeof(*o.fix_type));
  ok = o.fix_at && o.fix_type;
  for (k = 0; ok && k < t->type_count; k++) {
    at[k] = info->size - unit;
    ok = rv_dt_one(&o, &t->types[k]);
  }
  for (k = 0; ok && !info->failed && k < o.fixes; k++) {
    int type = o.fix_type[k];
    riscv_elf_write(info->data + o.fix_at[k],
                    type > 0 && (size_t)type <= t->type_count
                        ? at[type - 1]
                        : 0,
                    4);
  }
  free(o.fix_at);
  free(o.fix_type);
  return ok;
}

int rv_dwarf_types_ref(RiscvElfBuffer *info, const RvDwarfTypes *t,
                       const uint64_t *at, int type) {
  if (!t || type <= 0 || (size_t)type > t->type_count) {
    return 0;
  }
  return rv_dwarf_word(info, at[type - 1], 4);
}

int rv_dwarf_types_globals(RiscvElfBuffer *info, RiscvElfBuffer *str,
                           const RvDwarfTypes *t, const uint64_t *at,
                           size_t address_size) {
  size_t k;
  int ok = 1;
  for (k = 0; ok && t && k < t->global_count; k++) {
    const RvDwarfGlobal *g = &t->globals[k];
    ok = rv_dwarf_uleb(info, RV_DWARF_ABBREV_GLOBAL) &&
         rv_dwarf_types_strp(info, str, g->name) &&
         rv_dwarf_types_ref(info, t, at, g->type) &&
         rv_dwarf_uleb(info, 1 + address_size) && rv_dt_byte(info, 0x03) &&
         rv_dwarf_word(info, g->address, address_size);
  }
  return ok;
}

static unsigned rv_dt_variable_abbrev(const RvDwarfVariable *v, int located) {
  if (v->constant) {
    return RV_DWARF_ABBREV_PARAMETER_CONSTANT;
  }
  if (located) {
    return v->parameter ? RV_DWARF_ABBREV_PARAMETER_LOCATED
                        : RV_DWARF_ABBREV_VARIABLE_LOCATED;
  }
  return v->parameter ? RV_DWARF_ABBREV_PARAMETER : RV_DWARF_ABBREV_VARIABLE;
}

static int rv_dt_ranges(RiscvElfBuffer *info, const RvDwarfVariable *v,
                        const RvDwarfPlace *place) {
  RiscvElfBuffer *loc = place->loc;
  size_t size = place->address_size;
  size_t k;
  int ok = rv_dwarf_word(info, loc->size, 4);
  for (k = 0; ok && k < v->range_count; k++) {
    const RvDwarfRange *r = &v->ranges[k];
    ok = rv_dwarf_word(loc, place->start + r->from, size) &&
         rv_dwarf_word(loc, place->start + r->to, size) &&
         rv_dwarf_word(loc, (uint64_t)r->size, 2) &&
         riscv_elf_buffer_put(loc, r->expr, (size_t)r->size);
  }
  return ok && rv_dwarf_word(loc, 0, size) && rv_dwarf_word(loc, 0, size);
}

static int rv_dt_location(RiscvElfBuffer *info, const RvDwarfVariable *v,
                          const RvDwarfPlace *place) {
  RiscvElfBuffer expr;
  RiscvElfBuffer *loc = place->loc;
  size_t size = place->address_size;
  int ok;
  if (v->range_count) {
    return rv_dt_ranges(info, v, place);
  }
  riscv_elf_buffer_init(&expr);
  ok = rv_dt_byte(&expr, 0x91) && rv_dwarf_sleb(&expr, v->slot) &&
       rv_dwarf_word(info, loc->size, 4) &&
       rv_dwarf_word(loc, place->start + v->from, size) &&
       rv_dwarf_word(loc, place->start + v->to, size) &&
       rv_dwarf_word(loc, expr.size, 2) &&
       riscv_elf_buffer_put(loc, expr.data, expr.size) &&
       rv_dwarf_word(loc, 0, size) && rv_dwarf_word(loc, 0, size);
  riscv_elf_buffer_free(&expr);
  return ok && !expr.failed;
}

int rv_dwarf_types_locals(RiscvElfBuffer *info, RiscvElfBuffer *str,
                          const RvDwarfTypes *t, const uint64_t *at,
                          size_t first, size_t count,
                          const RvDwarfPlace *place) {
  size_t k;
  int ok = 1;
  for (k = 0; ok && k < count; k++) {
    const RvDwarfVariable *v = &t->variables[first + k];
    int located = place && place->loc && v->located &&
                  (v->from < v->to || v->range_count);
    ok = rv_dwarf_uleb(info, rv_dt_variable_abbrev(v, located)) &&
         rv_dwarf_types_strp(info, str, v->name) &&
         rv_dwarf_types_ref(info, t, at, v->type) &&
         (!v->constant || rv_dwarf_sleb(info, v->value)) &&
         (!located || rv_dt_location(info, v, place));
  }
  return ok;
}

void rv_dwarf_types_free(RvDwarfTypes *t) {
  size_t k;
  if (!t) {
    return;
  }
  for (k = 0; k < t->type_count; k++) {
    free(t->types[k].name);
  }
  for (k = 0; k < t->member_count; k++) {
    free(t->members[k].name);
  }
  for (k = 0; k < t->variable_count; k++) {
    free(t->variables[k].name);
    free(t->variables[k].ranges);
  }
  for (k = 0; k < t->global_count; k++) {
    free(t->globals[k].name);
    free(t->globals[k].linkage);
  }
  free(t->types);
  free(t->members);
  free(t->variables);
  free(t->globals);
  memset(t, 0, sizeof(*t));
}
