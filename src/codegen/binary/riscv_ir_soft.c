#include "codegen/binary/riscv_ir_internal.h"
#include "codegen/binary/riscv_mir.h"
#include "codegen/binary/riscv_mir_objective.h"

#include <stdio.h>
#include <string.h>

#define RV_SOFT_STEP 4

static const char *const rv_soft_names[RV_SOFT_COUNT] = {
    "__mettle_rv_mul",    "__mettle_rv_mulhu", "__mettle_rv_mulh",
    "__mettle_rv_mulhsu", "__mettle_rv_divu",  "__mettle_rv_div",
    "__mettle_rv_mulw",   "__mettle_rv_divw",  "__mettle_rv_divuw"};

typedef struct {
  RiscvOp op;
  int kind;
  int second;
} RvSoftMap;

static const RvSoftMap rv_soft_map[] = {
    {RISCV_OP_MUL, RV_SOFT_MUL, 0},       {RISCV_OP_MULHU, RV_SOFT_MULHU, 1},
    {RISCV_OP_MULH, RV_SOFT_MULH, 1},     {RISCV_OP_MULHSU, RV_SOFT_MULHSU, 1},
    {RISCV_OP_DIVU, RV_SOFT_DIVU, 0},     {RISCV_OP_REMU, RV_SOFT_DIVU, 1},
    {RISCV_OP_DIV, RV_SOFT_DIV, 0},       {RISCV_OP_REM, RV_SOFT_DIV, 1},
    {RISCV_OP_MULW, RV_SOFT_MULW, 0},     {RISCV_OP_DIVW, RV_SOFT_DIVW, 0},
    {RISCV_OP_REMW, RV_SOFT_DIVW, 1},     {RISCV_OP_DIVUW, RV_SOFT_DIVUW, 0},
    {RISCV_OP_REMUW, RV_SOFT_DIVUW, 1}};

static int rv_soft_step(void) {
  return rm_objective() == RM_OBJECTIVE_SIZE ? 1 : RV_SOFT_STEP;
}

int rv_soft(const RvProgram *p) {
  return (riscv_emit_extensions(p->e) & RISCV_EXT_M) == 0;
}

int rv_soft_level(const RvProgram *p) {
  RiscvExtSet ext = riscv_isa_implied(riscv_emit_extensions(p->e));
  if (!rv_soft(p)) {
    return 0;
  }
  return (ext & RISCV_EXT_ZMMUL) ? 1 : 2;
}

static int rv_soft_is_mul(int kind) {
  return kind == RV_SOFT_MUL || kind == RV_SOFT_MULHU ||
         kind == RV_SOFT_MULH || kind == RV_SOFT_MULHSU ||
         kind == RV_SOFT_MULW;
}

int rv_soft_kind(RiscvOp op, int *second) {
  size_t i;
  for (i = 0; i < sizeof(rv_soft_map) / sizeof(rv_soft_map[0]); i++) {
    if (rv_soft_map[i].op == op) {
      if (rv_soft_is_mul(rv_soft_map[i].kind) && !rm_soft_mul()) {
        return -1;
      }
      if (second) {
        *second = rv_soft_map[i].second;
      }
      return rv_soft_map[i].kind;
    }
  }
  return -1;
}

const char *rv_soft_name(int kind) {
  return kind >= 0 && kind < RV_SOFT_COUNT ? rv_soft_names[kind] : NULL;
}

RvRoutine *rv_soft_routine(RvProgram *p, const char *name) {
  int i;
  for (i = 0; name && i < RV_SOFT_COUNT; i++) {
    if (strcmp(name, rv_soft_names[i]) == 0) {
      return &p->soft[i];
    }
  }
  return NULL;
}

int rv_soft_label(RvProgram *p, int kind) {
  RvRoutine *r = &p->soft[kind];
  if (r->label < 0) {
    r->label = riscv_new_label(p->e);
  }
  r->used = 1;
  return r->label;
}

