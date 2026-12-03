#include "codegen/binary/riscv_mir_sel.h"

#include <string.h>

typedef struct {
  int width;
  int type_unsigned;
  int op_unsigned;
  int narrow32;
} RmShape;

static int rm_fits12(long long v) { return v >= -2048 && v <= 2047; }

static int rm_is_compare(const char *op) {
  return strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 ||
         strcmp(op, ">") == 0 || strcmp(op, ">=") == 0 ||
         strcmp(op, "==") == 0 || strcmp(op, "!=") == 0;
}

static RmShape rm_shape(RmSel *s, const IRInstruction *in) {
  RmShape sh;
  sh.type_unsigned = 0;
  sh.width = s->word;
  if (in->value_type && !rv_type_is_aggregate(in->value_type)) {
    sh.width = rv_scalar_width(in->value_type, s->word, &sh.type_unsigned);
  }
  sh.op_unsigned = in->is_unsigned != 0 || rm_division_nonneg(s, in);
  sh.narrow32 = sh.width == 4 && s->p->xlen == 64;
  return sh;
}

static RiscvOp rm_pick(int narrow32, RiscvOp wide, RiscvOp w32) {
  return narrow32 ? w32 : wide;
}

static RiscvOp rm_register_op(const char *op, const RmShape *sh) {
  int n = sh->narrow32;
  int u = sh->op_unsigned;
  switch (op[0]) {
  case '+':
    return rm_pick(n, RISCV_OP_ADD, RISCV_OP_ADDW);
  case '-':
    return rm_pick(n, RISCV_OP_SUB, RISCV_OP_SUBW);
  case '*':
    return rm_pick(n, RISCV_OP_MUL, RISCV_OP_MULW);
  case '/':
    return u ? rm_pick(n, RISCV_OP_DIVU, RISCV_OP_DIVUW)
             : rm_pick(n, RISCV_OP_DIV, RISCV_OP_DIVW);
  case '%':
    return u ? rm_pick(n, RISCV_OP_REMU, RISCV_OP_REMUW)
             : rm_pick(n, RISCV_OP_REM, RISCV_OP_REMW);
  case '&':
    return RISCV_OP_AND;
  case '|':
    return RISCV_OP_OR;
  case '^':
    return RISCV_OP_XOR;
  case '<':
    return rm_pick(n, RISCV_OP_SLL, RISCV_OP_SLLW);
  case '>':
    return u ? rm_pick(n, RISCV_OP_SRL, RISCV_OP_SRLW)
             : rm_pick(n, RISCV_OP_SRA, RISCV_OP_SRAW);
  default:
    return RISCV_OP_INVALID;
  }
}

