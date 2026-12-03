#include "codegen/binary/riscv_image.h"

#include "common.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static void *rv_it_grow(void *items, size_t count, size_t size) {
  void *grown;
  if (count != 0 && (count < 8 || (count & (count - 1)) != 0)) {
    return items;
  }
  grown = realloc(items, (count ? count * 2 : 8) * size);
  return grown;
}

static int rv_it_add_type(RvImageDebug *d, const MtlcType *key,
                          RvDwarfTypeKind kind) {
  RvDwarfTypes *t = &d->types;
  RvDwarfType *types = rv_it_grow(t->types, t->type_count, sizeof(*types));
  const MtlcType **keys =
      rv_it_grow(d->type_keys, t->type_count, sizeof(*keys));
  if (!types || !keys) {
    if (types) {
      t->types = types;
    }
    if (keys) {
      d->type_keys = keys;
    }
    return 0;
  }
  t->types = types;
  d->type_keys = keys;
  memset(&t->types[t->type_count], 0, sizeof(*t->types));
  t->types[t->type_count].kind = kind;
  d->type_keys[t->type_count] = key;
  return (int)++t->type_count;
}

static unsigned rv_it_encoding(const MtlcType *type) {
  if (type->kind == MTLC_TYPE_BOOL) {
    return 0x02;
  }
  if (mtlc_type_is_float(type)) {
    return 0x04;
  }
  return mtlc_type_is_unsigned(type) ? 0x07 : 0x05;
}

static const char *rv_it_name(const MtlcType *type) {
  if (type->name && type->name[0]) {
    return type->name;
  }
  switch (type->kind) {
  case MTLC_TYPE_STRING:
    return "string";
  case MTLC_TYPE_TAGGED_ENUM:
    return "enum";
  default:
    return "?";
  }
}

static int rv_it_named(RvImageDebug *d, int index, const char *name) {
  d->types.types[index - 1].name = mettle_strdup(name);
  return d->types.types[index - 1].name != NULL;
}

static int rv_it_member(RvImageDebug *d, const char *name, int type,
                        int64_t value) {
  RvDwarfTypes *t = &d->types;
  RvDwarfMember *members =
      rv_it_grow(t->members, t->member_count, sizeof(*members));
  if (!members) {
    return 0;
  }
  t->members = members;
  members[t->member_count].name = mettle_strdup(name ? name : "?");
  members[t->member_count].type = type;
  members[t->member_count].value = value;
  return members[t->member_count++].name != NULL;
}

static int rv_it_struct(RvImageDebug *d, int index, const MtlcType *type,
                        int word) {
  size_t n = type->field_count;
  int *fields;
  size_t k;
  int ok = 1;
  if (!type->field_types || !type->field_offsets || !type->field_names) {
    return 1;
  }
  for (k = 0; k < n; k++) {
    if (!type->field_types[k]) {
      return 1;
    }
  }
  fields = calloc(n + 1, sizeof(*fields));
  for (k = 0; fields && ok && k < n; k++) {
    fields[k] = rv_image_type(d, type->field_types[k], word);
    ok = fields[k] > 0;
  }
  ok = ok && fields;
  d->types.types[index - 1].first = d->types.member_count;
  for (k = 0; ok && k < n; k++) {
    ok = rv_it_member(d, type->field_names[k], fields[k],
                      (int64_t)type->field_offsets[k]);
  }
  d->types.types[index - 1].members = ok ? n : 0;
  free(fields);
  return ok;
}

static int rv_it_enum(RvImageDebug *d, int index, const MtlcType *type) {
  size_t k;
  int ok = 1;
  if (!type->tagged_variant_names || !type->tagged_variant_tags) {
    return 1;
  }
  d->types.types[index - 1].first = d->types.member_count;
  for (k = 0; ok && k < type->tagged_variant_count; k++) {
    ok = rv_it_member(d, type->tagged_variant_names[k], 0,
                      type->tagged_variant_tags[k]);
  }
  d->types.types[index - 1].members = ok ? type->tagged_variant_count : 0;
  return ok;
}

