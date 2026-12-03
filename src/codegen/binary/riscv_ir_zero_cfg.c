#include "codegen/binary/riscv_ir_zero.h"

#include <stdlib.h>
#include <string.h>

#define RZ_GUARD_BLOCKS 8
#define RZ_TRIP_MAX ((int64_t)1 << 20)
#define RZ_BLOCKS_MAX 4096

int rz_last_real(const IRFunction *fn, int first, int last) {
  int i;
  for (i = last; i >= first; i--) {
    if (fn->instructions[i].op != IR_OP_NOP) {
      return i;
    }
  }
  return RZ_NONE;
}

static int rz_falls_to_label(const IRBasicBlock *next, const char *label) {
  return next && next->label && label && strcmp(next->label, label) == 0;
}

static int rz_edges_expected(const IRFunction *fn, const IRBasicBlock *blocks,
                             size_t index, size_t count) {
  const IRBasicBlock *b = &blocks[index];
  const IRBasicBlock *next = index + 1 < count ? &blocks[index + 1] : NULL;
  int last = rz_last_real(fn, (int)b->first_instruction,
                          (int)(b->first_instruction + b->instruction_count) -
                              1);
  const IRInstruction *in = last >= 0 ? &fn->instructions[last] : NULL;
  IROpcode op = in ? in->op : IR_OP_NOP;
  if (op == IR_OP_RETURN) {
    return b->successor_count == 0;
  }
  if (op == IR_OP_JUMP) {
    return b->successor_count == 1;
  }
  if (op == IR_OP_BRANCH_ZERO || op == IR_OP_BRANCH_EQ) {
    if (!next) {
      return b->successor_count == 1;
    }
    return b->successor_count == 2 ||
           (b->successor_count == 1 && rz_falls_to_label(next, in->text));
  }
  return b->successor_count == (next ? 1u : 0u);
}

static int rz_cfg_alloc(RzCfg *g, int n, size_t edges, size_t count) {
  g->count = n;
  g->succ = malloc((edges + 1) * sizeof(int));
  g->pred = malloc((edges + 1) * sizeof(int));
  g->succ_start = calloc((size_t)n + 2, sizeof(int));
  g->pred_start = calloc((size_t)n + 2, sizeof(int));
  g->first = malloc(((size_t)n + 1) * sizeof(int));
  g->last = malloc(((size_t)n + 1) * sizeof(int));
  g->block_of = malloc((count + 1) * sizeof(int));
  g->idom = malloc(((size_t)n + 1) * sizeof(int));
  g->order = malloc(((size_t)n + 1) * sizeof(int));
  g->loop_head = malloc(((size_t)n + 1) * sizeof(int));
  g->loop_trip = malloc(((size_t)n + 1) * sizeof(int64_t));
  return g->succ && g->pred && g->succ_start && g->pred_start && g->first &&
         g->last && g->block_of && g->idom && g->order && g->loop_head &&
         g->loop_trip;
}

static int rz_cfg_edges(RzCfg *g, const IRBasicBlock *blocks) {
  int b;
  int e = 0;
  int *fill;
  for (b = 0; b < g->count; b++) {
    size_t k;
    g->succ_start[b] = e;
    for (k = 0; k < blocks[b].successor_count; k++) {
      g->succ[e++] = (int)blocks[b].successors[k];
      g->pred_start[blocks[b].successors[k] + 1]++;
    }
  }
  g->succ_start[g->count] = e;
  for (b = 0; b < g->count; b++) {
    g->pred_start[b + 1] += g->pred_start[b];
  }
  fill = malloc(((size_t)g->count + 1) * sizeof(int));
  if (!fill) {
    return 0;
  }
  memcpy(fill, g->pred_start, (size_t)g->count * sizeof(int));
  for (b = 0; b < g->count; b++) {
    int k;
    for (k = g->succ_start[b]; k < g->succ_start[b + 1]; k++) {
      g->pred[fill[g->succ[k]]++] = b;
    }
  }
  free(fill);
  return 1;
}

