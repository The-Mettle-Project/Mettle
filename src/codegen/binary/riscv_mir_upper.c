#include "codegen/binary/riscv_facts.h"
#include "codegen/binary/riscv_mir_sel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RM_UPPER_ROUNDS 64

RmUpper rm_upper_meet(RmUpper a, RmUpper b) {
  if (a == RM_UPPER_UNSEEN) {
    return b;
  }
  if (b == RM_UPPER_UNSEEN || a == b) {
    return a;
  }
  if (a == RM_UPPER_ZERO_SIGN) {
    return b;
  }
  if (b == RM_UPPER_ZERO_SIGN) {
    return a;
  }
  return RM_UPPER_ANY;
}

RmUpper rm_upper_of_constant(int64_t value) {
  int zero = value >= 0 && value <= 4294967295LL;
  int sign = value >= -2147483647LL - 1 && value <= 2147483647LL;
  if (zero && sign) {
    return RM_UPPER_ZERO_SIGN;
  }
  if (zero) {
    return RM_UPPER_ZERO;
  }
  return sign ? RM_UPPER_SIGN : RM_UPPER_ANY;
}

static RmUpper rm_upper_width(int width, int is_unsigned) {
  if (width >= RV_SLOT) {
    return RM_UPPER_ANY;
  }
  if (!is_unsigned) {
    return RM_UPPER_SIGN;
  }
  return width < 4 ? RM_UPPER_ZERO_SIGN : RM_UPPER_ZERO;
}

RmUpper rm_upper_of_type(RmSel *s, const MtlcType *type) {
  int is_unsigned = 0;
  int width;
  if (!type || rv_type_is_aggregate(type) || rv_type_is_float(type)) {
    return RM_UPPER_ANY;
  }
  width = rv_scalar_width(type, s->word, &is_unsigned);
  return rm_upper_width(width, is_unsigned);
}

static RmUpper rm_upper_symbol(RmSel *s, const RvValue *v) {
  switch (v->kind) {
  case RV_VAL_CONST:
    return rm_upper_of_constant(v->symbol ? v->symbol->const_value : 0);
  case RV_VAL_FUNC:
    return RM_UPPER_ZERO;
  case RV_VAL_TEMP:
    return RM_UPPER_ANY;
  default:
    break;
  }
  if (rv_type_is_aggregate(v->type)) {
    return rv_type_size(v->type, s->word) > RV_SLOT ? RM_UPPER_ZERO
                                                     : RM_UPPER_ANY;
  }
  return rm_upper_of_type(s, v->type);
}

static RmUpper rm_upper_operand(RmSel *s, const IROperand *op) {
  RvValue *v;
  int idx;
  switch (op->kind) {
  case IR_OPERAND_INT:
    return rm_upper_of_constant(op->int_value);
  case IR_OPERAND_STRING:
    return RM_UPPER_ZERO;
  case IR_OPERAND_TEMP:
  case IR_OPERAND_SYMBOL:
    break;
  default:
    return RM_UPPER_ANY;
  }
  v = op->name ? rv_value(&s->f, op->name) : NULL;
  if (!v) {
    return RM_UPPER_ANY;
  }
  idx = (int)(v - s->f.values);
  if (s->home[idx] != RM_NONE) {
    return (RmUpper)s->upper[idx];
  }
  return rm_upper_symbol(s, v);
}

static RmUpper rm_upper_shape(RmSel *s, const IRInstruction *in) {
  int is_unsigned = 0;
  int width = RV_SLOT;
  if (in->value_type && !rv_type_is_aggregate(in->value_type)) {
    width = rv_scalar_width(in->value_type, s->word, &is_unsigned);
  }
  return rm_upper_width(width, is_unsigned);
}

static int rm_is_compare_text(const char *op) {
  return strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 ||
         strcmp(op, ">") == 0 || strcmp(op, ">=") == 0 ||
         strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
         strcmp(op, "&&") == 0 || strcmp(op, "||") == 0;
}

