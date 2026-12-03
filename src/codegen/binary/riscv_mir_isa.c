#include "codegen/binary/riscv_mir_prog.h"

#include <stdlib.h>
#include <string.h>

#define RM_ISA_ROUNDS 4

typedef struct {
  RmFunc *m;
  RiscvExtSet ext;
  int *defs;
  int *uses;
  int *def_at;
  int changed;
  int pc_word;
} RmIsa;

static int rm_isa_has(const RmIsa *x, RiscvExtSet bit) {
  return (x->ext & bit) != 0;
}

static void rm_isa_count(RmIsa *x) {
  int n = x->m->nvreg - RM_VREG0;
  int i;
  memset(x->defs, 0, (size_t)n * sizeof(int));
  memset(x->uses, 0, (size_t)n * sizeof(int));
  for (i = 0; i < x->m->count; i++) {
    const RmInst *in = &x->m->code[i];
    int regs[40];
    int k;
    int c;
    if (in->flags & RM_F_DEAD) {
      continue;
    }
    c = rm_defs(in, regs);
    for (k = 0; k < c; k++) {
      if (rm_is_vreg(regs[k])) {
        x->defs[regs[k] - RM_VREG0]++;
        x->def_at[regs[k] - RM_VREG0] = i;
      }
    }
    c = rm_uses(in, regs);
    for (k = 0; k < c; k++) {
      if (rm_is_vreg(regs[k])) {
        x->uses[regs[k] - RM_VREG0]++;
      }
    }
  }
}

static int rm_isa_barrier(const RmInst *in) {
  switch (in->kind) {
  case RM_LABEL:
  case RM_JUMP:
  case RM_BRANCH:
  case RM_RET:
  case RM_ENTRY:
    return 1;
  default:
    return (in->flags & RM_F_VOLATILE) != 0;
  }
}

