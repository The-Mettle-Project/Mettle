#include "codegen/binary/riscv.h"
#include "codegen/binary/riscv_asm.h"
#include "codegen/binary/riscv_emit.h"
#include "codegen/binary_emitter.h"
#include "codegen/flat_emitter.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

static void check(int ok, const char *fmt, ...) {
  if (ok) {
    g_pass++;
    return;
  }
  g_fail++;
  {
    va_list ap;
    printf("FAIL: ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
  }
}

#define UART 0x10000000
#define TEST_DEVICE 0x100000
#define STACK_SIZE (128 * 1024)
#define FATAL_CODE 99
#define CSR_MTVEC 0x305
#define CSR_MSCRATCH 0x340
#define CSR_MEPC 0x341
#define CSR_MCAUSE 0x342
#define FAR_FILLER 1200000u
#define NEAR_FILLER 6000u

static uint64_t mask_x(int xlen, uint64_t v) {
  return xlen == 32 ? (v & 0xFFFFFFFFu) : v;
}

static int64_t sext_bits(uint64_t v, int bits) {
  uint64_t m = bits == 64 ? ~(uint64_t)0 : (((uint64_t)1 << bits) - 1);
  uint64_t sign = (uint64_t)1 << (bits - 1);
  v &= m;
  if (v & sign) {
    return -(int64_t)((~v & m) + 1);
  }
  return (int64_t)v;
}

static int64_t sx(int xlen, uint64_t v) { return sext_bits(v, xlen); }

static int64_t asr64(int64_t v, int n) {
  if (v >= 0) {
    return v >> n;
  }
  return -1 - ((-1 - v) >> n);
}

static int emit_filler(RiscvEmit *e, size_t n) {
  unsigned char *zeros = calloc(n ? n : 1, 1);
  int ok = zeros && riscv_emit_data(e, zeros, n);
  free(zeros);
  return ok;
}

static uint32_t word_at(const RiscvEmit *e, size_t off) {
  const unsigned char *b = e->code + off;
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

static int dec(const RiscvEmit *e, size_t off, RiscvInst *inst) {
  if (off + 4 > e->code_size) {
    return 0;
  }
  return riscv_decode(e->xlen, word_at(e, off), inst);
}

static RiscvIsa c_isa(int xlen) {
  RiscvIsa isa;
  isa.xlen = xlen;
  isa.extensions = RISCV_EXT_DEFAULT | RISCV_EXT_C;
  return isa;
}

static void init_c(RiscvEmit *e, int xlen) {
  RiscvIsa isa = c_isa(xlen);
  riscv_emit_init_isa(e, &isa);
}

static int dec_any(const RiscvEmit *e, size_t off, RiscvInst *inst,
                   size_t *len) {
  RiscvIsa isa = c_isa(e->xlen);
  uint16_t half;
  if (off + 2 > e->code_size) return 0;
  half = (uint16_t)(e->code[off] | (e->code[off + 1] << 8));
  if (riscv_instruction_length(half) == 2) {
    *len = 2;
    return riscv_decode16(&isa, half, inst);
  }
  *len = 4;
  return dec(e, off, inst);
}

static void emit_fill_c(RiscvEmit *e, size_t n) {
  RiscvInst nop;
  memset(&nop, 0, sizeof nop);
  nop.op = RISCV_OP_ADDI;
  emit_filler(e, n & ~(size_t)3);
  if (n & 2) riscv_emit_compressed(e, "c.nop", &nop);
}

static RiscvOp inverse_of(RiscvOp op) {
  switch (op) {
  case RISCV_OP_BEQ: return RISCV_OP_BNE;
  case RISCV_OP_BNE: return RISCV_OP_BEQ;
  case RISCV_OP_BLT: return RISCV_OP_BGE;
  case RISCV_OP_BGE: return RISCV_OP_BLT;
  case RISCV_OP_BLTU: return RISCV_OP_BGEU;
  case RISCV_OP_BGEU: return RISCV_OP_BLTU;
  default: return RISCV_OP_INVALID;
  }
}

static int64_t branch_target(const RiscvEmit *e, const RiscvItem *it) {
  RiscvInst a, b, c;
  int64_t off = (int64_t)it->offset;
  int t6 = riscv_abi(e->xlen)->scratch0;
  if (!dec(e, it->offset, &a)) return -1;
  if (it->size == 4) {
    return a.op == it->inst.op && a.rs1 == it->inst.rs1 &&
                   a.rs2 == it->inst.rs2
               ? off + a.imm
               : -1;
  }
  if (a.op != inverse_of(it->inst.op) || a.rs1 != it->inst.rs1 ||
      a.rs2 != it->inst.rs2 || a.imm != (int64_t)it->size) {
    return -1;
  }
  if (!dec(e, it->offset + 4, &b)) return -1;
  if (it->size == 8) {
    return b.op == RISCV_OP_JAL && b.rd == 0 ? off + 4 + b.imm : -1;
  }
  if (!dec(e, it->offset + 8, &c)) return -1;
  if (b.op != RISCV_OP_AUIPC || b.rd != t6 || c.op != RISCV_OP_JALR ||
      c.rd != 0 || c.rs1 != t6) {
    return -1;
  }
  return off + 4 + b.imm * 4096 + c.imm;
}

static int64_t jump_target(const RiscvEmit *e, const RiscvItem *it,
                           int link) {
  RiscvInst a, b;
  int64_t off = (int64_t)it->offset;
  int via = link == RISCV_RA ? RISCV_RA : (int)riscv_abi(e->xlen)->scratch0;
  if (!dec(e, it->offset, &a)) return -1;
  if (it->size == 4) {
    return a.op == RISCV_OP_JAL && a.rd == link ? off + a.imm : -1;
  }
  if (!dec(e, it->offset + 4, &b)) return -1;
  if (a.op != RISCV_OP_AUIPC || a.rd != via || b.op != RISCV_OP_JALR ||
      b.rd != link || b.rs1 != via) {
    return -1;
  }
  return off + a.imm * 4096 + b.imm;
}

enum { K_BRANCH, K_JUMP, K_CALL };

static void relax_case(int xlen, int kind, int backward, size_t filler,
                       size_t want) {
  static const char *names[] = {"branch", "jump", "call"};
  RiscvEmit e;
  int label;
  size_t idx = 0;
  int64_t target = -1;
  riscv_emit_init(&e, xlen);
  label = riscv_new_label(&e);
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 1);
  if (backward) {
    riscv_bind_label(&e, label);
    emit_filler(&e, filler);
  }
  idx = e.item_count;
  if (kind == K_BRANCH) {
    riscv_emit_branch(&e, RISCV_OP_BLT, RISCV_A0, RISCV_A1, label);
  } else if (kind == K_JUMP) {
    riscv_emit_jump(&e, label);
  } else {
    riscv_emit_call(&e, label);
  }
  if (!backward) {
    emit_filler(&e, filler);
    riscv_bind_label(&e, label);
  }
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 2);
  if (!riscv_emit_finalize(&e)) {
    check(0, "rv%d %s %s filler %zu: finalize failed: %s", xlen, names[kind],
          backward ? "back" : "fwd", filler, riscv_error_reason(&e));
    riscv_emit_free(&e);
    return;
  }
  check(e.items[idx].size == want, "rv%d %s %s filler %zu: size %zu, want %zu",
        xlen, names[kind], backward ? "back" : "fwd", filler,
        e.items[idx].size, want);
  if (kind == K_BRANCH) {
    target = branch_target(&e, &e.items[idx]);
  } else {
    target = jump_target(&e, &e.items[idx],
                         kind == K_CALL ? RISCV_RA : RISCV_ZERO);
  }
  check(target == (int64_t)riscv_label_offset(&e, label),
        "rv%d %s %s filler %zu: lands at %lld, label at %zu", xlen,
        names[kind], backward ? "back" : "fwd", filler, (long long)target,
        riscv_label_offset(&e, label));
  riscv_emit_free(&e);
}

static void check_relaxation(int xlen) {
  relax_case(xlen, K_BRANCH, 0, 4088, 4);
  relax_case(xlen, K_BRANCH, 0, 4092, 8);
  relax_case(xlen, K_BRANCH, 1, 4096, 4);
  relax_case(xlen, K_BRANCH, 1, 4100, 8);
  relax_case(xlen, K_BRANCH, 0, 1048568, 8);
  relax_case(xlen, K_BRANCH, 0, 1048572, 12);
  relax_case(xlen, K_BRANCH, 1, 1048572, 8);
  relax_case(xlen, K_BRANCH, 1, 1048576, 12);
  relax_case(xlen, K_JUMP, 0, 1048568, 4);
  relax_case(xlen, K_JUMP, 0, 1048572, 8);
  relax_case(xlen, K_JUMP, 1, 1048576, 4);
  relax_case(xlen, K_JUMP, 1, 1048580, 8);
  relax_case(xlen, K_CALL, 0, 1048568, 4);
  relax_case(xlen, K_CALL, 0, 1048572, 8);
  relax_case(xlen, K_CALL, 1, 1048576, 4);
  relax_case(xlen, K_CALL, 1, 1048580, 8);
}

static void check_inversion(int xlen) {
  static const RiscvOp ops[] = {RISCV_OP_BEQ, RISCV_OP_BNE,  RISCV_OP_BLT,
                                RISCV_OP_BGE, RISCV_OP_BLTU, RISCV_OP_BGEU};
  size_t i;
  for (i = 0; i < 6; i++) {
    RiscvEmit e;
    RiscvInst first;
    int label;
    riscv_emit_init(&e, xlen);
    label = riscv_new_label(&e);
    riscv_emit_branch(&e, ops[i], RISCV_S2, RISCV_A7, label);
    emit_filler(&e, 8000);
    riscv_bind_label(&e, label);
    if (!riscv_emit_finalize(&e) || !dec(&e, 0, &first)) {
      check(0, "rv%d inversion %d: finalize/decode failed", xlen, (int)i);
      riscv_emit_free(&e);
      continue;
    }
    check(first.op == inverse_of(ops[i]) && first.op != ops[i] &&
              first.rs1 == RISCV_S2 && first.rs2 == RISCV_A7 &&
              first.imm == 8,
          "rv%d: long %s is not inverted (got %s imm %lld)", xlen,
          riscv_op_info(ops[i])->mnemonic, riscv_op_info(first.op)
              ? riscv_op_info(first.op)->mnemonic : "?",
          (long long)first.imm);
    riscv_emit_free(&e);
  }
}

static void check_labels(int xlen) {
  RiscvEmit e;
  int l1, l2, l3, l4, unbound;
  unsigned char data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  riscv_emit_init(&e, xlen);
  l1 = riscv_new_label(&e);
  l2 = riscv_new_label(&e);
  l3 = riscv_new_label(&e);
  l4 = riscv_new_label(&e);
  unbound = riscv_new_label(&e);
  check(l1 == 0 && l2 == 1 && unbound == 4, "rv%d: label ids", xlen);
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  riscv_bind_label(&e, l1);
  riscv_emit_align(&e, 16);
  riscv_bind_label(&e, l2);
  riscv_emit_data(&e, data, sizeof data);
  riscv_bind_label(&e, l3);
  riscv_emit_label_address(&e, RISCV_A3, l1);
  riscv_bind_label(&e, l4);
  check(riscv_emit_finalize(&e), "rv%d: label program finalizes: %s", xlen,
        riscv_error_reason(&e));
  check(riscv_label_offset(&e, l1) == 12, "rv%d: l1 at 12", xlen);
  check(riscv_label_offset(&e, l2) == 16, "rv%d: l2 at 16 after align",
        xlen);
  check(riscv_label_offset(&e, l3) == 24, "rv%d: l3 at 24", xlen);
  check(riscv_label_offset(&e, l4) == 32, "rv%d: l4 at 32", xlen);
  check(riscv_label_offset(&e, unbound) == (size_t)-1,
        "rv%d: unbound label has no offset", xlen);
  check(e.code_size == 32, "rv%d: code size 32", xlen);
  {
    RiscvInst nop, hi, lo;
    check(dec(&e, 12, &nop) && nop.op == RISCV_OP_ADDI && nop.rd == 0 &&
              nop.rs1 == 0 && nop.imm == 0,
          "rv%d: align pads with addi zero,zero,0", xlen);
    check(memcmp(e.code + 16, data, 8) == 0, "rv%d: data copied", xlen);
    check(dec(&e, 24, &hi) && dec(&e, 28, &lo) && hi.op == RISCV_OP_AUIPC &&
              hi.rd == RISCV_A3 && lo.op == RISCV_OP_ADDI &&
              lo.rd == RISCV_A3 && lo.rs1 == RISCV_A3 &&
              24 + hi.imm * 4096 + lo.imm == 12,
          "rv%d: label_address resolves to its label", xlen);
  }
  riscv_emit_free(&e);
}

static int interp(int xlen, const RiscvEmit *e, uint64_t *regs, int only_rd,
                  int *count) {
  size_t off;
  *count = 0;
  for (off = 0; off < e->code_size; off += 4) {
    RiscvInst in;
    uint64_t r;
    if (!dec(e, off, &in)) return 0;
    switch (in.op) {
    case RISCV_OP_LUI:
      r = (uint64_t)sext_bits((uint64_t)in.imm << 12, 32);
      break;
    case RISCV_OP_ADDI:
      r = regs[in.rs1] + (uint64_t)in.imm;
      break;
    case RISCV_OP_ADDIW:
      r = (uint64_t)sext_bits(regs[in.rs1] + (uint64_t)in.imm, 32);
      break;
    case RISCV_OP_SLLI:
      r = regs[in.rs1] << in.imm;
      break;
    case RISCV_OP_ADD:
      r = regs[in.rs1] + regs[in.rs2];
      break;
    default:
      return 0;
    }
    if (only_rd >= 0 && in.rd != only_rd) return 0;
    if (in.rd != 0) regs[in.rd] = mask_x(xlen, r);
    (*count)++;
  }
  return 1;
}

static void check_load_imm_value(int xlen, int64_t value, int want_count) {
  RiscvEmit e;
  uint64_t regs[32];
  int count = 0;
  memset(regs, 0, sizeof regs);
  riscv_emit_init(&e, xlen);
  riscv_emit_load_imm(&e, RISCV_A5, value);
  if (!riscv_emit_finalize(&e)) {
    check(0, "rv%d load_imm %llx failed: %s", xlen, (unsigned long long)value,
          riscv_error_reason(&e));
    riscv_emit_free(&e);
    return;
  }
  check(interp(xlen, &e, regs, RISCV_A5, &count),
        "rv%d load_imm %llx: unexpected instruction or register", xlen,
        (unsigned long long)value);
  check(regs[RISCV_A5] == mask_x(xlen, (uint64_t)value),
        "rv%d load_imm %llx: evaluates to %llx", xlen,
        (unsigned long long)value, (unsigned long long)regs[RISCV_A5]);
  if (want_count > 0) {
    check(count == want_count, "rv%d load_imm %llx: %d instructions, want %d",
          xlen, (unsigned long long)value, count, want_count);
  }
  riscv_emit_free(&e);
}

static void check_load_imm_shapes(void) {
  RiscvEmit e;
  RiscvInst a, b;
  riscv_emit_init(&e, 32);
  riscv_emit_load_imm(&e, RISCV_T0, 2048);
  riscv_emit_finalize(&e);
  check(e.code_size == 8 && dec(&e, 0, &a) && dec(&e, 4, &b) &&
            a.op == RISCV_OP_LUI && a.imm == 1 && b.op == RISCV_OP_ADDI &&
            b.imm == -2048 && b.rs1 == RISCV_T0,
        "rv32 load_imm 2048 = lui 1; addi -2048");
  riscv_emit_free(&e);
  riscv_emit_init(&e, 64);
  riscv_emit_load_imm(&e, RISCV_T0, 0x7ffff800);
  riscv_emit_finalize(&e);
  check(e.code_size == 8 && dec(&e, 0, &a) && dec(&e, 4, &b) &&
            a.op == RISCV_OP_LUI && (a.imm & 0xFFFFF) == 0x80000 &&
            b.op == RISCV_OP_ADDIW && b.imm == -2048,
        "rv64 load_imm 0x7ffff800 = lui 0x80000; addiw -2048");
  riscv_emit_free(&e);
  riscv_emit_init(&e, 64);
  riscv_emit_load_imm(&e, RISCV_T0, 0x1000);
  riscv_emit_finalize(&e);
  check(e.code_size == 4 && dec(&e, 0, &a) && a.op == RISCV_OP_LUI &&
            a.imm == 1,
        "rv64 load_imm 0x1000 = lui 1");
  riscv_emit_free(&e);
  riscv_emit_init(&e, 32);
  riscv_emit_load_imm(&e, RISCV_T0, -2048);
  riscv_emit_finalize(&e);
  check(e.code_size == 4 && dec(&e, 0, &a) && a.op == RISCV_OP_ADDI &&
            a.rs1 == 0 && a.imm == -2048,
        "rv32 load_imm -2048 = addi");
  riscv_emit_free(&e);
  riscv_emit_init(&e, 32);
  riscv_emit_load_imm(&e, RISCV_T0, 0xffffffffLL);
  riscv_emit_finalize(&e);
  check(e.code_size == 4 && dec(&e, 0, &a) && a.op == RISCV_OP_ADDI &&
            a.imm == -1,
        "rv32 load_imm 0xffffffff = addi -1");
  riscv_emit_free(&e);
}

