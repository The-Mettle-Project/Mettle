#include "codegen/binary/riscv_mir_objective.h"
#include "codegen/binary/riscv_mir_sel.h"

#include <string.h>

typedef struct {
  RmPair x;
  RmPair y;
  int want_hi;
  int lo;
  int hi;
} RmWide;

static RmPair rm_wide_result(const RmWide *w) {
  RmPair d = rm_pair_implied(w->lo, RM_UPPER_ANY);
  if (w->want_hi) {
    d.kind = RM_HI_REG;
    d.hi = w->hi;
  }
  return d;
}

static int rm_fits12(int64_t v) { return v >= -2048 && v <= 2047; }

static int32_t rm_low_word(int64_t v) {
  return (int32_t)(uint32_t)(uint64_t)v;
}

static int rm_wide_add(RmSel *s, RmWide *w) {
  int carry;
  int sum;
  int xh;
  int yh;
  if (w->y.is_const && rm_fits12(rm_low_word(w->y.value))) {
    if (!rm_e_imm(s, RISCV_OP_ADDI, w->lo, w->x.lo, rm_low_word(w->y.value))) {
      return 0;
    }
  } else if (!rm_e_op(s, RISCV_OP_ADD, w->lo, w->x.lo, w->y.lo)) {
    return 0;
  }
  if (!w->want_hi) {
    return 1;
  }
  carry = rm_new(s);
  sum = rm_new(s);
  xh = rm_pair_hi(s, &w->x);
  yh = rm_pair_hi(s, &w->y);
  if (xh == RM_NONE || yh == RM_NONE ||
      !rm_e_op(s, RISCV_OP_SLTU, carry, w->lo, w->x.lo)) {
    return 0;
  }
  if (yh == RISCV_ZERO) {
    return rm_e_op(s, RISCV_OP_ADD, w->hi, xh, carry);
  }
  return rm_e_op(s, RISCV_OP_ADD, sum, xh, yh) &&
         rm_e_op(s, RISCV_OP_ADD, w->hi, sum, carry);
}

static int rm_wide_borrow(RmSel *s, const RmWide *w, int borrow) {
  int32_t c = rm_low_word(w->y.value);
  if (w->y.is_const && rm_fits12(c)) {
    return rm_e_imm(s, RISCV_OP_SLTIU, borrow, w->x.lo, c);
  }
  return rm_e_op(s, RISCV_OP_SLTU, borrow, w->x.lo, w->y.lo);
}

static int rm_wide_sub(RmSel *s, RmWide *w) {
  int32_t c = rm_low_word(w->y.value);
  int borrow;
  int diff;
  int xh;
  int yh;
  if (w->y.is_const && c != -2048 && rm_fits12(-(int64_t)c)) {
    if (!rm_e_imm(s, RISCV_OP_ADDI, w->lo, w->x.lo, -(int64_t)c)) {
      return 0;
    }
  } else if (!rm_e_op(s, RISCV_OP_SUB, w->lo, w->x.lo, w->y.lo)) {
    return 0;
  }
  if (!w->want_hi) {
    return 1;
  }
  borrow = rm_new(s);
  diff = rm_new(s);
  xh = rm_pair_hi(s, &w->x);
  yh = rm_pair_hi(s, &w->y);
  if (xh == RM_NONE || yh == RM_NONE || !rm_wide_borrow(s, w, borrow)) {
    return 0;
  }
  if (yh == RISCV_ZERO) {
    return rm_e_op(s, RISCV_OP_SUB, w->hi, xh, borrow);
  }
  return rm_e_op(s, RISCV_OP_SUB, diff, xh, yh) &&
         rm_e_op(s, RISCV_OP_SUB, w->hi, diff, borrow);
}

static int rm_mul_term(RmSel *s, int a, int b, int *acc) {
  int t;
  int sum;
  if (a == RISCV_ZERO || b == RISCV_ZERO) {
    return 1;
  }
  t = rm_new(s);
  sum = rm_new(s);
  if (!rm_e_op(s, RISCV_OP_MUL, t, a, b)) {
    return 0;
  }
  if (!rm_e_op(s, RISCV_OP_ADD, sum, *acc, t)) {
    return 0;
  }
  *acc = sum;
  return 1;
}

