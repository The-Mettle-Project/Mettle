#include "smt_internal.h"
#include "smt_stamp.h"
#include <stdlib.h>
#include <string.h>

SMT_SOURCE_STAMP(layout);

enum { FACT_NONE, FACT_SPAN, FACT_APART, FACT_NONZERO };

typedef struct {
  int kind;
  SmtTerm p;
  SmtTerm q;
  uint64_t p_lo;
  uint64_t p_hi;
  uint64_t q_lo;
  uint64_t q_hi;
} Fact;

typedef struct {
  SmtTerm base;
  uint64_t lo;
  uint64_t hi;
  uint32_t next;
} Span;

typedef struct {
  Fact f;
  uint32_t next;
} Apart;

typedef struct {
  SmtTerm *items;
  uint32_t count;
  uint32_t cap;
} TermVec;

struct SmtLayout {
  Span *spans;
  uint32_t span_count;
  uint32_t span_cap;
  SmtMap span_head;
  Apart *aparts;
  uint32_t apart_count;
  uint32_t apart_cap;
  SmtPairMap apart_head;
  Fact *dropped;
  uint32_t dropped_count;
  uint32_t dropped_cap;
  TermVec loose;
};

#define LAYOUT_GUARD 64u
#define LAYOUT_LOW 0x10000u

static void vec_add(TermVec *v, SmtTerm t) {
  if (v->count == v->cap) {
    v->cap = v->cap ? v->cap * 2u : 64u;
    v->items = realloc(v->items, v->cap * sizeof(SmtTerm));
  }
  v->items[v->count++] = t;
}

static int split_var_offset(SmtCtx *ctx, SmtTerm t, SmtTerm *base,
                            uint64_t *offset) {
  if (!smt_sort_is_bv(ctx, ctx->nodes[t].sort) || smt_width(ctx, t) != 64u) {
    return 0;
  }
  smt_split_offset(ctx, t, base, offset);
  return ctx->nodes[*base].kind == SMT_K_VAR;
}

static int as_less(SmtCtx *ctx, SmtTerm t, int strict, SmtTerm *x,
                   SmtTerm *y) {
  const SmtNode *n = &ctx->nodes[t];
  SmtKind direct = strict ? SMT_K_BVULT : SMT_K_BVULE;
  SmtKind negated = strict ? SMT_K_BVULE : SMT_K_BVULT;
  if (n->kind == direct) {
    *x = smt_arg(ctx, t, 0);
    *y = smt_arg(ctx, t, 1);
    return 1;
  }
  if (n->kind == SMT_K_NOT && ctx->nodes[smt_arg(ctx, t, 0)].kind == negated) {
    SmtTerm inner = smt_arg(ctx, t, 0);
    *x = smt_arg(ctx, inner, 1);
    *y = smt_arg(ctx, inner, 0);
    return 1;
  }
  return 0;
}

static int span_shape(SmtCtx *ctx, SmtTerm t, Fact *f) {
  SmtTerm x, y, bx, by;
  uint64_t ox, oy;
  if (!as_less(ctx, t, 0, &x, &y) || !split_var_offset(ctx, x, &bx, &ox) ||
      !split_var_offset(ctx, y, &by, &oy) || bx != by || ox > oy) {
    return 0;
  }
  f->kind = FACT_SPAN;
  f->p = bx;
  f->p_lo = ox;
  f->p_hi = oy;
  return 1;
}

static int apart_shape(SmtCtx *ctx, SmtTerm t, Fact *f) {
  if (ctx->nodes[t].kind != SMT_K_OR) {
    return 0;
  }
  SmtTerm x1, y1, x2, y2, p2, q2;
  if (!as_less(ctx, smt_arg(ctx, t, 0), 1, &x1, &y1) ||
      !as_less(ctx, smt_arg(ctx, t, 1), 1, &x2, &y2) ||
      !split_var_offset(ctx, x1, &f->p, &f->p_hi) ||
      !split_var_offset(ctx, y1, &f->q, &f->q_lo) ||
      !split_var_offset(ctx, x2, &q2, &f->q_hi) ||
      !split_var_offset(ctx, y2, &p2, &f->p_lo) || f->p == f->q ||
      p2 != f->p || q2 != f->q || f->p_lo > f->p_hi || f->q_lo > f->q_hi) {
    return 0;
  }
  f->kind = FACT_APART;
  return 1;
}

