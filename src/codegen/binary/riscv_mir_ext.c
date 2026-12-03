#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_FACT_ROUNDS 200
#define RM_FACT_PATIENCE 8
#define RM_ALL_BITS (~(uint64_t)0)
#define RM_LOW32 ((uint64_t)0xFFFFFFFFu)

typedef struct {
  unsigned char z;
  unsigned char s;
} RmBits;

typedef struct {
  RmFunc *m;
  const RmDefs *d;
  int n;
  RmBits *bits;
  RmBits *next;
  RmBits *floor;
  int precise;
  uint64_t *demand;
  unsigned char *defined;
  unsigned char *mark;
} RmExt;

static int rm_clz(uint64_t v) {
  int n = 0;
  int step;
  if (!v) {
    return 64;
  }
  for (step = 32; step > 0; step >>= 1) {
    if (!(v >> (64 - step))) {
      v <<= step;
      n += step;
    }
  }
  return n;
}

static RmBits rm_bits(int z, int s) {
  RmBits b;
  z = z < 0 ? 0 : z > 64 ? 64 : z;
  s = s < 1 ? 1 : s > 64 ? 64 : s;
  b.z = (unsigned char)z;
  b.s = (unsigned char)(s < z ? z : s);
  return b;
}

static RmBits rm_bits_unknown(void) { return rm_bits(0, 1); }

static RmBits rm_bits_meet(RmBits a, RmBits b) {
  return rm_bits(a.z < b.z ? a.z : b.z, a.s < b.s ? a.s : b.s);
}

static RmBits rm_const_bits(int64_t v) {
  uint64_t u = (uint64_t)v;
  return rm_bits(rm_clz(u), rm_clz(v < 0 ? ~u : u));
}

static RmBits rm_reg_bits(const RmExt *x, int reg) {
  if (reg == RISCV_ZERO) {
    return rm_bits(64, 64);
  }
  if (!rm_is_vreg(reg)) {
    return rm_bits_unknown();
  }
  return x->bits[reg - RM_VREG0];
}

static int rm_min(int a, int b) { return a < b ? a : b; }

static int rm_max(int a, int b) { return a > b ? a : b; }

static RmBits rm_load_bits(RiscvOp op) {
  switch (op) {
  case RISCV_OP_LB:
    return rm_bits(0, 57);
  case RISCV_OP_LH:
    return rm_bits(0, 49);
  case RISCV_OP_LW:
    return rm_bits(0, 33);
  case RISCV_OP_LBU:
    return rm_bits(56, 1);
  case RISCV_OP_LHU:
    return rm_bits(48, 1);
  case RISCV_OP_LWU:
    return rm_bits(32, 1);
  default:
    return rm_bits_unknown();
  }
}

static int rm_is_word_op(RiscvOp op) {
  switch (op) {
  case RISCV_OP_ADDW:
  case RISCV_OP_SUBW:
  case RISCV_OP_SLLW:
  case RISCV_OP_SRLW:
  case RISCV_OP_SRAW:
  case RISCV_OP_MULW:
  case RISCV_OP_DIVW:
  case RISCV_OP_DIVUW:
  case RISCV_OP_REMW:
  case RISCV_OP_REMUW:
  case RISCV_OP_ADDIW:
  case RISCV_OP_SLLIW:
  case RISCV_OP_SRLIW:
  case RISCV_OP_SRAIW:
    return 1;
  default:
    return 0;
  }
}

static int rm_constant(const RmExt *x, int reg, int64_t *value) {
  const RmInst *def = rm_single_def(x->d, reg);
  if (!def || def->kind != RM_LI) {
    return 0;
  }
  *value = x->m->xlen == 32 ? (int64_t)(int32_t)(uint32_t)def->imm : def->imm;
  return 1;
}

static RmBits rm_word_bits(const RmExt *x, const RmInst *in) {
  int64_t c = 0;
  uint32_t divisor;
  if (in->op == RISCV_OP_SRLIW && in->imm >= 1) {
    RmBits a = rm_reg_bits(x, in->rs1);
    int narrow = a.z >= 32 ? a.z + (int)in->imm : 0;
    return rm_bits(rm_max(32 + (int)in->imm, narrow), 1);
  }
  if (in->op == RISCV_OP_SRAIW) {
    return rm_bits(0, 33 + (int)in->imm);
  }
  divisor = rm_constant(x, in->rs2, &c) ? (uint32_t)c : 0;
  if (in->op == RISCV_OP_REMUW && divisor >= 1 && divisor <= 0x80000000u) {
    return rm_bits(rm_clz(divisor - 1), 1);
  }
  if (in->op == RISCV_OP_DIVUW && divisor >= 2) {
    return rm_bits(33, 1);
  }
  return rm_bits(0, 33);
}

static RmBits rm_division_bits(const RmExt *x, const RmInst *in, RmBits a) {
  int64_t c = 0;
  int known = rm_constant(x, in->rs2, &c) && c != 0;
  if (in->op == RISCV_OP_DIVU) {
    return known ? rm_bits(a.z, 1) : rm_bits_unknown();
  }
  return rm_bits(known ? rm_max(a.z, rm_clz((uint64_t)c - 1)) : a.z, 1);
}

static RmBits rm_logic_bits(const RmExt *x, const RmInst *in) {
  RmBits a = rm_reg_bits(x, in->rs1);
  RmBits b;
  switch ((RiscvOp)in->op) {
  case RISCV_OP_AND:
    b = rm_reg_bits(x, in->rs2);
    return rm_bits(rm_max(a.z, b.z), rm_min(a.s, b.s));
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
    b = rm_reg_bits(x, in->rs2);
    return rm_bits(rm_min(a.z, b.z), rm_min(a.s, b.s));
  case RISCV_OP_ANDI:
    b = rm_const_bits(in->imm);
    return rm_bits(rm_max(a.z, b.z), rm_min(a.s, b.s));
  default:
    b = rm_const_bits(in->imm);
    return rm_bits(rm_min(a.z, b.z), rm_min(a.s, b.s));
  }
}

