#include "codegen/binary/riscv.h"
#include "codegen/binary/riscv_vector.h"

#include "common.h"

#include <stdio.h>
#include <string.h>

static const char *const REG_NAMES[RISCV_REG_COUNT] = {
    "zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2",
    "s0",   "s1", "a0", "a1", "a2", "a3", "a4", "a5",
    "a6",   "a7", "s2", "s3", "s4", "s5", "s6", "s7",
    "s8",   "s9", "s10", "s11", "t3", "t4", "t5", "t6"};

static const char *const FREG_NAMES[RISCV_REG_COUNT] = {
    "ft0", "ft1", "ft2",  "ft3",  "ft4", "ft5", "ft6",  "ft7",
    "fs0", "fs1", "fa0",  "fa1",  "fa2", "fa3", "fa4",  "fa5",
    "fa6", "fa7", "fs2",  "fs3",  "fs4", "fs5", "fs6",  "fs7",
    "fs8", "fs9", "fs10", "fs11", "ft8", "ft9", "ft10", "ft11"};

static const char *const RM_NAMES[8] = {"rne", "rtz", "rdn", "rup",
                                        "rmm", NULL,  NULL,  "dyn"};

typedef struct {
  const char *name;
  int number;
} RiscvCsrName;

static const RiscvCsrName CSR_NAMES[] = {
    {"fflags", 0x001},     {"frm", 0x002},       {"fcsr", 0x003},
    {"jvt", 0x017},
    {"mstatus", 0x300},    {"misa", 0x301},      {"mie", 0x304},
    {"mtvec", 0x305},      {"mcounteren", 0x306}, {"mstatush", 0x310},
    {"mscratch", 0x340},   {"mepc", 0x341},      {"mcause", 0x342},
    {"mtval", 0x343},      {"mip", 0x344},       {"mcycle", 0xb00},
    {"minstret", 0xb02},   {"cycle", 0xc00},     {"time", 0xc01},
    {"instret", 0xc02},    {"mvendorid", 0xf11}, {"marchid", 0xf12},
    {"mimpid", 0xf13},     {"mhartid", 0xf14},   {"vstart", 0x008},
    {"sstatus", 0x100},
    {"vxsat", 0x009},      {"vxrm", 0x00a},      {"vcsr", 0x00f},
    {"vl", 0xc20},         {"vtype", 0xc21},     {"vlenb", 0xc22},
    {"sie", 0x104},        {"stvec", 0x105},     {"scounteren", 0x106},
    {"senvcfg", 0x10a},    {"sscratch", 0x140},  {"sepc", 0x141},
    {"scause", 0x142},     {"stval", 0x143},     {"sip", 0x144},
    {"satp", 0x180},       {"menvcfg", 0x30a},   {"menvcfgh", 0x31a},
    {"mcountinhibit", 0x320}, {"mseccfg", 0x747}, {"mseccfgh", 0x757},
    {"mconfigptr", 0xf15},
};

typedef struct {
  const char *prefix;
  int first;
  int base;
  int count;
  const char *suffix;
} RiscvCsrRange;

static const RiscvCsrRange CSR_RANGES[] = {
    {"pmpcfg", 0, 0x3a0, 16, ""},       {"pmpaddr", 0, 0x3b0, 64, ""},
    {"mhpmcounter", 3, 0xb03, 29, ""},  {"mhpmcounter", 3, 0xb83, 29, "h"},
    {"mhpmevent", 3, 0x323, 29, ""},
};

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

const char *riscv_reg_name(int reg) {
  if (reg < 0 || reg >= RISCV_REG_COUNT) {
    return NULL;
  }
  return REG_NAMES[reg];
}

static int numbered_reg(const char *name, char prefix) {
  int value = 0;
  const char *p = name + 1;
  if (name[0] != prefix || p[0] < '0' || p[0] > '9') {
    return -1;
  }
  if (p[0] == '0' && p[1] != '\0') {
    return -1;
  }
  while (*p >= '0' && *p <= '9' && value < RISCV_REG_COUNT) {
    value = value * 10 + (*p - '0');
    p++;
  }
  return (*p == '\0' && value < RISCV_REG_COUNT) ? value : -1;
}

int riscv_reg_from_name(const char *name) {
  int i;
  if (!name) {
    return -1;
  }
  for (i = 0; i < RISCV_REG_COUNT; i++) {
    if (strcmp(REG_NAMES[i], name) == 0) {
      return i;
    }
  }
  if (strcmp(name, "fp") == 0) {
    return RISCV_S0;
  }
  return numbered_reg(name, 'x');
}

