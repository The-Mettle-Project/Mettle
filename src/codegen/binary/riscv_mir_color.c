#include "codegen/binary/riscv_mir_alloc.h"

#include <stdlib.h>

#define RM_K rm_pool_size()
#define RM_COALESCE_WORK 50000000

static int rm_precolored(const RmAlloc *a, int n) {
  return a->state[n] == RM_N_PRECOLORED;
}

static int rm_move_live(const RmAlloc *a, int mv) {
  int s = a->moves[mv].state;
  return s == RM_M_ACTIVE || s == RM_M_WORKLIST;
}

static int rm_move_related(const RmAlloc *a, int n) {
  int i;
  for (i = 0; i < a->moves_of[n].len; i++) {
    if (rm_move_live(a, a->moves_of[n].items[i])) {
      return 1;
    }
  }
  return 0;
}

static int rm_adjacent(const RmAlloc *a, int t) {
  return a->state[t] != RM_N_SELECT && a->state[t] != RM_N_COALESCED;
}

static void rm_put(RmAlloc *a, int n, int state) {
  a->state[n] = state;
  if (state == RM_N_SIMPLIFY) {
    rm_list_push(&a->simplify, n);
  } else if (state == RM_N_FREEZE) {
    rm_list_push(&a->freeze, n);
  }
}

static void rm_make_worklists(RmAlloc *a) {
  int n;
  for (n = 32; n < a->n; n++) {
    if (a->state[n] != RM_N_INITIAL) {
      continue;
    }
    if (a->degree[n] >= RM_K) {
      rm_put(a, n, RM_N_SPILL);
    } else if (rm_move_related(a, n)) {
      rm_put(a, n, RM_N_FREEZE);
    } else {
      rm_put(a, n, RM_N_SIMPLIFY);
    }
  }
}

static void rm_enable_moves(RmAlloc *a, int n) {
  int i;
  for (i = 0; i < a->moves_of[n].len; i++) {
    int mv = a->moves_of[n].items[i];
    if (a->moves[mv].state == RM_M_ACTIVE) {
      a->moves[mv].state = RM_M_WORKLIST;
      rm_list_push(&a->worklist_moves, mv);
    }
  }
}

static void rm_decrement_degree(RmAlloc *a, int m) {
  int d;
  int i;
  if (rm_precolored(a, m)) {
    return;
  }
  d = a->degree[m]--;
  if (d != RM_K) {
    return;
  }
  rm_enable_moves(a, m);
  for (i = 0; i < a->adj[m].len; i++) {
    int t = a->adj[m].items[i];
    if (rm_adjacent(a, t)) {
      rm_enable_moves(a, t);
    }
  }
  if (a->state[m] == RM_N_SPILL) {
    rm_put(a, m, rm_move_related(a, m) ? RM_N_FREEZE : RM_N_SIMPLIFY);
  }
}

static int rm_pop(RmList *l, const RmAlloc *a, int state) {
  while (l->len > 0) {
    int n = l->items[--l->len];
    if (a->state[n] == state) {
      return n;
    }
  }
  return RM_NONE;
}

static void rm_simplify(RmAlloc *a, int n) {
  int i;
  a->state[n] = RM_N_SELECT;
  rm_list_push(&a->select, n);
  for (i = 0; i < a->adj[n].len; i++) {
    int t = a->adj[n].items[i];
    if (rm_adjacent(a, t)) {
      rm_decrement_degree(a, t);
    }
  }
}

static int rm_alias(const RmAlloc *a, int n) {
  while (a->state[n] == RM_N_COALESCED) {
    n = a->alias[n];
  }
  return n;
}

static void rm_add_work(RmAlloc *a, int u) {
  if (!rm_precolored(a, u) && !rm_move_related(a, u) &&
      a->degree[u] < RM_K && a->state[u] == RM_N_FREEZE) {
    rm_put(a, u, RM_N_SIMPLIFY);
  }
}

