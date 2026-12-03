#include "codegen/binary/riscv_ir_zero.h"

#include <stdlib.h>
#include <string.h>

#define RZ_COUNT_MAX ((int64_t)1 << 16)
#define RZ_ALL (~(uint64_t)0)

typedef struct {
  int64_t scale;
  int64_t offset;
  int64_t size;
} RzTuple;

typedef struct {
  uint64_t p;
  uint64_t e;
  uint64_t cur;
  uint64_t sb[RZ_MAX_LOADS];
} RzFacts;

typedef struct {
  RzFunc *z;
  int local;
  int64_t size;
  int64_t co;
  int64_t cz;
  int zero_at;
  int64_t count_max;
  int inbounds;
  RzTuple tuple[RZ_MAX_TUPLES];
  int ntuples;
  int load_name[RZ_MAX_LOADS];
  int nloads;
  int *incs;
  int ninc;
  RzFacts *in;
} RzPrefix;

static int rz_load_bit(const RzPrefix *x, int name) {
  int k;
  for (k = 0; k < x->nloads; k++) {
    if (x->load_name[k] == name) {
      return k;
    }
  }
  return RZ_NONE;
}

static int rz_counter_load(const RzPrefix *x, int name, int64_t *co,
                           int64_t *cz) {
  const RzFunc *z = x->z;
  int at = rz_single_def(z, name);
  RzAccess a;
  if (at < 0 || !z->is_temp[name] || !rz_access(z, at, &a) ||
      a.kind != RZ_ACCESS_LOAD || a.at.local != x->local ||
      a.at.index != RZ_NONE || (a.size != 4 && a.size != 8)) {
    return 0;
  }
  *co = a.at.offset;
  *cz = a.size;
  return 1;
}

static int rz_add_tuple(RzPrefix *x, const RzAccess *a) {
  int k;
  for (k = 0; k < x->ntuples; k++) {
    if (x->tuple[k].scale == a->at.scale &&
        x->tuple[k].offset == a->at.offset && x->tuple[k].size == a->size) {
      return 1;
    }
  }
  if (x->ntuples >= RZ_MAX_TUPLES || a->at.scale <= 0) {
    return 0;
  }
  x->tuple[x->ntuples].scale = a->at.scale;
  x->tuple[x->ntuples].offset = a->at.offset;
  x->tuple[x->ntuples].size = a->size;
  x->ntuples++;
  return 1;
}

static int rz_tuple_of(const RzPrefix *x, const RzAccess *a) {
  int k;
  for (k = 0; k < x->ntuples; k++) {
    if (x->tuple[k].scale == a->at.scale &&
        x->tuple[k].offset == a->at.offset && x->tuple[k].size == a->size) {
      return k;
    }
  }
  return RZ_NONE;
}

static int rz_push_store(RzPrefix *x, const RzAccess *a) {
  int64_t co = 0;
  int64_t cz = 0;
  if (a->at.index < 0 || !rz_counter_load(x, a->at.index, &co, &cz)) {
    return 0;
  }
  if (x->cz == 0) {
    x->co = co;
    x->cz = cz;
  }
  return x->co == co && x->cz == cz && rz_add_tuple(x, a);
}

static int rz_collect_pushes(RzPrefix *x) {
  size_t i;
  for (i = 0; i < x->z->fn->instruction_count; i++) {
    RzAccess a;
    if (!rz_access(x->z, (int)i, &a) || a.at.local != x->local) {
      continue;
    }
    if (a.at.index == RZ_NONE) {
      continue;
    }
    if (a.kind == RZ_ACCESS_FILL ||
        ((a.kind == RZ_ACCESS_STORE || a.kind == RZ_ACCESS_COPY) &&
         !rz_push_store(x, &a))) {
      return 0;
    }
  }
  return x->ntuples > 0;
}

static int rz_overlaps(int64_t a, int64_t an, int64_t b, int64_t bn) {
  return a < b + bn && b < a + an;
}

static int rz_increment_of(const RzPrefix *x, int name, int depth) {
  const RzFunc *z = x->z;
  int at = rz_single_def(z, name);
  const IRInstruction *in;
  int64_t one = 0;
  if (at < 0 || depth > 4 || !z->is_temp[name]) {
    return RZ_NONE;
  }
  in = &z->fn->instructions[at];
  if (rz_cast_width(z, in) >= 4 || in->op == IR_OP_ASSIGN) {
    return rz_increment_of(x, rz_name(z, &in->lhs), depth + 1);
  }
  if (rz_is_op(in, "+") && rz_int(&in->rhs, &one) && one == 1) {
    int u = rz_name(z, &in->lhs);
    return rz_load_bit(x, u) >= 0 ? u : RZ_NONE;
  }
  if (rz_is_op(in, "+") && rz_int(&in->lhs, &one) && one == 1) {
    int u = rz_name(z, &in->rhs);
    return rz_load_bit(x, u) >= 0 ? u : RZ_NONE;
  }
  return RZ_NONE;
}

