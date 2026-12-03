#include "codegen/binary/riscv_mir_alloc.h"

#include <stdlib.h>
#include <string.h>

int rm_list_push(RmList *l, int v) {
  if (l->len == l->cap) {
    int cap = l->cap ? l->cap * 2 : 8;
    int *grown = realloc(l->items, (size_t)cap * sizeof(int));
    if (!grown) {
      return 0;
    }
    l->items = grown;
    l->cap = cap;
  }
  l->items[l->len++] = v;
  return 1;
}

void rm_list_free(RmList *l) {
  free(l->items);
  memset(l, 0, sizeof(*l));
}

static uint64_t rm_pair_bit(int u, int v) {
  uint64_t hi = (uint64_t)(u > v ? u : v);
  uint64_t lo = (uint64_t)(u > v ? v : u);
  return hi * (hi - 1) / 2 + lo;
}

int rm_interferes(const RmAlloc *a, int u, int v) {
  uint64_t bit;
  if (u == v) {
    return 0;
  }
  bit = rm_pair_bit(u, v);
  return (int)((a->matrix[bit >> 6] >> (bit & 63)) & 1u);
}

int rm_add_edge(RmAlloc *a, int u, int v) {
  uint64_t bit;
  if (u == v || rm_interferes(a, u, v)) {
    return 1;
  }
  bit = rm_pair_bit(u, v);
  a->matrix[bit >> 6] |= (uint64_t)1 << (bit & 63);
  if (a->state[u] != RM_N_PRECOLORED) {
    if (!rm_list_push(&a->adj[u], v)) {
      return 0;
    }
    a->degree[u]++;
  }
  if (a->state[v] != RM_N_PRECOLORED) {
    if (!rm_list_push(&a->adj[v], u)) {
      return 0;
    }
    a->degree[v]++;
  }
  return 1;
}

int rm_add_move(RmAlloc *a, int dst, int src, uint64_t weight) {
  RmMove *mv;
  if (a->nmoves == a->moves_cap) {
    int cap = a->moves_cap ? a->moves_cap * 2 : 64;
    RmMove *grown = realloc(a->moves, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return 0;
    }
    a->moves = grown;
    a->moves_cap = cap;
  }
  mv = &a->moves[a->nmoves];
  mv->dst = dst;
  mv->src = src;
  mv->weight = weight;
  mv->state = RM_M_WORKLIST;
  if (!rm_list_push(&a->moves_of[dst], a->nmoves) ||
      !rm_list_push(&a->moves_of[src], a->nmoves) ||
      !rm_list_push(&a->worklist_moves, a->nmoves)) {
    return 0;
  }
  a->nmoves++;
  return 1;
}

static int rm_tracked(int reg) { return rm_is_vreg(reg) || rm_in_pool(reg); }

static int rm_edges_to_live(RmAlloc *a, int d, const uint64_t *live) {
  size_t w;
  for (w = 0; w < a->row; w++) {
    uint64_t bits = live[w];
    while (bits) {
      int bit = 0;
      while (!((bits >> bit) & 1u)) {
        bit++;
      }
      bits &= bits - 1;
      if (!rm_add_edge(a, d, (int)(w * 64) + bit)) {
        return 0;
      }
    }
  }
  return 1;
}

static uint64_t rm_weight(int depth) {
  uint64_t w = 1;
  int i;
  for (i = 0; i < depth; i++) {
    w *= 8;
  }
  return w;
}

static void rm_add_costs(RmAlloc *a, const RmInst *in, uint64_t weight) {
  int regs[40];
  int n = rm_uses(in, regs);
  int i;
  rm_compress_gain(a, in);
  for (i = 0; i < n; i++) {
    if (rm_is_vreg(regs[i])) {
      a->cost[rm_node(regs[i])] += weight;
    }
  }
  n = rm_defs(in, regs);
  for (i = 0; i < n; i++) {
    if (rm_is_vreg(regs[i])) {
      a->cost[rm_node(regs[i])] += weight;
    }
  }
}

static int rm_is_move(const RmInst *in) {
  return in->kind == RM_MV && rm_tracked(in->rd) && rm_tracked(in->rs1) &&
         in->rd != in->rs1;
}

static int rm_build_inst(RmAlloc *a, const RmInst *in, uint64_t *live,
                         uint64_t weight) {
  int regs[40];
  int n;
  int i;
  rm_add_costs(a, in, weight);
  if (rm_is_move(in)) {
    rm_bit_clear(live, rm_node(in->rs1));
    if (!rm_add_move(a, rm_node(in->rd), rm_node(in->rs1), weight)) {
      return 0;
    }
  }
  n = rm_defs(in, regs);
  for (i = 0; i < n; i++) {
    if (rm_tracked(regs[i]) && !rm_edges_to_live(a, rm_node(regs[i]), live)) {
      return 0;
    }
  }
  if (in->kind == RM_STORE_SYM && rm_tracked(in->rs2) &&
      !rm_add_edge(a, rm_node(in->rd), rm_node(in->rs2))) {
    return 0;
  }
  rm_live_step(in, live);
  return 1;
}

static int rm_build_block(RmAlloc *a, const RmBlocks *b, const RmLive *L,
                          int k, uint64_t *live) {
  uint64_t weight = rm_weight(b->depth[k]);
  int i;
  memcpy(live, L->out + (size_t)k * L->words, L->words * sizeof(uint64_t));
  for (i = b->last[k]; i >= b->first[k]; i--) {
    if (!rm_build_inst(a, &a->m->code[i], live, weight)) {
      return 0;
    }
  }
  return 1;
}

static int rm_alloc_arrays(RmAlloc *a, int n) {
  int i;
  a->n = n;
  a->row = ((size_t)n + 63) / 64;
  a->matrix = calloc((size_t)((uint64_t)n * (uint64_t)n / 128 + 1),
                     sizeof(uint64_t));
  a->adj = calloc((size_t)n, sizeof(RmList));
  a->moves_of = calloc((size_t)n, sizeof(RmList));
  a->degree = calloc((size_t)n, sizeof(int));
  a->state = calloc((size_t)n, sizeof(int));
  a->alias = calloc((size_t)n, sizeof(int));
  a->color = calloc((size_t)n, sizeof(int));
  a->cost = calloc((size_t)n, sizeof(uint64_t));
  a->gain = calloc((size_t)n, sizeof(int));
  a->tie = calloc((size_t)n, sizeof(int));
  if (!a->matrix || !a->adj || !a->moves_of || !a->degree || !a->state ||
      !a->alias || !a->color || !a->cost || !a->gain ||
      !a->tie) {
    return 0;
  }
  for (i = 0; i < n; i++) {
    a->state[i] = i < 32 ? RM_N_PRECOLORED : RM_N_INITIAL;
    a->alias[i] = i;
    a->color[i] = i < 32 ? i : RM_NONE;
    a->tie[i] = RM_NONE;
  }
  return 1;
}

int rm_build_graph(RmAlloc *a) {
  RmBlocks b;
  RmLive L;
  uint64_t *live;
  int k;
  int ok;
  if (!rm_blocks_build(a->m, &b)) {
    return 0;
  }
  if (!rm_live_build(a->m, &b, &L)) {
    rm_blocks_free(&b);
    return 0;
  }
  ok = rm_alloc_arrays(a, L.nodes);
  live = malloc((L.words ? L.words : 1) * sizeof(uint64_t));
  ok = ok && live;
  for (k = 0; ok && k < b.count; k++) {
    ok = rm_build_block(a, &b, &L, k, live);
  }
  free(live);
  rm_live_free(&L);
  rm_blocks_free(&b);
  return ok;
}
