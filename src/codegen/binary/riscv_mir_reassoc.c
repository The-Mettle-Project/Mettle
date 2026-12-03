#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  RmFunc *m;
  RmDefs d;
  RmCfg g;
  RmInst *extra;
  int *extra_at;
  int extra_count;
  int extra_cap;
  unsigned char *touched;
  int tracked;
} RmAssoc;

typedef struct {
  int add;
  int base;
  int index;
  int x;
  int shift_at;
  int64_t offset;
} RmAssocSite;

static int rm_assoc_fits(int64_t v) { return v >= -2048 && v <= 2047; }

static int rm_assoc_plain(const RmInst *in, RiscvOp op) {
  return in->kind == RM_OP && in->op == op && in->flags == 0 &&
         in->obj < 0 && rm_is_vreg(in->rd);
}

static const RmInst *rm_assoc_only_def(const RmAssoc *a, int reg, int *at) {
  const RmInst *def = rm_single_def(&a->d, reg);
  if (!def || a->d.uses[reg - RM_VREG0] != 1) {
    return NULL;
  }
  *at = (int)(def - a->m->code);
  return def;
}

static int rm_assoc_kept(const RmAssoc *a, int reg, int from, int to) {
  int i;
  if (!rm_is_vreg(reg)) {
    return 0;
  }
  for (i = from + 1; i < to; i++) {
    int regs[40];
    int n = rm_defs(&a->m->code[i], regs);
    int k;
    if (a->m->code[i].kind == RM_LABEL || rm_ends_block(&a->m->code[i])) {
      return 0;
    }
    for (k = 0; k < n; k++) {
      if (regs[k] == reg) {
        return 0;
      }
    }
  }
  return 1;
}

static int rm_assoc_touched(const RmAssoc *a, int reg) {
  int k = reg - RM_VREG0;
  return !rm_is_vreg(reg) || k >= a->tracked || a->touched[k];
}

static void rm_assoc_touch(RmAssoc *a, int reg) {
  int k = reg - RM_VREG0;
  if (rm_is_vreg(reg) && k < a->tracked) {
    a->touched[k] = 1;
  }
}

static int rm_assoc_index(const RmAssoc *a, RmAssocSite *s) {
  int at;
  const RmInst *def = rm_assoc_only_def(a, s->index, &at);
  if (!def || at > s->add || !rm_assoc_kept(a, s->index, at, s->add)) {
    return 0;
  }
  if (rm_assoc_plain(def, RISCV_OP_ADDI)) {
    s->x = def->rs1;
    s->offset = def->imm;
    s->shift_at = -1;
    return rm_assoc_kept(a, s->x, at, s->add);
  }
  if (rm_assoc_plain(def, RISCV_OP_SLLI) && def->imm >= 0 && def->imm <= 12) {
    int inner_at;
    const RmInst *inner = rm_assoc_only_def(a, def->rs1, &inner_at);
    if (!inner || inner_at > at || !rm_assoc_plain(inner, RISCV_OP_ADDI) ||
        !rm_assoc_kept(a, def->rs1, inner_at, at) ||
        !rm_assoc_kept(a, inner->rs1, inner_at, at)) {
      return 0;
    }
    s->x = inner->rs1;
    s->offset = inner->imm * ((int64_t)1 << def->imm);
    s->shift_at = at;
    return 1;
  }
  return 0;
}

static int rm_assoc_memory_use(const RmInst *in, int reg) {
  RiscvFormat f;
  if (in->kind != RM_OP || in->obj >= 0 || in->rs1 != reg) {
    return 0;
  }
  f = riscv_op_info((RiscvOp)in->op)->format;
  return f == RISCV_FMT_LOAD || (f == RISCV_FMT_S && in->rs2 != reg);
}

static int rm_assoc_all_memory(const RmAssoc *a, int reg, int64_t offset) {
  int i;
  for (i = 0; i < a->m->count; i++) {
    const RmInst *in = &a->m->code[i];
    int regs[40];
    int n;
    int k;
    if (in->flags & RM_F_DEAD) {
      continue;
    }
    n = rm_uses(in, regs);
    for (k = 0; k < n; k++) {
      if (regs[k] != reg) {
        continue;
      }
      if (!rm_assoc_memory_use(in, reg) || !rm_assoc_fits(in->imm + offset)) {
        return 0;
      }
    }
  }
  return 1;
}

