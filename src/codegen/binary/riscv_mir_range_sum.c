#include "codegen/binary/riscv_mir_range.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
  RmRangeCtx *c;
  int *index;
  int *low;
  int *comp;
  int *held;
  int *frame_value;
  int *frame_edge;
  int top;
  int depth;
  int clock;
  int count;
  RmRange *base;
  int64_t *below;
  int64_t *above;
  unsigned char *bad;
  unsigned char *cyclic;
} RmSums;

static int rm_in_loop(const RmRangeCtx *c, int loop, int block) {
  int at = c->block_loop[block];
  while (at != RM_NONE && at != loop) {
    at = c->loop_parent[at];
  }
  return at == loop;
}

static int rm_counter_shape(const RmRangeCtx *c, int i, int *from,
                            int64_t *step) {
  int code = c->code[i];
  int a = c->opv[2 * i];
  int b = c->opv[2 * i + 1];
  RmRange ar = c->opr[2 * i];
  RmRange br = c->opr[2 * i + 1];
  if (c->dest[i] == RM_NONE) {
    return 0;
  }
  if (code == RM_RC_ADD && a != RM_NONE && b == RM_NONE && br.lo == br.hi) {
    *from = 2 * i;
    *step = br.lo;
  } else if (code == RM_RC_ADD && b != RM_NONE && a == RM_NONE &&
             ar.lo == ar.hi) {
    *from = 2 * i + 1;
    *step = ar.lo;
  } else if (code == RM_RC_SUB && a != RM_NONE && b == RM_NONE &&
             br.lo == br.hi && br.lo != INT64_MIN) {
    *from = 2 * i;
    *step = -br.lo;
  } else {
    return 0;
  }
  return *step != 0;
}

static int rm_counter_defs(const RmRangeCtx *c, int loop, int i, int from) {
  int to = c->dest[i];
  int e;
  for (e = c->def_start[to]; e < c->def_start[to + 1]; e++) {
    int d = c->def_at[e];
    if (d != i && rm_in_loop(c, loop, c->block_of[d])) {
      return 0;
    }
  }
  if (from == to) {
    return 1;
  }
  for (e = c->def_start[from]; e < c->def_start[from + 1]; e++) {
    int d = c->def_at[e];
    if (rm_in_loop(c, loop, c->block_of[d]) &&
        (c->code[d] != RM_RC_COPY || c->opv[2 * d] != to)) {
      return 0;
    }
  }
  return 1;
}

static int rm_counter_copied(const RmRangeCtx *c, int i, int from,
                             int latch) {
  int block = c->block_of[i];
  int e;
  for (e = c->def_start[from]; e < c->def_start[from + 1]; e++) {
    int d = c->def_at[e];
    int at = c->block_of[d];
    if (c->code[d] != RM_RC_COPY || c->opv[2 * d] != c->dest[i] ||
        !rm_range_dominates(c, at, latch)) {
      continue;
    }
    if (at == block ? d > i : rm_range_dominates(c, block, at)) {
      return 1;
    }
  }
  return 0;
}

static int rm_counter_cycles(const RmRangeCtx *c, int loop, int i,
                             int from) {
  int head = c->loop_head[loop];
  int block = c->block_of[i];
  int e;
  for (e = c->pred_start[head]; e < c->pred_start[head + 1]; e++) {
    int p = c->pred[e];
    if (!rm_range_dominates(c, head, p)) {
      continue;
    }
    if (!rm_range_dominates(c, block, p)) {
      return 0;
    }
    if (from != c->dest[i] && !rm_counter_copied(c, i, from, p)) {
      return 0;
    }
  }
  return 1;
}

static int64_t rm_counter_trips(RmRangeCtx *c, int i, int from,
                                int64_t step) {
  RmRange r = rm_range_use(c, from, 0);
  RmRange moved;
  uint64_t span;
  uint64_t size;
  if (rm_range_empty(r)) {
    return 0;
  }
  moved = rm_range_add(r, rm_range_point(step));
  if (rm_range_is_full(moved) || !rm_range_within(moved, c->fixed[i]) ||
      !rm_range_within(moved, c->fit[c->dest[i]])) {
    return 0;
  }
  span = (uint64_t)r.hi - (uint64_t)r.lo;
  size = step > 0 ? (uint64_t)step : (uint64_t)0 - (uint64_t)step;
  if (span / size >= (uint64_t)RM_RANGE_TRIPS_MAX) {
    return 0;
  }
  return (int64_t)(span / size) + 1;
}

