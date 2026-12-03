#include "codegen/binary/riscv_ir_zero.h"
#include "codegen/binary/riscv_mir_opt.h"

#include <stdlib.h>
#include <string.h>

#define RZ_FILL_WALK 16
#define RZ_FILL_DEPTH 6
#define RZ_FILL_STEP_MAX ((int64_t)1 << 20)
#define RZ_TURN_STEPS 64

typedef struct {
  RzFunc *z;
  int local;
  int loop;
  int head;
  int counter;
  int bound;
  int64_t bound_value;
  int bound_ok;
  int is_unsigned;
  int inc;
  int64_t first;
  int64_t offset;
  int64_t scale;
  int exit;
  size_t words;
  uint64_t *out;
} RzFill;

static int rz_fill_before(const RzFunc *z, int a, int b) {
  int ba = z->g.block_of[a];
  int bb = z->g.block_of[b];
  return ba == bb ? a < b : rz_dominates(&z->g, ba, bb);
}

static int rz_fill_once(const RzFill *f, int block) {
  int l;
  if (!rz_in_loop(&f->z->g, f->loop, block)) {
    return 0;
  }
  for (l = 0; l < f->z->g.nloops; l++) {
    if (rz_in_loop(&f->z->g, l, block) &&
        !rz_in_loop(&f->z->g, l, f->head)) {
      return 0;
    }
  }
  return 1;
}

static int rz_is_param(const RzFunc *z, int name) {
  size_t k;
  if (name < 0 || z->defs[name] != 0 || z->in_memory[name]) {
    return 0;
  }
  for (k = 0; k < z->fn->parameter_count; k++) {
    if (z->fn->parameter_names[k] &&
        strcmp(z->fn->parameter_names[k], z->name_text[name]) == 0) {
      return 1;
    }
  }
  return 0;
}

static int rz_head_strict(const RzFill *f, int at) {
  int b = f->z->g.block_of[at];
  return b != f->head && rz_dominates(&f->z->g, b, f->head);
}

static int rz_leaf(const RzFill *f, int n) {
  int at = rz_single_def(f->z, n);
  return rz_is_param(f->z, n) || (at >= 0 && rz_head_strict(f, at));
}

static int rz_ordered(const RzFill *f, int at, const IROperand *op) {
  int64_t v = 0;
  int n = rz_name(f->z, op);
  int def = rz_single_def(f->z, n);
  if (op->kind == IR_OPERAND_NONE || rz_int(op, &v)) {
    return 1;
  }
  return n >= 0 &&
         (rz_is_param(f->z, n) || (def >= 0 && rz_fill_before(f->z, def, at)));
}

static int rz_after_exit(const RzFill *f, int at, int read) {
  return f->exit >= 0 &&
         rz_dominates(&f->z->g, f->exit, f->z->g.block_of[at]) &&
         rz_fill_before(f->z, at, read);
}

static const IRInstruction *rz_pure_at(const RzFill *f, int n, int read) {
  const RzFunc *z = f->z;
  int at = rz_single_def(z, n);
  const IRInstruction *in;
  if (at < 0 || !z->is_temp[n]) {
    return NULL;
  }
  in = &z->fn->instructions[at];
  if (in->is_float ||
      (in->op != IR_OP_BINARY && in->op != IR_OP_CAST &&
       in->op != IR_OP_ASSIGN) ||
      !rz_ordered(f, at, &in->lhs) || !rz_ordered(f, at, &in->rhs)) {
    return NULL;
  }
  if (rz_head_strict(f, at) || (read >= 0 && rz_after_exit(f, at, read))) {
    return in;
  }
  return NULL;
}

static int rz_same_value(const RzFill *f, int a, int b, int read, int depth);