static int rv_soft_mv(RiscvEmit *e, int rd, int rs) {
  return rd == rs || riscv_emit_i(e, RISCV_OP_ADDI, rd, rs, 0);
}

static int rv_soft_bytes(const RiscvEmit *e) { return e->xlen / 8; }

static int rv_soft_top(const RiscvEmit *e) { return e->xlen - 1; }

static int rv_soft_load(RiscvEmit *e, int reg, int slot) {
  return riscv_emit_load(e, e->xlen == 64 ? RISCV_OP_LD : RISCV_OP_LW, reg,
                         RISCV_SP, (int64_t)slot * rv_soft_bytes(e));
}

static int rv_soft_store(RiscvEmit *e, int reg, int slot) {
  return riscv_emit_store(e, e->xlen == 64 ? RISCV_OP_SD : RISCV_OP_SW, reg,
                          RISCV_SP, (int64_t)slot * rv_soft_bytes(e));
}

static int rv_soft_restore(RiscvEmit *e, int rd, int reg, int slot) {
  return rd == reg || rv_soft_load(e, reg, slot);
}

static int rv_soft_args(RiscvEmit *e, int rs1, int rs2) {
  if (!rv_soft_mv(e, RISCV_A0, rs1)) {
    return 0;
  }
  if (rs2 == RISCV_A0 && rs1 != RISCV_A0) {
    return rv_soft_load(e, RISCV_A1, 2);
  }
  return rv_soft_mv(e, RISCV_A1, rs2);
}

int rv_soft_op(RvProgram *p, RiscvEmit *e, RiscvOp op, int rd, int rs1,
               int rs2) {
  int second = 0;
  int kind = rv_soft_kind(op, &second);
  int label;
  if (!rv_soft(p) || kind < 0) {
    return riscv_emit_r(e, op, rd, rs1, rs2);
  }
  if (e != p->e) {
    riscv_fail(e, "a multiply or divide without M needs the program's own "
                  "emitter");
    return 0;
  }
  label = rv_soft_label(p, kind);
  return label >= 0 &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP,
                      -4 * rv_soft_bytes(e)) &&
         rv_soft_store(e, RISCV_RA, 3) && rv_soft_store(e, RISCV_A0, 2) &&
         rv_soft_store(e, RISCV_A1, 1) && rv_soft_args(e, rs1, rs2) &&
         riscv_emit_call(e, label) &&
         rv_soft_mv(e, rd, second ? RISCV_A1 : RISCV_A0) &&
         rv_soft_restore(e, rd, RISCV_RA, 3) &&
         rv_soft_restore(e, rd, RISCV_A0, 2) &&
         rv_soft_restore(e, rd, RISCV_A1, 1) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP,
                      4 * rv_soft_bytes(e));
}

static int rv_soft_frame(RiscvEmit *e, const int *regs, int count,
                         int restore) {
  int i;
  int size = rv_soft_bytes(e) * count;
  if (!restore && !riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, -size)) {
    return 0;
  }
  for (i = 0; i < count; i++) {
    if (!(restore ? rv_soft_load(e, regs[i], i)
                  : rv_soft_store(e, regs[i], i))) {
      return 0;
    }
  }
  return !restore || riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, size);
}

static int rv_soft_ret(RiscvEmit *e) {
  return riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, 0);
}

static int rv_soft_leave(RiscvEmit *e, const int *regs, int count) {
  return rv_soft_frame(e, regs, count, 1) && rv_soft_ret(e);
}

static int rv_soft_order(RiscvEmit *e) {
  int go = riscv_new_label(e);
  return rv_soft_mv(e, RISCV_T0, RISCV_A0) &&
         riscv_emit_branch(e, RISCV_OP_BGEU, RISCV_A0, RISCV_A1, go) &&
         rv_soft_mv(e, RISCV_T0, RISCV_A1) &&
         rv_soft_mv(e, RISCV_A1, RISCV_A0) && riscv_bind_label(e, go);
}