static RmUpper rm_upper_fits(RmSel *s, size_t at) {
  int sign;
  int zero;
  if (!s->oracle) {
    return RM_UPPER_ANY;
  }
  sign = ir_value_range_result_is_narrow(s->oracle, at, 32, 0);
  zero = ir_value_range_result_is_narrow(s->oracle, at, 32, 1);
  if (sign && zero) {
    return RM_UPPER_ZERO_SIGN;
  }
  if (sign) {
    return RM_UPPER_SIGN;
  }
  return zero ? RM_UPPER_ZERO : RM_UPPER_ANY;
}

static int rm_upper_has_zero(RmUpper u) {
  return u == RM_UPPER_ZERO || u == RM_UPPER_ZERO_SIGN;
}

static int rm_upper_has_sign(RmUpper u) {
  return u == RM_UPPER_SIGN || u == RM_UPPER_ZERO_SIGN;
}

static RmUpper rm_upper_and(RmUpper a, RmUpper b) {
  if (a == RM_UPPER_ZERO_SIGN || b == RM_UPPER_ZERO_SIGN) {
    return RM_UPPER_ZERO_SIGN;
  }
  if (a == RM_UPPER_ZERO || b == RM_UPPER_ZERO) {
    return RM_UPPER_ZERO;
  }
  return rm_upper_meet(a, b);
}

static int rm_names(const IROperand *op, const char *name) {
  return (op->kind == IR_OPERAND_TEMP || op->kind == IR_OPERAND_SYMBOL) &&
         op->name && strcmp(op->name, name) == 0;
}

static int rm_narrow_cast(RmSel *s, const IRInstruction *in) {
  const MtlcType *named;
  const MtlcType *target;
  int is_unsigned = 0;
  if (in->op != IR_OP_CAST || in->is_float || !in->text ||
      strchr(in->text, '*')) {
    return 0;
  }
  named = rv_lookup_type(s->p, in->text);
  target = named ? named : in->value_type;
  if (!target || target->kind == MTLC_TYPE_BOOL ||
      rv_type_is_aggregate(target) || rv_type_is_float(target)) {
    return 0;
  }
  return rv_scalar_width(target, s->word, &is_unsigned) <= 4;
}

static int rm_reads_low_word(RmSel *s, const IRInstruction *in,
                             const char *name) {
  size_t k;
  if (rm_names(&in->dest, name) || rm_names(&in->rhs, name)) {
    return 0;
  }
  for (k = 0; k < in->argument_count; k++) {
    if (rm_names(&in->arguments[k], name)) {
      return 0;
    }
  }
  return !rm_names(&in->lhs, name) || rm_narrow_cast(s, in);
}

static int rm_low_word_wanted(RmSel *s, const IRInstruction *def) {
  const char *name = def->dest.name;
  size_t i;
  if (def->dest.kind != IR_OPERAND_TEMP || !name) {
    return 0;
  }
  for (i = 0; i < s->f.fn->instruction_count; i++) {
    const IRInstruction *in = &s->f.fn->instructions[i];
    if (in != def && in->op != IR_OP_DECLARE_LOCAL &&
        in->op != IR_OP_LABEL && in->op != IR_OP_JUMP &&
        !rm_reads_low_word(s, in, name)) {
      return 0;
    }
  }
  return 1;
}

static RmUpper rm_upper_divide(RmSel *s, const IRInstruction *in, RmUpper a,
                               RmUpper b) {
  int remainder = in->text[0] == '%';
  int constant = in->rhs.kind == IR_OPERAND_INT;
  if (!remainder &&
      (in->is_unsigned ? rm_upper_has_zero(a) && rm_upper_has_zero(b)
                       : rm_upper_has_sign(a) && rm_upper_has_sign(b)) &&
      rm_low_word_wanted(s, in)) {
    return in->is_unsigned ? RM_UPPER_ZERO : RM_UPPER_SIGN;
  }
  if (in->is_unsigned && rm_upper_has_zero(a) && rm_upper_has_zero(b) &&
      (remainder || (constant && in->rhs.int_value != 0))) {
    return rm_upper_has_sign(a) ? RM_UPPER_ZERO_SIGN : RM_UPPER_ZERO;
  }
  if (!in->is_unsigned && rm_upper_has_sign(a) && rm_upper_has_sign(b) &&
      (remainder || (constant && in->rhs.int_value != -1))) {
    return RM_UPPER_SIGN;
  }
  return RM_UPPER_ANY;
}

