#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RM_FACT_DEPTH 6
#define RM_FACT_BOUND ((int64_t)1 << 31)
#define RM_THREAD_COPY 3
#define RM_THREAD_ROUNDS 24
#define RM_THREAD_HOT 16

enum { RM_REL_LT = 1, RM_REL_EQ = 2, RM_REL_GT = 4, RM_REL_ALL = 7 };

typedef struct {
  int s;
  int u;
} RmRel;

struct RmFacts {
  const RmFunc *m;
  RmCfg g;
  int *single;
  RmKb *bits;
};

static RmRange rm_fact_full(void) {
  RmRange r;
  r.lo = INT64_MIN;
  r.hi = INT64_MAX;
  return r;
}

static RmRange rm_fact_span(int64_t lo, int64_t hi) {
  RmRange r;
  r.lo = lo;
  r.hi = hi;
  return r;
}

static int rm_fact_small(RmRange r) {
  return r.lo >= -RM_FACT_BOUND && r.hi < RM_FACT_BOUND && r.lo <= r.hi;
}

static RmRange rm_fact_fit(int64_t lo, int64_t hi) {
  RmRange r = rm_fact_span(lo, hi);
  return rm_fact_small(r) ? r : rm_fact_full();
}

void rm_facts_free(RmFacts *f) {
  if (!f) {
    return;
  }
  rm_cfg_free(&f->g);
  free(f->single);
  free(f->bits);
  free(f);
}

static void rm_facts_note(RmFacts *f, int i) {
  int regs[40];
  const RmInst *in = &f->m->code[i];
  int n = (in->flags & RM_F_DEAD) ? 0 : rm_defs(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (rm_is_vreg(regs[k])) {
      int *slot = &f->single[regs[k] - RM_VREG0];
      *slot = *slot == -1 ? i : -2;
    }
  }
}

RmFacts *rm_facts_build(const RmFunc *m) {
  RmFacts *f = calloc(1, sizeof(*f));
  int count = m->nvreg - RM_VREG0 + 1;
  int i;
  if (!f) {
    return NULL;
  }
  f->m = m;
  f->single = malloc((size_t)count * sizeof(int));
  if (!f->single || !rm_cfg_build(m, &f->g)) {
    free(f->single);
    free(f);
    return NULL;
  }
  for (i = 0; i < count; i++) {
    f->single[i] = -1;
  }
  for (i = 0; i < m->count; i++) {
    rm_facts_note(f, i);
  }
  f->bits = rm_pass_skipped("knownbits") ? NULL : rm_kb_global(m);
  return f;
}

