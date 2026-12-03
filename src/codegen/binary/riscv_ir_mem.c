#include "codegen/binary/riscv_ir_internal.h"

#include <string.h>

int rv_access_size(RvFunc *f, const IRInstruction *in) {
  if (in->rhs.kind == IR_OPERAND_INT && in->rhs.int_value > 0 &&
      in->rhs.int_value <= 0x7fffffff) {
    return (int)in->rhs.int_value;
  }
  if (in->rhs.kind == IR_OPERAND_NONE) {
    return RV_SLOT;
  }
  rv_fail(f, "a memory access has no constant size");
  return 0;
}

int rv_access_alignment(RvFunc *f, const IRInstruction *in) {
  if (in->value_type && rv_type_is_aggregate(in->value_type)) {
    return rv_type_alignment(in->value_type, f->p->word);
  }
  return 1;
}

#define RV_FACTOR_DEPTH 8
#define RV_FACTOR_CAP 64

typedef struct {
  RvProgram *p;
  const IRFunction *fn;
  RvFunc *f;
} RvFactorCtx;

static int rv_factor(const RvFactorCtx *c, const IROperand *op, int depth);

static int rv_low_bit(long long v) {
  int k = 1;
  if (v == 0) {
    return RV_FACTOR_CAP;
  }
  while (k < RV_FACTOR_CAP && !(v & k)) {
    k <<= 1;
  }
  return k;
}

static int rv_capped(long long v) {
  return v > RV_FACTOR_CAP ? RV_FACTOR_CAP : (int)v;
}

static const MtlcType *rv_fn_param_type(RvProgram *p, const IRFunction *fn,
                                        size_t i) {
  const IRModuleSymbol *self = rv_module_function(p, fn->name);
  if (self && i < self->param_count && self->param_types &&
      self->param_types[i]) {
    return self->param_types[i];
  }
  if (fn->parameter_types && fn->parameter_types[i]) {
    return rv_lookup_type(p, fn->parameter_types[i]);
  }
  return NULL;
}

static int rv_param_index(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; name && i < fn->parameter_count; i++) {
    if (fn->parameter_names[i] &&
        strcmp(fn->parameter_names[i], name) == 0) {
      return (int)i;
    }
  }
  return -1;
}

static int rv_storage_alignment(const RvFactorCtx *c, const char *name) {
  const IRModuleSymbol *symbol;
  const MtlcType *t;
  size_t i;
  int k = rv_param_index(c->fn, name);
  if (k >= 0) {
    t = rv_fn_param_type(c->p, c->fn, (size_t)k);
    return t ? rv_type_alignment(t, c->p->word) : 1;
  }
  for (i = 0; i < c->fn->instruction_count; i++) {
    const IRInstruction *in = &c->fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && in->dest.kind == IR_OPERAND_SYMBOL &&
        in->dest.name && strcmp(in->dest.name, name) == 0) {
      t = in->value_type ? in->value_type : rv_lookup_type(c->p, in->text);
      return t ? rv_type_alignment(t, c->p->word) : 1;
    }
  }
  symbol = ir_program_lookup_symbol(c->p->prog, name);
  return symbol && symbol->kind == IR_MODSYM_VARIABLE && symbol->type
             ? rv_type_alignment(symbol->type, c->p->word)
             : 1;
}

static int rv_param_written(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_INLINE_ASM) {
      return 1;
    }
    if (in->op != IR_OP_STORE && in->dest.kind == IR_OPERAND_SYMBOL &&
        in->dest.name && strcmp(in->dest.name, name) == 0) {
      return 1;
    }
    if (in->op == IR_OP_ADDRESS_OF && in->lhs.kind == IR_OPERAND_SYMBOL &&
        in->lhs.name && strcmp(in->lhs.name, name) == 0) {
      return 1;
    }
  }
  return 0;
}

static int rv_param_factor(const RvFactorCtx *c, const char *name) {
  RvFnInfo *info = rv_find_fn(c->p, c->fn->name);
  int k = rv_param_index(c->fn, name);
  int *table;
  if (!info || k < 0) {
    return 1;
  }
  table = c->p->fns[info->param_root].param_align;
  if (!table || table[k] <= 1 || rv_param_written(c->fn, name)) {
    return 1;
  }
  return table[k];
}