static void rm_assoc_rewire(RmAssoc *a, const RmAssocSite *s, int base) {
  RmInst *add = &a->m->code[s->add];
  rm_assoc_touch(a, s->x);
  rm_assoc_touch(a, s->index);
  rm_assoc_touch(a, s->base);
  rm_assoc_touch(a, add->rd);
  if (s->shift_at >= 0) {
    rm_assoc_touch(a, a->m->code[s->shift_at].rs1);
  }
  if (s->shift_at >= 0) {
    a->m->code[s->shift_at].rs1 = s->x;
    add->rs1 = base;
    add->rs2 = s->index;
  } else {
    add->rs1 = base;
    add->rs2 = s->x;
  }
}

static void rm_assoc_move_offsets(RmAssoc *a, int reg, int64_t offset) {
  int i;
  for (i = 0; i < a->m->count; i++) {
    RmInst *in = &a->m->code[i];
    if (!(in->flags & RM_F_DEAD) && rm_assoc_memory_use(in, reg)) {
      in->imm += offset;
    }
  }
}

static int rm_assoc_invariant(const RmAssoc *a, int at, int reg) {
  int block = a->g.b.block_of[at];
  int loop = block >= 0 ? a->g.block_loop[block] : -1;
  const RmInst *def = rm_single_def(&a->d, reg);
  int def_block;
  if (loop < 0 || !def) {
    return 0;
  }
  def_block = a->g.b.block_of[def - a->m->code];
  return def_block >= 0 && !rm_cfg_in_loop(&a->g, loop, def_block);
}

static int rm_assoc_queue(RmAssoc *a, int at, const RmInst *in) {
  if (a->extra_count == a->extra_cap) {
    int cap = a->extra_cap * 2 + 16;
    RmInst *more = realloc(a->extra, (size_t)cap * sizeof(*more));
    int *where = realloc(a->extra_at, (size_t)cap * sizeof(*where));
    if (more) {
      a->extra = more;
    }
    if (where) {
      a->extra_at = where;
    }
    if (!more || !where) {
      return 0;
    }
    a->extra_cap = cap;
  }
  a->extra[a->extra_count] = *in;
  a->extra_at[a->extra_count++] = at;
  return 1;
}

static int rm_assoc_hoistable(RmAssoc *a, const RmAssocSite *s) {
  RmInst in;
  int base = rm_vreg(a->m);
  if (base == RM_NONE) {
    return 0;
  }
  if (rm_assoc_fits(s->offset)) {
    rm_fill(&in, RM_OP, RISCV_OP_ADDI, base, s->base, RM_NONE, s->offset,
            RM_NONE);
    if (!rm_assoc_queue(a, s->add, &in)) {
      return 0;
    }
  } else {
    int k = rm_vreg(a->m);
    if (k == RM_NONE || rm_objective() == RM_OBJECTIVE_SIZE) {
      return 0;
    }
    rm_fill(&in, RM_LI, RISCV_OP_INVALID, k, RM_NONE, RM_NONE, s->offset,
            RM_NONE);
    if (!rm_assoc_queue(a, s->add, &in)) {
      return 0;
    }
    rm_fill(&in, RM_OP, RISCV_OP_ADD, base, s->base, k, 0, RM_NONE);
    if (!rm_assoc_queue(a, s->add, &in)) {
      return 0;
    }
  }
  rm_assoc_rewire(a, s, base);
  return 1;
}

static int rm_assoc_try(RmAssoc *a, int at) {
  const RmInst *in = &a->m->code[at];
  RmAssocSite s;
  int side;
  if (!rm_assoc_plain(in, RISCV_OP_ADD) || !rm_single_def(&a->d, in->rd)) {
    return 0;
  }
  for (side = 0; side < 2; side++) {
    s.add = at;
    s.base = side ? in->rs2 : in->rs1;
    s.index = side ? in->rs1 : in->rs2;
    if (!rm_is_vreg(s.base) || !rm_is_vreg(s.index) || s.base == s.index ||
        rm_assoc_touched(a, s.index) || rm_assoc_touched(a, in->rd) ||
        !rm_assoc_index(a, &s) || s.offset == 0) {
      continue;
    }
    if (rm_assoc_all_memory(a, in->rd, s.offset)) {
      rm_assoc_move_offsets(a, in->rd, s.offset);
      rm_assoc_rewire(a, &s, s.base);
      return 1;
    }
    if (rm_assoc_invariant(a, at, s.base) &&
        !rm_assoc_invariant(a, at, s.x)) {
      return rm_assoc_hoistable(a, &s);
    }
  }
  return 0;
}