static int rm_fact_defines(const RmInst *in, int reg) {
  int regs[40];
  int n = (in->flags & RM_F_DEAD) ? 0 : rm_defs(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_fact_edge(const RmFacts *f, int from, int to, int *taken) {
  const RmInst *t = &f->m->code[f->g.b.last[from]];
  int by_label;
  int by_fall;
  if (t->kind != RM_BRANCH || (t->flags & (RM_F_TABLE | RM_F_DEAD))) {
    return 0;
  }
  by_label = f->g.b.label_block[t->obj] == to;
  by_fall = f->g.b.succ[from][1] == to;
  if (by_label == by_fall) {
    return 0;
  }
  *taken = by_label;
  return 1;
}

static int rm_fact_pred(const RmFacts *f, int block, int via) {
  if (via >= 0) {
    return via;
  }
  if (rm_cfg_pred_count(&f->g, block) != 1) {
    return -1;
  }
  return f->g.pred_list[f->g.pred_start[block]];
}

static RmRange rm_fact_range(const RmFacts *f, int reg, int block, int at,
                             int via, int depth);

static RmRange rm_fact_at(const RmFacts *f, int reg, int i, int depth) {
  return rm_fact_range(f, reg, f->g.b.block_of[i], i, -1, depth);
}

static RmRange rm_fact_add(RmRange a, RmRange b, int sign) {
  if (!rm_fact_small(a) || !rm_fact_small(b)) {
    return rm_fact_full();
  }
  return sign > 0 ? rm_fact_fit(a.lo + b.lo, a.hi + b.hi)
                  : rm_fact_fit(a.lo - b.hi, a.hi - b.lo);
}

static RmRange rm_fact_and(RmRange a, RmRange b) {
  int64_t hi = INT64_MAX;
  if (a.lo >= 0) {
    hi = a.hi;
  }
  if (b.lo >= 0 && b.hi < hi) {
    hi = b.hi;
  }
  return hi == INT64_MAX ? rm_fact_full() : rm_fact_span(0, hi);
}

static RmRange rm_fact_shift(const RmFacts *f, const RmInst *in, RmRange a) {
  int word = in->op == RISCV_OP_SRLIW || f->m->xlen == 32;
  int bits = word ? 32 : 64;
  int64_t s = in->imm & (bits - 1);
  if (s == 0) {
    return word ? rm_fact_full() : a;
  }
  if (a.lo >= 0 && rm_fact_small(a)) {
    return rm_fact_span(a.lo >> s, a.hi >> s);
  }
  return rm_fact_span(0, (int64_t)(((uint64_t)-1 >> (64 - bits)) >> s));
}

static RmRange rm_fact_load(RiscvOp op) {
  switch (op) {
  case RISCV_OP_LBU:
    return rm_fact_span(0, 255);
  case RISCV_OP_LHU:
    return rm_fact_span(0, 65535);
  case RISCV_OP_LB:
    return rm_fact_span(-128, 127);
  case RISCV_OP_LH:
    return rm_fact_span(-32768, 32767);
  default:
    return rm_fact_full();
  }
}

static RmRange rm_fact_operand(const RmFacts *f, const RmInst *in, int i,
                               int depth) {
  return rm_fact_at(f, in->rs2, i, depth);
}

static RmRange rm_fact_op(const RmFacts *f, const RmInst *in, int i,
                          int depth) {
  RmRange a = rm_fact_at(f, in->rs1, i, depth);
  switch ((RiscvOp)in->op) {
  case RISCV_OP_ADDI:
  case RISCV_OP_ADDIW:
    return rm_fact_add(a, rm_fact_span(in->imm, in->imm), 1);
  case RISCV_OP_ADD:
  case RISCV_OP_ADDW:
    return rm_fact_add(a, rm_fact_operand(f, in, i, depth), 1);
  case RISCV_OP_SUB:
  case RISCV_OP_SUBW:
    return rm_fact_add(a, rm_fact_operand(f, in, i, depth), -1);
  case RISCV_OP_ANDI:
    return rm_fact_and(a, rm_fact_span(in->imm, in->imm));
  case RISCV_OP_AND:
    return rm_fact_and(a, rm_fact_operand(f, in, i, depth));
  case RISCV_OP_SRLI:
  case RISCV_OP_SRLIW:
    return rm_fact_shift(f, in, a);
  case RISCV_OP_SLT:
  case RISCV_OP_SLTU:
  case RISCV_OP_SLTI:
  case RISCV_OP_SLTIU:
    return rm_fact_span(0, 1);
  default:
    return rm_fact_load((RiscvOp)in->op);
  }
}

static RmRange rm_fact_def(const RmFacts *f, int i, int depth) {
  const RmInst *in = &f->m->code[i];
  if (depth <= 0) {
    return in->kind == RM_LI ? rm_fact_span(in->imm, in->imm)
                             : rm_fact_full();
  }
  switch (in->kind) {
  case RM_LI:
    return rm_fact_span(in->imm, in->imm);
  case RM_MV:
    return (in->flags & RM_F_ARRIVES) ? rm_fact_full()
                                      : rm_fact_at(f, in->rs1, i, depth - 1);
  case RM_OP:
    return rm_fact_op(f, in, i, depth - 1);
  default:
    return rm_fact_full();
  }
}

static RmRange rm_fact_cut(RmRange r, int64_t lo, int64_t hi) {
  if (lo > r.lo) {
    r.lo = lo;
  }
  if (hi < r.hi) {
    r.hi = hi;
  }
  return r.lo <= r.hi ? r : rm_fact_full();
}

typedef enum {
  RM_FACT_EQ = 0,
  RM_FACT_NE,
  RM_FACT_LT,
  RM_FACT_LE,
  RM_FACT_GT,
  RM_FACT_GE,
  RM_FACT_LTU,
  RM_FACT_LEU,
  RM_FACT_OTHER
} RmFactRel;

static RmFactRel rm_fact_rel(RiscvOp op, int mirrored) {
  switch (op) {
  case RISCV_OP_BEQ:
    return RM_FACT_EQ;
  case RISCV_OP_BNE:
    return RM_FACT_NE;
  case RISCV_OP_BLT:
    return mirrored ? RM_FACT_GT : RM_FACT_LT;
  case RISCV_OP_BGE:
    return mirrored ? RM_FACT_LE : RM_FACT_GE;
  case RISCV_OP_BLTU:
    return mirrored ? RM_FACT_OTHER : RM_FACT_LTU;
  default:
    return mirrored ? RM_FACT_LEU : RM_FACT_OTHER;
  }
}

static RmRange rm_fact_refine(RmRange r, RmFactRel rel, RmRange o) {
  switch (rel) {
  case RM_FACT_EQ:
    return rm_fact_cut(r, o.lo, o.hi);
  case RM_FACT_LT:
    return o.hi > INT64_MIN ? rm_fact_cut(r, INT64_MIN, o.hi - 1) : r;
  case RM_FACT_LE:
    return rm_fact_cut(r, INT64_MIN, o.hi);
  case RM_FACT_GT:
    return o.lo < INT64_MAX ? rm_fact_cut(r, o.lo + 1, INT64_MAX) : r;
  case RM_FACT_GE:
    return rm_fact_cut(r, o.lo, INT64_MAX);
  case RM_FACT_LTU:
    return o.lo >= 0 && o.hi > 0 ? rm_fact_cut(r, 0, o.hi - 1) : r;
  case RM_FACT_LEU:
    return o.lo >= 0 ? rm_fact_cut(r, 0, o.hi) : r;
  default:
    return r;
  }
}

static RmRange rm_fact_through(const RmFacts *f, int reg, int pred, int to,
                               RmRange r, int depth) {
  const RmInst *t = &f->m->code[f->g.b.last[pred]];
  int taken;
  RiscvOp op;
  RmRange o;
  if (!rm_fact_edge(f, pred, to, &taken) || (t->rs1 != reg && t->rs2 != reg) ||
      t->rs1 == t->rs2) {
    return r;
  }
  op = taken ? (RiscvOp)t->op : rm_invert((RiscvOp)t->op);
  o = rm_fact_range(f, t->rs1 == reg ? t->rs2 : t->rs1, pred,
                    f->g.b.last[pred] + 1, -1, depth);
  return rm_fact_refine(r, rm_fact_rel(op, t->rs2 == reg), o);
}

static RmRange rm_fact_range(const RmFacts *f, int reg, int block, int at,
                             int via, int depth) {
  int first = f->g.b.first[block];
  int pred;
  int i;
  if (reg == RISCV_ZERO) {
    return rm_fact_span(0, 0);
  }
  for (i = at - 1; i >= first; i--) {
    if (rm_fact_defines(&f->m->code[i], reg)) {
      return rm_fact_def(f, i, depth);
    }
  }
  pred = depth > 0 ? rm_fact_pred(f, block, via) : -1;
  if (pred >= 0) {
    RmRange r = rm_fact_range(f, reg, pred, f->g.b.last[pred] + 1, -1,
                              depth - 1);
    return rm_fact_through(f, reg, pred, block, r, depth - 1);
  }
  if (rm_is_vreg(reg) && f->single[reg - RM_VREG0] >= 0) {
    return rm_fact_def(f, f->single[reg - RM_VREG0], depth - 1);
  }
  return rm_fact_full();
}

static int rm_rel_bits(RiscvOp op, int *u) {
  *u = op == RISCV_OP_BLTU || op == RISCV_OP_BGEU;
  switch (op) {
  case RISCV_OP_BEQ:
    return RM_REL_EQ;
  case RISCV_OP_BNE:
    return RM_REL_LT | RM_REL_GT;
  case RISCV_OP_BLT:
  case RISCV_OP_BLTU:
    return RM_REL_LT;
  default:
    return RM_REL_EQ | RM_REL_GT;
  }
}

static int rm_rel_mirror(int bits) {
  return (bits & RM_REL_EQ) | ((bits & RM_REL_LT) ? RM_REL_GT : 0) |
         ((bits & RM_REL_GT) ? RM_REL_LT : 0);
}

static RmRel rm_rel_all(void) {
  RmRel r;
  r.s = RM_REL_ALL;
  r.u = RM_REL_ALL;
  return r;
}

static RmRel rm_rel_meet(RmRel a, RmRel b) {
  a.s &= b.s;
  a.u &= b.u;
  if (!(a.s & RM_REL_EQ) || !(a.u & RM_REL_EQ)) {
    a.s &= ~RM_REL_EQ;
    a.u &= ~RM_REL_EQ;
  }
  if (a.s == RM_REL_EQ || a.u == RM_REL_EQ) {
    a.s = RM_REL_EQ;
    a.u = RM_REL_EQ;
  }
  return a;
}

static RmRel rm_rel_branch(const RmInst *t, int taken, int a, int b) {
  RmRel r = rm_rel_all();
  RiscvOp op = taken ? (RiscvOp)t->op : rm_invert((RiscvOp)t->op);
  int u;
  int bits = rm_rel_bits(op, &u);
  if (t->rs1 == b && t->rs2 == a) {
    bits = rm_rel_mirror(bits);
  } else if (t->rs1 != a || t->rs2 != b) {
    return r;
  }
  if (u) {
    r.u = bits;
  } else {
    r.s = bits;
  }
  if (op == RISCV_OP_BEQ || op == RISCV_OP_BNE) {
    r.u = bits;
  }
  return r;
}

static RmRel rm_fact_pair(const RmFacts *f, int a, int b, int block, int at,
                          int via, int depth) {
  int first = f->g.b.first[block];
  int pred;
  int taken;
  int i;
  RmRel r;
  for (i = at - 1; i >= first; i--) {
    if (rm_fact_defines(&f->m->code[i], a) ||
        rm_fact_defines(&f->m->code[i], b)) {
      return rm_rel_all();
    }
  }
  pred = depth > 0 ? rm_fact_pred(f, block, via) : -1;
  if (pred < 0) {
    return rm_rel_all();
  }
  r = rm_fact_pair(f, a, b, pred, f->g.b.last[pred] + 1, -1, depth - 1);
  if (rm_fact_edge(f, pred, block, &taken)) {
    r = rm_rel_meet(r, rm_rel_branch(&f->m->code[f->g.b.last[pred]], taken,
                                     a, b));
  }
  return r;
}

static int rm_rel_signed(RmRange a, RmRange b) {
  int bits = 0;
  if (a.lo < b.hi) {
    bits |= RM_REL_LT;
  }
  if ((a.lo > b.lo ? a.lo : b.lo) <= (a.hi < b.hi ? a.hi : b.hi)) {
    bits |= RM_REL_EQ;
  }
  if (a.hi > b.lo) {
    bits |= RM_REL_GT;
  }
  return bits;
}

static RmRel rm_rel_ranges(const RmFacts *f, int i, int via) {
  const RmInst *in = &f->m->code[i];
  int block = f->g.b.block_of[i];
  RmRange a = rm_fact_range(f, in->rs1, block, i, via, RM_FACT_DEPTH);
  RmRange b = rm_fact_range(f, in->rs2, block, i, via, RM_FACT_DEPTH);
  RmRel r = rm_rel_all();
  r.s = rm_rel_signed(a, b);
  if (a.lo >= 0 && b.lo >= 0) {
    r.u = r.s;
  }
  return r;
}

typedef struct {
  const RmInst *root;
  int64_t offset;
} RmFactBase;

static int rm_fact_reach(const RmFacts *f, int reg, int block, int at,
                         int via, int depth) {
  int first = f->g.b.first[block];
  int pred;
  int i;
  for (i = at - 1; i >= first; i--) {
    if (rm_fact_defines(&f->m->code[i], reg)) {
      return i;
    }
  }
  pred = depth > 0 ? rm_fact_pred(f, block, via) : -1;
  if (pred >= 0) {
    return rm_fact_reach(f, reg, pred, f->g.b.last[pred] + 1, -1, depth - 1);
  }
  return rm_is_vreg(reg) ? f->single[reg - RM_VREG0] : -1;
}

static int rm_fact_base(const RmFacts *f, int reg, int block, int at, int via,
                        int depth, RmFactBase *b) {
  int d = depth > 0 ? rm_fact_reach(f, reg, block, at, via, depth) : -1;
  const RmInst *in = d >= 0 ? &f->m->code[d] : NULL;
  if (!in) {
    return 0;
  }
  if (in->kind == RM_FRAME || in->kind == RM_SYM) {
    b->root = in;
    b->offset = in->imm;
    return 1;
  }
  if ((in->kind == RM_MV && !(in->flags & RM_F_ARRIVES)) ||
      (in->kind == RM_OP && in->op == RISCV_OP_ADDI)) {
    if (!rm_fact_base(f, in->rs1, f->g.b.block_of[d], d, -1, depth - 1, b)) {
      return 0;
    }
    b->offset += in->kind == RM_OP ? in->imm : 0;
    return b->offset > -RM_FACT_BOUND && b->offset < RM_FACT_BOUND;
  }
  return 0;
}

static int rm_fact_same_root(const RmInst *a, const RmInst *b) {
  if (a->kind != b->kind) {
    return 0;
  }
  if (a->kind == RM_FRAME) {
    return a->obj == b->obj;
  }
  return a->sym && b->sym && strcmp(a->sym, b->sym) == 0;
}

static RmRel rm_rel_bases(const RmFacts *f, int i, int via) {
  const RmInst *in = &f->m->code[i];
  int block = f->g.b.block_of[i];
  RmFactBase a;
  RmFactBase b;
  RmRel r = rm_rel_all();
  if (!rm_fact_base(f, in->rs1, block, i, via, RM_FACT_DEPTH, &a) ||
      !rm_fact_base(f, in->rs2, block, i, via, RM_FACT_DEPTH, &b) ||
      !rm_fact_same_root(a.root, b.root)) {
    return r;
  }
  if (a.offset == b.offset) {
    r.s = RM_REL_EQ;
    r.u = RM_REL_EQ;
    return r;
  }
  r.s = RM_REL_LT | RM_REL_GT;
  r.u = r.s;
  return r;
}

static int rm_rel_unsigned(uint64_t alo, uint64_t ahi, uint64_t blo,
                           uint64_t bhi) {
  int bits = 0;
  if (alo < bhi) {
    bits |= RM_REL_LT;
  }
  if ((alo > blo ? alo : blo) <= (ahi < bhi ? ahi : bhi)) {
    bits |= RM_REL_EQ;
  }
  if (ahi > blo) {
    bits |= RM_REL_GT;
  }
  return bits;
}

static int rm_rel_sign(RmKb a, int w, int64_t *lo, int64_t *hi) {
  uint64_t sign = (uint64_t)1 << (w - 1);
  uint64_t m = rm_kb_mask(w);
  uint64_t l = a.one & m;
  uint64_t h = ~a.zero & m;
  if (!((a.zero | a.one) & sign)) {
    return 0;
  }
  if (a.one & sign) {
    l |= ~m;
    h |= ~m;
  }
  *lo = (int64_t)l;
  *hi = (int64_t)h;
  return 1;
}

static RmRel rm_rel_known(const RmFacts *f, int i, int via) {
  const RmInst *in = &f->m->code[i];
  RmKbCtx c;
  RmKb a;
  RmKb b;
  RmRel r = rm_rel_all();
  int w = f->m->xlen;
  uint64_t m = rm_kb_mask(w);
  RmRange sa;
  RmRange sb;
  if (!f->bits) {
    return r;
  }
  c.m = f->m;
  c.g = &f->g;
  c.global = f->bits;
  a = rm_kb_at(&c, in->rs1, i, via);
  b = rm_kb_at(&c, in->rs2, i, via);
  r.u = rm_rel_unsigned(a.one & m, ~a.zero & m, b.one & m, ~b.zero & m);
  if (rm_kb_clash(a, b, w)) {
    r.u &= ~RM_REL_EQ;
  }
  if (rm_rel_sign(a, w, &sa.lo, &sa.hi) && rm_rel_sign(b, w, &sb.lo, &sb.hi)) {
    r.s = rm_rel_signed(sa, sb);
  }
  if (!(r.u & RM_REL_EQ)) {
    r.s &= ~RM_REL_EQ;
  }
  return r;
}

int rm_fact_decide(const RmFacts *f, int i, int via) {
  const RmInst *in = &f->m->code[i];
  RmRel r;
  int u;
  int set;
  int known;
  if (in->kind != RM_BRANCH || (in->flags & (RM_F_TABLE | RM_F_DEAD))) {
    return -1;
  }
  if (in->rs1 == in->rs2) {
    r.s = RM_REL_EQ;
    r.u = RM_REL_EQ;
  } else {
    r = rm_rel_meet(rm_rel_ranges(f, i, via),
                    rm_fact_pair(f, in->rs1, in->rs2, f->g.b.block_of[i], i,
                                 via, RM_FACT_DEPTH));
    r = rm_rel_meet(r, rm_rel_bases(f, i, via));
    r = rm_rel_meet(r, rm_rel_known(f, i, via));
  }
  set = rm_rel_bits((RiscvOp)in->op, &u);
  known = u ? r.u : r.s;
  if (known && (known & ~set) == 0) {
    return 1;
  }
  return known && (known & set) == 0 ? 0 : -1;
}

static int rm_thread_sweep(RmFunc *m, const RmFacts *f) {
  int changed = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    int d = rm_fact_decide(f, i, -1);
    if (d < 0 && in->kind == RM_BRANCH && !(in->flags & RM_F_TABLE) &&
        i + 1 < m->count && m->code[i + 1].kind == RM_JUMP &&
        m->code[i + 1].obj == in->obj) {
      d = 0;
    }
    if (d == 1) {
      rm_fill(in, RM_JUMP, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
              in->obj);
    } else if (d == 0) {
      in->flags |= RM_F_DEAD;
    }
    changed |= d >= 0;
  }
  return changed;
}

static int rm_thread_enters(const RmCfg *g, int from, int to) {
  int l = to >= 0 ? g->block_loop[to] : -1;
  if (to < 0) {
    return 0;
  }
  while (l >= 0) {
    if (!rm_cfg_in_loop(g, l, from) && g->loop_head[l] != to) {
      return 0;
    }
    l = g->loop_parent[l];
  }
  return 1;
}

static int rm_thread_head(const RmCfg *g, int block) {
  int p;
  for (p = g->pred_start[block]; p < g->pred_start[block + 1]; p++) {
    if (rm_cfg_dominates(g, block, g->pred_list[p])) {
      return 1;
    }
  }
  return 0;
}

static int rm_thread_prefix(const RmFunc *m, int first, int at) {
  int n = 0;
  int i;
  for (i = first; i < at; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL) {
      continue;
    }
    if (in->kind == RM_CALL || in->kind == RM_ENTRY || in->kind == RM_TABLE ||
        (in->flags & (RM_F_TABLE | RM_F_VOLATILE))) {
      return -1;
    }
    n++;
  }
  return n;
}