static int rz_postorder(RzCfg *g, int *post) {
  int *stack = malloc(((size_t)g->count + 1) * sizeof(int));
  int *next = calloc((size_t)g->count + 1, sizeof(int));
  unsigned char *seen = calloc((size_t)g->count + 1, 1);
  int depth = 0;
  int n = 0;
  if (!stack || !next || !seen) {
    free(stack);
    free(next);
    free(seen);
    return -1;
  }
  stack[depth++] = 0;
  seen[0] = 1;
  while (depth > 0) {
    int b = stack[depth - 1];
    int k = g->succ_start[b] + next[b];
    if (k < g->succ_start[b + 1]) {
      int s = g->succ[k];
      next[b]++;
      if (!seen[s]) {
        seen[s] = 1;
        stack[depth++] = s;
      }
      continue;
    }
    post[b] = n;
    g->order[n++] = b;
    depth--;
  }
  free(stack);
  free(next);
  free(seen);
  return n;
}

static int rz_intersect(const RzCfg *g, const int *post, int a, int b) {
  while (a != b) {
    while (post[a] < post[b]) {
      a = g->idom[a];
    }
    while (post[b] < post[a]) {
      b = g->idom[b];
    }
  }
  return a;
}

static int rz_idom_step(RzCfg *g, const int *post, int b) {
  int best = RZ_NONE;
  int k;
  for (k = g->pred_start[b]; k < g->pred_start[b + 1]; k++) {
    int p = g->pred[k];
    if (g->idom[p] == RZ_NONE) {
      continue;
    }
    best = best == RZ_NONE ? p : rz_intersect(g, post, p, best);
  }
  if (best != RZ_NONE && g->idom[b] != best) {
    g->idom[b] = best;
    return 1;
  }
  return 0;
}

static int rz_dominators(RzCfg *g) {
  int *post = malloc(((size_t)g->count + 1) * sizeof(int));
  int n;
  int changed = 1;
  int b;
  if (!post) {
    return 0;
  }
  for (b = 0; b < g->count; b++) {
    post[b] = -1;
    g->idom[b] = RZ_NONE;
  }
  n = rz_postorder(g, post);
  if (n < 0) {
    free(post);
    return 0;
  }
  g->reachable = n;
  g->idom[0] = 0;
  while (changed) {
    int k;
    changed = 0;
    for (k = n - 2; k >= 0; k--) {
      changed |= rz_idom_step(g, post, g->order[k]);
    }
  }
  free(post);
  return 1;
}

int rz_dominates(const RzCfg *g, int a, int b) {
  int steps = 0;
  if (g->idom[b] == RZ_NONE || g->idom[a] == RZ_NONE) {
    return 0;
  }
  while (b != a && b != 0 && steps++ <= g->count) {
    b = g->idom[b];
  }
  return b == a;
}

int rz_in_loop(const RzCfg *g, int loop, int block) {
  return g->loop_body[(size_t)loop * (size_t)g->count + (size_t)block] != 0;
}

static void rz_loop_collect(RzCfg *g, int loop, int latch, int *stack) {
  unsigned char *body = g->loop_body + (size_t)loop * (size_t)g->count;
  int depth = 0;
  body[g->loop_head[loop]] = 1;
  if (!body[latch]) {
    body[latch] = 1;
    stack[depth++] = latch;
  }
  while (depth > 0) {
    int b = stack[--depth];
    int k;
    for (k = g->pred_start[b]; k < g->pred_start[b + 1]; k++) {
      int p = g->pred[k];
      if (!body[p] && g->idom[p] != RZ_NONE) {
        body[p] = 1;
        stack[depth++] = p;
      }
    }
  }
}

static int rz_loop_of_head(RzCfg *g, int head) {
  int l;
  for (l = 0; l < g->nloops; l++) {
    if (g->loop_head[l] == head) {
      return l;
    }
  }
  g->loop_head[g->nloops] = head;
  g->loop_trip[g->nloops] = -1;
  return g->nloops++;
}

static int rz_retreating(const RzCfg *g, int from, int to) {
  int b = from;
  int steps = 0;
  while (steps++ <= g->count) {
    if (b == to) {
      return 1;
    }
    if (b == 0) {
      return 0;
    }
    b = g->idom[b];
  }
  return 0;
}

static int rz_find_loops(RzCfg *g) {
  int *stack = malloc(((size_t)g->count + 1) * sizeof(int));
  int b;
  g->loop_body = calloc((size_t)g->count * (size_t)g->count + 1, 1);
  if (!stack || !g->loop_body) {
    free(stack);
    return 0;
  }
  for (b = 0; b < g->count; b++) {
    int k;
    if (g->idom[b] == RZ_NONE) {
      continue;
    }
    for (k = g->succ_start[b]; k < g->succ_start[b + 1]; k++) {
      int h = g->succ[k];
      if (rz_retreating(g, b, h)) {
        rz_loop_collect(g, rz_loop_of_head(g, h), b, stack);
      }
    }
  }
  free(stack);
  return 1;
}

