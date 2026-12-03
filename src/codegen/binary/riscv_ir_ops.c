#include "codegen/binary/riscv_ir_internal.h"

#include <string.h>

typedef struct {
  int width;
  int type_unsigned;
  int op_unsigned;
  int narrow32;
} RvShape;

static int rv_fits12(long long v) { return v >= -2048 && v <= 2047; }

static int rv_is_compare(const char *op) {
  return strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 ||
         strcmp(op, ">") == 0 || strcmp(op, ">=") == 0 ||
         strcmp(op, "==") == 0 || strcmp(op, "!=") == 0;
}

static RvShape rv_shape(RvFunc *f, const IRInstruction *in) {
  RvShape s;
  s.type_unsigned = 0;
  s.width = f->p->word;
  if (in->value_type && !rv_type_is_aggregate(in->value_type)) {
    s.width = rv_scalar_width(in->value_type, f->p->word, &s.type_unsigned);
  }
  s.op_unsigned = in->is_unsigned != 0;
  s.narrow32 = s.width == 4 && f->p->xlen == 64;
  return s;
}

static RiscvOp rv_pick(int narrow32, RiscvOp wide, RiscvOp w32) {
  return narrow32 ? w32 : wide;
}

static RiscvOp rv_register_op(const char *op, const RvShape *s) {
  int n = s->narrow32;
  int u = s->op_unsigned;
  switch (op[0]) {
  case '+':
    return rv_pick(n, RISCV_OP_ADD, RISCV_OP_ADDW);
  case '-':
    return rv_pick(n, RISCV_OP_SUB, RISCV_OP_SUBW);
  case '*':
    return rv_pick(n, RISCV_OP_MUL, RISCV_OP_MULW);
  case '/':
    return u ? rv_pick(n, RISCV_OP_DIVU, RISCV_OP_DIVUW)
             : rv_pick(n, RISCV_OP_DIV, RISCV_OP_DIVW);
  case '%':
    return u ? rv_pick(n, RISCV_OP_REMU, RISCV_OP_REMUW)
             : rv_pick(n, RISCV_OP_REM, RISCV_OP_REMW);
  case '&':
    return RISCV_OP_AND;
  case '|':
    return RISCV_OP_OR;
  case '^':
    return RISCV_OP_XOR;
  case '<':
    return rv_pick(n, RISCV_OP_SLL, RISCV_OP_SLLW);
  case '>':
    return u ? rv_pick(n, RISCV_OP_SRL, RISCV_OP_SRLW)
             : rv_pick(n, RISCV_OP_SRA, RISCV_OP_SRAW);
  default:
    return RISCV_OP_INVALID;
  }
}