static int rz_counter_store(RzPrefix *x, int i, const RzAccess *a) {
  if (a->kind == RZ_ACCESS_FILL) {
    return 1;
  }
  if (a->kind != RZ_ACCESS_STORE || a->at.offset != x->co ||
      a->size != x->cz) {
    return 0;
  }
  if (a->zero) {
    if (x->zero_at != RZ_NONE) {
      return 0;
    }
    x->zero_at = i;
    return 1;
  }
  if (rz_increment_of(x, a->value, 0) < 0) {
    return 0;
  }
  x->incs[x->ninc++] = i;
  return 1;
}

static int rz_collect_counter(RzPrefix *x) {
  size_t i;
  for (i = 0; i < x->z->fn->instruction_count; i++) {
    RzAccess a;
    int64_t co = 0;
    int64_t cz = 0;
    if (!rz_access(x->z, (int)i, &a) || a.at.local != x->local ||
        a.at.index != RZ_NONE) {
      continue;
    }
    if (a.kind == RZ_ACCESS_LOAD && rz_counter_load(x, a.value, &co, &cz) &&
        co == x->co && cz == x->cz) {
      if (x->nloads >= RZ_MAX_LOADS) {
        return 0;
      }
      x->load_name[x->nloads++] = a.value;
      continue;
    }
    if (a.kind != RZ_ACCESS_LOAD &&
        rz_overlaps(a.at.offset, a.size, x->co, x->cz) &&
        !rz_counter_store(x, (int)i, &a)) {
      return 0;
    }
  }
  return x->zero_at != RZ_NONE && x->ninc > 0;
}

static int rz_reaches_avoiding(const RzFunc *z, int loop, int target,
                               int avoid) {
  const RzCfg *g = &z->g;
  int h = g->loop_head[loop];
  unsigned char *seen = calloc((size_t)g->count + 1, 1);
  int *stack = malloc(((size_t)g->count + 1) * sizeof(int));
  int depth = 0;
  int found = 0;
  if (!seen || !stack) {
    free(seen);
    free(stack);
    return 1;
  }
  seen[h] = 1;
  stack[depth++] = h;
  while (depth > 0 && !found) {
    int b = stack[--depth];
    int k;
    found = b == target;
    for (k = g->succ_start[b]; k < g->succ_start[b + 1] && !found; k++) {
      int s = g->succ[k];
      if (!seen[s] && s != avoid && rz_in_loop(g, loop, s)) {
        seen[s] = 1;
        stack[depth++] = s;
      }
    }
  }
  free(seen);
  free(stack);
  return found;
}

static int64_t rz_increment_bound(const RzPrefix *x, int at) {
  const RzFunc *z = x->z;
  const RzCfg *g = &z->g;
  int b = g->block_of[at];
  int bz = g->block_of[x->zero_at];
  int64_t bound = 1;
  int l;
  if (b == bz ? at < x->zero_at : !rz_dominates(g, bz, b)) {
    return -1;
  }
  for (l = 0; l < g->nloops; l++) {
    if (!rz_in_loop(g, l, b)) {
      continue;
    }
    if (rz_in_loop(g, l, bz)) {
      if (g->loop_head[l] != bz && b != bz &&
          rz_reaches_avoiding(z, l, b, bz)) {
        return -1;
      }
      continue;
    }
    if (g->loop_trip[l] < 0) {
      return -1;
    }
    bound *= g->loop_trip[l] + 1;
    if (bound > RZ_COUNT_MAX) {
      return -1;
    }
  }
  return bound;
}

static int rz_count_bound(RzPrefix *x) {
  int k;
  x->count_max = 0;
  for (k = 0; k < x->ninc; k++) {
    int64_t b = rz_increment_bound(x, x->incs[k]);
    if (b < 0) {
      return 0;
    }
    x->count_max += b;
    if (x->count_max > RZ_COUNT_MAX) {
      return 0;
    }
  }
  return 1;
}

static int rz_inbounds_bound(RzPrefix *x) {
  int k;
  x->count_max = 0;
  for (k = 0; k < x->ntuples; k++) {
    const RzTuple *t = &x->tuple[k];
    int64_t fit;
    if (t->scale <= 0 || t->offset < x->co + x->cz ||
        t->offset + t->size > x->size) {
      return 0;
    }
    fit = (x->size - t->offset - t->size) / t->scale + 1;
    x->count_max = fit > x->count_max ? fit : x->count_max;
  }
  x->inbounds = 1;
  return 1;
}

