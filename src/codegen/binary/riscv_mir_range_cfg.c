#include "codegen/binary/riscv_mir_range.h"

#include <stdlib.h>
#include <string.h>

static int rm_range_ends_block(const IRInstruction *in) {
  return in->op == IR_OP_JUMP || in->op == IR_OP_BRANCH_ZERO ||
         in->op == IR_OP_BRANCH_EQ || in->op == IR_OP_RETURN;
}

static int rm_range_split(RmRangeCtx *c) {
  const IRInstruction *code = c->fn->instructions;
  int nb = 0;
  int i;
  c->block_of = malloc((size_t)c->n * sizeof(int));
  if (!c->block_of) {
    return 0;
  }
  for (i = 0; i < c->n; i++) {
    if (i == 0 || code[i].op == IR_OP_LABEL ||
        rm_range_ends_block(&code[i - 1])) {
      nb++;
    }
    c->block_of[i] = nb - 1;
  }
  c->nb = nb;
  c->first = malloc((size_t)(nb + 1) * sizeof(int));
  if (!c->first) {
    return 0;
  }
  for (i = c->n - 1; i >= 0; i--) {
    c->first[c->block_of[i]] = i;
  }
  c->first[nb] = c->n;
  return 1;
}

static int rm_range_targets(RmRangeCtx *c, RvMap *labels) {
  const IRInstruction *code = c->fn->instructions;
  int b;
  for (b = 0; b < c->nb; b++) {
    const IRInstruction *last = &code[c->first[b + 1] - 1];
    int taken = RM_NONE;
    int next = b + 1 < c->nb ? b + 1 : RM_NONE;
    if (last->op == IR_OP_JUMP || last->op == IR_OP_BRANCH_ZERO ||
        last->op == IR_OP_BRANCH_EQ) {
      if (!last->text || !rv_map_get(labels, last->text, &taken)) {
        return 0;
      }
    }
    if (last->op == IR_OP_JUMP || last->op == IR_OP_RETURN) {
      next = RM_NONE;
    }
    c->succ[2 * b] = taken;
    c->succ[2 * b + 1] = next;
  }
  return 1;
}

static int rm_range_edges(RmRangeCtx *c) {
  const IRInstruction *code = c->fn->instructions;
  RvMap labels;
  int ok = 1;
  int b;
  c->succ = malloc((size_t)c->nb * 2 * sizeof(int));
  if (!c->succ || !rv_map_init(&labels, (size_t)c->nb + 1)) {
    return 0;
  }
  for (b = 0; b < c->nb && ok; b++) {
    const IRInstruction *head = &code[c->first[b]];
    if (head->op == IR_OP_LABEL) {
      ok = head->text && rv_map_put(&labels, head->text, b);
    }
  }
  ok = ok && rm_range_targets(c, &labels);
  rv_map_free(&labels);
  return ok;
}

static int rm_range_order(RmRangeCtx *c) {
  int *state = calloc((size_t)c->nb + 1, sizeof(int));
  int *stack = c->stack;
  int top = 0;
  int count = 0;
  int b;
  if (!state) {
    return 0;
  }
  for (b = 0; b < c->nb; b++) {
    c->pre[b] = RM_NONE;
  }
  stack[top++] = 0;
  state[0] = 1;
  while (top > 0) {
    int at = stack[top - 1];
    int slot = state[at] - 1;
    int to = slot < 2 ? c->succ[2 * at + slot] : RM_NONE;
    if (slot >= 2) {
      c->post[count++] = at;
      top--;
      continue;
    }
    state[at]++;
    if (to != RM_NONE && !state[to]) {
      state[to] = 1;
      stack[top++] = to;
    }
  }
  c->reach = count;
  for (b = 0; b < count; b++) {
    c->rpo[b] = c->post[count - 1 - b];
    c->pre[c->rpo[b]] = b;
  }
  free(state);
  return 1;
}