const char *riscv_freg_name(int reg) {
  return reg >= 0 && reg < RISCV_REG_COUNT ? FREG_NAMES[reg] : NULL;
}

int riscv_freg_from_name(const char *name) {
  int r;
  if (!name) {
    return -1;
  }
  for (r = 0; r < RISCV_REG_COUNT; r++) {
    if (strcmp(name, FREG_NAMES[r]) == 0) {
      return r;
    }
  }
  r = numbered_reg(name, 'f');
  return r;
}

const char *riscv_rm_name(int rm) {
  return rm >= 0 && rm < 8 ? RM_NAMES[rm] : NULL;
}

int riscv_rm_from_name(const char *name) {
  int rm;
  for (rm = 0; name && rm < 8; rm++) {
    if (RM_NAMES[rm] && strcmp(name, RM_NAMES[rm]) == 0) {
      return rm;
    }
  }
  return -1;
}

static MTLC_THREAD_LOCAL char g_csr_text[24];

const char *riscv_csr_name(int csr) {
  int i;
  for (i = 0; i < COUNT(CSR_NAMES); i++) {
    if (CSR_NAMES[i].number == csr) {
      return CSR_NAMES[i].name;
    }
  }
  for (i = 0; i < COUNT(CSR_RANGES); i++) {
    const RiscvCsrRange *r = &CSR_RANGES[i];
    if (csr >= r->base && csr < r->base + r->count) {
      snprintf(g_csr_text, sizeof(g_csr_text), "%s%d%s", r->prefix,
               r->first + csr - r->base, r->suffix);
      return g_csr_text;
    }
  }
  return NULL;
}

static int csr_in_range(const RiscvCsrRange *r, const char *name) {
  size_t n = strlen(r->prefix);
  size_t s = strlen(r->suffix);
  size_t len = strlen(name);
  int value = 0;
  size_t i;
  if (len <= n + s || strncmp(name, r->prefix, n) != 0 ||
      strcmp(name + len - s, r->suffix) != 0 ||
      (name[n] == '0' && len - s - n > 1)) {
    return -1;
  }
  for (i = n; i < len - s; i++) {
    if (name[i] < '0' || name[i] > '9' || value > 100) {
      return -1;
    }
    value = value * 10 + (name[i] - '0');
  }
  value -= r->first;
  return value >= 0 && value < r->count ? r->base + value : -1;
}

int riscv_csr_from_name(const char *name) {
  int i;
  if (!name) {
    return -1;
  }
  for (i = 0; i < COUNT(CSR_NAMES); i++) {
    if (strcmp(CSR_NAMES[i].name, name) == 0) {
      return CSR_NAMES[i].number;
    }
  }
  for (i = 0; i < COUNT(CSR_RANGES); i++) {
    int number = csr_in_range(&CSR_RANGES[i], name);
    if (number >= 0) {
      return number;
    }
  }
  return -1;
}

static int64_t sign_extend(uint32_t value, int width) {
  uint32_t m = 1u << (width - 1);
  uint32_t v = value & ((1u << width) - 1u);
  return (int64_t)(int32_t)((v ^ m) - m);
}

static uint32_t field(uint32_t w, int low, int width) {
  return (w >> low) & ((1u << width) - 1u);
}

static int64_t extract_imm(RiscvFormat format, uint32_t w) {
  switch (format) {
  case RISCV_FMT_I:
  case RISCV_FMT_LOAD:
  case RISCV_FMT_FLOAD:
    return sign_extend(w >> 20, 12);
  case RISCV_FMT_FSTORE:
    return sign_extend((field(w, 25, 7) << 5) | field(w, 7, 5), 12);
  case RISCV_FMT_FR4:
    return (int64_t)field(w, 27, 5);
  case RISCV_FMT_SHIFT:
    return (int64_t)field(w, 20, 6);
  case RISCV_FMT_S:
    return sign_extend((field(w, 25, 7) << 5) | field(w, 7, 5), 12);
  case RISCV_FMT_B:
    return sign_extend((field(w, 31, 1) << 12) | (field(w, 7, 1) << 11) |
                           (field(w, 25, 6) << 5) | (field(w, 8, 4) << 1),
                       13);
  case RISCV_FMT_U:
    return sign_extend(w >> 12, 20);
  case RISCV_FMT_J:
    return sign_extend((field(w, 31, 1) << 20) | (field(w, 12, 8) << 12) |
                           (field(w, 20, 1) << 11) | (field(w, 21, 10) << 1),
                       21);
  case RISCV_FMT_CSR_IMM:
    return (int64_t)field(w, 15, 5);
  case RISCV_FMT_AMO:
  case RISCV_FMT_LR:
    return (int64_t)field(w, 25, 2);
  case RISCV_FMT_RBS:
    return (int64_t)field(w, 30, 2);
  case RISCV_FMT_RNUM:
    return (int64_t)field(w, 20, 4);
  default:
    return 0;
  }
}

