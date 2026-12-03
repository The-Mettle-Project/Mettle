#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/binary/riscv_mir_objective.h"

typedef struct {
  RiscvEmit *e;
  int ok;
  int join;
  int finish;
} RvUdiv;

static void rv_u_r(RvUdiv *u, RiscvOp op, int rd, int a, int b) {
  u->ok = u->ok && riscv_emit_r(u->e, op, rd, a, b);
}

static void rv_u_i(RvUdiv *u, RiscvOp op, int rd, int a, int64_t imm) {
  u->ok = u->ok && riscv_emit_i(u->e, op, rd, a, imm);
}

static void rv_u_b(RvUdiv *u, RiscvOp op, int a, int b, int label) {
  u->ok = u->ok && riscv_emit_branch(u->e, op, a, b, label);
}

static void rv_u_bind(RvUdiv *u, int label) {
  u->ok = u->ok && riscv_bind_label(u->e, label);
}

static int rv_u_label(RvUdiv *u) {
  int label = riscv_new_label(u->e);
  u->ok = u->ok && label >= 0;
  return label;
}

static void rv_u_mv(RvUdiv *u, int rd, int rs) {
  rv_u_i(u, RISCV_OP_ADDI, rd, rs, 0);
}

static void rv_u_ret(RvUdiv *u) {
  rv_u_i(u, RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, 0);
}

static void rv_u_clz_step(RvUdiv *u, int x, int s, int t, int bits) {
  int done = rv_u_label(u);
  rv_u_i(u, RISCV_OP_SRLI, t, x, 32 - bits);
  rv_u_b(u, RISCV_OP_BNE, t, RISCV_ZERO, done);
  rv_u_i(u, RISCV_OP_SLLI, x, x, bits);
  rv_u_i(u, RISCV_OP_ADDI, s, s, bits);
  rv_u_bind(u, done);
}

static void rv_u_normalize(RvUdiv *u, int x, int s, int t) {
  int done;
  if (riscv_emit_extensions(u->e) & RISCV_EXT_ZBB) {
    rv_u_i(u, RISCV_OP_CLZ, s, x, 0);
    rv_u_r(u, RISCV_OP_SLL, x, x, s);
    return;
  }
  rv_u_mv(u, s, RISCV_ZERO);
  rv_u_clz_step(u, x, s, t, 16);
  rv_u_clz_step(u, x, s, t, 8);
  rv_u_clz_step(u, x, s, t, 4);
  rv_u_clz_step(u, x, s, t, 2);
  done = rv_u_label(u);
  rv_u_b(u, RISCV_OP_BLT, x, RISCV_ZERO, done);
  rv_u_i(u, RISCV_OP_SLLI, x, x, 1);
  rv_u_i(u, RISCV_OP_ADDI, s, s, 1);
  rv_u_bind(u, done);
}

static void rv_u_low_half(RvUdiv *u, int rd, int rs) {
  rv_u_i(u, RISCV_OP_SLLI, rd, rs, 16);
  rv_u_i(u, RISCV_OP_SRLI, rd, rd, 16);
}

static void rv_u_correct(RvUdiv *u, int q, int r, int d, int m) {
  int done = rv_u_label(u);
  rv_u_b(u, RISCV_OP_BGEU, r, m, done);
  rv_u_i(u, RISCV_OP_ADDI, q, q, -1);
  rv_u_r(u, RISCV_OP_ADD, r, r, d);
  rv_u_b(u, RISCV_OP_BLTU, r, d, done);
  rv_u_b(u, RISCV_OP_BGEU, r, m, done);
  rv_u_i(u, RISCV_OP_ADDI, q, q, -1);
  rv_u_r(u, RISCV_OP_ADD, r, r, d);
  rv_u_bind(u, done);
  rv_u_r(u, RISCV_OP_SUB, r, r, m);
}

