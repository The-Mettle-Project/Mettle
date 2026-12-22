#include "smt_blast.h"
#include "smt_stamp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

SMT_SOURCE_STAMP(solver);

typedef struct {
  SmtTerm array;
  SmtTerm index;
  SmtTerm value;
} ReadEntry;

typedef struct {
  SmtFunc func;
  uint32_t args;
  SmtTerm value;
  uint32_t next;
} AppEntry;

#define READ_EXPANSION_LIMIT 400000u
#define PROPAGATIONS_PER_CONFLICT 20000u
#define INPUT_DECISION_CONFLICTS 50u

typedef struct {
  SmtCtx *ctx;
  SmtMap memo;
  SmtLayout *layout;
  SmtPairMap read_memo;
  SmtPairMap app_index;
  uint32_t expansions;
  ReadEntry *reads;
  uint32_t read_count;
  uint32_t read_cap;
  AppEntry *apps;
  uint32_t app_count;
  uint32_t app_cap;
  SmtTerm *app_args;
  uint32_t app_arg_count;
  uint32_t app_arg_cap;
  int abstracted;
  int failed;
  const char *why;
} Lower;

struct SmtSolver {
  SmtCtx *ctx;
  SmtTerm *asserts;
  uint32_t count;
  uint32_t cap;
  int certify;
  int normalize;
  uint64_t conflict_limit;
  const char *reason;
  SmtModel model;
  int has_model;
  SmtStats stats;
  SmtResult last;
};

static uint64_t solver_propagation_limit(const SmtSolver *s);
static int circuit_too_large(SmtSolver *s, SmtTerm whole);
static uint64_t eager_budget(SmtCtx *ctx, SmtTerm lowered);

static void lower_fail(Lower *l, const char *why) {
  if (!l->failed) {
    l->failed = 1;
    l->why = why;
  }
}

static SmtTerm lower(Lower *l, SmtTerm t);

static SmtTerm lower_read_once(Lower *l, SmtTerm array, SmtTerm index);

static SmtTerm abandoned_read(Lower *l, SmtTerm array) {
  SmtCtx *ctx = l->ctx;
  SmtSort element = ctx->sorts[ctx->nodes[array].sort].b;
  if (smt_sort_is_bv(ctx, element)) {
    return smt_bv_u64(ctx, ctx->sorts[element].width, 0);
  }
  return ctx->bool_false;
}

static SmtTerm lower_read(Lower *l, SmtTerm array, SmtTerm index) {
  SmtTerm known = smt_pair_get(&l->read_memo, array, index);
  if (known) {
    return known;
  }
  if (l->failed) {
    return abandoned_read(l, array);
  }
  if (++l->expansions > READ_EXPANSION_LIMIT) {
    lower_fail(l, "the reads through array updates expand past the solver's "
                  "size limit");
    return abandoned_read(l, array);
  }
  SmtTerm out = lower_read_once(l, array, index);
  if (!l->failed) {
    smt_pair_put(&l->read_memo, array, index, out);
  }
  return out;
}

static SmtTerm lower_read_once(Lower *l, SmtTerm array, SmtTerm index) {
  SmtCtx *ctx = l->ctx;
  const SmtNode *n = &ctx->nodes[array];
  switch (n->kind) {
  case SMT_K_STORE: {
    SmtTerm j = lower(l, smt_arg(ctx, array, 1));
    if (smt_offsets_differ(ctx, index, j) || smt_layout_apart(ctx, l->layout, index, j)) {
      return lower_read(l, smt_arg(ctx, array, 0), index);
    }
    SmtTerm v = lower(l, smt_arg(ctx, array, 2));
    SmtTerm hit = smt_eq(ctx, index, j);
    if (hit == ctx->bool_true) {
      return v;
    }
    SmtTerm rest = lower_read(l, smt_arg(ctx, array, 0), index);
    return smt_ite(ctx, hit, v, rest);
  }
  case SMT_K_ITE: {
    SmtTerm c = lower(l, smt_arg(ctx, array, 0));
    SmtTerm x = lower_read(l, smt_arg(ctx, array, 1), index);
    SmtTerm y = lower_read(l, smt_arg(ctx, array, 2), index);
    return smt_ite(ctx, c, x, y);
  }
  case SMT_K_VAR: {
    SmtSort elem = ctx->sorts[n->sort].b;
    if (smt_sort_is_array(ctx, elem)) {
      lower_fail(l, "nested arrays are not supported");
      return ctx->bool_false;
    }
    if (l->read_count == l->read_cap) {
      l->read_cap = l->read_cap ? l->read_cap * 2u : 64u;
      l->reads = realloc(l->reads, l->read_cap * sizeof(ReadEntry));
    }
    ReadEntry *e = &l->reads[l->read_count++];
    e->array = array;
    e->index = index;
    e->value = smt_fresh(ctx, "read", elem);
    return e->value;
  }
  default:
    lower_fail(l, "array term of this kind is not supported");
    return ctx->bool_false;
  }
}

static SmtTerm lower_apply(Lower *l, SmtTerm t) {
  SmtCtx *ctx = l->ctx;
  SmtTerm args[64];
  unsigned na = ctx->nodes[t].nargs;
  SmtFunc func = ctx->nodes[t].p0;
  SmtSort sort = ctx->nodes[t].sort;
  if (na > 64u) {
    lower_fail(l, "function arity above 64");
    return ctx->bool_false;
  }
  if (smt_sort_is_array(ctx, sort)) {
    lower_fail(l, "array-valued functions are not supported");
    return ctx->bool_false;
  }
  uint64_t h = 0x9E3779B97F4A7C15ULL;
  for (unsigned i = 0; i < na; i++) {
    args[i] = lower(l, smt_arg(ctx, t, i));
    h = (h ^ args[i]) * 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 31;
  }
  uint32_t bucket = (uint32_t)(h ^ (h >> 32)) | 1u;
  uint32_t head = smt_pair_get(&l->app_index, func, bucket);
  for (uint32_t i = head; i; i = l->apps[i - 1u].next) {
    AppEntry *e = &l->apps[i - 1u];
    if (e->func == func &&
        memcmp(&l->app_args[e->args], args, na * sizeof(SmtTerm)) == 0) {
      return e->value;
    }
  }
  if (l->app_count == l->app_cap) {
    l->app_cap = l->app_cap ? l->app_cap * 2u : 64u;
    l->apps = realloc(l->apps, l->app_cap * sizeof(AppEntry));
  }
  if (l->app_arg_count + na > l->app_arg_cap) {
    while (l->app_arg_count + na > l->app_arg_cap) {
      l->app_arg_cap = l->app_arg_cap ? l->app_arg_cap * 2u : 256u;
    }
    l->app_args = realloc(l->app_args, l->app_arg_cap * sizeof(SmtTerm));
  }
  AppEntry *e = &l->apps[l->app_count++];
  e->func = func;
  e->args = l->app_arg_count;
  memcpy(&l->app_args[l->app_arg_count], args, na * sizeof(SmtTerm));
  l->app_arg_count += na;
  e->value = smt_fresh(ctx, smt_func_name(ctx, func), sort);
  e->next = head;
  smt_pair_put(&l->app_index, func, bucket, l->app_count);
  return e->value;
}