static int rv_def_factor(const RvFactorCtx *c, const IRInstruction *in,
                         int depth) {
  const char *op = in->text;
  RvValue *v;
  switch (in->op) {
  case IR_OP_LOAD:
    return in->value_type && rv_type_is_aggregate(in->value_type) &&
                   in->rhs.kind == IR_OPERAND_INT &&
                   in->rhs.int_value > c->p->word
               ? rv_factor(c, &in->lhs, depth)
               : 1;
  case IR_OP_ADDRESS_OF:
    if (in->lhs.kind != IR_OPERAND_SYMBOL || !in->lhs.name) {
      return 1;
    }
    if (!c->f) {
      return rv_storage_alignment(c, in->lhs.name);
    }
    v = rv_value(c->f, in->lhs.name);
    return v && (v->kind == RV_VAL_GLOBAL || v->kind == RV_VAL_LOCAL ||
                 v->kind == RV_VAL_PARAM)
               ? rv_type_alignment(v->type, c->p->word)
               : 1;
  case IR_OP_ASSIGN:
    return rv_factor(c, &in->lhs, depth);
  case IR_OP_BINARY:
    if (!op || in->is_float) {
      return 1;
    }
    if (strcmp(op, "+") == 0 || strcmp(op, "-") == 0) {
      int x = rv_factor(c, &in->lhs, depth);
      int y = rv_factor(c, &in->rhs, depth);
      return x < y ? x : y;
    }
    if (strcmp(op, "*") == 0) {
      return rv_capped((long long)rv_factor(c, &in->lhs, depth) *
                       rv_factor(c, &in->rhs, depth));
    }
    if (strcmp(op, "&") == 0) {
      int x = rv_factor(c, &in->lhs, depth);
      int y = rv_factor(c, &in->rhs, depth);
      return x > y ? x : y;
    }
    if (strcmp(op, "<<") == 0 && in->rhs.kind == IR_OPERAND_INT &&
        in->rhs.int_value >= 0 && in->rhs.int_value < 7) {
      return rv_capped((long long)rv_factor(c, &in->lhs, depth)
                       << in->rhs.int_value);
    }
    return 1;
  default:
    return 1;
  }
}

static int rv_factor(const RvFactorCtx *c, const IROperand *op, int depth) {
  size_t i;
  int factor = 0;
  if (op->kind == IR_OPERAND_INT) {
    return rv_low_bit(op->int_value);
  }
  if (!c->fn || !op->name || depth >= RV_FACTOR_DEPTH) {
    return 1;
  }
  if (op->kind == IR_OPERAND_SYMBOL) {
    return rv_param_factor(c, op->name);
  }
  if (op->kind != IR_OPERAND_TEMP) {
    return 1;
  }
  for (i = 0; i < c->fn->instruction_count; i++) {
    const IRInstruction *in = &c->fn->instructions[i];
    int k;
    if (in->dest.kind != IR_OPERAND_TEMP || !in->dest.name ||
        in->op == IR_OP_STORE || strcmp(in->dest.name, op->name) != 0) {
      continue;
    }
    k = rv_def_factor(c, in, depth + 1);
    factor = factor == 0 || k < factor ? k : factor;
    if (factor == 1) {
      return 1;
    }
  }
  return factor ? factor : 1;
}

static int rv_loaded_alignment(RvFunc *f, const IROperand *op) {
  RvFactorCtx c;
  int k;
  c.p = f->p;
  c.fn = f->fn;
  c.f = f;
  k = rv_factor(&c, op, 0);
  if (k <= 1) {
    return 0;
  }
  return k > f->p->word ? f->p->word : k;
}

static size_t rv_param_root(RvProgram *p, size_t k) {
  size_t seen;
  for (seen = 0; seen < p->fn_count && p->fns[k].is_alt; seen++) {
    RvFnInfo *of = rv_find_fn(p, p->fns[k].fn->alternative_of);
    if (!of) {
      break;
    }
    k = (size_t)(of - p->fns);
  }
  return k;
}