static void rv_u_digit(RvUdiv *u, int q, int part, int high) {
  rv_u_r(u, RISCV_OP_DIVU, q, RISCV_A1, RISCV_A4);
  rv_u_r(u, RISCV_OP_MUL, RISCV_T1, q, RISCV_A4);
  rv_u_r(u, RISCV_OP_SUB, RISCV_A1, RISCV_A1, RISCV_T1);
  rv_u_low_half(u, RISCV_T1, RISCV_A2);
  rv_u_r(u, RISCV_OP_MUL, RISCV_T1, q, RISCV_T1);
  rv_u_i(u, RISCV_OP_SLLI, RISCV_A1, RISCV_A1, 16);
  if (high) {
    rv_u_i(u, RISCV_OP_SRLI, part, RISCV_A0, 16);
  } else {
    rv_u_low_half(u, part, RISCV_A0);
  }
  rv_u_r(u, RISCV_OP_OR, RISCV_A1, RISCV_A1, part);
  rv_u_correct(u, q, RISCV_A1, RISCV_A2, RISCV_T1);
}

static void rv_u_qrnnd(RvUdiv *u) {
  rv_u_i(u, RISCV_OP_SRLI, RISCV_A4, RISCV_A2, 16);
  rv_u_digit(u, RISCV_T0, RISCV_A5, 1);
  rv_u_digit(u, RISCV_A5, RISCV_A0, 0);
  rv_u_i(u, RISCV_OP_SLLI, RISCV_T0, RISCV_T0, 16);
  rv_u_r(u, RISCV_OP_OR, RISCV_A0, RISCV_T0, RISCV_A5);
}

static void rv_u_shift_in(RvUdiv *u, int hi, int lo, int s, int t) {
  rv_u_r(u, RISCV_OP_SLL, hi, hi, s);
  rv_u_r(u, RISCV_OP_SUB, t, RISCV_ZERO, s);
  rv_u_r(u, RISCV_OP_SRL, t, lo, t);
  rv_u_r(u, RISCV_OP_OR, hi, hi, t);
}

static void rv_u_word(RvUdiv *u) {
  int nonzero = rv_u_label(u);
  int slow = rv_u_label(u);
  rv_u_b(u, RISCV_OP_BNE, RISCV_A2, RISCV_ZERO, nonzero);
  rv_u_mv(u, RISCV_A2, RISCV_A0);
  rv_u_mv(u, RISCV_A3, RISCV_A1);
  rv_u_i(u, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, -1);
  rv_u_i(u, RISCV_OP_ADDI, RISCV_A1, RISCV_ZERO, -1);
  rv_u_ret(u);
  rv_u_bind(u, nonzero);
  rv_u_b(u, RISCV_OP_BNE, RISCV_A1, RISCV_ZERO, slow);
  rv_u_r(u, RISCV_OP_REMU, RISCV_T0, RISCV_A0, RISCV_A2);
  rv_u_r(u, RISCV_OP_DIVU, RISCV_A0, RISCV_A0, RISCV_A2);
  rv_u_mv(u, RISCV_A2, RISCV_T0);
  rv_u_ret(u);
  rv_u_bind(u, slow);
}

static void rv_u_narrow(RvUdiv *u) {
  int small = rv_u_label(u);
  int go = rv_u_label(u);
  rv_u_mv(u, RISCV_T2, RISCV_ZERO);
  rv_u_b(u, RISCV_OP_BLTU, RISCV_A1, RISCV_A2, small);
  rv_u_r(u, RISCV_OP_DIVU, RISCV_T2, RISCV_A1, RISCV_A2);
  rv_u_r(u, RISCV_OP_MUL, RISCV_T0, RISCV_T2, RISCV_A2);
  rv_u_r(u, RISCV_OP_SUB, RISCV_A1, RISCV_A1, RISCV_T0);
  rv_u_bind(u, small);
  rv_u_normalize(u, RISCV_A2, RISCV_A3, RISCV_T0);
  rv_u_b(u, RISCV_OP_BEQ, RISCV_A3, RISCV_ZERO, go);
  rv_u_shift_in(u, RISCV_A1, RISCV_A0, RISCV_A3, RISCV_T0);
  rv_u_r(u, RISCV_OP_SLL, RISCV_A0, RISCV_A0, RISCV_A3);
  rv_u_bind(u, go);
  rv_u_bind(u, u->join);
  rv_u_qrnnd(u);
  rv_u_b(u, RISCV_OP_BLT, RISCV_A3, RISCV_ZERO, u->finish);
  rv_u_r(u, RISCV_OP_SRL, RISCV_A2, RISCV_A1, RISCV_A3);
  rv_u_mv(u, RISCV_A3, RISCV_ZERO);
  rv_u_mv(u, RISCV_A1, RISCV_T2);
  rv_u_ret(u);
}