typedef struct {
  unsigned char rd;
  unsigned char rs1;
  unsigned char rs2;
  unsigned char csr;
} RiscvFieldUse;

static const RiscvFieldUse FIELD_USE[] = {
    [RISCV_FMT_R] = {1, 1, 1, 0},     [RISCV_FMT_I] = {1, 1, 0, 0},
    [RISCV_FMT_SHIFT] = {1, 1, 0, 0}, [RISCV_FMT_LOAD] = {1, 1, 0, 0},
    [RISCV_FMT_S] = {0, 1, 1, 0},     [RISCV_FMT_B] = {0, 1, 1, 0},
    [RISCV_FMT_U] = {1, 0, 0, 0},     [RISCV_FMT_J] = {1, 0, 0, 0},
    [RISCV_FMT_CSR] = {1, 1, 0, 1},   [RISCV_FMT_CSR_IMM] = {1, 0, 0, 1},
    [RISCV_FMT_FIXED] = {0, 0, 0, 0},
    [RISCV_FMT_UNARY] = {1, 1, 0, 0},  [RISCV_FMT_STACK] = {1, 0, 0, 0},
    [RISCV_FMT_SPAIR] = {0, 1, 1, 0},  [RISCV_FMT_AMO] = {1, 1, 1, 0},
    [RISCV_FMT_LR] = {1, 1, 0, 0},     [RISCV_FMT_FLOAD] = {1, 1, 0, 0},
    [RISCV_FMT_FSTORE] = {0, 1, 1, 0}, [RISCV_FMT_FR] = {1, 1, 1, 2},
    [RISCV_FMT_FR4] = {1, 1, 1, 2},    [RISCV_FMT_FUNARY] = {1, 1, 0, 2},
    [RISCV_FMT_FRN] = {1, 1, 1, 0},    [RISCV_FMT_FUNARYN] = {1, 1, 0, 0},
    [RISCV_FMT_RBS] = {1, 1, 1, 0},    [RISCV_FMT_RNUM] = {1, 1, 0, 0},
    [RISCV_FMT_RS] = {0, 1, 1, 0},     [RISCV_FMT_CBO] = {0, 1, 0, 0},
    [RISCV_FMT_JT] = {0, 0, 0, 0},
};

static void extract(RiscvOp op, RiscvFormat format, uint32_t w,
                    RiscvInst *inst) {
  const RiscvFieldUse *use = &FIELD_USE[format];
  inst->op = op;
  inst->rd = use->rd ? (int)field(w, 7, 5) : 0;
  inst->rs1 = use->rs1 ? (int)field(w, 15, 5) : 0;
  inst->rs2 = use->rs2 ? (int)field(w, 20, 5) : 0;
  inst->csr = use->csr == 2   ? (int)field(w, 12, 3)
              : use->csr ? (int)field(w, 20, 12)
                         : 0;
  inst->imm = extract_imm(format, w);
}

static int decode_in(const RiscvIsa *isa, int xlen, uint32_t word,
                     RiscvInst *inst) {
  int op;
  RiscvInst candidate;
  uint32_t again;
  if (!inst || (xlen != 32 && xlen != 64)) {
    return 0;
  }
  if (riscv_instruction_length(word & 0xFFFFu) != 4) {
    return 0;
  }
  for (op = RISCV_OP_INVALID + 1; op < RISCV_OP_COUNT; op++) {
    const RiscvOpInfo *info = riscv_op_info((RiscvOp)op);
    if (info->rv64_only && xlen != 64) {
      continue;
    }
    if (isa && !riscv_op_available(isa, (RiscvOp)op)) {
      continue;
    }
    extract((RiscvOp)op, info->format, word, &candidate);
    if (riscv_encode(xlen, &candidate, &again) && again == word) {
      *inst = candidate;
      return 1;
    }
  }
  return 0;
}

int riscv_decode(int xlen, uint32_t word, RiscvInst *inst) {
  return decode_in(NULL, xlen, word, inst);
}

