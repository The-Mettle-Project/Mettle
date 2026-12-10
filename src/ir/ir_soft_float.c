#include "ir_soft_float_internal.h"
#include "../common.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SF_CLASSIFY_ROUNDS 8
#define SF_TYPE_DEPTH 24

int sf_type_bits(const MtlcType *type) {
  if (!type) {
    return 0;
  }
  switch (type->kind) {
  case MTLC_TYPE_FLOAT64:
    return 64;
  case MTLC_TYPE_FLOAT32:
  case MTLC_TYPE_FLOAT16:
  case MTLC_TYPE_BFLOAT16:
    return 32;
  default:
    return 0;
  }
}

const MtlcType *sf_carrier_type(const SfPass *pass, int bits) {
  return bits == 32 ? pass->i32 : pass->i64;
}

const char *sf_carrier_name(int bits) { return bits == 32 ? "int32" : "int64"; }

const MtlcType *sf_soften_type(const SfPass *pass, const MtlcType *type) {
  int bits = sf_type_bits(type);
  return bits ? sf_carrier_type(pass, bits) : type;
}

long long sf_const_bits(double value, int bits) {
  if (bits == 32) {
    float narrow = (float)value;
    uint32_t pattern;
    if (value != value) {
      return 0x7FC00000LL;
    }
    memcpy(&pattern, &narrow, sizeof(pattern));
    return (long long)(int32_t)pattern;
  } else {
    int64_t pattern;
    if (value != value) {
      return 0x7FF8000000000000LL;
    }
    memcpy(&pattern, &value, sizeof(pattern));
    return (long long)pattern;
  }
}

int sf_fail(SfFunc *f, const char *fmt, ...) {
  va_list args;
  if (!f->failed) {
    va_start(args, fmt);
    vsnprintf(f->reason, sizeof(f->reason), fmt, args);
    va_end(args);
    f->failed = 1;
  }
  return 0;
}

static size_t sf_hash(const char *key) {
  size_t h = 1469598103u;
  while (*key) {
    h = (h ^ (unsigned char)*key++) * 16777619u;
  }
  return h;
}

static size_t sf_slot(const SfNames *names, const char *key) {
  size_t at = sf_hash(key) & (names->capacity - 1);
  while (names->keys[at] && names->keys[at] != key &&
         strcmp(names->keys[at], key) != 0) {
    at = (at + 1) & (names->capacity - 1);
  }
  return at;
}

int sf_names_find(const SfNames *names, const char *key) {
  size_t at;
  if (!key || names->capacity == 0) {
    return -1;
  }
  at = sf_slot(names, key);
  return names->keys[at] ? (int)at : -1;
}

static int sf_names_grow(SfNames *names) {
  SfNames grown;
  size_t i;
  memset(&grown, 0, sizeof(grown));
  grown.capacity = names->capacity ? names->capacity * 2 : 64;
  grown.keys = calloc(grown.capacity, sizeof(*grown.keys));
  grown.bits = calloc(grown.capacity, sizeof(*grown.bits));
  grown.types = calloc(grown.capacity, sizeof(*grown.types));
  if (!grown.keys || !grown.bits || !grown.types) {
    sf_names_free(&grown);
    return 0;
  }
  for (i = 0; i < names->capacity; i++) {
    if (names->keys[i]) {
      size_t at = sf_slot(&grown, names->keys[i]);
      grown.keys[at] = names->keys[i];
      grown.bits[at] = names->bits[i];
      grown.types[at] = names->types[i];
    }
  }
  grown.count = names->count;
  sf_names_free(names);
  *names = grown;
  return 1;
}

int sf_names_put(SfNames *names, const char *key, int bits,
                 const MtlcType *type) {
  size_t at;
  if (!key) {
    return 1;
  }
  if ((names->count + 1) * 2 > names->capacity && !sf_names_grow(names)) {
    return 0;
  }
  at = sf_slot(names, key);
  if (names->keys[at]) {
    return 1;
  }
  names->keys[at] = ir_name_share(key);
  names->bits[at] = bits;
  names->types[at] = type;
  names->count++;
  return names->keys[at] != NULL;
}

void sf_names_free(SfNames *names) {
  free(names->keys);
  free(names->bits);
  free(names->types);
  memset(names, 0, sizeof(*names));
}