static void rv_u_zero_quotient(RvUdiv *u, int label) {
  rv_u_bind(u, label);
  rv_u_mv(u, RISCV_A2, RISCV_A0);
  rv_u_mv(u, RISCV_A3, RISCV_A1);
  rv_u_mv(u, RISCV_A0, RISCV_ZERO);
  rv_u_mv(u, RISCV_A1, RISCV_ZERO);
  rv_u_ret(u);
}

static void rv_u_at_most_one(RvUdiv *u, int label, int zero) {
  int take = rv_u_label(u);
  rv_u_bind(u, label);
  rv_u_b(u, RISCV_OP_BLTU, RISCV_A3, RISCV_A1, take);
  rv_u_b(u, RISCV_OP_BLTU, RISCV_A0, RISCV_A2, zero);
  rv_u_bind(u, take);
  rv_u_r(u, RISCV_OP_SLTU, RISCV_T0, RISCV_A0, RISCV_A2);
  rv_u_r(u, RISCV_OP_SUB, RISCV_A2, RISCV_A0, RISCV_A2);
  rv_u_r(u, RISCV_OP_SUB, RISCV_A3, RISCV_A1, RISCV_A3);
  rv_u_r(u, RISCV_OP_SUB, RISCV_A3, RISCV_A3, RISCV_T0);
  rv_u_i(u, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 1);
  rv_u_mv(u, RISCV_A1, RISCV_ZERO);
  rv_u_ret(u);
}

static void rv_u_wide_setup(RvUdiv *u) {
  rv_u_r(u, RISCV_OP_SUB, RISCV_T0, RISCV_ZERO, RISCV_T2);
  rv_u_r(u, RISCV_OP_SRL, RISCV_T1, RISCV_A2, RISCV_T0);
  rv_u_r(u, RISCV_OP_OR, RISCV_A3, RISCV_A3, RISCV_T1);
  rv_u_r(u, RISCV_OP_SLL, RISCV_A2, RISCV_A2, RISCV_T2);
  rv_u_r(u, RISCV_OP_SRL, RISCV_T1, RISCV_A1, RISCV_T0);
  rv_u_shift_in(u, RISCV_A1, RISCV_A0, RISCV_T2, RISCV_T0);
  rv_u_r(u, RISCV_OP_SLL, RISCV_A0, RISCV_A0, RISCV_T2);
  rv_u_i(u, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, -RV_UDIV_FRAME);
  u->ok = u->ok &&
          riscv_emit_store(u->e, RISCV_OP_SW, RISCV_A0, RISCV_SP, 0) &&
          riscv_emit_store(u->e, RISCV_OP_SW, RISCV_A2, RISCV_SP, 4);
  rv_u_mv(u, RISCV_A0, RISCV_A1);
  rv_u_mv(u, RISCV_A1, RISCV_T1);
  rv_u_mv(u, RISCV_A2, RISCV_A3);
  rv_u_i(u, RISCV_OP_ADDI, RISCV_A3, RISCV_ZERO, -1);
  u->ok = u->ok && riscv_emit_jump(u->e, u->join);
}