static SmtTerm lower(Lower *l, SmtTerm t) {
  SmtCtx *ctx = l->ctx;
  const SmtNode *n = &ctx->nodes[t];
  if (n->nargs == 0) {
    return t;
  }
  SmtTerm cached = smt_map_get(&l->memo, t);
  if (cached) {
    return cached;
  }
  SmtTerm out;
  switch (n->kind) {
  case SMT_K_SELECT: {
    SmtTerm index = lower(l, smt_arg(ctx, t, 1));
    out = lower_read(l, smt_arg(ctx, t, 0), index);
    break;
  }
  case SMT_K_STORE:
    out = t;
    break;
  case SMT_K_APPLY:
    out = lower_apply(l, t);
    break;
  case SMT_K_FORALL:
  case SMT_K_EXISTS:
    l->abstracted = 1;
    out = smt_fresh(ctx, "quant", ctx->sort_bool);
    break;
  default: {
    if (smt_sort_is_array(ctx, n->sort)) {
      out = t;
      break;
    }
    if (n->kind == SMT_K_EQ &&
        smt_sort_is_array(ctx, ctx->nodes[smt_arg(ctx, t, 0)].sort)) {
      lower_fail(l, "equality between arrays is not supported");
      out = ctx->bool_false;
      break;
    }
    SmtTerm args[4];
    int changed = 0;
    SmtKind kind = (SmtKind)n->kind;
    unsigned nargs = n->nargs < 4u ? n->nargs : 4u;
    uint32_t p0 = n->p0, p1 = n->p1;
    for (unsigned i = 0; i < nargs; i++) {
      SmtTerm a = smt_arg(ctx, t, i);
      args[i] = lower(l, a);
      changed |= args[i] != a;
    }
    if (!changed) {
      out = t;
    } else if (kind == SMT_K_EXTRACT) {
      out = smt_extract(ctx, args[0], p0, p1);
    } else if (kind == SMT_K_ZEXT) {
      out = smt_zext(ctx, args[0], p0);
    } else if (kind == SMT_K_SEXT) {
      out = smt_sext(ctx, args[0], p0);
    } else {
      out = smt_mk(ctx, kind, nargs, args);
    }
    break;
  }
  }
  smt_map_put(&l->memo, t, out);
  return out;
}

static int needs_lowering_rec(SmtCtx *ctx, SmtTerm t, uint32_t stamp) {
  if (smt_mark_test_set(ctx, t, stamp)) {
    return 0;
  }
  const SmtNode *n = &ctx->nodes[t];
  if (n->kind == SMT_K_SELECT || n->kind == SMT_K_APPLY ||
      n->kind == SMT_K_FORALL || n->kind == SMT_K_EXISTS ||
      n->kind == SMT_K_STORE) {
    return 1;
  }
  for (unsigned i = 0; i < n->nargs; i++) {
    if (needs_lowering_rec(ctx, smt_arg(ctx, t, i), stamp)) {
      return 1;
    }
  }
  return 0;
}

SmtSolver *smt_solver_new(SmtCtx *ctx) {
  SmtSolver *s = calloc(1, sizeof(SmtSolver));
  s->ctx = ctx;
  s->certify = 1;
  s->normalize = 1;
  smt_model_init(&s->model);
  return s;
}

void smt_solver_set_normalize(SmtSolver *s, int enabled) {
  s->normalize = enabled;
}

void smt_solver_free(SmtSolver *s) {
  if (!s) {
    return;
  }
  smt_model_free(&s->model);
  free(s->asserts);
  free(s);
}

void smt_solver_assert(SmtSolver *s, SmtTerm f) {
  if (s->count == s->cap) {
    s->cap = s->cap ? s->cap * 2u : 16u;
    s->asserts = realloc(s->asserts, s->cap * sizeof(SmtTerm));
  }
  s->asserts[s->count++] = f;
}

void smt_solver_set_certify(SmtSolver *s, int enabled) {
  s->certify = enabled;
}

void smt_solver_set_conflict_limit(SmtSolver *s, uint64_t limit) {
  s->conflict_limit = limit;
}

const char *smt_solver_reason(const SmtSolver *s) { return s->reason; }

void smt_solver_stats(const SmtSolver *s, SmtStats *stats) {
  *stats = s->stats;
}

typedef struct {
  SmtTerm *vars;
  SmtTerm *values;
  uint32_t count;
  uint32_t cap;
} Substitutions;

typedef struct {
  SmtTerm *items;
  uint32_t count;
  uint32_t cap;
} ConjList;

static void conj_push(ConjList *c, SmtTerm t) {
  if (c->count == c->cap) {
    c->cap = c->cap ? c->cap * 2u : 256u;
    c->items = realloc(c->items, c->cap * sizeof(SmtTerm));
  }
  c->items[c->count++] = t;
}

static void collect_conjuncts(SmtCtx *ctx, SmtTerm t, ConjList *out) {
  size_t room = 64;
  size_t depth = 0;
  uint32_t stamp = smt_mark_begin(ctx);
  SmtTerm *stack = malloc(room * sizeof(SmtTerm));
  out->count = 0;
  stack[depth++] = t;
  while (depth) {
    t = stack[--depth];
    if (smt_mark_test_set(ctx, t, stamp)) {
      continue;
    }
    if (depth + 2 > room) {
      room *= 2;
      stack = realloc(stack, room * sizeof(SmtTerm));
    }
    if (ctx->nodes[t].kind == SMT_K_AND) {
      stack[depth++] = smt_arg(ctx, t, 1);
      stack[depth++] = smt_arg(ctx, t, 0);
    } else if (ctx->nodes[t].kind == SMT_K_NOT &&
               ctx->nodes[smt_arg(ctx, t, 0)].kind == SMT_K_OR) {
      SmtTerm inner = smt_arg(ctx, t, 0);
      SmtTerm left = smt_not(ctx, smt_arg(ctx, inner, 0));
      SmtTerm right = smt_not(ctx, smt_arg(ctx, inner, 1));
      stack[depth++] = right;
      stack[depth++] = left;
    } else {
      conj_push(out, t);
    }
  }
  free(stack);
}

static int bound_pair(SmtCtx *ctx, SmtTerm c, int *is_signed, SmtTerm *lo,
                      SmtTerm *hi) {
  const SmtNode *n = &ctx->nodes[c];
  if (n->kind == SMT_K_BVULE || n->kind == SMT_K_BVSLE) {
    *is_signed = n->kind == SMT_K_BVSLE;
    *lo = smt_arg(ctx, c, 0);
    *hi = smt_arg(ctx, c, 1);
    return 1;
  }
  if (n->kind == SMT_K_NOT) {
    SmtTerm inner = smt_arg(ctx, c, 0);
    const SmtNode *m = &ctx->nodes[inner];
    if (m->kind == SMT_K_BVULT || m->kind == SMT_K_BVSLT) {
      *is_signed = m->kind == SMT_K_BVSLT;
      *lo = smt_arg(ctx, inner, 1);
      *hi = smt_arg(ctx, inner, 0);
      return 1;
    }
  }
  return 0;
}