static int rm_wide_mul_narrow(RmSel *s, RmWide *w) {
  const RmPair *x = &w->x;
  const RmPair *y = &w->y;
  if (x->sign_ok && y->sign_ok) {
    return rm_e_op(s, RISCV_OP_MULH, w->hi, x->lo, y->lo);
  }
  if (x->zero_ok && y->zero_ok) {
    return rm_e_op(s, RISCV_OP_MULHU, w->hi, x->lo, y->lo);
  }
  if (x->sign_ok && y->zero_ok) {
    return rm_e_op(s, RISCV_OP_MULHSU, w->hi, x->lo, y->lo);
  }
  return rm_e_op(s, RISCV_OP_MULHSU, w->hi, y->lo, x->lo);
}

static int rm_word_log2(uint32_t v) {
  int k;
  if (v == 0 || (v & (v - 1)) != 0) {
    return -1;
  }
  for (k = 0; !((v >> k) & 1u); k++) {
  }
  return k;
}

static int rm_mul_const_term(RmSel *s, int a, uint32_t c, int creg,
                             int *acc) {
  int k = rm_word_log2(c);
  int t;
  int sum;
  if (c == 0 || a == RISCV_ZERO) {
    return 1;
  }
  if (k < 0) {
    return creg != RM_NONE && rm_mul_term(s, a, creg, acc);
  }
  t = a;
  if (k > 0) {
    t = rm_new(s);
    if (!rm_e_imm(s, RISCV_OP_SLLI, t, a, k)) {
      return 0;
    }
  }
  sum = rm_new(s);
  if (!rm_e_op(s, RISCV_OP_ADD, sum, *acc, t)) {
    return 0;
  }
  *acc = sum;
  return 1;
}

static int rm_wide_mul_const(RmSel *s, RmWide *w, const RmPair *x,
                             const RmPair *y) {
  uint32_t lo = (uint32_t)(uint64_t)y->value;
  uint32_t hi = (uint32_t)((uint64_t)y->value >> 32);
  int k = rm_word_log2(lo);
  int acc = rm_new(s);
  int xh;
  if (k >= 0) {
    if (!rm_e_imm(s, RISCV_OP_SLLI, w->lo, x->lo, k)) {
      return 0;
    }
    if (!w->want_hi) {
      return 1;
    }
    if (k == 0 ? !rm_e_li(s, acc, 0)
               : !rm_e_imm(s, RISCV_OP_SRLI, acc, x->lo, 32 - k)) {
      return 0;
    }
  } else {
    if (!rm_e_op(s, RISCV_OP_MUL, w->lo, x->lo, y->lo)) {
      return 0;
    }
    if (!w->want_hi) {
      return 1;
    }
    if (!rm_e_op(s, RISCV_OP_MULHU, acc, x->lo, y->lo)) {
      return 0;
    }
  }
  xh = rm_pair_hi(s, x);
  return xh != RM_NONE &&
         rm_mul_const_term(s, x->lo, hi,
                           rm_word_log2(hi) < 0 && hi ? rm_pair_hi(s, y)
                                                      : RM_NONE,
                           &acc) &&
         rm_mul_const_term(s, xh, lo, y->lo, &acc) && rm_e_mv(s, w->hi, acc);
}

static int rm_wide_mul(RmSel *s, RmWide *w) {
  int acc;
  int xh;
  int yh;
  int narrow = (w->x.sign_ok || w->x.zero_ok) && (w->y.sign_ok || w->y.zero_ok);
  if (!narrow && w->y.is_const) {
    return rm_wide_mul_const(s, w, &w->x, &w->y);
  }
  if (!narrow && w->x.is_const) {
    return rm_wide_mul_const(s, w, &w->y, &w->x);
  }
  if (!rm_e_op(s, RISCV_OP_MUL, w->lo, w->x.lo, w->y.lo)) {
    return 0;
  }
  if (!w->want_hi) {
    return 1;
  }
  if ((w->x.sign_ok || w->x.zero_ok) && (w->y.sign_ok || w->y.zero_ok)) {
    return rm_wide_mul_narrow(s, w);
  }
  acc = rm_new(s);
  xh = rm_pair_hi(s, &w->x);
  yh = rm_pair_hi(s, &w->y);
  return xh != RM_NONE && yh != RM_NONE &&
         rm_e_op(s, RISCV_OP_MULHU, acc, w->x.lo, w->y.lo) &&
         rm_mul_term(s, w->x.lo, yh, &acc) &&
         rm_mul_term(s, xh, w->y.lo, &acc) && rm_e_mv(s, w->hi, acc);
}