static int rz_same_operand(const RzFill *f, const IROperand *x,
                           const IROperand *y, int read, int depth) {
  int64_t u = 0;
  int64_t v = 0;
  if (x->kind == IR_OPERAND_NONE || y->kind == IR_OPERAND_NONE) {
    return x->kind == y->kind;
  }
  if (rz_int(x, &u) || rz_int(y, &v)) {
    return rz_int(x, &u) && rz_int(y, &v) && u == v;
  }
  return rz_same_value(f, rz_name(f->z, x), rz_name(f->z, y), read,
                       depth + 1);
}

static int rz_same_text(const char *a, const char *b) {
  return (!a && !b) || (a && b && strcmp(a, b) == 0);
}

static int rz_same_value(const RzFill *f, int a, int b, int read, int depth) {
  const IRInstruction *x;
  const IRInstruction *y;
  if (a < 0 || b < 0 || depth > RZ_FILL_DEPTH) {
    return 0;
  }
  if (a == b && rz_leaf(f, a)) {
    return 1;
  }
  x = rz_pure_at(f, a, RZ_NONE);
  y = rz_pure_at(f, b, read);
  return x && y && x->op == y->op && rz_same_text(x->text, y->text) &&
         x->is_unsigned == y->is_unsigned &&
         rz_cast_width(f->z, x) == rz_cast_width(f->z, y) &&
         rz_same_operand(f, &x->lhs, &y->lhs, read, depth) &&
         rz_same_operand(f, &x->rhs, &y->rhs, read, depth);
}

static int rz_plus_of(const RzFill *f, int name, int x, int depth) {
  const RzFunc *z = f->z;
  const IRInstruction *in = rz_pure_at(f, name, RZ_NONE);
  int64_t k = 0;
  if (!in || depth > RZ_FILL_DEPTH || !rz_leaf(f, x)) {
    return 0;
  }
  if (rz_cast_width(z, in) >= 4) {
    return rz_plus_of(f, rz_name(z, &in->lhs), x, depth + 1);
  }
  if (!rz_is_op(in, "+")) {
    return 0;
  }
  if (rz_name(z, &in->lhs) == x && rz_int(&in->rhs, &k)) {
    return k >= 1 && k <= RZ_FILL_STEP_MAX;
  }
  return rz_name(z, &in->rhs) == x && rz_int(&in->lhs, &k) && k >= 1 &&
         k <= RZ_FILL_STEP_MAX;
}

static int rz_fill_counter(RzFill *f) {
  RzFunc *z = f->z;
  const IRInstruction *test;
  int t = RZ_NONE;
  int64_t step = 0;
  size_t i;
  if (!rz_header_test(z, f->loop, &t)) {
    return 0;
  }
  test = &z->fn->instructions[t];
  f->counter = rz_name(z, &test->lhs);
  f->bound = rz_name(z, &test->rhs);
  f->is_unsigned = test->is_unsigned;
  f->inc = RZ_NONE;
  f->bound_ok = f->bound < 0 ? rz_int(&test->rhs, &f->bound_value)
                             : rz_leaf(f, f->bound);
  if (!rz_is_op(test, "<") || f->counter < 0 || z->in_memory[f->counter]) {
    return 0;
  }
  for (i = 0; i < z->fn->instruction_count; i++) {
    const IRInstruction *in = &z->fn->instructions[i];
    if (!rz_in_loop(&z->g, f->loop, z->g.block_of[i])) {
      continue;
    }
    if (in->op == IR_OP_DECLARE_LOCAL && rz_name(z, &in->dest) == f->counter) {
      return 0;
    }
    if (rz_writes_name(z, (int)i, f->counter)) {
      if (f->inc != RZ_NONE) {
        return 0;
      }
      f->inc = (int)i;
    }
  }
  return f->inc != RZ_NONE && rz_step_of(z, f->inc, f->counter, &step) &&
         step == 1 && rz_fill_once(f, z->g.block_of[f->inc]);
}