static int rm_assoc_splice(RmAssoc *a) {
  RmFunc *m = a->m;
  RmInst *out;
  int n = 0;
  int k = 0;
  int i;
  if (a->extra_count == 0) {
    return 1;
  }
  out = malloc(((size_t)m->count + (size_t)a->extra_count + 1) * sizeof(*out));
  if (!out) {
    m->failed = 1;
    return 0;
  }
  for (i = 0; i < m->count; i++) {
    while (k < a->extra_count && a->extra_at[k] == i) {
      out[n++] = a->extra[k++];
    }
    out[n++] = m->code[i];
  }
  free(m->code);
  m->code = out;
  m->count = n;
  m->cap = n + 1;
  return 1;
}

int rm_reassociate_addresses(RmFunc *m) {
  RmAssoc a;
  int changed = 0;
  int i;
  memset(&a, 0, sizeof(a));
  a.m = m;
  a.tracked = m->nvreg - RM_VREG0;
  a.touched = calloc((size_t)a.tracked + 1, 1);
  if (!a.touched || !rm_defs_build(m, &a.d)) {
    free(a.touched);
    return 0;
  }
  if (!rm_cfg_build(m, &a.g)) {
    rm_defs_free(&a.d);
    free(a.touched);
    return 0;
  }
  for (i = 0; i < m->count && !m->failed; i++) {
    changed |= rm_assoc_try(&a, i);
  }
  rm_cfg_free(&a.g);
  rm_defs_free(&a.d);
  if (changed && !m->failed) {
    rm_assoc_splice(&a);
  }
  free(a.extra);
  free(a.extra_at);
  free(a.touched);
  return changed && !m->failed;
}

typedef struct {
  int y;
  int b;
  int loop;
  int sum;
} RmSumKey;

typedef struct {
  RmAssoc a;
  RmSumKey *keys;
  int nkeys;
  RmLive live;
} RmGroup;

static int rm_group_outside(const RmGroup *g, int loop, int reg, int pre) {
  const RmInst *def;
  int block;
  if (!rm_is_vreg(reg) || reg - RM_VREG0 >= g->a.tracked) {
    return 0;
  }
  def = rm_single_def(&g->a.d, reg);
  if (!def) {
    return 0;
  }
  block = g->a.g.b.block_of[def - g->a.m->code];
  return block >= 0 && !rm_cfg_in_loop(&g->a.g, loop, block) &&
         rm_cfg_dominates(&g->a.g, block, pre);
}

static int rm_group_sum(RmGroup *g, int loop, int y, int b) {
  RmInst in;
  int k;
  int sum;
  for (k = 0; k < g->nkeys; k++) {
    const RmSumKey *s = &g->keys[k];
    if (s->loop == loop && ((s->y == y && s->b == b) ||
                            (s->y == b && s->b == y))) {
      return s->sum;
    }
  }
  sum = rm_vreg_like(g->a.m, rm_origin(g->a.m, b));
  if (sum == RM_NONE) {
    return RM_NONE;
  }
  rm_fill(&in, RM_OP, RISCV_OP_ADD, sum, y, b, 0, RM_NONE);
  if (!rm_assoc_queue(&g->a, rm_cfg_insert_point(g->a.m, &g->a.g,
                                                 g->a.g.loop_pre[loop]),
                      &in)) {
    return RM_NONE;
  }
  g->keys[g->nkeys].y = y;
  g->keys[g->nkeys].b = b;
  g->keys[g->nkeys].loop = loop;
  g->keys[g->nkeys++].sum = sum;
  return sum;
}

static int rm_group_mentions(const RmInst *in, int reg, int defs) {
  int regs[40];
  int n = defs ? rm_defs(in, regs) : rm_uses(in, regs);
  int k;
  for (k = 0; k < n; k++) {
    if (regs[k] == reg) {
      return 1;
    }
  }
  return 0;
}

static int rm_group_last_def(const RmGroup *g, int at, int reg) {
  int first = g->a.g.b.first[g->a.g.b.block_of[at]];
  int i;
  for (i = at - 1; i >= first; i--) {
    if (rm_group_mentions(&g->a.m->code[i], reg, 1)) {
      return i;
    }
  }
  return -1;
}

static int rm_group_dead_after(const RmGroup *g, int at, int reg) {
  int block = g->a.g.b.block_of[at];
  int i;
  for (i = at + 1; i <= g->a.g.b.last[block]; i++) {
    if (rm_group_mentions(&g->a.m->code[i], reg, 0)) {
      return 0;
    }
    if (rm_group_mentions(&g->a.m->code[i], reg, 1)) {
      return 1;
    }
  }
  return !rm_bit(g->live.out + (size_t)block * g->live.words, rm_node(reg));
}

