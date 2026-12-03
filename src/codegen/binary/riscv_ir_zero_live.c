#include "codegen/binary/riscv_ir_zero.h"
#include "ir/optimizer/ir_optimize_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RZ_BITMAP_WORDS ((size_t)1 << 20)
#define RZ_ALIGN 8

typedef struct {
  RzFunc *z;
  int local;
  size_t words;
  uint64_t *set;
  uint64_t *scratch;
  unsigned char *covered;
  uint64_t **reads;
} RzBits;

typedef struct {
  int at;
  int64_t lo;
  int64_t hi;
  int source;
} RzEdit;

typedef struct {
  RzEdit *list;
  int count;
  int cap;
} RzEdits;

static void rz_bits_range(uint64_t *bits, int64_t from, int64_t to, int on) {
  int64_t k;
  for (k = from; k < to; k++) {
    if (on) {
      bits[k >> 6] |= (uint64_t)1 << (k & 63);
    } else {
      bits[k >> 6] &= ~((uint64_t)1 << (k & 63));
    }
  }
}

static int rz_bits_any(const uint64_t *bits, int64_t from, int64_t to) {
  int64_t k;
  for (k = from; k < to; k++) {
    if ((bits[k >> 6] >> (k & 63)) & 1) {
      return 1;
    }
  }
  return 0;
}

static int rz_bits_all(const uint64_t *bits, int64_t from, int64_t to) {
  int64_t k;
  for (k = from; k < to; k++) {
    if (!((bits[k >> 6] >> (k & 63)) & 1)) {
      return 0;
    }
  }
  return 1;
}

static int rz_bits_open(RzBits *b, RzFunc *z, int local) {
  size_t n = (size_t)z->g.count + 1;
  memset(b, 0, sizeof(*b));
  b->z = z;
  b->local = local;
  b->words = (size_t)(z->locals[local].size + 63) / 64;
  if (b->words == 0 || b->words * n > RZ_BITMAP_WORDS) {
    return 0;
  }
  b->set = calloc(b->words * n, sizeof(uint64_t));
  b->scratch = calloc(b->words, sizeof(uint64_t));
  return b->set && b->scratch;
}

static void rz_bits_close(RzBits *b) {
  free(b->set);
  free(b->scratch);
  b->set = NULL;
  b->scratch = NULL;
}

static uint64_t *rz_row(const RzBits *b, int block) {
  return b->set + (size_t)block * b->words;
}

static int rz_edit_add(RzEdits *e, int at, int64_t lo, int64_t hi) {
  if (e->count == e->cap) {
    int cap = e->cap ? e->cap * 2 : 16;
    RzEdit *grown = realloc(e->list, (size_t)cap * sizeof(RzEdit));
    if (!grown) {
      return 0;
    }
    e->list = grown;
    e->cap = cap;
  }
  e->list[e->count].at = at;
  e->list[e->count].lo = lo;
  e->list[e->count].hi = hi;
  e->list[e->count].source = RZ_NONE;
  e->count++;
  return 1;
}

static int rz_known_zero_step(const RzBits *b, int i, uint64_t *bits) {
  RzAccess a;
  int64_t offset = 0;
  if (rz_call_offset(b->z, i, b->local, &offset) >= 0) {
    memset(bits, 0, b->words * sizeof(uint64_t));
    return 1;
  }
  if (!rz_access(b->z, i, &a) || a.at.local != b->local ||
      a.kind == RZ_ACCESS_LOAD) {
    return 0;
  }
  if (a.at.index != RZ_NONE) {
    memset(bits, 0, b->words * sizeof(uint64_t));
  } else {
    rz_bits_range(bits, a.at.offset, a.at.offset + a.size,
                  a.kind == RZ_ACCESS_FILL || a.zero);
  }
  return 1;
}

