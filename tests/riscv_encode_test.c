#include "codegen/binary/riscv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;
static int g_pass = 0;

static void check_word(const char *what, uint32_t got, uint32_t want) {
  if (got == want) {
    g_pass++;
  } else {
    g_fail++;
    printf("  FAIL %-36s got 0x%08X  want 0x%08X\n", what, got, want);
  }
}

static void check_int(const char *what, long long got, long long want) {
  if (got == want) {
    g_pass++;
  } else {
    g_fail++;
    printf("  FAIL %-36s got %lld  want %lld\n", what, got, want);
  }
}

static void check_str(const char *what, const char *got, const char *want) {
  if (got && want && strcmp(got, want) == 0) {
    g_pass++;
  } else if (!got && !want) {
    g_pass++;
  } else {
    g_fail++;
    printf("  FAIL %-36s got \"%s\"  want \"%s\"\n", what, got ? got : "(null)",
           want ? want : "(null)");
  }
}

static RiscvInst make(RiscvOp op, int rd, int rs1, int rs2, int csr,
                      long long imm) {
  RiscvInst x;
  x.op = op;
  x.rd = rd;
  x.rs1 = rs1;
  x.rs2 = rs2;
  x.csr = csr;
  x.imm = imm;
  return x;
}

static int inst_equal(const RiscvInst *a, const RiscvInst *b) {
  return a->op == b->op && a->rd == b->rd && a->rs1 == b->rs1 &&
         a->rs2 == b->rs2 && a->csr == b->csr && a->imm == b->imm;
}

static void describe(const RiscvInst *x, char *buf, size_t size) {
  snprintf(buf, size, "op=%d rd=%d rs1=%d rs2=%d csr=%d imm=%lld", (int)x->op,
           x->rd, x->rs1, x->rs2, x->csr, (long long)x->imm);
}

static void check_inst(const char *what, const RiscvInst *got,
                       const RiscvInst *want) {
  char a[128];
  char b[128];
  if (inst_equal(got, want)) {
    g_pass++;
    return;
  }
  g_fail++;
  describe(got, a, sizeof(a));
  describe(want, b, sizeof(b));
  printf("  FAIL %-36s got {%s}  want {%s}\n", what, a, b);
}

typedef struct {
  int rd, rs1, rs2, csr, imm;
} FieldUse;

static FieldUse uses(RiscvFormat f) {
  static const FieldUse table[] = {
      {1, 1, 1, 0, 0},
      {1, 1, 0, 0, 1},
      {1, 1, 0, 0, 1},
      {1, 1, 0, 0, 1},
      {0, 1, 1, 0, 1},
      {0, 1, 1, 0, 1},
      {1, 0, 0, 0, 1},
      {1, 0, 0, 0, 1},
      {1, 1, 0, 1, 0},
      {1, 0, 0, 1, 1},
      {0, 0, 0, 0, 0},
      {1, 1, 0, 0, 0},
      {1, 0, 0, 0, 1},
      {0, 1, 1, 0, 0},
      {1, 1, 1, 0, 1},
      {1, 1, 0, 0, 1},
      {1, 1, 0, 0, 1},
      {0, 1, 1, 0, 1},
      {1, 1, 1, 0, 0},
      {1, 1, 1, 0, 1},
      {1, 1, 0, 0, 0},
      {1, 1, 1, 0, 0},
      {1, 1, 0, 0, 0},
      {1, 1, 1, 0, 1},
      {1, 1, 0, 0, 1},
      {0, 1, 1, 0, 0},
      {0, 1, 0, 0, 0},
      {0, 0, 0, 0, 1},
  };
  return table[f];
}

static void imm_range(RiscvOp op, int xlen, long long *lo, long long *hi,
                      int *even) {
  const RiscvOpInfo *info = riscv_op_info(op);
  *even = 0;
  switch (info->format) {
  case RISCV_FMT_I:
  case RISCV_FMT_LOAD:
  case RISCV_FMT_S:
  case RISCV_FMT_FLOAD:
  case RISCV_FMT_FSTORE:
    *lo = -2048;
    *hi = 2047;
    break;
  case RISCV_FMT_FR4:
    *lo = 0;
    *hi = 31;
    break;
  case RISCV_FMT_SHIFT:
    *lo = 0;
    *hi = op == RISCV_OP_SLLI_UW ? 63 : info->rv64_only ? 31 : xlen - 1;
    break;
  case RISCV_FMT_B:
    *lo = -4096;
    *hi = 4094;
    *even = 1;
    break;
  case RISCV_FMT_U:
    *lo = -524288;
    *hi = 1048575;
    break;
  case RISCV_FMT_J:
    *lo = -1048576;
    *hi = 1048574;
    *even = 1;
    break;
  case RISCV_FMT_CSR_IMM:
    *lo = 0;
    *hi = 31;
    break;
  case RISCV_FMT_RNUM:
    *lo = 0;
    *hi = 10;
    break;
  case RISCV_FMT_RBS:
  case RISCV_FMT_AMO:
  case RISCV_FMT_LR:
    *lo = 0;
    *hi = 3;
    break;
  default:
    *lo = 0;
    *hi = 0;
    break;
  }
}

static int is_rv64_only(RiscvOp op) {
  static const RiscvOp list[] = {
      RISCV_OP_LWU,   RISCV_OP_LD,    RISCV_OP_SD,    RISCV_OP_ADDIW,
      RISCV_OP_SLLIW, RISCV_OP_SRLIW, RISCV_OP_SRAIW, RISCV_OP_ADDW,
      RISCV_OP_SUBW,  RISCV_OP_SLLW,  RISCV_OP_SRLW,  RISCV_OP_SRAW,
      RISCV_OP_MULW,  RISCV_OP_DIVW,  RISCV_OP_DIVUW, RISCV_OP_REMW,
      RISCV_OP_REMUW, RISCV_OP_ADD_UW, RISCV_OP_SH1ADD_UW,
      RISCV_OP_SH2ADD_UW, RISCV_OP_SH3ADD_UW, RISCV_OP_SLLI_UW,
      RISCV_OP_CLZW, RISCV_OP_CTZW, RISCV_OP_CPOPW, RISCV_OP_ROLW,
      RISCV_OP_RORW, RISCV_OP_RORIW, RISCV_OP_LR_D, RISCV_OP_SC_D,
      RISCV_OP_AMOSWAP_D, RISCV_OP_AMOADD_D, RISCV_OP_AMOXOR_D,
      RISCV_OP_AMOAND_D, RISCV_OP_AMOOR_D, RISCV_OP_AMOMIN_D,
      RISCV_OP_AMOMAX_D, RISCV_OP_AMOMINU_D, RISCV_OP_AMOMAXU_D,
      RISCV_OP_FCVT_L_S, RISCV_OP_FCVT_LU_S, RISCV_OP_FCVT_S_L,
      RISCV_OP_FCVT_S_LU, RISCV_OP_FCVT_L_D, RISCV_OP_FCVT_LU_D,
      RISCV_OP_FMV_X_D, RISCV_OP_FCVT_D_L, RISCV_OP_FCVT_D_LU,
      RISCV_OP_FMV_D_X, RISCV_OP_PACKW, RISCV_OP_AES64DS,
      RISCV_OP_AES64DSM, RISCV_OP_AES64ES, RISCV_OP_AES64ESM,
      RISCV_OP_AES64IM, RISCV_OP_AES64KS1I, RISCV_OP_AES64KS2,
      RISCV_OP_SHA512SIG0, RISCV_OP_SHA512SIG1, RISCV_OP_SHA512SUM0,
      RISCV_OP_SHA512SUM1, RISCV_OP_FCVT_L_H, RISCV_OP_FCVT_LU_H,
      RISCV_OP_FCVT_H_L, RISCV_OP_FCVT_H_LU};
  size_t i;
  for (i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
    if (list[i] == op) {
      return 1;
    }
  }
  return 0;
}

static RiscvExtSet expected_extension(RiscvOp op) {
  if (op == RISCV_OP_MUL || op == RISCV_OP_MULH || op == RISCV_OP_MULHSU ||
      op == RISCV_OP_MULHU || op == RISCV_OP_MULW) {
    return RISCV_EXT_ZMMUL;
  }
  if (op >= RISCV_OP_MUL && op <= RISCV_OP_REMUW) {
    return RISCV_EXT_M;
  }
  if (op >= RISCV_OP_CSRRW && op <= RISCV_OP_CSRRCI) {
    return RISCV_EXT_ZICSR;
  }
  if (op == RISCV_OP_FENCE_I) {
    return RISCV_EXT_ZIFENCEI;
  }
  if (op == RISCV_OP_MRET || op == RISCV_OP_WFI ||
      (op >= RISCV_OP_SRET && op <= RISCV_OP_CBO_ZERO)) {
    return RISCV_EXT_PRIVILEGED;
  }
  if (op >= RISCV_OP_SH1ADD && op <= RISCV_OP_SLLI_UW) {
    return RISCV_EXT_ZBA;
  }
  if (op == RISCV_OP_ANDN || op == RISCV_OP_ORN || op == RISCV_OP_XNOR ||
      (op >= RISCV_OP_ROL && op <= RISCV_OP_RORIW) || op == RISCV_OP_REV8) {
    return RISCV_EXT_ZBB | RISCV_EXT_ZBKB;
  }
  if (op >= RISCV_OP_ANDN && op <= RISCV_OP_REV8) {
    return RISCV_EXT_ZBB;
  }
  if (op >= RISCV_OP_PACK && op <= RISCV_OP_UNZIP) {
    return RISCV_EXT_ZBKB;
  }
  if (op == RISCV_OP_CLMUL || op == RISCV_OP_CLMULH) {
    return RISCV_EXT_ZBC | RISCV_EXT_ZBKC;
  }
  if (op == RISCV_OP_CLMULR) {
    return RISCV_EXT_ZBC;
  }
  if (op == RISCV_OP_XPERM4 || op == RISCV_OP_XPERM8) {
    return RISCV_EXT_ZBKX;
  }
  if (op == RISCV_OP_AES64KS1I || op == RISCV_OP_AES64KS2) {
    return RISCV_EXT_ZKND | RISCV_EXT_ZKNE;
  }
  if (op == RISCV_OP_AES32DSI || op == RISCV_OP_AES32DSMI ||
      op == RISCV_OP_AES64DS || op == RISCV_OP_AES64DSM ||
      op == RISCV_OP_AES64IM) {
    return RISCV_EXT_ZKND;
  }
  if (op >= RISCV_OP_AES32ESI && op <= RISCV_OP_AES64ESM) {
    return RISCV_EXT_ZKNE;
  }
  if (op >= RISCV_OP_SHA256SIG0 && op <= RISCV_OP_SHA512SUM1) {
    return RISCV_EXT_ZKNH;
  }
  if (op == RISCV_OP_SM4ED || op == RISCV_OP_SM4KS) {
    return RISCV_EXT_ZKSED;
  }
  if (op == RISCV_OP_SM3P0 || op == RISCV_OP_SM3P1) {
    return RISCV_EXT_ZKSH;
  }
  if (op >= RISCV_OP_BCLR && op <= RISCV_OP_BSETI) {
    return RISCV_EXT_ZBS;
  }
  if (op == RISCV_OP_CZERO_EQZ || op == RISCV_OP_CZERO_NEZ) {
    return RISCV_EXT_ZICOND;
  }
  if (op >= RISCV_OP_CM_PUSH && op <= RISCV_OP_CM_MVSA01) {
    return RISCV_EXT_ZCMP;
  }
  if (op == RISCV_OP_CM_JT || op == RISCV_OP_CM_JALT) {
    return RISCV_EXT_ZCMT;
  }
  if (op == RISCV_OP_LR_W || op == RISCV_OP_SC_W || op == RISCV_OP_LR_D ||
      op == RISCV_OP_SC_D) {
    return RISCV_EXT_ZALRSC;
  }
  if (op >= RISCV_OP_LR_W && op <= RISCV_OP_AMOMAXU_D) {
    return RISCV_EXT_ZAAMO;
  }
  if (op >= RISCV_OP_FLH && op <= RISCV_OP_FCVT_H_D) {
    return RISCV_EXT_ZFHMIN | RISCV_EXT_ZFH;
  }
  if (op >= RISCV_OP_FMADD_H && op <= RISCV_OP_FCVT_H_LU) {
    return RISCV_EXT_ZFH;
  }
  if (op >= RISCV_OP_FLW && op <= RISCV_OP_FMV_W_X) {
    return RISCV_EXT_F;
  }
  if (op >= RISCV_OP_FLD && op <= RISCV_OP_FMV_D_X) {
    return RISCV_EXT_D;
  }
  return RISCV_EXT_I;
}

static int only16(RiscvOp op) {
  RiscvFormat f = riscv_op_info(op)->format;
  return f == RISCV_FMT_STACK || f == RISCV_FMT_SPAIR || f == RISCV_FMT_JT;
}

static int op_valid_at(RiscvOp op, int xlen) {
  if (op == RISCV_OP_ZIP || op == RISCV_OP_UNZIP ||
      (op >= RISCV_OP_AES32DSI && op <= RISCV_OP_AES32ESMI) ||
      (op >= RISCV_OP_SHA512SIG0H && op <= RISCV_OP_SHA512SUM1R)) {
    return xlen == 32;
  }
  return !only16(op) && (xlen == 64 || !riscv_op_info(op)->rv64_only);
}

typedef struct {
  RiscvOp op;
  int xlen;
  int rd, rs1, rs2, csr;
  long long imm;
  uint32_t word;
  const char *text;
} Vector;

