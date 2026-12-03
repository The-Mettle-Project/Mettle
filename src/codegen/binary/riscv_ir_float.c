#include "codegen/binary/riscv_ir.h"
#include "codegen/binary/riscv_ir_internal.h"
#include "common.h"

#include <string.h>

#define RV_HF(n, o, a, r, fa, fr, w)                                           \
  { "__mettle_rvf_" n, RISCV_OP_##o, a, RISCV_RM_##r, fa, fr, w }
#define RV_HD(n, o, a, r, fa, fr, w)                                           \
  { "__mettle_rvd_" n, RISCV_OP_##o, a, RISCV_RM_##r, fa, fr, w }

static const RvHardFloat rv_hard_floats[] = {
    {"__mettle_rvh_to_f32", RISCV_OP_FCVT_S_H, 1, RISCV_RM_RNE, 16, 32, 0},
    {"__mettle_rvh_from_f32", RISCV_OP_FCVT_H_S, 1, RISCV_RM_RNE, 32, 16, 0},
    RV_HF("add", FADD_S, 2, RNE, 32, 32, 0),
    RV_HF("sub", FSUB_S, 2, RNE, 32, 32, 0),
    RV_HF("mul", FMUL_S, 2, RNE, 32, 32, 0),
    RV_HF("div", FDIV_S, 2, RNE, 32, 32, 0),
    RV_HF("sqrt", FSQRT_S, 1, RNE, 32, 32, 0),
    RV_HF("neg", FSGNJN_S, 1, RNE, 32, 32, 0),
    RV_HF("lt", FLT_S, 2, RNE, 32, 0, 0),
    RV_HF("le", FLE_S, 2, RNE, 32, 0, 0),
    RV_HF("eq", FEQ_S, 2, RNE, 32, 0, 0),
    RV_HF("from_i32", FCVT_S_W, 1, RNE, 0, 32, 0),
    RV_HF("from_u32", FCVT_S_WU, 1, RNE, 0, 32, 0),
    RV_HF("from_i64", FCVT_S_L, 1, RNE, 0, 32, 1),
    RV_HF("from_u64", FCVT_S_LU, 1, RNE, 0, 32, 1),
    RV_HF("to_i64", FCVT_L_S, 1, RTZ, 32, 0, 1),
    RV_HF("to_u64", FCVT_LU_S, 1, RTZ, 32, 0, 1),
    RV_HD("add", FADD_D, 2, RNE, 64, 64, 0),
    RV_HD("sub", FSUB_D, 2, RNE, 64, 64, 0),
    RV_HD("mul", FMUL_D, 2, RNE, 64, 64, 0),
    RV_HD("div", FDIV_D, 2, RNE, 64, 64, 0),
    RV_HD("sqrt", FSQRT_D, 1, RNE, 64, 64, 0),
    RV_HD("neg", FSGNJN_D, 1, RNE, 64, 64, 0),
    RV_HD("lt", FLT_D, 2, RNE, 64, 0, 0),
    RV_HD("le", FLE_D, 2, RNE, 64, 0, 0),
    RV_HD("eq", FEQ_D, 2, RNE, 64, 0, 0),
    RV_HD("from_i32", FCVT_D_W, 1, RNE, 0, 64, 0),
    RV_HD("from_u32", FCVT_D_WU, 1, RNE, 0, 64, 0),
    RV_HD("from_i64", FCVT_D_L, 1, RNE, 0, 64, 1),
    RV_HD("from_u64", FCVT_D_LU, 1, RNE, 0, 64, 1),
    RV_HD("to_i64", FCVT_L_D, 1, RTZ, 64, 0, 1),
    RV_HD("to_u64", FCVT_LU_D, 1, RTZ, 64, 0, 1),
    RV_HD("from_f32", FCVT_D_S, 1, RNE, 32, 64, 0),
    RV_HD("to_f32", FCVT_S_D, 1, RNE, 64, 32, 0),
};

static int rv_dynamic_round;

void riscv_set_dynamic_round(int on) { rv_dynamic_round = on != 0; }

int rv_round_rm(void) {
  return rv_dynamic_round ? RISCV_RM_DYN : RISCV_RM_RNE;
}

int rv_hard_float_rm(const RvHardFloat *h) {
  if (h->rm != RISCV_RM_RNE || h->float_result == 0 ||
      h->op == RISCV_OP_FSGNJN_S || h->op == RISCV_OP_FSGNJN_D) {
    return h->rm;
  }
  return rv_round_rm();
}

const RvHardFloat *rv_hard_float_named(const char *name) {
  size_t i;
  for (i = 0; name && i < sizeof(rv_hard_floats) / sizeof(rv_hard_floats[0]);
       i++) {
    if (strcmp(name, rv_hard_floats[i].name) == 0) {
      return &rv_hard_floats[i];
    }
  }
  return NULL;
}

int rv_hard_float_paired(int xlen, const RvHardFloat *h) {
  return xlen == 32 && riscv_float_in_x() &&
         (h->float_args == 64 || h->float_result == 64);
}

int rv_hard_float_pair_emit(RiscvEmit *e, const RvHardFloat *h) {
  RiscvInst inst;
  memset(&inst, 0, sizeof(inst));
  inst.op = h->op;
  inst.rd = RISCV_A0;
  inst.rs1 = RISCV_A0;
  inst.rs2 = h->args == 2 ? RISCV_A2 : 0;
  if (h->op == RISCV_OP_FSGNJN_S || h->op == RISCV_OP_FSGNJN_D) {
    inst.rs2 = RISCV_A0;
  }
  inst.csr = rv_hard_float_rm(h);
  return riscv_emit(e, &inst);
}

static int rv_inx_arg(RvFunc *f, const RvHardFloat *h, const IROperand *op,
                      int k) {
  int pair[2];
  int reg;
  int lo = k ? RISCV_A2 : RISCV_A0;
  if (riscv_op_float_bits(h->op, k ? RISCV_F_RS2 : RISCV_F_RS1) != 64) {
    return rv_use(f, op, lo, &reg) &&
           (reg == lo || riscv_emit_i(f->e, RISCV_OP_ADDI, lo, reg, 0));
  }
  return rv_pair_use(f, op, lo, lo + 1, pair) &&
         (pair[0] == lo || riscv_emit_i(f->e, RISCV_OP_ADDI, lo, pair[0], 0)) &&
         (pair[1] == lo + 1 ||
          riscv_emit_i(f->e, RISCV_OP_ADDI, lo + 1, pair[1], 0));
}

static int rv_inx_pair_lower(RvFunc *f, const RvHardFloat *h,
                             const IRInstruction *in) {
  if (h->wide) {
    return rv_fail(f, "'%s' converts between a double and a 64-bit "
                      "integer, which zdinx has on RV64 only",
                   in->text);
  }
  if (h->args == 2 && !rv_inx_arg(f, h, &in->arguments[1], 1)) {
    return 0;
  }
  if (!rv_inx_arg(f, h, &in->arguments[0], 0) ||
      !rv_hard_float_pair_emit(f->e, h)) {
    return 0;
  }
  if (h->float_result == 64) {
    return rv_pair_store(f, &in->dest, RISCV_A0, RISCV_A1);
  }
  return rv_store_dest(f, &in->dest, RISCV_A0);
}

static int rv_hf_emit(RvFunc *f, const RvHardFloat *h, int rd, int rs1,
                      int rs2);

static int rv_inx_lower(RvFunc *f, const RvHardFloat *h,
                        const IRInstruction *in) {
  int a;
  int b = RISCV_ZERO;
  int rd;
  if (rv_hard_float_paired(f->p->xlen, h)) {
    return rv_inx_pair_lower(f, h, in);
  }
  if (h->wide && f->p->xlen != 64) {
    return rv_fail(f, "'%s' converts between a float and a 64-bit integer, "
                      "which zfinx has on RV64 only",
                   in->text);
  }
  rd = rv_result_reg(f, in, RV_X);
  return rv_use(f, &in->arguments[0], RV_X, &a) &&
         (h->args != 2 || rv_use(f, &in->arguments[1], RV_Y, &b)) &&
         rv_hf_emit(f, h, rd, a, b) && rv_store_dest(f, &in->dest, rd);
}

const RvHardFloat *rv_hard_float(const IRInstruction *in) {
  size_t i;
  if (in->op != IR_OP_CALL || !in->text ||
      (strncmp(in->text, "__mettle_rvf_", 13) != 0 &&
       strncmp(in->text, "__mettle_rvd_", 13) != 0 &&
       strncmp(in->text, "__mettle_rvh_", 13) != 0)) {
    return NULL;
  }
  for (i = 0; i < sizeof(rv_hard_floats) / sizeof(rv_hard_floats[0]); i++) {
    if (strcmp(in->text, rv_hard_floats[i].name) == 0) {
      return in->argument_count == (size_t)rv_hard_floats[i].args
                 ? &rv_hard_floats[i]
                 : NULL;
    }
  }
  return NULL;
}

static int rv_hf_emit(RvFunc *f, const RvHardFloat *h, int rd, int rs1,
                      int rs2) {
  RiscvInst inst;
  memset(&inst, 0, sizeof(inst));
  inst.op = h->op;
  inst.rd = rd;
  inst.rs1 = rs1;
  inst.rs2 = h->op == RISCV_OP_FSGNJN_S || h->op == RISCV_OP_FSGNJN_D ? rs1
                                                                       : rs2;
  inst.csr = rv_hard_float_rm(h);
  return riscv_emit(f->e, &inst);
}

int rv_pair_to_float(RvFunc *f, int freg, int lo, int hi) {
  if (!f->float_slot) {
    return rv_fail(f, "a float64 register argument has no frame slot");
  }
  return riscv_emit_store(f->e, RISCV_OP_SW, lo, RISCV_S0, f->float_slot) &&
         riscv_emit_store(f->e, RISCV_OP_SW, hi, RISCV_S0,
                          f->float_slot + 4) &&
         riscv_emit_load(f->e, RISCV_OP_FLD, freg, RISCV_S0, f->float_slot);
}

int rv_pair_from_float(RvFunc *f, int freg, int lo, int hi) {
  if (!f->float_slot) {
    return rv_fail(f, "a float64 register argument has no frame slot");
  }
  return riscv_emit_store(f->e, RISCV_OP_FSD, freg, RISCV_S0,
                          f->float_slot) &&
         riscv_emit_load(f->e, RISCV_OP_LW, lo, RISCV_S0, f->float_slot) &&
         riscv_emit_load(f->e, RISCV_OP_LW, hi, RISCV_S0, f->float_slot + 4);
}

int rv_hard_float_pair(const RvProgram *p, const IRInstruction *in) {
  const RvHardFloat *h = rv_hard_float(in);
  return h && p->xlen == 32 && !riscv_float_in_x() &&
         (h->float_args == 64 || h->float_result == 64);
}

static int rv_hf_slot(RvFunc *f, const IROperand *op, int *offset) {
  RvValue *v;
  if (f->p->abi->e_base || op->kind != IR_OPERAND_TEMP) {
    return 0;
  }
  v = rv_operand_value(f, op);
  if (!v || v->home || v->kind != RV_VAL_TEMP || (v->offset & 7)) {
    return 0;
  }
  *offset = v->offset;
  return 1;
}

static int rv_hf_in(RvFunc *f, const RvHardFloat *h, const IROperand *op,
                    int k, int *reg) {
  int pair[2];
  int offset;
  if (h->float_args != 64 || f->p->xlen == 64) {
    return rv_use(f, op, k ? RV_Y : RV_X, reg);
  }
  *reg = -1;
  if (rv_hf_slot(f, op, &offset)) {
    return riscv_emit_load(f->e, RISCV_OP_FLD, k, RISCV_S0, offset);
  }
  return rv_pair_use(f, op, RV_XL, RV_XH, pair) &&
         riscv_emit_store(f->e, RISCV_OP_SW, pair[0], RISCV_S0,
                          f->float_slot) &&
         riscv_emit_store(f->e, RISCV_OP_SW, pair[1], RISCV_S0,
                          f->float_slot + 4) &&
         riscv_emit_load(f->e, RISCV_OP_FLD, k, RISCV_S0, f->float_slot);
}

static int rv_hf_move(RvFunc *f, const RvHardFloat *h, int k, int *reg) {
  if (!h->float_args) {
    return 1;
  }
  if (*reg >= 0 &&
      !riscv_emit_r(f->e,
                    h->float_args == 64   ? RISCV_OP_FMV_D_X
                    : h->float_args == 16 ? RISCV_OP_FMV_H_X
                                          : RISCV_OP_FMV_W_X,
                    k, *reg, 0)) {
    return 0;
  }
  *reg = k;
  return 1;
}

static int rv_hf_out(RvFunc *f, const RvHardFloat *h, const IRInstruction *in,
                     int rd) {
  int offset;
  if (h->float_result == 64 && f->p->xlen == 32 &&
      rv_hf_slot(f, &in->dest, &offset)) {
    return riscv_emit_store(f->e, RISCV_OP_FSD, 0, RISCV_S0, offset);
  }
  if (h->float_result == 64 && f->p->xlen == 32) {
    return riscv_emit_store(f->e, RISCV_OP_FSD, 0, RISCV_S0,
                            f->float_slot) &&
           riscv_emit_load(f->e, RISCV_OP_LW, RV_XL, RISCV_S0,
                           f->float_slot) &&
           riscv_emit_load(f->e, RISCV_OP_LW, RV_XH, RISCV_S0,
                           f->float_slot + 4) &&
           rv_pair_store(f, &in->dest, RV_XL, RV_XH);
  }
  if (h->float_result &&
      !riscv_emit_r(f->e,
                    h->float_result == 64   ? RISCV_OP_FMV_X_D
                    : h->float_result == 16 ? RISCV_OP_FMV_X_H
                                            : RISCV_OP_FMV_X_W,
                    rd, 0, 0)) {
    return 0;
  }
  return rv_store_dest(f, &in->dest, rd);
}

static int rv_hf_add_rounded(RiscvEmit *e) {
  RiscvInst inst;
  memset(&inst, 0, sizeof(inst));
  inst.op = RISCV_OP_FADD_D;
  inst.rs2 = 1;
  inst.csr = rv_round_rm();
  return riscv_emit(e, &inst);
}

static int rv_hf_from64(RvFunc *f, const RvHardFloat *h,
                        const IRInstruction *in) {
  int pair[2];
  return rv_pair_use(f, &in->arguments[0], RV_XL, RV_XH, pair) &&
         riscv_emit_r(f->e,
                      h->op == RISCV_OP_FCVT_D_LU ? RISCV_OP_FCVT_D_WU
                                                  : RISCV_OP_FCVT_D_W,
                      0, pair[1], 0) &&
         riscv_emit_r(f->e, RISCV_OP_FCVT_D_WU, 1, pair[0], 0) &&
         riscv_emit_load_imm(f->e, RV_Y, 65536) &&
         riscv_emit_r(f->e, RISCV_OP_FCVT_D_W, 2, RV_Y, 0) &&
         riscv_emit_r(f->e, RISCV_OP_FMUL_D, 0, 0, 2) &&
         riscv_emit_r(f->e, RISCV_OP_FMUL_D, 0, 0, 2) &&
         rv_hf_add_rounded(f->e) && rv_hf_out(f, h, in, RV_X);
}

int rv_hard_float_lower(RvFunc *f, const IRInstruction *in) {
  const RvHardFloat *h = rv_hard_float(in);
  int a;
  int b = RISCV_ZERO;
  int rd;
  if (h && riscv_float_in_x()) {
    return rv_inx_lower(f, h, in);
  }
  if (h && h->wide && h->float_result == 64 && f->p->xlen == 32) {
    return rv_hf_from64(f, h, in);
  }
  if (!h) {
    return rv_fail(f, "'%s' is not a floating-point operation the F "
                      "extension has",
                   in->text ? in->text : "?");
  }
  if (h->wide && f->p->xlen != 64) {
    return rv_fail(f, "'%s' converts between a float and a 64-bit integer, "
                      "which F and D have on RV64 only",
                   in->text);
  }
  rd = rv_result_reg(f, in, RV_X);
  if (!rv_hf_in(f, h, &in->arguments[0], 0, &a) ||
      (h->args == 2 && !rv_hf_in(f, h, &in->arguments[1], 1, &b)) ||
      !rv_hf_move(f, h, 0, &a) ||
      (h->args == 2 && !rv_hf_move(f, h, 1, &b))) {
    return 0;
  }
  return rv_hf_emit(f, h, h->float_result ? 0 : rd, a, b) &&
         rv_hf_out(f, h, in, rd);
}

static int rv_float_name_bits(const char *name) {
  if (!name) {
    return 0;
  }
  if (strcmp(name, "float64") == 0) {
    return 64;
  }
  return strcmp(name, "float32") == 0 ? 32 : 0;
}

static int rv_float_symbol_bits(const IRFunction *fn, const char *name) {
  size_t i;
  for (i = 0; i < fn->parameter_count; i++) {
    if (fn->parameter_names[i] && strcmp(fn->parameter_names[i], name) == 0) {
      return rv_float_name_bits(fn->parameter_types[i]);
    }
  }
  for (i = 0; i < fn->instruction_count; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && in->dest.name &&
        strcmp(in->dest.name, name) == 0) {
      return rv_float_name_bits(in->text);
    }
  }
  return 0;
}

static int rv_float_not_bits(const IRFunction *fn, const IROperand *op) {
  if (op->kind == IR_OPERAND_FLOAT) {
    return op->float_bits == 32 ? 32 : 64;
  }
  if (op->float_bits == 32 || op->float_bits == 64) {
    return op->float_bits;
  }
  if (op->kind == IR_OPERAND_SYMBOL && op->name) {
    return rv_float_symbol_bits(fn, op->name);
  }
  return 0;
}

int riscv_ir_float_not(IRProgram *program) {
  size_t i;
  size_t k;
  for (i = 0; program && i < program->function_count; i++) {
    IRFunction *fn = program->functions[i];
    for (k = 0; fn && k < fn->instruction_count; k++) {
      IRInstruction *in = &fn->instructions[k];
      int bits;
      char *text;
      if (in->op != IR_OP_UNARY || !in->text || strcmp(in->text, "!") != 0) {
        continue;
      }
      bits = rv_float_not_bits(fn, &in->lhs);
      if (!bits) {
        continue;
      }
      text = mettle_strdup("==");
      if (!text) {
        return 0;
      }
      mettle_free_string(in->text);
      in->text = text;
      in->op = IR_OP_BINARY;
      in->rhs = ir_operand_float_sized(0.0, bits);
      in->is_float = 1;
      in->float_bits = bits;
    }
  }
  return 1;
}