static void check_load_imm(void) {
  static const int64_t v32[] = {0,          1,          -1,        2047,
                                2048,       -2048,      -2049,     0xfff,
                                0x1000,     0x7ffff7ff, 0x7ffff800, 0x7fffffff,
                                -2147483647 - 1, 0xffffffffLL, 0x80000000LL,
                                0x12345678, 0xdeadbeefLL};
  static const int64_t v64[] = {
      0x100000000LL, 0x7fffffffffffffffLL, (int64_t)0x8000000000000000ULL,
      0x123456789abcdef0LL, (int64_t)0xfedcba9876543210ULL,
      0x80000800LL, 0xfffff800LL, 0x00000fffffffffffLL, 1LL << 44,
      (1LL << 44) - 1, -(1LL << 44), 0x7ffffffff800LL};
  size_t i;
  uint64_t seed = 0x9e3779b97f4a7c15ULL;
  check_load_imm_shapes();
  for (i = 0; i < sizeof v32 / sizeof v32[0]; i++) {
    check_load_imm_value(32, v32[i], 0);
    check_load_imm_value(64, v32[i], 0);
  }
  for (i = 0; i < sizeof v64 / sizeof v64[0]; i++) {
    check_load_imm_value(64, v64[i], 0);
  }
  for (i = 0; i < 2000; i++) {
    seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
    check_load_imm_value(64, (int64_t)(seed ^ (seed >> 29)), 0);
    check_load_imm_value(32, sext_bits(seed >> 17, 32), 0);
  }
  check_load_imm_value(64, -2147483647 - 1, 1);
  check_load_imm_value(64, 0x80000000LL, 0);
}

static void check_add_imm_and_offsets(int xlen) {
  RiscvEmit e;
  uint64_t regs[32];
  int count = 0;
  RiscvInst last;

  riscv_emit_init(&e, xlen);
  riscv_emit_add_imm(&e, RISCV_S1, RISCV_S1, 0);
  check(e.item_count == 0, "rv%d add_imm 0 to itself emits nothing", xlen);
  riscv_emit_add_imm(&e, RISCV_S1, RISCV_S2, 0);
  riscv_emit_add_imm(&e, RISCV_SP, RISCV_SP, -70000);
  riscv_emit_add_imm(&e, RISCV_A0, RISCV_SP, 2047);
  riscv_emit_finalize(&e);
  memset(regs, 0, sizeof regs);
  regs[RISCV_SP] = 0x80100000u;
  regs[RISCV_S2] = 77;
  check(interp(xlen, &e, regs, -1, &count) && regs[RISCV_S1] == 77 &&
            regs[RISCV_SP] == 0x80100000u - 70000 &&
            regs[RISCV_A0] == 0x80100000u - 70000 + 2047,
        "rv%d add_imm results", xlen);
  check(count == 1 + 3 + 1, "rv%d add_imm instruction count %d", xlen, count);
  riscv_emit_free(&e);

  riscv_emit_init(&e, xlen);
  riscv_emit_load(&e, RISCV_OP_LW, RISCV_A0, RISCV_SP, 65536 + 2047);
  riscv_emit_finalize(&e);
  memset(regs, 0, sizeof regs);
  regs[RISCV_SP] = 0x80000000u;
  check(e.code_size == 12 && dec(&e, 8, &last) && last.op == RISCV_OP_LW &&
            last.rs1 == RISCV_T6 && last.rd == RISCV_A0,
        "rv%d large load offset shape", xlen);
  e.code_size = 8;
  check(interp(xlen, &e, regs, RISCV_T6, &count) &&
            mask_x(xlen, regs[RISCV_T6] + (uint64_t)last.imm) ==
                0x80000000u + 65536 + 2047,
        "rv%d large load offset address", xlen);
  e.code_size = 12;
  riscv_emit_free(&e);

  riscv_emit_init(&e, xlen);
  riscv_emit_store(&e, RISCV_OP_SW, RISCV_A1, RISCV_S0, -70001);
  riscv_emit_finalize(&e);
  memset(regs, 0, sizeof regs);
  regs[RISCV_S0] = 0x80100000u;
  check(e.code_size == 12 && dec(&e, 8, &last) && last.op == RISCV_OP_SW &&
            last.rs1 == RISCV_T6 && last.rs2 == RISCV_A1,
        "rv%d large store offset shape", xlen);
  e.code_size = 8;
  check(interp(xlen, &e, regs, RISCV_T6, &count) &&
            mask_x(xlen, regs[RISCV_T6] + (uint64_t)last.imm) ==
                0x80100000u - 70001,
        "rv%d large store offset address", xlen);
  e.code_size = 12;
  riscv_emit_free(&e);

  if (xlen == 64) {
    size_t n;
    riscv_emit_init(&e, 64);
    riscv_emit_load(&e, RISCV_OP_LD, RISCV_A0, RISCV_S0, 0x123456789LL);
    riscv_emit_finalize(&e);
    n = e.code_size;
    check(n >= 12 && dec(&e, n - 4, &last) && last.op == RISCV_OP_LD &&
              last.imm == 0 && last.rs1 == RISCV_T6,
          "rv64 offset beyond 32 bits uses load_imm + add, displacement 0");
    memset(regs, 0, sizeof regs);
    regs[RISCV_S0] = 0x80000000u;
    e.code_size = n - 4;
    check(interp(64, &e, regs, RISCV_T6, &count) &&
              regs[RISCV_T6] == 0x80000000u + 0x123456789ULL,
          "rv64 far offset address");
    e.code_size = n;
    riscv_emit_free(&e);
    riscv_emit_init(&e, 64);
    riscv_emit_load(&e, RISCV_OP_LD, RISCV_A0, RISCV_S0, 0x7ffff900LL);
    riscv_emit_finalize(&e);
    n = e.code_size;
    memset(regs, 0, sizeof regs);
    regs[RISCV_S0] = 0x80000000u;
    dec(&e, n - 4, &last);
    e.code_size = n - 4;
    check(interp(64, &e, regs, RISCV_T6, &count) &&
              regs[RISCV_T6] + (uint64_t)last.imm == 0x80000000u + 0x7ffff900u,
          "rv64 offset 0x7ffff900 address");
    e.code_size = n;
    riscv_emit_free(&e);
  }
}

enum { KC_BEQZ, KC_BNEZ, KC_J, KC_JAL };

static size_t relax_c(int xlen, int kind, int backward, size_t filler,
                      int64_t *delta_out) {
  RiscvEmit e;
  int label;
  size_t idx, at, len;
  RiscvInst a, b;
  int64_t target = -1;
  init_c(&e, xlen);
  label = riscv_new_label(&e);
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_S0, RISCV_ZERO, 1);
  if (backward) {
    riscv_bind_label(&e, label);
    emit_fill_c(&e, filler);
  }
  idx = e.item_count;
  if (kind == KC_BEQZ || kind == KC_BNEZ) {
    riscv_emit_branch(&e, kind == KC_BEQZ ? RISCV_OP_BEQ : RISCV_OP_BNE,
                      RISCV_S0, RISCV_ZERO, label);
  } else if (kind == KC_J) {
    riscv_emit_jump(&e, label);
  } else {
    riscv_emit_call(&e, label);
  }
  if (!backward) {
    emit_fill_c(&e, filler);
    riscv_bind_label(&e, label);
  }
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_S0, RISCV_ZERO, 2);
  if (!riscv_emit_finalize(&e)) {
    check(0, "rv%d C relax kind %d filler %zu: %s", xlen, kind, filler,
          riscv_error_reason(&e));
    riscv_emit_free(&e);
    return 0;
  }
  at = e.items[idx].offset;
  *delta_out = (int64_t)riscv_label_offset(&e, label) - (int64_t)at;
  if (dec_any(&e, at, &a, &len) && a.op == RISCV_OP_AUIPC &&
      e.items[idx].size == 8 && dec_any(&e, at + 4, &b, &len) &&
      b.op == RISCV_OP_JALR) {
    target = (int64_t)at + a.imm * 4096 + b.imm;
  } else if (dec_any(&e, at, &a, &len)) {
    if (e.items[idx].size == len || (len == 2 && e.items[idx].size == 6) ||
        (len == 2 && e.items[idx].size == 10)) {
      if (e.items[idx].size == len) {
        target = (int64_t)at + a.imm;
      } else if (a.imm == (int64_t)e.items[idx].size &&
                 dec_any(&e, at + 2, &b, &len) && b.op == RISCV_OP_JAL) {
        target = (int64_t)at + 2 + b.imm;
      } else if (a.imm == (int64_t)e.items[idx].size &&
                 dec_any(&e, at + 2, &b, &len) && b.op == RISCV_OP_AUIPC) {
        RiscvInst c;
        target = dec_any(&e, at + 6, &c, &len) && c.op == RISCV_OP_JALR
                     ? (int64_t)at + 2 + b.imm * 4096 + c.imm
                     : -1;
      }
    }
  }
  check(target == (int64_t)riscv_label_offset(&e, label),
        "rv%d C relax kind %d %s filler %zu: lands at %lld, label at %zu",
        xlen, kind, backward ? "back" : "fwd", filler, (long long)target,
        riscv_label_offset(&e, label));
  len = e.items[idx].size;
  riscv_emit_free(&e);
  return len;
}

static void relax_c_case(int xlen, int kind, int backward, size_t filler,
                         size_t want, int64_t want_delta) {
  int64_t delta = 0;
  size_t got = relax_c(xlen, kind, backward, filler, &delta);
  check(got == want && delta == want_delta,
        "rv%d C kind %d %s filler %zu: size %zu delta %lld, want %zu %lld",
        xlen, kind, backward ? "back" : "fwd", filler, got, (long long)delta,
        want, (long long)want_delta);
}

static void check_relaxation_c(int xlen) {
  relax_c_case(xlen, KC_BEQZ, 0, 252, 2, 254);
  relax_c_case(xlen, KC_BEQZ, 0, 254, 4, 258);
  relax_c_case(xlen, KC_BNEZ, 1, 256, 2, -256);
  relax_c_case(xlen, KC_BNEZ, 1, 258, 4, -258);
  relax_c_case(xlen, KC_BEQZ, 0, 4090, 4, 4094);
  relax_c_case(xlen, KC_BEQZ, 0, 4092, 6, 4098);
  relax_c_case(xlen, KC_BNEZ, 1, 4096, 4, -4096);
  relax_c_case(xlen, KC_BNEZ, 1, 4098, 6, -4098);
  relax_c_case(xlen, KC_BEQZ, 0, 1048570, 6, 1048576);
  relax_c_case(xlen, KC_BEQZ, 0, 1048572, 10, 1048582);
  relax_c_case(xlen, KC_BNEZ, 1, 1048574, 6, -1048574);
  relax_c_case(xlen, KC_BNEZ, 1, 1048576, 10, -1048576);
  relax_c_case(xlen, KC_J, 0, 2044, 2, 2046);
  relax_c_case(xlen, KC_J, 0, 2046, 4, 2050);
  relax_c_case(xlen, KC_J, 1, 2048, 2, -2048);
  relax_c_case(xlen, KC_J, 1, 2050, 4, -2050);
  relax_c_case(xlen, KC_J, 0, 1048570, 4, 1048574);
  relax_c_case(xlen, KC_J, 0, 1048572, 8, 1048580);
  relax_c_case(xlen, KC_JAL, 0, 2044, xlen == 32 ? 2 : 4,
               xlen == 32 ? 2046 : 2048);
  relax_c_case(xlen, KC_JAL, 1, 2050, 4, -2050);
  if (xlen == 32) {
    relax_c_case(xlen, KC_JAL, 0, 2046, 4, 2050);
    relax_c_case(xlen, KC_JAL, 1, 2048, 2, -2048);
  }
}

static void check_c_every_offset(int xlen) {
  int kinds[3] = {KC_BNEZ, KC_J, KC_JAL};
  int64_t reach[3] = {256, 2048, 2048};
  int k, bad = 0, total = 0;
  for (k = 0; k < 3; k++) {
    int64_t d;
    if (kinds[k] == KC_JAL && xlen == 64) continue;
    for (d = -reach[k]; d < reach[k]; d += 2) {
      RiscvEmit e;
      RiscvInst got;
      size_t idx, len = 0;
      int label;
      init_c(&e, xlen);
      label = riscv_new_label(&e);
      if (d <= 0) {
        riscv_bind_label(&e, label);
        emit_fill_c(&e, (size_t)-d);
      }
      idx = e.item_count;
      if (kinds[k] == KC_BNEZ) {
        riscv_emit_branch(&e, RISCV_OP_BNE, RISCV_A5, RISCV_ZERO, label);
      } else if (kinds[k] == KC_J) {
        riscv_emit_jump(&e, label);
      } else {
        riscv_emit_call(&e, label);
      }
      if (d > 0) {
        emit_fill_c(&e, (size_t)(d - 2));
        riscv_bind_label(&e, label);
      }
      total++;
      if (!riscv_emit_finalize(&e) || e.items[idx].size != 2 ||
          !dec_any(&e, e.items[idx].offset, &got, &len) || len != 2 ||
          got.imm != d ||
          (int64_t)riscv_label_offset(&e, label) -
                  (int64_t)e.items[idx].offset != d) {
        if (bad++ < 3) {
          check(0, "rv%d C kind %d at distance %lld: size %zu, decoded %lld",
                xlen, kinds[k], (long long)d, e.items[idx].size,
                (long long)got.imm);
        }
      }
      riscv_emit_free(&e);
    }
  }
  check(bad == 0, "rv%d C: %d of %d short branches and jumps miss their label",
        xlen, bad, total);
}

static void check_c_not_short(int xlen) {
  RiscvEmit e;
  int l;
  size_t a, b;
  init_c(&e, xlen);
  l = riscv_new_label(&e);
  a = e.item_count;
  riscv_emit_branch(&e, RISCV_OP_BEQ, RISCV_T0, RISCV_ZERO, l);
  b = e.item_count;
  riscv_emit_branch(&e, RISCV_OP_BEQ, RISCV_S0, RISCV_S1, l);
  emit_filler(&e, 5000);
  riscv_bind_label(&e, l);
  check(riscv_emit_finalize(&e) && e.items[a].size == 8 &&
            e.items[b].size == 8,
        "rv%d C: beq t0,zero and beq s0,s1 over 5000 bytes take 8 bytes "
        "(got %zu, %zu)",
        xlen, e.items[a].size, e.items[b].size);
  riscv_emit_free(&e);
}