static const Vector GROUND_TRUTH[] = {
    {RISCV_OP_LUI, 32, 10, 0, 0, 0, 74565, 0x12345537u, "lui a0,74565"},
    {RISCV_OP_AUIPC, 64, 5, 0, 0, 0, -2, 0xffffe297u, "auipc t0,-2"},
    {RISCV_OP_JAL, 64, 0, 0, 0, 0, -8, 0xff9ff06fu, "jal zero,-8"},
    {RISCV_OP_JALR, 64, 0, 1, 0, 0, 0, 0x00008067u, "jalr zero,ra,0"},
    {RISCV_OP_BEQ, 64, 0, 10, 11, 0, -4096, 0x80b50063u, "beq a0,a1,-4096"},
    {RISCV_OP_BNE, 64, 0, 10, 11, 0, 4094, 0x7eb51fe3u, "bne a0,a1,4094"},
    {RISCV_OP_BLT, 64, 0, 10, 11, 0, -2, 0xfeb54fe3u, "blt a0,a1,-2"},
    {RISCV_OP_BGE, 64, 0, 10, 11, 0, 2048, 0x00b550e3u, "bge a0,a1,2048"},
    {RISCV_OP_BLTU, 64, 0, 10, 11, 0, 100, 0x06b56263u, "bltu a0,a1,100"},
    {RISCV_OP_BGEU, 64, 0, 10, 11, 0, -2732, 0xd4b57a63u, "bgeu a0,a1,-2732"},
    {RISCV_OP_LB, 32, 12, 2, 0, 0, -1, 0xfff10603u, "lb a2,-1(sp)"},
    {RISCV_OP_LH, 32, 12, 2, 0, 0, 16, 0x01011603u, "lh a2,16(sp)"},
    {RISCV_OP_LW, 32, 12, 2, 0, 0, -2048, 0x80012603u, "lw a2,-2048(sp)"},
    {RISCV_OP_LBU, 64, 12, 2, 0, 0, 2047, 0x7ff14603u, "lbu a2,2047(sp)"},
    {RISCV_OP_LHU, 64, 12, 2, 0, 0, 7, 0x00715603u, "lhu a2,7(sp)"},
    {RISCV_OP_LWU, 64, 12, 2, 0, 0, -100, 0xf9c16603u, "lwu a2,-100(sp)"},
    {RISCV_OP_LD, 64, 12, 2, 0, 0, 8, 0x00813603u, "ld a2,8(sp)"},
    {RISCV_OP_SB, 32, 0, 8, 9, 0, -2048, 0x80940023u, "sb s1,-2048(s0)"},
    {RISCV_OP_SH, 32, 0, 8, 9, 0, 2047, 0x7e941fa3u, "sh s1,2047(s0)"},
    {RISCV_OP_SW, 64, 0, 8, 9, 0, -33, 0xfc942fa3u, "sw s1,-33(s0)"},
    {RISCV_OP_SD, 64, 0, 8, 9, 0, 40, 0x02943423u, "sd s1,40(s0)"},
    {RISCV_OP_ADDI, 32, 28, 29, 0, 0, -2048, 0x800e8e13u, "addi t3,t4,-2048"},
    {RISCV_OP_SLTI, 32, 28, 29, 0, 0, 2047, 0x7ffeae13u, "slti t3,t4,2047"},
    {RISCV_OP_SLTIU, 64, 28, 29, 0, 0, 1, 0x001ebe13u, "sltiu t3,t4,1"},
    {RISCV_OP_XORI, 64, 28, 29, 0, 0, -1, 0xfffece13u, "xori t3,t4,-1"},
    {RISCV_OP_ORI, 64, 28, 29, 0, 0, 1365, 0x555eee13u, "ori t3,t4,1365"},
    {RISCV_OP_ANDI, 64, 28, 29, 0, 0, 255, 0x0ffefe13u, "andi t3,t4,255"},
    {RISCV_OP_ADDIW, 64, 28, 29, 0, 0, -1366, 0xaaae8e1bu, "addiw t3,t4,-1366"},
    {RISCV_OP_SLLI, 32, 30, 31, 0, 0, 31, 0x01ff9f13u, "slli t5,t6,31"},
    {RISCV_OP_SRLI, 64, 30, 31, 0, 0, 63, 0x03ffdf13u, "srli t5,t6,63"},
    {RISCV_OP_SRAI, 32, 30, 31, 0, 0, 17, 0x411fdf13u, "srai t5,t6,17"},
    {RISCV_OP_SLLIW, 64, 30, 31, 0, 0, 0, 0x000f9f1bu, "slliw t5,t6,0"},
    {RISCV_OP_SRLIW, 64, 30, 31, 0, 0, 31, 0x01ffdf1bu, "srliw t5,t6,31"},
    {RISCV_OP_SRAIW, 64, 30, 31, 0, 0, 7, 0x407fdf1bu, "sraiw t5,t6,7"},
    {RISCV_OP_ADD, 32, 18, 19, 27, 0, 0, 0x01b98933u, "add s2,s3,s11"},
    {RISCV_OP_SUB, 32, 18, 19, 27, 0, 0, 0x41b98933u, "sub s2,s3,s11"},
    {RISCV_OP_SLL, 32, 18, 19, 27, 0, 0, 0x01b99933u, "sll s2,s3,s11"},
    {RISCV_OP_SLT, 32, 18, 19, 27, 0, 0, 0x01b9a933u, "slt s2,s3,s11"},
    {RISCV_OP_SLTU, 32, 18, 19, 27, 0, 0, 0x01b9b933u, "sltu s2,s3,s11"},
    {RISCV_OP_XOR, 64, 18, 19, 27, 0, 0, 0x01b9c933u, "xor s2,s3,s11"},
    {RISCV_OP_SRL, 64, 18, 19, 27, 0, 0, 0x01b9d933u, "srl s2,s3,s11"},
    {RISCV_OP_SRA, 64, 18, 19, 27, 0, 0, 0x41b9d933u, "sra s2,s3,s11"},
    {RISCV_OP_OR, 64, 18, 19, 27, 0, 0, 0x01b9e933u, "or s2,s3,s11"},
    {RISCV_OP_AND, 64, 18, 19, 27, 0, 0, 0x01b9f933u, "and s2,s3,s11"},
    {RISCV_OP_ADDW, 64, 18, 19, 27, 0, 0, 0x01b9893bu, "addw s2,s3,s11"},
    {RISCV_OP_SUBW, 64, 18, 19, 27, 0, 0, 0x41b9893bu, "subw s2,s3,s11"},
    {RISCV_OP_SLLW, 64, 18, 19, 27, 0, 0, 0x01b9993bu, "sllw s2,s3,s11"},
    {RISCV_OP_SRLW, 64, 18, 19, 27, 0, 0, 0x01b9d93bu, "srlw s2,s3,s11"},
    {RISCV_OP_SRAW, 64, 18, 19, 27, 0, 0, 0x41b9d93bu, "sraw s2,s3,s11"},
    {RISCV_OP_MUL, 32, 18, 19, 27, 0, 0, 0x03b98933u, "mul s2,s3,s11"},
    {RISCV_OP_MULH, 32, 18, 19, 27, 0, 0, 0x03b99933u, "mulh s2,s3,s11"},
    {RISCV_OP_MULHSU, 32, 18, 19, 27, 0, 0, 0x03b9a933u, "mulhsu s2,s3,s11"},
    {RISCV_OP_MULHU, 32, 18, 19, 27, 0, 0, 0x03b9b933u, "mulhu s2,s3,s11"},
    {RISCV_OP_DIV, 64, 18, 19, 27, 0, 0, 0x03b9c933u, "div s2,s3,s11"},
    {RISCV_OP_DIVU, 64, 18, 19, 27, 0, 0, 0x03b9d933u, "divu s2,s3,s11"},
    {RISCV_OP_REM, 64, 18, 19, 27, 0, 0, 0x03b9e933u, "rem s2,s3,s11"},
    {RISCV_OP_REMU, 64, 18, 19, 27, 0, 0, 0x03b9f933u, "remu s2,s3,s11"},
    {RISCV_OP_MULW, 64, 18, 19, 27, 0, 0, 0x03b9893bu, "mulw s2,s3,s11"},
    {RISCV_OP_DIVW, 64, 18, 19, 27, 0, 0, 0x03b9c93bu, "divw s2,s3,s11"},
    {RISCV_OP_DIVUW, 64, 18, 19, 27, 0, 0, 0x03b9d93bu, "divuw s2,s3,s11"},
    {RISCV_OP_REMW, 64, 18, 19, 27, 0, 0, 0x03b9e93bu, "remw s2,s3,s11"},
    {RISCV_OP_REMUW, 64, 18, 19, 27, 0, 0, 0x03b9f93bu, "remuw s2,s3,s11"},
    {RISCV_OP_CSRRW, 64, 14, 15, 0, 768, 0, 0x30079773u, "csrrw a4,mstatus,a5"},
    {RISCV_OP_CSRRS, 64, 14, 15, 0, 3072, 0, 0xc007a773u, "csrrs a4,cycle,a5"},
    {RISCV_OP_CSRRC, 64, 14, 15, 0, 1984, 0, 0x7c07b773u, "csrrc a4,0x7c0,a5"},
    {RISCV_OP_CSRRWI, 32, 16, 0, 0, 833, 0, 0x34105873u, "csrrwi a6,mepc,0"},
    {RISCV_OP_CSRRSI, 32, 16, 0, 0, 3860, 17, 0xf148e873u,
     "csrrsi a6,mhartid,17"},
    {RISCV_OP_CSRRCI, 32, 16, 0, 0, 1, 31, 0x001ff873u, "csrrci a6,fflags,31"},
    {RISCV_OP_FENCE, 32, 0, 0, 0, 0, 0, 0x0ff0000fu, "fence iorw,iorw"},
    {RISCV_OP_ECALL, 32, 0, 0, 0, 0, 0, 0x00000073u, "ecall"},
    {RISCV_OP_EBREAK, 32, 0, 0, 0, 0, 0, 0x00100073u, "ebreak"},
    {RISCV_OP_FENCE_I, 32, 0, 0, 0, 0, 0, 0x0000100fu, "fence.i"},
    {RISCV_OP_MRET, 32, 0, 0, 0, 0, 0, 0x30200073u, "mret"},
    {RISCV_OP_WFI, 32, 0, 0, 0, 0, 0, 0x10500073u, "wfi"},
    {RISCV_OP_SH1ADD, 32, 18, 19, 27, 0, 0, 0x21b9a933u, "sh1add s2,s3,s11"},
    {RISCV_OP_SH2ADD, 64, 18, 19, 27, 0, 0, 0x21b9c933u, "sh2add s2,s3,s11"},
    {RISCV_OP_SH3ADD, 64, 18, 19, 27, 0, 0, 0x21b9e933u, "sh3add s2,s3,s11"},
    {RISCV_OP_ADD_UW, 64, 18, 19, 27, 0, 0, 0x09b9893bu, "add.uw s2,s3,s11"},
    {RISCV_OP_SH1ADD_UW, 64, 18, 19, 27, 0, 0, 0x21b9a93bu,
     "sh1add.uw s2,s3,s11"},
    {RISCV_OP_SH2ADD_UW, 64, 18, 19, 27, 0, 0, 0x21b9c93bu,
     "sh2add.uw s2,s3,s11"},
    {RISCV_OP_SH3ADD_UW, 64, 18, 19, 27, 0, 0, 0x21b9e93bu,
     "sh3add.uw s2,s3,s11"},
    {RISCV_OP_SLLI_UW, 64, 30, 31, 0, 0, 63, 0x0bff9f1bu, "slli.uw t5,t6,63"},
    {RISCV_OP_ANDN, 32, 18, 19, 27, 0, 0, 0x41b9f933u, "andn s2,s3,s11"},
    {RISCV_OP_ORN, 32, 18, 19, 27, 0, 0, 0x41b9e933u, "orn s2,s3,s11"},
    {RISCV_OP_XNOR, 64, 18, 19, 27, 0, 0, 0x41b9c933u, "xnor s2,s3,s11"},
    {RISCV_OP_CLZ, 32, 10, 11, 0, 0, 0, 0x60059513u, "clz a0,a1"},
    {RISCV_OP_CTZ, 64, 10, 11, 0, 0, 0, 0x60159513u, "ctz a0,a1"},
    {RISCV_OP_CPOP, 64, 10, 11, 0, 0, 0, 0x60259513u, "cpop a0,a1"},
    {RISCV_OP_CLZW, 64, 10, 11, 0, 0, 0, 0x6005951bu, "clzw a0,a1"},
    {RISCV_OP_CTZW, 64, 10, 11, 0, 0, 0, 0x6015951bu, "ctzw a0,a1"},
    {RISCV_OP_CPOPW, 64, 10, 11, 0, 0, 0, 0x6025951bu, "cpopw a0,a1"},
    {RISCV_OP_MIN, 32, 18, 19, 27, 0, 0, 0x0bb9c933u, "min s2,s3,s11"},
    {RISCV_OP_MAX, 32, 18, 19, 27, 0, 0, 0x0bb9e933u, "max s2,s3,s11"},
    {RISCV_OP_MINU, 64, 18, 19, 27, 0, 0, 0x0bb9d933u, "minu s2,s3,s11"},
    {RISCV_OP_MAXU, 64, 18, 19, 27, 0, 0, 0x0bb9f933u, "maxu s2,s3,s11"},
    {RISCV_OP_SEXT_B, 32, 10, 11, 0, 0, 0, 0x60459513u, "sext.b a0,a1"},
    {RISCV_OP_SEXT_H, 64, 10, 11, 0, 0, 0, 0x60559513u, "sext.h a0,a1"},
    {RISCV_OP_ZEXT_H, 32, 10, 11, 0, 0, 0, 0x0805c533u, "zext.h a0,a1"},
    {RISCV_OP_ZEXT_H, 64, 10, 11, 0, 0, 0, 0x0805c53bu, "zext.h a0,a1"},
    {RISCV_OP_ROL, 32, 18, 19, 27, 0, 0, 0x61b99933u, "rol s2,s3,s11"},
    {RISCV_OP_ROR, 64, 18, 19, 27, 0, 0, 0x61b9d933u, "ror s2,s3,s11"},
    {RISCV_OP_RORI, 64, 30, 31, 0, 0, 63, 0x63ffdf13u, "rori t5,t6,63"},
    {RISCV_OP_RORI, 32, 30, 31, 0, 0, 31, 0x61ffdf13u, "rori t5,t6,31"},
    {RISCV_OP_ROLW, 64, 18, 19, 27, 0, 0, 0x61b9993bu, "rolw s2,s3,s11"},
    {RISCV_OP_RORW, 64, 18, 19, 27, 0, 0, 0x61b9d93bu, "rorw s2,s3,s11"},
    {RISCV_OP_RORIW, 64, 30, 31, 0, 0, 31, 0x61ffdf1bu, "roriw t5,t6,31"},
    {RISCV_OP_ORC_B, 32, 10, 11, 0, 0, 0, 0x2875d513u, "orc.b a0,a1"},
    {RISCV_OP_REV8, 32, 10, 11, 0, 0, 0, 0x6985d513u, "rev8 a0,a1"},
    {RISCV_OP_REV8, 64, 10, 11, 0, 0, 0, 0x6b85d513u, "rev8 a0,a1"},
    {RISCV_OP_BCLR, 32, 18, 19, 27, 0, 0, 0x49b99933u, "bclr s2,s3,s11"},
    {RISCV_OP_BCLRI, 64, 30, 31, 0, 0, 63, 0x4bff9f13u, "bclri t5,t6,63"},
    {RISCV_OP_BEXT, 32, 18, 19, 27, 0, 0, 0x49b9d933u, "bext s2,s3,s11"},
    {RISCV_OP_BEXTI, 64, 30, 31, 0, 0, 63, 0x4bffdf13u, "bexti t5,t6,63"},
    {RISCV_OP_BINV, 64, 18, 19, 27, 0, 0, 0x69b99933u, "binv s2,s3,s11"},
    {RISCV_OP_BINVI, 64, 30, 31, 0, 0, 63, 0x6bff9f13u, "binvi t5,t6,63"},
    {RISCV_OP_BSET, 32, 18, 19, 27, 0, 0, 0x29b99933u, "bset s2,s3,s11"},
    {RISCV_OP_BSETI, 64, 30, 31, 0, 0, 63, 0x2bff9f13u, "bseti t5,t6,63"},
    {RISCV_OP_CZERO_EQZ, 64, 18, 19, 27, 0, 0, 0x0fb9d933u,
     "czero.eqz s2,s3,s11"},
    {RISCV_OP_CZERO_NEZ, 32, 18, 19, 27, 0, 0, 0x0fb9f933u,
     "czero.nez s2,s3,s11"},
    {RISCV_OP_PACK, 32, 10, 11, 12, 0, 0, 0x08c5c533u, "pack a0,a1,a2"},
    {RISCV_OP_PACKH, 64, 10, 11, 12, 0, 0, 0x08c5f533u, "packh a0,a1,a2"},
    {RISCV_OP_PACKW, 64, 10, 11, 12, 0, 0, 0x08c5c53bu, "packw a0,a1,a2"},
    {RISCV_OP_BREV8, 32, 10, 11, 0, 0, 0, 0x6875d513u, "brev8 a0,a1"},
    {RISCV_OP_ZIP, 32, 10, 11, 0, 0, 0, 0x08f59513u, "zip a0,a1"},
    {RISCV_OP_UNZIP, 32, 10, 11, 0, 0, 0, 0x08f5d513u, "unzip a0,a1"},
    {RISCV_OP_CLMUL, 64, 10, 11, 12, 0, 0, 0x0ac59533u, "clmul a0,a1,a2"},
    {RISCV_OP_CLMULH, 32, 10, 11, 12, 0, 0, 0x0ac5b533u, "clmulh a0,a1,a2"},
    {RISCV_OP_CLMULR, 64, 10, 11, 12, 0, 0, 0x0ac5a533u, "clmulr a0,a1,a2"},
    {RISCV_OP_XPERM4, 32, 10, 11, 12, 0, 0, 0x28c5a533u, "xperm4 a0,a1,a2"},
    {RISCV_OP_XPERM8, 64, 10, 11, 12, 0, 0, 0x28c5c533u, "xperm8 a0,a1,a2"},
    {RISCV_OP_AES32DSI, 32, 10, 11, 12, 0, 3, 0xeac58533u,
     "aes32dsi a0,a1,a2,3"},
    {RISCV_OP_AES32DSMI, 32, 10, 11, 12, 0, 1, 0x6ec58533u,
     "aes32dsmi a0,a1,a2,1"},
    {RISCV_OP_AES32ESI, 32, 10, 11, 12, 0, 2, 0xa2c58533u,
     "aes32esi a0,a1,a2,2"},
    {RISCV_OP_AES32ESMI, 32, 10, 11, 12, 0, 3, 0xe6c58533u,
     "aes32esmi a0,a1,a2,3"},
    {RISCV_OP_AES64DS, 64, 10, 11, 12, 0, 0, 0x3ac58533u, "aes64ds a0,a1,a2"},
    {RISCV_OP_AES64DSM, 64, 10, 11, 12, 0, 0, 0x3ec58533u, "aes64dsm a0,a1,a2"},
    {RISCV_OP_AES64ES, 64, 10, 11, 12, 0, 0, 0x32c58533u, "aes64es a0,a1,a2"},
    {RISCV_OP_AES64ESM, 64, 10, 11, 12, 0, 0, 0x36c58533u, "aes64esm a0,a1,a2"},
    {RISCV_OP_AES64IM, 64, 10, 11, 0, 0, 0, 0x30059513u, "aes64im a0,a1"},
    {RISCV_OP_AES64KS1I, 64, 10, 11, 0, 0, 10, 0x31a59513u,
     "aes64ks1i a0,a1,10"},
    {RISCV_OP_AES64KS2, 64, 10, 11, 12, 0, 0, 0x7ec58533u, "aes64ks2 a0,a1,a2"},
    {RISCV_OP_SHA256SIG0, 32, 10, 11, 0, 0, 0, 0x10259513u, "sha256sig0 a0,a1"},
    {RISCV_OP_SHA256SIG1, 64, 10, 11, 0, 0, 0, 0x10359513u, "sha256sig1 a0,a1"},
    {RISCV_OP_SHA256SUM0, 32, 10, 11, 0, 0, 0, 0x10059513u, "sha256sum0 a0,a1"},
    {RISCV_OP_SHA256SUM1, 64, 10, 11, 0, 0, 0, 0x10159513u, "sha256sum1 a0,a1"},
    {RISCV_OP_SHA512SIG0H, 32, 10, 11, 12, 0, 0, 0x5cc58533u,
     "sha512sig0h a0,a1,a2"},
    {RISCV_OP_SHA512SIG0L, 32, 10, 11, 12, 0, 0, 0x54c58533u,
     "sha512sig0l a0,a1,a2"},
    {RISCV_OP_SHA512SIG1H, 32, 10, 11, 12, 0, 0, 0x5ec58533u,
     "sha512sig1h a0,a1,a2"},
    {RISCV_OP_SHA512SIG1L, 32, 10, 11, 12, 0, 0, 0x56c58533u,
     "sha512sig1l a0,a1,a2"},
    {RISCV_OP_SHA512SUM0R, 32, 10, 11, 12, 0, 0, 0x50c58533u,
     "sha512sum0r a0,a1,a2"},
    {RISCV_OP_SHA512SUM1R, 32, 10, 11, 12, 0, 0, 0x52c58533u,
     "sha512sum1r a0,a1,a2"},
    {RISCV_OP_SHA512SIG0, 64, 10, 11, 0, 0, 0, 0x10659513u, "sha512sig0 a0,a1"},
    {RISCV_OP_SHA512SIG1, 64, 10, 11, 0, 0, 0, 0x10759513u, "sha512sig1 a0,a1"},
    {RISCV_OP_SHA512SUM0, 64, 10, 11, 0, 0, 0, 0x10459513u, "sha512sum0 a0,a1"},
    {RISCV_OP_SHA512SUM1, 64, 10, 11, 0, 0, 0, 0x10559513u, "sha512sum1 a0,a1"},
    {RISCV_OP_SM4ED, 32, 10, 11, 12, 0, 3, 0xf0c58533u, "sm4ed a0,a1,a2,3"},
    {RISCV_OP_SM4KS, 64, 10, 11, 12, 0, 3, 0xf4c58533u, "sm4ks a0,a1,a2,3"},
    {RISCV_OP_SM3P0, 32, 10, 11, 0, 0, 0, 0x10859513u, "sm3p0 a0,a1"},
    {RISCV_OP_SM3P1, 64, 10, 11, 0, 0, 0, 0x10959513u, "sm3p1 a0,a1"},
    {RISCV_OP_SRET, 64, 0, 0, 0, 0, 0, 0x10200073u, "sret"},
    {RISCV_OP_SFENCE_VMA, 64, 0, 10, 11, 0, 0, 0x12b50073u, "sfence.vma a0,a1"},
    {RISCV_OP_SINVAL_VMA, 64, 0, 10, 11, 0, 0, 0x16b50073u, "sinval.vma a0,a1"},
    {RISCV_OP_SFENCE_W_INVAL, 64, 0, 0, 0, 0, 0, 0x18000073u, "sfence.w.inval"},
    {RISCV_OP_SFENCE_INVAL_IR, 64, 0, 0, 0, 0, 0, 0x18100073u,
     "sfence.inval.ir"},
    {RISCV_OP_WRS_NTO, 64, 0, 0, 0, 0, 0, 0x00d00073u, "wrs.nto"},
    {RISCV_OP_WRS_STO, 64, 0, 0, 0, 0, 0, 0x01d00073u, "wrs.sto"},
    {RISCV_OP_PAUSE, 64, 0, 0, 0, 0, 0, 0x0100000fu, "pause"},
    {RISCV_OP_CBO_CLEAN, 64, 0, 10, 0, 0, 0, 0x0015200fu, "cbo.clean (a0)"},
    {RISCV_OP_CBO_FLUSH, 64, 0, 11, 0, 0, 0, 0x0025a00fu, "cbo.flush (a1)"},
    {RISCV_OP_CBO_INVAL, 64, 0, 5, 0, 0, 0, 0x0002a00fu, "cbo.inval (t0)"},
    {RISCV_OP_CBO_ZERO, 64, 0, 9, 0, 0, 0, 0x0044a00fu, "cbo.zero (s1)"},
    {RISCV_OP_FLH, 64, 10, 2, 0, 0, -4, 0xffc11507u, "flh fa0,-4(sp)"},
    {RISCV_OP_FSH, 64, 0, 8, 31, 0, 2046, 0x7ff41f27u, "fsh ft11,2046(s0)"},
    {RISCV_OP_FMV_X_H, 64, 11, 31, 0, 0, 0, 0xe40f85d3u, "fmv.x.h a1,ft11"},
    {RISCV_OP_FMV_H_X, 64, 10, 11, 0, 0, 0, 0xf4058553u, "fmv.h.x fa0,a1"},
    {RISCV_OP_FCVT_S_H, 64, 10, 11, 0, 0, 0, 0x40258553u,
     "fcvt.s.h rne,fa0,fa1"},
    {RISCV_OP_FCVT_H_S, 64, 10, 11, 0, 1, 0, 0x44059553u,
     "fcvt.h.s rtz,fa0,fa1"},
    {RISCV_OP_FCVT_D_H, 64, 10, 11, 0, 0, 0, 0x42258553u,
     "fcvt.d.h rne,fa0,fa1"},
    {RISCV_OP_FCVT_H_D, 64, 10, 11, 0, 3, 0, 0x4415b553u,
     "fcvt.h.d rup,fa0,fa1"},
    {RISCV_OP_FMADD_H, 32, 1, 9, 18, 0, 27, 0xdd2480c3u,
     "fmadd.h rne,ft1,fs1,fs2,fs11"},
    {RISCV_OP_FMSUB_H, 32, 2, 9, 18, 1, 27, 0xdd249147u,
     "fmsub.h rtz,ft2,fs1,fs2,fs11"},
    {RISCV_OP_FNMSUB_H, 32, 3, 9, 18, 4, 27, 0xdd24c1cbu,
     "fnmsub.h rmm,ft3,fs1,fs2,fs11"},
    {RISCV_OP_FNMADD_H, 32, 4, 9, 18, 7, 27, 0xdd24f24fu,
     "fnmadd.h dyn,ft4,fs1,fs2,fs11"},
    {RISCV_OP_FADD_H, 32, 10, 20, 30, 0, 0, 0x05ea0553u,
     "fadd.h rne,fa0,fs4,ft10"},
    {RISCV_OP_FSUB_H, 32, 11, 20, 30, 2, 0, 0x0dea25d3u,
     "fsub.h rdn,fa1,fs4,ft10"},
    {RISCV_OP_FMUL_H, 32, 12, 20, 30, 3, 0, 0x15ea3653u,
     "fmul.h rup,fa2,fs4,ft10"},
    {RISCV_OP_FDIV_H, 32, 13, 20, 30, 7, 0, 0x1dea76d3u,
     "fdiv.h dyn,fa3,fs4,ft10"},
    {RISCV_OP_FSQRT_H, 32, 5, 6, 0, 1, 0, 0x5c0312d3u, "fsqrt.h rtz,ft5,ft6"},
    {RISCV_OP_FSGNJ_H, 32, 1, 12, 23, 0, 0, 0x257600d3u, "fsgnj.h ft1,fa2,fs7"},
    {RISCV_OP_FSGNJN_H, 32, 2, 12, 23, 0, 0, 0x25761153u,
     "fsgnjn.h ft2,fa2,fs7"},
    {RISCV_OP_FSGNJX_H, 32, 3, 12, 23, 0, 0, 0x257621d3u,
     "fsgnjx.h ft3,fa2,fs7"},
    {RISCV_OP_FMIN_H, 32, 4, 12, 23, 0, 0, 0x2d760253u, "fmin.h ft4,fa2,fs7"},
    {RISCV_OP_FMAX_H, 32, 5, 12, 23, 0, 0, 0x2d7612d3u, "fmax.h ft5,fa2,fs7"},
    {RISCV_OP_FEQ_H, 32, 5, 10, 11, 0, 0, 0xa4b522d3u, "feq.h t0,fa0,fa1"},
    {RISCV_OP_FLT_H, 32, 5, 10, 11, 0, 0, 0xa4b512d3u, "flt.h t0,fa0,fa1"},
    {RISCV_OP_FLE_H, 32, 5, 10, 11, 0, 0, 0xa4b502d3u, "fle.h t0,fa0,fa1"},
    {RISCV_OP_FCLASS_H, 32, 6, 17, 0, 0, 0, 0xe4089353u, "fclass.h t1,fa7"},
    {RISCV_OP_FCVT_W_H, 32, 10, 8, 0, 1, 0, 0xc4041553u, "fcvt.w.h rtz,a0,fs0"},
    {RISCV_OP_FCVT_WU_H, 32, 10, 8, 0, 1, 0, 0xc4141553u,
     "fcvt.wu.h rtz,a0,fs0"},
    {RISCV_OP_FCVT_L_H, 64, 10, 8, 0, 1, 0, 0xc4241553u, "fcvt.l.h rtz,a0,fs0"},
    {RISCV_OP_FCVT_LU_H, 64, 10, 8, 0, 1, 0, 0xc4341553u,
     "fcvt.lu.h rtz,a0,fs0"},
    {RISCV_OP_FCVT_H_W, 32, 10, 8, 0, 0, 0, 0xd4040553u, "fcvt.h.w rne,fa0,s0"},
    {RISCV_OP_FCVT_H_WU, 32, 10, 8, 0, 0, 0, 0xd4140553u,
     "fcvt.h.wu rne,fa0,s0"},
    {RISCV_OP_FCVT_H_L, 64, 10, 8, 0, 0, 0, 0xd4240553u, "fcvt.h.l rne,fa0,s0"},
    {RISCV_OP_FCVT_H_LU, 64, 10, 8, 0, 0, 0, 0xd4340553u,
     "fcvt.h.lu rne,fa0,s0"},
    {RISCV_OP_LR_W, 32, 10, 12, 0, 0, 0, 0x1006252fu, "lr.w a0,(a2)"},
    {RISCV_OP_SC_W, 32, 31, 8, 5, 0, 1, 0x1a542fafu, "sc.w.rl t6,t0,(s0)"},
    {RISCV_OP_AMOSWAP_W, 32, 10, 12, 11, 0, 2, 0x0cb6252fu,
     "amoswap.w.aq a0,a1,(a2)"},
    {RISCV_OP_AMOADD_W, 32, 31, 8, 5, 0, 3, 0x06542fafu,
     "amoadd.w.aq.rl t6,t0,(s0)"},
    {RISCV_OP_AMOXOR_W, 32, 10, 12, 11, 0, 0, 0x20b6252fu,
     "amoxor.w a0,a1,(a2)"},
    {RISCV_OP_AMOAND_W, 32, 31, 8, 5, 0, 1, 0x62542fafu,
     "amoand.w.rl t6,t0,(s0)"},
    {RISCV_OP_AMOOR_W, 32, 10, 12, 11, 0, 2, 0x44b6252fu,
     "amoor.w.aq a0,a1,(a2)"},
    {RISCV_OP_AMOMIN_W, 32, 31, 8, 5, 0, 3, 0x86542fafu,
     "amomin.w.aq.rl t6,t0,(s0)"},
    {RISCV_OP_AMOMAX_W, 32, 10, 12, 11, 0, 0, 0xa0b6252fu,
     "amomax.w a0,a1,(a2)"},
    {RISCV_OP_AMOMINU_W, 32, 31, 8, 5, 0, 1, 0xc2542fafu,
     "amominu.w.rl t6,t0,(s0)"},
    {RISCV_OP_AMOMAXU_W, 32, 10, 12, 11, 0, 2, 0xe4b6252fu,
     "amomaxu.w.aq a0,a1,(a2)"},
    {RISCV_OP_LR_D, 64, 31, 8, 0, 0, 3, 0x16043fafu, "lr.d.aq.rl t6,(s0)"},
    {RISCV_OP_SC_D, 64, 10, 12, 11, 0, 0, 0x18b6352fu, "sc.d a0,a1,(a2)"},
    {RISCV_OP_AMOSWAP_D, 64, 31, 8, 5, 0, 1, 0x0a543fafu,
     "amoswap.d.rl t6,t0,(s0)"},
    {RISCV_OP_AMOADD_D, 64, 10, 12, 11, 0, 2, 0x04b6352fu,
     "amoadd.d.aq a0,a1,(a2)"},
    {RISCV_OP_AMOXOR_D, 64, 31, 8, 5, 0, 3, 0x26543fafu,
     "amoxor.d.aq.rl t6,t0,(s0)"},
    {RISCV_OP_AMOAND_D, 64, 10, 12, 11, 0, 0, 0x60b6352fu,
     "amoand.d a0,a1,(a2)"},
    {RISCV_OP_AMOOR_D, 64, 31, 8, 5, 0, 1, 0x42543fafu,
     "amoor.d.rl t6,t0,(s0)"},
    {RISCV_OP_AMOMIN_D, 64, 10, 12, 11, 0, 2, 0x84b6352fu,
     "amomin.d.aq a0,a1,(a2)"},
    {RISCV_OP_AMOMAX_D, 64, 31, 8, 5, 0, 3, 0xa6543fafu,
     "amomax.d.aq.rl t6,t0,(s0)"},
    {RISCV_OP_AMOMINU_D, 64, 10, 12, 11, 0, 0, 0xc0b6352fu,
     "amominu.d a0,a1,(a2)"},
    {RISCV_OP_AMOMAXU_D, 64, 31, 8, 5, 0, 1, 0xe2543fafu,
     "amomaxu.d.rl t6,t0,(s0)"},
    {RISCV_OP_FLW, 32, 10, 2, 0, 0, -4, 0xffc12507u, "flw fa0,-4(sp)"},
    {RISCV_OP_FSW, 32, 0, 8, 31, 0, 2047, 0x7ff42fa7u, "fsw ft11,2047(s0)"},
    {RISCV_OP_FMADD_S, 32, 1, 9, 18, 0, 27, 0xd92480c3u,
     "fmadd.s rne,ft1,fs1,fs2,fs11"},
    {RISCV_OP_FMSUB_S, 32, 2, 9, 18, 1, 27, 0xd9249147u,
     "fmsub.s rtz,ft2,fs1,fs2,fs11"},
    {RISCV_OP_FNMSUB_S, 32, 3, 9, 18, 4, 27, 0xd924c1cbu,
     "fnmsub.s rmm,ft3,fs1,fs2,fs11"},
    {RISCV_OP_FNMADD_S, 32, 4, 9, 18, 7, 27, 0xd924f24fu,
     "fnmadd.s dyn,ft4,fs1,fs2,fs11"},
    {RISCV_OP_FADD_S, 32, 10, 20, 30, 0, 0, 0x01ea0553u,
     "fadd.s rne,fa0,fs4,ft10"},
    {RISCV_OP_FSUB_S, 32, 11, 20, 30, 2, 0, 0x09ea25d3u,
     "fsub.s rdn,fa1,fs4,ft10"},
    {RISCV_OP_FMUL_S, 32, 12, 20, 30, 3, 0, 0x11ea3653u,
     "fmul.s rup,fa2,fs4,ft10"},
    {RISCV_OP_FDIV_S, 32, 13, 20, 30, 7, 0, 0x19ea76d3u,
     "fdiv.s dyn,fa3,fs4,ft10"},
    {RISCV_OP_FSQRT_S, 32, 5, 6, 0, 1, 0, 0x580312d3u, "fsqrt.s rtz,ft5,ft6"},
    {RISCV_OP_FSGNJ_S, 32, 1, 12, 23, 0, 0, 0x217600d3u, "fsgnj.s ft1,fa2,fs7"},
    {RISCV_OP_FSGNJN_S, 32, 2, 12, 23, 0, 0, 0x21761153u,
     "fsgnjn.s ft2,fa2,fs7"},
    {RISCV_OP_FSGNJX_S, 32, 3, 12, 23, 0, 0, 0x217621d3u,
     "fsgnjx.s ft3,fa2,fs7"},
    {RISCV_OP_FMIN_S, 32, 4, 12, 23, 0, 0, 0x29760253u, "fmin.s ft4,fa2,fs7"},
    {RISCV_OP_FMAX_S, 32, 5, 12, 23, 0, 0, 0x297612d3u, "fmax.s ft5,fa2,fs7"},
    {RISCV_OP_FCVT_W_S, 32, 10, 8, 0, 1, 0, 0xc0041553u, "fcvt.w.s rtz,a0,fs0"},
    {RISCV_OP_FCVT_WU_S, 32, 10, 8, 0, 1, 0, 0xc0141553u,
     "fcvt.wu.s rtz,a0,fs0"},
    {RISCV_OP_FCVT_L_S, 64, 10, 8, 0, 1, 0, 0xc0241553u, "fcvt.l.s rtz,a0,fs0"},
    {RISCV_OP_FCVT_LU_S, 64, 10, 8, 0, 1, 0, 0xc0341553u,
     "fcvt.lu.s rtz,a0,fs0"},
    {RISCV_OP_FMV_X_W, 32, 11, 31, 0, 0, 0, 0xe00f85d3u, "fmv.x.w a1,ft11"},
    {RISCV_OP_FEQ_S, 32, 5, 10, 11, 0, 0, 0xa0b522d3u, "feq.s t0,fa0,fa1"},
    {RISCV_OP_FLT_S, 32, 5, 10, 11, 0, 0, 0xa0b512d3u, "flt.s t0,fa0,fa1"},
    {RISCV_OP_FLE_S, 32, 5, 10, 11, 0, 0, 0xa0b502d3u, "fle.s t0,fa0,fa1"},
    {RISCV_OP_FCLASS_S, 32, 6, 17, 0, 0, 0, 0xe0089353u, "fclass.s t1,fa7"},
    {RISCV_OP_FCVT_S_W, 32, 10, 8, 0, 0, 0, 0xd0040553u, "fcvt.s.w rne,fa0,s0"},
    {RISCV_OP_FCVT_S_WU, 32, 10, 8, 0, 0, 0, 0xd0140553u,
     "fcvt.s.wu rne,fa0,s0"},
    {RISCV_OP_FCVT_S_L, 64, 10, 8, 0, 0, 0, 0xd0240553u, "fcvt.s.l rne,fa0,s0"},
    {RISCV_OP_FCVT_S_LU, 64, 10, 8, 0, 0, 0, 0xd0340553u,
     "fcvt.s.lu rne,fa0,s0"},
    {RISCV_OP_FMV_W_X, 32, 31, 10, 0, 0, 0, 0xf0050fd3u, "fmv.w.x ft11,a0"},
    {RISCV_OP_FLD, 32, 10, 2, 0, 0, -8, 0xff813507u, "fld fa0,-8(sp)"},
    {RISCV_OP_FSD, 32, 0, 8, 31, 0, 2040, 0x7ff43c27u, "fsd ft11,2040(s0)"},
    {RISCV_OP_FMADD_D, 32, 1, 9, 18, 0, 27, 0xdb2480c3u,
     "fmadd.d rne,ft1,fs1,fs2,fs11"},
    {RISCV_OP_FMSUB_D, 32, 2, 9, 18, 1, 27, 0xdb249147u,
     "fmsub.d rtz,ft2,fs1,fs2,fs11"},
    {RISCV_OP_FNMSUB_D, 32, 3, 9, 18, 4, 27, 0xdb24c1cbu,
     "fnmsub.d rmm,ft3,fs1,fs2,fs11"},
    {RISCV_OP_FNMADD_D, 32, 4, 9, 18, 7, 27, 0xdb24f24fu,
     "fnmadd.d dyn,ft4,fs1,fs2,fs11"},
    {RISCV_OP_FADD_D, 32, 10, 20, 30, 0, 0, 0x03ea0553u,
     "fadd.d rne,fa0,fs4,ft10"},
    {RISCV_OP_FSUB_D, 32, 11, 20, 30, 2, 0, 0x0bea25d3u,
     "fsub.d rdn,fa1,fs4,ft10"},
    {RISCV_OP_FMUL_D, 32, 12, 20, 30, 3, 0, 0x13ea3653u,
     "fmul.d rup,fa2,fs4,ft10"},
    {RISCV_OP_FDIV_D, 32, 13, 20, 30, 7, 0, 0x1bea76d3u,
     "fdiv.d dyn,fa3,fs4,ft10"},
    {RISCV_OP_FSQRT_D, 32, 5, 6, 0, 1, 0, 0x5a0312d3u, "fsqrt.d rtz,ft5,ft6"},
    {RISCV_OP_FSGNJ_D, 32, 1, 12, 23, 0, 0, 0x237600d3u, "fsgnj.d ft1,fa2,fs7"},
    {RISCV_OP_FSGNJN_D, 32, 2, 12, 23, 0, 0, 0x23761153u,
     "fsgnjn.d ft2,fa2,fs7"},
    {RISCV_OP_FSGNJX_D, 32, 3, 12, 23, 0, 0, 0x237621d3u,
     "fsgnjx.d ft3,fa2,fs7"},
    {RISCV_OP_FMIN_D, 32, 4, 12, 23, 0, 0, 0x2b760253u, "fmin.d ft4,fa2,fs7"},
    {RISCV_OP_FMAX_D, 32, 5, 12, 23, 0, 0, 0x2b7612d3u, "fmax.d ft5,fa2,fs7"},
    {RISCV_OP_FCVT_S_D, 32, 6, 7, 0, 0, 0, 0x40138353u, "fcvt.s.d rne,ft6,ft7"},
    {RISCV_OP_FEQ_D, 32, 5, 10, 11, 0, 0, 0xa2b522d3u, "feq.d t0,fa0,fa1"},
    {RISCV_OP_FLT_D, 32, 5, 10, 11, 0, 0, 0xa2b512d3u, "flt.d t0,fa0,fa1"},
    {RISCV_OP_FLE_D, 32, 5, 10, 11, 0, 0, 0xa2b502d3u, "fle.d t0,fa0,fa1"},
    {RISCV_OP_FCLASS_D, 32, 6, 17, 0, 0, 0, 0xe2089353u, "fclass.d t1,fa7"},
    {RISCV_OP_FCVT_W_D, 32, 10, 8, 0, 1, 0, 0xc2041553u, "fcvt.w.d rtz,a0,fs0"},
    {RISCV_OP_FCVT_WU_D, 32, 10, 8, 0, 1, 0, 0xc2141553u,
     "fcvt.wu.d rtz,a0,fs0"},
    {RISCV_OP_FCVT_L_D, 64, 10, 8, 0, 1, 0, 0xc2241553u, "fcvt.l.d rtz,a0,fs0"},
    {RISCV_OP_FCVT_LU_D, 64, 10, 8, 0, 1, 0, 0xc2341553u,
     "fcvt.lu.d rtz,a0,fs0"},
    {RISCV_OP_FMV_X_D, 64, 11, 31, 0, 0, 0, 0xe20f85d3u, "fmv.x.d a1,ft11"},
    {RISCV_OP_FCVT_D_L, 64, 10, 8, 0, 0, 0, 0xd2240553u, "fcvt.d.l rne,fa0,s0"},
    {RISCV_OP_FCVT_D_LU, 64, 10, 8, 0, 0, 0, 0xd2340553u,
     "fcvt.d.lu rne,fa0,s0"},
    {RISCV_OP_FMV_D_X, 64, 31, 10, 0, 0, 0, 0xf2050fd3u, "fmv.d.x ft11,a0"},
    {RISCV_OP_FCVT_D_S, 32, 7, 6, 0, 0, 0, 0x420303d3u, "fcvt.d.s rne,ft7,ft6"},
    {RISCV_OP_FCVT_D_W, 32, 10, 8, 0, 0, 0, 0xd2040553u, "fcvt.d.w rne,fa0,s0"},
    {RISCV_OP_FCVT_D_WU, 32, 10, 8, 0, 0, 0, 0xd2140553u,
     "fcvt.d.wu rne,fa0,s0"},
};