static RmUpper rm_upper_shift_right(const IRInstruction *in, RmUpper a) {
  long long k;
  if (in->rhs.kind != IR_OPERAND_INT) {
    return RM_UPPER_ANY;
  }
  k = in->rhs.int_value & 63;
  if (k == 0) {
    return a;
  }
  if (rm_upper_has_zero(a)) {
    return a;
  }
  if (k >= 32) {
    return in->is_unsigned ? RM_UPPER_ZERO : RM_UPPER_SIGN;
  }
  return !in->is_unsigned && a == RM_UPPER_SIGN ? RM_UPPER_SIGN
                                                : RM_UPPER_ANY;
}

static RmUpper rm_upper_wide_binary(RmSel *s, const IRInstruction *in,
                                    size_t at) {
  const char *op = in->text;
  RmUpper a = rm_upper_operand(s, &in->lhs);
  RmUpper b = rm_upper_operand(s, &in->rhs);
  if (op[1] == '\0' && op[0] == '&') {
    return rm_upper_and(a, b);
  }
  if (op[1] == '\0' && (op[0] == '|' || op[0] == '^')) {
    return rm_upper_meet(a, b);
  }
  if (op[1] == '\0' && (op[0] == '+' || op[0] == '-')) {
    return rm_upper_fits(s, at);
  }
  if (op[0] == '/' || op[0] == '%') {
    return rm_upper_divide(s, in, a, b);
  }
  if (strcmp(op, ">>") == 0) {
    return rm_upper_shift_right(in, a);
  }
  return RM_UPPER_ANY;
}

static RmUpper rm_upper_binary(RmSel *s, const IRInstruction *in, size_t at) {
  RmUpper shape;
  if (in->is_float || !in->text) {
    return RM_UPPER_ANY;
  }
  if (rm_is_compare_text(in->text)) {
    return RM_UPPER_ZERO_SIGN;
  }
  shape = rm_upper_shape(s, in);
  return shape != RM_UPPER_ANY ? shape : rm_upper_wide_binary(s, in, at);
}

static RmUpper rm_upper_unary(RmSel *s, const IRInstruction *in) {
  RmUpper shape = rm_upper_shape(s, in);
  const char *op = in->text ? in->text : "?";
  if (strcmp(op, "!") == 0) {
    return RM_UPPER_ZERO_SIGN;
  }
  if (shape != RM_UPPER_ANY) {
    return shape;
  }
  if (strcmp(op, "~") == 0 &&
      rm_upper_operand(s, &in->lhs) == RM_UPPER_SIGN) {
    return RM_UPPER_SIGN;
  }
  return RM_UPPER_ANY;
}

static RmUpper rm_upper_cast(RmSel *s, const IRInstruction *in) {
  const MtlcType *named = rv_lookup_type(s->p, in->text);
  const MtlcType *target = named ? named : in->value_type;
  const char *text = in->text ? in->text : "?";
  int is_unsigned = 0;
  int width;
  if (target && target->kind == MTLC_TYPE_BOOL) {
    return RM_UPPER_ZERO_SIGN;
  }
  if (strchr(text, '*')) {
    return RM_UPPER_ZERO;
  }
  if (!target || rv_type_is_aggregate(target) || rv_type_is_float(target)) {
    return rm_upper_operand(s, &in->lhs);
  }
  width = rv_scalar_width(target, s->word, &is_unsigned);
  if (width >= RV_SLOT) {
    return rm_upper_operand(s, &in->lhs);
  }
  return rm_upper_width(width, is_unsigned);
}

