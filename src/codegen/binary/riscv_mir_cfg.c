#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

void rm_cfg_free(RmCfg *g) {
  rm_blocks_free(&g->b);
  free(g->pred_start);
  free(g->pred_list);
  free(g->idom);
  free(g->dom_in);
  free(g->dom_out);
  free(g->order);
  free(g->number);
  free(g->loop_head);
  free(g->loop_parent);
  free(g->loop_pre);
  free(g->loop_size);
  free(g->loop_order);
  free(g->loop_blocks);
  free(g->block_loop);
  memset(g, 0, sizeof(*g));
}

static int rm_cfg_preds(RmCfg *g) {
  int n = g->b.count;
  int *fill = calloc((size_t)n + 1, sizeof(int));
  int k;
  int j;
  g->pred_start = calloc((size_t)n + 2, sizeof(int));
  g->pred_list = malloc(((size_t)n * 2 + 1) * sizeof(int));
  if (!fill || !g->pred_start || !g->pred_list) {
    free(fill);
    return 0;
  }
  for (k = 0; k < n; k++) {
    for (j = 0; j < 2; j++) {
      if (g->b.succ[k][j] >= 0) {
        g->pred_start[g->b.succ[k][j] + 1]++;
      }
    }
  }
  for (k = 0; k < n; k++) {
    g->pred_start[k + 1] += g->pred_start[k];
  }
  for (k = 0; k < n; k++) {
    for (j = 0; j < 2; j++) {
      int t = g->b.succ[k][j];
      if (t >= 0) {
        g->pred_list[g->pred_start[t] + fill[t]++] = k;
      }
    }
  }
  free(fill);
  return 1;
}

static int rm_cfg_postorder(RmCfg *g) {
  int n = g->b.count;
  int *stack = malloc(((size_t)n + 1) * sizeof(int));
  int *child = calloc((size_t)n + 1, sizeof(int));
  int *post = malloc(((size_t)n + 1) * sizeof(int));
  int depth = 0;
  int count = 0;
  int k;
  g->order = malloc(((size_t)n + 1) * sizeof(int));
  g->number = malloc(((size_t)n + 1) * sizeof(int));
  if (!stack || !child || !post || !g->order || !g->number) {
    free(stack);
    free(child);
    free(post);
    return 0;
  }
  for (k = 0; k < n; k++) {
    g->number[k] = -1;
  }
  if (n > 0) {
    stack[depth++] = 0;
    g->number[0] = 0;
  }
  while (depth > 0) {
    int top = stack[depth - 1];
    int next = child[top] < 2 ? g->b.succ[top][child[top]] : -1;
    if (child[top] >= 2) {
      post[count++] = top;
      depth--;
      continue;
    }
    child[top]++;
    if (next >= 0 && g->number[next] < 0) {
      g->number[next] = 0;
      stack[depth++] = next;
    }
  }
  for (k = 0; k < count; k++) {
    g->order[k] = post[count - 1 - k];
    g->number[g->order[k]] = k;
  }
  g->reachable = count;
  free(stack);
  free(child);
  free(post);
  return 1;
}

static int rm_cfg_meet(const RmCfg *g, int a, int b) {
  while (a != b) {
    while (g->number[a] > g->number[b]) {
      a = g->idom[a];
    }
    while (g->number[b] > g->number[a]) {
      b = g->idom[b];
    }
  }
  return a;
}

static int rm_cfg_new_idom(const RmCfg *g, int k) {
  int found = -1;
  int p;
  for (p = g->pred_start[k]; p < g->pred_start[k + 1]; p++) {
    int pred = g->pred_list[p];
    if (g->number[pred] < 0 || g->idom[pred] < 0) {
      continue;
    }
    found = found < 0 ? pred : rm_cfg_meet(g, pred, found);
  }
  return found;
}