static int rz_entry_in_block(const RzFill *f, int block, int from,
                             int64_t *value) {
  const RzFunc *z = f->z;
  int i;
  for (i = from; i >= z->g.first[block]; i--) {
    const IRInstruction *in = &z->fn->instructions[i];
    if (in->op == IR_OP_DECLARE_LOCAL && rz_name(z, &in->dest) == f->counter) {
      return 0;
    }
    if (rz_writes_name(z, i, f->counter)) {
      return in->op == IR_OP_ASSIGN &&
                     (rz_int(&in->lhs, value) ||
                      rz_const_name(z, rz_name(z, &in->lhs), value, 0))
                 ? 1
                 : 0;
    }
  }
  return -1;
}

static int rz_entry_value(const RzFill *f, int pred, int64_t *value) {
  const RzCfg *g = &f->z->g;
  int block = pred;
  int steps;
  for (steps = 0; steps < RZ_FILL_WALK; steps++) {
    int r = rz_entry_in_block(f, block, g->last[block], value);
    if (r >= 0) {
      return r;
    }
    if (g->pred_start[block + 1] - g->pred_start[block] != 1) {
      return 0;
    }
    block = g->pred[g->pred_start[block]];
    if (g->idom[block] == RZ_NONE || rz_in_loop(g, f->loop, block)) {
      return 0;
    }
  }
  return 0;
}

static int rz_fill_first(RzFill *f) {
  const RzCfg *g = &f->z->g;
  int seen = 0;
  int k;
  for (k = g->pred_start[f->head]; k < g->pred_start[f->head + 1]; k++) {
    int p = g->pred[k];
    int64_t v = 0;
    if (g->idom[p] == RZ_NONE || rz_in_loop(g, f->loop, p)) {
      continue;
    }
    if (!rz_entry_value(f, p, &v) || (seen && v != f->first)) {
      return 0;
    }
    f->first = v;
    seen = 1;
  }
  return seen && f->first >= 0 &&
         f->first <= f->z->locals[f->local].size;
}

static int rz_zeroing_before(const RzFill *f) {
  const RzFunc *z = f->z;
  size_t i;
  for (i = 0; i < z->fn->instruction_count; i++) {
    RzAccess a;
    int64_t offset = 0;
    int b = z->g.block_of[i];
    int zeroing = rz_call_offset(z, (int)i, f->local, &offset) >= 0 ||
                  (rz_access(z, (int)i, &a) && a.at.local == f->local &&
                   a.at.index == RZ_NONE &&
                   (a.kind == RZ_ACCESS_FILL ||
                    (a.kind == RZ_ACCESS_STORE && a.zero)));
    if (zeroing && (b == f->head || !rz_dominates(&z->g, b, f->head))) {
      return 0;
    }
  }
  return 1;
}

static void rz_written_range(uint64_t *bits, int64_t from, int64_t to,
                             int on) {
  int64_t k;
  for (k = from; k < to; k++) {
    if (on) {
      bits[k >> 6] |= (uint64_t)1 << (k & 63);
    } else {
      bits[k >> 6] &= ~((uint64_t)1 << (k & 63));
    }
  }
}

static void rz_written_step(const RzFill *f, int i, uint64_t *bits) {
  RzAccess a;
  if (!rz_access(f->z, i, &a) || a.at.local != f->local ||
      a.kind == RZ_ACCESS_LOAD) {
    return;
  }
  if (a.at.index != RZ_NONE) {
    if (a.kind == RZ_ACCESS_FILL) {
      memset(bits, 0, f->words * sizeof(uint64_t));
    }
    return;
  }
  rz_written_range(bits, a.at.offset, a.at.offset + a.size,
                   a.kind == RZ_ACCESS_COPY ||
                       (a.kind == RZ_ACCESS_STORE && !a.zero));
}