static int nonzero_shape(SmtCtx *ctx, SmtTerm t, Fact *f) {
  if (ctx->nodes[t].kind != SMT_K_NOT ||
      ctx->nodes[smt_arg(ctx, t, 0)].kind != SMT_K_EQ) {
    return 0;
  }
  SmtTerm eq = smt_arg(ctx, t, 0);
  for (unsigned side = 0; side < 2u; side++) {
    SmtTerm v = smt_arg(ctx, eq, side), z = smt_arg(ctx, eq, 1u - side);
    uint64_t offset, w[4];
    SmtTerm base;
    if (smt_term_is_const(ctx, z) && smt_term_const_words(ctx, z, w) &&
        !(w[0] | w[1] | w[2] | w[3]) &&
        split_var_offset(ctx, v, &base, &offset) && base == v) {
      f->kind = FACT_NONZERO;
      f->p = v;
      f->p_lo = 0;
      f->p_hi = 0;
      return 1;
    }
  }
  return 0;
}

static int fact_shape(SmtCtx *ctx, SmtTerm t, Fact *f) {
  memset(f, 0, sizeof(*f));
  return span_shape(ctx, t, f) || apart_shape(ctx, t, f) ||
         nonzero_shape(ctx, t, f);
}

static void collect_conjuncts(SmtCtx *ctx, SmtTerm formula, TermVec *out) {
  TermVec stack = {NULL, 0, 0};
  uint32_t stamp = smt_mark_begin(ctx);
  vec_add(&stack, formula);
  while (stack.count) {
    SmtTerm t = stack.items[--stack.count];
    if (smt_mark_test_set(ctx, t, stamp)) {
      continue;
    }
    const SmtNode *n = &ctx->nodes[t];
    if (n->kind == SMT_K_AND) {
      vec_add(&stack, smt_arg(ctx, t, 0));
      vec_add(&stack, smt_arg(ctx, t, 1));
    } else if (n->kind == SMT_K_NOT &&
               ctx->nodes[smt_arg(ctx, t, 0)].kind == SMT_K_OR) {
      SmtTerm inner = smt_arg(ctx, t, 0);
      SmtTerm left = smt_not(ctx, smt_arg(ctx, inner, 0));
      SmtTerm right = smt_not(ctx, smt_arg(ctx, inner, 1));
      vec_add(&stack, left);
      vec_add(&stack, right);
    } else if (t != ctx->bool_true) {
      vec_add(out, t);
    }
  }
  free(stack.items);
}

static void note_span(SmtLayout *l, const Fact *f) {
  if (l->span_count == l->span_cap) {
    l->span_cap = l->span_cap ? l->span_cap * 2u : 64u;
    l->spans = realloc(l->spans, l->span_cap * sizeof(Span));
  }
  Span *sp = &l->spans[l->span_count];
  sp->base = f->p;
  sp->lo = f->p_lo;
  sp->hi = f->p_hi;
  sp->next = smt_map_get(&l->span_head, f->p);
  smt_map_put(&l->span_head, f->p, ++l->span_count);
}

static int unwrapped(const SmtLayout *l, SmtTerm base, uint64_t lo,
                     uint64_t hi) {
  if (lo == hi) {
    return 1;
  }
  for (uint32_t k = smt_map_get(&l->span_head, base); k;
       k = l->spans[k - 1u].next) {
    const Span *sp = &l->spans[k - 1u];
    if (sp->lo <= lo && hi <= sp->hi) {
      return 1;
    }
  }
  return 0;
}

static void note_apart(SmtLayout *l, const Fact *f) {
  if (l->apart_count == l->apart_cap) {
    l->apart_cap = l->apart_cap ? l->apart_cap * 2u : 64u;
    l->aparts = realloc(l->aparts, l->apart_cap * sizeof(Apart));
  }
  l->aparts[l->apart_count].f = *f;
  l->aparts[l->apart_count].next = 0;
  l->apart_count++;
}