static int rm_cfg_number_tree(RmCfg *g) {
  int n = g->b.count;
  int *size = calloc((size_t)n + 1, sizeof(int));
  int *next = calloc((size_t)n + 1, sizeof(int));
  int k;
  g->dom_in = malloc(((size_t)n + 1) * sizeof(int));
  g->dom_out = malloc(((size_t)n + 1) * sizeof(int));
  if (!size || !next || !g->dom_in || !g->dom_out) {
    free(size);
    free(next);
    return 0;
  }
  for (k = 0; k < n; k++) {
    g->dom_in[k] = -1;
    g->dom_out[k] = -2;
  }
  for (k = g->reachable - 1; k >= 1; k--) {
    int block = g->order[k];
    int up = g->idom[block];
    size[block]++;
    if (up < 0) {
      free(size);
      free(next);
      free(g->dom_in);
      free(g->dom_out);
      g->dom_in = NULL;
      g->dom_out = NULL;
      return 1;
    }
    size[up] += size[block];
  }
  if (g->reachable > 0) {
    int root = g->order[0];
    size[root]++;
    g->dom_in[root] = 0;
    g->dom_out[root] = size[root] - 1;
    next[root] = 1;
  }
  for (k = 1; k < g->reachable; k++) {
    int block = g->order[k];
    int up = g->idom[block];
    g->dom_in[block] = next[up];
    g->dom_out[block] = next[up] + size[block] - 1;
    next[up] += size[block];
    next[block] = g->dom_in[block] + 1;
  }
  free(size);
  free(next);
  return 1;
}

static int rm_cfg_dominators(RmCfg *g) {
  int n = g->b.count;
  int changed = 1;
  int k;
  g->idom = malloc(((size_t)n + 1) * sizeof(int));
  if (!g->idom) {
    return 0;
  }
  for (k = 0; k < n; k++) {
    g->idom[k] = -1;
  }
  if (n > 0) {
    g->idom[0] = 0;
  }
  while (changed) {
    changed = 0;
    for (k = 1; k < g->reachable; k++) {
      int block = g->order[k];
      int idom = rm_cfg_new_idom(g, block);
      if (idom != g->idom[block]) {
        g->idom[block] = idom;
        changed = 1;
      }
    }
  }
  return rm_cfg_number_tree(g);
}

int rm_cfg_dominates(const RmCfg *g, int a, int b) {
  if (a < 0 || b < 0 || g->number[a] < 0 || g->number[b] < 0) {
    return 0;
  }
  if (g->dom_in) {
    return g->dom_in[a] <= g->dom_in[b] && g->dom_in[b] <= g->dom_out[a];
  }
  while (b != a && b != 0) {
    b = g->idom[b];
  }
  return b == a;
}

int rm_cfg_in_loop(const RmCfg *g, int loop, int block) {
  return rm_bit(g->loop_blocks + (size_t)loop * g->words, block);
}

static int rm_cfg_loop_of_head(RmCfg *g, int head) {
  if (g->block_loop[head] >= 0) {
    return g->block_loop[head];
  }
  g->loop_head[g->nloops] = head;
  g->block_loop[head] = g->nloops;
  rm_bit_set(g->loop_blocks + (size_t)g->nloops * g->words, head);
  return g->nloops++;
}

int rm_cfg_next_block(const RmCfg *g, int loop, int after) {
  const uint64_t *set = g->loop_blocks + (size_t)loop * g->words;
  int k = after + 1;
  while (k < g->b.count) {
    uint64_t rest = set[k >> 6] >> (k & 63);
    if (rest) {
      while (!(rest & 1)) {
        rest >>= 1;
        k++;
      }
      return k;
    }
    k = (k | 63) + 1;
  }
  return -1;
}

static void rm_cfg_grow_loop(RmCfg *g, int loop, int latch, int *stack) {
  uint64_t *set = g->loop_blocks + (size_t)loop * g->words;
  int depth = 0;
  if (!rm_bit(set, latch)) {
    rm_bit_set(set, latch);
    stack[depth++] = latch;
  }
  while (depth > 0) {
    int k = stack[--depth];
    int p;
    for (p = g->pred_start[k]; p < g->pred_start[k + 1]; p++) {
      int pred = g->pred_list[p];
      if (g->number[pred] >= 0 && !rm_bit(set, pred)) {
        rm_bit_set(set, pred);
        stack[depth++] = pred;
      }
    }
  }
}

