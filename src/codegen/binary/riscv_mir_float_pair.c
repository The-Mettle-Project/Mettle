#include "codegen/binary/riscv_mir_float.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  RmFunc *m;
  const unsigned char *cls;
  int count;
  int *web;
  int *mate;
  int *lo_of;
  int *twin;
  int *hi_root;
  unsigned char *role;
  unsigned char *bad;
  int64_t *gain;
  RmBlocks b;
} RmPw;

typedef struct {
  RmInst *out;
  int n;
  int cap;
} RmPwOut;

static int rm_pw_vreg(const RmPw *w, int reg) {
  return rm_is_vreg(reg) && reg - RM_VREG0 < w->count &&
         !w->cls[reg - RM_VREG0];
}

static int rm_pw_find(RmPw *w, int v) {
  while (w->web[v] != v) {
    w->web[v] = w->web[w->web[v]];
    v = w->web[v];
  }
  return v;
}

static int rm_pw_root(RmPw *w, int reg) {
  return rm_pw_vreg(w, reg) ? rm_pw_find(w, reg - RM_VREG0) : -1;
}

static void rm_pw_spoil(RmPw *w, int reg) {
  int root = rm_pw_root(w, reg);
  if (root >= 0) {
    w->bad[root] = 1;
  }
}

static int rm_pw_set(RmPw *w, int lo, int hi) {
  int l = lo - RM_VREG0;
  int h = hi - RM_VREG0;
  if (!rm_pw_vreg(w, lo) || !rm_pw_vreg(w, hi)) {
    rm_pw_spoil(w, lo);
    rm_pw_spoil(w, hi);
    return 0;
  }
  if (w->mate[l] == hi && w->lo_of[h] == lo) {
    return 0;
  }
  w->role[l] |= 1;
  w->role[h] |= 2;
  if (w->mate[l] != RM_NONE || w->lo_of[h] != RM_NONE) {
    rm_pw_spoil(w, lo);
    rm_pw_spoil(w, hi);
    return 0;
  }
  w->mate[l] = hi;
  w->lo_of[h] = lo;
  return 1;
}

static int rm_pw_pseudo_in(const RmInst *in) {
  return in->kind == RM_OP && in->op == RISCV_OP_FMV_D_X;
}

static int rm_pw_pseudo_out(const RmInst *in, int part) {
  return in->kind == RM_OP && in->op == RISCV_OP_FMV_X_D &&
         in->imm == part;
}

static int rm_pw_out_pair(const RmFunc *m, int i) {
  return i + 1 < m->count && rm_pw_pseudo_out(&m->code[i], 0) &&
         rm_pw_pseudo_out(&m->code[i + 1], 1) &&
         m->code[i].rs1 == m->code[i + 1].rs1;
}

static int rm_pw_copy(const RmPw *w, const RmInst *in) {
  return in->kind == RM_MV && rm_pw_vreg(w, in->rd) && rm_pw_vreg(w, in->rs1);
}

static int rm_pw_copy_pair(const RmPw *w, int i) {
  return i + 1 < w->m->count && rm_pw_copy(w, &w->m->code[i]) &&
         rm_pw_copy(w, &w->m->code[i + 1]) &&
         w->mate[w->m->code[i].rs1 - RM_VREG0] == w->m->code[i + 1].rs1;
}

static void rm_pw_join(RmPw *w) {
  int i;
  for (i = 0; i < w->m->count; i++) {
    const RmInst *in = &w->m->code[i];
    if (rm_pw_copy(w, in)) {
      int x = rm_pw_find(w, in->rd - RM_VREG0);
      int y = rm_pw_find(w, in->rs1 - RM_VREG0);
      w->web[x] = y;
    }
  }
}

static void rm_pw_mates(RmPw *w) {
  int changed = 1;
  int i;
  for (i = 0; i < w->m->count; i++) {
    const RmInst *in = &w->m->code[i];
    if (rm_pw_pseudo_in(in)) {
      rm_pw_set(w, in->rs1, in->rs2);
    } else if (rm_pw_out_pair(w->m, i)) {
      rm_pw_set(w, in->rd, w->m->code[i + 1].rd);
      i++;
    } else if (in->kind == RM_OP && in->op == RISCV_OP_FMV_X_D) {
      rm_pw_spoil(w, in->rd);
    }
  }
  while (changed) {
    changed = 0;
    for (i = 0; i < w->m->count; i++) {
      if (rm_pw_copy_pair(w, i)) {
        changed |= rm_pw_set(w, w->m->code[i].rd, w->m->code[i + 1].rd);
        i++;
      }
    }
  }
}

