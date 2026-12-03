#include "codegen/binary/riscv_mir_sel.h"

#include <string.h>

RmPair rm_pair_implied(int lo, RmUpper upper) {
  RmPair v;
  memset(&v, 0, sizeof(v));
  v.lo = lo;
  v.hi = RM_NONE;
  v.kind = upper == RM_UPPER_SIGN ? RM_HI_SIGN : RM_HI_ZERO;
  v.zero_ok = upper != RM_UPPER_SIGN && upper != RM_UPPER_ANY;
  v.sign_ok = upper != RM_UPPER_ZERO && upper != RM_UPPER_ANY;
  return v;
}

static RmPair rm_pair_full(int lo, int hi) {
  RmPair v;
  memset(&v, 0, sizeof(v));
  v.lo = lo;
  v.hi = hi;
  v.kind = RM_HI_REG;
  return v;
}

static int rm_word_reg(RmSel *s, int32_t value, int *reg);

int rm_pair_hi(RmSel *s, const RmPair *v) {
  int t;
  if (v->kind == RM_HI_REG) {
    return v->hi;
  }
  if (v->is_const) {
    return rm_word_reg(s, (int32_t)(uint32_t)((uint64_t)v->value >> 32), &t)
               ? t
               : RM_NONE;
  }
  if (v->kind == RM_HI_ZERO || v->lo == RISCV_ZERO) {
    return RISCV_ZERO;
  }
  t = rm_new(s);
  return rm_e_imm(s, RISCV_OP_SRAI, t, v->lo, 31) ? t : RM_NONE;
}

static int rm_word_reg(RmSel *s, int32_t value, int *reg) {
  if (value == 0) {
    *reg = RISCV_ZERO;
    return 1;
  }
  *reg = rm_new(s);
  return rm_e_li(s, *reg, value);
}

static int rm_pair_constant(RmSel *s, int64_t value, RmPair *out) {
  RmUpper upper = rm_upper_of_constant(value);
  int lo;
  int hi;
  if (!rm_word_reg(s, (int32_t)(uint32_t)(uint64_t)value, &lo)) {
    return 0;
  }
  if (upper != RM_UPPER_ANY) {
    *out = rm_pair_implied(lo, upper);
  } else {
    if (!rm_word_reg(s, (int32_t)(uint32_t)((uint64_t)value >> 32), &hi)) {
      return 0;
    }
    *out = rm_pair_full(lo, hi);
  }
  out->is_const = 1;
  out->value = value;
  return 1;
}

static int rm_pair_two_words(RmSel *s, const RvValue *v, RmPair *out) {
  int lo = rm_new(s);
  int hi = rm_new(s);
  *out = rm_pair_full(lo, hi);
  return rm_load_word_symbol(s, v, RISCV_OP_LW, lo, 0) &&
         rm_load_word_symbol(s, v, RISCV_OP_LW, hi, 4);
}

int rm_pair_value_symbol(RmSel *s, RvValue *v, RmPair *out) {
  int is_unsigned = 0;
  int width;
  int lo;
  if (rv_type_is_float(v->type)) {
    return rm_decline(s, "'%s' is floating point", v->name);
  }
  if (rv_type_is_aggregate(v->type)) {
    if (rv_type_size(v->type, s->word) > RV_SLOT) {
      lo = rm_new(s);
      *out = rm_pair_implied(lo, RM_UPPER_ZERO);
      return rm_symbol_address(s, v, lo);
    }
    return rm_pair_two_words(s, v, out);
  }
  width = rv_scalar_width(v->type, s->word, &is_unsigned);
  if (width == RV_SLOT) {
    return rm_pair_two_words(s, v, out);
  }
  lo = rm_new(s);
  *out = rm_pair_implied(lo, rm_upper_of_type(s, v->type));
  return rm_load_word_symbol(s, v, rv_load_op_w(width, is_unsigned, 4), lo, 0);
}