const IRModuleSymbol *sf_function_symbol(const SfFunc *f, const char *name) {
  const IRModuleSymbol *symbol =
      name ? ir_program_lookup_symbol(f->pass->program, name) : NULL;
  return symbol && symbol->kind == IR_MODSYM_FUNCTION ? symbol : NULL;
}

const MtlcType *sf_named_type(const SfFunc *f, const char *name) {
  return name && name[0] ? ir_program_lookup_type(f->pass->program, name)
                         : NULL;
}

static const IRModuleSymbol *sf_global(const SfFunc *f, const char *name) {
  const IRModuleSymbol *symbol =
      name ? ir_program_lookup_symbol(f->pass->program, name) : NULL;
  return symbol && symbol->kind != IR_MODSYM_FUNCTION ? symbol : NULL;
}

const MtlcType *sf_value_type(const SfFunc *f, const IROperand *op) {
  const IRModuleSymbol *symbol;
  int at;
  if ((op->kind != IR_OPERAND_SYMBOL && op->kind != IR_OPERAND_TEMP) ||
      !op->name) {
    return NULL;
  }
  at = sf_names_find(&f->names, op->name);
  if (at >= 0) {
    return f->names.types[at];
  }
  symbol = op->kind == IR_OPERAND_SYMBOL ? sf_global(f, op->name) : NULL;
  return symbol ? symbol->type : NULL;
}

int sf_half_global(const SfFunc *f, const IROperand *op) {
  const IRModuleSymbol *symbol;
  if (op->kind != IR_OPERAND_SYMBOL || !op->name ||
      sf_names_find(&f->names, op->name) >= 0) {
    return 0;
  }
  symbol = sf_global(f, op->name);
  if (!symbol || !symbol->type) {
    return 0;
  }
  if (symbol->type->kind == MTLC_TYPE_FLOAT16) {
    return 16;
  }
  return symbol->type->kind == MTLC_TYPE_BFLOAT16 ? 8 : 0;
}

int sf_operand_bits(const SfFunc *f, const IROperand *op) {
  int at;
  if (op->kind == IR_OPERAND_FLOAT) {
    return op->float_bits == 32 ? 32 : 64;
  }
  if ((op->kind != IR_OPERAND_SYMBOL && op->kind != IR_OPERAND_TEMP) ||
      !op->name) {
    return 0;
  }
  if (op->float_bits == 32 || op->float_bits == 64) {
    return op->float_bits;
  }
  at = sf_names_find(&f->names, op->name);
  if (at >= 0) {
    return f->names.bits[at];
  }
  if (op->kind == IR_OPERAND_SYMBOL) {
    const IRModuleSymbol *symbol = sf_global(f, op->name);
    return symbol ? sf_type_bits(symbol->type) : 0;
  }
  return 0;
}

static const IRInstruction *sf_temp_definition(const SfFunc *f,
                                               const char *name) {
  size_t i;
  for (i = 0; i < f->old_count; i++) {
    const IRInstruction *def = &f->old[i];
    if (def->dest.kind == IR_OPERAND_TEMP && def->dest.name &&
        (def->dest.name == name || strcmp(def->dest.name, name) == 0)) {
      return def;
    }
  }
  return NULL;
}

static const MtlcType *sf_function_pointer(const MtlcType *type) {
  return type && type->kind == MTLC_TYPE_FUNCTION_POINTER ? type : NULL;
}

const MtlcType *sf_indirect_type(const SfFunc *f, const IRInstruction *in) {
  const IRInstruction *def;
  if (in->lhs.kind == IR_OPERAND_SYMBOL) {
    return sf_function_pointer(sf_value_type(f, &in->lhs));
  }
  if (in->lhs.kind != IR_OPERAND_TEMP || !in->lhs.name) {
    return NULL;
  }
  def = sf_temp_definition(f, in->lhs.name);
  if (!def) {
    return NULL;
  }
  if (sf_function_pointer(def->value_type)) {
    return def->value_type;
  }
  if (def->op == IR_OP_ASSIGN || def->op == IR_OP_CAST) {
    return sf_function_pointer(sf_value_type(f, &def->lhs));
  }
  return NULL;
}

static int sf_width(int float_bits) { return float_bits == 32 ? 32 : 64; }

