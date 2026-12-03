#include "codegen/binary/riscv.h"

#include <stdio.h>
#include <string.h>

typedef struct {
  RiscvOpInfo info;
  uint32_t match;
} RiscvOpEntry;

typedef struct {
  unsigned char uses_rd;
  unsigned char uses_rs1;
  unsigned char uses_rs2;
  unsigned char uses_csr;
  unsigned char uses_imm;
  unsigned char even;
  int64_t imm_min;
  int64_t imm_max;
} RiscvFormatSpec;

#define ENC(f7, f3, opc)                                              \
  (((uint32_t)(f7) << 25) | ((uint32_t)(f3) << 12) | (uint32_t)(opc))
#define OP(id, name, fmt, ext, r64, word)                             \
  [RISCV_OP_##id] = {{name, RISCV_FMT_##fmt, RISCV_EXT_##ext, r64, 0}, word}
#define XOP(id, name, fmt, ext, r64, word)                            \
  [RISCV_OP_##id] = {{name, RISCV_FMT_##fmt, ext, r64, 0}, word}
#define BK (RISCV_EXT_ZBB | RISCV_EXT_ZBKB)
#define FOP(id, name, fmt, r64, fregs, word)                          \
  [RISCV_OP_##id] = {{name, RISCV_FMT_##fmt, RISCV_EXT_F, r64, fregs}, word}
#define HOP(id, name, ext, fmt, r64, fregs, word)                     \
  [RISCV_OP_##id] = {{name, RISCV_FMT_##fmt, ext, r64, fregs}, word}
#define DOP(id, name, fmt, r64, fregs, word)                          \
  [RISCV_OP_##id] = {{name, RISCV_FMT_##fmt, RISCV_EXT_D, r64, fregs}, word}
#define FD RISCV_F_RD
#define FS1 RISCV_F_RS1
#define FS2 RISCV_F_RS2
#define FS3 RISCV_F_RS3
#define FALL (FD | FS1 | FS2)

#define OPC_LOAD 0x03u
#define OPC_MISC_MEM 0x0Fu
#define OPC_OP_IMM 0x13u
#define OPC_AUIPC 0x17u
#define OPC_OP_IMM_32 0x1Bu
#define OPC_STORE 0x23u
#define OPC_OP 0x33u
#define OPC_LUI 0x37u
#define OPC_OP_32 0x3Bu
#define OPC_BRANCH 0x63u
#define OPC_JALR 0x67u
#define OPC_JAL 0x6Fu
#define OPC_SYSTEM 0x73u
#define OPC_AMO 0x2Fu
#define OPC_LOAD_FP 0x07u
#define OPC_STORE_FP 0x27u
#define OPC_MADD 0x43u
#define OPC_MSUB 0x47u
#define OPC_NMSUB 0x4Bu
#define OPC_NMADD 0x4Fu
#define OPC_OP_FP 0x53u
#define FENC(f7, f3, rs2) (ENC(f7, f3, OPC_OP_FP) | ((uint32_t)(rs2) << 20))

static const RiscvOpEntry OPS[RISCV_OP_COUNT] = {
    [RISCV_OP_INVALID] = {{NULL, RISCV_FMT_FIXED, 0, 0, 0}, 0},
    OP(LUI, "lui", U, I, 0, ENC(0, 0, OPC_LUI)),
    OP(AUIPC, "auipc", U, I, 0, ENC(0, 0, OPC_AUIPC)),
    OP(JAL, "jal", J, I, 0, ENC(0, 0, OPC_JAL)),
    OP(JALR, "jalr", I, I, 0, ENC(0, 0, OPC_JALR)),
    OP(BEQ, "beq", B, I, 0, ENC(0, 0, OPC_BRANCH)),
    OP(BNE, "bne", B, I, 0, ENC(0, 1, OPC_BRANCH)),
    OP(BLT, "blt", B, I, 0, ENC(0, 4, OPC_BRANCH)),
    OP(BGE, "bge", B, I, 0, ENC(0, 5, OPC_BRANCH)),
    OP(BLTU, "bltu", B, I, 0, ENC(0, 6, OPC_BRANCH)),
    OP(BGEU, "bgeu", B, I, 0, ENC(0, 7, OPC_BRANCH)),
    OP(LB, "lb", LOAD, I, 0, ENC(0, 0, OPC_LOAD)),
    OP(LH, "lh", LOAD, I, 0, ENC(0, 1, OPC_LOAD)),
    OP(LW, "lw", LOAD, I, 0, ENC(0, 2, OPC_LOAD)),
    OP(LBU, "lbu", LOAD, I, 0, ENC(0, 4, OPC_LOAD)),
    OP(LHU, "lhu", LOAD, I, 0, ENC(0, 5, OPC_LOAD)),
    OP(SB, "sb", S, I, 0, ENC(0, 0, OPC_STORE)),
    OP(SH, "sh", S, I, 0, ENC(0, 1, OPC_STORE)),
    OP(SW, "sw", S, I, 0, ENC(0, 2, OPC_STORE)),
    OP(ADDI, "addi", I, I, 0, ENC(0, 0, OPC_OP_IMM)),
    OP(SLTI, "slti", I, I, 0, ENC(0, 2, OPC_OP_IMM)),
    OP(SLTIU, "sltiu", I, I, 0, ENC(0, 3, OPC_OP_IMM)),
    OP(XORI, "xori", I, I, 0, ENC(0, 4, OPC_OP_IMM)),
    OP(ORI, "ori", I, I, 0, ENC(0, 6, OPC_OP_IMM)),
    OP(ANDI, "andi", I, I, 0, ENC(0, 7, OPC_OP_IMM)),
    OP(SLLI, "slli", SHIFT, I, 0, ENC(0x00, 1, OPC_OP_IMM)),
    OP(SRLI, "srli", SHIFT, I, 0, ENC(0x00, 5, OPC_OP_IMM)),
    OP(SRAI, "srai", SHIFT, I, 0, ENC(0x20, 5, OPC_OP_IMM)),
    OP(ADD, "add", R, I, 0, ENC(0x00, 0, OPC_OP)),
    OP(SUB, "sub", R, I, 0, ENC(0x20, 0, OPC_OP)),
    OP(SLL, "sll", R, I, 0, ENC(0x00, 1, OPC_OP)),
    OP(SLT, "slt", R, I, 0, ENC(0x00, 2, OPC_OP)),
    OP(SLTU, "sltu", R, I, 0, ENC(0x00, 3, OPC_OP)),
    OP(XOR, "xor", R, I, 0, ENC(0x00, 4, OPC_OP)),
    OP(SRL, "srl", R, I, 0, ENC(0x00, 5, OPC_OP)),
    OP(SRA, "sra", R, I, 0, ENC(0x20, 5, OPC_OP)),
    OP(OR, "or", R, I, 0, ENC(0x00, 6, OPC_OP)),
    OP(AND, "and", R, I, 0, ENC(0x00, 7, OPC_OP)),
    OP(FENCE, "fence", FIXED, I, 0, 0x0FF0000Fu),
    OP(ECALL, "ecall", FIXED, I, 0, 0x00000073u),
    OP(EBREAK, "ebreak", FIXED, I, 0, 0x00100073u),
    OP(LWU, "lwu", LOAD, I, 1, ENC(0, 6, OPC_LOAD)),
    OP(LD, "ld", LOAD, I, 1, ENC(0, 3, OPC_LOAD)),
    OP(SD, "sd", S, I, 1, ENC(0, 3, OPC_STORE)),
    OP(ADDIW, "addiw", I, I, 1, ENC(0, 0, OPC_OP_IMM_32)),
    OP(SLLIW, "slliw", SHIFT, I, 1, ENC(0x00, 1, OPC_OP_IMM_32)),
    OP(SRLIW, "srliw", SHIFT, I, 1, ENC(0x00, 5, OPC_OP_IMM_32)),
    OP(SRAIW, "sraiw", SHIFT, I, 1, ENC(0x20, 5, OPC_OP_IMM_32)),
    OP(ADDW, "addw", R, I, 1, ENC(0x00, 0, OPC_OP_32)),
    OP(SUBW, "subw", R, I, 1, ENC(0x20, 0, OPC_OP_32)),
    OP(SLLW, "sllw", R, I, 1, ENC(0x00, 1, OPC_OP_32)),
    OP(SRLW, "srlw", R, I, 1, ENC(0x00, 5, OPC_OP_32)),
    OP(SRAW, "sraw", R, I, 1, ENC(0x20, 5, OPC_OP_32)),
    OP(MUL, "mul", R, ZMMUL, 0, ENC(0x01, 0, OPC_OP)),
    OP(MULH, "mulh", R, ZMMUL, 0, ENC(0x01, 1, OPC_OP)),
    OP(MULHSU, "mulhsu", R, ZMMUL, 0, ENC(0x01, 2, OPC_OP)),
    OP(MULHU, "mulhu", R, ZMMUL, 0, ENC(0x01, 3, OPC_OP)),
    OP(DIV, "div", R, M, 0, ENC(0x01, 4, OPC_OP)),
    OP(DIVU, "divu", R, M, 0, ENC(0x01, 5, OPC_OP)),
    OP(REM, "rem", R, M, 0, ENC(0x01, 6, OPC_OP)),
    OP(REMU, "remu", R, M, 0, ENC(0x01, 7, OPC_OP)),
    OP(MULW, "mulw", R, ZMMUL, 1, ENC(0x01, 0, OPC_OP_32)),
    OP(DIVW, "divw", R, M, 1, ENC(0x01, 4, OPC_OP_32)),
    OP(DIVUW, "divuw", R, M, 1, ENC(0x01, 5, OPC_OP_32)),
    OP(REMW, "remw", R, M, 1, ENC(0x01, 6, OPC_OP_32)),
    OP(REMUW, "remuw", R, M, 1, ENC(0x01, 7, OPC_OP_32)),
    OP(CSRRW, "csrrw", CSR, ZICSR, 0, ENC(0, 1, OPC_SYSTEM)),
    OP(CSRRS, "csrrs", CSR, ZICSR, 0, ENC(0, 2, OPC_SYSTEM)),
    OP(CSRRC, "csrrc", CSR, ZICSR, 0, ENC(0, 3, OPC_SYSTEM)),
    OP(CSRRWI, "csrrwi", CSR_IMM, ZICSR, 0, ENC(0, 5, OPC_SYSTEM)),
    OP(CSRRSI, "csrrsi", CSR_IMM, ZICSR, 0, ENC(0, 6, OPC_SYSTEM)),
    OP(CSRRCI, "csrrci", CSR_IMM, ZICSR, 0, ENC(0, 7, OPC_SYSTEM)),
    OP(FENCE_I, "fence.i", FIXED, ZIFENCEI, 0, 0x0000100Fu),
    OP(MRET, "mret", FIXED, PRIVILEGED, 0, 0x30200073u),
    OP(WFI, "wfi", FIXED, PRIVILEGED, 0, 0x10500073u),
    OP(SH1ADD, "sh1add", R, ZBA, 0, ENC(0x10, 2, OPC_OP)),
    OP(SH2ADD, "sh2add", R, ZBA, 0, ENC(0x10, 4, OPC_OP)),
    OP(SH3ADD, "sh3add", R, ZBA, 0, ENC(0x10, 6, OPC_OP)),
    OP(ADD_UW, "add.uw", R, ZBA, 1, ENC(0x04, 0, OPC_OP_32)),
    OP(SH1ADD_UW, "sh1add.uw", R, ZBA, 1, ENC(0x10, 2, OPC_OP_32)),
    OP(SH2ADD_UW, "sh2add.uw", R, ZBA, 1, ENC(0x10, 4, OPC_OP_32)),
    OP(SH3ADD_UW, "sh3add.uw", R, ZBA, 1, ENC(0x10, 6, OPC_OP_32)),
    OP(SLLI_UW, "slli.uw", SHIFT, ZBA, 1, ENC(0x04, 1, OPC_OP_IMM_32)),
    XOP(ANDN, "andn", R, BK, 0, ENC(0x20, 7, OPC_OP)),
    XOP(ORN, "orn", R, BK, 0, ENC(0x20, 6, OPC_OP)),
    XOP(XNOR, "xnor", R, BK, 0, ENC(0x20, 4, OPC_OP)),
    OP(CLZ, "clz", UNARY, ZBB, 0, ENC(0x30, 1, OPC_OP_IMM)),
    OP(CTZ, "ctz", UNARY, ZBB, 0, ENC(0x30, 1, OPC_OP_IMM) | (1u << 20)),
    OP(CPOP, "cpop", UNARY, ZBB, 0, ENC(0x30, 1, OPC_OP_IMM) | (2u << 20)),
    OP(CLZW, "clzw", UNARY, ZBB, 1, ENC(0x30, 1, OPC_OP_IMM_32)),
    OP(CTZW, "ctzw", UNARY, ZBB, 1, ENC(0x30, 1, OPC_OP_IMM_32) | (1u << 20)),
    OP(CPOPW, "cpopw", UNARY, ZBB, 1, ENC(0x30, 1, OPC_OP_IMM_32) | (2u << 20)),
    OP(MIN, "min", R, ZBB, 0, ENC(0x05, 4, OPC_OP)),
    OP(MAX, "max", R, ZBB, 0, ENC(0x05, 6, OPC_OP)),
    OP(MINU, "minu", R, ZBB, 0, ENC(0x05, 5, OPC_OP)),
    OP(MAXU, "maxu", R, ZBB, 0, ENC(0x05, 7, OPC_OP)),
    OP(SEXT_B, "sext.b", UNARY, ZBB, 0, ENC(0x30, 1, OPC_OP_IMM) | (4u << 20)),
    OP(SEXT_H, "sext.h", UNARY, ZBB, 0, ENC(0x30, 1, OPC_OP_IMM) | (5u << 20)),
    OP(ZEXT_H, "zext.h", UNARY, ZBB, 0, ENC(0x04, 4, OPC_OP)),
    XOP(ROL, "rol", R, BK, 0, ENC(0x30, 1, OPC_OP)),
    XOP(ROR, "ror", R, BK, 0, ENC(0x30, 5, OPC_OP)),
    XOP(RORI, "rori", SHIFT, BK, 0, ENC(0x30, 5, OPC_OP_IMM)),
    XOP(ROLW, "rolw", R, BK, 1, ENC(0x30, 1, OPC_OP_32)),
    XOP(RORW, "rorw", R, BK, 1, ENC(0x30, 5, OPC_OP_32)),
    XOP(RORIW, "roriw", SHIFT, BK, 1, ENC(0x30, 5, OPC_OP_IMM_32)),
    OP(ORC_B, "orc.b", UNARY, ZBB, 0, ENC(0, 5, OPC_OP_IMM) | (0x287u << 20)),
    XOP(REV8, "rev8", UNARY, BK, 0, ENC(0, 5, OPC_OP_IMM) | (0x698u << 20)),
    OP(BCLR, "bclr", R, ZBS, 0, ENC(0x24, 1, OPC_OP)),
    OP(BCLRI, "bclri", SHIFT, ZBS, 0, ENC(0x24, 1, OPC_OP_IMM)),
    OP(BEXT, "bext", R, ZBS, 0, ENC(0x24, 5, OPC_OP)),
    OP(BEXTI, "bexti", SHIFT, ZBS, 0, ENC(0x24, 5, OPC_OP_IMM)),
    OP(BINV, "binv", R, ZBS, 0, ENC(0x34, 1, OPC_OP)),
    OP(BINVI, "binvi", SHIFT, ZBS, 0, ENC(0x34, 1, OPC_OP_IMM)),
    OP(BSET, "bset", R, ZBS, 0, ENC(0x14, 1, OPC_OP)),
    OP(BSETI, "bseti", SHIFT, ZBS, 0, ENC(0x14, 1, OPC_OP_IMM)),
    OP(CZERO_EQZ, "czero.eqz", R, ZICOND, 0, ENC(0x07, 5, OPC_OP)),
    OP(CZERO_NEZ, "czero.nez", R, ZICOND, 0, ENC(0x07, 7, OPC_OP)),
    OP(CM_PUSH, "cm.push", STACK, ZCMP, 0, 0),
    OP(CM_POP, "cm.pop", STACK, ZCMP, 0, 0),
    OP(CM_POPRET, "cm.popret", STACK, ZCMP, 0, 0),
    OP(CM_POPRETZ, "cm.popretz", STACK, ZCMP, 0, 0),
    OP(CM_MVA01S, "cm.mva01s", SPAIR, ZCMP, 0, 0),
    OP(CM_MVSA01, "cm.mvsa01", SPAIR, ZCMP, 0, 0),
    OP(LR_W, "lr.w", LR, ZALRSC, 0, ENC(0x08, 2, OPC_AMO)),
    OP(SC_W, "sc.w", AMO, ZALRSC, 0, ENC(0x0c, 2, OPC_AMO)),
    OP(AMOSWAP_W, "amoswap.w", AMO, ZAAMO, 0, ENC(0x04, 2, OPC_AMO)),
    OP(AMOADD_W, "amoadd.w", AMO, ZAAMO, 0, ENC(0x00, 2, OPC_AMO)),
    OP(AMOXOR_W, "amoxor.w", AMO, ZAAMO, 0, ENC(0x10, 2, OPC_AMO)),
    OP(AMOAND_W, "amoand.w", AMO, ZAAMO, 0, ENC(0x30, 2, OPC_AMO)),
    OP(AMOOR_W, "amoor.w", AMO, ZAAMO, 0, ENC(0x20, 2, OPC_AMO)),
    OP(AMOMIN_W, "amomin.w", AMO, ZAAMO, 0, ENC(0x40, 2, OPC_AMO)),
    OP(AMOMAX_W, "amomax.w", AMO, ZAAMO, 0, ENC(0x50, 2, OPC_AMO)),
    OP(AMOMINU_W, "amominu.w", AMO, ZAAMO, 0, ENC(0x60, 2, OPC_AMO)),
    OP(AMOMAXU_W, "amomaxu.w", AMO, ZAAMO, 0, ENC(0x70, 2, OPC_AMO)),
    OP(LR_D, "lr.d", LR, ZALRSC, 1, ENC(0x08, 3, OPC_AMO)),
    OP(SC_D, "sc.d", AMO, ZALRSC, 1, ENC(0x0c, 3, OPC_AMO)),
    OP(AMOSWAP_D, "amoswap.d", AMO, ZAAMO, 1, ENC(0x04, 3, OPC_AMO)),
    OP(AMOADD_D, "amoadd.d", AMO, ZAAMO, 1, ENC(0x00, 3, OPC_AMO)),
    OP(AMOXOR_D, "amoxor.d", AMO, ZAAMO, 1, ENC(0x10, 3, OPC_AMO)),
    OP(AMOAND_D, "amoand.d", AMO, ZAAMO, 1, ENC(0x30, 3, OPC_AMO)),
    OP(AMOOR_D, "amoor.d", AMO, ZAAMO, 1, ENC(0x20, 3, OPC_AMO)),
    OP(AMOMIN_D, "amomin.d", AMO, ZAAMO, 1, ENC(0x40, 3, OPC_AMO)),
    OP(AMOMAX_D, "amomax.d", AMO, ZAAMO, 1, ENC(0x50, 3, OPC_AMO)),
    OP(AMOMINU_D, "amominu.d", AMO, ZAAMO, 1, ENC(0x60, 3, OPC_AMO)),
    OP(AMOMAXU_D, "amomaxu.d", AMO, ZAAMO, 1, ENC(0x70, 3, OPC_AMO)),
    FOP(FLW, "flw", FLOAD, 0, FD, ENC(0, 2, OPC_LOAD_FP)),
    FOP(FSW, "fsw", FSTORE, 0, FS2, ENC(0, 2, OPC_STORE_FP)),
    FOP(FMADD_S, "fmadd.s", FR4, 0, FALL | FS3, OPC_MADD),
    FOP(FMSUB_S, "fmsub.s", FR4, 0, FALL | FS3, OPC_MSUB),
    FOP(FNMSUB_S, "fnmsub.s", FR4, 0, FALL | FS3, OPC_NMSUB),
    FOP(FNMADD_S, "fnmadd.s", FR4, 0, FALL | FS3, OPC_NMADD),
    FOP(FADD_S, "fadd.s", FR, 0, FALL, FENC(0x00, 0, 0)),
    FOP(FSUB_S, "fsub.s", FR, 0, FALL, FENC(0x04, 0, 0)),
    FOP(FMUL_S, "fmul.s", FR, 0, FALL, FENC(0x08, 0, 0)),
    FOP(FDIV_S, "fdiv.s", FR, 0, FALL, FENC(0x0C, 0, 0)),
    FOP(FSQRT_S, "fsqrt.s", FUNARY, 0, FD | FS1, FENC(0x2C, 0, 0)),
    FOP(FSGNJ_S, "fsgnj.s", FRN, 0, FALL, FENC(0x10, 0, 0)),
    FOP(FSGNJN_S, "fsgnjn.s", FRN, 0, FALL, FENC(0x10, 1, 0)),
    FOP(FSGNJX_S, "fsgnjx.s", FRN, 0, FALL, FENC(0x10, 2, 0)),
    FOP(FMIN_S, "fmin.s", FRN, 0, FALL, FENC(0x14, 0, 0)),
    FOP(FMAX_S, "fmax.s", FRN, 0, FALL, FENC(0x14, 1, 0)),
    FOP(FCVT_W_S, "fcvt.w.s", FUNARY, 0, FS1, FENC(0x60, 0, 0)),
    FOP(FCVT_WU_S, "fcvt.wu.s", FUNARY, 0, FS1, FENC(0x60, 0, 1)),
    FOP(FCVT_L_S, "fcvt.l.s", FUNARY, 1, FS1, FENC(0x60, 0, 2)),
    FOP(FCVT_LU_S, "fcvt.lu.s", FUNARY, 1, FS1, FENC(0x60, 0, 3)),
    FOP(FMV_X_W, "fmv.x.w", FUNARYN, 0, FS1, FENC(0x70, 0, 0)),
    FOP(FEQ_S, "feq.s", FRN, 0, FS1 | FS2, FENC(0x50, 2, 0)),
    FOP(FLT_S, "flt.s", FRN, 0, FS1 | FS2, FENC(0x50, 1, 0)),
    FOP(FLE_S, "fle.s", FRN, 0, FS1 | FS2, FENC(0x50, 0, 0)),
    FOP(FCLASS_S, "fclass.s", FUNARYN, 0, FS1, FENC(0x70, 1, 0)),
    FOP(FCVT_S_W, "fcvt.s.w", FUNARY, 0, FD, FENC(0x68, 0, 0)),
    FOP(FCVT_S_WU, "fcvt.s.wu", FUNARY, 0, FD, FENC(0x68, 0, 1)),
    FOP(FCVT_S_L, "fcvt.s.l", FUNARY, 1, FD, FENC(0x68, 0, 2)),
    FOP(FCVT_S_LU, "fcvt.s.lu", FUNARY, 1, FD, FENC(0x68, 0, 3)),
    FOP(FMV_W_X, "fmv.w.x", FUNARYN, 0, FD, FENC(0x78, 0, 0)),
    DOP(FLD, "fld", FLOAD, 0, FD, ENC(0, 3, OPC_LOAD_FP)),
    DOP(FSD, "fsd", FSTORE, 0, FS2, ENC(0, 3, OPC_STORE_FP)),
    DOP(FMADD_D, "fmadd.d", FR4, 0, FALL | FS3, OPC_MADD | (1u << 25)),
    DOP(FMSUB_D, "fmsub.d", FR4, 0, FALL | FS3, OPC_MSUB | (1u << 25)),
    DOP(FNMSUB_D, "fnmsub.d", FR4, 0, FALL | FS3, OPC_NMSUB | (1u << 25)),
    DOP(FNMADD_D, "fnmadd.d", FR4, 0, FALL | FS3, OPC_NMADD | (1u << 25)),
    DOP(FADD_D, "fadd.d", FR, 0, FALL, FENC(0x01, 0, 0)),
    DOP(FSUB_D, "fsub.d", FR, 0, FALL, FENC(0x05, 0, 0)),
    DOP(FMUL_D, "fmul.d", FR, 0, FALL, FENC(0x09, 0, 0)),
    DOP(FDIV_D, "fdiv.d", FR, 0, FALL, FENC(0x0D, 0, 0)),
    DOP(FSQRT_D, "fsqrt.d", FUNARY, 0, FD | FS1, FENC(0x2D, 0, 0)),
    DOP(FSGNJ_D, "fsgnj.d", FRN, 0, FALL, FENC(0x11, 0, 0)),
    DOP(FSGNJN_D, "fsgnjn.d", FRN, 0, FALL, FENC(0x11, 1, 0)),
    DOP(FSGNJX_D, "fsgnjx.d", FRN, 0, FALL, FENC(0x11, 2, 0)),
    DOP(FMIN_D, "fmin.d", FRN, 0, FALL, FENC(0x15, 0, 0)),
    DOP(FMAX_D, "fmax.d", FRN, 0, FALL, FENC(0x15, 1, 0)),
    DOP(FCVT_S_D, "fcvt.s.d", FUNARY, 0, FD | FS1, FENC(0x20, 0, 1)),
    DOP(FCVT_D_S, "fcvt.d.s", FUNARY, 0, FD | FS1, FENC(0x21, 0, 0)),
    DOP(FEQ_D, "feq.d", FRN, 0, FS1 | FS2, FENC(0x51, 2, 0)),
    DOP(FLT_D, "flt.d", FRN, 0, FS1 | FS2, FENC(0x51, 1, 0)),
    DOP(FLE_D, "fle.d", FRN, 0, FS1 | FS2, FENC(0x51, 0, 0)),
    DOP(FCLASS_D, "fclass.d", FUNARYN, 0, FS1, FENC(0x71, 1, 0)),
    DOP(FCVT_W_D, "fcvt.w.d", FUNARY, 0, FS1, FENC(0x61, 0, 0)),
    DOP(FCVT_WU_D, "fcvt.wu.d", FUNARY, 0, FS1, FENC(0x61, 0, 1)),
    DOP(FCVT_L_D, "fcvt.l.d", FUNARY, 1, FS1, FENC(0x61, 0, 2)),
    DOP(FCVT_LU_D, "fcvt.lu.d", FUNARY, 1, FS1, FENC(0x61, 0, 3)),
    DOP(FMV_X_D, "fmv.x.d", FUNARYN, 1, FS1, FENC(0x71, 0, 0)),
    DOP(FCVT_D_W, "fcvt.d.w", FUNARY, 0, FD, FENC(0x69, 0, 0)),
    DOP(FCVT_D_WU, "fcvt.d.wu", FUNARY, 0, FD, FENC(0x69, 0, 1)),
    DOP(FCVT_D_L, "fcvt.d.l", FUNARY, 1, FD, FENC(0x69, 0, 2)),
    DOP(FCVT_D_LU, "fcvt.d.lu", FUNARY, 1, FD, FENC(0x69, 0, 3)),
    DOP(FMV_D_X, "fmv.d.x", FUNARYN, 1, FD, FENC(0x79, 0, 0)),
    OP(PACK, "pack", R, ZBKB, 0, ENC(0x04, 4, OPC_OP)),
    OP(PACKH, "packh", R, ZBKB, 0, ENC(0x04, 7, OPC_OP)),
    OP(PACKW, "packw", R, ZBKB, 1, ENC(0x04, 4, OPC_OP_32)),
    OP(BREV8, "brev8", UNARY, ZBKB, 0, ENC(0, 5, OPC_OP_IMM) | (0x687u << 20)),
    OP(ZIP, "zip", UNARY, ZBKB, 0, ENC(0, 1, OPC_OP_IMM) | (0x08Fu << 20)),
    OP(UNZIP, "unzip", UNARY, ZBKB, 0, ENC(0, 5, OPC_OP_IMM) | (0x08Fu << 20)),
    XOP(CLMUL, "clmul", R, RISCV_EXT_ZBC | RISCV_EXT_ZBKC, 0,
        ENC(0x05, 1, OPC_OP)),
    XOP(CLMULH, "clmulh", R, RISCV_EXT_ZBC | RISCV_EXT_ZBKC, 0,
        ENC(0x05, 3, OPC_OP)),
    OP(CLMULR, "clmulr", R, ZBC, 0, ENC(0x05, 2, OPC_OP)),
    OP(XPERM4, "xperm4", R, ZBKX, 0, ENC(0x14, 2, OPC_OP)),
    OP(XPERM8, "xperm8", R, ZBKX, 0, ENC(0x14, 4, OPC_OP)),
    OP(AES32DSI, "aes32dsi", RBS, ZKND, 0, ENC(0x15, 0, OPC_OP)),
    OP(AES32DSMI, "aes32dsmi", RBS, ZKND, 0, ENC(0x17, 0, OPC_OP)),
    OP(AES32ESI, "aes32esi", RBS, ZKNE, 0, ENC(0x11, 0, OPC_OP)),
    OP(AES32ESMI, "aes32esmi", RBS, ZKNE, 0, ENC(0x13, 0, OPC_OP)),
    OP(AES64DS, "aes64ds", R, ZKND, 1, ENC(0x1D, 0, OPC_OP)),
    OP(AES64DSM, "aes64dsm", R, ZKND, 1, ENC(0x1F, 0, OPC_OP)),
    OP(AES64ES, "aes64es", R, ZKNE, 1, ENC(0x19, 0, OPC_OP)),
    OP(AES64ESM, "aes64esm", R, ZKNE, 1, ENC(0x1B, 0, OPC_OP)),
    OP(AES64IM, "aes64im", UNARY, ZKND, 1,
       ENC(0, 1, OPC_OP_IMM) | (0x300u << 20)),
    XOP(AES64KS1I, "aes64ks1i", RNUM, RISCV_EXT_ZKND | RISCV_EXT_ZKNE, 1,
        ENC(0, 1, OPC_OP_IMM) | (0x310u << 20)),
    XOP(AES64KS2, "aes64ks2", R, RISCV_EXT_ZKND | RISCV_EXT_ZKNE, 1,
        ENC(0x3F, 0, OPC_OP)),
    OP(SHA256SIG0, "sha256sig0", UNARY, ZKNH, 0,
       ENC(0, 1, OPC_OP_IMM) | (0x102u << 20)),
    OP(SHA256SIG1, "sha256sig1", UNARY, ZKNH, 0,
       ENC(0, 1, OPC_OP_IMM) | (0x103u << 20)),
    OP(SHA256SUM0, "sha256sum0", UNARY, ZKNH, 0,
       ENC(0, 1, OPC_OP_IMM) | (0x100u << 20)),
    OP(SHA256SUM1, "sha256sum1", UNARY, ZKNH, 0,
       ENC(0, 1, OPC_OP_IMM) | (0x101u << 20)),
    OP(SHA512SIG0H, "sha512sig0h", R, ZKNH, 0, ENC(0x2E, 0, OPC_OP)),
    OP(SHA512SIG0L, "sha512sig0l", R, ZKNH, 0, ENC(0x2A, 0, OPC_OP)),
    OP(SHA512SIG1H, "sha512sig1h", R, ZKNH, 0, ENC(0x2F, 0, OPC_OP)),
    OP(SHA512SIG1L, "sha512sig1l", R, ZKNH, 0, ENC(0x2B, 0, OPC_OP)),
    OP(SHA512SUM0R, "sha512sum0r", R, ZKNH, 0, ENC(0x28, 0, OPC_OP)),
    OP(SHA512SUM1R, "sha512sum1r", R, ZKNH, 0, ENC(0x29, 0, OPC_OP)),
    OP(SHA512SIG0, "sha512sig0", UNARY, ZKNH, 1,
       ENC(0, 1, OPC_OP_IMM) | (0x106u << 20)),
    OP(SHA512SIG1, "sha512sig1", UNARY, ZKNH, 1,
       ENC(0, 1, OPC_OP_IMM) | (0x107u << 20)),
    OP(SHA512SUM0, "sha512sum0", UNARY, ZKNH, 1,
       ENC(0, 1, OPC_OP_IMM) | (0x104u << 20)),
    OP(SHA512SUM1, "sha512sum1", UNARY, ZKNH, 1,
       ENC(0, 1, OPC_OP_IMM) | (0x105u << 20)),
    OP(SM4ED, "sm4ed", RBS, ZKSED, 0, ENC(0x18, 0, OPC_OP)),
    OP(SM4KS, "sm4ks", RBS, ZKSED, 0, ENC(0x1A, 0, OPC_OP)),
    OP(SM3P0, "sm3p0", UNARY, ZKSH, 0, ENC(0, 1, OPC_OP_IMM) | (0x108u << 20)),
    OP(SM3P1, "sm3p1", UNARY, ZKSH, 0, ENC(0, 1, OPC_OP_IMM) | (0x109u << 20)),
    OP(SRET, "sret", FIXED, PRIVILEGED, 0, 0x10200073u),
    OP(SFENCE_VMA, "sfence.vma", RS, PRIVILEGED, 0, ENC(0x09, 0, OPC_SYSTEM)),
    OP(SINVAL_VMA, "sinval.vma", RS, PRIVILEGED, 0, ENC(0x0B, 0, OPC_SYSTEM)),
    OP(SFENCE_W_INVAL, "sfence.w.inval", FIXED, PRIVILEGED, 0, 0x18000073u),
    OP(SFENCE_INVAL_IR, "sfence.inval.ir", FIXED, PRIVILEGED, 0, 0x18100073u),
    OP(WRS_NTO, "wrs.nto", FIXED, PRIVILEGED, 0, 0x00D00073u),
    OP(WRS_STO, "wrs.sto", FIXED, PRIVILEGED, 0, 0x01D00073u),
    OP(PAUSE, "pause", FIXED, PRIVILEGED, 0, 0x0100000Fu),
    OP(CBO_CLEAN, "cbo.clean", CBO, PRIVILEGED, 0, 0x0010200Fu),
    OP(CBO_FLUSH, "cbo.flush", CBO, PRIVILEGED, 0, 0x0020200Fu),
    OP(CBO_INVAL, "cbo.inval", CBO, PRIVILEGED, 0, 0x0000200Fu),
    OP(CBO_ZERO, "cbo.zero", CBO, PRIVILEGED, 0, 0x0040200Fu),
    HOP(FLH, "flh", RISCV_EXT_ZFHMIN | RISCV_EXT_ZFH, FLOAD, 0, FD,
        ENC(0, 1, OPC_LOAD_FP)),
    HOP(FSH, "fsh", RISCV_EXT_ZFHMIN | RISCV_EXT_ZFH, FSTORE, 0, FS2,
        ENC(0, 1, OPC_STORE_FP)),
    HOP(FMV_X_H, "fmv.x.h", RISCV_EXT_ZFHMIN | RISCV_EXT_ZFH, FUNARYN, 0, FS1,
        FENC(0x72, 0, 0)),
    HOP(FMV_H_X, "fmv.h.x", RISCV_EXT_ZFHMIN | RISCV_EXT_ZFH, FUNARYN, 0, FD,
        FENC(0x7A, 0, 0)),
    HOP(FCVT_S_H, "fcvt.s.h", RISCV_EXT_ZFHMIN | RISCV_EXT_ZFH, FUNARY, 0,
        FD | FS1, FENC(0x20, 0, 2)),
    HOP(FCVT_H_S, "fcvt.h.s", RISCV_EXT_ZFHMIN | RISCV_EXT_ZFH, FUNARY, 0,
        FD | FS1, FENC(0x22, 0, 0)),
    HOP(FCVT_D_H, "fcvt.d.h", RISCV_EXT_ZFHMIN | RISCV_EXT_ZFH, FUNARY, 0,
        FD | FS1, FENC(0x21, 0, 2)),
    HOP(FCVT_H_D, "fcvt.h.d", RISCV_EXT_ZFHMIN | RISCV_EXT_ZFH, FUNARY, 0,
        FD | FS1, FENC(0x22, 0, 1)),
    HOP(FMADD_H, "fmadd.h", RISCV_EXT_ZFH, FR4, 0, FALL | FS3,
        OPC_MADD | (2u << 25)),
    HOP(FMSUB_H, "fmsub.h", RISCV_EXT_ZFH, FR4, 0, FALL | FS3,
        OPC_MSUB | (2u << 25)),
    HOP(FNMSUB_H, "fnmsub.h", RISCV_EXT_ZFH, FR4, 0, FALL | FS3,
        OPC_NMSUB | (2u << 25)),
    HOP(FNMADD_H, "fnmadd.h", RISCV_EXT_ZFH, FR4, 0, FALL | FS3,
        OPC_NMADD | (2u << 25)),
    HOP(FADD_H, "fadd.h", RISCV_EXT_ZFH, FR, 0, FALL, FENC(0x02, 0, 0)),
    HOP(FSUB_H, "fsub.h", RISCV_EXT_ZFH, FR, 0, FALL, FENC(0x06, 0, 0)),
    HOP(FMUL_H, "fmul.h", RISCV_EXT_ZFH, FR, 0, FALL, FENC(0x0A, 0, 0)),
    HOP(FDIV_H, "fdiv.h", RISCV_EXT_ZFH, FR, 0, FALL, FENC(0x0E, 0, 0)),
    HOP(FSQRT_H, "fsqrt.h", RISCV_EXT_ZFH, FUNARY, 0, FD | FS1,
        FENC(0x2E, 0, 0)),
    HOP(FSGNJ_H, "fsgnj.h", RISCV_EXT_ZFH, FRN, 0, FALL, FENC(0x12, 0, 0)),
    HOP(FSGNJN_H, "fsgnjn.h", RISCV_EXT_ZFH, FRN, 0, FALL, FENC(0x12, 1, 0)),
    HOP(FSGNJX_H, "fsgnjx.h", RISCV_EXT_ZFH, FRN, 0, FALL, FENC(0x12, 2, 0)),
    HOP(FMIN_H, "fmin.h", RISCV_EXT_ZFH, FRN, 0, FALL, FENC(0x16, 0, 0)),
    HOP(FMAX_H, "fmax.h", RISCV_EXT_ZFH, FRN, 0, FALL, FENC(0x16, 1, 0)),
    HOP(FEQ_H, "feq.h", RISCV_EXT_ZFH, FRN, 0, FS1 | FS2, FENC(0x52, 2, 0)),
    HOP(FLT_H, "flt.h", RISCV_EXT_ZFH, FRN, 0, FS1 | FS2, FENC(0x52, 1, 0)),
    HOP(FLE_H, "fle.h", RISCV_EXT_ZFH, FRN, 0, FS1 | FS2, FENC(0x52, 0, 0)),
    HOP(FCLASS_H, "fclass.h", RISCV_EXT_ZFH, FUNARYN, 0, FS1, FENC(0x72, 1, 0)),
    HOP(FCVT_W_H, "fcvt.w.h", RISCV_EXT_ZFH, FUNARY, 0, FS1, FENC(0x62, 0, 0)),
    HOP(FCVT_WU_H, "fcvt.wu.h", RISCV_EXT_ZFH, FUNARY, 0, FS1,
        FENC(0x62, 0, 1)),
    HOP(FCVT_L_H, "fcvt.l.h", RISCV_EXT_ZFH, FUNARY, 1, FS1, FENC(0x62, 0, 2)),
    HOP(FCVT_LU_H, "fcvt.lu.h", RISCV_EXT_ZFH, FUNARY, 1, FS1,
        FENC(0x62, 0, 3)),
    HOP(FCVT_H_W, "fcvt.h.w", RISCV_EXT_ZFH, FUNARY, 0, FD, FENC(0x6A, 0, 0)),
    HOP(FCVT_H_WU, "fcvt.h.wu", RISCV_EXT_ZFH, FUNARY, 0, FD, FENC(0x6A, 0, 1)),
    HOP(FCVT_H_L, "fcvt.h.l", RISCV_EXT_ZFH, FUNARY, 1, FD, FENC(0x6A, 0, 2)),
    OP(CM_JT, "cm.jt", JT, ZCMT, 0, 0),
    OP(CM_JALT, "cm.jalt", JT, ZCMT, 0, 0),
    HOP(FCVT_H_LU, "fcvt.h.lu", RISCV_EXT_ZFH, FUNARY, 1, FD, FENC(0x6A, 0, 3)),
};

static const RiscvFormatSpec FORMATS[] = {
    [RISCV_FMT_R] = {1, 1, 1, 0, 0, 0, 0, 0},
    [RISCV_FMT_I] = {1, 1, 0, 0, 1, 0, -2048, 2047},
    [RISCV_FMT_SHIFT] = {1, 1, 0, 0, 1, 0, 0, 63},
    [RISCV_FMT_LOAD] = {1, 1, 0, 0, 1, 0, -2048, 2047},
    [RISCV_FMT_S] = {0, 1, 1, 0, 1, 0, -2048, 2047},
    [RISCV_FMT_B] = {0, 1, 1, 0, 1, 1, -4096, 4094},
    [RISCV_FMT_U] = {1, 0, 0, 0, 1, 0, -524288, 1048575},
    [RISCV_FMT_J] = {1, 0, 0, 0, 1, 1, -1048576, 1048574},
    [RISCV_FMT_CSR] = {1, 1, 0, 1, 0, 0, 0, 0},
    [RISCV_FMT_CSR_IMM] = {1, 0, 0, 1, 1, 0, 0, 31},
    [RISCV_FMT_FIXED] = {0, 0, 0, 0, 0, 0, 0, 0},
    [RISCV_FMT_UNARY] = {1, 1, 0, 0, 0, 0, 0, 0},
    [RISCV_FMT_STACK] = {1, 0, 0, 0, 1, 0, -512, 512},
    [RISCV_FMT_SPAIR] = {0, 1, 1, 0, 0, 0, 0, 0},
    [RISCV_FMT_AMO] = {1, 1, 1, 0, 1, 0, 0, 3},
    [RISCV_FMT_LR] = {1, 1, 0, 0, 1, 0, 0, 3},
    [RISCV_FMT_FLOAD] = {1, 1, 0, 0, 1, 0, -2048, 2047},
    [RISCV_FMT_FSTORE] = {0, 1, 1, 0, 1, 0, -2048, 2047},
    [RISCV_FMT_FR] = {1, 1, 1, 1, 0, 0, 0, 0},
    [RISCV_FMT_FR4] = {1, 1, 1, 1, 1, 0, 0, 31},
    [RISCV_FMT_FUNARY] = {1, 1, 0, 1, 0, 0, 0, 0},
    [RISCV_FMT_FRN] = {1, 1, 1, 0, 0, 0, 0, 0},
    [RISCV_FMT_FUNARYN] = {1, 1, 0, 0, 0, 0, 0, 0},
    [RISCV_FMT_RBS] = {1, 1, 1, 0, 1, 0, 0, 3},
    [RISCV_FMT_RNUM] = {1, 1, 0, 0, 1, 0, 0, 10},
    [RISCV_FMT_RS] = {0, 1, 1, 0, 0, 0, 0, 0},
    [RISCV_FMT_CBO] = {0, 1, 0, 0, 0, 0, 0, 0},
    [RISCV_FMT_JT] = {0, 0, 0, 0, 1, 0, 0, 255},
};

static int rm_format(RiscvFormat format) {
  return format == RISCV_FMT_FR || format == RISCV_FMT_FR4 ||
         format == RISCV_FMT_FUNARY;
}

static int rm_valid(int rm) { return (rm >= 0 && rm <= 4) || rm == 7; }

static int op_valid(RiscvOp op) {
  return (int)op > (int)RISCV_OP_INVALID && (int)op < (int)RISCV_OP_COUNT;
}

const RiscvOpInfo *riscv_op_info(RiscvOp op) {
  return op_valid(op) ? &OPS[op].info : NULL;
}

static int half_op(RiscvOp op) {
  return (op >= RISCV_OP_FLH && op <= RISCV_OP_FCVT_H_D) ||
         (op >= RISCV_OP_FMADD_H && op <= RISCV_OP_FCVT_H_LU);
}

static int g_riscv_supervisor;

void riscv_set_supervisor(int on) { g_riscv_supervisor = on != 0; }

int riscv_supervisor(void) { return g_riscv_supervisor; }

static int g_riscv_ecall_linux;

void riscv_set_ecall_linux(int on) { g_riscv_ecall_linux = on != 0; }

int riscv_ecall_linux(void) { return g_riscv_ecall_linux; }

int riscv_ecall_returns(void) {
  return g_riscv_supervisor || g_riscv_ecall_linux;
}

uint32_t riscv_ecall_writes(void) {
  return g_riscv_ecall_linux ? 1u << RISCV_A0
                             : (1u << RISCV_A0) | (1u << RISCV_A1);
}

RiscvOp riscv_trap_return_op(void) {
  return g_riscv_supervisor ? RISCV_OP_SRET : RISCV_OP_MRET;
}

int riscv_op_is_trap_return(RiscvOp op) {
  return op == RISCV_OP_MRET || op == RISCV_OP_SRET;
}

int riscv_op_is_float(RiscvOp op) {
  return op_valid(op) && (OPS[op].info.extension == RISCV_EXT_F ||
                          OPS[op].info.extension == RISCV_EXT_D ||
                          half_op(op));
}

static int half_freg_bits(RiscvOp op, unsigned field) {
  switch (op) {
  case RISCV_OP_FCVT_S_H:
    return field == RISCV_F_RD ? 32 : 16;
  case RISCV_OP_FCVT_D_H:
    return field == RISCV_F_RD ? 64 : 16;
  case RISCV_OP_FCVT_H_S:
    return field == RISCV_F_RD ? 16 : 32;
  case RISCV_OP_FCVT_H_D:
    return field == RISCV_F_RD ? 16 : 64;
  default:
    return 16;
  }
}

static int g_float_in_x;

void riscv_set_float_in_x(int on) { g_float_in_x = on != 0; }

int riscv_float_in_x(void) { return g_float_in_x; }

int riscv_isa_float_in_x(const RiscvIsa *isa) {
  return isa && (isa->extensions & RISCV_EXT_ZFINX) != 0;
}

int riscv_op_freg_bits(RiscvOp op, unsigned field) {
  if (!riscv_op_freg(op, field)) {
    return 0;
  }
  return riscv_op_float_bits(op, field);
}

int riscv_op_float_bits(RiscvOp op, unsigned field) {
  if (!op_valid(op) || !(OPS[op].info.fregs & field)) {
    return 0;
  }
  if (half_op(op)) {
    return half_freg_bits(op, field);
  }
  if (op == RISCV_OP_FCVT_S_D) {
    return field == RISCV_F_RD ? 32 : 64;
  }
  if (op == RISCV_OP_FCVT_D_S) {
    return field == RISCV_F_RD ? 64 : 32;
  }
  return OPS[op].info.extension == RISCV_EXT_D ? 64 : 32;
}

int riscv_op_freg(RiscvOp op, unsigned field) {
  return op_valid(op) && !g_float_in_x && (OPS[op].info.fregs & field) != 0;
}

static int pair_field_ok(int xlen, const RiscvInst *inst, unsigned field,
                         int reg) {
  return xlen != 32 || riscv_op_float_bits(inst->op, field) != 64 ||
         (reg & 1) == 0;
}

int riscv_inst_pairs_ok(int xlen, const RiscvInst *inst) {
  return pair_field_ok(xlen, inst, RISCV_F_RD, inst->rd) &&
         pair_field_ok(xlen, inst, RISCV_F_RS1, inst->rs1) &&
         pair_field_ok(xlen, inst, RISCV_F_RS2, inst->rs2) &&
         pair_field_ok(xlen, inst, RISCV_F_RS3, (int)inst->imm);
}

static int memory_or_move(RiscvOp op) {
  switch (op) {
  case RISCV_OP_FLW: case RISCV_OP_FSW: case RISCV_OP_FLD:
  case RISCV_OP_FSD: case RISCV_OP_FLH: case RISCV_OP_FSH:
  case RISCV_OP_FMV_X_W: case RISCV_OP_FMV_W_X: case RISCV_OP_FMV_X_D:
  case RISCV_OP_FMV_D_X: case RISCV_OP_FMV_X_H: case RISCV_OP_FMV_H_X:
    return 1;
  default:
    return 0;
  }
}

static RiscvExtSet inx_as_float(RiscvExtSet ext, RiscvOp op) {
  if (!(ext & RISCV_EXT_ZFINX) || !riscv_op_is_float(op) ||
      memory_or_move(op)) {
    return ext;
  }
  ext |= RISCV_EXT_F;
  if (ext & RISCV_EXT_ZDINX) {
    ext |= RISCV_EXT_D;
  }
  if (ext & RISCV_EXT_ZHINXMIN) {
    ext |= RISCV_EXT_ZFHMIN;
  }
  if (ext & RISCV_EXT_ZHINX) {
    ext |= RISCV_EXT_ZFH;
  }
  return ext;
}

RiscvOp riscv_op_from_mnemonic(const char *mnemonic) {
  int i;
  if (!mnemonic) {
    return RISCV_OP_INVALID;
  }
  for (i = 1; i < RISCV_OP_COUNT; i++) {
    if (strcmp(OPS[i].info.mnemonic, mnemonic) == 0) {
      return (RiscvOp)i;
    }
  }
  return RISCV_OP_INVALID;
}

static int rv32_only(RiscvOp op) {
  return op == RISCV_OP_ZIP || op == RISCV_OP_UNZIP ||
         (op >= RISCV_OP_AES32DSI && op <= RISCV_OP_AES32ESMI) ||
         (op >= RISCV_OP_SHA512SIG0H && op <= RISCV_OP_SHA512SUM1R);
}

int riscv_op_available(const RiscvIsa *isa, RiscvOp op) {
  const RiscvOpInfo *info = riscv_op_info(op);
  RiscvExtSet ext;
  if (!isa || !info) {
    return 0;
  }
  if ((info->rv64_only && isa->xlen != 64) ||
      (rv32_only(op) && isa->xlen != 32)) {
    return 0;
  }
  if (info->extension == RISCV_EXT_PRIVILEGED) {
    return 1;
  }
  ext = inx_as_float(riscv_isa_implied(isa->extensions), op);
  if ((op == RISCV_OP_FCVT_D_H || op == RISCV_OP_FCVT_H_D) &&
      !(ext & RISCV_EXT_D)) {
    return 0;
  }
  return (ext & info->extension) != 0;
}

static int reg_ok(int used, int reg) {
  return !used || (reg >= 0 && reg < RISCV_REG_COUNT);
}

static int reg_in_e(int used, int reg) {
  return !used || (reg >= 0 && reg < RISCV_E_REG_COUNT);
}

int riscv_inst_register_beyond_e(const RiscvInst *inst) {
  const RiscvOpInfo *info = inst ? riscv_op_info(inst->op) : NULL;
  const RiscvFormatSpec *spec;
  if (!info) {
    return -1;
  }
  spec = &FORMATS[info->format];
  if (info->format == RISCV_FMT_STACK) {
    return inst->rd > 6 ? RISCV_S2 : -1;
  }
  if (!reg_in_e(spec->uses_rd && !(info->fregs & RISCV_F_RD), inst->rd)) {
    return inst->rd;
  }
  if (!reg_in_e(spec->uses_rs1 && !(info->fregs & RISCV_F_RS1), inst->rs1)) {
    return inst->rs1;
  }
  return reg_in_e(spec->uses_rs2 && !(info->fregs & RISCV_F_RS2), inst->rs2)
             ? -1
             : inst->rs2;
}

static int64_t imm_max(const RiscvFormatSpec *spec, const RiscvOpInfo *info,
                       int xlen) {
  if (info->format != RISCV_FMT_SHIFT) {
    return spec->imm_max;
  }
  if (info == &OPS[RISCV_OP_SLLI_UW].info) {
    return 63;
  }
  return info->rv64_only ? 31 : xlen - 1;
}

static int operands_ok(int xlen, const RiscvOpInfo *info,
                       const RiscvInst *inst) {
  const RiscvFormatSpec *spec = &FORMATS[info->format];
  if (!reg_ok(spec->uses_rd, inst->rd) || !reg_ok(spec->uses_rs1, inst->rs1) ||
      !reg_ok(spec->uses_rs2, inst->rs2)) {
    return 0;
  }
  if (rm_format(info->format)) {
    if (!rm_valid(inst->csr)) {
      return 0;
    }
  } else if (spec->uses_csr && (inst->csr < 0 || inst->csr > 4095)) {
    return 0;
  }
  if (!spec->uses_imm) {
    return 1;
  }
  if (inst->imm < spec->imm_min || inst->imm > imm_max(spec, info, xlen)) {
    return 0;
  }
  return !spec->even || (inst->imm & 1) == 0;
}

static uint32_t bits(uint32_t value, int low, int width, int at) {
  return ((value >> low) & ((1u << width) - 1u)) << at;
}

static uint32_t pack_imm(RiscvFormat format, int64_t imm) {
  uint32_t v = (uint32_t)imm;
  switch (format) {
  case RISCV_FMT_I:
  case RISCV_FMT_SHIFT:
  case RISCV_FMT_LOAD:
  case RISCV_FMT_FLOAD:
    return bits(v, 0, 12, 20);
  case RISCV_FMT_S:
  case RISCV_FMT_FSTORE:
    return bits(v, 5, 7, 25) | bits(v, 0, 5, 7);
  case RISCV_FMT_FR4:
    return bits(v, 0, 5, 27);
  case RISCV_FMT_B:
    return bits(v, 12, 1, 31) | bits(v, 5, 6, 25) | bits(v, 1, 4, 8) |
           bits(v, 11, 1, 7);
  case RISCV_FMT_U:
    return bits(v, 0, 20, 12);
  case RISCV_FMT_J:
    return bits(v, 20, 1, 31) | bits(v, 1, 10, 21) | bits(v, 11, 1, 20) |
           bits(v, 12, 8, 12);
  case RISCV_FMT_CSR_IMM:
    return bits(v, 0, 5, 15);
  case RISCV_FMT_RBS:
    return bits(v, 0, 2, 30);
  case RISCV_FMT_RNUM:
    return bits(v, 0, 4, 20);
  case RISCV_FMT_AMO:
  case RISCV_FMT_LR:
    return bits(v, 0, 2, 25);
  default:
    return 0;
  }
}

static uint32_t pack_fields(RiscvFormat format, const RiscvFormatSpec *spec,
                            const RiscvInst *inst) {
  uint32_t w = 0;
  if (rm_format(format)) {
    w |= (uint32_t)inst->csr << 12;
    spec = &FORMATS[format == RISCV_FMT_FUNARY ? RISCV_FMT_FUNARYN
                                               : RISCV_FMT_FRN];
  }
  if (spec->uses_rd) {
    w |= (uint32_t)inst->rd << 7;
  }
  if (spec->uses_rs1) {
    w |= (uint32_t)inst->rs1 << 15;
  }
  if (spec->uses_rs2) {
    w |= (uint32_t)inst->rs2 << 20;
  }
  if (spec->uses_csr) {
    w |= (uint32_t)inst->csr << 20;
  }
  return w;
}

static int sixteen_only(RiscvFormat format) {
  return format == RISCV_FMT_STACK || format == RISCV_FMT_SPAIR ||
         format == RISCV_FMT_JT;
}

static uint32_t op_match(RiscvOp op, int xlen) {
  if (xlen == 64 && op == RISCV_OP_ZEXT_H) {
    return ENC(0x04, 4, OPC_OP_32);
  }
  if (xlen == 64 && op == RISCV_OP_REV8) {
    return ENC(0, 5, OPC_OP_IMM) | (0x6B8u << 20);
  }
  return OPS[op].match;
}

int riscv_encode(int xlen, const RiscvInst *inst, uint32_t *word) {
  const RiscvOpInfo *info;
  const RiscvFormatSpec *spec;
  uint32_t w;
  if (!inst || !word || (xlen != 32 && xlen != 64)) {
    return 0;
  }
  info = riscv_op_info(inst->op);
  if (!info || (info->rv64_only && xlen != 64) ||
      (rv32_only(inst->op) && xlen != 32) || sixteen_only(info->format)) {
    return 0;
  }
  if (!operands_ok(xlen, info, inst) ||
      (g_float_in_x && !riscv_inst_pairs_ok(xlen, inst))) {
    return 0;
  }
  spec = &FORMATS[info->format];
  w = op_match(inst->op, xlen) | pack_fields(info->format, spec, inst);
  if (spec->uses_imm) {
    w |= pack_imm(info->format, inst->imm);
  }
  *word = w;
  return 1;
}

int riscv_instruction_length(uint32_t first_parcel) {
  if ((first_parcel & 3u) != 3u) {
    return 2;
  }
  return ((first_parcel >> 2) & 7u) == 7u ? 0 : 4;
}

typedef enum {
  ISA_NAME_SUPPORTED = 0,
  ISA_NAME_IGNORED,
  ISA_NAME_UNSUPPORTED
} RiscvNameClass;

typedef struct {
  const char *name;
  RiscvExtSet bits;
  RiscvNameClass kind;
} RiscvNamedExt;

#define RISCV_EXT_G                                                            \
  (RISCV_EXT_I | RISCV_EXT_M | RISCV_EXT_ZMMUL | RISCV_EXT_A |                 \
   RISCV_EXT_ZAAMO | RISCV_EXT_ZALRSC | RISCV_EXT_F | RISCV_EXT_D |            \
   RISCV_EXT_ZICSR | RISCV_EXT_ZIFENCEI)

#define ZVE32X_BITS RISCV_EXT_ZVE32X
#define ZVE32F_BITS (ZVE32X_BITS | RISCV_EXT_ZVE32F)
#define ZVE64X_BITS (ZVE32X_BITS | RISCV_EXT_ZVE64X | RISCV_EXT_ZVL64B)
#define ZVE64F_BITS (ZVE32F_BITS | ZVE64X_BITS | RISCV_EXT_ZVE64F)
#define ZVE64D_BITS (ZVE64F_BITS | RISCV_EXT_ZVE64D)
#define V_BITS                                                                 \
  (ZVE64D_BITS | RISCV_EXT_V | RISCV_EXT_ZVL128B | RISCV_EXT_F | RISCV_EXT_D)
#define RISCV_EXT_ZKN                                                          \
  (RISCV_EXT_ZBKB | RISCV_EXT_ZBKC | RISCV_EXT_ZBKX | RISCV_EXT_ZKND |         \
   RISCV_EXT_ZKNE | RISCV_EXT_ZKNH)
#define RISCV_EXT_ZKS                                                          \
  (RISCV_EXT_ZBKB | RISCV_EXT_ZBKC | RISCV_EXT_ZBKX | RISCV_EXT_ZKSED |        \
   RISCV_EXT_ZKSH)

static const RiscvNamedExt MULTI_LETTER[] = {
    {"zicsr", RISCV_EXT_ZICSR, ISA_NAME_SUPPORTED},
    {"zifencei", RISCV_EXT_ZIFENCEI, ISA_NAME_SUPPORTED},
    {"zmmul", RISCV_EXT_ZMMUL, ISA_NAME_SUPPORTED},
    {"zaamo", RISCV_EXT_ZAAMO, ISA_NAME_SUPPORTED},
    {"zalrsc", RISCV_EXT_ZALRSC, ISA_NAME_SUPPORTED},
    {"zba", RISCV_EXT_ZBA, ISA_NAME_SUPPORTED},
    {"zbb", RISCV_EXT_ZBB, ISA_NAME_SUPPORTED},
    {"zbs", RISCV_EXT_ZBS, ISA_NAME_SUPPORTED},
    {"zbkb", RISCV_EXT_ZBKB, ISA_NAME_SUPPORTED},
    {"zbc", RISCV_EXT_ZBC, ISA_NAME_SUPPORTED},
    {"zbkc", RISCV_EXT_ZBKC, ISA_NAME_SUPPORTED},
    {"zbkx", RISCV_EXT_ZBKX, ISA_NAME_SUPPORTED},
    {"zknd", RISCV_EXT_ZKND, ISA_NAME_SUPPORTED},
    {"zkne", RISCV_EXT_ZKNE, ISA_NAME_SUPPORTED},
    {"zknh", RISCV_EXT_ZKNH, ISA_NAME_SUPPORTED},
    {"zksed", RISCV_EXT_ZKSED, ISA_NAME_SUPPORTED},
    {"zksh", RISCV_EXT_ZKSH, ISA_NAME_SUPPORTED},
    {"zkn", RISCV_EXT_ZKN, ISA_NAME_SUPPORTED},
    {"zks", RISCV_EXT_ZKS, ISA_NAME_SUPPORTED},
    {"zk", RISCV_EXT_ZKN, ISA_NAME_SUPPORTED},
    {"zkr", 0, ISA_NAME_IGNORED},
    {"zkt", 0, ISA_NAME_IGNORED},
    {"zicond", RISCV_EXT_ZICOND, ISA_NAME_SUPPORTED},
    {"zca", RISCV_EXT_C, ISA_NAME_SUPPORTED},
    {"zcb", RISCV_EXT_ZCB, ISA_NAME_SUPPORTED},
    {"zcd", RISCV_EXT_ZCD, ISA_NAME_SUPPORTED},
    {"zcf", RISCV_EXT_ZCF, ISA_NAME_SUPPORTED},
    {"zcmp", RISCV_EXT_ZCMP, ISA_NAME_SUPPORTED},
    {"zve32x", ZVE32X_BITS, ISA_NAME_SUPPORTED},
    {"zve32f", ZVE32F_BITS, ISA_NAME_SUPPORTED},
    {"zve64x", ZVE64X_BITS, ISA_NAME_SUPPORTED},
    {"zve64f", ZVE64F_BITS, ISA_NAME_SUPPORTED},
    {"zve64d", ZVE64D_BITS, ISA_NAME_SUPPORTED},
    {"zvl32b", 0, ISA_NAME_SUPPORTED},
    {"zvl64b", RISCV_EXT_ZVL64B, ISA_NAME_SUPPORTED},
    {"zvl128b", RISCV_EXT_ZVL128B, ISA_NAME_SUPPORTED},
    {"zvl256b", RISCV_EXT_ZVL256B, ISA_NAME_SUPPORTED},
    {"zvl512b", RISCV_EXT_ZVL512B, ISA_NAME_SUPPORTED},
    {"zvl1024b", RISCV_EXT_ZVL1024B, ISA_NAME_SUPPORTED},
    {"zicntr", 0, ISA_NAME_IGNORED},
    {"zihpm", 0, ISA_NAME_IGNORED},
    {"zihintpause", 0, ISA_NAME_IGNORED},
    {"zihintntl", 0, ISA_NAME_IGNORED},
    {"zicbom", 0, ISA_NAME_IGNORED},
    {"zicboz", 0, ISA_NAME_IGNORED},
    {"zicbop", 0, ISA_NAME_IGNORED},
    {"zawrs", 0, ISA_NAME_IGNORED},
    {"zimop", 0, ISA_NAME_IGNORED},
    {"zcmop", 0, ISA_NAME_IGNORED},

    {"zfhmin", RISCV_EXT_ZFHMIN, ISA_NAME_SUPPORTED},
    {"zfh", RISCV_EXT_ZFH, ISA_NAME_SUPPORTED},
    {"zfinx", RISCV_EXT_ZFINX, ISA_NAME_SUPPORTED},
    {"zdinx", RISCV_EXT_ZDINX | RISCV_EXT_ZFINX, ISA_NAME_SUPPORTED},
    {"zhinxmin", RISCV_EXT_ZHINXMIN | RISCV_EXT_ZFINX, ISA_NAME_SUPPORTED},
    {"zhinx", RISCV_EXT_ZHINX | RISCV_EXT_ZHINXMIN | RISCV_EXT_ZFINX,
     ISA_NAME_SUPPORTED},
    {"zfa", 0, ISA_NAME_UNSUPPORTED},
    {"zacas", 0, ISA_NAME_UNSUPPORTED},
    {"zabha", 0, ISA_NAME_UNSUPPORTED},
    {"ztso", 0, ISA_NAME_UNSUPPORTED},
    {"zcmt", RISCV_EXT_ZCMT, ISA_NAME_SUPPORTED},
};

static const RiscvNamedExt SINGLE_LETTER[] = {
    {"i", RISCV_EXT_I, ISA_NAME_SUPPORTED},
    {"e", RISCV_EXT_I | RISCV_EXT_E, ISA_NAME_SUPPORTED},
    {"g", RISCV_EXT_G, ISA_NAME_SUPPORTED},
    {"m", RISCV_EXT_M | RISCV_EXT_ZMMUL, ISA_NAME_SUPPORTED},
    {"a", RISCV_EXT_A | RISCV_EXT_ZAAMO | RISCV_EXT_ZALRSC,
     ISA_NAME_SUPPORTED},
    {"f", RISCV_EXT_F, ISA_NAME_SUPPORTED},
    {"d", RISCV_EXT_D, ISA_NAME_SUPPORTED},
    {"c", RISCV_EXT_C, ISA_NAME_SUPPORTED},
    {"b", RISCV_EXT_ZBA | RISCV_EXT_ZBB | RISCV_EXT_ZBS, ISA_NAME_SUPPORTED},
    {"q", 0, ISA_NAME_UNSUPPORTED},
    {"v", V_BITS, ISA_NAME_SUPPORTED},
    {"h", 0, ISA_NAME_UNSUPPORTED},
    {"p", 0, ISA_NAME_UNSUPPORTED},
};

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

const char *riscv_extension_name(RiscvExtSet bit) {
  int i;
  for (i = 0; bit && i < COUNT(SINGLE_LETTER); i++) {
    if ((SINGLE_LETTER[i].bits &
         ~(RiscvExtSet)(RISCV_EXT_ZMMUL | RISCV_EXT_ZAAMO |
                        RISCV_EXT_ZALRSC)) == bit) {
      return SINGLE_LETTER[i].name;
    }
  }
  for (i = 0; bit && i < COUNT(MULTI_LETTER); i++) {
    if (MULTI_LETTER[i].bits == bit) {
      return MULTI_LETTER[i].name;
    }
  }
  return NULL;
}

RiscvExtSet riscv_isa_implied(RiscvExtSet extensions) {
  if (extensions & RISCV_EXT_M) {
    extensions |= RISCV_EXT_ZMMUL;
  }
  if (extensions & RISCV_EXT_A) {
    extensions |= RISCV_EXT_ZAAMO | RISCV_EXT_ZALRSC;
  }
  if (extensions & RISCV_EXT_ZFH) {
    extensions |= RISCV_EXT_ZFHMIN;
  }
  return extensions;
}

int riscv_isa_min_vlen(RiscvExtSet extensions) {
  int vlen = 1024;
  unsigned bit = RISCV_EXT_ZVL1024B;
  if (!(extensions & RISCV_EXT_VECTOR)) {
    return 0;
  }
  while (bit >= RISCV_EXT_ZVL64B && !(extensions & bit)) {
    bit >>= 1;
    vlen /= 2;
  }
  return vlen;
}

#define ISA_TEXT_MAX 256

typedef struct {
  RiscvExtSet ext;
  int c_letter;
  int zvl_named;
  const char *unsupported;
  size_t unsupported_length;
  const char *unknown;
  size_t unknown_length;
} RiscvIsaScan;

static int is_digit(char c) { return c >= '0' && c <= '9'; }

static int is_lower(char c) { return c >= 'a' && c <= 'z'; }

static int is_multi_start(char c) { return c == 'z' || c == 's' || c == 'x'; }

static const char *skip_digits(const char *p) {
  while (is_digit(*p)) {
    p++;
  }
  return p;
}

static const char *skip_version(const char *p) {
  if (!is_digit(*p)) {
    return p;
  }
  p = skip_digits(p);
  if (*p == 'p' && is_digit(p[1])) {
    p = skip_digits(p + 1);
  }
  return p;
}

static void note_name(RiscvIsaScan *scan, RiscvNameClass kind, const char *at,
                      size_t length) {
  if (kind == ISA_NAME_UNSUPPORTED && !scan->unsupported) {
    scan->unsupported = at;
    scan->unsupported_length = length;
  }
}

static int single_letter(const char *p, RiscvIsaScan *scan) {
  int i;
  for (i = 0; i < COUNT(SINGLE_LETTER); i++) {
    if (SINGLE_LETTER[i].name[0] == *p) {
      scan->ext |= SINGLE_LETTER[i].bits;
      scan->c_letter |= *p == 'c';
      note_name(scan, SINGLE_LETTER[i].kind, p, 1);
      return 1;
    }
  }
  return 0;
}

static RiscvNameClass prefix_class(const char *name, size_t len) {
  if (len > 3 && strncmp(name, "zvl", 3) == 0) {
    return ISA_NAME_SUPPORTED;
  }
  if (len > 3 && strncmp(name, "zve", 3) == 0) {
    return ISA_NAME_SUPPORTED;
  }
  if (name[0] == 's') {
    return ISA_NAME_IGNORED;
  }
  if (name[0] == 'x' || (len > 2 && name[1] == 'v')) {
    return ISA_NAME_UNSUPPORTED;
  }
  return ISA_NAME_SUPPORTED;
}

static void multi_letter(const char *name, size_t len, RiscvIsaScan *scan) {
  RiscvNameClass kind = prefix_class(name, len);
  int i;
  if (kind != ISA_NAME_SUPPORTED) {
    note_name(scan, kind, name, len);
    return;
  }
  for (i = 0; i < COUNT(MULTI_LETTER); i++) {
    if (strlen(MULTI_LETTER[i].name) == len &&
        strncmp(MULTI_LETTER[i].name, name, len) == 0) {
      scan->ext |= MULTI_LETTER[i].bits;
      scan->zvl_named |= strncmp(name, "zvl", 3) == 0;
      note_name(scan, MULTI_LETTER[i].kind, name, len);
      return;
    }
  }
  if (!scan->unknown) {
    scan->unknown = name;
    scan->unknown_length = len;
  }
}

static const char *parse_letters(const char *p, RiscvIsaScan *scan) {
  const char *start = p;
  while (*p && *p != '_' && !is_multi_start(*p)) {
    if (*p == 'i' || *p == 'e' || *p == 'g' || !single_letter(p, scan)) {
      return NULL;
    }
    p = skip_version(p + 1);
  }
  return p == start ? NULL : p;
}

static const char *parse_multi_letter(const char *p, RiscvIsaScan *scan) {
  const char *start = p;
  while (is_lower(*p)) {
    p++;
  }
  if (p - start > 2 && start[0] == 'z' && start[1] == 'v') {
    while (is_lower(*p) || is_digit(*p)) {
      p++;
    }
  }
  if (p - start < 2) {
    return NULL;
  }
  multi_letter(start, (size_t)(p - start), scan);
  p = skip_version(p);
  return *p == '_' || *p == '\0' ? p : NULL;
}

static const char *parse_base(const char *p, RiscvIsaScan *scan) {
  if (*p != 'i' && *p != 'e' && *p != 'g') {
    return NULL;
  }
  single_letter(p, scan);
  p = skip_version(p + 1);
  if (*p && *p != '_' && !is_multi_start(*p)) {
    p = parse_letters(p, scan);
  }
  return p;
}

static const char *parse_rest(const char *p, RiscvIsaScan *scan) {
  while (p && *p) {
    if (*p == '_') {
      p++;
      if (*p == '\0' || *p == '_') {
        return NULL;
      }
    }
    p = is_multi_start(*p) ? parse_multi_letter(p, scan)
                           : parse_letters(p, scan);
  }
  return p;
}

static void isa_imply_zvl(RiscvIsaScan *scan) {
  unsigned bit;
  for (bit = RISCV_EXT_ZVL1024B; bit > RISCV_EXT_ZVL64B; bit >>= 1) {
    if (scan->ext & bit) {
      scan->ext |= bit >> 1;
    }
  }
}

static void isa_imply(int xlen, RiscvIsaScan *scan) {
  isa_imply_zvl(scan);
  if (!scan->c_letter) {
    return;
  }
  if (scan->ext & RISCV_EXT_D) {
    scan->ext |= RISCV_EXT_ZCD;
  }
  if ((scan->ext & RISCV_EXT_F) && xlen == 32) {
    scan->ext |= RISCV_EXT_ZCF;
  }
}

static int isa_lower(const char *text, char *out) {
  size_t i;
  for (i = 0; text[i]; i++) {
    if (i + 1 >= ISA_TEXT_MAX) {
      return 0;
    }
    out[i] = text[i] >= 'A' && text[i] <= 'Z' ? (char)(text[i] - 'A' + 'a')
                                              : text[i];
  }
  out[i] = '\0';
  return 1;
}

static int isa_scan(const char *text, char *lower, RiscvIsa *isa,
                    RiscvIsaScan *scan) {
  int xlen;
  const char *p;
  memset(scan, 0, sizeof(*scan));
  if (!text || !isa || !isa_lower(text, lower)) {
    return 0;
  }
  if (strncmp(lower, "rv32", 4) == 0) {
    xlen = 32;
  } else if (strncmp(lower, "rv64", 4) == 0) {
    xlen = 64;
  } else {
    return 0;
  }
  p = parse_rest(parse_base(lower + 4, scan), scan);
  if (!p) {
    return 0;
  }
  isa_imply(xlen, scan);
  isa->xlen = xlen;
  isa->extensions = scan->ext;
  return 1;
}

int riscv_isa_parse(const char *text, RiscvIsa *isa) {
  char lower[ISA_TEXT_MAX];
  RiscvIsaScan scan;
  return isa_scan(text, lower, isa, &scan) && !scan.unknown;
}

static int isa_reject(char *error, size_t size, const char *message,
                      const char *name, size_t length) {
  if (error && size) {
    snprintf(error, size, message, (int)length, name);
  }
  return 0;
}

static int isa_float_rules(const char *text, const RiscvIsa *parsed,
                           char *error, size_t error_size) {
  if ((parsed->extensions & RISCV_EXT_E) &&
      (parsed->extensions & RISCV_EXT_F)) {
    return isa_reject(error, error_size,
                      "'%.*s' is RV32E with F; the RISC-V backend has F on "
                      "the I base only",
                      text, strlen(text));
  }
  if ((parsed->extensions & RISCV_EXT_D) &&
      !(parsed->extensions & RISCV_EXT_F)) {
    return isa_reject(error, error_size,
                      "'%.*s' names d without f, which D extends",
                      text, strlen(text));
  }
  if ((parsed->extensions & RISCV_EXT_E) &&
      (parsed->extensions & RISCV_EXT_ZFINX)) {
    return isa_reject(error, error_size,
                      "'%.*s' is an E base with zfinx; the RISC-V backend "
                      "has zfinx on the I base only",
                      text, strlen(text));
  }
  if ((parsed->extensions & RISCV_EXT_ZFINX) &&
      (parsed->extensions & RISCV_EXT_F)) {
    return isa_reject(error, error_size,
                      "'%.*s' names f and zfinx; floating point lives in "
                      "the f registers or in the x registers, not both",
                      text, strlen(text));
  }
  if ((parsed->extensions & (RISCV_EXT_ZFH | RISCV_EXT_ZFHMIN)) &&
      !(parsed->extensions & RISCV_EXT_F)) {
    return isa_reject(error, error_size,
                      "'%.*s' names zfh or zfhmin without f, which they "
                      "extend",
                      text, strlen(text));
  }
  return 1;
}

static int isa_compressed_rules(const char *text, const RiscvIsa *parsed,
                                char *error, size_t error_size) {
  RiscvExtSet ext = parsed->extensions;
  if ((ext & (RISCV_EXT_ZCB | RISCV_EXT_ZCMP | RISCV_EXT_ZCD |
              RISCV_EXT_ZCF | RISCV_EXT_ZCMT)) &&
      !(ext & RISCV_EXT_C)) {
    return isa_reject(error, error_size,
                      "'%.*s' names zcb, zcd, zcf, zcmp or zcmt without c "
                      "(or zca), which they extend",
                      text, strlen(text));
  }
  if (((ext & RISCV_EXT_ZCD) && !(ext & RISCV_EXT_D)) ||
      ((ext & RISCV_EXT_ZCF) && !(ext & RISCV_EXT_F))) {
    return isa_reject(error, error_size,
                      "'%.*s' names zcd without d or zcf without f; they "
                      "compress the loads and stores of those extensions",
                      text, strlen(text));
  }
  if ((ext & RISCV_EXT_ZCF) && parsed->xlen != 32) {
    return isa_reject(error, error_size,
                      "'%.*s' names zcf, which exists on RV32 only",
                      text, strlen(text));
  }
  if ((ext & RISCV_EXT_ZCMT) && (ext & RISCV_EXT_ZCD)) {
    return isa_reject(error, error_size,
                      "'%.*s' has zcmt and zcd, which share encodings; c "
                      "with d brings zcd, so write zca instead of c",
                      text, strlen(text));
  }
  if ((ext & RISCV_EXT_ZCMP) && (ext & RISCV_EXT_ZCD)) {
    return isa_reject(error, error_size,
                      "'%.*s' has zcmp and zcd, which share encodings; c "
                      "with d brings zcd, so write zca instead of c",
                      text, strlen(text));
  }
  return 1;
}

static int isa_vector_rules(const char *text, const RiscvIsaScan *scan,
                            char *error, size_t error_size) {
  RiscvExtSet ext = scan->ext;
  if (scan->zvl_named && !(ext & RISCV_EXT_VECTOR)) {
    return isa_reject(error, error_size,
                      "'%.*s' names a zvl*b extension without v or a zve* "
                      "extension; zvl*b only sets the least VLEN of those",
                      text, strlen(text));
  }
  if ((ext & RISCV_EXT_ZVE64D) && !(ext & RISCV_EXT_D)) {
    return isa_reject(error, error_size,
                      "'%.*s' names zve64d without d, which it requires",
                      text, strlen(text));
  }
  if ((ext & RISCV_EXT_ZVE32F) && !(ext & RISCV_EXT_F)) {
    return isa_reject(error, error_size,
                      "'%.*s' names zve32f or zve64f without f, which they "
                      "require",
                      text, strlen(text));
  }
  return 1;
}

static int isa_name_rules(const char *text, const RiscvIsaScan *scan,
                          char *error, size_t error_size) {
  if (scan->unknown) {
    return isa_reject(error, error_size,
                      "'%.*s' is not a RISC-V extension the compiler knows",
                      scan->unknown, scan->unknown_length);
  }
  if (scan->unsupported) {
    return isa_reject(error, error_size,
                      "the RISC-V backend does not support the '%.*s' "
                      "extension yet; it supports i, e, g, m, a, f, d, c, "
                      "b, v, zicsr, zifencei, zmmul, zaamo, zalrsc, zba, "
                      "zbb, zbs, zbkb, zbc, zbkc, zbkx, zk, zkn, zknd, zkne, "
                      "zknh, zks, zksed, zksh, zicond, zca, zcb, zcd, zcf, "
                      "zcmp, zcmt, zfh, zfhmin, zfinx, zdinx, zhinxmin, "
                      "zhinx, zve32x, zve32f, zve64x, zve64f, zve64d and "
                      "zvl32b to zvl1024b",
                      scan->unsupported, scan->unsupported_length);
  }
  (void)text;
  return 1;
}

int riscv_isa_parse_supported(const char *text, RiscvIsa *isa, char *error,
                              size_t error_size) {
  char lower[ISA_TEXT_MAX];
  RiscvIsaScan scan;
  RiscvIsa parsed;
  if (!isa_scan(text, lower, &parsed, &scan)) {
    return isa_reject(error, error_size,
                      "'%.*s' is not an ISA string; write rv32 or rv64, the "
                      "base i, e or g, any single-letter extensions and then "
                      "multi-letter ones separated by underscores, e.g. "
                      "rv32imac_zba_zbb",
                      text ? text : "", text ? strlen(text) : 0);
  }
  if (!isa_name_rules(text, &scan, error, error_size) ||
      !isa_float_rules(text, &parsed, error, error_size) ||
      !isa_vector_rules(text, &scan, error, error_size) ||
      !isa_compressed_rules(text, &parsed, error, error_size)) {
    return 0;
  }
  parsed.extensions |= RISCV_EXT_ZICSR | RISCV_EXT_ZIFENCEI;
  *isa = parsed;
  return 1;
}

static size_t isa_put(char *buffer, size_t size, size_t used,
                      const char *text) {
  if (used < size) {
    used += (size_t)snprintf(buffer + used, size - used, "%s", text);
  }
  return used;
}

static unsigned isa_letter_c(const RiscvIsa *isa) {
  RiscvExtSet ext = isa->extensions;
  RiscvExtSet want = RISCV_EXT_C;
  if (ext & RISCV_EXT_D) {
    want |= RISCV_EXT_ZCD;
  }
  if ((ext & RISCV_EXT_F) && isa->xlen == 32) {
    want |= RISCV_EXT_ZCF;
  }
  return (ext & RISCV_EXT_C) && (ext & want) == want ? want : 0;
}

static RiscvExtSet isa_vector_cover(RiscvExtSet ext) {
  RiscvExtSet cover = 0;
  unsigned bit;
  int i;
  if (ext & RISCV_EXT_V) {
    cover |= V_BITS & ~(RiscvExtSet)(RISCV_EXT_F | RISCV_EXT_D);
  }
  for (i = 0; i < COUNT(MULTI_LETTER); i++) {
    RiscvExtSet b = MULTI_LETTER[i].bits;
    unsigned own = b & RISCV_EXT_VECTOR;
    while (own & (own - 1u)) {
      own &= own - 1u;
    }
    if (own && (ext & b) == b) {
      cover |= b & ~own;
    }
  }
  for (bit = RISCV_EXT_ZVL1024B; bit > RISCV_EXT_ZVL64B; bit >>= 1) {
    if (ext & bit) {
      cover |= (bit - 1u) & RISCV_EXT_ZVL;
      break;
    }
  }
  return cover;
}

static unsigned isa_letters_cover(const RiscvIsa *isa) {
  RiscvExtSet ext = isa->extensions;
  RiscvExtSet cover = isa_letter_c(isa);
  if (ext & RISCV_EXT_M) {
    cover |= RISCV_EXT_ZMMUL;
  }
  if (ext & RISCV_EXT_A) {
    cover |= RISCV_EXT_ZAAMO | RISCV_EXT_ZALRSC;
  }
  return cover | isa_vector_cover(ext);
}

int riscv_isa_format(const RiscvIsa *isa, char *buffer, size_t size) {
  static const char *const letters[] = {"i", "m", "a", "f", "d"};
  static const unsigned letter_bits[] = {RISCV_EXT_I, RISCV_EXT_M,
                                         RISCV_EXT_A, RISCV_EXT_F,
                                         RISCV_EXT_D};
  RiscvExtSet cover;
  size_t used;
  int i;
  if (!isa || !buffer || !size) {
    return -1;
  }
  cover = isa_letters_cover(isa);
  used = (size_t)snprintf(buffer, size, "rv%d", isa->xlen);
  for (i = 0; i < COUNT(letters); i++) {
    if (isa->extensions & letter_bits[i]) {
      used = isa_put(buffer, size, used,
                     letter_bits[i] == RISCV_EXT_I &&
                             (isa->extensions & RISCV_EXT_E)
                         ? "e"
                         : letters[i]);
    }
  }
  if (cover & RISCV_EXT_C) {
    used = isa_put(buffer, size, used, "c");
  }
  if (isa->extensions & RISCV_EXT_V) {
    used = isa_put(buffer, size, used, "v");
  }
  for (i = 0; i < COUNT(MULTI_LETTER); i++) {
    RiscvExtSet b = MULTI_LETTER[i].bits;
    if (b && b != RISCV_EXT_ZKN && b != RISCV_EXT_ZKS &&
        (isa->extensions & b) == b && (cover & b) != b) {
      used = isa_put(buffer, size, used, "_");
      used = isa_put(buffer, size, used, MULTI_LETTER[i].name);
    }
  }
  return used < size ? (int)used : -1;
}

int riscv_encode_isa(const RiscvIsa *isa, const RiscvInst *inst,
                     uint32_t *word) {
  return isa && inst && riscv_op_available(isa, inst->op) &&
         riscv_encode(isa->xlen, inst, word);
}

typedef enum {
  RVC_ADDI4SPN = 0,
  RVC_LOAD_W,
  RVC_LOAD_D,
  RVC_STORE_W,
  RVC_STORE_D,
  RVC_NOP,
  RVC_ADDI,
  RVC_JUMP,
  RVC_ADDIW,
  RVC_LI,
  RVC_ADDI16SP,
  RVC_LUI,
  RVC_SHIFT_RIGHT,
  RVC_ANDI,
  RVC_ARITH,
  RVC_BRANCH,
  RVC_SLLI,
  RVC_LOAD_WSP,
  RVC_LOAD_DSP,
  RVC_JR,
  RVC_MV,
  RVC_EBREAK,
  RVC_ADD,
  RVC_STORE_WSP,
  RVC_STORE_DSP,
  RVC_BYTE,
  RVC_HALF,
  RVC_UNARY,
  RVC_STACK,
  RVC_SPAIR,
  RVC_TABLE
} RvcKind;

typedef struct {
  const char *name;
  RiscvOp op;
  RvcKind kind;
  int xlen;
  RiscvExtSet ext;
  RiscvExtSet need;
  uint16_t match;
  uint16_t mask;
  int64_t fixed;
} RvcForm;

#define RVC(n, o, k, x, e, nd, m, mk, f)                                       \
  {n, RISCV_OP_##o, RVC_##k, x, RISCV_EXT_##e, nd, m, mk, f}

static const RvcForm RVC_FORMS[] = {
    RVC("c.nop", ADDI, NOP, 0, C, 0, 0x0001, 0xFFFF, 0),
    RVC("c.addi4spn", ADDI, ADDI4SPN, 0, C, 0, 0x0000, 0xE003, 0),
    RVC("c.addi16sp", ADDI, ADDI16SP, 0, C, 0, 0x6101, 0xEF83, 0),
    RVC("c.addi", ADDI, ADDI, 0, C, 0, 0x0001, 0xE003, 0),
    RVC("c.li", ADDI, LI, 0, C, 0, 0x4001, 0xE003, 0),
    RVC("c.lw", LW, LOAD_W, 0, C, 0, 0x4000, 0xE003, 0),
    RVC("c.ld", LD, LOAD_D, 64, C, 0, 0x6000, 0xE003, 0),
    RVC("c.sw", SW, STORE_W, 0, C, 0, 0xC000, 0xE003, 0),
    RVC("c.sd", SD, STORE_D, 64, C, 0, 0xE000, 0xE003, 0),
    RVC("c.jal", JAL, JUMP, 32, C, 0, 0x2001, 0xE003, RISCV_RA),
    RVC("c.j", JAL, JUMP, 0, C, 0, 0xA001, 0xE003, RISCV_ZERO),
    RVC("c.addiw", ADDIW, ADDIW, 64, C, 0, 0x2001, 0xE003, 0),
    RVC("c.lui", LUI, LUI, 0, C, 0, 0x6001, 0xE003, 0),
    RVC("c.srli", SRLI, SHIFT_RIGHT, 0, C, 0, 0x8001, 0xEC03, 0),
    RVC("c.srai", SRAI, SHIFT_RIGHT, 0, C, 0, 0x8401, 0xEC03, 0),
    RVC("c.andi", ANDI, ANDI, 0, C, 0, 0x8801, 0xEC03, 0),
    RVC("c.sub", SUB, ARITH, 0, C, 0, 0x8C01, 0xFC63, 0),
    RVC("c.xor", XOR, ARITH, 0, C, 0, 0x8C21, 0xFC63, 0),
    RVC("c.or", OR, ARITH, 0, C, 0, 0x8C41, 0xFC63, 0),
    RVC("c.and", AND, ARITH, 0, C, 0, 0x8C61, 0xFC63, 0),
    RVC("c.subw", SUBW, ARITH, 64, C, 0, 0x9C01, 0xFC63, 0),
    RVC("c.addw", ADDW, ARITH, 64, C, 0, 0x9C21, 0xFC63, 0),
    RVC("c.beqz", BEQ, BRANCH, 0, C, 0, 0xC001, 0xE003, 0),
    RVC("c.bnez", BNE, BRANCH, 0, C, 0, 0xE001, 0xE003, 0),
    RVC("c.slli", SLLI, SLLI, 0, C, 0, 0x0002, 0xE003, 0),
    RVC("c.lwsp", LW, LOAD_WSP, 0, C, 0, 0x4002, 0xE003, 0),
    RVC("c.ldsp", LD, LOAD_DSP, 64, C, 0, 0x6002, 0xE003, 0),
    RVC("c.jr", JALR, JR, 0, C, 0, 0x8002, 0xF07F, RISCV_ZERO),
    RVC("c.jalr", JALR, JR, 0, C, 0, 0x9002, 0xF07F, RISCV_RA),
    RVC("c.mv", ADD, MV, 0, C, 0, 0x8002, 0xF003, 0),
    RVC("c.ebreak", EBREAK, EBREAK, 0, C, 0, 0x9002, 0xFFFF, 0),
    RVC("c.add", ADD, ADD, 0, C, 0, 0x9002, 0xF003, 0),
    RVC("c.swsp", SW, STORE_WSP, 0, C, 0, 0xC002, 0xE003, 0),
    RVC("c.sdsp", SD, STORE_DSP, 64, C, 0, 0xE002, 0xE003, 0),
    RVC("c.fld", FLD, LOAD_D, 0, C, RISCV_EXT_ZCD, 0x2000, 0xE003, 0),
    RVC("c.fsd", FSD, STORE_D, 0, C, RISCV_EXT_ZCD, 0xA000, 0xE003, 0),
    RVC("c.fldsp", FLD, LOAD_DSP, 0, C, RISCV_EXT_ZCD, 0x2002, 0xE003, 0),
    RVC("c.fsdsp", FSD, STORE_DSP, 0, C, RISCV_EXT_ZCD, 0xA002, 0xE003, 0),
    RVC("c.lbu", LBU, BYTE, 0, ZCB, 0, 0x8000, 0xFC03, 0),
    RVC("c.lhu", LHU, HALF, 0, ZCB, 0, 0x8400, 0xFC43, 0),
    RVC("c.lh", LH, HALF, 0, ZCB, 0, 0x8440, 0xFC43, 0),
    RVC("c.sb", SB, BYTE, 0, ZCB, 0, 0x8800, 0xFC03, 0),
    RVC("c.sh", SH, HALF, 0, ZCB, 0, 0x8C00, 0xFC43, 0),
    RVC("c.zext.b", ANDI, UNARY, 0, ZCB, 0, 0x9C61, 0xFC7F, 255),
    RVC("c.sext.b", SEXT_B, UNARY, 0, ZCB, RISCV_EXT_ZBB, 0x9C65, 0xFC7F, 0),
    RVC("c.zext.h", ZEXT_H, UNARY, 0, ZCB, RISCV_EXT_ZBB, 0x9C69, 0xFC7F, 0),
    RVC("c.sext.h", SEXT_H, UNARY, 0, ZCB, RISCV_EXT_ZBB, 0x9C6D, 0xFC7F, 0),
    RVC("c.zext.w", ADD_UW, UNARY, 64, ZCB, RISCV_EXT_ZBA, 0x9C71, 0xFC7F, 0),
    RVC("c.not", XORI, UNARY, 0, ZCB, 0, 0x9C75, 0xFC7F, -1),
    RVC("c.mul", MUL, ARITH, 0, ZCB, RISCV_EXT_ZMMUL, 0x9C41, 0xFC63, 0),
    RVC("cm.push", CM_PUSH, STACK, 0, ZCMP, 0, 0xB802, 0xFF03, 0),
    RVC("cm.pop", CM_POP, STACK, 0, ZCMP, 0, 0xBA02, 0xFF03, 0),
    RVC("cm.popretz", CM_POPRETZ, STACK, 0, ZCMP, 0, 0xBC02, 0xFF03, 0),
    RVC("cm.popret", CM_POPRET, STACK, 0, ZCMP, 0, 0xBE02, 0xFF03, 0),
    RVC("cm.mvsa01", CM_MVSA01, SPAIR, 0, ZCMP, 0, 0xAC22, 0xFC63, 0),
    RVC("cm.mva01s", CM_MVA01S, SPAIR, 0, ZCMP, 0, 0xAC62, 0xFC63, 0),
    RVC("cm.jt", CM_JT, TABLE, 0, ZCMT, 0, 0xA002, 0xFC03, 0),
    RVC("cm.jalt", CM_JALT, TABLE, 0, ZCMT, 0, 0xA002, 0xFC03, 0),
};

static int rvc_creg(int reg) { return reg >= 8 && reg <= 15; }

static uint32_t rvc_prime(int reg) { return (uint32_t)(reg - 8); }

static int rvc_in(int64_t value, int64_t low, int64_t high, int64_t step) {
  return value >= low && value <= high && value % step == 0;
}

static uint32_t rvc_ci_imm(int64_t imm) {
  return bits((uint32_t)imm, 5, 1, 12) | bits((uint32_t)imm, 0, 5, 2);
}

static uint32_t rvc_cj_imm(int64_t imm) {
  uint32_t v = (uint32_t)imm;
  return bits(v, 11, 1, 12) | bits(v, 4, 1, 11) | bits(v, 8, 2, 9) |
         bits(v, 10, 1, 8) | bits(v, 6, 1, 7) | bits(v, 7, 1, 6) |
         bits(v, 1, 3, 3) | bits(v, 5, 1, 2);
}

static uint32_t rvc_cb_imm(int64_t imm) {
  uint32_t v = (uint32_t)imm;
  return bits(v, 8, 1, 12) | bits(v, 3, 2, 10) | bits(v, 6, 2, 5) |
         bits(v, 1, 2, 3) | bits(v, 5, 1, 2);
}

static int rvc_mem_word(const RvcForm *f, const RiscvInst *x, int reg,
                        uint32_t *out) {
  uint32_t u = (uint32_t)x->imm;
  if (!rvc_creg(reg) || !rvc_creg(x->rs1)) {
    return 0;
  }
  if (f->kind == RVC_LOAD_W || f->kind == RVC_STORE_W) {
    if (!rvc_in(x->imm, 0, 124, 4)) {
      return 0;
    }
    *out = bits(u, 3, 3, 10) | bits(u, 2, 1, 6) | bits(u, 6, 1, 5);
  } else {
    if (!rvc_in(x->imm, 0, 248, 8)) {
      return 0;
    }
    *out = bits(u, 3, 3, 10) | bits(u, 6, 2, 5);
  }
  *out |= rvc_prime(x->rs1) << 7 | rvc_prime(reg) << 2;
  return 1;
}

static int rvc_mem_sp(const RvcForm *f, const RiscvInst *x, uint32_t *out) {
  uint32_t u = (uint32_t)x->imm;
  int word = f->kind == RVC_LOAD_WSP || f->kind == RVC_STORE_WSP;
  int store = f->kind == RVC_STORE_WSP || f->kind == RVC_STORE_DSP;
  if (x->rs1 != RISCV_SP ||
      (!store && x->rd == RISCV_ZERO && x->op != RISCV_OP_FLD) ||
      !rvc_in(x->imm, 0, word ? 252 : 504, word ? 4 : 8)) {
    return 0;
  }
  if (store) {
    *out = (word ? bits(u, 2, 4, 9) | bits(u, 6, 2, 7)
                 : bits(u, 3, 3, 10) | bits(u, 6, 3, 7)) |
           (uint32_t)x->rs2 << 2;
  } else {
    *out = bits(u, 5, 1, 12) | (uint32_t)x->rd << 7 |
           (word ? bits(u, 2, 3, 4) | bits(u, 6, 2, 2)
                 : bits(u, 3, 2, 5) | bits(u, 6, 3, 2));
  }
  return 1;
}

static int rvc_small(int64_t imm) { return imm >= -32 && imm <= 31; }

static int64_t rvc_lui_field(int64_t imm) {
  int64_t v = imm & 0xFFFFF;
  return v >= 0x80000 ? v - 0x100000 : v;
}

static int rvc_immediates(const RvcForm *f, int xlen, const RiscvInst *x,
                          uint32_t *out) {
  int same = x->rd == x->rs1;
  int64_t lui = rvc_lui_field(x->imm);
  switch (f->kind) {
  case RVC_NOP:
    *out = 0;
    return x->rd == 0 && x->rs1 == 0 && x->imm == 0;
  case RVC_ADDI:
    *out = (uint32_t)x->rd << 7 | rvc_ci_imm(x->imm);
    return same && x->rd != 0 && x->imm != 0 && rvc_small(x->imm);
  case RVC_ADDIW:
    *out = (uint32_t)x->rd << 7 | rvc_ci_imm(x->imm);
    return same && x->rd != 0 && rvc_small(x->imm);
  case RVC_LI:
    *out = (uint32_t)x->rd << 7 | rvc_ci_imm(x->imm);
    return x->rd != 0 && x->rs1 == 0 && rvc_small(x->imm);
  case RVC_ADDI16SP:
    *out = bits((uint32_t)x->imm, 9, 1, 12) | bits((uint32_t)x->imm, 4, 1, 6) |
           bits((uint32_t)x->imm, 6, 1, 5) | bits((uint32_t)x->imm, 7, 2, 3) |
           bits((uint32_t)x->imm, 5, 1, 2);
    return x->rd == RISCV_SP && same && x->imm != 0 &&
           rvc_in(x->imm, -512, 496, 16);
  case RVC_LUI:
    *out = (uint32_t)x->rd << 7 | rvc_ci_imm(lui);
    return x->rd != 0 && x->rd != RISCV_SP && lui != 0 && rvc_small(lui);
  case RVC_ADDI4SPN:
    *out = bits((uint32_t)x->imm, 4, 2, 11) | bits((uint32_t)x->imm, 6, 4, 7) |
           bits((uint32_t)x->imm, 2, 1, 6) | bits((uint32_t)x->imm, 3, 1, 5) |
           rvc_prime(x->rd) << 2;
    return rvc_creg(x->rd) && x->rs1 == RISCV_SP && rvc_in(x->imm, 4, 1020, 4);
  default:
    *out = (uint32_t)(xlen == 64 ? 63 : 31);
    return 0;
  }
}

static int rvc_shifts(const RvcForm *f, int xlen, const RiscvInst *x,
                      uint32_t *out) {
  int64_t top = xlen == 64 ? 63 : 31;
  int same = x->rd == x->rs1;
  if (x->imm < 1 || x->imm > top || !same) {
    return 0;
  }
  if (f->kind == RVC_SLLI) {
    *out = (uint32_t)x->rd << 7 | rvc_ci_imm(x->imm);
    return x->rd != 0;
  }
  *out = rvc_prime(x->rd) << 7 | rvc_ci_imm(x->imm);
  return rvc_creg(x->rd);
}

static int rvc_registers(const RvcForm *f, const RiscvInst *x, uint32_t *out) {
  int same = x->rd == x->rs1;
  switch (f->kind) {
  case RVC_ANDI:
    *out = rvc_prime(x->rd) << 7 | rvc_ci_imm(x->imm);
    return same && rvc_creg(x->rd) && rvc_small(x->imm);
  case RVC_ARITH:
    *out = rvc_prime(x->rd) << 7 | rvc_prime(x->rs2) << 2;
    return same && rvc_creg(x->rd) && rvc_creg(x->rs2);
  case RVC_JR:
    *out = (uint32_t)x->rs1 << 7;
    return x->rd == f->fixed && x->rs1 != 0 && x->imm == 0;
  case RVC_MV:
    *out = (uint32_t)x->rd << 7 | (uint32_t)x->rs2 << 2;
    return x->rd != 0 && x->rs1 == 0 && x->rs2 != 0;
  case RVC_ADD:
    *out = (uint32_t)x->rd << 7 | (uint32_t)x->rs2 << 2;
    return same && x->rd != 0 && x->rs2 != 0;
  case RVC_EBREAK:
    *out = 0;
    return 1;
  case RVC_UNARY:
    *out = rvc_prime(x->rd) << 7;
    return same && rvc_creg(x->rd) && x->rs2 == 0 && x->imm == f->fixed;
  default:
    return 0;
  }
}

static int rvc_control(const RvcForm *f, const RiscvInst *x, uint32_t *out) {
  if (f->kind == RVC_JUMP) {
    *out = rvc_cj_imm(x->imm);
    return x->rd == f->fixed && rvc_in(x->imm, -2048, 2046, 2);
  }
  *out = rvc_prime(x->rs1) << 7 | rvc_cb_imm(x->imm);
  return rvc_creg(x->rs1) && x->rs2 == 0 && rvc_in(x->imm, -256, 254, 2);
}

static int rvc_zcb_memory(const RvcForm *f, const RiscvInst *x,
                          uint32_t *out) {
  int store = f->op == RISCV_OP_SB || f->op == RISCV_OP_SH;
  int reg = store ? x->rs2 : x->rd;
  uint32_t u = (uint32_t)x->imm;
  if (!rvc_creg(reg) || !rvc_creg(x->rs1)) {
    return 0;
  }
  *out = rvc_prime(x->rs1) << 7 | rvc_prime(reg) << 2;
  if (f->kind == RVC_BYTE) {
    *out |= bits(u, 0, 1, 6) | bits(u, 1, 1, 5);
    return x->imm >= 0 && x->imm <= 3;
  }
  *out |= bits(u, 1, 1, 5);
  return x->imm == 0 || x->imm == 2;
}

static int rvc_stack_base(int rlist, int xlen) {
  static const int base32[] = {16, 16, 16, 16, 32, 32, 32, 32,
                               48, 48, 48, 64};
  static const int base64[] = {16, 16, 32, 32, 48, 48, 64, 64,
                               80, 80, 96, 112};
  if (rlist < 4 || rlist > 15) {
    return 0;
  }
  return xlen == 64 ? base64[rlist - 4] : base32[rlist - 4];
}

static int rvc_sreg(int reg) {
  if (reg == RISCV_S0 || reg == RISCV_S1) {
    return reg - RISCV_S0;
  }
  if (reg >= RISCV_S2 && reg <= RISCV_S7) {
    return reg - RISCV_S2 + 2;
  }
  return -1;
}

static int rvc_zcmp(const RvcForm *f, int xlen, const RiscvInst *x,
                    uint32_t *out) {
  int base = rvc_stack_base(x->rd, xlen);
  int64_t adjust = f->op == RISCV_OP_CM_PUSH ? -x->imm : x->imm;
  if (f->kind == RVC_SPAIR) {
    int a = rvc_sreg(x->rs1);
    int b = rvc_sreg(x->rs2);
    *out = (uint32_t)a << 7 | (uint32_t)b << 2;
    return a >= 0 && b >= 0 && x->rd == 0 && x->imm == 0 &&
           (f->op != RISCV_OP_CM_MVSA01 || a != b);
  }
  *out = (uint32_t)x->rd << 4 | (uint32_t)((adjust - base) / 16) << 2;
  return base && x->rs1 == 0 && x->rs2 == 0 &&
         rvc_in(adjust - base, 0, 48, 16);
}

static int rvc_pack(const RvcForm *f, int xlen, const RiscvInst *x,
                    uint32_t *out) {
  switch (f->kind) {
  case RVC_LOAD_W:
  case RVC_LOAD_D:
    return rvc_mem_word(f, x, x->rd, out);
  case RVC_STORE_W:
  case RVC_STORE_D:
    return rvc_mem_word(f, x, x->rs2, out);
  case RVC_LOAD_WSP:
  case RVC_LOAD_DSP:
  case RVC_STORE_WSP:
  case RVC_STORE_DSP:
    return rvc_mem_sp(f, x, out);
  case RVC_SHIFT_RIGHT:
  case RVC_SLLI:
    return rvc_shifts(f, xlen, x, out);
  case RVC_JUMP:
  case RVC_BRANCH:
    return rvc_control(f, x, out);
  case RVC_BYTE:
  case RVC_HALF:
    return rvc_zcb_memory(f, x, out);
  case RVC_STACK:
  case RVC_SPAIR:
    return rvc_zcmp(f, xlen, x, out);
  case RVC_TABLE:
    *out = (uint32_t)(x->imm & 0xFF) << 2;
    return x->rd == 0 && x->rs1 == 0 && x->rs2 == 0 &&
           (f->op == RISCV_OP_CM_JT ? rvc_in(x->imm, 0, 31, 1)
                                    : rvc_in(x->imm, 32, 255, 1));
  case RVC_ANDI:
  case RVC_ARITH:
  case RVC_JR:
  case RVC_MV:
  case RVC_ADD:
  case RVC_EBREAK:
  case RVC_UNARY:
    return rvc_registers(f, x, out);
  default:
    return rvc_immediates(f, xlen, x, out);
  }
}

static int rvc_allowed(const RvcForm *f, const RiscvIsa *isa) {
  RiscvExtSet have = riscv_isa_implied(isa->extensions);
  if ((f->need & RISCV_EXT_ZCD) &&
      (have & (RISCV_EXT_ZCMP | RISCV_EXT_ZCMT))) {
    return 0;
  }
  return (f->xlen == 0 || f->xlen == isa->xlen) &&
         (have & f->ext) == f->ext && (have & RISCV_EXT_C) &&
         (have & f->need) == f->need;
}

static int rvc_try(const RvcForm *f, const RiscvIsa *isa, const RiscvInst *x,
                   uint16_t *half) {
  uint32_t fields = 0;
  if (x->op != f->op || !rvc_allowed(f, isa) ||
      x->rd < 0 || x->rd >= RISCV_REG_COUNT || x->rs1 < 0 ||
      x->rs1 >= RISCV_REG_COUNT || x->rs2 < 0 || x->rs2 >= RISCV_REG_COUNT ||
      x->csr != 0 || !rvc_pack(f, isa->xlen, x, &fields)) {
    return 0;
  }
  if ((fields & f->mask) != 0) {
    return 0;
  }
  *half = (uint16_t)(f->match | fields);
  return 1;
}

static int rvc_find(const RiscvIsa *isa, const RiscvInst *x, uint16_t *half) {
  int i;
  for (i = 0; i < COUNT(RVC_FORMS); i++) {
    if (rvc_try(&RVC_FORMS[i], isa, x, half)) {
      return 1;
    }
  }
  return 0;
}

static int rvc_commutes(RiscvOp op) {
  return op == RISCV_OP_ADD || op == RISCV_OP_AND || op == RISCV_OP_OR ||
         op == RISCV_OP_XOR || op == RISCV_OP_ADDW || op == RISCV_OP_MUL;
}

static int rvc_variant(const RiscvInst *x, RiscvInst *v) {
  *v = *x;
  if (rvc_commutes(x->op) && x->rd == x->rs2 && x->rd != x->rs1) {
    v->rs1 = x->rs2;
    v->rs2 = x->rs1;
    return 1;
  }
  if (x->op == RISCV_OP_ADDI && x->imm == 0 && x->rs1 != 0) {
    v->op = RISCV_OP_ADD;
    v->rs2 = x->rs1;
    v->rs1 = 0;
    return 1;
  }
  if (x->op == RISCV_OP_ADD && x->rs2 == 0 && x->rs1 != 0) {
    v->rs2 = x->rs1;
    v->rs1 = 0;
    return 1;
  }
  return 0;
}

int riscv_compress(const RiscvIsa *isa, const RiscvInst *inst,
                   uint16_t *half) {
  RiscvInst variant;
  if (!isa || !inst || !half || (isa->xlen != 32 && isa->xlen != 64) ||
      !riscv_op_available(isa, inst->op)) {
    return 0;
  }
  if (rvc_find(isa, inst, half)) {
    return 1;
  }
  return rvc_variant(inst, &variant) && rvc_find(isa, &variant, half);
}

const char *riscv_compressed_name_known(const char *name) {
  int i;
  for (i = 0; name && i < COUNT(RVC_FORMS); i++) {
    if (strcmp(RVC_FORMS[i].name, name) == 0) {
      return RVC_FORMS[i].name;
    }
  }
  return NULL;
}

int riscv_compress_named(const RiscvIsa *isa, const char *name,
                         const RiscvInst *inst, uint16_t *half) {
  int i;
  if (!isa || !name || !inst || !half ||
      !riscv_op_available(isa, inst->op)) {
    return 0;
  }
  for (i = 0; i < COUNT(RVC_FORMS); i++) {
    if (strcmp(RVC_FORMS[i].name, name) == 0 &&
        rvc_try(&RVC_FORMS[i], isa, inst, half)) {
      return 1;
    }
  }
  return 0;
}

static uint32_t rvc_field(uint32_t h, int low, int width) {
  return (h >> low) & ((1u << width) - 1u);
}

static int64_t rvc_sext(uint32_t value, int width) {
  uint32_t m = 1u << (width - 1);
  return (int64_t)(int32_t)((value ^ m) - m);
}

static int rvc_full(uint32_t h, int low) { return (int)rvc_field(h, low, 5); }

static int rvc_short(uint32_t h, int low) {
  return (int)rvc_field(h, low, 3) + 8;
}

static int64_t rvc_ci_value(uint32_t h) {
  return rvc_sext(rvc_field(h, 12, 1) << 5 | rvc_field(h, 2, 5), 6);
}

static int64_t rvc_cj_value(uint32_t h) {
  return rvc_sext(rvc_field(h, 12, 1) << 11 | rvc_field(h, 11, 1) << 4 |
                      rvc_field(h, 9, 2) << 8 | rvc_field(h, 8, 1) << 10 |
                      rvc_field(h, 7, 1) << 6 | rvc_field(h, 6, 1) << 7 |
                      rvc_field(h, 3, 3) << 1 | rvc_field(h, 2, 1) << 5,
                  12);
}

static int64_t rvc_cb_value(uint32_t h) {
  return rvc_sext(rvc_field(h, 12, 1) << 8 | rvc_field(h, 10, 2) << 3 |
                      rvc_field(h, 5, 2) << 6 | rvc_field(h, 3, 2) << 1 |
                      rvc_field(h, 2, 1) << 5,
                  9);
}

static void rvc_decode_memory(const RvcForm *f, uint32_t h, RiscvInst *x) {
  int store = f->kind == RVC_STORE_W || f->kind == RVC_STORE_D;
  int reg = rvc_short(h, 2);
  x->rs1 = rvc_short(h, 7);
  x->imm = (int64_t)(rvc_field(h, 10, 3) << 3);
  if (f->kind == RVC_LOAD_W || f->kind == RVC_STORE_W) {
    x->imm |= (int64_t)(rvc_field(h, 6, 1) << 2 | rvc_field(h, 5, 1) << 6);
  } else {
    x->imm |= (int64_t)(rvc_field(h, 5, 2) << 6);
  }
  if (store) {
    x->rs2 = reg;
  } else {
    x->rd = reg;
  }
}

static void rvc_decode_sp(const RvcForm *f, uint32_t h, RiscvInst *x) {
  x->rs1 = RISCV_SP;
  switch (f->kind) {
  case RVC_LOAD_WSP:
    x->rd = rvc_full(h, 7);
    x->imm = (int64_t)(rvc_field(h, 12, 1) << 5 | rvc_field(h, 4, 3) << 2 |
                       rvc_field(h, 2, 2) << 6);
    break;
  case RVC_LOAD_DSP:
    x->rd = rvc_full(h, 7);
    x->imm = (int64_t)(rvc_field(h, 12, 1) << 5 | rvc_field(h, 5, 2) << 3 |
                       rvc_field(h, 2, 3) << 6);
    break;
  case RVC_STORE_WSP:
    x->rs2 = rvc_full(h, 2);
    x->imm = (int64_t)(rvc_field(h, 9, 4) << 2 | rvc_field(h, 7, 2) << 6);
    break;
  default:
    x->rs2 = rvc_full(h, 2);
    x->imm = (int64_t)(rvc_field(h, 10, 3) << 3 | rvc_field(h, 7, 3) << 6);
    break;
  }
}

static void rvc_decode_immediate(const RvcForm *f, uint32_t h, RiscvInst *x) {
  x->rd = rvc_full(h, 7);
  x->rs1 = x->rd;
  x->imm = rvc_ci_value(h);
  switch (f->kind) {
  case RVC_LI:
    x->rs1 = 0;
    break;
  case RVC_LUI:
    x->rs1 = 0;
    break;
  case RVC_ADDI16SP:
    x->imm = rvc_sext(rvc_field(h, 12, 1) << 9 | rvc_field(h, 6, 1) << 4 |
                          rvc_field(h, 5, 1) << 6 | rvc_field(h, 3, 2) << 7 |
                          rvc_field(h, 2, 1) << 5,
                      10);
    break;
  case RVC_ADDI4SPN:
    x->rd = rvc_short(h, 2);
    x->rs1 = RISCV_SP;
    x->imm = (int64_t)(rvc_field(h, 11, 2) << 4 | rvc_field(h, 7, 4) << 6 |
                       rvc_field(h, 6, 1) << 2 | rvc_field(h, 5, 1) << 3);
    break;
  case RVC_SLLI:
    x->imm = (int64_t)(rvc_field(h, 12, 1) << 5 | rvc_field(h, 2, 5));
    break;
  default:
    break;
  }
}

static void rvc_decode_short(const RvcForm *f, uint32_t h, RiscvInst *x) {
  x->rd = rvc_short(h, 7);
  x->rs1 = x->rd;
  switch (f->kind) {
  case RVC_SHIFT_RIGHT:
    x->imm = (int64_t)(rvc_field(h, 12, 1) << 5 | rvc_field(h, 2, 5));
    break;
  case RVC_ANDI:
    x->imm = rvc_ci_value(h);
    break;
  case RVC_ARITH:
    x->rs2 = rvc_short(h, 2);
    break;
  case RVC_UNARY:
    x->imm = f->fixed;
    break;
  default:
    x->rd = 0;
    x->rs1 = rvc_short(h, 7);
    x->imm = rvc_cb_value(h);
    break;
  }
}

static void rvc_decode_register(const RvcForm *f, uint32_t h, RiscvInst *x) {
  switch (f->kind) {
  case RVC_JR:
    x->rd = (int)f->fixed;
    x->rs1 = rvc_full(h, 7);
    break;
  case RVC_MV:
    x->rd = rvc_full(h, 7);
    x->rs2 = rvc_full(h, 2);
    break;
  case RVC_ADD:
    x->rd = rvc_full(h, 7);
    x->rs1 = x->rd;
    x->rs2 = rvc_full(h, 2);
    break;
  case RVC_JUMP:
    x->rd = (int)f->fixed;
    x->imm = rvc_cj_value(h);
    break;
  default:
    break;
  }
}

static void rvc_decode_extension(const RvcForm *f, int xlen, uint32_t h,
                                 RiscvInst *x) {
  static const int sregs[] = {RISCV_S0, RISCV_S1, RISCV_S2, RISCV_S3,
                              RISCV_S4, RISCV_S5, RISCV_S6, RISCV_S7};
  int64_t adjust;
  if (f->kind == RVC_SPAIR) {
    x->rs1 = sregs[rvc_field(h, 7, 3)];
    x->rs2 = sregs[rvc_field(h, 2, 3)];
    return;
  }
  if (f->kind == RVC_STACK) {
    x->rd = (int)rvc_field(h, 4, 4);
    adjust = rvc_stack_base(x->rd, xlen) + 16 * (int64_t)rvc_field(h, 2, 2);
    x->imm = f->op == RISCV_OP_CM_PUSH ? -adjust : adjust;
    return;
  }
  x->rs1 = rvc_short(h, 7);
  x->imm = (int64_t)(rvc_field(h, 5, 1) << 1);
  if (f->kind == RVC_BYTE) {
    x->imm |= (int64_t)rvc_field(h, 6, 1);
  }
  if (f->op == RISCV_OP_SB || f->op == RISCV_OP_SH) {
    x->rs2 = rvc_short(h, 2);
  } else {
    x->rd = rvc_short(h, 2);
  }
}

static void rvc_decode_fields(const RvcForm *f, int xlen, uint32_t h,
                              RiscvInst *x) {
  switch (f->kind) {
  case RVC_LOAD_W:
  case RVC_LOAD_D:
  case RVC_STORE_W:
  case RVC_STORE_D:
    rvc_decode_memory(f, h, x);
    break;
  case RVC_LOAD_WSP:
  case RVC_LOAD_DSP:
  case RVC_STORE_WSP:
  case RVC_STORE_DSP:
    rvc_decode_sp(f, h, x);
    break;
  case RVC_SHIFT_RIGHT:
  case RVC_ANDI:
  case RVC_ARITH:
  case RVC_UNARY:
  case RVC_BRANCH:
    rvc_decode_short(f, h, x);
    break;
  case RVC_JR:
  case RVC_MV:
  case RVC_ADD:
  case RVC_JUMP:
  case RVC_EBREAK:
    rvc_decode_register(f, h, x);
    break;
  case RVC_BYTE:
  case RVC_HALF:
  case RVC_STACK:
  case RVC_SPAIR:
    rvc_decode_extension(f, xlen, h, x);
    break;
  case RVC_TABLE:
    x->imm = (int64_t)rvc_field(h, 2, 8);
    break;
  default:
    rvc_decode_immediate(f, h, x);
    break;
  }
}

static const RvcForm *rvc_decode_form(const RiscvIsa *isa, uint16_t half,
                                      RiscvInst *inst) {
  int i;
  if (!isa || (isa->xlen != 32 && isa->xlen != 64) || (half & 3u) == 3u) {
    return NULL;
  }
  for (i = 0; i < COUNT(RVC_FORMS); i++) {
    const RvcForm *f = &RVC_FORMS[i];
    RiscvInst x;
    uint16_t again;
    if ((half & f->mask) != f->match || !rvc_allowed(f, isa)) {
      continue;
    }
    memset(&x, 0, sizeof(x));
    x.op = f->op;
    rvc_decode_fields(f, isa->xlen, half, &x);
    if (riscv_op_available(isa, x.op) && rvc_try(f, isa, &x, &again) &&
        again == half) {
      if (inst) {
        *inst = x;
      }
      return f;
    }
  }
  return NULL;
}

int riscv_decode16(const RiscvIsa *isa, uint16_t half, RiscvInst *inst) {
  return rvc_decode_form(isa, half, inst) != NULL;
}

const char *riscv_compressed_name(const RiscvIsa *isa, uint16_t half) {
  const RvcForm *f = rvc_decode_form(isa, half, NULL);
  return f ? f->name : NULL;
}