static int decode_in_isa(const RiscvIsa *isa, uint32_t word, RiscvInst *x) {
  int was = riscv_float_in_x();
  int ok;
  riscv_set_float_in_x(riscv_isa_float_in_x(isa));
  ok = decode_in(isa, isa->xlen, word, x);
  riscv_set_float_in_x(was);
  return ok;
}

int riscv_decode_isa(const RiscvIsa *isa, uint32_t word, RiscvInst *inst) {
  RiscvInst x;
  if (!isa || !decode_in_isa(isa, word, &x)) {
    return 0;
  }
  if (inst) {
    *inst = x;
  }
  return 1;
}

static const char *csr_text(int csr, char *buffer, size_t size) {
  const char *name = riscv_csr_name(csr);
  if (name) {
    return name;
  }
  snprintf(buffer, size, "0x%x", (unsigned)csr);
  return buffer;
}

static int print_stack(const RiscvInst *x, const char *m, char *buffer,
                       size_t size) {
  long long imm = (long long)x->imm;
  if (x->rd == 4) {
    return snprintf(buffer, size, "%s {ra},%lld", m, imm);
  }
  if (x->rd == 5) {
    return snprintf(buffer, size, "%s {ra, s0},%lld", m, imm);
  }
  return snprintf(buffer, size, "%s {ra, s0-s%d},%lld", m,
                  x->rd == 15 ? 11 : x->rd - 5, imm);
}

static int print_atomic(const RiscvInst *x, const char *m, char *buffer,
                        size_t size) {
  const char *aq = (x->imm & 2) ? ".aq" : "";
  const char *rl = (x->imm & 1) ? ".rl" : "";
  if (riscv_op_info(x->op)->format == RISCV_FMT_LR) {
    return snprintf(buffer, size, "%s%s%s %s,(%s)", m, aq, rl,
                    REG_NAMES[x->rd & 31], REG_NAMES[x->rs1 & 31]);
  }
  return snprintf(buffer, size, "%s%s%s %s,%s,(%s)", m, aq, rl,
                  REG_NAMES[x->rd & 31], REG_NAMES[x->rs2 & 31],
                  REG_NAMES[x->rs1 & 31]);
}

static const char *reg_text(const RiscvInst *x, unsigned field, int reg) {
  return riscv_op_freg(x->op, field) ? FREG_NAMES[reg & 31]
                                     : REG_NAMES[reg & 31];
}

static int print_float(const RiscvInst *x, const char *m, char *buffer,
                       size_t size) {
  const char *rd = reg_text(x, RISCV_F_RD, x->rd);
  const char *rs1 = reg_text(x, RISCV_F_RS1, x->rs1);
  const char *rs2 = reg_text(x, RISCV_F_RS2, x->rs2);
  const char *rm = RM_NAMES[x->csr & 7] ? RM_NAMES[x->csr & 7] : "?";
  long long imm = (long long)x->imm;
  switch (riscv_op_info(x->op)->format) {
  case RISCV_FMT_FLOAD:
    return snprintf(buffer, size, "%s %s,%lld(%s)", m, rd, imm, rs1);
  case RISCV_FMT_FSTORE:
    return snprintf(buffer, size, "%s %s,%lld(%s)", m, rs2, imm, rs1);
  case RISCV_FMT_FR:
    return snprintf(buffer, size, "%s %s,%s,%s,%s", m, rm, rd, rs1, rs2);
  case RISCV_FMT_FR4:
    return snprintf(buffer, size, "%s %s,%s,%s,%s,%s", m, rm, rd, rs1, rs2,
                    FREG_NAMES[x->imm & 31]);
  case RISCV_FMT_FUNARY:
    return snprintf(buffer, size, "%s %s,%s,%s", m, rm, rd, rs1);
  case RISCV_FMT_FRN:
    return snprintf(buffer, size, "%s %s,%s,%s", m, rd, rs1, rs2);
  default:
    return snprintf(buffer, size, "%s %s,%s", m, rd, rs1);
  }
}