static void check_c_plain(int xlen) {
  RiscvEmit c, n;
  init_c(&c, xlen);
  riscv_emit_init(&n, xlen);
  riscv_emit_i(&c, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  riscv_emit_i(&n, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  riscv_emit_i(&c, RISCV_OP_ADDI, RISCV_A0, RISCV_A1, 1);
  riscv_emit_i(&c, RISCV_OP_SLLI, RISCV_ZERO, RISCV_ZERO, 31);
  check(c.items[0].size == 2 && n.items[0].size == 4 && c.items[1].size == 4 &&
            c.items[2].size == 4,
        "rv%d C: addi a0,a0,1 is 2 bytes with C, 4 without; addi a0,a1,1 "
        "and the HINT slli x0,x0,31 stay 4",
        xlen);
  check(riscv_emit_finalize(&c) && c.code_size == 10 &&
            c.code[0] == 0x05 && c.code[1] == 0x05,
        "rv%d C: c.addi a0,1 is 0x0505", xlen);
  riscv_emit_set_extensions(&n, RISCV_EXT_DEFAULT | RISCV_EXT_C);
  riscv_emit_i(&n, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  check(n.items[1].size == 2,
        "rv%d C: turning C on part-way applies to what follows", xlen);
  riscv_emit_free(&c);
  riscv_emit_free(&n);
}

static void check_c_align(int xlen) {
  RiscvEmit e;
  int l4, l16;
  init_c(&e, xlen);
  l4 = riscv_new_label(&e);
  l16 = riscv_new_label(&e);
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  riscv_emit_align(&e, 4);
  riscv_bind_label(&e, l4);
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  riscv_emit_align(&e, 16);
  riscv_bind_label(&e, l16);
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  check(riscv_emit_finalize(&e) && riscv_label_offset(&e, l4) == 4 &&
            riscv_label_offset(&e, l16) == 16 && e.code[2] == 0x01 &&
            e.code[3] == 0x00 && e.code[6] == 0x01 && e.code[7] == 0x00 &&
            word_at(&e, 8) == 0x13u && word_at(&e, 12) == 0x13u,
        "rv%d C: align pads with c.nop then nops", xlen);
  riscv_emit_free(&e);
  init_c(&e, xlen);
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  emit_filler(&e, 8);
  riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  check(riscv_emit_finalize(&e) && e.items[2].offset == 10,
        "rv%d C: code after data lands on an even address", xlen);
  riscv_emit_free(&e);
}

static int interp_c(int xlen, const RiscvEmit *e, uint64_t *regs,
                    size_t *bytes) {
  size_t off = 0, len = 0;
  while (off < e->code_size) {
    RiscvInst in;
    uint64_t r;
    if (!dec_any(e, off, &in, &len)) return 0;
    switch (in.op) {
    case RISCV_OP_LUI:
      r = (uint64_t)sext_bits((uint64_t)in.imm << 12, 32);
      break;
    case RISCV_OP_ADDI:
      r = regs[in.rs1] + (uint64_t)in.imm;
      break;
    case RISCV_OP_ADDIW:
      r = (uint64_t)sext_bits(regs[in.rs1] + (uint64_t)in.imm, 32);
      break;
    case RISCV_OP_SLLI:
      r = regs[in.rs1] << in.imm;
      break;
    case RISCV_OP_SRLI:
      r = mask_x(xlen, regs[in.rs1]) >> in.imm;
      break;
    case RISCV_OP_ADD:
      r = regs[in.rs1] + regs[in.rs2];
      break;
    default: return 0;
    }
    if (in.rd != 0) regs[in.rd] = mask_x(xlen, r);
    off += len;
  }
  *bytes = off;
  return 1;
}

static void check_c_value(int xlen, int64_t value) {
  RiscvEmit c, n;
  uint64_t regs[32];
  size_t bytes = 0;
  int reg = (int)((uint64_t)value % 3 == 0 ? RISCV_A5 : RISCV_T1);
  init_c(&c, xlen);
  riscv_emit_init(&n, xlen);
  riscv_emit_load_imm(&c, reg, value);
  riscv_emit_load_imm(&n, reg, value);
  if (!riscv_emit_finalize(&c) || !riscv_emit_finalize(&n)) {
    check(0, "rv%d C load_imm %llx: finalize failed", xlen,
          (unsigned long long)value);
  } else {
    memset(regs, 0, sizeof regs);
    check(interp_c(xlen, &c, regs, &bytes) &&
              regs[reg] == mask_x(xlen, (uint64_t)value),
          "rv%d C load_imm %llx: evaluates to %llx", xlen,
          (unsigned long long)value, (unsigned long long)regs[reg]);
    check(c.code_size <= n.code_size,
          "rv%d C load_imm %llx: %zu bytes, more than the %zu without C",
          xlen, (unsigned long long)value, c.code_size, n.code_size);
  }
  riscv_emit_free(&c);
  riscv_emit_free(&n);
}

static size_t c_imm_bytes(int xlen, int reg, int64_t value) {
  RiscvEmit e;
  size_t n;
  init_c(&e, xlen);
  riscv_emit_load_imm(&e, reg, value);
  n = riscv_emit_finalize(&e) ? e.code_size : 0;
  riscv_emit_free(&e);
  return n;
}

static void check_c_load_imm(void) {
  static const int64_t values[] = {
      0, 1, -1, 31, -32, 32, 2047, 2048, -2048, 4095, 0x1000, 0x1f000,
      0x20000, 31 << 7, 2047 << 7, 0x7ffff800, 0x7fffffff, 0xffffffffLL,
      -2147483647LL - 1, 0x80000000LL, 0x12345678};
  uint64_t seed = 0x2545f4914f6cdd1dULL;
  size_t i;
  for (i = 0; i < sizeof values / sizeof values[0]; i++) {
    check_c_value(32, values[i]);
    check_c_value(64, values[i]);
  }
  for (i = 0; i < 3000; i++) {
    seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
    check_c_value(64, (int64_t)(seed ^ (seed >> 29)));
    check_c_value(64, (int64_t)((seed >> 7) & 0xFFFF) << (seed >> 58));
    check_c_value(32, sext_bits(seed >> 17, 32));
    check_c_value(32,
                  sext_bits(((seed >> 9) & 0x7FF) << ((seed >> 59) & 15), 32));
  }
  check(c_imm_bytes(64, RISCV_A0, 31 << 7) == 4, "C load_imm 3968 in 4 bytes");
  check(c_imm_bytes(64, RISCV_A0, 2047 << 7) == 6,
        "C load_imm 0x3ff80 in 6 bytes");
  check(c_imm_bytes(64, RISCV_A0, 0xffffffffLL) == 4,
        "C load_imm 0xffffffff in 4 bytes on RV64");
  check(c_imm_bytes(32, RISCV_A0, 0x1000) == 2, "C load_imm 0x1000 in 2 bytes");
  check(c_imm_bytes(64, RISCV_A0, 1LL << 40) == 4,
        "C load_imm 2^40 in 4 bytes");
}

static void check_c_add_imm(int xlen) {
  static const int64_t values[] = {2048, -2049, 3000, -3000, 4094, -4096,
                                   4095, -4097, 70000, -70000, 2078};
  size_t i;
  for (i = 0; i < sizeof values / sizeof values[0]; i++) {
    RiscvEmit e;
    uint64_t regs[32];
    size_t bytes = 0;
    int rd;
    for (rd = 0; rd < 2; rd++) {
      int dst = rd ? RISCV_A0 : RISCV_SP;
      init_c(&e, xlen);
      riscv_emit_add_imm(&e, dst, RISCV_SP, values[i]);
      memset(regs, 0, sizeof regs);
      regs[RISCV_SP] = 0x80100000u;
      check(riscv_emit_finalize(&e) && interp_c(xlen, &e, regs, &bytes) &&
                regs[dst] == mask_x(xlen, 0x80100000u + (uint64_t)values[i]),
            "rv%d C add_imm %lld into %s", xlen, (long long)values[i],
            rd ? "a0" : "sp");
      if (values[i] == 2078 && rd) {
        check(bytes == 6, "rv%d C add_imm %lld: two addi in 6 bytes, got %zu",
              xlen, (long long)values[i], bytes);
      }
      riscv_emit_free(&e);
    }
  }
}

static void check_c_errors(int xlen) {
  RiscvEmit e;
  RiscvInst x;
  int label;
  memset(&x, 0, sizeof x);
  x.op = RISCV_OP_ADDI;
  x.rd = RISCV_A0;
  x.rs1 = RISCV_A0;
  x.imm = 40;
  init_c(&e, xlen);
  check(!riscv_emit_compressed(&e, "c.addi", &x) &&
            strstr(riscv_error_reason(&e), "c.addi"),
        "rv%d c.addi a0,40 refused: %s", xlen, riscv_error_reason(&e));
  riscv_emit_free(&e);
  riscv_emit_init(&e, xlen);
  x.imm = 1;
  check(!riscv_emit_compressed(&e, "c.addi", &x),
        "rv%d c.addi refused without C", xlen);
  riscv_emit_free(&e);
  init_c(&e, xlen);
  label = riscv_new_label(&e);
  riscv_emit_short_jump(&e, RISCV_ZERO, label);
  emit_filler(&e, 2048);
  riscv_bind_label(&e, label);
  check(!riscv_emit_finalize(&e) &&
            strstr(riscv_error_reason(&e), "out of range"),
        "rv%d a pinned c.j 2050 bytes away fails finalize: %s", xlen,
        riscv_error_reason(&e));
  riscv_emit_free(&e);
  init_c(&e, xlen);
  label = riscv_new_label(&e);
  check(!riscv_emit_short_branch(&e, RISCV_OP_BEQ, RISCV_T0, label),
        "rv%d c.beqz t0 refused", xlen);
  riscv_emit_free(&e);
  init_c(&e, xlen);
  label = riscv_new_label(&e);
  check((riscv_emit_short_jump(&e, RISCV_RA, label) != 0) == (xlen == 32),
        "rv%d c.jal only on RV32", xlen);
  riscv_emit_free(&e);
}

static void check_errors(int xlen) {
  RiscvEmit e;
  size_t items;
  int label;

  riscv_emit_init(&e, xlen);
  check(riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1),
        "rv%d valid addi", xlen);
  check(!riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 5000),
        "rv%d addi 5000 refused", xlen);
  check(riscv_emit_failed(&e) && strstr(riscv_error_reason(&e), "addi"),
        "rv%d error names the mnemonic: %s", xlen, riscv_error_reason(&e));
  items = e.item_count;
  check(!riscv_emit_i(&e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1) &&
            !riscv_emit_load_imm(&e, RISCV_A0, 5) &&
            !riscv_emit_jump(&e, 0) && e.item_count == items,
        "rv%d sticky error: later calls are no-ops", xlen);
  check(!riscv_emit_finalize(&e), "rv%d finalize after error fails", xlen);
  riscv_emit_free(&e);

  riscv_emit_init(&e, xlen);
  label = riscv_new_label(&e);
  riscv_emit_jump(&e, label);
  check(!riscv_emit_finalize(&e) && strstr(riscv_error_reason(&e), "bound"),
        "rv%d unbound label fails finalize: %s", xlen, riscv_error_reason(&e));
  riscv_emit_free(&e);

  riscv_emit_init(&e, xlen);
  label = riscv_new_label(&e);
  riscv_bind_label(&e, label);
  check(!riscv_bind_label(&e, label), "rv%d binding twice fails", xlen);
  riscv_emit_free(&e);

  riscv_emit_init(&e, xlen);
  label = riscv_new_label(&e);
  check(!riscv_emit_branch(&e, RISCV_OP_ADD, RISCV_A0, RISCV_A1, label),
        "rv%d branch with add refused", xlen);
  riscv_emit_free(&e);

  riscv_emit_init(&e, xlen);
  check(!riscv_emit_symbol_store(&e, RISCV_OP_SW, RISCV_A0, RISCV_A0, "x", 0),
        "rv%d symbol store with base == value refused", xlen);
  riscv_emit_free(&e);

  riscv_emit_init(&e, xlen);
  check(!riscv_emit_symbol_load(&e, RISCV_OP_SW, RISCV_A0, "x", 0),
        "rv%d symbol load with a store op refused", xlen);
  riscv_emit_free(&e);

  riscv_emit_init(&e, xlen);
  check(!riscv_emit_data(&e, "abc", 3), "rv%d data of 3 bytes refused", xlen);
  riscv_emit_free(&e);

  riscv_emit_init(&e, xlen);
  check(!riscv_emit_align(&e, 6), "rv%d align 6 refused", xlen);
  riscv_emit_free(&e);

  riscv_emit_init(&e, xlen);
  check((!riscv_emit_r(&e, RISCV_OP_ADDW, RISCV_A0, RISCV_A0, RISCV_A0)) ==
            (xlen == 32),
        "rv%d addw accepted only at 64", xlen);
  riscv_emit_free(&e);

  if (xlen == 32) {
    riscv_emit_init(&e, 32);
    check(!riscv_emit_load_imm(&e, RISCV_A0, 0x100000000LL),
          "rv32 load_imm 2^32 refused");
    riscv_emit_free(&e);
  }
}

static int no_names(void *context, const char *name, int binding,
                    RiscvAsmRef *out, char *error, size_t capacity) {
  (void)context;
  (void)name;
  (void)binding;
  (void)out;
  (void)error;
  (void)capacity;
  return 0;
}

static int assemble(RiscvEmit *e, int xlen, const char *text, char *error,
                    size_t capacity) {
  RiscvAsmEnv env;
  int line = 0;
  env.resolve = no_names;
  env.context = NULL;
  riscv_emit_init(e, xlen);
  return riscv_asm_assemble(e, text, &env, error, capacity, &line) &&
         riscv_emit_finalize(e);
}

static void check_asm_align(int xlen) {
  static const char *const refused[] = {".balign 3", ".balign 0",
                                        ".balign -16", ".balign 8192",
                                        ".balign 16, 0", ".balign",
                                        ".balign label"};
  RiscvEmit e;
  char error[160];
  size_t i;
  int ok;

  ok = assemble(&e, xlen, "nop\n.balign 16\nli a0, 5\n", error,
                sizeof(error));
  check(ok && e.code_size == 20 && word_at(&e, 4) == 0x00000013u &&
            word_at(&e, 8) == 0x00000013u && word_at(&e, 12) == 0x00000013u &&
            word_at(&e, 16) == 0x00500513u,
        "rv%d .balign 16 after one instruction pads three nops", xlen);
  riscv_emit_free(&e);

  ok = assemble(&e, xlen,
                "nop\nnop\nnop\nnop\n.balign 16\n.balign 8\nnop\n",
                error, sizeof(error));
  check(ok && e.code_size == 20,
        "rv%d .balign on a boundary already met adds nothing", xlen);
  riscv_emit_free(&e);

  ok = assemble(&e, xlen, "nop\n.balign 2\n.balign 1\n.balign 4\nnop\n",
                error, sizeof(error));
  check(ok && e.code_size == 8,
        "rv%d .balign 1, 2 and 4 add nothing between instructions", xlen);
  riscv_emit_free(&e);

  ok = assemble(&e, xlen,
                "nop\n.balign 4096\nhere:\n  j here\n", error,
                sizeof(error));
  check(ok && e.code_size == 4100 && word_at(&e, 4092) == 0x00000013u &&
            word_at(&e, 4096) == 0x0000006fu,
        "rv%d .balign 4096 puts the next label on the page", xlen);
  riscv_emit_free(&e);

  ok = assemble(&e, xlen, "beqz a0, far\n.balign 64\nfar:\n  nop\n", error,
                sizeof(error));
  {
    RiscvInst branch;
    check(ok && e.code_size == 68 && dec(&e, 0, &branch) &&
              branch.op == RISCV_OP_BEQ && branch.imm == 64,
          "rv%d a branch over a .balign reaches the aligned label", xlen);
  }
  riscv_emit_free(&e);

  for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
    error[0] = '\0';
    ok = assemble(&e, xlen, refused[i], error, sizeof(error));
    check(!ok && strstr(error, "balign") != NULL,
          "rv%d `%s` refused: %s", xlen, refused[i], error);
    riscv_emit_free(&e);
  }
}

static int assemble_c(RiscvEmit *e, int xlen, const char *text, char *error,
                      size_t capacity) {
  RiscvAsmEnv env;
  int line = 0;
  env.resolve = no_names;
  env.context = NULL;
  init_c(e, xlen);
  return riscv_asm_assemble(e, text, &env, error, capacity, &line) &&
         riscv_emit_finalize(e);
}

static uint16_t half_at(const RiscvEmit *e, size_t off) {
  return (uint16_t)(e->code[off] | (e->code[off + 1] << 8));
}