static int rm_range_predecessors(RmRangeCtx *c) {
  int total = 0;
  int b;
  int k;
  c->pred_start = calloc((size_t)c->nb + 2, sizeof(int));
  c->pred = malloc(((size_t)c->nb * 2 + 1) * sizeof(int));
  if (!c->pred_start || !c->pred) {
    return 0;
  }
  for (b = 0; b < c->nb; b++) {
    for (k = 0; k < 2; k++) {
      int to = c->succ[2 * b + k];
      if (to != RM_NONE && c->pre[b] != RM_NONE &&
          (k == 0 || to != c->succ[2 * b])) {
        c->pred_start[to + 1]++;
      }
    }
  }
  for (b = 0; b < c->nb; b++) {
    total += c->pred_start[b + 1];
    c->pred_start[b + 1] = total - c->pred_start[b + 1];
  }
  for (b = 0; b < c->nb; b++) {
    for (k = 0; k < 2; k++) {
      int to = c->succ[2 * b + k];
      if (to != RM_NONE && c->pre[b] != RM_NONE &&
          (k == 0 || to != c->succ[2 * b])) {
        c->pred[c->pred_start[to + 1]++] = b;
      }
    }
  }
  return 1;
}

static int rm_range_common(const RmRangeCtx *c, int a, int b) {
  while (a != b) {
    while (c->pre[a] > c->pre[b]) {
      a = c->idom[a];
    }
    while (c->pre[b] > c->pre[a]) {
      b = c->idom[b];
    }
  }
  return a;
}

static void rm_range_immediate(RmRangeCtx *c) {
  int changed = 1;
  int b;
  int k;
  for (b = 0; b < c->nb; b++) {
    c->idom[b] = RM_NONE;
  }
  c->idom[0] = 0;
  while (changed) {
    changed = 0;
    for (k = 1; k < c->reach; k++) {
      int at = c->rpo[k];
      int best = RM_NONE;
      int e;
      for (e = c->pred_start[at]; e < c->pred_start[at + 1]; e++) {
        int p = c->pred[e];
        if (c->idom[p] == RM_NONE) {
          continue;
        }
        best = best == RM_NONE ? p : rm_range_common(c, p, best);
      }
      if (best != c->idom[at]) {
        c->idom[at] = best;
        changed = 1;
      }
    }
  }
}

static int rm_range_number(RmRangeCtx *c) {
  int *child = calloc((size_t)c->nb + 2, sizeof(int));
  int *list = malloc(((size_t)c->nb + 1) * sizeof(int));
  int *next = malloc(((size_t)c->nb + 1) * sizeof(int));
  int *stack = c->stack;
  int top = 0;
  int clock = 0;
  int total = 0;
  int b;
  if (!child || !list || !next) {
    free(child);
    free(list);
    free(next);
    return 0;
  }
  for (b = 1; b < c->nb; b++) {
    if (c->idom[b] != RM_NONE) {
      child[c->idom[b] + 1]++;
    }
  }
  for (b = 0; b < c->nb; b++) {
    total += child[b + 1];
    child[b + 1] = total - child[b + 1];
  }
  for (b = 1; b < c->nb; b++) {
    if (c->idom[b] != RM_NONE) {
      list[child[c->idom[b] + 1]++] = b;
    }
  }
  for (b = 0; b < c->nb; b++) {
    c->pre[b] = RM_NONE;
    c->post[b] = RM_NONE;
    next[b] = b > 0 ? child[b] : 0;
  }
  stack[top++] = 0;
  c->pre[0] = clock++;
  while (top > 0) {
    int at = stack[top - 1];
    if (next[at] < child[at + 1]) {
      int to = list[next[at]++];
      c->pre[to] = clock++;
      stack[top++] = to;
    } else {
      c->post[at] = clock++;
      top--;
    }
  }
  free(child);
  free(list);
  free(next);
  return 1;
}

int rm_range_dominates(const RmRangeCtx *c, int a, int b) {
  return c->pre[a] != RM_NONE && c->pre[b] != RM_NONE &&
         c->pre[a] <= c->pre[b] && c->post[b] <= c->post[a];
}