static int rz_bounded(RzPrefix *x) {
  return rz_count_bound(x) || rz_inbounds_bound(x);
}

static int rz_tuples_fit(const RzPrefix *x) {
  int k;
  if (x->inbounds) {
    return 1;
  }
  for (k = 0; k < x->ntuples; k++) {
    const RzTuple *t = &x->tuple[k];
    int64_t v;
    if (t->offset < 0 ||
        t->offset + x->count_max * t->scale + t->size > x->size) {
      return 0;
    }
    for (v = 0; v <= x->count_max; v++) {
      if (rz_overlaps(t->offset + v * t->scale, t->size, x->co, x->cz)) {
        return 0;
      }
    }
  }
  return 1;
}

static int rz_touches_tuples(const RzPrefix *x, int64_t offset,
                             int64_t size) {
  int k;
  if (rz_overlaps(offset, size, x->co, x->cz)) {
    return 1;
  }
  for (k = 0; k < x->ntuples; k++) {
    const RzTuple *t = &x->tuple[k];
    if (rz_overlaps(offset, size, t->offset,
                    x->count_max * t->scale + t->size)) {
      return 1;
    }
  }
  return 0;
}

static void rz_facts_kill(RzFacts *f) {
  memset(f, 0, sizeof(*f));
}

static void rz_counter_write(const RzPrefix *x, int i, const RzAccess *a,
                             RzFacts *f) {
  int u;
  if (i == x->zero_at) {
    f->p = RZ_ALL;
    f->e = 0;
    f->cur = 0;
    return;
  }
  u = a->kind == RZ_ACCESS_STORE && a->at.offset == x->co &&
              a->size == x->cz
          ? rz_increment_of(x, a->value, 0)
          : RZ_NONE;
  if (u >= 0 && (f->cur >> rz_load_bit(x, u)) & 1) {
    f->p &= f->e;
  } else {
    f->p = 0;
  }
  f->e = 0;
  f->cur = 0;
}

static void rz_facts_step(const RzPrefix *x, int i, RzFacts *f) {
  RzAccess a;
  int bit;
  if (!rz_access(x->z, i, &a) || a.at.local != x->local) {
    return;
  }
  if (a.kind == RZ_ACCESS_LOAD) {
    bit = a.at.index == RZ_NONE && a.at.offset == x->co && a.size == x->cz
              ? rz_load_bit(x, a.value)
              : RZ_NONE;
    if (bit >= 0) {
      f->cur |= (uint64_t)1 << bit;
      f->sb[bit] = f->p;
    }
    return;
  }
  if (a.at.index >= 0) {
    bit = rz_load_bit(x, a.at.index);
    if (bit >= 0 && ((f->cur >> bit) & 1) && rz_tuple_of(x, &a) >= 0) {
      f->e |= (uint64_t)1 << rz_tuple_of(x, &a);
    }
    return;
  }
  if (rz_overlaps(a.at.offset, a.size, x->co, x->cz)) {
    if (a.kind == RZ_ACCESS_FILL) {
      rz_facts_kill(f);
    } else {
      rz_counter_write(x, i, &a, f);
    }
    return;
  }
  if ((a.kind == RZ_ACCESS_FILL || a.zero) &&
      rz_touches_tuples(x, a.at.offset, a.size)) {
    rz_facts_kill(f);
  }
}

static void rz_facts_meet(RzFacts *to, const RzFacts *from) {
  int k;
  to->p &= from->p;
  to->e &= from->e;
  to->cur &= from->cur;
  for (k = 0; k < RZ_MAX_LOADS; k++) {
    to->sb[k] &= from->sb[k];
  }
}

static int rz_facts_flow(RzPrefix *x) {
  const RzCfg *g = &x->z->g;
  RzFacts *out = malloc(((size_t)g->count + 1) * sizeof(RzFacts));
  int changed = 1;
  int b;
  if (!out) {
    return 0;
  }
  memset(out, 0xff, ((size_t)g->count + 1) * sizeof(RzFacts));
  while (changed) {
    changed = 0;
    for (b = 0; b < g->count; b++) {
      RzFacts f;
      int k;
      int i;
      if (g->idom[b] == RZ_NONE) {
        continue;
      }
      memset(&f, b == 0 ? 0 : 0xff, sizeof(f));
      for (k = g->pred_start[b]; k < g->pred_start[b + 1]; k++) {
        if (g->idom[g->pred[k]] != RZ_NONE) {
          rz_facts_meet(&f, &out[g->pred[k]]);
        }
      }
      x->in[b] = f;
      for (i = g->first[b]; i <= g->last[b]; i++) {
        rz_facts_step(x, i, &f);
      }
      if (memcmp(&f, &out[b], sizeof(f)) != 0) {
        out[b] = f;
        changed = 1;
      }
    }
  }
  free(out);
  return 1;
}