static void check_asm_c(int xlen) {
  static const char *const refused[] = {
      "c.addi a0, 40",     "c.addi a0, 0",    "c.lw a0, 2(a1)",
      "c.lw t0, 0(a1)",    "c.li zero, 1",    "c.lui sp, 1",
      "c.j nowhere",       ".option pop",     ".option arch",
      "c.addi4spn s0, sp, 0", "c.beqz t0, x\nx:", "c.jr zero"};
  RiscvEmit e;
  char error[160];
  size_t i;
  int ok;
  ok = assemble_c(&e, xlen, "addi a0, a0, 1\nmv a0, a1\nret\n", error,
                  sizeof error);
  check(ok && e.code_size == 6 && half_at(&e, 0) == 0x0505 &&
            half_at(&e, 2) == 0x852e && half_at(&e, 4) == 0x8082,
        "rv%d asm with C compresses addi, mv and ret: %s", xlen, error);
  riscv_emit_free(&e);
  ok = assemble_c(&e, xlen,
                  "c.addi a0, 1\nc.li a0, 0\nc.lw a0, 0(a1)\nc.nop\n"
                  "c.mv a0, a1\nc.jr ra\n",
                  error, sizeof error);
  check(ok && e.code_size == 12 && half_at(&e, 0) == 0x0505 &&
            half_at(&e, 2) == 0x4501 && half_at(&e, 4) == 0x4188 &&
            half_at(&e, 6) == 0x0001 && half_at(&e, 8) == 0x852e &&
            half_at(&e, 10) == 0x8082,
        "rv%d explicit c. mnemonics: %s", xlen, error);
  riscv_emit_free(&e);
  ok = assemble_c(&e, xlen,
                  "addi a0, a0, 1\n.option push\n.option norvc\n"
                  "addi a0, a0, 1\n.option pop\naddi a0, a0, 1\n",
                  error, sizeof error);
  check(ok && e.code_size == 8 && half_at(&e, 0) == 0x0505 &&
            word_at(&e, 2) == 0x00150513u && half_at(&e, 6) == 0x0505,
        "rv%d .option push/norvc/pop: %s", xlen, error);
  riscv_emit_free(&e);
  ok = assemble_c(&e, xlen, ".option norvc\naddi a0, a0, 1\n.option rvc\n"
                            "addi a0, a0, 1\n",
                  error, sizeof error);
  check(ok && e.code_size == 6 && e.extensions == (RISCV_EXT_DEFAULT |
                                                   RISCV_EXT_C),
        "rv%d .option norvc then rvc; the block's options end with it",
        xlen);
  riscv_emit_free(&e);
  ok = assemble_c(&e, xlen, ".option norvc\nc.addi a0, 1\n", error,
                  sizeof error);
  check(!ok, "rv%d c.addi refused under .option norvc", xlen);
  riscv_emit_free(&e);
  ok =
      assemble_c(&e, xlen, "c.addi a0, 1\n.balign 4\nhere:\nnop\nla t0, here\n",
                 error, sizeof error);
  check(ok && e.code_size == 14 && half_at(&e, 2) == 0x0001 &&
            half_at(&e, 4) == 0x0001,
        "rv%d .balign 4 after a 16-bit instruction pads with c.nop: %s", xlen,
        error);
  riscv_emit_free(&e);
  ok = assemble_c(&e, xlen, "back:\nc.beqz s0, back\nc.bnez a5, fwd\nc.j back\n"
                            "fwd:\nc.nop\n",
                  error, sizeof error);
  check(ok && e.code_size == 8 && half_at(&e, 0) == 0xc001 &&
            half_at(&e, 2) == 0xe391 && half_at(&e, 4) == 0xbff5,
        "rv%d c.beqz, c.bnez and c.j to labels (%04x %04x %04x): %s", xlen,
        ok ? half_at(&e, 0) : 0, ok ? half_at(&e, 2) : 0,
        ok ? half_at(&e, 4) : 0, error);
  riscv_emit_free(&e);
  for (i = 0; i < sizeof refused / sizeof refused[0]; i++) {
    error[0] = '\0';
    ok = assemble_c(&e, xlen, refused[i], error, sizeof error);
    check(!ok && error[0], "rv%d `%s` refused: %s", xlen, refused[i], error);
    riscv_emit_free(&e);
  }
  {
    RiscvAsmEnv env;
    int line = 0;
    env.resolve = no_names;
    env.context = NULL;
    riscv_emit_init(&e, xlen);
    error[0] = '\0';
    ok = riscv_asm_assemble(&e, ".option rvc\nnop\n", &env, error,
                            sizeof error, &line);
    check(!ok && strstr(error, "no C"),
          "rv%d .option rvc refused in an ISA without C: %s", xlen, error);
    riscv_emit_free(&e);
    riscv_emit_init(&e, xlen);
    ok = riscv_asm_assemble(&e, "addi a0, a0, 1\n", &env, error,
                            sizeof error, &line) &&
         riscv_emit_finalize(&e);
    check(ok && e.code_size == 4, "rv%d no compression without C", xlen);
    riscv_emit_free(&e);
  }
}

static int assemble_isa(RiscvEmit *e, int xlen, unsigned ext,
                        const char *text, char *error, size_t capacity) {
  RiscvAsmEnv env;
  RiscvIsa isa;
  int line = 0;
  env.resolve = no_names;
  env.context = NULL;
  isa.xlen = xlen;
  isa.extensions = ext;
  riscv_emit_init_isa(e, &isa);
  return riscv_asm_assemble(e, text, &env, error, capacity, &line) &&
         riscv_emit_finalize(e);
}

static void check_asm_bitmanip(int xlen) {
  const unsigned zb = RISCV_EXT_DEFAULT | RISCV_EXT_ZBA | RISCV_EXT_ZBB |
                      RISCV_EXT_ZBS | RISCV_EXT_ZICOND;
  const unsigned zc = zb | RISCV_EXT_C | RISCV_EXT_ZCB | RISCV_EXT_ZCMP;
  static const char *const need[] = {"sh1add a0, a1, a2", "clz a0, a1",
                                     "bseti a0, a1, 3", "czero.eqz a0, a1, a2",
                                     "orc.b a0, a1", "andn a0, a1, a2"};
  RiscvEmit e;
  char error[160];
  size_t i;
  int ok;
  for (i = 0; i < sizeof need / sizeof need[0]; i++) {
    error[0] = '\0';
    ok = assemble_isa(&e, xlen, RISCV_EXT_DEFAULT, need[i], error,
                      sizeof error);
    check(!ok && strstr(error, "extension"),
          "rv%d `%s` refused without its extension: %s", xlen, need[i], error);
    riscv_emit_free(&e);
    ok = assemble_isa(&e, xlen, zb, need[i], error, sizeof error);
    check(ok && e.code_size == 4, "rv%d `%s` with it: %s", xlen, need[i],
          error);
    riscv_emit_free(&e);
  }
  ok = assemble_isa(&e, xlen, zb,
                    "sh1add s2, s3, s11\nclz a0, a1\nrev8 a0, a1\n"
                    "zext.h a0, a1\nmin s2, s3, s11\n",
                    error, sizeof error);
  check(ok && word_at(&e, 0) == 0x21b9a933u && word_at(&e, 4) == 0x60059513u &&
            word_at(&e, 8) == (xlen == 64 ? 0x6b85d513u : 0x6985d513u) &&
            word_at(&e, 12) == (xlen == 64 ? 0x0805c53bu : 0x0805c533u) &&
            word_at(&e, 16) == 0x0bb9c933u,
        "rv%d Zba/Zbb words: %s", xlen, error);
  riscv_emit_free(&e);
  ok = assemble_isa(&e, xlen, zc,
                    "lbu a0, 3(a1)\nandi a0, a0, 255\nxori a0, a0, -1\n"
                    "mul a0, a0, a1\nsext.b a0, a0\n"
                    "c.lh a0, 2(a1)\nc.zext.h a0\n",
                    error, sizeof error);
  check(ok && e.code_size == 14 && half_at(&e, 0) == 0x81e8 &&
            half_at(&e, 2) == 0x9d61 && half_at(&e, 4) == 0x9d75 &&
            half_at(&e, 6) == 0x9d4d && half_at(&e, 8) == 0x9d65 &&
            half_at(&e, 10) == 0x85e8 && half_at(&e, 12) == 0x9d69,
        "rv%d Zcb compresses lbu, zext.b, not, mul, sext.b: %s", xlen, error);
  riscv_emit_free(&e);
  ok = assemble_isa(&e, xlen, zc & ~(unsigned)RISCV_EXT_ZCB,
                    "lbu a0, 3(a1)\n", error, sizeof error);
  check(ok && e.code_size == 4, "rv%d lbu stays 32-bit without Zcb", xlen);
  riscv_emit_free(&e);
  ok = assemble_isa(&e, xlen, zc,
                    "cm.push {ra, s0}, -16\ncm.mvsa01 s1, s7\n"
                    "cm.mva01s s2, s0\ncm.popret {ra}, 16\n",
                    error, sizeof error);
  check(ok && e.code_size == 8 && half_at(&e, 2) == 0xacbe &&
            half_at(&e, 4) == 0xad62 && half_at(&e, 6) == 0xbe42,
        "rv%d Zcmp: %s", xlen, error);
  if (ok && xlen == 32) {
    check(half_at(&e, 0) == 0xb852, "rv32 cm.push {ra, s0},-16 = 0xb852");
  }
  riscv_emit_free(&e);
  ok = assemble_isa(&e, xlen, zc,
                    "cm.push {ra, s0-s11}, -112\n", error, sizeof error);
  check(ok && e.code_size == 2,
        "rv%d cm.push {ra, s0-s11}: %s", xlen, error);
  riscv_emit_free(&e);
  {
    static const char *const bad[] = {"cm.push {ra, s0-s10}, -64",
                                      "cm.push {ra}, 16",
                                      "cm.push {s0}, -16", "cm.push ra, -16",
                                      "cm.mvsa01 s0, s0", "cm.mva01s a0, s0"};
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
      error[0] = '\0';
      ok = assemble_isa(&e, xlen, zc, bad[i], error, sizeof error);
      check(!ok && error[0], "rv%d `%s` refused: %s", xlen, bad[i], error);
      riscv_emit_free(&e);
    }
    ok = assemble_isa(&e, xlen, zb | RISCV_EXT_C, "cm.push {ra}, -16", error,
                      sizeof error);
    check(!ok, "rv%d cm.push refused without Zcmp", xlen);
    riscv_emit_free(&e);
  }
}

static void check_relocs(int xlen) {
  RiscvEmit e;
  BinaryEmitter *bin = binary_emitter_create(BINARY_TARGET_FORMAT_ELF_X64);
  size_t text, base = 99;
  char name[16];
  RiscvInst a, b;
  riscv_emit_init(&e, xlen);
  riscv_emit_fixed(&e, RISCV_OP_ECALL);
  strcpy(name, "callee");
  riscv_emit_symbol_call(&e, name);
  name[0] = 'X';
  riscv_emit_symbol_address(&e, RISCV_A0, "data_sym", 12);
  riscv_emit_symbol_load(&e, RISCV_OP_LH, RISCV_A1, "data_sym", -4);
  riscv_emit_symbol_store(&e, RISCV_OP_SB, RISCV_A2, RISCV_T0, "data_sym", 3);
  check(riscv_emit_finalize(&e), "rv%d reloc program finalizes", xlen);
  check(e.reloc_count == 4, "rv%d four relocs", xlen);
  if (e.reloc_count == 4) {
    check(e.relocs[0].offset == 4 && e.relocs[0].kind == RISCV_RELOC_CALL &&
              strcmp(e.relocs[0].symbol, "callee") == 0 &&
              e.relocs[0].addend == 0,
          "rv%d call reloc", xlen);
    check(e.relocs[1].offset == 12 &&
              e.relocs[1].kind == RISCV_RELOC_PCREL_I &&
              e.relocs[1].addend == 12,
          "rv%d address reloc", xlen);
    check(e.relocs[2].offset == 20 &&
              e.relocs[2].kind == RISCV_RELOC_PCREL_I &&
              e.relocs[2].addend == -4,
          "rv%d load reloc", xlen);
    check(e.relocs[3].offset == 28 &&
              e.relocs[3].kind == RISCV_RELOC_PCREL_S &&
              e.relocs[3].addend == 3,
          "rv%d store reloc", xlen);
  }
  check(dec(&e, 4, &a) && dec(&e, 8, &b) && a.op == RISCV_OP_AUIPC &&
            a.rd == RISCV_RA && b.op == RISCV_OP_JALR && b.rd == RISCV_RA &&
            b.rs1 == RISCV_RA,
        "rv%d symbol call shape", xlen);
  check(dec(&e, 28, &a) && dec(&e, 32, &b) && a.op == RISCV_OP_AUIPC &&
            a.rd == RISCV_T0 && b.op == RISCV_OP_SB && b.rs1 == RISCV_T0 &&
            b.rs2 == RISCV_A2,
        "rv%d symbol store shape", xlen);
  text = binary_emitter_get_or_create_section(bin, ".text", BINARY_SECTION_TEXT,
                                              0, 4);
  binary_emitter_append_bytes(bin, text, "\x13\x00", 2, NULL);
  check(riscv_emit_to_section(&e, bin, text, &base) && base == 4,
        "rv%d to_section aligns and returns base 4 (got %zu)", xlen, base);
  check(bin->relocation_count == 4, "rv%d four binary relocations", xlen);
  if (bin->relocation_count == 4) {
    check(bin->relocations[0].offset == 8 &&
              bin->relocations[0].kind == BINARY_RELOCATION_RISCV_CALL,
          "rv%d binary call reloc", xlen);
    check(bin->relocations[1].kind == BINARY_RELOCATION_RISCV_PCREL_I &&
              bin->relocations[1].addend == 12,
          "rv%d binary pcrel_i reloc", xlen);
    check(bin->relocations[3].offset == 32 &&
              bin->relocations[3].kind == BINARY_RELOCATION_RISCV_PCREL_S &&
              bin->relocations[3].addend == 3,
          "rv%d binary pcrel_s reloc", xlen);
  }
  riscv_emit_free(&e);

  riscv_emit_init(&e, xlen);
  riscv_emit_symbol_address(&e, RISCV_A0, "far", 0x100000000LL);
  riscv_emit_finalize(&e);
  check(!riscv_emit_to_section(&e, bin, text, NULL),
        "rv%d addend beyond int32 refused", xlen);
  riscv_emit_free(&e);
  binary_emitter_destroy(bin);
}

#define PCREL_LOWEST (-2147483648LL - 0x800LL)
#define PCREL_HIGHEST (2147483647LL - 0x800LL)

static void put_word(unsigned char *b, uint32_t w) {
  b[0] = (unsigned char)w;
  b[1] = (unsigned char)(w >> 8);
  b[2] = (unsigned char)(w >> 16);
  b[3] = (unsigned char)(w >> 24);
}

static uint32_t get_word(const unsigned char *b) {
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

static int same_but_imm(const RiscvInst *a, const RiscvInst *b) {
  return a->op == b->op && a->rd == b->rd && a->rs1 == b->rs1 &&
         a->rs2 == b->rs2 && a->csr == b->csr;
}

static void patch_case(int store_form, int64_t d, int want_ok) {
  RiscvInst up, lo, up2, lo2;
  unsigned char site[8];
  uint32_t w0, w1;
  int ok;
  memset(&up, 0, sizeof up);
  memset(&lo, 0, sizeof lo);
  up.op = RISCV_OP_AUIPC;
  up.rd = RISCV_T2;
  up.imm = 0x12345;
  if (store_form) {
    lo.op = RISCV_OP_SW;
    lo.rs1 = RISCV_T2;
    lo.rs2 = RISCV_A5;
    lo.imm = -77;
  } else {
    lo.op = RISCV_OP_ADDI;
    lo.rd = RISCV_A4;
    lo.rs1 = RISCV_T2;
    lo.imm = 123;
  }
  riscv_encode(64, &up, &w0);
  riscv_encode(64, &lo, &w1);
  put_word(site, w0);
  put_word(site + 4, w1);
  ok = riscv_patch_pcrel_pair(site, d, store_form);
  if (!want_ok) {
    check(!ok && get_word(site) == w0 && get_word(site + 4) == w1,
          "patch %s d=%lld: out of range accepted", store_form ? "S" : "I",
          (long long)d);
    return;
  }
  if (!ok || !riscv_decode(64, get_word(site), &up2) ||
      !riscv_decode(64, get_word(site + 4), &lo2)) {
    check(0, "patch %s d=%lld: refused or undecodable",
          store_form ? "S" : "I", (long long)d);
    return;
  }
  check(same_but_imm(&up, &up2) && same_but_imm(&lo, &lo2),
        "patch %s d=%lld: changed a field other than the immediate",
        store_form ? "S" : "I", (long long)d);
  check(sext_bits((uint64_t)up2.imm, 20) * 4096 + lo2.imm == d,
        "patch %s d=%lld: hi %lld lo %lld do not add up",
        store_form ? "S" : "I", (long long)d, (long long)up2.imm,
        (long long)lo2.imm);
}

static void check_patch_pair(void) {
  static const int64_t fixed[] = {
      0,      1,       -1,      0x7ff,   0x800,  0x801,   0xfff,
      0x1000, -0x7ff,  -0x800,  -0x801,  -0x1000, 0x17fc, 0x1800,
      0x7ffff7ff, 0x7ffff000, -0x7ffff800, -0x80000000LL,
      0x12345fff, -0x12345801, PCREL_LOWEST, PCREL_HIGHEST,
      PCREL_LOWEST + 1, PCREL_HIGHEST - 1};
  uint64_t seed = 0x2545f4914f6cdd1dULL;
  size_t i;
  int form;
  unsigned char site[8];
  for (form = 0; form < 2; form++) {
    for (i = 0; i < sizeof fixed / sizeof fixed[0]; i++) {
      patch_case(form, fixed[i], 1);
    }
    patch_case(form, PCREL_LOWEST - 1, 0);
    patch_case(form, PCREL_HIGHEST + 1, 0);
    for (i = 0; i < 3000; i++) {
      int64_t d;
      seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
      d = (int64_t)((seed >> 11) % (uint64_t)(PCREL_HIGHEST - PCREL_LOWEST +
                                               1)) + PCREL_LOWEST;
      patch_case(form, d, 1);
      patch_case(form, sext_bits(seed >> 40, 16), 1);
    }
  }
  put_word(site, 0x000012b7u);
  put_word(site + 4, 0x00028293u);
  check(!riscv_patch_pcrel_pair(site, 0x800, 0) &&
            get_word(site) == 0x000012b7u,
        "patch refuses a pair that does not start with auipc");
}

typedef struct {
  int xlen;
  int W;
  const char *name;
  RiscvEmit e;
  BinaryEmitter *bin;
  size_t text, rodata, data, bss;
  char *expect;
  size_t exp_len, exp_cap;
  int exit_code;
  int putc_l, puts_l, puthex_l, main_l;
  int str_count;
  int compressed;
  char name_buf[48];
} Prog;

static void exp_bytes(Prog *p, const char *s, size_t n) {
  if (p->exp_len + n + 1 > p->exp_cap) {
    size_t cap = p->exp_cap ? p->exp_cap * 2 : 256;
    while (cap < p->exp_len + n + 1) cap *= 2;
    p->expect = realloc(p->expect, cap);
    p->exp_cap = cap;
  }
  memcpy(p->expect + p->exp_len, s, n);
  p->exp_len += n;
  p->expect[p->exp_len] = 0;
}

static void exp_str(Prog *p, const char *s) { exp_bytes(p, s, strlen(s)); }

static void exp_char(Prog *p, char c) { exp_bytes(p, &c, 1); }

static void exp_hex(Prog *p, uint64_t v) {
  char buf[24];
  int digits = p->xlen / 4;
  int i;
  for (i = 0; i < digits; i++) {
    buf[i] = "0123456789abcdef"[(v >> (4 * (digits - 1 - i))) & 15];
  }
  buf[digits] = '\n';
  exp_bytes(p, buf, (size_t)digits + 1);
}

static RiscvOp op_lx(const Prog *p) {
  return p->xlen == 64 ? RISCV_OP_LD : RISCV_OP_LW;
}

static RiscvOp op_sx(const Prog *p) {
  return p->xlen == 64 ? RISCV_OP_SD : RISCV_OP_SW;
}

static void emit_csr(RiscvEmit *e, RiscvOp op, int rd, int rs1_or_imm,
                     int csr) {
  RiscvInst in;
  memset(&in, 0, sizeof in);
  in.op = op;
  in.rd = rd;
  in.csr = csr;
  if (riscv_op_info(op)->format == RISCV_FMT_CSR_IMM) {
    in.imm = rs1_or_imm;
  } else {
    in.rs1 = rs1_or_imm;
  }
  riscv_emit(e, &in);
}

static void emit_ret(RiscvEmit *e) {
  riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, 0);
}