static SmtTerm derive_equalities(SmtCtx *ctx, SmtTerm formula,
                                 const ConjList *conj) {
  SmtPairMap seen[2];
  SmtMap present;
  memset(seen, 0, sizeof(seen));
  smt_map_init(&present);
  for (uint32_t i = 0; i < conj->count; i++) {
    smt_map_put(&present, conj->items[i], 1u);
  }
  SmtTerm out = formula;
  for (uint32_t i = 0; i < conj->count; i++) {
    int si;
    SmtTerm lo, hi;
    if (!bound_pair(ctx, conj->items[i], &si, &lo, &hi)) {
      continue;
    }
    if (smt_pair_get(&seen[si], hi, lo)) {
      SmtTerm eq = smt_eq(ctx, hi, lo);
      if (!smt_map_get(&present, eq)) {
        smt_map_put(&present, eq, 1u);
        out = smt_and(ctx, out, eq);
      }
    }
    smt_pair_put(&seen[si], lo, hi, 1u);
  }
  smt_pair_free(&seen[0]);
  smt_pair_free(&seen[1]);
  smt_map_free(&present);
  return out;
}

typedef struct {
  SmtMap chosen;
  SmtMap state;
  SmtTerm *stack;
  size_t cap;
} Batch;

static int batch_reaches_chosen(SmtCtx *ctx, Batch *b, SmtTerm root) {
  size_t depth = 0;
  b->stack[depth++] = root;
  while (depth) {
    SmtTerm t = b->stack[depth - 1u];
    if (smt_map_get(&b->state, t)) {
      depth--;
      continue;
    }
    const SmtNode *n = &ctx->nodes[t];
    int ready = 1;
    for (unsigned i = 0; i < n->nargs; i++) {
      SmtTerm a = smt_arg(ctx, t, i);
      if (!smt_map_get(&b->state, a)) {
        if (depth == b->cap) {
          b->cap *= 2u;
          b->stack = realloc(b->stack, b->cap * sizeof(SmtTerm));
        }
        b->stack[depth++] = a;
        ready = 0;
      }
    }
    if (!ready) {
      continue;
    }
    int hit = n->kind == SMT_K_VAR && smt_map_get(&b->chosen, t);
    for (unsigned i = 0; i < n->nargs && !hit; i++) {
      hit = smt_map_get(&b->state, smt_arg(ctx, t, i)) == 2u;
    }
    smt_map_put(&b->state, t, hit ? 2u : 1u);
    depth--;
  }
  return smt_map_get(&b->state, root) == 2u;
}

static int batch_take(SmtCtx *ctx, Batch *b, SmtTerm var, SmtTerm value) {
  if (smt_map_get(&b->chosen, var) || smt_map_get(&b->state, var) ||
      batch_reaches_chosen(ctx, b, value)) {
    return 0;
  }
  smt_map_put(&b->chosen, var, 1u);
  return 1;
}

static SmtTerm eliminate_equalities(SmtCtx *ctx, SmtTerm formula,
                                    Substitutions *subs) {
  ConjList list = {NULL, 0, 0};
  SmtTerm *vars = NULL, *values = NULL;
  uint32_t room = 0;
  Batch batch;
  batch.cap = 256u;
  batch.stack = malloc(batch.cap * sizeof(SmtTerm));
  for (int round = 0; round < 64; round++) {
    collect_conjuncts(ctx, formula, &list);
    SmtTerm derived = derive_equalities(ctx, formula, &list);
    if (derived != formula) {
      formula = derived;
      collect_conjuncts(ctx, formula, &list);
    }
    const SmtTerm *conj = list.items;
    uint32_t n = list.count;
    if (room < n) {
      room = n;
      vars = realloc(vars, room * sizeof(SmtTerm));
      values = realloc(values, room * sizeof(SmtTerm));
    }
    uint32_t m = 0;
    smt_map_init(&batch.chosen);
    smt_map_init(&batch.state);
    for (int pass = 0; pass < 2; pass++) {
      for (uint32_t i = 0; i < n; i++) {
        SmtTerm c = conj[i], var = 0, value = 0;
        const SmtNode *node = &ctx->nodes[c];
        if (node->kind == SMT_K_VAR) {
          var = c;
          value = ctx->bool_true;
        } else if (node->kind == SMT_K_NOT &&
                   ctx->nodes[smt_arg(ctx, c, 0)].kind == SMT_K_VAR) {
          var = smt_arg(ctx, c, 0);
          value = ctx->bool_false;
        } else if (node->kind == SMT_K_EQ) {
          SmtTerm a = smt_arg(ctx, c, 0), b = smt_arg(ctx, c, 1);
          if (smt_sort_is_array(ctx, ctx->nodes[a].sort)) {
            continue;
          }
          if (ctx->nodes[a].kind == SMT_K_VAR &&
              !smt_term_contains(ctx, b, a)) {
            var = a;
            value = b;
          } else if (ctx->nodes[b].kind == SMT_K_VAR &&
                     !smt_term_contains(ctx, a, b)) {
            var = b;
            value = a;
          }
        }
        if (!var) {
          continue;
        }
        int constant = ctx->nodes[value].nargs == 0 &&
                       ctx->nodes[value].kind != SMT_K_VAR;
        if (constant != (pass == 0)) {
          continue;
        }
        if (batch_take(ctx, &batch, var, value)) {
          vars[m] = var;
          values[m++] = value;
        }
      }
    }
    smt_map_free(&batch.chosen);
    smt_map_free(&batch.state);
    if (!m) {
      break;
    }
    for (uint32_t k = 0; k < m; k++) {
      if (subs->count == subs->cap) {
        subs->cap = subs->cap ? subs->cap * 2u : 16u;
        subs->vars = realloc(subs->vars, subs->cap * sizeof(SmtTerm));
        subs->values = realloc(subs->values, subs->cap * sizeof(SmtTerm));
      }
      subs->vars[subs->count] = vars[k];
      subs->values[subs->count] = values[k];
      subs->count++;
    }
    formula = smt_subst(ctx, formula, m, vars, values);
  }
  free(batch.stack);
  free(list.items);
  free(vars);
  free(values);
  return formula;
}

static void build_model(SmtSolver *s, Blaster *b, SatSolver *sat, Lower *l,
                        const Substitutions *subs, const SmtLayout *place) {
  SmtCtx *ctx = s->ctx;
  smt_model_free(&s->model);
  smt_model_init(&s->model);
  for (uint32_t k = 0; k < b->input_count; k++) {
    SmtTerm t = b->inputs[k];
    uint32_t at = blast_offset(b, t);
    unsigned w = smt_sort_is_bv(ctx, ctx->nodes[t].sort)
                     ? ctx->sorts[ctx->nodes[t].sort].width
                     : 1u;
    SmtBits v;
    smt_bits_zero(&v);
    for (unsigned i = 0; i < w; i++) {
      SatLit lit = b->pool[at + i];
      int bit = sat_value(sat, SAT_VAR(lit)) ^ (int)SAT_SIGN(lit);
      if (bit) {
        smt_bits_set(&v, i, 1);
      }
    }
    smt_model_set(&s->model, t, &v);
  }
  smt_layout_place(ctx, place, &s->model);
  for (uint32_t i = subs->count; i-- > 0;) {
    SmtEval sub;
    smt_eval_init(&sub, ctx, &s->model);
    SmtBits v;
    smt_bits_zero(&v);
    smt_eval(&sub, subs->values[i], &v);
    smt_eval_free(&sub);
    smt_model_set(&s->model, subs->vars[i], &v);
  }
  SmtEval e;
  smt_eval_init(&e, ctx, &s->model);
  for (uint32_t i = 0; i < l->read_count; i++) {
    SmtBits idx, val;
    smt_eval(&e, l->reads[i].index, &idx);
    smt_eval(&e, l->reads[i].value, &val);
    smt_model_array_put(smt_model_array(&s->model, l->reads[i].array), &idx,
                        &val);
  }
  for (uint32_t i = 0; i < l->app_count; i++) {
    AppEntry *a = &l->apps[i];
    unsigned na = smt_func_arity(ctx, a->func);
    SmtBits args[64], val;
    for (unsigned k = 0; k < na; k++) {
      smt_eval(&e, l->app_args[a->args + k], &args[k]);
    }
    smt_eval(&e, a->value, &val);
    smt_model_func_put(smt_model_func(&s->model, a->func), na, args, &val);
  }
  smt_eval_free(&e);
  s->has_model = 1;
}

