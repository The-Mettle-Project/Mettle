#include "codegen/binary/riscv_ir_internal.h"

#include <stdio.h>

static int rv_routine_label(RvProgram *p, RvRoutine *r) {
  if (r->label < 0) {
    r->label = riscv_new_label(p->e);
  }
  r->used = 1;
  return r->label;
}

int rv_pair_divide(RvFunc *f, const IRInstruction *in, int is_unsigned) {
  RvProgram *p = f->p;
  int label = rv_routine_label(p, &p->udiv);
  int remainder = in->text[0] == '%';
  if (!is_unsigned) {
    label = rv_routine_label(p, &p->sdiv);
  }
  if (label < 0) {
    return rv_fail(f, "cannot create a division routine label");
  }
  return rv_pair_load(f, &in->lhs, RISCV_A0, RISCV_A1) &&
         rv_pair_load(f, &in->rhs, RISCV_A2, RISCV_A3) &&
         riscv_emit_call(f->e, label) &&
         rv_pair_store(f, &in->dest, remainder ? RISCV_A2 : RISCV_A0,
                       remainder ? RISCV_A3 : RISCV_A1);
}

static int rv_mv(RiscvEmit *e, int rd, int rs) {
  return riscv_emit_i(e, RISCV_OP_ADDI, rd, rs, 0);
}

static int rv_ret(RiscvEmit *e) {
  return riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, 0);
}

static int rv_divisor_zero(RiscvEmit *e, int nonzero) {
  return riscv_emit_r(e, RISCV_OP_OR, RISCV_T0, RISCV_A2, RISCV_A3) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T0, RISCV_ZERO, nonzero) &&
         rv_mv(e, RISCV_A2, RISCV_A0) && rv_mv(e, RISCV_A3, RISCV_A1) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, -1) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A1, RISCV_ZERO, -1) &&
         rv_ret(e) && riscv_bind_label(e, nonzero);
}

static int rv_udiv_fast(RiscvEmit *e, int slow) {
  return riscv_emit_r(e, RISCV_OP_OR, RISCV_T0, RISCV_A1, RISCV_A3) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T0, RISCV_ZERO, slow) &&
         riscv_emit_r(e, RISCV_OP_REMU, RISCV_T0, RISCV_A0, RISCV_A2) &&
         riscv_emit_r(e, RISCV_OP_DIVU, RISCV_A0, RISCV_A0, RISCV_A2) &&
         rv_mv(e, RISCV_A2, RISCV_T0) && rv_mv(e, RISCV_A1, RISCV_ZERO) &&
         rv_mv(e, RISCV_A3, RISCV_ZERO) && rv_ret(e);
}

static int rv_div_e(const RiscvEmit *e) {
  return (riscv_emit_extensions(e) & RISCV_EXT_E) != 0;
}

static int rv_div_count(const RiscvEmit *e) {
  return rv_div_e(e) ? RISCV_T2 : RISCV_A6;
}

static int rv_div_sign(const RiscvEmit *e) {
  return rv_div_e(e) ? RISCV_T1 : RISCV_T3;
}

static int rv_shift_in(RiscvEmit *e, int hi, int lo) {
  return riscv_emit_i(e, RISCV_OP_SLLI, hi, hi, 1) &&
         riscv_emit_i(e, RISCV_OP_SRLI, RISCV_T0, lo, 31) &&
         riscv_emit_r(e, RISCV_OP_OR, hi, hi, RISCV_T0);
}

static int rv_udiv_step(RiscvEmit *e, int sub, int skip) {
  return riscv_emit_i(e, RISCV_OP_SRLI, RISCV_T1, RISCV_A5, 31) &&
         rv_shift_in(e, RISCV_A5, RISCV_A4) &&
         rv_shift_in(e, RISCV_A4, RISCV_A1) &&
         rv_shift_in(e, RISCV_A1, RISCV_A0) &&
         riscv_emit_i(e, RISCV_OP_SLLI, RISCV_A0, RISCV_A0, 1) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T1, RISCV_ZERO, sub) &&
         riscv_emit_branch(e, RISCV_OP_BLTU, RISCV_A5, RISCV_A3, skip) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_A5, RISCV_A3, sub) &&
         riscv_emit_branch(e, RISCV_OP_BLTU, RISCV_A4, RISCV_A2, skip) &&
         riscv_bind_label(e, sub) &&
         riscv_emit_r(e, RISCV_OP_SLTU, RISCV_T0, RISCV_A4, RISCV_A2) &&
         riscv_emit_r(e, RISCV_OP_SUB, RISCV_A4, RISCV_A4, RISCV_A2) &&
         riscv_emit_r(e, RISCV_OP_SUB, RISCV_A5, RISCV_A5, RISCV_A3) &&
         riscv_emit_r(e, RISCV_OP_SUB, RISCV_A5, RISCV_A5, RISCV_T0) &&
         riscv_emit_i(e, RISCV_OP_ORI, RISCV_A0, RISCV_A0, 1) &&
         riscv_bind_label(e, skip);
}