static int rz_written_flow(RzFill *f) {
  const RzCfg *g = &f->z->g;
  uint64_t *cur = calloc(f->words + 1, sizeof(uint64_t));
  int changed = 1;
  f->out = malloc(f->words * ((size_t)g->count + 1) * sizeof(uint64_t));
  if (!cur || !f->out) {
    free(cur);
    return 0;
  }
  memset(f->out, 0xff, f->words * ((size_t)g->count + 1) * sizeof(uint64_t));
  while (changed) {
    int b;
    changed = 0;
    for (b = 0; b < g->count; b++) {
      int k;
      int i;
      if (g->idom[b] == RZ_NONE) {
        continue;
      }
      memset(cur, b == 0 ? 0 : 0xff, f->words * sizeof(uint64_t));
      for (k = g->pred_start[b]; k < g->pred_start[b + 1]; k++) {
        size_t w;
        const uint64_t *in = f->out + (size_t)g->pred[k] * f->words;
        for (w = 0; g->idom[g->pred[k]] != RZ_NONE && w < f->words; w++) {
          cur[w] &= in[w];
        }
      }
      for (i = g->first[b]; i <= g->last[b]; i++) {
        rz_written_step(f, i, cur);
      }
      if (memcmp(cur, f->out + (size_t)b * f->words,
                 f->words * sizeof(uint64_t))) {
        memcpy(f->out + (size_t)b * f->words, cur,
               f->words * sizeof(uint64_t));
        changed = 1;
      }
    }
  }
  free(cur);
  return 1;
}

static int rz_prefix_written(RzFill *f) {
  const RzCfg *g = &f->z->g;
  int64_t end = f->offset + f->first * f->scale;
  int k;
  if (f->first == 0) {
    return 1;
  }
  if (end > f->z->locals[f->local].size || (!f->out && !rz_written_flow(f))) {
    return 0;
  }
  for (k = g->pred_start[f->head]; k < g->pred_start[f->head + 1]; k++) {
    int p = g->pred[k];
    const uint64_t *bits = f->out + (size_t)p * f->words;
    int64_t pos;
    if (g->idom[p] == RZ_NONE || rz_in_loop(g, f->loop, p)) {
      continue;
    }
    for (pos = f->offset; pos < end; pos++) {
      if (!((bits[pos >> 6] >> (pos & 63)) & 1)) {
        return 0;
      }
    }
  }
  return 1;
}

static int rz_fill_store(const RzFill *f, int i, RzAccess *a) {
  const RzFunc *z = f->z;
  int b = z->g.block_of[i];
  return rz_access(z, i, a) && a->at.local == f->local &&
         (a->kind == RZ_ACCESS_STORE || a->kind == RZ_ACCESS_COPY) &&
         a->at.index == f->counter && a->at.scale > 0 &&
         a->at.scale == a->size && a->at.offset >= 0 && a->at.site >= 0 &&
         a->at.site < i && z->g.block_of[a->at.site] == b &&
         rz_fill_once(f, b) && rz_fill_before(z, i, f->inc);
}

static int rz_fill_exit(RzFill *f) {
  const RzCfg *g = &f->z->g;
  int k;
  f->exit = RZ_NONE;
  for (k = g->succ_start[f->head]; k < g->succ_start[f->head + 1]; k++) {
    int s = g->succ[k];
    if (!rz_in_loop(g, f->loop, s) &&
        g->pred_start[s + 1] - g->pred_start[s] == 1) {
      f->exit = s;
    }
  }
  return 1;
}

static int rz_low_ok(const RzFill *f, int x, int is_unsigned) {
  return is_unsigned || f->z->nonneg[x] || f->offset == 0;
}

static int rz_behind_counter(const RzFill *f, int i, int x) {
  const RzFunc *z = f->z;
  int at = rz_single_def(z, x);
  const IRInstruction *in = at >= 0 ? &z->fn->instructions[at] : NULL;
  int64_t k = 0;
  if (!in || !z->is_temp[x] || rz_name(z, &in->lhs) != f->counter ||
      !rz_in_loop(&z->g, f->loop, z->g.block_of[at]) ||
      !rz_fill_before(z, at, i)) {
    return 0;
  }
  if (rz_is_op(in, "-") && rz_int(&in->rhs, &k)) {
    return k >= 1 && k <= f->first;
  }
  return rz_is_op(in, "+") && rz_int(&in->rhs, &k) && k <= -1 &&
         -k <= f->first;
}