static int rm_group_try(RmGroup *g, int at) {
  RmInst *in = &g->a.m->code[at];
  int block = g->a.g.b.block_of[at];
  int loop = block >= 0 ? g->a.g.block_loop[block] : -1;
  int pre;
  int side;
  if (loop < 0 || !rm_assoc_plain(in, RISCV_OP_ADD)) {
    return 0;
  }
  pre = g->a.g.loop_pre[loop];
  if (pre < 0) {
    return 0;
  }
  for (side = 0; side < 2; side++) {
    int b = side ? in->rs1 : in->rs2;
    int other = side ? in->rs2 : in->rs1;
    int def_at;
    const RmInst *def;
    int k;
    if (!rm_is_vreg(other) || other == b ||
        !rm_group_outside(g, loop, b, pre)) {
      continue;
    }
    def_at = rm_group_last_def(g, at, other);
    if (def_at < 0) {
      continue;
    }
    def = &g->a.m->code[def_at];
    if (!rm_assoc_plain(def, RISCV_OP_ADD) || def->rd != other ||
        !rm_group_dead_after(g, at, other)) {
      continue;
    }
    for (k = 0; k < 2; k++) {
      int y = k ? def->rs1 : def->rs2;
      int x = k ? def->rs2 : def->rs1;
      int sum;
      if (!rm_is_vreg(x) || x == y || x == other ||
          rm_group_outside(g, loop, x, pre) ||
          !rm_group_outside(g, loop, y, pre) ||
          !rm_assoc_kept(&g->a, x, def_at, at)) {
        continue;
      }
      sum = rm_group_sum(g, loop, y, b);
      if (sum == RM_NONE) {
        return 0;
      }
      in = &g->a.m->code[at];
      in->rs1 = x;
      in->rs2 = sum;
      return 1;
    }
  }
  return 0;
}

static int rm_group_order(const void *p, const void *q) {
  const int *x = p;
  const int *y = q;
  if (x[0] != y[0]) {
    return x[0] < y[0] ? -1 : 1;
  }
  return x[1] < y[1] ? -1 : x[1] > y[1];
}

static int rm_group_sort(RmAssoc *a) {
  int *pairs = malloc(((size_t)a->extra_count + 1) * 2 * sizeof(int));
  RmInst *copy = malloc(((size_t)a->extra_count + 1) * sizeof(*copy));
  int k;
  if (!pairs || !copy) {
    free(pairs);
    free(copy);
    return 0;
  }
  for (k = 0; k < a->extra_count; k++) {
    pairs[2 * k] = a->extra_at[k];
    pairs[2 * k + 1] = k;
    copy[k] = a->extra[k];
  }
  qsort(pairs, (size_t)a->extra_count, 2 * sizeof(int), rm_group_order);
  for (k = 0; k < a->extra_count; k++) {
    a->extra_at[k] = pairs[2 * k];
    a->extra[k] = copy[pairs[2 * k + 1]];
  }
  free(pairs);
  free(copy);
  return 1;
}

int rm_group_invariant_sums(RmFunc *m) {
  RmGroup g;
  int changed = 0;
  int i;
  memset(&g, 0, sizeof(g));
  g.a.m = m;
  g.a.tracked = m->nvreg - RM_VREG0;
  g.keys = malloc(((size_t)m->count + 1) * sizeof(*g.keys));
  if (!g.keys || !rm_defs_build(m, &g.a.d)) {
    free(g.keys);
    return 0;
  }
  if (!rm_cfg_build(m, &g.a.g)) {
    rm_defs_free(&g.a.d);
    free(g.keys);
    return 0;
  }
  if (g.a.g.nloops > 0 && rm_live_build(m, &g.a.g.b, &g.live)) {
    for (i = 0; i < m->count && !m->failed; i++) {
      changed |= rm_group_try(&g, i);
    }
    rm_live_free(&g.live);
  }
  rm_cfg_free(&g.a.g);
  rm_defs_free(&g.a.d);
  if (changed && !m->failed && rm_group_sort(&g.a)) {
    rm_assoc_splice(&g.a);
  } else if (changed) {
    m->failed = 1;
  }
  free(g.a.extra);
  free(g.a.extra_at);
  free(g.keys);
  return changed && !m->failed;
}