static void emit_mv(RiscvEmit *e, int rd, int rs) {
  riscv_emit_i(e, RISCV_OP_ADDI, rd, rs, 0);
}

static void emit_enter(Prog *p, int size, int s_regs) {
  riscv_emit_add_imm(&p->e, RISCV_SP, RISCV_SP, -size);
  riscv_emit_store(&p->e, op_sx(p), RISCV_RA, RISCV_SP, size - p->W);
  if (s_regs >= 1)
    riscv_emit_store(&p->e, op_sx(p), RISCV_S0, RISCV_SP, size - 2 * p->W);
  if (s_regs >= 2)
    riscv_emit_store(&p->e, op_sx(p), RISCV_S1, RISCV_SP, size - 3 * p->W);
}

static void emit_leave(Prog *p, int size, int s_regs) {
  riscv_emit_load(&p->e, op_lx(p), RISCV_RA, RISCV_SP, size - p->W);
  if (s_regs >= 1)
    riscv_emit_load(&p->e, op_lx(p), RISCV_S0, RISCV_SP, size - 2 * p->W);
  if (s_regs >= 2)
    riscv_emit_load(&p->e, op_lx(p), RISCV_S1, RISCV_SP, size - 3 * p->W);
  riscv_emit_add_imm(&p->e, RISCV_SP, RISCV_SP, size);
  emit_ret(&p->e);
}

static void emit_putc(Prog *p, char c) {
  riscv_emit_i(&p->e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, c);
  riscv_emit_call(&p->e, p->putc_l);
}

static void emit_put_hex(Prog *p, int reg) {
  if (reg != RISCV_A0) emit_mv(&p->e, RISCV_A0, reg);
  riscv_emit_call(&p->e, p->puthex_l);
}

static void emit_puts(Prog *p, const char *s) {
  char sym[32];
  size_t off = 0;
  snprintf(sym, sizeof sym, "str_%d", p->str_count++);
  binary_emitter_append_bytes(p->bin, p->rodata, s, strlen(s) + 1, &off);
  binary_emitter_define_symbol(p->bin, sym, BINARY_SYMBOL_LOCAL, p->rodata,
                               off, strlen(s) + 1);
  riscv_emit_symbol_address(&p->e, RISCV_A0, sym, 0);
  riscv_emit_call(&p->e, p->puts_l);
}

static void emit_runtime(Prog *p) {
  RiscvEmit *e = &p->e;
  int ok = riscv_new_label(e), do_exit = riscv_new_label(e);
  int hang = riscv_new_label(e), fatal = riscv_new_label(e);
  int loop, done, digit;

  riscv_emit_label_address(e, RISCV_T0, fatal);
  emit_csr(e, RISCV_OP_CSRRW, RISCV_ZERO, RISCV_T0, CSR_MTVEC);
  riscv_emit_symbol_address(e, RISCV_SP, "__stack", STACK_SIZE);
  riscv_emit_call(e, p->main_l);
  riscv_emit_branch(e, RISCV_OP_BEQ, RISCV_A0, RISCV_ZERO, ok);
  riscv_emit_i(e, RISCV_OP_SLLI, RISCV_A0, RISCV_A0, 16);
  riscv_emit_load_imm(e, RISCV_T0, 0x3333);
  riscv_emit_r(e, RISCV_OP_OR, RISCV_A0, RISCV_A0, RISCV_T0);
  riscv_emit_jump(e, do_exit);
  riscv_bind_label(e, ok);
  riscv_emit_load_imm(e, RISCV_A0, 0x5555);
  riscv_bind_label(e, do_exit);
  riscv_emit_load_imm(e, RISCV_T0, TEST_DEVICE);
  riscv_emit_store(e, RISCV_OP_SW, RISCV_A0, RISCV_T0, 0);
  riscv_bind_label(e, hang);
  riscv_emit_jump(e, hang);
  riscv_emit_align(e, 4);
  riscv_bind_label(e, fatal);
  riscv_emit_load_imm(e, RISCV_A0, (FATAL_CODE << 16) | 0x3333);
  riscv_emit_jump(e, do_exit);

  riscv_bind_label(e, p->putc_l);
  riscv_emit_load_imm(e, RISCV_T0, UART);
  riscv_emit_store(e, RISCV_OP_SB, RISCV_A0, RISCV_T0, 0);
  emit_ret(e);

  loop = riscv_new_label(e);
  done = riscv_new_label(e);
  riscv_bind_label(e, p->puts_l);
  riscv_emit_load_imm(e, RISCV_T0, UART);
  riscv_bind_label(e, loop);
  riscv_emit_load(e, RISCV_OP_LBU, RISCV_T1, RISCV_A0, 0);
  riscv_emit_branch(e, RISCV_OP_BEQ, RISCV_T1, RISCV_ZERO, done);
  riscv_emit_store(e, RISCV_OP_SB, RISCV_T1, RISCV_T0, 0);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_A0, 1);
  riscv_emit_jump(e, loop);
  riscv_bind_label(e, done);
  emit_ret(e);

  loop = riscv_new_label(e);
  digit = riscv_new_label(e);
  riscv_bind_label(e, p->puthex_l);
  riscv_emit_load_imm(e, RISCV_T0, UART);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T2, RISCV_ZERO, p->xlen - 4);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T3, RISCV_ZERO, 10);
  riscv_bind_label(e, loop);
  riscv_emit_r(e, RISCV_OP_SRL, RISCV_T1, RISCV_A0, RISCV_T2);
  riscv_emit_i(e, RISCV_OP_ANDI, RISCV_T1, RISCV_T1, 15);
  riscv_emit_branch(e, RISCV_OP_BLT, RISCV_T1, RISCV_T3, digit);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T1, RISCV_T1, 'a' - '0' - 10);
  riscv_bind_label(e, digit);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T1, RISCV_T1, '0');
  riscv_emit_store(e, RISCV_OP_SB, RISCV_T1, RISCV_T0, 0);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T2, RISCV_T2, -4);
  riscv_emit_branch(e, RISCV_OP_BGE, RISCV_T2, RISCV_ZERO, loop);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T1, RISCV_ZERO, '\n');
  riscv_emit_store(e, RISCV_OP_SB, RISCV_T1, RISCV_T0, 0);
  emit_ret(e);
}

static int g_build_compressed = 0;

static void prog_begin(Prog *p, const char *name, int xlen) {
  memset(p, 0, sizeof *p);
  p->xlen = xlen;
  p->W = xlen / 8;
  p->compressed = g_build_compressed;
  snprintf(p->name_buf, sizeof p->name_buf, "%s%s", name,
           p->compressed ? "_c" : "");
  p->name = p->name_buf;
  if (p->compressed) {
    init_c(&p->e, xlen);
  } else {
    riscv_emit_init(&p->e, xlen);
  }
  p->bin = binary_emitter_create(BINARY_TARGET_FORMAT_ELF_X64);
  p->text = binary_emitter_get_or_create_section(p->bin, ".text",
                                                 BINARY_SECTION_TEXT, 0, 4);
  p->rodata = binary_emitter_get_or_create_section(p->bin, ".rodata",
                                                   BINARY_SECTION_RDATA, 0, 8);
  p->data = binary_emitter_get_or_create_section(p->bin, ".data",
                                                 BINARY_SECTION_DATA, 0, 8);
  p->bss = binary_emitter_get_or_create_section(p->bin, ".bss",
                                                BINARY_SECTION_BSS, 0, 16);
  p->putc_l = riscv_new_label(&p->e);
  p->puts_l = riscv_new_label(&p->e);
  p->puthex_l = riscv_new_label(&p->e);
  p->main_l = riscv_new_label(&p->e);
  emit_runtime(p);
}

static void define_data(Prog *p, size_t section, const char *sym,
                        const void *bytes, size_t n, size_t align) {
  size_t off = 0;
  binary_emitter_align_section(p->bin, section, align, 0);
  if (bytes) {
    binary_emitter_append_bytes(p->bin, section, bytes, n, &off);
  } else {
    binary_emitter_append_zeros(p->bin, section, n, &off);
  }
  binary_emitter_define_symbol(p->bin, sym, BINARY_SYMBOL_LOCAL, section, off,
                               n);
}

static int write_file(const char *path, const void *data, size_t n,
                      const char *mode) {
  FILE *f = fopen(path, mode);
  int ok;
  if (!f) return 0;
  ok = fwrite(data, 1, n, f) == n;
  return fclose(f) == 0 && ok;
}

static void prog_end(Prog *p, const char *outdir) {
  char path[1024], error[512], line[128];
  size_t base = 1;
  int ok = riscv_emit_finalize(&p->e);
  check(ok, "%s rv%d: finalize: %s", p->name, p->xlen,
        riscv_error_reason(&p->e));
  if (ok) {
    ok = riscv_emit_to_section(&p->e, p->bin, p->text, &base) && base == 0;
    check(ok, "%s rv%d: code placed at offset 0 of .text", p->name, p->xlen);
  }
  if (ok) {
    binary_emitter_define_symbol(p->bin, "_start", BINARY_SYMBOL_GLOBAL,
                                 p->text, 0, p->e.code_size);
    define_data(p, p->bss, "__stack", NULL, STACK_SIZE, 16);
    snprintf(path, sizeof path, "%s/%s.rv%d.bin", outdir, p->name, p->xlen);
    error[0] = 0;
    ok = binary_emitter_write_flat(p->bin, path, 0x80000000u, "_start", 0, 0,
                                   NULL, 0, error, sizeof error);
    check(ok, "%s rv%d: write_flat: %s", p->name, p->xlen, error);
  }
  if (ok) {
    snprintf(path, sizeof path, "%s/%s.rv%d.expect", outdir, p->name,
             p->xlen);
    ok = write_file(path, p->expect ? p->expect : "", p->exp_len, "wb");
    snprintf(path, sizeof path, "%s/manifest.txt", outdir);
    snprintf(line, sizeof line, "%s %d %d%s\n", p->name, p->xlen,
             p->exit_code, p->compressed ? " c" : "");
    ok = ok && write_file(path, line, strlen(line), "ab");
    check(ok, "%s rv%d: writing expect/manifest", p->name, p->xlen);
  }
  riscv_emit_free(&p->e);
  binary_emitter_destroy(p->bin);
  free(p->expect);
}