static int rm_wide_known_half(RmSel *s, RiscvOp op, int d, int x,
                              int32_t c) {
  if ((op == RISCV_OP_AND && c == -1) ||
      (op != RISCV_OP_AND && c == 0)) {
    return rm_e_mv(s, d, x);
  }
  if (op == RISCV_OP_AND && c == 0) {
    return rm_e_li(s, d, 0);
  }
  if (op == RISCV_OP_OR && c == -1) {
    return rm_e_li(s, d, -1);
  }
  return -1;
}

static int rm_wide_half(RmSel *s, RiscvOp op, RiscvOp op_imm, int d, int x,
                        int32_t c, int y) {
  int known = rm_wide_known_half(s, op, d, x, c);
  if (known >= 0) {
    return known;
  }
  if (rm_fits12(c)) {
    return rm_e_imm(s, op_imm, d, x, c);
  }
  return y != RM_NONE && rm_e_op(s, op, d, x, y);
}

static int rm_wide_bits(RmSel *s, RmWide *w, RiscvOp op, RiscvOp op_imm) {
  int xh;
  int yh;
  int32_t c = rm_low_word(w->y.value);
  if (w->y.is_const) {
    if (!rm_wide_half(s, op, op_imm, w->lo, w->x.lo, c, w->y.lo)) {
      return 0;
    }
  } else if (!rm_e_op(s, op, w->lo, w->x.lo, w->y.lo)) {
    return 0;
  }
  if (!w->want_hi) {
    return 1;
  }
  xh = rm_pair_hi(s, &w->x);
  if (xh != RM_NONE && w->y.is_const) {
    int32_t ch = (int32_t)(uint32_t)((uint64_t)w->y.value >> 32);
    int known = rm_wide_known_half(s, op, w->hi, xh, ch);
    if (known >= 0) {
      return known;
    }
  }
  yh = rm_pair_hi(s, &w->y);
  return xh != RM_NONE && yh != RM_NONE && rm_e_op(s, op, w->hi, xh, yh);
}

int rm_pair_shift_any(RmSel *s, int left, int is_unsigned, const int *x,
                      int amount, int *d);

static int rm_shift_small_left(RmSel *s, const int *x, int k, int *d) {
  int a = rm_new(s);
  int b = rm_new(s);
  return rm_e_imm(s, RISCV_OP_SLLI, a, x[1], k) &&
         rm_e_imm(s, RISCV_OP_SRLI, b, x[0], 32 - k) &&
         rm_e_op(s, RISCV_OP_OR, d[1], a, b) &&
         rm_e_imm(s, RISCV_OP_SLLI, d[0], x[0], k);
}

static int rm_shift_small_right(RmSel *s, const int *x, int k, int u,
                                int *d) {
  int a = rm_new(s);
  int b = rm_new(s);
  return rm_e_imm(s, RISCV_OP_SRLI, a, x[0], k) &&
         rm_e_imm(s, RISCV_OP_SLLI, b, x[1], 32 - k) &&
         rm_e_op(s, RISCV_OP_OR, d[0], a, b) &&
         rm_e_imm(s, u ? RISCV_OP_SRLI : RISCV_OP_SRAI, d[1], x[1], k);
}

static int rm_shift_big(RmSel *s, int left, int u, const int *x, int k,
                        int *d) {
  if (left) {
    d[0] = RISCV_ZERO;
    return k == 0 ? rm_e_mv(s, d[1], x[0])
                  : rm_e_imm(s, RISCV_OP_SLLI, d[1], x[0], k);
  }
  if (k == 0 ? !rm_e_mv(s, d[0], x[1])
             : !rm_e_imm(s, u ? RISCV_OP_SRLI : RISCV_OP_SRAI, d[0], x[1],
                         k)) {
    return 0;
  }
  if (u) {
    d[1] = RISCV_ZERO;
    return 1;
  }
  return rm_e_imm(s, RISCV_OP_SRAI, d[1], x[1], 31);
}