typedef struct {
  int at;
  int pred;
  int taken;
  int target;
  int explicit_edge;
  int copies;
} RmThreadPlan;

static int rm_thread_target(const RmFunc *m, const RmCfg *g, int at,
                            int taken) {
  if (taken) {
    return g->b.label_block[m->code[at].obj];
  }
  return g->b.succ[g->b.block_of[at]][1];
}

static int rm_thread_edge_kind(const RmFunc *m, const RmCfg *g, int p, int x) {
  const RmInst *t = &m->code[g->b.last[p]];
  int by_label = (t->kind == RM_JUMP || t->kind == RM_BRANCH) &&
                 !(t->flags & RM_F_TABLE) && g->b.label_block[t->obj] == x;
  int by_fall = t->kind != RM_JUMP && t->kind != RM_RET &&
                t->kind != RM_TABLE && p + 1 == x;
  if (by_label == by_fall) {
    return -1;
  }
  return by_label;
}

static int rm_thread_wanted(const RmFunc *m, const RmFacts *f,
                            RmThreadPlan *pl) {
  const RmCfg *g = &f->g;
  int x = g->b.block_of[pl->at];
  int to;
  pl->explicit_edge = rm_thread_edge_kind(m, g, pl->pred, x);
  pl->copies = rm_thread_prefix(m, g->b.first[x], pl->at);
  if (pl->explicit_edge < 0 || pl->copies < 0 || pl->pred == x) {
    return 0;
  }
  if ((pl->copies > 0 || !pl->explicit_edge) &&
      (!pl->taken || pl->copies > RM_THREAD_COPY ||
       rm_objective() == RM_OBJECTIVE_SIZE)) {
    return 0;
  }
  to = rm_thread_target(m, g, pl->at, pl->taken);
  return to != x && rm_thread_enters(g, pl->pred, to);
}

