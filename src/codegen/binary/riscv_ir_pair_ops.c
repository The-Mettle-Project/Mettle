#include "codegen/binary/riscv_ir_internal.h"

#include <string.h>

typedef struct {
  int width;
  int type_unsigned;
  int op_unsigned;
} RvPairShape;

static int rv_pair_is_compare(const char *op) {
  return strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 ||
         strcmp(op, ">") == 0 || strcmp(op, ">=") == 0 ||
         strcmp(op, "==") == 0 || strcmp(op, "!=") == 0;
}

static int rv_pair_known(const char *op) {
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

static RvPairShape rv_pair_shape(RvFunc *f, const IRInstruction *in) {
  RvPairShape s;
  s.type_unsigned = 0;
  s.width = RV_SLOT;
  if (in->value_type && !rv_type_is_aggregate(in->value_type)) {
    s.width = rv_scalar_width(in->value_type, f->p->word, &s.type_unsigned);
  }
  s.op_unsigned = in->is_unsigned != 0;
  return s;
}

static int rv_pair_operands(RvFunc *f, const IROperand *a,
                            const IROperand *b) {
  return rv_pair_load(f, a, RV_XL, RV_XH) && rv_pair_load(f, b, RV_YL, RV_YH);
}

static int rv_pair_sources(RvFunc *f, const IROperand *a, const IROperand *b,
                           int *x, int *y) {
  return rv_pair_use(f, a, RV_XL, RV_XH, x) &&
         rv_pair_use(f, b, RV_YL, RV_YH, y);
}

static int rv_pair_less(RvFunc *f, int is_unsigned, int a_lo, int a_hi,
                        int b_lo, int b_hi, int rd) {
  RiscvEmit *e = f->e;
  return riscv_emit_r(e, is_unsigned ? RISCV_OP_SLTU : RISCV_OP_SLT, RV_S1,
                      a_hi, b_hi) &&
         riscv_emit_r(e, RISCV_OP_XOR, RV_S2, a_hi, b_hi) &&
         riscv_emit_i(e, RISCV_OP_SLTIU, RV_S2, RV_S2, 1) &&
         riscv_emit_r(e, RISCV_OP_SLTU, RV_S3, a_lo, b_lo) &&
         riscv_emit_r(e, RISCV_OP_AND, RV_S2, RV_S2, RV_S3) &&
         riscv_emit_r(e, RISCV_OP_OR, rd, RV_S1, RV_S2);
}

static int rv_pair_compare_regs(RvFunc *f, const char *op, int is_unsigned,
                                const int *x, const int *y, int rd) {
  RiscvEmit *e = f->e;
  int swap = strcmp(op, ">") == 0 || strcmp(op, "<=") == 0;
  int invert = strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0;
  if (op[0] == '<' || op[0] == '>') {
    int ok = swap ? rv_pair_less(f, is_unsigned, y[0], y[1], x[0], x[1], rd)
                  : rv_pair_less(f, is_unsigned, x[0], x[1], y[0], y[1], rd);
    return ok && (!invert || riscv_emit_i(e, RISCV_OP_XORI, rd, rd, 1));
  }
  if (!riscv_emit_r(e, RISCV_OP_XOR, RV_S1, x[0], y[0]) ||
      !riscv_emit_r(e, RISCV_OP_XOR, RV_S2, x[1], y[1]) ||
      !riscv_emit_r(e, RISCV_OP_OR, rd, RV_S1, RV_S2)) {
    return 0;
  }
  if (strcmp(op, "==") == 0) {
    return riscv_emit_i(e, RISCV_OP_SLTIU, rd, rd, 1);
  }
  return riscv_emit_r(e, RISCV_OP_SLTU, rd, RISCV_ZERO, rd);
}

static int rv_pair_shift_small(RvFunc *f, int left, int is_unsigned) {
  RiscvEmit *e = f->e;
  RiscvOp right = is_unsigned ? RISCV_OP_SRL : RISCV_OP_SRA;
  if (left) {
    return riscv_emit_r(e, RISCV_OP_SLL, RV_XH, RV_XH, RV_YL) &&
           riscv_emit_i(e, RISCV_OP_SRLI, RV_S2, RV_XL, 1) &&
           riscv_emit_i(e, RISCV_OP_XORI, RV_S3, RV_YL, 31) &&
           riscv_emit_r(e, RISCV_OP_SRL, RV_S2, RV_S2, RV_S3) &&
           riscv_emit_r(e, RISCV_OP_OR, RV_XH, RV_XH, RV_S2) &&
           riscv_emit_r(e, RISCV_OP_SLL, RV_XL, RV_XL, RV_YL);
  }
  return riscv_emit_r(e, RISCV_OP_SRL, RV_XL, RV_XL, RV_YL) &&
         riscv_emit_i(e, RISCV_OP_SLLI, RV_S2, RV_XH, 1) &&
         riscv_emit_i(e, RISCV_OP_XORI, RV_S3, RV_YL, 31) &&
         riscv_emit_r(e, RISCV_OP_SLL, RV_S2, RV_S2, RV_S3) &&
         riscv_emit_r(e, RISCV_OP_OR, RV_XL, RV_XL, RV_S2) &&
         riscv_emit_r(e, right, RV_XH, RV_XH, RV_YL);
}

static int rv_pair_shift_big(RvFunc *f, int left, int is_unsigned) {
  RiscvEmit *e = f->e;
  if (left) {
    return riscv_emit_r(e, RISCV_OP_SLL, RV_XH, RV_XL, RV_YL) &&
           riscv_emit_i(e, RISCV_OP_ADDI, RV_XL, RISCV_ZERO, 0);
  }
  if (is_unsigned) {
    return riscv_emit_r(e, RISCV_OP_SRL, RV_XL, RV_XH, RV_YL) &&
           riscv_emit_i(e, RISCV_OP_ADDI, RV_XH, RISCV_ZERO, 0);
  }
  return riscv_emit_r(e, RISCV_OP_SRA, RV_XL, RV_XH, RV_YL) &&
         riscv_emit_i(e, RISCV_OP_SRAI, RV_XH, RV_XH, 31);
}

int rv_pair_shift(RvFunc *f, int left, int is_unsigned) {
  int big = riscv_new_label(f->e);
  int done = riscv_new_label(f->e);
  return big >= 0 && done >= 0 &&
         riscv_emit_i(f->e, RISCV_OP_ANDI, RV_S1, RV_YL, 32) &&
         riscv_emit_branch(f->e, RISCV_OP_BNE, RV_S1, RISCV_ZERO, big) &&
         rv_pair_shift_small(f, left, is_unsigned) &&
         riscv_emit_jump(f->e, done) && riscv_bind_label(f->e, big) &&
         rv_pair_shift_big(f, left, is_unsigned) &&
         riscv_bind_label(f->e, done);
}

static int rv_pair_add(RvFunc *f, const int *x, const int *y, const int *d) {
  RiscvEmit *e = f->e;
  return riscv_emit_r(e, RISCV_OP_ADD, RV_S1, x[0], y[0]) &&
         riscv_emit_r(e, RISCV_OP_SLTU, RV_S2, RV_S1, x[0]) &&
         riscv_emit_r(e, RISCV_OP_ADD, d[1], x[1], y[1]) &&
         riscv_emit_r(e, RISCV_OP_ADD, d[1], d[1], RV_S2) &&
         riscv_emit_i(e, RISCV_OP_ADDI, d[0], RV_S1, 0);
}

static int rv_pair_sub(RvFunc *f, const int *x, const int *y, const int *d) {
  RiscvEmit *e = f->e;
  return riscv_emit_r(e, RISCV_OP_SLTU, RV_S2, x[0], y[0]) &&
         riscv_emit_r(e, RISCV_OP_SUB, d[0], x[0], y[0]) &&
         riscv_emit_r(e, RISCV_OP_SUB, d[1], x[1], y[1]) &&
         riscv_emit_r(e, RISCV_OP_SUB, d[1], d[1], RV_S2);
}

static int rv_pair_mul(RvFunc *f, const int *x, const int *y, const int *d) {
  RiscvEmit *e = f->e;
  return rv_soft_op(f->p, e, RISCV_OP_MULHU, RV_S1, x[0], y[0]) &&
         rv_soft_op(f->p, e, RISCV_OP_MUL, RV_S2, x[0], y[1]) &&
         riscv_emit_r(e, RISCV_OP_ADD, RV_S1, RV_S1, RV_S2) &&
         rv_soft_op(f->p, e, RISCV_OP_MUL, RV_S2, x[1], y[0]) &&
         riscv_emit_r(e, RISCV_OP_ADD, d[1], RV_S1, RV_S2) &&
         rv_soft_op(f->p, e, RISCV_OP_MUL, d[0], x[0], y[0]);
}

static int rv_pair_halves(RvFunc *f, RiscvOp op, const int *x, const int *y,
                          const int *d) {
  return riscv_emit_r(f->e, op, d[0], x[0], y[0]) &&
         riscv_emit_r(f->e, op, d[1], x[1], y[1]);
}

static int rv_pair_direct(const char *op) {
  return strchr("+-*&|^", op[0]) != NULL;
}

static int rv_pair_direct_op(RvFunc *f, const char *op, const int *x,
                             const int *y, const int *d) {
  switch (op[0]) {
  case '+':
    return rv_pair_add(f, x, y, d);
  case '-':
    return rv_pair_sub(f, x, y, d);
  case '*':
    return rv_pair_mul(f, x, y, d);
  case '&':
    return rv_pair_halves(f, RISCV_OP_AND, x, y, d);
  case '|':
    return rv_pair_halves(f, RISCV_OP_OR, x, y, d);
  default:
    return rv_pair_halves(f, RISCV_OP_XOR, x, y, d);
  }
}

static int rv_pair_wide(RvFunc *f, const IRInstruction *in, int op_unsigned) {
  const char *op = in->text;
  int x[2];
  int y[2];
  int d[2];
  if (!rv_pair_direct(op)) {
    return rv_pair_operands(f, &in->lhs, &in->rhs) &&
           rv_pair_shift(f, op[0] == '<', op[0] == '<' ? 0 : op_unsigned) &&
           rv_pair_store(f, &in->dest, RV_XL, RV_XH);
  }
  return rv_pair_sources(f, &in->lhs, &in->rhs, x, y) &&
         rv_pair_result(f, in, RV_XL, RV_XH, d) &&
         rv_pair_direct_op(f, op, x, y, d) &&
         rv_pair_store(f, &in->dest, d[0], d[1]);
}

static RiscvOp rv_word_op(const char *op, int u) {
  switch (op[0]) {
  case '+':
    return RISCV_OP_ADD;
  case '-':
    return RISCV_OP_SUB;
  case '*':
    return RISCV_OP_MUL;
  case '/':
    return u ? RISCV_OP_DIVU : RISCV_OP_DIV;
  case '%':
    return u ? RISCV_OP_REMU : RISCV_OP_REM;
  case '&':
    return RISCV_OP_AND;
  case '|':
    return RISCV_OP_OR;
  case '^':
    return RISCV_OP_XOR;
  case '<':
    return RISCV_OP_SLL;
  default:
    return u ? RISCV_OP_SRL : RISCV_OP_SRA;
  }
}

static int rv_pair_narrow_op(RvFunc *f, const char *op,
                             const RvPairShape *s) {
  int shift = op[0] == '<' || op[0] == '>';
  int canon = s->width < 4 && (op[0] == '/' || op[0] == '%' || op[0] == '>');
  if (canon && !rv_pair_canon(f, RV_XL, RV_XH, s->width, s->op_unsigned)) {
    return 0;
  }
  if (canon && !shift &&
      !rv_pair_canon(f, RV_YL, RV_YH, s->width, s->op_unsigned)) {
    return 0;
  }
  if (shift && s->width < 4) {
    return rv_pair_shift(f, op[0] == '<', s->op_unsigned);
  }
  return rv_soft_op(f->p, f->e, rv_word_op(op, s->op_unsigned), RV_XL, RV_XL,
                    RV_YL);
}

static int rv_pair_arith(RvFunc *f, const IRInstruction *in) {
  RvPairShape s = rv_pair_shape(f, in);
  const char *op = in->text;
  int ok;
  if (s.width == RV_SLOT && (op[0] == '/' || op[0] == '%')) {
    return rv_pair_divide(f, in, s.op_unsigned);
  }
  if (s.width == RV_SLOT) {
    return rv_pair_wide(f, in, s.op_unsigned);
  }
  if (!rv_pair_operands(f, &in->lhs, &in->rhs)) {
    return 0;
  }
  ok = rv_pair_narrow_op(f, op, &s) &&
       rv_pair_canon(f, RV_XL, RV_XH, s.width, s.type_unsigned);
  return ok && rv_pair_store(f, &in->dest, RV_XL, RV_XH);
}

static int rv_pair_logical(RvFunc *f, const IRInstruction *in) {
  RiscvOp join = in->text[0] == '&' ? RISCV_OP_AND : RISCV_OP_OR;
  return rv_pair_operands(f, &in->lhs, &in->rhs) &&
         rv_pair_truth(f, RV_XL, RV_XH, RV_XL) &&
         rv_pair_truth(f, RV_YL, RV_YH, RV_YL) &&
         riscv_emit_r(f->e, join, RV_XL, RV_XL, RV_YL) &&
         rv_pair_store(f, &in->dest, RV_XL, RISCV_ZERO);
}

int rv_pair_lower_binary(RvFunc *f, const IRInstruction *in) {
  const char *op = in->text;
  if (in->is_float) {
    return rv_fail(f, "floating-point '%s' cannot be lowered on RV32IM",
                   op ? op : "?");
  }
  if (!op) {
    return rv_fail(f, "a binary operation has no operator");
  }
  if (rv_pair_is_compare(op)) {
    int x[2];
    int y[2];
    int d[2];
    return rv_pair_sources(f, &in->lhs, &in->rhs, x, y) &&
           rv_pair_result(f, in, RV_XL, RV_XH, d) &&
           rv_pair_compare_regs(f, op, in->is_unsigned, x, y, d[0]) &&
           rv_pair_store(f, &in->dest, d[0], RISCV_ZERO);
  }
  if (strcmp(op, "&&") == 0 || strcmp(op, "||") == 0) {
    return rv_pair_logical(f, in);
  }
  if (!rv_pair_known(op)) {
    return rv_fail(f, "binary operator '%s' has no RISC-V lowering", op);
  }
  return rv_pair_arith(f, in);
}

static int rv_pair_negate(RvFunc *f, const RvPairShape *s) {
  RiscvEmit *e = f->e;
  if (s->width < RV_SLOT) {
    return riscv_emit_r(e, RISCV_OP_SUB, RV_XL, RISCV_ZERO, RV_XL) &&
           rv_pair_canon(f, RV_XL, RV_XH, s->width, s->type_unsigned);
  }
  return riscv_emit_r(e, RISCV_OP_SLTU, RV_S1, RISCV_ZERO, RV_XL) &&
         riscv_emit_r(e, RISCV_OP_SUB, RV_XL, RISCV_ZERO, RV_XL) &&
         riscv_emit_r(e, RISCV_OP_SUB, RV_XH, RISCV_ZERO, RV_XH) &&
         riscv_emit_r(e, RISCV_OP_SUB, RV_XH, RV_XH, RV_S1);
}

static int rv_pair_invert(RvFunc *f, const RvPairShape *s) {
  if (!riscv_emit_i(f->e, RISCV_OP_XORI, RV_XL, RV_XL, -1)) {
    return 0;
  }
  if (s->width < RV_SLOT) {
    return rv_pair_canon(f, RV_XL, RV_XH, s->width, s->type_unsigned);
  }
  return riscv_emit_i(f->e, RISCV_OP_XORI, RV_XH, RV_XH, -1);
}

int rv_pair_lower_unary(RvFunc *f, const IRInstruction *in) {
  const char *op = in->text ? in->text : "?";
  RvPairShape s = rv_pair_shape(f, in);
  int ok;
  if (in->is_float) {
    return rv_fail(f, "floating-point unary '%s' cannot be lowered on RV32IM",
                   op);
  }
  if (!rv_pair_load(f, &in->lhs, RV_XL, RV_XH)) {
    return 0;
  }
  if (strcmp(op, "-") == 0) {
    ok = rv_pair_negate(f, &s);
  } else if (strcmp(op, "~") == 0) {
    ok = rv_pair_invert(f, &s);
  } else if (strcmp(op, "!") == 0) {
    ok = riscv_emit_r(f->e, RISCV_OP_OR, RV_XL, RV_XL, RV_XH) &&
         riscv_emit_i(f->e, RISCV_OP_SLTIU, RV_XL, RV_XL, 1) &&
         riscv_emit_i(f->e, RISCV_OP_ADDI, RV_XH, RISCV_ZERO, 0);
  } else {
    return rv_fail(f, "unary operator '%s' has no RISC-V lowering", op);
  }
  return ok && rv_pair_store(f, &in->dest, RV_XL, RV_XH);
}

static int rv_pair_convert(RvFunc *f, const MtlcType *target,
                           const char *text) {
  int is_unsigned = 0;
  int width;
  if (target && target->kind == MTLC_TYPE_BOOL) {
    return rv_pair_truth(f, RV_XL, RV_XH, RV_XL) &&
           rv_pair_high(f, RV_XL, RV_XH, 1);
  }
  if (strchr(text, '*')) {
    return rv_pair_high(f, RV_XL, RV_XH, 1);
  }
  if (rv_type_is_aggregate(target)) {
    return 1;
  }
  width = rv_scalar_width(target, f->p->word, &is_unsigned);
  return width >= RV_SLOT ||
         rv_pair_canon(f, RV_XL, RV_XH, width, is_unsigned);
}

int rv_pair_lower_cast(RvFunc *f, const IRInstruction *in) {
  const MtlcType *named = rv_lookup_type(f->p, in->text);
  const MtlcType *target = named ? named : in->value_type;
  const char *text = in->text ? in->text : "?";
  if (in->is_float || rv_type_is_float(target)) {
    return rv_fail(f, "a floating-point cast to '%s' cannot be lowered on "
                      "RV32IM",
                   text);
  }
  if (!target && !strchr(text, '*')) {
    return rv_fail(f, "a cast targets '%s', which is not a known type", text);
  }
  return rv_pair_load(f, &in->lhs, RV_XL, RV_XH) &&
         rv_pair_convert(f, target, text) &&
         rv_pair_store(f, &in->dest, RV_XL, RV_XH);
}

int rv_pair_lower_select(RvFunc *f, const IRInstruction *in) {
  int other = riscv_new_label(f->e);
  int done = riscv_new_label(f->e);
  int x[2];
  int y[2];
  int d[2];
  int truth;
  if (in->argument_count < 1) {
    return rv_fail(f, "a select has no alternative value");
  }
  rv_pair_result(f, in, RV_YL, RV_YH, d);
  if (in->text && in->argument_count > 1) {
    truth = rv_pair_is_compare(in->text)
                ? rv_pair_sources(f, &in->lhs, &in->arguments[1], x, y) &&
                      rv_pair_compare_regs(f, in->text, in->is_unsigned, x, y,
                                           RV_XL)
                : rv_fail(f, "'%s' is not a comparison", in->text);
  } else {
    truth = rv_pair_use(f, &in->lhs, RV_XL, RV_XH, x) &&
            rv_pair_truth(f, x[0], x[1], RV_XL);
  }
  return truth &&
         riscv_emit_branch(f->e, RISCV_OP_BEQ, RV_XL, RISCV_ZERO, other) &&
         rv_pair_load(f, &in->rhs, d[0], d[1]) &&
         riscv_emit_jump(f->e, done) && riscv_bind_label(f->e, other) &&
         rv_pair_load(f, &in->arguments[0], d[0], d[1]) &&
         riscv_bind_label(f->e, done) &&
         rv_pair_store(f, &in->dest, d[0], d[1]);
}

int rv_pair_try_fuse(RvFunc *f, const IRInstruction *in,
                     const IRInstruction *next) {
  RvValue *v;
  int label;
  int x[2];
  int y[2];
  if (in->op != IR_OP_BINARY || in->is_float || !in->text ||
      !rv_pair_is_compare(in->text) || in->dest.kind != IR_OPERAND_TEMP ||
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
  if (label < 0 || !rv_pair_sources(f, &in->lhs, &in->rhs, x, y) ||
      !rv_pair_compare_regs(f, in->text, in->is_unsigned, x, y, RV_XL) ||
      !riscv_emit_branch(f->e, RISCV_OP_BEQ, RV_XL, RISCV_ZERO, label)) {
    return -1;
  }
  return 1;
}
