#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  int from;
  int to;
  int order;
} RmMove;

typedef struct {
  RmFunc *m;
  const RmCfg *g;
  int *defs;
  int *inside;
  int *stamp;
  int now;
  unsigned char *moved;
  RmMove *list;
  int count;
  int calls;
  int cheap;
} RmHoist;

static int rm_cheap_to_repeat(const RmInst *in);

static int rm_inside(const RmHoist *h, int reg) {
  int r = reg - RM_VREG0;
  return h->stamp[r] == h->now ? h->inside[r] : 0;
}

static void rm_count_inside(RmHoist *h, int loop) {
  const RmFunc *m = h->m;
  int k;
  int i;
  h->calls = 0;
  h->cheap = 0;
  for (k = rm_cfg_next_block(h->g, loop, -1); k >= 0;
       k = rm_cfg_next_block(h->g, loop, k)) {
    for (i = h->g->b.first[k]; i <= h->g->b.last[k]; i++) {
      int regs[40];
      int n = h->moved[i] ? 0 : rm_defs(&m->code[i], regs);
      int j;
      h->calls |= m->code[i].kind == RM_CALL;
      h->cheap += n == 1 && rm_is_vreg(regs[0]) &&
                  h->defs[regs[0] - RM_VREG0] == 1 &&
                  rm_cheap_to_repeat(&m->code[i]);
      for (j = 0; j < n; j++) {
        int r = regs[j] - RM_VREG0;
        if (!rm_is_vreg(regs[j])) {
          continue;
        }
        if (h->stamp[r] != h->now) {
          h->stamp[r] = h->now;
          h->inside[r] = 0;
        }
        h->inside[r]++;
      }
    }
    rm_work(h->m, h->g->b.last[k] - h->g->b.first[k] + 1);
  }
}

static int rm_outside(const RmHoist *h, int reg) {
  return reg == RISCV_ZERO || reg == RM_NONE ||
         (rm_is_vreg(reg) && rm_inside(h, reg) == 0);
}

static int rm_cheap_to_repeat(const RmInst *in) {
  return in->kind == RM_FRAME ||
         (in->kind == RM_LI && in->imm >= -2048 && in->imm <= 2047);
}

static int rm_invariant(const RmHoist *h, const RmInst *in) {
  if ((h->m->thrifty || (h->calls && h->cheap > 1 && !h->m->once)) &&
      rm_cheap_to_repeat(in)) {
    return 0;
  }
  return rm_pure_value(in) && h->defs[in->rd - RM_VREG0] == 1 &&
         rm_outside(h, in->rs1) && rm_outside(h, in->rs2);
}

static int rm_hoist_sweep(RmHoist *h, int loop, int to) {
  int found = 0;
  int k;
  int i;
  for (k = rm_cfg_next_block(h->g, loop, -1); k >= 0;
       k = rm_cfg_next_block(h->g, loop, k)) {
    for (i = h->g->b.first[k]; i <= h->g->b.last[k]; i++) {
      const RmInst *in = &h->m->code[i];
      if (!h->moved[i] && rm_invariant(h, in)) {
        h->moved[i] = 1;
        h->list[h->count].from = i;
        h->list[h->count].to = to;
        h->list[h->count].order = h->count;
        h->count++;
        h->inside[in->rd - RM_VREG0] = 0;
        found++;
      }
    }
    rm_work(h->m, h->g->b.last[k] - h->g->b.first[k] + 1);
  }
  return found;
}

static int rm_compare_moves(const void *a, const void *b) {
  const RmMove *x = a;
  const RmMove *y = b;
  if (x->to != y->to) {
    return x->to < y->to ? -1 : 1;
  }
  return x->order < y->order ? -1 : x->order > y->order;
}

static int rm_apply_moves(RmHoist *h) {
  RmFunc *m = h->m;
  RmInst *out = malloc((size_t)m->cap * sizeof(*out));
  int n = 0;
  int next = 0;
  int i;
  if (!out) {
    return 0;
  }
  qsort(h->list, (size_t)h->count, sizeof(h->list[0]), rm_compare_moves);
  for (i = 0; i <= m->count; i++) {
    while (next < h->count && h->list[next].to == i) {
      out[n] = m->code[h->list[next++].from];
      out[n++].dbg = 0;
    }
    if (i < m->count && !h->moved[i]) {
      out[n++] = m->code[i];
    }
  }
  free(m->code);
  m->code = out;
  m->count = n;
  return 1;
}

static void rm_hoist_loops(RmHoist *h) {
  int rank;
  for (rank = 0; rank < h->g->nloops && !h->m->exhausted; rank++) {
    int loop = rm_cfg_loop_by_rank(h->g, rank);
    int to;
    if (h->g->loop_pre[loop] < 0) {
      continue;
    }
    to = rm_cfg_insert_point(h->m, h->g, h->g->loop_pre[loop]);
    h->now = rank + 1;
    rm_count_inside(h, loop);
    while (rm_hoist_sweep(h, loop, to) && !h->m->exhausted) {
    }
  }
}

int rm_hoist_invariants(RmFunc *m) {
  RmHoist h;
  RmCfg g;
  size_t n = (size_t)(m->nvreg - RM_VREG0) + 1;
  int ok = 1;
  memset(&h, 0, sizeof(h));
  if (!rm_cfg_build(m, &g)) {
    return 0;
  }
  h.m = m;
  h.g = &g;
  h.defs = malloc(n * sizeof(int));
  h.inside = malloc(n * sizeof(int));
  h.stamp = calloc(n, sizeof(int));
  h.moved = calloc((size_t)m->count + 1, 1);
  h.list = malloc(((size_t)m->count + 1) * sizeof(RmMove));
  if (h.defs && h.inside && h.stamp && h.moved && h.list && g.nloops > 0) {
    rm_count_defs(m, h.defs);
    rm_work(m, m->count);
    rm_hoist_loops(&h);
    if (h.count > 0) {
      ok = rm_apply_moves(&h);
    }
  }
  free(h.defs);
  free(h.inside);
  free(h.stamp);
  free(h.moved);
  free(h.list);
  rm_cfg_free(&g);
  return ok && h.count > 0;
}