static int rm_thread_calls_in_loop(const RmFunc *m, const RmCfg *g, int x) {
  int l = g->block_loop[x];
  int i;
  for (i = 0; l >= 0 && i < m->count; i++) {
    int b = g->b.block_of[i];
    if (m->code[i].kind == RM_CALL && b >= 0 && rm_cfg_in_loop(g, l, b)) {
      return 1;
    }
  }
  return 0;
}

static int rm_thread_share(const RmFunc *m, const RmCfg *g, int x, int pred,
                           int64_t part) {
  int64_t *freq = malloc(((size_t)g->b.count + 1) * sizeof(int64_t));
  int64_t edge;
  int hot;
  if (!freq) {
    return 0;
  }
  rm_block_frequencies(m, g, freq);
  edge = rm_edge_frequency(m, g, freq, pred, x);
  hot = edge > 0 && edge * part >= freq[x];
  free(freq);
  return hot;
}

static int rm_thread_pays(const RmFunc *m, const RmFacts *f, int x, int head,
                          const RmThreadPlan *pl) {
  const RmCfg *g = &f->g;
  RmFacts plain;
  if (head) {
    if (rm_objective() == RM_OBJECTIVE_SIZE || !f->bits ||
        rm_thread_calls_in_loop(m, g, x)) {
      return 0;
    }
    return (pl->copies == 0 && pl->explicit_edge) ||
           rm_thread_share(m, g, x, pl->pred, RM_THREAD_HOT);
  }
  if (pl->copies == 0 || rm_objective() != RM_OBJECTIVE_SPEED || !f->bits) {
    return 1;
  }
  plain = *f;
  plain.bits = NULL;
  return rm_fact_decide(&plain, pl->at, pl->pred) >= 0 ||
         rm_thread_share(m, g, x, pl->pred, 2);
}

