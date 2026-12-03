#include "codegen/binary/riscv_ir_internal.h"

#include <string.h>

RvValue *rv_home_value(RvFunc *f, const IROperand *op) {
  RvValue *v;
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name) {
    return NULL;
  }
  v = rv_value(f, op->name);
  return v && v->home ? v : NULL;
}

int rv_move(RvFunc *f, int rd, int rs) {
  return rd == rs || riscv_emit_i(f->e, RISCV_OP_ADDI, rd, rs, 0);
}

int rv_use(RvFunc *f, const IROperand *op, int scratch, int *reg) {
  RvValue *v = rv_home_value(f, op);
  if (v) {
    *reg = v->home;
    return 1;
  }
  *reg = scratch;
  return rv_load_operand(f, op, scratch);
}

static int rv_same_value(const IROperand *a, const IROperand *b) {
  return (b->kind == IR_OPERAND_TEMP || b->kind == IR_OPERAND_SYMBOL) &&
         a->name && b->name && strcmp(a->name, b->name) == 0;
}

static int rv_reads_dest(const IRInstruction *in) {
  size_t k;
  if (rv_same_value(&in->dest, &in->lhs) ||
      rv_same_value(&in->dest, &in->rhs)) {
    return 1;
  }
  for (k = 0; k < in->argument_count; k++) {
    if (rv_same_value(&in->dest, &in->arguments[k])) {
      return 1;
    }
  }
  return 0;
}

int rv_result_reg(RvFunc *f, const IRInstruction *in, int scratch) {
  RvValue *v = rv_home_value(f, &in->dest);
  return v && !rv_reads_dest(in) ? v->home : scratch;
}

int rv_home_store(RvFunc *f, const RvValue *v, int rs) {
  int is_unsigned = 0;
  int width;
  if (v->kind == RV_VAL_TEMP) {
    return rv_move(f, v->home, rs);
  }
  width = rv_scalar_width(v->type, f->p->word, &is_unsigned);
  return rv_canonicalize(f, v->home, rs, width, is_unsigned);
}

int rv_pair_home_load(RvFunc *f, const RvValue *v, int lo, int hi) {
  return rv_move(f, lo, v->home) &&
         (hi == RV_NO_REG || rv_move(f, hi, v->home_hi));
}

int rv_pair_home_store(RvFunc *f, const RvValue *v, int lo, int hi) {
  int is_unsigned = 0;
  int width = RV_SLOT;
  if (v->kind != RV_VAL_TEMP) {
    width = rv_scalar_width(v->type, f->p->word, &is_unsigned);
  }
  if (width >= RV_SLOT) {
    return rv_move(f, v->home, lo) && rv_move(f, v->home_hi, hi);
  }
  return rv_move(f, v->home, lo) &&
         rv_pair_canon(f, v->home, v->home_hi, width, is_unsigned);
}

int rv_pair_use(RvFunc *f, const IROperand *op, int lo, int hi, int *out) {
  RvValue *v = rv_home_value(f, op);
  if (v) {
    out[0] = v->home;
    out[1] = v->home_hi;
    return 1;
  }
  out[0] = lo;
  out[1] = hi;
  return rv_pair_load(f, op, lo, hi);
}

int rv_pair_result(RvFunc *f, const IRInstruction *in, int lo, int hi,
                   int *out) {
  RvValue *v = rv_home_value(f, &in->dest);
  if (v && !rv_reads_dest(in)) {
    out[0] = v->home;
    out[1] = v->home_hi;
  } else {
    out[0] = lo;
    out[1] = hi;
  }
  return 1;
}