static int rz_acyclic_without_back_edges(const RzCfg *g) {
  int *indegree = calloc((size_t)g->count + 1, sizeof(int));
  int *queue = malloc(((size_t)g->count + 1) * sizeof(int));
  int head = 0;
  int tail = 0;
  int seen = 0;
  int b;
  int ok;
  if (!indegree || !queue) {
    free(indegree);
    free(queue);
    return 0;
  }
  for (b = 0; b < g->count; b++) {
    int k;
    for (k = g->succ_start[b]; k < g->succ_start[b + 1]; k++) {
      if (g->idom[b] != RZ_NONE && !rz_retreating(g, b, g->succ[k])) {
        indegree[g->succ[k]]++;
      }
    }
  }
  queue[tail++] = 0;
  while (head < tail) {
    int k;
    b = queue[head++];
    seen++;
    for (k = g->succ_start[b]; k < g->succ_start[b + 1]; k++) {
      int s = g->succ[k];
      if (!rz_retreating(g, b, s) && --indegree[s] == 0) {
        queue[tail++] = s;
      }
    }
  }
  ok = seen == g->reachable;
  free(indegree);
  free(queue);
  return ok;
}

static int rz_cfg_shape(RzFunc *z, const IRBasicBlock *blocks, size_t nb) {
  size_t b;
  for (b = 0; b < nb; b++) {
    size_t i;
    if (!rz_edges_expected(z->fn, blocks, b, nb)) {
      return 0;
    }
    z->g.first[b] = (int)blocks[b].first_instruction;
    z->g.last[b] =
        (int)(blocks[b].first_instruction + blocks[b].instruction_count) - 1;
    for (i = 0; i < blocks[b].instruction_count; i++) {
      z->g.block_of[blocks[b].first_instruction + i] = (int)b;
    }
  }
  return 1;
}

int rz_header_test(const RzFunc *z, int loop, int *test_at) {
  const RzCfg *g = &z->g;
  int h = g->loop_head[loop];
  int at = rz_last_real(z->fn, g->first[h], g->last[h]);
  const IRInstruction *br = at >= 0 ? &z->fn->instructions[at] : NULL;
  const IRInstruction *test;
  int t;
  int k;
  if (!br || br->op != IR_OP_BRANCH_ZERO ||
      g->succ_start[h + 1] - g->succ_start[h] != 2) {
    return 0;
  }
  for (k = g->succ_start[h]; k < g->succ_start[h + 1]; k++) {
    int s = g->succ[k];
    if (s == h + 1 ? !rz_in_loop(g, loop, s) : rz_in_loop(g, loop, s)) {
      return 0;
    }
  }
  t = rz_single_def(z, rz_name(z, &br->lhs));
  if (t < 0 || g->block_of[t] != h) {
    return 0;
  }
  test = &z->fn->instructions[t];
  if (!rz_is_op(test, "<") && !rz_is_op(test, "<=")) {
    return 0;
  }
  for (k = t + 1; k < at; k++) {
    if (rz_writes_name(z, k, rz_name(z, &test->lhs)) ||
        (test->rhs.kind != IR_OPERAND_INT &&
         rz_writes_name(z, k, rz_name(z, &test->rhs)))) {
      return 0;
    }
  }
  *test_at = t;
  return rz_name(z, &test->lhs) >= 0 &&
         !z->in_memory[rz_name(z, &test->lhs)];
}

static int rz_dominates_latches(const RzCfg *g, int loop, int block) {
  int h = g->loop_head[loop];
  int k;
  for (k = g->pred_start[h]; k < g->pred_start[h + 1]; k++) {
    int p = g->pred[k];
    if (rz_in_loop(g, loop, p) && !rz_dominates(g, block, p)) {
      return 0;
    }
  }
  return 1;
}

int rz_step_of(const RzFunc *z, int at, int var, int64_t *step) {
  const IRInstruction *in = &z->fn->instructions[at];
  int src;
  int k;
  if (rz_is_op(in, "+") && rz_name(z, &in->lhs) == var &&
      rz_int(&in->rhs, step)) {
    return *step > 0;
  }
  if (in->op != IR_OP_ASSIGN) {
    return 0;
  }
  src = rz_single_def(z, rz_name(z, &in->lhs));
  if (src < 0 || src >= at || z->g.block_of[src] != z->g.block_of[at]) {
    return 0;
  }
  for (k = src + 1; k < at; k++) {
    if (rz_writes_name(z, k, var)) {
      return 0;
    }
  }
  return rz_step_of(z, src, var, step) && !rz_writes_name(z, src, var);
}