static int rz_loop_read(const RzFill *f, int i, const RzAccess *a) {
  int bound = RZ_NONE;
  int is_unsigned = 0;
  int x = a->at.index;
  if (rz_behind_counter(f, i, x)) {
    return 1;
  }
  return rz_guard(f->z, a->at.site, x, &bound, &is_unsigned) &&
         bound == f->counter && rz_low_ok(f, x, is_unsigned);
}

static int rz_same_bound(const RzFill *f, int bound, int read) {
  int64_t v = 0;
  int at = rz_single_def(f->z, bound);
  if (f->bound < 0) {
    return at >= 0 && rz_fill_before(f->z, at, read) &&
           rz_const_name(f->z, bound, &v, 0) && v == f->bound_value;
  }
  return rz_same_value(f, f->bound, bound, read, 0);
}

static int rz_below_bound(const RzFill *f, int i, int x) {
  const IRInstruction *in = rz_pure_at(f, x, i);
  int64_t k = 0;
  if (!in || !rz_int(&in->rhs, &k)) {
    return 0;
  }
  if (rz_is_op(in, "+")) {
    k = -k;
  } else if (!rz_is_op(in, "-")) {
    return 0;
  }
  return k >= 1 && k <= RZ_FILL_STEP_MAX &&
         rz_same_value(f, f->bound, rz_name(f->z, &in->lhs), i, 0);
}

static int rz_pass_skipped_turn(void) { return rm_pass_skipped("zeroturn"); }

static int rz_declared_wide(const RzFunc *z, int v) {
  size_t i;
  int seen = 0;
  for (i = 0; i < z->fn->instruction_count; i++) {
    const IRInstruction *in = &z->fn->instructions[i];
    int declares = in->op == IR_OP_DECLARE_LOCAL && rz_name(z, &in->dest) == v;
    if (!declares && !rz_writes_name(z, (int)i, v)) {
      continue;
    }
    if (in->value_type && in->value_type->size < 4) {
      return 0;
    }
    seen |= in->value_type != NULL;
    if (declares && !in->value_type) {
      return 0;
    }
  }
  return seen;
}

static int rz_wide(const IRInstruction *in) {
  return !in->value_type || in->value_type->size >= 4;
}

static int rz_offset_form(const RzFill *f, int n, int read, int *leaf,
                          int64_t *k, int depth);

static int rz_offset_inst(const RzFill *f, const IRInstruction *in, int read,
                          int *leaf, int64_t *k, int depth) {
  int64_t c = 0;
  int n = rz_name(f->z, &in->lhs);
  if (depth > RZ_FILL_DEPTH || in->is_float || !rz_wide(in)) {
    return 0;
  }
  if (in->op == IR_OP_ASSIGN || rz_cast_width(f->z, in) >= 4) {
    if (rz_int(&in->lhs, &c)) {
      *leaf = RZ_NONE;
      *k = c;
      return 1;
    }
    return rz_offset_form(f, n, read, leaf, k, depth + 1);
  }
  if (in->op != IR_OP_BINARY || !rz_int(&in->rhs, &c) ||
      c < -RZ_FILL_STEP_MAX || c > RZ_FILL_STEP_MAX ||
      (!rz_is_op(in, "+") && !rz_is_op(in, "-")) ||
      !rz_offset_form(f, n, read, leaf, k, depth + 1)) {
    return 0;
  }
  *k += rz_is_op(in, "+") ? c : -c;
  return *k >= -RZ_FILL_STEP_MAX && *k <= RZ_FILL_STEP_MAX;
}