int rm_range_cfg(RmRangeCtx *c) {
  size_t cells;
  if (c->n <= 0 || !rm_range_split(c)) {
    return 0;
  }
  cells = ((size_t)c->nb + 2) * sizeof(int);
  c->stack = malloc(cells);
  c->idom = malloc(cells);
  c->pre = malloc(cells);
  c->post = malloc(cells);
  c->rpo = malloc(cells);
  c->taint = calloc((size_t)c->nb + 1, 1);
  if (!c->stack || !c->idom || !c->pre || !c->post || !c->rpo ||
      !c->taint) {
    return 0;
  }
  if (!rm_range_edges(c) || !rm_range_order(c) ||
      !rm_range_predecessors(c)) {
    return 0;
  }
  rm_range_immediate(c);
  return rm_range_number(c);
}

static int rm_range_reducible(RmRangeCtx *c) {
  unsigned char *state = calloc((size_t)c->nb + 1, 1);
  int *stack = c->stack;
  int top = 0;
  int ok = 1;
  if (!state) {
    return 0;
  }
  stack[top++] = 0;
  state[0] = 1;
  while (top > 0 && ok) {
    int at = stack[top - 1];
    int slot = state[at] - 1;
    int to = slot < 2 ? c->succ[2 * at + slot] : RM_NONE;
    if (slot >= 2) {
      state[at] = 4;
      top--;
      continue;
    }
    state[at]++;
    if (to == RM_NONE) {
      continue;
    }
    if (!state[to]) {
      state[to] = 1;
      stack[top++] = to;
    } else if (state[to] < 4 && !rm_range_dominates(c, to, at)) {
      ok = 0;
    }
  }
  free(state);
  return ok;
}

static int rm_range_is_latch(const RmRangeCtx *c, int head, int p) {
  return rm_range_dominates(c, head, p);
}

static int rm_range_collect(RmRangeCtx *c, int loop, int head, int *stamp) {
  int *stack = c->stack;
  int top = 0;
  int e;
  stamp[head] = loop + 1;
  for (e = c->pred_start[head]; e < c->pred_start[head + 1]; e++) {
    int p = c->pred[e];
    if (rm_range_is_latch(c, head, p) && stamp[p] != loop + 1) {
      stamp[p] = loop + 1;
      stack[top++] = p;
    }
  }
  while (top > 0) {
    int at = stack[--top];
    if (!rm_range_dominates(c, head, at) || !rm_range_spend(c, 1)) {
      return 0;
    }
    c->block_loop[at] = loop;
    for (e = c->pred_start[at]; e < c->pred_start[at + 1]; e++) {
      int p = c->pred[e];
      if (stamp[p] != loop + 1) {
        stamp[p] = loop + 1;
        stack[top++] = p;
      }
    }
  }
  return 1;
}

static int rm_range_has_latch(const RmRangeCtx *c, int head) {
  int e;
  for (e = c->pred_start[head]; e < c->pred_start[head + 1]; e++) {
    if (rm_range_is_latch(c, head, c->pred[e])) {
      return 1;
    }
  }
  return 0;
}

int rm_range_loops(RmRangeCtx *c) {
  size_t cells = ((size_t)c->nb + 1) * sizeof(int);
  int *stamp = calloc((size_t)c->nb + 1, sizeof(int));
  int ok;
  int b;
  int k;
  c->loop_head = malloc(cells);
  c->loop_parent = malloc(cells);
  c->block_loop = malloc(cells);
  c->loop_trips = malloc(((size_t)c->nb + 1) * sizeof(int64_t));
  c->loop_counter = malloc(cells);
  ok = stamp && c->loop_head && c->loop_parent && c->block_loop &&
       c->loop_trips && c->loop_counter && rm_range_reducible(c);
  for (b = 0; ok && b < c->nb; b++) {
    c->block_loop[b] = RM_NONE;
  }
  for (k = 0; ok && k < c->reach; k++) {
    int head = c->rpo[k];
    int loop = c->nloops;
    if (!rm_range_has_latch(c, head)) {
      continue;
    }
    c->loop_head[loop] = head;
    c->loop_parent[loop] = c->block_loop[head];
    c->nloops++;
    ok = rm_range_collect(c, loop, head, stamp);
    c->block_loop[head] = loop;
  }
  free(stamp);
  c->reducible = ok;
  return ok;
}
