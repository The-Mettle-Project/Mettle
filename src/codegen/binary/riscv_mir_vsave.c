#include "codegen/binary/riscv_ir_internal.h"

#include <stdio.h>
#include <string.h>

#define RV_VS_MASK 0x600
#define RV_VS_INITIAL 0x200
#define RV_CSR_VSTART 0x008
#define RV_CSR_VCSR 0x00f
#define RV_CSR_MSTATUS 0x300
#define RV_CSR_VL 0xc20
#define RV_CSR_VTYPE 0xc21
#define RV_CSR_VLENB 0xc22

enum { VS_T0 = 1, VS_T1, VS_T2, VS_STATUS, VS_VL, VS_VTYPE, VS_START,
       VS_VCSR, VS_SLOTS };

static int vs_word(int xlen) { return xlen / 8; }

static int vs_top(int xlen) {
  return (VS_SLOTS * vs_word(xlen) + 15) & ~15;
}

static int vs_low(int xlen) { return (4 * vs_word(xlen) + 15) & ~15; }

static int vs_csr(RiscvEmit *e, RiscvOp op, int rd, int rs1, int csr) {
  RiscvInst inst;
  memset(&inst, 0, sizeof(inst));
  inst.op = op;
  inst.rd = rd;
  inst.rs1 = rs1;
  inst.csr = csr;
  return riscv_emit(e, &inst);
}

static int vs_st(RiscvEmit *e, int xlen, int reg, int base, int slot) {
  return riscv_emit_store(e, xlen == 64 ? RISCV_OP_SD : RISCV_OP_SW, reg,
                          base, (int64_t)slot * vs_word(xlen));
}

static int vs_ld(RiscvEmit *e, int xlen, int reg, int base, int slot) {
  return riscv_emit_load(e, xlen == 64 ? RISCV_OP_LD : RISCV_OP_LW, reg,
                         base, (int64_t)slot * vs_word(xlen));
}

static int vs_keep(RiscvEmit *e, int xlen, int slot, int csr) {
  return vs_csr(e, RISCV_OP_CSRRS, RISCV_T1, RISCV_ZERO, csr) &&
         vs_st(e, xlen, RISCV_T1, RISCV_SP, slot);
}

static int vs_groups(RiscvEmit *e, int xlen, int store) {
  int g;
  if (!riscv_vector_text(e, xlen, "vsetvli t1,zero,e8,m8,ta,ma") ||
      !vs_csr(e, RISCV_OP_CSRRS, RISCV_T1, RISCV_ZERO, RV_CSR_VLENB) ||
      !riscv_emit_i(e, RISCV_OP_SLLI, RISCV_T1, RISCV_T1, 3)) {
    return 0;
  }
  for (g = 0; g < 32; g += 8) {
    char text[40];
    snprintf(text, sizeof(text), "%s v%d,(t0)", store ? "vse8.v" : "vle8.v",
             g);
    if (!riscv_vector_text(e, xlen, text) ||
        !riscv_emit_r(e, RISCV_OP_ADD, RISCV_T0, RISCV_T0, RISCV_T1)) {
      return 0;
    }
  }
  return 1;
}