static int print_operands(const RiscvInst *x, const char *m, char *buffer,
                          size_t size) {
  char csr_buffer[16];
  long long imm = (long long)x->imm;
  const char *rd = REG_NAMES[x->rd & 31];
  const char *rs1 = REG_NAMES[x->rs1 & 31];
  const char *rs2 = REG_NAMES[x->rs2 & 31];
  const char *csr = csr_text(x->csr, csr_buffer, sizeof(csr_buffer));
  if (riscv_op_is_float(x->op)) {
    return print_float(x, m, buffer, size);
  }
  switch (riscv_op_info(x->op)->format) {
  case RISCV_FMT_R:
    return snprintf(buffer, size, "%s %s,%s,%s", m, rd, rs1, rs2);
  case RISCV_FMT_I:
  case RISCV_FMT_SHIFT:
  case RISCV_FMT_RNUM:
    return snprintf(buffer, size, "%s %s,%s,%lld", m, rd, rs1, imm);
  case RISCV_FMT_RBS:
    return snprintf(buffer, size, "%s %s,%s,%s,%lld", m, rd, rs1, rs2, imm);
  case RISCV_FMT_RS:
    return snprintf(buffer, size, "%s %s,%s", m, rs1, rs2);
  case RISCV_FMT_CBO:
    return snprintf(buffer, size, "%s (%s)", m, rs1);
  case RISCV_FMT_LOAD:
    return snprintf(buffer, size, "%s %s,%lld(%s)", m, rd, imm, rs1);
  case RISCV_FMT_S:
    return snprintf(buffer, size, "%s %s,%lld(%s)", m, rs2, imm, rs1);
  case RISCV_FMT_B:
    return snprintf(buffer, size, "%s %s,%s,%lld", m, rs1, rs2, imm);
  case RISCV_FMT_U:
  case RISCV_FMT_J:
    return snprintf(buffer, size, "%s %s,%lld", m, rd, imm);
  case RISCV_FMT_CSR:
    return snprintf(buffer, size, "%s %s,%s,%s", m, rd, csr, rs1);
  case RISCV_FMT_CSR_IMM:
    return snprintf(buffer, size, "%s %s,%s,%lld", m, rd, csr, imm);
  case RISCV_FMT_UNARY:
    return snprintf(buffer, size, "%s %s,%s", m, rd, rs1);
  case RISCV_FMT_SPAIR:
    return snprintf(buffer, size, "%s %s,%s", m, rs1, rs2);
  case RISCV_FMT_STACK:
    return print_stack(x, m, buffer, size);
  case RISCV_FMT_JT:
    return snprintf(buffer, size, "%s %lld", m, imm);
  case RISCV_FMT_AMO:
  case RISCV_FMT_LR:
    return print_atomic(x, m, buffer, size);
  default:
    return snprintf(buffer, size, "%s%s", m,
                    x->op == RISCV_OP_FENCE ? " iorw,iorw" : "");
  }
}

static int sixteen_valid(const RiscvInst *inst) {
  static const RiscvExtSet all = RISCV_EXT_I | RISCV_EXT_M | RISCV_EXT_C |
                              RISCV_EXT_ZBA | RISCV_EXT_ZBB | RISCV_EXT_ZCB |
                              RISCV_EXT_ZCMP | RISCV_EXT_ZCMT;
  RiscvIsa isa;
  uint16_t half;
  isa.extensions = all;
  isa.xlen = 64;
  if (riscv_compress(&isa, inst, &half)) {
    return 1;
  }
  isa.xlen = 32;
  return riscv_compress(&isa, inst, &half);
}

static int inst_valid(const RiscvInst *inst) {
  const RiscvOpInfo *info = riscv_op_info(inst->op);
  uint32_t word;
  if (!info) {
    return 0;
  }
  if (info->format == RISCV_FMT_STACK || info->format == RISCV_FMT_SPAIR ||
      info->format == RISCV_FMT_JT) {
    return sixteen_valid(inst);
  }
  return riscv_encode(64, inst, &word) || riscv_encode(32, inst, &word);
}

static int finish(int n, size_t size) {
  return n < 0 || (size_t)n >= size ? -1 : n;
}

int riscv_format(const RiscvInst *inst, char *buffer, size_t size) {
  if (!inst || !buffer || !inst_valid(inst)) {
    return -1;
  }
  return finish(
      print_operands(inst, riscv_op_info(inst->op)->mnemonic, buffer, size),
      size);
}