static int rv_udiv_narrow(RiscvEmit *e, int wide, int loop) {
  return riscv_emit_branch(e, RISCV_OP_BNE, RISCV_A3, RISCV_ZERO, wide) &&
         riscv_emit_r(e, RISCV_OP_DIVU, RISCV_T2, RISCV_A1, RISCV_A2) &&
         riscv_emit_r(e, RISCV_OP_REMU, RISCV_A4, RISCV_A1, RISCV_A2) &&
         rv_mv(e, RISCV_A1, RISCV_A0) && rv_mv(e, RISCV_A0, RISCV_T2) &&
         rv_mv(e, RISCV_A5, RISCV_ZERO) &&
         riscv_emit_i(e, RISCV_OP_ADDI, rv_div_count(e), RISCV_ZERO, 32) &&
         riscv_emit_jump(e, loop) && riscv_bind_label(e, wide);
}

static int rv_udiv_fast_soft(RvProgram *p, int slow) {
  RiscvEmit *e = p->e;
  int core = rv_soft_label(p, RV_SOFT_DIVU);
  return core >= 0 &&
         riscv_emit_r(e, RISCV_OP_OR, RISCV_T0, RISCV_A1, RISCV_A3) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T0, RISCV_ZERO, slow) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, -16) &&
         riscv_emit_store(e, RISCV_OP_SW, RISCV_RA, RISCV_SP, 12) &&
         rv_mv(e, RISCV_A1, RISCV_A2) && riscv_emit_call(e, core) &&
         rv_mv(e, RISCV_A2, RISCV_A1) && rv_mv(e, RISCV_A1, RISCV_ZERO) &&
         rv_mv(e, RISCV_A3, RISCV_ZERO) &&
         riscv_emit_load(e, RISCV_OP_LW, RISCV_RA, RISCV_SP, 12) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, 16) && rv_ret(e);
}

static int rv_udiv_narrow_soft(RvProgram *p, int wide, int loop) {
  RiscvEmit *e = p->e;
  int core = rv_soft_label(p, RV_SOFT_DIVU);
  return core >= 0 &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_A3, RISCV_ZERO, wide) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, -16) &&
         riscv_emit_store(e, RISCV_OP_SW, RISCV_RA, RISCV_SP, 12) &&
         riscv_emit_store(e, RISCV_OP_SW, RISCV_A0, RISCV_SP, 8) &&
         rv_mv(e, RISCV_A0, RISCV_A1) && rv_mv(e, RISCV_A1, RISCV_A2) &&
         riscv_emit_call(e, core) && rv_mv(e, RISCV_A4, RISCV_A1) &&
         riscv_emit_load(e, RISCV_OP_LW, RISCV_A1, RISCV_SP, 8) &&
         riscv_emit_load(e, RISCV_OP_LW, RISCV_RA, RISCV_SP, 12) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, 16) &&
         rv_mv(e, RISCV_A5, RISCV_ZERO) &&
         riscv_emit_i(e, RISCV_OP_ADDI, rv_div_count(e), RISCV_ZERO, 32) &&
         riscv_emit_jump(e, loop) && riscv_bind_label(e, wide);
}

static int rv_udiv_start(RvProgram *p, int slow, int wide, int loop) {
  RiscvEmit *e = p->e;
  if (rv_soft(p)) {
    return rv_udiv_fast_soft(p, slow) && riscv_bind_label(e, slow) &&
           rv_udiv_narrow_soft(p, wide, loop);
  }
  return rv_udiv_fast(e, slow) && riscv_bind_label(e, slow) &&
         rv_udiv_narrow(e, wide, loop);
}

static int rv_emit_udiv_digits(RvProgram *p) {
  return riscv_bind_label(p->e, p->udiv.label) && rv_udiv_digits(p);
}

static int rv_emit_udiv(RvProgram *p) {
  RiscvEmit *e = p->e;
  int nonzero;
  int slow;
  int wide;
  int loop;
  int sub;
  int skip;
  if (rv_udiv_digits_wanted(p)) {
    return rv_emit_udiv_digits(p);
  }
  nonzero = riscv_new_label(e);
  slow = riscv_new_label(e);
  wide = riscv_new_label(e);
  loop = riscv_new_label(e);
  sub = riscv_new_label(e);
  skip = riscv_new_label(e);
  return riscv_bind_label(e, p->udiv.label) && rv_divisor_zero(e, nonzero) &&
         rv_udiv_start(p, slow, wide, loop) &&
         rv_mv(e, RISCV_A4, RISCV_ZERO) && rv_mv(e, RISCV_A5, RISCV_ZERO) &&
         riscv_emit_i(e, RISCV_OP_ADDI, rv_div_count(e), RISCV_ZERO, 64) &&
         riscv_bind_label(e, loop) && rv_udiv_step(e, sub, skip) &&
         riscv_emit_i(e, RISCV_OP_ADDI, rv_div_count(e), rv_div_count(e), -1) &&
         riscv_emit_branch(e, RISCV_OP_BNE, rv_div_count(e), RISCV_ZERO,
                           loop) &&
         rv_mv(e, RISCV_A2, RISCV_A4) && rv_mv(e, RISCV_A3, RISCV_A5) &&
         rv_ret(e);
}