static void build_hello(Prog *p) {
  riscv_bind_label(&p->e, p->main_l);
  emit_enter(p, 16, 0);
  emit_puts(p, "hello\n");
  exp_str(p, "hello\n");
  riscv_emit_i(&p->e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  emit_leave(p, 16, 0);
}

static void build_exit42(Prog *p) {
  riscv_bind_label(&p->e, p->main_l);
  riscv_emit_i(&p->e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 42);
  emit_ret(&p->e);
  p->exit_code = 42;
}

static uint64_t mulhu64(uint64_t a, uint64_t b) {
  uint64_t al = a & 0xFFFFFFFFu, ah = a >> 32;
  uint64_t bl = b & 0xFFFFFFFFu, bh = b >> 32;
  uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
  uint64_t mid = (ll >> 32) + (lh & 0xFFFFFFFFu) + (hl & 0xFFFFFFFFu);
  return hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
}

static uint64_t model_mulh(int xlen, RiscvOp op, uint64_t a, uint64_t b) {
  if (xlen == 32) {
    int64_t sa = sx(32, a), sb = sx(32, b);
    uint64_t ua = a & 0xFFFFFFFFu, ub = b & 0xFFFFFFFFu;
    if (op == RISCV_OP_MULH) return (uint64_t)(sa * sb) >> 32;
    if (op == RISCV_OP_MULHSU) return (uint64_t)(sa * (int64_t)ub) >> 32;
    return (ua * ub) >> 32;
  }
  {
    uint64_t hi = mulhu64(a, b);
    if (op == RISCV_OP_MULHU) return hi;
    if ((int64_t)a < 0) hi -= b;
    if (op == RISCV_OP_MULH && (int64_t)b < 0) hi -= a;
    return hi;
  }
}

static uint64_t model_div(int xlen, RiscvOp op, uint64_t a, uint64_t b) {
  int64_t sa = sx(xlen, a), sb = sx(xlen, b);
  uint64_t ua = mask_x(xlen, a), ub = mask_x(xlen, b);
  int64_t min = xlen == 32 ? -2147483647LL - 1 : INT64_MIN;
  switch (op) {
  case RISCV_OP_DIV:
    if (sb == 0) return ~(uint64_t)0;
    if (sa == min && sb == -1) return a;
    return (uint64_t)(sa / sb);
  case RISCV_OP_REM:
    if (sb == 0) return a;
    if (sa == min && sb == -1) return 0;
    return (uint64_t)(sa % sb);
  case RISCV_OP_DIVU:
    return ub == 0 ? ~(uint64_t)0 : ua / ub;
  default:
    return ub == 0 ? a : ua % ub;
  }
}

static uint64_t model_word(RiscvOp op, uint64_t a, uint64_t b) {
  uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
  int64_t sa = sext_bits(a, 32), sb = sext_bits(b, 32);
  uint64_t r;
  switch (op) {
  case RISCV_OP_ADDW:
  case RISCV_OP_ADDIW:
    r = ua + ub;
    break;
  case RISCV_OP_SUBW:
    r = ua - ub;
    break;
  case RISCV_OP_SLLW:
  case RISCV_OP_SLLIW:
    r = (uint32_t)(ua << (ub & 31));
    break;
  case RISCV_OP_SRLW:
  case RISCV_OP_SRLIW:
    r = ua >> (ub & 31);
    break;
  case RISCV_OP_SRAW:
  case RISCV_OP_SRAIW:
    r = (uint64_t)asr64(sa, (int)(ub & 31));
    break;
  case RISCV_OP_MULW:
    r = (uint32_t)(ua * ub);
    break;
  case RISCV_OP_DIVW:
    r = model_div(32, RISCV_OP_DIV, (uint64_t)sa, (uint64_t)sb);
    break;
  case RISCV_OP_DIVUW:
    r = model_div(32, RISCV_OP_DIVU, ua, ub);
    break;
  case RISCV_OP_REMW:
    r = model_div(32, RISCV_OP_REM, (uint64_t)sa, (uint64_t)sb);
    break;
  default:
    r = model_div(32, RISCV_OP_REMU, ua, ub);
    break;
  }
  return (uint64_t)sext_bits(r, 32);
}

static uint64_t model_alu(int xlen, RiscvOp op, uint64_t a, uint64_t b) {
  int sh = (int)(b & (uint64_t)(xlen - 1));
  uint64_t r;
  if (riscv_op_info(op)->rv64_only) return model_word(op, a, b);
  switch (op) {
  case RISCV_OP_ADD:
  case RISCV_OP_ADDI:
    r = a + b;
    break;
  case RISCV_OP_SUB:
    r = a - b;
    break;
  case RISCV_OP_SLL:
  case RISCV_OP_SLLI:
    r = a << sh;
    break;
  case RISCV_OP_SLT:
  case RISCV_OP_SLTI:
    r = sx(xlen, a) < sx(xlen, b);
    break;
  case RISCV_OP_SLTU:
  case RISCV_OP_SLTIU:
    r = mask_x(xlen, a) < mask_x(xlen, b);
    break;
  case RISCV_OP_XOR:
  case RISCV_OP_XORI:
    r = a ^ b;
    break;
  case RISCV_OP_OR:
  case RISCV_OP_ORI:
    r = a | b;
    break;
  case RISCV_OP_AND:
  case RISCV_OP_ANDI:
    r = a & b;
    break;
  case RISCV_OP_SRL:
  case RISCV_OP_SRLI:
    r = mask_x(xlen, a) >> sh;
    break;
  case RISCV_OP_SRA:
  case RISCV_OP_SRAI:
    r = (uint64_t)asr64(sx(xlen, a), sh);
    break;
  case RISCV_OP_MUL:
    r = a * b;
    break;
  case RISCV_OP_MULH: case RISCV_OP_MULHSU: case RISCV_OP_MULHU:
    r = model_mulh(xlen, op, a, b);
    break;
  default:
    r = model_div(xlen, op, a, b);
    break;
  }
  return mask_x(xlen, r);
}

static void build_arith(Prog *p) {
  static const RiscvOp rops[] = {
      RISCV_OP_ADD,  RISCV_OP_SUB,   RISCV_OP_SLL,    RISCV_OP_SLT,
      RISCV_OP_SLTU, RISCV_OP_XOR,   RISCV_OP_SRL,    RISCV_OP_SRA,
      RISCV_OP_OR,   RISCV_OP_AND,   RISCV_OP_MUL,    RISCV_OP_MULH,
      RISCV_OP_MULHSU, RISCV_OP_MULHU, RISCV_OP_DIV,  RISCV_OP_DIVU,
      RISCV_OP_REM,  RISCV_OP_REMU,  RISCV_OP_ADDW,   RISCV_OP_SUBW,
      RISCV_OP_SLLW, RISCV_OP_SRLW,  RISCV_OP_SRAW,   RISCV_OP_MULW,
      RISCV_OP_DIVW, RISCV_OP_DIVUW, RISCV_OP_REMW,   RISCV_OP_REMUW};
  static const RiscvOp iops[] = {RISCV_OP_ADDI, RISCV_OP_SLTI, RISCV_OP_SLTIU,
                                 RISCV_OP_XORI, RISCV_OP_ORI,  RISCV_OP_ANDI,
                                 RISCV_OP_ADDIW};
  static const RiscvOp shops[] = {RISCV_OP_SLLI, RISCV_OP_SRLI, RISCV_OP_SRAI,
                                  RISCV_OP_SLLIW, RISCV_OP_SRLIW,
                                  RISCV_OP_SRAIW};
  static const int64_t imms[] = {-2048, 2047, -1, 0, 5};
  int xlen = p->xlen;
  int64_t min = xlen == 32 ? -2147483647LL - 1 : INT64_MIN;
  int64_t max = xlen == 32 ? 2147483647LL : INT64_MAX;
  int64_t pat = xlen == 32 ? 0x12345678LL : 0x123456789abcdef0LL;
  int64_t pat2 = xlen == 32 ? sext_bits(0x8badf00dULL, 32)
                            : (int64_t)0x8badf00ddeadbeefULL;
  int64_t pairs[][2] = {{7, 3},         {-20, 6},     {min, -1},
                        {pat, 0},       {-1, xlen - 1}, {min, xlen - 1},
                        {max, 2},       {pat2, -7},   {-5, -3},
                        {pat2, pat},    {0, min},     {max, max}};
  int64_t vals[] = {7, -20, min, pat2, max};
  size_t i, j;

  riscv_bind_label(&p->e, p->main_l);
  emit_enter(p, 16, 0);
  for (i = 0; i < sizeof rops / sizeof rops[0]; i++) {
    if (riscv_op_info(rops[i])->rv64_only && xlen == 32) continue;
    for (j = 0; j < sizeof pairs / sizeof pairs[0]; j++) {
      riscv_emit_load_imm(&p->e, RISCV_A1, pairs[j][0]);
      riscv_emit_load_imm(&p->e, RISCV_A2, pairs[j][1]);
      riscv_emit_r(&p->e, rops[i], RISCV_A0, RISCV_A1, RISCV_A2);
      emit_put_hex(p, RISCV_A0);
      exp_hex(p, model_alu(xlen, rops[i], mask_x(xlen, (uint64_t)pairs[j][0]),
                           mask_x(xlen, (uint64_t)pairs[j][1])));
    }
  }
  for (i = 0; i < sizeof iops / sizeof iops[0]; i++) {
    if (riscv_op_info(iops[i])->rv64_only && xlen == 32) continue;
    for (j = 0; j < sizeof vals / sizeof vals[0]; j++) {
      size_t k;
      for (k = 0; k < sizeof imms / sizeof imms[0]; k++) {
        riscv_emit_load_imm(&p->e, RISCV_A1, vals[j]);
        riscv_emit_i(&p->e, iops[i], RISCV_A0, RISCV_A1, imms[k]);
        emit_put_hex(p, RISCV_A0);
        exp_hex(p, model_alu(xlen, iops[i], mask_x(xlen, (uint64_t)vals[j]),
                             mask_x(xlen, (uint64_t)imms[k])));
      }
    }
  }
  for (i = 0; i < sizeof shops / sizeof shops[0]; i++) {
    int64_t amounts[3];
    int wide = riscv_op_info(shops[i])->rv64_only;
    if (wide && xlen == 32) continue;
    amounts[0] = 0;
    amounts[1] = 1;
    amounts[2] = wide ? 31 : xlen - 1;
    for (j = 0; j < sizeof vals / sizeof vals[0]; j++) {
      size_t k;
      for (k = 0; k < 3; k++) {
        riscv_emit_load_imm(&p->e, RISCV_A1, vals[j]);
        riscv_emit_i(&p->e, shops[i], RISCV_A0, RISCV_A1, amounts[k]);
        emit_put_hex(p, RISCV_A0);
        exp_hex(p, model_alu(xlen, shops[i], mask_x(xlen, (uint64_t)vals[j]),
                             (uint64_t)amounts[k]));
      }
    }
  }
  riscv_emit_i(&p->e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  emit_leave(p, 16, 0);
}

typedef struct {
  RiscvOp op;
  int off;
  uint64_t value;
} MemStore;

static int mem_width(RiscvOp op) {
  switch (op) {
  case RISCV_OP_LB: case RISCV_OP_LBU: case RISCV_OP_SB: return 1;
  case RISCV_OP_LH: case RISCV_OP_LHU: case RISCV_OP_SH: return 2;
  case RISCV_OP_LW: case RISCV_OP_LWU: case RISCV_OP_SW: return 4;
  default: return 8;
  }
}

static int mem_signed(RiscvOp op) {
  return op == RISCV_OP_LB || op == RISCV_OP_LH || op == RISCV_OP_LW ||
         op == RISCV_OP_LD;
}

static void build_memory(Prog *p) {
  static const MemStore stores[] = {
      {RISCV_OP_SW, 0, 0x80f1e2d3u}, {RISCV_OP_SW, -4, 0x7a6b5c4du},
      {RISCV_OP_SH, 4, 0x8123u},     {RISCV_OP_SH, -6, 0x7234u},
      {RISCV_OP_SB, 6, 0x85u},       {RISCV_OP_SB, -7, 0x7fu},
      {RISCV_OP_SB, 7, 0xffu},
      {RISCV_OP_SD, 8, 0x8877665544332211ULL},
      {RISCV_OP_SD, -16, 0x0123456789abcdefULL}};
  static const RiscvOp loads[] = {RISCV_OP_LB, RISCV_OP_LBU, RISCV_OP_LH,
                                  RISCV_OP_LHU, RISCV_OP_LW, RISCV_OP_LWU,
                                  RISCV_OP_LD};
  static const int offs[] = {-16, -12, -8, -7, -6, -4, -2, 0,
                             2,   3,   4,  6,  7,  8,  12, 16};
  unsigned char model[64];
  size_t i, j;
  int k;
  for (i = 0; i < sizeof model; i++) model[i] = (unsigned char)(i * 37 + 11);
  define_data(p, p->data, "mem", model, sizeof model, 8);

  riscv_bind_label(&p->e, p->main_l);
  emit_enter(p, 32, 2);
  riscv_emit_symbol_address(&p->e, RISCV_S1, "mem", 32);
  for (i = 0; i < sizeof stores / sizeof stores[0]; i++) {
    const MemStore *s = &stores[i];
    if (riscv_op_info(s->op)->rv64_only && p->xlen == 32) continue;
    riscv_emit_load_imm(&p->e, RISCV_T0, (int64_t)s->value);
    riscv_emit_store(&p->e, s->op, RISCV_T0, RISCV_S1, s->off);
    for (k = 0; k < mem_width(s->op); k++) {
      model[32 + s->off + k] = (unsigned char)(s->value >> (8 * k));
    }
  }
  for (i = 0; i < sizeof offs / sizeof offs[0]; i++) {
    for (j = 0; j < sizeof loads / sizeof loads[0]; j++) {
      int w = mem_width(loads[j]);
      uint64_t v = 0;
      if (riscv_op_info(loads[j])->rv64_only && p->xlen == 32) continue;
      if (offs[i] % w != 0) continue;
      for (k = 0; k < w; k++) {
        v |= (uint64_t)model[32 + offs[i] + k] << (8 * k);
      }
      if (mem_signed(loads[j])) v = (uint64_t)sext_bits(v, 8 * w);
      riscv_emit_load(&p->e, loads[j], RISCV_A0, RISCV_S1, offs[i]);
      emit_put_hex(p, RISCV_A0);
      exp_hex(p, mask_x(p->xlen, v));
    }
  }
  riscv_emit_i(&p->e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  emit_leave(p, 32, 2);
}

static void build_constants(Prog *p) {
  static const int64_t common[] = {
      0, 1, -1, 2047, 2048, -2048, -2049, 0x7ff, 0x800, 0xfff, 0x1000,
      0x7ffff7ff, 0x7ffff800, 0x7fffffff, -2147483647LL - 1, -2047, 4095,
      4096, 0x1001, 0x12345, 0x100000, 0x7ffff000, -0x800, -0x801,
      0x55555555, -0x55555556, 0x12345678, -0x12345678, 0x00ff00ff,
      -0x7ffff800, 0x0800, 0x7ff00000};
  static const uint32_t unsigned32[] = {0x80000000u, 0xffffffffu, 0xdeadbeefu,
                                        0x80000800u, 0xfffff800u,
                                        0xaaaaaaaau};
  static const uint64_t only64[] = {
      0x100000000ULL,         0x7fffffffffffffffULL, 0x8000000000000000ULL,
      0x123456789abcdef0ULL,  0xfedcba9876543210ULL, 1ULL << 31,
      (1ULL << 31) - 1,       (1ULL << 31) + 1,      1ULL << 32,
      (1ULL << 32) - 1,       (1ULL << 32) + 1,      1ULL << 44,
      (1ULL << 44) - 1,       (1ULL << 44) + 0x800,  1ULL << 63,
      (1ULL << 63) - 1,       (1ULL << 63) + 1,      0xffffffff00000000ULL,
      0x00000000ffff0000ULL,  0xffff0000ffff0000ULL, 0x0f0f0f0f0f0f0f0fULL,
      0x8000000080000000ULL,  0xfffffffffffff800ULL, 0x00000fffffffffffULL,
      0x7ffffffff800ULL,      0xdeadbeefcafebabeULL, 0x0000123400005678ULL,
      0xffffffff7ffff800ULL};
  size_t i;
  riscv_bind_label(&p->e, p->main_l);
  emit_enter(p, 16, 0);
  for (i = 0; i < sizeof common / sizeof common[0]; i++) {
    riscv_emit_load_imm(&p->e, RISCV_A0, common[i]);
    emit_put_hex(p, RISCV_A0);
    exp_hex(p, mask_x(p->xlen, (uint64_t)common[i]));
  }
  for (i = 0; i < sizeof unsigned32 / sizeof unsigned32[0]; i++) {
    riscv_emit_load_imm(&p->e, RISCV_A0, (int64_t)unsigned32[i]);
    emit_put_hex(p, RISCV_A0);
    exp_hex(p, unsigned32[i]);
  }
  for (i = 0; p->xlen == 64 && i < sizeof only64 / sizeof only64[0]; i++) {
    riscv_emit_load_imm(&p->e, RISCV_A0, (int64_t)only64[i]);
    emit_put_hex(p, RISCV_A0);
    exp_hex(p, only64[i]);
  }
  riscv_emit_i(&p->e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  emit_leave(p, 16, 0);
}

static int model_branch(int xlen, RiscvOp op, int64_t a, int64_t b) {
  uint64_t ua = mask_x(xlen, (uint64_t)a), ub = mask_x(xlen, (uint64_t)b);
  switch (op) {
  case RISCV_OP_BEQ: return a == b;
  case RISCV_OP_BNE: return a != b;
  case RISCV_OP_BLT: return a < b;
  case RISCV_OP_BGE: return a >= b;
  case RISCV_OP_BLTU: return ua < ub;
  default: return ua >= ub;
  }
}

static void build_branches(Prog *p) {
  static const RiscvOp ops[] = {RISCV_OP_BEQ, RISCV_OP_BNE,  RISCV_OP_BLT,
                                RISCV_OP_BGE, RISCV_OP_BLTU, RISCV_OP_BGEU};
  int64_t min = p->xlen == 32 ? -2147483647LL - 1 : INT64_MIN;
  int64_t max = p->xlen == 32 ? 2147483647LL : INT64_MAX;
  int64_t pairs[][2] = {{5, 5},   {3, 7},    {7, 3},     {-1, 1},
                        {1, -1},  {min, max}, {max, min}, {0, -1},
                        {-1, 0},  {min, min}, {min, 0},   {0, min},
                        {-2, -1}, {-1, -1}};
  size_t i, j;
  riscv_bind_label(&p->e, p->main_l);
  emit_enter(p, 16, 0);
  for (i = 0; i < 6; i++) {
    for (j = 0; j < sizeof pairs / sizeof pairs[0]; j++) {
      int taken = riscv_new_label(&p->e);
      riscv_emit_load_imm(&p->e, RISCV_A1, pairs[j][0]);
      riscv_emit_load_imm(&p->e, RISCV_A2, pairs[j][1]);
      riscv_emit_i(&p->e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, '1');
      riscv_emit_branch(&p->e, ops[i], RISCV_A1, RISCV_A2, taken);
      riscv_emit_i(&p->e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, '0');
      riscv_bind_label(&p->e, taken);
      riscv_emit_call(&p->e, p->putc_l);
      exp_char(p, model_branch(p->xlen, ops[i], pairs[j][0], pairs[j][1])
                      ? '1' : '0');
    }
    emit_putc(p, '\n');
    exp_char(p, '\n');
  }
  riscv_emit_i(&p->e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  emit_leave(p, 16, 0);
}

static size_t emit_branch_at(Prog *p, RiscvOp op, int label) {
  size_t idx = p->e.item_count;
  riscv_emit_branch(&p->e, op, RISCV_S1, RISCV_S1, label);
  return idx;
}

static void emit_fail_exit(Prog *p, int code, int exit_l) {
  emit_putc(p, 'Z');
  riscv_emit_i(&p->e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, code);
  riscv_emit_jump(&p->e, exit_l);
}

typedef struct {
  size_t idx;
  size_t want;
  const char *what;
} SizeCheck;

static int build_far_branch(Prog *p, SizeCheck *sizes) {
  RiscvEmit *e = &p->e;
  int f1 = riscv_new_label(e), f2 = riscv_new_label(e);
  int f3 = riscv_new_label(e), f4 = riscv_new_label(e);
  int f5 = riscv_new_label(e), back = riscv_new_label(e);
  int badb = riscv_new_label(e), bad2 = riscv_new_label(e);
  int exit_l = riscv_new_label(e);
  int n = 0;

  riscv_bind_label(e, p->main_l);
  emit_enter(p, 32, 2);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_S1, RISCV_ZERO, 1);
  emit_putc(p, 'A');
  sizes[n].idx = emit_branch_at(p, RISCV_OP_BEQ, f1);
  sizes[n].want = 8;
  sizes[n++].what = "forward taken over 5 KiB";
  riscv_bind_label(e, badb);
  emit_fail_exit(p, 3, exit_l);
  emit_filler(e, NEAR_FILLER);

  riscv_bind_label(e, f1);
  emit_putc(p, 'B');
  sizes[n].idx = emit_branch_at(p, RISCV_OP_BNE, bad2);
  sizes[n].want = 8;
  sizes[n++].what = "forward not taken over 5 KiB";
  emit_putc(p, 'C');
  riscv_emit_jump(e, f2);
  riscv_bind_label(e, back);
  emit_putc(p, 'E');
  sizes[n].idx = emit_branch_at(p, RISCV_OP_BNE, badb);
  sizes[n].want = 8;
  sizes[n++].what = "backward not taken over 5 KiB";
  emit_putc(p, 'F');
  riscv_emit_jump(e, f3);
  emit_filler(e, NEAR_FILLER);

  riscv_bind_label(e, bad2);
  emit_fail_exit(p, 4, exit_l);
  riscv_bind_label(e, f2);
  emit_putc(p, 'D');
  sizes[n].idx = emit_branch_at(p, RISCV_OP_BEQ, back);
  sizes[n].want = 8;
  sizes[n++].what = "backward taken over 5 KiB";
  emit_fail_exit(p, 5, exit_l);
  riscv_bind_label(e, f3);
  emit_putc(p, 'G');
  sizes[n].idx = emit_branch_at(p, RISCV_OP_BGEU, f4);
  sizes[n].want = 12;
  sizes[n++].what = "forward branch over 1.1 MiB";
  emit_fail_exit(p, 6, exit_l);
  riscv_bind_label(e, f5);
  emit_putc(p, 'I');
  emit_putc(p, '\n');
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  riscv_emit_jump(e, exit_l);
  emit_filler(e, FAR_FILLER);

  riscv_bind_label(e, f4);
  emit_putc(p, 'H');
  sizes[n].idx = e->item_count;
  riscv_emit_jump(e, f5);
  sizes[n].want = 8;
  sizes[n++].what = "backward jump over 1.1 MiB";
  riscv_bind_label(e, exit_l);
  emit_leave(p, 32, 2);
  exp_str(p, "ABCDEFGHI\n");
  return n;
}

static size_t build_calls(Prog *p) {
  RiscvEmit *e = &p->e;
  int f1 = riscv_new_label(e), f2 = riscv_new_label(e);
  int f3 = riscv_new_label(e), fib = riscv_new_label(e);
  int far = riscv_new_label(e), base = riscv_new_label(e);
  int aligned = riscv_new_label(e);
  size_t far_idx;

  riscv_bind_label(e, p->main_l);
  emit_enter(p, 16, 0);
  riscv_emit_call(e, f1);
  emit_putc(p, '\n');
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 15);
  riscv_emit_call(e, fib);
  emit_put_hex(p, RISCV_A0);
  riscv_emit_label_address(e, RISCV_T1, f3);
  riscv_emit_i(e, RISCV_OP_JALR, RISCV_RA, RISCV_T1, 0);
  far_idx = e->item_count;
  riscv_emit_call(e, far);
  emit_putc(p, '\n');
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  emit_leave(p, 16, 0);
  exp_str(p, "abc\n");
  exp_hex(p, 610);
  exp_str(p, "LF\n");

  riscv_bind_label(e, f1);
  emit_enter(p, 16, 0);
  emit_putc(p, 'a');
  riscv_emit_call(e, f2);
  emit_putc(p, 'c');
  emit_leave(p, 16, 0);

  riscv_bind_label(e, f2);
  emit_enter(p, 16, 0);
  riscv_emit_i(e, RISCV_OP_ANDI, RISCV_T1, RISCV_SP, 15);
  riscv_emit_branch(e, RISCV_OP_BEQ, RISCV_T1, RISCV_ZERO, aligned);
  emit_putc(p, '!');
  riscv_bind_label(e, aligned);
  emit_putc(p, 'b');
  emit_leave(p, 16, 0);

  riscv_bind_label(e, f3);
  emit_enter(p, 16, 0);
  emit_putc(p, 'L');
  emit_leave(p, 16, 0);

  riscv_bind_label(e, fib);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T0, RISCV_ZERO, 2);
  riscv_emit_branch(e, RISCV_OP_BLT, RISCV_A0, RISCV_T0, base);
  emit_enter(p, 32, 2);
  emit_mv(e, RISCV_S0, RISCV_A0);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_S0, -1);
  riscv_emit_call(e, fib);
  emit_mv(e, RISCV_S1, RISCV_A0);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_S0, -2);
  riscv_emit_call(e, fib);
  riscv_emit_r(e, RISCV_OP_ADD, RISCV_A0, RISCV_A0, RISCV_S1);
  emit_leave(p, 32, 2);
  riscv_bind_label(e, base);
  emit_ret(e);

  emit_filler(e, FAR_FILLER);
  riscv_bind_label(e, far);
  emit_enter(p, 16, 0);
  emit_putc(p, 'F');
  emit_leave(p, 16, 0);
  return far_idx;
}

