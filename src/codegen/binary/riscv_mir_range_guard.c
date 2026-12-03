#include "codegen/binary/riscv_mir_range.h"

#include <stdlib.h>
#include <string.h>

static int rm_use_at(const RmRangeCtx *c, int use) {
  return use < 2 * c->n ? use / 2 : c->extra[use - 2 * c->n].at;
}

static int rm_guard_holds(const RmRangeCtx *c, const RmGuard *g, int at) {
  int block = c->block_of[at];
  int e;
  if (block == g->block && at <= g->pos) {
    return 0;
  }
  if (block != g->block &&
      (g->late || c->taint[block] ||
       !rm_range_dominates(c, g->block, block))) {
    return 0;
  }
  for (e = c->def_start[g->value]; e < c->def_start[g->value + 1]; e++) {
    int d = c->def_at[e];
    if (c->block_of[d] == block && d < at &&
        (block != g->block || d > g->pos)) {
      return 0;
    }
  }
  return 1;
}

static void rm_taint_push(RmRangeCtx *c, const RmGuard *g, int block,
                          int *tail) {
  if (block == RM_NONE || block == g->block || c->taint[block] ||
      !rm_range_dominates(c, g->block, block)) {
    return;
  }
  c->taint[block] = 1;
  c->stack[(*tail)++] = block;
}

static int rm_guard_taint(RmRangeCtx *c, RmGuard *g) {
  int head = 0;
  int tail = 0;
  int e;
  for (e = c->def_start[g->value]; e < c->def_start[g->value + 1]; e++) {
    int d = c->def_at[e];
    int block = c->block_of[d];
    if (block == g->block) {
      g->late |= d > g->pos;
    } else if (rm_range_dominates(c, g->block, block)) {
      rm_taint_push(c, g, c->succ[2 * block], &tail);
      rm_taint_push(c, g, c->succ[2 * block + 1], &tail);
    }
  }
  while (head < tail) {
    int block = c->stack[head++];
    rm_taint_push(c, g, c->succ[2 * block], &tail);
    rm_taint_push(c, g, c->succ[2 * block + 1], &tail);
  }
  return tail;
}