static int validate_model(SmtSolver *s) {
  SmtEval e;
  smt_eval_init(&e, s->ctx, &s->model);
  int ok = 1;
  for (uint32_t i = 0; i < s->count && ok; i++) {
    SmtBits v;
    if (!smt_eval(&e, s->asserts[i], &v) || !(v.w[0] & 1u)) {
      ok = 0;
    }
  }
  smt_eval_free(&e);
  return ok;
}

static SmtResult refutation_result(SmtSolver *s, SatSolver *sat) {
  if (!s->certify) {
    return SMT_UNSAT;
  }
  uint64_t checked = 0;
  int ok = sat_refutation_checked(sat, &checked);
  s->stats.lemmas_checked = checked;
  if (!ok) {
    s->reason = "internal error: the refutation failed proof checking";
    return SMT_UNKNOWN;
  }
  return SMT_UNSAT;
}

static SmtResult model_result(SmtSolver *s, Lower *l, int *rejected) {
  if (l->abstracted) {
    s->reason = "the formula holds quantifiers, which the solver treats as "
                "opaque atoms";
    return SMT_UNKNOWN;
  }
  if (!validate_model(s)) {
    s->reason = "internal error: the model does not satisfy the assertions";
    s->has_model = 0;
    *rejected = 1;
    return SMT_UNKNOWN;
  }
  return SMT_SAT;
}

static void note_sat_stats(SmtSolver *s, SatSolver *sat) {
  SatStats ss;
  sat_get_stats(sat, &ss);
  s->stats.variables = sat_var_count(sat);
  s->stats.clauses = ss.original_clauses;
  s->stats.conflicts = ss.conflicts;
  s->stats.decisions = ss.decisions;
  s->stats.propagations = ss.propagations;
  s->stats.restarts = ss.restarts;
}

static int fact_atom(const SmtCtx *ctx, SmtTerm t) {
  switch ((SmtKind)ctx->nodes[t].kind) {
  case SMT_K_EQ:
  case SMT_K_BVULT:
  case SMT_K_BVULE:
  case SMT_K_BVSLT:
  case SMT_K_BVSLE:
    return 1;
  default:
    return 0;
  }
}

static int replace_opaque(const SmtCtx *ctx, SmtTerm t) {
  SmtKind k = (SmtKind)ctx->nodes[t].kind;
  return k == SMT_K_APPLY || k == SMT_K_FORALL || k == SMT_K_EXISTS ||
         ctx->nodes[t].nargs > 3u;
}

static SmtTerm replace_known(const SmtCtx *ctx, const SmtMap *done,
                             SmtTerm t) {
  if (ctx->nodes[t].nargs == 0) {
    return t;
  }
  return smt_map_get(done, t);
}

static SmtTerm replace_node(SmtCtx *ctx, const SmtMap *done, SmtTerm t) {
  const SmtNode *n = &ctx->nodes[t];
  SmtKind k = (SmtKind)n->kind;
  unsigned nargs = n->nargs;
  uint32_t p0 = n->p0, p1 = n->p1;
  SmtTerm args[3];
  int changed = 0;
  for (unsigned i = 0; i < nargs; i++) {
    SmtTerm a = smt_arg(ctx, t, i);
    args[i] = replace_known(ctx, done, a);
    changed |= args[i] != a;
  }
  if (!changed) {
    return t;
  }
  if (k == SMT_K_EXTRACT) {
    return smt_extract(ctx, args[0], p0, p1);
  }
  if (k == SMT_K_ZEXT) {
    return smt_zext(ctx, args[0], p0);
  }
  if (k == SMT_K_SEXT) {
    return smt_sext(ctx, args[0], p0);
  }
  return smt_mk(ctx, k, nargs, args);
}

static SmtTerm replace_terms(SmtCtx *ctx, SmtTerm root, const SmtMap *facts) {
  SmtMap done;
  smt_map_init(&done);
  size_t depth = 0, cap = 256u;
  SmtTerm *stack = malloc(cap * sizeof(SmtTerm));
  stack[depth++] = root;
  while (depth) {
    SmtTerm t = stack[depth - 1u];
    if (replace_known(ctx, &done, t)) {
      depth--;
      continue;
    }
    SmtTerm fixed = smt_map_get(facts, t);
    if (fixed || replace_opaque(ctx, t)) {
      smt_map_put(&done, t, fixed ? fixed : t);
      depth--;
      continue;
    }
    int ready = 1;
    for (unsigned i = ctx->nodes[t].nargs; i-- > 0;) {
      SmtTerm a = smt_arg(ctx, t, i);
      if (!replace_known(ctx, &done, a)) {
        if (depth == cap) {
          cap *= 2u;
          stack = realloc(stack, cap * sizeof(SmtTerm));
        }
        stack[depth++] = a;
        ready = 0;
      }
    }
    if (ready) {
      smt_map_put(&done, t, replace_node(ctx, &done, t));
      depth--;
    }
  }
  free(stack);
  SmtTerm out = replace_known(ctx, &done, root);
  smt_map_free(&done);
  return out;
}

static SmtTerm propagate_facts(SmtCtx *ctx, SmtTerm formula) {
  ConjList list = {NULL, 0, 0};
  collect_conjuncts(ctx, formula, &list);
  SmtTerm *conj = list.items;
  uint32_t n = list.count;
  SmtMap facts;
  smt_map_init(&facts);
  uint32_t kept = 0;
  for (uint32_t i = 0; i < n; i++) {
    SmtTerm c = conj[i];
    if (ctx->nodes[c].kind == SMT_K_NOT && fact_atom(ctx, smt_arg(ctx, c, 0))) {
      smt_map_put(&facts, smt_arg(ctx, c, 0), ctx->bool_false);
      conj[kept++] = c;
    } else if (fact_atom(ctx, c)) {
      smt_map_put(&facts, c, ctx->bool_true);
      conj[kept++] = c;
    }
  }
  if (!kept) {
    smt_map_free(&facts);
    free(list.items);
    return formula;
  }
  SmtTerm out = replace_terms(ctx, formula, &facts);
  smt_map_free(&facts);
  for (uint32_t i = 0; i < kept; i++) {
    out = smt_and(ctx, out, conj[i]);
  }
  free(list.items);
  return out;
}

static SmtTerm simplify_rounds(SmtSolver *s, SmtTerm whole,
                               Substitutions *subs) {
  SmtCtx *ctx = s->ctx;
  whole = propagate_facts(ctx, eliminate_equalities(ctx, whole, subs));
  for (unsigned round = 0; s->normalize && round < 4u; round++) {
    SmtTerm normal = smt_normalize(ctx, whole);
    uint64_t plain_size = smt_circuit_size(ctx, whole);
    uint64_t normal_size = smt_circuit_size(ctx, normal);
    if (normal == whole || normal_size > plain_size + plain_size / 2u + 4096u) {
      break;
    }
    uint32_t before = subs->count;
    SmtTerm eliminated = eliminate_equalities(ctx, normal, subs);
    whole = propagate_facts(ctx, eliminated);
    if (subs->count == before &&
        (whole == eliminated || normal_size >= plain_size)) {
      break;
    }
  }
  return whole;
}

