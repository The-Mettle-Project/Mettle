#include "codegen/binary/riscv_ir_internal.h"

RvValue *rv_operand_value(RvFunc *f, const IROperand *op) {
  RvValue *v = rv_value(f, op->name);
  if (!v) {
    rv_fail(f, "'%s' has no storage", op->name ? op->name : "?");
  }
  return v;
}

int rv_assign_takes_chars(RvFunc *f, const IRInstruction *in) {
  RvValue *v;
  if (in->lhs.kind != IR_OPERAND_STRING) {
    return 0;
  }
  if (in->value_type && rv_type_is_cstring(in->value_type)) {
    return 1;
  }
  if ((in->dest.kind != IR_OPERAND_SYMBOL &&
       in->dest.kind != IR_OPERAND_TEMP) ||
      !in->dest.name) {
    return 0;
  }
  v = rv_value(f, in->dest.name);
  return v && rv_type_is_cstring(v->type);
}

int rv_value_is_slot(const RvValue *v) {
  return v->kind == RV_VAL_TEMP || v->kind == RV_VAL_LOCAL ||
         v->kind == RV_VAL_PARAM;
}

static int rv_function_address(RvFunc *f, const RvValue *v, int rd) {
  RvFnInfo *info = rv_find_fn(f->p, v->name);
  if (info && info->label >= 0) {
    return riscv_emit_label_address(f->e, rd, info->label);
  }
  return riscv_emit_symbol_address(
      f->e, rd, v->symbol ? rv_link_name(v->symbol) : v->name, 0);
}

int rv_operand_is_aggregate(RvFunc *f, const IROperand *op, int *size) {
  RvValue *v;
  if (op->kind != IR_OPERAND_SYMBOL) {
    return 0;
  }
  v = rv_value(f, op->name);
  if (!v || !rv_type_is_aggregate(v->type) ||
      (v->kind != RV_VAL_GLOBAL && !rv_value_is_slot(v))) {
    return 0;
  }
  if (size) {
    *size = rv_type_size(v->type, f->p->word);
  }
  return 1;
}

int rv_symbol_address(RvFunc *f, const RvValue *v, int rd) {
  if (v->home) {
    return rv_fail(f, "'%s' lives in a register and has no address",
                   v->name);
  }
  switch (v->kind) {
  case RV_VAL_LOCAL:
  case RV_VAL_PARAM:
    return rv_slot_address(f, rd, v->offset);
  case RV_VAL_GLOBAL:
    return riscv_emit_symbol_address(f->e, rd, rv_link_name(v->symbol), 0);
  case RV_VAL_FUNC:
    return rv_function_address(f, v, rd);
  default:
    return rv_fail(f, "cannot take the address of '%s'", v->name);
  }
}

int rv_operand_address(RvFunc *f, const IROperand *op, int rd) {
  if (rv_operand_is_aggregate(f, op, NULL)) {
    RvValue *v = rv_value(f, op->name);
    return rv_symbol_address(f, v, rd);
  }
  return rv_load_operand(f, op, rd);
}

static int rv_reject_float(RvFunc *f, const RvValue *v) {
  return rv_fail(f, "'%s' is floating point, which RV64IM cannot lower",
                 v->name);
}

static int rv_load_symbol(RvFunc *f, RvValue *v, int rd) {
  int is_unsigned = 0;
  int width;
  if (rv_type_is_float(v->type)) {
    return rv_reject_float(f, v);
  }
  if (rv_type_is_aggregate(v->type)) {
    if (rv_type_size(v->type, f->p->word) > f->p->word) {
      return rv_symbol_address(f, v, rd);
    }
    width = f->p->word;
  } else {
    width = rv_scalar_width(v->type, f->p->word, &is_unsigned);
  }
  if (v->kind == RV_VAL_GLOBAL) {
    return riscv_emit_symbol_load(f->e, rv_load_op(width, is_unsigned), rd,
                                  rv_link_name(v->symbol), 0);
  }
  return riscv_emit_load(f->e, rv_load_op(width, is_unsigned), rd,
                         RISCV_S0, v->offset);
}

int rv_load_operand(RvFunc *f, const IROperand *op, int rd) {
  RvValue *v;
  if (rv_split(f->p)) {
    return rv_pair_load(f, op, rd, RV_NO_REG);
  }
  switch (op->kind) {
  case IR_OPERAND_INT:
    return riscv_emit_load_imm(f->e, rd, op->int_value);
  case IR_OPERAND_TEMP:
  case IR_OPERAND_SYMBOL:
    break;
  case IR_OPERAND_FLOAT:
    return rv_fail(f, "a floating-point constant cannot be lowered on RV64IM");
  case IR_OPERAND_STRING:
    return rv_string_literal(f, op, 0, rd);
  default:
    return rv_fail(f, "an operand of kind %d has no value", (int)op->kind);
  }
  v = rv_operand_value(f, op);
  if (!v) {
    return 0;
  }
  if (v->home) {
    return rv_move(f, rd, v->home);
  }
  switch (v->kind) {
  case RV_VAL_TEMP:
    return riscv_emit_load(f->e, rv_word_load(f), rd, RISCV_S0, v->offset);
  case RV_VAL_CONST:
    return riscv_emit_load_imm(f->e, rd, v->symbol->const_value);
  case RV_VAL_FUNC:
    return rv_function_address(f, v, rd);
  default:
    return rv_load_symbol(f, v, rd);
  }
}

static int rv_store_wide(RvFunc *f, RvValue *v, int rs) {
  int size = rv_type_size(v->type, f->p->word);
  if (rs != RV_Q && !riscv_emit_i(f->e, RISCV_OP_ADDI, RV_Q, rs, 0)) {
    return 0;
  }
  return rv_symbol_address(f, v, RV_P) && rv_copy(f, size, 0);
}

static int rv_store_symbol(RvFunc *f, RvValue *v, int rs) {
  int is_unsigned = 0;
  int width;
  if (rv_type_is_float(v->type)) {
    return rv_reject_float(f, v);
  }
  if (rv_type_is_aggregate(v->type)) {
    if (rv_type_size(v->type, f->p->word) > f->p->word) {
      return rv_store_wide(f, v, rs);
    }
    width = f->p->word;
  } else {
    width = rv_scalar_width(v->type, f->p->word, &is_unsigned);
  }
  if (v->kind == RV_VAL_GLOBAL) {
    return riscv_emit_symbol_store(f->e, rv_store_op(width), rs,
                                   rs == RV_P ? RV_Q : RV_P,
                                   rv_link_name(v->symbol), 0);
  }
  return riscv_emit_store(f->e, rv_store_op(width), rs, RISCV_S0, v->offset);
}

int rv_store_dest(RvFunc *f, const IROperand *op, int rs) {
  RvValue *v;
  if (op->kind == IR_OPERAND_NONE) {
    return 1;
  }
  if (rv_split(f->p)) {
    return rv_pair_store(f, op, rs, RISCV_ZERO);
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
    return rv_home_store(f, v, rs);
  }
  switch (v->kind) {
  case RV_VAL_TEMP:
    return riscv_emit_store(f->e, rv_word_store(f), rs, RISCV_S0, v->offset);
  case RV_VAL_CONST:
  case RV_VAL_FUNC:
    return rv_fail(f, "'%s' is not storage and cannot be written", v->name);
  default:
    return rv_store_symbol(f, v, rs);
  }
}
