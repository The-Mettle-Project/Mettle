#include "codegen/binary/riscv_mir_egraph.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  int block;
  int var;
} RgSeed;

typedef struct {
  RgSeed *v;
  int n;
  int cap;
} RgSeeds;

typedef struct {
  int dst;
  int src;
  int64_t imm;
  int is_const;
  int at;
} RgCopy;

typedef struct {
  RgCopy *v;
  int n;
  int cap;
} RgCopies;

typedef struct {
  RgOut *o;
  const int *tmp;
  RgList code;
  RgCopies copies;
  RgCopies later;
  int *phi_of;
  int *def_at;
  int *def_stamp;
  int plan_early;
  int early;
} RgAssembly;

void rg_ssa_free(RgSsa *s) {
  rm_cfg_free(&s->g);
  free(s->pre);
  free(s->post);
  free(s->walk);
  free(s->child_start);
  free(s->child_list);
  free(s->phi_start);
  free(s->phi_var);
  free(s->arg_start);
  memset(s, 0, sizeof(*s));
}

int rg_ssa_dominates(const RgSsa *s, int a, int b) {
  return s->pre[a] <= s->pre[b] && s->post[b] <= s->post[a];
}

int rg_ssa_pred_count(const RgSsa *s, int block) {
  return s->g.pred_start[block + 1] - s->g.pred_start[block];
}

int rg_ssa_pred(const RgSsa *s, int block, int slot) {
  return s->g.pred_list[s->g.pred_start[block] + slot];
}

static int rg_shape_ok(const RgSsa *s) {
  const RmCfg *g = &s->g;
  int k;
  if (g->b.count < 1 || g->b.count > RG_MAX_BLOCKS ||
      g->reachable != g->b.count || rg_ssa_pred_count(s, 0) != 0) {
    return 0;
  }
  for (k = 0; k < g->b.count; k++) {
    if (g->b.succ[k][0] >= 0 && g->b.succ[k][0] == g->b.succ[k][1]) {
      return 0;
    }
  }
  return 1;
}

static int rg_dom_children(RgSsa *s) {
  int n = s->nblock;
  int *fill = calloc((size_t)n + 1, sizeof(int));
  int k;
  s->child_start = calloc((size_t)n + 2, sizeof(int));
  s->child_list = malloc(((size_t)n + 1) * sizeof(int));
  if (!fill || !s->child_start || !s->child_list) {
    free(fill);
    return 0;
  }
  for (k = 1; k < n; k++) {
    s->child_start[s->g.idom[k] + 1]++;
  }
  for (k = 0; k < n; k++) {
    s->child_start[k + 1] += s->child_start[k];
  }
  for (k = 1; k < n; k++) {
    int parent = s->g.idom[k];
    s->child_list[s->child_start[parent] + fill[parent]++] = k;
  }
  free(fill);
  return 1;
}

static int rg_dom_walk(RgSsa *s) {
  int n = s->nblock;
  int *stack = malloc(((size_t)n + 1) * sizeof(int));
  int *next = calloc((size_t)n + 1, sizeof(int));
  int depth = 0;
  int clock = 0;
  int order = 0;
  s->pre = malloc(((size_t)n + 1) * sizeof(int));
  s->post = malloc(((size_t)n + 1) * sizeof(int));
  s->walk = malloc(((size_t)n + 1) * sizeof(int));
  if (!stack || !next || !s->pre || !s->post || !s->walk) {
    free(stack);
    free(next);
    return 0;
  }
  stack[depth++] = 0;
  s->pre[0] = clock++;
  s->walk[order++] = 0;
  while (depth > 0) {
    int top = stack[depth - 1];
    int at = s->child_start[top] + next[top];
    if (at < s->child_start[top + 1]) {
      int child = s->child_list[at];
      next[top]++;
      s->pre[child] = clock++;
      s->walk[order++] = child;
      stack[depth++] = child;
    } else {
      s->post[top] = clock++;
      depth--;
    }
  }
  free(stack);
  free(next);
  return order == n;
}