typedef struct {
  uint32_t *items;
  uint32_t count;
  uint32_t cap;
} VarList;

static void var_list_push(VarList *l, uint32_t v) {
  if (l->count == l->cap) {
    uint32_t cap = l->cap ? l->cap + l->cap / 2u : 256u;
    uint32_t *items = realloc(l->items, cap * sizeof(uint32_t));
    if (!items) {
      return;
    }
    l->items = items;
    l->cap = cap;
  }
  l->items[l->count++] = v;
}

static unsigned term_width(const SmtCtx *ctx, SmtTerm t) {
  return smt_sort_is_bv(ctx, ctx->nodes[t].sort)
             ? ctx->sorts[ctx->nodes[t].sort].width
             : 1u;
}

static void decide_inputs(Blaster *b, SmtTerm whole) {
  SmtCtx *ctx = b->ctx;
  VarList vars = {NULL, 0, 0};
  VarList work = {NULL, 0, 0};
  uint32_t stamp = smt_mark_begin(ctx);
  var_list_push(&vars, SAT_VAR(b->lit_true));
  var_list_push(&work, whole);
  while (work.count) {
    SmtTerm t = work.items[--work.count];
    if (smt_mark_test_set(ctx, t, stamp)) {
      continue;
    }
    if (ctx->nodes[t].kind == SMT_K_VAR) {
      uint32_t at = blast_offset(b, t);
      if (at != BLAST_NONE) {
        unsigned w = term_width(ctx, t);
        for (unsigned i = 0; i < w; i++) {
          var_list_push(&vars, SAT_VAR(b->pool[at + i]));
        }
      }
      continue;
    }
    for (unsigned i = 0; i < ctx->nodes[t].nargs; i++) {
      var_list_push(&work, smt_arg(ctx, t, i));
    }
  }
  if (vars.items) {
    sat_set_scope(b->sat, vars.items, vars.count);
  }
  free(vars.items);
  free(work.items);
}

static unsigned entry_inputs(const Lower *l, uint32_t entry, SmtTerm *out) {
  if (entry < l->read_count) {
    out[0] = l->reads[entry].index;
    return 1;
  }
  const AppEntry *a = &l->apps[entry - l->read_count];
  unsigned na = smt_func_arity(l->ctx, a->func);
  memcpy(out, &l->app_args[a->args], na * sizeof(SmtTerm));
  return na;
}

static uint64_t entry_owner(const Lower *l, uint32_t entry) {
  return entry < l->read_count
             ? ((uint64_t)l->reads[entry].array << 1)
             : ((uint64_t)l->apps[entry - l->read_count].func << 1) | 1u;
}

static SmtTerm entry_value(const Lower *l, uint32_t entry) {
  return entry < l->read_count ? l->reads[entry].value
                               : l->apps[entry - l->read_count].value;
}

static SmtTerm congruence_lemma(const Lower *l, uint32_t a, uint32_t b) {
  SmtCtx *ctx = l->ctx;
  SmtTerm x[64], y[64];
  unsigned n = entry_inputs(l, a, x);
  entry_inputs(l, b, y);
  SmtTerm same = ctx->bool_true;
  for (unsigned k = 0; k < n; k++) {
    same = smt_and(ctx, same, smt_eq(ctx, x[k], y[k]));
  }
  return smt_implies(ctx, same,
                     smt_eq(ctx, entry_value(l, a), entry_value(l, b)));
}

static int entries_apart(const Lower *l, uint32_t a, uint32_t b) {
  SmtCtx *ctx = l->ctx;
  if (entry_owner(l, a) != entry_owner(l, b)) {
    return 1;
  }
  SmtTerm x[64], y[64];
  unsigned n = entry_inputs(l, a, x);
  entry_inputs(l, b, y);
  if (a < l->read_count) {
    return smt_offsets_differ(ctx, x[0], y[0]) ||
           smt_layout_apart(ctx, l->layout, x[0], y[0]);
  }
  for (unsigned k = 0; k < n; k++) {
    if (x[k] == y[k]) {
      continue;
    }
    if ((ctx->nodes[x[k]].kind == SMT_K_CONST &&
         ctx->nodes[y[k]].kind == SMT_K_CONST) ||
        smt_offsets_differ(ctx, x[k], y[k]) ||
        smt_layout_apart(ctx, l->layout, x[k], y[k])) {
      return 1;
    }
  }
  return 0;
}

static uint64_t entry_width(const Lower *l, uint32_t entry) {
  SmtCtx *ctx = l->ctx;
  SmtTerm in[64];
  unsigned n = entry_inputs(l, entry, in);
  uint64_t w = smt_sort_width(ctx, ctx->nodes[entry_value(l, entry)].sort);
  for (unsigned k = 0; k < n; k++) {
    w += smt_sort_width(ctx, ctx->nodes[in[k]].sort);
  }
  return w;
}

typedef struct {
  uint64_t owner;
  uint32_t entry;
} OwnedEntry;

static int owned_entry_order(const void *x, const void *y) {
  const OwnedEntry *a = x, *b = y;
  if (a->owner != b->owner) {
    return a->owner < b->owner ? -1 : 1;
  }
  return a->entry < b->entry ? -1 : a->entry > b->entry;
}

static SmtTerm eager_congruences(const Lower *l, uint64_t budget) {
  SmtCtx *ctx = l->ctx;
  uint32_t n = l->read_count + l->app_count;
  OwnedEntry *sorted = malloc((n ? n : 1u) * sizeof(OwnedEntry));
  uint32_t *at = malloc((n ? n : 1u) * sizeof(uint32_t));
  for (uint32_t a = 0; a < n; a++) {
    sorted[a].owner = entry_owner(l, a);
    sorted[a].entry = a;
  }
  qsort(sorted, n, sizeof(OwnedEntry), owned_entry_order);
  for (uint32_t k = 0; k < n; k++) {
    at[sorted[k].entry] = k;
  }
  uint64_t cost = 0;
  for (uint32_t a = 0; a < n && cost <= budget; a++) {
    for (uint32_t k = at[a] + 1u;
         k < n && sorted[k].owner == sorted[at[a]].owner && cost <= budget;
         k++) {
      if (!entries_apart(l, a, sorted[k].entry)) {
        cost += 2u * entry_width(l, a);
      }
    }
  }
  SmtTerm out = 0;
  if (cost <= budget) {
    out = ctx->bool_true;
    for (uint32_t a = 0; a < n; a++) {
      for (uint32_t k = at[a] + 1u;
           k < n && sorted[k].owner == sorted[at[a]].owner; k++) {
        if (!entries_apart(l, a, sorted[k].entry)) {
          out = smt_and(ctx, out, congruence_lemma(l, a, sorted[k].entry));
        }
      }
    }
  }
  free(sorted);
  free(at);
  return out;
}