static int rm_pw_lo(RmPw *w, int reg) {
  return rm_pw_vreg(w, reg) && w->role[reg - RM_VREG0] == 1;
}

static int rm_pw_hi(RmPw *w, int reg) {
  return rm_pw_vreg(w, reg) && w->role[reg - RM_VREG0] == 2;
}

static void rm_pw_shape(RmPw *w) {
  int v;
  for (v = 0; v < w->count; v++) {
    int root;
    int hroot;
    if (w->cls[v] || !w->role[v]) {
      continue;
    }
    root = rm_pw_find(w, v);
    if (w->role[v] == 3 || (w->role[v] == 1 && w->mate[v] == RM_NONE) ||
        (w->role[v] == 2 && w->lo_of[v] == RM_NONE)) {
      w->bad[root] = 1;
      continue;
    }
    if (w->role[v] != 1) {
      continue;
    }
    hroot = rm_pw_find(w, w->mate[v] - RM_VREG0);
    if (w->hi_root[root] == RM_NONE) {
      w->hi_root[root] = hroot;
    } else if (w->hi_root[root] != hroot) {
      w->bad[root] = 1;
    }
  }
}

static int rm_pw_lo_root(RmPw *w, int reg) {
  int root = rm_pw_root(w, reg);
  if (root < 0 || !w->role[reg - RM_VREG0]) {
    return -1;
  }
  if (w->role[reg - RM_VREG0] == 2) {
    return rm_pw_root(w, w->lo_of[reg - RM_VREG0]);
  }
  return root;
}

static int64_t rm_pw_weight(const RmPw *w, int at) {
  int k = w->b.block_of ? w->b.block_of[at] : -1;
  int depth = k >= 0 && w->b.depth ? w->b.depth[k] : 0;
  int64_t weight = 1;
  while (depth-- > 0 && weight < ((int64_t)1 << 40)) {
    weight *= 8;
  }
  return weight;
}

static void rm_pw_add(RmPw *w, int reg, int64_t amount) {
  int root = rm_pw_lo_root(w, reg);
  if (root >= 0) {
    w->gain[root] += amount;
  }
}

static int rm_pw_def_pair(RmPw *w, int i) {
  const RmInst *a = &w->m->code[i];
  const RmInst *b;
  int ra[40];
  int rb[40];
  if (i + 1 >= w->m->count || rm_defs(a, ra) != 1 || !rm_pw_lo(w, ra[0])) {
    return 0;
  }
  b = &w->m->code[i + 1];
  return rm_defs(b, rb) == 1 && w->mate[ra[0] - RM_VREG0] == rb[0] &&
         a->kind != RM_MV && b->kind != RM_MV && a->rd == ra[0] &&
         b->rd == rb[0] && b->rs1 != ra[0] && b->rs2 != ra[0];
}

static void rm_pw_judge_uses(RmPw *w, const RmInst *in, int64_t weight) {
  int regs[40];
  int n = rm_uses(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    rm_pw_add(w, regs[k], -2 * weight);
  }
}

static int rm_pw_judge_one(RmPw *w, int i) {
  const RmInst *in = &w->m->code[i];
  int64_t weight = rm_pw_weight(w, i);
  int regs[40];
  int n;
  int k;
  if (rm_pw_out_pair(w->m, i)) {
    rm_pw_add(w, in->rd, 3 * weight);
    return 2;
  }
  if (rm_pw_pseudo_in(in)) {
    rm_pw_add(w, in->rs1, 3 * weight);
    return 1;
  }
  if (rm_pw_copy_pair(w, i)) {
    return 2;
  }
  if (rm_pw_def_pair(w, i)) {
    rm_pw_judge_uses(w, in, weight);
    rm_pw_judge_uses(w, &w->m->code[i + 1], weight);
    rm_pw_add(w, in->rd, -3 * weight);
    return 2;
  }
  rm_pw_judge_uses(w, in, weight);
  n = rm_defs(in, regs);
  for (k = 0; k < n; k++) {
    rm_pw_spoil(w, regs[k]);
    if (rm_pw_hi(w, regs[k])) {
      rm_pw_spoil(w, w->lo_of[regs[k] - RM_VREG0]);
    }
  }
  return 1;
}