static int rm_pair_value(RmSel *s, const IROperand *op, RmPair *out) {
  RvValue *v = rm_value(s, op);
  int idx;
  int lo;
  if (!v) {
    return 0;
  }
  idx = rm_value_index(s, v);
  if (s->home[idx] != RM_NONE) {
    *out = s->home_hi[idx] != RM_NONE
               ? rm_pair_full(s->home[idx], s->home_hi[idx])
               : rm_pair_implied(s->home[idx], (RmUpper)s->upper[idx]);
    return 1;
  }
  switch (v->kind) {
  case RV_VAL_CONST:
    return rm_pair_constant(s, v->symbol->const_value, out);
  case RV_VAL_FUNC:
    lo = rm_new(s);
    *out = rm_pair_implied(lo, RM_UPPER_ZERO);
    return rm_named(s, RM_FUNC, lo, v->name, 0);
  case RV_VAL_TEMP:
    return rm_decline(s, "'%s' has no register", v->name);
  default:
    return rm_pair_value_symbol(s, v, out);
  }
}

int rm_pair_use(RmSel *s, const IROperand *op, RmPair *out) {
  int lo;
  switch (op->kind) {
  case IR_OPERAND_INT:
    return rm_pair_constant(s, op->int_value, out);
  case IR_OPERAND_STRING:
    lo = rm_new(s);
    *out = rm_pair_implied(lo, RM_UPPER_ZERO);
    return rm_string(s, op, 0, lo);
  case IR_OPERAND_TEMP:
  case IR_OPERAND_SYMBOL:
    return rm_pair_value(s, op, out);
  case IR_OPERAND_FLOAT:
    return rm_decline(s, "a floating-point constant");
  default:
    return rm_decline(s, "an operand of kind %d has no value", (int)op->kind);
  }
}

int rm_pair_wants_hi(RmSel *s, const IROperand *op) {
  RvValue *v;
  int idx;
  int is_unsigned = 0;
  if (op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) {
    return 0;
  }
  v = op->name ? rv_value(&s->f, op->name) : NULL;
  if (!v) {
    return 0;
  }
  idx = rm_value_index(s, v);
  if (s->home[idx] != RM_NONE) {
    return s->home_hi[idx] != RM_NONE;
  }
  if (rv_type_is_aggregate(v->type)) {
    return rv_type_size(v->type, s->word) <= RV_SLOT;
  }
  return rv_scalar_width(v->type, s->word, &is_unsigned) == RV_SLOT;
}

static int rm_pair_store_home(RmSel *s, const RvValue *v, int idx,
                              const RmPair *value) {
  int home = s->home[idx];
  int hi;
  if (v->kind != RV_VAL_TEMP &&
      rm_upper_of_type(s, v->type) != RM_UPPER_ANY) {
    int is_unsigned = 0;
    int width = rv_scalar_width(v->type, s->word, &is_unsigned);
    return rm_e_ext(s, home, value->lo, width, is_unsigned);
  }
  if (!rm_e_mv(s, home, value->lo)) {
    return 0;
  }
  if (s->home_hi[idx] == RM_NONE) {
    return 1;
  }
  hi = rm_pair_hi(s, value);
  return hi != RM_NONE && rm_e_mv(s, s->home_hi[idx], hi);
}

static int rm_pair_store_symbol(RmSel *s, RvValue *v, const RmPair *value) {
  int is_unsigned = 0;
  int width = RV_SLOT;
  int hi;
  if (rv_type_is_float(v->type)) {
    return rm_decline(s, "'%s' is floating point", v->name);
  }
  if (rv_type_is_aggregate(v->type)) {
    int size = rv_type_size(v->type, s->word);
    if (size > RV_SLOT) {
      int dst = rm_new(s);
      return rm_symbol_address(s, v, dst) &&
             rm_copy_bytes(s, dst, value->lo, size, s->copy_align);
    }
  } else {
    width = rv_scalar_width(v->type, s->word, &is_unsigned);
  }
  if (width < RV_SLOT) {
    return rm_store_word_symbol(s, v, rv_store_op(width), value->lo, 0);
  }
  hi = rm_pair_hi(s, value);
  return hi != RM_NONE &&
         rm_store_word_symbol(s, v, RISCV_OP_SW, value->lo, 0) &&
         rm_store_word_symbol(s, v, RISCV_OP_SW, hi, 4);
}