static int rv_known_arith(const char *op) {
  static const char *const ops[] = {"+", "-", "*", "/", "%", "&",
                                    "|", "^", "<<", ">>"};
  size_t i;
  for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
    if (strcmp(op, ops[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

static RiscvOp rv_immediate_op(const char *op, const RvShape *s, long long v,
                               int xlen, long long *imm) {
  int n = s->narrow32;
  int bits = n ? 32 : xlen;
  *imm = v;
  switch (op[0]) {
  case '+':
    return rv_fits12(v) ? rv_pick(n, RISCV_OP_ADDI, RISCV_OP_ADDIW)
                        : RISCV_OP_INVALID;
  case '-':
    if (v < -2047 || v > 2048) {
      return RISCV_OP_INVALID;
    }
    *imm = -v;
    return rv_pick(n, RISCV_OP_ADDI, RISCV_OP_ADDIW);
  case '&':
    return rv_fits12(v) ? RISCV_OP_ANDI : RISCV_OP_INVALID;
  case '|':
    return rv_fits12(v) ? RISCV_OP_ORI : RISCV_OP_INVALID;
  case '^':
    return rv_fits12(v) ? RISCV_OP_XORI : RISCV_OP_INVALID;
  case '<':
    *imm = v & (bits - 1);
    return rv_pick(n, RISCV_OP_SLLI, RISCV_OP_SLLIW);
  case '>':
    *imm = v & (bits - 1);
    return s->op_unsigned ? rv_pick(n, RISCV_OP_SRLI, RISCV_OP_SRLIW)
                          : rv_pick(n, RISCV_OP_SRAI, RISCV_OP_SRAIW);
  default:
    return RISCV_OP_INVALID;
  }
}

static int rv_needs_operand_canon(const char *op, const RvShape *s) {
  return s->width < 4 &&
         (op[0] == '/' || op[0] == '%' || strcmp(op, ">>") == 0);
}

static int rv_finish_result(RvFunc *f, const char *op, const RvShape *s,
                            int rd) {
  int w_signed;
  if (s->width >= f->p->word) {
    return 1;
  }
  w_signed = s->narrow32 && !s->type_unsigned && op[0] != '&' &&
             op[0] != '|' && op[0] != '^';
  if (w_signed) {
    return 1;
  }
  return rv_canonicalize(f, rd, rd, s->width, s->type_unsigned);
}

static int rv_canon_operand(RvFunc *f, int scratch, int *reg,
                            const RvShape *s) {
  if (!rv_canonicalize(f, scratch, *reg, s->width, s->op_unsigned)) {
    return 0;
  }
  *reg = scratch;
  return 1;
}

static int rv_arith(RvFunc *f, const IRInstruction *in, const RvShape *s) {
  const char *op = in->text;
  long long imm = 0;
  RiscvOp code = RISCV_OP_INVALID;
  int canon = rv_needs_operand_canon(op, s);
  int rd = rv_result_reg(f, in, RV_X);
  int a;
  int b;
  if (!rv_use(f, &in->lhs, RV_X, &a) ||
      (canon && !rv_canon_operand(f, RV_X, &a, s))) {
    return 0;
  }
  if (in->rhs.kind == IR_OPERAND_INT) {
    code = rv_immediate_op(op, s, in->rhs.int_value, f->p->xlen, &imm);
  }
  if (code != RISCV_OP_INVALID) {
    if (!riscv_emit_i(f->e, code, rd, a, imm)) {
      return 0;
    }
  } else {
    if (!rv_use(f, &in->rhs, RV_Y, &b) ||
        (canon && op[0] != '>' && !rv_canon_operand(f, RV_Y, &b, s))) {
      return 0;
    }
    if (!rv_soft_op(f->p, f->e, rv_register_op(op, s), rd, a, b)) {
      return 0;
    }
  }
  return rv_finish_result(f, op, s, rd) && rv_store_dest(f, &in->dest, rd);
}

static int rv_compare_regs(RvFunc *f, const char *op, int is_unsigned, int a,
                           int b, int rd) {
  RiscvOp less = is_unsigned ? RISCV_OP_SLTU : RISCV_OP_SLT;
  RiscvEmit *e = f->e;
  if (strcmp(op, "<") == 0) {
    return riscv_emit_r(e, less, rd, a, b);
  }
  if (strcmp(op, ">") == 0) {
    return riscv_emit_r(e, less, rd, b, a);
  }
  if (strcmp(op, "<=") == 0) {
    return riscv_emit_r(e, less, rd, b, a) &&
           riscv_emit_i(e, RISCV_OP_XORI, rd, rd, 1);
  }
  if (strcmp(op, ">=") == 0) {
    return riscv_emit_r(e, less, rd, a, b) &&
           riscv_emit_i(e, RISCV_OP_XORI, rd, rd, 1);
  }
  if (!riscv_emit_r(e, RISCV_OP_XOR, rd, a, b)) {
    return 0;
  }
  if (strcmp(op, "==") == 0) {
    return riscv_emit_i(e, RISCV_OP_SLTIU, rd, rd, 1);
  }
  return riscv_emit_r(e, RISCV_OP_SLTU, rd, RISCV_ZERO, rd);
}

int rv_compare_value(RvFunc *f, const char *op, int is_unsigned,
                     const IROperand *a, const IROperand *b, int rd) {
  if (!rv_is_compare(op)) {
    return rv_fail(f, "'%s' is not a comparison", op);
  }
  int x;
  int y;
  return rv_use(f, a, RV_X, &x) && rv_use(f, b, RV_Y, &y) &&
         rv_compare_regs(f, op, is_unsigned, x, y, rd);
}

static int rv_logical(RvFunc *f, const IRInstruction *in) {
  RiscvOp join = in->text[0] == '&' ? RISCV_OP_AND : RISCV_OP_OR;
  int rd = rv_result_reg(f, in, RV_X);
  int a;
  int b;
  return rv_use(f, &in->lhs, RV_X, &a) && rv_use(f, &in->rhs, RV_Y, &b) &&
         riscv_emit_r(f->e, RISCV_OP_SLTU, RV_X, RISCV_ZERO, a) &&
         riscv_emit_r(f->e, RISCV_OP_SLTU, RV_Y, RISCV_ZERO, b) &&
         riscv_emit_r(f->e, join, rd, RV_X, RV_Y) &&
         rv_store_dest(f, &in->dest, rd);
}

int rv_lower_binary(RvFunc *f, const IRInstruction *in) {
  RvShape s;
  const char *op = in->text;
  if (in->is_float) {
    return rv_fail(f, "floating-point '%s' cannot be lowered on RV64IM",
                   op ? op : "?");
  }
  if (!op) {
    return rv_fail(f, "a binary operation has no operator");
  }
  if (rv_is_compare(op)) {
    int rd = rv_result_reg(f, in, RV_X);
    return rv_compare_value(f, op, in->is_unsigned, &in->lhs, &in->rhs, rd) &&
           rv_store_dest(f, &in->dest, rd);
  }
  if (strcmp(op, "&&") == 0 || strcmp(op, "||") == 0) {
    return rv_logical(f, in);
  }
  if (!rv_known_arith(op)) {
    return rv_fail(f, "binary operator '%s' has no RISC-V lowering", op);
  }
  s = rv_shape(f, in);
  return rv_arith(f, in, &s);
}

int rv_lower_unary(RvFunc *f, const IRInstruction *in) {
  const char *op = in->text ? in->text : "?";
  RvShape s = rv_shape(f, in);
  int rd = rv_result_reg(f, in, RV_X);
  int a;
  int ok;
  if (in->is_float) {
    return rv_fail(f, "floating-point unary '%s' cannot be lowered on RV64IM",
                   op);
  }
  if (!rv_use(f, &in->lhs, RV_X, &a)) {
    return 0;
  }
  if (strcmp(op, "-") == 0) {
    ok = riscv_emit_r(f->e, rv_pick(s.narrow32, RISCV_OP_SUB, RISCV_OP_SUBW),
                      rd, RISCV_ZERO, a) &&
         rv_finish_result(f, op, &s, rd);
  } else if (strcmp(op, "~") == 0) {
    ok = riscv_emit_i(f->e, RISCV_OP_XORI, rd, a, -1) &&
         rv_finish_result(f, "^", &s, rd);
  } else if (strcmp(op, "!") == 0) {
    ok = riscv_emit_i(f->e, RISCV_OP_SLTIU, rd, a, 1);
  } else {
    return rv_fail(f, "unary operator '%s' has no RISC-V lowering", op);
  }
  return ok && rv_store_dest(f, &in->dest, rd);
}

static const MtlcType *rv_cast_target(RvFunc *f, const IRInstruction *in) {
  const MtlcType *named = rv_lookup_type(f->p, in->text);
  return named ? named : in->value_type;
}

static int rv_cast_into(RvFunc *f, int rd, int a, const MtlcType *t) {
  int is_unsigned = 0;
  int width;
  if (!t || rv_type_is_aggregate(t)) {
    return rv_move(f, rd, a);
  }
  width = rv_scalar_width(t, f->p->word, &is_unsigned);
  if (width >= f->p->word) {
    return rv_move(f, rd, a);
  }
  return rv_canonicalize(f, rd, a, width, is_unsigned);
}

int rv_lower_cast(RvFunc *f, const IRInstruction *in) {
  const MtlcType *target = rv_cast_target(f, in);
  const char *text = in->text ? in->text : "?";
  int rd;
  int a;
  if (in->is_float || rv_type_is_float(target)) {
    return rv_fail(f, "a floating-point cast to '%s' cannot be lowered on "
                      "RV64IM",
                   text);
  }
  if (!target && !strchr(text, '*')) {
    return rv_fail(f, "a cast targets '%s', which is not a known type", text);
  }
  rd = rv_result_reg(f, in, RV_X);
  if (!rv_use(f, &in->lhs, RV_X, &a)) {
    return 0;
  }
  if (target && target->kind == MTLC_TYPE_BOOL) {
    if (!riscv_emit_r(f->e, RISCV_OP_SLTU, rd, RISCV_ZERO, a)) {
      return 0;
    }
  } else if (!rv_cast_into(f, rd, a, strchr(text, '*') ? NULL : target)) {
    return 0;
  }
  return rv_store_dest(f, &in->dest, rd);
}

int rv_lower_select(RvFunc *f, const IRInstruction *in) {
  int other = riscv_new_label(f->e);
  int done = riscv_new_label(f->e);
  int rd = rv_result_reg(f, in, RV_Y);
  int test = RV_X;
  int truth;
  if (in->argument_count < 1) {
    return rv_fail(f, "a select has no alternative value");
  }
  if (in->text && in->argument_count > 1) {
    truth = rv_compare_value(f, in->text, in->is_unsigned, &in->lhs,
                             &in->arguments[1], RV_X);
  } else {
    truth = rv_use(f, &in->lhs, RV_X, &test);
  }
  return truth &&
         riscv_emit_branch(f->e, RISCV_OP_BEQ, test, RISCV_ZERO, other) &&
         rv_load_operand(f, &in->rhs, rd) && riscv_emit_jump(f->e, done) &&
         riscv_bind_label(f->e, other) &&
         rv_load_operand(f, &in->arguments[0], rd) &&
         riscv_bind_label(f->e, done) && rv_store_dest(f, &in->dest, rd);
}

static int rv_branch_if_false(RvFunc *f, const char *op, int is_unsigned,
                              int x, int y, int label) {
  RiscvOp lt = is_unsigned ? RISCV_OP_BLTU : RISCV_OP_BLT;
  RiscvOp ge = is_unsigned ? RISCV_OP_BGEU : RISCV_OP_BGE;
  RiscvEmit *e = f->e;
  if (strcmp(op, "<") == 0) {
    return riscv_emit_branch(e, ge, x, y, label);
  }
  if (strcmp(op, ">") == 0) {
    return riscv_emit_branch(e, ge, y, x, label);
  }
  if (strcmp(op, "<=") == 0) {
    return riscv_emit_branch(e, lt, y, x, label);
  }
  if (strcmp(op, ">=") == 0) {
    return riscv_emit_branch(e, lt, x, y, label);
  }
  if (strcmp(op, "==") == 0) {
    return riscv_emit_branch(e, RISCV_OP_BNE, x, y, label);
  }
  return riscv_emit_branch(e, RISCV_OP_BEQ, x, y, label);
}

int rv_try_fuse_branch(RvFunc *f, const IRInstruction *in,
                       const IRInstruction *next) {
  RvValue *v;
  int label;
  int x;
  int y;
  if (in->op != IR_OP_BINARY || in->is_float || !in->text ||
      !rv_is_compare(in->text) || in->dest.kind != IR_OPERAND_TEMP ||
      next->op != IR_OP_BRANCH_ZERO || next->lhs.kind != IR_OPERAND_TEMP ||
      !in->dest.name || !next->lhs.name ||
      strcmp(in->dest.name, next->lhs.name) != 0) {
    return 0;
  }
  v = rv_value(f, in->dest.name);
  if (!v || v->uses != 2) {
    return 0;
  }
  label = rv_label(f, next->text);
  if (label < 0) {
    return -1;
  }
  if (!rv_use(f, &in->lhs, RV_X, &x) || !rv_use(f, &in->rhs, RV_Y, &y) ||
      !rv_branch_if_false(f, in->text, in->is_unsigned, x, y, label)) {
    return -1;
  }
  return 1;
}
