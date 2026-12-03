#include "codegen/binary/riscv_mir_egraph.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  RgBuild *b;
  int *block;
  int *cls;
  int *arg_at;
  int *args;
  int *anchor;
  int *region;
  int count;
  int cap;
  int nargs;
  int args_cap;
  int limit;
  int *site_of;
  int nsite;
  int *seen;
  int64_t *freq;
  int no_insert;
  int no_translate;
  int no_closure;
  int no_equal;
} RgPre;

static int rg_grow(void **array, int *cap, int need, size_t width) {
  int size = *cap ? *cap : 32;
  void *grown;
  if (need <= *cap) {
    return 1;
  }
  while (size < need) {
    size *= 2;
  }
  grown = realloc(*array, (size_t)size * width);
  if (!grown) {
    return 0;
  }
  *array = grown;
  *cap = size;
  return 1;
}

static int rg_pre_add(RgPre *p, int block, const int *args,
                      const int *anchor, int n) {
  int cap = p->cap;
  int args_cap = p->args_cap;
  int id = p->count;
  if (id >= p->limit ||
      !rg_grow((void **)&p->block, &cap, id + 1, sizeof(int))) {
    return RG_NONE;
  }
  cap = p->cap;
  if (!rg_grow((void **)&p->cls, &cap, id + 1, sizeof(int))) {
    return RG_NONE;
  }
  cap = p->cap;
  if (!rg_grow((void **)&p->arg_at, &cap, id + 1, sizeof(int)) ||
      !rg_grow((void **)&p->args, &args_cap, p->nargs + n, sizeof(int))) {
    return RG_NONE;
  }
  args_cap = p->args_cap;
  if (!rg_grow((void **)&p->anchor, &args_cap, p->nargs + n, sizeof(int))) {
    return RG_NONE;
  }
  p->cap = cap;
  p->args_cap = args_cap;
  p->b->graph.block = block;
  p->cls[id] = rg_leaf(&p->b->graph, RG_PHI);
  if (p->cls[id] < 0) {
    return RG_NONE;
  }
  p->block[id] = block;
  p->arg_at[id] = p->nargs;
  memcpy(p->args + p->nargs, args, (size_t)n * sizeof(int));
  memcpy(p->anchor + p->nargs, anchor, (size_t)n * sizeof(int));
  p->nargs += n;
  p->count++;
  return p->cls[id];
}

static int rg_phi_arg(const RgPre *p, int phi, int slot) {
  const RgBuild *b = p->b;
  if (phi < b->ssa.nphi) {
    return b->arg_class[b->ssa.arg_start[phi] + slot];
  }
  phi -= b->ssa.nphi;
  return p->args[p->arg_at[phi] + slot];
}

static int rg_phi_class(const RgPre *p, int phi) {
  const RgBuild *b = p->b;
  return phi < b->ssa.nphi ? b->phi_class[phi] : p->cls[phi - b->ssa.nphi];
}

static int rg_phi_at(const RgPre *p, int block, int cls) {
  const RgBuild *b = p->b;
  const RgGraph *g = &b->graph;
  int root = rg_find(g, cls);
  int q;
  for (q = b->ssa.phi_start[block]; q < b->ssa.phi_start[block + 1]; q++) {
    if (rg_find(g, b->phi_class[q]) == root) {
      return q;
    }
  }
  for (q = 0; q < p->count; q++) {
    if (p->block[q] == block && rg_find(g, p->cls[q]) == root) {
      return b->ssa.nphi + q;
    }
  }
  return RG_NONE;
}

static int rg_leaf_value(const RgNode *n) {
  return n->kind == RG_LI || n->kind == RG_SYM || n->kind == RG_FUNC ||
         n->kind == RG_FRAME;
}

static int rg_above(const RgPre *p, int cls, int block) {
  const RgGraph *g = &p->b->graph;
  int id = g->head[rg_find(g, cls)];
  int scan;
  for (scan = 0; id >= 0 && scan < RG_PRE_SCAN; scan++) {
    const RgNode *n = &g->node[id];
    if (rg_leaf_value(n) ||
        (n->block != block && rg_ssa_dominates(&p->b->ssa, n->block, block))) {
      return 1;
    }
    id = n->next;
  }
  return 0;
}