static int rv_negate_if(RiscvEmit *e, int lo, int hi, int sign) {
  return riscv_emit_r(e, RISCV_OP_XOR, lo, lo, sign) &&
         riscv_emit_r(e, RISCV_OP_XOR, hi, hi, sign) &&
         riscv_emit_r(e, RISCV_OP_SLTU, RISCV_T0, lo, sign) &&
         riscv_emit_r(e, RISCV_OP_SUB, lo, lo, sign) &&
         riscv_emit_r(e, RISCV_OP_SUB, hi, hi, sign) &&
         riscv_emit_r(e, RISCV_OP_SUB, hi, hi, RISCV_T0);
}

static int rv_emit_sdiv(RvProgram *p) {
  RiscvEmit *e = p->e;
  int go = riscv_new_label(e);
  return riscv_bind_label(e, p->sdiv.label) && rv_divisor_zero(e, go) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, -16) &&
         riscv_emit_store(e, RISCV_OP_SW, RISCV_RA, RISCV_SP, 12) &&
         riscv_emit_i(e, RISCV_OP_SRAI, RISCV_T2, RISCV_A1, 31) &&
         riscv_emit_i(e, RISCV_OP_SRAI, rv_div_sign(e), RISCV_A3, 31) &&
         riscv_emit_r(e, RISCV_OP_XOR, RISCV_T0, RISCV_T2, rv_div_sign(e)) &&
         riscv_emit_store(e, RISCV_OP_SW, RISCV_T0, RISCV_SP, 4) &&
         riscv_emit_store(e, RISCV_OP_SW, RISCV_T2, RISCV_SP, 8) &&
         rv_negate_if(e, RISCV_A0, RISCV_A1, RISCV_T2) &&
         rv_negate_if(e, RISCV_A2, RISCV_A3, rv_div_sign(e)) &&
         riscv_emit_call(e, p->udiv.label) &&
         riscv_emit_load(e, RISCV_OP_LW, RISCV_T2, RISCV_SP, 4) &&
         rv_negate_if(e, RISCV_A0, RISCV_A1, RISCV_T2) &&
         riscv_emit_load(e, RISCV_OP_LW, RISCV_T2, RISCV_SP, 8) &&
         rv_negate_if(e, RISCV_A2, RISCV_A3, RISCV_T2) &&
         riscv_emit_load(e, RISCV_OP_LW, RISCV_RA, RISCV_SP, 12) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, 16) && rv_ret(e);
}

int rv_emit_routines(RvProgram *p) {
  return (!p->sdiv.used || rv_emit_sdiv(p)) &&
         (!p->udiv.used || rv_emit_udiv(p)) && rv_emit_atomics(p) &&
         rv_emit_soft_routines(p);
}

static int rv_define_one(RvProgram *p, const RvRoutine *r, const char *name,
                         size_t text, size_t base) {
  return !r->used ||
         binary_emitter_define_symbol(p->emitter, name, BINARY_SYMBOL_LOCAL,
                                      text,
                                      base + riscv_label_offset(p->e, r->label),
                                      0);
}

int rv_define_routines(RvProgram *p, size_t text, size_t base) {
  return rv_define_one(p, &p->udiv, RV_UDIV_NAME, text, base) &&
         rv_define_one(p, &p->sdiv, RV_SDIV_NAME, text, base) &&
         rv_define_atomics(p, text, base) &&
         rv_define_soft_routines(p, text, base);
}

int rv_routines_check(const RvProgram *p, char *error, size_t capacity) {
  static const char *const names[] = {RV_UDIV_NAME, RV_SDIV_NAME};
  size_t i;
  if (!rv_split(p)) {
    return 1;
  }
  if (!rv_soft_routines_check(p, error, capacity)) {
    return 0;
  }
  for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    if (ir_program_lookup_symbol(p->prog, names[i]) ||
        rv_find_fn(p, names[i])) {
      if (error && capacity) {
        snprintf(error, capacity,
                 "the program defines '%s', a name reserved for the RV32 "
                 "division routines",
                 names[i]);
      }
      return 0;
    }
  }
  return 1;
}