static void build_big_frame(Prog *p) {
  static const int64_t offs[] = {0, 2040, 2048, 4096, 65536};
  uint64_t vals[5];
  int i;
  for (i = 0; i < 5; i++) {
    uint64_t v = 0x1111111111111111ULL * (uint64_t)(i + 1) ^
                 0x8000000000000001ULL;
    vals[i] = p->xlen == 32 ? (uint64_t)(uint32_t)(v >> 16) : v;
  }
  riscv_bind_label(&p->e, p->main_l);
  emit_enter(p, 16, 0);
  riscv_emit_add_imm(&p->e, RISCV_SP, RISCV_SP, -70000);
  for (i = 0; i < 5; i++) {
    riscv_emit_load_imm(&p->e, RISCV_A1, (int64_t)vals[i]);
    riscv_emit_store(&p->e, op_sx(p), RISCV_A1, RISCV_SP, offs[i]);
  }
  for (i = 4; i >= 0; i--) {
    riscv_emit_load(&p->e, op_lx(p), RISCV_A0, RISCV_SP, offs[i]);
    emit_put_hex(p, RISCV_A0);
    exp_hex(p, vals[i]);
  }
  riscv_emit_load(&p->e, RISCV_OP_LB, RISCV_A0, RISCV_SP, 65536);
  emit_put_hex(p, RISCV_A0);
  exp_hex(p, mask_x(p->xlen, (uint64_t)sext_bits(vals[4], 8)));
  riscv_emit_add_imm(&p->e, RISCV_SP, RISCV_SP, 70000);
  riscv_emit_i(&p->e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  emit_leave(p, 16, 0);
}

static void put_le(unsigned char *b, uint64_t v, int n) {
  int i;
  for (i = 0; i < n; i++) b[i] = (unsigned char)(v >> (8 * i));
}

static int build_far_text(Prog *p) {
  RiscvEmit fe;
  size_t far_text, base = 0;
  int ok;
  far_text = binary_emitter_get_or_create_section(
      p->bin, ".text.far", BINARY_SECTION_TEXT, 0, 4);
  riscv_emit_init(&fe, p->xlen);
  riscv_emit_load_imm(&fe, RISCV_T0, UART);
  riscv_emit_i(&fe, RISCV_OP_ADDI, RISCV_T1, RISCV_ZERO, 'Q');
  riscv_emit_store(&fe, RISCV_OP_SB, RISCV_T1, RISCV_T0, 0);
  riscv_emit_i(&fe, RISCV_OP_ADDI, RISCV_T1, RISCV_ZERO, '\n');
  riscv_emit_store(&fe, RISCV_OP_SB, RISCV_T1, RISCV_T0, 0);
  riscv_emit_i(&fe, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0x77);
  emit_ret(&fe);
  ok = riscv_emit_finalize(&fe) &&
       riscv_emit_to_section(&fe, p->bin, far_text, &base) &&
       binary_emitter_define_symbol(p->bin, "far_func", BINARY_SYMBOL_LOCAL,
                                    far_text, base, fe.code_size);
  check(ok, "symbols rv%d: .text.far built: %s", p->xlen,
        riscv_error_reason(&fe));
  check(far_text != p->text, "symbols rv%d: .text.far is its own section",
        p->xlen);
  riscv_emit_free(&fe);
  return ok;
}

#define BIG_WORDS 2560

static uint32_t big_value(size_t i) {
  return (uint32_t)((i + 1) * 0x9e3779b1u) ^ 0x5bd1e995u;
}

static void emit_symbol_addends(Prog *p) {
  static const int64_t addends[] = {0, 0x7fc, 0x800, 0xffc,
                                    0x1000, 0x17fc, 0x1800};
  RiscvEmit *e = &p->e;
  unsigned char *bytes = malloc(BIG_WORDS * 4);
  uint32_t model[BIG_WORDS];
  size_t i;
  for (i = 0; i < BIG_WORDS; i++) {
    model[i] = big_value(i);
    put_le(bytes + 4 * i, model[i], 4);
  }
  define_data(p, p->data, "big_arr", bytes, BIG_WORDS * 4, 8);
  free(bytes);
  for (i = 0; i < sizeof addends / sizeof addends[0]; i++) {
    riscv_emit_symbol_load(e, RISCV_OP_LW, RISCV_A0, "big_arr", addends[i]);
    emit_put_hex(p, RISCV_A0);
    exp_hex(p, mask_x(p->xlen, (uint64_t)sext_bits(model[addends[i] / 4], 32)));
  }
  for (i = 0; i < sizeof addends / sizeof addends[0]; i++) {
    riscv_emit_symbol_address(e, RISCV_A0, "big_arr", addends[i]);
    riscv_emit_load(e, RISCV_OP_LW, RISCV_A0, RISCV_A0, 0);
    emit_put_hex(p, RISCV_A0);
    exp_hex(p, mask_x(p->xlen, (uint64_t)sext_bits(model[addends[i] / 4], 32)));
  }
  for (i = 0; i < sizeof addends / sizeof addends[0]; i++) {
    uint32_t v = 0x0c0de000u | (uint32_t)i;
    riscv_emit_load_imm(e, RISCV_A1, v);
    riscv_emit_symbol_store(e, RISCV_OP_SW, RISCV_A1, RISCV_T0, "big_arr",
                            addends[i]);
    model[addends[i] / 4] = v;
  }
  for (i = 0; i < sizeof addends / sizeof addends[0]; i++) {
    riscv_emit_symbol_load(e, RISCV_OP_LW, RISCV_A0, "big_arr", addends[i]);
    emit_put_hex(p, RISCV_A0);
    exp_hex(p, model[addends[i] / 4]);
  }
  for (i = 0; i < sizeof addends / sizeof addends[0]; i++) {
    riscv_emit_symbol_load(e, RISCV_OP_LW, RISCV_A0, "big_arr",
                           addends[i] + 4);
    emit_put_hex(p, RISCV_A0);
    exp_hex(
        p, mask_x(p->xlen, (uint64_t)sext_bits(model[addends[i] / 4 + 1], 32)));
  }
}

static void build_symbols(Prog *p) {
  RiscvEmit *e = &p->e;
  unsigned char word[4], arr[16], dword[8];
  uint32_t arr0 = 0x11111111u;
  put_le(word, 0x87654321u, 4);
  put_le(arr, 0x11111111u, 4);
  put_le(arr + 4, 0x22222222u, 4);
  put_le(arr + 8, 0x33333333u, 4);
  put_le(arr + 12, 0x44444444u, 4);
  put_le(dword, 0xfedcba9876543210ULL, 8);
  define_data(p, p->data, "sym_word", word, 4, 4);
  define_data(p, p->data, "sym_slot", NULL, 4, 4);
  define_data(p, p->data, "sym_arr", arr, 16, 4);
  define_data(p, p->data, "sym_dword", dword, 8, 8);
  define_data(p, p->bss, "bss_word", NULL, 8, 8);
  build_far_text(p);

  riscv_bind_label(e, p->main_l);
  emit_enter(p, 16, 0);
  riscv_emit_symbol_load(e, RISCV_OP_LW, RISCV_A0, "sym_word", 0);
  emit_put_hex(p, RISCV_A0);
  exp_hex(p, mask_x(p->xlen, (uint64_t)sext_bits(0x87654321u, 32)));

  riscv_emit_load_imm(e, RISCV_A1, 0x5a5a1234);
  riscv_emit_symbol_store(e, RISCV_OP_SW, RISCV_A1, RISCV_T0, "sym_slot", 0);
  riscv_emit_symbol_load(e, RISCV_OP_LW, RISCV_A0, "sym_slot", 0);
  emit_put_hex(p, RISCV_A0);
  exp_hex(p, 0x5a5a1234u);

  riscv_emit_symbol_load(e, RISCV_OP_LW, RISCV_A0, "bss_word", 0);
  emit_put_hex(p, RISCV_A0);
  exp_hex(p, 0);

  riscv_emit_symbol_load(e, RISCV_OP_LW, RISCV_A0, "sym_arr", 8);
  emit_put_hex(p, RISCV_A0);
  exp_hex(p, 0x33333333u);

  riscv_emit_symbol_address(e, RISCV_A0, "sym_arr", 12);
  riscv_emit_load(e, RISCV_OP_LW, RISCV_A0, RISCV_A0, 0);
  emit_put_hex(p, RISCV_A0);
  exp_hex(p, 0x44444444u);

  riscv_emit_symbol_store(e, RISCV_OP_SH, RISCV_A1, RISCV_T0, "sym_arr", 2);
  riscv_emit_symbol_load(e, RISCV_OP_LW, RISCV_A0, "sym_arr", 0);
  emit_put_hex(p, RISCV_A0);
  arr0 = (arr0 & 0xFFFFu) | (0x1234u << 16);
  exp_hex(p, arr0);

  if (p->xlen == 64) {
    riscv_emit_symbol_load(e, RISCV_OP_LD, RISCV_A0, "sym_dword", 0);
    emit_put_hex(p, RISCV_A0);
    exp_hex(p, 0xfedcba9876543210ULL);
    riscv_emit_load_imm(e, RISCV_A1, 0x0102030405060708LL);
    riscv_emit_symbol_store(e, RISCV_OP_SD, RISCV_A1, RISCV_T0, "sym_dword",
                            0);
    riscv_emit_symbol_load(e, RISCV_OP_LWU, RISCV_A0, "sym_dword", 4);
    emit_put_hex(p, RISCV_A0);
    exp_hex(p, 0x01020304u);
  }

  emit_symbol_addends(p);

  riscv_emit_symbol_call(e, "far_func");
  exp_str(p, "Q\n");
  emit_put_hex(p, RISCV_A0);
  exp_hex(p, 0x77);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  emit_leave(p, 16, 0);
}

static void build_trap(Prog *p) {
  RiscvEmit *e = &p->e;
  int handler = riscv_new_label(e);
  riscv_bind_label(e, p->main_l);
  emit_enter(p, 16, 0);
  riscv_emit_label_address(e, RISCV_T0, handler);
  emit_csr(e, RISCV_OP_CSRRW, RISCV_ZERO, RISCV_T0, CSR_MTVEC);
  emit_csr(e, RISCV_OP_CSRRWI, RISCV_ZERO, 21, CSR_MSCRATCH);
  emit_csr(e, RISCV_OP_CSRRCI, RISCV_A0, 1, CSR_MSCRATCH);
  emit_put_hex(p, RISCV_A0);
  exp_hex(p, 21);
  emit_csr(e, RISCV_OP_CSRRS, RISCV_A0, RISCV_ZERO, CSR_MSCRATCH);
  emit_put_hex(p, RISCV_A0);
  exp_hex(p, 20);
  riscv_emit_fixed(e, RISCV_OP_ECALL);
  exp_char(p, 'T');
  exp_hex(p, 11);
  emit_putc(p, 'R');
  emit_putc(p, '\n');
  exp_str(p, "R\n");
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  emit_leave(p, 16, 0);

  riscv_emit_align(e, 4);
  riscv_bind_label(e, handler);
  riscv_emit_add_imm(e, RISCV_SP, RISCV_SP, -16);
  riscv_emit_store(e, op_sx(p), RISCV_RA, RISCV_SP, 16 - p->W);
  riscv_emit_store(e, op_sx(p), RISCV_A0, RISCV_SP, 16 - 2 * p->W);
  emit_putc(p, 'T');
  emit_csr(e, RISCV_OP_CSRRS, RISCV_A0, RISCV_ZERO, CSR_MCAUSE);
  emit_put_hex(p, RISCV_A0);
  emit_csr(e, RISCV_OP_CSRRS, RISCV_T0, RISCV_ZERO, CSR_MEPC);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_T0, RISCV_T0, 4);
  emit_csr(e, RISCV_OP_CSRRW, RISCV_ZERO, RISCV_T0, CSR_MEPC);
  riscv_emit_load(e, op_lx(p), RISCV_A0, RISCV_SP, 16 - 2 * p->W);
  riscv_emit_load(e, op_lx(p), RISCV_RA, RISCV_SP, 16 - p->W);
  riscv_emit_add_imm(e, RISCV_SP, RISCV_SP, 16);
  riscv_emit_fixed(e, RISCV_OP_MRET);
}