static int sf_is_arithmetic(const char *op) {
  return op && op[0] && !op[1] &&
         (op[0] == '+' || op[0] == '-' || op[0] == '*' || op[0] == '/');
}

static int sf_unary_is_float(const char *op) {
  return op && (strcmp(op, "+") == 0 || strcmp(op, "-") == 0 ||
                strcmp(op, "sqrt") == 0 || strcmp(op, "bitsf") == 0 ||
                strcmp(op, "fma") == 0);
}

static int sf_call_bits(const SfFunc *f, const IRInstruction *in) {
  const IRModuleSymbol *callee;
  const MtlcType *type;
  if (in->op == IR_OP_CALL_INDIRECT) {
    type = sf_indirect_type(f, in);
    return sf_type_bits(type ? type->fn_return_type : in->value_type);
  }
  callee = sf_function_symbol(f, in->text);
  return sf_type_bits(callee && callee->return_type ? callee->return_type
                                                    : in->value_type);
}

static int sf_cast_bits(const SfFunc *f, const IRInstruction *in) {
  const MtlcType *named = sf_named_type(f, in->text);
  if (in->dest.float_bits == 32 || in->dest.float_bits == 64) {
    return in->dest.float_bits;
  }
  return sf_type_bits(named ? named : in->value_type);
}

static int sf_load_bits(const IRInstruction *in) {
  long long size = in->rhs.kind == IR_OPERAND_INT ? in->rhs.int_value : 8;
  if (!in->is_float) {
    return 0;
  }
  if (in->float_bits == 32 || in->float_bits == 64) {
    return in->float_bits;
  }
  return size == 8 ? 64 : 32;
}

int sf_result_bits(const SfFunc *f, const IRInstruction *in) {
  int bits;
  switch (in->op) {
  case IR_OP_ASSIGN:
    return sf_operand_bits(f, &in->lhs);
  case IR_OP_BINARY:
    return in->is_float && sf_is_arithmetic(in->text)
               ? sf_width(in->float_bits)
               : 0;
  case IR_OP_UNARY:
    return in->is_float && sf_unary_is_float(in->text)
               ? sf_width(in->float_bits)
               : 0;
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
    return sf_call_bits(f, in);
  case IR_OP_CAST:
    return sf_cast_bits(f, in);
  case IR_OP_LOAD:
    return sf_load_bits(in);
  case IR_OP_SELECT:
    bits = sf_operand_bits(f, &in->rhs);
    if (!bits && in->argument_count > 0) {
      bits = sf_operand_bits(f, &in->arguments[0]);
    }
    return bits;
  default:
    return 0;
  }
}

static const MtlcType *sf_parameter_type(const SfFunc *f, size_t index) {
  const IRModuleSymbol *self = sf_function_symbol(f, f->fn->name);
  if (self && index < self->param_count && self->param_types &&
      self->param_types[index]) {
    return self->param_types[index];
  }
  return f->fn->parameter_types
             ? sf_named_type(f, f->fn->parameter_types[index])
             : NULL;
}

static const MtlcType *sf_local_type(const SfFunc *f,
                                     const IRInstruction *in) {
  return in->value_type ? in->value_type : sf_named_type(f, in->text);
}

static int sf_seed_names(SfFunc *f) {
  size_t i;
  for (i = 0; i < f->fn->parameter_count; i++) {
    const MtlcType *type = sf_parameter_type(f, i);
    if (!sf_names_put(&f->names, f->fn->parameter_names[i],
                      sf_type_bits(type), type)) {
      return 0;
    }
  }
  for (i = 0; i < f->old_count; i++) {
    const IRInstruction *in = &f->old[i];
    const MtlcType *type;
    if (in->op != IR_OP_DECLARE_LOCAL ||
        in->dest.kind != IR_OPERAND_SYMBOL || !in->dest.name) {
      continue;
    }
    type = sf_local_type(f, in);
    if (!sf_names_put(&f->names, in->dest.name, sf_type_bits(type), type)) {
      return 0;
    }
  }
  return 1;
}