static RmBits rm_shift_bits(const RmExt *x, const RmInst *in) {
  RmBits a = rm_reg_bits(x, in->rs1);
  int k = (int)in->imm;
  switch ((RiscvOp)in->op) {
  case RISCV_OP_SLLI:
    return rm_bits(a.z - k, a.s - k);
  case RISCV_OP_SRLI:
    return rm_bits(a.z + k, 1);
  default:
    return rm_bits(a.z ? a.z + k : 0, a.s + k);
  }
}

static RmBits rm_sum_bits(RmBits a, RmBits b) {
  return rm_bits(a.z && b.z ? rm_min(a.z, b.z) - 1 : 0, rm_min(a.s, b.s) - 1);
}

static RmBits rm_arith_bits(const RmExt *x, const RmInst *in) {
  RmBits a = rm_reg_bits(x, in->rs1);
  RmBits b = rm_reg_bits(x, in->rs2);
  switch ((RiscvOp)in->op) {
  case RISCV_OP_ADD:
    return rm_sum_bits(a, b);
  case RISCV_OP_ADDI:
    return rm_sum_bits(a, rm_const_bits(in->imm));
  case RISCV_OP_SUB:
    return rm_bits(0, rm_min(a.s, b.s) - 1);
  case RISCV_OP_MUL:
    return rm_bits(a.z + b.z - 64, a.s + b.s - 65);
  case RISCV_OP_DIVU:
  case RISCV_OP_REMU:
    return rm_division_bits(x, in, a);
  default:
    return rm_bits(63, 1);
  }
}

static RiscvOp rm_plain_of_word(RiscvOp op) {
  switch (op) {
  case RISCV_OP_ADDW:
    return RISCV_OP_ADD;
  case RISCV_OP_SUBW:
    return RISCV_OP_SUB;
  case RISCV_OP_MULW:
    return RISCV_OP_MUL;
  case RISCV_OP_ADDIW:
    return RISCV_OP_ADDI;
  case RISCV_OP_SLLIW:
    return RISCV_OP_SLLI;
  default:
    return RISCV_OP_INVALID;
  }
}

static RmBits rm_word_image_bits(const RmExt *x, const RmInst *in) {
  RmInst plain = *in;
  RmBits b;
  plain.op = (unsigned char)rm_plain_of_word((RiscvOp)in->op);
  if (plain.op == RISCV_OP_INVALID) {
    return rm_word_bits(x, in);
  }
  b = plain.op == RISCV_OP_SLLI ? rm_shift_bits(x, &plain)
                                : rm_arith_bits(x, &plain);
  return b.s >= 33 ? b : rm_bits(0, 33);
}

static RmBits rm_op_bits(const RmExt *x, const RmInst *in) {
  RiscvOp op = (RiscvOp)in->op;
  if (rm_is_word_op(op)) {
    return x->precise ? rm_word_image_bits(x, in) : rm_word_bits(x, in);
  }
  switch (op) {
  case RISCV_OP_AND:
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
  case RISCV_OP_ANDI:
  case RISCV_OP_ORI:
  case RISCV_OP_XORI:
    return rm_logic_bits(x, in);
  case RISCV_OP_SLLI:
  case RISCV_OP_SRLI:
  case RISCV_OP_SRAI:
    return rm_shift_bits(x, in);
  case RISCV_OP_ADD:
  case RISCV_OP_ADDI:
  case RISCV_OP_SUB:
  case RISCV_OP_MUL:
  case RISCV_OP_DIVU:
  case RISCV_OP_REMU:
  case RISCV_OP_SLT:
  case RISCV_OP_SLTU:
  case RISCV_OP_SLTI:
  case RISCV_OP_SLTIU:
    return rm_arith_bits(x, in);
  default:
    return rm_load_bits(op);
  }
}

static RmBits rm_ext_bits(const RmExt *x, const RmInst *in) {
  RmBits a = rm_reg_bits(x, in->rs1);
  int high = 64 - 8 * in->width;
  if (in->flags & RM_F_UNSIGNED) {
    return rm_bits(rm_max(a.z, high), 1);
  }
  return rm_bits(a.z > high ? a.z : 0, rm_max(a.s, high + 1));
}

static RmBits rm_arrival_bits(const RmInst *in) {
  int high = 64 - 8 * in->width;
  return (in->flags & RM_F_UNSIGNED) ? rm_bits(high, 1) : rm_bits(0, high + 1);
}

static RiscvOp rm_image_op(RiscvOp op) {
  switch (op) {
  case RISCV_OP_ADD:
    return RISCV_OP_ADDW;
  case RISCV_OP_SUB:
    return RISCV_OP_SUBW;
  case RISCV_OP_MUL:
    return RISCV_OP_MULW;
  case RISCV_OP_ADDI:
    return RISCV_OP_ADDIW;
  case RISCV_OP_SLLI:
    return RISCV_OP_SLLIW;
  case RISCV_OP_SRLI:
    return RISCV_OP_SRLIW;
  case RISCV_OP_SRAI:
    return RISCV_OP_SRAIW;
  case RISCV_OP_SLL:
    return RISCV_OP_SLLW;
  case RISCV_OP_SRL:
    return RISCV_OP_SRLW;
  case RISCV_OP_SRA:
    return RISCV_OP_SRAW;
  case RISCV_OP_DIV:
    return RISCV_OP_DIVW;
  case RISCV_OP_DIVU:
    return RISCV_OP_DIVUW;
  case RISCV_OP_REM:
    return RISCV_OP_REMW;
  case RISCV_OP_REMU:
    return RISCV_OP_REMUW;
  default:
    return op;
  }
}

static int rm_image(const RmExt *x, const RmInst *in, RmInst *image) {
  if (x->m->xlen != 32) {
    return 0;
  }
  *image = *in;
  if (in->kind == RM_LI) {
    image->imm = (int64_t)(int32_t)(uint32_t)in->imm;
  } else if (in->kind == RM_EXT && in->width >= 4) {
    image->kind = RM_MV;
  } else if (in->kind == RM_OP) {
    image->op = (unsigned char)rm_image_op((RiscvOp)in->op);
  }
  return 1;
}