typedef struct {
  uint32_t word;
  const char *text;
} KnownGood;

static const KnownGood KNOWN_GOOD[] = {
    {0xfffff2b7u, "lui t0,-1"},           {0x12345517u, "auipc a0,74565"},
    {0x001000efu, "jal ra,2048"},         {0xffc300e7u, "jalr ra,t1,-4"},
    {0x00b50863u, "beq a0,a1,16"},        {0x80010503u, "lb a0,-2048(sp)"},
    {0x7ff13503u, "ld a0,2047(sp)"},      {0x00846583u, "lwu a1,8(s0)"},
    {0xfe113c23u, "sd ra,-8(sp)"},        {0x7ef42fa3u, "sw a5,2047(s0)"},
    {0xff932293u, "slti t0,t1,-7"},       {0x03f31293u, "slli t0,t1,63"},
    {0x43f35293u, "srai t0,t1,63"},       {0x407302b3u, "sub t0,t1,t2"},
    {0x027352b3u, "divu t0,t1,t2"},       {0x027302bbu, "mulw t0,t1,t2"},
    {0xfff3029bu, "addiw t0,t1,-1"},      {0x01f3129bu, "slliw t0,t1,31"},
    {0x340312f3u, "csrrw t0,mscratch,t1"}, {0x305fd2f3u, "csrrwi t0,mtvec,31"},
    {0x00000073u, "ecall"},               {0x00100073u, "ebreak"},
    {0x30200073u, "mret"},                {0x10500073u, "wfi"},
    {0x0ff0000fu, "fence iorw,iorw"},     {0x0000100fu, "fence.i"},
};

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

static void test_ground_truth(void) {
  int i;
  int covered[RISCV_OP_COUNT];
  printf("ground truth (hand-derived, one or more per op):\n");
  memset(covered, 0, sizeof(covered));
  for (i = 0; i < COUNT(GROUND_TRUTH); i++) {
    const Vector *v = &GROUND_TRUTH[i];
    RiscvInst want = make(v->op, v->rd, v->rs1, v->rs2, v->csr, v->imm);
    RiscvInst got;
    uint32_t word = 0;
    char text[64];
    covered[v->op] = 1;
    check_int(v->text, riscv_encode(v->xlen, &want, &word), 1);
    check_word(v->text, word, v->word);
    check_int(v->text, riscv_decode(v->xlen, v->word, &got), 1);
    check_inst(v->text, &got, &want);
    check_int(v->text, riscv_format(&want, text, sizeof(text)),
              (long long)strlen(v->text));
    check_str(v->text, text, v->text);
  }
  for (i = RISCV_OP_INVALID + 1; i < RISCV_OP_COUNT; i++) {
    if (!covered[i] && !only16((RiscvOp)i)) {
      check_str("op without ground truth", riscv_op_info((RiscvOp)i)->mnemonic,
                "");
    }
  }

  printf("known-good vectors (independent decoder):\n");
  for (i = 0; i < COUNT(KNOWN_GOOD); i++) {
    RiscvInst got;
    uint32_t again = 0;
    char text[64];
    int ok = riscv_decode(64, KNOWN_GOOD[i].word, &got);
    check_int(KNOWN_GOOD[i].text, ok, 1);
    if (!ok) {
      continue;
    }
    riscv_format(&got, text, sizeof(text));
    check_str(KNOWN_GOOD[i].text, text, KNOWN_GOOD[i].text);
    check_int(KNOWN_GOOD[i].text, riscv_encode(64, &got, &again), 1);
    check_word(KNOWN_GOOD[i].text, again, KNOWN_GOOD[i].word);
  }
}