static int sf_classify(SfFunc *f) {
  int round;
  size_t i;
  if (!sf_seed_names(f)) {
    return 0;
  }
  for (round = 0; round < SF_CLASSIFY_ROUNDS; round++) {
    int changed = 0;
    for (i = 0; i < f->old_count; i++) {
      const IRInstruction *in = &f->old[i];
      int bits;
      if (in->dest.kind != IR_OPERAND_TEMP || !in->dest.name ||
          sf_names_find(&f->names, in->dest.name) >= 0) {
        continue;
      }
      bits = sf_result_bits(f, in);
      if (bits) {
        if (!sf_names_put(&f->names, in->dest.name, bits, NULL)) {
          return 0;
        }
        changed = 1;
      }
    }
    if (!changed) {
      break;
    }
  }
  return 1;
}

static int sf_operand_is_float(const SfFunc *f, const IROperand *op) {
  return op->kind == IR_OPERAND_FLOAT || sf_operand_bits(f, op) != 0;
}

static int sf_instruction_uses_floats(const SfFunc *f,
                                      const IRInstruction *in) {
  size_t k;
  if (in->is_float || sf_type_bits(in->value_type) ||
      sf_operand_is_float(f, &in->dest) || sf_operand_is_float(f, &in->lhs) ||
      sf_operand_is_float(f, &in->rhs)) {
    return 1;
  }
  for (k = 0; k < in->argument_count; k++) {
    if (sf_operand_is_float(f, &in->arguments[k]) ||
        (in->argument_types && sf_type_bits(in->argument_types[k]))) {
      return 1;
    }
  }
  if (in->op == IR_OP_UNARY && in->text &&
      (strcmp(in->text, "f32bits") == 0 || strcmp(in->text, "f64bits") == 0)) {
    return 1;
  }
  if (in->op == IR_OP_CALL || in->op == IR_OP_CALL_INDIRECT) {
    const IRModuleSymbol *callee = sf_function_symbol(f, in->text);
    const MtlcType *type =
        in->op == IR_OP_CALL_INDIRECT ? sf_indirect_type(f, in) : NULL;
    if (sf_call_bits(f, in)) {
      return 1;
    }
    for (k = 0; callee && callee->param_types && k < callee->param_count;
         k++) {
      if (sf_type_bits(callee->param_types[k])) {
        return 1;
      }
    }
    for (k = 0; type && type->fn_param_types && k < type->fn_param_count;
         k++) {
      if (sf_type_bits(type->fn_param_types[k])) {
        return 1;
      }
    }
  }
  return 0;
}

static int sf_function_uses_floats(const SfFunc *f) {
  size_t i;
  if (sf_type_bits(sf_named_type(f, f->fn->return_type_name))) {
    return 1;
  }
  for (i = 0; i < f->names.capacity; i++) {
    if (f->names.keys[i] && f->names.bits[i]) {
      return 1;
    }
  }
  for (i = 0; i < f->old_count; i++) {
    if (sf_instruction_uses_floats(f, &f->old[i])) {
      return 1;
    }
  }
  return 0;
}

static void sf_destroy_instructions(IRInstruction *list, size_t count) {
  size_t i;
  for (i = 0; i < count; i++) {
    ir_instruction_destroy(&list[i]);
  }
  free(list);
}

static int sf_rewrite_function(SfFunc *f) {
  IRFunction *fn = f->fn;
  IRInstruction *old = fn->instructions;
  size_t old_count = fn->instruction_count;
  size_t old_capacity = fn->instruction_capacity;
  size_t i;
  fn->instructions = NULL;
  fn->instruction_count = 0;
  fn->instruction_capacity = 0;
  for (i = 0; i < old_count && !f->failed; i++) {
    if (!sf_rewrite(f, &old[i]) && !f->failed) {
      sf_fail(f, "out of memory");
    }
  }
  if (f->failed) {
    sf_destroy_instructions(fn->instructions, fn->instruction_count);
    fn->instructions = old;
    fn->instruction_count = old_count;
    fn->instruction_capacity = old_capacity;
    return 0;
  }
  sf_destroy_instructions(old, old_count);
  ir_function_clear_cfg(fn);
  ir_function_touch_structure(fn);
  return 1;
}

static int sf_function(SfPass *pass, IRFunction *fn) {
  SfFunc f;
  int ok;
  memset(&f, 0, sizeof(f));
  f.pass = pass;
  f.fn = fn;
  f.old = fn->instructions;
  f.old_count = fn->instruction_count;
  ok = sf_classify(&f);
  if (ok && sf_function_uses_floats(&f) && !sf_rewrite_function(&f) &&
      pass->report) {
    fprintf(stderr, "soft-float: '%s' is left as it is: %s\n",
            fn->name ? fn->name : "?", f.reason);
  }
  sf_names_free(&f.names);
  return ok;
}