static void index_aparts(SmtLayout *l) {
  uint32_t kept = 0;
  for (uint32_t i = 0; i < l->apart_count; i++) {
    Apart a = l->aparts[i];
    if (!unwrapped(l, a.f.p, a.f.p_lo, a.f.p_hi) ||
        !unwrapped(l, a.f.q, a.f.q_lo, a.f.q_hi)) {
      continue;
    }
    SmtTerm lo = a.f.p < a.f.q ? a.f.p : a.f.q;
    SmtTerm hi = a.f.p < a.f.q ? a.f.q : a.f.p;
    a.next = smt_pair_get(&l->apart_head, lo, hi);
    l->aparts[kept++] = a;
    smt_pair_put(&l->apart_head, lo, hi, kept);
  }
  l->apart_count = kept;
}

SmtLayout *smt_layout_build(SmtCtx *ctx, SmtTerm formula) {
  SmtLayout *l = calloc(1, sizeof(SmtLayout));
  smt_map_init(&l->span_head);
  TermVec facts = {NULL, 0, 0};
  collect_conjuncts(ctx, formula, &facts);
  for (uint32_t i = 0; i < facts.count; i++) {
    Fact f;
    if (!fact_shape(ctx, facts.items[i], &f)) {
      continue;
    }
    if (f.kind == FACT_SPAN) {
      note_span(l, &f);
    } else if (f.kind == FACT_APART) {
      note_apart(l, &f);
    }
  }
  free(facts.items);
  index_aparts(l);
  return l;
}

int smt_layout_apart(SmtCtx *ctx, const SmtLayout *l, SmtTerm i, SmtTerm j) {
  if (!l || !l->apart_count) {
    return 0;
  }
  SmtTerm p, q;
  uint64_t c, d;
  if (!split_var_offset(ctx, i, &p, &c) || !split_var_offset(ctx, j, &q, &d) ||
      p == q) {
    return 0;
  }
  SmtTerm lo = p < q ? p : q, hi = p < q ? q : p;
  for (uint32_t k = smt_pair_get(&l->apart_head, lo, hi); k;
       k = l->aparts[k - 1u].next) {
    const Fact *a = &l->aparts[k - 1u].f;
    uint64_t cp = a->p == p ? c : d, cq = a->p == p ? d : c;
    if (a->p_lo <= cp && cp <= a->p_hi && a->q_lo <= cq && cq <= a->q_hi) {
      return 1;
    }
  }
  return 0;
}

enum { POL_POS = 1, POL_NEG = 2 };

typedef struct {
  SmtCtx *ctx;
  SmtLayout *layout;
  SmtMap used;
  SmtMap nonzero;
  SmtMap seen[3];
  Fact *occ;
  uint32_t occ_count;
  uint32_t occ_cap;
  TermVec stack;
} Walk;

static void walk_push(Walk *w, SmtTerm t, unsigned pol) {
  if (smt_map_get(&w->seen[pol - 1u], t)) {
    return;
  }
  smt_map_put(&w->seen[pol - 1u], t, 1);
  vec_add(&w->stack, t);
  vec_add(&w->stack, pol);
}

static void note_occurrence(Walk *w, const Fact *f) {
  if (w->occ_count == w->occ_cap) {
    w->occ_cap = w->occ_cap ? w->occ_cap * 2u : 64u;
    w->occ = realloc(w->occ, w->occ_cap * sizeof(Fact));
  }
  w->occ[w->occ_count++] = *f;
}

static int zero_test(Walk *w, SmtTerm t) {
  SmtCtx *ctx = w->ctx;
  if (ctx->nodes[t].kind != SMT_K_EQ) {
    return 0;
  }
  for (unsigned side = 0; side < 2u; side++) {
    SmtTerm v = smt_arg(ctx, t, side), z = smt_arg(ctx, t, 1u - side);
    uint64_t w4[4];
    if (ctx->nodes[v].kind == SMT_K_VAR && smt_map_get(&w->nonzero, v) &&
        smt_term_is_const(ctx, z) && smt_term_const_words(ctx, z, w4) &&
        !(w4[0] | w4[1] | w4[2] | w4[3])) {
      return 1;
    }
  }
  return 0;
}

