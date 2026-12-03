#ifndef CODEGEN_BINARY_RISCV_H
#define CODEGEN_BINARY_RISCV_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
  RISCV_ZERO = 0,
  RISCV_RA = 1,
  RISCV_SP = 2,
  RISCV_GP = 3,
  RISCV_TP = 4,
  RISCV_T0 = 5,
  RISCV_T1 = 6,
  RISCV_T2 = 7,
  RISCV_S0 = 8,
  RISCV_S1 = 9,
  RISCV_A0 = 10,
  RISCV_A1 = 11,
  RISCV_A2 = 12,
  RISCV_A3 = 13,
  RISCV_A4 = 14,
  RISCV_A5 = 15,
  RISCV_A6 = 16,
  RISCV_A7 = 17,
  RISCV_S2 = 18,
  RISCV_S3 = 19,
  RISCV_S4 = 20,
  RISCV_S5 = 21,
  RISCV_S6 = 22,
  RISCV_S7 = 23,
  RISCV_S8 = 24,
  RISCV_S9 = 25,
  RISCV_S10 = 26,
  RISCV_S11 = 27,
  RISCV_T3 = 28,
  RISCV_T4 = 29,
  RISCV_T5 = 30,
  RISCV_T6 = 31
} RiscvReg;

#define RISCV_REG_COUNT 32

typedef enum {
  RISCV_EXT_I = 1u << 0,
  RISCV_EXT_M = 1u << 1,
  RISCV_EXT_A = 1u << 2,
  RISCV_EXT_F = 1u << 3,
  RISCV_EXT_D = 1u << 4,
  RISCV_EXT_C = 1u << 5,
  RISCV_EXT_ZICSR = 1u << 6,
  RISCV_EXT_ZIFENCEI = 1u << 7,
  RISCV_EXT_PRIVILEGED = 1u << 8,
  RISCV_EXT_ZBA = 1u << 9,
  RISCV_EXT_ZBB = 1u << 10,
  RISCV_EXT_ZBS = 1u << 11,
  RISCV_EXT_ZICOND = 1u << 12,
  RISCV_EXT_ZCB = 1u << 13,
  RISCV_EXT_ZCMP = 1u << 14,
  RISCV_EXT_E = 1u << 15,
  RISCV_EXT_ZMMUL = 1u << 16,
  RISCV_EXT_ZAAMO = 1u << 17,
  RISCV_EXT_ZALRSC = 1u << 18,
  RISCV_EXT_ZCD = 1u << 19,
  RISCV_EXT_ZCF = 1u << 20,
  RISCV_EXT_ZVE32X = 1u << 21,
  RISCV_EXT_ZVE32F = 1u << 22,
  RISCV_EXT_ZVE64X = 1u << 23,
  RISCV_EXT_ZVE64F = 1u << 24,
  RISCV_EXT_ZVE64D = 1u << 25,
  RISCV_EXT_V = 1u << 26,
  RISCV_EXT_ZVL64B = 1u << 27,
  RISCV_EXT_ZVL128B = 1u << 28,
  RISCV_EXT_ZVL256B = 1u << 29,
  RISCV_EXT_ZVL512B = 1u << 30
} RiscvExtension;

typedef uint64_t RiscvExtSet;

#define RISCV_EXT_ZVL1024B ((RiscvExtSet)1 << 31)
#define RISCV_EXT_ZBKB ((RiscvExtSet)1 << 32)
#define RISCV_EXT_ZBC ((RiscvExtSet)1 << 33)
#define RISCV_EXT_ZBKC ((RiscvExtSet)1 << 34)
#define RISCV_EXT_ZBKX ((RiscvExtSet)1 << 35)
#define RISCV_EXT_ZKND ((RiscvExtSet)1 << 36)
#define RISCV_EXT_ZKNE ((RiscvExtSet)1 << 37)
#define RISCV_EXT_ZKNH ((RiscvExtSet)1 << 38)
#define RISCV_EXT_ZKSED ((RiscvExtSet)1 << 39)
#define RISCV_EXT_ZKSH ((RiscvExtSet)1 << 40)
#define RISCV_EXT_ZFHMIN ((RiscvExtSet)1 << 41)
#define RISCV_EXT_ZFH ((RiscvExtSet)1 << 42)
#define RISCV_EXT_ZFINX ((RiscvExtSet)1 << 43)
#define RISCV_EXT_ZDINX ((RiscvExtSet)1 << 44)
#define RISCV_EXT_ZHINXMIN ((RiscvExtSet)1 << 45)
#define RISCV_EXT_ZHINX ((RiscvExtSet)1 << 46)
#define RISCV_EXT_ZCMT ((RiscvExtSet)1 << 47)