static void rz_known_zero_flow(RzBits *b) {
  const RzCfg *g = &b->z->g;
  int changed = 1;
  memset(b->set, 0xff, b->words * (size_t)(g->count + 1) * sizeof(uint64_t));
  while (changed) {
    int k;
    changed = 0;
    for (k = 0; k < g->count; k++) {
      int p;
      int i;
      if (g->idom[k] == RZ_NONE) {
        continue;
      }
      memset(b->scratch, k == 0 ? 0 : 0xff, b->words * sizeof(uint64_t));
      for (p = g->pred_start[k]; p < g->pred_start[k + 1]; p++) {
        size_t w;
        if (g->idom[g->pred[p]] == RZ_NONE) {
          continue;
        }
        for (w = 0; w < b->words; w++) {
          b->scratch[w] &= rz_row(b, g->pred[p])[w];
        }
      }
      for (i = g->first[k]; i <= g->last[k]; i++) {
        rz_known_zero_step(b, i, b->scratch);
      }
      if (memcmp(b->scratch, rz_row(b, k), b->words * sizeof(uint64_t))) {
        memcpy(rz_row(b, k), b->scratch, b->words * sizeof(uint64_t));
        changed = 1;
      }
    }
  }
}

static int rz_collect_zero_copies(RzBits *b, RzEdits *e) {
  const RzCfg *g = &b->z->g;
  int k;
  for (k = 0; k < g->count; k++) {
    int p;
    int i;
    if (g->idom[k] == RZ_NONE) {
      continue;
    }
    memset(b->scratch, k == 0 ? 0 : 0xff, b->words * sizeof(uint64_t));
    for (p = g->pred_start[k]; p < g->pred_start[k + 1]; p++) {
      size_t w;
      if (g->idom[g->pred[p]] == RZ_NONE) {
        continue;
      }
      for (w = 0; w < b->words; w++) {
        b->scratch[w] &= rz_row(b, g->pred[p])[w];
      }
    }
    for (i = g->first[k]; i <= g->last[k]; i++) {
      RzAccess a;
      if (rz_access(b->z, i, &a) && a.kind == RZ_ACCESS_COPY &&
          a.from.local == b->local && a.from.index == RZ_NONE &&
          a.at.local != b->local &&
          rz_bits_all(b->scratch, a.from.offset, a.from.offset + a.size) &&
          !rz_edit_add(e, i, 0, a.size)) {
        return 0;
      }
      rz_known_zero_step(b, i, b->scratch);
    }
  }
  return 1;
}

static int rz_is_copy_source(const RzFunc *z, int local) {
  size_t i;
  for (i = 0; i < z->fn->instruction_count; i++) {
    RzAccess a;
    if (rz_access(z, (int)i, &a) && a.kind == RZ_ACCESS_COPY &&
        a.from.local == local && a.from.index == RZ_NONE) {
      return 1;
    }
  }
  return 0;
}

static int rz_edit_order(const void *a, const void *b) {
  const RzEdit *x = a;
  const RzEdit *y = b;
  return (x->at < y->at) - (x->at > y->at);
}

static int rz_insert_fill(IRFunction *fn, int at, const IROperand *dest,
                          int64_t bytes) {
  IRInstruction call;
  IROperand args[3];
  int ok;
  memset(&call, 0, sizeof(call));
  args[0] = ir_operand_copy(dest);
  args[1] = ir_operand_int(0);
  args[2] = ir_operand_int(bytes);
  call.op = IR_OP_CALL;
  call.location = fn->instructions[at].location;
  call.text = (char *)"memset";
  call.arguments = args;
  call.argument_count = 3;
  call.dest = ir_operand_none();
  ok = ir_function_insert_instruction(fn, (size_t)at, &call);
  ir_operand_destroy(&args[0]);
  return ok;
}

static int rz_apply_copies(RzFunc *z, RzEdits *e) {
  int k;
  qsort(e->list, (size_t)e->count, sizeof(RzEdit), rz_edit_order);
  for (k = 0; k < e->count; k++) {
    int at = e->list[k].at;
    IROperand dest = ir_operand_copy(&z->fn->instructions[at].dest);
    int ok = rz_insert_fill(z->fn, at, &dest, e->list[k].hi);
    ir_operand_destroy(&dest);
    if (!ok) {
      return 0;
    }
    ir_instruction_make_nop(&z->fn->instructions[at + 1]);
  }
  return 1;
}

int rz_forward_zero_copies(RzFunc *z, int *changed) {
  RzEdits e;
  int local;
  int ok = 1;
  memset(&e, 0, sizeof(e));
  for (local = 0; local < z->nlocals && ok; local++) {
    RzBits b;
    if (z->locals[local].escaped || !rz_is_copy_source(z, local)) {
      continue;
    }
    if (rz_bits_open(&b, z, local)) {
      rz_known_zero_flow(&b);
      ok = rz_collect_zero_copies(&b, &e);
    }
    rz_bits_close(&b);
  }
  if (ok && e.count > 0) {
    ok = rz_apply_copies(z, &e);
    *changed = 1;
  }
  free(e.list);
  return ok;
}

