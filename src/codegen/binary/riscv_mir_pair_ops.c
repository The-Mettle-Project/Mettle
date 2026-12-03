#include "codegen/binary/riscv_mir_sel.h"

#include <string.h>

typedef struct {
  int width;
  int type_unsigned;
  int op_unsigned;
} RmPairShape;

static int rm_is_order(const char *op) {
  return strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 ||
         strcmp(op, ">") == 0 || strcmp(op, ">=") == 0;
}

static int rm_is_compare(const char *op) {
  return rm_is_order(op) || strcmp(op, "==") == 0 || strcmp(op, "!=") == 0;
}

static RmPairShape rm_shape32(RmSel *s, const IRInstruction *in) {
  RmPairShape sh;
  sh.type_unsigned = 0;
  sh.width = RV_SLOT;
  if (in->value_type && !rv_type_is_aggregate(in->value_type)) {
    sh.width = rv_scalar_width(in->value_type, s->word, &sh.type_unsigned);
  }
  sh.op_unsigned = in->is_unsigned != 0 || rm_division_nonneg(s, in);
  return sh;
}

static int rm_narrow_compare(const char *op, int is_unsigned, const RmPair *x,
                             const RmPair *y, int *use_unsigned) {
  int zero = x->zero_ok && y->zero_ok;
  int sign = x->sign_ok && y->sign_ok;
  if (!rm_is_order(op)) {
    *use_unsigned = 0;
    return zero || sign;
  }
  if (is_unsigned) {
    *use_unsigned = 1;
    return zero || sign;
  }
  *use_unsigned = !sign;
  return zero || sign;
}

static int rm_pair_less(RmSel *s, int is_unsigned, const int *a,
                        const int *b, int rd) {
  int hl = rm_new(s);
  int heq = rm_new(s);
  int heq1 = rm_new(s);
  int ll = rm_new(s);
  int both = rm_new(s);
  return rm_e_op(s, is_unsigned ? RISCV_OP_SLTU : RISCV_OP_SLT, hl, a[1],
                 b[1]) &&
         rm_e_op(s, RISCV_OP_XOR, heq, a[1], b[1]) &&
         rm_e_imm(s, RISCV_OP_SLTIU, heq1, heq, 1) &&
         rm_e_op(s, RISCV_OP_SLTU, ll, a[0], b[0]) &&
         rm_e_op(s, RISCV_OP_AND, both, heq1, ll) &&
         rm_e_op(s, RISCV_OP_OR, rd, hl, both);
}

static int rm_pair_regs(RmSel *s, const RmPair *v, int *r) {
  r[0] = v->lo;
  r[1] = rm_pair_hi(s, v);
  return r[1] != RM_NONE;
}

static int rm_pair_compare_full(RmSel *s, const char *op, int is_unsigned,
                                const int *x, const int *y, int rd) {
  int swap = strcmp(op, ">") == 0 || strcmp(op, "<=") == 0;
  int invert = strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0;
  int t = rm_new(s);
  int a = rm_new(s);
  int b = rm_new(s);
  if (rm_is_order(op)) {
    int ok = swap ? rm_pair_less(s, is_unsigned, y, x, invert ? t : rd)
                  : rm_pair_less(s, is_unsigned, x, y, invert ? t : rd);
    return ok && (!invert || rm_e_imm(s, RISCV_OP_XORI, rd, t, 1));
  }
  if (!rm_e_op(s, RISCV_OP_XOR, a, x[0], y[0]) ||
      !rm_e_op(s, RISCV_OP_XOR, b, x[1], y[1]) ||
      !rm_e_op(s, RISCV_OP_OR, t, a, b)) {
    return 0;
  }
  if (strcmp(op, "==") == 0) {
    return rm_e_imm(s, RISCV_OP_SLTIU, rd, t, 1);
  }
  return rm_e_op(s, RISCV_OP_SLTU, rd, RISCV_ZERO, t);
}

int rm_pair_compare(RmSel *s, const char *op, int is_unsigned,
                    const RmPair *x, const RmPair *y, int rd) {
  int use_unsigned = 0;
  int xr[2];
  int yr[2];
  if (rm_narrow_compare(op, is_unsigned, x, y, &use_unsigned)) {
    if (y->is_const) {
      int done = rm_word_compare_imm(s, op, use_unsigned, x->lo,
                                     (int32_t)(uint32_t)(uint64_t)y->value,
                                     rd);
      if (done >= 0) {
        return done;
      }
    }
    return rm_word_compare(s, op, use_unsigned, x->lo, y->lo, rd);
  }
  return rm_pair_regs(s, x, xr) && rm_pair_regs(s, y, yr) &&
         rm_pair_compare_full(s, op, is_unsigned, xr, yr, rd);
}