static RmBits rm_inst_bits(const RmExt *x, const RmInst *given) {
  RmInst image;
  const RmInst *in = rm_image(x, given, &image) ? &image : given;
  switch (in->kind) {
  case RM_LI:
    return rm_const_bits(in->imm);
  case RM_MV:
    return (in->flags & RM_F_ARRIVES) ? rm_arrival_bits(in)
                                      : rm_reg_bits(x, in->rs1);
  case RM_EXT:
    return rm_ext_bits(x, in);
  case RM_OP:
    return rm_op_bits(x, in);
  case RM_LOAD_SYM:
    return rm_load_bits((RiscvOp)in->op);
  default:
    return rm_bits_unknown();
  }
}

static int rm_live_inst(const RmInst *in) { return !(in->flags & RM_F_DEAD); }

static int rm_value_def(const RmInst *in) {
  if (!rm_live_inst(in) || !rm_is_vreg(in->rd)) {
    return 0;
  }
  switch (in->kind) {
  case RM_OP: {
    RiscvFormat f = riscv_op_info((RiscvOp)in->op)->format;
    return f != RISCV_FMT_S && f != RISCV_FMT_FIXED && f != RISCV_FMT_B;
  }
  case RM_CALL:
  case RM_ENTRY:
  case RM_RET:
  case RM_LABEL:
  case RM_JUMP:
  case RM_BRANCH:
    return 0;
  default:
    return 1;
  }
}

typedef struct {
  int *def_start;
  int *defs;
  int *read_start;
  int *readers;
  int *queue;
  int nqueue;
  int *cur;
  int ncur;
  unsigned char *queued;
} RmExtDeps;

static void rm_deps_free(RmExtDeps *g) {
  free(g->def_start);
  free(g->defs);
  free(g->read_start);
  free(g->readers);
  free(g->queue);
  free(g->cur);
  free(g->queued);
}

static int rm_dep_source(const RmExt *x, int reg) {
  return rm_is_vreg(reg) && reg - RM_VREG0 < x->n ? reg - RM_VREG0 : -1;
}

static void rm_deps_count(const RmExt *x, RmExtDeps *g) {
  int i;
  for (i = 0; i < x->m->count; i++) {
    const RmInst *in = &x->m->code[i];
    int a;
    int b;
    if (!rm_value_def(in)) {
      continue;
    }
    a = rm_dep_source(x, in->rs1);
    b = rm_dep_source(x, in->rs2);
    g->def_start[in->rd - RM_VREG0 + 1]++;
    if (a >= 0) {
      g->read_start[a + 1]++;
    }
    if (b >= 0 && b != a) {
      g->read_start[b + 1]++;
    }
  }
  for (i = 0; i < x->n; i++) {
    g->def_start[i + 1] += g->def_start[i];
    g->read_start[i + 1] += g->read_start[i];
  }
}

static void rm_deps_fill(const RmExt *x, RmExtDeps *g, int *dfill,
                         int *rfill) {
  int i;
  for (i = 0; i < x->m->count; i++) {
    const RmInst *in = &x->m->code[i];
    int r;
    int a;
    int b;
    if (!rm_value_def(in)) {
      continue;
    }
    r = in->rd - RM_VREG0;
    a = rm_dep_source(x, in->rs1);
    b = rm_dep_source(x, in->rs2);
    g->defs[g->def_start[r] + dfill[r]++] = i;
    if (a >= 0) {
      g->readers[g->read_start[a] + rfill[a]++] = r;
    }
    if (b >= 0 && b != a) {
      g->readers[g->read_start[b] + rfill[b]++] = r;
    }
  }
}

static int rm_deps_build(const RmExt *x, RmExtDeps *g) {
  size_t n = (size_t)x->n + 1;
  int *dfill = calloc(n, sizeof(int));
  int *rfill = calloc(n, sizeof(int));
  memset(g, 0, sizeof(*g));
  g->def_start = calloc(n, sizeof(int));
  g->read_start = calloc(n, sizeof(int));
  g->queue = malloc(n * sizeof(int));
  g->cur = malloc(n * sizeof(int));
  g->queued = calloc(n, 1);
  if (dfill && rfill && g->def_start && g->read_start && g->queue &&
      g->cur && g->queued) {
    rm_deps_count(x, g);
    g->defs = malloc(((size_t)g->def_start[x->n] + 1) * sizeof(int));
    g->readers = malloc(((size_t)g->read_start[x->n] + 1) * sizeof(int));
  }
  if (g->defs && g->readers) {
    rm_deps_fill(x, g, dfill, rfill);
  }
  free(dfill);
  free(rfill);
  if (!g->defs || !g->readers) {
    rm_deps_free(g);
    return 0;
  }
  return 1;
}

static void rm_deps_touch(RmExtDeps *g, int reg) {
  int k;
  for (k = g->read_start[reg]; k < g->read_start[reg + 1]; k++) {
    int r = g->readers[k];
    if (!g->queued[r]) {
      g->queued[r] = 1;
      g->queue[g->nqueue++] = r;
    }
  }
}

static void rm_fact_reg(RmExt *x, const RmExtDeps *g, int r) {
  RmBits b = x->defined[r] ? rm_bits(64, 64) : rm_bits_unknown();
  int k;
  for (k = g->def_start[r]; k < g->def_start[r + 1]; k++) {
    b = rm_bits_meet(b, rm_inst_bits(x, &x->m->code[g->defs[k]]));
  }
  x->next[r] = b;
}

static void rm_fact_round(RmExt *x, RmExtDeps *g, int first) {
  int *swap = g->cur;
  int i;
  if (first) {
    for (i = 0; i < x->n; i++) {
      g->cur[i] = i;
    }
    g->ncur = x->n;
  } else {
    g->cur = g->queue;
    g->ncur = g->nqueue;
    g->queue = swap;
    g->nqueue = 0;
  }
  for (i = 0; i < g->ncur; i++) {
    g->queued[g->cur[i]] = 0;
    rm_fact_reg(x, g, g->cur[i]);
  }
}

static int rm_creeps(RmBits from, RmBits to) {
  int z = from.z - to.z;
  int s = from.s - to.s;
  return z >= 0 && z <= 1 && s >= 0 && s <= 1;
}