static int rm_thread_find(const RmFunc *m, const RmFacts *f,
                          RmThreadPlan *pl) {
  const RmCfg *g = &f->g;
  int i;
  for (i = 0; i < m->count; i++) {
    int x = g->b.block_of[i];
    int p;
    int head;
    if (m->code[i].kind != RM_BRANCH || rm_cfg_pred_count(g, x) < 2) {
      continue;
    }
    head = rm_thread_head(g, x);
    for (p = g->pred_start[x]; p < g->pred_start[x + 1]; p++) {
      int d;
      if (head && !rm_cfg_dominates(g, x, g->pred_list[p])) {
        continue;
      }
      d = rm_fact_decide(f, i, g->pred_list[p]);
      pl->at = i;
      pl->pred = g->pred_list[p];
      pl->taken = d;
      if (d >= 0 && rm_thread_wanted(m, f, pl) &&
          rm_thread_pays(m, f, x, head, pl)) {
        return 1;
      }
    }
  }
  return 0;
}

static int rm_thread_label(RmFunc *m, int at, int *inserted) {
  RmInst label;
  *inserted = 0;
  if (at < m->count && m->code[at].kind == RM_LABEL) {
    return m->code[at].obj;
  }
  rm_fill(&label, RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
          rm_label(m));
  *inserted = 1;
  return rm_insert(m, at, &label) ? label.obj : -1;
}