static int rv_soft_mul_bit(RiscvEmit *e, int k) {
  int skip = riscv_new_label(e);
  return riscv_emit_i(e, RISCV_OP_ANDI, RISCV_T1, RISCV_A1, 1 << k) &&
         riscv_emit_branch(e, RISCV_OP_BEQ, RISCV_T1, RISCV_ZERO, skip) &&
         (k == 0 || riscv_emit_i(e, RISCV_OP_SLLI, RISCV_T1, RISCV_T0, k)) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A0, RISCV_A0,
                      k ? RISCV_T1 : RISCV_T0) &&
         riscv_bind_label(e, skip);
}

static int rv_emit_soft_mul(RvProgram *p) {
  static const int saved[] = {RISCV_T0, RISCV_T1};
  RiscvEmit *e = p->e;
  int loop = riscv_new_label(e);
  int k;
  if (!riscv_bind_label(e, p->soft[RV_SOFT_MUL].label) ||
      !rv_soft_frame(e, saved, 2, 0) || !rv_soft_order(e) ||
      !rv_soft_mv(e, RISCV_A0, RISCV_ZERO) || !riscv_bind_label(e, loop)) {
    return 0;
  }
  for (k = 0; k < rv_soft_step(); k++) {
    if (!rv_soft_mul_bit(e, k)) {
      return 0;
    }
  }
  return riscv_emit_i(e, RISCV_OP_SLLI, RISCV_T0, RISCV_T0, rv_soft_step()) &&
         riscv_emit_i(e, RISCV_OP_SRLI, RISCV_A1, RISCV_A1, rv_soft_step()) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_A1, RISCV_ZERO, loop) &&
         rv_soft_leave(e, saved, 2);
}

static int rv_soft_wide_bit(RiscvEmit *e, int k) {
  int skip = riscv_new_label(e);
  return riscv_emit_i(e, RISCV_OP_ANDI, RISCV_A2, RISCV_T2, 1 << k) &&
         riscv_emit_branch(e, RISCV_OP_BEQ, RISCV_A2, RISCV_ZERO, skip) &&
         (k == 0 ? rv_soft_mv(e, RISCV_A2, RISCV_T0)
                 : riscv_emit_i(e, RISCV_OP_SLLI, RISCV_A2, RISCV_T0, k)) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A0, RISCV_A0, RISCV_A2) &&
         riscv_emit_r(e, RISCV_OP_SLTU, RISCV_A2, RISCV_A0, RISCV_A2) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A1, RISCV_A1, RISCV_A2) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A2, RISCV_A3, -k) &&
         riscv_emit_r(e, RISCV_OP_SRL, RISCV_A2, RISCV_T1, RISCV_A2) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_A1, RISCV_A1, RISCV_A2) &&
         riscv_bind_label(e, skip);
}

static int rv_soft_wide_start(RiscvEmit *e) {
  return rv_soft_order(e) && rv_soft_mv(e, RISCV_T2, RISCV_A1) &&
         riscv_emit_i(e, RISCV_OP_SRLI, RISCV_T1, RISCV_T0, 1) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A3, RISCV_ZERO, rv_soft_top(e)) &&
         rv_soft_mv(e, RISCV_A0, RISCV_ZERO) &&
         rv_soft_mv(e, RISCV_A1, RISCV_ZERO);
}