static int rm_pair_branch_less(RmSel *s, int is_unsigned, const int *a,
                               const int *b, int when_less, int label) {
  int skip = rm_label(s->m);
  RiscvOp lt = is_unsigned ? RISCV_OP_BLTU : RISCV_OP_BLT;
  if (when_less) {
    return rm_e_branch(s, lt, a[1], b[1], label) &&
           rm_e_branch(s, RISCV_OP_BNE, a[1], b[1], skip) &&
           rm_e_branch(s, RISCV_OP_BLTU, a[0], b[0], label) &&
           rm_e_label(s, skip);
  }
  return rm_e_branch(s, lt, a[1], b[1], skip) &&
         rm_e_branch(s, RISCV_OP_BNE, a[1], b[1], label) &&
         rm_e_branch(s, RISCV_OP_BGEU, a[0], b[0], label) &&
         rm_e_label(s, skip);
}

static int rm_pair_branch_full(RmSel *s, const char *op, int is_unsigned,
                               const int *x, const int *y, int label) {
  int skip;
  if (strcmp(op, "<") == 0) {
    return rm_pair_branch_less(s, is_unsigned, x, y, 0, label);
  }
  if (strcmp(op, ">") == 0) {
    return rm_pair_branch_less(s, is_unsigned, y, x, 0, label);
  }
  if (strcmp(op, "<=") == 0) {
    return rm_pair_branch_less(s, is_unsigned, y, x, 1, label);
  }
  if (strcmp(op, ">=") == 0) {
    return rm_pair_branch_less(s, is_unsigned, x, y, 1, label);
  }
  if (strcmp(op, "==") == 0) {
    return rm_e_branch(s, RISCV_OP_BNE, x[0], y[0], label) &&
           rm_e_branch(s, RISCV_OP_BNE, x[1], y[1], label);
  }
  skip = rm_label(s->m);
  return rm_e_branch(s, RISCV_OP_BNE, x[0], y[0], skip) &&
         rm_e_branch(s, RISCV_OP_BEQ, x[1], y[1], label) &&
         rm_e_label(s, skip);
}

int rm_pair_branch_if_false(RmSel *s, const char *op, int is_unsigned,
                            const RmPair *x, const RmPair *y, int label) {
  int use_unsigned = 0;
  int xr[2];
  int yr[2];
  if (rm_narrow_compare(op, is_unsigned, x, y, &use_unsigned)) {
    return rm_word_branch_if_false(s, op, use_unsigned, x->lo, y->lo, label);
  }
  return rm_pair_regs(s, x, xr) && rm_pair_regs(s, y, yr) &&
         rm_pair_branch_full(s, op, is_unsigned, xr, yr, label);
}

static int rm_pair_logical(RmSel *s, const IRInstruction *in) {
  RiscvOp join = in->text[0] == '&' ? RISCV_OP_AND : RISCV_OP_OR;
  RmPair x;
  RmPair y;
  RmPair d;
  int a;
  int b;
  int rd = rm_new(s);
  if (!rm_pair_use(s, &in->lhs, &x) || !rm_pair_use(s, &in->rhs, &y) ||
      !rm_pair_truth(s, &x, &a) || !rm_pair_truth(s, &y, &b) ||
      !rm_e_op(s, join, rd, a, b)) {
    return 0;
  }
  d = rm_pair_implied(rd, RM_UPPER_ZERO_SIGN);
  return rm_pair_store_dest(s, &in->dest, &d);
}