#define RISCV_EXT_VECTOR                                                       \
  (RISCV_EXT_ZVE32X | RISCV_EXT_ZVE32F | RISCV_EXT_ZVE64X | RISCV_EXT_ZVE64F | \
   RISCV_EXT_ZVE64D | RISCV_EXT_V)

#define RISCV_EXT_ZVL                                                          \
  (RISCV_EXT_ZVL64B | RISCV_EXT_ZVL128B | RISCV_EXT_ZVL256B |                  \
   RISCV_EXT_ZVL512B | RISCV_EXT_ZVL1024B)

int riscv_isa_min_vlen(RiscvExtSet extensions);

#define RISCV_E_REG_COUNT 16

#define RISCV_EXT_DEFAULT                                                      \
  (RISCV_EXT_I | RISCV_EXT_M | RISCV_EXT_ZICSR | RISCV_EXT_ZIFENCEI)

typedef struct {
  int xlen;
  RiscvExtSet extensions;
} RiscvIsa;

int riscv_isa_parse(const char *text, RiscvIsa *isa);
int riscv_isa_parse_supported(const char *text, RiscvIsa *isa, char *error,
                              size_t error_size);
int riscv_isa_format(const RiscvIsa *isa, char *buffer, size_t size);
const char *riscv_extension_name(RiscvExtSet bit);
RiscvExtSet riscv_isa_implied(RiscvExtSet extensions);

typedef enum {
  RISCV_FMT_R = 0,
  RISCV_FMT_I,
  RISCV_FMT_SHIFT,
  RISCV_FMT_LOAD,
  RISCV_FMT_S,
  RISCV_FMT_B,
  RISCV_FMT_U,
  RISCV_FMT_J,
  RISCV_FMT_CSR,
  RISCV_FMT_CSR_IMM,
  RISCV_FMT_FIXED,
  RISCV_FMT_UNARY,
  RISCV_FMT_STACK,
  RISCV_FMT_SPAIR,
  RISCV_FMT_AMO,
  RISCV_FMT_LR,
  RISCV_FMT_FLOAD,
  RISCV_FMT_FSTORE,
  RISCV_FMT_FR,
  RISCV_FMT_FR4,
  RISCV_FMT_FUNARY,
  RISCV_FMT_FRN,
  RISCV_FMT_FUNARYN,
  RISCV_FMT_RBS,
  RISCV_FMT_RNUM,
  RISCV_FMT_RS,
  RISCV_FMT_CBO,
  RISCV_FMT_JT
} RiscvFormat;

#define RISCV_F_RD 1u
#define RISCV_F_RS1 2u
#define RISCV_F_RS2 4u
#define RISCV_F_RS3 8u

typedef enum {
  RISCV_RM_RNE = 0,
  RISCV_RM_RTZ = 1,
  RISCV_RM_RDN = 2,
  RISCV_RM_RUP = 3,
  RISCV_RM_RMM = 4,
  RISCV_RM_DYN = 7
} RiscvRoundingMode;