static void rv_u_wide_finish(RvUdiv *u) {
  int fix = rv_u_label(u);
  int keep = rv_u_label(u);
  rv_u_bind(u, u->finish);
  u->ok = u->ok &&
          riscv_emit_load(u->e, RISCV_OP_LW, RISCV_A4, RISCV_SP, 0) &&
          riscv_emit_load(u->e, RISCV_OP_LW, RISCV_A5, RISCV_SP, 4);
  rv_u_i(u, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, RV_UDIV_FRAME);
  rv_u_r(u, RISCV_OP_MULHU, RISCV_T0, RISCV_A0, RISCV_A5);
  rv_u_r(u, RISCV_OP_MUL, RISCV_T1, RISCV_A0, RISCV_A5);
  rv_u_b(u, RISCV_OP_BLTU, RISCV_A1, RISCV_T0, fix);
  rv_u_b(u, RISCV_OP_BNE, RISCV_A1, RISCV_T0, keep);
  rv_u_b(u, RISCV_OP_BGEU, RISCV_A4, RISCV_T1, keep);
  rv_u_bind(u, fix);
  rv_u_i(u, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, -1);
  rv_u_r(u, RISCV_OP_SLTU, RISCV_A3, RISCV_T1, RISCV_A5);
  rv_u_r(u, RISCV_OP_SUB, RISCV_T1, RISCV_T1, RISCV_A5);
  rv_u_r(u, RISCV_OP_SUB, RISCV_T0, RISCV_T0, RISCV_A2);
  rv_u_r(u, RISCV_OP_SUB, RISCV_T0, RISCV_T0, RISCV_A3);
  rv_u_bind(u, keep);
  rv_u_r(u, RISCV_OP_SLTU, RISCV_A3, RISCV_A4, RISCV_T1);
  rv_u_r(u, RISCV_OP_SUB, RISCV_A4, RISCV_A4, RISCV_T1);
  rv_u_r(u, RISCV_OP_SUB, RISCV_A1, RISCV_A1, RISCV_T0);
  rv_u_r(u, RISCV_OP_SUB, RISCV_A1, RISCV_A1, RISCV_A3);
  rv_u_r(u, RISCV_OP_SRL, RISCV_A4, RISCV_A4, RISCV_T2);
  rv_u_r(u, RISCV_OP_SUB, RISCV_T0, RISCV_ZERO, RISCV_T2);
  rv_u_r(u, RISCV_OP_SLL, RISCV_T0, RISCV_A1, RISCV_T0);
  rv_u_r(u, RISCV_OP_OR, RISCV_A2, RISCV_A4, RISCV_T0);
  rv_u_r(u, RISCV_OP_SRL, RISCV_A3, RISCV_A1, RISCV_T2);
  rv_u_mv(u, RISCV_A1, RISCV_ZERO);
  rv_u_ret(u);
}

static void rv_u_wide(RvUdiv *u, int wide) {
  int zero = rv_u_label(u);
  int one = rv_u_label(u);
  rv_u_bind(u, wide);
  rv_u_b(u, RISCV_OP_BLTU, RISCV_A1, RISCV_A3, zero);
  rv_u_normalize(u, RISCV_A3, RISCV_T2, RISCV_T0);
  rv_u_b(u, RISCV_OP_BEQ, RISCV_T2, RISCV_ZERO, one);
  rv_u_wide_setup(u);
  rv_u_wide_finish(u);
  rv_u_at_most_one(u, one, zero);
  rv_u_zero_quotient(u, zero);
}

int rv_udiv_digits_wanted(const RvProgram *p) {
  return !rv_soft(p) && rm_objective() != RM_OBJECTIVE_SIZE;
}

int rv_udiv_digits(RvProgram *p) {
  RvUdiv u;
  int wide;
  u.e = p->e;
  u.ok = 1;
  wide = rv_u_label(&u);
  u.join = rv_u_label(&u);
  u.finish = rv_u_label(&u);
  rv_u_b(&u, RISCV_OP_BNE, RISCV_A3, RISCV_ZERO, wide);
  rv_u_word(&u);
  rv_u_narrow(&u);
  rv_u_wide(&u, wide);
  return u.ok;
}