static SmtResult solve_lowered(SmtSolver *s, Lower *l, SmtTerm whole,
                               const SmtLayout *place, double t0,
                               int *rejected) {
  SmtResult result = SMT_UNKNOWN;
  Substitutions subs = {NULL, NULL, 0, 0};
  SatSolver *sat = sat_new();
  if (s->certify) {
    sat_enable_proof(sat);
  }
  Blaster b;
  blast_init(&b, s->ctx, sat);
  whole = simplify_rounds(s, whole, &subs);
  if (circuit_too_large(s, whole)) {
    b.failed = 1;
    b.fail_reason = smt_size_reason();
  } else {
    blast_assert(&b, whole);
  }
  double t1 = smt_now_seconds();
  s->stats.blast_seconds = t1 - t0;
  s->stats.gates = b.gate_count;
  blast_done(&b);
  if (b.failed) {
    s->reason = b.fail_reason;
  } else {
    sat_set_propagation_limit(sat, solver_propagation_limit(s));
    decide_inputs(&b, whole);
    sat_set_scope_until(sat, INPUT_DECISION_CONFLICTS);
    int r = sat_solve(sat, s->conflict_limit);
    double t2 = smt_now_seconds();
    s->stats.sat_seconds = t2 - t1;
    note_sat_stats(s, sat);
    if (r == SAT_RESULT_SAT) {
      build_model(s, &b, sat, l, &subs, place);
      result = model_result(s, l, rejected);
    } else if (r == SAT_RESULT_UNSAT) {
      result = refutation_result(s, sat);
      s->stats.check_seconds = smt_now_seconds() - t2;
    } else {
      s->reason = sat_propagation_limit_reached(sat)
                      ? "propagation limit reached"
                      : "conflict limit reached";
    }
  }
  blast_free(&b);
  sat_free(sat);
  free(subs.vars);
  free(subs.values);
  return result;
}

SmtResult smt_solver_check(SmtSolver *s) {
  SmtCtx *ctx = s->ctx;
  s->reason = NULL;
  s->has_model = 0;
  memset(&s->stats, 0, sizeof(s->stats));
  double t0 = smt_now_seconds();
  const char *ctx_error;
  if (smt_ctx_error(ctx, &ctx_error)) {
    s->reason = ctx_error;
    return s->last = SMT_UNKNOWN;
  }
  SmtTerm formula = ctx->bool_true;
  for (uint32_t i = 0; i < s->count; i++) {
    formula = smt_and(ctx, formula, s->asserts[i]);
  }
  Lower l;
  memset(&l, 0, sizeof(l));
  l.ctx = ctx;
  smt_map_init(&l.memo);
  uint32_t stamp = smt_mark_begin(ctx);
  SmtTerm lowered = formula;
  SmtTerm constraints = ctx->bool_true;
  if (needs_lowering_rec(ctx, formula, stamp)) {
    l.layout = smt_layout_build(ctx, formula);
    lowered = lower(&l, formula);
    constraints = eager_congruences(&l, eager_budget(ctx, lowered));
  }
  SmtResult result = SMT_UNKNOWN;
  int rejected = 0;
  if (l.failed) {
    s->reason = l.why;
  } else if (!constraints) {
    s->reason = smt_size_reason();
  } else {
    SmtTerm core =
        l.layout ? smt_layout_prune(ctx, l.layout, lowered, constraints) : 0;
    if (smt_layout_pruned(l.layout)) {
      result = solve_lowered(s, &l, smt_and(ctx, core, constraints), l.layout,
                             t0, &rejected);
    }
    if (!smt_layout_pruned(l.layout) || rejected) {
      s->reason = NULL;
      result = solve_lowered(s, &l, smt_and(ctx, lowered, constraints), NULL,
                             t0, &rejected);
    }
  }
  s->stats.terms = ctx->node_count;
  s->stats.reads_expanded = l.expansions;
  smt_map_free(&l.memo);
  smt_layout_free(l.layout);
  smt_pair_free(&l.read_memo);
  smt_pair_free(&l.app_index);
  free(l.reads);
  free(l.apps);
  free(l.app_args);
  return s->last = result;
}

int smt_solver_value(SmtSolver *s, SmtTerm t, uint64_t *words) {
  if (!s->has_model) {
    return 0;
  }
  SmtEval e;
  smt_eval_init(&e, s->ctx, &s->model);
  SmtBits v;
  int ok = smt_eval(&e, t, &v);
  smt_eval_free(&e);
  if (ok) {
    memcpy(words, v.w, sizeof(v.w));
  }
  return ok;
}

int smt_solver_values(SmtSolver *s, unsigned n, const SmtTerm *terms,
                      uint64_t *low_words, unsigned char *known) {
  if (!s->has_model) {
    return 0;
  }
  SmtEval e;
  smt_eval_init(&e, s->ctx, &s->model);
  for (unsigned i = 0; i < n; i++) {
    SmtBits v;
    known[i] = (unsigned char)smt_eval(&e, terms[i], &v);
    low_words[i] = known[i] ? v.w[0] : 0;
  }
  smt_eval_free(&e);
  return 1;
}

void smt_solver_print_model(SmtSolver *s, FILE *out) {
  SmtCtx *ctx = s->ctx;
  if (!s->has_model) {
    return;
  }
  SmtTerm vars[512];
  unsigned total = 0;
  for (uint32_t i = 0; i < s->count; i++) {
    SmtTerm found[512];
    unsigned n = smt_term_free_vars(ctx, s->asserts[i], found, 512);
    for (unsigned k = 0; k < n && k < 512u; k++) {
      int dup = 0;
      for (unsigned j = 0; j < total && !dup; j++) {
        dup = vars[j] == found[k];
      }
      if (!dup && total < 512u) {
        vars[total++] = found[k];
      }
    }
  }
  fputs("(\n", out);
  for (unsigned i = 0; i < total; i++) {
    SmtTerm v = vars[i];
    SmtSort sort = ctx->nodes[v].sort;
    fprintf(out, "  (define-fun %s () ", smt_term_name(ctx, v));
    smt_sort_print(ctx, sort, out);
    fputc(' ', out);
    if (smt_sort_is_array(ctx, sort)) {
      SmtArrayModel *a = smt_model_array(&s->model, v);
      unsigned iw = ctx->sorts[ctx->sorts[sort].a].width;
      unsigned ew = ctx->sorts[ctx->sorts[sort].b].width;
      for (uint32_t k = 0; k < a->count; k++) {
        fputs("(store ", out);
      }
      fputs("((as const ", out);
      smt_sort_print(ctx, sort, out);
      fputs(") ", out);
      SmtBits zero;
      smt_bits_zero(&zero);
      smt_bits_print_hex(&zero, ew, out);
      fputc(')', out);
      for (uint32_t k = 0; k < a->count; k++) {
        fputc(' ', out);
        smt_bits_print_hex(&a->entries[k].index, iw, out);
        fputc(' ', out);
        smt_bits_print_hex(&a->entries[k].value, ew, out);
        fputc(')', out);
      }
    } else {
      uint64_t w[SMT_WORDS];
      smt_solver_value(s, v, w);
      if (smt_sort_is_bool(ctx, sort)) {
        fputs(w[0] ? "true" : "false", out);
      } else {
        SmtBits bits;
        memcpy(bits.w, w, sizeof(bits.w));
        smt_bits_print_hex(&bits, ctx->sorts[sort].width, out);
      }
    }
    fputs(")\n", out);
  }
  fputs(")\n", out);
}

static uint64_t g_propagation_cap;

void smt_set_propagation_cap(uint64_t cap) { g_propagation_cap = cap; }