typedef enum {
  RISCV_OP_INVALID = 0,

  RISCV_OP_LUI,
  RISCV_OP_AUIPC,
  RISCV_OP_JAL,
  RISCV_OP_JALR,
  RISCV_OP_BEQ,
  RISCV_OP_BNE,
  RISCV_OP_BLT,
  RISCV_OP_BGE,
  RISCV_OP_BLTU,
  RISCV_OP_BGEU,
  RISCV_OP_LB,
  RISCV_OP_LH,
  RISCV_OP_LW,
  RISCV_OP_LBU,
  RISCV_OP_LHU,
  RISCV_OP_SB,
  RISCV_OP_SH,
  RISCV_OP_SW,
  RISCV_OP_ADDI,
  RISCV_OP_SLTI,
  RISCV_OP_SLTIU,
  RISCV_OP_XORI,
  RISCV_OP_ORI,
  RISCV_OP_ANDI,
  RISCV_OP_SLLI,
  RISCV_OP_SRLI,
  RISCV_OP_SRAI,
  RISCV_OP_ADD,
  RISCV_OP_SUB,
  RISCV_OP_SLL,
  RISCV_OP_SLT,
  RISCV_OP_SLTU,
  RISCV_OP_XOR,
  RISCV_OP_SRL,
  RISCV_OP_SRA,
  RISCV_OP_OR,
  RISCV_OP_AND,
  RISCV_OP_FENCE,
  RISCV_OP_ECALL,
  RISCV_OP_EBREAK,

  RISCV_OP_LWU,
  RISCV_OP_LD,
  RISCV_OP_SD,
  RISCV_OP_ADDIW,
  RISCV_OP_SLLIW,
  RISCV_OP_SRLIW,
  RISCV_OP_SRAIW,
  RISCV_OP_ADDW,
  RISCV_OP_SUBW,
  RISCV_OP_SLLW,
  RISCV_OP_SRLW,
  RISCV_OP_SRAW,

  RISCV_OP_MUL,
  RISCV_OP_MULH,
  RISCV_OP_MULHSU,
  RISCV_OP_MULHU,
  RISCV_OP_DIV,
  RISCV_OP_DIVU,
  RISCV_OP_REM,
  RISCV_OP_REMU,

  RISCV_OP_MULW,
  RISCV_OP_DIVW,
  RISCV_OP_DIVUW,
  RISCV_OP_REMW,
  RISCV_OP_REMUW,

  RISCV_OP_CSRRW,
  RISCV_OP_CSRRS,
  RISCV_OP_CSRRC,
  RISCV_OP_CSRRWI,
  RISCV_OP_CSRRSI,
  RISCV_OP_CSRRCI,

  RISCV_OP_FENCE_I,

  RISCV_OP_MRET,
  RISCV_OP_WFI,

  RISCV_OP_SH1ADD,
  RISCV_OP_SH2ADD,
  RISCV_OP_SH3ADD,
  RISCV_OP_ADD_UW,
  RISCV_OP_SH1ADD_UW,
  RISCV_OP_SH2ADD_UW,
  RISCV_OP_SH3ADD_UW,
  RISCV_OP_SLLI_UW,

  RISCV_OP_ANDN,
  RISCV_OP_ORN,
  RISCV_OP_XNOR,
  RISCV_OP_CLZ,
  RISCV_OP_CTZ,
  RISCV_OP_CPOP,
  RISCV_OP_CLZW,
  RISCV_OP_CTZW,
  RISCV_OP_CPOPW,
  RISCV_OP_MIN,
  RISCV_OP_MAX,
  RISCV_OP_MINU,
  RISCV_OP_MAXU,
  RISCV_OP_SEXT_B,
  RISCV_OP_SEXT_H,
  RISCV_OP_ZEXT_H,
  RISCV_OP_ROL,
  RISCV_OP_ROR,
  RISCV_OP_RORI,
  RISCV_OP_ROLW,
  RISCV_OP_RORW,
  RISCV_OP_RORIW,
  RISCV_OP_ORC_B,
  RISCV_OP_REV8,

  RISCV_OP_BCLR,
  RISCV_OP_BCLRI,
  RISCV_OP_BEXT,
  RISCV_OP_BEXTI,
  RISCV_OP_BINV,
  RISCV_OP_BINVI,
  RISCV_OP_BSET,
  RISCV_OP_BSETI,

  RISCV_OP_CZERO_EQZ,
  RISCV_OP_CZERO_NEZ,

  RISCV_OP_CM_PUSH,
  RISCV_OP_CM_POP,
  RISCV_OP_CM_POPRET,
  RISCV_OP_CM_POPRETZ,
  RISCV_OP_CM_MVA01S,
  RISCV_OP_CM_MVSA01,

  RISCV_OP_LR_W,
  RISCV_OP_SC_W,
  RISCV_OP_AMOSWAP_W,
  RISCV_OP_AMOADD_W,
  RISCV_OP_AMOXOR_W,
  RISCV_OP_AMOAND_W,
  RISCV_OP_AMOOR_W,
  RISCV_OP_AMOMIN_W,
  RISCV_OP_AMOMAX_W,
  RISCV_OP_AMOMINU_W,
  RISCV_OP_AMOMAXU_W,
  RISCV_OP_LR_D,
  RISCV_OP_SC_D,
  RISCV_OP_AMOSWAP_D,
  RISCV_OP_AMOADD_D,
  RISCV_OP_AMOXOR_D,
  RISCV_OP_AMOAND_D,
  RISCV_OP_AMOOR_D,
  RISCV_OP_AMOMIN_D,
  RISCV_OP_AMOMAX_D,
  RISCV_OP_AMOMINU_D,
  RISCV_OP_AMOMAXU_D,

  RISCV_OP_FLW,
  RISCV_OP_FSW,
  RISCV_OP_FMADD_S,
  RISCV_OP_FMSUB_S,
  RISCV_OP_FNMSUB_S,
  RISCV_OP_FNMADD_S,
  RISCV_OP_FADD_S,
  RISCV_OP_FSUB_S,
  RISCV_OP_FMUL_S,
  RISCV_OP_FDIV_S,
  RISCV_OP_FSQRT_S,
  RISCV_OP_FSGNJ_S,
  RISCV_OP_FSGNJN_S,
  RISCV_OP_FSGNJX_S,
  RISCV_OP_FMIN_S,
  RISCV_OP_FMAX_S,
  RISCV_OP_FCVT_W_S,
  RISCV_OP_FCVT_WU_S,
  RISCV_OP_FCVT_L_S,
  RISCV_OP_FCVT_LU_S,
  RISCV_OP_FMV_X_W,
  RISCV_OP_FEQ_S,
  RISCV_OP_FLT_S,
  RISCV_OP_FLE_S,
  RISCV_OP_FCLASS_S,
  RISCV_OP_FCVT_S_W,
  RISCV_OP_FCVT_S_WU,
  RISCV_OP_FCVT_S_L,
  RISCV_OP_FCVT_S_LU,
  RISCV_OP_FMV_W_X,

  RISCV_OP_FLD,
  RISCV_OP_FSD,
  RISCV_OP_FMADD_D,
  RISCV_OP_FMSUB_D,
  RISCV_OP_FNMSUB_D,
  RISCV_OP_FNMADD_D,
  RISCV_OP_FADD_D,
  RISCV_OP_FSUB_D,
  RISCV_OP_FMUL_D,
  RISCV_OP_FDIV_D,
  RISCV_OP_FSQRT_D,
  RISCV_OP_FSGNJ_D,
  RISCV_OP_FSGNJN_D,
  RISCV_OP_FSGNJX_D,
  RISCV_OP_FMIN_D,
  RISCV_OP_FMAX_D,
  RISCV_OP_FCVT_S_D,
  RISCV_OP_FCVT_D_S,
  RISCV_OP_FEQ_D,
  RISCV_OP_FLT_D,
  RISCV_OP_FLE_D,
  RISCV_OP_FCLASS_D,
  RISCV_OP_FCVT_W_D,
  RISCV_OP_FCVT_WU_D,
  RISCV_OP_FCVT_L_D,
  RISCV_OP_FCVT_LU_D,
  RISCV_OP_FMV_X_D,
  RISCV_OP_FCVT_D_W,
  RISCV_OP_FCVT_D_WU,
  RISCV_OP_FCVT_D_L,
  RISCV_OP_FCVT_D_LU,
  RISCV_OP_FMV_D_X,
  RISCV_OP_FLH,
  RISCV_OP_FSH,
  RISCV_OP_FMV_X_H,
  RISCV_OP_FMV_H_X,
  RISCV_OP_FCVT_S_H,
  RISCV_OP_FCVT_H_S,
  RISCV_OP_FCVT_D_H,
  RISCV_OP_FCVT_H_D,
  RISCV_OP_PACK,
  RISCV_OP_PACKH,
  RISCV_OP_PACKW,
  RISCV_OP_BREV8,
  RISCV_OP_ZIP,
  RISCV_OP_UNZIP,
  RISCV_OP_CLMUL,
  RISCV_OP_CLMULH,
  RISCV_OP_CLMULR,
  RISCV_OP_XPERM4,
  RISCV_OP_XPERM8,
  RISCV_OP_AES32DSI,
  RISCV_OP_AES32DSMI,
  RISCV_OP_AES32ESI,
  RISCV_OP_AES32ESMI,
  RISCV_OP_AES64DS,
  RISCV_OP_AES64DSM,
  RISCV_OP_AES64ES,
  RISCV_OP_AES64ESM,
  RISCV_OP_AES64IM,
  RISCV_OP_AES64KS1I,
  RISCV_OP_AES64KS2,
  RISCV_OP_SHA256SIG0,
  RISCV_OP_SHA256SIG1,
  RISCV_OP_SHA256SUM0,
  RISCV_OP_SHA256SUM1,
  RISCV_OP_SHA512SIG0H,
  RISCV_OP_SHA512SIG0L,
  RISCV_OP_SHA512SIG1H,
  RISCV_OP_SHA512SIG1L,
  RISCV_OP_SHA512SUM0R,
  RISCV_OP_SHA512SUM1R,
  RISCV_OP_SHA512SIG0,
  RISCV_OP_SHA512SIG1,
  RISCV_OP_SHA512SUM0,
  RISCV_OP_SHA512SUM1,
  RISCV_OP_SM4ED,
  RISCV_OP_SM4KS,
  RISCV_OP_SM3P0,
  RISCV_OP_SM3P1,
  RISCV_OP_SRET,
  RISCV_OP_SFENCE_VMA,
  RISCV_OP_SINVAL_VMA,
  RISCV_OP_SFENCE_W_INVAL,
  RISCV_OP_SFENCE_INVAL_IR,
  RISCV_OP_WRS_NTO,
  RISCV_OP_WRS_STO,
  RISCV_OP_PAUSE,
  RISCV_OP_CBO_CLEAN,
  RISCV_OP_CBO_FLUSH,
  RISCV_OP_CBO_INVAL,
  RISCV_OP_CBO_ZERO,
  RISCV_OP_FMADD_H,
  RISCV_OP_FMSUB_H,
  RISCV_OP_FNMSUB_H,
  RISCV_OP_FNMADD_H,
  RISCV_OP_FADD_H,
  RISCV_OP_FSUB_H,
  RISCV_OP_FMUL_H,
  RISCV_OP_FDIV_H,
  RISCV_OP_FSQRT_H,
  RISCV_OP_FSGNJ_H,
  RISCV_OP_FSGNJN_H,
  RISCV_OP_FSGNJX_H,
  RISCV_OP_FMIN_H,
  RISCV_OP_FMAX_H,
  RISCV_OP_FEQ_H,
  RISCV_OP_FLT_H,
  RISCV_OP_FLE_H,
  RISCV_OP_FCLASS_H,
  RISCV_OP_FCVT_W_H,
  RISCV_OP_FCVT_WU_H,
  RISCV_OP_FCVT_L_H,
  RISCV_OP_FCVT_LU_H,
  RISCV_OP_FCVT_H_W,
  RISCV_OP_FCVT_H_WU,
  RISCV_OP_FCVT_H_L,
  RISCV_OP_FCVT_H_LU,
  RISCV_OP_CM_JT,
  RISCV_OP_CM_JALT,

  RISCV_OP_COUNT
} RiscvOp;