static void rm_ext_solve(RmExt *x, const RmBits *floor) {
  RmExtDeps g;
  int round;
  int k;
  int changed = 1;
  int i;
  for (i = 0; i < x->n; i++) {
    x->bits[i] = x->defined[i] ? rm_bits(64, 64) : rm_bits_unknown();
  }
  memset(x->mark, 0, (size_t)x->n + 1);
  if (!rm_deps_build(x, &g)) {
    for (i = 0; i < x->n; i++) {
      x->bits[i] = floor ? floor[i] : rm_bits_unknown();
    }
    return;
  }
  for (round = 0; round < RM_FACT_ROUNDS && changed; round++) {
    rm_work(x->m, x->m->count);
    rm_fact_round(x, &g, round == 0);
    changed = 0;
    for (k = 0; k < g.ncur; k++) {
      i = g.cur[k];
      if (x->mark[i] > RM_FACT_PATIENCE ||
          (x->bits[i].z == x->next[i].z && x->bits[i].s == x->next[i].s)) {
        continue;
      }
      changed = 1;
      if (!rm_creeps(x->bits[i], x->next[i])) {
        x->mark[i] = 0;
      }
      x->bits[i] = x->mark[i]++ < RM_FACT_PATIENCE
                       ? x->next[i]
                       : (floor ? floor[i] : rm_bits_unknown());
      rm_deps_touch(&g, i);
    }
  }
  rm_deps_free(&g);
  memset(x->mark, 0, (size_t)x->n + 1);
  for (i = 0; changed && i < x->n; i++) {
    x->bits[i] = floor ? floor[i] : rm_bits_unknown();
  }
}

static void rm_ext_facts(RmExt *x) {
  x->precise = 0;
  rm_ext_solve(x, NULL);
  memcpy(x->floor, x->bits, (size_t)x->n * sizeof(RmBits));
  x->precise = 1;
  rm_ext_solve(x, x->floor);
}

static uint64_t rm_low(int bits) {
  return bits >= 64 ? RM_ALL_BITS : (((uint64_t)1 << bits) - 1);
}

static uint64_t rm_spread(uint64_t d) {
  return d ? RM_ALL_BITS >> rm_clz(d) : 0;
}

static uint64_t rm_word_spread(uint64_t d) {
  return (d >> 31) ? RM_LOW32 : rm_spread(d);
}

static uint64_t rm_all_if(uint64_t out) { return out ? RM_ALL_BITS : 0; }

static int rm_store_bits(RiscvOp op) {
  switch (op) {
  case RISCV_OP_SB:
    return 8;
  case RISCV_OP_SH:
    return 16;
  case RISCV_OP_SW:
    return 32;
  default:
    return 64;
  }
}

static uint64_t rm_word_demand(const RmInst *in, int second, uint64_t out) {
  int k = (int)in->imm;
  switch ((RiscvOp)in->op) {
  case RISCV_OP_ADDW:
  case RISCV_OP_SUBW:
  case RISCV_OP_MULW:
  case RISCV_OP_ADDIW:
    return rm_word_spread(out);
  case RISCV_OP_SLLIW:
    return rm_word_spread(out) >> k;
  case RISCV_OP_SRLIW:
    return (rm_word_spread(out) << k) & RM_LOW32;
  case RISCV_OP_SLLW:
  case RISCV_OP_SRLW:
  case RISCV_OP_SRAW:
    return out ? (second ? 31 : RM_LOW32) : 0;
  default:
    return out ? RM_LOW32 : 0;
  }
}

static uint64_t rm_shift_demand(const RmInst *in, int second, uint64_t out) {
  int k = (int)in->imm;
  switch ((RiscvOp)in->op) {
  case RISCV_OP_SLLI:
    return out >> k;
  case RISCV_OP_SRLI:
    return out << k;
  case RISCV_OP_SRAI:
    return (out << k) |
           (k && (out >> (63 - k)) ? (uint64_t)1 << 63 : (uint64_t)0);
  case RISCV_OP_SLL:
    return second ? (out ? 63 : 0) : rm_spread(out);
  default:
    return second ? (out ? 63 : 0) : rm_all_if(out);
  }
}

static uint64_t rm_value_demand(const RmInst *in, int second, uint64_t out) {
  RiscvOp op = (RiscvOp)in->op;
  if (rm_is_word_op(op)) {
    return rm_word_demand(in, second, out);
  }
  switch (op) {
  case RISCV_OP_ADD:
  case RISCV_OP_SUB:
  case RISCV_OP_MUL:
  case RISCV_OP_ADDI:
    return rm_spread(out);
  case RISCV_OP_AND:
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
  case RISCV_OP_XORI:
    return out;
  case RISCV_OP_ANDI:
    return out & (uint64_t)in->imm;
  case RISCV_OP_ORI:
    return out & ~(uint64_t)in->imm;
  case RISCV_OP_SLLI:
  case RISCV_OP_SRLI:
  case RISCV_OP_SRAI:
  case RISCV_OP_SLL:
  case RISCV_OP_SRL:
  case RISCV_OP_SRA:
    return rm_shift_demand(in, second, out);
  case RISCV_OP_SLT:
  case RISCV_OP_SLTU:
  case RISCV_OP_SLTI:
  case RISCV_OP_SLTIU:
  case RISCV_OP_DIV:
  case RISCV_OP_DIVU:
  case RISCV_OP_REM:
  case RISCV_OP_REMU:
  case RISCV_OP_MULH:
  case RISCV_OP_MULHU:
  case RISCV_OP_MULHSU:
    return rm_all_if(out);
  default:
    return RM_ALL_BITS;
  }
}

static uint64_t rm_ext_demand(const RmInst *in, uint64_t out) {
  int n = 8 * in->width;
  uint64_t low = out & rm_low(n);
  if (n >= 64 || (in->flags & RM_F_UNSIGNED)) {
    return low;
  }
  return (out >> n) ? low | ((uint64_t)1 << (n - 1)) : low;
}