static int rm_wide_shift_const(RmSel *s, RmWide *w, int left, int u) {
  int k = (int)(w->y.value & 63);
  int x[2];
  int d[2];
  x[0] = w->x.lo;
  x[1] = rm_pair_hi(s, &w->x);
  d[0] = w->lo;
  d[1] = w->hi;
  if (x[1] == RM_NONE) {
    return 0;
  }
  if (k == 0) {
    return rm_e_mv(s, w->lo, x[0]) && rm_e_mv(s, w->hi, x[1]);
  }
  if (k >= 32) {
    if (!rm_shift_big(s, left, u, x, k - 32, d)) {
      return 0;
    }
  } else if (!(left ? rm_shift_small_left(s, x, k, d)
                    : rm_shift_small_right(s, x, k, u, d))) {
    return 0;
  }
  return rm_e_mv(s, w->lo, d[0]) && rm_e_mv(s, w->hi, d[1]);
}

static int rm_wide_shift_implied(RmSel *s, RmWide *w, int u, RmPair *out) {
  int k = (int)(w->y.value & 63);
  RmUpper upper;
  if (k == 0 || k >= 32) {
    return 0;
  }
  if (w->x.zero_ok) {
    upper = w->x.sign_ok ? RM_UPPER_ZERO_SIGN : RM_UPPER_ZERO;
  } else if (w->x.sign_ok && !u) {
    upper = RM_UPPER_SIGN;
  } else {
    return 0;
  }
  *out = rm_pair_implied(w->lo, upper);
  return rm_e_imm(s, upper == RM_UPPER_SIGN ? RISCV_OP_SRAI : RISCV_OP_SRLI,
                  w->lo, w->x.lo, k)
             ? 1
             : -1;
}

static int rm_wide_shift(RmSel *s, RmWide *w, int left, int u) {
  int x[2];
  int d[2];
  if (w->y.is_const) {
    return rm_wide_shift_const(s, w, left, u);
  }
  x[0] = w->x.lo;
  x[1] = rm_pair_hi(s, &w->x);
  return x[1] != RM_NONE &&
         rm_pair_shift_any(s, left, u, x, w->y.lo, d) &&
         rm_e_mv(s, w->lo, d[0]) && rm_e_mv(s, w->hi, d[1]);
}

static int rm_shift_variable_small(RmSel *s, int left, int u, const int *x,
                                   int amount, int *d) {
  int a = rm_new(s);
  int b = rm_new(s);
  int c = rm_new(s);
  int e = rm_new(s);
  int g = rm_new(s);
  if (left) {
    return rm_e_op(s, RISCV_OP_SLL, a, x[1], amount) &&
           rm_e_imm(s, RISCV_OP_SRLI, b, x[0], 1) &&
           rm_e_imm(s, RISCV_OP_XORI, c, amount, 31) &&
           rm_e_op(s, RISCV_OP_SRL, e, b, c) &&
           rm_e_op(s, RISCV_OP_OR, g, a, e) && rm_e_mv(s, d[1], g) &&
           rm_e_op(s, RISCV_OP_SLL, d[0], x[0], amount);
  }
  return rm_e_op(s, RISCV_OP_SRL, a, x[0], amount) &&
         rm_e_imm(s, RISCV_OP_SLLI, b, x[1], 1) &&
         rm_e_imm(s, RISCV_OP_XORI, c, amount, 31) &&
         rm_e_op(s, RISCV_OP_SLL, e, b, c) &&
         rm_e_op(s, RISCV_OP_OR, g, a, e) && rm_e_mv(s, d[0], g) &&
         rm_e_op(s, u ? RISCV_OP_SRL : RISCV_OP_SRA, d[1], x[1], amount);
}

static int rm_shift_variable_big(RmSel *s, int left, int u, const int *x,
                                 int amount, int *d) {
  if (left) {
    return rm_e_op(s, RISCV_OP_SLL, d[1], x[0], amount) &&
           rm_e_li(s, d[0], 0);
  }
  if (!rm_e_op(s, u ? RISCV_OP_SRL : RISCV_OP_SRA, d[0], x[1], amount)) {
    return 0;
  }
  return u ? rm_e_li(s, d[1], 0) : rm_e_imm(s, RISCV_OP_SRAI, d[1], x[1], 31);
}

