#include "codegen/binary/riscv_mir_opt.h"

#include "codegen/binary/riscv_core.h"
#include "codegen/binary/riscv_facts.h"

#include <stdlib.h>
#include <string.h>

#define RM_ST_CANDS 24
#define RM_ST_ENV 24
#define RM_ST_BLOCKS 16
#define RM_ST_COPY 48
#define RM_ST_VISITS 256
#define RM_ST_GROUPS 48
#define RM_ST_EDGES 64
#define RM_ST_SHARED 64
#define RM_ST_SCAN 64
#define RM_ST_BATCH 32
#define RM_ST_SMALL 4

enum { RM_ST_TOP = 0, RM_ST_CONST, RM_ST_BOTTOM };

enum {
  RM_ST_FALL = 0,
  RM_ST_JUMP,
  RM_ST_DECIDED,
  RM_ST_FOLLOW_TAKEN,
  RM_ST_FOLLOW_FALL,
  RM_ST_LOCAL
};

typedef struct {
  const unsigned char *fixed;
  const int64_t *fixval;
  int nfixed;
} RmStFixed;

typedef struct {
  int reg[RM_ST_ENV];
  int64_t val[RM_ST_ENV];
  unsigned char seed[RM_ST_ENV];
  int n;
  const RmStFixed *fixed;
} RmEnv;

typedef struct {
  int block[RM_ST_BLOCKS];
  unsigned char mode[RM_ST_BLOCKS];
  int n;
  int copies;
  int decided;
  int heads;
  int end;
} RmPath;

typedef struct {
  int tlabel;
  RmEnv env;
  int flabel;
} RmShared;

typedef struct {
  unsigned char *copy;
  int cap;
  int64_t bound;
  int rejected;
  int repeats;
} RmStPass;

typedef struct {
  const RmFunc *m;
  RmCfg g;
  unsigned char *block_copy;
  unsigned char *block_head;
  int ncand;
  int cand[RM_ST_CANDS];
  unsigned char *kind;
  int64_t *val;
  unsigned char *fixed;
  int64_t *fixval;
  RmStFixed fix;
  unsigned char *xkind;
  int64_t *xval;
  signed char *rslot;
  int64_t *rval;
  int repeats;
} RmStates;

typedef struct {
  const RmStates *s;
  RmPath cur;
  RmPath best;
  int visits;
  int start;
} RmSearch;

typedef struct {
  RmShared shared[RM_ST_SHARED];
  int nshared;
  int first_label;
  RmStPass *pass;
} RmStCtx;

static int64_t rm_st_wrap(int xlen, int64_t v) {
  return xlen == 32 ? (int64_t)(int32_t)v : v;
}

static int rm_st_find(const RmEnv *e, int reg) {
  int k;
  for (k = 0; k < e->n; k++) {
    if (e->reg[k] == reg) {
      return k;
    }
  }
  return -1;
}

static int rm_st_fixed(const RmStFixed *f, int reg, int64_t *v) {
  int at = reg - RM_VREG0;
  if (reg == RISCV_ZERO) {
    *v = 0;
    return 1;
  }
  if (!f || !rm_is_vreg(reg) || at >= f->nfixed || f->fixed[at] != 1) {
    return 0;
  }
  *v = f->fixval[at];
  return 1;
}

static int rm_st_known(const RmEnv *e, int reg, int64_t *v) {
  int k = rm_st_find(e, reg);
  if (k < 0) {
    return rm_st_fixed(e->fixed, reg, v);
  }
  *v = e->val[k];
  return 1;
}

static void rm_st_forget(RmEnv *e, int reg) {
  int k = rm_st_find(e, reg);
  if (k >= 0) {
    e->n--;
    e->reg[k] = e->reg[e->n];
    e->val[k] = e->val[e->n];
    e->seed[k] = e->seed[e->n];
  }
}

static void rm_st_put(RmEnv *e, int reg, int64_t v, int seed) {
  rm_st_forget(e, reg);
  if (e->n < RM_ST_ENV && rm_is_vreg(reg)) {
    e->reg[e->n] = reg;
    e->val[e->n] = v;
    e->seed[e->n] = (unsigned char)seed;
    e->n++;
  }
}

static int rm_st_seeded(const RmEnv *e, int reg) {
  int k = rm_st_find(e, reg);
  return k >= 0 && e->seed[k];
}

static int rm_st_less(int xlen, int64_t a, int64_t b, int u) {
  if (!u) {
    return rm_st_wrap(xlen, a) < rm_st_wrap(xlen, b);
  }
  if (xlen == 32) {
    return (uint32_t)a < (uint32_t)b;
  }
  return (uint64_t)a < (uint64_t)b;
}

static int rm_st_eval_op(int xlen, const RmInst *in, int64_t a, int64_t *out) {
  switch ((RiscvOp)in->op) {
  case RISCV_OP_ADDI:
    *out = rm_st_wrap(xlen, (int64_t)((uint64_t)a + (uint64_t)in->imm));
    return 1;
  case RISCV_OP_ADDIW:
    *out = (int64_t)(int32_t)(uint32_t)((uint64_t)a + (uint64_t)in->imm);
    return 1;
  case RISCV_OP_XORI:
    *out = rm_st_wrap(xlen, a ^ in->imm);
    return 1;
  case RISCV_OP_ORI:
    *out = rm_st_wrap(xlen, a | in->imm);
    return 1;
  case RISCV_OP_ANDI:
    *out = rm_st_wrap(xlen, a & in->imm);
    return 1;
  case RISCV_OP_SLTIU:
    *out = rm_st_less(xlen, a, in->imm, 1);
    return 1;
  case RISCV_OP_SLTI:
    *out = rm_st_less(xlen, a, in->imm, 0);
    return 1;
  default:
    return 0;
  }
}

static int rm_st_eval(int xlen, const RmEnv *e, const RmInst *in,
                      int64_t *out) {
  int64_t a;
  if (in->kind == RM_LI) {
    *out = rm_st_wrap(xlen, in->imm);
    return 1;
  }
  if (in->kind == RM_MV && !(in->flags & RM_F_ARRIVES)) {
    return rm_st_known(e, in->rs1, out);
  }
  if (in->kind != RM_OP || in->rs2 != RM_NONE || !rm_st_known(e, in->rs1, &a)) {
    return 0;
  }
  return rm_st_eval_op(xlen, in, a, out);
}

static void rm_st_step(int xlen, RmEnv *e, const RmInst *in) {
  int regs[40];
  int64_t v = 0;
  int known = rm_st_eval(xlen, e, in, &v);
  int seed = in->kind != RM_LI && rm_st_seeded(e, in->rs1);
  int n = rm_defs(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    rm_st_forget(e, regs[k]);
  }
  if (known && n == 1 && regs[0] == in->rd) {
    rm_st_put(e, in->rd, v, seed);
  }
}

