#include "codegen/binary/riscv_ir_internal.h"

static int rv_pair_imm(RvFunc *f, int lo, int hi, int64_t value) {
  uint64_t bits = (uint64_t)value;
  if (!riscv_emit_load_imm(f->e, lo, (int64_t)(int32_t)(uint32_t)bits)) {
    return 0;
  }
  return hi == RV_NO_REG ||
         riscv_emit_load_imm(f->e, hi,
                             (int64_t)(int32_t)(uint32_t)(bits >> 32));
}

int rv_pair_high(RvFunc *f, int lo, int hi, int is_unsigned) {
  if (hi == RV_NO_REG) {
    return 1;
  }
  if (is_unsigned) {
    return riscv_emit_i(f->e, RISCV_OP_ADDI, hi, RISCV_ZERO, 0);
  }
  return riscv_emit_i(f->e, RISCV_OP_SRAI, hi, lo, 31);
}

int rv_pair_canon(RvFunc *f, int lo, int hi, int bytes, int is_unsigned) {
  int shift = 32 - bytes * 8;
  if (bytes == 1 && is_unsigned) {
    if (!riscv_emit_i(f->e, RISCV_OP_ANDI, lo, lo, 255)) {
      return 0;
    }
  } else if (bytes < 4 &&
             (!riscv_emit_i(f->e, RISCV_OP_SLLI, lo, lo, shift) ||
              !riscv_emit_i(f->e,
                            is_unsigned ? RISCV_OP_SRLI : RISCV_OP_SRAI, lo,
                            lo, shift))) {
    return 0;
  }
  return rv_pair_high(f, lo, hi, is_unsigned);
}

int rv_pair_truth(RvFunc *f, int lo, int hi, int rd) {
  return riscv_emit_r(f->e, RISCV_OP_OR, rd, lo, hi) &&
         riscv_emit_r(f->e, RISCV_OP_SLTU, rd, RISCV_ZERO, rd);
}

static int rv_word_at(RvFunc *f, const RvValue *v, RiscvOp op, int rd,
                      int addend) {
  if (v->kind == RV_VAL_GLOBAL) {
    return riscv_emit_symbol_load(f->e, op, rd, rv_link_name(v->symbol),
                                  addend);
  }
  return riscv_emit_load(f->e, op, rd, RISCV_S0, v->offset + addend);
}

static int rv_two_words(RvFunc *f, const RvValue *v, int lo, int hi) {
  return rv_word_at(f, v, RISCV_OP_LW, lo, 0) &&
         (hi == RV_NO_REG || rv_word_at(f, v, RISCV_OP_LW, hi, 4));
}

static int rv_pair_load_symbol(RvFunc *f, RvValue *v, int lo, int hi) {
  int is_unsigned = 0;
  int width;
  if (rv_type_is_float(v->type)) {
    return rv_fail(f, "'%s' is floating point, which RV32IM cannot lower",
                   v->name);
  }
  if (rv_type_is_aggregate(v->type)) {
    if (rv_type_size(v->type, f->p->word) > RV_SLOT) {
      return rv_symbol_address(f, v, lo) && rv_pair_high(f, lo, hi, 1);
    }
    return rv_two_words(f, v, lo, hi);
  }
  width = rv_scalar_width(v->type, f->p->word, &is_unsigned);
  if (width == RV_SLOT) {
    return rv_two_words(f, v, lo, hi);
  }
  return rv_word_at(f, v, rv_load_op_w(width, is_unsigned, f->p->word), lo,
                    0) &&
         rv_pair_high(f, lo, hi, is_unsigned);
}