static int rz_offset_form(const RzFill *f, int n, int read, int *leaf,
                          int64_t *k, int depth) {
  const IRInstruction *in;
  if (n < 0) {
    return 0;
  }
  if (rz_const_name(f->z, n, k, 0)) {
    *leaf = RZ_NONE;
    return 1;
  }
  in = rz_pure_at(f, n, read);
  if (!in && !f->z->is_temp[n] && !f->z->in_memory[n]) {
    int at = rz_single_def(f->z, n);
    in = at >= 0 && (rz_head_strict(f, at) ||
                     (read >= 0 && rz_after_exit(f, at, read)))
             ? &f->z->fn->instructions[at]
             : NULL;
  }
  if (in && rz_offset_inst(f, in, read, leaf, k, depth)) {
    return 1;
  }
  *leaf = n;
  *k = 0;
  return rz_leaf(f, n);
}

static int rz_bound_form(const RzFill *f, int *leaf, int64_t *k) {
  if (f->bound < 0) {
    *leaf = RZ_NONE;
    *k = f->bound_value;
    return 1;
  }
  return rz_offset_form(f, f->bound, RZ_NONE, leaf, k, 0);
}

static int rz_inner_loop(const RzCfg *g, int block) {
  int best = RZ_NONE;
  int size = 0;
  int l;
  for (l = 0; l < g->nloops; l++) {
    int n = 0;
    int b;
    if (!rz_in_loop(g, l, block)) {
      continue;
    }
    for (b = 0; b < g->count; b++) {
      n += rz_in_loop(g, l, b);
    }
    if (best == RZ_NONE || n < size) {
      best = l;
      size = n;
    }
  }
  return best;
}

static int rz_turn_once(const RzCfg *g, int loop, int block) {
  int l;
  for (l = 0; l < g->nloops; l++) {
    if (rz_in_loop(g, l, block) && !rz_in_loop(g, l, g->loop_head[loop])) {
      return 0;
    }
  }
  return 1;
}

static int rz_every_turn(const RzCfg *g, int loop, int block) {
  int h = g->loop_head[loop];
  int k;
  for (k = g->pred_start[h]; k < g->pred_start[h + 1]; k++) {
    int p = g->pred[k];
    if (rz_in_loop(g, loop, p) && !rz_dominates(g, block, p)) {
      return 0;
    }
  }
  return rz_turn_once(g, loop, block);
}

static int rz_turn_step(const RzFunc *z, int at, int v, int64_t *step) {
  const IRInstruction *in = &z->fn->instructions[at];
  int64_t c = 0;
  int src;
  if (in->op == IR_OP_BINARY && rz_name(z, &in->lhs) == v &&
      rz_int(&in->rhs, &c) && (rz_is_op(in, "+") || rz_is_op(in, "-"))) {
    *step = rz_is_op(in, "+") ? c : -c;
    return 1;
  }
  if (in->op != IR_OP_ASSIGN) {
    return 0;
  }
  src = rz_single_def(z, rz_name(z, &in->lhs));
  if (src < 0 || src >= at || z->g.block_of[src] != z->g.block_of[at] ||
      z->in_memory[rz_name(z, &in->lhs)] ||
      !rz_chain_clean(z, at, z->g.block_of[at], v) ||
      rz_writes_name(z, src, v)) {
    return 0;
  }
  return rz_turn_step(z, src, v, step);
}

static int rz_turn_writes(const RzFunc *z, int loop, int v, int down) {
  int64_t total = 0;
  size_t i;
  for (i = 0; i < z->fn->instruction_count; i++) {
    const IRInstruction *in = &z->fn->instructions[i];
    int b = z->g.block_of[i];
    int64_t step = 0;
    if (!rz_in_loop(&z->g, loop, b)) {
      continue;
    }
    if (in->op == IR_OP_DECLARE_LOCAL && rz_name(z, &in->dest) == v) {
      return 0;
    }
    if (!rz_writes_name(z, (int)i, v)) {
      continue;
    }
    if (!rz_turn_step(z, (int)i, v, &step) || !rz_turn_once(&z->g, loop, b) ||
        (down ? step >= 0 : step <= 0)) {
      return 0;
    }
    total += step < 0 ? -step : step;
    if (total > RZ_TURN_STEPS) {
      return 0;
    }
  }
  return 1;
}