static void rz_live_step(const RzBits *b, int i, uint64_t *live) {
  RzAccess a;
  int64_t size = b->z->locals[b->local].size;
  size_t w;
  if (b->reads && b->reads[i]) {
    for (w = 0; w < b->words; w++) {
      live[w] |= b->reads[i][w];
    }
    return;
  }
  if (!rz_access(b->z, i, &a)) {
    return;
  }
  if (a.at.local == b->local) {
    if (a.kind == RZ_ACCESS_LOAD) {
      if (a.at.index == RZ_NONE) {
        rz_bits_range(live, a.at.offset, a.at.offset + a.size, 1);
      } else if (!b->covered[i]) {
        rz_bits_range(live, 0, size, 1);
      }
      return;
    }
    if (a.at.index == RZ_NONE) {
      rz_bits_range(live, a.at.offset, a.at.offset + a.size, 0);
    }
  }
  if (a.kind == RZ_ACCESS_COPY && a.from.local == b->local) {
    if (a.from.index == RZ_NONE) {
      rz_bits_range(live, a.from.offset, a.from.offset + a.size, 1);
    } else {
      rz_bits_range(live, 0, size, 1);
    }
  }
}

static void rz_live_out(const RzBits *b, int block, uint64_t *live) {
  const RzCfg *g = &b->z->g;
  int k;
  memset(live, 0, b->words * sizeof(uint64_t));
  for (k = g->succ_start[block]; k < g->succ_start[block + 1]; k++) {
    size_t w;
    for (w = 0; w < b->words; w++) {
      live[w] |= rz_row(b, g->succ[k])[w];
    }
  }
}

static void rz_live_flow(RzBits *b) {
  const RzCfg *g = &b->z->g;
  int changed = 1;
  while (changed) {
    int k;
    changed = 0;
    for (k = g->count - 1; k >= 0; k--) {
      int i;
      if (g->idom[k] == RZ_NONE) {
        continue;
      }
      rz_live_out(b, k, b->scratch);
      for (i = g->last[k]; i >= g->first[k]; i--) {
        rz_live_step(b, i, b->scratch);
      }
      if (memcmp(b->scratch, rz_row(b, k), b->words * sizeof(uint64_t))) {
        memcpy(rz_row(b, k), b->scratch, b->words * sizeof(uint64_t));
        changed = 1;
      }
    }
  }
}

static int64_t rz_round_down(int64_t v) { return v - (v % RZ_ALIGN); }

static int rz_fill_decision(const RzBits *b, int i, const RzAccess *a,
                            RzEdits *e) {
  int64_t from = a->at.offset;
  int64_t to = a->at.offset + a->size;
  int64_t lo = from;
  int64_t hi = to;
  while (lo < to && !rz_bits_any(b->scratch, lo, lo + 1)) {
    lo++;
  }
  while (hi > lo && !rz_bits_any(b->scratch, hi - 1, hi)) {
    hi--;
  }
  if (lo >= hi) {
    return rz_edit_add(e, i, 0, 0);
  }
  lo = rz_round_down(lo) < from ? from : rz_round_down(lo);
  hi = rz_round_down(hi + RZ_ALIGN - 1) > to ? to
                                             : rz_round_down(hi + RZ_ALIGN - 1);
  if (lo == from && hi == to) {
    return 1;
  }
  return rz_edit_add(e, i, lo - from, hi - from);
}

static int rz_dead_in_block(RzBits *b, int block, RzEdits *e) {
  const RzCfg *g = &b->z->g;
  int i;
  rz_live_out(b, block, b->scratch);
  for (i = g->last[block]; i >= g->first[block]; i--) {
    RzAccess a;
    if (rz_access(b->z, i, &a) && a.at.local == b->local &&
        a.at.index == RZ_NONE && (a.kind == RZ_ACCESS_FILL ||
                                  (a.kind == RZ_ACCESS_STORE && a.zero))) {
      if (a.kind == RZ_ACCESS_FILL) {
        if (!rz_fill_decision(b, i, &a, e)) {
          return 0;
        }
      } else if (!rz_bits_any(b->scratch, a.at.offset,
                              a.at.offset + a.size) &&
                 !rz_edit_add(e, i, 0, 0)) {
        return 0;
      }
    }
    rz_live_step(b, i, b->scratch);
  }
  return 1;
}