static int rz_induction(const RzFunc *z, int loop, int var, int64_t *first,
                        int64_t *step) {
  size_t i;
  int inside = 0;
  int have_first = 0;
  for (i = 0; i < z->fn->instruction_count; i++) {
    int b = z->g.block_of[i];
    int64_t c = 0;
    if (!rz_writes_name(z, (int)i, var)) {
      continue;
    }
    if (rz_in_loop(&z->g, loop, b)) {
      if (inside++ || !rz_step_of(z, (int)i, var, step) ||
          !rz_dominates_latches(&z->g, loop, b)) {
        return 0;
      }
      continue;
    }
    if (z->fn->instructions[i].op != IR_OP_ASSIGN ||
        (!rz_int(&z->fn->instructions[i].lhs, &c) &&
         !rz_const_name(z, rz_name(z, &z->fn->instructions[i].lhs), &c, 0))) {
      return 0;
    }
    *first = have_first && *first < c ? *first : c;
    have_first = 1;
  }
  return inside == 1 && have_first;
}

static int64_t rz_trip(const RzFunc *z, int loop) {
  const IRInstruction *test;
  int at = RZ_NONE;
  int64_t n = 0;
  int64_t first = 0;
  int64_t step = 0;
  int64_t span;
  if (!rz_header_test(z, loop, &at)) {
    return -1;
  }
  test = &z->fn->instructions[at];
  if (!rz_induction(z, loop, rz_name(z, &test->lhs), &first, &step) ||
      (!rz_int(&test->rhs, &n) &&
       !rz_const_name(z, rz_name(z, &test->rhs), &n, 0))) {
    return -1;
  }
  if ((test->is_unsigned && (first < 0 || n < 0)) || first < -RZ_TRIP_MAX ||
      n > RZ_TRIP_MAX) {
    return -1;
  }
  span = n - first + (rz_is_op(test, "<") ? 0 : 1);
  return span <= 0 ? 0 : (span + step - 1) / step;
}

int rz_cfg_build(RzFunc *z) {
  size_t nb = 0;
  const IRBasicBlock *blocks = ir_function_blocks(z->fn, &nb);
  size_t edges = 0;
  size_t b;
  int l;
  if (!blocks || nb == 0 || nb > RZ_BLOCKS_MAX) {
    return 1;
  }
  for (b = 0; b < nb; b++) {
    edges += blocks[b].successor_count;
  }
  if (!rz_cfg_alloc(&z->g, (int)nb, edges, z->fn->instruction_count) ||
      !rz_cfg_edges(&z->g, blocks)) {
    return 0;
  }
  if (!rz_cfg_shape(z, blocks, nb)) {
    z->g.reachable = 0;
    return 1;
  }
  if (!rz_dominators(&z->g) || !rz_find_loops(&z->g)) {
    return 0;
  }
  if (!rz_acyclic_without_back_edges(&z->g)) {
    z->g.reachable = 0;
    return 1;
  }
  for (l = 0; l < z->g.nloops; l++) {
    z->g.loop_trip[l] = rz_trip(z, l);
  }
  return 1;
}

void rz_cfg_free(RzCfg *g) {
  free(g->succ);
  free(g->pred);
  free(g->succ_start);
  free(g->pred_start);
  free(g->first);
  free(g->last);
  free(g->block_of);
  free(g->idom);
  free(g->order);
  free(g->loop_head);
  free(g->loop_body);
  free(g->loop_trip);
  memset(g, 0, sizeof(*g));
}

static int rz_test_bound(const RzFunc *z, int cond, int x, int taken,
                         int *bound, int *is_unsigned) {
  const IRInstruction *t;
  int at = rz_single_def(z, cond);
  int a;
  int b;
  if (at < 0) {
    return 0;
  }
  t = &z->fn->instructions[at];
  a = rz_name(z, &t->lhs);
  b = rz_name(z, &t->rhs);
  *is_unsigned = t->is_unsigned;
  if (((rz_is_op(t, "<") && taken) || (rz_is_op(t, ">=") && !taken)) &&
      a == x && b >= 0) {
    *bound = b;
    return 1;
  }
  if (((rz_is_op(t, ">") && taken) || (rz_is_op(t, "<=") && !taken)) &&
      b == x && a >= 0) {
    *bound = a;
    return 1;
  }
  return 0;
}