static RmUpper rm_upper_load(const IRInstruction *in) {
  long long size = in->rhs.kind == IR_OPERAND_INT ? in->rhs.int_value : 8;
  if (size > RV_SLOT) {
    return RM_UPPER_ZERO;
  }
  if (size == RV_SLOT || size > 4) {
    return RM_UPPER_ANY;
  }
  if (size == 1 || size == 2 || size == 4) {
    return rm_upper_width((int)size, in->is_unsigned);
  }
  return RM_UPPER_ZERO_SIGN;
}

static RmUpper rm_upper_call(RmSel *s, const IRInstruction *in) {
  RvCallPlan *plan;
  RmUpper u = RM_UPPER_ANY;
  if (rv_hard_float(in)) {
    return (rv_hard_float(in)->wide && !rv_hard_float(in)->float_result) ||
                   rv_hard_float(in)->float_result == 64
               ? RM_UPPER_ANY
           : rv_hard_float(in)->float_result ? RM_UPPER_SIGN
                                             : RM_UPPER_ZERO;
  }
  if (rv_is_builtin_call(s->p, in)) {
    return RM_UPPER_ZERO;
  }
  plan = malloc(sizeof(*plan));
  if (!plan) {
    return RM_UPPER_ANY;
  }
  if (rv_call_plan(&s->f, in, plan)) {
    const RvArgType *r = &plan->result;
    if (r->aggregate && r->size > RV_SLOT) {
      u = RM_UPPER_ZERO;
    } else if (!r->aggregate && r->size < RV_SLOT) {
      u = rm_upper_of_type(s, r->type);
    }
  }
  free(plan);
  return u;
}

static RmUpper rm_upper_select(RmSel *s, const IRInstruction *in) {
  if (in->argument_count < 1) {
    return RM_UPPER_ANY;
  }
  return rm_upper_meet(rm_upper_operand(s, &in->rhs),
                       rm_upper_operand(s, &in->arguments[0]));
}

RmUpper rm_upper_plain(RmSel *s, const IRInstruction *in) {
  switch (in->op) {
  case IR_OP_ADDRESS_OF:
    return RM_UPPER_ZERO;
  case IR_OP_LOAD:
    return rm_upper_load(in);
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
    return rm_upper_call(s, in);
  default:
    return RM_UPPER_ANY;
  }
}

static RmUpper rm_upper_both(RmUpper a, RmUpper b) {
  int zero;
  int sign;
  if (a == RM_UPPER_UNSEEN || b == RM_UPPER_ANY || b == RM_UPPER_UNSEEN) {
    return a;
  }
  if (a == RM_UPPER_ANY) {
    return b;
  }
  zero = rm_upper_has_zero(a) || rm_upper_has_zero(b);
  sign = rm_upper_has_sign(a) || rm_upper_has_sign(b);
  if (zero && sign) {
    return RM_UPPER_ZERO_SIGN;
  }
  return zero ? RM_UPPER_ZERO : RM_UPPER_SIGN;
}

static RmUpper rm_upper_def(RmSel *s, const IRInstruction *in, size_t at) {
  switch (in->op) {
  case IR_OP_ASSIGN:
    return rm_upper_operand(s, &in->lhs);
  case IR_OP_ADDRESS_OF:
    return RM_UPPER_ZERO;
  case IR_OP_LOAD:
    return rm_upper_load(in);
  case IR_OP_BINARY:
    return rm_upper_binary(s, in, at);
  case IR_OP_UNARY:
    return rm_upper_unary(s, in);
  case IR_OP_CAST:
    return rm_upper_cast(s, in);
  case IR_OP_SELECT:
    return rm_upper_select(s, in);
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
    return rm_upper_call(s, in);
  default:
    return RM_UPPER_ANY;
  }
}

int rm_upper_dest(RmSel *s, const IRInstruction *in) {
  RvValue *v;
  int idx;
  if ((in->dest.kind != IR_OPERAND_TEMP &&
       in->dest.kind != IR_OPERAND_SYMBOL) ||
      !in->dest.name || in->op == IR_OP_DECLARE_LOCAL ||
      in->op == IR_OP_STORE || in->op == IR_OP_MEMCPY_INLINE) {
    return RM_NONE;
  }
  v = rv_value(&s->f, in->dest.name);
  if (!v) {
    return RM_NONE;
  }
  idx = (int)(v - s->f.values);
  return s->home[idx] != RM_NONE ? idx : RM_NONE;
}