typedef struct {
  size_t idx[2];
  int target;
  size_t want;
  const char *what;
} PairCheck;

enum { PF_ADDR, PF_CALL, PF_JUMP, PF_BRANCH };

static void emit_pair_instance(Prog *p, int form, int target, char letter,
                               int exit_l, size_t *idx) {
  RiscvEmit *e = &p->e;
  int cont = riscv_new_label(e);
  riscv_emit_align(e, 0x800);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_S0, RISCV_ZERO, letter);
  if (form == PF_JUMP || form == PF_BRANCH) {
    riscv_emit_label_address(e, RISCV_S1, cont);
  }
  *idx = e->item_count;
  switch (form) {
  case PF_ADDR:
    riscv_emit_label_address(e, RISCV_T1, target);
    riscv_emit_i(e, RISCV_OP_JALR, RISCV_RA, RISCV_T1, 0);
    break;
  case PF_CALL:
    riscv_emit_call(e, target);
    break;
  case PF_JUMP:
    riscv_emit_jump(e, target);
    break;
  default:
    riscv_emit_branch(e, RISCV_OP_BNE, RISCV_S0, RISCV_ZERO, target);
    emit_fail_exit(p, 7, exit_l);
    break;
  }
  riscv_bind_label(e, cont);
  exp_char(p, letter);
}

static int build_far_pairs(Prog *p, PairCheck *pc) {
  RiscvEmit *e = &p->e;
  int back_fn = riscv_new_label(e), fwd_fn = riscv_new_label(e);
  int far_fn = riscv_new_label(e), land = riscv_new_label(e);
  int exit_l = riscv_new_label(e);
  static const int forms[] = {PF_ADDR, PF_ADDR, PF_CALL, PF_JUMP, PF_BRANCH};
  static const char *whats[] = {"label_address backward",
                                "label_address forward", "call over 1.1 MiB",
                                "jump over 1.1 MiB", "branch over 1.1 MiB"};
  const size_t wants[] = {8, 8, 8, 8, p->compressed ? 10u : 12u};
  int targets[5];
  char letter = 'a';
  int n, k;
  targets[0] = back_fn;
  targets[1] = fwd_fn;
  targets[2] = far_fn;
  targets[3] = land;
  targets[4] = land;

  riscv_bind_label(e, back_fn);
  emit_enter(p, 16, 0);
  emit_mv(e, RISCV_A0, RISCV_S0);
  riscv_emit_call(e, p->putc_l);
  emit_leave(p, 16, 0);

  riscv_bind_label(e, p->main_l);
  emit_enter(p, 32, 2);
  for (n = 0; n < 5; n++) {
    for (k = 0; k < 2; k++) {
      emit_pair_instance(p, forms[n], targets[n], letter++, exit_l,
                         &pc[n].idx[k]);
    }
    pc[n].target = targets[n];
    pc[n].want = wants[n];
    pc[n].what = whats[n];
  }
  emit_putc(p, '\n');
  exp_char(p, '\n');
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  riscv_bind_label(e, exit_l);
  emit_leave(p, 32, 2);

  riscv_bind_label(e, fwd_fn);
  emit_enter(p, 16, 0);
  emit_mv(e, RISCV_A0, RISCV_S0);
  riscv_emit_call(e, p->putc_l);
  emit_leave(p, 16, 0);

  emit_filler(e, FAR_FILLER);
  riscv_bind_label(e, far_fn);
  emit_enter(p, 16, 0);
  emit_mv(e, RISCV_A0, RISCV_S0);
  riscv_emit_call(e, p->putc_l);
  emit_leave(p, 16, 0);

  riscv_bind_label(e, land);
  emit_mv(e, RISCV_A0, RISCV_S0);
  riscv_emit_call(e, p->putc_l);
  riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, RISCV_S1, 0);
  return n;
}

static void check_far_pairs(Prog *p, const PairCheck *pc, int n) {
  int i;
  for (i = 0; i < n; i++) {
    const RiscvItem *a = &p->e.items[pc[i].idx[0]];
    const RiscvItem *b = &p->e.items[pc[i].idx[1]];
    int64_t t = (int64_t)riscv_label_offset(&p->e, pc[i].target);
    int64_t da = t - (int64_t)a->offset, db = t - (int64_t)b->offset;
    check(a->size == pc[i].want && b->size == pc[i].want,
          "far_pairs rv%d: %s took %zu/%zu bytes, want %zu", p->xlen,
          pc[i].what, a->size, b->size, pc[i].want);
    check(b->offset - a->offset == 0x800,
          "far_pairs rv%d: %s instances are %zu bytes apart", p->xlen,
          pc[i].what, b->offset - a->offset);
    check(((da ^ db) & 0x800) != 0,
          "far_pairs rv%d: %s displacements do not differ in bit 11",
          p->xlen, pc[i].what);
  }
}

static int build_far_conditions(Prog *p, SizeCheck *sizes) {
  static const RiscvOp ops[] = {RISCV_OP_BEQ, RISCV_OP_BNE,  RISCV_OP_BLT,
                                RISCV_OP_BGE, RISCV_OP_BLTU, RISCV_OP_BGEU};
  static const int64_t pairs[][2] = {{-1, 1}, {1, -1}, {5, 5}, {3, 7},
                                     {-7, -3}};
  RiscvEmit *e = &p->e;
  size_t i, j;
  int n = 0;
  riscv_bind_label(e, p->main_l);
  emit_enter(p, 16, 0);
  for (i = 0; i < 6; i++) {
    for (j = 0; j < sizeof pairs / sizeof pairs[0]; j++) {
      int taken = riscv_new_label(e);
      riscv_emit_load_imm(e, RISCV_A1, pairs[j][0]);
      riscv_emit_load_imm(e, RISCV_A2, pairs[j][1]);
      riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, '1');
      sizes[n].idx = e->item_count;
      sizes[n].want = 8;
      sizes[n++].what = riscv_op_info(ops[i])->mnemonic;
      riscv_emit_branch(e, ops[i], RISCV_A1, RISCV_A2, taken);
      riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, '0');
      riscv_emit_jump(e, taken);
      emit_filler(e, 4200);
      riscv_bind_label(e, taken);
      riscv_emit_call(e, p->putc_l);
      exp_char(p, model_branch(p->xlen, ops[i], pairs[j][0], pairs[j][1])
                      ? '1' : '0');
    }
    emit_putc(p, '\n');
    exp_char(p, '\n');
  }
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  emit_leave(p, 16, 0);
  return n;
}

static void check_sizes(Prog *p, const SizeCheck *sizes, int n) {
  int i;
  for (i = 0; i < n; i++) {
    size_t got = sizes[i].idx < p->e.item_count
                     ? p->e.items[sizes[i].idx].size : 0;
    check(got == sizes[i].want, "%s rv%d: %s took %zu bytes, want %zu",
          p->name, p->xlen, sizes[i].what, got, sizes[i].want);
  }
}

typedef struct {
  size_t idx;
  int target;
  size_t want;
  int64_t delta;
  char what[48];
} ShortCheck;

static void short_case(Prog *p, int kind, int backward, size_t filler,
                       char letter, int exit_l, ShortCheck *sc) {
  RiscvEmit *e = &p->e;
  int t = riscv_new_label(e), cont = riscv_new_label(e);
  int setup = riscv_new_label(e), b_l = riscv_new_label(e);
  int call = kind == KC_JAL;
  RiscvOp op = kind == KC_BNEZ ? RISCV_OP_BNE : RISCV_OP_BEQ;
  riscv_emit_label_address(e, RISCV_S1, cont);
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_S0, RISCV_ZERO, kind == KC_BNEZ);
  if (backward) {
    riscv_emit_jump(e, setup);
    riscv_bind_label(e, t);
    riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, call ? RISCV_RA : RISCV_S1, 0);
    emit_fill_c(e, filler);
    riscv_bind_label(e, b_l);
  }
  sc->idx = e->item_count;
  sc->target = t;
  if (kind == KC_BEQZ || kind == KC_BNEZ) {
    riscv_emit_branch(e, op, RISCV_S0, RISCV_ZERO, t);
  } else if (kind == KC_J) {
    riscv_emit_jump(e, t);
  } else {
    riscv_emit_call(e, t);
    riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, RISCV_S1, 0);
  }
  if (backward) {
    emit_fail_exit(p, 8, exit_l);
    riscv_bind_label(e, setup);
    riscv_emit_jump(e, b_l);
  } else {
    emit_fill_c(e, filler);
    riscv_bind_label(e, t);
    if (call) {
      riscv_emit_i(e, RISCV_OP_JALR, RISCV_ZERO, RISCV_RA, 0);
    }
  }
  riscv_bind_label(e, cont);
  emit_putc(p, letter);
  exp_char(p, letter);
}

static int build_short_forms(Prog *p, ShortCheck *sc) {
  static const struct {
    int kind, back;
    size_t filler, want;
    int64_t delta;
    const char *what;
  } cases[] = {
      {KC_BEQZ, 0, 252, 2, 254, "c.beqz +254"},
      {KC_BEQZ, 0, 254, 4, 258, "beq +258 (c.beqz +256 does not reach)"},
      {KC_BNEZ, 1, 254, 2, -256, "c.bnez -256"},
      {KC_BNEZ, 1, 256, 4, -258, "bne -258 (c.bnez does not reach)"},
      {KC_BEQZ, 1, 254, 2, -256, "c.beqz -256"},
      {KC_BNEZ, 0, 254, 4, 258, "bne +258"},
      {KC_J, 0, 2044, 2, 2046, "c.j +2046"},
      {KC_J, 0, 2046, 4, 2050, "jal +2050 (c.j +2048 does not reach)"},
      {KC_J, 1, 2046, 2, -2048, "c.j -2048"},
      {KC_J, 1, 2048, 4, -2050, "jal -2050"},
      {KC_JAL, 0, 2042, 2, 2046, "c.jal +2046"},
      {KC_JAL, 0, 2044, 4, 2050, "jal ra +2050"},
      {KC_JAL, 1, 2046, 2, -2048, "c.jal -2048"},
      {KC_JAL, 1, 2048, 4, -2050, "jal ra -2050"},
  };
  RiscvEmit *e = &p->e;
  int exit_l = riscv_new_label(e);
  int n = 0;
  size_t i;
  riscv_bind_label(e, p->main_l);
  emit_enter(p, 32, 2);
  for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    int short_call = cases[i].kind == KC_JAL && p->xlen == 64;
    short_case(p, cases[i].kind, cases[i].back, cases[i].filler,
               (char)('a' + i), exit_l, &sc[n]);
    sc[n].want = short_call ? 4 : cases[i].want;
    sc[n].delta = cases[i].delta;
    if (short_call && cases[i].want == 2) {
      sc[n].delta += cases[i].back ? 0 : 2;
    }
    snprintf(sc[n].what, sizeof sc[n].what, "%s", cases[i].what);
    n++;
  }
  emit_putc(p, '\n');
  exp_char(p, '\n');
  riscv_emit_i(e, RISCV_OP_ADDI, RISCV_A0, RISCV_ZERO, 0);
  riscv_bind_label(e, exit_l);
  emit_leave(p, 32, 2);
  return n;
}

static void check_short_forms(Prog *p, const ShortCheck *sc, int n) {
  int i;
  for (i = 0; i < n; i++) {
    const RiscvItem *it = &p->e.items[sc[i].idx];
    int64_t delta = (int64_t)riscv_label_offset(&p->e, sc[i].target) -
                    (int64_t)it->offset;
    check(it->size == sc[i].want && delta == sc[i].delta,
          "short_forms rv%d: %s took %zu bytes at distance %lld, want %zu at "
          "%lld",
          p->xlen, sc[i].what, it->size, (long long)delta, sc[i].want,
          (long long)sc[i].delta);
  }
}

static void build_programs(int xlen, const char *outdir) {
  Prog p;
  SizeCheck sizes[8];
  SizeCheck conds[32];
  PairCheck pairs[5];
  int n;
  size_t far_idx;

  prog_begin(&p, "hello", xlen);
  build_hello(&p);
  prog_end(&p, outdir);

  prog_begin(&p, "exit42", xlen);
  build_exit42(&p);
  prog_end(&p, outdir);

  prog_begin(&p, "arith", xlen);
  build_arith(&p);
  prog_end(&p, outdir);

  prog_begin(&p, "memory", xlen);
  build_memory(&p);
  prog_end(&p, outdir);

  prog_begin(&p, "constants", xlen);
  build_constants(&p);
  prog_end(&p, outdir);

  prog_begin(&p, "branches", xlen);
  build_branches(&p);
  prog_end(&p, outdir);

  prog_begin(&p, "far_branch", xlen);
  n = build_far_branch(&p, sizes);
  if (riscv_emit_finalize(&p.e)) check_sizes(&p, sizes, n);
  prog_end(&p, outdir);

  prog_begin(&p, "calls", xlen);
  far_idx = build_calls(&p);
  if (riscv_emit_finalize(&p.e)) {
    sizes[0].idx = far_idx;
    sizes[0].want = 8;
    sizes[0].what = "call over 1.1 MiB";
    check_sizes(&p, sizes, 1);
  }
  prog_end(&p, outdir);

  prog_begin(&p, "far_pairs", xlen);
  n = build_far_pairs(&p, pairs);
  if (riscv_emit_finalize(&p.e)) check_far_pairs(&p, pairs, n);
  prog_end(&p, outdir);

  prog_begin(&p, "far_conditions", xlen);
  n = build_far_conditions(&p, conds);
  if (riscv_emit_finalize(&p.e)) check_sizes(&p, conds, n);
  prog_end(&p, outdir);

  prog_begin(&p, "big_frame", xlen);
  build_big_frame(&p);
  prog_end(&p, outdir);

  prog_begin(&p, "symbols", xlen);
  build_symbols(&p);
  prog_end(&p, outdir);

  prog_begin(&p, "trap", xlen);
  build_trap(&p);
  prog_end(&p, outdir);

  if (g_build_compressed) {
    ShortCheck shorts[16];
    prog_begin(&p, "short_forms", xlen);
    n = build_short_forms(&p, shorts);
    if (riscv_emit_finalize(&p.e)) check_short_forms(&p, shorts, n);
    prog_end(&p, outdir);
  }
}

int main(int argc, char **argv) {
  char path[1024];
  int xlen;
  if (argc != 2) {
    fprintf(stderr, "usage: %s <outdir>\n", argv[0]);
    return 2;
  }
  snprintf(path, sizeof path, "%s/manifest.txt", argv[1]);
  if (!write_file(path, "", 0, "wb")) {
    fprintf(stderr, "cannot write %s\n", path);
    return 2;
  }
  for (xlen = 32; xlen <= 64; xlen += 32) {
    check_relaxation(xlen);
    check_inversion(xlen);
    check_labels(xlen);
    check_add_imm_and_offsets(xlen);
    check_errors(xlen);
    check_asm_align(xlen);
    check_relocs(xlen);
    check_relaxation_c(xlen);
    check_c_every_offset(xlen);
    check_c_not_short(xlen);
    check_c_plain(xlen);
    check_c_align(xlen);
    check_c_add_imm(xlen);
    check_c_errors(xlen);
    check_asm_c(xlen);
    check_asm_bitmanip(xlen);
  }
  check_load_imm();
  check_c_load_imm();
  check_patch_pair();
  for (g_build_compressed = 0; g_build_compressed < 2; g_build_compressed++) {
    for (xlen = 32; xlen <= 64; xlen += 32) {
      build_programs(xlen, argv[1]);
    }
  }
  printf("%d passed, %d failed\n", g_pass, g_fail);
  puts(g_fail ? "RESULT: FAIL" : "RESULT: PASS");
  return g_fail ? 1 : 0;
}