static int rg_available(const RgPre *p, int cls, int block) {
  const RgBuild *b = p->b;
  const RgGraph *g = &b->graph;
  int id = g->head[rg_find(g, cls)];
  int scan;
  for (scan = 0; id >= 0 && scan < RG_PRE_SCAN; scan++) {
    const RgNode *n = &g->node[id];
    int site = id < p->nsite ? p->site_of[id] : RG_NONE;
    if (rg_leaf_value(n) ||
        ((n->kind == RG_OPAQUE || n->kind == RG_PHI) &&
         rg_ssa_dominates(&b->ssa, n->block, block)) ||
        (site >= 0 &&
         rg_ssa_dominates(&b->ssa, b->ssa.g.b.block_of[site], block))) {
      return 1;
    }
    id = n->next;
  }
  return 0;
}

static int rg_cheap(const RgPre *p, int cls, int block) {
  const RgGraph *g = &p->b->graph;
  int id = g->head[rg_find(g, cls)];
  int scan;
  for (scan = 0; id >= 0 && scan < RG_PRE_SCAN; scan++) {
    const RgNode *n = &g->node[id];
    if ((n->kind == RG_OP || n->kind == RG_EXT) &&
        rg_available(p, n->a, block) &&
        (n->b < 0 || rg_available(p, n->b, block))) {
      return 1;
    }
    id = n->next;
  }
  return 0;
}

static int rg_operand_phi(const RgPre *p, int cls, int block, int *phi) {
  *phi = RG_NONE;
  if (cls < 0) {
    return 1;
  }
  *phi = rg_phi_at(p, block, cls);
  return *phi >= 0 || rg_above(p, cls, block);
}

static int rg_entry_version(const RgPre *p, const RgNode *n, int block) {
  const RgMem *mem = &p->b->mem;
  int v0;
  int v1;
  rg_mem_key(mem, n->site, mem->in + (size_t)block * mem->ncomp, &v0, &v1);
  return v0 == n->ver0 && v1 == n->ver1;
}

static void rg_translate(const RgPre *p, const RgNode *n, int block, int slot,
                         const int *phi, RgNode *key) {
  const RgSsa *s = &p->b->ssa;
  const RgMem *mem = &p->b->mem;
  int pred = rg_ssa_pred(s, block, slot);
  *key = *n;
  key->seeded = 0;
  if (phi[0] >= 0) {
    key->a = rg_phi_arg(p, phi[0], slot);
  }
  if (phi[1] >= 0) {
    key->b = rg_phi_arg(p, phi[1], slot);
  }
  if (n->kind == RG_LOAD) {
    rg_mem_key(mem, n->site, mem->out + (size_t)pred * mem->ncomp, &key->ver0,
               &key->ver1);
  }
}

static int rg_lone_edge(const RgSsa *s, int pred, int block) {
  return s->g.b.succ[pred][0] == block && s->g.b.succ[pred][1] < 0;
}

static int rg_worth(const RgPre *p, int block, int from, const int *have,
                    int n) {
  const RgSsa *s = &p->b->ssa;
  int64_t missing = 0;
  int any = 0;
  int j;
  for (j = 0; j < n; j++) {
    int pred = rg_ssa_pred(s, block, j);
    if (have[j]) {
      any = 1;
      continue;
    }
    if (p->no_insert || !rg_lone_edge(s, pred, block)) {
      return 0;
    }
    missing += p->freq[pred];
  }
  return any && missing * 2 <= p->freq[from];
}