int rm_pair_shift_any(RmSel *s, int left, int is_unsigned, const int *x,
                      int amount, int *d) {
  int big = rm_label(s->m);
  int done = rm_label(s->m);
  int test = rm_new(s);
  d[0] = rm_new(s);
  d[1] = rm_new(s);
  return rm_e_imm(s, RISCV_OP_ANDI, test, amount, 32) &&
         rm_e_branch(s, RISCV_OP_BNE, test, RISCV_ZERO, big) &&
         rm_shift_variable_small(s, left, is_unsigned, x, amount, d) &&
         rm_e_jump(s, done) && rm_e_label(s, big) &&
         rm_shift_variable_big(s, left, is_unsigned, x, amount, d) &&
         rm_e_label(s, done);
}

static int rm_wide_divide(RmSel *s, const IRInstruction *in, RmWide *w,
                          int u) {
  int remainder = in->text[0] == '%';
  int regs[4] = {RISCV_A0, RISCV_A1, RISCV_A2, RISCV_A3};
  int values[4];
  int lo_out = remainder ? RISCV_A2 : RISCV_A0;
  int hi_out = remainder ? RISCV_A3 : RISCV_A1;
  values[0] = w->x.lo;
  values[1] = rm_pair_hi(s, &w->x);
  values[2] = w->y.lo;
  values[3] = rm_pair_hi(s, &w->y);
  if (values[1] == RM_NONE || values[3] == RM_NONE) {
    return 0;
  }
  w->want_hi = 1;
  return rm_routine_call(s, u ? RV_UDIV_NAME : RV_SDIV_NAME, regs, values,
                         4) &&
         rm_e_mv(s, w->lo, lo_out) && rm_e_mv(s, w->hi, hi_out);
}

static int rm_wide_divide_narrow(const IRInstruction *in, const RmWide *w,
                                 int u) {
  int remainder = in->text[0] == '%' || !w->want_hi;
  if (u) {
    return w->x.zero_ok && w->y.zero_ok;
  }
  return w->x.sign_ok && w->y.sign_ok &&
         (remainder || (w->y.is_const && w->y.value != -1));
}

static int rm_wide_divide_word(RmSel *s, const IRInstruction *in,
                               const RmWide *w, int u, RmPair *d) {
  RiscvOp op = in->text[0] == '/' ? (u ? RISCV_OP_DIVU : RISCV_OP_DIV)
                                  : (u ? RISCV_OP_REMU : RISCV_OP_REM);
  int zero;
  if (!rm_e_op(s, op, w->lo, w->x.lo, w->y.lo)) {
    return 0;
  }
  *d = rm_pair_implied(w->lo, u ? RM_UPPER_ZERO : RM_UPPER_SIGN);
  if (!u || in->text[0] != '/' || !w->want_hi ||
      (w->y.is_const && w->y.value != 0)) {
    return 1;
  }
  zero = rm_new(s);
  d->kind = RM_HI_REG;
  d->hi = w->hi;
  return rm_e_imm(s, RISCV_OP_SLTIU, zero, w->y.lo, 1) &&
         rm_e_op(s, RISCV_OP_SUB, w->hi, RISCV_ZERO, zero);
}

static int rm_power_of_two(const RmPair *y) {
  int k;
  if (!y->is_const || y->value < 2) {
    return 0;
  }
  for (k = 1; k < 63; k++) {
    if (y->value == (int64_t)1 << k) {
      return k;
    }
  }
  return 0;
}

static int rm_wide_add_pairs(RmSel *s, const int *x, const int *y, int *d) {
  int carry = rm_new(s);
  int sum = rm_new(s);
  d[0] = rm_new(s);
  d[1] = rm_new(s);
  return rm_e_op(s, RISCV_OP_ADD, d[0], x[0], y[0]) &&
         rm_e_op(s, RISCV_OP_SLTU, carry, d[0], x[0]) &&
         rm_e_op(s, RISCV_OP_ADD, sum, x[1], y[1]) &&
         rm_e_op(s, RISCV_OP_ADD, d[1], sum, carry);
}