static void walk_node(Walk *w, SmtTerm t, unsigned pol) {
  SmtCtx *ctx = w->ctx;
  Fact f;
  if (zero_test(w, t)) {
    return;
  }
  const SmtNode *n = &ctx->nodes[t];
  if (pol == POL_POS && fact_shape(ctx, t, &f)) {
    note_occurrence(w, &f);
    return;
  }
  if (n->kind == SMT_K_VAR) {
    smt_map_put(&w->used, t, 1);
    return;
  }
  unsigned child = POL_POS | POL_NEG;
  if (n->kind == SMT_K_AND || n->kind == SMT_K_OR) {
    child = pol;
  } else if (n->kind == SMT_K_NOT) {
    child = ((pol & POL_POS) ? POL_NEG : 0u) | ((pol & POL_NEG) ? POL_POS : 0u);
  }
  for (unsigned i = 0; i < n->nargs; i++) {
    walk_push(w, smt_arg(ctx, t, i), child);
  }
}

static void walk_formula(Walk *w, SmtTerm root) {
  walk_push(w, root, POL_POS);
  while (w->stack.count) {
    unsigned pol = w->stack.items[--w->stack.count];
    SmtTerm t = w->stack.items[--w->stack.count];
    walk_node(w, t, pol);
  }
}

static int fact_loose(const Fact *f, const SmtMap *used) {
  return f->kind == FACT_NONZERO ? 0 : !smt_map_get(used, f->p) ||
         (f->kind == FACT_APART && !smt_map_get(used, f->q));
}

static void keep_around(SmtLayout *l, const Fact *f, const SmtMap *used,
                        SmtMap *seen) {
  if (l->dropped_count == l->dropped_cap) {
    l->dropped_cap = l->dropped_cap ? l->dropped_cap * 2u : 64u;
    l->dropped = realloc(l->dropped, l->dropped_cap * sizeof(Fact));
  }
  l->dropped[l->dropped_count++] = *f;
  SmtTerm bases[2] = {f->p, f->kind == FACT_APART ? f->q : 0};
  for (unsigned k = 0; k < 2u; k++) {
    if (bases[k] && !smt_map_get(used, bases[k]) &&
        !smt_map_get(seen, bases[k])) {
      smt_map_put(seen, bases[k], 1);
      vec_add(&l->loose, bases[k]);
    }
  }
}

SmtTerm smt_layout_prune(SmtCtx *ctx, SmtLayout *l, SmtTerm lowered,
                         SmtTerm extra) {
  Walk w;
  memset(&w, 0, sizeof(w));
  w.ctx = ctx;
  w.layout = l;
  smt_map_init(&w.used);
  smt_map_init(&w.nonzero);
  for (int i = 0; i < 3; i++) {
    smt_map_init(&w.seen[i]);
  }
  TermVec conj = {NULL, 0, 0};
  collect_conjuncts(ctx, lowered, &conj);
  for (uint32_t i = 0; i < conj.count; i++) {
    Fact f;
    if (nonzero_shape(ctx, conj.items[i], &f)) {
      smt_map_put(&w.nonzero, f.p, 1);
    }
  }
  walk_formula(&w, smt_and(ctx, lowered, extra));
  SmtMap seen;
  smt_map_init(&seen);
  for (uint32_t i = 0; i < w.occ_count; i++) {
    if (fact_loose(&w.occ[i], &w.used)) {
      keep_around(l, &w.occ[i], &w.used, &seen);
    }
  }
  SmtTerm core = lowered;
  if (l->loose.count) {
    core = ctx->bool_true;
    for (uint32_t i = conj.count; i-- > 0;) {
      Fact f;
      if (!fact_shape(ctx, conj.items[i], &f) || !fact_loose(&f, &w.used)) {
        core = smt_and(ctx, conj.items[i], core);
      }
    }
  }
  free(conj.items);
  smt_map_free(&seen);
  smt_map_free(&w.used);
  smt_map_free(&w.nonzero);
  for (int i = 0; i < 3; i++) {
    smt_map_free(&w.seen[i]);
  }
  free(w.occ);
  free(w.stack.items);
  return core;
}

int smt_layout_pruned(const SmtLayout *l) { return l && l->loose.count; }

typedef struct {
  uint64_t lo;
  uint64_t hi;
} Interval;

static int interval_compare(const void *a, const void *b) {
  const Interval *x = a, *y = b;
  return x->lo < y->lo ? -1 : x->lo > y->lo;
}