int rm_vsave_entry(RiscvEmit *e, int xlen) {
  int on = riscv_new_label(e);
  int ready = riscv_new_label(e);
  return on >= 0 && ready >= 0 &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, -vs_top(xlen)) &&
         vs_st(e, xlen, RISCV_T0, RISCV_SP, VS_T0) &&
         vs_st(e, xlen, RISCV_T1, RISCV_SP, VS_T1) &&
         vs_st(e, xlen, RISCV_T2, RISCV_SP, VS_T2) &&
         vs_csr(e, RISCV_OP_CSRRS, RISCV_T0, RISCV_ZERO, RV_CSR_MSTATUS) &&
         vs_st(e, xlen, RISCV_T0, RISCV_SP, VS_STATUS) &&
         riscv_emit_load_imm(e, RISCV_T1, RV_VS_MASK) &&
         riscv_emit_r(e, RISCV_OP_AND, RISCV_T1, RISCV_T0, RISCV_T1) &&
         riscv_emit_load_imm(e, RISCV_T2, 0) &&
         riscv_emit_branch(e, RISCV_OP_BNE, RISCV_T1, RISCV_ZERO, on) &&
         riscv_emit_load_imm(e, RISCV_T1, RV_VS_INITIAL) &&
         vs_csr(e, RISCV_OP_CSRRS, RISCV_ZERO, RISCV_T1, RV_CSR_MSTATUS) &&
         riscv_emit_jump(e, ready) && riscv_bind_label(e, on) &&
         vs_keep(e, xlen, VS_VL, RV_CSR_VL) &&
         vs_keep(e, xlen, VS_VTYPE, RV_CSR_VTYPE) &&
         vs_keep(e, xlen, VS_START, RV_CSR_VSTART) &&
         vs_keep(e, xlen, VS_VCSR, RV_CSR_VCSR) &&
         vs_csr(e, RISCV_OP_CSRRW, RISCV_ZERO, RISCV_ZERO, RV_CSR_VSTART) &&
         vs_csr(e, RISCV_OP_CSRRS, RISCV_T2, RISCV_ZERO, RV_CSR_VLENB) &&
         riscv_emit_i(e, RISCV_OP_SLLI, RISCV_T2, RISCV_T2, 5) &&
         riscv_emit_r(e, RISCV_OP_SUB, RISCV_T0, RISCV_SP, RISCV_T2) &&
         vs_groups(e, xlen, 1) && riscv_bind_label(e, ready) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T0, RISCV_SP, 0) &&
         riscv_emit_r(e, RISCV_OP_SUB, RISCV_SP, RISCV_SP, RISCV_T2) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_SP, RISCV_SP, -vs_low(xlen)) &&
         vs_st(e, xlen, RISCV_T2, RISCV_SP, 0) &&
         vs_ld(e, xlen, RISCV_T1, RISCV_T0, VS_T1) &&
         vs_ld(e, xlen, RISCV_T2, RISCV_T0, VS_T2) &&
         vs_ld(e, xlen, RISCV_T0, RISCV_T0, VS_T0);
}

int rm_vsave_exit(RiscvEmit *e, int xlen, int label) {
  int off = riscv_new_label(e);
  int join = riscv_new_label(e);
  return off >= 0 && join >= 0 && riscv_bind_label(e, label) &&
         vs_st(e, xlen, RISCV_T0, RISCV_SP, 1) &&
         vs_st(e, xlen, RISCV_T1, RISCV_SP, 2) &&
         vs_st(e, xlen, RISCV_T2, RISCV_SP, 3) &&
         vs_ld(e, xlen, RISCV_T2, RISCV_SP, 0) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T0, RISCV_SP, vs_low(xlen)) &&
         riscv_emit_branch(e, RISCV_OP_BEQ, RISCV_T2, RISCV_ZERO, off) &&
         vs_groups(e, xlen, 0) &&
         vs_ld(e, xlen, RISCV_T1, RISCV_T0, VS_VL) &&
         vs_ld(e, xlen, RISCV_T2, RISCV_T0, VS_VTYPE) &&
         riscv_vector_text(e, xlen, "vsetvl zero,t1,t2") &&
         vs_ld(e, xlen, RISCV_T1, RISCV_T0, VS_START) &&
         vs_csr(e, RISCV_OP_CSRRW, RISCV_ZERO, RISCV_T1, RV_CSR_VSTART) &&
         vs_ld(e, xlen, RISCV_T1, RISCV_T0, VS_VCSR) &&
         vs_csr(e, RISCV_OP_CSRRW, RISCV_ZERO, RISCV_T1, RV_CSR_VCSR) &&
         riscv_emit_jump(e, join) && riscv_bind_label(e, off) &&
         riscv_bind_label(e, join) &&
         vs_ld(e, xlen, RISCV_T1, RISCV_T0, VS_STATUS) &&
         riscv_emit_load_imm(e, RISCV_T2, RV_VS_MASK) &&
         riscv_emit_r(e, RISCV_OP_AND, RISCV_T1, RISCV_T1, RISCV_T2) &&
         vs_csr(e, RISCV_OP_CSRRC, RISCV_ZERO, RISCV_T2, RV_CSR_MSTATUS) &&
         vs_csr(e, RISCV_OP_CSRRS, RISCV_ZERO, RISCV_T1, RV_CSR_MSTATUS) &&
         vs_ld(e, xlen, RISCV_T1, RISCV_SP, 2) &&
         vs_ld(e, xlen, RISCV_T2, RISCV_SP, 3) &&
         riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T0, RISCV_T0, vs_top(xlen)) &&
         vs_st(e, xlen, RISCV_T0, RISCV_SP, 0) &&
         vs_ld(e, xlen, RISCV_T0, RISCV_SP, 1) &&
         vs_ld(e, xlen, RISCV_SP, RISCV_SP, 0) &&
         riscv_emit_fixed(e, RISCV_OP_MRET);
}