static RmUpper rm_upper_stored(RmSel *s, int idx, RmUpper value) {
  const RvValue *v = &s->f.values[idx];
  RmUpper typed;
  if (v->kind == RV_VAL_TEMP) {
    return value;
  }
  typed = rm_upper_of_type(s, v->type);
  return typed != RM_UPPER_ANY ? typed : value;
}

static int rm_upper_round(RmSel *s) {
  size_t i;
  int changed = 0;
  for (i = 0; i < s->f.fn->instruction_count; i++) {
    const IRInstruction *in = &s->f.fn->instructions[i];
    int idx = rm_upper_dest(s, in);
    RmUpper before;
    RmUpper after;
    if (idx == RM_NONE) {
      continue;
    }
    before = (RmUpper)s->upper[idx];
    after = rm_upper_meet(
        before, rm_upper_both(rm_upper_stored(s, idx, rm_upper_def(s, in, i)),
                              rm_ranges_upper(s, idx)));
    if (after != before) {
      s->upper[idx] = (unsigned char)after;
      changed = 1;
    }
  }
  return changed;
}

static void rm_upper_params(RmSel *s) {
  size_t k;
  for (k = 0; k < s->f.fn->parameter_count; k++) {
    RvValue *v = rv_value(&s->f, s->f.fn->parameter_names[k]);
    int idx;
    if (!v) {
      continue;
    }
    idx = (int)(v - s->f.values);
    if (s->home[idx] != RM_NONE) {
      s->upper[idx] = (unsigned char)rm_upper_meet(
          (RmUpper)s->upper[idx],
          rm_upper_both(rm_upper_of_type(s, v->type),
                        rm_ranges_upper(s, idx)));
    }
  }
}

static void rm_upper_single_params(RmSel *s) {
  size_t k;
  for (k = 0; k < s->f.fn->parameter_count; k++) {
    RvValue *v = rv_value(&s->f, s->f.fn->parameter_names[k]);
    int idx = v ? (int)(v - s->f.values) : RM_NONE;
    int is_unsigned = 0;
    if (idx == RM_NONE || s->home[idx] == RM_NONE ||
        s->home_hi[idx] != RM_NONE || rv_type_is_aggregate(v->type) ||
        rv_type_is_float(v->type) ||
        rv_scalar_width(v->type, s->word, &is_unsigned) != RV_SLOT) {
      continue;
    }
    rm_program_note_single(s->p, s->f.fn->name, (int)k);
  }
}

static int rm_has_narrow_arithmetic(RmSel *s) {
  size_t i;
  for (i = 0; i < s->f.fn->instruction_count; i++) {
    const IRInstruction *in = &s->f.fn->instructions[i];
    if ((in->op == IR_OP_BINARY || in->op == IR_OP_UNARY) && in->text &&
        !rm_is_compare_text(in->text) && strcmp(in->text, "!") != 0 &&
        rm_upper_shape(s, in) != RM_UPPER_ANY) {
      return 1;
    }
  }
  return 0;
}

int rm_upper_plan(RmSel *s) {
  size_t n = s->f.value_count;
  size_t i;
  int rounds = 0;
  s->upper = calloc(n + 1, 1);
  s->home_hi = malloc((n + 1) * sizeof(int));
  if (!s->upper || !s->home_hi) {
    return rm_decline(s, "out of memory planning value widths");
  }
  for (i = 0; i < n; i++) {
    s->home_hi[i] = RM_NONE;
  }
  if (s->word != 4) {
    rm_ranges_plan(s);
    return 1;
  }
  rm_ranges_plan(s);
  if (s->p->mir_ranging) {
    return rm_ok(s);
  }
  if (!rm_has_narrow_arithmetic(s)) {
    s->oracle = ir_value_range_oracle_create(s->f.fn);
  }
  rm_upper_params(s);
  while (rounds++ < RM_UPPER_ROUNDS && rm_upper_round(s)) {
  }
  if (rounds > RM_UPPER_ROUNDS) {
    return rm_decline(s, "value widths did not settle");
  }
  for (i = 0; i < n; i++) {
    if (s->home[i] != RM_NONE && s->upper[i] == RM_UPPER_ANY) {
      s->home_hi[i] = rm_new(s);
    }
  }
  rm_upper_single_params(s);
  return rm_ok(s);
}