static int rz_has_zeroing(const RzFunc *z, int local) {
  size_t i;
  for (i = 0; i < z->fn->instruction_count; i++) {
    RzAccess a;
    if (rz_access(z, (int)i, &a) && a.at.local == local &&
        a.at.index == RZ_NONE &&
        (a.kind == RZ_ACCESS_FILL || (a.kind == RZ_ACCESS_STORE && a.zero))) {
      return 1;
    }
  }
  return 0;
}

static int rz_forwards(const RzFunc *z, const int *forward, RzEdits *e) {
  size_t i;
  for (i = 0; i < z->fn->instruction_count; i++) {
    if (forward[i] < 0) {
      continue;
    }
    if (!rz_edit_add(e, (int)i, 0, 0)) {
      return 0;
    }
    e->list[e->count - 1].source = forward[i];
  }
  return 1;
}

static void rz_free_reads(uint64_t **reads, size_t n) {
  size_t i;
  for (i = 0; reads && i < n; i++) {
    free(reads[i]);
  }
  free(reads);
}

static int rz_call_reads(RzFunc *z, int local, size_t words,
                         uint64_t ***out) {
  size_t n = z->fn->instruction_count;
  size_t i;
  uint64_t **reads = NULL;
  for (i = 0; i < n; i++) {
    int64_t offset = 0;
    if (rz_call_offset(z, (int)i, local, &offset) < 0) {
      continue;
    }
    if (!reads && !(reads = calloc(n + 1, sizeof(uint64_t *)))) {
      return 0;
    }
    reads[i] = calloc(words, sizeof(uint64_t));
    if (!reads[i] || !rz_param_reads(z, (int)i, local, reads[i])) {
      rz_free_reads(reads, n);
      return 0;
    }
  }
  *out = reads;
  return 1;
}

static int rz_local_dead(RzFunc *z, int local, unsigned char *covered,
                         int *forward, RzEdits *e) {
  RzBits b;
  uint64_t **reads = NULL;
  int ok = 1;
  size_t i;
  int k;
  memset(covered, 0, z->fn->instruction_count + 1);
  for (i = 0; i < z->fn->instruction_count; i++) {
    forward[i] = RZ_NONE;
  }
  if (!rz_call_reads(z, local, (size_t)(z->locals[local].size + 63) / 64,
                     &reads)) {
    return 0;
  }
  if ((!reads && !rz_prefix_reads(z, local, covered, forward)) ||
      !rz_fill_reads(z, local, covered) || !rz_forwards(z, forward, e)) {
    rz_free_reads(reads, z->fn->instruction_count);
    return 0;
  }
  if (rz_bits_open(&b, z, local)) {
    b.covered = covered;
    b.reads = reads;
    rz_live_flow(&b);
    for (k = 0; k < z->g.count && ok; k++) {
      if (z->g.idom[k] != RZ_NONE) {
        ok = rz_dead_in_block(&b, k, e);
      }
    }
  }
  rz_bits_close(&b);
  rz_free_reads(reads, z->fn->instruction_count);
  return ok;
}

static int rz_param_flow(RzFunc *c, int64_t offset, uint64_t *bits) {
  int local = c->addr[c->param_id].local;
  size_t n = c->fn->instruction_count + 1;
  unsigned char *covered = calloc(n, 1);
  int *forward = malloc(n * sizeof(int));
  RzBits b;
  int64_t k;
  int ok = covered && forward && rz_prefix_reads(c, local, covered, forward);
  memset(&b, 0, sizeof(b));
  if (ok && rz_bits_open(&b, c, local)) {
    b.covered = covered;
    rz_live_flow(&b);
    for (k = 0; k < c->param_size; k++) {
      if (rz_bits_any(rz_row(&b, 0), k, k + 1)) {
        rz_bits_range(bits, offset + k, offset + k + 1, 1);
      }
    }
  } else {
    rz_bits_range(bits, offset, offset + c->param_size, 1);
  }
  rz_bits_close(&b);
  free(covered);
  free(forward);
  return ok;
}