static int rv_param_pointee(RvProgram *p, const IRFunction *fn, size_t i) {
  const MtlcType *t = rv_fn_param_type(p, fn, i);
  int a;
  if (!t || t->kind != MTLC_TYPE_POINTER || !t->base_type) {
    return 0;
  }
  a = rv_type_alignment(t->base_type, p->word);
  if (t->pointee_align && (int)t->pointee_align < a) {
    a = (int)t->pointee_align;
  }
  return a > 1 ? a : 0;
}

static int rv_param_eligible(RvProgram *p, const RvFnInfo *info) {
  const IRFunction *fn = info->fn;
  const IRModuleSymbol *self = info->symbol;
  return !fn->is_exported && !fn->is_interrupt && !fn->is_naked &&
         !fn->is_kernel && strcmp(fn->name, "main") != 0 &&
         !(self && (self->is_exported || self->is_extern ||
                    self->link_name || self->is_c_variadic)) &&
         fn->parameter_count > 0 && !p->object;
}

static void rv_param_drop(RvProgram *p, const char *name) {
  RvFnInfo *info = rv_find_fn(p, name);
  RvFnInfo *root;
  if (!info) {
    return;
  }
  root = &p->fns[info->param_root];
  free(root->param_align);
  root->param_align = NULL;
}

static void rv_param_operand(RvProgram *p, const IROperand *op) {
  if (op->kind == IR_OPERAND_SYMBOL && op->name) {
    rv_param_drop(p, op->name);
  }
}

static void rv_param_taken(RvProgram *p, const IRInstruction *in) {
  size_t a;
  size_t k;
  rv_param_operand(p, &in->dest);
  rv_param_operand(p, &in->lhs);
  rv_param_operand(p, &in->rhs);
  for (a = 0; in->arguments && a < in->argument_count; a++) {
    rv_param_operand(p, &in->arguments[a]);
  }
  if (in->op == IR_OP_CALL || in->op == IR_OP_BINARY ||
      in->op == IR_OP_UNARY || in->op == IR_OP_DECLARE_LOCAL || !in->text) {
    return;
  }
  for (k = 0; k < p->fn_count; k++) {
    if (p->fns[k].param_align && strstr(in->text, p->fns[k].fn->name)) {
      rv_param_drop(p, p->fns[k].fn->name);
    }
  }
}

static int rv_param_call(RvProgram *p, const IRFunction *caller,
                         const IRInstruction *in, char *called) {
  RvFnInfo *info;
  RvFnInfo *root;
  RvFactorCtx c;
  size_t i;
  int changed = 0;
  if (in->op != IR_OP_CALL || !in->text) {
    return 0;
  }
  info = rv_find_fn(p, in->text);
  if (!info) {
    return 0;
  }
  root = &p->fns[info->param_root];
  if (!root->param_align) {
    return 0;
  }
  called[info->param_root] = 1;
  if (in->argument_count != root->fn->parameter_count ||
      in->argument_count != info->fn->parameter_count) {
    free(root->param_align);
    root->param_align = NULL;
    return 1;
  }
  c.p = p;
  c.fn = caller;
  c.f = NULL;
  for (i = 0; i < in->argument_count; i++) {
    int k;
    if (root->param_align[i] <= 1) {
      continue;
    }
    k = rv_factor(&c, &in->arguments[i], 0);
    if (k > p->word) {
      k = p->word;
    }
    if (k < root->param_align[i]) {
      root->param_align[i] = k > 1 ? k : 0;
      changed = 1;
    }
  }
  return changed;
}

static int rv_param_sweep(RvProgram *p, char *called) {
  size_t g;
  size_t i;
  int changed = 0;
  for (g = 0; g < p->prog->function_count; g++) {
    const IRFunction *fn = p->prog->functions[g];
    for (i = 0; fn && i < fn->instruction_count; i++) {
      changed |= rv_param_call(p, fn, &fn->instructions[i], called);
    }
  }
  return changed;
}