static int rm_guard_link(RmRangeCtx *c, int use, int guard) {
  if (c->link_count == c->link_cap) {
    int cap = c->link_cap ? c->link_cap * 2 : 64;
    RmGuardLink *grown = realloc(c->links, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    c->links = grown;
    c->link_cap = cap;
  }
  c->links[c->link_count].guard = guard;
  c->links[c->link_count].next = c->use_first[use];
  c->use_first[use] = c->link_count++;
  return 1;
}

static int rm_guard_attach(RmRangeCtx *c, int index) {
  RmGuard *g = &c->guards[index];
  int marked = rm_guard_taint(c, g);
  int ok = 1;
  int e;
  int k;
  int uses = c->use_start[g->value + 1] - c->use_start[g->value];
  if (!rm_range_spend(c, (int64_t)marked + uses)) {
    ok = 0;
  }
  for (e = c->use_start[g->value]; ok && e < c->use_start[g->value + 1];
       e++) {
    int use = c->use_at[e];
    if (rm_guard_holds(c, g, rm_use_at(c, use))) {
      ok = rm_guard_link(c, use, index);
    }
  }
  for (k = 0; k < marked; k++) {
    c->taint[c->stack[k]] = 0;
  }
  return ok;
}

static int rm_guard_add(RmRangeCtx *c, const RmGuard *g) {
  if (g->value == RM_NONE ||
      c->guards_of[g->value] >= RM_RANGE_GUARDS_PER_VALUE) {
    return 1;
  }
  if (c->guard_count == c->guard_cap) {
    int cap = c->guard_cap ? c->guard_cap * 2 : 32;
    RmGuard *grown = realloc(c->guards, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    c->guards = grown;
    c->guard_cap = cap;
  }
  c->guards[c->guard_count] = *g;
  c->guards_of[g->value]++;
  return rm_guard_attach(c, c->guard_count++);
}

static int rm_rel_negate(int rel) {
  switch (rel) {
  case RM_RC_LT:
    return RM_RC_GE;
  case RM_RC_LE:
    return RM_RC_GT;
  case RM_RC_GT:
    return RM_RC_LE;
  case RM_RC_GE:
    return RM_RC_LT;
  case RM_RC_EQ:
    return RM_RC_NE;
  default:
    return RM_RC_EQ;
  }
}

static int rm_rel_swap(int rel) {
  switch (rel) {
  case RM_RC_LT:
    return RM_RC_GT;
  case RM_RC_LE:
    return RM_RC_GE;
  case RM_RC_GT:
    return RM_RC_LT;
  case RM_RC_GE:
    return RM_RC_LE;
  default:
    return rel;
  }
}

static int rm_edge_guards(RmRangeCtx *c, int to, int at, int rel,
                          int is_unsigned) {
  RmGuard g;
  int x = c->opv[2 * at];
  int y = c->opv[2 * at + 1];
  memset(&g, 0, sizeof(g));
  if (x == y) {
    return 1;
  }
  g.block = to;
  g.pos = c->first[to] - 1;
  g.at = at;
  g.is_unsigned = (unsigned char)is_unsigned;
  g.value = x;
  g.rel = (unsigned char)rel;
  g.other = 1;
  if (!rm_guard_add(c, &g)) {
    return 0;
  }
  g.value = y;
  g.rel = (unsigned char)rm_rel_swap(rel);
  g.other = 0;
  return rm_guard_add(c, &g);
}

static int rm_truth_guard(RmRangeCtx *c, int to, int at, int rel) {
  RmGuard g;
  memset(&g, 0, sizeof(g));
  g.block = to;
  g.pos = c->first[to] - 1;
  g.at = at;
  g.value = c->opv[2 * at];
  g.rel = (unsigned char)rel;
  g.fixed = 1;
  g.bound = rm_range_point(0);
  return rm_guard_add(c, &g);
}

static int rm_branch_compare(const RmRangeCtx *c, int block, int last) {
  int flag = c->opv[2 * last];
  int p;
  int j;
  if (flag == RM_NONE ||
      c->def_start[flag + 1] - c->def_start[flag] != 1) {
    return RM_NONE;
  }
  p = c->def_at[c->def_start[flag]];
  if (c->block_of[p] != block || p >= last || c->code[p] < RM_RC_LT ||
      c->code[p] > RM_RC_NE) {
    return RM_NONE;
  }
  for (j = p + 1; j < last; j++) {
    if (c->dest[j] != RM_NONE &&
        (c->dest[j] == c->opv[2 * p] || c->dest[j] == c->opv[2 * p + 1])) {
      return RM_NONE;
    }
  }
  return p;
}

static int rm_single_entry(const RmRangeCtx *c, int to, int other) {
  return to != RM_NONE && to != other &&
         c->pred_start[to + 1] - c->pred_start[to] == 1;
}

static int rm_branch_guards(RmRangeCtx *c, int block, int last) {
  const IRInstruction *in = &c->fn->instructions[last];
  int taken = c->succ[2 * block];
  int next = c->succ[2 * block + 1];
  int at = last;
  int rel = RM_RC_NE;
  int is_unsigned = 0;
  int plain = 0;
  if (in->op == IR_OP_BRANCH_ZERO) {
    int p = rm_branch_compare(c, block, last);
    plain = p == RM_NONE;
    if (!plain) {
      at = p;
      rel = c->code[p];
      is_unsigned = c->fn->instructions[p].is_unsigned != 0;
    }
  }
  if (plain) {
    return (!rm_single_entry(c, taken, next) ||
            rm_truth_guard(c, taken, at, RM_RC_EQ)) &&
           (!rm_single_entry(c, next, taken) ||
            rm_truth_guard(c, next, at, RM_RC_NE));
  }
  return (!rm_single_entry(c, taken, next) ||
          rm_edge_guards(c, taken, at, rm_rel_negate(rel), is_unsigned)) &&
         (!rm_single_entry(c, next, taken) ||
          rm_edge_guards(c, next, at, rel, is_unsigned));
}

int rm_range_guards(RmRangeCtx *c) {
  int uses = 2 * c->n + c->nx;
  int b;
  int k;
  c->use_first = malloc(((size_t)uses + 1) * sizeof(int));
  c->guards_of = calloc((size_t)c->nv + 1, 1);
  if (!c->use_first || !c->guards_of) {
    return 0;
  }
  for (k = 0; k < uses; k++) {
    c->use_first[k] = RM_NONE;
  }
  for (b = 0; b < c->nb; b++) {
    int last = c->first[b + 1] - 1;
    const IRInstruction *in = &c->fn->instructions[last];
    if (c->pre[b] == RM_NONE ||
        (in->op != IR_OP_BRANCH_ZERO && in->op != IR_OP_BRANCH_EQ)) {
      continue;
    }
    if (!rm_branch_guards(c, b, last)) {
      return 0;
    }
  }
  return 1;
}

uint64_t rm_range_floor(RmRangeCtx *c, int use) {
  uint64_t floor = 0;
  int e;
  for (e = c->use_first[use]; e != RM_NONE; e = c->links[e].next) {
    const RmGuard *g = &c->guards[c->links[e].guard];
    RmRange other = g->fixed ? g->bound
                             : rm_range_use(c, 2 * g->at + g->other, 1);
    uint64_t here = 0;
    if (rm_range_empty(other)) {
      continue;
    }
    if (g->rel == RM_RC_NE && other.lo == 0 && other.hi == 0) {
      here = 1;
    } else if (g->is_unsigned && g->rel == RM_RC_GE && other.lo >= 1) {
      here = (uint64_t)other.lo;
    } else if (g->is_unsigned && g->rel == RM_RC_GT && other.lo >= 0) {
      here = (uint64_t)other.lo + 1;
    }
    if (here > floor) {
      floor = here;
    }
  }
  return floor;
}

RmRange rm_range_use(RmRangeCtx *c, int use, int depth) {
  int value;
  RmRange r;
  int e;
  if (use < 2 * c->n) {
    value = c->opv[use];
    if (value == RM_NONE) {
      return c->opr[use];
    }
  } else {
    const RmExtraUse *x = &c->extra[use - 2 * c->n];
    value = x->value;
    if (value == RM_NONE) {
      return x->fixed;
    }
  }
  r = c->x[value];
  if (depth >= 2) {
    return r;
  }
  for (e = c->use_first[use]; e != RM_NONE && !rm_range_empty(r);
       e = c->links[e].next) {
    const RmGuard *g = &c->guards[c->links[e].guard];
    RmRange other = g->fixed
                        ? g->bound
                        : rm_range_use(c, 2 * g->at + g->other, depth + 1);
    r = rm_range_meet(r, rm_range_guard(g->rel, g->is_unsigned, r, other));
  }
  return r;
}