static int rm_cfg_count_back_edges(const RmCfg *g) {
  int count = 0;
  int k;
  int j;
  for (k = 0; k < g->b.count; k++) {
    for (j = 0; j < 2; j++) {
      if (rm_cfg_dominates(g, g->b.succ[k][j], k)) {
        count++;
      }
    }
  }
  return count;
}

static void rm_cfg_describe_loop(RmCfg *g, int loop) {
  const uint64_t *set = g->loop_blocks + (size_t)loop * g->words;
  int head = g->loop_head[loop];
  size_t w;
  int p;
  int outside = 0;
  g->loop_size[loop] = 0;
  g->loop_pre[loop] = -1;
  g->loop_parent[loop] = -1;
  for (w = 0; w < g->words; w++) {
    uint64_t bits = set[w];
    while (bits) {
      bits &= bits - 1;
      g->loop_size[loop]++;
    }
  }
  for (p = g->pred_start[head]; p < g->pred_start[head + 1]; p++) {
    int pred = g->pred_list[p];
    if (g->number[pred] >= 0 && !rm_cfg_in_loop(g, loop, pred)) {
      g->loop_pre[loop] = pred;
      outside++;
    }
  }
  if (outside != 1) {
    g->loop_pre[loop] = -1;
  }
}

typedef struct {
  uint64_t key;
  int loop;
} RmLoopKey;

static int rm_cfg_compare_keys(const void *a, const void *b) {
  const RmLoopKey *x = a;
  const RmLoopKey *y = b;
  return x->key < y->key ? -1 : x->key > y->key;
}

static int rm_cfg_order_loops(RmCfg *g) {
  RmLoopKey *keys = malloc(((size_t)g->nloops + 1) * sizeof(*keys));
  int l;
  if (!keys) {
    return 0;
  }
  for (l = 0; l < g->nloops; l++) {
    keys[l].key = ((uint64_t)(0x7FFFFFFF - g->loop_size[l]) << 32) |
                  (uint64_t)(unsigned)g->loop_head[l];
    keys[l].loop = l;
  }
  qsort(keys, (size_t)g->nloops, sizeof(*keys), rm_cfg_compare_keys);
  for (l = 0; l < g->nloops; l++) {
    g->loop_order[l] = keys[l].loop;
  }
  free(keys);
  return 1;
}

static void rm_cfg_assign_blocks(RmCfg *g) {
  int k;
  int rank;
  for (k = 0; k < g->b.count; k++) {
    g->block_loop[k] = -1;
  }
  for (rank = 0; rank < g->nloops; rank++) {
    int loop = g->loop_order[rank];
    const uint64_t *set = g->loop_blocks + (size_t)loop * g->words;
    size_t w;
    g->loop_parent[loop] = g->block_loop[g->loop_head[loop]];
    for (w = 0; w < g->words; w++) {
      uint64_t bits = set[w];
      int bit = 0;
      while (bits) {
        if (bits & 1) {
          g->block_loop[w * 64 + (size_t)bit] = loop;
        }
        bits >>= 1;
        bit++;
      }
    }
  }
}

int rm_cfg_loop_by_rank(const RmCfg *g, int rank) {
  return rank >= 0 && rank < g->nloops ? g->loop_order[rank] : -1;
}