typedef struct {
  const char *mnemonic;
  RiscvFormat format;
  RiscvExtSet extension;
  int rv64_only;
  unsigned fregs;
} RiscvOpInfo;

const RiscvOpInfo *riscv_op_info(RiscvOp op);
RiscvOp riscv_op_from_mnemonic(const char *mnemonic);
int riscv_op_available(const RiscvIsa *isa, RiscvOp op);
int riscv_op_is_float(RiscvOp op);
int riscv_op_freg(RiscvOp op, unsigned field);
int riscv_op_freg_bits(RiscvOp op, unsigned field);
int riscv_op_float_bits(RiscvOp op, unsigned field);
void riscv_set_float_in_x(int on);
int riscv_float_in_x(void);
int riscv_isa_float_in_x(const RiscvIsa *isa);

typedef struct {
  RiscvOp op;
  int rd;
  int rs1;
  int rs2;
  int csr;
  int64_t imm;
} RiscvInst;

int riscv_encode(int xlen, const RiscvInst *inst, uint32_t *word);
int riscv_inst_register_beyond_e(const RiscvInst *inst);
int riscv_inst_pairs_ok(int xlen, const RiscvInst *inst);
int riscv_decode(int xlen, uint32_t word, RiscvInst *inst);
int riscv_format(const RiscvInst *inst, char *buffer, size_t size);
int riscv_instruction_length(uint32_t first_parcel);