static RiscvInst sample(RiscvOp op, long long imm) {
  FieldUse u = uses(riscv_op_info(op)->format);
  return make(op, u.rd ? 5 : 0, u.rs1 ? 6 : 0, u.rs2 ? 7 : 0,
              u.csr ? 0x340 : 0, u.imm ? imm : 0);
}

static int enc_ok(int xlen, RiscvInst x) {
  uint32_t w;
  return riscv_encode(xlen, &x, &w);
}

static void test_boundaries(void) {
  int op;
  int xlen;
  char what[96];
  printf("immediate and operand boundaries:\n");
  for (op = RISCV_OP_INVALID + 1; op < RISCV_OP_COUNT; op++) {
    const RiscvOpInfo *info = riscv_op_info((RiscvOp)op);
    FieldUse u = uses(info->format);
    snprintf(what, sizeof(what), "%s rv64_only flag", info->mnemonic);
    check_int(what, info->rv64_only, is_rv64_only((RiscvOp)op));
    snprintf(what, sizeof(what), "%s extension", info->mnemonic);
    check_int(what, info->extension, expected_extension((RiscvOp)op));
    if (only16((RiscvOp)op)) {
      snprintf(what, sizeof(what), "%s has no 32-bit form", info->mnemonic);
      check_int(what, enc_ok(64, sample((RiscvOp)op, -16)), 0);
      continue;
    }
    snprintf(what, sizeof(what), "%s at xlen 32", info->mnemonic);
    check_int(what, enc_ok(32, sample((RiscvOp)op, 0)), !info->rv64_only);
    snprintf(what, sizeof(what), "%s at xlen 16", info->mnemonic);
    check_int(what, enc_ok(16, sample((RiscvOp)op, 0)), 0);
    snprintf(what, sizeof(what), "%s at xlen 128", info->mnemonic);
    check_int(what, enc_ok(128, sample((RiscvOp)op, 0)), 0);
    for (xlen = 32; xlen <= 64; xlen += 32) {
      long long lo;
      long long hi;
      int even;
      RiscvInst x;
      if (!op_valid_at((RiscvOp)op, xlen)) {
        continue;
      }
      if (u.imm) {
        imm_range((RiscvOp)op, xlen, &lo, &hi, &even);
        snprintf(what, sizeof(what), "%s/%d imm min %lld", info->mnemonic,
                 xlen, lo);
        check_int(what, enc_ok(xlen, sample((RiscvOp)op, lo)), 1);
        snprintf(what, sizeof(what), "%s/%d imm max %lld", info->mnemonic,
                 xlen, hi);
        check_int(what, enc_ok(xlen, sample((RiscvOp)op, hi)), 1);
        snprintf(what, sizeof(what), "%s/%d imm min-1", info->mnemonic, xlen);
        check_int(what, enc_ok(xlen, sample((RiscvOp)op, lo - 1)), 0);
        snprintf(what, sizeof(what), "%s/%d imm max+1", info->mnemonic, xlen);
        check_int(what, enc_ok(xlen, sample((RiscvOp)op, hi + 1)), 0);
        if (even) {
          snprintf(what, sizeof(what), "%s/%d odd offset", info->mnemonic,
                   xlen);
          check_int(what, enc_ok(xlen, sample((RiscvOp)op, 3)), 0);
          check_int(what, enc_ok(xlen, sample((RiscvOp)op, -1)), 0);
        }
      }
      if (u.csr) {
        x = sample((RiscvOp)op, 1);
        x.csr = 0;
        snprintf(what, sizeof(what), "%s/%d csr 0", info->mnemonic, xlen);
        check_int(what, enc_ok(xlen, x), 1);
        x.csr = 4095;
        check_int(what, enc_ok(xlen, x), 1);
        x.csr = -1;
        snprintf(what, sizeof(what), "%s/%d csr -1", info->mnemonic, xlen);
        check_int(what, enc_ok(xlen, x), 0);
        x.csr = 4096;
        snprintf(what, sizeof(what), "%s/%d csr 4096", info->mnemonic, xlen);
        check_int(what, enc_ok(xlen, x), 0);
      }
      {
        int bad[2] = {-1, 32};
        int b;
        for (b = 0; b < 2; b++) {
          snprintf(what, sizeof(what), "%s/%d reg %d", info->mnemonic, xlen,
                   bad[b]);
          if (u.rd) {
            x = sample((RiscvOp)op, 0);
            x.rd = bad[b];
            check_int(what, enc_ok(xlen, x), 0);
          }
          if (u.rs1) {
            x = sample((RiscvOp)op, 0);
            x.rs1 = bad[b];
            check_int(what, enc_ok(xlen, x), 0);
          }
          if (u.rs2) {
            x = sample((RiscvOp)op, 0);
            x.rs2 = bad[b];
            check_int(what, enc_ok(xlen, x), 0);
          }
        }
      }
    }
  }

  {
    RiscvOp shifts[3] = {RISCV_OP_SLLI, RISCV_OP_SRLI, RISCV_OP_SRAI};
    int s;
    long long sh;
    for (s = 0; s < 3; s++) {
      for (sh = 32; sh <= 63; sh++) {
        snprintf(what, sizeof(what), "%s shamt %lld",
                 riscv_op_info(shifts[s])->mnemonic, sh);
        check_int(what, enc_ok(64, sample(shifts[s], sh)), 1);
        check_int(what, enc_ok(32, sample(shifts[s], sh)), 0);
      }
    }
    check_int("slliw shamt 32 at xlen 64",
              enc_ok(64, sample(RISCV_OP_SLLIW, 32)), 0);
    check_int("sraiw shamt 31 at xlen 64",
              enc_ok(64, sample(RISCV_OP_SRAIW, 31)), 1);
  }

  {
    RiscvInst x = make(RISCV_OP_INVALID, 0, 0, 0, 0, 0);
    uint32_t w = 0;
    check_int("op INVALID rejected", riscv_encode(64, &x, &w), 0);
    x.op = RISCV_OP_COUNT;
    check_int("op COUNT rejected", riscv_encode(64, &x, &w), 0);
    x.op = (RiscvOp)-1;
    check_int("op -1 rejected", riscv_encode(64, &x, &w), 0);
    x = make(RISCV_OP_ADD, 1, 2, 3, 0, 0);
    check_int("NULL word rejected", riscv_encode(64, &x, NULL), 0);
    check_int("NULL inst rejected", riscv_encode(64, NULL, &w), 0);
    check_int("decode at xlen 16", riscv_decode(16, 0x00000073u, &x), 0);
    check_int("decode NULL inst", riscv_decode(64, 0x00000073u, NULL), 0);
  }

  {
    RiscvInst x;
    check_int("srai shamt 32 at xlen 32", riscv_decode(32, 0x42035293u, &x),
              0);
    check_int("srai shamt 32 at xlen 64", riscv_decode(64, 0x42035293u, &x),
              1);
    check_int("slliw shamt bit5 set", riscv_decode(64, 0x0201129bu, &x), 0);
    check_int("add reserved funct7", riscv_decode(64, 0x807302b3u, &x), 0);
    check_int("sub funct7 0x60", riscv_decode(64, 0xc07302b3u, &x), 0);
    check_int("srli funct6 0x01", riscv_decode(64, 0x04035293u, &x), 0);
    check_int("ld at xlen 32", riscv_decode(32, 0x7ff13503u, &x), 0);
    check_int("mulw at xlen 32", riscv_decode(32, 0x027302bbu, &x), 0);
    check_int("fence rw,rw not accepted", riscv_decode(64, 0x0330000fu, &x),
              0);
    check_int("fence.i with rd", riscv_decode(64, 0x0000108fu, &x), 0);
    check_int("jalr funct3 1", riscv_decode(64, 0xffc310e7u, &x), 0);
    check_int("ecall with rd", riscv_decode(64, 0x000000f3u, &x), 0);
    check_int("all zeros", riscv_decode(64, 0x00000000u, &x), 0);
    check_int("all ones", riscv_decode(64, 0xffffffffu, &x), 0);
    check_int("compressed parcel", riscv_decode(64, 0x00004501u, &x), 0);
  }

  check_int("length 32-bit", riscv_instruction_length(0x0073u), 4);
  check_int("length 16-bit q0", riscv_instruction_length(0x4501u), 2);
  check_int("length 16-bit q2", riscv_instruction_length(0x8082u), 2);
  check_int("length 16-bit q1", riscv_instruction_length(0x0001u), 2);
  check_int("length 48-bit reserved", riscv_instruction_length(0x001Fu), 0);
  check_int("length 64-bit reserved", riscv_instruction_length(0x003Fu), 0);
  check_int("length 32-bit bits4:2=011", riscv_instruction_length(0x000Fu), 4);
}

static int imm_samples(RiscvOp op, int xlen, long long *out) {
  long long lo;
  long long hi;
  int even;
  int n = 0;
  long long mids[] = {0, 1, -1, 2, -2, 4, 6, 100, -100, 0x555, -0x556,
                      0xAAA, 2046, -2046, 30, 31, 32, 62, 63, 2048, -2048,
                      4094, -4096, 0x5554, 0x7FFFE, -0x80000, 0xFFFFF, 0x12345,
                      0x55554, -0x55556};
  int i;
  imm_range(op, xlen, &lo, &hi, &even);
  out[n++] = lo;
  out[n++] = hi;
  for (i = 0; i < COUNT(mids); i++) {
    long long v = mids[i];
    if (v < lo || v > hi || (even && (v & 1))) {
      continue;
    }
    out[n++] = v;
  }
  return n;
}

static long long canonical_imm(RiscvOp op, long long imm) {
  if (riscv_op_info(op)->format == RISCV_FMT_U && imm > 524287) {
    return imm - 1048576;
  }
  return imm;
}

static void test_roundtrip(void) {
  static const int regs[] = {0, 1, 2, 5, 8, 10, 15, 17, 18, 27, 28, 31};
  static const int csrs[] = {0x000, 0x001, 0x300, 0x340, 0x7c0,
                             0xb00, 0xc01, 0xf14, 0x555, 0xfff};
  static const RiscvIsa zbkb[] = {{32, RISCV_EXT_I | RISCV_EXT_ZBKB},
                                   {64, RISCV_EXT_I | RISCV_EXT_ZBKB}};
  int op;
  int xlen;
  int fails_before = g_fail;
  long attempts = 0;
  printf("round trip encode -> decode -> encode:\n");
  for (op = RISCV_OP_INVALID + 1; op < RISCV_OP_COUNT; op++) {
    FieldUse u = uses(riscv_op_info((RiscvOp)op)->format);
    for (xlen = 32; xlen <= 64; xlen += 32) {
      long long imms[64];
      int n;
      int k;
      int i;
      if (!op_valid_at((RiscvOp)op, xlen)) {
        continue;
      }
      n = u.imm ? imm_samples((RiscvOp)op, xlen, imms) : 1;
      if (!u.imm) {
        imms[0] = 0;
      }
      for (i = 0; i < n; i++) {
        for (k = 0; k < COUNT(regs); k++) {
          RiscvInst x = make((RiscvOp)op, u.rd ? regs[k] : 0,
                             u.rs1 ? regs[(k + 3) % COUNT(regs)] : 0,
                             u.rs2 ? regs[(k + 7) % COUNT(regs)] : 0,
                             u.csr ? csrs[(k + i) % COUNT(csrs)] : 0, imms[i]);
          RiscvInst got;
          RiscvInst want = x;
          uint32_t w = 0;
          uint32_t again = 0;
          char what[96];
          attempts++;
          want.imm = canonical_imm(x.op, x.imm);
          snprintf(what, sizeof(what), "%s/%d rt imm=%lld reg=%d",
                   riscv_op_info(x.op)->mnemonic, xlen, (long long)x.imm,
                   regs[k]);
          if (!riscv_encode(xlen, &x, &w)) {
            check_int(what, 0, 1);
            continue;
          }
          if (!(op >= RISCV_OP_PACK && op <= RISCV_OP_UNZIP
                    ? riscv_decode_isa(&zbkb[xlen / 64], w, &got)
                    : riscv_decode(xlen, w, &got))) {
            check_word(what, 0xDEADBEEFu, w);
            continue;
          }
          check_inst(what, &got, &want);
          check_int(what, riscv_encode(xlen, &got, &again), 1);
          check_word(what, again, w);
        }
      }
    }
  }
  printf("  %ld instructions round-tripped, %d failures\n", attempts,
         g_fail - fails_before);
}

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;

static uint32_t next_random(void) {
  g_rng ^= g_rng >> 12;
  g_rng ^= g_rng << 25;
  g_rng ^= g_rng >> 27;
  return (uint32_t)((g_rng * 0x2545F4914F6CDD1Dull) >> 32);
}

static long g_decoded[2][RISCV_OP_COUNT];

static void soundness_word(uint32_t w) {
  int x;
  for (x = 0; x < 2; x++) {
    int xlen = x ? 64 : 32;
    RiscvInst inst;
    uint32_t again = 0;
    char text[64];
    if (!riscv_decode(xlen, w, &inst)) {
      continue;
    }
    g_decoded[x][inst.op]++;
    if (!riscv_encode(xlen, &inst, &again) || again != w) {
      char what[64];
      snprintf(what, sizeof(what), "re-encode at xlen %d", xlen);
      check_word(what, again, w);
      continue;
    }
    if (riscv_format(&inst, text, sizeof(text)) <= 0) {
      check_word("format of decoded word", 0, w);
      continue;
    }
    g_pass++;
  }
}

static void test_soundness(void) {
  static const uint32_t opcodes[] = {0x03, 0x0F, 0x13, 0x17, 0x1B, 0x23,
                                     0x2F, 0x33, 0x37, 0x3B, 0x63, 0x67,
                                     0x6F, 0x73, 0x07, 0x27, 0x43, 0x47,
                                     0x4B, 0x4F, 0x53};
  static const int pats[16][3] = {
      {0, 0, 0},   {0, 0, 1},   {0, 0, 2},  {0, 0, 5},
      {0, 0, 31},  {1, 2, 3},   {31, 31, 31}, {5, 0, 7},
      {0, 17, 0},  {10, 11, 12}, {31, 0, 0}, {0, 31, 0},
      {8, 9, 16},  {21, 10, 5}, {3, 30, 29}, {16, 8, 4}};
  long i;
  int o;
  int op;
  int fails_before = g_fail;
  long total = 0;
  printf("decoder soundness (decode succeeds => encode reproduces):\n");
  memset(g_decoded, 0, sizeof(g_decoded));
  for (i = 0; i < 4L * 1024 * 1024; i++) {
    soundness_word(next_random());
    total++;
  }
  for (o = 0; o < COUNT(opcodes); o++) {
    uint32_t f7;
    uint32_t f3;
    int p;
    for (f7 = 0; f7 < 128; f7++) {
      for (f3 = 0; f3 < 8; f3++) {
        for (p = 0; p < 16; p++) {
          uint32_t w = (f7 << 25) | ((uint32_t)pats[p][2] << 20) |
                       ((uint32_t)pats[p][1] << 15) | (f3 << 12) |
                       ((uint32_t)pats[p][0] << 7) | opcodes[o];
          soundness_word(w);
          total++;
        }
      }
    }
  }
  for (i = 0; i < COUNT(GROUND_TRUTH); i++) {
    soundness_word(GROUND_TRUTH[i].word);
    total++;
  }
  printf("  %ld words probed at xlen 32 and 64, %d failures\n", total,
         g_fail - fails_before);
  for (op = RISCV_OP_INVALID + 1; op < RISCV_OP_COUNT; op++) {
    char what[64];
    if (only16((RiscvOp)op)) {
      continue;
    }
    snprintf(what, sizeof(what), "%s reached by decoder sweep (64)",
             riscv_op_info((RiscvOp)op)->mnemonic);
    check_int(what, g_decoded[1][op] > 0, op_valid_at((RiscvOp)op, 64));
    snprintf(what, sizeof(what), "%s reached by decoder sweep (32)",
             riscv_op_info((RiscvOp)op)->mnemonic);
    check_int(what, g_decoded[0][op] > 0, !is_rv64_only((RiscvOp)op));
  }
}

static const char *const ABI_NAMES[32] = {
    "zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2", "s0", "s1", "a0",
    "a1",   "a2", "a3", "a4", "a5", "a6", "a7", "s2", "s3", "s4", "s5",
    "s6",   "s7", "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6"};

static const struct {
  const char *name;
  int number;
} CSRS[] = {
    {"fflags", 0x001},   {"frm", 0x002},        {"fcsr", 0x003},
    {"mstatus", 0x300},  {"misa", 0x301},       {"mie", 0x304},
    {"mtvec", 0x305},    {"mcounteren", 0x306}, {"mstatush", 0x310},
    {"mscratch", 0x340}, {"mepc", 0x341},       {"mcause", 0x342},
    {"mtval", 0x343},    {"mip", 0x344},        {"mcycle", 0xb00},
    {"minstret", 0xb02}, {"cycle", 0xc00},      {"time", 0xc01},
    {"instret", 0xc02},  {"mvendorid", 0xf11},  {"marchid", 0xf12},
    {"mimpid", 0xf13},   {"mhartid", 0xf14},    {"vstart", 0x008},
    {"vxsat", 0x009},    {"vxrm", 0x00a},       {"vcsr", 0x00f},
    {"vl", 0xc20},       {"vtype", 0xc21},      {"vlenb", 0xc22},
};

static void check_isa(const char *text, int ok, int xlen, RiscvExtSet ext) {
  RiscvIsa isa = {0, 0};
  int got = riscv_isa_parse(text, &isa);
  char what[96];
  snprintf(what, sizeof(what), "isa \"%s\"", text ? text : "(null)");
  check_int(what, got, ok);
  if (ok && got) {
    check_int(what, isa.xlen, xlen);
    check_int(what, isa.extensions, ext);
  }
}