static void extent_of(const SmtLayout *l, SmtTerm v, uint64_t *lo,
                      uint64_t *hi) {
  int any = 0;
  *lo = 0;
  *hi = 0;
  for (uint32_t i = 0; i < l->dropped_count; i++) {
    const Fact *f = &l->dropped[i];
    for (unsigned side = 0; side < 2u; side++) {
      SmtTerm b = side ? f->q : f->p;
      uint64_t a = side ? f->q_lo : f->p_lo, z = side ? f->q_hi : f->p_hi;
      if (b != v || (side && f->kind != FACT_APART)) {
        continue;
      }
      *lo = any && *lo < a ? *lo : a;
      *hi = any && *hi > z ? *hi : z;
      any = 1;
    }
  }
}

static uint64_t value_of(SmtEval *e, SmtTerm v) {
  SmtBits bits;
  smt_bits_zero(&bits);
  smt_eval(e, v, &bits);
  return bits.w[0];
}

static int is_loose(const SmtLayout *l, SmtTerm v) {
  for (uint32_t i = 0; i < l->loose.count; i++) {
    if (l->loose.items[i] == v) {
      return 1;
    }
  }
  return 0;
}

static void add_interval(Interval **iv, uint32_t *n, uint32_t *cap,
                         uint64_t lo, uint64_t hi) {
  if (*n + 2u > *cap) {
    *cap = *cap ? *cap * 2u : 64u;
    *iv = realloc(*iv, *cap * sizeof(Interval));
  }
  if (hi < lo) {
    (*iv)[(*n)++] = (Interval){lo, UINT64_MAX};
    lo = 0;
  }
  (*iv)[(*n)++] = (Interval){lo, hi};
}

static void largest_gap(Interval *iv, uint32_t n, uint64_t *start,
                        uint64_t *end) {
  qsort(iv, n, sizeof(Interval), interval_compare);
  uint64_t reach = iv[0].hi;
  *start = 0;
  *end = 0;
  for (uint32_t i = 1; i <= n; i++) {
    uint64_t next = i < n ? iv[i].lo : UINT64_MAX;
    if (reach != UINT64_MAX && next > reach + 1u &&
        next - reach - 1u > *end - *start) {
      *start = reach + 1u;
      *end = i < n ? next - 1u : UINT64_MAX;
    }
    if (i < n && iv[i].hi > reach) {
      reach = iv[i].hi;
    }
  }
}

void smt_layout_place(SmtCtx *ctx, const SmtLayout *l, SmtModel *model) {
  if (!l || !l->loose.count) {
    return;
  }
  Interval *iv = NULL;
  uint32_t n = 0, cap = 0;
  add_interval(&iv, &n, &cap, 0, LAYOUT_LOW);
  SmtEval e;
  smt_eval_init(&e, ctx, model);
  for (uint32_t i = 0; i < l->dropped_count; i++) {
    const Fact *f = &l->dropped[i];
    if (f->kind != FACT_APART) {
      continue;
    }
    for (unsigned side = 0; side < 2u; side++) {
      SmtTerm b = side ? f->q : f->p;
      if (is_loose(l, b)) {
        continue;
      }
      uint64_t v = value_of(&e, b);
      add_interval(&iv, &n, &cap, v + (side ? f->q_lo : f->p_lo),
                   v + (side ? f->q_hi : f->p_hi));
    }
  }
  smt_eval_free(&e);
  uint64_t start, end;
  largest_gap(iv, n, &start, &end);
  free(iv);
  uint64_t cursor = (start + LAYOUT_GUARD + 15u) & ~(uint64_t)15u;
  for (uint32_t i = 0; i < l->loose.count; i++) {
    uint64_t lo, hi;
    extent_of(l, l->loose.items[i], &lo, &hi);
    uint64_t length = hi - lo + 1u;
    if (cursor < start || cursor > end || end - cursor < length) {
      return;
    }
    SmtBits bits;
    smt_bits_from_u64(&bits, cursor - lo, 64);
    smt_model_set(model, l->loose.items[i], &bits);
    cursor = (cursor + length + LAYOUT_GUARD + 15u) & ~(uint64_t)15u;
  }
}

void smt_layout_free(SmtLayout *l) {
  if (!l) {
    return;
  }
  free(l->spans);
  free(l->aparts);
  free(l->dropped);
  free(l->loose.items);
  smt_map_free(&l->span_head);
  smt_pair_free(&l->apart_head);
  free(l);
}