static int rm_cfg_loops(RmCfg *g) {
  int n = g->b.count;
  int edges = rm_cfg_count_back_edges(g);
  int *stack = malloc(((size_t)n + 1) * sizeof(int));
  int k;
  int j;
  g->words = ((size_t)n + 63) / 64;
  g->loop_head = malloc(((size_t)edges + 1) * sizeof(int));
  g->loop_parent = malloc(((size_t)edges + 1) * sizeof(int));
  g->loop_pre = malloc(((size_t)edges + 1) * sizeof(int));
  g->loop_size = malloc(((size_t)edges + 1) * sizeof(int));
  g->loop_order = malloc(((size_t)edges + 1) * sizeof(int));
  g->loop_blocks =
      calloc(((size_t)edges + 1) * (g->words + 1), sizeof(uint64_t));
  g->block_loop = malloc(((size_t)n + 1) * sizeof(int));
  if (!stack || !g->loop_head || !g->loop_parent || !g->loop_pre ||
      !g->loop_order ||
      !g->loop_size || !g->loop_blocks || !g->block_loop) {
    free(stack);
    return 0;
  }
  for (k = 0; k < n; k++) {
    g->block_loop[k] = -1;
  }
  for (k = 0; k < n; k++) {
    for (j = 0; j < 2; j++) {
      int head = g->b.succ[k][j];
      if (rm_cfg_dominates(g, head, k)) {
        rm_cfg_grow_loop(g, rm_cfg_loop_of_head(g, head), k, stack);
      }
    }
  }
  for (k = 0; k < g->nloops; k++) {
    g->loop_size[k] = 0;
    g->loop_parent[k] = -1;
  }
  for (k = 0; k < g->nloops; k++) {
    rm_cfg_describe_loop(g, k);
  }
  if (!rm_cfg_order_loops(g)) {
    free(stack);
    return 0;
  }
  rm_cfg_assign_blocks(g);
  free(stack);
  return 1;
}

int rm_cfg_build(const RmFunc *m, RmCfg *g) {
  memset(g, 0, sizeof(*g));
  if (!rm_blocks_build(m, &g->b)) {
    return 0;
  }
  if (!rm_cfg_preds(g) || !rm_cfg_postorder(g) || !rm_cfg_dominators(g) ||
      !rm_cfg_loops(g)) {
    rm_cfg_free(g);
    return 0;
  }
  return 1;
}

int rm_cfg_pred_count(const RmCfg *g, int block) {
  return g->pred_start[block + 1] - g->pred_start[block];
}

int rm_cfg_insert_point(const RmFunc *m, const RmCfg *g, int block) {
  int last = g->b.last[block];
  return rm_ends_block(&m->code[last]) ? last : last + 1;
}

int rm_cfg_loop_depth(const RmCfg *g, int block) {
  int depth = 0;
  int l = g->block_loop[block];
  while (l >= 0) {
    depth++;
    l = g->loop_parent[l];
  }
  return depth;
}

int rm_count_defs(const RmFunc *m, int *defs) {
  int i;
  memset(defs, 0, (size_t)(m->nvreg - RM_VREG0 + 1) * sizeof(int));
  for (i = 0; i < m->count; i++) {
    int regs[40];
    int n = (m->code[i].flags & RM_F_DEAD) ? 0 : rm_defs(&m->code[i], regs);
    int k;
    for (k = 0; k < n; k++) {
      if (rm_is_vreg(regs[k])) {
        defs[regs[k] - RM_VREG0]++;
      }
    }
  }
  return 1;
}

int rm_pure_value(const RmInst *in) {
  RiscvFormat f;
  if ((in->flags & (RM_F_DEAD | RM_F_VOLATILE)) || !rm_is_vreg(in->rd)) {
    return 0;
  }
  switch (in->kind) {
  case RM_LI:
  case RM_MV:
  case RM_EXT:
  case RM_SYM:
  case RM_FUNC:
  case RM_FRAME:
  case RM_TABLE:
    return 1;
  case RM_OP:
    f = riscv_op_info((RiscvOp)in->op)->format;
    return (f == RISCV_FMT_R || f == RISCV_FMT_I || f == RISCV_FMT_SHIFT) &&
           in->op != RISCV_OP_JALR;
  default:
    return 0;
  }
}