static int rg_frontier_pass(const RgSsa *s, int *start, int *list, int *fill,
                            int *stamp) {
  const RmCfg *g = &s->g;
  int total = 0;
  int b;
  int p;
  for (b = 0; b < s->nblock; b++) {
    if (rg_ssa_pred_count(s, b) < 2) {
      continue;
    }
    for (p = g->pred_start[b]; p < g->pred_start[b + 1]; p++) {
      int runner = g->pred_list[p];
      while (runner != g->idom[b] && stamp[runner] != b + 1) {
        stamp[runner] = b + 1;
        if (list) {
          list[start[runner] + fill[runner]++] = b;
        } else {
          start[runner + 1]++;
        }
        total++;
        runner = g->idom[runner];
      }
    }
  }
  return total;
}

static int rg_frontiers(const RgSsa *s, int **start_out, int **list_out) {
  int n = s->nblock;
  int *start = calloc((size_t)n + 2, sizeof(int));
  int *fill = calloc((size_t)n + 1, sizeof(int));
  int *stamp = calloc((size_t)n + 1, sizeof(int));
  int *list = NULL;
  int total;
  int k;
  if (!start || !fill || !stamp) {
    free(start);
    free(fill);
    free(stamp);
    return 0;
  }
  total = rg_frontier_pass(s, start, NULL, fill, stamp);
  for (k = 0; k < n; k++) {
    start[k + 1] += start[k];
  }
  list = malloc(((size_t)total + 1) * sizeof(int));
  if (list) {
    memset(stamp, 0, ((size_t)n + 1) * sizeof(int));
    rg_frontier_pass(s, start, list, fill, stamp);
  }
  free(fill);
  free(stamp);
  if (!list) {
    free(start);
    return 0;
  }
  *start_out = start;
  *list_out = list;
  return 1;
}