static int rm_shrink_shape(const RmRangeCtx *c, int i, int64_t *factor) {
  int code = c->code[i];
  RmRange b = c->opr[2 * i + 1];
  if (c->dest[i] == RM_NONE || c->opv[2 * i] == RM_NONE ||
      c->opv[2 * i + 1] != RM_NONE || b.lo != b.hi) {
    return 0;
  }
  if (code == RM_RC_DIV && b.lo >= 2) {
    *factor = b.lo;
    return 1;
  }
  if (code == RM_RC_SHR && b.lo >= 1 && b.lo < 8 * c->width[i] &&
      b.lo <= 62) {
    *factor = (int64_t)1 << b.lo;
    return 1;
  }
  return 0;
}

static int64_t rm_shrink_trips(RmRangeCtx *c, int i, int64_t factor) {
  const IRInstruction *in = &c->fn->instructions[i];
  RmRange r = rm_range_use(c, 2 * i, 0);
  uint64_t low;
  uint64_t top;
  int64_t count = 1;
  if (rm_range_empty(r)) {
    return 0;
  }
  low = rm_range_floor(c, 2 * i);
  if (r.lo >= 1 && (uint64_t)r.lo > low) {
    low = (uint64_t)r.lo;
  }
  if (low == 0) {
    return 0;
  }
  if (r.lo >= 0) {
    if (c->width[i] < RV_SLOT &&
        !rm_range_within(r, rm_range_width(c->width[i],
                                           in->is_unsigned != 0))) {
      return 0;
    }
    top = (uint64_t)r.hi;
  } else {
    if (!in->is_unsigned || c->width[i] < RV_SLOT) {
      return 0;
    }
    top = UINT64_MAX;
  }
  while (low <= top / (uint64_t)factor) {
    low *= (uint64_t)factor;
    count++;
  }
  return count;
}

static int64_t rm_trips_at(RmRangeCtx *c, int loop, int i) {
  int from = RM_NONE;
  int64_t step = 0;
  if (rm_counter_shape(c, i, &from, &step)) {
    return rm_counter_defs(c, loop, i, c->opv[from]) &&
                   rm_counter_cycles(c, loop, i, c->opv[from])
               ? rm_counter_trips(c, i, from, step)
               : 0;
  }
  if (rm_shrink_shape(c, i, &step)) {
    return rm_counter_defs(c, loop, i, c->opv[2 * i]) &&
                   rm_counter_cycles(c, loop, i, c->opv[2 * i])
               ? rm_shrink_trips(c, i, step)
               : 0;
  }
  return 0;
}

static void rm_range_trips(RmRangeCtx *c) {
  int i;
  for (i = 0; i < c->nloops; i++) {
    c->loop_trips[i] = 0;
    c->loop_counter[i] = RM_NONE;
  }
  for (i = 0; i < c->n; i++) {
    int block = c->block_of[i];
    int loop = c->pre[block] != RM_NONE ? c->block_loop[block] : RM_NONE;
    int64_t trips = loop != RM_NONE ? rm_trips_at(c, loop, i) : 0;
    if (trips > 0 && (c->loop_trips[loop] == 0 ||
                      trips < c->loop_trips[loop])) {
      c->loop_trips[loop] = trips;
      c->loop_counter[loop] = i;
    }
  }
}

static int64_t rm_block_runs(const RmRangeCtx *c, int block) {
  int64_t total = 1;
  int loop = c->block_loop[block];
  int at = block;
  if (c->pre[block] == RM_NONE) {
    return 0;
  }
  while (loop != RM_NONE) {
    int64_t trips = c->loop_trips[loop];
    int counter;
    if (trips == 0) {
      return 0;
    }
    counter = c->block_of[c->loop_counter[loop]];
    if (counter != at && !rm_range_dominates(c, counter, at)) {
      trips++;
    }
    if (!rm_range_mul_ok(total, trips, &total) ||
        total > (int64_t)RM_RANGE_TRIPS_MAX * 1024) {
      return 0;
    }
    at = c->loop_head[loop];
    loop = c->loop_parent[loop];
  }
  return total;
}