static int rg_try_site(RgPre *p, int at, int block, int *found, int *have) {
  RgBuild *b = p->b;
  RgGraph *g = &b->graph;
  const RgSsa *s = &b->ssa;
  const RgNode *n;
  RgNode key;
  int phi[2];
  int n_pred = rg_ssa_pred_count(s, block);
  int *anchor = have + n_pred;
  int moved = 0;
  int all = 1;
  int load;
  int fixed;
  int j;
  if (b->site[at].node < 0) {
    return 1;
  }
  n = &g->node[b->site[at].node];
  load = n->kind == RG_LOAD;
  fixed = load && n->base != RG_BASE_REG;
  if ((n->kind != RG_OP && n->kind != RG_EXT && !load) ||
      rg_phi_at(p, block, b->site[at].node) >= 0 ||
      !rg_operand_phi(p, n->a, block, &phi[0]) ||
      !rg_operand_phi(p, n->b, block, &phi[1]) ||
      (load && !rg_entry_version(p, n, block))) {
    return 1;
  }
  for (j = 0; j < n_pred; j++) {
    rg_translate(p, n, block, j, phi, &key);
    moved |= key.a != n->a || key.b != n->b || key.ver0 != n->ver0 ||
             key.ver1 != n->ver1;
    found[j] = rg_lookup(g, &key);
    have[j] = found[j] >= 0 &&
              rg_available(p, found[j], rg_ssa_pred(s, block, j));
    if (!have[j] && load && found[j] >= 0 &&
        rg_cheap(p, found[j], rg_ssa_pred(s, block, j))) {
      have[j] = 2;
    }
    all &= have[j] != 0;
  }
  if (!moved ||
      (!all && ((load && !fixed) ||
                !rg_worth(p, block, s->g.b.block_of[at], have, n_pred)))) {
    return 1;
  }
  for (j = 0; j < n_pred; j++) {
    anchor[j] = RG_NONE;
    if (have[j] || (found[j] >= 0 && !load)) {
      continue;
    }
    g->block = rg_ssa_pred(s, block, j);
    rg_translate(p, n, block, j, phi, &key);
    found[j] = rg_make_node(g, &key, &anchor[j]);
    if (found[j] < 0 || g->over) {
      return 0;
    }
    if (!load) {
      anchor[j] = RG_NONE;
    }
  }
  j = rg_pre_add(p, block, found, anchor, n_pred);
  if (j < 0) {
    return p->count >= p->limit;
  }
  rg_union(g, j, b->site[at].node);
  return 1;
}

static int rg_region(const RgPre *p, int block) {
  const RgSsa *s = &p->b->ssa;
  int n = 1;
  int k;
  p->region[0] = block;
  for (k = 0; k < n; k++) {
    int j;
    for (j = 0; j < 2 && n < RG_PRE_REGION; j++) {
      int to = s->g.b.succ[p->region[k]][j];
      if (to >= 0 && to != block && rg_ssa_pred_count(s, to) == 1) {
        p->region[n++] = to;
      }
    }
  }
  return n;
}

static int rg_pre_block(RgPre *p, int block, int *found, int *have) {
  const RgSsa *s = &p->b->ssa;
  int count;
  int k;
  if (rg_ssa_pred_count(s, block) < 2) {
    return 1;
  }
  count = rg_region(p, block);
  for (k = 0; k < count; k++) {
    int i;
    for (i = s->g.b.first[p->region[k]]; i <= s->g.b.last[p->region[k]];
         i++) {
      int kind = p->b->site[i].kind;
      if ((kind == RG_SITE_VALUE || kind == RG_SITE_LOAD) &&
          !rg_try_site(p, i, block, found, have)) {
        return 0;
      }
    }
  }
  return 1;
}

static int rg_same_args(const RgPre *p, int x, int y, int n) {
  const RgGraph *g = &p->b->graph;
  int j;
  for (j = 0; j < n; j++) {
    if (rg_find(g, rg_phi_arg(p, x, j)) != rg_find(g, rg_phi_arg(p, y, j))) {
      return 0;
    }
  }
  return 1;
}

static int rg_trivial(const RgPre *p, int q, int n) {
  const RgGraph *g = &p->b->graph;
  int self = rg_find(g, rg_phi_class(p, q));
  int only = RG_NONE;
  int j;
  for (j = 0; j < n; j++) {
    int arg = rg_find(g, rg_phi_arg(p, q, j));
    if (arg < 0) {
      return RG_NONE;
    }
    if (arg == self) {
      continue;
    }
    if (only >= 0 && only != arg) {
      return RG_NONE;
    }
    only = arg;
  }
  return only;
}

static int rg_home(const RgPre *p, int q, int *block) {
  const RgSsa *s = &p->b->ssa;
  if (q >= s->nphi) {
    return p->block[q - s->nphi];
  }
  while (s->phi_start[*block + 1] <= q) {
    (*block)++;
  }
  return *block;
}