int riscv_encode_isa(const RiscvIsa *isa, const RiscvInst *inst,
                     uint32_t *word);
int riscv_compress(const RiscvIsa *isa, const RiscvInst *inst, uint16_t *half);
int riscv_compress_named(const RiscvIsa *isa, const char *name,
                         const RiscvInst *inst, uint16_t *half);
const char *riscv_compressed_name_known(const char *name);
int riscv_decode16(const RiscvIsa *isa, uint16_t half, RiscvInst *inst);
const char *riscv_compressed_name(const RiscvIsa *isa, uint16_t half);
int riscv_format16(const RiscvIsa *isa, uint16_t half, char *buffer,
                   size_t size);
int riscv_format_word(const RiscvIsa *isa, uint32_t word, char *buffer,
                      size_t size);
int riscv_decode_isa(const RiscvIsa *isa, uint32_t word, RiscvInst *inst);

const char *riscv_reg_name(int reg);
int riscv_reg_from_name(const char *name);
const char *riscv_freg_name(int reg);
int riscv_freg_from_name(const char *name);
const char *riscv_rm_name(int rm);
int riscv_rm_from_name(const char *name);
const char *riscv_csr_name(int csr);
int riscv_csr_from_name(const char *name);

typedef enum {
  RISCV_ARG_IN_REGISTER = 0,
  RISCV_ARG_IN_REGISTER_PAIR,
  RISCV_ARG_SPLIT_REGISTER_STACK,
  RISCV_ARG_ON_STACK,
  RISCV_ARG_IN_FLOAT
} RiscvArgKind;