static int rz_clean_since(const RzFunc *z, int from, int to, int x, int y) {
  int k;
  for (k = from; k < to; k++) {
    if (rz_writes_name(z, k, x) || (y >= 0 && rz_writes_name(z, k, y))) {
      return 0;
    }
  }
  return 1;
}

static int rz_edge_guard(const RzFunc *z, int pred, int block, int x,
                         int *bound, int *is_unsigned) {
  const RzCfg *g = &z->g;
  int at = rz_last_real(z->fn, g->first[pred], g->last[pred]);
  const IRInstruction *br = at >= 0 ? &z->fn->instructions[at] : NULL;
  int cond;
  int def;
  if (!br || br->op != IR_OP_BRANCH_ZERO ||
      g->succ_start[pred + 1] - g->succ_start[pred] != 2) {
    return 0;
  }
  cond = rz_name(z, &br->lhs);
  def = rz_single_def(z, cond);
  if (def < 0 || g->block_of[def] != pred ||
      !rz_test_bound(z, cond, x, block == pred + 1, bound, is_unsigned)) {
    return 0;
  }
  return z->in_memory[*bound] == 0 &&
         rz_clean_since(z, def + 1, at, x, *bound);
}

int rz_chain_clean(const RzFunc *z, int site, int top, int name) {
  const RzCfg *g = &z->g;
  int block = g->block_of[site];
  int from = site;
  int steps;
  for (steps = 0; steps <= RZ_GUARD_BLOCKS; steps++) {
    if (!rz_clean_since(z, g->first[block], from, name, RZ_NONE)) {
      return 0;
    }
    if (block == top) {
      return 1;
    }
    block = g->pred[g->pred_start[block]];
    from = g->last[block] + 1;
  }
  return 0;
}

int rz_guard(const RzFunc *z, int site, int x, int *bound, int *is_unsigned) {
  const RzCfg *g = &z->g;
  int block = g->block_of[site];
  int steps;
  if (x < 0 || z->in_memory[x]) {
    return 0;
  }
  for (steps = 0; steps < RZ_GUARD_BLOCKS; steps++) {
    int pred;
    if (g->idom[block] == RZ_NONE ||
        g->pred_start[block + 1] - g->pred_start[block] != 1) {
      return 0;
    }
    pred = g->pred[g->pred_start[block]];
    if (rz_edge_guard(z, pred, block, x, bound, is_unsigned)) {
      return rz_chain_clean(z, site, block, x) &&
             rz_chain_clean(z, site, block, *bound);
    }
    block = pred;
  }
  return 0;
}

static int rz_nonneg_def(const RzFunc *z, int at, int name) {
  const IRInstruction *in = &z->fn->instructions[at];
  int src = rz_name(z, &in->lhs);
  int64_t c = 0;
  int bound = RZ_NONE;
  int is_unsigned = 0;
  if (in->op == IR_OP_ASSIGN) {
    return rz_int(&in->lhs, &c) ? c >= 0 : (src >= 0 && z->nonneg[src]);
  }
  if (rz_is_op(in, "+") && rz_int(&in->rhs, &c) && c == 1 && src >= 0 &&
      src != name && z->nonneg[src]) {
    return rz_guard(z, at, src, &bound, &is_unsigned) && !is_unsigned;
  }
  if (rz_is_op(in, "+") && rz_int(&in->rhs, &c) && c == 1 && src == name &&
      z->nonneg[src]) {
    return rz_guard(z, at, src, &bound, &is_unsigned) && !is_unsigned;
  }
  return 0;
}

void rz_nonneg(RzFunc *z) {
  int changed = 1;
  int k;
  for (k = 0; k < z->nnames; k++) {
    z->nonneg[k] = z->defs[k] > 0 && !z->in_memory[k];
  }
  while (changed) {
    size_t i;
    changed = 0;
    for (i = 0; i < z->fn->instruction_count; i++) {
      const IRInstruction *in = &z->fn->instructions[i];
      int d = in->op == IR_OP_STORE || in->op == IR_OP_DECLARE_LOCAL ||
                      !ir_instruction_writes_destination(in)
                  ? RZ_NONE
                  : rz_name(z, &in->dest);
      if (d >= 0 && z->nonneg[d] && !rz_nonneg_def(z, (int)i, d)) {
        z->nonneg[d] = 0;
        changed = 1;
      }
    }
  }
}