static int rv_emit_soft_mulhu(RvProgram *p) {
  static const int saved[] = {RISCV_T0, RISCV_T1, RISCV_T2, RISCV_A2,
                              RISCV_A3};
  RiscvEmit *e = p->e;
  int loop = riscv_new_label(e);
  int k;
  if (!riscv_bind_label(e, p->soft[RV_SOFT_MULHU].label) ||
      !rv_soft_frame(e, saved, 5, 0) || !rv_soft_wide_start(e) ||
      !riscv_bind_label(e, loop)) {
    return 0;
  }
  for (k = 0; k < rv_soft_step(); k++) {
    if (!rv_soft_wide_bit(e, k)) {
      return 0;
    }
  }
  return riscv_emit_i(e, RISCV_OP_SLLI, RISCV_T0, RISCV_T0,
                      rv_soft_step()) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A3, RISCV_A3,
                      -rv_soft_step()) &&
         riscv_emit_i(e, RISCV_OP_SRLI, RISCV_T2, RISCV_T2,
                      rv_soft_step()) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T2, RISCV_ZERO, loop) &&
         rv_soft_leave(e, saved, 5);
}

static int rv_soft_sign_term(RiscvEmit *e, int rd, int sign_of, int other) {
  return riscv_emit_i(e, RISCV_OP_SRAI, rd, sign_of, rv_soft_top(e)) &&
         riscv_emit_r(e, RISCV_OP_AND, rd, rd, other);
}

static const int rv_soft_wrapper_saved[] = {RISCV_RA, RISCV_T0, RISCV_T1};

static int rv_emit_soft_mulh(RvProgram *p) {
  RiscvEmit *e = p->e;
  int join = riscv_new_label(e);
  int core = rv_soft_label(p, RV_SOFT_MULHU);
  int both = p->soft[RV_SOFT_MULH].used && p->soft[RV_SOFT_MULHSU].used;
  if (p->soft[RV_SOFT_MULHSU].used &&
      !(riscv_bind_label(e, p->soft[RV_SOFT_MULHSU].label) &&
        rv_soft_frame(e, rv_soft_wrapper_saved, 3, 0) &&
        rv_soft_mv(e, RISCV_T0, RISCV_ZERO) &&
        (!both || riscv_emit_jump(e, join)))) {
    return 0;
  }
  if (p->soft[RV_SOFT_MULH].used &&
      !(riscv_bind_label(e, p->soft[RV_SOFT_MULH].label) &&
        rv_soft_frame(e, rv_soft_wrapper_saved, 3, 0) &&
        rv_soft_sign_term(e, RISCV_T0, RISCV_A1, RISCV_A0))) {
    return 0;
  }
  return core >= 0 && riscv_bind_label(e, join) &&
         rv_soft_sign_term(e, RISCV_T1, RISCV_A0, RISCV_A1) &&
         riscv_emit_r(e, RISCV_OP_ADD, RISCV_T0, RISCV_T0, RISCV_T1) &&
         riscv_emit_call(e, core) &&
         riscv_emit_r(e, RISCV_OP_SUB, RISCV_A1, RISCV_A1, RISCV_T0) &&
         rv_soft_leave(e, rv_soft_wrapper_saved, 3);
}

static int rv_soft_divu_ends(RiscvEmit *e, int small, int zero) {
  return (rv_soft_step() == 1 ||
          (riscv_bind_label(e, small) && rv_soft_mv(e, RISCV_A1, RISCV_A0) &&
           rv_soft_mv(e, RISCV_A0, RISCV_ZERO) && rv_soft_ret(e))) &&
         riscv_bind_label(e, zero) && rv_soft_mv(e, RISCV_A1, RISCV_A0) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, -1) &&
         rv_soft_ret(e);
}

static int rv_soft_divu_shift(RiscvEmit *e, int by) {
  int align = riscv_new_label(e);
  int go = riscv_new_label(e);
  return riscv_emit_i(e, RISCV_OP_SRLI, RISCV_T1, RISCV_A0, by) &&
         riscv_emit_branch(e, RISCV_OP_BLTU, RISCV_T1, RISCV_A1, go) &&
         riscv_bind_label(e, align) &&
         riscv_emit_i(e, RISCV_OP_SLLI, RISCV_A1, RISCV_A1, by) &&
         riscv_emit_i(e, RISCV_OP_SLLI, RISCV_T0, RISCV_T0, by) &&
         riscv_emit_branch(e, RISCV_OP_BGEU, RISCV_T1, RISCV_A1, align) &&
         riscv_bind_label(e, go);
}