static uint64_t rm_result_demand(const RmExt *x, const RmInst *in) {
  if (rm_is_vreg(in->rd)) {
    return x->demand[in->rd - RM_VREG0];
  }
  return RM_ALL_BITS;
}

static uint64_t rm_source_demand(const RmExt *x, const RmInst *given,
                                 int second) {
  RmInst image;
  const RmInst *in = rm_image(x, given, &image) ? &image : given;
  uint64_t out = rm_result_demand(x, in);
  RiscvFormat f;
  switch (in->kind) {
  case RM_MV:
    return out;
  case RM_EXT:
    return rm_ext_demand(in, out);
  case RM_STORE_SYM:
    return rm_low(rm_store_bits((RiscvOp)in->op));
  case RM_OP:
    f = riscv_op_info((RiscvOp)in->op)->format;
    if (f == RISCV_FMT_S) {
      return second ? rm_low(rm_store_bits((RiscvOp)in->op)) : RM_ALL_BITS;
    }
    if (f == RISCV_FMT_R || f == RISCV_FMT_I || f == RISCV_FMT_SHIFT) {
      return rm_value_demand(in, second, out);
    }
    return RM_ALL_BITS;
  default:
    return RM_ALL_BITS;
  }
}

static int rm_reads_first(const RmInst *in) {
  switch (in->kind) {
  case RM_MV:
  case RM_EXT:
  case RM_BRANCH:
  case RM_CALL:
    return 1;
  case RM_OP:
    return in->obj < 0;
  default:
    return 0;
  }
}

static int rm_reads_second(const RmInst *in) {
  RiscvFormat f;
  switch (in->kind) {
  case RM_STORE_SYM:
  case RM_BRANCH:
    return 1;
  case RM_OP:
    f = riscv_op_info((RiscvOp)in->op)->format;
    return f == RISCV_FMT_R || f == RISCV_FMT_S;
  default:
    return 0;
  }
}

static int rm_demand_add(RmExt *x, int reg, uint64_t d) {
  uint64_t *slot;
  if (!rm_is_vreg(reg)) {
    return 0;
  }
  slot = &x->demand[reg - RM_VREG0];
  if ((*slot | d) == *slot) {
    return 0;
  }
  *slot |= d;
  return 1;
}

static int rm_demand_inst(RmExt *x, const RmInst *in) {
  int changed = 0;
  if (!rm_live_inst(in)) {
    return 0;
  }
  if (rm_reads_first(in)) {
    changed |= rm_demand_add(x, in->rs1, rm_source_demand(x, in, 0));
  }
  if (rm_reads_second(in)) {
    changed |= rm_demand_add(x, in->rs2, rm_source_demand(x, in, 1));
  }
  return changed;
}

static void rm_ext_demands(RmExt *x) {
  int changed = 1;
  memset(x->demand, 0, (size_t)x->n * sizeof(uint64_t));
  while (changed) {
    int i;
    changed = 0;
    for (i = x->m->count - 1; i >= 0; i--) {
      changed |= rm_demand_inst(x, &x->m->code[i]);
    }
  }
}

static void rm_ext_free(RmExt *x) {
  free(x->bits);
  free(x->next);
  free(x->demand);
  free(x->floor);
  free(x->defined);
  free(x->mark);
}

static int rm_ext_analyze(RmExt *x) {
  int i;
  memset(x->defined, 0, (size_t)x->n + 1);
  for (i = 0; i < x->m->count; i++) {
    if (rm_value_def(&x->m->code[i])) {
      x->defined[x->m->code[i].rd - RM_VREG0] = 1;
    }
  }
  rm_ext_facts(x);
  rm_ext_demands(x);
  return 1;
}

static int rm_ext_init(RmExt *x, RmFunc *m, const RmDefs *d) {
  size_t n = (size_t)(m->nvreg - RM_VREG0) + 1;
  memset(x, 0, sizeof(*x));
  x->m = m;
  x->d = d;
  x->n = m->nvreg - RM_VREG0;
  x->bits = malloc(n * sizeof(RmBits));
  x->next = malloc(n * sizeof(RmBits));
  x->floor = malloc(n * sizeof(RmBits));
  x->demand = malloc(n * sizeof(uint64_t));
  x->defined = malloc(n);
  x->mark = calloc(n, 1);
  if (!x->bits || !x->next || !x->floor || !x->demand || !x->defined ||
      !x->mark) {
    rm_ext_free(x);
    return 0;
  }
  return rm_ext_analyze(x);
}

static void rm_make_move(RmInst *in, int from) {
  in->kind = RM_MV;
  in->op = RISCV_OP_INVALID;
  in->rs1 = from;
  in->rs2 = RM_NONE;
  in->imm = 0;
  in->flags = 0;
  in->width = 0;
}

static int rm_ext_known(const RmExt *x, const RmInst *in) {
  RmBits a = rm_reg_bits(x, in->rs1);
  int high = 64 - 8 * in->width;
  return (in->flags & RM_F_UNSIGNED) ? a.z >= high : a.s > high;
}

static int rm_ext_unread(const RmExt *x, const RmInst *in) {
  return (rm_result_demand(x, in) & ~rm_low(8 * in->width)) == 0;
}

static int rm_mask_width(int64_t v) {
  if (v == 0xFFFF) {
    return 2;
  }
  return v == (int64_t)0xFFFFFFFFu ? 4 : 0;
}

static int rm_and_mask(const RmExt *x, RmInst *in) {
  int64_t c = 0;
  int width = rm_constant(x, in->rs2, &c) ? rm_mask_width(c) : 0;
  int value = in->rs1;
  if (!width && rm_constant(x, in->rs1, &c)) {
    width = rm_mask_width(c);
    value = in->rs2;
  }
  if (!width) {
    return 0;
  }
  rm_make_move(in, value);
  in->kind = RM_EXT;
  in->width = (unsigned char)width;
  in->flags = RM_F_UNSIGNED;
  return 1;
}

static int rm_andi_known(const RmExt *x, const RmInst *in) {
  uint64_t possible = rm_low(64 - rm_reg_bits(x, in->rs1).z);
  return (possible & ~(uint64_t)in->imm) == 0;
}