static void test_text_and_names(void) {
  int i;
  char buf[64];
  printf("formatting, names, mnemonics, ISA strings:\n");

  {
    struct {
      RiscvInst x;
      const char *text;
    } cases[] = {
        {{RISCV_OP_ADD, 5, 6, 7, 0, 0}, "add t0,t1,t2"},
        {{RISCV_OP_ADDI, 10, 0, 0, 0, -1}, "addi a0,zero,-1"},
        {{RISCV_OP_SRAI, 5, 6, 0, 0, 63}, "srai t0,t1,63"},
        {{RISCV_OP_LB, 10, 2, 0, 0, -2048}, "lb a0,-2048(sp)"},
        {{RISCV_OP_SD, 0, 2, 1, 0, -8}, "sd ra,-8(sp)"},
        {{RISCV_OP_BEQ, 0, 10, 11, 0, 16}, "beq a0,a1,16"},
        {{RISCV_OP_LUI, 5, 0, 0, 0, -1}, "lui t0,-1"},
        {{RISCV_OP_JAL, 1, 0, 0, 0, 2048}, "jal ra,2048"},
        {{RISCV_OP_JALR, 1, 6, 0, 0, -4}, "jalr ra,t1,-4"},
        {{RISCV_OP_CSRRW, 5, 6, 0, 0x340, 0}, "csrrw t0,mscratch,t1"},
        {{RISCV_OP_CSRRW, 5, 6, 0, 0x7c0, 0}, "csrrw t0,0x7c0,t1"},
        {{RISCV_OP_CSRRS, 5, 6, 0, 0xfff, 0}, "csrrs t0,0xfff,t1"},
        {{RISCV_OP_CSRRWI, 5, 0, 0, 0x305, 31}, "csrrwi t0,mtvec,31"},
        {{RISCV_OP_MULW, 5, 6, 7, 0, 0}, "mulw t0,t1,t2"},
        {{RISCV_OP_FENCE, 0, 0, 0, 0, 0}, "fence iorw,iorw"},
        {{RISCV_OP_ECALL, 0, 0, 0, 0, 0}, "ecall"},
        {{RISCV_OP_FENCE_I, 0, 0, 0, 0, 0}, "fence.i"},
    };
    for (i = 0; i < COUNT(cases); i++) {
      int n = riscv_format(&cases[i].x, buf, sizeof(buf));
      check_str(cases[i].text, buf, cases[i].text);
      check_int(cases[i].text, n, (long long)strlen(cases[i].text));
    }
    {
      RiscvInst x = {RISCV_OP_ADD, 5, 6, 7, 0, 0};
      size_t len = strlen("add t0,t1,t2");
      check_int("format exact fit", riscv_format(&x, buf, len + 1),
                (long long)len);
      check_int("format one byte short", riscv_format(&x, buf, len), -1);
      check_int("format zero size", riscv_format(&x, buf, 0), -1);
      check_int("format NULL buffer", riscv_format(&x, NULL, 64), -1);
      x.op = RISCV_OP_INVALID;
      check_int("format invalid op", riscv_format(&x, buf, sizeof(buf)), -1);
      x = make(RISCV_OP_ADDI, 1, 2, 0, 0, 5000);
      check_int("format bad imm", riscv_format(&x, buf, sizeof(buf)), -1);
      x = make(RISCV_OP_ADD, 1, 2, 40, 0, 0);
      check_int("format bad reg", riscv_format(&x, buf, sizeof(buf)), -1);
    }
  }

  for (i = 0; i < 32; i++) {
    char xname[8];
    check_str("reg name", riscv_reg_name(i), ABI_NAMES[i]);
    check_int(ABI_NAMES[i], riscv_reg_from_name(ABI_NAMES[i]), i);
    snprintf(xname, sizeof(xname), "x%d", i);
    check_int(xname, riscv_reg_from_name(xname), i);
  }
  check_int("fp", riscv_reg_from_name("fp"), 8);
  check_int("x32", riscv_reg_from_name("x32"), -1);
  check_int("x01", riscv_reg_from_name("x01"), -1);
  check_int("x", riscv_reg_from_name("x"), -1);
  check_int("x100", riscv_reg_from_name("x100"), -1);
  check_int("x-1", riscv_reg_from_name("x-1"), -1);
  check_int("a8", riscv_reg_from_name("a8"), -1);
  check_int("empty reg", riscv_reg_from_name(""), -1);
  check_int("NULL reg", riscv_reg_from_name(NULL), -1);
  check_str("reg name -1", riscv_reg_name(-1), NULL);
  check_str("reg name 32", riscv_reg_name(32), NULL);

  for (i = 0; i < COUNT(CSRS); i++) {
    check_str("csr name", riscv_csr_name(CSRS[i].number), CSRS[i].name);
    check_int(CSRS[i].name, riscv_csr_from_name(CSRS[i].name),
              CSRS[i].number);
  }
  check_str("csr 0x7c0 unnamed", riscv_csr_name(0x7c0), NULL);
  check_str("csr -1 unnamed", riscv_csr_name(-1), NULL);
  check_int("csr bogus", riscv_csr_from_name("bogus"), -1);
  check_int("csr NULL", riscv_csr_from_name(NULL), -1);

  for (i = RISCV_OP_INVALID + 1; i < RISCV_OP_COUNT; i++) {
    const RiscvOpInfo *info = riscv_op_info((RiscvOp)i);
    check_int(info->mnemonic, riscv_op_from_mnemonic(info->mnemonic), i);
  }
  check_int("mnemonic nop", riscv_op_from_mnemonic("nop"), RISCV_OP_INVALID);
  check_int("mnemonic ADD", riscv_op_from_mnemonic("ADD"), RISCV_OP_INVALID);
  check_int("mnemonic NULL", riscv_op_from_mnemonic(NULL), RISCV_OP_INVALID);
  check_int("op_info INVALID", riscv_op_info(RISCV_OP_INVALID) == NULL, 1);
  check_int("op_info COUNT", riscv_op_info(RISCV_OP_COUNT) == NULL, 1);

  {
    const unsigned M = RISCV_EXT_M | RISCV_EXT_ZMMUL;
    const unsigned A = RISCV_EXT_A | RISCV_EXT_ZAAMO | RISCV_EXT_ZALRSC;
    const unsigned B = RISCV_EXT_ZBA | RISCV_EXT_ZBB | RISCV_EXT_ZBS;
    const unsigned G = RISCV_EXT_I | M | A | RISCV_EXT_F | RISCV_EXT_D |
                       RISCV_EXT_ZICSR | RISCV_EXT_ZIFENCEI;
    const unsigned C64D = RISCV_EXT_C | RISCV_EXT_ZCD;
    check_isa("rv32i", 1, 32, RISCV_EXT_I);
    check_isa("rv64i", 1, 64, RISCV_EXT_I);
    check_isa("rv64gc", 1, 64, G | C64D);
    check_isa("RV64GC", 1, 64, G | C64D);
    check_isa("rv32gc", 1, 32, G | C64D | RISCV_EXT_ZCF);
    check_isa("rv32g", 1, 32, G);
    check_isa("rv32imc_zicsr_zifencei", 1, 32,
              RISCV_EXT_I | M | RISCV_EXT_C | RISCV_EXT_ZICSR |
                  RISCV_EXT_ZIFENCEI);
    check_isa("rv64imafdc", 1, 64,
              RISCV_EXT_I | M | A | RISCV_EXT_F | RISCV_EXT_D | C64D);
    check_isa("rv64imafd_zca", 1, 64,
              RISCV_EXT_I | M | A | RISCV_EXT_F | RISCV_EXT_D | RISCV_EXT_C);
    check_isa("rv64i2p1m2p0_zicsr2p0", 1, 64,
              RISCV_EXT_I | M | RISCV_EXT_ZICSR);
    check_isa("rv64i2m2", 1, 64, RISCV_EXT_I | M);
    check_isa("rv64i_m", 1, 64, RISCV_EXT_I | M);
    check_isa("rv64izicsr", 1, 64, RISCV_EXT_I | RISCV_EXT_ZICSR);
    check_isa("rv64gc_zba_zbb_zbs", 1, 64, G | C64D | B);
    check_isa("rv32imcb", 1, 32, RISCV_EXT_I | M | RISCV_EXT_C | B);
    check_isa("rv64i_zkn", 1, 64,
              RISCV_EXT_I | RISCV_EXT_ZBKB | RISCV_EXT_ZBKC | RISCV_EXT_ZBKX |
                  RISCV_EXT_ZKND | RISCV_EXT_ZKNE | RISCV_EXT_ZKNH);
    check_isa("rv32i_zk", 1, 32,
              RISCV_EXT_I | RISCV_EXT_ZBKB | RISCV_EXT_ZBKC | RISCV_EXT_ZBKX |
                  RISCV_EXT_ZKND | RISCV_EXT_ZKNE | RISCV_EXT_ZKNH);
    check_isa("rv32i_zks", 1, 32,
              RISCV_EXT_I | RISCV_EXT_ZBKB | RISCV_EXT_ZBKC | RISCV_EXT_ZBKX |
                  RISCV_EXT_ZKSED | RISCV_EXT_ZKSH);
    check_isa("rv64i_zbc_zkr_zkt", 1, 64, RISCV_EXT_I | RISCV_EXT_ZBC);
    check_isa("rv32i_zknh_zksh", 1, 32,
              RISCV_EXT_I | RISCV_EXT_ZKNH | RISCV_EXT_ZKSH);
    {
      static const char *const both[] = {"rv64gcv_zbkb_zknd",
                                         "rv32imac_zve32x_zbkb",
                                         "rv64gcv_zvl256b_zk", "rv64gc_zkn",
                                         "rv64gcv"};
      const RiscvExtSet crypto = RISCV_EXT_ZBKB | RISCV_EXT_ZBC |
                                 RISCV_EXT_ZBKC | RISCV_EXT_ZBKX |
                                 RISCV_EXT_ZKND | RISCV_EXT_ZKNE |
                                 RISCV_EXT_ZKNH | RISCV_EXT_ZKSED |
                                 RISCV_EXT_ZKSH;
      static const RiscvExtSet want_crypto[] = {
          RISCV_EXT_ZBKB | RISCV_EXT_ZKND, RISCV_EXT_ZBKB,
          RISCV_EXT_ZBKB | RISCV_EXT_ZBKC | RISCV_EXT_ZBKX | RISCV_EXT_ZKND |
              RISCV_EXT_ZKNE | RISCV_EXT_ZKNH,
          RISCV_EXT_ZBKB | RISCV_EXT_ZBKC | RISCV_EXT_ZBKX | RISCV_EXT_ZKND |
              RISCV_EXT_ZKNE | RISCV_EXT_ZKNH,
          0};
      static const int vector[] = {1, 1, 1, 0, 1};
      int k;
      for (k = 0; k < COUNT(both); k++) {
        RiscvIsa isa = {0, 0};
        char error[320];
        check_int(both[k], riscv_isa_parse_supported(both[k], &isa, error,
                                                     sizeof(error)), 1);
        check_int(both[k], (long long)(isa.extensions & crypto),
                  (long long)want_crypto[k]);
        check_int(both[k], (isa.extensions & RISCV_EXT_VECTOR) != 0,
                  vector[k]);
      }
    }
    check_isa("rv32i_zmmul_zaamo_zalrsc_zbkb_zca_zcb_zcmp_zcmt", 1, 32,
              RISCV_EXT_I | RISCV_EXT_ZMMUL | RISCV_EXT_ZAAMO |
                  RISCV_EXT_ZALRSC | RISCV_EXT_ZBKB | RISCV_EXT_C |
                  RISCV_EXT_ZCB | RISCV_EXT_ZCMP | RISCV_EXT_ZCMT);
    check_isa("rv32imc_zicond", 1, 32,
              RISCV_EXT_I | M | RISCV_EXT_C | RISCV_EXT_ZICOND);
    check_isa("rv64im_xtheadba_xfoo1p0", 1, 64, RISCV_EXT_I | M);
    check_isa("rv64gc_zicntr_svinval_sv39", 1, 64, G | C64D);
    check_isa("rv32e", 1, 32, RISCV_EXT_I | RISCV_EXT_E);
    check_isa("rv32emc_zba", 1, 32,
              RISCV_EXT_I | RISCV_EXT_E | M | RISCV_EXT_C | RISCV_EXT_ZBA);
    check_isa("rv64iq", 1, 64, RISCV_EXT_I);
    check_isa("rv64iv", 1, 64,
              RISCV_EXT_I | RISCV_EXT_F | RISCV_EXT_D | RISCV_EXT_V |
                  RISCV_EXT_ZVE32X | RISCV_EXT_ZVE32F | RISCV_EXT_ZVE64X |
                  RISCV_EXT_ZVE64F | RISCV_EXT_ZVE64D | RISCV_EXT_ZVL64B |
                  RISCV_EXT_ZVL128B);
    check_isa("rv32i_zve32x_zvl256b", 1, 32,
              RISCV_EXT_I | RISCV_EXT_ZVE32X | RISCV_EXT_ZVL64B |
                  RISCV_EXT_ZVL128B | RISCV_EXT_ZVL256B);
    check_int("vlen of rv64iv",
              riscv_isa_min_vlen(RISCV_EXT_V | RISCV_EXT_ZVE32X |
                                 RISCV_EXT_ZVL64B | RISCV_EXT_ZVL128B),
              128);
    check_isa("rv64i2p", 1, 64, RISCV_EXT_I);
    check_isa("rv32ie", 0, 0, 0);
    check_isa("rv32ei", 0, 0, 0);
    check_isa("rv32mi", 0, 0, 0);
    check_isa("rv128i", 0, 0, 0);
    check_isa("rv64", 0, 0, 0);
    check_isa("rv64m", 0, 0, 0);
    check_isa("rv64ii", 0, 0, 0);
    check_isa("rv64i_", 0, 0, 0);
    check_isa("rv64i__zicsr", 0, 0, 0);
    check_isa("rv64i_zfoo", 0, 0, 0);
    check_isa("rv64i_zicsrx", 0, 0, 0);
    check_isa("rv64i_zba1p0zbb", 0, 0, 0);
    check_isa("rv64i_x", 0, 0, 0);
    check_isa("x86_64", 0, 0, 0);
    check_isa("", 0, 0, 0);
    check_int("isa NULL", riscv_isa_parse(NULL, NULL), 0);
  }

  {
    RiscvIsa rv32i = {32, RISCV_EXT_I};
    RiscvIsa rv32im = {32, RISCV_EXT_I | RISCV_EXT_M};
    RiscvIsa rv64gc;
    riscv_isa_parse("rv64gc", &rv64gc);
    check_int("rv32i add", riscv_op_available(&rv32i, RISCV_OP_ADD), 1);
    check_int("rv32i mul", riscv_op_available(&rv32i, RISCV_OP_MUL), 0);
    check_int("rv32i ld", riscv_op_available(&rv32i, RISCV_OP_LD), 0);
    check_int("rv32i csrrw", riscv_op_available(&rv32i, RISCV_OP_CSRRW), 0);
    check_int("rv32i fence.i", riscv_op_available(&rv32i, RISCV_OP_FENCE_I),
              0);
    check_int("rv32i mret", riscv_op_available(&rv32i, RISCV_OP_MRET), 1);
    check_int("rv32i wfi", riscv_op_available(&rv32i, RISCV_OP_WFI), 1);
    check_int("rv32im mul", riscv_op_available(&rv32im, RISCV_OP_MUL), 1);
    check_int("rv32im mulw", riscv_op_available(&rv32im, RISCV_OP_MULW), 0);
    check_int("rv64gc ld", riscv_op_available(&rv64gc, RISCV_OP_LD), 1);
    check_int("rv64gc mulw", riscv_op_available(&rv64gc, RISCV_OP_MULW), 1);
    check_int("rv64gc csrrci", riscv_op_available(&rv64gc, RISCV_OP_CSRRCI),
              1);
    check_int("rv64gc fence.i",
              riscv_op_available(&rv64gc, RISCV_OP_FENCE_I), 1);
    check_int("invalid op", riscv_op_available(&rv64gc, RISCV_OP_INVALID), 0);
    check_int("NULL isa", riscv_op_available(NULL, RISCV_OP_ADD), 0);
  }
}

static RiscvArgSpec arg(int size, int alignment, int variadic) {
  RiscvArgSpec a;
  a.size = size;
  a.alignment = alignment;
  a.is_variadic = variadic;
  return a;
}

static void check_loc(const char *what, const RiscvArgLocation *l,
                      RiscvArgKind kind, int byref, int reg, int reg_high,
                      int offset, int size) {
  char buf[96];
  snprintf(buf, sizeof(buf), "%s kind", what);
  check_int(buf, l->kind, kind);
  snprintf(buf, sizeof(buf), "%s by_reference", what);
  check_int(buf, l->by_reference, byref);
  snprintf(buf, sizeof(buf), "%s reg", what);
  check_int(buf, l->reg, reg);
  snprintf(buf, sizeof(buf), "%s reg_high", what);
  check_int(buf, l->reg_high, reg_high);
  snprintf(buf, sizeof(buf), "%s stack_offset", what);
  check_int(buf, l->stack_offset, offset);
  snprintf(buf, sizeof(buf), "%s stack_size", what);
  check_int(buf, l->stack_size, size);
}

static void check_e_isa(const char *text, int ok) {
  RiscvIsa isa = {0, 0};
  char error[320];
  char what[96];
  char back[64];
  char want[64];
  int got = riscv_isa_parse_supported(text, &isa, error, sizeof(error));
  snprintf(what, sizeof(what), "supported \"%s\"", text);
  check_int(what, got, ok);
  if (ok && got) {
    riscv_isa_format(&isa, back, sizeof(back));
    snprintf(want, sizeof(want), "%s_zicsr_zifencei", text);
    check_str(what, back, want);
  }
}

static void test_abi_e(RiscvArgSpec *a, RiscvArgLocation *l) {
  const RiscvAbi *e = riscv_abi_isa(32, RISCV_EXT_I | RISCV_EXT_E);
  RiscvInst x = {RISCV_OP_ADD, 15, 14, 13, 0, 0};
  int sb;
  int i;
  check_int("ilp32e present", e != NULL && e->e_base, 1);
  check_int("ilp32 without e", riscv_abi_isa(32, RISCV_EXT_I)->e_base, 0);
  check_int("lp64e present", riscv_abi_isa(64, RISCV_EXT_E)->e_base, 1);
  check_int("lp64e stack alignment",
            riscv_abi_isa(64, RISCV_EXT_E)->stack_alignment, 8);
  check_int("lp64e word", riscv_abi_isa(64, RISCV_EXT_E)->word_bytes, 8);
  check_int("lp64e arg regs", riscv_abi_isa(64, RISCV_EXT_E)->arg_reg_count,
            6);
  check_int("lp64 without e", riscv_abi_isa(64, RISCV_EXT_I)->e_base, 0);
  if (!e) {
    return;
  }
  check_int("ilp32e arg regs", e->arg_reg_count, 6);
  check_int("ilp32e stack alignment", e->stack_alignment, 4);
  check_int("ilp32e callee saved", e->callee_saved_count, 1);
  for (i = 0; i < e->caller_saved_count; i++) {
    check_int("ilp32e caller saved below x16", e->caller_saved[i] < 16, 1);
  }
  check_int("registers with e", riscv_reg_count(RISCV_EXT_E), 16);
  check_int("registers without e", riscv_reg_count(RISCV_EXT_I), 32);
  check_e_isa("rv32emc", 1);
  check_e_isa("rv32ec", 1);
  check_e_isa("rv32e", 1);
  check_e_isa("rv64emc", 1);
  check_e_isa("rv64ec", 1);
  check_int("add x15 fits e", riscv_inst_register_beyond_e(&x), -1);
  x.rs2 = 16;
  check_int("add x16 beyond e", riscv_inst_register_beyond_e(&x), 16);
  x.op = RISCV_OP_LUI;
  check_int("lui ignores rs2", riscv_inst_register_beyond_e(&x), -1);

  for (i = 0; i < 7; i++) {
    a[i] = arg(4, 4, 0);
  }
  riscv_compute_arg_layout(e, a, 7, l, &sb);
  check_loc("ilp32e 6th int", &l[5], RISCV_ARG_IN_REGISTER, 0, RISCV_A5, -1,
            -1, 0);
  check_loc("ilp32e 7th int", &l[6], RISCV_ARG_ON_STACK, 0, -1, -1, 0, 4);
  check_int("ilp32e 7 ints stack bytes", sb, 4);

  for (i = 0; i < 5; i++) {
    a[i] = arg(4, 4, 0);
  }
  a[5] = arg(8, 8, 0);
  riscv_compute_arg_layout(e, a, 6, l, &sb);
  check_loc("ilp32e split ll", &l[5], RISCV_ARG_SPLIT_REGISTER_STACK, 0,
            RISCV_A5, -1, 0, 4);
  check_int("ilp32e split stack bytes", sb, 4);

  a[0] = arg(4, 4, 0);
  a[1] = arg(8, 8, 1);
  riscv_compute_arg_layout(e, a, 2, l, &sb);
  check_loc("ilp32e va ll", &l[1], RISCV_ARG_IN_REGISTER_PAIR, 0, RISCV_A1,
            RISCV_A2, -1, 0);

  for (i = 0; i < 7; i++) {
    a[i] = arg(4, 4, 0);
  }
  a[7] = arg(8, 8, 0);
  riscv_compute_arg_layout(e, a, 8, l, &sb);
  check_loc("ilp32e stacked ll", &l[7], RISCV_ARG_ON_STACK, 0, -1, -1, 4, 8);
  check_int("ilp32e stacked bytes", sb, 12);
}

