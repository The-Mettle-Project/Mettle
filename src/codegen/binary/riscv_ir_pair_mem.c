#include "codegen/binary/riscv_ir_internal.h"

static int rv_pair_access_ok(RvFunc *f, const IRInstruction *in, int size,
                             const char *what) {
  if (in->is_float) {
    return rv_fail(f, "a floating-point %s cannot be lowered on RV32IM", what);
  }
  if (in->is_volatile && size != 1 && size != 2 && size != 4 && size != 8) {
    return rv_fail(f, "a volatile %s of %d bytes is not a scalar access", what,
                   size);
  }
  return 1;
}

static int rv_pair_base(RvFunc *f, const IROperand *op, int *base) {
  int pair[2];
  if (rv_operand_is_aggregate(f, op, NULL)) {
    *base = RV_P;
    return rv_symbol_address(f, rv_value(f, op->name), RV_P);
  }
  if (!rv_pair_use(f, op, RV_P, RV_NO_REG, pair)) {
    return 0;
  }
  *base = pair[0];
  return 1;
}

static int rv_load_parts(RvFunc *f, int base, int size, int alignment) {
  int low = size < 4 ? size : 4;
  if (!rv_load_bytes(f, RV_XL, base, 0, low, alignment)) {
    return 0;
  }
  if (size <= 4) {
    return rv_pair_high(f, RV_XL, RV_XH, 1);
  }
  return rv_load_bytes(f, RV_XH, base, 4, size - 4, alignment);
}

int rv_pair_lower_load(RvFunc *f, const IRInstruction *in) {
  int size = rv_access_size(f, in);
  int base;
  int d[2];
  int ok;
  if (!size || !rv_pair_access_ok(f, in, size, "load") ||
      !rv_pair_base(f, &in->lhs, &base)) {
    return 0;
  }
  if (size > RV_SLOT) {
    return rv_pair_store(f, &in->dest, base, RISCV_ZERO);
  }
  rv_pair_result(f, in, RV_XL, RV_XH, d);
  if (size == RV_SLOT) {
    ok = riscv_emit_load(f->e, RISCV_OP_LW, d[0], base, 0) &&
         riscv_emit_load(f->e, RISCV_OP_LW, d[1], base, 4);
  } else if (size == 1 || size == 2 || size == 4) {
    ok = riscv_emit_load(f->e, rv_load_op_w(size, in->is_unsigned, 4), d[0],
                         base, 0) &&
         rv_pair_high(f, d[0], d[1], in->is_unsigned);
  } else {
    d[0] = RV_XL;
    d[1] = RV_XH;
    ok = rv_load_parts(f, base, size, rv_access_alignment(f, in));
  }
  return ok && rv_pair_store(f, &in->dest, d[0], d[1]);
}

int rv_pair_lower_store(RvFunc *f, const IRInstruction *in) {
  int size = rv_access_size(f, in);
  int base;
  int x[2];
  if (!size || !rv_pair_access_ok(f, in, size, "store")) {
    return 0;
  }
  if (in->lhs.kind == IR_OPERAND_FLOAT) {
    return rv_fail(f, "a floating-point store cannot be lowered on RV32IM");
  }
  if (size != 1 && size != 2 && size != 4 && size != 8) {
    return rv_operand_address(f, &in->lhs, RV_Q) &&
           rv_operand_address(f, &in->dest, RV_P) &&
           rv_copy(f, size, rv_copy_alignment(f, &in->lhs, &in->dest));
  }
  if (!rv_pair_use(f, &in->lhs, RV_XL, RV_XH, x) ||
      !rv_pair_base(f, &in->dest, &base)) {
    return 0;
  }
  if (size == RV_SLOT) {
    return riscv_emit_store(f->e, RISCV_OP_SW, x[0], base, 0) &&
           riscv_emit_store(f->e, RISCV_OP_SW, x[1], base, 4);
  }
  return riscv_emit_store(f->e, rv_store_op(size), x[0], base, 0);
}