static int rz_entry_write(const RzFunc *z, int loop, int v) {
  const RzCfg *g = &z->g;
  int h = g->loop_head[loop];
  int block = RZ_NONE;
  int steps;
  int k;
  for (k = g->pred_start[h]; k < g->pred_start[h + 1]; k++) {
    if (!rz_in_loop(g, loop, g->pred[k])) {
      if (block != RZ_NONE) {
        return RZ_NONE;
      }
      block = g->pred[k];
    }
  }
  for (steps = 0; block != RZ_NONE && steps < RZ_FILL_WALK; steps++) {
    int i;
    for (i = g->last[block]; i >= g->first[block]; i--) {
      const IRInstruction *in = &z->fn->instructions[i];
      if (in->op == IR_OP_DECLARE_LOCAL && rz_name(z, &in->dest) == v) {
        return RZ_NONE;
      }
      if (rz_writes_name(z, i, v)) {
        return i;
      }
    }
    if (g->idom[block] == RZ_NONE ||
        g->pred_start[block + 1] - g->pred_start[block] != 1) {
      return RZ_NONE;
    }
    block = g->pred[g->pred_start[block]];
  }
  return RZ_NONE;
}

static int rz_turn_test(const RzFunc *z, int loop, int v, int *down,
                        int *limit, int64_t *low, int *is_unsigned) {
  const RzCfg *g = &z->g;
  int h = g->loop_head[loop];
  int at = rz_last_real(z->fn, g->first[h], g->last[h]);
  const IRInstruction *br = at >= 0 ? &z->fn->instructions[at] : NULL;
  const IRInstruction *t;
  int def;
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
  def = rz_single_def(z, rz_name(z, &br->lhs));
  if (def < 0 || g->block_of[def] != h) {
    return 0;
  }
  t = &z->fn->instructions[def];
  *is_unsigned = t->is_unsigned;
  *limit = rz_name(z, &t->rhs);
  for (k = def + 1; k < at; k++) {
    if (rz_writes_name(z, k, v) ||
        (*limit >= 0 && rz_writes_name(z, k, *limit))) {
      return 0;
    }
  }
  if (rz_name(z, &t->lhs) != v) {
    return 0;
  }
  *down = rz_is_op(t, ">=") || rz_is_op(t, ">");
  if (*down) {
    *low = 0;
    return rz_int(&t->rhs, low) &&
           (rz_is_op(t, ">=") ? *low >= 0 : *low >= -1);
  }
  return rz_is_op(t, "<") && *limit >= 0 && !z->in_memory[*limit];
}

static int rz_turn_read(const RzFill *f, int i, const RzAccess *a) {
  const RzFunc *z = f->z;
  const RzCfg *g = &z->g;
  int b = g->block_of[a->at.site];
  int loop = rz_inner_loop(g, b);
  int v = a->at.index;
  int down = 0;
  int limit = RZ_NONE;
  int is_unsigned = 0;
  int64_t low = 0;
  int at;
  int leaf_b = RZ_NONE;
  int leaf_e = RZ_NONE;
  int64_t kb = 0;
  int64_t ke = 0;
  if (loop == RZ_NONE || rz_in_loop(g, loop, f->head) || z->in_memory[v] ||
      !rz_every_turn(g, loop, b) ||
      !rz_turn_test(z, loop, v, &down, &limit, &low, &is_unsigned) ||
      !rz_chain_clean(z, a->at.site, g->loop_head[loop] + 1, v) ||
      !rz_turn_writes(z, loop, v, down) || !rz_bound_form(f, &leaf_b, &kb)) {
    return 0;
  }
  at = rz_entry_write(z, loop, v);
  if (at < 0 ||
      !rz_offset_inst(f, &z->fn->instructions[at], i, &leaf_e, &ke, 0)) {
    return 0;
  }
  if (!down) {
    return !is_unsigned && leaf_e == RZ_NONE && ke >= 0 &&
           rz_chain_clean(z, a->at.site, g->loop_head[loop] + 1, limit) &&
           rz_offset_form(f, limit, i, &leaf_e, &ke, 0) && leaf_e == leaf_b &&
           ke <= kb;
  }
  return leaf_e == leaf_b && ke < kb && (!is_unsigned || f->offset == 0) &&
         (!is_unsigned || rz_declared_wide(z, v));
}