static int rm_thread_copy(RmFunc *m, int from, int to, int at, int target) {
  RmInst body[RM_THREAD_COPY + 1];
  int n = 0;
  int k;
  int i;
  for (i = from; i < to && n < RM_THREAD_COPY; i++) {
    if (m->code[i].kind != RM_LABEL) {
      body[n++] = m->code[i];
    }
  }
  rm_fill(&body[n++], RM_JUMP, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
          target);
  for (k = 0; k < n; k++) {
    if (!rm_insert(m, at + k, &body[k])) {
      return 0;
    }
  }
  return 1;
}

static int rm_thread_apply(RmFunc *m, const RmFacts *f,
                           const RmThreadPlan *pl) {
  const RmCfg *g = &f->g;
  int x = g->b.block_of[pl->at];
  int first = g->b.first[x];
  int last = g->b.last[pl->pred];
  int inserted = 0;
  int target = pl->taken ? m->code[pl->at].obj
                         : rm_thread_label(m, pl->at + 1, &inserted);
  int fresh;
  if (target < 0) {
    return 0;
  }
  if (inserted && last > pl->at) {
    last++;
  }
  if (pl->copies == 0 && pl->explicit_edge) {
    m->code[last].obj = target;
    return 1;
  }
  if (!pl->explicit_edge) {
    return rm_thread_copy(m, first, pl->at, first, target);
  }
  fresh = rm_label(m);
  m->code[last].obj = fresh;
  if (!rm_push(m, RM_LABEL)) {
    return 0;
  }
  m->code[m->count - 1].obj = fresh;
  return rm_thread_copy(m, first, pl->at, m->count, target);
}