static void test_abi(void) {
  const RiscvAbi *ilp32 = riscv_abi(32);
  const RiscvAbi *lp64 = riscv_abi(64);
  RiscvArgSpec a[16];
  RiscvArgLocation l[16];
  int sb;
  int i;
  printf("psABI integer calling convention:\n");

  check_int("riscv_abi(32) present", ilp32 != NULL, 1);
  check_int("riscv_abi(64) present", lp64 != NULL, 1);
  check_int("riscv_abi(16) absent", riscv_abi(16) == NULL, 1);
  check_int("riscv_abi(128) absent", riscv_abi(128) == NULL, 1);
  if (!ilp32 || !lp64) {
    return;
  }
  check_int("ilp32 xlen", ilp32->xlen, 32);
  check_int("ilp32 word", ilp32->word_bytes, 4);
  check_int("lp64 xlen", lp64->xlen, 64);
  check_int("lp64 word", lp64->word_bytes, 8);
  check_int("stack alignment", lp64->stack_alignment, 16);
  check_int("arg reg count", lp64->arg_reg_count, 8);
  for (i = 0; i < 8; i++) {
    check_int("arg reg", lp64->arg_regs[i], RISCV_A0 + i);
  }
  check_int("callee saved count", lp64->callee_saved_count, 11);
  check_int("callee saved[0] s1", lp64->callee_saved[0], RISCV_S1);
  check_int("callee saved[1] s2", lp64->callee_saved[1], RISCV_S2);
  check_int("callee saved[10] s11", lp64->callee_saved[10], RISCV_S11);
  check_int("caller saved count", lp64->caller_saved_count, 13);
  check_int("caller saved[0] t0", lp64->caller_saved[0], RISCV_T0);
  check_int("caller saved[3] t3", lp64->caller_saved[3], RISCV_T3);
  check_int("caller saved[4] t4", lp64->caller_saved[4], RISCV_T4);
  check_int("caller saved[5] a0", lp64->caller_saved[5], RISCV_A0);
  check_int("caller saved[12] a7", lp64->caller_saved[12], RISCV_A7);
  check_int("return reg", lp64->return_reg, RISCV_A0);
  check_int("return reg high", lp64->return_reg_high, RISCV_A1);
  check_int("link", lp64->link, RISCV_RA);
  check_int("stack pointer", lp64->stack_pointer, RISCV_SP);
  check_int("frame pointer", lp64->frame_pointer, RISCV_S0);
  check_int("scratch0", lp64->scratch0, RISCV_T6);
  check_int("scratch1", lp64->scratch1, RISCV_T5);

  for (i = -1; i <= 32; i++) {
    int callee = i == RISCV_SP || i == RISCV_S0 || i == RISCV_S1 ||
                 (i >= RISCV_S2 && i <= RISCV_S11);
    int alloc = i >= 0 && i < 32 && i != RISCV_ZERO && i != RISCV_RA &&
                i != RISCV_SP && i != RISCV_GP && i != RISCV_TP &&
                i != RISCV_S0 && i != RISCV_T5 && i != RISCV_T6;
    char what[48];
    snprintf(what, sizeof(what), "callee saved x%d", i);
    check_int(what, riscv_reg_is_callee_saved(i), callee);
    snprintf(what, sizeof(what), "allocatable x%d", i);
    check_int(what, riscv_reg_is_allocatable(i), alloc);
  }

  check_int("ilp32 ret 8 in regs", riscv_return_in_memory(ilp32, 8), 0);
  check_int("ilp32 ret 9 in memory", riscv_return_in_memory(ilp32, 9), 1);
  check_int("lp64 ret 16 in regs", riscv_return_in_memory(lp64, 16), 0);
  check_int("lp64 ret 17 in memory", riscv_return_in_memory(lp64, 17), 1);
  check_int("lp64 ret 1 in regs", riscv_return_in_memory(lp64, 1), 0);

  a[0] = arg(4, 4, 0);
  a[1] = arg(8, 8, 0);
  sb = -1;
  check_int("ilp32 int,ll ok", riscv_compute_arg_layout(ilp32, a, 2, l, &sb),
            1);
  check_loc("ilp32 int", &l[0], RISCV_ARG_IN_REGISTER, 0, RISCV_A0, -1, -1, 0);
  check_loc("ilp32 ll", &l[1], RISCV_ARG_IN_REGISTER_PAIR, 0, RISCV_A1,
            RISCV_A2, -1, 0);
  check_int("ilp32 int,ll stack", sb, 0);

  a[0] = arg(4, 4, 0);
  a[1] = arg(8, 8, 1);
  riscv_compute_arg_layout(ilp32, a, 2, l, &sb);
  check_loc("ilp32 va int", &l[0], RISCV_ARG_IN_REGISTER, 0, RISCV_A0, -1, -1,
            0);
  check_loc("ilp32 va ll", &l[1], RISCV_ARG_IN_REGISTER_PAIR, 0, RISCV_A2,
            RISCV_A3, -1, 0);
  check_int("ilp32 va stack", sb, 0);

  for (i = 0; i < 7; i++) {
    a[i] = arg(4, 4, 0);
  }
  a[7] = arg(8, 8, 0);
  riscv_compute_arg_layout(ilp32, a, 8, l, &sb);
  check_loc("ilp32 7th int", &l[6], RISCV_ARG_IN_REGISTER, 0, RISCV_A6, -1,
            -1, 0);
  check_loc("ilp32 split ll", &l[7], RISCV_ARG_SPLIT_REGISTER_STACK, 0,
            RISCV_A7, -1, 0, 4);
  check_int("ilp32 split stack bytes", sb, 16);

  for (i = 0; i < 9; i++) {
    a[i] = arg(4, 4, 0);
  }
  a[9] = arg(8, 8, 0);
  riscv_compute_arg_layout(ilp32, a, 10, l, &sb);
  check_loc("ilp32 8th int", &l[7], RISCV_ARG_IN_REGISTER, 0, RISCV_A7, -1,
            -1, 0);
  check_loc("ilp32 9th int", &l[8], RISCV_ARG_ON_STACK, 0, -1, -1, 0, 4);
  check_loc("ilp32 stacked ll", &l[9], RISCV_ARG_ON_STACK, 0, -1, -1, 8, 8);
  check_int("ilp32 stacked bytes", sb, 16);

  for (i = 0; i < 7; i++) {
    a[i] = arg(4, 4, 0);
  }
  a[7] = arg(8, 8, 1);
  a[8] = arg(4, 4, 1);
  riscv_compute_arg_layout(ilp32, a, 9, l, &sb);
  check_loc("ilp32 va ll no pair", &l[7], RISCV_ARG_ON_STACK, 0, -1, -1, 0,
            8);
  check_loc("ilp32 va int after", &l[8], RISCV_ARG_ON_STACK, 0, -1, -1, 8, 4);
  check_int("ilp32 va no pair bytes", sb, 16);

  a[0] = arg(4, 4, 0);
  a[1] = arg(8, 8, 1);
  a[2] = arg(4, 4, 1);
  riscv_compute_arg_layout(ilp32, a, 3, l, &sb);
  check_loc("ilp32 va int after pair", &l[2], RISCV_ARG_IN_REGISTER, 0,
            RISCV_A4, -1, -1, 0);

  test_abi_e(a, l);

  a[0] = arg(12, 4, 0);
  riscv_compute_arg_layout(ilp32, a, 1, l, &sb);
  check_loc("ilp32 12-byte struct", &l[0], RISCV_ARG_IN_REGISTER, 1, RISCV_A0,
            -1, -1, 0);

  a[0] = arg(16, 8, 0);
  riscv_compute_arg_layout(lp64, a, 1, l, &sb);
  check_loc("lp64 16-byte struct", &l[0], RISCV_ARG_IN_REGISTER_PAIR, 0,
            RISCV_A0, RISCV_A1, -1, 0);

  a[0] = arg(24, 8, 0);
  riscv_compute_arg_layout(lp64, a, 1, l, &sb);
  check_loc("lp64 24-byte struct", &l[0], RISCV_ARG_IN_REGISTER, 1, RISCV_A0,
            -1, -1, 0);

  for (i = 0; i < 9; i++) {
    a[i] = arg(4, 4, 0);
  }
  riscv_compute_arg_layout(lp64, a, 9, l, &sb);
  check_loc("lp64 8th int", &l[7], RISCV_ARG_IN_REGISTER, 0, RISCV_A7, -1, -1,
            0);
  check_loc("lp64 9th int", &l[8], RISCV_ARG_ON_STACK, 0, -1, -1, 0, 8);
  check_int("lp64 nine ints bytes", sb, 16);

  for (i = 0; i < 8; i++) {
    a[i] = arg(8, 8, 0);
  }
  a[8] = arg(40, 8, 0);
  a[9] = arg(16, 16, 0);
  riscv_compute_arg_layout(lp64, a, 10, l, &sb);
  check_loc("lp64 stacked byref", &l[8], RISCV_ARG_ON_STACK, 1, -1, -1, 0, 8);
  check_loc("lp64 stacked 16-aligned", &l[9], RISCV_ARG_ON_STACK, 0, -1, -1,
            16, 16);
  check_int("lp64 stacked bytes", sb, 32);

  a[0] = arg(4, 4, 0);
  check_int("NULL abi", riscv_compute_arg_layout(NULL, a, 1, l, &sb), 0);
  check_int("negative count", riscv_compute_arg_layout(lp64, a, -1, l, &sb),
            0);
  a[0] = arg(0, 4, 0);
  check_int("size 0", riscv_compute_arg_layout(lp64, a, 1, l, &sb), 0);
  a[0] = arg(4, 0, 0);
  check_int("alignment 0", riscv_compute_arg_layout(lp64, a, 1, l, &sb), 0);
  sb = -1;
  check_int("empty list", riscv_compute_arg_layout(lp64, a, 0, l, &sb), 1);
  check_int("empty list bytes", sb, 0);
}

static int corpus_imms(RiscvOp op, int xlen, long long out[4]) {
  const RiscvOpInfo *info = riscv_op_info(op);
  static const long long i12[4] = {-2048, 2047, -1366, 1365};
  static const long long b13[4] = {-4096, 4094, -2732, 1366};
  static const long long u20[4] = {-524288, 524287, -349526, 349525};
  static const long long j21[4] = {-1048576, 1048574, -349528, 349524};
  static const long long sh5[4] = {0, 31, 10, 21};
  static const long long sh6[4] = {0, 63, 21, 42};
  static const long long ui5[4] = {1, 31, 10, 21};
  static const long long aqrl[4] = {0, 1, 2, 3};
  static const long long rs3[4] = {3, 31, 10, 21};
  const long long *src = NULL;
  switch (info->format) {
  case RISCV_FMT_I:
  case RISCV_FMT_LOAD:
  case RISCV_FMT_S:
  case RISCV_FMT_FLOAD:
  case RISCV_FMT_FSTORE:
    src = i12;
    break;
  case RISCV_FMT_FR4:
    src = rs3;
    break;
  case RISCV_FMT_B:
    src = b13;
    break;
  case RISCV_FMT_U:
    src = u20;
    break;
  case RISCV_FMT_J:
    src = j21;
    break;
  case RISCV_FMT_SHIFT:
    src = ((info->rv64_only && op != RISCV_OP_SLLI_UW) || xlen == 32) ? sh5
                                                                       : sh6;
    break;
  case RISCV_FMT_CSR_IMM:
    src = ui5;
    break;
  case RISCV_FMT_AMO:
  case RISCV_FMT_LR:
    src = aqrl;
    break;
  default:
    return 0;
  }
  memcpy(out, src, 4 * sizeof(long long));
  return 1;
}

static int emit_corpus_xlen(const char *dir, int xlen) {
  static const int corpus_csrs[] = {
      0x300, 0x301, 0x304, 0x305, 0x306, 0x340, 0x341, 0x342, 0x343, 0x344,
      0xb00, 0xb02, 0xc00, 0xc01, 0xc02, 0xf11, 0xf12, 0xf13, 0xf14};
  char path[1024];
  FILE *bin;
  FILE *txt;
  int op;
  int g = 0;
  int count = 0;
  snprintf(path, sizeof(path), "%s/corpus%d.bin", dir, xlen);
  bin = fopen(path, "wb");
  snprintf(path, sizeof(path), "%s/corpus%d.txt", dir, xlen);
  txt = fopen(path, "w");
  if (!bin || !txt) {
    fprintf(stderr, "cannot open corpus files in %s\n", dir);
    if (bin) {
      fclose(bin);
    }
    if (txt) {
      fclose(txt);
    }
    return 0;
  }
  for (op = RISCV_OP_INVALID + 1; op < RISCV_OP_COUNT; op++) {
    const RiscvOpInfo *info = riscv_op_info((RiscvOp)op);
    FieldUse u = uses(info->format);
    long long imms[4] = {0, 0, 0, 0};
    int per_op = info->format == RISCV_FMT_FIXED ? 1 : 8;
    int k;
    if (!op_valid_at((RiscvOp)op, xlen)) {
      continue;
    }
    corpus_imms((RiscvOp)op, xlen, imms);
    for (k = 0; k < per_op; k++, g++) {
      RiscvInst x = make((RiscvOp)op, u.rd ? 1 + g % 31 : 0,
                         u.rs1 ? 1 + (g + 11) % 31 : 0,
                         u.rs2 ? 1 + (g + 22) % 31 : 0,
                         u.csr ? corpus_csrs[g % COUNT(corpus_csrs)] : 0,
                         u.imm ? imms[k % 4] : 0);
      RiscvInst back;
      uint32_t w;
      unsigned char bytes[4];
      char text[64];
      if (info->format == RISCV_FMT_FR || info->format == RISCV_FMT_FR4 ||
          info->format == RISCV_FMT_FUNARY) {
        static const int rms[6] = {0, 1, 2, 3, 4, 7};
        x.csr = rms[g % 6];
      }
      if (!riscv_encode(xlen, &x, &w) || !riscv_decode(xlen, w, &back) ||
          !inst_equal(&x, &back) ||
          riscv_format(&x, text, sizeof(text)) < 0) {
        fprintf(stderr, "corpus: %s failed at xlen %d\n", info->mnemonic,
                xlen);
        fclose(bin);
        fclose(txt);
        return 0;
      }
      bytes[0] = (unsigned char)(w & 0xFF);
      bytes[1] = (unsigned char)((w >> 8) & 0xFF);
      bytes[2] = (unsigned char)((w >> 16) & 0xFF);
      bytes[3] = (unsigned char)((w >> 24) & 0xFF);
      fwrite(bytes, 1, 4, bin);
      fprintf(txt, "%s\n", text);
      count++;
    }
  }
  fclose(bin);
  fclose(txt);
  printf("corpus%d: %d instructions\n", xlen, count);
  return 1;
}

static RiscvIsa isa_of(int xlen, RiscvExtSet ext) {
  RiscvIsa isa;
  isa.xlen = xlen;
  isa.extensions = ext;
  return isa;
}

#define RVC_BASE (RISCV_EXT_I | RISCV_EXT_M | RISCV_EXT_C)

typedef struct {
  int xlen;
  unsigned half;
  RiscvInst x;
} Known16;

static const Known16 KNOWN16[] = {
    {64, 0x4501, {RISCV_OP_ADDI, 10, 0, 0, 0, 0}},
    {64, 0x1141, {RISCV_OP_ADDI, 2, 2, 0, 0, -16}},
    {64, 0x8082, {RISCV_OP_JALR, 0, 1, 0, 0, 0}},
    {64, 0x0001, {RISCV_OP_ADDI, 0, 0, 0, 0, 0}},
    {64, 0x852e, {RISCV_OP_ADD, 10, 0, 11, 0, 0}},
    {64, 0x952e, {RISCV_OP_ADD, 10, 10, 11, 0, 0}},
    {64, 0x0040, {RISCV_OP_ADDI, 8, 2, 0, 0, 4}},
    {32, 0x4188, {RISCV_OP_LW, 10, 11, 0, 0, 0}},
    {32, 0xc188, {RISCV_OP_SW, 0, 11, 10, 0, 0}},
    {64, 0x6188, {RISCV_OP_LD, 10, 11, 0, 0, 0}},
    {64, 0xe188, {RISCV_OP_SD, 0, 11, 10, 0, 0}},
    {32, 0x2005, {RISCV_OP_JAL, 1, 0, 0, 0, 32}},
    {32, 0x3005, {RISCV_OP_JAL, 1, 0, 0, 0, -2016}},
    {64, 0x7179, {RISCV_OP_ADDI, 2, 2, 0, 0, -48}},
    {64, 0x6505, {RISCV_OP_LUI, 10, 0, 0, 0, 1}},
    {64, 0x8105, {RISCV_OP_SRLI, 10, 10, 0, 0, 1}},
    {64, 0x8505, {RISCV_OP_SRAI, 10, 10, 0, 0, 1}},
    {64, 0x8905, {RISCV_OP_ANDI, 10, 10, 0, 0, 1}},
    {32, 0x8d0d, {RISCV_OP_SUB, 10, 10, 11, 0, 0}},
    {32, 0x8d2d, {RISCV_OP_XOR, 10, 10, 11, 0, 0}},
    {32, 0x8d4d, {RISCV_OP_OR, 10, 10, 11, 0, 0}},
    {32, 0x8d6d, {RISCV_OP_AND, 10, 10, 11, 0, 0}},
    {64, 0x9d0d, {RISCV_OP_SUBW, 10, 10, 11, 0, 0}},
    {64, 0x9d2d, {RISCV_OP_ADDW, 10, 10, 11, 0, 0}},
    {32, 0xa001, {RISCV_OP_JAL, 0, 0, 0, 0, 0}},
    {32, 0xc101, {RISCV_OP_BEQ, 0, 10, 0, 0, 0}},
    {32, 0xe101, {RISCV_OP_BNE, 0, 10, 0, 0, 0}},
    {64, 0x050a, {RISCV_OP_SLLI, 10, 10, 0, 0, 2}},
    {32, 0x4502, {RISCV_OP_LW, 10, 2, 0, 0, 0}},
    {64, 0x6502, {RISCV_OP_LD, 10, 2, 0, 0, 0}},
    {32, 0x9002, {RISCV_OP_EBREAK, 0, 0, 0, 0, 0}},
    {32, 0x9502, {RISCV_OP_JALR, 1, 10, 0, 0, 0}},
    {32, 0xc02a, {RISCV_OP_SW, 0, 2, 10, 0, 0}},
    {64, 0xe02a, {RISCV_OP_SD, 0, 2, 10, 0, 0}},
    {64, 0x4515, {RISCV_OP_ADDI, 10, 0, 0, 0, 5}},
    {64, 0x8282, {RISCV_OP_JALR, 0, 5, 0, 0, 0}},
    {64, 0x2501, {RISCV_OP_ADDIW, 10, 10, 0, 0, 0}},
    {64, 0x7d75, {RISCV_OP_LUI, 26, 0, 0, 0, -3}},
    {64, 0x1ffc, {RISCV_OP_ADDI, 15, 2, 0, 0, 1020}},
    {64, 0x75fd, {RISCV_OP_LUI, 11, 0, 0, 0, -1}},
    {64, 0x1101, {RISCV_OP_ADDI, 2, 2, 0, 0, -32}},
    {64, 0x4581, {RISCV_OP_ADDI, 11, 0, 0, 0, 0}},
};

static void test_known16(void) {
  int i;
  printf("compressed parcels decoded by QEMU:\n");
  for (i = 0; i < COUNT(KNOWN16); i++) {
    const Known16 *k = &KNOWN16[i];
    RiscvIsa isa = isa_of(k->xlen, RVC_BASE);
    RiscvInst got;
    uint16_t half = 0;
    char what[64];
    snprintf(what, sizeof(what), "parcel 0x%04x rv%d", k->half, k->xlen);
    if (!riscv_decode16(&isa, (uint16_t)k->half, &got)) {
      check_int(what, 0, 1);
      continue;
    }
    check_inst(what, &got, &k->x);
    check_int(
        what,
        riscv_compress_named(
            &isa, riscv_compressed_name(&isa, (uint16_t)k->half), &k->x, &half),
        1);
    check_word(what, half, k->half);
    check_int(what, riscv_compress(&isa, &k->x, &half) &&
                        riscv_decode16(&isa, half, &got) &&
                        inst_equal(&got, &k->x),
              1);
  }
}

typedef struct {
  const char *name;
  int xlen;
  RiscvInst x;
  int ok;
} Edge16;