static int rm_signed_bias(RmSel *s, const int *x, int k, int *bias) {
  int sign = rm_new(s);
  if (!rm_e_imm(s, RISCV_OP_SRAI, sign, x[1], 31)) {
    return 0;
  }
  if (k <= 32) {
    bias[1] = RISCV_ZERO;
    bias[0] = sign;
    if (k == 32) {
      return 1;
    }
    bias[0] = rm_new(s);
    return rm_e_imm(s, RISCV_OP_SRLI, bias[0], sign, 32 - k);
  }
  bias[0] = sign;
  bias[1] = rm_new(s);
  return rm_e_imm(s, RISCV_OP_SRLI, bias[1], sign, 64 - k);
}

static int rm_shift_pair_const(RmSel *s, const int *x, int k, int left,
                               int u, int *d) {
  RmWide t;
  memset(&t, 0, sizeof(t));
  t.x = rm_pair_implied(x[0], RM_UPPER_ANY);
  t.x.kind = RM_HI_REG;
  t.x.hi = x[1];
  t.y.is_const = 1;
  t.y.value = k;
  t.want_hi = 1;
  t.lo = d[0] = rm_new(s);
  t.hi = d[1] = rm_new(s);
  return rm_wide_shift_const(s, &t, left, u);
}

static int rm_wide_pow2_unsigned(RmSel *s, const IRInstruction *in,
                                 RmWide *w, const int *x, int k) {
  int mask_lo = rm_new(s);
  int mask_hi = rm_new(s);
  int d[2];
  if (in->text[0] == '/') {
    return rm_shift_pair_const(s, x, k, 0, 1, d) && rm_e_mv(s, w->lo, d[0]) &&
           rm_e_mv(s, w->hi, d[1]);
  }
  if (k >= 32) {
    return rm_e_mv(s, w->lo, x[0]) &&
           rm_e_li(s, mask_hi, (int64_t)(((uint64_t)1 << (k - 32)) - 1)) &&
           rm_e_op(s, RISCV_OP_AND, w->hi, x[1], mask_hi);
  }
  return rm_e_li(s, mask_lo, (int64_t)(int32_t)(((uint32_t)1 << k) - 1)) &&
         rm_e_op(s, RISCV_OP_AND, w->lo, x[0], mask_lo) &&
         rm_e_li(s, w->hi, 0);
}

static int rm_wide_pow2_signed(RmSel *s, const IRInstruction *in, RmWide *w,
                               const int *x, int k) {
  int bias[2];
  int t[2];
  int q[2];
  int back[2];
  int borrow = rm_new(s);
  int diff = rm_new(s);
  if (!rm_signed_bias(s, x, k, bias) || !rm_wide_add_pairs(s, x, bias, t) ||
      !rm_shift_pair_const(s, t, k, 0, 0, q)) {
    return 0;
  }
  if (in->text[0] == '/') {
    return rm_e_mv(s, w->lo, q[0]) && rm_e_mv(s, w->hi, q[1]);
  }
  return rm_shift_pair_const(s, q, k, 1, 0, back) &&
         rm_e_op(s, RISCV_OP_SLTU, borrow, x[0], back[0]) &&
         rm_e_op(s, RISCV_OP_SUB, w->lo, x[0], back[0]) &&
         rm_e_op(s, RISCV_OP_SUB, diff, x[1], back[1]) &&
         rm_e_op(s, RISCV_OP_SUB, w->hi, diff, borrow);
}

static int rm_wide_pow2(RmSel *s, const IRInstruction *in, RmWide *w, int u,
                        int k) {
  int x[2];
  x[0] = w->x.lo;
  x[1] = rm_pair_hi(s, &w->x);
  w->want_hi = 1;
  if (x[1] == RM_NONE) {
    return 0;
  }
  return u ? rm_wide_pow2_unsigned(s, in, w, x, k)
           : rm_wide_pow2_signed(s, in, w, x, k);
}

static int rm_wide_op(RmSel *s, const IRInstruction *in, RmWide *w, int u) {
  switch (in->text[0]) {
  case '+':
    return rm_wide_add(s, w);
  case '-':
    return rm_wide_sub(s, w);
  case '*':
    return rm_wide_mul(s, w);
  case '&':
    return rm_wide_bits(s, w, RISCV_OP_AND, RISCV_OP_ANDI);
  case '|':
    return rm_wide_bits(s, w, RISCV_OP_OR, RISCV_OP_ORI);
  case '^':
    return rm_wide_bits(s, w, RISCV_OP_XOR, RISCV_OP_XORI);
  case '<':
    w->want_hi = 1;
    return rm_wide_shift(s, w, 1, u);
  case '>':
    w->want_hi = 1;
    return rm_wide_shift(s, w, 0, u);
  default:
    return rm_wide_divide(s, in, w, u);
  }
}