static int rm_flow_operand(const RmRangeCtx *c, int d, int slot) {
  int code = c->code[d];
  int arith = code >= RM_RC_ADD && code <= RM_RC_REM;
  if (slot == 0) {
    return arith || code == RM_RC_NEG || code == RM_RC_NOT ||
                   code == RM_RC_CAST || code == RM_RC_COPY
               ? c->opv[2 * d]
               : RM_NONE;
  }
  if (slot == 1) {
    return arith || code == RM_RC_SELECT ? c->opv[2 * d + 1] : RM_NONE;
  }
  return code == RM_RC_SELECT ? c->extra[c->extra_of[d]].value : RM_NONE;
}

static void rm_sums_enter(RmSums *t, int value) {
  t->index[value] = ++t->clock;
  t->low[value] = t->clock;
  t->held[t->top++] = value;
  t->frame_value[t->depth] = value;
  t->frame_edge[t->depth++] = 0;
}

static int rm_sums_step(RmSums *t, int value) {
  RmRangeCtx *c = t->c;
  int defs = c->def_start[value + 1] - c->def_start[value];
  int *edge = &t->frame_edge[t->depth - 1];
  while (*edge < 3 * defs) {
    int d = c->def_at[c->def_start[value] + *edge / 3];
    int w = rm_flow_operand(c, d, *edge % 3);
    (*edge)++;
    if (w == RM_NONE) {
      continue;
    }
    if (t->index[w] == 0) {
      rm_sums_enter(t, w);
      return 1;
    }
    if (t->comp[w] == RM_NONE && t->index[w] < t->low[value]) {
      t->low[value] = t->index[w];
    }
  }
  return 0;
}

static void rm_sums_leave(RmSums *t, int value) {
  t->depth--;
  if (t->low[value] == t->index[value]) {
    int w;
    do {
      w = t->held[--t->top];
      t->comp[w] = t->count;
    } while (w != value);
    t->count++;
  }
  if (t->depth > 0) {
    int parent = t->frame_value[t->depth - 1];
    if (t->low[value] < t->low[parent]) {
      t->low[parent] = t->low[value];
    }
  }
}

static void rm_sums_components(RmSums *t) {
  RmRangeCtx *c = t->c;
  int v;
  for (v = 0; v < c->nv; v++) {
    t->comp[v] = RM_NONE;
  }
  for (v = 0; v < c->nv; v++) {
    if (c->s->home[v] == RM_NONE || t->index[v] != 0) {
      continue;
    }
    rm_sums_enter(t, v);
    while (t->depth > 0) {
      int at = t->frame_value[t->depth - 1];
      if (!rm_sums_step(t, at)) {
        rm_sums_leave(t, at);
      }
    }
  }
}

static int rm_sums_inside(const RmSums *t, int k, int value) {
  return value != RM_NONE && t->comp[value] == k;
}

static void rm_sums_term(RmSums *t, int k, int d, int use, int negate) {
  RmRangeCtx *c = t->c;
  RmRange r = rm_range_use(c, use, 0);
  int64_t runs = rm_block_runs(c, c->block_of[d]);
  int64_t low;
  int64_t high;
  if (rm_range_empty(r)) {
    return;
  }
  if (negate) {
    r = rm_range_negate(r);
  }
  if (runs == 0 || c->width[d] < RV_SLOT ||
      !rm_range_mul_ok(runs, r.lo < 0 ? r.lo : 0, &low) ||
      !rm_range_mul_ok(runs, r.hi > 0 ? r.hi : 0, &high) ||
      !rm_range_add_ok(t->below[k], low, &t->below[k]) ||
      !rm_range_add_ok(t->above[k], high, &t->above[k])) {
    t->bad[k] = 1;
  }
}