static int rm_ok_pair(const RmAlloc *a, int t, int r) {
  return a->degree[t] < RM_K || rm_precolored(a, t) || rm_interferes(a, t, r);
}

static int rm_george(const RmAlloc *a, int u, int v) {
  int i;
  for (i = 0; i < a->adj[v].len; i++) {
    int t = a->adj[v].items[i];
    if (rm_adjacent(a, t) && !rm_ok_pair(a, t, u)) {
      return 0;
    }
  }
  return 1;
}

static int rm_count_significant(const RmAlloc *a, int n, char *seen,
                                int *count) {
  int i;
  for (i = 0; i < a->adj[n].len; i++) {
    int t = a->adj[n].items[i];
    if (!rm_adjacent(a, t) || seen[t]) {
      continue;
    }
    seen[t] = 1;
    if (rm_precolored(a, t) || a->degree[t] >= RM_K) {
      (*count)++;
    }
  }
  return *count;
}

static void rm_unsee(const RmAlloc *a, int n, char *seen) {
  int i;
  for (i = 0; i < a->adj[n].len; i++) {
    seen[a->adj[n].items[i]] = 0;
  }
}

static int rm_briggs(const RmAlloc *a, int u, int v, char *seen) {
  int count = 0;
  rm_count_significant(a, u, seen, &count);
  rm_count_significant(a, v, seen, &count);
  rm_unsee(a, u, seen);
  rm_unsee(a, v, seen);
  return count < RM_K;
}

static void rm_combine(RmAlloc *a, int u, int v) {
  int i;
  a->state[v] = RM_N_COALESCED;
  a->alias[v] = u;
  for (i = 0; i < a->moves_of[v].len; i++) {
    rm_list_push(&a->moves_of[u], a->moves_of[v].items[i]);
  }
  a->cost[u] += a->cost[v];
  rm_enable_moves(a, v);
  for (i = 0; i < a->adj[v].len; i++) {
    int t = a->adj[v].items[i];
    if (!rm_adjacent(a, t)) {
      continue;
    }
    rm_add_edge(a, t, u);
    rm_decrement_degree(a, t);
  }
  if (a->degree[u] >= RM_K && a->state[u] == RM_N_FREEZE) {
    a->state[u] = RM_N_SPILL;
  }
}

static int rm_eager(const RmAlloc *a) {
  return a->st && a->st->order == RM_ORDER_ARGS_EAGER;
}

static int rm_coalesce_paid(RmAlloc *a, int u, int v) {
  if (a->coalesce_work > RM_COALESCE_WORK) {
    return 0;
  }
  a->coalesce_work += (int64_t)a->adj[u].len + a->adj[v].len;
  return 1;
}

static void rm_coalesce(RmAlloc *a, int mv, char *seen) {
  int x = rm_alias(a, a->moves[mv].dst);
  int y = rm_alias(a, a->moves[mv].src);
  int u = rm_precolored(a, y) ? y : x;
  int v = rm_precolored(a, y) ? x : y;
  if (u == v) {
    a->moves[mv].state = RM_M_COALESCED;
    rm_add_work(a, u);
  } else if (rm_precolored(a, v) || rm_interferes(a, u, v)) {
    a->moves[mv].state = RM_M_CONSTRAINED;
    rm_add_work(a, u);
    rm_add_work(a, v);
  } else if (rm_eager(a) || (rm_coalesce_paid(a, u, v) &&
                             ((rm_precolored(a, u) && rm_george(a, u, v)) ||
                              (!rm_precolored(a, u) &&
                               rm_briggs(a, u, v, seen))))) {
    a->moves[mv].state = RM_M_COALESCED;
    rm_combine(a, u, v);
    rm_add_work(a, u);
  } else {
    a->moves[mv].state = RM_M_ACTIVE;
  }
}