static int rm_wide_power_mask(RmSel *s, const RmWide *w, const int *x,
                              int *d) {
  int p[2];
  int zero = rm_new(s);
  int lo = rm_new(s);
  int hi = rm_new(s);
  p[0] = w->y.lo;
  p[1] = rm_pair_hi(s, &w->y);
  d[0] = rm_new(s);
  d[1] = rm_new(s);
  return p[1] != RM_NONE && rm_e_imm(s, RISCV_OP_SLTIU, zero, p[0], 1) &&
         rm_e_imm(s, RISCV_OP_ADDI, lo, p[0], -1) &&
         rm_e_op(s, RISCV_OP_SUB, hi, p[1], zero) &&
         rm_e_op(s, RISCV_OP_AND, d[0], x[0], lo) &&
         rm_e_op(s, RISCV_OP_AND, d[1], x[1], hi);
}

static int rm_wide_power(RmSel *s, const IRInstruction *in, RmWide *w,
                         const IROperand *amount) {
  RmPair k;
  RmPair r;
  int x[2];
  int d[2];
  x[0] = w->x.lo;
  x[1] = rm_pair_hi(s, &w->x);
  if (x[1] == RM_NONE || !rm_pair_use(s, amount, &k)) {
    return 0;
  }
  if (in->text[0] == '/' ? !rm_pair_shift_any(s, 0, 1, x, k.lo, d)
                         : !rm_wide_power_mask(s, w, x, d)) {
    return 0;
  }
  r = rm_pair_implied(d[0], RM_UPPER_ANY);
  r.kind = RM_HI_REG;
  r.hi = d[1];
  return rm_pair_store_dest(s, &in->dest, &r);
}

int rm_pair_wide_arith(RmSel *s, const IRInstruction *in, int op_unsigned) {
  RmWide w;
  RmPair d;
  memset(&w, 0, sizeof(w));
  if (!rm_pair_use(s, &in->lhs, &w.x) || !rm_pair_use(s, &in->rhs, &w.y)) {
    return 0;
  }
  w.want_hi = rm_pair_wants_hi(s, &in->dest);
  w.lo = rm_new(s);
  w.hi = rm_new(s);
  if (rm_objective() != RM_OBJECTIVE_SIZE && rm_power_divisor(s, in)) {
    return rm_wide_power(s, in, &w, rm_power_divisor(s, in));
  }
  if ((in->text[0] == '/' || in->text[0] == '%') &&
      rm_wide_divide_narrow(in, &w, op_unsigned)) {
    return rm_wide_divide_word(s, in, &w, op_unsigned, &d) &&
           rm_pair_store_dest(s, &in->dest, &d);
  }
  if ((in->text[0] == '/' || in->text[0] == '%') && rm_power_of_two(&w.y)) {
    if (!rm_wide_pow2(s, in, &w, op_unsigned, rm_power_of_two(&w.y))) {
      return 0;
    }
    d = rm_wide_result(&w);
    return rm_pair_store_dest(s, &in->dest, &d);
  }
  if ((in->text[0] == '/' || in->text[0] == '%') && rm_small_divisor(&w.y)) {
    int lo;
    int hi;
    if (!rm_pair_small_divide(s, in->text[0] == '%', op_unsigned, &w.x,
                              w.y.value, &lo, &hi)) {
      return 0;
    }
    d = rm_pair_implied(lo, RM_UPPER_ANY);
    d.kind = RM_HI_REG;
    d.hi = hi;
    return rm_pair_store_dest(s, &in->dest, &d);
  }
  if (in->text[0] == '>' && w.y.is_const) {
    int implied = rm_wide_shift_implied(s, &w, op_unsigned, &d);
    if (implied < 0) {
      return 0;
    }
    if (implied) {
      return rm_pair_store_dest(s, &in->dest, &d);
    }
  }
  if (!rm_wide_op(s, in, &w, op_unsigned)) {
    return 0;
  }
  d = rm_wide_result(&w);
  return rm_pair_store_dest(s, &in->dest, &d);
}