static int rm_thread_round(RmFunc *m, int *changed) {
  RmFacts *f = rm_facts_build(m);
  RmThreadPlan pl;
  int found;
  if (!f) {
    return 0;
  }
  if (rm_thread_sweep(m, f)) {
    *changed = 1;
    rm_facts_free(f);
    rm_compact(m);
    return 1;
  }
  memset(&pl, 0, sizeof(pl));
  found = rm_thread_find(m, f, &pl);
  if (found && rm_thread_apply(m, f, &pl)) {
    *changed = 1;
  } else {
    found = 0;
  }
  rm_facts_free(f);
  return found;
}

int rm_thread_branches(RmFunc *m) {
  int changed = 0;
  int round;
  const RmInst *last = m->count > 0 ? &m->code[m->count - 1] : NULL;
  int i;
  if (!last || (last->kind != RM_RET && last->kind != RM_JUMP)) {
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_TABLE) {
      return 0;
    }
  }
  for (round = 0; round < RM_THREAD_ROUNDS && !m->failed; round++) {
    rm_work(m, m->count);
    if (m->exhausted || !rm_thread_round(m, &changed)) {
      break;
    }
  }
  if (changed) {
    rm_simplify_jumps(m);
    rm_drop_unreachable(m);
  }
  return changed;
}