static void rm_sums_def(RmSums *t, int value, int d) {
  RmRangeCtx *c = t->c;
  int k = t->comp[value];
  int code = c->code[d];
  int a = rm_sums_inside(t, k, rm_flow_operand(c, d, 0));
  int b = rm_sums_inside(t, k, rm_flow_operand(c, d, 1));
  int x = rm_sums_inside(t, k, rm_flow_operand(c, d, 2));
  if (!a && !b && !x) {
    t->base[k] = rm_range_join(
        t->base[k], rm_range_fit(rm_range_def(c, d), c->fit[value]));
    return;
  }
  t->cyclic[k] = 1;
  if (!rm_range_is_full(c->fit[value])) {
    t->bad[k] = 1;
  }
  if (code == RM_RC_COPY) {
    return;
  }
  if (code == RM_RC_CAST) {
    t->bad[k] |= !rm_range_is_full(c->fixed[d]);
  } else if (code == RM_RC_SELECT) {
    if (!b) {
      t->base[k] = rm_range_join(t->base[k], rm_range_use(c, 2 * d + 1, 0));
    }
    if (!x) {
      t->base[k] = rm_range_join(
          t->base[k], rm_range_use(c, 2 * c->n + c->extra_of[d], 0));
    }
  } else if (code == RM_RC_ADD && a != b) {
    rm_sums_term(t, k, d, a ? 2 * d + 1 : 2 * d, 0);
  } else if (code == RM_RC_SUB && a && !b) {
    rm_sums_term(t, k, d, 2 * d + 1, 1);
  } else {
    t->bad[k] = 1;
  }
}

static int rm_sums_apply(RmSums *t) {
  RmRangeCtx *c = t->c;
  int changed = 0;
  int v;
  for (v = 0; v < c->nv; v++) {
    int k = t->comp[v];
    RmRange bound;
    RmRange next;
    if (k == RM_NONE || !t->cyclic[k] || t->bad[k] ||
        rm_range_empty(t->base[k])) {
      continue;
    }
    if (!rm_range_add_ok(t->base[k].lo, t->below[k], &bound.lo) ||
        !rm_range_add_ok(t->base[k].hi, t->above[k], &bound.hi)) {
      continue;
    }
    next = rm_range_meet(c->x[v], bound);
    if (!rm_range_same(next, c->x[v])) {
      c->x[v] = next;
      changed = 1;
    }
  }
  return changed;
}

static void rm_sums_collect(RmSums *t) {
  RmRangeCtx *c = t->c;
  int v;
  int e;
  for (v = 0; v < c->nv; v++) {
    int k = t->comp[v];
    if (k == RM_NONE) {
      continue;
    }
    t->base[k] = rm_range_join(t->base[k], c->seed[v]);
    for (e = c->def_start[v]; e < c->def_start[v + 1]; e++) {
      rm_sums_def(t, v, c->def_at[e]);
    }
  }
}

static int rm_sums_alloc(RmSums *t, size_t nv) {
  size_t k;
  t->index = calloc(nv + 1, sizeof(int));
  t->low = calloc(nv + 1, sizeof(int));
  t->comp = malloc((nv + 1) * sizeof(int));
  t->held = malloc((nv + 1) * sizeof(int));
  t->frame_value = malloc((nv + 1) * sizeof(int));
  t->frame_edge = malloc((nv + 1) * sizeof(int));
  t->base = malloc((nv + 1) * sizeof(RmRange));
  t->below = calloc(nv + 1, sizeof(int64_t));
  t->above = calloc(nv + 1, sizeof(int64_t));
  t->bad = calloc(nv + 1, 1);
  t->cyclic = calloc(nv + 1, 1);
  if (!t->index || !t->low || !t->comp || !t->held || !t->frame_value ||
      !t->frame_edge || !t->base || !t->below || !t->above || !t->bad ||
      !t->cyclic) {
    return 0;
  }
  for (k = 0; k <= nv; k++) {
    t->base[k] = rm_range_none();
  }
  return 1;
}

static void rm_sums_free(RmSums *t) {
  free(t->index);
  free(t->low);
  free(t->comp);
  free(t->held);
  free(t->frame_value);
  free(t->frame_edge);
  free(t->base);
  free(t->below);
  free(t->above);
  free(t->bad);
  free(t->cyclic);
}

int rm_range_sums(RmRangeCtx *c) {
  RmSums t;
  int changed = 0;
  memset(&t, 0, sizeof(t));
  t.c = c;
  if (!c->reducible || !rm_range_spend(c, 2 * (int64_t)c->n)) {
    return 0;
  }
  rm_range_trips(c);
  if (rm_sums_alloc(&t, (size_t)c->nv)) {
    rm_sums_components(&t);
    rm_sums_collect(&t);
    changed = rm_sums_apply(&t);
  }
  rm_sums_free(&t);
  return changed;
}
