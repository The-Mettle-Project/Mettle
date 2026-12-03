#include "codegen/binary/riscv_mir.h"

#include <stdlib.h>
#include <string.h>

int rm_bit(const uint64_t *set, int i) {
  return (int)((set[i >> 6] >> (i & 63)) & 1u);
}

void rm_bit_set(uint64_t *set, int i) {
  set[i >> 6] |= (uint64_t)1 << (i & 63);
}

void rm_bit_clear(uint64_t *set, int i) {
  set[i >> 6] &= ~((uint64_t)1 << (i & 63));
}

static int rm_tracked(int reg) { return rm_is_vreg(reg) || rm_in_pool(reg); }

void rm_live_step(const RmInst *in, uint64_t *live) {
  int regs[40];
  int n = rm_defs(in, regs);
  int i;
  for (i = 0; i < n; i++) {
    if (rm_tracked(regs[i])) {
      rm_bit_clear(live, rm_node(regs[i]));
    }
  }
  n = rm_uses(in, regs);
  for (i = 0; i < n; i++) {
    if (rm_tracked(regs[i])) {
      rm_bit_set(live, rm_node(regs[i]));
    }
  }
}

void rm_blocks_free(RmBlocks *b) {
  free(b->first);
  free(b->last);
  free(b->block_of);
  free(b->label_block);
  free(b->succ);
  free(b->depth);
  memset(b, 0, sizeof(*b));
}

static int rm_starts_block(const RmFunc *m, int i) {
  return i == 0 || m->code[i].kind == RM_LABEL ||
         rm_ends_block(&m->code[i - 1]);
}

static void rm_link(const RmFunc *m, RmBlocks *b, int k) {
  const RmInst *last = &m->code[b->last[k]];
  int next = k + 1 < b->count ? k + 1 : -1;
  b->succ[k][0] = -1;
  b->succ[k][1] = -1;
  switch (last->kind) {
  case RM_BRANCH:
    b->succ[k][0] = b->label_block[last->obj];
    b->succ[k][1] = next;
    break;
  case RM_JUMP:
    b->succ[k][0] = b->label_block[last->obj];
    break;
  case RM_RET:
    break;
  default:
    b->succ[k][0] = next;
    break;
  }
}

static void rm_depths(RmBlocks *b) {
  int *delta = calloc((size_t)b->count + 1, sizeof(int));
  int k;
  int run = 0;
  if (!delta) {
    return;
  }
  for (k = 0; k < b->count; k++) {
    int j;
    for (j = 0; j < 2; j++) {
      int t = b->succ[k][j];
      if (t >= 0 && t <= k) {
        delta[t]++;
        delta[k + 1]--;
      }
    }
  }
  for (k = 0; k < b->count; k++) {
    run += delta[k];
    b->depth[k] = run > RM_LOOP_CAP ? RM_LOOP_CAP : run;
  }
  free(delta);
}

int rm_blocks_build(const RmFunc *m, RmBlocks *b) {
  int i;
  int k = -1;
  memset(b, 0, sizeof(*b));
  b->first = malloc(((size_t)m->count + 1) * sizeof(int));
  b->last = malloc(((size_t)m->count + 1) * sizeof(int));
  b->block_of = malloc(((size_t)m->count + 1) * sizeof(int));
  b->label_block = malloc(((size_t)m->nlabel + 1) * sizeof(int));
  b->succ = malloc(((size_t)m->count + 1) * sizeof(*b->succ));
  b->depth = calloc((size_t)m->count + 1, sizeof(int));
  if (!b->first || !b->last || !b->block_of || !b->label_block || !b->succ ||
      !b->depth) {
    rm_blocks_free(b);
    return 0;
  }
  for (i = 0; i < m->nlabel; i++) {
    b->label_block[i] = -1;
  }
  for (i = 0; i < m->count; i++) {
    if (rm_starts_block(m, i)) {
      k++;
      b->first[k] = i;
    }
    b->last[k] = i;
    b->block_of[i] = k;
    if (m->code[i].kind == RM_LABEL) {
      b->label_block[m->code[i].obj] = k;
    }
  }
  b->count = k + 1;
  for (k = 0; k < b->count; k++) {
    rm_link(m, b, k);
  }
  rm_depths(b);
  return 1;
}

void rm_live_free(RmLive *L) {
  free(L->in);
  free(L->out);
  memset(L, 0, sizeof(*L));
}

static void rm_block_summary(const RmFunc *m, const RmBlocks *b, int k,
                             uint64_t *gen, uint64_t *kill, size_t words) {
  int i;
  memset(gen, 0, words * sizeof(uint64_t));
  memset(kill, 0, words * sizeof(uint64_t));
  for (i = b->last[k]; i >= b->first[k]; i--) {
    int regs[40];
    int n = rm_defs(&m->code[i], regs);
    int j;
    for (j = 0; j < n; j++) {
      if (rm_tracked(regs[j])) {
        rm_bit_set(kill, rm_node(regs[j]));
        rm_bit_clear(gen, rm_node(regs[j]));
      }
    }
    n = rm_uses(&m->code[i], regs);
    for (j = 0; j < n; j++) {
      if (rm_tracked(regs[j])) {
        rm_bit_set(gen, rm_node(regs[j]));
      }
    }
  }
}