static int rz_after_read(const RzFill *f, int i, const RzAccess *a) {
  int bound = RZ_NONE;
  int is_unsigned = 0;
  int x = a->at.index;
  if (!f->bound_ok) {
    return 0;
  }
  if (f->bound >= 0 && rz_low_ok(f, x, 0) &&
      (rz_plus_of(f, f->bound, x, 0) || rz_below_bound(f, i, x))) {
    return 1;
  }
  if (rz_guard(f->z, a->at.site, x, &bound, &is_unsigned) &&
      is_unsigned == f->is_unsigned && rz_same_bound(f, bound, i) &&
      rz_low_ok(f, x, is_unsigned)) {
    return 1;
  }
  return !rz_pass_skipped_turn() && rz_turn_read(f, i, a);
}

static int rz_fill_classify(const RzFill *f, unsigned char *covered) {
  const RzFunc *z = f->z;
  const RzCfg *g = &z->g;
  size_t i;
  for (i = 0; i < z->fn->instruction_count; i++) {
    RzAccess a;
    int b = g->block_of[i];
    if (g->idom[b] == RZ_NONE || !rz_access(z, (int)i, &a) ||
        a.kind != RZ_ACCESS_LOAD || a.at.local != f->local ||
        a.at.index < 0 || a.at.scale != f->scale ||
        a.at.offset < f->offset ||
        a.at.offset + a.size > f->offset + f->scale || a.at.site < 0 ||
        a.at.site > (int)i || g->block_of[a.at.site] != b) {
      continue;
    }
    if (rz_in_loop(g, f->loop, b) ? rz_loop_read(f, (int)i, &a)
                                  : (f->exit >= 0 &&
                                     rz_dominates(g, f->exit, b) &&
                                     rz_after_read(f, (int)i, &a))) {
      covered[i] = 1;
    }
  }
  return 1;
}

static int rz_fill_loop(RzFill *f, unsigned char *covered) {
  const RzFunc *z = f->z;
  size_t i;
  int ok = 1;
  f->head = z->g.loop_head[f->loop];
  if (!rz_fill_counter(f) || !rz_fill_first(f) || !rz_zeroing_before(f) ||
      !rz_fill_exit(f)) {
    return 1;
  }
  for (i = 0; i < z->fn->instruction_count && ok; i++) {
    RzAccess a;
    if (!rz_in_loop(&z->g, f->loop, z->g.block_of[i]) ||
        !rz_fill_store(f, (int)i, &a)) {
      continue;
    }
    f->offset = a.at.offset;
    f->scale = a.at.scale;
    if (rz_prefix_written(f)) {
      ok = rz_fill_classify(f, covered);
    }
  }
  return ok;
}

int rz_fill_reads(RzFunc *z, int local, unsigned char *covered) {
  RzFill f;
  int l;
  int ok = 1;
  if (!z->g.reachable || z->locals[local].escaped ||
      rm_pass_skipped("zerofill")) {
    return 1;
  }
  memset(&f, 0, sizeof(f));
  f.z = z;
  f.local = local;
  f.words = (size_t)(z->locals[local].size + 63) / 64;
  for (l = 0; l < z->g.nloops && ok; l++) {
    f.loop = l;
    ok = rz_fill_loop(&f, covered);
  }
  free(f.out);
  return ok;
}