int rz_param_reads(const RzFunc *z, int i, int local, uint64_t *bits) {
  const IRInstruction *in = &z->fn->instructions[i];
  IRFunction *callee = rz_callee(z, in);
  int64_t offset = 0;
  int arg = rz_call_offset(z, i, local, &offset);
  int64_t size = z->locals[local].size;
  RzFunc c;
  int ok = 1;
  if (!callee || arg < 0 || !rz_function_supported(callee) ||
      !callee->parameter_names[arg]) {
    rz_bits_range(bits, 0, size, 1);
    return 1;
  }
  memset(&c, 0, sizeof(c));
  c.param = callee->parameter_names[arg];
  c.param_size = size - offset;
  if (!rz_open(&c, callee, z->word, z->fills_known)) {
    rz_close(&c);
    return 0;
  }
  if (c.param_id == RZ_NONE) {
    rz_close(&c);
    return 1;
  }
  if (!c.g.reachable || c.locals[c.addr[c.param_id].local].escaped) {
    rz_bits_range(bits, 0, size, 1);
  } else {
    ok = rz_param_flow(&c, offset, bits);
  }
  rz_close(&c);
  return ok;
}

static int rz_new_temp(RzFunc *z, char *name, size_t size, int *serial) {
  int tries;
  for (tries = 0; tries < 1000; tries++) {
    snprintf(name, size, "__rvz_%d", (*serial)++);
    if (!rv_map_get(&z->names, name, NULL)) {
      return 1;
    }
  }
  return 0;
}

static int rz_shrink_fill(RzFunc *z, const RzEdit *edit, int *serial) {
  IRInstruction *in = &z->fn->instructions[edit->at];
  IRInstruction add;
  char name[32];
  int ok;
  if (edit->lo == 0) {
    in->arguments[2].int_value = edit->hi;
    ir_function_touch(z->fn);
    return 1;
  }
  if (!rz_new_temp(z, name, sizeof(name), serial)) {
    return 1;
  }
  memset(&add, 0, sizeof(add));
  add.op = IR_OP_BINARY;
  add.location = in->location;
  add.text = (char *)"+";
  add.dest = ir_operand_temp(name);
  add.lhs = ir_operand_copy(&in->arguments[0]);
  add.rhs = ir_operand_int(edit->lo);
  ok = ir_function_insert_instruction(z->fn, (size_t)edit->at, &add);
  ir_operand_destroy(&add.lhs);
  if (!ok) {
    ir_operand_destroy(&add.dest);
    return 0;
  }
  in = &z->fn->instructions[edit->at + 1];
  ir_operand_destroy(&in->arguments[0]);
  in->arguments[0] = add.dest;
  in->arguments[2].int_value = edit->hi - edit->lo;
  return 1;
}

static void rz_forward_load(RzFunc *z, const RzEdit *edit) {
  IRInstruction *in = &z->fn->instructions[edit->at];
  ir_operand_destroy(&in->lhs);
  ir_operand_destroy(&in->rhs);
  in->lhs = ir_operand_temp(z->name_text[edit->source]);
  in->rhs = ir_operand_none();
  in->op = IR_OP_ASSIGN;
  ir_function_touch(z->fn);
}

static int rz_apply_dead(RzFunc *z, RzEdits *e) {
  int serial = 0;
  int k;
  qsort(e->list, (size_t)e->count, sizeof(RzEdit), rz_edit_order);
  for (k = 0; k < e->count; k++) {
    if (k > 0 && e->list[k].at == e->list[k - 1].at) {
      continue;
    }
    if (e->list[k].source >= 0) {
      rz_forward_load(z, &e->list[k]);
    } else if (e->list[k].hi == 0) {
      ir_instruction_make_nop(&z->fn->instructions[e->list[k].at]);
    } else if (!rz_shrink_fill(z, &e->list[k], &serial)) {
      return 0;
    }
  }
  return 1;
}

int rz_drop_dead_zeroing(RzFunc *z, int *changed) {
  RzEdits e;
  unsigned char *covered = malloc(z->fn->instruction_count + 1);
  int *forward = malloc((z->fn->instruction_count + 1) * sizeof(int));
  int local;
  int ok = covered != NULL && forward != NULL;
  memset(&e, 0, sizeof(e));
  rz_access_freeze(z);
  for (local = 0; local < z->nlocals && ok; local++) {
    if (!z->locals[local].escaped && rz_has_zeroing(z, local)) {
      ok = rz_local_dead(z, local, covered, forward, &e);
    }
  }
  rz_access_thaw(z);
  free(covered);
  free(forward);
  if (ok && e.count > 0) {
    ok = rz_apply_dead(z, &e);
    *changed = 1;
  }
  free(e.list);
  return ok;
}