static RvDwarfTypeKind rv_it_kind(const MtlcType *type) {
  switch (type->kind) {
  case MTLC_TYPE_POINTER:
  case MTLC_TYPE_FUNCTION_POINTER:
    return RV_DWARF_POINTER;
  case MTLC_TYPE_ARRAY:
    return type->base_type ? RV_DWARF_ARRAY : RV_DWARF_OPAQUE;
  case MTLC_TYPE_STRUCT:
    return RV_DWARF_STRUCT;
  case MTLC_TYPE_ENUM:
    return RV_DWARF_ENUM;
  case MTLC_TYPE_STRING:
  case MTLC_TYPE_TAGGED_ENUM:
  case MTLC_TYPE_VOID:
    return RV_DWARF_OPAQUE;
  default:
    return mtlc_type_is_integer(type) || mtlc_type_is_float(type) ||
                   type->kind == MTLC_TYPE_BOOL
               ? RV_DWARF_BASE
               : RV_DWARF_OPAQUE;
  }
}

static int rv_it_fill(RvImageDebug *d, int index, const MtlcType *type,
                      int word) {
  RvDwarfTypeKind kind = rv_it_kind(type);
  int base = 0;
  if (kind == RV_DWARF_POINTER) {
    if (type->kind == MTLC_TYPE_POINTER && type->base_type &&
        type->base_type->kind != MTLC_TYPE_VOID) {
      base = rv_image_type(d, type->base_type, word);
      if (base <= 0) {
        return 0;
      }
    }
    d->types.types[index - 1].base = base;
    d->types.types[index - 1].size = (uint64_t)word;
    return 1;
  }
  d->types.types[index - 1].size = (uint64_t)rv_type_size(type, word);
  if (kind == RV_DWARF_ARRAY) {
    base = rv_image_type(d, type->base_type, word);
    d->types.types[index - 1].base = base;
    d->types.types[index - 1].count = type->array_size;
    return base > 0;
  }
  if (!rv_it_named(d, index, rv_it_name(type))) {
    return 0;
  }
  d->types.types[index - 1].encoding = rv_it_encoding(type);
  if (kind == RV_DWARF_STRUCT) {
    return rv_it_struct(d, index, type, word);
  }
  return kind == RV_DWARF_ENUM ? rv_it_enum(d, index, type) : 1;
}

int rv_image_type(RvImageDebug *d, const MtlcType *type, int word) {
  size_t k;
  int index;
  if (!type) {
    return 0;
  }
  for (k = 0; k < d->types.type_count; k++) {
    if (d->type_keys[k] == type) {
      return (int)k + 1;
    }
  }
  index = rv_it_add_type(d, type, rv_it_kind(type));
  return index > 0 && rv_it_fill(d, index, type, word) ? index : 0;
}

static int rv_it_identifier(const char *name) {
  const char *c;
  if (!name || !(isalpha((unsigned char)name[0]) || name[0] == '_') ||
      strncmp(name, "__", 2) == 0 || strncmp(name, "ir_", 3) == 0) {
    return 0;
  }
  for (c = name; *c; c++) {
    if (!isalnum((unsigned char)*c) && *c != '_') {
      return 0;
    }
  }
  return 1;
}

