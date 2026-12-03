#include "codegen/binary/riscv_ir_internal.h"

#include <stdlib.h>
#include <string.h>

#define RV_WORD_BITS 64u

static int rv_dest_written(IROpcode op) {
  switch (op) {
  case IR_OP_ASSIGN:
  case IR_OP_ADDRESS_OF:
  case IR_OP_LOAD:
  case IR_OP_BINARY:
  case IR_OP_UNARY:
  case IR_OP_CAST:
  case IR_OP_SELECT:
  case IR_OP_CALL:
  case IR_OP_CALL_INDIRECT:
    return 1;
  default:
    return 0;
  }
}

static int rv_reads_nothing(IROpcode op) {
  return op == IR_OP_NOP || op == IR_OP_PREFETCH ||
         op == IR_OP_DECLARE_LOCAL || op == IR_OP_LABEL || op == IR_OP_JUMP;
}

int rv_live_cand(const RvLive *L, const IROperand *op) {
  int index;
  if ((op->kind != IR_OPERAND_TEMP && op->kind != IR_OPERAND_SYMBOL) ||
      !op->name || !rv_map_get(&L->f->names, op->name, &index)) {
    return -1;
  }
  return L->cand_of[index];
}

int rv_live_def(const RvLive *L, const IRInstruction *in) {
  if (!rv_dest_written(in->op)) {
    return -1;
  }
  return rv_live_cand(L, &in->dest);
}

const IROperand *rv_live_use_at(const IRInstruction *in, size_t k) {
  if (rv_reads_nothing(in->op)) {
    return NULL;
  }
  if (k == 0) {
    return &in->lhs;
  }
  if (k == 1) {
    return &in->rhs;
  }
  if (k - 2 < in->argument_count) {
    return &in->arguments[k - 2];
  }
  if (k - 2 == in->argument_count && !rv_dest_written(in->op)) {
    return &in->dest;
  }
  return NULL;
}

static int rv_is_transfer(IROpcode op) {
  return op == IR_OP_JUMP || op == IR_OP_BRANCH_ZERO ||
         op == IR_OP_BRANCH_EQ;
}

static int rv_live_targets(RvLive *L) {
  const IRFunction *fn = L->f->fn;
  RvMap labels;
  int i;
  int ok = 1;
  if (!rv_map_init(&labels, (size_t)L->n)) {
    return 0;
  }
  for (i = 0; i < L->n; i++) {
    const IRInstruction *in = &fn->instructions[i];
    if (in->op == IR_OP_LABEL && in->text &&
        !rv_map_put(&labels, in->text, i)) {
      ok = 0;
    }
  }
  for (i = 0; i < L->n && ok; i++) {
    const IRInstruction *in = &fn->instructions[i];
    L->label_at[i] = -1;
    if (rv_is_transfer(in->op) &&
        !rv_map_get(&labels, in->text, &L->label_at[i])) {
      ok = 0;
    }
  }
  rv_map_free(&labels);
  return ok;
}

static void rv_live_blocks(RvLive *L) {
  const IRFunction *fn = L->f->fn;
  int i;
  int b = -1;
  for (i = 0; i < L->n; i++) {
    const IRInstruction *in = &fn->instructions[i];
    int leader = i == 0 || in->op == IR_OP_LABEL;
    if (i > 0) {
      IROpcode prev = fn->instructions[i - 1].op;
      leader = leader || rv_is_transfer(prev) || prev == IR_OP_RETURN;
    }
    if (leader) {
      L->block_first[++b] = i;
    }
    L->block_of[i] = b;
  }
  L->nblocks = b + 1;
  L->block_first[L->nblocks] = L->n;
}

static unsigned long long *rv_set(const RvLive *L, unsigned long long *base,
                                  int b) {
  return base + (size_t)b * L->words;
}

static int rv_bit(const unsigned long long *set, int c) {
  return (int)((set[c / RV_WORD_BITS] >> (c % RV_WORD_BITS)) & 1u);
}

static void rv_bit_on(unsigned long long *set, int c) {
  set[c / RV_WORD_BITS] |= 1ull << (c % RV_WORD_BITS);
}

static void rv_bit_off(unsigned long long *set, int c) {
  set[c / RV_WORD_BITS] &= ~(1ull << (c % RV_WORD_BITS));
}