static int rm_andi_unread(const RmExt *x, const RmInst *in) {
  return (rm_result_demand(x, in) & ~(uint64_t)in->imm) == 0;
}

static int rm_fold_known(const RmExt *x, RmInst *in) {
  if (!rm_live_inst(in)) {
    return 0;
  }
  if (in->kind == RM_EXT && rm_ext_known(x, in)) {
    rm_make_move(in, in->rs1);
    return 1;
  }
  if (in->kind != RM_OP || !rm_is_vreg(in->rd)) {
    return 0;
  }
  if (in->op == RISCV_OP_AND) {
    return rm_and_mask(x, in);
  }
  if (in->op == RISCV_OP_ANDI && rm_andi_known(x, in)) {
    rm_make_move(in, in->rs1);
    return 1;
  }
  return 0;
}

static int rm_fold_unread(const RmExt *x, RmInst *in) {
  if (!rm_live_inst(in)) {
    return 0;
  }
  if ((in->kind == RM_EXT && rm_ext_unread(x, in)) ||
      (in->kind == RM_OP && in->op == RISCV_OP_ANDI && rm_is_vreg(in->rd) &&
       rm_andi_unread(x, in))) {
    rm_make_move(in, in->rs1);
    return 1;
  }
  return 0;
}

static int rm_ext_applies(const RmFunc *m) {
  return m->xlen == 64 || (m->xlen == 32 && !rm_pass_skipped("narrow"));
}

#define RM_NARROW_BLOCKED 0x80u
#define RM_NARROW_KEEP                                                         \
  (RM_F_VOLATILE | RM_F_ASM | RM_F_ASM_BLOCK | RM_F_TABLE | RM_F_SPILL |      \
   RM_F_RELOAD | RM_F_ARRIVES | RM_F_DEAD)

static int rm_load_bytes(RiscvOp op) {
  switch (op) {
  case RISCV_OP_LB:
  case RISCV_OP_LBU:
    return 1;
  case RISCV_OP_LH:
  case RISCV_OP_LHU:
    return 2;
  case RISCV_OP_LW:
  case RISCV_OP_LWU:
    return 4;
  case RISCV_OP_LD:
    return 8;
  default:
    return 0;
  }
}

static RiscvOp rm_narrow_op(int bytes, int sign) {
  if (bytes == 1) {
    return sign ? RISCV_OP_LB : RISCV_OP_LBU;
  }
  if (bytes == 2) {
    return sign ? RISCV_OP_LH : RISCV_OP_LHU;
  }
  return sign ? RISCV_OP_LW : RISCV_OP_LWU;
}

static unsigned rm_width_bit(int bytes, int sign) {
  int lg = bytes == 1 ? 0 : bytes == 2 ? 1 : 2;
  return 1u << (2 * lg + (sign ? 1 : 0));
}

static unsigned rm_fold_bit(const RmInst *in) {
  if (in->kind == RM_EXT &&
      (in->width == 1 || in->width == 2 || in->width == 4)) {
    return rm_width_bit(in->width, !(in->flags & RM_F_UNSIGNED));
  }
  if (in->kind == RM_OP && in->op == RISCV_OP_ANDI && in->imm == 0xFF) {
    return rm_width_bit(1, 0);
  }
  return 0;
}

static void rm_note_reads(const RmInst *in, unsigned char *folds) {
  int regs[40];
  int k;
  int j;
  if (!rm_live_inst(in)) {
    return;
  }
  k = rm_uses(in, regs);
  for (j = 0; j < k; j++) {
    int r = regs[j];
    int first = rm_reads_first(in) && in->rs1 == r;
    if (!rm_is_vreg(r)) {
      continue;
    }
    if (!first && !(rm_reads_second(in) && in->rs2 == r)) {
      folds[r - RM_VREG0] |= RM_NARROW_BLOCKED;
    } else if (first) {
      folds[r - RM_VREG0] |= (unsigned char)rm_fold_bit(in);
    }
  }
}

static int rm_narrow_load(const RmExt *x, RmInst *in,
                          const unsigned char *folds) {
  int bytes = rm_load_bytes((RiscvOp)in->op);
  int k;
  unsigned f;
  uint64_t want;
  if ((in->kind != RM_OP && in->kind != RM_LOAD_SYM) || !bytes ||
      (in->flags & RM_NARROW_KEEP) || !rm_is_vreg(in->rd) ||
      rm_single_def(x->d, in->rd) != in) {
    return 0;
  }
  f = folds[in->rd - RM_VREG0];
  want = x->demand[in->rd - RM_VREG0];
  for (k = 1; k < bytes && !(f & RM_NARROW_BLOCKED); k *= 2) {
    unsigned plain = rm_width_bit(k, 0);
    if ((want & ~rm_low(8 * k)) == 0 && (f & (plain | (plain << 1)))) {
      in->op = (unsigned char)rm_narrow_op(k, !(f & plain));
      return 1;
    }
  }
  return 0;
}

static int rm_narrow_loads(RmExt *x) {
  RmFunc *m = x->m;
  unsigned char *folds;
  int i;
  int changed = 0;
  if (rm_pass_skipped("narrow-loads")) {
    return 0;
  }
  folds = calloc((size_t)x->n + 1, 1);
  if (!folds) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    rm_note_reads(&m->code[i], folds);
  }
  for (i = 0; i < m->count; i++) {
    changed |= rm_narrow_load(x, &m->code[i], folds);
  }
  free(folds);
  if (changed) {
    rm_ext_analyze(x);
  }
  return changed;
}

int rm_fold_extensions(RmFunc *m, RmDefs *d) {
  RmExt x;
  int i;
  int changed = 0;
  if (!rm_ext_applies(m) || !rm_ext_init(&x, m, d)) {
    return 0;
  }
  changed = rm_narrow_loads(&x);
  for (i = 0; i < m->count; i++) {
    changed |= rm_fold_known(&x, &m->code[i]);
  }
  rm_ext_free(&x);
  return changed;
}

static int rm_zero_form(const RmExt *x, int reg) {
  return rm_reg_bits(x, reg).z >= 32;
}