static void rm_freeze_moves(RmAlloc *a, int u) {
  int i;
  for (i = 0; i < a->moves_of[u].len; i++) {
    int mv = a->moves_of[u].items[i];
    int x;
    int y;
    int v;
    if (!rm_move_live(a, mv)) {
      continue;
    }
    x = rm_alias(a, a->moves[mv].dst);
    y = rm_alias(a, a->moves[mv].src);
    v = y == rm_alias(a, u) ? x : y;
    a->moves[mv].state = RM_M_FROZEN;
    if (a->state[v] == RM_N_FREEZE && !rm_move_related(a, v) &&
        a->degree[v] < RM_K) {
      rm_put(a, v, RM_N_SIMPLIFY);
    }
  }
}

static int rm_pick_spill(RmAlloc *a) {
  int best = RM_NONE;
  double best_score = 0;
  int n;
  for (n = 32; n < a->n; n++) {
    double score;
    if (a->state[n] != RM_N_SPILL) {
      continue;
    }
    score = (double)a->cost[n] / (double)(a->degree[n] + 1);
    if (rm_node_reg(n) >= a->spill_floor) {
      score += 1e18;
    }
    if (best == RM_NONE || score < best_score) {
      best = n;
      best_score = score;
    }
  }
  return best;
}

static int rm_step(RmAlloc *a, char *seen) {
  int n = rm_pop(&a->simplify, a, RM_N_SIMPLIFY);
  int mv;
  if (n != RM_NONE) {
    rm_simplify(a, n);
    return 1;
  }
  while (a->worklist_moves.len > 0) {
    mv = a->worklist_moves.items[--a->worklist_moves.len];
    if (a->moves[mv].state == RM_M_WORKLIST) {
      rm_coalesce(a, mv, seen);
      return 1;
    }
  }
  n = rm_pop(&a->freeze, a, RM_N_FREEZE);
  if (n != RM_NONE) {
    rm_put(a, n, RM_N_SIMPLIFY);
    rm_freeze_moves(a, n);
    return 1;
  }
  n = rm_pick_spill(a);
  if (n != RM_NONE) {
    rm_put(a, n, RM_N_SIMPLIFY);
    rm_freeze_moves(a, n);
    return 1;
  }
  return 0;
}

static const int rm_order_args[] = {
    RISCV_A0, RISCV_A1, RISCV_A2, RISCV_A3, RISCV_A4, RISCV_A5, RISCV_A6,
    RISCV_A7, RISCV_T0, RISCV_T1, RISCV_T2, RISCV_T3, RISCV_T4};

static const int rm_order_temps[] = {
    RISCV_T0, RISCV_T1, RISCV_T2, RISCV_T3, RISCV_T4, RISCV_A7, RISCV_A6,
    RISCV_A5, RISCV_A4, RISCV_A3, RISCV_A2, RISCV_A1, RISCV_A0};

static const int rm_order_saved[] = {
    RISCV_S0, RISCV_S1, RISCV_S2, RISCV_S3, RISCV_S4,  RISCV_S5,
    RISCV_S6, RISCV_S7, RISCV_S8, RISCV_S9, RISCV_S10, RISCV_S11};

static int rm_partner_color(const RmAlloc *a, int n, uint32_t ok) {
  uint64_t best_weight = 0;
  int best = RM_NONE;
  int i;
  for (i = 0; i < a->moves_of[n].len; i++) {
    const RmMove *mv = &a->moves[a->moves_of[n].items[i]];
    int x = rm_alias(a, mv->dst);
    int y = rm_alias(a, mv->src);
    int other = x == n ? y : x;
    int c = a->color[other];
    if (c >= 0 && ((ok >> c) & 1u) &&
        (best == RM_NONE || mv->weight > best_weight)) {
      best = c;
      best_weight = mv->weight;
    }
  }
  return best;
}

static int rm_first_in(const int *order, int count, uint32_t ok,
                       uint32_t prefer) {
  int i;
  for (i = 0; i < count; i++) {
    int r = order[i];
    if (((ok & prefer) >> r) & 1u) {
      return r;
    }
  }
  return RM_NONE;
}