static int circuit_too_large(SmtSolver *s, SmtTerm whole) {
  return g_propagation_cap &&
         smt_circuit_size(s->ctx, whole) > g_propagation_cap / 4u;
}

static uint64_t eager_budget(SmtCtx *ctx, SmtTerm lowered) {
  if (!g_propagation_cap) {
    return UINT64_MAX;
  }
  uint64_t size = smt_circuit_size(ctx, lowered);
  return size < g_propagation_cap / 4u ? g_propagation_cap / 4u - size : 0;
}

static uint64_t solver_propagation_limit(const SmtSolver *s) {
  uint64_t limit = s->conflict_limit * PROPAGATIONS_PER_CONFLICT;
  return g_propagation_cap && (!limit || limit > g_propagation_cap)
             ? g_propagation_cap
             : limit;
}

const char *smt_size_reason(void) {
  return "the formula is larger than this effort allows";
}

static int undecided_reason(const char *reason) {
  return reason && (strcmp(reason, "conflict limit reached") == 0 ||
                    strcmp(reason, "propagation limit reached") == 0 ||
                    strcmp(reason, smt_size_reason()) == 0);
}

static int undecided_by_effort(const SmtSolver *s) {
  return undecided_reason(s->reason);
}

typedef struct {
  SmtTerm term;
  SmtTerm whole;
  Substitutions substitutions;
  SmtMap resolved;
  int blasted;
  int usable;
} SessionBase;

struct SmtSession {
  SmtSolver *solver;
  SatSolver *sat;
  Blaster blaster;
  SessionBase base;
};

static void session_start(SmtSession *x) {
  x->sat = sat_new();
  sat_set_preprocess(x->sat, 0);
  sat_set_lazy_collect(x->sat, 1);
  sat_set_scope_until(x->sat, INPUT_DECISION_CONFLICTS);
  blast_init(&x->blaster, x->solver->ctx, x->sat);
}

SmtSession *smt_session_new(SmtCtx *ctx, uint64_t conflict_limit) {
  SmtSession *x = calloc(1, sizeof(SmtSession));
  if (!x) {
    return NULL;
  }
  x->solver = smt_solver_new(ctx);
  smt_solver_set_conflict_limit(x->solver, conflict_limit);
  session_start(x);
  return x;
}

static void session_restart(SmtSession *x) {
  blast_free(&x->blaster);
  sat_free(x->sat);
  session_start(x);
  x->base.blasted = 0;
}

static void base_clear(SessionBase *base) {
  free(base->substitutions.vars);
  free(base->substitutions.values);
  if (base->term) {
    smt_map_free(&base->resolved);
  }

  memset(base, 0, sizeof(*base));
}

void smt_session_free(SmtSession *x) {
  if (!x) {
    return;
  }

  base_clear(&x->base);
  blast_free(&x->blaster);
  sat_free(x->sat);
  smt_solver_free(x->solver);
  free(x);
}

SmtSolver *smt_session_solver(SmtSession *x) { return x->solver; }

static int session_model(SmtSession *x, SmtTerm goal,
                         const Substitutions *subs) {
  SmtSolver *s = x->solver;
  SmtCtx *ctx = s->ctx;
  Blaster *b = &x->blaster;
  smt_model_free(&s->model);
  smt_model_init(&s->model);
  SmtTerm *vars = NULL;
  unsigned count = 0;
  for (unsigned cap = 64;; cap = count) {
    free(vars);
    vars = malloc(cap * sizeof(SmtTerm));
    count = vars ? smt_term_free_vars(ctx, goal, vars, cap) : 0;
    if (!vars || count <= cap) {
      break;
    }
  }
  for (unsigned k = 0; k < count; k++) {
    SmtTerm t = vars[k];
    uint32_t at = blast_offset(b, t);
    if (at == BLAST_NONE) {
      continue;
    }
    unsigned w = term_width(ctx, t);
    SmtBits v;
    smt_bits_zero(&v);
    for (unsigned i = 0; i < w; i++) {
      SatLit lit = b->pool[at + i];
      if (sat_value(x->sat, SAT_VAR(lit)) ^ (int)SAT_SIGN(lit)) {
        smt_bits_set(&v, i, 1);
      }
    }
    smt_model_set(&s->model, t, &v);
  }
  free(vars);
  for (uint32_t i = subs->count; i-- > 0;) {
    SmtEval sub;
    smt_eval_init(&sub, ctx, &s->model);
    SmtBits v;
    smt_bits_zero(&v);
    smt_eval(&sub, subs->values[i], &v);
    smt_eval_free(&sub);
    smt_model_set(&s->model, subs->vars[i], &v);
  }
  SmtEval e;
  smt_eval_init(&e, ctx, &s->model);
  SmtBits v;
  int ok = smt_eval(&e, goal, &v) && (v.w[0] & 1u);
  smt_eval_free(&e);
  s->has_model = ok;
  return ok;
}

SmtResult smt_session_prove(SmtSession *x, SmtTerm formula) {
  SmtSolver *s = x->solver;
  SmtCtx *ctx = s->ctx;
  s->has_model = 0;
  if (smt_ctx_error(ctx, NULL)) {
    return SMT_UNKNOWN;
  }
  SmtTerm goal = smt_not(ctx, formula);
  if (needs_lowering_rec(ctx, goal, smt_mark_begin(ctx))) {
    return SMT_UNKNOWN;
  }
  Substitutions subs = {NULL, NULL, 0, 0};
  SmtTerm whole = simplify_rounds(s, goal, &subs);
  if (circuit_too_large(s, whole)) {
    free(subs.vars);
    free(subs.values);
    return SMT_UNKNOWN;
  }
  if (x->blaster.failed || sat_is_unsat(x->sat) ||
      (g_propagation_cap && x->blaster.gate_count > g_propagation_cap / 4u)) {
    session_restart(x);
  }
  blast_term(&x->blaster, whole);
  if (x->blaster.failed) {
    free(subs.vars);
    free(subs.values);
    return SMT_UNKNOWN;
  }
  SatLit root = blast_bits(&x->blaster, whole)[0];
  SatLit act = SAT_LIT(sat_new_var(x->sat), 0);
  SatLit clause[2] = {act ^ 1u, root};
  sat_add_clause(x->sat, clause, 2);
  sat_set_propagation_limit(x->sat, solver_propagation_limit(s));
  decide_inputs(&x->blaster, whole);
  int r = sat_solve_assuming(x->sat, &act, 1, s->conflict_limit);
  sat_set_scope(x->sat, NULL, 0);
  SmtResult result = SMT_UNKNOWN;
  if (r == SAT_RESULT_SAT && session_model(x, goal, &subs)) {
    result = SMT_SAT;
  } else if (r == SAT_RESULT_UNSAT) {
    result = SMT_UNSAT;
  }
  free(subs.vars);
  free(subs.values);
  sat_backtrack_root(x->sat);
  SatLit off = act ^ 1u;
  sat_add_clause(x->sat, &off, 1);
  return result;
}