static int rm_either_form(const RmExt *x, int reg) {
  return rm_reg_bits(x, reg).z >= 33;
}

static int rm_marked(const RmExt *x, int reg) {
  return rm_is_vreg(reg) && x->mark[reg - RM_VREG0];
}

static int rm_sign_ok(const RmExt *x, int reg) {
  return rm_marked(x, reg) || rm_either_form(x, reg);
}

static int rm_low_word_only(const RmExt *x, int reg) {
  return rm_is_vreg(reg) && (x->demand[reg - RM_VREG0] & ~RM_LOW32) == 0;
}

static int rm_divides_words(const RmExt *x, const RmInst *in) {
  return (in->op == RISCV_OP_DIVU || in->op == RISCV_OP_REMU) &&
         rm_zero_form(x, in->rs1) && rm_zero_form(x, in->rs2) &&
         (rm_sign_ok(x, in->rd) || rm_low_word_only(x, in->rd));
}

static int rm_op_def_switches(const RmExt *x, const RmInst *in) {
  switch ((RiscvOp)in->op) {
  case RISCV_OP_LWU:
    return 1;
  case RISCV_OP_AND:
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
    return rm_sign_ok(x, in->rs1) && rm_sign_ok(x, in->rs2);
  case RISCV_OP_ANDI:
  case RISCV_OP_ORI:
  case RISCV_OP_XORI:
    return rm_sign_ok(x, in->rs1);
  case RISCV_OP_SRLI:
    return in->imm == 32;
  case RISCV_OP_DIVU:
  case RISCV_OP_REMU:
    return rm_zero_form(x, in->rs1) && rm_zero_form(x, in->rs2);
  default:
    return 0;
  }
}

static int rm_def_switches(const RmExt *x, const RmInst *in) {
  switch (in->kind) {
  case RM_EXT:
    return in->width == 4 && (in->flags & RM_F_UNSIGNED);
  case RM_LI:
    return 1;
  case RM_MV:
    return rm_sign_ok(x, in->rs1);
  case RM_LOAD_SYM:
    return in->op == RISCV_OP_LWU;
  case RM_OP:
    return rm_op_def_switches(x, in);
  default:
    return 0;
  }
}

static int rm_op_use_tolerates(const RmExt *x, const RmInst *in, int other) {
  switch ((RiscvOp)in->op) {
  case RISCV_OP_SLTU:
    return rm_sign_ok(x, other);
  case RISCV_OP_SLTIU:
    return in->imm >= 0;
  case RISCV_OP_AND:
    return rm_marked(x, in->rd) ||
           (rm_zero_form(x, other) && !rm_marked(x, other));
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
  case RISCV_OP_ANDI:
    return rm_marked(x, in->rd);
  case RISCV_OP_ORI:
  case RISCV_OP_XORI:
    return in->imm >= 0 && rm_marked(x, in->rd);
  case RISCV_OP_SRLI:
    return in->imm >= 1 && in->imm < 32;
  case RISCV_OP_DIVU:
  case RISCV_OP_REMU:
    return rm_divides_words(x, in);
  default:
    return 0;
  }
}

static int rm_use_tolerates(const RmExt *x, const RmInst *in, int second) {
  int other = second ? in->rs1 : in->rs2;
  if ((rm_source_demand(x, in, second) & ~RM_LOW32) == 0) {
    return 1;
  }
  switch (in->kind) {
  case RM_MV:
    return rm_marked(x, in->rd);
  case RM_BRANCH:
    return (in->op == RISCV_OP_BEQ || in->op == RISCV_OP_BNE ||
            in->op == RISCV_OP_BLTU || in->op == RISCV_OP_BGEU) &&
           rm_sign_ok(x, other);
  case RM_OP:
    return riscv_op_info((RiscvOp)in->op)->format != RISCV_FMT_S &&
           rm_op_use_tolerates(x, in, other);
  default:
    return 0;
  }
}

static int rm_unmark(RmExt *x, int reg) {
  x->mark[reg - RM_VREG0] = 0;
  return 1;
}

static int rm_switch_check(RmExt *x, const RmInst *in) {
  int changed = 0;
  if (!rm_live_inst(in)) {
    return 0;
  }
  if (rm_value_def(in) && rm_marked(x, in->rd) && !rm_def_switches(x, in)) {
    changed = rm_unmark(x, in->rd);
  }
  if (rm_reads_first(in) && rm_marked(x, in->rs1) &&
      !rm_use_tolerates(x, in, 0)) {
    changed = rm_unmark(x, in->rs1);
  }
  if (rm_reads_second(in) && rm_marked(x, in->rs2) &&
      !rm_use_tolerates(x, in, 1)) {
    changed = rm_unmark(x, in->rs2);
  }
  return changed;
}

static RiscvOp rm_word_division(RiscvOp op) {
  return op == RISCV_OP_DIVU ? RISCV_OP_DIVUW : RISCV_OP_REMUW;
}

static int rm_switch_op(const RmExt *x, RmInst *in) {
  int from_marked = rm_marked(x, in->rs1) || rm_marked(x, in->rs2);
  int to_marked = rm_marked(x, in->rd);
  switch ((RiscvOp)in->op) {
  case RISCV_OP_LWU:
    if (to_marked) {
      in->op = RISCV_OP_LW;
    }
    return to_marked;
  case RISCV_OP_SRLI:
    if (to_marked && in->imm == 32) {
      in->op = RISCV_OP_SRAI;
      return 1;
    }
    if (rm_marked(x, in->rs1) && in->imm >= 1 && in->imm < 32) {
      in->op = RISCV_OP_SRLIW;
      return 1;
    }
    return 0;
  case RISCV_OP_DIVU:
  case RISCV_OP_REMU:
    if ((to_marked || from_marked) && rm_zero_form(x, in->rs1) &&
        rm_zero_form(x, in->rs2)) {
      in->op = (unsigned char)rm_word_division((RiscvOp)in->op);
      return 1;
    }
    return 0;
  default:
    return 0;
  }
}