static const Edge16 EDGES[] = {
    {"c.addi4spn", 64, {RISCV_OP_ADDI, 8, 2, 0, 0, 4}, 1},
    {"c.addi4spn", 64, {RISCV_OP_ADDI, 15, 2, 0, 0, 1020}, 1},
    {"c.addi4spn", 64, {RISCV_OP_ADDI, 8, 2, 0, 0, 1024}, 0},
    {"c.addi4spn", 64, {RISCV_OP_ADDI, 8, 2, 0, 0, 0}, 0},
    {"c.addi4spn", 64, {RISCV_OP_ADDI, 8, 2, 0, 0, 6}, 0},
    {"c.addi4spn", 64, {RISCV_OP_ADDI, 8, 2, 0, 0, -4}, 0},
    {"c.addi4spn", 64, {RISCV_OP_ADDI, 16, 2, 0, 0, 4}, 0},
    {"c.addi4spn", 64, {RISCV_OP_ADDI, 8, 3, 0, 0, 4}, 0},
    {"c.addi", 32, {RISCV_OP_ADDI, 10, 10, 0, 0, -32}, 1},
    {"c.addi", 32, {RISCV_OP_ADDI, 10, 10, 0, 0, 31}, 1},
    {"c.addi", 32, {RISCV_OP_ADDI, 10, 10, 0, 0, 32}, 0},
    {"c.addi", 32, {RISCV_OP_ADDI, 10, 10, 0, 0, -33}, 0},
    {"c.addi", 32, {RISCV_OP_ADDI, 10, 10, 0, 0, 0}, 0},
    {"c.addi", 32, {RISCV_OP_ADDI, 0, 0, 0, 0, 1}, 0},
    {"c.addi", 32, {RISCV_OP_ADDI, 10, 11, 0, 0, 1}, 0},
    {"c.nop", 32, {RISCV_OP_ADDI, 0, 0, 0, 0, 0}, 1},
    {"c.nop", 32, {RISCV_OP_ADDI, 0, 0, 0, 0, 1}, 0},
    {"c.li", 64, {RISCV_OP_ADDI, 31, 0, 0, 0, -32}, 1},
    {"c.li", 64, {RISCV_OP_ADDI, 1, 0, 0, 0, 31}, 1},
    {"c.li", 64, {RISCV_OP_ADDI, 1, 0, 0, 0, 32}, 0},
    {"c.li", 64, {RISCV_OP_ADDI, 0, 0, 0, 0, 1}, 0},
    {"c.addi16sp", 64, {RISCV_OP_ADDI, 2, 2, 0, 0, -512}, 1},
    {"c.addi16sp", 64, {RISCV_OP_ADDI, 2, 2, 0, 0, 496}, 1},
    {"c.addi16sp", 64, {RISCV_OP_ADDI, 2, 2, 0, 0, 512}, 0},
    {"c.addi16sp", 64, {RISCV_OP_ADDI, 2, 2, 0, 0, -528}, 0},
    {"c.addi16sp", 64, {RISCV_OP_ADDI, 2, 2, 0, 0, 0}, 0},
    {"c.addi16sp", 64, {RISCV_OP_ADDI, 2, 2, 0, 0, 8}, 0},
    {"c.lui", 32, {RISCV_OP_LUI, 10, 0, 0, 0, 31}, 1},
    {"c.lui", 32, {RISCV_OP_LUI, 10, 0, 0, 0, -32}, 1},
    {"c.lui", 32, {RISCV_OP_LUI, 10, 0, 0, 0, 0xFFFE0}, 1},
    {"c.lui", 32, {RISCV_OP_LUI, 10, 0, 0, 0, 32}, 0},
    {"c.lui", 32, {RISCV_OP_LUI, 10, 0, 0, 0, 0xFFFDF}, 0},
    {"c.lui", 32, {RISCV_OP_LUI, 10, 0, 0, 0, 0}, 0},
    {"c.lui", 32, {RISCV_OP_LUI, 2, 0, 0, 0, 1}, 0},
    {"c.lui", 32, {RISCV_OP_LUI, 0, 0, 0, 0, 1}, 0},
    {"c.lw", 32, {RISCV_OP_LW, 8, 15, 0, 0, 124}, 1},
    {"c.lw", 32, {RISCV_OP_LW, 8, 15, 0, 0, 128}, 0},
    {"c.lw", 32, {RISCV_OP_LW, 8, 15, 0, 0, 2}, 0},
    {"c.lw", 32, {RISCV_OP_LW, 8, 15, 0, 0, -4}, 0},
    {"c.lw", 32, {RISCV_OP_LW, 16, 15, 0, 0, 0}, 0},
    {"c.ld", 64, {RISCV_OP_LD, 9, 14, 0, 0, 248}, 1},
    {"c.ld", 64, {RISCV_OP_LD, 9, 14, 0, 0, 256}, 0},
    {"c.ld", 64, {RISCV_OP_LD, 9, 14, 0, 0, 4}, 0},
    {"c.ld", 32, {RISCV_OP_LD, 9, 14, 0, 0, 8}, 0},
    {"c.sw", 32, {RISCV_OP_SW, 0, 8, 15, 0, 124}, 1},
    {"c.sw", 32, {RISCV_OP_SW, 0, 8, 15, 0, 128}, 0},
    {"c.sd", 64, {RISCV_OP_SD, 0, 8, 15, 0, 248}, 1},
    {"c.sd", 64, {RISCV_OP_SD, 0, 8, 15, 0, 256}, 0},
    {"c.lwsp", 32, {RISCV_OP_LW, 31, 2, 0, 0, 252}, 1},
    {"c.lwsp", 32, {RISCV_OP_LW, 31, 2, 0, 0, 256}, 0},
    {"c.lwsp", 32, {RISCV_OP_LW, 0, 2, 0, 0, 4}, 0},
    {"c.lwsp", 32, {RISCV_OP_LW, 5, 2, 0, 0, 6}, 0},
    {"c.ldsp", 64, {RISCV_OP_LD, 1, 2, 0, 0, 504}, 1},
    {"c.ldsp", 64, {RISCV_OP_LD, 1, 2, 0, 0, 512}, 0},
    {"c.ldsp", 64, {RISCV_OP_LD, 0, 2, 0, 0, 8}, 0},
    {"c.swsp", 32, {RISCV_OP_SW, 0, 2, 0, 0, 252}, 1},
    {"c.swsp", 32, {RISCV_OP_SW, 0, 2, 31, 0, 256}, 0},
    {"c.sdsp", 64, {RISCV_OP_SD, 0, 2, 1, 0, 504}, 1},
    {"c.sdsp", 64, {RISCV_OP_SD, 0, 2, 1, 0, 512}, 0},
    {"c.srli", 32, {RISCV_OP_SRLI, 8, 8, 0, 0, 31}, 1},
    {"c.srli", 32, {RISCV_OP_SRLI, 8, 8, 0, 0, 0}, 0},
    {"c.srli", 64, {RISCV_OP_SRLI, 8, 8, 0, 0, 63}, 1},
    {"c.srli", 64, {RISCV_OP_SRLI, 8, 8, 0, 0, 32}, 1},
    {"c.srai", 64, {RISCV_OP_SRAI, 15, 15, 0, 0, 63}, 1},
    {"c.srai", 64, {RISCV_OP_SRAI, 15, 15, 0, 0, 0}, 0},
    {"c.srai", 64, {RISCV_OP_SRAI, 16, 16, 0, 0, 1}, 0},
    {"c.slli", 64, {RISCV_OP_SLLI, 31, 31, 0, 0, 63}, 1},
    {"c.slli", 32, {RISCV_OP_SLLI, 31, 31, 0, 0, 31}, 1},
    {"c.slli", 64, {RISCV_OP_SLLI, 31, 31, 0, 0, 0}, 0},
    {"c.slli", 64, {RISCV_OP_SLLI, 0, 0, 0, 0, 31}, 0},
    {"c.andi", 32, {RISCV_OP_ANDI, 9, 9, 0, 0, -32}, 1},
    {"c.andi", 32, {RISCV_OP_ANDI, 9, 9, 0, 0, 31}, 1},
    {"c.andi", 32, {RISCV_OP_ANDI, 9, 9, 0, 0, 0}, 1},
    {"c.andi", 32, {RISCV_OP_ANDI, 9, 9, 0, 0, 32}, 0},
    {"c.andi", 32, {RISCV_OP_ANDI, 9, 10, 0, 0, 1}, 0},
    {"c.sub", 32, {RISCV_OP_SUB, 8, 8, 15, 0, 0}, 1},
    {"c.sub", 32, {RISCV_OP_SUB, 8, 15, 8, 0, 0}, 0},
    {"c.subw", 32, {RISCV_OP_SUBW, 8, 8, 15, 0, 0}, 0},
    {"c.addw", 64, {RISCV_OP_ADDW, 8, 8, 15, 0, 0}, 1},
    {"c.addiw", 64, {RISCV_OP_ADDIW, 1, 1, 0, 0, -32}, 1},
    {"c.addiw", 64, {RISCV_OP_ADDIW, 1, 1, 0, 0, 0}, 1},
    {"c.addiw", 64, {RISCV_OP_ADDIW, 0, 0, 0, 0, 1}, 0},
    {"c.j", 32, {RISCV_OP_JAL, 0, 0, 0, 0, -2048}, 1},
    {"c.j", 32, {RISCV_OP_JAL, 0, 0, 0, 0, 2046}, 1},
    {"c.j", 32, {RISCV_OP_JAL, 0, 0, 0, 0, 2048}, 0},
    {"c.j", 32, {RISCV_OP_JAL, 0, 0, 0, 0, -2050}, 0},
    {"c.jal", 32, {RISCV_OP_JAL, 1, 0, 0, 0, -2048}, 1},
    {"c.jal", 32, {RISCV_OP_JAL, 1, 0, 0, 0, 2046}, 1},
    {"c.jal", 64, {RISCV_OP_JAL, 1, 0, 0, 0, 2}, 0},
    {"c.beqz", 32, {RISCV_OP_BEQ, 0, 8, 0, 0, -256}, 1},
    {"c.beqz", 32, {RISCV_OP_BEQ, 0, 8, 0, 0, 254}, 1},
    {"c.beqz", 32, {RISCV_OP_BEQ, 0, 8, 0, 0, 256}, 0},
    {"c.beqz", 32, {RISCV_OP_BEQ, 0, 8, 0, 0, -258}, 0},
    {"c.beqz", 32, {RISCV_OP_BEQ, 0, 8, 9, 0, 2}, 0},
    {"c.beqz", 32, {RISCV_OP_BEQ, 0, 5, 0, 0, 2}, 0},
    {"c.bnez", 64, {RISCV_OP_BNE, 0, 15, 0, 0, -256}, 1},
    {"c.bnez", 64, {RISCV_OP_BNE, 0, 15, 0, 0, 254}, 1},
    {"c.jr", 64, {RISCV_OP_JALR, 0, 31, 0, 0, 0}, 1},
    {"c.jr", 64, {RISCV_OP_JALR, 0, 0, 0, 0, 0}, 0},
    {"c.jr", 64, {RISCV_OP_JALR, 0, 31, 0, 0, 4}, 0},
    {"c.jalr", 64, {RISCV_OP_JALR, 1, 31, 0, 0, 0}, 1},
    {"c.jalr", 64, {RISCV_OP_JALR, 5, 31, 0, 0, 0}, 0},
    {"c.mv", 32, {RISCV_OP_ADD, 31, 0, 1, 0, 0}, 1},
    {"c.mv", 32, {RISCV_OP_ADD, 0, 0, 1, 0, 0}, 0},
    {"c.add", 32, {RISCV_OP_ADD, 31, 31, 1, 0, 0}, 1},
    {"c.add", 32, {RISCV_OP_ADD, 0, 0, 1, 0, 0}, 0},
    {"c.ebreak", 32, {RISCV_OP_EBREAK, 0, 0, 0, 0, 0}, 1},
};

static const Edge16 NEVER16[] = {
    {NULL, 64, {RISCV_OP_SLLI, 0, 0, 0, 0, 31}, 0},
    {NULL, 64, {RISCV_OP_SRAI, 0, 0, 0, 0, 7}, 0},
    {NULL, 64, {RISCV_OP_ADDI, 0, 0, 0, 0, 5}, 0},
    {NULL, 64, {RISCV_OP_ADD, 0, 0, 10, 0, 0}, 0},
    {NULL, 64, {RISCV_OP_ADD, 0, 10, 11, 0, 0}, 0},
    {NULL, 64, {RISCV_OP_LUI, 0, 0, 0, 0, 1}, 0},
    {NULL, 64, {RISCV_OP_LUI, 10, 0, 0, 0, 0}, 0},
    {NULL, 64, {RISCV_OP_ADDI, 2, 2, 0, 0, 0}, 1},
    {NULL, 32, {RISCV_OP_SLLI, 10, 10, 0, 0, 32}, 0},
    {NULL, 32, {RISCV_OP_ADDW, 8, 8, 9, 0, 0}, 0},
    {NULL, 32, {RISCV_OP_LD, 8, 9, 0, 0, 0}, 0},
    {NULL, 64, {RISCV_OP_JAL, 1, 0, 0, 0, 4}, 0},
    {NULL, 64, {RISCV_OP_JALR, 0, 1, 0, 0, 4}, 0},
    {NULL, 64, {RISCV_OP_BNE, 0, 8, 9, 0, 4}, 0},
    {NULL, 64, {RISCV_OP_SUB, 8, 9, 8, 0, 0}, 0},
    {NULL, 64, {RISCV_OP_ADDI, 10, 11, 0, 0, 1}, 0},
};

static void test_edges16(void) {
  int i;
  printf("compressed forms at their edges, reserved and HINT cases:\n");
  for (i = 0; i < COUNT(EDGES); i++) {
    const Edge16 *c = &EDGES[i];
    RiscvIsa isa = isa_of(c->xlen, RVC_BASE);
    uint16_t half = 0;
    RiscvInst back;
    char what[96];
    int ok = riscv_compress_named(&isa, c->name, &c->x, &half);
    snprintf(what, sizeof(what), "%s rv%d rd=%d rs1=%d rs2=%d imm=%lld",
             c->name, c->xlen, c->x.rd, c->x.rs1, c->x.rs2,
             (long long)c->x.imm);
    check_int(what, ok, c->ok);
    if (ok && c->ok) {
      RiscvInst want = c->x;
      if (want.op == RISCV_OP_LUI && want.imm > 524287) {
        want.imm -= 1048576;
      }
      check_int(what, riscv_decode16(&isa, half, &back), 1);
      check_inst(what, &back, &want);
      check_str(what, riscv_compressed_name(&isa, half), c->name);
    }
  }
  for (i = 0; i < COUNT(NEVER16); i++) {
    const Edge16 *c = &NEVER16[i];
    RiscvIsa isa = isa_of(c->xlen, RVC_BASE);
    uint16_t half = 0;
    char what[96];
    snprintf(what, sizeof(what), "no 16-bit form: op %d rv%d rd=%d imm=%lld",
             (int)c->x.op, c->xlen, c->x.rd, (long long)c->x.imm);
    check_int(what, riscv_compress(&isa, &c->x, &half), c->ok);
  }
  {
    RiscvIsa no_c = isa_of(64, RISCV_EXT_I | RISCV_EXT_M);
    RiscvInst x = make(RISCV_OP_ADDI, 10, 10, 0, 0, 1);
    uint16_t half = 0;
    check_int("no compression without C", riscv_compress(&no_c, &x, &half),
              0);
    check_int("no decode16 without C", riscv_decode16(&no_c, 0x0505, &x), 0);
    check_int("c.addi named without C",
              riscv_compress_named(&no_c, "c.addi", &x, &half), 0);
    check_int("unknown name", riscv_compressed_name_known("c.bogus") == NULL,
              1);
    check_int("32-bit parcel is not 16-bit",
              riscv_decode16(&no_c, 0x0513, &x), 0);
  }
}

static long sweep16(const RiscvIsa *isa) {
  long accepted = 0;
  unsigned h;
  for (h = 0; h < 65536; h++) {
    RiscvInst x;
    RiscvInst again;
    uint16_t back = 0;
    uint32_t word;
    const char *name;
    if ((h & 3u) == 3u || !riscv_decode16(isa, (uint16_t)h, &x)) {
      continue;
    }
    accepted++;
    name = riscv_compressed_name(isa, (uint16_t)h);
    if (!name || !riscv_compress_named(isa, name, &x, &back) || back != h) {
      check_word("parcel re-encodes through its form", back, h);
      continue;
    }
    if (!riscv_compress(isa, &x, &back) || !riscv_decode16(isa, back, &again) ||
        !inst_equal(&x, &again)) {
      check_word("riscv_compress keeps the meaning", back, h);
      continue;
    }
    if (!only16(x.op) && !riscv_encode(isa->xlen, &x, &word)) {
      check_word("expansion is a valid 32-bit instruction", 0, h);
      continue;
    }
    g_pass++;
  }
  return accepted;
}

static void test_sweep16(void) {
  RiscvIsa rv32 = isa_of(32, RVC_BASE);
  RiscvIsa rv64 = isa_of(64, RVC_BASE);
  printf("every 16-bit parcel:\n");
  check_int("rv32imc parcels that decode", sweep16(&rv32), 28461);
  check_int("rv64imc parcels that decode", sweep16(&rv64), 38157);
}

#define RVC_ZC                                                                 \
  (RVC_BASE | RISCV_EXT_ZBA | RISCV_EXT_ZBB | RISCV_EXT_ZCB | RISCV_EXT_ZCMP)

static const Known16 KNOWN_ZC[] = {
    {32, 0x81e8, {RISCV_OP_LBU, 10, 11, 0, 0, 3}},
    {32, 0x85a8, {RISCV_OP_LHU, 10, 11, 0, 0, 2}},
    {64, 0x85e8, {RISCV_OP_LH, 10, 11, 0, 0, 2}},
    {64, 0x89c8, {RISCV_OP_SB, 0, 11, 10, 0, 1}},
    {32, 0x8da8, {RISCV_OP_SH, 0, 11, 10, 0, 2}},
    {32, 0x9d61, {RISCV_OP_ANDI, 10, 10, 0, 0, 255}},
    {32, 0x9d65, {RISCV_OP_SEXT_B, 10, 10, 0, 0, 0}},
    {64, 0x9d69, {RISCV_OP_ZEXT_H, 10, 10, 0, 0, 0}},
    {64, 0x9d6d, {RISCV_OP_SEXT_H, 10, 10, 0, 0, 0}},
    {64, 0x9d71, {RISCV_OP_ADD_UW, 10, 10, 0, 0, 0}},
    {32, 0x9d75, {RISCV_OP_XORI, 10, 10, 0, 0, -1}},
    {32, 0x9d4d, {RISCV_OP_MUL, 10, 10, 11, 0, 0}},
    {32, 0xb852, {RISCV_OP_CM_PUSH, 5, 0, 0, 0, -16}},
    {32, 0xba42, {RISCV_OP_CM_POP, 4, 0, 0, 0, 16}},
    {64, 0xbef2, {RISCV_OP_CM_POPRET, 15, 0, 0, 0, 112}},
    {32, 0xbefe, {RISCV_OP_CM_POPRET, 15, 0, 0, 0, 112}},
    {32, 0xbc66, {RISCV_OP_CM_POPRETZ, 6, 0, 0, 0, 32}},
    {64, 0xacbe, {RISCV_OP_CM_MVSA01, 0, 9, 23, 0, 0}},
    {32, 0xad62, {RISCV_OP_CM_MVA01S, 0, 18, 8, 0, 0}},
};