static int rg_seed_push(RgSeeds *seeds, int block, int var) {
  if (seeds->n == seeds->cap) {
    int cap = seeds->cap ? seeds->cap * 2 : 64;
    RgSeed *grown = realloc(seeds->v, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    seeds->v = grown;
    seeds->cap = cap;
  }
  seeds->v[seeds->n].block = block;
  seeds->v[seeds->n].var = var;
  seeds->n++;
  return seeds->n <= RG_MAX_PHIS;
}

typedef struct {
  const RgSsa *s;
  const RmLive *live;
  const int *df_start;
  const int *df_list;
  int *def_start;
  int *def_list;
  int *phi_stamp;
  int *work_stamp;
  int *work;
  RgSeeds seeds;
} RgPlacer;

static int rg_def_blocks(RgPlacer *pl, const int *defs) {
  const RmFunc *m = pl->s->m;
  int n = m->nvreg - RM_VREG0;
  int *fill = calloc((size_t)n + 1, sizeof(int));
  int i;
  pl->def_start = calloc((size_t)n + 2, sizeof(int));
  pl->def_list = malloc(((size_t)m->count + 1) * sizeof(int));
  if (!fill || !pl->def_start || !pl->def_list) {
    free(fill);
    return 0;
  }
  for (i = 0; i < n; i++) {
    pl->def_start[i + 1] = pl->def_start[i] + (defs[i] > 1 ? defs[i] : 0);
  }
  for (i = 0; i < m->count; i++) {
    int regs[40];
    int count = rm_defs(&m->code[i], regs);
    int k;
    for (k = 0; k < count; k++) {
      int v = regs[k] - RM_VREG0;
      if (rm_is_vreg(regs[k]) && defs[v] > 1) {
        pl->def_list[pl->def_start[v] + fill[v]++] = pl->s->g.b.block_of[i];
      }
    }
  }
  free(fill);
  return 1;
}

static int rg_place_var(RgPlacer *pl, int v) {
  int var = v + RM_VREG0;
  int depth = 0;
  int k;
  for (k = pl->def_start[v]; k < pl->def_start[v + 1]; k++) {
    int block = pl->def_list[k];
    if (pl->work_stamp[block] != var) {
      pl->work_stamp[block] = var;
      pl->work[depth++] = block;
    }
  }
  while (depth > 0) {
    int x = pl->work[--depth];
    for (k = pl->df_start[x]; k < pl->df_start[x + 1]; k++) {
      int y = pl->df_list[k];
      if (pl->phi_stamp[y] == var) {
        continue;
      }
      pl->phi_stamp[y] = var;
      if (rm_bit(pl->live->in + (size_t)y * pl->live->words, rm_node(var)) &&
          !rg_seed_push(&pl->seeds, y, var)) {
        return 0;
      }
      if (pl->work_stamp[y] != var) {
        pl->work_stamp[y] = var;
        pl->work[depth++] = y;
      }
    }
  }
  return 1;
}

static int rg_sort_phis(RgSsa *s, const RgSeeds *seeds) {
  int n = s->nblock;
  int *fill = calloc((size_t)n + 1, sizeof(int));
  int k;
  s->nphi = seeds->n;
  s->phi_start = calloc((size_t)n + 2, sizeof(int));
  s->phi_var = malloc(((size_t)seeds->n + 1) * sizeof(int));
  s->arg_start = malloc(((size_t)seeds->n + 2) * sizeof(int));
  if (!fill || !s->phi_start || !s->phi_var || !s->arg_start) {
    free(fill);
    return 0;
  }
  for (k = 0; k < seeds->n; k++) {
    s->phi_start[seeds->v[k].block + 1]++;
  }
  for (k = 0; k < n; k++) {
    s->phi_start[k + 1] += s->phi_start[k];
  }
  for (k = 0; k < seeds->n; k++) {
    int block = seeds->v[k].block;
    s->phi_var[s->phi_start[block] + fill[block]++] = seeds->v[k].var;
  }
  s->nargs = 0;
  for (k = 0; k < n; k++) {
    int q;
    for (q = s->phi_start[k]; q < s->phi_start[k + 1]; q++) {
      s->arg_start[q] = s->nargs;
      s->nargs += rg_ssa_pred_count(s, k);
    }
  }
  s->arg_start[seeds->n] = s->nargs;
  free(fill);
  return 1;
}

static int rg_entry_clean(const RmLive *live) {
  int node;
  for (node = 32; node < live->nodes; node++) {
    if (rm_bit(live->in, node)) {
      return 0;
    }
  }
  return 1;
}

static int rg_place_phis(RgSsa *s) {
  const RmFunc *m = s->m;
  int n = m->nvreg - RM_VREG0;
  RgPlacer pl;
  RmLive live;
  int *df_start = NULL;
  int *df_list = NULL;
  int *defs = malloc(((size_t)n + 1) * sizeof(int));
  int ok = defs != NULL;
  int v;
  memset(&pl, 0, sizeof(pl));
  memset(&live, 0, sizeof(live));
  ok = ok && rm_live_build(m, &s->g.b, &live) && rg_entry_clean(&live);
  ok = ok && rg_frontiers(s, &df_start, &df_list);
  pl.s = s;
  pl.live = &live;
  pl.df_start = df_start;
  pl.df_list = df_list;
  pl.phi_stamp = calloc((size_t)s->nblock + 1, sizeof(int));
  pl.work_stamp = calloc((size_t)s->nblock + 1, sizeof(int));
  pl.work = malloc(((size_t)s->nblock + 1) * sizeof(int));
  ok = ok && pl.phi_stamp && pl.work_stamp && pl.work;
  if (ok) {
    rm_count_defs(m, defs);
    ok = rg_def_blocks(&pl, defs);
  }
  for (v = 0; ok && v < n; v++) {
    if (defs[v] > 1) {
      ok = rg_place_var(&pl, v);
    }
  }
  ok = ok && rg_sort_phis(s, &pl.seeds);
  rm_live_free(&live);
  free(df_start);
  free(df_list);
  free(defs);
  free(pl.def_start);
  free(pl.def_list);
  free(pl.phi_stamp);
  free(pl.work_stamp);
  free(pl.work);
  free(pl.seeds.v);
  return ok;
}

int rg_ssa_build(RgSsa *s, const RmFunc *m) {
  memset(s, 0, sizeof(*s));
  s->m = m;
  if (m->count < 1 || m->count > RG_MAX_INSTRUCTIONS ||
      !rm_cfg_build(m, &s->g)) {
    return 0;
  }
  s->nblock = s->g.b.count;
  if (!rg_shape_ok(s) || !rg_dom_children(s) || !rg_dom_walk(s) ||
      !rg_place_phis(s)) {
    rg_ssa_free(s);
    return 0;
  }
  return 1;
}

int rg_list_push(RgList *l, const RmInst *in) {
  if (l->n == l->cap) {
    int cap = l->cap ? l->cap * 2 : 8;
    RmInst *grown = realloc(l->v, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    l->v = grown;
    l->cap = cap;
  }
  l->v[l->n++] = *in;
  return 1;
}

static int rg_copy_push(RgCopies *c, int dst, int src, int64_t imm,
                        int is_const) {
  if (c->n == c->cap) {
    int cap = c->cap ? c->cap * 2 : 16;
    RgCopy *grown = realloc(c->v, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    c->v = grown;
    c->cap = cap;
  }
  c->v[c->n].dst = dst;
  c->v[c->n].src = src;
  c->v[c->n].imm = imm;
  c->v[c->n].is_const = is_const;
  c->v[c->n].at = -1;
  c->n++;
  return 1;
}

static int rg_emit_copy(RgList *out, const RgCopy *c) {
  RmInst in;
  if (c->is_const) {
    rm_fill(&in, RM_LI, RISCV_OP_INVALID, c->dst, RM_NONE, RM_NONE, c->imm,
            RM_NONE);
  } else {
    rm_fill(&in, RM_MV, RISCV_OP_INVALID, c->dst, c->src, RM_NONE, 0, RM_NONE);
  }
  return rg_list_push(out, &in);
}

int rg_ssa_slot(const RgSsa *s, int pred, int block) {
  int count = rg_ssa_pred_count(s, block);
  int j;
  for (j = 0; j < count; j++) {
    if (rg_ssa_pred(s, block, j) == pred) {
      return j;
    }
  }
  return -1;
}

static int rg_edge_copies(RgAssembly *a, RgCopies *list, int pred,
                          int block) {
  const RgSsa *s = a->o->s;
  int slot = block < 0 ? -1 : rg_ssa_slot(s, pred, block);
  int q;
  list->n = 0;
  if (slot < 0) {
    return 1;
  }
  for (q = s->phi_start[block]; q < s->phi_start[block + 1]; q++) {
    int at = s->arg_start[q] + slot;
    if (!rg_copy_push(list, a->tmp[q], a->o->arg_reg[at], a->o->arg_imm[at],
                      a->o->arg_const[at])) {
      return 0;
    }
  }
  return 1;
}

static void rg_note_defs(RgAssembly *a, int block) {
  const RgList *body = &a->o->body[block];
  int i;
  for (i = 0; i < body->n; i++) {
    int regs[40];
    int n = rm_defs(&body->v[i], regs);
    int k;
    for (k = 0; k < n; k++) {
      if (rm_is_vreg(regs[k])) {
        a->def_stamp[regs[k] - RM_VREG0] = block + 1;
        a->def_at[regs[k] - RM_VREG0] = i;
      }
    }
  }
}

static int rg_defined_at(const RgAssembly *a, int block, int reg) {
  int v = reg - RM_VREG0;
  return rm_is_vreg(reg) && a->def_stamp[v] == block + 1 ? a->def_at[v] : -1;
}

static void rg_plan_early(RgAssembly *a, RgCopies *list, int pred, int block) {
  const RgSsa *s = a->o->s;
  int slot = block < 0 ? -1 : rg_ssa_slot(s, pred, block);
  int k;
  for (k = 0; slot >= 0 && k < list->n; k++) {
    RgCopy *c = &list->v[k];
    int q = c->is_const || !rm_is_vreg(c->src)
                ? -1
                : a->phi_of[c->src - RM_VREG0];
    int arg;
    if (q < s->phi_start[block] || q >= s->phi_start[block + 1]) {
      continue;
    }
    arg = s->arg_start[q] + slot;
    if (!a->o->arg_const[arg] && a->o->arg_reg[arg] != c->src) {
      c->at = rg_defined_at(a, pred, a->o->arg_reg[arg]);
      a->early |= c->at >= 0;
    }
  }
}

static int rg_emit_early(RgAssembly *a, const RgCopies *list, int at) {
  int k;
  for (k = 0; k < list->n; k++) {
    if (list->v[k].at == at && !rg_emit_copy(&a->code, &list->v[k])) {
      return 0;
    }
  }
  return 1;
}

static int rg_flush_edge(RgAssembly *a, const RgCopies *list) {
  int k;
  for (k = 0; k < list->n; k++) {
    if (list->v[k].at < 0 && !rg_emit_copy(&a->code, &list->v[k])) {
      return 0;
    }
  }
  return 1;
}

static int rg_head_copies(RgAssembly *a, int block) {
  const RgSsa *s = a->o->s;
  int q;
  for (q = s->phi_start[block]; q < s->phi_start[block + 1]; q++) {
    RgCopy c;
    c.dst = a->o->phi_dst[q];
    c.src = a->tmp[q];
    c.imm = 0;
    c.is_const = 0;
    c.at = -1;
    if (!rg_emit_copy(&a->code, &c)) {
      return 0;
    }
  }
  return 1;
}

static int rg_assemble_block(RgAssembly *a, int block) {
  const RgSsa *s = a->o->s;
  const RgList *body = &a->o->body[block];
  int branch = a->o->has_term[block] &&
               a->o->term[block].kind == RM_BRANCH;
  int taken = s->g.b.succ[block][0];
  int next = branch ? s->g.b.succ[block][1] : -1;
  int at = 0;
  int i;
  if (!rg_edge_copies(a, &a->copies, block, taken) ||
      !rg_edge_copies(a, &a->later, block, next)) {
    return 0;
  }
  a->early = 0;
  if (a->plan_early) {
    rg_note_defs(a, block);
    rg_plan_early(a, &a->copies, block, taken);
    rg_plan_early(a, &a->later, block, next);
  }
  if (body->n > 0 && body->v[0].kind == RM_LABEL) {
    if (!rg_list_push(&a->code, &body->v[0])) {
      return 0;
    }
    at = 1;
  }
  if (!rg_head_copies(a, block)) {
    return 0;
  }
  for (i = at; i < body->n; i++) {
    if (a->early && (!rg_emit_early(a, &a->copies, i) ||
                     !rg_emit_early(a, &a->later, i))) {
      return 0;
    }
    if (!rg_list_push(&a->code, &body->v[i])) {
      return 0;
    }
  }
  if (!rg_flush_edge(a, &a->copies)) {
    return 0;
  }
  if (a->o->has_term[block] && !rg_list_push(&a->code, &a->o->term[block])) {
    return 0;
  }
  return rg_flush_edge(a, &a->later);
}

static int rg_assemble(RgAssembly *a) {
  int n = a->o->s->nblock;
  int k;
  a->code.n = 0;
  for (k = 0; k < n; k++) {
    if (!rg_assemble_block(a, k)) {
      return 0;
    }
  }
  return 1;
}

typedef struct {
  RmFunc *m;
  RmInst *code;
  int count;
  RmBlocks blocks;
  RmLive live;
  int *parent;
  int *def_head;
  int *def_tail;
  int *def_next;
  int64_t budget;
} RgWeb;

static int rg_web_find(const RgWeb *w, int reg) {
  int v = reg - RM_VREG0;
  while (w->parent[v] != v) {
    w->parent[v] = w->parent[w->parent[v]];
    v = w->parent[v];
  }
  return v + RM_VREG0;
}

static int rg_web_is(const RgWeb *w, int reg, int root) {
  return rm_is_vreg(reg) && rg_web_find(w, reg) == root;
}

static int rg_web_touches(const RgWeb *w, const int *regs, int n, int root) {
  int k;
  for (k = 0; k < n; k++) {
    if (rg_web_is(w, regs[k], root)) {
      return 1;
    }
  }
  return 0;
}

static int rg_web_live_after(RgWeb *w, int root, int at) {
  int block = w->blocks.block_of[at];
  int i;
  for (i = at + 1; i <= w->blocks.last[block]; i++) {
    int regs[40];
    w->budget--;
    if (rg_web_touches(w, regs, rm_uses(&w->code[i], regs), root)) {
      return 1;
    }
    if (rg_web_touches(w, regs, rm_defs(&w->code[i], regs), root)) {
      return 0;
    }
  }
  return rm_bit(w->live.out + (size_t)block * w->live.words, rm_node(root));
}

static int rg_web_clobbers(RgWeb *w, int writer, int other) {
  int at;
  for (at = w->def_head[writer - RM_VREG0]; at >= 0; at = w->def_next[at]) {
    const RmInst *in = &w->code[at];
    if (in->kind == RM_MV && rg_web_is(w, in->rs1, other)) {
      continue;
    }
    if (rg_web_live_after(w, other, at)) {
      return 1;
    }
  }
  return 0;
}

static void rg_web_join_live(uint64_t *sets, size_t words, int blocks,
                             int keep, int gone) {
  int k;
  for (k = 0; k < blocks; k++) {
    uint64_t *set = sets + (size_t)k * words;
    if (rm_bit(set, rm_node(gone))) {
      rm_bit_set(set, rm_node(keep));
    }
  }
}

static void rg_web_merge(RgWeb *w, int a, int b) {
  int keep;
  int gone;
  if (!rm_is_vreg(a) || !rm_is_vreg(b) || w->budget <= 0) {
    return;
  }
  keep = rg_web_find(w, a);
  gone = rg_web_find(w, b);
  if (keep == gone || rg_web_clobbers(w, keep, gone) ||
      rg_web_clobbers(w, gone, keep)) {
    return;
  }
  w->parent[gone - RM_VREG0] = keep - RM_VREG0;
  if (w->def_head[gone - RM_VREG0] >= 0) {
    if (w->def_head[keep - RM_VREG0] < 0) {
      w->def_head[keep - RM_VREG0] = w->def_head[gone - RM_VREG0];
    } else {
      w->def_next[w->def_tail[keep - RM_VREG0]] = w->def_head[gone - RM_VREG0];
    }
    w->def_tail[keep - RM_VREG0] = w->def_tail[gone - RM_VREG0];
  }
  rg_web_join_live(w->live.in, w->live.words, w->blocks.count, keep, gone);
  rg_web_join_live(w->live.out, w->live.words, w->blocks.count, keep, gone);
  w->budget -= w->blocks.count;
}

static int rg_web_open(RgWeb *w, RmFunc *m, RmInst *code, int count) {
  RmFunc staged = *m;
  int n = m->nvreg - RM_VREG0;
  int i;
  memset(w, 0, sizeof(*w));
  w->m = m;
  w->code = code;
  w->count = count;
  w->budget = RM_WORK_BASE + (int64_t)RM_WORK_PER_INSTRUCTION * count / 4;
  staged.code = code;
  staged.count = count;
  if (!rm_blocks_build(&staged, &w->blocks)) {
    return 0;
  }
  if (!rm_live_build(&staged, &w->blocks, &w->live)) {
    rm_blocks_free(&w->blocks);
    return 0;
  }
  w->parent = malloc(((size_t)n + 1) * sizeof(int));
  w->def_head = malloc(((size_t)n + 1) * sizeof(int));
  w->def_tail = malloc(((size_t)n + 1) * sizeof(int));
  w->def_next = malloc(((size_t)count + 1) * sizeof(int));
  if (!w->parent || !w->def_head || !w->def_tail || !w->def_next) {
    return 0;
  }
  for (i = 0; i < n; i++) {
    w->parent[i] = i;
    w->def_head[i] = -1;
    w->def_tail[i] = -1;
  }
  for (i = 0; i < count; i++) {
    int v = code[i].rd - RM_VREG0;
    int regs[40];
    w->def_next[i] = -1;
    if (!rg_web_touches(w, regs, rm_defs(&code[i], regs), code[i].rd)) {
      continue;
    }
    if (w->def_head[v] < 0) {
      w->def_head[v] = i;
    } else {
      w->def_next[w->def_tail[v]] = i;
    }
    w->def_tail[v] = i;
  }
  return 1;
}

static void rg_web_close(RgWeb *w) {
  rm_live_free(&w->live);
  rm_blocks_free(&w->blocks);
  free(w->parent);
  free(w->def_head);
  free(w->def_tail);
  free(w->def_next);
}

static int rg_web_rename(const RgWeb *w, int reg) {
  return rm_is_vreg(reg) ? rg_web_find(w, reg) : reg;
}

static int rg_web_apply(RgWeb *w) {
  int kept = 0;
  int i;
  for (i = 0; i < w->count; i++) {
    RmInst *in = &w->code[i];
    in->rd = rg_web_rename(w, in->rd);
    in->rs1 = rg_web_rename(w, in->rs1);
    in->rs2 = rg_web_rename(w, in->rs2);
    if (in->kind != RM_MV || in->rd != in->rs1) {
      w->code[kept++] = *in;
    }
  }
  return kept;
}

static int rg_coalesce(RgAssembly *a) {
  const RgOut *o = a->o;
  const RgSsa *s = o->s;
  RgWeb w;
  int q;
  if (rm_pass_skipped("graph-webs")) {
    return 1;
  }
  if (!rg_web_open(&w, o->m, a->code.v, a->code.n)) {
    rg_web_close(&w);
    return 0;
  }
  for (q = 0; q < s->nphi; q++) {
    int at;
    rg_web_merge(&w, o->phi_dst[q], a->tmp[q]);
    for (at = s->arg_start[q]; at < s->arg_start[q + 1]; at++) {
      if (!o->arg_const[at]) {
        rg_web_merge(&w, o->phi_dst[q], o->arg_reg[at]);
        rg_web_merge(&w, a->tmp[q], o->arg_reg[at]);
      }
    }
  }
  a->code.n = rg_web_apply(&w);
  rm_work(o->m, a->code.n);
  rg_web_close(&w);
  return 1;
}

static int rg_assembly_tables(RgAssembly *a) {
  const RgOut *o = a->o;
  size_t n = (size_t)(o->m->nvreg - RM_VREG0) + 1;
  size_t v;
  int q;
  a->plan_early = !rm_pass_skipped("graph-early-copies");
  a->phi_of = malloc(n * sizeof(int));
  a->def_at = malloc(n * sizeof(int));
  a->def_stamp = calloc(n, sizeof(int));
  if (!a->phi_of || !a->def_at || !a->def_stamp) {
    return 0;
  }
  for (v = 0; v < n; v++) {
    a->phi_of[v] = -1;
  }
  for (q = 0; q < o->s->nphi; q++) {
    a->phi_of[o->phi_dst[q] - RM_VREG0] = q;
  }
  return 1;
}

int rg_ssa_leave(RgOut *o) {
  const RgSsa *s = o->s;
  RgAssembly a;
  int *tmp = malloc(((size_t)s->nphi + 1) * sizeof(int));
  int ok = tmp != NULL;
  int q;
  memset(&a, 0, sizeof(a));
  a.o = o;
  a.tmp = tmp;
  for (q = 0; ok && q < s->nphi; q++) {
    tmp[q] = rm_vreg(o->m);
    ok = tmp[q] != RM_NONE;
  }
  ok = ok && rg_assembly_tables(&a) && rg_assemble(&a);
  if (ok && s->nphi > 0) {
    ok = rg_coalesce(&a);
  }
  if (ok && a.code.n < RM_MAX_CODE && a.code.n > 0) {
    free(o->m->code);
    o->m->code = a.code.v;
    o->m->count = a.code.n;
    o->m->cap = a.code.cap;
    a.code.v = NULL;
  } else {
    ok = 0;
  }
  free(a.code.v);
  free(a.copies.v);
  free(a.later.v);
  free(a.phi_of);
  free(a.def_at);
  free(a.def_stamp);
  free(tmp);
  return ok;
}