typedef struct {
  int size;
  int alignment;
  int is_variadic;
} RiscvArgSpec;

typedef struct {
  RiscvArgKind kind;
  int by_reference;
  int reg;
  int reg_high;
  int stack_offset;
  int stack_size;
  int float_bits;
} RiscvArgLocation;

typedef struct {
  int xlen;
  int word_bytes;
  int stack_alignment;
  const RiscvReg *arg_regs;
  int arg_reg_count;
  const RiscvReg *callee_saved;
  int callee_saved_count;
  const RiscvReg *caller_saved;
  int caller_saved_count;
  RiscvReg return_reg;
  RiscvReg return_reg_high;
  RiscvReg link;
  RiscvReg stack_pointer;
  RiscvReg frame_pointer;
  RiscvReg scratch0;
  RiscvReg scratch1;
  int e_base;
} RiscvAbi;

const RiscvAbi *riscv_abi(int xlen);
const RiscvAbi *riscv_abi_isa(int xlen, RiscvExtSet extensions);
int riscv_reg_count(RiscvExtSet extensions);
void riscv_set_supervisor(int on);
void riscv_set_ecall_linux(int on);
int riscv_ecall_linux(void);
uint32_t riscv_ecall_writes(void);
int riscv_supervisor(void);
int riscv_ecall_returns(void);
RiscvOp riscv_trap_return_op(void);
int riscv_op_is_trap_return(RiscvOp op);
int riscv_reg_is_callee_saved(int reg);
int riscv_reg_is_allocatable(int reg);
int riscv_return_in_memory(const RiscvAbi *abi, int size);
typedef struct {
  const RiscvAbi *abi;
  int next_reg;
  int stack_cursor;
} RiscvArgState;

void riscv_arg_state_init(RiscvArgState *st, const RiscvAbi *abi);
void riscv_arg_place(RiscvArgState *st, const RiscvArgSpec *arg,
                     RiscvArgLocation *loc);
int riscv_compute_arg_layout(const RiscvAbi *abi, const RiscvArgSpec *args,
                             int count, RiscvArgLocation *out,
                             int *stack_bytes_out);
int riscv_compute_float_layout(const RiscvAbi *abi, const RiscvArgSpec *args,
                               const unsigned char *floats, int count,
                               RiscvArgLocation *out, int *stack_bytes_out);

#endif