static int rm_switch_inst(const RmExt *x, RmInst *in) {
  int to_marked = rm_value_def(in) && rm_marked(x, in->rd);
  if (!rm_live_inst(in)) {
    return 0;
  }
  switch (in->kind) {
  case RM_EXT:
    if (to_marked) {
      in->flags &= (unsigned char)~RM_F_UNSIGNED;
    }
    return to_marked;
  case RM_LI:
    if (to_marked) {
      in->imm = (int64_t)(int32_t)(uint32_t)in->imm;
    }
    return to_marked;
  case RM_LOAD_SYM:
    if (to_marked) {
      in->op = RISCV_OP_LW;
    }
    return to_marked;
  case RM_OP:
    if (riscv_op_info((RiscvOp)in->op)->format == RISCV_FMT_S) {
      return 0;
    }
    return rm_switch_op(x, in);
  default:
    return 0;
  }
}

static int rm_sign_forms(RmExt *x) {
  RmFunc *m = x->m;
  int i;
  int changed = 1;
  int any = 0;
  for (i = 0; i < x->n; i++) {
    x->mark[i] = x->defined[i] && x->bits[i].z == 32;
    any |= x->mark[i];
  }
  if (!any) {
    return 0;
  }
  while (changed) {
    changed = 0;
    for (i = 0; i < m->count; i++) {
      changed |= rm_switch_check(x, &m->code[i]);
    }
  }
  for (i = 0; i < m->count; i++) {
    changed |= rm_switch_inst(x, &m->code[i]);
  }
  return changed;
}

static RiscvOp rm_word_form(const RmInst *in) {
  switch ((RiscvOp)in->op) {
  case RISCV_OP_ADD:
    return RISCV_OP_ADDW;
  case RISCV_OP_SUB:
    return RISCV_OP_SUBW;
  case RISCV_OP_MUL:
    return RISCV_OP_MULW;
  case RISCV_OP_ADDI:
    return RISCV_OP_ADDIW;
  case RISCV_OP_SLLI:
    return in->imm < 32 ? RISCV_OP_SLLIW : RISCV_OP_INVALID;
  default:
    return RISCV_OP_INVALID;
  }
}

static int rm_mark_sign_wanted(RmExt *x) {
  const RmFunc *m = x->m;
  int i;
  int changed = 1;
  int any = 0;
  memset(x->mark, 0, (size_t)x->n + 1);
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (rm_live_inst(in) && in->kind == RM_EXT && in->width == 4 &&
        !(in->flags & RM_F_UNSIGNED) && rm_is_vreg(in->rs1)) {
      x->mark[in->rs1 - RM_VREG0] = 1;
      any = 1;
    }
  }
  while (any && changed) {
    changed = 0;
    for (i = 0; i < m->count; i++) {
      const RmInst *in = &m->code[i];
      if (rm_live_inst(in) && in->kind == RM_MV && rm_marked(x, in->rd) &&
          rm_is_vreg(in->rs1) && !x->mark[in->rs1 - RM_VREG0]) {
        x->mark[in->rs1 - RM_VREG0] = 1;
        changed = 1;
      }
    }
  }
  return any;
}

static int rm_word_forms(RmExt *x) {
  RmFunc *m = x->m;
  int i;
  int changed = 0;
  if (!rm_mark_sign_wanted(x)) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    RiscvOp word;
    if (!rm_value_def(in) || in->kind != RM_OP || !rm_marked(x, in->rd) ||
        !rm_low_word_only(x, in->rd)) {
      continue;
    }
    word = rm_word_form(in);
    if (word != RISCV_OP_INVALID) {
      in->op = (unsigned char)word;
      changed = 1;
    }
  }
  return changed;
}

static RiscvOp rm_word_signed_division(const RmExt *x, const RmInst *in) {
  int64_t divisor;
  if (!rm_value_def(in) || in->kind != RM_OP ||
      rm_constant(x, in->rs2, &divisor) ||
      rm_reg_bits(x, in->rs1).s < 33 || rm_reg_bits(x, in->rs2).s < 33) {
    return RISCV_OP_INVALID;
  }
  if (in->op == RISCV_OP_REM) {
    return RISCV_OP_REMW;
  }
  return in->op == RISCV_OP_DIV && rm_low_word_only(x, in->rd)
             ? RISCV_OP_DIVW
             : RISCV_OP_INVALID;
}

static int rm_word_divisions(RmExt *x) {
  int i;
  int changed = 0;
  for (i = 0; i < x->m->count; i++) {
    RmInst *in = &x->m->code[i];
    RiscvOp word = rm_word_signed_division(x, in);
    if (word != RISCV_OP_INVALID) {
      in->op = (unsigned char)word;
      changed = 1;
    }
  }
  return changed;
}

static int rm_drop_unread(RmExt *x) {
  int i;
  int changed = 0;
  for (i = 0; i < x->m->count; i++) {
    changed |= rm_fold_unread(x, &x->m->code[i]);
  }
  return changed;
}

int rm_trim_extensions(RmFunc *m, RmDefs *d) {
  RmExt x;
  int changed;
  int step;
  if (!rm_ext_applies(m) || !rm_ext_init(&x, m, d)) {
    return 0;
  }
  changed = rm_drop_unread(&x);
  if (changed) {
    rm_ext_analyze(&x);
  }
  if (m->xlen != 64 || rm_pass_skipped("words")) {
    rm_ext_free(&x);
    return changed;
  }
  step = rm_sign_forms(&x);
  if (step) {
    rm_ext_analyze(&x);
  }
  if (rm_word_divisions(&x)) {
    step = 1;
    rm_ext_analyze(&x);
  }
  step |= rm_word_forms(&x);
  if (step) {
    rm_pass_changed("words");
  }
  rm_ext_free(&x);
  return changed | step;
}

int rm_known_bits(RmFunc *m, const RmDefs *d, unsigned char *zeros,
                  unsigned char *signs) {
  RmExt x;
  int i;
  if (!rm_ext_applies(m) || !rm_ext_init(&x, m, d)) {
    return 0;
  }
  for (i = 0; i < x.n; i++) {
    zeros[i] = x.bits[i].z;
    signs[i] = x.bits[i].s;
  }
  rm_ext_free(&x);
  return 1;
}