int rv_pair_lower_assign(RvFunc *f, const IRInstruction *in) {
  int bytes = 0;
  int d[2];
  int x[2];
  if (rv_operand_is_aggregate(f, &in->dest, &bytes) && bytes > RV_SLOT) {
    return rv_assign_wide(f, in, bytes);
  }
  rv_pair_result(f, in, RV_XL, RV_XH, d);
  if (rv_assign_takes_chars(f, in)) {
    return rv_string_literal(f, &in->lhs, 1, d[0]) &&
           rv_pair_high(f, d[0], d[1], 1) &&
           rv_pair_store(f, &in->dest, d[0], d[1]);
  }
  return rv_pair_use(f, &in->lhs, d[0], d[1], x) &&
         rv_pair_store(f, &in->dest, x[0], x[1]);
}

int rv_pair_lower_branch(RvFunc *f, const IRInstruction *in) {
  int label = rv_label(f, in->text);
  int x[2];
  int y[2];
  if (label < 0 || !rv_pair_use(f, &in->lhs, RV_XL, RV_XH, x)) {
    return 0;
  }
  if (in->op == IR_OP_BRANCH_EQ) {
    if (!rv_pair_use(f, &in->rhs, RV_YL, RV_YH, y) ||
        !riscv_emit_r(f->e, RISCV_OP_XOR, RV_XL, x[0], y[0]) ||
        !riscv_emit_r(f->e, RISCV_OP_XOR, RV_XH, x[1], y[1])) {
      return 0;
    }
    x[0] = RV_XL;
    x[1] = RV_XH;
  }
  return riscv_emit_r(f->e, RISCV_OP_OR, RV_XL, x[0], x[1]) &&
         riscv_emit_branch(f->e, RISCV_OP_BEQ, RV_XL, RISCV_ZERO, label);
}

static int rv_pair_return_scalar(RvFunc *f, const IRInstruction *in,
                                 const MtlcType *t) {
  int is_unsigned = 0;
  int width = rv_scalar_width(t, f->p->word, &is_unsigned);
  if (rv_type_is_float(t)) {
    return rv_fail(f, "it returns floating point, which RV32IM cannot lower");
  }
  if (rv_freg_result(f->p, f->fn->name) == 64) {
    return rv_pair_load(f, &in->lhs, RISCV_A0, RISCV_A1) &&
           rv_pair_to_float(f, 10, RISCV_A0, RISCV_A1);
  }
  if (width == RV_SLOT) {
    return rv_pair_load(f, &in->lhs, RISCV_A0, RISCV_A1);
  }
  if (rv_freg_result(f->p, f->fn->name)) {
    return rv_pair_load(f, &in->lhs, RISCV_A0, RV_NO_REG) &&
           riscv_emit_r(f->e, RISCV_OP_FMV_W_X, 10, RISCV_A0, 0);
  }
  return rv_pair_load(f, &in->lhs, RISCV_A0, RV_NO_REG) &&
         rv_pair_canon(f, RISCV_A0, RV_NO_REG, width, is_unsigned);
}

int rv_pair_lower_return(RvFunc *f, const IRInstruction *in) {
  const MtlcType *t = f->return_type;
  int w = f->p->word;
  int ok = 1;
  if (in->lhs.kind == IR_OPERAND_NONE) {
    ok = 1;
  } else if (!rv_type_is_aggregate(t)) {
    ok = rv_pair_return_scalar(f, in, t);
  } else if (f->sret_slot) {
    ok = rv_operand_address(f, &in->lhs, RV_Q) &&
         riscv_emit_load(f->e, RISCV_OP_LW, RV_P, RISCV_S0, f->sret_slot) &&
         rv_copy(f, rv_type_size(t, w),
                 rv_operand_is_aggregate(f, &in->lhs, NULL)
                     ? rv_type_alignment(t, w)
                     : 0) &&
         riscv_emit_load(f->e, RISCV_OP_LW, RISCV_A0, RISCV_S0, f->sret_slot);
  } else {
    ok = rv_pair_load(f, &in->lhs, RISCV_A0, RISCV_A1);
  }
  return ok && riscv_emit_jump(f->e, f->epilogue);
}