static const Edge16 EDGES_ZC[] = {
    {"c.lbu", 32, {RISCV_OP_LBU, 8, 15, 0, 0, 3}, 1},
    {"c.lbu", 32, {RISCV_OP_LBU, 8, 15, 0, 0, 4}, 0},
    {"c.lbu", 32, {RISCV_OP_LBU, 5, 15, 0, 0, 0}, 0},
    {"c.lhu", 32, {RISCV_OP_LHU, 8, 15, 0, 0, 2}, 1},
    {"c.lhu", 32, {RISCV_OP_LHU, 8, 15, 0, 0, 1}, 0},
    {"c.lhu", 32, {RISCV_OP_LHU, 8, 15, 0, 0, 4}, 0},
    {"c.sh", 64, {RISCV_OP_SH, 0, 15, 8, 0, 2}, 1},
    {"c.sh", 64, {RISCV_OP_SH, 0, 15, 8, 0, 3}, 0},
    {"c.sb", 64, {RISCV_OP_SB, 0, 15, 8, 0, 3}, 1},
    {"c.zext.b", 32, {RISCV_OP_ANDI, 8, 8, 0, 0, 255}, 1},
    {"c.zext.b", 32, {RISCV_OP_ANDI, 8, 9, 0, 0, 255}, 0},
    {"c.zext.b", 32, {RISCV_OP_ANDI, 8, 8, 0, 0, 254}, 0},
    {"c.not", 32, {RISCV_OP_XORI, 15, 15, 0, 0, -1}, 1},
    {"c.not", 32, {RISCV_OP_XORI, 16, 16, 0, 0, -1}, 0},
    {"c.zext.w", 64, {RISCV_OP_ADD_UW, 8, 8, 0, 0, 0}, 1},
    {"c.zext.w", 32, {RISCV_OP_ADD_UW, 8, 8, 0, 0, 0}, 0},
    {"c.zext.w", 64, {RISCV_OP_ADD_UW, 8, 8, 9, 0, 0}, 0},
    {"c.mul", 32, {RISCV_OP_MUL, 8, 8, 15, 0, 0}, 1},
    {"c.mul", 32, {RISCV_OP_MUL, 8, 9, 15, 0, 0}, 0},
    {"cm.push", 32, {RISCV_OP_CM_PUSH, 4, 0, 0, 0, -16}, 1},
    {"cm.push", 32, {RISCV_OP_CM_PUSH, 4, 0, 0, 0, -64}, 1},
    {"cm.push", 32, {RISCV_OP_CM_PUSH, 4, 0, 0, 0, -80}, 0},
    {"cm.push", 32, {RISCV_OP_CM_PUSH, 4, 0, 0, 0, 16}, 0},
    {"cm.push", 32, {RISCV_OP_CM_PUSH, 3, 0, 0, 0, -16}, 0},
    {"cm.push", 32, {RISCV_OP_CM_PUSH, 15, 0, 0, 0, -64}, 1},
    {"cm.push", 32, {RISCV_OP_CM_PUSH, 15, 0, 0, 0, -48}, 0},
    {"cm.push", 64, {RISCV_OP_CM_PUSH, 15, 0, 0, 0, -160}, 1},
    {"cm.push", 64, {RISCV_OP_CM_PUSH, 15, 0, 0, 0, -176}, 0},
    {"cm.push", 64, {RISCV_OP_CM_PUSH, 6, 0, 0, 0, -24}, 0},
    {"cm.pop", 64, {RISCV_OP_CM_POP, 6, 0, 0, 0, 32}, 1},
    {"cm.pop", 64, {RISCV_OP_CM_POP, 6, 0, 0, 0, 16}, 0},
    {"cm.mvsa01", 32, {RISCV_OP_CM_MVSA01, 0, 8, 8, 0, 0}, 0},
    {"cm.mvsa01", 32, {RISCV_OP_CM_MVSA01, 0, 8, 9, 0, 0}, 1},
    {"cm.mva01s", 32, {RISCV_OP_CM_MVA01S, 0, 8, 8, 0, 0}, 1},
    {"cm.mva01s", 32, {RISCV_OP_CM_MVA01S, 0, 8, 10, 0, 0}, 0},
};

static void test_zc(void) {
  RiscvIsa rv32 = isa_of(32, RVC_ZC);
  RiscvIsa rv64 = isa_of(64, RVC_ZC);
  RiscvIsa no_zbb = isa_of(64, RVC_BASE | RISCV_EXT_ZCB);
  RiscvInst x;
  uint16_t half = 0;
  uint32_t word = 0;
  char text[64];
  int i;
  printf("Zcb and Zcmp:\n");
  for (i = 0; i < COUNT(KNOWN_ZC); i++) {
    const Known16 *k = &KNOWN_ZC[i];
    RiscvIsa isa = isa_of(k->xlen, RVC_ZC);
    RiscvInst got;
    char what[64];
    snprintf(what, sizeof(what), "Zc parcel 0x%04x rv%d", k->half, k->xlen);
    check_int(what, riscv_decode16(&isa, (uint16_t)k->half, &got), 1);
    check_inst(what, &got, &k->x);
    check_int(what, riscv_compress(&isa, &k->x, &half), 1);
    check_word(what, half, k->half);
  }
  for (i = 0; i < COUNT(EDGES_ZC); i++) {
    const Edge16 *c = &EDGES_ZC[i];
    RiscvIsa isa = isa_of(c->xlen, RVC_ZC);
    char what[96];
    snprintf(what, sizeof(what), "%s rv%d rd=%d rs1=%d rs2=%d imm=%lld",
             c->name, c->xlen, c->x.rd, c->x.rs1, c->x.rs2,
             (long long)c->x.imm);
    check_int(what, riscv_compress_named(&isa, c->name, &c->x, &half), c->ok);
  }
  x = make(RISCV_OP_SEXT_B, 8, 8, 0, 0, 0);
  check_int("c.sext.b needs zbb", riscv_compress(&no_zbb, &x, &half), 0);
  x = make(RISCV_OP_LBU, 8, 9, 0, 0, 1);
  check_int("lbu compresses with zcb", riscv_compress(&rv64, &x, &half), 1);
  check_int("lbu stays 32-bit without zcb",
            riscv_compress(&no_zbb, &x, &half) &&
                (no_zbb.extensions &= ~(unsigned)RISCV_EXT_ZCB, 1) &&
                riscv_compress(&no_zbb, &x, &half),
            0);
  x = make(RISCV_OP_SH1ADD, 10, 11, 12, 0, 0);
  {
    RiscvIsa plain = isa_of(64, RISCV_EXT_DEFAULT);
    RiscvIsa zba = isa_of(64, RISCV_EXT_DEFAULT | RISCV_EXT_ZBA);
    check_int("sh1add refused without zba",
              riscv_encode_isa(&plain, &x, &word), 0);
    check_int("sh1add with zba", riscv_encode_isa(&zba, &x, &word), 1);
    check_int("czero.eqz needs zicond",
              riscv_op_available(&zba, RISCV_OP_CZERO_EQZ), 0);
    check_int("decode_isa refuses an extension that is off",
              riscv_decode_isa(&plain, 0x21b9a933u, &x), 0);
    check_int("decode_isa takes it when on",
              riscv_decode_isa(&zba, 0x21b9a933u, &x), 1);
  }
  x = make(RISCV_OP_CM_PUSH, 5, 0, 0, 0, -16);
  check_int("cm.push format", riscv_format(&x, text, sizeof(text)) > 0, 1);
  check_str("cm.push text", text, "cm.push {ra, s0},-16");
  x = make(RISCV_OP_CM_PUSH, 15, 0, 0, 0, -64);
  riscv_format(&x, text, sizeof(text));
  check_str("cm.push s0-s11 text", text, "cm.push {ra, s0-s11},-64");
  check_int("cm.push has no 32-bit word", riscv_encode(32, &x, &word), 0);
  check_int("cm.push refused without zcmp",
            riscv_compress(&rv32, &x, &half) &&
                (rv32.extensions &= ~(unsigned)RISCV_EXT_ZCMP, 1) &&
                riscv_compress(&rv32, &x, &half),
            0);
  rv32 = isa_of(32, RVC_ZC);
  check_int("rv32imc_zba_zbb_zcb_zcmp parcels that decode", sweep16(&rv32),
            28461 + 1000 + 312);
  check_int("rv64imc_zba_zbb_zcb_zcmp parcels that decode", sweep16(&rv64),
            38157 + 1008 + 312);
}

static const Known16 KNOWN_ZCMT[] = {
    {32, 0xa002, {RISCV_OP_CM_JT, 0, 0, 0, 0, 0}},
    {32, 0xa00e, {RISCV_OP_CM_JT, 0, 0, 0, 0, 3}},
    {64, 0xa07e, {RISCV_OP_CM_JT, 0, 0, 0, 0, 31}},
    {32, 0xa082, {RISCV_OP_CM_JALT, 0, 0, 0, 0, 32}},
    {64, 0xa0a2, {RISCV_OP_CM_JALT, 0, 0, 0, 0, 40}},
    {32, 0xa3fe, {RISCV_OP_CM_JALT, 0, 0, 0, 0, 255}},
};

static const Edge16 EDGES_ZCMT[] = {
    {"cm.jt", 32, {RISCV_OP_CM_JT, 0, 0, 0, 0, 0}, 1},
    {"cm.jt", 32, {RISCV_OP_CM_JT, 0, 0, 0, 0, 31}, 1},
    {"cm.jt", 32, {RISCV_OP_CM_JT, 0, 0, 0, 0, 32}, 0},
    {"cm.jt", 64, {RISCV_OP_CM_JT, 0, 0, 0, 0, -1}, 0},
    {"cm.jt", 64, {RISCV_OP_CM_JT, 1, 0, 0, 0, 3}, 0},
    {"cm.jalt", 32, {RISCV_OP_CM_JALT, 0, 0, 0, 0, 32}, 1},
    {"cm.jalt", 32, {RISCV_OP_CM_JALT, 0, 0, 0, 0, 31}, 0},
    {"cm.jalt", 64, {RISCV_OP_CM_JALT, 0, 0, 0, 0, 255}, 1},
    {"cm.jalt", 64, {RISCV_OP_CM_JALT, 0, 0, 0, 0, 256}, 0},
    {"cm.jalt", 64, {RISCV_OP_CM_JALT, 0, 8, 0, 0, 40}, 0},
};

static void test_zcmt(void) {
  RiscvIsa rv32 = isa_of(32, RVC_BASE | RISCV_EXT_ZCMT);
  RiscvIsa rv64 = isa_of(64, RVC_BASE | RISCV_EXT_ZCMT);
  RiscvIsa plain = isa_of(32, RVC_BASE);
  RiscvInst x;
  uint16_t half = 0;
  uint32_t word = 0;
  char text[64];
  int i;
  printf("Zcmt:\n");
  for (i = 0; i < COUNT(KNOWN_ZCMT); i++) {
    const Known16 *k = &KNOWN_ZCMT[i];
    RiscvIsa isa = isa_of(k->xlen, RVC_BASE | RISCV_EXT_ZCMT);
    RiscvInst got;
    char what[64];
    snprintf(what, sizeof(what), "Zcmt parcel 0x%04x rv%d", k->half, k->xlen);
    check_int(what, riscv_decode16(&isa, (uint16_t)k->half, &got), 1);
    check_inst(what, &got, &k->x);
    check_int(what, riscv_compress(&isa, &k->x, &half), 1);
    check_word(what, half, k->half);
    check_int(what, riscv_decode16(&plain, (uint16_t)k->half, &got), 0);
    check_int(what, riscv_encode(k->xlen, &k->x, &word), 0);
  }
  for (i = 0; i < COUNT(EDGES_ZCMT); i++) {
    const Edge16 *c = &EDGES_ZCMT[i];
    RiscvIsa isa = isa_of(c->xlen, RVC_BASE | RISCV_EXT_ZCMT);
    char what[96];
    snprintf(what, sizeof(what), "%s rv%d rd=%d rs1=%d imm=%lld", c->name,
             c->xlen, c->x.rd, c->x.rs1, (long long)c->x.imm);
    check_int(what, riscv_compress_named(&isa, c->name, &c->x, &half), c->ok);
  }
  x = make(RISCV_OP_CM_JT, 0, 0, 0, 0, 3);
  riscv_format(&x, text, sizeof(text));
  check_str("cm.jt text", text, "cm.jt 3");
  x = make(RISCV_OP_CM_JALT, 0, 0, 0, 0, 40);
  riscv_format(&x, text, sizeof(text));
  check_str("cm.jalt text", text, "cm.jalt 40");
  check_int("cm.jalt refused without zcmt", riscv_compress(&plain, &x, &half),
            0);
  check_int("rv32imc_zcmt parcels that decode", sweep16(&rv32), 28461 + 256);
  check_int("rv64imc_zcmt parcels that decode", sweep16(&rv64), 38157 + 256);
}

static int emit_sweep(const char *dir, const char *name, const RiscvIsa *isa,
                      const char *cpu, long valid, FILE *manifest) {
  char path[1024];
  FILE *bin;
  FILE *txt;
  unsigned h;
  snprintf(path, sizeof(path), "%s/%s.bin", dir, name);
  bin = fopen(path, "wb");
  snprintf(path, sizeof(path), "%s/%s.txt", dir, name);
  txt = fopen(path, "w");
  if (!bin || !txt) {
    if (bin) {
      fclose(bin);
    }
    if (txt) {
      fclose(txt);
    }
    return 0;
  }
  for (h = 0; h < 65536; h++) {
    unsigned char bytes[2];
    char text[96];
    if ((h & 3u) == 3u) {
      continue;
    }
    bytes[0] = (unsigned char)(h & 0xFF);
    bytes[1] = (unsigned char)(h >> 8);
    fwrite(bytes, 1, 2, bin);
    if (riscv_format16(isa, (uint16_t)h, text, sizeof(text)) < 0) {
      fprintf(txt, "%04x -\n", h);
    } else {
      fprintf(txt, "%04x %s\n", h, text);
    }
  }
  fclose(bin);
  fclose(txt);
  fprintf(manifest, "%s %d %s %ld\n", name, isa->xlen, cpu, valid);
  return 1;
}

static int emit_sweeps(const char *dir) {
  char path[1024];
  FILE *manifest;
  RiscvIsa rv32 = isa_of(32, RVC_BASE);
  RiscvIsa rv64 = isa_of(64, RVC_BASE);
  int ok;
  snprintf(path, sizeof(path), "%s/sweeps.txt", dir);
  manifest = fopen(path, "w");
  if (!manifest) {
    return 0;
  }
  RiscvIsa zc32 = isa_of(32, RVC_ZC);
  RiscvIsa zc64 = isa_of(64, RVC_ZC);
  RiscvIsa d32 =
      isa_of(32, RVC_BASE | RISCV_EXT_F | RISCV_EXT_D | RISCV_EXT_ZCD);
  RiscvIsa d64 =
      isa_of(64, RVC_BASE | RISCV_EXT_F | RISCV_EXT_D | RISCV_EXT_ZCD);
  ok = emit_sweep(dir, "rvc32", &rv32, "rv32i,m=on,c=on", 28461, manifest) &&
       emit_sweep(dir, "rvc64", &rv64, "rv64i,m=on,c=on", 38157, manifest) &&
       emit_sweep(dir, "zc32", &zc32,
                  "rv32i,m=on,c=on,zba=on,zbb=on,zcb=on,zcmp=on",
                  28461 + 1000 + 312, manifest) &&
       emit_sweep(dir, "zc64", &zc64,
                  "rv64i,m=on,c=on,zba=on,zbb=on,zcb=on,zcmp=on",
                  38157 + 1008 + 312, manifest) &&
       emit_sweep(dir, "rvcd32", &d32, "rv32i,m=on,f=on,d=on,c=on",
                  28461 + 4 * 2048, manifest) &&
       emit_sweep(dir, "rvcd64", &d64, "rv64i,m=on,f=on,d=on,c=on",
                  38157 + 4 * 2048, manifest);
  fclose(manifest);
  return ok;
}

static void test_float_fields(void) {
  int op;
  int rm;
  char what[96];
  printf("F: rounding modes, register names, ISA strings:\n");
  for (op = RISCV_OP_FLW; op <= RISCV_OP_FMV_D_X; op++) {
    const RiscvOpInfo *info = riscv_op_info((RiscvOp)op);
    int has_rm = info->format == RISCV_FMT_FR ||
                 info->format == RISCV_FMT_FR4 ||
                 info->format == RISCV_FMT_FUNARY;
    for (rm = 0; has_rm && rm < 8; rm++) {
      RiscvInst x =
          make((RiscvOp)op, 3, 4, info->format == RISCV_FMT_FUNARY ? 0 : 5,
               rm, info->format == RISCV_FMT_FR4 ? 6 : 0);
      RiscvInst back;
      uint32_t w = 0;
      int ok = riscv_encode(64, &x, &w);
      int want = rm != 5 && rm != 6;
      snprintf(what, sizeof(what), "%s rm %d", info->mnemonic, rm);
      check_int(what, ok, want);
      if (ok && want) {
        check_int(what, riscv_decode(64, w, &back), 1);
        check_int(what, back.csr, rm);
        check_int(what, (long long)((w >> 12) & 7), rm);
      }
    }
  }
  check_str("freg 0", riscv_freg_name(0), "ft0");
  check_str("freg 8", riscv_freg_name(8), "fs0");
  check_str("freg 10", riscv_freg_name(10), "fa0");
  check_str("freg 27", riscv_freg_name(27), "fs11");
  check_str("freg 31", riscv_freg_name(31), "ft11");
  check_int("freg fa7", riscv_freg_from_name("fa7"), 17);
  check_int("freg f31", riscv_freg_from_name("f31"), 31);
  check_int("freg f32", riscv_freg_from_name("f32"), -1);
  check_int("freg a0", riscv_freg_from_name("a0"), -1);
  check_int("rm rtz", riscv_rm_from_name("rtz"), 1);
  check_int("rm dyn", riscv_rm_from_name("dyn"), 7);
  check_int("rm bad", riscv_rm_from_name("rzz"), -1);
  check_isa("rv32imafc", 1, 32,
            RISCV_EXT_I | RISCV_EXT_M | RISCV_EXT_ZMMUL | RISCV_EXT_A |
                RISCV_EXT_ZAAMO | RISCV_EXT_ZALRSC | RISCV_EXT_F |
                RISCV_EXT_C | RISCV_EXT_ZCF);
  check_isa("rv64imfc", 1, 64,
            RISCV_EXT_I | RISCV_EXT_M | RISCV_EXT_ZMMUL | RISCV_EXT_F |
                RISCV_EXT_C);
  {
    RiscvIsa isa;
    char err[256];
    check_int("supported rv32imafc",
              riscv_isa_parse_supported("rv32imafc", &isa, err, sizeof(err)),
              1);
    check_int("supported rv32emfc",
              riscv_isa_parse_supported("rv32emfc", &isa, err, sizeof(err)),
              0);
    check_int("supported rv64imafdc",
              riscv_isa_parse_supported("rv64imafdc", &isa, err, sizeof(err)),
              1);
    check_int("supported rv32imafdc",
              riscv_isa_parse_supported("rv32imafdc", &isa, err, sizeof(err)),
              1);
    check_int("supported rv64imadc",
              riscv_isa_parse_supported("rv64imadc", &isa, err, sizeof(err)),
              0);
  }
  {
    RiscvIsa isa;
    RiscvInst x;
    uint16_t half;
    memset(&x, 0, sizeof(x));
    x.op = RISCV_OP_FLD;
    x.rd = 8;
    x.rs1 = RISCV_SP;
    x.imm = 16;
    check_int("c.fldsp with d",
              riscv_isa_parse_supported("rv32imafdc", &isa, NULL, 0) &&
                  riscv_compress(&isa, &x, &half),
              1);
    check_int("rv32imafdc_zcmp refused: c with d brings zcd",
              riscv_isa_parse_supported("rv32imafdc_zcmp", &isa, NULL, 0), 0);
    check_int("no c.fldsp with zcmp, which takes the Zcd encodings",
              riscv_isa_parse_supported("rv32imafd_zca_zcmp", &isa, NULL,
                                        0) &&
                  riscv_compress(&isa, &x, &half),
              0);
    check_int("no c.fldsp with zca and d but no zcd",
              riscv_isa_parse_supported("rv64imafd_zca", &isa, NULL, 0) &&
                  riscv_compress(&isa, &x, &half),
              0);
    check_int("c.fldsp with zca and zcd",
              riscv_isa_parse_supported("rv64imafd_zca_zcd", &isa, NULL, 0) &&
                  riscv_compress(&isa, &x, &half),
              1);
  }
}

int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "--emit-corpus") == 0) {
    if (argc != 3) {
      fprintf(stderr, "usage: %s --emit-corpus <dir>\n", argv[0]);
      return 2;
    }
    return emit_corpus_xlen(argv[2], 32) && emit_corpus_xlen(argv[2], 64) &&
                   emit_sweeps(argv[2])
               ? 0
               : 1;
  }
  printf("=== RISC-V encoder self-test ===\n");
  test_ground_truth();
  test_boundaries();
  test_roundtrip();
  test_soundness();
  test_text_and_names();
  test_float_fields();
  test_abi();
  test_known16();
  test_edges16();
  test_sweep16();
  test_zc();
  test_zcmt();
  printf("\n%d passed, %d failed\n", g_pass, g_fail);
  if (g_fail) {
    printf("RESULT: FAIL\n");
    return 1;
  }
  printf("RESULT: PASS\n");
  return 0;
}