int sf_function_needs_floats(SfPass *pass, IRFunction *fn, int *needs) {
  SfFunc f;
  int ok;
  memset(&f, 0, sizeof(f));
  f.pass = pass;
  f.fn = fn;
  f.old = fn->instructions;
  f.old_count = fn->instruction_count;
  ok = sf_classify(&f);
  *needs = ok && sf_function_uses_floats(&f);
  sf_names_free(&f.names);
  return ok;
}

static void sf_rename_type(const SfPass *pass, char **name) {
  int bits = *name && (*name)[0]
                 ? sf_type_bits(ir_program_lookup_type(pass->program, *name))
                 : 0;
  char *carrier;
  if (!bits) {
    return;
  }
  carrier = mettle_strdup(sf_carrier_name(bits));
  if (carrier) {
    free(*name);
    *name = carrier;
  }
}

static void sf_soften_signature(const SfPass *pass, IRFunction *fn) {
  size_t i;
  for (i = 0; fn->parameter_types && i < fn->parameter_count; i++) {
    sf_rename_type(pass, &fn->parameter_types[i]);
  }
  sf_rename_type(pass, &fn->return_type_name);
}

static long long sf_initial_bits(const IRModuleSymbol *symbol, int bits) {
  double value;
  if (symbol->init_is_float) {
    memcpy(&value, &symbol->init_bits, sizeof(value));
  } else {
    value = (double)symbol->init_bits;
  }
  return bits == 32 ? (long long)(uint32_t)sf_const_bits(value, 32)
                    : sf_const_bits(value, 64);
}

static long long sf_initial_half(const IRModuleSymbol *symbol) {
  uint32_t single = (uint32_t)sf_initial_bits(symbol, 32);
  int is_nan = (single & 0x7FFFFFFFu) > 0x7F800000u;
  if (symbol->type->kind == MTLC_TYPE_FLOAT16) {
    return is_nan ? 0x7E00 : (long long)mettle_f32bits_to_f16bits(single);
  }
  return is_nan ? 0x7FC0 : (long long)mettle_f32bits_to_bf16bits(single);
}

static int sf_soften_half(const SfPass *pass, IRModuleSymbol *symbol) {
  if (symbol->kind == IR_MODSYM_FUNCTION || !symbol->type ||
      (symbol->type->kind != MTLC_TYPE_FLOAT16 &&
       symbol->type->kind != MTLC_TYPE_BFLOAT16)) {
    return 0;
  }
  if (symbol->has_initializer) {
    symbol->init_bits = sf_initial_half(symbol);
    symbol->init_is_float = 0;
  }
  symbol->type = (MtlcType *)pass->u16;
  return 1;
}

static void sf_soften_symbol(const SfPass *pass, IRModuleSymbol *symbol) {
  size_t i;
  int bits = sf_type_bits(symbol->type);
  if (sf_soften_half(pass, symbol)) {
    return;
  }
  if (symbol->kind == IR_MODSYM_FUNCTION) {
    for (i = 0; symbol->param_types && i < symbol->param_count; i++) {
      symbol->param_types[i] =
          (MtlcType *)sf_soften_type(pass, symbol->param_types[i]);
    }
    symbol->return_type = (MtlcType *)sf_soften_type(pass, symbol->return_type);
    return;
  }
  if (!bits) {
    return;
  }
  if (symbol->has_initializer) {
    symbol->init_bits = sf_initial_bits(symbol, bits);
    symbol->init_is_float = 0;
    if (symbol->kind == IR_MODSYM_CONSTANT) {
      symbol->const_value = symbol->init_bits;
    }
  }
  symbol->type = (MtlcType *)sf_carrier_type(pass, bits);
}

typedef struct {
  const MtlcType **seen;
  size_t count;
  size_t capacity;
} SfTypeSet;

static size_t sf_type_slot(const SfTypeSet *set, const MtlcType *type) {
  size_t at = (size_t)(((uintptr_t)type >> 4) * 0x9E3779B1u) &
              (set->capacity - 1);
  while (set->seen[at] && set->seen[at] != type) {
    at = (at + 1) & (set->capacity - 1);
  }
  return at;
}