int rv_param_alignments(RvProgram *p) {
  size_t k;
  size_t g;
  size_t i;
  char *called;
  int any = 0;
  p->param_align_done = 1;
  for (k = 0; k < p->fn_count; k++) {
    p->fns[k].param_root = k;
  }
  for (k = 0; k < p->fn_count; k++) {
    p->fns[k].param_root = rv_param_root(p, k);
  }
  for (k = 0; k < p->fn_count; k++) {
    RvFnInfo *info = &p->fns[k];
    if (info->param_root != k || !rv_param_eligible(p, info)) {
      continue;
    }
    info->param_align = calloc(info->fn->parameter_count, sizeof(int));
    if (!info->param_align) {
      return 0;
    }
    for (i = 0; i < info->fn->parameter_count; i++) {
      info->param_align[i] = rv_param_pointee(p, info->fn, i);
      any |= info->param_align[i] > 1;
    }
  }
  for (k = 0; k < p->fn_count; k++) {
    RvFnInfo *info = &p->fns[k];
    RvFnInfo *root = &p->fns[info->param_root];
    if (root->param_align && (info->param_root != k
                                  ? !rv_param_eligible(p, info) ||
                                        info->fn->parameter_count !=
                                            root->fn->parameter_count
                                  : !any)) {
      free(root->param_align);
      root->param_align = NULL;
    }
  }
  for (g = 0; g < p->prog->function_count; g++) {
    const IRFunction *fn = p->prog->functions[g];
    for (i = 0; fn && i < fn->instruction_count; i++) {
      rv_param_taken(p, &fn->instructions[i]);
    }
  }
  for (g = 0; g < p->prog->module_symbol_count; g++) {
    const IRModuleSymbol *symbol = &p->prog->module_symbols[g];
    if (symbol->init_symbol_ref) {
      rv_param_drop(p, symbol->init_symbol_ref);
    }
    for (i = 0; symbol->init_relocs && i < symbol->init_reloc_count; i++) {
      if (symbol->init_relocs[i].symbol) {
        rv_param_drop(p, symbol->init_relocs[i].symbol);
      }
    }
  }
  called = calloc(p->fn_count + 1, 1);
  if (!called) {
    return 0;
  }
  while (rv_param_sweep(p, called)) {
  }
  for (k = 0; k < p->fn_count; k++) {
    if (p->fns[k].param_align && !called[k]) {
      free(p->fns[k].param_align);
      p->fns[k].param_align = NULL;
    }
  }
  free(called);
  return 1;
}

static int rv_operand_alignment(RvFunc *f, const IROperand *op) {
  if (op->kind == IR_OPERAND_STRING) {
    return f->p->word;
  }
  if (op->kind == IR_OPERAND_TEMP) {
    return rv_loaded_alignment(f, op);
  }
  return rv_operand_is_aggregate(f, op, NULL) ? f->p->word : 0;
}

int rv_copy_alignment(RvFunc *f, const IROperand *a, const IROperand *b) {
  int x = rv_operand_alignment(f, a);
  int y = rv_operand_alignment(f, b);
  return x < y ? x : y;
}

static int rv_address_reg(RvFunc *f, const IROperand *op, int scratch,
                          int *reg) {
  if (rv_operand_is_aggregate(f, op, NULL)) {
    *reg = scratch;
    return rv_symbol_address(f, rv_value(f, op->name), scratch);
  }
  return rv_use(f, op, scratch, reg);
}

static int rv_scalar_size(int size, int word) {
  return (size == 1 || size == 2 || size == 4 || size == 8) && size <= word;
}

int rv_lower_load(RvFunc *f, const IRInstruction *in) {
  int size = rv_access_size(f, in);
  int rd = rv_result_reg(f, in, RV_X);
  int base;
  if (!size) {
    return 0;
  }
  if (in->is_float) {
    return rv_fail(f, "a floating-point load cannot be lowered on RV64IM");
  }
  if (in->is_volatile && !rv_scalar_size(size, f->p->word)) {
    return rv_fail(f, "a volatile load of %d bytes is not one access", size);
  }
  if (!rv_address_reg(f, &in->lhs, RV_P, &base)) {
    return 0;
  }
  if (size > f->p->word) {
    return rv_store_dest(f, &in->dest, base);
  }
  if (rv_scalar_size(size, f->p->word)) {
    if (!riscv_emit_load(f->e, rv_load_op(size, in->is_unsigned), rd, base,
                         0)) {
      return 0;
    }
  } else if (!rv_load_bytes(f, rd, base, 0, size,
                            rv_access_alignment(f, in))) {
    return 0;
  }
  return rv_store_dest(f, &in->dest, rd);
}