static int rm_st_decide(int xlen, const RmEnv *e, const RmInst *in) {
  int64_t a;
  int64_t b;
  if (!rm_st_known(e, in->rs1, &a) || !rm_st_known(e, in->rs2, &b)) {
    return -1;
  }
  switch ((RiscvOp)in->op) {
  case RISCV_OP_BEQ:
    return rm_st_wrap(xlen, a) == rm_st_wrap(xlen, b);
  case RISCV_OP_BNE:
    return rm_st_wrap(xlen, a) != rm_st_wrap(xlen, b);
  case RISCV_OP_BLT:
    return rm_st_less(xlen, a, b, 0);
  case RISCV_OP_BGE:
    return !rm_st_less(xlen, a, b, 0);
  case RISCV_OP_BLTU:
    return rm_st_less(xlen, a, b, 1);
  case RISCV_OP_BGEU:
    return !rm_st_less(xlen, a, b, 1);
  default:
    return -1;
  }
}

static int rm_st_plain_branch(const RmInst *in) {
  return in->kind == RM_BRANCH &&
         !(in->flags & (RM_F_TABLE | RM_F_DEAD | RM_F_ASM));
}

static int rm_st_local_const(const RmFunc *m, const RmStFixed *f, int first,
                             int at, int reg, int64_t *v) {
  int i;
  if (rm_st_fixed(f, reg, v)) {
    return 1;
  }
  for (i = at - 1; i >= first; i--) {
    int regs[40];
    int n = rm_defs(&m->code[i], regs);
    int k;
    for (k = 0; k < n; k++) {
      if (regs[k] == reg) {
        *v = rm_st_wrap(m->xlen, m->code[i].imm);
        return m->code[i].kind == RM_LI && n == 1;
      }
    }
  }
  return 0;
}

static int rm_st_compared(const RmStates *s, int at, int reg, int64_t *v) {
  const RmFunc *m = s->m;
  const RmInst *in = &m->code[at];
  int first = s->g.b.first[s->g.b.block_of[at]];
  int other;
  if (!rm_st_plain_branch(in) || in->rs1 == in->rs2 ||
      (in->rs1 != reg && in->rs2 != reg)) {
    return 0;
  }
  other = in->rs1 == reg ? in->rs2 : in->rs1;
  return rm_st_local_const(m, &s->fix, first, at, other, v);
}

static int rm_st_is_cand(const RmStates *s, int reg);

static void rm_st_add_cand(RmStates *s, int reg) {
  int64_t v;
  if (!rm_is_vreg(reg) || s->ncand >= RM_ST_CANDS || rm_st_is_cand(s, reg) ||
      rm_st_fixed(&s->fix, reg, &v)) {
    return;
  }
  s->cand[s->ncand++] = reg;
}