static int rm_isa_writes(const RmInst *in, int reg) {
  int regs[40];
  int n = rm_defs(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_isa_stable(const RmIsa *x, int from, int to, int reg) {
  int i;
  if (reg < 0 || reg == RISCV_ZERO) {
    return 1;
  }
  for (i = from + 1; i < to; i++) {
    if (rm_isa_barrier(&x->m->code[i]) ||
        rm_isa_writes(&x->m->code[i], reg)) {
      return 0;
    }
  }
  return 1;
}

static RmInst *rm_isa_feeder(const RmIsa *x, int at, int reg) {
  int v;
  int d;
  const RmInst *in;
  if (!rm_is_vreg(reg)) {
    return NULL;
  }
  v = reg - RM_VREG0;
  if (x->defs[v] != 1 || x->uses[v] != 1) {
    return NULL;
  }
  d = x->def_at[v];
  in = &x->m->code[d];
  if (d >= at || (in->flags & (RM_F_DEAD | RM_F_VOLATILE)) ||
      (in->kind != RM_OP && in->kind != RM_LI && in->kind != RM_EXT) ||
      !rm_isa_stable(x, d, at, in->rs1) || !rm_isa_stable(x, d, at, in->rs2)) {
    return NULL;
  }
  return &x->m->code[d];
}

static int rm_isa_is_op(const RmInst *in, RiscvOp op) {
  return in && in->kind == RM_OP && in->op == op;
}

static int rm_isa_u32(const RmIsa *x, const RmInst *in) {
  return in && in->kind == RM_EXT && in->width == 4 &&
         (in->flags & RM_F_UNSIGNED) && x->m->xlen == 64;
}

static void rm_isa_rewrite(RmIsa *x, RmInst *in, RiscvOp op, int rs1, int rs2,
                           int64_t imm) {
  in->kind = RM_OP;
  in->op = (unsigned char)op;
  in->rs1 = rs1;
  in->rs2 = rs2;
  in->imm = imm;
  in->obj = RM_NONE;
  in->width = 0;
  in->flags &= (unsigned char)~RM_F_UNSIGNED;
  x->changed = 1;
}

static void rm_isa_kill(RmInst *in) { in->flags |= RM_F_DEAD; }

static RiscvOp rm_isa_shadd(int shift, int uw) {
  static const RiscvOp plain[] = {RISCV_OP_ADD, RISCV_OP_SH1ADD,
                                  RISCV_OP_SH2ADD, RISCV_OP_SH3ADD};
  static const RiscvOp words[] = {RISCV_OP_ADD_UW, RISCV_OP_SH1ADD_UW,
                                  RISCV_OP_SH2ADD_UW, RISCV_OP_SH3ADD_UW};
  return uw ? words[shift] : plain[shift];
}

static int rm_isa_scaled(RmIsa *x, RmInst *in, int at, int src, int other) {
  RmInst *f = rm_isa_feeder(x, at, src);
  RmInst *g;
  int shift = 0;
  if (rm_isa_is_op(f, RISCV_OP_SLLI) && f->imm >= 1 && f->imm <= 3) {
    shift = (int)f->imm;
    g = rm_isa_feeder(x, at, f->rs1);
    if (rm_isa_u32(x, g) && rm_isa_stable(x, (int)(g - x->m->code), at,
                                          g->rs1)) {
      rm_isa_rewrite(x, in, rm_isa_shadd(shift, 1), g->rs1, other, 0);
      rm_isa_kill(g);
    } else {
      rm_isa_rewrite(x, in, rm_isa_shadd(shift, 0), f->rs1, other, 0);
    }
    rm_isa_kill(f);
    return 1;
  }
  if (rm_isa_is_op(f, RISCV_OP_SLLI_UW) && f->imm >= 1 && f->imm <= 3) {
    rm_isa_rewrite(x, in, rm_isa_shadd((int)f->imm, 1), f->rs1, other, 0);
    rm_isa_kill(f);
    return 1;
  }
  if (rm_isa_is_op(f, RISCV_OP_ANDI)) {
    g = rm_isa_feeder(x, (int)(f - x->m->code), f->rs1);
    if (rm_isa_is_op(g, RISCV_OP_SLLI) && g->imm >= 1 && g->imm <= 3 &&
        (f->imm & ((1 << g->imm) - 1)) == 0) {
      shift = (int)g->imm;
      f->rs1 = g->rs1;
      f->imm >>= shift;
      rm_isa_rewrite(x, in, rm_isa_shadd(shift, 0), f->rd, other, 0);
      rm_isa_kill(g);
      return 1;
    }
  }
  if (rm_isa_u32(x, f)) {
    rm_isa_rewrite(x, in, RISCV_OP_ADD_UW, f->rs1, other, 0);
    rm_isa_kill(f);
    return 1;
  }
  return 0;
}

static int rm_isa_add(RmIsa *x, RmInst *in, int at) {
  int a = in->rs1;
  int b = in->rs2;
  if (!rm_isa_has(x, RISCV_EXT_ZBA)) {
    return 0;
  }
  return rm_isa_scaled(x, in, at, a, b) || rm_isa_scaled(x, in, at, b, a);
}

static int rm_isa_slli_uw(RmIsa *x, RmInst *in, int at) {
  RmInst *f;
  if (!rm_isa_has(x, RISCV_EXT_ZBA) || x->m->xlen != 64) {
    return 0;
  }
  f = rm_isa_feeder(x, at, in->rs1);
  if (!rm_isa_u32(x, f)) {
    return 0;
  }
  rm_isa_rewrite(x, in, RISCV_OP_SLLI_UW, f->rs1, RM_NONE, in->imm);
  rm_isa_kill(f);
  return 1;
}

static RiscvOp rm_isa_negated(RiscvOp op) {
  switch (op) {
  case RISCV_OP_AND:
    return RISCV_OP_ANDN;
  case RISCV_OP_OR:
    return RISCV_OP_ORN;
  default:
    return RISCV_OP_XNOR;
  }
}

static int rm_isa_not_of(RmIsa *x, RmInst *in, int at, int src, int other) {
  RmInst *f = rm_isa_feeder(x, at, src);
  if (!rm_isa_is_op(f, RISCV_OP_XORI) || f->imm != -1) {
    return 0;
  }
  rm_isa_rewrite(x, in, rm_isa_negated((RiscvOp)in->op), other, f->rs1, 0);
  rm_isa_kill(f);
  return 1;
}

static RmInst *rm_isa_one_shift(RmIsa *x, int at, int src) {
  RmInst *f = rm_isa_feeder(x, at, src);
  RmInst *one;
  if (rm_isa_is_op(f, RISCV_OP_BSET) && f->rs1 == RISCV_ZERO) {
    return f;
  }
  if (!rm_isa_is_op(f, RISCV_OP_SLL)) {
    return NULL;
  }
  one = rm_isa_feeder(x, at, f->rs1);
  if (!one || one->kind != RM_LI || one->imm != 1) {
    return NULL;
  }
  return f;
}

static void rm_isa_kill_shift(RmIsa *x, RmInst *shift) {
  if (shift->op != RISCV_OP_BSET) {
    rm_isa_kill(&x->m->code[x->def_at[shift->rs1 - RM_VREG0]]);
  }
  rm_isa_kill(shift);
}

static int rm_isa_lone_bit(RmIsa *x, RmInst *in, int at) {
  RmInst *one;
  if (!rm_isa_has(x, RISCV_EXT_ZBS)) {
    return 0;
  }
  one = rm_isa_feeder(x, at, in->rs1);
  if (!one || one->kind != RM_LI || one->imm != 1) {
    return 0;
  }
  rm_isa_rewrite(x, in, RISCV_OP_BSET, RISCV_ZERO, in->rs2, 0);
  rm_isa_kill(one);
  return 1;
}

static int rm_isa_bit_of(RmIsa *x, RmInst *in, int at, int src, int other) {
  RmInst *f;
  RmInst *shift;
  if (in->op == RISCV_OP_AND) {
    f = rm_isa_feeder(x, at, src);
    if (!rm_isa_is_op(f, RISCV_OP_XORI) || f->imm != -1) {
      return 0;
    }
    shift = rm_isa_one_shift(x, (int)(f - x->m->code), f->rs1);
    if (!shift || !rm_isa_stable(x, (int)(shift - x->m->code), at,
                                 shift->rs2)) {
      return 0;
    }
    rm_isa_rewrite(x, in, RISCV_OP_BCLR, other, shift->rs2, 0);
    rm_isa_kill(f);
    rm_isa_kill_shift(x, shift);
    return 1;
  }
  shift = rm_isa_one_shift(x, at, src);
  if (!shift) {
    return 0;
  }
  rm_isa_rewrite(x, in, in->op == RISCV_OP_OR ? RISCV_OP_BSET : RISCV_OP_BINV,
                 other, shift->rs2, 0);
  rm_isa_kill_shift(x, shift);
  return 1;
}

static uint64_t rm_isa_bits(const RmIsa *x, int64_t v) {
  uint64_t u = (uint64_t)v;
  return x->m->xlen == 64 ? u : u & 0xFFFFFFFFull;
}

static int rm_isa_single_bit(uint64_t v) {
  int k;
  if (v == 0 || (v & (v - 1)) != 0) {
    return -1;
  }
  for (k = 0; !((v >> k) & 1u); k++) {
  }
  return k;
}

static int rm_isa_bit_imm(RmIsa *x, RmInst *in, int at, int src, int other) {
  RmInst *f = rm_isa_feeder(x, at, src);
  uint64_t mask = x->m->xlen == 64 ? ~0ull : 0xFFFFFFFFull;
  uint64_t v;
  int k;
  RiscvOp op;
  if (!f || f->kind != RM_LI || (f->imm >= -2048 && f->imm <= 2047)) {
    return 0;
  }
  v = rm_isa_bits(x, f->imm);
  if (in->op == RISCV_OP_AND) {
    k = rm_isa_single_bit(~v & mask);
    op = RISCV_OP_BCLRI;
  } else {
    k = rm_isa_single_bit(v);
    op = in->op == RISCV_OP_OR ? RISCV_OP_BSETI : RISCV_OP_BINVI;
  }
  if (k < 0) {
    return 0;
  }
  rm_isa_rewrite(x, in, op, other, RM_NONE, k);
  rm_isa_kill(f);
  return 1;
}

static int rm_isa_rotate(RmIsa *x, RmInst *in, int at) {
  RmInst *l = rm_isa_feeder(x, at, in->rs1);
  RmInst *r = rm_isa_feeder(x, at, in->rs2);
  RmInst *t;
  int word = x->m->xlen;
  RiscvOp sl = RISCV_OP_SLLI;
  RiscvOp sr = RISCV_OP_SRLI;
  RiscvOp rot = RISCV_OP_RORI;
  if (!l || !r || l->kind != RM_OP || r->kind != RM_OP) {
    return 0;
  }
  if (l->op == RISCV_OP_SRLI || l->op == RISCV_OP_SRLIW) {
    t = l;
    l = r;
    r = t;
  }
  if (l->op == RISCV_OP_SLLIW) {
    sl = RISCV_OP_SLLIW;
    sr = RISCV_OP_SRLIW;
    rot = RISCV_OP_RORIW;
    word = 32;
  }
  if (l->op != sl || r->op != sr || l->rs1 != r->rs1 || l->imm <= 0 ||
      l->imm + r->imm != word) {
    return 0;
  }
  rm_isa_rewrite(x, in, rot, l->rs1, RM_NONE, r->imm);
  rm_isa_kill(l);
  rm_isa_kill(r);
  return 1;
}

static int rm_pk_low(const RmInst *f, int width, int *src) {
  if (f && f->kind == RM_EXT && f->width == width &&
      (f->flags & RM_F_UNSIGNED)) {
    *src = f->rs1;
    return 1;
  }
  if (width == 1 && rm_isa_is_op(f, RISCV_OP_ANDI) && f->imm == 255) {
    *src = f->rs1;
    return 1;
  }
  return 0;
}

static int rm_pk_high(const RmInst *f, int shift) {
  return f && f->kind == RM_OP &&
         (f->op == RISCV_OP_SLLI || f->op == RISCV_OP_SLLIW) &&
         f->imm == shift;
}

static int rm_pk_parts(RmIsa *x, const RmInst *in, int at, int width,
                       RmInst **lo, RmInst **hi) {
  int k;
  for (k = 0; k < 2; k++) {
    int src;
    *lo = rm_isa_feeder(x, at, k ? in->rs2 : in->rs1);
    *hi = rm_isa_feeder(x, at, k ? in->rs1 : in->rs2);
    if (rm_pk_low(*lo, width, &src) && rm_pk_high(*hi, width * 8)) {
      return 1;
    }
  }
  return 0;
}

static int rm_isa_pack(RmIsa *x, RmInst *in, int at) {
  RmInst *lo;
  RmInst *hi;
  RmInst *b;
  int a;
  int bsrc;
  int half = x->m->xlen / 16;
  if (rm_pk_parts(x, in, at, half, &lo, &hi) && hi->op == RISCV_OP_SLLI &&
      rm_pk_low(lo, half, &a)) {
    rm_isa_rewrite(x, in, RISCV_OP_PACK, a, hi->rs1, 0);
    rm_isa_kill(lo);
    rm_isa_kill(hi);
    return 1;
  }
  if (!rm_pk_parts(x, in, at, 1, &lo, &hi) || !rm_pk_low(lo, 1, &a)) {
    return 0;
  }
  b = rm_isa_feeder(x, at, hi->rs1);
  if (!rm_pk_low(b, 1, &bsrc)) {
    return 0;
  }
  rm_isa_rewrite(x, in, RISCV_OP_PACKH, a, bsrc, 0);
  rm_isa_kill(lo);
  rm_isa_kill(hi);
  rm_isa_kill(b);
  return 1;
}

static int rm_isa_packw(RmIsa *x, RmInst *in, int at) {
  RmInst *o;
  RmInst *lo;
  RmInst *hi;
  int a;
  if (!rm_isa_has(x, RISCV_EXT_ZBKB) || x->m->xlen != 64 || in->width != 4 ||
      (in->flags & RM_F_UNSIGNED)) {
    return 0;
  }
  o = rm_isa_feeder(x, at, in->rs1);
  if (!rm_isa_is_op(o, RISCV_OP_OR) || !rm_pk_parts(x, o, at, 2, &lo, &hi) ||
      !rm_pk_low(lo, 2, &a)) {
    return 0;
  }
  rm_isa_rewrite(x, in, RISCV_OP_PACKW, a, hi->rs1, 0);
  rm_isa_kill(o);
  rm_isa_kill(lo);
  rm_isa_kill(hi);
  return 1;
}

static int rm_isa_logic(RmIsa *x, RmInst *in, int at) {
  int a = in->rs1;
  int b = in->rs2;
  if (in->op == RISCV_OP_OR && rm_isa_has(x, RISCV_EXT_ZBKB) &&
      rm_isa_pack(x, in, at)) {
    return 1;
  }
  if (rm_isa_has(x, RISCV_EXT_ZBS) &&
      (rm_isa_bit_of(x, in, at, a, b) || rm_isa_bit_of(x, in, at, b, a) ||
       rm_isa_bit_imm(x, in, at, a, b) || rm_isa_bit_imm(x, in, at, b, a))) {
    return 1;
  }
  if (rm_isa_has(x, RISCV_EXT_ZBB | RISCV_EXT_ZBKB) &&
      (rm_isa_not_of(x, in, at, a, b) || rm_isa_not_of(x, in, at, b, a))) {
    return 1;
  }
  return in->op == RISCV_OP_OR &&
         rm_isa_has(x, RISCV_EXT_ZBB | RISCV_EXT_ZBKB) &&
         rm_isa_rotate(x, in, at);
}

static const RmInst *rm_pc_def(const RmIsa *x, int reg) {
  int steps;
  for (steps = 0; steps < 8 && rm_is_vreg(reg); steps++) {
    const RmInst *in;
    if (x->defs[reg - RM_VREG0] != 1) {
      return NULL;
    }
    in = &x->m->code[x->def_at[reg - RM_VREG0]];
    if (in->flags & RM_F_DEAD) {
      return NULL;
    }
    if (in->kind == RM_MV ||
        (in->kind == RM_EXT && in->width == 4 && (in->flags & RM_F_UNSIGNED))) {
      reg = in->rs1;
      continue;
    }
    return in;
  }
  return NULL;
}

static int rm_pc_root(const RmIsa *x, int reg) {
  int steps;
  for (steps = 0; steps < 8 && rm_is_vreg(reg); steps++) {
    const RmInst *in;
    if (x->defs[reg - RM_VREG0] != 1) {
      break;
    }
    in = &x->m->code[x->def_at[reg - RM_VREG0]];
    if (in->kind != RM_MV && !(in->kind == RM_EXT && in->width == 4 &&
                               (in->flags & RM_F_UNSIGNED))) {
      break;
    }
    reg = in->rs1;
  }
  return reg;
}

static int rm_pc_const(const RmIsa *x, int reg, int64_t value) {
  const RmInst *d = rm_pc_def(x, reg);
  return d && d->kind == RM_LI && d->imm == value;
}

static int rm_pc_is(const RmInst *in, RiscvOp a, RiscvOp b) {
  return in && in->kind == RM_OP && (in->op == a || in->op == b);
}

static RiscvOp rm_pc_op(const RmIsa *x, int step, RiscvOp plain,
                        RiscvOp word) {
  return (x->pc_word >> step) & 1 ? word : plain;
}

static int rm_pc_shift(const RmIsa *x, int reg, int amount, int *of) {
  const RmInst *d = rm_pc_def(x, reg);
  int narrow = x->m->xlen == 64 && ((x->pc_word & 4) || amount < 4);
  if (!d || d->kind != RM_OP || d->imm != amount ||
      d->op != (narrow ? RISCV_OP_SRLIW : RISCV_OP_SRLI)) {
    return 0;
  }
  *of = rm_pc_root(x, d->rs1);
  return 1;
}

static int rm_pc_masked(const RmIsa *x, int reg, int64_t mask, int *of) {
  const RmInst *d = rm_pc_def(x, reg);
  if (!rm_pc_is(d, RISCV_OP_AND, RISCV_OP_AND)) {
    return 0;
  }
  if (rm_pc_const(x, d->rs2, mask)) {
    *of = rm_pc_root(x, d->rs1);
    return 1;
  }
  if (rm_pc_const(x, d->rs1, mask)) {
    *of = rm_pc_root(x, d->rs2);
    return 1;
  }
  return 0;
}

static int rm_pc_fold(const RmIsa *x, int reg, int amount, int *of) {
  const RmInst *d = rm_pc_def(x, reg);
  RiscvOp add = rm_pc_op(x, 2, RISCV_OP_ADD, RISCV_OP_ADDW);
  int k;
  if (!rm_pc_is(d, add, add)) {
    return 0;
  }
  for (k = 0; k < 2; k++) {
    int a = rm_pc_root(x, k ? d->rs2 : d->rs1);
    int b = k ? d->rs1 : d->rs2;
    int s;
    if (rm_pc_shift(x, b, amount, &s) && s == a) {
      *of = a;
      return 1;
    }
  }
  return 0;
}

static int rm_pc_pairs(const RmIsa *x, int reg, int *of) {
  const RmInst *d = rm_pc_def(x, reg);
  RiscvOp add = rm_pc_op(x, 1, RISCV_OP_ADD, RISCV_OP_ADDW);
  int k;
  if (!rm_pc_is(d, add, add)) {
    return 0;
  }
  for (k = 0; k < 2; k++) {
    int lo;
    int hi;
    int src;
    if (rm_pc_masked(x, k ? d->rs2 : d->rs1, 0x33333333, &lo) &&
        rm_pc_masked(x, k ? d->rs1 : d->rs2, 0x33333333, &hi) &&
        rm_pc_shift(x, hi, 2, &src) && src == lo) {
      *of = lo;
      return 1;
    }
  }
  return 0;
}

static int rm_pc_bits(const RmIsa *x, int reg, int *of) {
  const RmInst *d = rm_pc_def(x, reg);
  int m;
  int src;
  RiscvOp sub = rm_pc_op(x, 0, RISCV_OP_SUB, RISCV_OP_SUBW);
  if (!rm_pc_is(d, sub, sub) ||
      !rm_pc_masked(x, d->rs2, 0x55555555, &m) || !rm_pc_shift(x, m, 1, &src) ||
      src != rm_pc_root(x, d->rs1)) {
    return 0;
  }
  *of = src;
  return 1;
}

static int rm_pc_match(RmIsa *x, const RmInst *in, int *src) {
  int a;
  int b;
  int c;
  int d;
  int e;
  return rm_pc_fold(x, in->rs1, 16, &a) && rm_pc_fold(x, a, 8, &b) &&
         rm_pc_masked(x, b, 0x0F0F0F0F, &c) && rm_pc_fold(x, c, 4, &d) &&
         rm_pc_pairs(x, d, &e) && rm_pc_bits(x, e, src);
}

static int rm_isa_popcount(RmIsa *x, RmInst *in) {
  int src;
  if (!rm_isa_has(x, RISCV_EXT_ZBB) || in->imm != 63) {
    return 0;
  }
  for (x->pc_word = 0; !rm_pc_match(x, in, &src); x->pc_word++) {
    if (x->m->xlen != 64 || x->pc_word == 7) {
      return 0;
    }
  }
  rm_isa_rewrite(x, in, x->m->xlen == 64 ? RISCV_OP_CPOPW : RISCV_OP_CPOP, src,
                 RM_NONE, 0);
  return 1;
}

static int rm_isa_extract(RmIsa *x, RmInst *in, int at) {
  RmInst *f;
  if (!rm_isa_has(x, RISCV_EXT_ZBS) || in->imm != 1) {
    return 0;
  }
  f = rm_isa_feeder(x, at, in->rs1);
  if (rm_isa_is_op(f, RISCV_OP_SRL) || rm_isa_is_op(f, RISCV_OP_SRA)) {
    rm_isa_rewrite(x, in, RISCV_OP_BEXT, f->rs1, f->rs2, 0);
    rm_isa_kill(f);
    return 1;
  }
  if (f && f->kind == RM_OP &&
      (f->op == RISCV_OP_SRLI || f->op == RISCV_OP_SRAI ||
       f->op == RISCV_OP_SRLIW || f->op == RISCV_OP_SRAIW)) {
    rm_isa_rewrite(x, in, RISCV_OP_BEXTI, f->rs1, RM_NONE, f->imm);
    rm_isa_kill(f);
    return 1;
  }
  return 0;
}

static int rm_isa_multiply(RmIsa *x, RmInst *in, int at) {
  RmInst *f;
  int k;
  if (!rm_isa_has(x, RISCV_EXT_ZBA)) {
    return 0;
  }
  for (k = 0; k < 2; k++) {
    int src = k ? in->rs1 : in->rs2;
    int other = k ? in->rs2 : in->rs1;
    f = rm_isa_feeder(x, at, src);
    if (f && f->kind == RM_LI && (f->imm == 3 || f->imm == 5 || f->imm == 9)) {
      int shift = f->imm == 3 ? 1 : f->imm == 5 ? 2 : 3;
      rm_isa_rewrite(x, in, rm_isa_shadd(shift, 0), other, other, 0);
      rm_isa_kill(f);
      return 1;
    }
  }
  return 0;
}

static int rm_isa_xnor(RmIsa *x, RmInst *in, int at) {
  RmInst *f;
  if (!rm_isa_has(x, RISCV_EXT_ZBB | RISCV_EXT_ZBKB) || in->imm != -1) {
    return 0;
  }
  f = rm_isa_feeder(x, at, in->rs1);
  if (!rm_isa_is_op(f, RISCV_OP_XOR)) {
    return 0;
  }
  rm_isa_rewrite(x, in, RISCV_OP_XNOR, f->rs1, f->rs2, 0);
  rm_isa_kill(f);
  return 1;
}

static int rm_isa_rot32_parts(RmIsa *x, int at, RmInst *o, RmInst **l,
                              RmInst **r, RmInst **z) {
  RmInst *t;
  int v;
  *l = rm_isa_feeder(x, at, o->rs1);
  *r = rm_isa_feeder(x, at, o->rs2);
  if (!*l || !*r || (*l)->kind != RM_OP || (*r)->kind != RM_OP) {
    return 0;
  }
  if ((*l)->op == RISCV_OP_SRLI || (*l)->op == RISCV_OP_SRLIW) {
    t = *l;
    *l = *r;
    *r = t;
  }
  *z = NULL;
  if ((*l)->op == RISCV_OP_SLLI && (*r)->op == RISCV_OP_SRLIW &&
      (*l)->rs1 == (*r)->rs1 && (*l)->imm > 0 &&
      (*l)->imm + (*r)->imm == 32) {
    return 1;
  }
  if ((*l)->op != RISCV_OP_SLLI || (*r)->op != RISCV_OP_SRLI ||
      (*l)->rs1 != (*r)->rs1 || (*l)->imm <= 0 ||
      (*l)->imm + (*r)->imm != 32 || !rm_is_vreg((*l)->rs1)) {
    return 0;
  }
  v = (*l)->rs1 - RM_VREG0;
  if (x->defs[v] != 1 || x->uses[v] != 2) {
    return 0;
  }
  *z = &x->m->code[x->def_at[v]];
  return rm_isa_u32(x, *z) &&
         rm_isa_stable(x, (int)(*z - x->m->code), at, (*z)->rs1);
}

static int rm_isa_rot32(RmIsa *x, RmInst *in, int at) {
  RmInst *o;
  RmInst *l;
  RmInst *r;
  RmInst *z;
  if (!rm_isa_has(x, RISCV_EXT_ZBB | RISCV_EXT_ZBKB) || x->m->xlen != 64 ||
      in->width != 4 || (in->flags & RM_F_UNSIGNED)) {
    return 0;
  }
  o = rm_isa_feeder(x, at, in->rs1);
  if (!rm_isa_is_op(o, RISCV_OP_OR) ||
      !rm_isa_rot32_parts(x, at, o, &l, &r, &z)) {
    return 0;
  }
  rm_isa_rewrite(x, in, RISCV_OP_RORIW, z ? z->rs1 : l->rs1, RM_NONE,
                 r->imm);
  rm_isa_kill(o);
  rm_isa_kill(l);
  rm_isa_kill(r);
  if (z) {
    rm_isa_kill(z);
  }
  return 1;
}

static int rm_isa_test_bit(RmIsa *x, RmInst *in, int at) {
  RmInst *f;
  RmInst *c;
  int src;
  int k;
  if (!rm_isa_has(x, RISCV_EXT_ZBS) || in->rs2 != RISCV_ZERO ||
      (in->op != RISCV_OP_BEQ && in->op != RISCV_OP_BNE)) {
    return 0;
  }
  f = rm_isa_feeder(x, at, in->rs1);
  if (!rm_isa_is_op(f, RISCV_OP_AND)) {
    return 0;
  }
  src = f->rs1;
  c = rm_isa_feeder(x, at, f->rs2);
  if (!c || c->kind != RM_LI) {
    c = rm_isa_feeder(x, at, f->rs1);
    src = f->rs2;
  }
  if (!c || c->kind != RM_LI || (c->imm >= -2048 && c->imm <= 2047)) {
    return 0;
  }
  k = rm_isa_single_bit(rm_isa_bits(x, c->imm));
  if (k < 0) {
    return 0;
  }
  f->rs1 = src;
  f->op = RISCV_OP_BEXTI;
  f->rs2 = RM_NONE;
  f->imm = k;
  rm_isa_kill(c);
  x->changed = 1;
  return 1;
}

typedef struct {
  int d;
  int taken;
  int fall;
  int first;
  int last;
} RmArms;

static int rm_isa_value_of(const RmInst *in, int *d, int *value) {
  if (in->flags & (RM_F_DEAD | RM_F_VOLATILE)) {
    return 0;
  }
  if (in->kind == RM_MV) {
    *d = in->rd;
    *value = in->rs1;
    return 1;
  }
  if (in->kind == RM_LI && in->imm == 0) {
    *d = in->rd;
    *value = RISCV_ZERO;
    return 1;
  }
  return 0;
}

static int rm_isa_refs(const RmFunc *m, int label) {
  int i;
  int refs = 0;
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if ((in->kind == RM_JUMP || in->kind == RM_BRANCH) && in->obj == label &&
        !(in->flags & RM_F_DEAD)) {
      refs++;
    }
  }
  return refs;
}

static int rm_isa_is_label(const RmFunc *m, int at, int label) {
  return at < m->count && m->code[at].kind == RM_LABEL &&
         m->code[at].obj == label;
}

static int rm_isa_skip_arms(const RmFunc *m, int b, RmArms *a) {
  int d2;
  if (b < 1 || b + 2 >= m->count ||
      !rm_isa_value_of(&m->code[b - 1], &a->d, &a->taken) ||
      !rm_isa_value_of(&m->code[b + 1], &d2, &a->fall) || d2 != a->d ||
      !rm_isa_is_label(m, b + 2, m->code[b].obj) ||
      rm_isa_refs(m, m->code[b].obj) != 1) {
    return 0;
  }
  a->first = b - 1;
  a->last = b + 2;
  return 1;
}

static int rm_isa_join_arms(const RmFunc *m, int b, RmArms *a) {
  const RmInst *j;
  int d2;
  if (b + 5 >= m->count) {
    return 0;
  }
  j = &m->code[b + 2];
  if (!rm_isa_value_of(&m->code[b + 1], &a->d, &a->fall) ||
      j->kind != RM_JUMP || !rm_isa_is_label(m, b + 3, m->code[b].obj) ||
      !rm_isa_value_of(&m->code[b + 4], &d2, &a->taken) || d2 != a->d ||
      !rm_isa_is_label(m, b + 5, j->obj) ||
      rm_isa_refs(m, m->code[b].obj) != 1 || rm_isa_refs(m, j->obj) != 1) {
    return 0;
  }
  a->first = b;
  a->last = b + 5;
  return 1;
}

static int rm_isa_same_ret(const RmInst *p, const RmInst *q) {
  return p->kind == RM_RET && q->kind == RM_RET &&
         !((p->flags | q->flags) & RM_F_DEAD) &&
         p->use_mask == q->use_mask && p->def_mask == q->def_mask;
}

static int rm_isa_arm_value(const RmFunc *m, int at, int *d, int *value) {
  const RmInst *z = &m->code[at];
  if (at + 1 < m->count && z->kind == RM_LI && z->imm == 0 &&
      !(z->flags & (RM_F_DEAD | RM_F_VOLATILE)) && rm_is_vreg(z->rd) &&
      rm_isa_value_of(&m->code[at + 1], d, value) && *value == z->rd) {
    *value = RISCV_ZERO;
    return 2;
  }
  return rm_isa_value_of(z, d, value);
}

static int rm_isa_return_arms(const RmFunc *m, int b, RmArms *a) {
  int d2;
  int one;
  int two;
  if (b + 5 >= m->count) {
    return 0;
  }
  one = rm_isa_arm_value(m, b + 1, &a->d, &a->fall);
  if (!one || b + one + 4 >= m->count ||
      !rm_isa_is_label(m, b + one + 2, m->code[b].obj)) {
    return 0;
  }
  two = rm_isa_arm_value(m, b + one + 3, &d2, &a->taken);
  if (!two || d2 != a->d || b + one + two + 3 >= m->count ||
      !rm_isa_same_ret(&m->code[b + one + 1],
                       &m->code[b + one + two + 3]) ||
      rm_isa_refs(m, m->code[b].obj) != 1) {
    return 0;
  }
  a->first = b;
  a->last = b + one + two + 2;
  return 1;
}

static int rm_isa_root(const RmIsa *x, int reg) {
  int steps;
  for (steps = 0; steps < 8 && rm_is_vreg(reg); steps++) {
    int v = reg - RM_VREG0;
    const RmInst *in;
    if (x->defs[v] != 1) {
      break;
    }
    in = &x->m->code[x->def_at[v]];
    if (in->kind == RM_LI && in->imm == 0) {
      return RISCV_ZERO;
    }
    if (in->kind != RM_MV || (in->flags & RM_F_DEAD) ||
        (rm_is_vreg(in->rs1) &&
         (x->defs[in->rs1 - RM_VREG0] != 1 ||
          x->def_at[in->rs1 - RM_VREG0] >= x->def_at[v])) ||
        (!rm_is_vreg(in->rs1) && in->rs1 != RISCV_ZERO)) {
      break;
    }
    reg = in->rs1;
  }
  return reg;
}

static RiscvOp rm_isa_minmax(RiscvOp op, int p, int q, const RmArms *a) {
  int lt = op == RISCV_OP_BLT || op == RISCV_OP_BLTU;
  int u = op == RISCV_OP_BLTU || op == RISCV_OP_BGEU;
  int low;
  if (op != RISCV_OP_BLT && op != RISCV_OP_BLTU && op != RISCV_OP_BGE &&
      op != RISCV_OP_BGEU) {
    return RISCV_OP_INVALID;
  }
  if (a->taken == p && a->fall == q) {
    low = lt;
  } else if (a->taken == q && a->fall == p) {
    low = !lt;
  } else {
    return RISCV_OP_INVALID;
  }
  if (low) {
    return u ? RISCV_OP_MINU : RISCV_OP_MIN;
  }
  return u ? RISCV_OP_MAXU : RISCV_OP_MAX;
}

static RiscvOp rm_isa_czero(RiscvOp op, const RmArms *a, int *value) {
  int on_zero = op == RISCV_OP_BEQ;
  if (op != RISCV_OP_BEQ && op != RISCV_OP_BNE) {
    return RISCV_OP_INVALID;
  }
  if (a->taken == RISCV_ZERO && a->fall != RISCV_ZERO) {
    *value = a->fall;
    return on_zero ? RISCV_OP_CZERO_EQZ : RISCV_OP_CZERO_NEZ;
  }
  if (a->fall == RISCV_ZERO && a->taken != RISCV_ZERO) {
    *value = a->taken;
    return on_zero ? RISCV_OP_CZERO_NEZ : RISCV_OP_CZERO_EQZ;
  }
  return RISCV_OP_INVALID;
}

static int rm_isa_select_op(const RmIsa *x, const RmInst *b, const RmArms *a,
                            RmInst *out) {
  RiscvOp op = (RiscvOp)b->op;
  int c = b->rs2 == RISCV_ZERO ? b->rs1 : b->rs2;
  int value = RM_NONE;
  RiscvOp pick = RISCV_OP_INVALID;
  RmArms roots = *a;
  roots.taken = rm_isa_root(x, a->taken);
  roots.fall = rm_isa_root(x, a->fall);
  if (rm_isa_has(x, RISCV_EXT_ZBB)) {
    pick = rm_isa_minmax(op, rm_isa_root(x, b->rs1), rm_isa_root(x, b->rs2),
                         &roots);
  }
  if (pick != RISCV_OP_INVALID) {
    out->rs1 = b->rs1;
    out->rs2 = b->rs2;
  } else if (rm_isa_has(x, RISCV_EXT_ZICOND) &&
             (b->rs1 == RISCV_ZERO || b->rs2 == RISCV_ZERO) &&
             c != RISCV_ZERO) {
    pick = rm_isa_czero(op, &roots, &value);
    out->rs1 = value == roots.taken ? a->taken : a->fall;
    out->rs2 = c;
  }
  out->op = (unsigned char)pick;
  return pick != RISCV_OP_INVALID;
}

static int rm_isa_diamond(RmIsa *x, RmInst *b, int at) {
  RmArms a;
  RmInst made;
  int i;
  if (!rm_isa_skip_arms(x->m, at, &a) && !rm_isa_join_arms(x->m, at, &a) &&
      !rm_isa_return_arms(x->m, at, &a)) {
    return 0;
  }
  if (a.d == RISCV_ZERO || a.d == RISCV_SP || a.d == b->rs1 || a.d == b->rs2 ||
      a.d == a.taken || a.d == a.fall) {
    return 0;
  }
  made = *b;
  if (!rm_isa_select_op(x, b, &a, &made)) {
    return 0;
  }
  for (i = a.first; i <= a.last; i++) {
    rm_isa_kill(&x->m->code[i]);
  }
  made.kind = RM_OP;
  made.rd = a.d;
  made.obj = RM_NONE;
  made.flags = 0;
  made.imm = 0;
  x->m->code[a.first] = made;
  x->changed = 1;
  return 1;
}

static void rm_isa_to_move(RmIsa *x, RmInst *in, int from) {
  in->kind = RM_MV;
  in->op = 0;
  in->rs1 = from;
  in->rs2 = RM_NONE;
  in->imm = 0;
  x->changed = 1;
}

static void rm_isa_to_zero(RmIsa *x, RmInst *in) {
  in->kind = RM_LI;
  in->op = 0;
  in->rs1 = RM_NONE;
  in->rs2 = RM_NONE;
  in->imm = 0;
  x->changed = 1;
}

static int rm_isa_identity(RmIsa *x, RmInst *in) {
  int a = in->rs1;
  int b = in->rs2;
  switch ((RiscvOp)in->op) {
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
  case RISCV_OP_ADD:
    if (b == RISCV_ZERO || a == RISCV_ZERO) {
      rm_isa_to_move(x, in, b == RISCV_ZERO ? a : b);
      return 1;
    }
    return 0;
  case RISCV_OP_SUB:
    if (b == RISCV_ZERO) {
      rm_isa_to_move(x, in, a);
      return 1;
    }
    return 0;
  case RISCV_OP_AND:
    if (a == RISCV_ZERO || b == RISCV_ZERO) {
      rm_isa_to_zero(x, in);
      return 1;
    }
    return 0;
  case RISCV_OP_SLTU:
    if (b == RISCV_ZERO) {
      rm_isa_to_zero(x, in);
      return 1;
    }
    return 0;
  default:
    return 0;
  }
}

static int rm_isa_known_branch(RmIsa *x, RmInst *in) {
  if (in->op == RISCV_OP_BLTU && in->rs2 == RISCV_ZERO) {
    rm_isa_kill(in);
    x->changed = 1;
    return 1;
  }
  if (in->op == RISCV_OP_BGEU && in->rs2 == RISCV_ZERO) {
    in->kind = RM_JUMP;
    in->op = 0;
    in->rs1 = RM_NONE;
    in->rs2 = RM_NONE;
    x->changed = 1;
    return 1;
  }
  if ((in->op == RISCV_OP_BLTU || in->op == RISCV_OP_BGEU) &&
      in->rs1 == RISCV_ZERO) {
    in->op = in->op == RISCV_OP_BLTU ? RISCV_OP_BNE : RISCV_OP_BEQ;
    in->rs1 = in->rs2;
    in->rs2 = RISCV_ZERO;
    x->changed = 1;
    return 1;
  }
  return 0;
}

static int rm_bs_low(const RmIsa *x, int reg, int *of) {
  int m;
  const RmInst *d;
  if (!rm_pc_masked(x, reg, 0x00FF00FF, &m)) {
    return 0;
  }
  d = rm_pc_def(x, m);
  if (!d || d->kind != RM_OP || d->op != RISCV_OP_SRLI || d->imm != 8) {
    return 0;
  }
  *of = rm_pc_root(x, d->rs1);
  return 1;
}

static int rm_bs_high(const RmIsa *x, int reg, int *of) {
  const RmInst *d = rm_pc_def(x, reg);
  if (!d || d->kind != RM_OP || d->op != RISCV_OP_SLLI || d->imm != 8) {
    return 0;
  }
  return rm_pc_masked(x, d->rs1, 0x00FF00FF, of);
}

static int rm_isa_byteswap(RmIsa *x, RmInst *in) {
  const RmInst *o;
  int k;
  if (!rm_isa_has(x, RISCV_EXT_ZBB | RISCV_EXT_ZBKB) || x->m->xlen != 32 ||
      in->imm != 16) {
    return 0;
  }
  o = rm_pc_def(x, in->rs1);
  if (!rm_pc_is(o, RISCV_OP_OR, RISCV_OP_OR)) {
    return 0;
  }
  for (k = 0; k < 2; k++) {
    int a;
    int b;
    if (rm_bs_low(x, k ? o->rs2 : o->rs1, &a) &&
        rm_bs_high(x, k ? o->rs1 : o->rs2, &b) && a == b) {
      rm_isa_rewrite(x, in, RISCV_OP_REV8, a, RM_NONE, 0);
      return 1;
    }
  }
  return 0;
}

static int rm_bs_leaves(const RmIsa *x, int reg, int *leaf, int n,
                        int depth) {
  const RmInst *d = rm_pc_def(x, reg);
  if (n > 4) {
    return n;
  }
  if (depth < 3 && rm_pc_is(d, RISCV_OP_OR, RISCV_OP_OR)) {
    n = rm_bs_leaves(x, d->rs1, leaf, n, depth + 1);
    return rm_bs_leaves(x, d->rs2, leaf, n, depth + 1);
  }
  if (n < 4) {
    leaf[n] = reg;
  }
  return n + 1;
}

static int rm_bs_part(const RmIsa *x, int reg, int *of) {
  static const int64_t masks[] = {0xFF00, 0xFF0000};
  const RmInst *d = rm_pc_def(x, reg);
  int k;
  int m;
  if (d && d->kind == RM_OP && d->imm == 24 &&
      (d->op == RISCV_OP_SRLI || d->op == RISCV_OP_SLLI)) {
    *of = rm_pc_root(x, d->rs1);
    return d->op == RISCV_OP_SRLI ? 1 : 8;
  }
  for (k = 0; k < 2; k++) {
    if (rm_pc_masked(x, reg, masks[k], &m)) {
      d = rm_pc_def(x, m);
      if (d && d->kind == RM_OP && d->imm == 8 &&
          d->op == (k ? RISCV_OP_SLLI : RISCV_OP_SRLI)) {
        *of = rm_pc_root(x, d->rs1);
        return k ? 4 : 2;
      }
    }
  }
  return 0;
}

static int rm_isa_bswap4(RmIsa *x, RmInst *in) {
  int leaf[4];
  int seen = 0;
  int root = RM_NONE;
  int k;
  if (in->op != RISCV_OP_OR ||
      !rm_isa_has(x, RISCV_EXT_ZBB | RISCV_EXT_ZBKB) || x->m->xlen != 32 ||
      rm_bs_leaves(x, in->rs2, leaf, rm_bs_leaves(x, in->rs1, leaf, 0, 1),
                   1) != 4) {
    return 0;
  }
  for (k = 0; k < 4; k++) {
    int of;
    int bit = rm_bs_part(x, leaf[k], &of);
    if (!bit || (seen & bit) || (root != RM_NONE && of != root)) {
      return 0;
    }
    seen |= bit;
    root = of;
  }
  rm_isa_rewrite(x, in, RISCV_OP_REV8, root, RM_NONE, 0);
  return 1;
}

static int rm_isa_visit(RmIsa *x, RmInst *in, int at) {
  if (in->kind == RM_EXT && !(in->flags & RM_F_DEAD)) {
    return rm_isa_rot32(x, in, at) || rm_isa_packw(x, in, at);
  }
  if (in->kind == RM_BRANCH && !(in->flags & RM_F_DEAD)) {
    return rm_isa_known_branch(x, in) || rm_isa_test_bit(x, in, at) ||
           rm_isa_diamond(x, in, at);
  }
  if (in->kind != RM_OP || (in->flags & (RM_F_DEAD | RM_F_VOLATILE))) {
    return 0;
  }
  if (rm_isa_identity(x, in)) {
    return 1;
  }
  switch ((RiscvOp)in->op) {
  case RISCV_OP_ADD:
    return rm_isa_add(x, in, at);
  case RISCV_OP_SLLI:
    return rm_isa_slli_uw(x, in, at);
  case RISCV_OP_SLL:
    return rm_isa_lone_bit(x, in, at);
  case RISCV_OP_AND:
  case RISCV_OP_OR:
  case RISCV_OP_XOR:
    return rm_isa_logic(x, in, at) || rm_isa_bswap4(x, in);
  case RISCV_OP_ANDI:
    return rm_isa_popcount(x, in) || rm_isa_extract(x, in, at);
  case RISCV_OP_RORI:
    return rm_isa_byteswap(x, in);
  case RISCV_OP_XORI:
    return rm_isa_xnor(x, in, at);
  case RISCV_OP_MUL:
    return rm_isa_multiply(x, in, at);
  default:
    return 0;
  }
}

static int rm_isa_round(RmIsa *x) {
  int i;
  x->changed = 0;
  rm_isa_count(x);
  for (i = 0; i < x->m->count; i++) {
    rm_isa_visit(x, &x->m->code[i], i);
  }
  if (x->changed) {
    rm_compact(x->m);
  }
  return x->changed;
}

int rm_isa_select(RvProgram *p, RmFunc *m) {
  RmIsa x;
  RiscvExtSet extensions = riscv_emit_extensions(p->e);
  size_t n;
  int round;
  if (!rm_anchor_globals(p, m) || !rm_split_absolute(m) || !rm_simplify(m)) {
    return 0;
  }
  n = (size_t)(m->nvreg - RM_VREG0) + 1;
  memset(&x, 0, sizeof(x));
  x.m = m;
  x.ext = extensions;
  x.defs = malloc(n * sizeof(int));
  x.uses = malloc(n * sizeof(int));
  x.def_at = malloc(n * sizeof(int));
  if (!x.defs || !x.uses || !x.def_at) {
    free(x.defs);
    free(x.uses);
    free(x.def_at);
    return 0;
  }
  for (round = 0; round < RM_ISA_ROUNDS && rm_isa_round(&x); round++) {
  }
  free(x.defs);
  free(x.uses);
  free(x.def_at);
  return round == 0 || rm_adce(m) >= 0;
}