static int print_alias(const RiscvInst *x, char *buffer, size_t size) {
  const char *rd = REG_NAMES[x->rd & 31];
  const char *rs1 = REG_NAMES[x->rs1 & 31];
  long long imm = (long long)x->imm;
  switch (x->op) {
  case RISCV_OP_ADDI:
    if (x->rd == 0 && x->rs1 == 0 && imm == 0) {
      return snprintf(buffer, size, "nop");
    }
    return imm == 0 ? snprintf(buffer, size, "mv %s,%s", rd, rs1) : -1;
  case RISCV_OP_ADDIW:
    return imm == 0 ? snprintf(buffer, size, "sext.w %s,%s", rd, rs1) : -1;
  case RISCV_OP_ADD:
    return x->rs1 == 0
               ? snprintf(buffer, size, "mv %s,%s", rd, REG_NAMES[x->rs2 & 31])
               : -1;
  case RISCV_OP_JALR:
    if (x->rd == 0 && x->rs1 == RISCV_RA && imm == 0) {
      return snprintf(buffer, size, "ret");
    }
    return x->rd == 0 && imm == 0 ? snprintf(buffer, size, "jr %s", rs1) : -1;
  case RISCV_OP_JAL:
    return x->rd == 0 ? snprintf(buffer, size, "j %lld", imm) : -1;
  case RISCV_OP_BEQ:
  case RISCV_OP_BNE:
    return x->rs2 == 0 ? snprintf(buffer, size, "%s %s,%lld",
                                  x->op == RISCV_OP_BEQ ? "beqz" : "bnez", rs1,
                                  imm)
                       : -1;
  default:
    return -1;
  }
}

static int print_named16(const RiscvInst *x, const char *name, char *buffer,
                         size_t size) {
  const char *rd = REG_NAMES[x->rd & 31];
  const char *rs1 = REG_NAMES[x->rs1 & 31];
  const char *rs2 = REG_NAMES[x->rs2 & 31];
  long long imm = (long long)x->imm;
  const RiscvOpInfo *info = riscv_op_info(x->op);
  if (info->format == RISCV_FMT_STACK || info->format == RISCV_FMT_SPAIR ||
      info->format == RISCV_FMT_JT) {
    return print_operands(x, name, buffer, size);
  }
  switch (x->op) {
  case RISCV_OP_LBU:
  case RISCV_OP_LHU:
  case RISCV_OP_LH:
    return snprintf(buffer, size, "%s %s,%lld(%s)", name, rd, imm, rs1);
  case RISCV_OP_SB:
  case RISCV_OP_SH:
    return snprintf(buffer, size, "%s %s,%lld(%s)", name, rs2, imm, rs1);
  case RISCV_OP_MUL:
    return snprintf(buffer, size, "%s %s,%s", name, rd, rs2);
  default:
    return snprintf(buffer, size, "%s %s", name, rd);
  }
}

static int named16(const char *name) {
  static const char *const names[] = {
      "c.lbu",    "c.lhu",    "c.lh",     "c.sb",    "c.sh",
      "c.zext.b", "c.sext.b", "c.zext.h", "c.sext.h", "c.zext.w",
      "c.not",    "c.mul"};
  size_t i;
  if (strncmp(name, "cm.", 3) == 0) {
    return 1;
  }
  for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    if (strcmp(names[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

int riscv_format16(const RiscvIsa *isa, uint16_t half, char *buffer,
                   size_t size) {
  RiscvInst x;
  const char *name = riscv_compressed_name(isa, half);
  int n;
  if (!name || !buffer || !riscv_decode16(isa, half, &x)) {
    return -1;
  }
  if (named16(name)) {
    return finish(print_named16(&x, name, buffer, size), size);
  }
  n = print_alias(&x, buffer, size);
  if (n < 0) {
    n = print_operands(&x, riscv_op_info(x.op)->mnemonic, buffer, size);
  }
  return finish(n, size);
}

static int format_in_isa(const RiscvIsa *isa, const RiscvInst *x,
                         char *buffer, size_t size) {
  int was = riscv_float_in_x();
  int n;
  riscv_set_float_in_x(riscv_isa_float_in_x(isa));
  n = riscv_format(x, buffer, size);
  riscv_set_float_in_x(was);
  return n;
}

int riscv_format_word(const RiscvIsa *isa, uint32_t word, char *buffer,
                      size_t size) {
  RiscvInst x;
  if (riscv_instruction_length(word & 0xFFFFu) == 2) {
    return riscv_format16(isa, (uint16_t)(word & 0xFFFFu), buffer, size);
  }
  if (!buffer) {
    return -1;
  }
  if (!riscv_decode_isa(isa, word, &x)) {
    return isa && (isa->extensions & RISCV_EXT_ZVE32X)
               ? riscv_vector_format(isa, word, buffer, size)
               : -1;
  }
  return format_in_isa(isa, &x, buffer, size);
}