static int rv_it_seen(const RvImageDebug *d, size_t first, const char *name) {
  size_t k;
  for (k = first; k < d->types.variable_count; k++) {
    if (strcmp(d->types.variables[k].name, name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int rv_it_variable(RvImageDebug *d, size_t first, const char *name,
                          const MtlcType *type, int parameter, int word) {
  RvDwarfTypes *t = &d->types;
  RvDwarfVariable *vars;
  int index;
  if (!rv_it_identifier(name) || !type || rv_it_seen(d, first, name)) {
    return 1;
  }
  index = rv_image_type(d, type, word);
  vars = rv_it_grow(t->variables, t->variable_count, sizeof(*vars));
  if (index <= 0 || !vars) {
    return 0;
  }
  t->variables = vars;
  memset(&vars[t->variable_count], 0, sizeof(*vars));
  vars[t->variable_count].name = mettle_strdup(name);
  vars[t->variable_count].type = index;
  vars[t->variable_count].parameter = parameter;
  return vars[t->variable_count++].name != NULL;
}

static const MtlcType *rv_it_param_type(const RvProgram *p,
                                        const IRFunction *fn, size_t i) {
  const IRModuleSymbol *self = rv_module_function(p, fn->name);
  if (self && i < self->param_count && self->param_types &&
      self->param_types[i]) {
    return self->param_types[i];
  }
  return fn->parameter_types ? rv_lookup_type(p, fn->parameter_types[i])
                             : NULL;
}

static int rv_it_scalar_result(const MtlcType *type) {
  return type && (mtlc_type_is_integer(type) || type->kind == MTLC_TYPE_BOOL ||
                  type->kind == MTLC_TYPE_POINTER ||
                  type->kind == MTLC_TYPE_ENUM);
}

static int rv_it_constant_type(const MtlcType *type) {
  return type && (mtlc_type_is_integer(type) || type->kind == MTLC_TYPE_BOOL ||
                  type->kind == MTLC_TYPE_ENUM);
}

static void rv_it_constant(RvImageDebug *d, size_t before,
                           const RvFnInfo *info, size_t k) {
  RvDwarfVariable *v;
  const RvDwarfType *ty;
  if (d->types.variable_count != before + 1 || k >= 8 ||
      !((info->debug_known >> k) & 1u)) {
    return;
  }
  v = &d->types.variables[before];
  ty = &d->types.types[v->type - 1];
  if (ty->kind == RV_DWARF_ENUM ||
      (ty->kind == RV_DWARF_BASE && ty->encoding != 0x04)) {
    v->constant = 1;
    v->value = info->debug_value[k];
  }
}

static void rv_it_slot(RvImageDebug *d, size_t before, const RvProgram *p,
                       const RvFnInfo *info) {
  RvDwarfVariable *v;
  size_t k;
  if (!info->debug_slots || d->types.variable_count != before + 1) {
    return;
  }
  v = &d->types.variables[before];
  for (k = 0; k < info->debug_count; k++) {
    if (strcmp(info->debug_names[k], v->name) == 0) {
      size_t at = riscv_label_offset(p->e, info->label);
      v->located = !v->constant;
      v->slot = info->debug_offsets[k];
      v->from = riscv_label_offset(p->e, info->debug_body) - at;
      v->to = riscv_label_offset(p->e, info->debug_end) - at;
      return;
    }
  }
}

static int rv_it_names(const IROperand *op, const char *name) {
  return (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         op->name && strcmp(op->name, name) == 0;
}

static int rv_it_mentions(const IRInstruction *in, const char *name) {
  size_t k;
  if (rv_it_names(&in->lhs, name) || rv_it_names(&in->rhs, name)) {
    return 1;
  }
  for (k = 0; k < in->argument_count; k++) {
    if (rv_it_names(&in->arguments[k], name)) {
      return 1;
    }
  }
  return 0;
}

static int rv_it_renamed(const IROperand *op, const char *name) {
  size_t length = strlen(name);
  return (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         op->name && strncmp(op->name, name, length) == 0 &&
         op->name[length] == '_' && op->name[length + 1] == '_';
}

static int rv_it_stable(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (rv_it_renamed(&in->dest, name) || rv_it_renamed(&in->lhs, name) ||
        rv_it_renamed(&in->rhs, name) ||
        (in->op != IR_OP_STORE && in->op != IR_OP_MEMCPY_INLINE &&
         rv_it_names(&in->dest, name)) ||
        ((in->op == IR_OP_ADDRESS_OF || in->op == IR_OP_INLINE_ASM ||
          in->op == IR_OP_ASM_RESULT) &&
         (rv_it_mentions(in, name) || rv_it_names(&in->dest, name)))) {
      return 0;
    }
  }
  return 1;
}

static int rv_it_word_scalar(const MtlcType *type, int word) {
  size_t size = mtlc_type_size(type);
  return type && rv_it_scalar_result(type) && !mtlc_type_is_float(type) &&
         (size == 1 || size == 2 || size == 4 || size == 8) &&
         size <= (size_t)word;
}

static int rv_it_soft_float(const RvProgram *p, const MtlcType *type,
                            int params) {
  RiscvExtSet ext = riscv_isa_implied(riscv_emit_extensions(p->e));
  size_t size = type ? mtlc_type_size(type) : 0;
  RiscvExtSet hard = params ? RISCV_EXT_F
                            : size == 4 ? RISCV_EXT_F : RISCV_EXT_D;
  return type && mtlc_type_is_float(type) && (size == 4 || size == 8) &&
         size <= (size_t)p->xlen / 8 && !(ext & hard);
}

static int rv_it_hard_float(const RvProgram *p, const MtlcType *type) {
  RiscvExtSet ext = riscv_isa_implied(riscv_emit_extensions(p->e));
  size_t size = type ? mtlc_type_size(type) : 0;
  return type && mtlc_type_is_float(type) && !riscv_float_in_x() &&
         ((size == 4 && (ext & RISCV_EXT_F)) ||
          (size == 8 && (ext & RISCV_EXT_D)));
}

static int rv_it_pair(const RvProgram *p, const MtlcType *type) {
  RiscvExtSet ext = riscv_isa_implied(riscv_emit_extensions(p->e));
  if (p->xlen != 32 || !type || mtlc_type_size(type) != 8) {
    return 0;
  }
  if (mtlc_type_is_float(type)) {
    return !riscv_float_in_x() && !(ext & RISCV_EXT_D);
  }
  return rv_it_word_scalar(type, 8);
}

static int rv_it_sizes(const RvProgram *p, const RvFnInfo *info,
                       int *sizes) {
  const IRFunction *fn = info->fn;
  const IRModuleSymbol *self = rv_module_function(p, fn->name);
  const MtlcType *result = self ? self->return_type : NULL;
  int word = p->xlen / 8;
  size_t i;
  if (info->debug_slots || info->is_alt || fn->is_naked || fn->is_interrupt ||
      fn->parameter_count > 64 ||
      (result && result->kind != MTLC_TYPE_VOID &&
       !rv_it_scalar_result(result) && !rv_it_soft_float(p, result, 1))) {
    return 0;
  }
  for (i = 0; i < fn->parameter_count; i++) {
    const MtlcType *type =
        ir_program_source_type(p->prog, fn->name, fn->parameter_names[i],
                               rv_it_param_type(p, fn, i));
    if (!rv_it_word_scalar(type, word) && !rv_it_soft_float(p, type, 1) &&
        !rv_it_pair(p, type)) {
      return 0;
    }
    sizes[i] = (int)mtlc_type_size(type);
  }
  return 1;
}

static int rv_it_places(const RvProgram *p, const RvFnInfo *info,
                        RvImageDebug *d, size_t before, const int *sizes,
                        uint64_t bytes, size_t k) {
  RvDwarfVariable *v;
  if (!sizes || d->types.variable_count != before + 1 || k >= 8 ||
      sizes[k] > p->xlen / 8 ||
      ((info->debug_known >> k) & 1u) || ((info->debug_dead >> k) & 1u) ||
      !rv_it_stable(info->fn, info->fn->parameter_names[k])) {
    return 1;
  }
  v = &d->types.variables[before];
  if (v->constant || v->located) {
    return 1;
  }
  return rv_image_places(p, info, k, sizes, bytes, v);
}

static int rv_it_version(const IROperand *op, const char *name) {
  size_t length = strlen(name);
  return (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         op->name && rm_dbg_base(op->name) == length &&
         strncmp(op->name, name, length) == 0;
}

static int rv_it_open(const IRFunction *fn, const char *name) {
  size_t i;
  size_t k;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op != IR_OP_ADDRESS_OF && in->op != IR_OP_INLINE_ASM &&
        in->op != IR_OP_ASM_RESULT) {
      continue;
    }
    if (rv_it_version(&in->dest, name) || rv_it_version(&in->lhs, name) ||
        rv_it_version(&in->rhs, name)) {
      return 1;
    }
    for (k = 0; k < in->argument_count; k++) {
      if (rv_it_version(&in->arguments[k], name)) {
        return 1;
      }
    }
  }
  return 0;
}

static int rv_it_shared(const IRFunction *fn, const char *name) {
  size_t count = 0;
  size_t i;
  for (i = 0; i < fn->parameter_count; i++) {
    count += fn->parameter_names[i] &&
             strcmp(fn->parameter_names[i], name) == 0;
  }
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    count += in->op == IR_OP_DECLARE_LOCAL && in->dest.name &&
             strcmp(in->dest.name, name) == 0;
  }
  return count > 1;
}

static int rv_it_tracked_as(const RvProgram *p, const RvFnInfo *info,
                            RvImageDebug *d, size_t before,
                            const int *sizes, uint64_t bytes, int param,
                            const MtlcType *type, const char *name) {
  RvDwarfVariable *v;
  int pair;
  if (!p->debug_locals || d->types.variable_count != before + 1) {
    return 1;
  }
  v = &d->types.variables[before];
  name = name ? name : v->name;
  if (rv_it_shared(info->fn, name)) {
    return 1;
  }
  if (param < 0 && type && rv_type_is_aggregate(type) && !v->located) {
    return rv_image_object(p, info, name, bytes, v);
  }
  pair = rv_it_pair(p, type);
  if (!rv_it_word_scalar(type, p->xlen / 8) && !pair &&
      !rv_it_soft_float(p, type, 0) && !rv_it_hard_float(p, type)) {
    return 1;
  }
  if (pair && param >= 0 && rv_it_stable(info->fn, name)) {
    pair = 2;
  }
  if (v->constant || v->located || rv_it_open(info->fn, name)) {
    return 1;
  }
  if (param >= 64 || (param >= 0 && ((info->debug_dead >> param) & 1u))) {
    sizes = NULL;
  }
  return rv_image_tracked(p, info, name, param, sizes,
                          (int)mtlc_type_size(type), bytes, v, pair);
}

static int rv_it_tracked(const RvProgram *p, const RvFnInfo *info,
                         RvImageDebug *d, size_t before, const int *sizes,
                         uint64_t bytes, int param, const MtlcType *type) {
  return rv_it_tracked_as(p, info, d, before, sizes, bytes, param, type,
                          NULL);
}

static const char *rv_it_inlined(const char *prefix, const char *name) {
  size_t length = strlen(prefix);
  const char *rest;
  if (strncmp(name, prefix, length) != 0) {
    return NULL;
  }
  rest = name + length;
  if (strncmp(rest, "_local_", 7) != 0 && strncmp(rest, "_param_", 7) != 0) {
    return NULL;
  }
  rest += 7;
  return rv_it_identifier(rest) && rm_dbg_base(rest) == strlen(rest) ? rest
                                                                      : NULL;
}

static int rv_it_inline_one(const RvProgram *p, const RvFnInfo *info,
                            RvImageDebug *d, uint64_t bytes,
                            RvDwarfInline *in) {
  const IRFunction *fn = info->fn;
  const IRInlineSite *site = ir_inline_site(in->site);
  size_t i;
  int ok = 1;
  in->first_variable = d->types.variable_count;
  for (i = 0; ok && site && i < fn->instruction_count; i++) {
    const IRInstruction *ins = &fn->instructions[i];
    const char *name;
    const MtlcType *type;
    size_t before = d->types.variable_count;
    if (ins->op != IR_OP_DECLARE_LOCAL ||
        ins->dest.kind != IR_OPERAND_SYMBOL || !ins->dest.name) {
      continue;
    }
    name = rv_it_inlined(site->prefix, ins->dest.name);
    if (!name) {
      continue;
    }
    type = ir_program_source_type(
        p->prog, fn->name, ins->dest.name,
        ins->value_type ? ins->value_type : rv_lookup_type(p, ins->text));
    ok = rv_it_variable(d, in->first_variable, name, type, 0, p->xlen / 8) &&
         rv_it_tracked_as(p, info, d, before, NULL, bytes, -1, type,
                          ins->dest.name);
  }
  in->variables = d->types.variable_count - in->first_variable;
  return ok;
}

int rv_image_inline_variables(const RvProgram *p, const RvFnInfo *info,
                              RvImageDebug *d, RvDwarfFunction *f) {
  size_t k;
  int ok = 1;
  for (k = 0; ok && k < f->inline_count; k++) {
    ok = rv_it_inline_one(p, info, d, f->end - f->start, &f->inlines[k]);
  }
  return ok;
}

static int rv_it_local(const RvProgram *p, const RvFnInfo *info,
                       RvImageDebug *d, size_t first, const int *sizes,
                       uint64_t bytes, const IRInstruction *in) {
  const IRFunction *fn = info->fn;
  const MtlcType *type;
  size_t before = d->types.variable_count;
  size_t length = rm_dbg_base(in->dest.name);
  char *name = malloc(length + 1);
  int ok;
  if (!name) {
    return 0;
  }
  memcpy(name, in->dest.name, length);
  name[length] = '\0';
  type = ir_program_source_type(
      p->prog, fn->name, in->dest.name,
      in->value_type ? in->value_type : rv_lookup_type(p, in->text));
  ok = rv_it_variable(d, first, name, type, 0, p->xlen / 8);
  if (ok) {
    rv_it_slot(d, before, p, info);
    ok = rv_it_tracked(p, info, d, before, sizes, bytes, -1, type);
  }
  free(name);
  return ok;
}

static int rv_it_alias(const RvProgram *p, const RvFnInfo *info,
                       RvImageDebug *d, size_t first, const int *sizes,
                       uint64_t bytes, size_t k) {
  const IRFunction *fn = info->fn;
  const char *temp = fn->debug_aliases[k * 2];
  const char *source = fn->debug_aliases[k * 2 + 1];
  const MtlcType *type;
  size_t before = d->types.variable_count;
  size_t length = rm_dbg_base(source);
  char *name;
  int ok;
  if (source[0] == '%' || source[0] == '.' || strncmp(source, "__", 2) == 0) {
    return 1;
  }
  name = malloc(length + 1);
  if (!name) {
    return 0;
  }
  memcpy(name, source, length);
  name[length] = '\0';
  type = ir_program_source_type(
      p->prog, fn->name, source,
      ir_program_source_type(p->prog, fn->name, temp,
                             rv_lookup_type(p, "float64")));
  ok = rv_it_variable(d, first, name, type, 0, p->xlen / 8);
  if (ok) {
    ok = rv_it_tracked(p, info, d, before, sizes, bytes, -1, type);
  }
  free(name);
  return ok;
}

int rv_image_variables(const RvProgram *p, const RvFnInfo *info,
                       RvImageDebug *d, RvDwarfFunction *f) {
  const IRFunction *fn = info->fn;
  const IRModuleSymbol *self = rv_module_function(p, fn->name);
  size_t first = d->types.variable_count;
  size_t i;
  int word = p->xlen / 8;
  int ok = 1;
  int sizes[64];
  int placed = rv_it_sizes(p, info, sizes);
  for (i = 0; ok && i < fn->parameter_count; i++) {
    size_t before = d->types.variable_count;
    const MtlcType *type =
        ir_program_source_type(p->prog, fn->name, fn->parameter_names[i],
                               rv_it_param_type(p, fn, i));
    ok = rv_it_variable(d, first, fn->parameter_names[i], type, 1, word);
    if (ok && rv_it_constant_type(type)) {
      rv_it_constant(d, before, info, i);
    }
    if (ok) {
      rv_it_slot(d, before, p, info);
      ok = rv_it_places(p, info, d, before, placed ? sizes : NULL,
                        f->end - f->start, i) &&
           rv_it_tracked(p, info, d, before, placed ? sizes : NULL,
                         f->end - f->start, (int)i, type);
    }
  }
  for (i = 0; ok && i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && in->dest.kind == IR_OPERAND_SYMBOL &&
        in->dest.name) {
      ok = rv_it_local(p, info, d, first, placed ? sizes : NULL,
                       f->end - f->start, in);
    }
  }
  for (i = 0; ok && i < fn->debug_alias_count; i++) {
    ok = rv_it_alias(p, info, d, first, placed ? sizes : NULL,
                     f->end - f->start, i);
  }
  f->first_variable = first;
  f->variables = d->types.variable_count - first;
  if (ok && self && rv_it_scalar_result(self->return_type)) {
    f->result = rv_image_type(d, self->return_type, word);
    ok = f->result > 0;
  }
  return ok;
}

static const IRModuleSymbol *rv_it_global(const RvProgram *p,
                                          const char *link) {
  size_t k;
  for (k = 0; k < p->global_count; k++) {
    const IRModuleSymbol *s = p->globals[k].symbol;
    if (p->globals[k].placed && s && s->kind == IR_MODSYM_VARIABLE &&
        s->type && strcmp(rv_link_name(s), link) == 0) {
      return s;
    }
  }
  return NULL;
}

int rv_image_globals(const RvProgram *p, const RvImageSymbol *symbols,
                     size_t count, RvImageDebug *d) {
  RvDwarfTypes *t = &d->types;
  size_t k;
  int word = p->xlen / 8;
  for (k = 0; k < count; k++) {
    const RvImageSymbol *s = &symbols[k];
    const IRModuleSymbol *g;
    RvDwarfGlobal *globals;
    int type;
    if (s->function || s->absolute || !s->link ||
        !rv_it_identifier(s->name)) {
      continue;
    }
    g = rv_it_global(p, s->link);
    if (!g) {
      continue;
    }
    type = rv_image_type(
        d, ir_program_source_type(p->prog, NULL, g->name, g->type), word);
    globals = rv_it_grow(t->globals, t->global_count, sizeof(*globals));
    if (type <= 0 || !globals) {
      return 0;
    }
    t->globals = globals;
    globals[t->global_count].name = mettle_strdup(s->name);
    globals[t->global_count].linkage = mettle_strdup(s->link);
    globals[t->global_count].type = type;
    globals[t->global_count].address = s->address;
    if (!globals[t->global_count].name ||
        !globals[t->global_count++].linkage) {
      return 0;
    }
  }
  return 1;
}