static RiscvOp rm_word_op(const char *op, int u) {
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

static RiscvOp rm_word_imm_op(const char *op, int u, int64_t v,
                              int64_t *imm) {
  *imm = v;
  switch (op[0]) {
  case '+':
    return v >= -2048 && v <= 2047 ? RISCV_OP_ADDI : RISCV_OP_INVALID;
  case '-':
    *imm = -v;
    return v >= -2047 && v <= 2048 ? RISCV_OP_ADDI : RISCV_OP_INVALID;
  case '&':
    return v >= -2048 && v <= 2047 ? RISCV_OP_ANDI : RISCV_OP_INVALID;
  case '|':
    return v >= -2048 && v <= 2047 ? RISCV_OP_ORI : RISCV_OP_INVALID;
  case '^':
    return v >= -2048 && v <= 2047 ? RISCV_OP_XORI : RISCV_OP_INVALID;
  case '<':
    *imm = v & 31;
    return RISCV_OP_SLLI;
  case '>':
    *imm = v & 31;
    return u ? RISCV_OP_SRLI : RISCV_OP_SRAI;
  default:
    return RISCV_OP_INVALID;
  }
}

static int rm_word_arith(RmSel *s, const char *op, int u, const RmPair *x,
                         const RmPair *y, int rd) {
  int64_t imm = 0;
  RiscvOp code = RISCV_OP_INVALID;
  if (y->is_const) {
    code = rm_word_imm_op(op, u, (int32_t)(uint32_t)(uint64_t)y->value, &imm);
  }
  if (code != RISCV_OP_INVALID) {
    return rm_e_imm(s, code, rd, x->lo, imm);
  }
  return rm_e_op(s, rm_word_op(op, u), rd, x->lo, y->lo);
}

static int rm_canon_lo(RmSel *s, RmPair *v, int bytes, int is_unsigned) {
  return rm_pair_canon(s, v->lo, bytes, is_unsigned, v);
}

int rm_pair_shift_any(RmSel *s, int left, int is_unsigned, const int *x,
                      int amount, int *d);

static int rm_narrow_shift(RmSel *s, const char *op, const RmPairShape *sh,
                           const RmPair *x, const RmPair *y, int *rd) {
  int xr[2];
  int d[2];
  if (sh->width >= 4) {
    *rd = rm_new(s);
    return rm_word_arith(s, op, sh->op_unsigned, x, y, *rd);
  }
  if (!rm_pair_regs(s, x, xr) ||
      !rm_pair_shift_any(s, op[0] == '<', sh->op_unsigned, xr, y->lo, d)) {
    return 0;
  }
  *rd = d[0];
  return 1;
}

static int rm_narrow_arith(RmSel *s, const IRInstruction *in,
                           const RmPairShape *sh) {
  const char *op = in->text;
  int canon = sh->width < 4 && (op[0] == '/' || op[0] == '%' || op[0] == '>');
  RmPair x;
  RmPair y;
  RmPair d;
  int rd;
  if (!rm_pair_use(s, &in->lhs, &x) || !rm_pair_use(s, &in->rhs, &y)) {
    return 0;
  }
  if (canon && (!rm_canon_lo(s, &x, sh->width, sh->op_unsigned) ||
                (op[0] != '>' && op[0] != '<' &&
                 !rm_canon_lo(s, &y, sh->width, sh->op_unsigned)))) {
    return 0;
  }
  if (op[0] == '<' || op[0] == '>') {
    if (!rm_narrow_shift(s, op, sh, &x, &y, &rd)) {
      return 0;
    }
  } else {
    rd = rm_new(s);
    if (!rm_word_arith(s, op, sh->op_unsigned, &x, &y, rd)) {
      return 0;
    }
  }
  return rm_pair_canon(s, rd, sh->width, sh->type_unsigned, &d) &&
         rm_pair_store_dest(s, &in->dest, &d);
}

int rm_pair_wide_arith(RmSel *s, const IRInstruction *in, int op_unsigned);

int rm_pair_sel_binary(RmSel *s, const IRInstruction *in) {
  const char *op = in->text;
  RmPairShape sh;
  if (in->is_float) {
    return rm_decline(s, "floating-point '%s'", op ? op : "?");
  }
  if (!op) {
    return rm_decline(s, "a binary operation has no operator");
  }
  if (rm_is_compare(op)) {
    RmPair x;
    RmPair y;
    RmPair d;
    int rd = rm_new(s);
    if (!rm_pair_use(s, &in->lhs, &x) || !rm_pair_use(s, &in->rhs, &y) ||
        !rm_pair_compare(s, op, in->is_unsigned, &x, &y, rd)) {
      return 0;
    }
    d = rm_pair_implied(rd, RM_UPPER_ZERO_SIGN);
    return rm_pair_store_dest(s, &in->dest, &d);
  }
  if (strcmp(op, "&&") == 0 || strcmp(op, "||") == 0) {
    return rm_pair_logical(s, in);
  }
  if (!strchr("+-*/%&|^", op[0]) && strcmp(op, "<<") != 0 &&
      strcmp(op, ">>") != 0) {
    return rm_decline(s, "binary operator '%s'", op);
  }
  if (op[0] != '<' && op[0] != '>' && op[1] != '\0') {
    return rm_decline(s, "binary operator '%s'", op);
  }
  sh = rm_shape32(s, in);
  if (sh.width < RV_SLOT) {
    return rm_narrow_arith(s, in, &sh);
  }
  return rm_pair_wide_arith(s, in, sh.op_unsigned);
}

static int rm_pair_negate(RmSel *s, const RmPair *x, int want_hi, RmPair *d) {
  int lo = rm_new(s);
  int borrow;
  int hi;
  int xh;
  if (!rm_e_op(s, RISCV_OP_SUB, lo, RISCV_ZERO, x->lo)) {
    return 0;
  }
  *d = rm_pair_implied(lo, RM_UPPER_ANY);
  if (!want_hi) {
    return 1;
  }
  borrow = rm_new(s);
  hi = rm_new(s);
  xh = rm_pair_hi(s, x);
  d->kind = RM_HI_REG;
  d->hi = rm_new(s);
  return xh != RM_NONE &&
         rm_e_op(s, RISCV_OP_SLTU, borrow, RISCV_ZERO, x->lo) &&
         rm_e_op(s, RISCV_OP_SUB, hi, RISCV_ZERO, xh) &&
         rm_e_op(s, RISCV_OP_SUB, d->hi, hi, borrow);
}

static int rm_pair_invert(RmSel *s, const RmPair *x, int want_hi, RmPair *d) {
  int lo = rm_new(s);
  int xh;
  if (!rm_e_imm(s, RISCV_OP_XORI, lo, x->lo, -1)) {
    return 0;
  }
  if (x->kind == RM_HI_SIGN) {
    *d = rm_pair_implied(lo, RM_UPPER_SIGN);
    return 1;
  }
  *d = rm_pair_implied(lo, RM_UPPER_ANY);
  if (!want_hi) {
    return 1;
  }
  xh = rm_pair_hi(s, x);
  d->kind = RM_HI_REG;
  d->hi = rm_new(s);
  return xh != RM_NONE && rm_e_imm(s, RISCV_OP_XORI, d->hi, xh, -1);
}

static int rm_pair_not(RmSel *s, const RmPair *x, RmPair *d) {
  int t = x->lo;
  int rd = rm_new(s);
  if (x->kind == RM_HI_REG) {
    t = rm_new(s);
    if (!rm_e_op(s, RISCV_OP_OR, t, x->lo, x->hi)) {
      return 0;
    }
  }
  if (!rm_e_imm(s, RISCV_OP_SLTIU, rd, t, 1)) {
    return 0;
  }
  *d = rm_pair_implied(rd, RM_UPPER_ZERO_SIGN);
  return 1;
}

int rm_pair_sel_unary(RmSel *s, const IRInstruction *in) {
  const char *op = in->text ? in->text : "?";
  RmPairShape sh = rm_shape32(s, in);
  int want_hi = rm_pair_wants_hi(s, &in->dest);
  RmPair x;
  RmPair d;
  int ok;
  if (in->is_float) {
    return rm_decline(s, "floating-point unary '%s'", op);
  }
  if (!rm_pair_use(s, &in->lhs, &x)) {
    return 0;
  }
  if (strcmp(op, "-") == 0) {
    ok = rm_pair_negate(s, &x, want_hi && sh.width >= RV_SLOT, &d);
  } else if (strcmp(op, "~") == 0) {
    ok = rm_pair_invert(s, &x, want_hi && sh.width >= RV_SLOT, &d);
  } else if (strcmp(op, "!") == 0) {
    ok = rm_pair_not(s, &x, &d);
  } else {
    return rm_decline(s, "unary operator '%s'", op);
  }
  if (ok && sh.width < RV_SLOT && op[0] != '!') {
    ok = rm_pair_canon(s, d.lo, sh.width, sh.type_unsigned, &d);
  }
  return ok && rm_pair_store_dest(s, &in->dest, &d);
}

int rm_pair_sel_cast(RmSel *s, const IRInstruction *in) {
  const MtlcType *named = rv_lookup_type(s->p, in->text);
  const MtlcType *target = named ? named : in->value_type;
  const char *text = in->text ? in->text : "?";
  int is_unsigned = 0;
  int width;
  int t;
  RmPair x;
  RmPair d;
  if (in->is_float || rv_type_is_float(target)) {
    return rm_decline(s, "a floating-point cast to '%s'", text);
  }
  if (!target && !strchr(text, '*')) {
    return rm_decline(s, "a cast targets '%s', which is not a known type",
                      text);
  }
  if (!rm_pair_use(s, &in->lhs, &x)) {
    return 0;
  }
  if (target && target->kind == MTLC_TYPE_BOOL) {
    if (!rm_pair_truth(s, &x, &t)) {
      return 0;
    }
    d = rm_pair_implied(t, RM_UPPER_ZERO_SIGN);
  } else if (strchr(text, '*')) {
    d = rm_pair_implied(x.lo, RM_UPPER_ZERO);
  } else if (rv_type_is_aggregate(target) ||
             (width = rv_scalar_width(target, s->word, &is_unsigned)) >=
                 RV_SLOT) {
    d = x;
  } else if (!rm_pair_canon(s, x.lo, width, is_unsigned, &d)) {
    return 0;
  }
  return rm_pair_store_dest(s, &in->dest, &d);
}

static int rm_pair_move(RmSel *s, const RmPair *from, int lo, int hi) {
  int h;
  if (!rm_e_mv(s, lo, from->lo)) {
    return 0;
  }
  if (hi == RM_NONE) {
    return 1;
  }
  h = rm_pair_hi(s, from);
  return h != RM_NONE && rm_e_mv(s, hi, h);
}

int rm_pair_sel_select(RmSel *s, const IRInstruction *in) {
  int other = rm_label(s->m);
  int done = rm_label(s->m);
  int lo = rm_new(s);
  int hi = rm_pair_wants_hi(s, &in->dest) ? rm_new(s) : RM_NONE;
  RmPair x;
  RmPair y;
  RmPair d;
  if (in->argument_count < 1) {
    return rm_decline(s, "a select has no alternative value");
  }
  if (in->text && in->argument_count > 1) {
    if (!rm_is_compare(in->text)) {
      return rm_decline(s, "'%s' is not a comparison", in->text);
    }
    if (!rm_pair_use(s, &in->lhs, &x) ||
        !rm_pair_use(s, &in->arguments[1], &y) ||
        !rm_pair_branch_if_false(s, in->text, in->is_unsigned, &x, &y,
                                 other)) {
      return 0;
    }
  } else {
    int t;
    if (!rm_pair_use(s, &in->lhs, &x) || !rm_pair_truth(s, &x, &t) ||
        !rm_e_branch(s, RISCV_OP_BEQ, t, RISCV_ZERO, other)) {
      return 0;
    }
  }
  if (!rm_pair_use(s, &in->rhs, &x) || !rm_pair_move(s, &x, lo, hi) ||
      !rm_e_jump(s, done) || !rm_e_label(s, other) ||
      !rm_pair_use(s, &in->arguments[0], &y) || !rm_pair_move(s, &y, lo, hi) ||
      !rm_e_label(s, done)) {
    return 0;
  }
  if (hi != RM_NONE) {
    d = rm_pair_implied(lo, RM_UPPER_ANY);
    d.kind = RM_HI_REG;
    d.hi = hi;
  } else {
    d = rm_pair_implied(lo, rm_upper_meet(
                                x.kind == RM_HI_SIGN ? RM_UPPER_SIGN
                                                     : RM_UPPER_ZERO,
                                y.kind == RM_HI_SIGN ? RM_UPPER_SIGN
                                                     : RM_UPPER_ZERO));
  }
  return rm_pair_store_dest(s, &in->dest, &d);
}

int rm_pair_sel_fuse(RmSel *s, const IRInstruction *in,
                     const IRInstruction *next) {
  RvValue *v;
  int label;
  int decided;
  RmPair x;
  RmPair y;
  if (in->op != IR_OP_BINARY || in->is_float || !in->text ||
      !rm_is_compare(in->text) || in->dest.kind != IR_OPERAND_TEMP ||
      next->op != IR_OP_BRANCH_ZERO || next->lhs.kind != IR_OPERAND_TEMP ||
      !in->dest.name || !next->lhs.name ||
      strcmp(in->dest.name, next->lhs.name) != 0) {
    return 0;
  }
  if (rm_check_proven(s, in)) {
    return 1;
  }
  v = rv_value(&s->f, in->dest.name);
  if (!v || v->uses != 2) {
    return 0;
  }
  decided = rm_compare_decided(s, in);
  if (decided == 1) {
    return 1;
  }
  if (decided == 2) {
    label = rm_ir_label(s, next->text);
    return label != RM_NONE && rm_e_jump(s, label) ? 1 : -1;
  }
  label = rm_ir_label(s, next->text);
  if (label == RM_NONE) {
    return -1;
  }
  return rm_pair_use(s, &in->lhs, &x) && rm_pair_use(s, &in->rhs, &y) &&
                 rm_pair_branch_if_false(s, in->text, in->is_unsigned, &x, &y,
                                         label)
             ? 1
             : -1;
}