static uint32_t rm_short_side(const RmAlloc *a, int n) {
  uint32_t shorts = 0xFF00u;
  if (!a->st || !(a->st->ext & RISCV_EXT_C)) {
    return 0xFFFFFFFFu;
  }
  return a->gain[n] > 0 ? shorts : ~shorts;
}

static int rm_tie_color(const RmAlloc *a, int n, uint32_t ok) {
  int t = a->tie[n];
  int c;
  if (!a->st || !(a->st->ext & RISCV_EXT_C) || t == RM_NONE) {
    return RM_NONE;
  }
  t = rm_alias(a, t);
  c = a->color[t];
  if (c < 0 || c >= 32 || !((ok >> c) & 1u) ||
      (a->state[t] != RM_N_COLORED && !rm_precolored(a, t))) {
    return RM_NONE;
  }
  return c;
}

static int rm_choose_color(RmAlloc *a, int n, uint32_t ok) {
  const int *order = a->st && a->st->order == RM_ORDER_TEMPS_FIRST
                         ? rm_order_temps
                         : rm_order_args;
  uint32_t free_regs = a->m->handler ? a->m->handler_free : 0;
  int c = rm_partner_color(a, n, ok);
  if (c != RM_NONE) {
    return c;
  }
  c = rm_tie_color(a, n, ok);
  if (c != RM_NONE) {
    return c;
  }
  if (free_regs) {
    c = rm_first_in(order, 13, ok, free_regs);
    if (c == RM_NONE) {
      c = rm_first_in(rm_order_saved, 12, ok, free_regs);
    }
    if (c != RM_NONE) {
      return c;
    }
  }
  c = rm_first_in(order, 13, ok, rm_short_side(a, n));
  if (c != RM_NONE) {
    return c;
  }
  c = rm_first_in(order, 13, ok, 0xFFFFFFFFu);
  if (c != RM_NONE) {
    return c;
  }
  c = rm_first_in(rm_order_saved, 12, ok, a->used_callee);
  return c != RM_NONE ? c : rm_first_in(rm_order_saved, 12, ok, 0xFFFFFFFFu);
}

static void rm_assign_one(RmAlloc *a, int n) {
  uint32_t ok = rm_pool_mask();
  int i;
  int c;
  for (i = 0; i < a->adj[n].len; i++) {
    int w = rm_alias(a, a->adj[n].items[i]);
    if (a->state[w] == RM_N_COLORED || rm_precolored(a, w)) {
      ok &= ~(1u << a->color[w]);
    }
  }
  if (!ok) {
    a->state[n] = RM_N_SPILLED;
    a->spilled++;
    return;
  }
  c = rm_choose_color(a, n, ok);
  a->state[n] = RM_N_COLORED;
  a->color[n] = c;
  if (riscv_reg_is_callee_saved(c)) {
    a->used_callee |= 1u << c;
  }
}

static void rm_assign_colors(RmAlloc *a) {
  int n;
  for (n = 32; n < a->n; n++) {
    if (a->state[n] == RM_N_COALESCED) {
      a->gain[rm_alias(a, n)] += a->gain[n];
    }
  }
  while (a->select.len > 0) {
    rm_assign_one(a, a->select.items[--a->select.len]);
  }
  rm_recolor_short(a);
  for (n = 32; n < a->n; n++) {
    if (a->state[n] == RM_N_COALESCED) {
      int r = rm_alias(a, n);
      a->color[n] = a->state[r] == RM_N_SPILLED ? RM_NONE : a->color[r];
    }
  }
}

void rm_color_graph(RmAlloc *a) {
  char *seen = calloc((size_t)a->n + 1, 1);
  rm_make_worklists(a);
  while (seen && rm_step(a, seen)) {
  }
  free(seen);
  rm_assign_colors(a);
}