static int rm_known_arith(const char *op) {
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

static RiscvOp rm_immediate_op(const char *op, const RmShape *sh, long long v,
                               int xlen, long long *imm) {
  int n = sh->narrow32;
  int bits = n ? 32 : xlen;
  *imm = v;
  switch (op[0]) {
  case '+':
    return rm_fits12(v) ? rm_pick(n, RISCV_OP_ADDI, RISCV_OP_ADDIW)
                        : RISCV_OP_INVALID;
  case '-':
    if (v < -2047 || v > 2048) {
      return RISCV_OP_INVALID;
    }
    *imm = -v;
    return rm_pick(n, RISCV_OP_ADDI, RISCV_OP_ADDIW);
  case '&':
    return rm_fits12(v) ? RISCV_OP_ANDI : RISCV_OP_INVALID;
  case '|':
    return rm_fits12(v) ? RISCV_OP_ORI : RISCV_OP_INVALID;
  case '^':
    return rm_fits12(v) ? RISCV_OP_XORI : RISCV_OP_INVALID;
  case '<':
    *imm = v & (bits - 1);
    return rm_pick(n, RISCV_OP_SLLI, RISCV_OP_SLLIW);
  case '>':
    *imm = v & (bits - 1);
    return sh->op_unsigned ? rm_pick(n, RISCV_OP_SRLI, RISCV_OP_SRLIW)
                           : rm_pick(n, RISCV_OP_SRAI, RISCV_OP_SRAIW);
  default:
    return RISCV_OP_INVALID;
  }
}

static int rm_commutes(const char *op) {
  return op[1] == '\0' &&
         (op[0] == '+' || op[0] == '&' || op[0] == '|' || op[0] == '^');
}

static int rm_needs_operand_canon(const char *op, const RmShape *sh) {
  return sh->width < 4 &&
         (op[0] == '/' || op[0] == '%' || strcmp(op, ">>") == 0);
}

static int rm_finish_result(RmSel *s, const char *op, const RmShape *sh,
                            int *rd) {
  int w_signed;
  int out;
  if (sh->width >= s->word) {
    return 1;
  }
  w_signed = sh->narrow32 && !sh->type_unsigned && op[0] != '&' &&
             op[0] != '|' && op[0] != '^';
  if (w_signed) {
    return 1;
  }
  out = rm_new(s);
  if (!rm_e_ext(s, out, *rd, sh->width, sh->type_unsigned)) {
    return 0;
  }
  *rd = out;
  return 1;
}

static int rm_canon_operand(RmSel *s, int *reg, const RmShape *sh) {
  int out = rm_new(s);
  if (!rm_e_ext(s, out, *reg, sh->width, sh->op_unsigned)) {
    return 0;
  }
  *reg = out;
  return 1;
}

static int rm_power_arith(RmSel *s, const IRInstruction *in,
                          const IROperand *amount) {
  int rd = rm_new(s);
  int mask = rm_new(s);
  int a;
  int k;
  int p;
  if (!rm_use(s, &in->lhs, &a)) {
    return 0;
  }
  if (in->text[0] == '/') {
    return rm_use(s, amount, &k) && rm_e_op(s, RISCV_OP_SRL, rd, a, k) &&
           rm_store_dest(s, &in->dest, rd);
  }
  return rm_use(s, &in->rhs, &p) && rm_e_imm(s, RISCV_OP_ADDI, mask, p, -1) &&
         rm_e_op(s, RISCV_OP_AND, rd, a, mask) &&
         rm_store_dest(s, &in->dest, rd);
}

static int rm_arith(RmSel *s, const IRInstruction *in, const RmShape *sh) {
  const char *op = in->text;
  const IROperand *lhs = &in->lhs;
  const IROperand *rhs = &in->rhs;
  long long imm = 0;
  RiscvOp code = RISCV_OP_INVALID;
  int canon = rm_needs_operand_canon(op, sh);
  int rd = rm_new(s);
  int a;
  int b;
  if (rm_commutes(op) && lhs->kind == IR_OPERAND_INT &&
      rhs->kind != IR_OPERAND_INT) {
    lhs = &in->rhs;
    rhs = &in->lhs;
  }
  if (!rm_use(s, lhs, &a) || (canon && !rm_canon_operand(s, &a, sh))) {
    return 0;
  }
  if (rhs->kind == IR_OPERAND_INT) {
    code = rm_immediate_op(op, sh, rhs->int_value, s->p->xlen, &imm);
  }
  if (code != RISCV_OP_INVALID) {
    if (!rm_e_imm(s, code, rd, a, imm)) {
      return 0;
    }
  } else {
    if (!rm_use(s, rhs, &b) ||
        (canon && op[0] != '>' && !rm_canon_operand(s, &b, sh))) {
      return 0;
    }
    if (!rm_e_op(s, rm_register_op(op, sh), rd, a, b)) {
      return 0;
    }
  }
  return rm_finish_result(s, op, sh, &rd) && rm_store_dest(s, &in->dest, rd);
}

static int rm_compare_imm(RmSel *s, const char *op, int is_unsigned, int x,
                          long long v, int rd) {
  RiscvOp less = is_unsigned ? RISCV_OP_SLTIU : RISCV_OP_SLTI;
  int t;
  if (strcmp(op, "<") == 0 && rm_fits12(v)) {
    return rm_e_imm(s, less, rd, x, v);
  }
  if (strcmp(op, ">=") == 0 && rm_fits12(v)) {
    t = rm_new(s);
    return rm_e_imm(s, less, t, x, v) && rm_e_imm(s, RISCV_OP_XORI, rd, t, 1);
  }
  if (strcmp(op, "<=") == 0 && v >= -2049 && v < 2047 &&
      (!is_unsigned || v != -1)) {
    return rm_e_imm(s, less, rd, x, v + 1);
  }
  if ((strcmp(op, "==") == 0 || strcmp(op, "!=") == 0) && rm_fits12(v)) {
    t = rm_new(s);
    if (!rm_e_imm(s, RISCV_OP_XORI, t, x, v)) {
      return 0;
    }
    return op[0] == '=' ? rm_e_imm(s, RISCV_OP_SLTIU, rd, t, 1)
                        : rm_e_op(s, RISCV_OP_SLTU, rd, RISCV_ZERO, t);
  }
  return -1;
}

static int rm_compare_regs(RmSel *s, const char *op, int is_unsigned, int a,
                           int b, int rd) {
  RiscvOp less = is_unsigned ? RISCV_OP_SLTU : RISCV_OP_SLT;
  int t;
  if (strcmp(op, "<") == 0) {
    return rm_e_op(s, less, rd, a, b);
  }
  if (strcmp(op, ">") == 0) {
    return rm_e_op(s, less, rd, b, a);
  }
  t = rm_new(s);
  if (strcmp(op, "<=") == 0) {
    return rm_e_op(s, less, t, b, a) && rm_e_imm(s, RISCV_OP_XORI, rd, t, 1);
  }
  if (strcmp(op, ">=") == 0) {
    return rm_e_op(s, less, t, a, b) && rm_e_imm(s, RISCV_OP_XORI, rd, t, 1);
  }
  if (b == RISCV_ZERO) {
    t = a;
  } else if (!rm_e_op(s, RISCV_OP_XOR, t, a, b)) {
    return 0;
  }
  if (strcmp(op, "==") == 0) {
    return rm_e_imm(s, RISCV_OP_SLTIU, rd, t, 1);
  }
  return rm_e_op(s, RISCV_OP_SLTU, rd, RISCV_ZERO, t);
}

static int rm_compare_value(RmSel *s, const char *op, int is_unsigned,
                            const IROperand *a, const IROperand *b, int rd) {
  int x;
  int y;
  if (!rm_is_compare(op)) {
    return rm_decline(s, "'%s' is not a comparison", op);
  }
  if (!rm_use(s, a, &x)) {
    return 0;
  }
  if (b->kind == IR_OPERAND_INT && b->int_value != 0) {
    int done = rm_compare_imm(s, op, is_unsigned, x, b->int_value, rd);
    if (done >= 0) {
      return done;
    }
  }
  return rm_use(s, b, &y) && rm_compare_regs(s, op, is_unsigned, x, y, rd);
}

static int rm_logical(RmSel *s, const IRInstruction *in) {
  RiscvOp join = in->text[0] == '&' ? RISCV_OP_AND : RISCV_OP_OR;
  int rd = rm_new(s);
  int x = rm_new(s);
  int y = rm_new(s);
  int a;
  int b;
  return rm_use(s, &in->lhs, &a) && rm_use(s, &in->rhs, &b) &&
         rm_e_op(s, RISCV_OP_SLTU, x, RISCV_ZERO, a) &&
         rm_e_op(s, RISCV_OP_SLTU, y, RISCV_ZERO, b) &&
         rm_e_op(s, join, rd, x, y) && rm_store_dest(s, &in->dest, rd);
}

int rm_sel_binary(RmSel *s, const IRInstruction *in) {
  RmShape sh;
  const char *op = in->text;
  if (in->is_float) {
    return rm_decline(s, "floating-point '%s'", op ? op : "?");
  }
  if (!op) {
    return rm_decline(s, "a binary operation has no operator");
  }
  if (rm_is_compare(op)) {
    int rd = rm_new(s);
    return rm_compare_value(s, op, in->is_unsigned, &in->lhs, &in->rhs, rd) &&
           rm_store_dest(s, &in->dest, rd);
  }
  if (strcmp(op, "&&") == 0 || strcmp(op, "||") == 0) {
    return rm_logical(s, in);
  }
  if (!rm_known_arith(op)) {
    return rm_decline(s, "binary operator '%s'", op);
  }
  sh = rm_shape(s, in);
  if (sh.width == s->word && rm_power_divisor(s, in)) {
    return rm_power_arith(s, in, rm_power_divisor(s, in));
  }
  return rm_arith(s, in, &sh);
}

int rm_sel_unary(RmSel *s, const IRInstruction *in) {
  const char *op = in->text ? in->text : "?";
  RmShape sh = rm_shape(s, in);
  int rd = rm_new(s);
  int a;
  int ok;
  if (in->is_float) {
    return rm_decline(s, "floating-point unary '%s'", op);
  }
  if (!rm_use(s, &in->lhs, &a)) {
    return 0;
  }
  if (strcmp(op, "-") == 0) {
    ok = rm_e_op(s, rm_pick(sh.narrow32, RISCV_OP_SUB, RISCV_OP_SUBW), rd,
                 RISCV_ZERO, a) &&
         rm_finish_result(s, op, &sh, &rd);
  } else if (strcmp(op, "~") == 0) {
    ok = rm_e_imm(s, RISCV_OP_XORI, rd, a, -1) &&
         rm_finish_result(s, "^", &sh, &rd);
  } else if (strcmp(op, "!") == 0) {
    ok = rm_e_imm(s, RISCV_OP_SLTIU, rd, a, 1);
  } else {
    return rm_decline(s, "unary operator '%s'", op);
  }
  return ok && rm_store_dest(s, &in->dest, rd);
}

static const MtlcType *rm_cast_target(RmSel *s, const IRInstruction *in) {
  const MtlcType *named = rv_lookup_type(s->p, in->text);
  return named ? named : in->value_type;
}

int rm_sel_cast(RmSel *s, const IRInstruction *in) {
  const MtlcType *target = rm_cast_target(s, in);
  const char *text = in->text ? in->text : "?";
  int rd;
  int a;
  int is_unsigned = 0;
  if (in->is_float || rv_type_is_float(target)) {
    return rm_decline(s, "a floating-point cast to '%s'", text);
  }
  if (!target && !strchr(text, '*')) {
    return rm_decline(s, "a cast targets '%s', which is not a known type",
                      text);
  }
  rd = rm_new(s);
  if (!rm_use(s, &in->lhs, &a)) {
    return 0;
  }
  if (target && target->kind == MTLC_TYPE_BOOL) {
    if (!rm_e_op(s, RISCV_OP_SLTU, rd, RISCV_ZERO, a)) {
      return 0;
    }
  } else if (strchr(text, '*') || !target || rv_type_is_aggregate(target)) {
    rd = a;
  } else {
    int width = rv_scalar_width(target, s->word, &is_unsigned);
    if (!rm_e_ext(s, rd, a, width, is_unsigned)) {
      return 0;
    }
  }
  return rm_store_dest(s, &in->dest, rd);
}

static int rm_branch_if_false(RmSel *s, const char *op, int is_unsigned,
                              int x, int y, int label) {
  RiscvOp lt = is_unsigned ? RISCV_OP_BLTU : RISCV_OP_BLT;
  RiscvOp ge = is_unsigned ? RISCV_OP_BGEU : RISCV_OP_BGE;
  if (strcmp(op, "<") == 0) {
    return rm_e_branch(s, ge, x, y, label);
  }
  if (strcmp(op, ">") == 0) {
    return rm_e_branch(s, ge, y, x, label);
  }
  if (strcmp(op, "<=") == 0) {
    return rm_e_branch(s, lt, y, x, label);
  }
  if (strcmp(op, ">=") == 0) {
    return rm_e_branch(s, lt, x, y, label);
  }
  if (strcmp(op, "==") == 0) {
    return rm_e_branch(s, RISCV_OP_BNE, x, y, label);
  }
  return rm_e_branch(s, RISCV_OP_BEQ, x, y, label);
}

static int rm_compare_branch(RmSel *s, const char *op, int is_unsigned,
                             const IROperand *a, const IROperand *b,
                             int label) {
  int x;
  int y;
  return rm_use(s, a, &x) && rm_use(s, b, &y) &&
         rm_branch_if_false(s, op, is_unsigned, x, y, label);
}

int rm_sel_select(RmSel *s, const IRInstruction *in) {
  int other = rm_label(s->m);
  int done = rm_label(s->m);
  int rd = rm_new(s);
  int test;
  int value;
  if (in->argument_count < 1) {
    return rm_decline(s, "a select has no alternative value");
  }
  if (in->text && in->argument_count > 1) {
    if (!rm_is_compare(in->text)) {
      return rm_decline(s, "'%s' is not a comparison", in->text);
    }
    if (!rm_compare_branch(s, in->text, in->is_unsigned, &in->lhs,
                           &in->arguments[1], other)) {
      return 0;
    }
  } else if (!rm_use(s, &in->lhs, &test) ||
             !rm_e_branch(s, RISCV_OP_BEQ, test, RISCV_ZERO, other)) {
    return 0;
  }
  return rm_use(s, &in->rhs, &value) && rm_e_mv(s, rd, value) &&
         rm_e_jump(s, done) && rm_e_label(s, other) &&
         rm_use(s, &in->arguments[0], &value) && rm_e_mv(s, rd, value) &&
         rm_e_label(s, done) && rm_store_dest(s, &in->dest, rd);
}

int rm_sel_fuse(RmSel *s, const IRInstruction *in, const IRInstruction *next) {
  RvValue *v;
  int label;
  int decided;
  if (in->op != IR_OP_BINARY || in->is_float || !in->text ||
      !rm_is_compare(in->text) || in->dest.kind != IR_OPERAND_TEMP ||
      next->op != IR_OP_BRANCH_ZERO || next->lhs.kind != IR_OPERAND_TEMP ||
      !in->dest.name || !next->lhs.name ||
      strcmp(in->dest.name, next->lhs.name) != 0) {
    return 0;
  }
  v = rv_value(&s->f, in->dest.name);
  if (!v || v->uses != 2) {
    return 0;
  }
  if (rm_check_proven(s, in)) {
    return 1;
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
  if (!rm_compare_branch(s, in->text, in->is_unsigned, &in->lhs, &in->rhs,
                         label)) {
    return -1;
  }
  if (next->cold_path && s->m->count > 0 &&
      s->m->code[s->m->count - 1].kind == RM_BRANCH &&
      s->m->code[s->m->count - 1].obj == label) {
    s->m->code[s->m->count - 1].flags |= RM_F_UNLIKELY;
  }
  return 1;
}

int rm_sel_branch(RmSel *s, const IRInstruction *in) {
  int label = rm_ir_label(s, in->text);
  int x;
  int y;
  if (rm_check_proven(s, in)) {
    return 1;
  }
  if (label == RM_NONE || !rm_use(s, &in->lhs, &x)) {
    return 0;
  }
  if (in->op == IR_OP_BRANCH_ZERO) {
    return rm_e_branch(s, RISCV_OP_BEQ, x, RISCV_ZERO, label);
  }
  return rm_use(s, &in->rhs, &y) &&
         rm_e_branch(s, RISCV_OP_BEQ, x, y, label);
}

int rm_word_compare(RmSel *s, const char *op, int is_unsigned, int a, int b,
                    int rd) {
  return rm_compare_regs(s, op, is_unsigned, a, b, rd);
}

int rm_word_compare_imm(RmSel *s, const char *op, int is_unsigned, int a,
                        int64_t value, int rd) {
  if (value == 0) {
    return -1;
  }
  return rm_compare_imm(s, op, is_unsigned, a, value, rd);
}

int rm_word_branch_if_false(RmSel *s, const char *op, int is_unsigned, int x,
                            int y, int label) {
  return rm_branch_if_false(s, op, is_unsigned, x, y, label);
}