static int rv_soft_divu_align(RiscvEmit *e) {
  return riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T0, RISCV_ZERO, 1) &&
         (rv_soft_step() == 1 || rv_soft_divu_shift(e, RV_SOFT_STEP)) &&
         rv_soft_divu_shift(e, 1);
}

static int rv_soft_divu_loop(RiscvEmit *e) {
  int loop = riscv_new_label(e);
  int skip = riscv_new_label(e);
  return rv_soft_mv(e, RISCV_T1, RISCV_ZERO) && riscv_bind_label(e, loop) &&
         riscv_emit_branch(e, RISCV_OP_BLTU, RISCV_A0, RISCV_A1, skip) &&
         riscv_emit_r(e, RISCV_OP_SUB, RISCV_A0, RISCV_A0, RISCV_A1) &&
         riscv_emit_r(e, RISCV_OP_OR, RISCV_T1, RISCV_T1, RISCV_T0) &&
         riscv_bind_label(e, skip) &&
         riscv_emit_i(e, RISCV_OP_SRLI, RISCV_A1, RISCV_A1, 1) &&
         riscv_emit_i(e, RISCV_OP_SRLI, RISCV_T0, RISCV_T0, 1) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T0, RISCV_ZERO, loop) &&
         rv_soft_mv(e, RISCV_A1, RISCV_A0) && rv_soft_mv(e, RISCV_A0, RISCV_T1);
}

static int rv_emit_soft_divu(RvProgram *p) {
  static const int saved[] = {RISCV_T0, RISCV_T1};
  RiscvEmit *e = p->e;
  int small = riscv_new_label(e);
  int zero = riscv_new_label(e);
  return riscv_bind_label(e, p->soft[RV_SOFT_DIVU].label) &&
         riscv_emit_branch(e, RISCV_OP_BEQ, RISCV_A1, RISCV_ZERO, zero) &&
         (rv_soft_step() == 1 ||
          riscv_emit_branch(e, RISCV_OP_BLTU, RISCV_A0, RISCV_A1, small)) &&
         rv_soft_frame(e, saved, 2, 0) && rv_soft_divu_align(e) &&
         rv_soft_divu_loop(e) && rv_soft_leave(e, saved, 2) &&
         rv_soft_divu_ends(e, small, zero);
}

static int rv_soft_abs(RiscvEmit *e, int reg, int sign) {
  return riscv_emit_r(e, RISCV_OP_XOR, reg, reg, sign) &&
         riscv_emit_r(e, RISCV_OP_SUB, reg, reg, sign);
}

static int rv_emit_soft_div(RvProgram *p) {
  RiscvEmit *e = p->e;
  int core = rv_soft_label(p, RV_SOFT_DIVU);
  return core >= 0 && riscv_bind_label(e, p->soft[RV_SOFT_DIV].label) &&
         riscv_emit_branch(e, RISCV_OP_BEQ, RISCV_A1, RISCV_ZERO, core) &&
         rv_soft_frame(e, rv_soft_wrapper_saved, 3, 0) &&
         riscv_emit_i(e, RISCV_OP_SRAI, RISCV_T0, RISCV_A0, rv_soft_top(e)) &&
         riscv_emit_i(e, RISCV_OP_SRAI, RISCV_T1, RISCV_A1, rv_soft_top(e)) &&
         rv_soft_abs(e, RISCV_A0, RISCV_T0) &&
         rv_soft_abs(e, RISCV_A1, RISCV_T1) &&
         riscv_emit_r(e, RISCV_OP_XOR, RISCV_T1, RISCV_T1, RISCV_T0) &&
         riscv_emit_call(e, core) && rv_soft_abs(e, RISCV_A0, RISCV_T1) &&
         rv_soft_abs(e, RISCV_A1, RISCV_T0) &&
         rv_soft_leave(e, rv_soft_wrapper_saved, 3);
}