static int rm_reg_appears(const RmFunc *m, int reg) {
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->rd == reg || in->rs1 == reg || in->rs2 == reg) {
      return 1;
    }
  }
  return 0;
}

enum {
  RM_ROOT_PARAM = 0,
  RM_ROOT_LOAD,
  RM_ROOT_CALL,
  RM_ROOT_MULTIPLY,
  RM_ROOT_SHIFT,
  RM_ROOT_SUM,
  RM_ROOT_DIVIDE,
  RM_ROOT_MEMORY,
  RM_ROOT_BITS,
  RM_ROOT_OTHER,
  RM_ROOT_DERIVED,
  RM_ROOT_COUNT
};

static int rm_upper_pair_index(RmSel *s, const IROperand *op) {
  RvValue *v;
  int idx;
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return RM_NONE;
  }
  v = rv_value(&s->f, op->name);
  idx = v ? (int)(v - s->f.values) : RM_NONE;
  return idx != RM_NONE && s->home[idx] != RM_NONE &&
                 s->upper[idx] == RM_UPPER_ANY
             ? idx
             : RM_NONE;
}

static int rm_upper_is_pair(RmSel *s, const IROperand *op) {
  return rm_upper_pair_index(s, op) != RM_NONE;
}

static int rm_upper_blame(RmSel *s, const IRInstruction *in,
                          const unsigned char *kind) {
  int best = RM_ROOT_DERIVED;
  int a = rm_upper_pair_index(s, &in->lhs);
  int b = rm_upper_pair_index(s, &in->rhs);
  int c = in->op == IR_OP_SELECT && in->argument_count >= 1
              ? rm_upper_pair_index(s, &in->arguments[0])
              : RM_NONE;
  if (a != RM_NONE && kind[a] < best) {
    best = kind[a];
  }
  if (b != RM_NONE && kind[b] < best) {
    best = kind[b];
  }
  if (c != RM_NONE && kind[c] < best) {
    best = kind[c];
  }
  return best;
}

static void rm_upper_spread(RmSel *s, unsigned char *kind) {
  int rounds = 0;
  int changed = 1;
  size_t i;
  while (changed && rounds++ < 12) {
    changed = 0;
    for (i = 0; i < s->f.fn->instruction_count; i++) {
      const IRInstruction *in = &s->f.fn->instructions[i];
      int idx = rm_upper_dest(s, in);
      int blame;
      if (idx == RM_NONE || kind[idx] != RM_ROOT_DERIVED) {
        continue;
      }
      blame = rm_upper_blame(s, in, kind);
      if (blame != RM_ROOT_DERIVED) {
        kind[idx] = (unsigned char)blame;
        changed = 1;
      }
    }
  }
}

static int rm_upper_root(RmSel *s, const IRInstruction *in, size_t at) {
  const char *op = in->text ? in->text : "?";
  if (rm_upper_is_pair(s, &in->lhs) || rm_upper_is_pair(s, &in->rhs) ||
      (in->op == IR_OP_SELECT && in->argument_count >= 1 &&
       rm_upper_is_pair(s, &in->arguments[0])) ||
      rm_upper_def(s, in, at) != RM_UPPER_ANY) {
    return RM_ROOT_DERIVED;
  }
  switch (in->op) {
  case IR_OP_LOAD:
    return RM_ROOT_LOAD;
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
    return RM_ROOT_CALL;
  case IR_OP_ASSIGN:
    return RM_ROOT_MEMORY;
  case IR_OP_BINARY:
    break;
  default:
    return RM_ROOT_OTHER;
  }
  if (op[1] == '\0' && (op[0] == '&' || op[0] == '|' || op[0] == '^')) {
    return RM_ROOT_BITS;
  }
  if (op[0] == '*') {
    return RM_ROOT_MULTIPLY;
  }
  if (op[0] == '<' && op[1] == '<') {
    return RM_ROOT_SHIFT;
  }
  if (op[0] == '+' || op[0] == '-') {
    return RM_ROOT_SUM;
  }
  return op[0] == '/' || op[0] == '%' ? RM_ROOT_DIVIDE : RM_ROOT_OTHER;
}