int rm_pair_store_dest(RmSel *s, const IROperand *op, const RmPair *value) {
  RvValue *v;
  int idx;
  if (op->kind == IR_OPERAND_NONE) {
    return 1;
  }
  if (op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) {
    return rm_decline(s, "an instruction writes to an operand of kind %d",
                      (int)op->kind);
  }
  v = rm_value(s, op);
  if (!v) {
    return 0;
  }
  idx = rm_value_index(s, v);
  if (s->home[idx] != RM_NONE) {
    return rm_pair_store_home(s, v, idx, value);
  }
  if (v->kind == RV_VAL_CONST || v->kind == RV_VAL_FUNC ||
      v->kind == RV_VAL_TEMP) {
    return rm_decline(s, "'%s' is not storage and cannot be written",
                      v->name);
  }
  return rm_pair_store_symbol(s, v, value);
}

int rm_pair_canon(RmSel *s, int lo, int bytes, int is_unsigned, RmPair *out) {
  int r = lo;
  RmUpper upper = bytes >= RV_SLOT ? RM_UPPER_ANY
                  : !is_unsigned   ? RM_UPPER_SIGN
                  : bytes < 4      ? RM_UPPER_ZERO_SIGN
                                   : RM_UPPER_ZERO;
  if (bytes < 4) {
    r = rm_new(s);
    if (!rm_e_ext(s, r, lo, bytes, is_unsigned)) {
      return 0;
    }
  }
  *out = rm_pair_implied(r, upper);
  return 1;
}

int rm_pair_truth(RmSel *s, const RmPair *v, int *rd) {
  int t = v->lo;
  *rd = rm_new(s);
  if (v->kind == RM_HI_REG) {
    t = rm_new(s);
    if (!rm_e_op(s, RISCV_OP_OR, t, v->lo, v->hi)) {
      return 0;
    }
  }
  return rm_e_op(s, RISCV_OP_SLTU, *rd, RISCV_ZERO, t);
}

static int rm_pair_access_ok(RmSel *s, const IRInstruction *in, int size,
                             const char *what) {
  if (in->is_float) {
    return rm_decline(s, "a floating-point %s", what);
  }
  if (in->is_volatile && size != 1 && size != 2 && size != 4 && size != 8) {
    return rm_decline(s, "a volatile %s of %d bytes is not a scalar access",
                      what, size);
  }
  return 1;
}

static int rm_pair_load_parts(RmSel *s, const IRInstruction *in, int base,
                              int size, RmPair *out) {
  int alignment = rm_access_alignment(s, in);
  int lo = rm_new(s);
  int hi;
  if (!rm_load_bytes(s, lo, base, 0, size < 4 ? size : 4, alignment)) {
    return 0;
  }
  if (size <= 4) {
    *out = rm_pair_implied(lo, RM_UPPER_ZERO_SIGN);
    return 1;
  }
  hi = rm_new(s);
  *out = rm_pair_full(lo, hi);
  return rm_load_bytes(s, hi, base, 4, size - 4, alignment);
}

static int rm_pair_load_value(RmSel *s, const IRInstruction *in, int base,
                              int size, RmPair *out) {
  int lo = rm_new(s);
  int hi;
  if (size == RV_SLOT) {
    hi = rm_new(s);
    *out = rm_pair_full(lo, hi);
    if (!rm_e_load(s, RISCV_OP_LW, lo, base, 0)) {
      return 0;
    }
    rm_mark_volatile(s, in);
    rm_mark_aligned(s, in);
    if (!rm_e_load(s, RISCV_OP_LW, hi, base, 4)) {
      return 0;
    }
    rm_mark_volatile(s, in);
    rm_mark_aligned(s, in);
    return 1;
  }
  if (size == 1 || size == 2 || size == 4) {
    *out = rm_pair_implied(lo, in->is_unsigned
                                   ? (size < 4 ? RM_UPPER_ZERO_SIGN
                                               : RM_UPPER_ZERO)
                                   : RM_UPPER_SIGN);
    if (!rm_e_load(s, rv_load_op_w(size, in->is_unsigned, 4), lo, base, 0)) {
      return 0;
    }
    rm_mark_volatile(s, in);
    return 1;
  }
  return rm_pair_load_parts(s, in, base, size, out);
}