static void rv_live_local(RvLive *L, int b) {
  unsigned long long *gen = rv_set(L, L->gen, b);
  unsigned long long *kill = rv_set(L, L->kill, b);
  int i;
  for (i = L->block_first[b]; i < L->block_first[b + 1]; i++) {
    const IRInstruction *in = &L->f->fn->instructions[i];
    const IROperand *op;
    size_t k;
    int d;
    for (k = 0; (op = rv_live_use_at(in, k)) != NULL; k++) {
      int c = rv_live_cand(L, op);
      if (c >= 0 && !rv_bit(kill, c)) {
        rv_bit_on(gen, c);
      }
    }
    d = rv_live_def(L, in);
    if (d >= 0) {
      rv_bit_on(kill, d);
    }
  }
}

static int rv_live_succ(const RvLive *L, int b, int *succ) {
  int last = L->block_first[b + 1] - 1;
  IROpcode op = L->f->fn->instructions[last].op;
  int count = 0;
  if (op == IR_OP_RETURN) {
    return 0;
  }
  if (rv_is_transfer(op)) {
    succ[count++] = L->block_of[L->label_at[last]];
  }
  if (op != IR_OP_JUMP && b + 1 < L->nblocks) {
    succ[count++] = b + 1;
  }
  return count;
}

static int rv_live_step(RvLive *L, int b) {
  unsigned long long *out = rv_set(L, L->out, b);
  unsigned long long *in = rv_set(L, L->in, b);
  const unsigned long long *gen = rv_set(L, L->gen, b);
  const unsigned long long *kill = rv_set(L, L->kill, b);
  int succ[2];
  int count = rv_live_succ(L, b, succ);
  int changed = 0;
  size_t w;
  int s;
  for (w = 0; w < L->words; w++) {
    unsigned long long merged = 0;
    unsigned long long next;
    for (s = 0; s < count; s++) {
      merged |= rv_set(L, L->in, succ[s])[w];
    }
    out[w] = merged;
    next = gen[w] | (merged & ~kill[w]);
    if (next != in[w]) {
      in[w] = next;
      changed = 1;
    }
  }
  return changed;
}

static int rv_add_span(RvLive *L, int c, int start, int end) {
  if (L->nspans == L->span_cap) {
    int cap = L->span_cap ? L->span_cap * 2 : 256;
    RvSpan *spans = realloc(L->spans, (size_t)cap * sizeof(*spans));
    int *owner = realloc(L->span_owner, (size_t)cap * sizeof(*owner));
    if (spans) {
      L->spans = spans;
    }
    if (owner) {
      L->span_owner = owner;
    }
    if (!spans || !owner) {
      return 0;
    }
    L->span_cap = cap;
  }
  L->spans[L->nspans].start = start;
  L->spans[L->nspans].end = end;
  L->span_owner[L->nspans++] = c;
  return 1;
}

static int rv_next_bit(const RvLive *L, const unsigned long long *set,
                       int from) {
  size_t w = (size_t)from / RV_WORD_BITS;
  unsigned long long bits;
  if (from >= L->ncand) {
    return -1;
  }
  bits = set[w] & (~0ull << ((unsigned)from % RV_WORD_BITS));
  while (!bits) {
    if (++w >= L->words) {
      return -1;
    }
    bits = set[w];
  }
  from = (int)(w * RV_WORD_BITS);
  while (!(bits & 1u)) {
    bits >>= 1;
    from++;
  }
  return from < L->ncand ? from : -1;
}

static int rv_close_def(RvLive *L, unsigned long long *live, const int *end,
                        int d, int i) {
  int ok = rv_add_span(L, d, i, rv_bit(live, d) ? end[d] : i);
  rv_bit_off(live, d);
  return ok;
}

static int rv_walk_block(RvLive *L, int b, unsigned long long *live,
                         int *end) {
  int first = L->block_first[b];
  int i;
  int c;
  int ok = 1;
  memcpy(live, rv_set(L, L->out, b), L->words * sizeof(*live));
  for (c = rv_next_bit(L, live, 0); c >= 0; c = rv_next_bit(L, live, c + 1)) {
    end[c] = L->block_first[b + 1] - 1;
  }
  for (i = L->block_first[b + 1] - 1; i >= first && ok; i--) {
    const IRInstruction *in = &L->f->fn->instructions[i];
    const IROperand *op;
    size_t k;
    int d = rv_live_def(L, in);
    if (d >= 0) {
      ok = rv_close_def(L, live, end, d, i);
    }
    for (k = 0; (op = rv_live_use_at(in, k)) != NULL; k++) {
      c = rv_live_cand(L, op);
      if (c >= 0 && !rv_bit(live, c)) {
        rv_bit_on(live, c);
        end[c] = i;
      }
    }
  }
  for (c = rv_next_bit(L, live, 0); c >= 0 && ok;
       c = rv_next_bit(L, live, c + 1)) {
    ok = rv_add_span(L, c, first, end[c]);
  }
  return ok;
}