static int sf_type_set_grow(SfTypeSet *set) {
  SfTypeSet grown;
  size_t i;
  grown.capacity = set->capacity ? set->capacity * 2 : 256;
  grown.count = set->count;
  grown.seen = calloc(grown.capacity, sizeof(*grown.seen));
  if (!grown.seen) {
    return 0;
  }
  for (i = 0; i < set->capacity; i++) {
    if (set->seen[i]) {
      grown.seen[sf_type_slot(&grown, set->seen[i])] = set->seen[i];
    }
  }
  free(set->seen);
  *set = grown;
  return 1;
}

static int sf_type_seen(SfTypeSet *set, const MtlcType *type) {
  size_t at;
  if ((set->count + 1) * 2 > set->capacity && !sf_type_set_grow(set)) {
    return 1;
  }
  at = sf_type_slot(set, type);
  if (set->seen[at]) {
    return 1;
  }
  set->seen[at] = type;
  set->count++;
  return 0;
}

static void sf_soften_types(const SfPass *pass, SfTypeSet *set,
                            MtlcType *type, int depth);

static void sf_soften_members(const SfPass *pass, SfTypeSet *set,
                              MtlcType **members, size_t count, int depth) {
  size_t i;
  for (i = 0; members && i < count; i++) {
    sf_soften_types(pass, set, members[i], depth);
  }
}

static void sf_soften_types(const SfPass *pass, SfTypeSet *set,
                            MtlcType *type, int depth) {
  size_t i;
  if (!type || depth > SF_TYPE_DEPTH || sf_type_seen(set, type)) {
    return;
  }
  sf_soften_types(pass, set, type->base_type, depth + 1);
  sf_soften_types(pass, set, type->closure_env, depth + 1);
  sf_soften_members(pass, set, type->field_types, type->field_count,
                    depth + 1);
  sf_soften_members(pass, set, type->tagged_variant_payloads,
                    type->tagged_variant_count, depth + 1);
  sf_soften_members(pass, set, type->fn_param_types, type->fn_param_count,
                    depth + 1);
  sf_soften_types(pass, set, type->fn_return_type, depth + 1);
  if (type->kind != MTLC_TYPE_FUNCTION_POINTER) {
    return;
  }
  for (i = 0; type->fn_param_types && i < type->fn_param_count; i++) {
    type->fn_param_types[i] =
        (MtlcType *)sf_soften_type(pass, type->fn_param_types[i]);
  }
  type->fn_return_type = (MtlcType *)sf_soften_type(pass, type->fn_return_type);
}

static void sf_soften_instruction_types(const SfPass *pass, SfTypeSet *set,
                                        const IRFunction *fn) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    sf_soften_types(pass, set, in->value_type, 0);
    if (in->argument_types) {
      sf_soften_members(pass, set, in->argument_types, in->argument_count, 0);
    }
  }
}

static void sf_soften_program(const SfPass *pass) {
  IRProgram *program = pass->program;
  SfTypeSet set;
  size_t i;
  size_t k;
  memset(&set, 0, sizeof(set));
  for (i = 0; i < program->type_registry_count; i++) {
    sf_soften_types(pass, &set, program->type_registry[i].type, 0);
  }
  for (i = 0; i < program->owned_type_count; i++) {
    sf_soften_types(pass, &set, program->owned_types[i], 0);
  }
  for (i = 0; i < program->module_symbol_count; i++) {
    IRModuleSymbol *symbol = &program->module_symbols[i];
    sf_soften_types(pass, &set, symbol->type, 0);
    sf_soften_types(pass, &set, symbol->return_type, 0);
    for (k = 0; symbol->param_types && k < symbol->param_count; k++) {
      sf_soften_types(pass, &set, symbol->param_types[k], 0);
    }
  }
  for (i = 0; i < program->function_count; i++) {
    if (program->functions[i]) {
      sf_soften_instruction_types(pass, &set, program->functions[i]);
      sf_soften_signature(pass, program->functions[i]);
    }
  }
  for (i = 0; i < program->module_symbol_count; i++) {
    sf_soften_symbol(pass, &program->module_symbols[i]);
  }
  free(set.seen);
}