static int rm_st_is_cand(const RmStates *s, int reg) {
  int k;
  for (k = 0; k < s->ncand; k++) {
    if (s->cand[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_st_feeds(const RmInst *in) {
  int64_t v;
  RmInst probe = *in;
  if (in->kind == RM_MV) {
    return !(in->flags & RM_F_ARRIVES);
  }
  if (in->kind != RM_OP || in->rs2 != RM_NONE) {
    return 0;
  }
  return rm_st_eval_op(64, &probe, 0, &v);
}

static void rm_st_sources(RmStates *s) {
  const RmFunc *m = s->m;
  int i;
  for (i = 0; i < m->count && s->ncand < RM_ST_CANDS; i++) {
    const RmInst *in = &m->code[i];
    if (rm_st_feeds(in) && rm_st_is_cand(s, in->rd)) {
      rm_st_add_cand(s, in->rs1);
    }
  }
}

static void rm_st_candidates(RmStates *s) {
  const RmFunc *m = s->m;
  int i;
  for (i = 0; i < m->count && s->ncand < RM_ST_CANDS; i++) {
    int64_t v;
    if (rm_st_compared(s, i, m->code[i].rs1, &v)) {
      rm_st_add_cand(s, m->code[i].rs1);
    }
    if (rm_st_compared(s, i, m->code[i].rs2, &v)) {
      rm_st_add_cand(s, m->code[i].rs2);
    }
  }
  rm_st_sources(s);
  rm_st_sources(s);
}

static void rm_st_meet(unsigned char *kind, int64_t *val, int k2, int64_t v2) {
  if (k2 == RM_ST_TOP || *kind == RM_ST_BOTTOM) {
    return;
  }
  if (*kind == RM_ST_TOP) {
    *kind = (unsigned char)k2;
    *val = v2;
    return;
  }
  if (k2 == RM_ST_BOTTOM || *val != v2) {
    *kind = RM_ST_BOTTOM;
  }
}

static int rm_st_edge_value(const RmStates *s, int c, int from, int slot,
                            int64_t *v) {
  size_t at = (size_t)c * (size_t)s->g.b.count + (size_t)from;
  int kind = s->kind[at];
  *v = s->val[at];
  if (s->xkind[at] != RM_ST_TOP) {
    kind = s->xkind[at];
    *v = s->xval[at];
  }
  if (s->rslot[at] == slot) {
    kind = RM_ST_CONST;
    *v = s->rval[at];
  }
  return kind;
}

static int rm_st_cand_index(const RmStates *s, int reg) {
  int k;
  for (k = 0; k < s->ncand; k++) {
    if (s->cand[k] == reg) {
      return k;
    }
  }
  return -1;
}

static void rm_st_transfer_inst(RmStates *s, int b, const RmInst *in) {
  int regs[40];
  int n = rm_defs(in, regs);
  int j;
  for (j = 0; j < n; j++) {
    int c = rm_is_vreg(regs[j]) ? rm_st_cand_index(s, regs[j]) : -1;
    size_t at = (size_t)c * (size_t)s->g.b.count + (size_t)b;
    if (c < 0) {
      continue;
    }
    s->xkind[at] = in->kind == RM_LI && n == 1 ? RM_ST_CONST : RM_ST_BOTTOM;
    s->xval[at] = rm_st_wrap(s->m->xlen, in->imm);
  }
}

static void rm_st_transfer_branch(RmStates *s, int b) {
  int last = s->g.b.last[b];
  const RmInst *t = &s->m->code[last];
  int c;
  if (!rm_st_plain_branch(t) || s->g.b.succ[b][0] == s->g.b.succ[b][1] ||
      (t->op != RISCV_OP_BEQ && t->op != RISCV_OP_BNE)) {
    return;
  }
  for (c = 0; c < s->ncand; c++) {
    size_t at = (size_t)c * (size_t)s->g.b.count + (size_t)b;
    int64_t k;
    if (rm_st_compared(s, last, s->cand[c], &k)) {
      s->rslot[at] = (signed char)(t->op == RISCV_OP_BEQ ? 0 : 1);
      s->rval[at] = k;
    }
  }
}

static int rm_st_transfers(RmStates *s) {
  size_t n = (size_t)(s->ncand + 1) * (size_t)(s->g.b.count + 1);
  int b;
  s->xkind = calloc(n, 1);
  s->xval = calloc(n, sizeof(int64_t));
  s->rslot = malloc(n);
  s->rval = calloc(n, sizeof(int64_t));
  if (!s->xkind || !s->xval || !s->rslot || !s->rval) {
    return 0;
  }
  memset(s->rslot, -1, n);
  for (b = 0; b < s->g.b.count && s->ncand > 0; b++) {
    int i;
    for (i = s->g.b.first[b]; i <= s->g.b.last[b]; i++) {
      rm_st_transfer_inst(s, b, &s->m->code[i]);
    }
    rm_st_transfer_branch(s, b);
  }
  return 1;
}

static int rm_st_flow_round(RmStates *s, int c) {
  int nb = s->g.b.count;
  int changed = 0;
  int r;
  for (r = 0; r < s->g.reachable; r++) {
    int b = s->g.order[r];
    int slot;
    for (slot = 0; slot < 2; slot++) {
      int to = s->g.b.succ[b][slot];
      int64_t v;
      int k;
      unsigned char before;
      int64_t was;
      if (to < 0 || (slot == 1 && to == s->g.b.succ[b][0])) {
        continue;
      }
      k = rm_st_edge_value(s, c, b, slot, &v);
      before = s->kind[(size_t)c * nb + to];
      was = s->val[(size_t)c * nb + to];
      rm_st_meet(&s->kind[(size_t)c * nb + to], &s->val[(size_t)c * nb + to],
                 k, v);
      changed |= before != s->kind[(size_t)c * nb + to] ||
                 was != s->val[(size_t)c * nb + to];
    }
  }
  return changed;
}

static void rm_st_free(RmStates *s) {
  rm_cfg_free(&s->g);
  free(s->kind);
  free(s->val);
  free(s->fixed);
  free(s->fixval);
  free(s->block_copy);
  free(s->block_head);
  free(s->xkind);
  free(s->xval);
  free(s->rslot);
  free(s->rval);
}

static int rm_st_is_copy_label(const RmStPass *p, int label) {
  return p && label >= 0 && label < p->cap && p->copy[label];
}

static int rm_st_mark(RmStPass *p, int label) {
  if (label >= p->cap) {
    int cap = label * 2 + 64;
    unsigned char *grown = realloc(p->copy, (size_t)cap);
    if (!grown) {
      return 0;
    }
    memset(grown + p->cap, 0, (size_t)(cap - p->cap));
    p->copy = grown;
    p->cap = cap;
  }
  p->copy[label] = 1;
  return 1;
}

static int rm_st_shape(RmStates *s, const RmStPass *p) {
  int nb = s->g.b.count;
  int current = 0;
  int b;
  s->block_copy = calloc((size_t)nb + 1, 1);
  s->block_head = calloc((size_t)nb + 1, 1);
  if (!s->block_copy || !s->block_head) {
    return 0;
  }
  for (b = 0; b < nb; b++) {
    const RmInst *in = &s->m->code[s->g.b.first[b]];
    int k;
    if (in->kind == RM_LABEL) {
      current = rm_st_is_copy_label(p, in->obj);
    }
    s->block_copy[b] = (unsigned char)current;
    for (k = s->g.pred_start[b]; k < s->g.pred_start[b + 1]; k++) {
      if (rm_cfg_dominates(&s->g, b, s->g.pred_list[k])) {
        s->block_head[b] = 1;
      }
    }
  }
  return 1;
}

static void rm_st_note_fixed(RmStates *s, const RmInst *in) {
  int regs[40];
  int n = rm_defs(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    int at = regs[k] - RM_VREG0;
    int64_t v = rm_st_wrap(s->m->xlen, in->imm);
    if (!rm_is_vreg(regs[k]) || at >= s->fix.nfixed) {
      continue;
    }
    if (in->kind != RM_LI || n != 1 ||
        (s->fixed[at] == 1 && s->fixval[at] != v)) {
      s->fixed[at] = 2;
    } else if (s->fixed[at] == 0) {
      s->fixed[at] = 1;
      s->fixval[at] = v;
    }
  }
}

static int rm_st_fix_build(RmStates *s) {
  int n = s->m->nvreg - RM_VREG0 + 1;
  int i;
  s->fixed = calloc((size_t)n + 1, 1);
  s->fixval = calloc((size_t)n + 1, sizeof(int64_t));
  if (!s->fixed || !s->fixval) {
    return 0;
  }
  s->fix.fixed = s->fixed;
  s->fix.fixval = s->fixval;
  s->fix.nfixed = n;
  for (i = 0; i < s->m->count; i++) {
    rm_st_note_fixed(s, &s->m->code[i]);
  }
  return 1;
}

static int rm_st_build(RmStates *s, const RmFunc *m, const RmStPass *p) {
  int nb;
  int c;
  int round;
  memset(s, 0, sizeof(*s));
  s->m = m;
  s->repeats = p->repeats;
  if (!rm_cfg_build(m, &s->g)) {
    return 0;
  }
  if (!rm_st_fix_build(s) || !rm_st_shape(s, p)) {
    rm_st_free(s);
    return 0;
  }
  rm_st_candidates(s);
  nb = s->g.b.count;
  s->kind = calloc((size_t)(s->ncand + 1) * (size_t)(nb + 1), 1);
  s->val = calloc((size_t)(s->ncand + 1) * (size_t)(nb + 1), sizeof(int64_t));
  if (!s->kind || !s->val || !rm_st_transfers(s)) {
    rm_st_free(s);
    return 0;
  }
  for (c = 0; c < s->ncand; c++) {
    s->kind[(size_t)c * nb] = RM_ST_BOTTOM;
    for (round = 0; round < 3 * nb + 8 && rm_st_flow_round(s, c); round++) {
    }
  }
  return 1;
}

static void rm_st_edge_env(const RmStates *s, int from, int slot, RmEnv *e) {
  int c;
  e->n = 0;
  e->fixed = &s->fix;
  for (c = 0; c < s->ncand; c++) {
    int64_t v;
    if (rm_st_edge_value(s, c, from, slot, &v) == RM_ST_CONST) {
      rm_st_put(e, s->cand[c], v, 1);
    }
  }
}

static int rm_st_copyable(const RmInst *in) {
  if (in->kind == RM_CALL || in->kind == RM_ENTRY || in->kind == RM_TABLE ||
      in->kind == RM_RET) {
    return 0;
  }
  return !(in->flags & (RM_F_VOLATILE | RM_F_TABLE | RM_F_ASM |
                        RM_F_ASM_BLOCK | RM_F_ARRIVES));
}

static int rm_st_on_path(const RmPath *p, int block) {
  int k;
  for (k = 0; k < p->n; k++) {
    if (p->block[k] == block) {
      return 1;
    }
  }
  return 0;
}

static int rm_st_body(const RmStates *s, int block, RmEnv *e, int *copies) {
  const RmFunc *m = s->m;
  int last = s->g.b.last[block];
  int i;
  for (i = s->g.b.first[block]; i <= last; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL || (i == last && rm_ends_block(in))) {
      continue;
    }
    if (!rm_st_copyable(in)) {
      return 0;
    }
    rm_st_step(m->xlen, e, in);
    (*copies)++;
  }
  return 1;
}

static void rm_st_search(RmSearch *r, int block, RmEnv e);

static void rm_st_record(RmSearch *r, int end) {
  RmPath *c = &r->cur;
  if (end == r->start || end < 0) {
    return;
  }
  c->end = end;
  if (c->decided > r->best.decided ||
      (c->decided == r->best.decided && c->decided > 0 &&
       c->copies < r->best.copies)) {
    r->best = *c;
  }
}

static void rm_st_follow(RmSearch *r, int block, int mode, int next,
                         const RmEnv *e, int extra) {
  RmPath saved = r->cur;
  if (next < 0) {
    return;
  }
  r->cur.block[r->cur.n] = block;
  r->cur.mode[r->cur.n] = (unsigned char)mode;
  r->cur.n++;
  r->cur.copies += extra;
  if (mode == RM_ST_DECIDED) {
    r->cur.decided++;
    rm_st_record(r, next);
  }
  rm_st_search(r, next, *e);
  r->cur = saved;
}

static void rm_st_branch(RmSearch *r, int block, const RmEnv *e,
                         const RmInst *t) {
  const RmCfg *g = &r->s->g;
  int d;
  if (g->b.succ[block][0] == g->b.succ[block][1]) {
    rm_st_follow(r, block, RM_ST_FALL, g->b.succ[block][1], e, 0);
    return;
  }
  d = rm_st_decide(r->s->m->xlen, e, t);
  if (d >= 0) {
    int earned = rm_st_seeded(e, t->rs1) || rm_st_seeded(e, t->rs2);
    rm_st_follow(r, block, earned ? RM_ST_DECIDED : RM_ST_LOCAL,
                 g->b.succ[block][d ? 0 : 1], e, 0);
    return;
  }
  rm_st_follow(r, block, RM_ST_FOLLOW_TAKEN, g->b.succ[block][0], e, 1);
  rm_st_follow(r, block, RM_ST_FOLLOW_FALL, g->b.succ[block][1], e, 1);
}

static void rm_st_search(RmSearch *r, int block, RmEnv e) {
  const RmCfg *g = &r->s->g;
  const RmInst *t;
  if (block < 0 || r->visits++ >= RM_ST_VISITS || r->cur.n >= RM_ST_BLOCKS ||
      rm_st_on_path(&r->cur, block) || r->s->block_copy[block] ||
      (r->cur.n > 0 && block == r->start) ||
      (r->s->block_head[block] && r->cur.heads > 0)) {
    return;
  }
  r->cur.heads += r->s->block_head[block];
  if (!rm_st_body(r->s, block, &e, &r->cur.copies) ||
      r->cur.copies > RM_ST_COPY) {
    return;
  }
  t = &r->s->m->code[g->b.last[block]];
  if (t->kind == RM_JUMP && !(t->flags & RM_F_TABLE)) {
    rm_st_follow(r, block, RM_ST_JUMP, g->b.succ[block][0], &e, 0);
  } else if (rm_st_plain_branch(t)) {
    rm_st_branch(r, block, &e, t);
  } else if (!rm_ends_block(t)) {
    rm_st_follow(r, block, RM_ST_FALL, g->b.succ[block][0], &e, 0);
  }
}

static int rm_st_path(const RmStates *s, int start, const RmEnv *e,
                      RmPath *out) {
  RmSearch r;
  memset(&r, 0, sizeof(r));
  r.s = s;
  r.start = start;
  r.best.end = -1;
  rm_st_search(&r, start, *e);
  *out = r.best;
  return r.best.decided > 0 && r.best.end >= 0;
}

static int rm_st_edge_kind(const RmFunc *m, const RmCfg *g, int p, int x) {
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

static int rm_st_label_of(const RmFunc *m, const RmCfg *g, int block) {
  const RmInst *in = &m->code[g->b.first[block]];
  return in->kind == RM_LABEL ? in->obj : -1;
}

static int rm_st_need_label(RmFunc *m, const RmStates *s, RmStPass *pass,
                            int block, int *inserted) {
  RmInst label;
  if (rm_st_label_of(m, &s->g, block) >= 0) {
    return 1;
  }
  rm_fill(&label, RM_LABEL, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
          rm_label(m));
  *inserted = 1;
  if (s->block_copy[block] && !rm_st_mark(pass, label.obj)) {
    return 0;
  }
  return rm_insert(m, s->g.b.first[block], &label);
}

static int rm_st_labels(RmFunc *m, const RmStates *s, RmStPass *pass,
                        const RmPath *p, int *inserted) {
  const RmCfg *g = &s->g;
  int want[RM_ST_BLOCKS + 1];
  int n = 0;
  int k;
  for (k = 0; k < p->n; k++) {
    if (p->mode[k] == RM_ST_FOLLOW_TAKEN) {
      want[n++] = g->b.succ[p->block[k]][1];
    }
  }
  want[n++] = p->end;
  *inserted = 0;
  while (n > 0) {
    int top = 0;
    for (k = 1; k < n; k++) {
      top = want[k] > want[top] ? k : top;
    }
    if (!rm_st_need_label(m, s, pass, want[top], inserted)) {
      return 0;
    }
    for (k = 0; k < n; k++) {
      want[k] = want[k] == want[top] ? -1 : want[k];
    }
    for (k = 0; k < n; k++) {
      if (want[k] < 0) {
        want[k--] = want[--n];
      }
    }
  }
  return 1;
}

static int rm_st_emit(RmFunc *m, int kind, RiscvOp op, int obj) {
  RmInst *in = rm_push(m, (RmKind)kind);
  if (!in) {
    return 0;
  }
  rm_fill(in, (RmKind)kind, op, RM_NONE, RM_NONE, RM_NONE, 0, obj);
  return 1;
}

static int rm_st_copy_block(RmFunc *m, const RmCfg *g, int block, int mode) {
  int last = g->b.last[block];
  int i;
  for (i = g->b.first[block]; i <= last; i++) {
    RmInst in = m->code[i];
    RmInst *out;
    if (in.kind == RM_LABEL || (i == last && rm_ends_block(&in) &&
                                mode != RM_ST_FOLLOW_TAKEN &&
                                mode != RM_ST_FOLLOW_FALL)) {
      continue;
    }
    if (i == last && mode == RM_ST_FOLLOW_TAKEN) {
      in.op = (unsigned char)rm_invert((RiscvOp)in.op);
      in.obj = rm_st_label_of(m, g, g->b.succ[block][1]);
      in.flags &= (unsigned short)~RM_F_UNLIKELY;
    }
    out = rm_push(m, (RmKind)in.kind);
    if (!out) {
      return 0;
    }
    *out = in;
  }
  return 1;
}

static int rm_st_write(RmFunc *m, const RmCfg *g, const RmPath *p, int fresh) {
  int k;
  if (!rm_st_emit(m, RM_LABEL, RISCV_OP_INVALID, fresh)) {
    return 0;
  }
  for (k = 0; k < p->n; k++) {
    if (!rm_st_copy_block(m, g, p->block[k], p->mode[k])) {
      return 0;
    }
  }
  return rm_st_emit(m, RM_JUMP, RISCV_OP_INVALID, rm_st_label_of(m, g, p->end));
}

static int rm_st_redirect(RmFunc *m, const RmCfg *g, int from, int to,
                          int fresh) {
  int kind = rm_st_edge_kind(m, g, from, to);
  int last = g->b.last[from];
  RmInst jump;
  if (kind < 0) {
    return 0;
  }
  if (kind) {
    m->code[last].obj = fresh;
    return 1;
  }
  rm_fill(&jump, RM_JUMP, RISCV_OP_INVALID, RM_NONE, RM_NONE, RM_NONE, 0,
          fresh);
  return rm_insert(m, last + 1, &jump);
}

static int rm_st_same_env(const RmEnv *a, const RmEnv *b) {
  int k;
  if (a->n != b->n) {
    return 0;
  }
  for (k = 0; k < a->n; k++) {
    int64_t v;
    if (!rm_st_known(b, a->reg[k], &v) || v != a->val[k]) {
      return 0;
    }
  }
  return 1;
}

static int rm_st_shared(const RmStCtx *x, int tlabel, const RmEnv *e) {
  int k;
  for (k = 0; k < x->nshared; k++) {
    if (x->shared[k].tlabel == tlabel && rm_st_same_env(&x->shared[k].env, e)) {
      return x->shared[k].flabel;
    }
  }
  return -1;
}

static int rm_st_retreats(const RmCfg *g, unsigned char *state, int *stack,
                          int *child) {
  int depth = 0;
  stack[depth++] = 0;
  state[0] = 1;
  while (depth > 0) {
    int at = stack[depth - 1];
    int slot = child[at]++;
    int to = slot < 2 ? g->b.succ[at][slot] : -1;
    if (slot >= 2) {
      state[at] = 2;
      depth--;
      continue;
    }
    if (to < 0) {
      continue;
    }
    if (state[to] == 1 && !rm_cfg_dominates(g, to, at)) {
      return 1;
    }
    if (state[to] == 0) {
      state[to] = 1;
      stack[depth++] = to;
    }
  }
  return 0;
}

static int rm_st_reducible(const RmFunc *m) {
  RmCfg g;
  unsigned char *state;
  int *stack;
  int *child;
  int ok;
  if (!rm_cfg_build(m, &g)) {
    return 0;
  }
  state = calloc((size_t)g.b.count + 1, 1);
  stack = malloc(((size_t)g.b.count + 1) * sizeof(int));
  child = calloc((size_t)g.b.count + 1, sizeof(int));
  ok = state && stack && child && g.b.count > 0 &&
       !rm_st_retreats(&g, state, stack, child);
  free(state);
  free(stack);
  free(child);
  rm_cfg_free(&g);
  return ok;
}

typedef struct {
  int from;
  int slot;
  RmEnv env;
  RmPath path;
} RmStEdge;

typedef struct {
  RmStEdge ed[RM_ST_BATCH];
} RmEdgeBuf;

static int rm_st_exposed(const RmStates *s, const RmPath *p, int reg) {
  int k;
  for (k = 0; k < p->n; k++) {
    int b = p->block[k];
    int i;
    for (i = s->g.b.first[b]; i <= s->g.b.last[b]; i++) {
      int regs[40];
      int n = rm_uses(&s->m->code[i], regs);
      int j;
      for (j = 0; j < n; j++) {
        if (regs[j] == reg) {
          return 1;
        }
      }
      n = rm_defs(&s->m->code[i], regs);
      for (j = 0; j < n; j++) {
        if (regs[j] == reg) {
          return 0;
        }
      }
    }
  }
  return 0;
}

static void rm_st_trim(const RmStates *s, const RmPath *p, RmEnv *e) {
  int k = 0;
  while (k < e->n) {
    if (rm_st_exposed(s, p, e->reg[k])) {
      k++;
    } else {
      rm_st_forget(e, e->reg[k]);
    }
  }
}

static int rm_st_returns(const RmCfg *g, const RmPath *p, int from, int to) {
  int *stack = malloc(((size_t)g->b.count + 1) * sizeof(int));
  unsigned char *seen = calloc((size_t)g->b.count + 1, 1);
  int start = p->end;
  int depth = 0;
  int found = 0;
  int k;
  if (!stack || !seen) {
    free(stack);
    free(seen);
    return 0;
  }
  for (k = 0; k < p->n; k++) {
    seen[p->block[k]] = 1;
  }
  stack[depth++] = start;
  seen[start] = 1;
  while (depth > 0 && !found) {
    int b = stack[--depth];
    int k;
    found = b == from;
    for (k = 0; k < 2 && !found; k++) {
      int x = g->b.succ[b][k];
      if (x >= 0 && x != to && !seen[x]) {
        seen[x] = 1;
        stack[depth++] = x;
      }
    }
  }
  free(stack);
  free(seen);
  return found;
}

static int rm_st_viable(const RmStates *s, int from, int slot, int to,
                        RmStEdge *out) {
  const RmCfg *g = &s->g;
  if (g->number[from] < 0 || g->b.succ[from][slot] != to ||
      (slot == 1 && g->b.succ[from][0] == to) ||
      rm_st_edge_kind(s->m, g, from, to) < 0) {
    return 0;
  }
  out->from = from;
  out->slot = slot;
  rm_st_edge_env(s, from, slot, &out->env);
  if (out->env.n == 0 || !rm_st_path(s, to, &out->env, &out->path) ||
      (s->repeats && !rm_st_returns(g, &out->path, from, to))) {
    return 0;
  }
  rm_st_trim(s, &out->path, &out->env);
  return 1;
}

static int rm_st_pick(const RmStates *s, int to, int skip, RmStEdge *out) {
  const RmCfg *g = &s->g;
  int p;
  for (p = g->pred_start[to]; p < g->pred_start[to + 1]; p++) {
    int from = g->pred_list[p];
    int slot = g->b.succ[from][0] == to ? 0 : 1;
    if (rm_st_viable(s, from, slot, to, out) && skip-- == 0) {
      return 1;
    }
  }
  return 0;
}

static void rm_st_unmark(RmStPass *p, int from) {
  int k;
  for (k = from; k < p->cap; k++) {
    p->copy[k] = 0;
  }
}

static int rm_st_fresh(RmFunc *m, RmStCtx *x, const RmStates *s, int tlabel,
                       const RmStEdge *ed, int share) {
  int fresh = share ? rm_st_shared(x, tlabel, &ed->env) : -1;
  if (fresh >= 0) {
    return fresh;
  }
  if (x->nshared >= RM_ST_SHARED) {
    return -1;
  }
  fresh = rm_label(m);
  if (!rm_st_mark(x->pass, fresh) || !rm_st_write(m, &s->g, &ed->path, fresh)) {
    return -1;
  }
  x->shared[x->nshared].tlabel = tlabel;
  x->shared[x->nshared].env = ed->env;
  x->shared[x->nshared].flabel = fresh;
  x->nshared++;
  return fresh;
}

static int rm_st_apply(RmFunc *m, RmStCtx *x, const RmStates *s, int tlabel,
                       const RmStEdge *ed, int share) {
  int fresh = rm_st_fresh(m, x, s, tlabel, ed, share);
  return fresh >= 0 &&
         rm_st_redirect(m, &s->g, ed->from, s->g.b.label_block[tlabel], fresh);
}

static int64_t rm_st_bound(const RmStates *s, const int64_t *freq,
                           const RmStEdge *ed, int to) {
  int64_t per = 2 * (2 * rm_core_cost(RISCV_COST_BASE) +
                     rm_core_cost(RISCV_COST_BRANCH_TAKEN) +
                     rm_core_cost(RISCV_COST_BRANCH_MISS));
  if (!freq) {
    return 0;
  }
  return rm_edge_frequency(s->m, &s->g, freq, ed->from, to) * per *
         ed->path.decided;
}

static int64_t *rm_st_freq(const RmStates *s) {
  int64_t *freq = malloc(((size_t)s->g.b.count + 1) * sizeof(int64_t));
  if (freq) {
    rm_exact_frequencies(s->m, &s->g, freq);
  }
  return freq;
}

static int rm_st_collect(RmFunc *t, RmStCtx *x, const RmStates *s, int tlabel,
                         RmStEdge *ed, int *inserted) {
  int to = s->g.b.label_block[tlabel];
  int n = 0;
  int p;
  for (p = to >= 0 ? s->g.pred_start[to] : 0;
       to >= 0 && p < s->g.pred_start[to + 1] && n < RM_ST_BATCH; p++) {
    int from = s->g.pred_list[p];
    int slot = s->g.b.succ[from][0] == to ? 0 : 1;
    int added = 0;
    if (!rm_st_viable(s, from, slot, to, &ed[n])) {
      continue;
    }
    if (!rm_st_labels(t, s, x->pass, &ed[n].path, &added)) {
      return -1;
    }
    *inserted |= added;
    if (added) {
      return n;
    }
    n++;
  }
  return n;
}

static int rm_st_redirect_all(RmFunc *m, const RmStates *s, int to,
                              const RmStEdge *ed, int *fresh, int n) {
  int done;
  for (done = 0; done < n; done++) {
    int best = -1;
    int k;
    for (k = 0; k < n; k++) {
      if (fresh[k] >= 0 && (best < 0 || ed[k].from > ed[best].from)) {
        best = k;
      }
    }
    if (best < 0 || !rm_st_redirect(m, &s->g, ed[best].from, to, fresh[best])) {
      return 0;
    }
    fresh[best] = -1;
  }
  return 1;
}

static int rm_st_batch_apply(RmFunc *t, RmStCtx *x, const RmStates *s,
                             int tlabel, RmStEdge *ed, int n) {
  int fresh[RM_ST_BATCH];
  RmFunc next;
  RmStCtx saved = *x;
  int k;
  int ok = 1;
  if (!rm_copy(&next, t)) {
    return 0;
  }
  for (k = 0; k < n && ok; k++) {
    fresh[k] = rm_st_fresh(&next, x, s, tlabel, &ed[k], 1);
    ok = fresh[k] >= 0;
  }
  if (ok && rm_st_redirect_all(&next, s, s->g.b.label_block[tlabel], ed,
                               fresh, n) &&
      rm_st_reducible(&next)) {
    int64_t *freq = rm_st_freq(s);
    for (k = 0; k < n; k++) {
      x->pass->bound +=
          rm_st_bound(s, freq, &ed[k], s->g.b.label_block[tlabel]);
    }
    free(freq);
    rm_free(t);
    *t = next;
    return 1;
  }
  rm_free(&next);
  *x = saved;
  rm_st_unmark(x->pass, t->nlabel);
  return 0;
}

static int rm_st_batch(RmFunc *t, RmStCtx *x, int tlabel) {
  RmEdgeBuf buf;
  int round;
  for (round = 0; round < 3; round++) {
    RmStates s;
    int inserted = 0;
    int n;
    int ok;
    if (!rm_work(t, t->count) || !rm_st_build(&s, t, x->pass)) {
      return 0;
    }
    n = rm_st_collect(t, x, &s, tlabel, buf.ed, &inserted);
    if (n < 0 || (inserted && round == 2)) {
      rm_st_free(&s);
      return 0;
    }
    if (inserted) {
      rm_st_free(&s);
      continue;
    }
    ok = n > 0 && rm_st_batch_apply(t, x, &s, tlabel, buf.ed, n);
    rm_st_free(&s);
    return ok;
  }
  return 0;
}

static int rm_st_attempt(RmFunc *t, RmStCtx *x, const RmStates *s, int tlabel,
                         const RmStEdge *ed, int share) {
  RmFunc next;
  RmStCtx saved = *x;
  if (!rm_copy(&next, t)) {
    return 0;
  }
  if (rm_st_apply(&next, x, s, tlabel, ed, share) && rm_st_reducible(&next)) {
    int64_t *freq = rm_st_freq(s);
    x->pass->bound += rm_st_bound(s, freq, ed, s->g.b.label_block[tlabel]);
    free(freq);
    rm_free(t);
    *t = next;
    return 1;
  }
  rm_free(&next);
  *x = saved;
  rm_st_unmark(x->pass, t->nlabel);
  return 0;
}

static int rm_st_one(RmFunc *t, RmStCtx *x, int tlabel, int *skip) {
  RmStates s;
  RmStEdge ed;
  int inserted = 0;
  int ok;
  if (!rm_work(t, t->count) || !rm_st_build(&s, t, x->pass)) {
    return 0;
  }
  ok = s.g.b.label_block[tlabel] >= 0 &&
       rm_st_pick(&s, s.g.b.label_block[tlabel], *skip, &ed);
  if (ok) {
    ok = rm_st_labels(t, &s, x->pass, &ed.path, &inserted);
    if (ok && inserted) {
      rm_st_free(&s);
      return 1;
    }
  }
  if (ok && !rm_st_attempt(t, x, &s, tlabel, &ed, 1) &&
      !rm_st_attempt(t, x, &s, tlabel, &ed, 0)) {
    (*skip)++;
    x->pass->rejected++;
  }
  rm_st_free(&s);
  return ok;
}

static void rm_st_drop_labels(RmFunc *m, int first) {
  unsigned char *used = calloc((size_t)m->nlabel + 1, 1);
  int i;
  if (!used) {
    return;
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if ((in->kind == RM_JUMP || in->kind == RM_BRANCH) && in->obj >= 0 &&
        in->obj < m->nlabel) {
      used[in->obj] = 1;
    }
  }
  for (i = 0; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL && in->obj >= first && !used[in->obj]) {
      m->code[i].flags |= RM_F_DEAD;
    }
  }
  rm_compact(m);
  free(used);
}

static int rm_st_group(RmFunc *t, RmStPass *pass, int tlabel) {
  RmStCtx x;
  int skip = 0;
  int edges;
  memset(&x, 0, sizeof(x));
  x.pass = pass;
  x.first_label = t->nlabel;
  edges = rm_st_batch(t, &x, tlabel) ? RM_ST_EDGES : 0;
  for (; edges < RM_ST_EDGES && !t->failed; edges++) {
    if (!rm_st_one(t, &x, tlabel, &skip)) {
      break;
    }
  }
  if (x.nshared == 0) {
    return 0;
  }
  rm_simplify_jumps(t);
  rm_drop_unreachable(t);
  rm_st_drop_labels(t, x.first_label);
  return !t->failed;
}

static int rm_st_switch_line(const RmFunc *m) {
  int best = 0;
  int i;
  for (i = 0; i < m->count && rm_why_on(); i++) {
    if (m->code[i].kind == RM_BRANCH && m->code[i].src &&
        rm_why_line(m, i) > 0) {
      best = best ? best : rm_why_line(m, i);
    }
  }
  return best;
}

static long rm_st_price(const RmFunc *f, int64_t weight) {
  return rm_trade_cost(rm_estimated_bytes(f), weight);
}

static void rm_st_place(RmFunc *m, int limit);

static int rm_st_finish_copy(const RmFunc *f, int limit, RmFunc *c) {
  int ok;
  int muted = rv_facts_muted();
  if (!rm_copy(c, f)) {
    return 0;
  }
  rv_facts_mute(1);
  rm_st_place(c, limit);
  rm_number_values(c);
  rm_propagate_copies(c);
  rm_hoist_invariants(c);
  ok = !c->failed && rm_cleanup(c) && rm_finish_passes(c) && !c->failed;
  rv_facts_mute(muted);
  if (!ok) {
    rm_free(c);
  }
  return ok;
}

static int rm_st_counted_loops(const RmFunc *f) {
  RmCfg g;
  int counted = 0;
  int k;
  if (!rm_cfg_build(f, &g)) {
    return -1;
  }
  for (k = 0; k < g.nloops; k++) {
    counted += rm_loop_counted(f, &g, g.loop_head[k]);
  }
  rm_cfg_free(&g);
  return counted;
}

static int rm_st_finished(const RmFunc *f, int limit, int *bytes,
                          int64_t *weight, int *counted) {
  RmFunc c;
  if (!rm_st_finish_copy(f, limit, &c)) {
    return 0;
  }
  *bytes = rm_estimated_bytes(&c);
  *weight = rm_exact_weight(&c);
  *counted = rm_st_counted_loops(&c);
  rm_free(&c);
  return *weight >= 0 && *counted >= 0;
}

static void rm_st_why(const char *what, int line, const RmFunc *plain,
                      const RmFunc *trial, int limit, int taken) {
  RmFunc a;
  RmFunc b;
  if (!rm_why_on()) {
    return;
  }
  if (rm_objective() != RM_OBJECTIVE_BALANCED || rm_pass_skipped("statecost") ||
      !rm_st_finish_copy(plain, limit, &a)) {
    rm_why_trade(what, line, plain, trial, taken, 0);
    return;
  }
  if (rm_st_finish_copy(trial, limit, &b)) {
    rm_why_trade(what, line, &a, &b, taken, 0);
    rm_free(&b);
  } else {
    rm_why_trade(what, line, plain, trial, taken, 0);
  }
  rm_free(&a);
}

static int rm_st_balanced(const RmFunc *trial, const RmFunc *m, int limit,
                          int64_t bounded, int64_t plain, long *cost) {
  int objective = rm_objective();
  int bytes_before;
  int bytes_after;
  int64_t before;
  int64_t after;
  int counted_before;
  int counted_after;
  int ok;
  if (10 * bounded > 9 * plain) {
    return 0;
  }
  rm_set_objective(RM_OBJECTIVE_BALANCED);
  ok = rm_st_finished(m, limit, &bytes_before, &before, &counted_before) &&
       rm_st_finished(trial, limit, &bytes_after, &after, &counted_after) &&
       counted_after >= counted_before &&
       2 * (int64_t)bytes_after <= 3 * (int64_t)bytes_before &&
       10 * after <= 7 * before &&
       rm_trade_cost(bytes_after, after) < rm_trade_cost(bytes_before, before);
  if (ok) {
    *cost = rm_trade_cost(bytes_after, after);
  }
  rm_set_objective(objective);
  return ok;
}

static int rm_st_better(const RmFunc *trial, const RmFunc *m, int limit,
                        int64_t bound, long *cost) {
  int64_t before = rm_exact_weight(m);
  int64_t after = rm_exact_weight(trial);
  if (before < 0 || after < 0) {
    return 0;
  }
  if (after < before - bound) {
    after = before - bound;
  }
  *cost = rm_st_price(trial, after);
  if (rm_trial_forced("states")) {
    return 1;
  }
  if (rm_objective() == RM_OBJECTIVE_SIZE) {
    return 0;
  }
  if (after < before && *cost < rm_st_price(m, before)) {
    return 1;
  }
  return rm_objective() == RM_OBJECTIVE_BALANCED &&
         !rm_pass_skipped("statecost") &&
         rm_st_balanced(trial, m, limit, after, before, cost);
}

static int rm_st_try(RmFunc *m, RmStPass *pass, int tlabel) {
  int kept = rm_st_group(m, pass, tlabel);
  rm_st_unmark(pass, m->nlabel);
  return kept;
}

static int rm_st_hottest(const RmStates *s, const int64_t *freq,
                         const unsigned char *done, int limit) {
  int best = -1;
  int b;
  for (b = 0; b < s->g.b.count; b++) {
    int label = rm_st_label_of(s->m, &s->g, b);
    if (label < 0 || label >= limit || done[label] || s->g.number[b] < 0 ||
        rm_cfg_pred_count(&s->g, b) < 2) {
      continue;
    }
    if (best < 0 || freq[b] > freq[best]) {
      best = b;
    }
  }
  return best;
}

static int rm_st_groups(const RmFunc *m, const RmStPass *pass, int limit,
                        int small, int *labels) {
  RmStates s;
  int64_t *freq;
  unsigned char *done;
  int n = 0;
  int tries;
  if (!rm_st_build(&s, m, pass)) {
    return 0;
  }
  freq = malloc(((size_t)s.g.b.count + 1) * sizeof(int64_t));
  done = calloc((size_t)limit + 1, 1);
  if (freq && done && s.ncand > 0) {
    rm_block_frequencies(m, &s.g, freq);
  }
  for (tries = 0; freq && done && s.ncand > 0 && n < RM_ST_GROUPS &&
                  tries < RM_ST_SCAN;
       tries++) {
    int b = rm_st_hottest(&s, freq, done, limit);
    RmStEdge ed;
    if (b < 0) {
      break;
    }
    done[rm_st_label_of(m, &s.g, b)] = 1;
    if (rm_st_pick(&s, b, 0, &ed) &&
        (!small || ed.path.copies <= RM_ST_SMALL)) {
      labels[n++] = rm_st_label_of(m, &s.g, b);
    }
  }
  free(freq);
  free(done);
  rm_st_free(&s);
  return n;
}

static int rm_st_has_table(const RmFunc *m) {
  int i;
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_TABLE || (m->code[i].flags & RM_F_TABLE)) {
      return 1;
    }
  }
  return 0;
}

static int rm_st_sweep(RmFunc *m, RmStPass *pass, int limit, int small) {
  int labels[RM_ST_GROUPS];
  int n = rm_st_groups(m, pass, limit, small, labels);
  int changed = 0;
  int k;
  for (k = 0; k < n && !m->failed && !m->exhausted; k++) {
    changed |= rm_st_try(m, pass, labels[k]);
  }
  return changed;
}

static int rm_st_run(RmFunc *m, int small, int repeats, int64_t *bound) {
  RmStPass pass;
  int limit = m->nlabel;
  int changed;
  memset(&pass, 0, sizeof(pass));
  pass.repeats = repeats;
  changed = rm_st_sweep(m, &pass, limit, small);
  if (changed && pass.rejected > 0) {
    rm_st_sweep(m, &pass, limit, small);
  }
  free(pass.copy);
  *bound = pass.bound;
  if (changed && !rm_cleanup(m)) {
    m->failed = 1;
  }
  return changed;
}

static int rm_st_label_at(const RmFunc *m, int label) {
  int i;
  for (i = 0; i < m->count; i++) {
    if (m->code[i].kind == RM_LABEL && m->code[i].obj == label) {
      return i;
    }
  }
  return -1;
}

static int rm_st_region_end(const RmFunc *m, int from, int limit) {
  int i;
  for (i = from + 1; i < m->count; i++) {
    const RmInst *in = &m->code[i];
    if ((in->kind == RM_LABEL && in->obj < limit) || in->kind == RM_RET ||
        in->kind == RM_TABLE) {
      return -1;
    }
    if (in->kind == RM_JUMP) {
      return i;
    }
  }
  return -1;
}

static int rm_st_move(RmFunc *m, int from, int end, int to) {
  int len = end - from + 1;
  RmInst *keep = malloc((size_t)len * sizeof(RmInst));
  if (!keep || to > from) {
    free(keep);
    return 0;
  }
  memcpy(keep, &m->code[from], (size_t)len * sizeof(RmInst));
  memmove(&m->code[to + len], &m->code[to],
          (size_t)(from - to) * sizeof(RmInst));
  memcpy(&m->code[to], keep, (size_t)len * sizeof(RmInst));
  free(keep);
  return 1;
}

static int rm_st_place_one(RmFunc *m, int at, int limit) {
  int end = rm_st_region_end(m, at, limit);
  int to;
  if (end < 0) {
    return 0;
  }
  to = rm_st_label_at(m, m->code[end].obj);
  while (to > 0 && m->code[to - 1].kind == RM_LABEL) {
    to--;
  }
  if (to <= 0 || to >= at || (m->code[to - 1].kind != RM_JUMP &&
                              m->code[to - 1].kind != RM_RET)) {
    return 0;
  }
  return rm_st_move(m, at, end, to);
}

static void rm_st_place(RmFunc *m, int limit) {
  int i;
  int moved = 0;
  for (i = m->count - 1; i > 0; i--) {
    const RmInst *in = &m->code[i];
    if (in->kind == RM_LABEL && in->obj >= limit &&
        (m->code[i - 1].kind == RM_JUMP || m->code[i - 1].kind == RM_RET)) {
      moved |= rm_st_place_one(m, i, limit);
    }
  }
  if (moved) {
    rm_simplify_jumps(m);
  }
}

static int rm_st_tighten(RmFunc *t) {
  if (!rm_pass_skipped("values")) {
    rm_number_values(t);
  }
  if (!rm_pass_skipped("reuse")) {
    rm_reuse_extended(t);
  }
  if (!rm_pass_skipped("copies")) {
    rm_propagate_copies(t);
  }
  if (!rm_pass_skipped("hoist")) {
    rm_hoist_invariants(t);
  }
  return !t->failed && rm_cleanup(t) && !t->failed;
}

static int rm_st_trial(const RmFunc *m, const RmFunc *plain, int mode,
                       RmFunc *trial, long *cost) {
  int64_t bound = 0;
  int small = mode == 2;
  int built;
  if (!rm_copy(trial, m)) {
    return 0;
  }
  built = rm_st_run(trial, small, mode == 1, &bound) && !trial->failed &&
          rm_st_tighten(trial) && (!small || trial->count <= m->count);
  if (built && rm_st_better(trial, plain, m->nlabel, bound, cost)) {
    return 1;
  }
  if (built && mode == 0) {
    rm_st_why("states", rm_st_switch_line(m), plain, trial, m->nlabel, 0);
  }
  rm_free(trial);
  return 0;
}

int rm_thread_states(RmFunc *m) {
  int limit = m->nlabel;
  RmFunc best;
  long best_cost = 0;
  int have = 0;
  RmFunc plain;
  int mode;
  if (m->count == 0 || !rm_release() || rm_rival() || rm_st_has_table(m)) {
    return 0;
  }
  if (!rm_copy(&plain, m)) {
    return 0;
  }
  if (!rm_st_tighten(&plain)) {
    rm_free(&plain);
    return 0;
  }
  for (mode = 0; mode < 3 && !m->failed; mode++) {
    RmFunc trial;
    long cost = 0;
    if (!rm_st_trial(m, &plain, mode, &trial, &cost)) {
      continue;
    }
    if (!have || cost < best_cost) {
      if (have) {
        rm_free(&best);
      }
      best = trial;
      best_cost = cost;
      have = 1;
    } else {
      rm_free(&trial);
    }
    if (rm_trial_forced("states")) {
      break;
    }
  }
  if (have) {
    rm_st_why("states", rm_st_switch_line(m), &plain, &best, limit, 1);
  }
  rm_free(&plain);
  if (have) {
    RmFunc old = *m;
    *m = best;
    rm_free(&old);
    rm_st_place(m, limit);
  }
  return have;
}