static int rv_live_spans(RvLive *L) {
  unsigned long long *live = calloc(L->words + 1, sizeof(*live));
  int *end = calloc((size_t)L->ncand + 1, sizeof(*end));
  int b;
  int c;
  int ok = live && end;
  for (b = 0; b < L->nblocks && ok; b++) {
    ok = rv_walk_block(L, b, live, end);
  }
  for (c = 0; c < L->ncand && ok; c++) {
    if (L->cands[c].param) {
      ok = rv_add_span(L, c, 0, 0);
    }
  }
  free(live);
  free(end);
  return ok;
}

static int rv_live_group(RvLive *L) {
  RvSpan *sorted = malloc(((size_t)L->nspans + 1) * sizeof(*sorted));
  int *at = calloc((size_t)L->ncand + 1, sizeof(*at));
  int s;
  int c;
  if (!sorted || !at) {
    free(sorted);
    free(at);
    return 0;
  }
  for (s = 0; s < L->nspans; s++) {
    L->cands[L->span_owner[s]].count++;
  }
  for (c = 0; c < L->ncand; c++) {
    L->cands[c].first = c ? L->cands[c - 1].first + L->cands[c - 1].count : 0;
    at[c] = L->cands[c].first;
  }
  for (s = 0; s < L->nspans; s++) {
    sorted[at[L->span_owner[s]]++] = L->spans[s];
  }
  free(L->spans);
  free(at);
  L->spans = sorted;
  return 1;
}

int rv_live_build(RvLive *L) {
  size_t sets;
  int b;
  int changed = 1;
  L->label_at = malloc(((size_t)L->n + 1) * sizeof(int));
  L->block_of = malloc(((size_t)L->n + 1) * sizeof(int));
  L->block_first = malloc(((size_t)L->n + 2) * sizeof(int));
  if (!L->label_at || !L->block_of || !L->block_first || !rv_live_targets(L)) {
    return 0;
  }
  rv_live_blocks(L);
  L->words = ((size_t)L->ncand + RV_WORD_BITS - 1) / RV_WORD_BITS + 1;
  sets = (size_t)L->nblocks * L->words;
  L->gen = calloc(sets, sizeof(*L->gen));
  L->kill = calloc(sets, sizeof(*L->kill));
  L->in = calloc(sets, sizeof(*L->in));
  L->out = calloc(sets, sizeof(*L->out));
  if (!L->gen || !L->kill || !L->in || !L->out) {
    return 0;
  }
  for (b = 0; b < L->nblocks; b++) {
    rv_live_local(L, b);
  }
  while (changed) {
    changed = 0;
    for (b = L->nblocks - 1; b >= 0; b--) {
      changed |= rv_live_step(L, b);
    }
  }
  return rv_live_spans(L) && rv_live_group(L);
}

void rv_live_free(RvLive *L) {
  free(L->cand_of);
  free(L->cands);
  free(L->spans);
  free(L->span_owner);
  free(L->label_at);
  free(L->block_of);
  free(L->block_first);
  free(L->gen);
  free(L->kill);
  free(L->in);
  free(L->out);
  memset(L, 0, sizeof(*L));
}

unsigned long long *rv_live_weights(const RvLive *L) {
  int *depth = calloc((size_t)L->n + 1, sizeof(*depth));
  unsigned long long *weights = calloc((size_t)L->n + 1, sizeof(*weights));
  int running = 0;
  int i;
  if (!depth || !weights) {
    free(depth);
    free(weights);
    return NULL;
  }
  for (i = 0; i < L->n; i++) {
    int target = L->label_at[i];
    if (target >= 0 && target <= i) {
      depth[target]++;
      depth[i + 1]--;
    }
  }
  for (i = 0; i < L->n; i++) {
    int d;
    running += depth[i];
    weights[i] = 1;
    for (d = 0; d < running && d < 6; d++) {
      weights[i] *= 8;
    }
  }
  free(depth);
  return weights;
}