static int rm_solve_block(const RmBlocks *b, RmLive *L, int k,
                          const uint64_t *gen, const uint64_t *kill) {
  size_t w;
  int changed = 0;
  uint64_t *out = L->out + (size_t)k * L->words;
  uint64_t *in = L->in + (size_t)k * L->words;
  for (w = 0; w < L->words; w++) {
    uint64_t o = 0;
    uint64_t n;
    int j;
    for (j = 0; j < 2; j++) {
      int t = b->succ[k][j];
      if (t >= 0) {
        o |= L->in[(size_t)t * L->words + w];
      }
    }
    out[w] = o;
    n = gen[w] | (o & ~kill[w]);
    if (n != in[w]) {
      in[w] = n;
      changed = 1;
    }
  }
  return changed;
}

int rm_live_build(const RmFunc *m, const RmBlocks *b, RmLive *L) {
  size_t cells;
  uint64_t *gen;
  uint64_t *kill;
  int k;
  int changed = 1;
  L->nodes = rm_node_count(m);
  L->words = ((size_t)L->nodes + 63) / 64;
  cells = (size_t)(b->count ? b->count : 1) * L->words;
  L->in = calloc(cells, sizeof(uint64_t));
  L->out = calloc(cells, sizeof(uint64_t));
  gen = malloc(cells * sizeof(uint64_t));
  kill = malloc(cells * sizeof(uint64_t));
  if (!L->in || !L->out || !gen || !kill) {
    free(gen);
    free(kill);
    rm_live_free(L);
    return 0;
  }
  for (k = 0; k < b->count; k++) {
    rm_block_summary(m, b, k, gen + (size_t)k * L->words,
                     kill + (size_t)k * L->words, L->words);
  }
  while (changed) {
    changed = 0;
    for (k = b->count - 1; k >= 0; k--) {
      changed |= rm_solve_block(b, L, k, gen + (size_t)k * L->words,
                                kill + (size_t)k * L->words);
    }
  }
  free(gen);
  free(kill);
  return 1;
}

typedef struct {
  int *first;
  int *list;
  char *useful;
  int *stack;
  int depth;
} RmMarks;

static void rm_marks_free(RmMarks *k) {
  free(k->first);
  free(k->list);
  free(k->useful);
  free(k->stack);
}

static int rm_def_lists(const RmFunc *m, RmMarks *k) {
  int nv = m->nvreg - RM_VREG0;
  int *fill;
  int i;
  k->first = calloc((size_t)nv + 2, sizeof(int));
  fill = calloc((size_t)nv + 1, sizeof(int));
  for (i = 0; k->first && fill && i < m->count; i++) {
    int regs[40];
    int n = rm_defs(&m->code[i], regs);
    int j;
    for (j = 0; j < n; j++) {
      if (rm_is_vreg(regs[j])) {
        k->first[regs[j] - RM_VREG0 + 1]++;
      }
    }
  }
  for (i = 0; k->first && i < nv; i++) {
    k->first[i + 1] += k->first[i];
  }
  k->list = k->first ? malloc(((size_t)k->first[nv] + 1) * sizeof(int)) : NULL;
  for (i = 0; k->list && fill && i < m->count; i++) {
    int regs[40];
    int n = rm_defs(&m->code[i], regs);
    int j;
    for (j = 0; j < n; j++) {
      if (rm_is_vreg(regs[j])) {
        int r = regs[j] - RM_VREG0;
        k->list[k->first[r] + fill[r]++] = i;
      }
    }
  }
  free(fill);
  return k->first && k->list;
}

static int rm_essential(const RmInst *in) {
  int regs[40];
  int n;
  int j;
  if (rm_has_effect(in)) {
    return 1;
  }
  n = rm_defs(in, regs);
  for (j = 0; j < n; j++) {
    if (!rm_is_vreg(regs[j])) {
      return 1;
    }
  }
  return 0;
}

static void rm_mark(RmMarks *k, int i) {
  if (!k->useful[i]) {
    k->useful[i] = 1;
    k->stack[k->depth++] = i;
  }
}

static void rm_mark_inputs(const RmFunc *m, RmMarks *k, int i) {
  int regs[40];
  int n = rm_uses(&m->code[i], regs);
  int j;
  for (j = 0; j < n; j++) {
    int d;
    if (!rm_is_vreg(regs[j])) {
      continue;
    }
    for (d = k->first[regs[j] - RM_VREG0]; d < k->first[regs[j] - RM_VREG0 + 1];
         d++) {
      rm_mark(k, k->list[d]);
    }
  }
}

int rm_adce(RmFunc *m) {
  RmMarks k;
  int i;
  int changed = 0;
  memset(&k, 0, sizeof(k));
  k.useful = calloc((size_t)m->count + 1, 1);
  k.stack = malloc(((size_t)m->count + 1) * sizeof(int));
  if (!k.useful || !k.stack || !rm_def_lists(m, &k)) {
    rm_marks_free(&k);
    return -1;
  }
  for (i = 0; i < m->count; i++) {
    if (rm_essential(&m->code[i])) {
      rm_mark(&k, i);
    }
  }
  while (k.depth > 0) {
    rm_mark_inputs(m, &k, k.stack[--k.depth]);
  }
  for (i = 0; i < m->count; i++) {
    if (!k.useful[i]) {
      m->code[i].flags |= RM_F_DEAD;
      changed = 1;
    }
  }
  rm_marks_free(&k);
  rm_compact(m);
  return changed;
}
