#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_LOW_ROUNDS 64
#define RM_LOW_CHAIN 8

static int rm_ctz(uint64_t v) {
  int n = 0;
  if (!v) {
    return 64;
  }
  while (!(v & 1)) {
    v >>= 1;
    n++;
  }
  return n;
}

static int rm_low_min(int a, int b) { return a < b ? a : b; }

static int rm_low_max(int a, int b) { return a > b ? a : b; }

static int rm_low_reg(const unsigned char *low, int reg) {
  if (reg == RISCV_ZERO) {
    return 64;
  }
  return rm_is_vreg(reg) ? low[reg - RM_VREG0] : 0;
}

static int rm_low_op(const RmFunc *m, const unsigned char *low,
                     const RmInst *in) {
  int a = rm_low_reg(low, in->rs1);
  int b = rm_low_reg(low, in->rs2);
  int c = rm_ctz((uint64_t)in->imm);
  switch ((RiscvOp)in->op) {
  case RISCV_OP_ADDI:
  case RISCV_OP_ORI:
  case RISCV_OP_XORI:
    return rm_low_min(a, c);
  case RISCV_OP_ADDIW:
    return rm_low_min(rm_low_min(a, c), 32);
  case RISCV_OP_ADD:
  case RISCV_OP_SUB:
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
    return rm_low_min(a, b);
  case RISCV_OP_ADDW:
  case RISCV_OP_SUBW:
    return rm_low_min(rm_low_min(a, b), 32);
  case RISCV_OP_ANDI:
    return rm_low_max(a, c);
  case RISCV_OP_AND:
    return rm_low_max(a, b);
  case RISCV_OP_SLLI:
    return rm_low_min(a + (int)in->imm, m->xlen);
  case RISCV_OP_SLLIW:
    return rm_low_min(a + (int)in->imm, 32);
  case RISCV_OP_MUL:
    return rm_low_min(a + b, m->xlen);
  default:
    return 0;
  }
}

static int rm_low_inst(const RmFunc *m, const unsigned char *low,
                       const RmInst *in) {
  switch (in->kind) {
  case RM_LI:
    return rm_low_min(rm_ctz((uint64_t)in->imm), m->xlen);
  case RM_MV:
    return rm_low_reg(low, in->rs1);
  case RM_OP:
    return rm_low_op(m, low, in);
  default:
    return 0;
  }
}

static int rm_low_round(const RmFunc *m, unsigned char *low) {
  int changed = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    int regs[40];
    int n = (in->flags & RM_F_DEAD) ? 0 : rm_defs(in, regs);
    int k;
    for (k = 0; k < n; k++) {
      int v;
      if (!rm_is_vreg(regs[k])) {
        continue;
      }
      v = n == 1 ? rm_low_inst(m, low, in) : 0;
      if (v < low[regs[k] - RM_VREG0]) {
        low[regs[k] - RM_VREG0] = (unsigned char)v;
        changed = 1;
      }
    }
  }
  return changed;
}

static int rm_low_fold(RmFunc *m, const unsigned char *low, RmDefs *d,
                       RmInst *in) {
  const RmInst *def;
  int64_t mask;
  int base;
  int64_t offset = 0;
  int depth = 0;
  if (in->kind != RM_OP || in->op != RISCV_OP_ANDI || in->imm < 0 ||
      !rm_is_vreg(in->rs1)) {
    return 0;
  }
  mask = in->imm;
  base = in->rs1;
  def = rm_single_def(d, base);
  while (def && depth++ < RM_LOW_CHAIN && def->kind == RM_OP &&
         def->op == RISCV_OP_ADDI && !(def->flags & RM_F_DEAD) &&
         rm_is_vreg(def->rs1)) {
    offset += def->imm;
    base = def->rs1;
    def = rm_single_def(d, base);
  }
  if (mask >= ((int64_t)1 << rm_low_min(rm_low_reg(low, base), 62))) {
    return 0;
  }
  rm_fill(in, RM_LI, RISCV_OP_INVALID, in->rd, RM_NONE, RM_NONE,
          offset & mask, RM_NONE);
  (void)m;
  return 1;
}

int rm_fold_low_bits(RmFunc *m) {
  size_t n = (size_t)(m->nvreg - RM_VREG0) + 1;
  unsigned char *low;
  RmDefs d;
  int changed = 0;
  int round;
  int i;
  if (rm_pass_skipped("lowbits")) {
    return 0;
  }
  low = malloc(n);
  if (!low) {
    return 0;
  }
  memset(low, 64, n);
  for (round = 0; round < RM_LOW_ROUNDS && rm_low_round(m, low); round++) {
  }
  if (round == RM_LOW_ROUNDS || !rm_defs_build(m, &d)) {
    free(low);
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    changed |= rm_low_fold(m, low, &d, &m->code[i]);
  }
  rm_defs_free(&d);
  free(low);
  return changed;
}