static int sf_keep_source(IRProgram *program, const char *function,
                          const char *name, const MtlcType *type) {
  IRSourceType *grown;
  IRSourceType *e;
  if (!name || !sf_type_bits(type)) {
    return 1;
  }
  grown = realloc(program->source_types,
                  (program->source_type_count + 1) * sizeof(*grown));
  if (!grown) {
    return 0;
  }
  program->source_types = grown;
  e = &grown[program->source_type_count];
  e->function = function ? mettle_strdup(function) : NULL;
  e->name = mettle_strdup(name);
  e->type = type;
  if (!e->name || (function && !e->function)) {
    free(e->function);
    free(e->name);
    return 0;
  }
  program->source_type_count++;
  return 1;
}

static int sf_keep_function(IRProgram *program, const IRFunction *fn) {
  const IRModuleSymbol *self = ir_program_lookup_symbol(program, fn->name);
  size_t i;
  int ok = 1;
  for (i = 0; ok && i < fn->parameter_count; i++) {
    const MtlcType *type =
        self && i < self->param_count && self->param_types
            ? self->param_types[i]
            : NULL;
    if (!type && fn->parameter_types && fn->parameter_types[i]) {
      type = ir_program_lookup_type(program, fn->parameter_types[i]);
    }
    ok = sf_keep_source(program, fn->name, fn->parameter_names[i], type);
  }
  for (i = 0; ok && i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && in->dest.kind == IR_OPERAND_SYMBOL) {
      ok = sf_keep_source(program, fn->name, in->dest.name,
                          in->value_type ? in->value_type
                          : in->text ? ir_program_lookup_type(program, in->text)
                                     : NULL);
    }
  }
  return ok;
}

static int sf_keep_source_types(IRProgram *program) {
  size_t i;
  int ok = 1;
  for (i = 0; ok && i < program->function_count; i++) {
    if (program->functions[i]) {
      ok = sf_keep_function(program, program->functions[i]);
    }
  }
  for (i = 0; ok && i < program->module_symbol_count; i++) {
    const IRModuleSymbol *symbol = &program->module_symbols[i];
    if (symbol->kind == IR_MODSYM_VARIABLE) {
      ok = sf_keep_source(program, NULL, symbol->name, symbol->type);
    }
  }
  return ok;
}

static int sf_error(char *error, size_t capacity, const char *text) {
  if (error && capacity) {
    snprintf(error, capacity, "%s", text);
  }
  return 0;
}

static const MtlcType *sf_program_type(const IRProgram *program,
                                       const char *name, MtlcTypeKind kind) {
  const MtlcType *type = ir_program_lookup_type(program, name);
  return type && type->kind == kind ? type : mtlc_type_scalar(kind);
}

int ir_soft_float_legalize(IRProgram *program, unsigned widths, char *error,
                           size_t error_capacity) {
  SfPass pass;
  const char *report = getenv("METTLE_SOFT_FLOAT_REPORT");
  size_t i;
  if (!program || !(widths & IR_SOFT_FLOAT_ALL)) {
    return 1;
  }
  if ((widths & IR_SOFT_FLOAT_ALL) != IR_SOFT_FLOAT_ALL) {
    return sf_error(error, error_capacity,
                    "software floating point for one width beside a "
                    "hardware unit for the other is not implemented");
  }
  memset(&pass, 0, sizeof(pass));
  pass.program = program;
  pass.widths = widths;
  pass.i32 = sf_program_type(program, "int32", MTLC_TYPE_INT32);
  pass.i64 = sf_program_type(program, "int64", MTLC_TYPE_INT64);
  pass.u16 = sf_program_type(program, "uint16", MTLC_TYPE_UINT16);
  pass.report = report && report[0] && report[0] != '0';
  if (!sf_keep_source_types(program)) {
    return sf_error(error, error_capacity,
                    "out of memory rewriting floating point");
  }
  for (i = 0; i < program->function_count; i++) {
    IRFunction *fn = program->functions[i];
    if (fn && fn->instruction_count > 0 && !fn->is_kernel &&
        !sf_function(&pass, fn)) {
      return sf_error(error, error_capacity,
                      "out of memory rewriting floating point");
    }
  }
  sf_soften_program(&pass);
  if (pass.report > 0 && report[0] == '2') {
    ir_program_dump(program, stderr);
  }
  return 1;
}
