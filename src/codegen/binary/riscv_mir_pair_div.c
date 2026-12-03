#include "codegen/binary/riscv_mir_sel.h"

#define RM_SMALL_DIVISOR 65535

typedef struct {
  RmSel *s;
  int m;
  int lo;
  int hi;
  int q_lo;
  int q_hi;
  int r;
} RmDivide;

static int rm_t(RmSel *s) { return rm_new(s); }

static int rm_step16(RmDivide *d, int r, int part, int *q, int *rem) {
  RmSel *s = d->s;
  int shifted = rm_t(s);
  int t = rm_t(s);
  *rem = rm_t(s);
  if (!rm_e_imm(s, RISCV_OP_SLLI, shifted, r, 16) ||
      !rm_e_op(s, RISCV_OP_OR, t, shifted, part) ||
      !rm_e_op(s, RISCV_OP_REMU, *rem, t, d->m)) {
    return 0;
  }
  if (!q) {
    return 1;
  }
  *q = rm_t(s);
  return rm_e_op(s, RISCV_OP_DIVU, *q, t, d->m);
}

static int rm_halves16(RmSel *s, int x, int *high, int *low) {
  int mask = rm_t(s);
  *high = rm_t(s);
  *low = rm_t(s);
  return rm_e_imm(s, RISCV_OP_SRLI, *high, x, 16) &&
         rm_e_li(s, mask, 65535) && rm_e_op(s, RISCV_OP_AND, *low, x, mask);
}

static int rm_unsigned_small(RmDivide *d, int want_quotient) {
  RmSel *s = d->s;
  int r0 = rm_t(s);
  int l1;
  int l0;
  int r1;
  int q1;
  int q0;
  int joined = rm_t(s);
  if (!rm_e_op(s, RISCV_OP_REMU, r0, d->hi, d->m) ||
      !rm_halves16(s, d->lo, &l1, &l0) ||
      !rm_step16(d, r0, l1, want_quotient ? &q1 : NULL, &r1) ||
      !rm_step16(d, r1, l0, want_quotient ? &q0 : NULL, &d->r)) {
    return 0;
  }
  if (!want_quotient) {
    return 1;
  }
  d->q_hi = rm_t(s);
  d->q_lo = rm_t(s);
  return rm_e_op(s, RISCV_OP_DIVU, d->q_hi, d->hi, d->m) &&
         rm_e_imm(s, RISCV_OP_SLLI, joined, q1, 16) &&
         rm_e_op(s, RISCV_OP_OR, d->q_lo, joined, q0);
}

static int rm_conditional_negate(RmSel *s, int lo, int hi, int sign,
                                 int *out) {
  int xl = rm_t(s);
  int xh = rm_t(s);
  int borrow = rm_t(s);
  int dh = rm_t(s);
  out[0] = rm_t(s);
  out[1] = rm_t(s);
  return rm_e_op(s, RISCV_OP_XOR, xl, lo, sign) &&
         rm_e_op(s, RISCV_OP_XOR, xh, hi, sign) &&
         rm_e_op(s, RISCV_OP_SLTU, borrow, xl, sign) &&
         rm_e_op(s, RISCV_OP_SUB, out[0], xl, sign) &&
         rm_e_op(s, RISCV_OP_SUB, dh, xh, sign) &&
         rm_e_op(s, RISCV_OP_SUB, out[1], dh, borrow);
}

int rm_pair_small_divide(RmSel *s, int remainder, int is_unsigned,
                         const RmPair *x, int64_t m, int *lo, int *hi) {
  RmDivide d;
  int sign = RISCV_ZERO;
  int abs[2];
  int out[2];
  d.s = s;
  d.m = rm_t(s);
  d.lo = x->lo;
  d.hi = rm_pair_hi(s, x);
  if (d.hi == RM_NONE || !rm_e_li(s, d.m, m)) {
    return 0;
  }
  if (!is_unsigned) {
    sign = rm_t(s);
    if (!rm_e_imm(s, RISCV_OP_SRAI, sign, d.hi, 31) ||
        !rm_conditional_negate(s, x->lo, d.hi, sign, abs)) {
      return 0;
    }
    d.lo = abs[0];
    d.hi = abs[1];
  }
  if (!rm_unsigned_small(&d, !remainder)) {
    return 0;
  }
  if (remainder) {
    out[0] = d.r;
    out[1] = RISCV_ZERO;
  } else {
    out[0] = d.q_lo;
    out[1] = d.q_hi;
  }
  if (!is_unsigned && !rm_conditional_negate(s, out[0], out[1], sign, out)) {
    return 0;
  }
  *lo = out[0];
  *hi = out[1];
  return 1;
}

int rm_small_divisor(const RmPair *y) {
  return y->is_const && y->value >= 2 && y->value <= RM_SMALL_DIVISOR;
}