int rm_pair_sel_load(RmSel *s, const IRInstruction *in) {
  int size = rm_access_size(s, in);
  int base;
  RmPair value;
  if (!size || !rm_pair_access_ok(s, in, size, "load")) {
    return 0;
  }
  if (rm_loads_literal_chars(s, in, size)) {
    value = rm_pair_implied(rm_new(s), RM_UPPER_ZERO);
    return rm_string(s, &in->lhs, 1, value.lo) &&
           rm_pair_store_dest(s, &in->dest, &value);
  }
  if (!rm_operand_address(s, &in->lhs, &base)) {
    return 0;
  }
  if (size > RV_SLOT) {
    value = rm_pair_implied(base, RM_UPPER_ZERO);
    return rm_pair_store_dest(s, &in->dest, &value);
  }
  return rm_pair_load_value(s, in, base, size, &value) &&
         rm_pair_store_dest(s, &in->dest, &value);
}

static int rm_pair_store_value(RmSel *s, const IRInstruction *in,
                               const RmPair *x, int base, int size) {
  int hi;
  if (size != RV_SLOT) {
    if (!rm_e_store(s, rv_store_op(size), x->lo, base, 0)) {
      return 0;
    }
    rm_mark_volatile(s, in);
    return 1;
  }
  hi = rm_pair_hi(s, x);
  if (hi == RM_NONE || !rm_e_store(s, RISCV_OP_SW, x->lo, base, 0)) {
    return 0;
  }
  rm_mark_volatile(s, in);
  rm_mark_aligned(s, in);
  if (!rm_e_store(s, RISCV_OP_SW, hi, base, 4)) {
    return 0;
  }
  rm_mark_volatile(s, in);
  rm_mark_aligned(s, in);
  return 1;
}

int rm_pair_sel_store(RmSel *s, const IRInstruction *in) {
  int size = rm_access_size(s, in);
  int base;
  int src;
  RmPair x;
  if (!size || !rm_pair_access_ok(s, in, size, "store")) {
    return 0;
  }
  if (in->lhs.kind == IR_OPERAND_FLOAT) {
    return rm_decline(s, "a floating-point store");
  }
  if (size != 1 && size != 2 && size != 4 && size != 8) {
    return rm_operand_address(s, &in->lhs, &src) &&
           rm_operand_address(s, &in->dest, &base) &&
           rm_copy_bytes(s, base, src, size,
                         rv_copy_alignment(&s->f, &in->lhs, &in->dest));
  }
  return rm_pair_use(s, &in->lhs, &x) &&
         rm_operand_address(s, &in->dest, &base) &&
         rm_pair_store_value(s, in, &x, base, size);
}

int rm_pair_sel_assign(RmSel *s, const IRInstruction *in) {
  int bytes = 0;
  RmPair x;
  if (rv_operand_is_aggregate(&s->f, &in->dest, &bytes) && bytes > RV_SLOT) {
    return rm_assign_wide(s, in, bytes);
  }
  if (rv_assign_takes_chars(&s->f, in)) {
    x = rm_pair_implied(rm_new(s), RM_UPPER_ZERO);
    return rm_string(s, &in->lhs, 1, x.lo) &&
           rm_pair_store_dest(s, &in->dest, &x);
  }
  return rm_pair_use(s, &in->lhs, &x) && rm_pair_store_dest(s, &in->dest, &x);
}

static int rm_pair_nonzero_branch(RmSel *s, const RmPair *x, int label) {
  int t = x->lo;
  if (x->kind == RM_HI_REG) {
    t = rm_new(s);
    if (!rm_e_op(s, RISCV_OP_OR, t, x->lo, x->hi)) {
      return 0;
    }
  }
  return rm_e_branch(s, RISCV_OP_BEQ, t, RISCV_ZERO, label);
}