static int rg_merge_with(RgPre *p, int q, int block, int n) {
  const RgSsa *s = &p->b->ssa;
  RgGraph *g = &p->b->graph;
  int merged = 0;
  int r;
  for (r = q + 1; r < s->nphi + p->count; r++) {
    if (r < s->nphi && r >= s->phi_start[block + 1]) {
      r = s->nphi - 1;
      continue;
    }
    if (r >= s->nphi && p->block[r - s->nphi] != block) {
      continue;
    }
    if (rg_find(g, rg_phi_class(p, q)) != rg_find(g, rg_phi_class(p, r)) &&
        rg_same_args(p, q, r, n)) {
      rg_union(g, rg_phi_class(p, q), rg_phi_class(p, r));
      merged = 1;
    }
  }
  return merged;
}

static int rg_header(const RgSsa *s, int block) {
  int j;
  for (j = 0; j < rg_ssa_pred_count(s, block); j++) {
    if (rg_ssa_dominates(s, block, rg_ssa_pred(s, block, j))) {
      return 1;
    }
  }
  return 0;
}

static int rg_merge_phis(RgPre *p) {
  const RgSsa *s = &p->b->ssa;
  RgGraph *g = &p->b->graph;
  int cursor = 0;
  int merged = 0;
  int q;
  for (q = 0; q < s->nphi + p->count && !p->b->m->exhausted; q++) {
    int block = rg_home(p, q, &cursor);
    int n = rg_ssa_pred_count(s, block);
    int other = rg_trivial(p, q, n);
    if (other >= 0 && rg_above(p, other, block)) {
      merged |= rg_find(g, other) != rg_find(g, rg_phi_class(p, q));
      rg_union(g, other, rg_phi_class(p, q));
      continue;
    }
    if (!p->no_equal && rg_header(s, block)) {
      merged |= rg_merge_with(p, q, block, n);
    }
    rm_work(p->b->m, n);
  }
  return merged;
}

static int rg_pre_commit(RgPre *p) {
  RgBuild *b = p->b;
  RgSsa *s = &b->ssa;
  int nphi = s->nphi + p->count;
  int nargs = s->nargs + p->nargs;
  int *start = calloc((size_t)s->nblock + 2, sizeof(int));
  int *var = malloc(((size_t)nphi + 1) * sizeof(int));
  int *arg_start = malloc(((size_t)nphi + 2) * sizeof(int));
  int *cls = malloc(((size_t)nphi + 1) * sizeof(int));
  int *args = malloc(((size_t)nargs + 1) * sizeof(int));
  int *anchor = malloc(((size_t)nargs + 1) * sizeof(int));
  int at = 0;
  int fill = 0;
  int k;
  p->seen = calloc((size_t)b->graph.count + 1, sizeof(int));
  if (!p->seen || !start || !var || !arg_start || !cls || !args || !anchor) {
    free(anchor);
    free(start);
    free(var);
    free(arg_start);
    free(cls);
    free(args);
    return 0;
  }
  for (k = 0; k < s->nblock; k++) {
    int n = rg_ssa_pred_count(s, k);
    int q;
    start[k] = at;
    for (q = 0; q < s->nphi + p->count; q++) {
      int home = q < s->nphi ? (q >= s->phi_start[k] && q < s->phi_start[k + 1]
                                    ? k
                                    : RG_NONE)
                             : p->block[q - s->nphi];
      int root = rg_find(&b->graph, rg_phi_class(p, q));
      int j;
      if (home != k || p->seen[root] == k + 1) {
        continue;
      }
      p->seen[root] = k + 1;
      var[at] = q < s->nphi ? s->phi_var[q] : RM_NONE;
      cls[at] = rg_phi_class(p, q);
      arg_start[at] = fill;
      for (j = 0; j < n; j++) {
        anchor[fill] = q < s->nphi ? RG_NONE
                                   : p->anchor[p->arg_at[q - s->nphi] + j];
        args[fill++] = rg_phi_arg(p, q, j);
      }
      at++;
    }
  }
  start[s->nblock] = at;
  arg_start[at] = fill;
  nphi = at;
  nargs = fill;
  free(s->phi_start);
  free(s->phi_var);
  free(s->arg_start);
  free(b->phi_class);
  free(b->arg_class);
  s->phi_start = start;
  s->phi_var = var;
  s->arg_start = arg_start;
  s->nphi = nphi;
  s->nargs = nargs;
  b->phi_class = cls;
  b->arg_class = args;
  free(b->arg_anchor);
  b->arg_anchor = anchor;
  return 1;
}