int rv_pair_load(RvFunc *f, const IROperand *op, int lo, int hi) {
  RvValue *v;
  switch (op->kind) {
  case IR_OPERAND_INT:
    return rv_pair_imm(f, lo, hi, op->int_value);
  case IR_OPERAND_TEMP:
  case IR_OPERAND_SYMBOL:
    break;
  case IR_OPERAND_FLOAT:
    return rv_fail(f, "a floating-point constant cannot be lowered on RV32IM");
  case IR_OPERAND_STRING:
    return rv_string_literal(f, op, 0, lo) && rv_pair_high(f, lo, hi, 1);
  default:
    return rv_fail(f, "an operand of kind %d has no value", (int)op->kind);
  }
  v = rv_operand_value(f, op);
  if (!v) {
    return 0;
  }
  if (v->home) {
    return rv_pair_home_load(f, v, lo, hi);
  }
  switch (v->kind) {
  case RV_VAL_TEMP:
    return riscv_emit_load(f->e, RISCV_OP_LW, lo, RISCV_S0, v->offset) &&
           (hi == RV_NO_REG ||
            riscv_emit_load(f->e, RISCV_OP_LW, hi, RISCV_S0, v->offset + 4));
  case RV_VAL_CONST:
    return rv_pair_imm(f, lo, hi, v->symbol->const_value);
  case RV_VAL_FUNC:
    return rv_symbol_address(f, v, lo) && rv_pair_high(f, lo, hi, 1);
  default:
    return rv_pair_load_symbol(f, v, lo, hi);
  }
}

static int rv_store_base(int lo, int hi) {
  if (lo != RV_P && hi != RV_P) {
    return RV_P;
  }
  return lo != RV_Q && hi != RV_Q ? RV_Q : RV_AUX;
}

static int rv_word_to(RvFunc *f, const RvValue *v, RiscvOp op, int rs,
                      int addend, int base) {
  if (v->kind == RV_VAL_GLOBAL) {
    return riscv_emit_symbol_store(f->e, op, rs, base, rv_link_name(v->symbol),
                                   addend);
  }
  return riscv_emit_store(f->e, op, rs, RISCV_S0, v->offset + addend);
}

static int rv_pair_store_wide(RvFunc *f, RvValue *v, int lo) {
  int size = rv_type_size(v->type, f->p->word);
  if (lo != RV_Q && !riscv_emit_i(f->e, RISCV_OP_ADDI, RV_Q, lo, 0)) {
    return 0;
  }
  return rv_symbol_address(f, v, RV_P) && rv_copy(f, size, 0);
}

static int rv_pair_store_symbol(RvFunc *f, RvValue *v, int lo, int hi) {
  int is_unsigned = 0;
  int width = RV_SLOT;
  int base = rv_store_base(lo, hi);
  if (rv_type_is_float(v->type)) {
    return rv_fail(f, "'%s' is floating point, which RV32IM cannot lower",
                   v->name);
  }
  if (rv_type_is_aggregate(v->type)) {
    if (rv_type_size(v->type, f->p->word) > RV_SLOT) {
      return rv_pair_store_wide(f, v, lo);
    }
  } else {
    width = rv_scalar_width(v->type, f->p->word, &is_unsigned);
  }
  if (width < RV_SLOT) {
    return rv_word_to(f, v, rv_store_op(width), lo, 0, base);
  }
  return rv_word_to(f, v, RISCV_OP_SW, lo, 0, base) &&
         rv_word_to(f, v, RISCV_OP_SW, hi, 4, base);
}

int rv_pair_store(RvFunc *f, const IROperand *op, int lo, int hi) {
  RvValue *v;
  if (op->kind == IR_OPERAND_NONE) {
    return 1;
  }
  if (op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) {
    return rv_fail(f, "an instruction writes to an operand of kind %d",
                   (int)op->kind);
  }
  v = rv_operand_value(f, op);
  if (!v) {
    return 0;
  }
  if (v->home) {
    return rv_pair_home_store(f, v, lo, hi);
  }
  switch (v->kind) {
  case RV_VAL_TEMP:
    return riscv_emit_store(f->e, RISCV_OP_SW, lo, RISCV_S0, v->offset) &&
           riscv_emit_store(f->e, RISCV_OP_SW, hi, RISCV_S0, v->offset + 4);
  case RV_VAL_CONST:
  case RV_VAL_FUNC:
    return rv_fail(f, "'%s' is not storage and cannot be written", v->name);
  default:
    return rv_pair_store_symbol(f, v, lo, hi);
  }
}

static const RvLowering rv_pair_table = {
    rv_pair_lower_binary, rv_pair_lower_unary,  rv_pair_lower_cast,
    rv_pair_lower_select, rv_pair_lower_load,   rv_pair_lower_store,
    rv_pair_lower_assign, rv_pair_lower_branch, rv_pair_lower_return,
    rv_pair_lower_call,   rv_pair_try_fuse};

const RvLowering *rv_pair_lowering(void) { return &rv_pair_table; }