int rm_pair_sel_branch(RmSel *s, const IRInstruction *in) {
  int label = rm_ir_label(s, in->text);
  RmPair x;
  RmPair y;
  if (rm_check_proven(s, in)) {
    return 1;
  }
  if (label == RM_NONE || !rm_pair_use(s, &in->lhs, &x)) {
    return 0;
  }
  if (in->op == IR_OP_BRANCH_ZERO) {
    return rm_pair_nonzero_branch(s, &x, label);
  }
  return rm_pair_use(s, &in->rhs, &y) &&
         rm_pair_branch_if_false(s, "!=", 0, &x, &y, label);
}

static int rm_pair_return_scalar(RmSel *s, const IRInstruction *in,
                                 const MtlcType *t, uint32_t *mask) {
  int is_unsigned = 0;
  int width = rv_scalar_width(t, s->word, &is_unsigned);
  RmPair x;
  RmPair c;
  int hi;
  if (rv_type_is_float(t)) {
    return rm_decline(s, "it returns floating point");
  }
  if (!rm_pair_use(s, &in->lhs, &x)) {
    return 0;
  }
  if (rv_freg_result(s->p, s->f.fn->name) == 64) {
    *mask = 0;
    hi = rm_pair_hi(s, &x);
    return hi != RM_NONE
               ? rm_float_pair_transfer(s, 1, 10, x.lo, hi)
               : rm_decline(s, "a float64 result has no high word");
  }
  if (rv_freg_result(s->p, s->f.fn->name)) {
    *mask = 0;
    return rm_float_transfer(s, 1, 32, 10, x.lo);
  }
  if (width < RV_SLOT) {
    *mask = 1u << RISCV_A0;
    return rm_pair_canon(s, x.lo, width, is_unsigned, &c) &&
           rm_e_mv(s, RISCV_A0, c.lo);
  }
  *mask = (1u << RISCV_A0) | (1u << RISCV_A1);
  hi = rm_pair_hi(s, &x);
  return hi != RM_NONE && rm_e_mv(s, RISCV_A0, x.lo) &&
         rm_e_mv(s, RISCV_A1, hi);
}

static int rm_pair_return_aggregate(RmSel *s, const IRInstruction *in,
                                    const MtlcType *t, uint32_t *mask) {
  int w = s->word;
  int addr;
  RmPair x;
  int hi;
  if (s->sret != RM_NONE) {
    *mask = 1u << RISCV_A0;
    return rm_operand_address(s, &in->lhs, &addr) &&
           rm_copy_bytes(s, s->sret, addr, rv_type_size(t, w),
                         rv_operand_is_aggregate(&s->f, &in->lhs, NULL)
                             ? rv_type_alignment(t, w)
                             : 0) &&
           rm_e_mv(s, RISCV_A0, s->sret);
  }
  *mask = (1u << RISCV_A0) | (1u << RISCV_A1);
  if (!rm_pair_use(s, &in->lhs, &x)) {
    return 0;
  }
  hi = rm_pair_hi(s, &x);
  return hi != RM_NONE && rm_e_mv(s, RISCV_A0, x.lo) &&
         rm_e_mv(s, RISCV_A1, hi);
}

int rm_pair_sel_return(RmSel *s, const IRInstruction *in) {
  const MtlcType *t = s->f.return_type;
  uint32_t mask = 0;
  RmInst *ret;
  int ok = 1;
  if (in->lhs.kind != IR_OPERAND_NONE && !rm_result_dead(s->p, s->info)) {
    ok = rv_type_is_aggregate(t) ? rm_pair_return_aggregate(s, in, t, &mask)
                                 : rm_pair_return_scalar(s, in, t, &mask);
  }
  if (!ok) {
    return 0;
  }
  ret = rm_push(s->m, RM_RET);
  if (!ret) {
    return rm_ok(s);
  }
  ret->use_mask = mask;
  if (in->lhs.kind != IR_OPERAND_NONE && !rm_result_dead(s->p, s->info) &&
      rv_freg_result(s->p, s->f.fn->name)) {
    ret->fmask = 1u << 10;
  }
  return 1;
}