static int rv_soft_sext(RiscvEmit *e, int reg) {
  return riscv_emit_i(e, RISCV_OP_ADDIW, reg, reg, 0);
}

static int rv_soft_zext(RiscvEmit *e, int reg) {
  return riscv_emit_i(e, RISCV_OP_SLLI, reg, reg, 32) &&
         riscv_emit_i(e, RISCV_OP_SRLI, reg, reg, 32);
}

static int rv_emit_soft_word(RvProgram *p, int kind, int core) {
  static const int saved[] = {RISCV_RA};
  RiscvEmit *e = p->e;
  int label = rv_soft_label(p, core);
  int in = kind == RV_SOFT_DIVW ? 1 : 0;
  int zext = kind == RV_SOFT_DIVUW;
  int both = kind == RV_SOFT_DIVUW;
  return label >= 0 && riscv_bind_label(e, p->soft[kind].label) &&
         rv_soft_frame(e, saved, 1, 0) &&
         (!in || (rv_soft_sext(e, RISCV_A0) && rv_soft_sext(e, RISCV_A1))) &&
         (!zext || (rv_soft_zext(e, RISCV_A0) && rv_soft_zext(e, RISCV_A1))) &&
         riscv_emit_call(e, label) && rv_soft_sext(e, RISCV_A0) &&
         (!both || rv_soft_sext(e, RISCV_A1)) && rv_soft_leave(e, saved, 1);
}

int rv_emit_soft_routines(RvProgram *p) {
  return (!p->soft[RV_SOFT_MULW].used ||
          rv_emit_soft_word(p, RV_SOFT_MULW, RV_SOFT_MUL)) &&
         (!p->soft[RV_SOFT_DIVW].used ||
          rv_emit_soft_word(p, RV_SOFT_DIVW, RV_SOFT_DIV)) &&
         (!p->soft[RV_SOFT_DIVUW].used ||
          rv_emit_soft_word(p, RV_SOFT_DIVUW, RV_SOFT_DIVU)) &&
         (!(p->soft[RV_SOFT_MULH].used || p->soft[RV_SOFT_MULHSU].used) ||
          rv_emit_soft_mulh(p)) &&
         (!p->soft[RV_SOFT_DIV].used || rv_emit_soft_div(p)) &&
         (!p->soft[RV_SOFT_MUL].used || rv_emit_soft_mul(p)) &&
         (!p->soft[RV_SOFT_MULHU].used || rv_emit_soft_mulhu(p)) &&
         (!p->soft[RV_SOFT_DIVU].used || rv_emit_soft_divu(p));
}

int rv_define_soft_routines(RvProgram *p, size_t text, size_t base) {
  int i;
  for (i = 0; i < RV_SOFT_COUNT; i++) {
    if (p->soft[i].used &&
        !binary_emitter_define_symbol(
            p->emitter, rv_soft_names[i], BINARY_SYMBOL_LOCAL, text,
            base + riscv_label_offset(p->e, p->soft[i].label), 0)) {
      return 0;
    }
  }
  return 1;
}

int rv_soft_routines_check(const RvProgram *p, char *error, size_t capacity) {
  int i;
  for (i = 0; i < RV_SOFT_COUNT; i++) {
    if (ir_program_lookup_symbol(p->prog, rv_soft_names[i]) ||
        rv_find_fn(p, rv_soft_names[i])) {
      if (error && capacity) {
        snprintf(error, capacity,
                 "the program defines '%s', a name reserved for the RISC-V "
                 "multiply and divide routines",
                 rv_soft_names[i]);
      }
      return 0;
    }
  }
  return 1;
}