static SmtTerm resolve_term(SmtCtx *ctx, SmtMap *resolved, SmtTerm term) {
  SmtTerm known = smt_map_get(resolved, term);
  if (known) {
    return known;
  }

  unsigned count = ctx->nodes[term].nargs;
  if (!count) {
    return term;
  }

  SmtTerm small_arguments[4];
  SmtTerm *arguments = count <= 4u ? small_arguments : malloc(count * sizeof(SmtTerm));
  int changed = 0;
  for (unsigned index = 0; index < count; index++) {
    SmtTerm argument = smt_arg(ctx, term, index);
    arguments[index] = resolve_term(ctx, resolved, argument);
    changed |= arguments[index] != argument;
  }

  SmtTerm rebuilt = changed ? smt_term_rebuild(ctx, term, arguments) : term;
  if (arguments != small_arguments) {
    free(arguments);
  }

  smt_map_put(resolved, term, rebuilt);
  return rebuilt;
}

static void base_prepare(SmtSession *session, SmtTerm term) {
  SessionBase *base = &session->base;
  SmtSolver *solver = session->solver;
  SmtCtx *ctx = solver->ctx;

  base_clear(base);
  base->term = term;
  smt_map_init(&base->resolved);
  if (needs_lowering_rec(ctx, term, smt_mark_begin(ctx))) {
    return;
  }

  base->whole = simplify_rounds(solver, term, &base->substitutions);
  for (uint32_t index = base->substitutions.count; index-- > 0;) {
    SmtTerm value = resolve_term(ctx, &base->resolved, base->substitutions.values[index]);
    smt_map_put(&base->resolved, base->substitutions.vars[index], value);
  }

  base->usable = !circuit_too_large(solver, base->whole);
}

static int base_blast(SmtSession *session) {
  SessionBase *base = &session->base;
  if (base->blasted) {
    return 1;
  }

  blast_term(&session->blaster, base->whole);
  if (session->blaster.failed) {
    return 0;
  }

  SatLit root = blast_bits(&session->blaster, base->whole)[0];
  sat_add_clause(session->sat, &root, 1);
  base->blasted = 1;
  return 1;
}

static int base_ready(SmtSession *session, SmtTerm base, SmtTerm part) {
  SmtCtx *ctx = session->solver->ctx;
  if (session->base.term != base) {
    if (session->base.term) {
      session_restart(session);
    }

    base_prepare(session, base);
  }

  return session->base.usable && !needs_lowering_rec(ctx, part, smt_mark_begin(ctx));
}

SmtResult smt_session_settle_within(SmtSession *session, SmtTerm base, SmtTerm part) {
  SmtCtx *ctx = session->solver->ctx;
  if (smt_ctx_error(ctx, NULL)) {
    return SMT_UNKNOWN;
  }

  if (!base_ready(session, base, part)) {
    SmtSolver *witness = NULL;
    SmtResult result = smt_interval_decide(ctx, smt_and(ctx, part, base), 1, &witness);
    smt_solver_free(witness);
    return result;
  }

  SmtTerm local = resolve_term(ctx, &session->base.resolved, part);
  SmtModel model;
  smt_model_init(&model);
  SmtResult result = smt_interval_check(ctx, smt_and(ctx, session->base.whole, local), 1, &model);
  smt_model_free(&model);
  return result;
}

SmtResult smt_session_prove_within(SmtSession *session, SmtTerm base, SmtTerm part) {
  SmtSolver *solver = session->solver;
  SmtCtx *ctx = solver->ctx;

  solver->has_model = 0;
  if (smt_ctx_error(ctx, NULL)) {
    return SMT_UNKNOWN;
  }

  SmtTerm goal = smt_and(ctx, part, base);
  if (!base_ready(session, base, part)) {
    return smt_session_prove(session, smt_not(ctx, goal));
  }

  SmtTerm local = resolve_term(ctx, &session->base.resolved, part);
  SmtTerm whole = smt_and(ctx, session->base.whole, local);
  if (circuit_too_large(solver, whole)) {
    return SMT_UNKNOWN;
  }

  if (session->blaster.failed ||
      (g_propagation_cap && session->blaster.gate_count > g_propagation_cap / 4u)) {
    session_restart(session);
  }

  if (!base_blast(session)) {
    return SMT_UNKNOWN;
  }

  if (sat_is_unsat(session->sat)) {
    return SMT_UNSAT;
  }

  blast_term(&session->blaster, local);
  if (session->blaster.failed) {
    return SMT_UNKNOWN;
  }

  SatLit root = blast_bits(&session->blaster, local)[0];
  SatLit activation = SAT_LIT(sat_new_var(session->sat), 0);
  SatLit clause[2] = {activation ^ 1u, root};
  sat_add_clause(session->sat, clause, 2);
  sat_set_propagation_limit(session->sat, solver_propagation_limit(solver));
  decide_inputs(&session->blaster, whole);
  int status = sat_solve_assuming(session->sat, &activation, 1, solver->conflict_limit);
  sat_set_scope(session->sat, NULL, 0);
  SmtResult result = SMT_UNKNOWN;
  if (status == SAT_RESULT_SAT && session_model(session, goal, &session->base.substitutions)) {
    result = SMT_SAT;
  } else if (status == SAT_RESULT_UNSAT) {
    result = SMT_UNSAT;
  }

  sat_backtrack_root(session->sat);
  SatLit deactivation = activation ^ 1u;
  sat_add_clause(session->sat, &deactivation, 1);
  return result;
}

SmtResult smt_interval_decide(SmtCtx *ctx, SmtTerm formula, int refute, SmtSolver **witness) {
  SmtSolver *solver = witness ? smt_solver_new(ctx) : NULL;
  if (witness && !solver) {
    return SMT_UNKNOWN;
  }

  SmtResult result = smt_interval_check(ctx, formula, refute, solver ? &solver->model : NULL);
  if (result == SMT_SAT) {
    solver->has_model = 1;
    solver->last = SMT_SAT;
    *witness = solver;
    return result;
  }

  smt_solver_free(solver);
  return result;
}

SmtResult smt_prove(SmtCtx *ctx, SmtTerm formula, int certify,
                    uint64_t conflict_limit, SmtSolver **keep) {
  SmtSolver *s = smt_solver_new(ctx);
  smt_solver_set_certify(s, certify);
  smt_solver_set_conflict_limit(s, conflict_limit);
  smt_solver_assert(s, smt_not(ctx, formula));
  SmtCacheKey key, undecided, satisfied;
  int cacheable = certify && smt_cache_active() && !smt_ctx_error(ctx, NULL) &&
                  smt_cache_key(ctx, formula, &key);
  int verdicts = cacheable && smt_cache_active() > 1;
  if (cacheable) {
    smt_cache_undecided_key(&key, conflict_limit, g_propagation_cap,
                            &undecided);
    smt_cache_undecided_key(&key, 0, UINT64_MAX, &satisfied);
  }
  SmtResult r;
  if (cacheable && smt_cache_known(&key)) {
    s->stats.cached = 1;
    r = s->last = SMT_UNSAT;
  } else if (cacheable && smt_cache_known(&undecided)) {
    s->stats.cached = 1;
    s->reason = "conflict limit reached";
    r = s->last = SMT_UNKNOWN;
  } else if (verdicts && smt_cache_known(&satisfied)) {
    s->stats.cached = 1;
    r = s->last = SMT_SAT;
  } else {
    r = smt_solver_check(s);
    if (r == SMT_UNSAT && cacheable) {
      smt_cache_add(&key);
    } else if (r == SMT_UNKNOWN && cacheable && undecided_by_effort(s)) {
      smt_cache_add(&undecided);
    } else if (r == SMT_SAT && cacheable) {
      smt_cache_add(&satisfied);
    }
  }
  if (keep) {
    *keep = s;
  } else {
    smt_solver_free(s);
  }
  return r;
}