static int rg_pre_sites(RgPre *p) {
  const RgBuild *b = p->b;
  int i;
  p->site_of = malloc(((size_t)b->graph.count + 1) * sizeof(int));
  p->freq = malloc(((size_t)b->ssa.nblock + 1) * sizeof(int64_t));
  p->region = malloc(((size_t)RG_PRE_REGION + 1) * sizeof(int));
  if (!p->site_of || !p->freq || !p->region) {
    return 0;
  }
  p->nsite = b->graph.count;
  for (i = 0; i < b->graph.count; i++) {
    p->site_of[i] = RG_NONE;
  }
  for (i = 0; i < b->m->count; i++) {
    int node = b->site[i].node;
    int kind = b->site[i].kind;
    if ((kind == RG_SITE_VALUE || kind == RG_SITE_LOAD) && node >= 0 &&
        p->site_of[node] < 0) {
      p->site_of[node] = i;
    }
  }
  rm_block_frequencies(b->m, &b->ssa.g, p->freq);
  return 1;
}

static void rg_pre_free(RgPre *p) {
  free(p->block);
  free(p->cls);
  free(p->arg_at);
  free(p->args);
  free(p->anchor);
  free(p->region);
  free(p->site_of);
  free(p->seen);
  free(p->freq);
}

static int rg_pre_rounds(RgPre *p) {
  RgBuild *b = p->b;
  int *found = malloc(((size_t)b->ssa.nblock + 1) * 3 * sizeof(int));
  int ok = found != NULL;
  int round;
  for (round = 0; ok && round < RG_PRE_ROUNDS; round++) {
    int nodes = b->graph.count;
    int changed;
    int k;
    for (k = 0; ok && !p->no_translate && k < b->ssa.g.reachable; k++) {
      ok = rg_pre_block(p, b->ssa.g.order[k], found,
                        found + b->ssa.nblock + 1) &&
           !b->graph.over && !b->graph.failed && !b->m->exhausted;
    }
    if (ok && b->graph.count > nodes) {
      int *grown =
          realloc(p->site_of, ((size_t)b->graph.count + 1) * sizeof(int));
      ok = grown != NULL;
      p->site_of = grown ? grown : p->site_of;
      for (k = nodes; ok && k < b->graph.count; k++) {
        p->site_of[k] = RG_NONE;
      }
      p->nsite = ok ? b->graph.count : p->nsite;
    }
    changed = ok && rg_merge_phis(p);
    if (ok && !p->no_closure) {
      changed |= rg_rebuild(&b->graph);
    }
    if (!changed && b->graph.count == nodes) {
      break;
    }
  }
  free(found);
  return ok;
}

int rg_phis(RgBuild *b) {
  RgPre p;
  int ok;
  memset(&p, 0, sizeof(p));
  p.b = b;
  p.no_closure = rm_pass_skipped("graph-closure");
  if (rm_pass_skipped("graph-phis")) {
    if (!p.no_closure) {
      rg_rebuild(&b->graph);
    }
    return 1;
  }
  p.limit = b->ssa.nblock * 4 + 64;
  if (p.limit > RG_MAX_PHIS - b->ssa.nphi) {
    p.limit = RG_MAX_PHIS - b->ssa.nphi;
  }
  p.no_insert = rm_pass_skipped("graph-insert");
  p.no_equal = rm_pass_skipped("graph-equal");
  p.no_translate = rm_pass_skipped("graph-pre");
  if (!p.no_closure) {
    rg_rebuild(&b->graph);
  }
  ok = rg_pre_sites(&p) && rg_pre_rounds(&p) && !b->graph.over &&
       rg_pre_commit(&p);
  rg_pre_free(&p);
  return ok;
}