static void rm_upper_roots(RmSel *s, const RmFunc *live) {
  static const char *const names[RM_ROOT_COUNT] = {
      "param",  "load",   "call", "multiply", "shift", "sum",
      "divide", "memory", "bits", "other",    "loop"};
  int counts[RM_ROOT_COUNT];
  unsigned char *kind = malloc(s->f.value_count + 1);
  size_t i;
  int k;
  if (!kind) {
    return;
  }
  memset(counts, 0, sizeof(counts));
  memset(kind, RM_ROOT_DERIVED, s->f.value_count + 1);
  for (i = 0; i < s->f.fn->instruction_count; i++) {
    const IRInstruction *in = &s->f.fn->instructions[i];
    int idx = rm_upper_dest(s, in);
    int root = idx != RM_NONE ? rm_upper_root(s, in, i) : RM_ROOT_DERIVED;
    if (idx != RM_NONE && root < kind[idx]) {
      kind[idx] = (unsigned char)root;
    }
  }
  for (i = 0; i < s->f.fn->parameter_count; i++) {
    RvValue *v = rv_value(&s->f, s->f.fn->parameter_names[i]);
    if (v) {
      kind[v - s->f.values] = RM_ROOT_PARAM;
    }
  }
  rm_upper_spread(s, kind);
  for (i = 0; i < s->f.value_count; i++) {
    if (s->home[i] != RM_NONE && s->home_hi[i] != RM_NONE &&
        rm_reg_appears(live, s->home_hi[i])) {
      counts[kind[i]]++;
    }
  }
  {
    char text[RM_ROOT_COUNT * 24 + 1];
    long long values[RM_ROOT_COUNT];
    int at = 0;
    text[0] = '\0';
    for (k = 0; k < RM_ROOT_COUNT; k++) {
      values[k] = counts[k];
      at += snprintf(text + at, sizeof(text) - (size_t)at, " %s=%d", names[k],
                     counts[k]);
    }
    rv_fact(s->p->mir_report > 0, RV_FACT_PAIRS, s->f.fn->name, NULL, values,
            RM_ROOT_COUNT, "riscv-pairs %s%s\n", s->f.fn->name, text);
  }
  free(kind);
}

int rm_upper_report(RmSel *s, const RmFunc *base, char *out, size_t size) {
  int counts[RM_UPPER_ANY + 1];
  int dead = 0;
  size_t i;
  RmFunc copy;
  memset(counts, 0, sizeof(counts));
  if (!rm_copy(&copy, base)) {
    return 0;
  }
  rm_adce(&copy);
  for (i = 0; i < s->f.value_count; i++) {
    if (s->home[i] == RM_NONE) {
      continue;
    }
    counts[s->upper[i]]++;
    if (s->home_hi[i] != RM_NONE && !rm_reg_appears(&copy, s->home_hi[i])) {
      dead++;
    }
  }
  rm_upper_roots(s, &copy);
  rm_free(&copy);
  snprintf(out, size,
           "both=%d zero=%d sign=%d unset=%d pair=%d pair-upper-unread=%d%s",
           counts[RM_UPPER_ZERO_SIGN], counts[RM_UPPER_ZERO],
           counts[RM_UPPER_SIGN], counts[RM_UPPER_UNSEEN],
           counts[RM_UPPER_ANY] - dead, dead,
           s->range_stopped ? " range-budget-reached" : "");
  return 1;
}