static int rz_bytes_known(const RzPrefix *x, uint64_t mask, const RzAccess *a) {
  int64_t pos;
  for (pos = a->at.offset; pos < a->at.offset + a->size; pos++) {
    int found = 0;
    int k;
    for (k = 0; k < x->ntuples && !found; k++) {
      const RzTuple *t = &x->tuple[k];
      found = ((mask >> k) & 1) && t->scale == a->at.scale &&
              pos >= t->offset && pos < t->offset + t->size;
    }
    if (!found) {
      return 0;
    }
  }
  return 1;
}

static int rz_read_covered(const RzPrefix *x, int i, const RzAccess *a,
                           const RzFacts *f) {
  const RzFunc *z = x->z;
  int bound = RZ_NONE;
  int is_unsigned = 0;
  int bit;
  int site = a->at.site;
  int k;
  if (a->at.index < 0 || site < 0 || site > i ||
      z->g.block_of[site] != z->g.block_of[i] || a->at.offset < 0 ||
      (!x->inbounds &&
       a->at.offset + (x->count_max - 1) * a->at.scale + a->size > x->size) ||
      !rz_guard(z, site, a->at.index, &bound, &is_unsigned) ||
      (!is_unsigned && !z->nonneg[a->at.index])) {
    return 0;
  }
  bit = rz_load_bit(x, bound);
  if (bit < 0) {
    return 0;
  }
  for (k = site; k < i; k++) {
    if (rz_writes_name(z, k, bound)) {
      return 0;
    }
  }
  return rz_bytes_known(x, f->sb[bit], a);
}

static int rz_forward_source(const RzPrefix *x, int i, const RzAccess *a,
                             const RzFacts *f) {
  const IRInstruction *in = &x->z->fn->instructions[i];
  int self = rz_load_bit(x, a->value);
  int k;
  if (self < 0 || a->at.index != RZ_NONE || a->at.offset != x->co ||
      a->size != x->cz) {
    return RZ_NONE;
  }
  for (k = 0; k < x->nloads; k++) {
    const IRInstruction *src;
    if (k == self || !((f->cur >> k) & 1)) {
      continue;
    }
    src = &x->z->fn->instructions[x->z->def_at[x->load_name[k]]];
    if (src->is_unsigned == in->is_unsigned) {
      return x->load_name[k];
    }
  }
  return RZ_NONE;
}

static void rz_classify(const RzPrefix *x, unsigned char *covered,
                        int *forward) {
  const RzCfg *g = &x->z->g;
  int b;
  for (b = 0; b < g->count; b++) {
    RzFacts f = x->in[b];
    int i;
    if (g->idom[b] == RZ_NONE) {
      continue;
    }
    for (i = g->first[b]; i <= g->last[b]; i++) {
      RzAccess a;
      if (rz_access(x->z, i, &a) && a.kind == RZ_ACCESS_LOAD &&
          a.at.local == x->local && a.at.index >= 0 &&
          rz_read_covered(x, i, &a, &f)) {
        covered[i] = 1;
      }
      if (a.kind == RZ_ACCESS_LOAD && a.at.local == x->local) {
        forward[i] = rz_forward_source(x, i, &a, &f);
      }
      rz_facts_step(x, i, &f);
    }
  }
}

int rz_prefix_reads(RzFunc *z, int local, unsigned char *covered,
                    int *forward) {
  RzPrefix x;
  int ok = 1;
  memset(&x, 0, sizeof(x));
  x.z = z;
  x.local = local;
  x.size = z->locals[local].size;
  x.zero_at = RZ_NONE;
  x.incs = malloc((z->fn->instruction_count + 1) * sizeof(int));
  x.in = malloc(((size_t)z->g.count + 1) * sizeof(RzFacts));
  if (!x.incs || !x.in) {
    ok = 0;
  } else if (rz_collect_pushes(&x) && rz_collect_counter(&x) &&
             rz_bounded(&x) && rz_tuples_fit(&x)) {
    ok = rz_facts_flow(&x);
    if (ok) {
      rz_classify(&x, covered, forward);
    }
  }
  free(x.incs);
  free(x.in);
  return ok;
}