int rv_lower_store(RvFunc *f, const IRInstruction *in) {
  int size = rv_access_size(f, in);
  int value;
  int base;
  if (!size) {
    return 0;
  }
  if (in->is_float || in->lhs.kind == IR_OPERAND_FLOAT) {
    return rv_fail(f, "a floating-point store cannot be lowered on RV64IM");
  }
  if (in->is_volatile && !rv_scalar_size(size, f->p->word)) {
    return rv_fail(f, "a volatile store of %d bytes is not one access", size);
  }
  if (!rv_scalar_size(size, f->p->word)) {
    return rv_operand_address(f, &in->lhs, RV_Q) &&
           rv_operand_address(f, &in->dest, RV_P) &&
           rv_copy(f, size, rv_copy_alignment(f, &in->lhs, &in->dest));
  }
  if (!rv_use(f, &in->lhs, RV_X, &value) ||
      !rv_address_reg(f, &in->dest, RV_P, &base)) {
    return 0;
  }
  return riscv_emit_store(f->e, rv_store_op(size), value, base, 0);
}

int rv_lower_address_of(RvFunc *f, const IRInstruction *in) {
  int rd = rv_result_reg(f, in, RV_X);
  RvValue *v;
  if (in->lhs.kind != IR_OPERAND_SYMBOL) {
    return rv_fail(f, "only named storage has an address");
  }
  v = rv_value(f, in->lhs.name);
  if (!v) {
    return rv_fail(f, "'%s' has no storage", in->lhs.name);
  }
  if (v->home) {
    return rv_fail(f, "'%s' lives in a register and has no address",
                   v->name);
  }
  switch (v->kind) {
  case RV_VAL_LOCAL:
  case RV_VAL_PARAM:
    if (!rv_slot_address(f, rd, v->offset)) {
      return 0;
    }
    break;
  case RV_VAL_GLOBAL:
    if (!riscv_emit_symbol_address(f->e, rd, rv_link_name(v->symbol), 0)) {
      return 0;
    }
    break;
  case RV_VAL_FUNC:
    if (!rv_load_operand(f, &in->lhs, rd)) {
      return 0;
    }
    break;
  default:
    return rv_fail(f, "'%s' has no address", v->name);
  }
  return rv_store_dest(f, &in->dest, rd);
}

int rv_assign_wide(RvFunc *f, const IRInstruction *in, int bytes) {
  int source = 0;
  if (rv_operand_is_aggregate(f, &in->lhs, &source) && source < bytes) {
    bytes = source;
  }
  return rv_operand_address(f, &in->lhs, RV_Q) &&
         rv_operand_address(f, &in->dest, RV_P) &&
         rv_copy(f, bytes, rv_copy_alignment(f, &in->lhs, &in->dest));
}

int rv_lower_assign(RvFunc *f, const IRInstruction *in) {
  int bytes = 0;
  int rd = rv_result_reg(f, in, RV_X);
  int a;
  if (rv_operand_is_aggregate(f, &in->dest, &bytes) && bytes > f->p->word) {
    return rv_assign_wide(f, in, bytes);
  }
  if (rv_assign_takes_chars(f, in)) {
    return rv_string_literal(f, &in->lhs, 1, rd) &&
           rv_store_dest(f, &in->dest, rd);
  }
  return rv_use(f, &in->lhs, rd, &a) && rv_store_dest(f, &in->dest, a);
}

int rv_lower_memcpy(RvFunc *f, const IRInstruction *in) {
  int size;
  if (in->rhs.kind != IR_OPERAND_INT || in->rhs.int_value < 0 ||
      in->rhs.int_value > 0x7fffffff) {
    return rv_fail(f, "an inline copy has no constant byte count");
  }
  size = (int)in->rhs.int_value;
  return rv_operand_address(f, &in->lhs, RV_Q) &&
         rv_operand_address(f, &in->dest, RV_P) &&
         rv_copy(f, size, rv_copy_alignment(f, &in->lhs, &in->dest));
}