static void rm_pw_judge(RmPw *w) {
  int i = 0;
  while (i < w->m->count) {
    i += rm_pw_judge_one(w, i);
  }
}

static int rm_pw_member(RmPw *w, int reg) {
  int root = rm_pw_lo_root(w, reg);
  return root >= 0 && !w->bad[root] && w->gain[root] > 0 &&
         w->hi_root[root] >= 0 && !w->bad[w->hi_root[root]];
}

static int rm_pw_twin(RmPw *w, int reg) {
  int lo = rm_pw_hi(w, reg) ? w->lo_of[reg - RM_VREG0] : reg;
  int v = lo - RM_VREG0;
  if (w->twin[v] == RM_NONE) {
    w->twin[v] = rm_vreg(w->m);
  }
  return w->twin[v];
}

static int rm_pw_put(RmPwOut *o, const RmInst *in) {
  if (o->n == o->cap) {
    int cap = o->cap * 2 + 16;
    RmInst *grown = realloc(o->out, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    o->out = grown;
    o->cap = cap;
  }
  o->out[o->n++] = *in;
  return 1;
}

static RmInst rm_pw_inst(RmKind kind, RiscvOp op, int rd, int rs1, int rs2) {
  RmInst t;
  memset(&t, 0, sizeof(t));
  t.kind = (unsigned char)kind;
  t.op = (unsigned char)op;
  t.rd = rd;
  t.rs1 = rs1;
  t.rs2 = rs2;
  t.obj = RM_NONE;
  return t;
}

static int rm_pw_use(RmPw *w, RmPwOut *o, int *field) {
  RmInst t;
  int temp;
  if (!rm_pw_member(w, *field)) {
    return 1;
  }
  temp = rm_vreg(w->m);
  t = rm_pw_inst(RM_OP, RISCV_OP_FMV_X_D, temp, rm_pw_twin(w, *field),
                 RM_NONE);
  t.imm = rm_pw_hi(w, *field) ? 1 : 0;
  *field = temp;
  return rm_pw_put(o, &t);
}

static int rm_pw_listed(const int *regs, int n, int reg) {
  int k;
  for (k = 0; reg >= 0 && k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_pw_other(RmPw *w, RmPwOut *o, const RmInst *in) {
  RmInst t = *in;
  int regs[40];
  int n = rm_uses(in, regs);
  int ok = 1;
  if (rm_pw_listed(regs, n, in->rs1)) {
    ok = rm_pw_use(w, o, &t.rs1);
  }
  if (ok && rm_pw_listed(regs, n, in->rs2)) {
    ok = in->rs2 == in->rs1 ? (t.rs2 = t.rs1, 1) : rm_pw_use(w, o, &t.rs2);
  }
  if (ok && rm_pw_listed(regs, n, in->rd) && in->rd != in->rs1 &&
      in->rd != in->rs2) {
    ok = rm_pw_use(w, o, &t.rd);
  }
  return ok && rm_pw_put(o, &t);
}

static int rm_pw_freg(int reg) { return reg >= 32 && reg < 64; }

static RmInst rm_pw_move(const RmInst *in, int rd, int rs1) {
  RmInst t;
  if (!rm_pw_freg(rd) && !rm_pw_freg(rs1)) {
    return rm_pw_inst(RM_MV, RISCV_OP_INVALID, rd, rs1, RM_NONE);
  }
  t = rm_pw_inst(RM_OP, RISCV_OP_FSGNJ_D, rd, rs1, rs1);
  t.flags = in->flags & RM_F_VOLATILE;
  return t;
}

static int rm_pw_rewrite_one(RmPw *w, RmPwOut *o, int i) {
  const RmInst *in = &w->m->code[i];
  RmInst t;
  if (rm_pw_out_pair(w->m, i) && rm_pw_member(w, in->rd)) {
    t = rm_pw_move(in, rm_pw_twin(w, in->rd), in->rs1);
    return rm_pw_put(o, &t) ? 2 : -1;
  }
  if (rm_pw_pseudo_in(in) && rm_pw_member(w, in->rs1)) {
    t = rm_pw_move(in, in->rd, rm_pw_twin(w, in->rs1));
    return rm_pw_put(o, &t) ? 1 : -1;
  }
  if (rm_pw_copy_pair(w, i) && rm_pw_member(w, in->rd)) {
    t = rm_pw_inst(RM_MV, RISCV_OP_INVALID, rm_pw_twin(w, in->rd),
                   rm_pw_twin(w, in->rs1), RM_NONE);
    return rm_pw_put(o, &t) ? 2 : -1;
  }
  if (rm_pw_def_pair(w, i) && rm_pw_member(w, in->rd)) {
    t = rm_pw_inst(RM_OP, RISCV_OP_FMV_D_X, rm_pw_twin(w, in->rd), in->rd,
                   w->mate[in->rd - RM_VREG0]);
    return rm_pw_other(w, o, in) && rm_pw_other(w, o, &w->m->code[i + 1]) &&
                   rm_pw_put(o, &t)
               ? 2
               : -1;
  }
  return rm_pw_other(w, o, in) ? 1 : -1;
}

static int rm_pw_rewrite(RmPw *w) {
  RmPwOut o;
  int i = 0;
  memset(&o, 0, sizeof(o));
  while (i < w->m->count) {
    int step = rm_pw_rewrite_one(w, &o, i);
    if (step < 0) {
      free(o.out);
      return 0;
    }
    i += step;
  }
  free(w->m->code);
  w->m->code = o.out;
  w->m->count = o.n;
  w->m->cap = o.cap;
  return !w->m->failed;
}

static int rm_pw_alloc(RmPw *w) {
  size_t n = (size_t)w->count + 1;
  int v;
  w->web = malloc(n * sizeof(int));
  w->mate = malloc(n * sizeof(int));
  w->lo_of = malloc(n * sizeof(int));
  w->twin = malloc(n * sizeof(int));
  w->hi_root = malloc(n * sizeof(int));
  w->role = calloc(n, 1);
  w->bad = calloc(n, 1);
  w->gain = calloc(n, sizeof(int64_t));
  if (!w->web || !w->mate || !w->lo_of || !w->twin || !w->hi_root ||
      !w->role || !w->bad || !w->gain) {
    return 0;
  }
  for (v = 0; v < w->count; v++) {
    w->web[v] = v;
    w->mate[v] = RM_NONE;
    w->lo_of[v] = RM_NONE;
    w->twin[v] = RM_NONE;
    w->hi_root[v] = RM_NONE;
  }
  return 1;
}

static void rm_pw_free(RmPw *w) {
  rm_blocks_free(&w->b);
  free(w->web);
  free(w->mate);
  free(w->lo_of);
  free(w->twin);
  free(w->hi_root);
  free(w->role);
  free(w->bad);
  free(w->gain);
}

int rm_float_pairs(RmFunc *m, const unsigned char *cls) {
  RmPw w;
  int ok;
  int i;
  int any = 0;
  for (i = 0; i < m->count && !any; i++) {
    any = rm_pw_pseudo_in(&m->code[i]) || rm_pw_pseudo_out(&m->code[i], 0);
  }
  if (m->xlen != 32 || !any) {
    return 1;
  }
  memset(&w, 0, sizeof(w));
  w.m = m;
  w.cls = cls;
  w.count = m->nvreg - RM_VREG0;
  ok = rm_pw_alloc(&w) && rm_blocks_build(m, &w.b);
  if (ok) {
    rm_pw_join(&w);
    rm_pw_mates(&w);
    rm_pw_shape(&w);
    rm_pw_judge(&w);
    ok = rm_pw_rewrite(&w);
  }
  rm_pw_free(&w);
  return ok;
}

typedef struct {
  int64_t lo;
  int64_t hi;
  int reg;
} RmPwConst;

static int rm_pw_constant(const RmFunc *m, const int *defs, const int *def_at,
                          int reg, int64_t *value) {
  const RmInst *def;
  if (reg == RISCV_ZERO) {
    *value = 0;
    return 1;
  }
  if (!rm_is_vreg(reg) || defs[reg - RM_VREG0] != 1) {
    return 0;
  }
  def = &m->code[def_at[reg - RM_VREG0]];
  *value = def->imm;
  return def->kind == RM_LI;
}

static void rm_pw_count(const RmFunc *m, int *defs, int *def_at) {
  int i;
  for (i = 0; i < m->count; i++) {
    int regs[40];
    int n = rm_defs(&m->code[i], regs);
    int k;
    for (k = 0; k < n; k++) {
      if (rm_is_vreg(regs[k])) {
        defs[regs[k] - RM_VREG0]++;
        def_at[regs[k] - RM_VREG0] = i;
      }
    }
  }
}

static int rm_pw_part(RmFunc *m, RmPwOut *o, int64_t value) {
  RmInst t;
  if (value == 0) {
    return RISCV_ZERO;
  }
  t = rm_pw_inst(RM_LI, RISCV_OP_INVALID, rm_vreg(m), RM_NONE, RM_NONE);
  t.imm = value;
  return rm_pw_put(o, &t) ? t.rd : RM_NONE;
}

static int rm_pw_hoisted(RmFunc *m, RmPwOut *head, RmPwConst *pool, int *n,
                         int64_t lo, int64_t hi) {
  RmInst t;
  int k;
  int a;
  int b;
  for (k = 0; k < *n; k++) {
    if (pool[k].lo == lo && pool[k].hi == hi) {
      return pool[k].reg;
    }
  }
  a = rm_pw_part(m, head, lo);
  b = rm_pw_part(m, head, hi);
  if (a == RM_NONE || b == RM_NONE) {
    return RM_NONE;
  }
  t = rm_pw_inst(RM_OP, RISCV_OP_FMV_D_X, rm_vreg(m), a, b);
  pool[*n].lo = lo;
  pool[*n].hi = hi;
  pool[(*n)++].reg = t.rd;
  return rm_pw_put(head, &t) ? t.rd : RM_NONE;
}

static int rm_pw_in_loop(const RmBlocks *b, int at) {
  int k = b->block_of ? b->block_of[at] : -1;
  return k >= 0 && b->depth && b->depth[k] > 0;
}

static int rm_pw_lift(RmFunc *m, const RmBlocks *b, const int *defs,
                      const int *def_at, RmPwOut *head, RmPwConst *pool) {
  int n = 0;
  int i;
  for (i = 0; i < m->count; i++) {
    RmInst *in = &m->code[i];
    int64_t lo;
    int64_t hi;
    int reg;
    if (!rm_pw_pseudo_in(in) || !rm_pw_in_loop(b, i) ||
        !rm_pw_constant(m, defs, def_at, in->rs1, &lo) ||
        !rm_pw_constant(m, defs, def_at, in->rs2, &hi)) {
      continue;
    }
    reg = rm_pw_hoisted(m, head, pool, &n, lo, hi);
    if (reg == RM_NONE) {
      return 0;
    }
    *in = rm_pw_inst(RM_MV, RISCV_OP_INVALID, in->rd, reg, RM_NONE);
  }
  return 1;
}

static int rm_pw_splice(RmFunc *m, RmPwOut *head) {
  int at = m->count > 0 && m->code[0].kind == RM_ENTRY ? 1 : 0;
  int k;
  for (k = 0; k < head->n; k++) {
    if (!rm_insert(m, at + k, &head->out[k])) {
      return 0;
    }
  }
  return 1;
}

int rm_float_constants(RmFunc *m) {
  RmBlocks b;
  RmPwOut head;
  RmPwConst *pool;
  int count = m->nvreg - RM_VREG0;
  int *defs;
  int *def_at;
  int ok;
  if (m->xlen != 32) {
    return 1;
  }
  memset(&b, 0, sizeof(b));
  memset(&head, 0, sizeof(head));
  defs = calloc((size_t)count + 1, sizeof(int));
  def_at = calloc((size_t)count + 1, sizeof(int));
  pool = malloc(((size_t)m->count + 1) * sizeof(*pool));
  ok = defs && def_at && pool && rm_blocks_build(m, &b);
  if (ok) {
    rm_pw_count(m, defs, def_at);
    ok = rm_pw_lift(m, &b, defs, def_at, &head, pool) &&
         rm_pw_splice(m, &head);
  }
  rm_blocks_free(&b);
  free(head.out);
  free(defs);
  free(def_at);
  free(pool);
  return ok && !m->failed;
}
