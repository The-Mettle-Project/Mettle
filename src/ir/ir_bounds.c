#include "../common.h"
#include "ir_bounds_internal.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BOUNDS_CONFLICTS 2000u
#define BOUNDS_SESSION_CONFLICTS 100u
#define BOUNDS_ORDINARY (1ll << 40)

static const char *const BOUNDS_EXITS[] = {
    "exit",       "_exit",        "abort",       "ExitProcess",
    "quick_exit", "_Exit",        "longjmp",     "TerminateProcess",
    "ExitThread", "pthread_exit", "mettle_exit", "__fastfail",
    "exit_group", "thread_exit",  "proc_exit",   "RaiseException"};


static const uint64_t BOUNDS_POOL[] = {
    0, 1, 2, 3, 4, 7, 8, 15, 16, 17, 31, 32, 63, 64, 255, 256, 1000, 4096,
    (uint64_t)-1, (uint64_t)-2, 1ull << 20, 5, 9, 100};

#define BOUNDS_ATTEMPTS 24u

typedef struct {
  const char *file;
  size_t line;
  const char *text;
  int bounds;
} BoundsReported;

typedef struct {
  IRBoundsFinding finding;
  const char *file;
  size_t line;
} BoundsHeld;

typedef struct {
  const IRProgram *program;
  BoundsSummaries summaries;
  IRBoundsReport report;
  void *context;
  BoundsReported *reported;
  size_t reported_count;
  BoundsHeld *held;
  size_t held_count;
  IRBoundsProofs *proofs;
} Bounds;

typedef struct {
  int hold;
  IRBoundsFinding finding;
  SourceLocation at;
  const char *text;
  int bounds;
} BoundsAction;

typedef struct {
  size_t function;
  size_t order;
  BoundsAction *actions;
  size_t action_count;
  SmtCtx *stage;
  BoundsSummary summary;
  int encoded;
} BoundsWork;

typedef struct {
  SmtTerm *items;
  size_t count;
  size_t cap;
} Terms;

typedef struct {
  SmtTerm *vars;
  uint64_t *values;
  size_t count;
} BoundsModel;

#define BOUNDS_MODELS 8u

typedef struct {
  int built;
  BoundsModel models[BOUNDS_MODELS];
  size_t model_count;
  SmtSession *session;
  SmtSession *within;
  SmtTerm facts;
  Terms items;
  SmtTerm **vars;
  unsigned *nvars;
  SmtTerm *guard;
  uint32_t *taken;
  uint32_t stamp;
  BoundsTermMap head;
  size_t *link_next;
  size_t *link_item;
  size_t link_count;
  size_t link_cap;
  BoundsTermMap body;
} FactIndex;

typedef struct {
  Bounds *bounds;
  BoundsWork *work;
  SmtCtx *summary_ctx;
  FactIndex *fact_index;
  BoundsFunction *f;
  SmtCtx *ctx;
  SmtTerm ordinary;
  const BoundsSite *site;
  SmtTerm fault;
  Terms passes;
  Terms loops;
  Terms asked;
  Terms safe;
  int chain_exact;
  SmtTerm entry;
  SmtSolver *model;
  uint64_t index;
  uint64_t extent;
  uint64_t length;
  BoundsTermMap verdicts;
} Query;

int bounds_exits_process(const char *name) {
  for (size_t i = 0; i < sizeof(BOUNDS_EXITS) / sizeof(BOUNDS_EXITS[0]); i++) {
    if (strcmp(name, BOUNDS_EXITS[i]) == 0) {
      return 1;
    }
  }
  return 0;
}

int bounds_is_trap(const char *name) {
  return strncmp(name, "mettle_crash_", 13) == 0;
}

BoundsSummary *bounds_summary_of(BoundsSummaries *all, const char *name) {
  size_t at = mettle_fnv1a_hash(name) & (all->bucket_count - 1u);
  while (all->buckets[at]) {
    size_t i = all->buckets[at] - 1u;
    if (strcmp(all->program->functions[i]->name, name) == 0) {
      return &all->items[i];
    }
    at = (at + 1u) & (all->bucket_count - 1u);
  }
  return NULL;
}

static size_t map_slot(SmtTerm key, size_t cap) {
  uint64_t h = (uint64_t)key * 0x9e3779b97f4a7c15ull;
  return (size_t)(h >> 32) & (cap - 1u);
}

void bounds_map_put(BoundsTermMap *map, SmtTerm from, SmtTerm to) {
  if ((map->count + 1u) * 2u > map->cap) {
    size_t cap = map->cap ? map->cap * 2u : 32u;
    SmtTerm *keys = calloc(cap, sizeof(SmtTerm));
    SmtTerm *values = calloc(cap, sizeof(SmtTerm));
    for (size_t i = 0; i < map->cap; i++) {
      if (map->from[i]) {
        size_t at = map_slot(map->from[i], cap);
        while (keys[at]) {
          at = (at + 1u) & (cap - 1u);
        }
        keys[at] = map->from[i];
        values[at] = map->to[i];
      }
    }
    free(map->from);
    free(map->to);
    map->from = keys;
    map->to = values;
    map->cap = cap;
  }
  size_t at = map_slot(from, map->cap);
  while (map->from[at] && map->from[at] != from) {
    at = (at + 1u) & (map->cap - 1u);
  }
  map->count += map->from[at] == 0;
  map->from[at] = from;
  map->to[at] = to;
}

static SmtTerm map_get(const BoundsTermMap *map, SmtTerm from) {
  size_t at = map->cap ? map_slot(from, map->cap) : 0;
  while (map->cap && map->from[at]) {
    if (map->from[at] == from) {
      return map->to[at];
    }
    at = (at + 1u) & (map->cap - 1u);
  }
  return 0;
}

int bounds_map_has(const BoundsTermMap *map, SmtTerm from) {
  size_t at = map->cap ? map_slot(from, map->cap) : 0;
  while (map->cap && map->from[at]) {
    if (map->from[at] == from) {
      return 1;
    }
    at = (at + 1u) & (map->cap - 1u);
  }
  return 0;
}

void bounds_map_free(BoundsTermMap *map) {
  free(map->from);
  free(map->to);
  memset(map, 0, sizeof(*map));
}

static SmtTerm copy_leaf(SmtCtx *from, SmtCtx *to, SmtTerm t) {
  SmtSort sort = smt_term_sort(from, t);
  uint64_t words[4] = {0};
  switch (smt_term_kind(from, t)) {
  case SMT_K_TRUE:
    return smt_true(to);
  case SMT_K_FALSE:
    return smt_false(to);
  case SMT_K_CONST:
    smt_term_const_words(from, t, words);
    return smt_bv_words(to, smt_sort_width(from, sort), words);
  default:
    return smt_var(to, smt_term_name(from, t),
                   smt_sort_is_bool(from, sort)
                       ? smt_bool_sort(to)
                       : smt_bv_sort(to, smt_sort_width(from, sort)));
  }
}

static SmtTerm copy_node(SmtCtx *from, SmtCtx *to, SmtTerm t,
                         const SmtTerm *args) {
  uint32_t p0 = smt_term_param(from, t, 0), p1 = smt_term_param(from, t, 1);
  SmtKind kind = smt_term_kind(from, t);
  switch (kind) {
  case SMT_K_EXTRACT:
    return smt_extract(to, args[0], p0, p1);
  case SMT_K_ZEXT:
    return smt_zext(to, args[0], p0);
  case SMT_K_SEXT:
    return smt_sext(to, args[0], p0);
  default:
    return smt_mk(to, kind, smt_term_nargs(from, t), args);
  }
}

static void push(Terms *t, SmtTerm item) {
  if (t->count == t->cap) {
    t->cap = t->cap ? t->cap * 2u : 32u;
    t->items = realloc(t->items, t->cap * sizeof(SmtTerm));
  }
  t->items[t->count++] = item;
}

static int holds(const Terms *t, SmtTerm item) {
  for (size_t i = 0; i < t->count; i++) {
    if (t->items[i] == item) {
      return 1;
    }
  }
  return 0;
}

static void drop(Terms *t) {
  free(t->items);
  memset(t, 0, sizeof(*t));
}

typedef struct {
  SmtTerm *slots;
  size_t cap;
  size_t count;
} TermSet;

static int term_set_add(TermSet *s, SmtTerm t) {
  if ((s->count + 1u) * 2u > s->cap) {
    size_t cap = s->cap ? s->cap * 2u : 64u;
    SmtTerm *slots = calloc(cap, sizeof(SmtTerm));
    for (size_t i = 0; i < s->cap; i++) {
      if (s->slots[i]) {
        size_t h = (s->slots[i] * 2654435761u) & (cap - 1u);
        while (slots[h]) {
          h = (h + 1u) & (cap - 1u);
        }
        slots[h] = s->slots[i];
      }
    }
    free(s->slots);
    s->slots = slots;
    s->cap = cap;
  }
  size_t h = ((t + 1u) * 2654435761u) & (s->cap - 1u);
  while (s->slots[h] && s->slots[h] != t + 1u) {
    h = (h + 1u) & (s->cap - 1u);
  }
  if (s->slots[h]) {
    return 0;
  }
  s->slots[h] = t + 1u;
  s->count++;
  return 1;
}

static void value_vars(SmtCtx *ctx, SmtTerm root, Terms *out) {
  TermSet seen = {0};
  Terms work = {0};
  push(&work, root);
  while (work.count) {
    SmtTerm t = work.items[--work.count];
    if (!term_set_add(&seen, t)) {
      continue;
    }
    SmtKind kind = smt_term_kind(ctx, t);
    if (kind == SMT_K_VAR) {
      push(out, t);
      continue;
    }
    for (unsigned i = kind == SMT_K_ITE ? 1u : 0u; i < smt_term_nargs(ctx, t);
         i++) {
      push(&work, smt_term_arg(ctx, t, i));
    }
  }
  drop(&work);
  free(seen.slots);
}

SmtTerm bounds_copy_term(SmtCtx *from, SmtCtx *to, SmtTerm t,
                         BoundsTermMap *map) {
  Terms work = {0}, args = {0};
  push(&work, t);
  while (work.count) {
    SmtTerm at = work.items[work.count - 1u];
    unsigned n = smt_term_nargs(from, at);
    size_t before = work.count;
    if (map_get(map, at)) {
      work.count--;
      continue;
    }
    for (unsigned i = 0; i < n; i++) {
      SmtTerm arg = smt_term_arg(from, at, i);
      if (!map_get(map, arg)) {
        push(&work, arg);
      }
    }
    if (work.count != before) {
      continue;
    }
    args.count = 0;
    for (unsigned i = 0; i < n; i++) {
      push(&args, map_get(map, smt_term_arg(from, at, i)));
    }
    bounds_map_put(map, at,
                   n ? copy_node(from, to, at, args.items)
                     : copy_leaf(from, to, at));
    work.count--;
  }
  drop(&work);
  drop(&args);
  return map_get(map, t);
}

unsigned bounds_free_vars(SmtCtx *ctx, SmtTerm t, SmtTerm **out) {
  unsigned cap = 32;
  for (;;) {
    *out = malloc(cap * sizeof(SmtTerm));
    unsigned n = smt_term_free_vars(ctx, t, *out, cap);
    if (n <= cap) {
      return n;
    }
    free(*out);
    cap = n;
  }
}

int bounds_var_is(const SmtCtx *ctx, SmtTerm t, const char *prefix) {
  const char *name = smt_term_name(ctx, t);
  return name && strncmp(name, prefix, strlen(prefix)) == 0;
}

static uint32_t bounds_prefix_class(const char *prefix) {
  if (prefix && prefix[0] >= 'a' && prefix[0] <= 'z' && prefix[1] == ':' &&
      prefix[2] == 0) {
    return 1u << (prefix[0] - 'a');
  }
  return 0;
}

int bounds_vars_within(SmtCtx *ctx, SmtTerm t, const char *a, const char *b) {
  uint32_t allowed = bounds_prefix_class(a) | bounds_prefix_class(b);
  if (allowed && (!b || bounds_prefix_class(b))) {
    uint32_t classes = smt_term_var_classes(ctx, t);
    if (!(classes & SMT_VAR_CLASS_BINDER)) {
      return (classes & ~allowed) == 0;
    }
  }
  SmtTerm *vars;
  unsigned n = bounds_free_vars(ctx, t, &vars);
  int within = 1;
  for (unsigned i = 0; i < n && within; i++) {
    within = bounds_var_is(ctx, vars[i], a) ||
             (b && bounds_var_is(ctx, vars[i], b));
  }
  free(vars);
  return within;
}

static size_t label_at(const IRFunction *f, const char *name) {
  for (size_t i = 0; name && i < f->instruction_count; i++) {
    const IRInstruction *insn = &f->instructions[i];
    if (insn->op == IR_OP_LABEL && insn->text &&
        strcmp(insn->text, name) == 0) {
      return i;
    }
  }
  return f->instruction_count;
}

static int finds_return(Bounds *b, const IRFunction *f) {
  size_t n = f->instruction_count, count = 0;
  unsigned char *seen = calloc(n + 1u, 1);
  size_t *work = malloc((2u * n + 2u) * sizeof(size_t));
  int returns = 0;
  work[count++] = 0;
  while (count && !returns) {
    size_t pc = work[--count];
    if (pc >= n || f->instructions[pc].op == IR_OP_RETURN) {
      returns = 1;
      break;
    }
    if (seen[pc]) {
      continue;
    }
    seen[pc] = 1;
    const IRInstruction *insn = &f->instructions[pc];
    if (insn->op == IR_OP_CALL && insn->text) {
      BoundsSummary *s = bounds_summary_of(&b->summaries, insn->text);
      if (bounds_is_trap(insn->text) || bounds_exits_process(insn->text) ||
          (s && s->never_returns)) {
        continue;
      }
    }
    if (insn->op == IR_OP_JUMP || insn->op == IR_OP_BRANCH_ZERO ||
        insn->op == IR_OP_BRANCH_EQ) {
      work[count++] = label_at(f, insn->text);
    }
    if (insn->op != IR_OP_JUMP) {
      work[count++] = pc + 1u;
    }
  }
  free(seen);
  free(work);
  return returns;
}

static int calls_exit(Bounds *b, const IRFunction *f) {
  for (size_t i = 0; i < f->instruction_count; i++) {
    const IRInstruction *insn = &f->instructions[i];
    if (insn->op == IR_OP_CALL_INDIRECT || insn->op == IR_OP_INLINE_ASM) {
      return 1;
    }
    if (insn->op == IR_OP_CALL && insn->text) {
      BoundsSummary *s = bounds_summary_of(&b->summaries, insn->text);
      if (bounds_exits_process(insn->text) || (s && s->may_exit)) {
        return 1;
      }
    }
  }
  return 0;
}

static void summarize_exits(Bounds *b) {
  int changed = 1;
  while (changed) {
    changed = 0;
    for (size_t i = 0; i < b->program->function_count; i++) {
      const IRFunction *f = b->program->functions[i];
      BoundsSummary *s = &b->summaries.items[i];
      if (!f || !f->instruction_count) {
        continue;
      }
      if (!s->may_exit && calls_exit(b, f)) {
        s->may_exit = changed = 1;
      }
      if (s->may_exit && !s->never_returns && !finds_return(b, f)) {
        s->never_returns = changed = 1;
      }
    }
  }
}

static int can_encode(const IRFunction *f) {
  if (!f || !f->instruction_count || f->rewrite_role || f->is_kernel ||
      f->is_device_only || f->is_naked || f->is_interrupt ||
      f->has_volatile_access) {
    return 0;
  }
  for (size_t i = 0; i < f->instruction_count; i++) {
    if (f->instructions[i].op == IR_OP_INLINE_ASM ||
        f->instructions[i].op == IR_OP_PHI) {
      return 0;
    }
  }
  return 1;
}

enum {
  VERDICT_PROVED = 1,
  VERDICT_CERTIFIED = 2,
  VERDICT_REFUTED = 4,
  VERDICT_IMPLIED = 8,
  VERDICT_NOT_IMPLIED = 16
};

static SmtTerm verdict_of(const Query *q, SmtTerm claim) {
  return map_get(&q->verdicts, claim);
}

static void note_verdict(const Query *q, SmtTerm claim, SmtTerm flag) {
  Query *w = (Query *)q;
  bounds_map_put(&w->verdicts, claim, verdict_of(q, claim) | flag);
}

static SmtSession *within_session(const Query *query) {
  FactIndex *index = query->fact_index;
  if (index && !index->within) {
    index->within = smt_session_new(query->ctx, BOUNDS_SESSION_CONFLICTS);
  }

  return index ? index->within : NULL;
}

static SmtResult ask_session(const Query *query, SmtTerm claim, SmtTerm part) {
  FactIndex *index = query->fact_index;
  if (!index) {
    return SMT_UNKNOWN;
  }

  if (part) {
    SmtSession *within = within_session(query);
    return within ? smt_session_prove_within(within, query->f->facts, part) : SMT_UNKNOWN;
  }

  if (!index->session) {
    index->session = smt_session_new(query->ctx, BOUNDS_SESSION_CONFLICTS);
  }

  if (!index->session) {
    return SMT_UNKNOWN;
  }

  return smt_session_prove(index->session, claim);
}

static SmtResult settle(
    const Query *query,
    SmtTerm goal,
    SmtTerm part,
    SmtSolver **keep,
    int certify
) {
  SmtSession *within = part && !certify && !keep ? within_session(query) : NULL;
  if (within) {
    return smt_session_settle_within(within, query->f->facts, part);
  }

  SmtSolver *witness = NULL;
  SmtResult result = smt_interval_decide(query->ctx, goal, !certify, keep ? NULL : &witness);
  smt_solver_free(witness);
  return result;
}

static SmtResult ask_part(
    const Query *query,
    SmtTerm claim,
    SmtTerm part,
    SmtSolver **keep,
    int certify
) {
  SmtTerm known = verdict_of(query, claim);
  if (known & (certify ? VERDICT_CERTIFIED : VERDICT_PROVED)) {
    return SMT_UNSAT;
  }
  if ((known & VERDICT_REFUTED) && !keep) {
    return SMT_SAT;
  }

  SmtTerm goal = smt_not(query->ctx, claim);
  SmtResult settled = settle(query, goal, part, keep, certify);
  if (settled == SMT_UNSAT) {
    note_verdict(query, claim, VERDICT_PROVED);
    if (keep) {
      *keep = NULL;
    }
    return SMT_UNSAT;
  }

  if (settled == SMT_SAT) {
    note_verdict(query, claim, VERDICT_REFUTED);
    return SMT_SAT;
  }

  if (!certify && !keep) {
    SmtResult quick = ask_session(query, claim, part);
    if (quick != SMT_UNKNOWN) {
      note_verdict(query, claim, quick == SMT_SAT ? VERDICT_REFUTED : VERDICT_PROVED);
      return quick;
    }
  }

  SmtResult result = smt_prove(query->ctx, claim, certify, BOUNDS_CONFLICTS, keep);
  if (result == SMT_UNSAT) {
    note_verdict(query, claim, certify ? VERDICT_CERTIFIED | VERDICT_PROVED : VERDICT_PROVED);
  } else if (result == SMT_SAT) {
    note_verdict(query, claim, VERDICT_REFUTED);
  }

  return result;
}

static SmtResult ask(const Query *query, SmtTerm claim, SmtSolver **keep, int certify) {
  return ask_part(query, claim, 0, keep, certify);
}

static SmtTerm out_of_bounds(SmtCtx *ctx, const BoundsSite *site) {
  if (!site->width) {
    return smt_not(ctx, smt_mk2(ctx, SMT_K_BVULT, site->index, site->extent));
  }
  SmtTerm width =
      site->length ? site->length : smt_bv_u64(ctx, 64, site->width);
  SmtTerm room = smt_mk2(ctx, SMT_K_BVSUB, site->extent, width);
  SmtTerm out = smt_not(
      ctx, smt_and(ctx, smt_mk2(ctx, SMT_K_BVULE, width, site->extent),
                   smt_mk2(ctx, SMT_K_BVULE, site->index, room)));
  if (site->length) {
    out = smt_and(ctx, out,
                  smt_not(ctx, smt_eq(ctx, width, smt_bv_u64(ctx, 64, 0))));
  }
  return out;
}

static void conjuncts(SmtCtx *ctx, SmtTerm t, Terms *out) {
  Terms work = {0};
  push(&work, t);
  while (work.count) {
    SmtTerm at = work.items[--work.count];
    SmtTerm parts = at;
    int negated = smt_term_kind(ctx, at) == SMT_K_NOT &&
                  smt_term_kind(ctx, smt_term_arg(ctx, at, 0)) == SMT_K_OR;
    if (negated) {
      parts = smt_term_arg(ctx, at, 0);
    }
    if (negated || smt_term_kind(ctx, at) == SMT_K_AND) {
      for (unsigned i = 0; i < smt_term_nargs(ctx, parts); i++) {
        SmtTerm part = smt_term_arg(ctx, parts, i);
        push(&work, negated ? smt_not(ctx, part) : part);
      }
    } else if (at != smt_true(ctx) && !holds(out, at)) {
      push(out, at);
    }
  }
  drop(&work);
}

static SmtTerm defines(SmtCtx *ctx, SmtTerm conjunct) {
  if (smt_term_kind(ctx, conjunct) != SMT_K_EQ) {
    return 0;
  }
  for (unsigned side = 0; side < 2; side++) {
    SmtTerm guard = smt_term_arg(ctx, conjunct, side);
    if (!bounds_var_is(ctx, guard, "g:")) {
      continue;
    }
    SmtTerm *inside;
    unsigned n =
        bounds_free_vars(ctx, smt_term_arg(ctx, conjunct, 1u - side), &inside);
    int fresh = 1;
    for (unsigned k = 0; k < n; k++) {
      fresh &= inside[k] != guard;
    }
    free(inside);
    if (fresh) {
      return guard;
    }
  }
  return 0;
}

static int connective(SmtCtx *ctx, SmtTerm t) {
  unsigned n = smt_term_nargs(ctx, t);
  if (!n || !smt_sort_is_bool(ctx, smt_term_sort(ctx, t))) {
    return 0;
  }
  for (unsigned i = 0; i < n; i++) {
    if (!smt_sort_is_bool(ctx, smt_term_sort(ctx, smt_term_arg(ctx, t, i)))) {
      return 0;
    }
  }
  return 1;
}

static void collect_atoms(SmtCtx *ctx, SmtTerm root, BoundsTermMap *seen,
                          Terms *atoms) {
  Terms work = {0};
  push(&work, root);
  while (work.count) {
    SmtTerm t = work.items[--work.count];
    if (map_get(seen, t)) {
      continue;
    }
    bounds_map_put(seen, t, 1);
    if (connective(ctx, t)) {
      for (unsigned i = 0; i < smt_term_nargs(ctx, t); i++) {
        push(&work, smt_term_arg(ctx, t, i));
      }
    } else if (smt_term_kind(ctx, t) != SMT_K_VAR &&
               smt_term_kind(ctx, t) != SMT_K_TRUE &&
               smt_term_kind(ctx, t) != SMT_K_FALSE) {
      push(atoms, t);
    }
  }
  drop(&work);
}

static int takes_both(SmtCtx *ctx, BoundsEval *ev, SmtTerm atom,
                      const SmtTerm *vars, unsigned n) {
  size_t pool = sizeof(BOUNDS_POOL) / sizeof(BOUNDS_POOL[0]);
  int seen = 0;
  for (unsigned attempt = 0; attempt < BOUNDS_ATTEMPTS && seen != 3;
       attempt++) {
    bounds_eval_clear(ev);
    for (unsigned k = 0; k < n; k++) {
      uint64_t value = BOUNDS_POOL[(attempt * 7u + k * 3u) % pool];
      if (smt_sort_is_bool(ctx, smt_term_sort(ctx, vars[k]))) {
        value = (attempt + k) & 1u;
      }
      bounds_eval_set(ev, vars[k], value);
    }
    uint64_t value = 0;
    if (bounds_eval(ctx, ev, atom, &value)) {
      seen |= value ? 1 : 2;
    }
  }
  return seen == 3;
}

static SmtTerm free_private_atoms(SmtCtx *ctx, SmtTerm kept, SmtTerm goal) {
  Terms atoms = {0}, from = {0}, to = {0};
  BoundsTermMap seen = {0}, owners = {0};
  collect_atoms(ctx, kept, &seen, &atoms);
  collect_atoms(ctx, goal, &seen, &atoms);
  SmtTerm **vars = calloc(atoms.count + 1u, sizeof(SmtTerm *));
  unsigned *count = calloc(atoms.count + 1u, sizeof(unsigned));
  for (size_t i = 0; i < atoms.count; i++) {
    count[i] = bounds_free_vars(ctx, atoms.items[i], &vars[i]);
    for (unsigned k = 0; k < count[i]; k++) {
      bounds_map_put(&owners, vars[i][k],
                     (SmtTerm)(map_get(&owners, vars[i][k]) + 1u));
    }
  }
  BoundsEval ev;
  memset(&ev, 0, sizeof(ev));
  for (size_t i = 0; i < atoms.count; i++) {
    int private = count[i] > 0;
    for (unsigned k = 0; k < count[i] && private; k++) {
      private = map_get(&owners, vars[i][k]) == 1u &&
                !bounds_var_is(ctx, vars[i][k], "g:");
    }
    if (private && takes_both(ctx, &ev, atoms.items[i], vars[i], count[i])) {
      char name[32];
      snprintf(name, sizeof(name), "u:%u", (unsigned)atoms.items[i]);
      push(&from, atoms.items[i]);
      push(&to, smt_var(ctx, name, smt_bool_sort(ctx)));
    }
  }
  SmtTerm out = from.count ? smt_replace(ctx, kept, (unsigned)from.count,
                                         from.items, to.items)
                           : kept;
  for (size_t i = 0; i < atoms.count; i++) {
    free(vars[i]);
  }
  free(vars);
  free(count);
  bounds_eval_free(&ev);
  bounds_map_free(&seen);
  bounds_map_free(&owners);
  drop(&atoms);
  drop(&from);
  drop(&to);
  return out;
}

static void conjuncts_without(SmtCtx *ctx, SmtTerm t, SmtTerm skip, Terms *out,
                              int *found) {
  Terms work = {0};
  push(&work, t);
  while (work.count) {
    SmtTerm at = work.items[--work.count];
    if (at == skip) {
      *found = 1;
      continue;
    }
    SmtTerm parts = at;
    int negated = smt_term_kind(ctx, at) == SMT_K_NOT &&
                  smt_term_kind(ctx, smt_term_arg(ctx, at, 0)) == SMT_K_OR;
    if (negated) {
      parts = smt_term_arg(ctx, at, 0);
    }
    if (negated || smt_term_kind(ctx, at) == SMT_K_AND) {
      for (unsigned i = 0; i < smt_term_nargs(ctx, parts); i++) {
        SmtTerm part = smt_term_arg(ctx, parts, i);
        push(&work, negated ? smt_not(ctx, part) : part);
      }
    } else if (at != smt_true(ctx) && !holds(out, at)) {
      push(out, at);
    }
  }
  drop(&work);
}

static void index_free(FactIndex *x) {
  smt_session_free(x->session);
  smt_session_free(x->within);
  for (size_t i = 0; i < x->model_count; i++) {
    free(x->models[i].vars);
    free(x->models[i].values);
  }
  for (size_t i = 0; i < x->items.count; i++) {
    free(x->vars[i]);
  }
  free(x->vars);
  free(x->nvars);
  free(x->guard);
  free(x->taken);
  free(x->link_next);
  free(x->link_item);
  drop(&x->items);
  bounds_map_free(&x->head);
  bounds_map_free(&x->body);
  memset(x, 0, sizeof(*x));
}

static FactIndex *facts_index(const Query *q) {
  FactIndex *x = q->fact_index;
  SmtCtx *ctx = q->ctx;
  if (x->built && x->facts == q->f->facts) {
    return x;
  }
  index_free(x);
  x->built = 1;
  x->facts = q->f->facts;
  conjuncts(ctx, x->facts, &x->items);
  size_t n = x->items.count;
  x->vars = calloc(n + 1u, sizeof(SmtTerm *));
  x->nvars = calloc(n + 1u, sizeof(unsigned));
  x->guard = calloc(n + 1u, sizeof(SmtTerm));
  x->taken = calloc(n + 1u, sizeof(uint32_t));
  for (size_t i = 0; i < n; i++) {
    SmtTerm item = x->items.items[i];
    x->nvars[i] = bounds_free_vars(ctx, item, &x->vars[i]);
    x->guard[i] = defines(ctx, item);
    if (x->guard[i]) {
      SmtTerm a = smt_term_arg(ctx, item, 0);
      bounds_map_put(&x->body, x->guard[i],
                     a == x->guard[i] ? smt_term_arg(ctx, item, 1) : a);
    }
    for (unsigned k = 0; k < x->nvars[i]; k++) {
      if (x->link_count == x->link_cap) {
        x->link_cap = x->link_cap ? x->link_cap * 2u : 64u;
        x->link_next = realloc(x->link_next, x->link_cap * sizeof(size_t));
        x->link_item = realloc(x->link_item, x->link_cap * sizeof(size_t));
      }
      SmtTerm var = x->vars[i][k];
      x->link_item[x->link_count] = i;
      x->link_next[x->link_count] = map_get(&x->head, var);
      bounds_map_put(&x->head, var, (SmtTerm)(++x->link_count));
    }
  }
  return x;
}

typedef struct {
  Terms items;
  SmtTerm **vars;
  unsigned *nvars;
  unsigned char *taken;
} Extra;

static SmtTerm relevant(const Query *q, SmtTerm premise, SmtTerm goal) {
  SmtCtx *ctx = q->ctx;
  FactIndex *x = facts_index(q);
  Extra extra;
  memset(&extra, 0, sizeof(extra));
  int has_facts = 0;
  conjuncts_without(ctx, premise, x->facts, &extra.items, &has_facts);
  for (size_t i = 0; i < extra.items.count; i++) {
    SmtTerm unfolded = map_get(&x->body, extra.items.items[i]);
    if (unfolded) {
      extra.items.items[i] = smt_true(ctx);
      conjuncts(ctx, unfolded, &extra.items);
    }
  }
  size_t ne = extra.items.count;
  extra.vars = calloc(ne + 1u, sizeof(SmtTerm *));
  extra.nvars = calloc(ne + 1u, sizeof(unsigned));
  extra.taken = calloc(ne + 1u, 1);
  for (size_t i = 0; i < ne; i++) {
    extra.nvars[i] = bounds_free_vars(ctx, extra.items.items[i], &extra.vars[i]);
  }
  if (++x->stamp == 0) {
    memset(x->taken, 0, (x->items.count + 1u) * sizeof(uint32_t));
    x->stamp = 1;
  }
  BoundsTermMap seen = {0};
  Terms queue = {0};
  SmtTerm out = smt_true(ctx);
  SmtTerm *first;
  unsigned n = bounds_free_vars(ctx, goal, &first);
  for (unsigned k = 0; k < n; k++) {
    bounds_map_put(&seen, first[k], 1);
    push(&queue, first[k]);
  }
  free(first);
  for (size_t at = 0; at < queue.count; at++) {
    SmtTerm var = queue.items[at];
    for (size_t i = 0; i < ne; i++) {
      int shares = 0;
      for (unsigned k = 0; k < extra.nvars[i] && !extra.taken[i] && !shares;
           k++) {
        shares = extra.vars[i][k] == var;
      }
      if (!shares) {
        continue;
      }
      extra.taken[i] = 1;
      out = smt_and(ctx, out, extra.items.items[i]);
      for (unsigned k = 0; k < extra.nvars[i]; k++) {
        if (!map_get(&seen, extra.vars[i][k])) {
          bounds_map_put(&seen, extra.vars[i][k], 1);
          push(&queue, extra.vars[i][k]);
        }
      }
    }
    for (size_t link = has_facts ? map_get(&x->head, var) : 0; link;
         link = x->link_next[link - 1u]) {
      size_t i = x->link_item[link - 1u];
      if (x->taken[i] == x->stamp || (x->guard[i] && x->guard[i] != var)) {
        continue;
      }
      x->taken[i] = x->stamp;
      out = smt_and(ctx, out, x->items.items[i]);
      for (unsigned k = 0; k < x->nvars[i]; k++) {
        if (!map_get(&seen, x->vars[i][k])) {
          bounds_map_put(&seen, x->vars[i][k], 1);
          push(&queue, x->vars[i][k]);
        }
      }
    }
  }
  for (size_t i = 0; i < ne; i++) {
    free(extra.vars[i]);
  }
  free(extra.vars);
  free(extra.nvars);
  free(extra.taken);
  drop(&extra.items);
  drop(&queue);
  bounds_map_free(&seen);
  return free_private_atoms(ctx, out, goal);
}

static SmtTerm beyond(SmtCtx *ctx, SmtTerm reach, SmtTerm known) {
  Terms all = {0}, given = {0};
  SmtTerm out = smt_true(ctx);
  conjuncts(ctx, reach, &all);
  conjuncts(ctx, known, &given);
  for (size_t i = 0; i < all.count; i++) {
    if (!holds(&given, all.items[i])) {
      out = smt_and(ctx, out, all.items[i]);
    }
  }
  drop(&all);
  drop(&given);
  return out;
}

static uint64_t sample_value(const Query *q, SmtTerm var, unsigned attempt,
                             unsigned position) {
  unsigned pick = attempt * 7u + position * 3u;
  if (bounds_var_is(q->ctx, var, "o:base")) {
    return 0x100000ull + 0x10000ull * position;
  }
  if (bounds_var_is(q->ctx, var, "k:")) {
    return pick % 4u;
  }
  return BOUNDS_POOL[pick % (sizeof(BOUNDS_POOL) / sizeof(BOUNDS_POOL[0]))];
}

static SmtTerm fixed_value(SmtCtx *ctx, const Terms *parts, SmtTerm var) {
  for (size_t i = 0; i < parts->count; i++) {
    SmtTerm part = parts->items[i];
    if (smt_term_kind(ctx, part) != SMT_K_EQ) {
      continue;
    }
    SmtTerm a = smt_term_arg(ctx, part, 0), b = smt_term_arg(ctx, part, 1);
    if (a == var && smt_term_is_const(ctx, b)) {
      return b;
    }
    if (b == var && smt_term_is_const(ctx, a)) {
      return a;
    }
  }
  return 0;
}

typedef struct {
  Terms vars;
  Terms fixed;
  Terms joins;
  BoundsEval eval;
  uint64_t *model;
  unsigned char *modeled;
} Sample;

static size_t join_of(const BoundsFunction *f, SmtTerm guard) {
  size_t low = 0, high = f->join_count;
  while (low < high) {
    size_t mid = (low + high) / 2u;
    if (f->join_guard[mid] < guard) {
      low = mid + 1u;
    } else {
      high = mid;
    }
  }
  return low < f->join_count && f->join_guard[low] == guard ? low
                                                            : (size_t)-1;
}

static void sample_gather(const Query *q, SmtTerm t, Sample *s) {
  Terms work = {0};
  push(&work, t);
  while (work.count) {
    SmtTerm *found;
    unsigned n = bounds_free_vars(q->ctx, work.items[--work.count], &found);
    for (unsigned i = 0; i < n; i++) {
      if (holds(&s->vars, found[i]) || holds(&s->joins, found[i])) {
        continue;
      }
      size_t at = join_of(q->f, found[i]);
      if (at == (size_t)-1) {
        push(&s->vars, found[i]);
      } else {
        push(&s->joins, found[i]);
        push(&work, q->f->join_reach[at]);
      }
    }
    free(found);
  }
  drop(&work);
}

static int compare_terms(const void *a, const void *b) {
  SmtTerm x = *(const SmtTerm *)a, y = *(const SmtTerm *)b;
  return x < y ? -1 : x > y;
}

static void sample_open(const Query *q, SmtTerm formula, Sample *s) {
  Terms parts = {0};
  memset(s, 0, sizeof(*s));
  sample_gather(q, formula, s);
  if (s->joins.count) {
    qsort(s->joins.items, s->joins.count, sizeof(SmtTerm), compare_terms);
  }
  conjuncts(q->ctx, formula, &parts);
  for (size_t i = 0; i < s->vars.count; i++) {
    push(&s->fixed, fixed_value(q->ctx, &parts, s->vars.items[i]));
  }
  drop(&parts);
  s->model = calloc(s->vars.count + 1u, sizeof(uint64_t));
  s->modeled = calloc(s->vars.count + 1u, 1);
  if (q->model && s->vars.count) {
    smt_solver_values(q->model, (unsigned)s->vars.count, s->vars.items,
                      s->model, s->modeled);
  }
}

static void sample_close(Sample *s) {
  drop(&s->vars);
  drop(&s->fixed);
  drop(&s->joins);
  bounds_eval_free(&s->eval);
  free(s->model);
  free(s->modeled);
}

static uint64_t picked_value(const Query *q, const Sample *s, size_t i,
                             unsigned attempt) {
  SmtCtx *ctx = q->ctx;
  SmtTerm var = s->vars.items[i];
  SmtSort sort = smt_term_sort(ctx, var);
  size_t n = s->vars.count;
  uint64_t words[4] = {0};
  if (s->fixed.items[i] &&
      smt_term_const_words(ctx, s->fixed.items[i], words)) {
    return s->fixed.items[i] == smt_true(ctx) ? 1u : words[0];
  }
  if (attempt < BOUNDS_ATTEMPTS && s->modeled[i]) {
    unsigned changed = attempt ? (attempt - 1u) % (unsigned)n : (unsigned)n;
    if (changed != i) {
      return s->model[i];
    }
  }
  if (smt_sort_is_bool(ctx, sort)) {
    return (attempt + i) & 1u;
  }
  return sample_value(q, var, attempt, (unsigned)i);
}

static void sample_pick(const Query *q, Sample *s, unsigned attempt) {
  bounds_eval_clear(&s->eval);
  for (size_t i = 0; i < s->vars.count; i++) {
    bounds_eval_set(&s->eval, s->vars.items[i], picked_value(q, s, i, attempt));
  }
  for (size_t i = 0; i < s->joins.count; i++) {
    uint64_t value = 0;
    SmtTerm reach = q->f->join_reach[join_of(q->f, s->joins.items[i])];
    if (!bounds_eval(q->ctx, &s->eval, reach, &value)) {
      value = 0;
    }
    bounds_eval_set(&s->eval, s->joins.items[i], value != 0);
  }
}

static int sample_eval(const Query *q, Sample *s, SmtTerm t) {
  uint64_t value = 0;
  if (!bounds_eval(q->ctx, &s->eval, t, &value)) {
    return -1;
  }
  return value != 0;
}

static int sample_satisfies(const Query *q, SmtTerm formula) {
  Sample s;
  int found = 0;
  sample_open(q, formula, &s);
  unsigned attempts = (q->model ? 2u : 1u) * BOUNDS_ATTEMPTS;
  for (unsigned attempt = 0; attempt < attempts && !found; attempt++) {
    sample_pick(q, &s, attempt);
    found = sample_eval(q, &s, formula) == 1;
  }
  sample_close(&s);
  return found;
}

static uint64_t model_value(const BoundsModel *m, SmtTerm var, int *found) {
  size_t low = 0, high = m->count;
  while (low < high) {
    size_t mid = (low + high) / 2u;
    if (m->vars[mid] < var) {
      low = mid + 1u;
    } else {
      high = mid;
    }
  }
  *found = low < m->count && m->vars[low] == var;
  return *found ? m->values[low] : 0;
}

static int model_satisfies(const Query *q, Sample *s, const BoundsModel *m,
                           SmtTerm formula) {
  bounds_eval_clear(&s->eval);
  for (size_t i = 0; i < s->vars.count; i++) {
    int found = 0;
    uint64_t value = model_value(m, s->vars.items[i], &found);
    uint64_t words[4] = {0};
    if (!found && s->fixed.items[i] &&
        smt_term_const_words(q->ctx, s->fixed.items[i], words)) {
      value = s->fixed.items[i] == smt_true(q->ctx) ? 1u : words[0];
    }
    bounds_eval_set(&s->eval, s->vars.items[i], value);
  }
  for (size_t i = 0; i < s->joins.count; i++) {
    uint64_t value = 0;
    SmtTerm reach = q->f->join_reach[join_of(q->f, s->joins.items[i])];
    if (!bounds_eval(q->ctx, &s->eval, reach, &value)) {
      value = 0;
    }
    bounds_eval_set(&s->eval, s->joins.items[i], value != 0);
  }
  return sample_eval(q, s, formula) == 1;
}

static int models_satisfy(const Query *q, SmtTerm formula) {
  FactIndex *x = q->fact_index;
  if (!x || !x->model_count) {
    return 0;
  }
  Sample s;
  sample_open(q, formula, &s);
  int hit = 0;
  for (size_t k = 0; k < x->model_count && !hit; k++) {
    if (model_satisfies(q, &s, &x->models[k], formula)) {
      BoundsModel m = x->models[k];
      memmove(&x->models[1], &x->models[0], k * sizeof(BoundsModel));
      x->models[0] = m;
      hit = 1;
    }
  }
  sample_close(&s);
  return hit;
}

static void remember_model(const Query *q, SmtTerm formula, SmtSolver *solver) {
  FactIndex *x = q->fact_index;
  if (!x || !solver) {
    return;
  }
  Sample s;
  sample_open(q, formula, &s);
  size_t n = s.vars.count;
  BoundsModel m = {NULL, NULL, 0};
  if (n) {
    SmtTerm *vars = malloc(n * sizeof(SmtTerm));
    uint64_t *values = calloc(n, sizeof(uint64_t));
    unsigned char *known = calloc(n, 1);
    memcpy(vars, s.vars.items, n * sizeof(SmtTerm));
    qsort(vars, n, sizeof(SmtTerm), compare_terms);
    smt_solver_values(solver, (unsigned)n, vars, values, known);
    m.vars = vars;
    m.values = values;
    for (size_t i = 0; i < n; i++) {
      if (known[i]) {
        m.vars[m.count] = vars[i];
        m.values[m.count++] = values[i];
      }
    }
    free(known);
  }
  sample_close(&s);
  if (x->model_count == BOUNDS_MODELS) {
    x->model_count--;
    free(x->models[x->model_count].vars);
    free(x->models[x->model_count].values);
  }
  memmove(&x->models[1], &x->models[0], x->model_count * sizeof(BoundsModel));
  x->models[0] = m;
  x->model_count++;
}

static int implied_once(const Query *q, SmtTerm goal, SmtTerm useful);

static int implied(const Query *q, SmtTerm premise, SmtTerm goal) {
  SmtTerm useful = relevant(q, premise, goal);
  SmtTerm claim = smt_implies(q->ctx, useful, goal);
  SmtTerm known = verdict_of(q, claim);
  if (known & (VERDICT_IMPLIED | VERDICT_NOT_IMPLIED)) {
    return (known & VERDICT_IMPLIED) != 0;
  }
  int r = implied_once(q, goal, useful);
  note_verdict(q, claim, r ? VERDICT_IMPLIED : VERDICT_NOT_IMPLIED);
  return r;
}

static int implied_once(const Query *q, SmtTerm goal, SmtTerm useful) {
  SmtTerm against = smt_and(q->ctx, useful, smt_not(q->ctx, goal));
  if (sample_satisfies(q, against) || models_satisfy(q, against)) {
    return 0;
  }

  SmtSolver *witness = NULL;
  SmtResult settled = smt_interval_decide(q->ctx, against, 1, &witness);
  if (settled == SMT_SAT) {
    remember_model(q, against, witness);
    smt_solver_free(witness);
    return 0;
  }
  SmtTerm claim = smt_implies(q->ctx, useful, goal);
  if (settled == SMT_UNSAT) {
    return ask(q, claim, NULL, 1) == SMT_UNSAT;
  }
  FactIndex *x = q->fact_index;
  SmtResult first = SMT_UNKNOWN;
  if (x) {
    if (!x->session) {
      x->session = smt_session_new(q->ctx, BOUNDS_SESSION_CONFLICTS);
    }
    if (x->session) {
      first = smt_session_prove(x->session, claim);
      if (first == SMT_SAT) {
        remember_model(q, against, smt_session_solver(x->session));
      }
    }
  }
  if (first == SMT_UNKNOWN) {
    SmtSolver *model = NULL;
    first = ask(q, claim, &model, 0);
    if (first == SMT_SAT) {
      remember_model(q, against, model);
    }
    smt_solver_free(model);
  }
  return first == SMT_UNSAT && ask(q, claim, NULL, 1) == SMT_UNSAT;
}

static int loop_exact(const Query *q, size_t id) {
  BoundsLoop *l = &q->f->loops[id - 1u];
  if (!l->counted) {
    return 0;
  }
  if (!l->exact) {
    SmtTerm stops =
        smt_not(q->ctx, smt_and(q->ctx, l->test_here, l->test_next));
    l->exact = 1;
    for (size_t i = 0; i < l->exit_count && l->exact == 1; i++) {
      l->exact = implied(q, smt_and(q->ctx, l->exits[i], q->f->facts), stops)
                     ? 1
                     : 2;
    }
  }
  return l->exact == 1;
}

static void collect_chain(Query *q) {
  const BoundsSite *site = q->site;
  size_t id = site->loop;
  q->passes.count = 0;
  q->loops.count = 0;
  q->entry = site->callee ? site->call_reach : site->reach;
  for (size_t i = 0; i < site->pass_count; i++) {
    push(&q->passes, site->passes[i]);
  }
  while (id && loop_exact(q, id)) {
    const BoundsLoop *l = &q->f->loops[id - 1u];
    push(&q->passes, l->pass);
    push(&q->loops, (SmtTerm)id);
    q->entry = l->entry_reach;
    id = l->parent;
  }
}

static SmtTerm chain_valid(const Query *q) {
  SmtTerm all = smt_true(q->ctx);
  for (size_t i = 0; i < q->loops.count; i++) {
    all = smt_and(q->ctx, all, q->f->loops[q->loops.items[i] - 1u].valid);
  }
  return all;
}

static SmtTerm chain_pass(const Query *q, int last) {
  SmtTerm all = smt_true(q->ctx);
  SmtTerm zero = smt_bv_u64(q->ctx, 64, 0);
  for (size_t i = 0; i < q->loops.count; i++) {
    const BoundsLoop *l = &q->f->loops[q->loops.items[i] - 1u];
    SmtTerm picks = last ? smt_not(q->ctx, l->test_next)
                         : smt_eq(q->ctx, l->pass, zero);
    all = smt_and(q->ctx, all, smt_and(q->ctx, l->test_here, picks));
  }
  return all;
}

static SmtTerm model_pass(const Query *q, SmtSolver *model) {
  SmtTerm all = smt_true(q->ctx);
  for (size_t i = 0; i < q->passes.count; i++) {
    uint64_t words[4] = {0};
    if (!smt_solver_value(model, q->passes.items[i], words)) {
      return 0;
    }
    all = smt_and(q->ctx, all,
                  smt_eq(q->ctx, q->passes.items[i],
                         smt_bv_u64(q->ctx, 64, words[0])));
  }
  return all;
}

static SmtTerm assumed(const Query *q) {
  return smt_and(q->ctx, smt_and(q->ctx, q->f->facts, q->ordinary),
                 smt_not(q->ctx, q->site->trap));
}

static int witness(Query *q, SmtTerm claim, uint64_t *index,
                   uint64_t *extent) {
  SmtSolver *model = NULL;
  int found = smt_prove(q->ctx, smt_not(q->ctx, claim), 0, BOUNDS_CONFLICTS,
                        &model) == SMT_SAT;
  uint64_t i[4] = {0}, e[4] = {0};
  if (found && smt_solver_value(model, q->site->index, i) &&
      smt_solver_value(model, q->site->extent, e)) {
    *index = i[0];
    *extent = e[0];
  }
  smt_solver_free(model);
  return found;
}

static void settle_length(Query *q, SmtTerm claim) {
  SmtCtx *ctx = q->ctx;
  SmtTerm length = q->site->length;
  uint64_t low = 1u, first[4] = {0};
  SmtSolver *model = NULL;
  if (smt_prove(ctx, smt_not(ctx, claim), 0, BOUNDS_CONFLICTS, &model) !=
          SMT_SAT ||
      !smt_solver_value(model, length, first) || !first[0]) {
    smt_solver_free(model);
    return;
  }
  smt_solver_free(model);
  uint64_t high = first[0];
  q->length = high;
  while (low < high) {
    uint64_t mid = low + (high - low) / 2u;
    model = NULL;
    uint64_t got[4] = {0};
    if (smt_prove(ctx,
                  smt_not(ctx, smt_and(ctx, claim,
                                       smt_mk2(ctx, SMT_K_BVULE, length,
                                               smt_bv_u64(ctx, 64, mid)))),
                  0, BOUNDS_CONFLICTS, &model) == SMT_SAT &&
        smt_solver_value(model, length, got) && got[0] && got[0] <= mid) {
      high = got[0];
    } else {
      low = mid + 1u;
    }
    smt_solver_free(model);
  }
  q->length = high;
}

static SmtTerm witness_bound(SmtCtx *ctx, SmtKind kind, SmtTerm x,
                             uint64_t value, int below) {
  SmtTerm k = smt_bv_u64(ctx, 64, value);
  return below ? smt_mk2(ctx, kind, x, k) : smt_mk2(ctx, kind, k, x);
}

static void least_witness(Query *q, SmtTerm claim) {
  SmtCtx *ctx = q->ctx;
  uint64_t index = q->index, extent = q->extent, lo = 0;
  while (lo < extent) {
    uint64_t mid = lo + (extent - lo) / 2u;
    uint64_t i = index, e = extent;
    if (witness(q, smt_and(ctx, claim,
                           witness_bound(ctx, SMT_K_BVULE, q->site->extent,
                                         mid, 1)),
                &i, &e) && e <= mid) {
      index = i;
      extent = e;
    } else {
      lo = mid + 1u;
    }
  }
  claim = smt_and(ctx, claim,
                  smt_eq(ctx, q->site->extent, smt_bv_u64(ctx, 64, extent)));
  int64_t low = (int64_t)index, high = (int64_t)index;
  int above = (int64_t)index >= 0;
  if (above) {
    low = 0;
  } else {
    high = -1;
  }
  while (low < high) {
    int64_t mid = low + (high - low) / 2;
    uint64_t i = index, e = extent;
    int hit = above ? witness(q, smt_and(ctx, claim,
                                         witness_bound(ctx, SMT_K_BVSLE,
                                                       q->site->index,
                                                       (uint64_t)mid, 1)),
                              &i, &e)
                    : witness(q, smt_and(ctx, claim,
                                         witness_bound(ctx, SMT_K_BVSLE,
                                                       q->site->index,
                                                       (uint64_t)(mid + 1), 0)),
                              &i, &e);
    if (hit && above && (int64_t)i <= mid) {
      index = i;
      high = (int64_t)i;
    } else if (hit && !above && (int64_t)i > mid) {
      index = i;
      low = (int64_t)i;
    } else if (above) {
      low = mid + 1;
    } else {
      high = mid;
    }
  }
  q->index = index;
  q->extent = extent;
  if (q->site->length) {
    settle_length(q, smt_and(ctx, claim,
                             smt_eq(ctx, q->site->index,
                                    smt_bv_u64(ctx, 64, index))));
  }
}

static int happens(Query *q, SmtTerm where) {
  SmtCtx *ctx = q->ctx;
  SmtTerm tidy = smt_and(
      ctx,
      smt_mk2(ctx, SMT_K_BVULE, q->site->extent, smt_bv_u64(ctx, 64, 16)),
      smt_not(ctx, smt_eq(ctx, q->site->extent, smt_bv_u64(ctx, 64, 0))));
  SmtTerm full = smt_and(ctx, where, assumed(q));
  for (int attempt = 0; attempt < 2; attempt++) {
    SmtTerm claim = attempt ? full : smt_and(ctx, full, tidy);
    if (witness(q, claim, &q->index, &q->extent)) {
      least_witness(q, claim);
      return 1;
    }
  }
  return 0;
}

static int lands(Query *q, SmtTerm known, SmtTerm pass) {
  SmtCtx *ctx = q->ctx;
  if (!pass) {
    return 0;
  }
  SmtTerm where = smt_and(ctx, known, pass);
  SmtTerm goal = smt_and(ctx, beyond(ctx, q->site->reach, where), q->fault);
  return implied(q, smt_and(ctx, where, assumed(q)), goal) &&
         happens(q, where);
}

static int always_faults(Query *q, SmtSolver *model) {
  if (!q->passes.count) {
    return lands(q, q->entry, smt_true(q->ctx));
  }
  if (lands(q, q->entry, model_pass(q, model))) {
    return 1;
  }
  if (q->site->callee) {
    return 0;
  }
  SmtTerm runs = smt_and(q->ctx, q->entry, chain_valid(q));
  if (lands(q, runs, chain_pass(q, 1))) {
    return 1;
  }
  return lands(q, runs, chain_pass(q, 0));
}

static int rests_on_loop(const Query *q, SmtTerm t) {
  SmtTerm *vars;
  unsigned n = bounds_free_vars(q->ctx, t, &vars);
  int rests = 0;
  for (unsigned i = 0; i < n; i++) {
    rests |= bounds_var_is(q->ctx, vars[i], "h:");
  }
  free(vars);
  return rests;
}

static int lets_one_past(Query *q) {
  SmtCtx *ctx = q->ctx;
  const BoundsSite *site = q->site;
  if (site->callee || smt_term_is_const(ctx, site->index) ||
      rests_on_loop(q, site->index) ||
      rests_on_loop(q, site->extent) || rests_on_loop(q, site->reach)) {
    return 0;
  }
  for (size_t id = site->loop; id; id = q->f->loops[id - 1u].parent) {
    if (!loop_exact(q, id)) {
      return 0;
    }
  }
  SmtTerm given =
      smt_and(ctx, smt_and(ctx, site->reach, q->ordinary), q->f->facts);
  SmtTerm at_most = smt_mk2(ctx, SMT_K_BVULE, site->index, site->extent);
  return implied(q, given, at_most) &&
         happens(q, smt_and(ctx, site->reach,
                            smt_eq(ctx, site->index, site->extent)));
}

static int in_vars(SmtTerm t, const SmtTerm *vars, unsigned n) {
  for (unsigned i = 0; i < n; i++) {
    if (vars[i] == t) {
      return 1;
    }
  }
  return 0;
}

static int multiplies_unknowns(SmtCtx *ctx, SmtTerm t) {
  Terms work = {0}, seen = {0};
  int found = 0;
  push(&work, t);
  while (work.count && !found) {
    SmtTerm at = work.items[--work.count];
    if (holds(&seen, at)) {
      continue;
    }
    push(&seen, at);
    unsigned n = smt_term_nargs(ctx, at);
    if (smt_term_kind(ctx, at) == SMT_K_BVMUL) {
      unsigned unknown = 0;
      for (unsigned i = 0; i < n; i++) {
        unknown += !smt_term_is_const(ctx, smt_term_arg(ctx, at, i));
      }
      found = unknown > 1;
    }
    for (unsigned i = 0; i < n; i++) {
      push(&work, smt_term_arg(ctx, at, i));
    }
  }
  drop(&work);
  drop(&seen);
  return found;
}

static int worth_asking(const Query *q) {
  const BoundsSite *site = q->site;
  SmtCtx *ctx = q->ctx;
  if (multiplies_unknowns(ctx, site->index) ||
      multiplies_unknowns(ctx, site->extent)) {
    return 0;
  }
  if (site->callee) {
    return bounds_vars_within(ctx, site->index, "k:", NULL) &&
           (smt_term_is_const(ctx, site->extent) ||
            (site->via_marker && q->bounds->proofs));
  }
  SmtTerm *extent;
  Sample reach;
  Terms index = {0};
  value_vars(ctx, site->index, &index);
  unsigned ne = bounds_free_vars(ctx, site->extent, &extent);
  int worth = 1;
  memset(&reach, 0, sizeof(reach));
  sample_gather(q, site->reach, &reach);
  for (size_t i = 0; i < index.count && worth; i++) {
    SmtTerm v = index.items[i];
    worth = bounds_var_is(ctx, v, "k:") || bounds_var_is(ctx, v, "p:") ||
            in_vars(v, extent, ne) || holds(&reach.vars, v);
  }
  drop(&index);
  free(extent);
  sample_close(&reach);
  return worth;
}

static int samples_rule_out(const Query *q) {
  SmtCtx *ctx = q->ctx;
  const BoundsSite *site = q->site;
  SmtTerm past = smt_mk2(ctx, SMT_K_BVULT, site->extent, site->index);
  SmtTerm whole = smt_and(ctx, smt_and(ctx, site->reach, q->fault), past);
  Sample s;
  int fine = 0, beyond_end = 0;
  if (site->loop || site->pass_count || site->length) {
    return 0;
  }
  Terms data = {0};
  value_vars(ctx, site->index, &data);
  value_vars(ctx, site->extent, &data);
  size_t inputs = data.count;
  drop(&data);
  if (!inputs) {
    return 0;
  }
  sample_open(q, whole, &s);
  for (unsigned attempt = 0; attempt < BOUNDS_ATTEMPTS; attempt++) {
    sample_pick(q, &s, attempt);
    if (sample_eval(q, &s, site->reach) != 1) {
      continue;
    }
    fine |= sample_eval(q, &s, q->fault) == 0;
    beyond_end |= sample_eval(q, &s, past) == 1;
    if (fine && beyond_end) {
      break;
    }
  }
  sample_close(&s);
  return fine && beyond_end;
}

static int already_reported(Bounds *b, const SourceLocation *at,
                            const char *text, int bounds) {
  for (size_t i = 0; i < b->reported_count; i++) {
    const BoundsReported *r = &b->reported[i];
    if (r->bounds == bounds && r->line == at->line && r->file && at->filename &&
        strcmp(r->file, at->filename) == 0 &&
        (!text || !r->text || strcmp(r->text, text) == 0)) {
      return 1;
    }
  }
  b->reported = realloc(b->reported,
                        (b->reported_count + 1u) * sizeof(BoundsReported));
  BoundsReported *r = &b->reported[b->reported_count++];
  r->file = at->filename;
  r->line = at->line;
  r->text = text;
  r->bounds = bounds;
  return 0;
}

static void describe(const Query *q, char *out, size_t capacity) {
  const BoundsSite *site = q->site;
  long long index = (long long)q->index, extent = (long long)q->extent;
  const char *plural = extent == 1 ? "" : "s";
  if (!site->width) {
    snprintf(out, capacity, "index %lld of `%s`, which holds %lld element%s",
             index, site->text ? site->text : "?", extent, plural);
    return;
  }
  char object[96];
  snprintf(object, sizeof(object), site->object_name ? "`%s`" : "%s",
           site->object_name ? site->object_name : "the block it points into");
  uint64_t width = site->length ? q->length : site->width;
  snprintf(out, capacity,
           "%llu byte%s at offset %lld of %s, which holds %lld byte%s",
           (unsigned long long)width, width == 1 ? "" : "s", index, object,
           extent, plural);
}

static void choices_in(const Query *q, SmtTerm root, Terms *out) {
  SmtCtx *ctx = q->ctx;
  TermSet seen = {0};
  Terms work = {0};
  push(&work, root);
  while (work.count) {
    SmtTerm t = work.items[--work.count];
    if (!term_set_add(&seen, t)) {
      continue;
    }
    if (smt_term_kind(ctx, t) == SMT_K_ITE) {
      SmtTerm cond = smt_term_arg(ctx, t, 0);
      if (!smt_term_is_const(ctx, cond)) {
        push(out, cond);
      }
    } else if (smt_term_kind(ctx, t) == SMT_K_VAR &&
               join_of(q->f, t) != (size_t)-1) {
      push(out, t);
    }
    for (unsigned i = 0; i < smt_term_nargs(ctx, t); i++) {
      push(&work, smt_term_arg(ctx, t, i));
    }
  }
  drop(&work);
  free(seen.slots);
}

static int path_faults(Query *q, SmtSolver *model, SmtTerm premise) {
  SmtCtx *ctx = q->ctx;
  if (!model) {
    return 0;
  }
  Terms choices = {0};
  choices_in(q, q->fault, &choices);
  SmtTerm path = smt_true(ctx);
  int fixed = 0;
  for (size_t i = 0; i < choices.count; i++) {
    uint64_t words[4] = {0};
    if (!smt_solver_value(model, choices.items[i], words)) {
      continue;
    }
    path = smt_and(ctx, path,
                   words[0] ? choices.items[i] : smt_not(ctx, choices.items[i]));
    fixed++;
  }
  drop(&choices);
  if (!fixed) {
    return 0;
  }
  SmtTerm full = smt_and(ctx, smt_and(ctx, premise, path),
                         smt_and(ctx, q->site->reach, q->f->facts));
  if (!implied(q, full, q->fault) ||
      ask(q, smt_not(ctx, smt_and(ctx, full, q->fault)), NULL, 0) !=
          SMT_SAT) {
    return 0;
  }
  uint64_t index[4] = {0}, extent[4] = {0};
  if (smt_solver_value(model, q->site->index, index) &&
      smt_solver_value(model, q->site->extent, extent)) {
    q->index = index[0];
    q->extent = extent[0];
    least_witness(q, smt_and(ctx, smt_and(ctx, premise, path), q->fault));
  }
  return 1;
}

static void write_finding(const Query *q, int certain, int path,
                          IRBoundsFinding *f) {
  const BoundsSite *site = q->site;
  char fault[220];
  memset(f, 0, sizeof(*f));
  describe(q, fault, sizeof(fault));
  f->certain = certain;
  f->code = site->loop ? "M0117" : "M0105";
  f->location = site->location;
  f->suggestion = "Keep the index below the length, or make the object larger";
  if (site->callee) {
    f->code = "M0105";
    f->location = site->call_location;
    f->note_location = site->location;
    snprintf(f->note, sizeof(f->note), "the access is here, in `%s`",
             site->function ? site->function : "?");
    snprintf(f->message, sizeof(f->message),
             "This call to `%s` goes out of bounds: it reaches %s",
             site->callee, fault);
    f->suggestion = "Pass a larger object, or pass a smaller length or index";
  } else if (!certain && path) {
    snprintf(f->message, sizeof(f->message),
             "A path to this line goes out of bounds on every input that "
             "takes it: it reaches %s",
             fault);
    f->suggestion = "Keep the index below the length on every branch that "
                    "sets it";
  } else if (!certain) {
    snprintf(f->message, sizeof(f->message),
             "The tests before this line let it reach %s", fault);
    f->suggestion =
        "The last valid index is one below the length; tighten the test";
  } else {
    snprintf(f->message, sizeof(f->message),
             site->loop ? "This loop goes out of bounds: it reaches %s"
                        : "Every path to this line goes out of bounds: it "
                          "reaches %s",
             fault);
  }
}

static void hold_call(Bounds *b, SourceLocation at, const IRBoundsFinding *f) {
  b->held = bounds_room(b->held, b->held_count, sizeof(BoundsHeld));
  BoundsHeld *h = &b->held[b->held_count++];
  h->finding = *f;
  h->file = at.filename;
  h->line = at.line;
}

static void defer_action(const Query *q, int hold, const IRBoundsFinding *f,
                         SourceLocation at, const char *text, int bounds) {
  BoundsWork *w = q->work;
  BoundsAction *grown =
      bounds_room(w->actions, w->action_count, sizeof(BoundsAction));
  if (!grown) {
    return;
  }
  w->actions = grown;
  BoundsAction *a = &w->actions[w->action_count++];
  a->hold = hold;
  a->finding = *f;
  a->at = at;
  a->text = text;
  a->bounds = bounds;
}

static SmtTerm small_values(const Query *q, SmtTerm t) {
  SmtCtx *ctx = q->ctx;
  SmtTerm *vars;
  SmtTerm all = smt_true(ctx);
  unsigned n = bounds_free_vars(ctx, t, &vars);
  for (unsigned i = 0; i < n; i++) {
    int pass = bounds_var_is(ctx, vars[i], "k:");
    if (!pass && !bounds_var_is(ctx, vars[i], "p:")) {
      continue;
    }
    all = smt_and(ctx, all,
                  smt_mk2(ctx, SMT_K_BVULE, vars[i],
                          smt_bv_u64(ctx, 64, pass ? 3u : 64u)));
  }
  free(vars);
  return all;
}

enum {
  BOUNDS_UNSEEN,
  BOUNDS_PROVED,
  BOUNDS_NO_EXTENT,
  BOUNDS_NOT_ASKED,
  BOUNDS_SAMPLED,
  BOUNDS_REFUTED,
  BOUNDS_UNDECIDED,
  BOUNDS_REPEATED
};

static void note_call_proof(const Query *q, int safe) {
  IRBoundsProofs *proofs = q->bounds->proofs;
  const BoundsSite *site = q->site;
  if (!site->via_marker || site->via_function >= proofs->function_count ||
      !proofs->calls[site->via_function]) {
    return;
  }
  uint32_t *slot = &proofs->calls[site->via_function][site->via_marker - 1u];
  if (safe == BOUNDS_PROVED) {
    __atomic_fetch_add(slot, 1u, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_or(slot, 0x80000000u, __ATOMIC_RELAXED);
  }
}

static void list_proof(const Query *q, int safe) {
  static const char *why[] = {"unseen",  "proved",  "no extent",
                              "not asked", "sampled", "refuted",
                              "undecided", "repeated"};
  static MTLC_THREAD_LOCAL int level = -1;
  if (level < 0) {
    const char *spec = getenv("METTLE_BOUNDS_PROOFS");
    level = spec ? atoi(spec) : 0;
  }
  if (level < 2 || (safe == BOUNDS_PROVED && level < 3)) {
    return;
  }
  const BoundsSite *site = q->site;
  char index[160] = "";
  if (level > 3) {
    smt_term_to_string(q->ctx, site->index, index, sizeof(index));
  }
  fprintf(stderr, "  %s:%zu %s %s%s%s %s\n",
          site->location.filename ? site->location.filename : "?",
          site->location.line, why[safe & 7],
          site->function ? site->function : "?", site->callee ? " via " : "",
          site->callee ? site->callee : "", index);
}

static void note_proof(const Query *q, int safe) {
  IRBoundsProofs *proofs = q->bounds->proofs;
  size_t at = q->site->marker;
  list_proof(q, safe);
  if (proofs && q->site->callee) {
    note_call_proof(q, safe);
    return;
  }
  if (!proofs || !at || q->site->callee ||
      q->work->function >= proofs->function_count ||
      !proofs->proven[q->work->function]) {
    return;
  }
  unsigned char *state = &proofs->proven[q->work->function][at - 1u];
  if (safe != BOUNDS_PROVED) {
    if (*state <= BOUNDS_PROVED) {
      *state = (unsigned char)safe;
    }
  } else if (!*state) {
    *state = BOUNDS_PROVED;
  }
}

static void check_site(Query *q) {
  SmtCtx *ctx = q->ctx;
  const BoundsSite *site = q->site;
  if (!site->extent) {
    note_proof(q, BOUNDS_NO_EXTENT);
    return;
  }
  q->fault = out_of_bounds(ctx, site);
  if (q->fault == smt_false(ctx)) {
    note_proof(q, BOUNDS_PROVED);
    return;
  }
  SmtTerm key = smt_and(ctx, site->reach, q->fault);
  if (!site->callee && holds(&q->asked, key)) {
    note_proof(q, holds(&q->safe, key) ? BOUNDS_PROVED : BOUNDS_REPEATED);
    return;
  }
  push(&q->asked, key);
  if (!worth_asking(q)) {
    note_proof(q, BOUNDS_NOT_ASKED);
    return;
  }
  if (samples_rule_out(q)) {
    note_proof(q, BOUNDS_SAMPLED);
    return;
  }
  SmtTerm close =
      relevant(q, smt_and(ctx, site->reach, q->f->facts), q->fault);
  SmtSolver *model = NULL;
  SmtTerm bad = smt_and(ctx, close, q->fault);
  SmtResult first = ask(q, smt_not(ctx, bad), &model, 0);
  if (first == SMT_UNSAT && ask(q, smt_not(ctx, bad), NULL, 1) != SMT_UNSAT) {
    first = SMT_UNKNOWN;
  }
  if (first == SMT_UNSAT) {
    push(&q->safe, key);
  }
  note_proof(q, first == SMT_UNSAT ? BOUNDS_PROVED
                : first == SMT_SAT ? BOUNDS_REFUTED
                                   : BOUNDS_UNDECIDED);
  if (first == SMT_SAT) {
    SmtSolver *small = NULL;
    SmtTerm tidy = smt_and(ctx, bad, small_values(q, bad));
    if (ask(q, smt_not(ctx, tidy), &small, 0) == SMT_SAT) {
      smt_solver_free(model);
      model = small;
    } else {
      smt_solver_free(small);
    }
  }
  if (first == SMT_SAT) {
    IRBoundsFinding finding;
    q->model = model;
    collect_chain(q);
    int certain = always_faults(q, model);
    int path = !certain && path_faults(q, model, close);
    int tested = !certain && !path && lets_one_past(q);
    SmtTerm whole =
        smt_and(ctx, smt_and(ctx, site->reach, q->f->facts), q->fault);
    if ((certain || tested || path) &&
        (whole == bad || ask(q, smt_not(ctx, whole), NULL, 0) != SMT_UNSAT)) {
      write_finding(q, certain, path, &finding);
      if (site->callee) {
        defer_action(q, 1, &finding, site->location, NULL, 1);
      } else {
        defer_action(q, 0, &finding, site->location, site->text, 1);
      }
    }
  }
  q->model = NULL;
  smt_solver_free(model);
}

static const char *const CHECK_CODES[] = {"M0105", "M0101", "M0102",
                                          "M0126", "M0113", "M0127",
                                          "M0107", "M0104", "M0128"};
static const char *const CHECK_LABELS[] = {
    "out of bounds",      "used after free", "freed twice",
    "not from malloc",    "null here",       "never written",
    "never freed",        "outlives its frame",
    "touched by two passes"};

static void write_bad_free(const BoundsSite *site, int certain,
                           IRBoundsFinding *f, const char *callee,
                           size_t origin) {
  f->suggestion =
      "Pass `free` only what `malloc`, `calloc` or `realloc` returned";
  char object[96];
  snprintf(object, sizeof(object), site->object_name ? "`%s`" : "%s",
           site->object_name ? site->object_name : "a string literal");
  if (site->what && strcmp(site->what, "inside") == 0) {
    snprintf(f->message, sizeof(f->message),
             certain ? "This frees a pointer into the middle of the block "
                       "allocated at line %zu"
                     : "This can free a pointer into the middle of the block "
                       "allocated at line %zu",
             origin);
  } else if (callee) {
    snprintf(f->message, sizeof(f->message),
             "This call to `%s` frees %s, which `malloc` did not return",
             callee, object);
    snprintf(f->note, sizeof(f->note), "`%s` frees it here",
             site->function ? site->function : callee);
  } else {
    snprintf(f->message, sizeof(f->message),
             "This frees %s, which `malloc` did not return", object);
  }
}

static void write_unwritten(const BoundsSite *site, IRBoundsFinding *f,
                            size_t origin) {
  const char *name = site->object_name ? site->object_name : "the local";
  if (!site->what) {
    f->certain = 0;
    f->suggestion = "Write the block first, or allocate it with `calloc` to "
                    "start from zeros";
    if (site->callee) {
      snprintf(f->message, sizeof(f->message),
               "This call to `%s` reads the block allocated at line %zu "
               "before anything writes to it",
               site->callee, origin);
    } else {
      snprintf(f->message, sizeof(f->message),
               "This reads the block allocated at line %zu before anything "
               "writes to it",
               origin);
    }
    return;
  }
  f->code = "M0129";
  f->certain = strcmp(site->what, "scalar") == 0;
  if (f->certain) {
    f->suggestion = "Assign the variable first, or have the call that takes "
                    "its address write through the pointer";
    snprintf(f->message, sizeof(f->message),
             "Nothing assigns `%s` before this line reads it, and no call "
             "that takes its address writes to it",
             name);
    return;
  }
  f->suggestion = "Assign this part first, or give the declaration an "
                  "initializer that says the zeros are meant";
  snprintf(f->message, sizeof(f->message),
           "Nothing writes this part of `%s` before this line reads it, so it "
           "reads the zero `%s` starts with",
           name, name);
}

static void write_null(const BoundsSite *site, int certain, IRBoundsFinding *f,
                       const char *verb, const char *callee) {
  f->suggestion = "Test the pointer against null before using it";
  int libc = site->allocator && (strcmp(site->allocator, "malloc") == 0 ||
                                 strcmp(site->allocator, "calloc") == 0 ||
                                 strcmp(site->allocator, "realloc") == 0);
  const char *why = libc ? "returns null when memory runs out"
                         : "can return null";
  if (site->allocator && callee) {
    snprintf(f->message, sizeof(f->message),
             "This call to `%s` %s memory from `%s` at line %zu before "
             "anything tests the pointer for null, and `%s` %s",
             callee, verb, site->allocator, site->origin.line, site->allocator,
             why);
    snprintf(f->note, sizeof(f->note), "`%s` %s it here",
             site->function ? site->function : callee,
             strcmp(verb, "writes") == 0 ? "writes" : "reads");
    f->suggestion = "Test the pointer against null right after the "
                    "allocation";
  } else if (site->allocator) {
    snprintf(f->message, sizeof(f->message),
             "This %s memory from `%s` at line %zu before testing the "
             "pointer for null, and `%s` %s",
             verb, site->allocator, site->origin.line, site->allocator, why);
    f->suggestion = "Test the pointer against null right after the "
                    "allocation";
  } else if (callee) {
    snprintf(f->message, sizeof(f->message),
             certain ? "This call to `%s` passes a null pointer that it "
                       "dereferences"
                     : "This call to `%s` can pass a null pointer that it "
                       "dereferences",
             callee);
    snprintf(f->note, sizeof(f->note), "`%s` dereferences it here",
             site->function ? site->function : callee);
  } else {
    snprintf(f->message, sizeof(f->message),
             certain ? "This %s through a null pointer on every path to "
                       "this line"
                     : "This %s through a pointer that a path to this line "
                       "leaves null",
             verb);
  }
}

static void write_temporal(const Query *q, int certain, IRBoundsFinding *f) {
  const BoundsSite *site = q->site;
  const char *verb = site->what ? site->what : "uses";
  const char *callee = site->callee;
  size_t origin = site->origin.line;
  memset(f, 0, sizeof(*f));
  f->certain = certain;
  f->code = CHECK_CODES[site->kind];
  f->label = CHECK_LABELS[site->kind];
  f->location = callee ? site->call_location : site->location;
  if (callee) {
    f->note_location = site->note_location;
  }
  switch (site->kind) {
  case BOUNDS_CHECK_FREED_USE:
    f->suggestion = "Free the block after its last use, or point the pointer at "
                    "a live block before using it again";
    if (site->object != BOUNDS_NO_OBJECT &&
        q->f->objects[site->object].frame) {
      const BoundsObject *dead = &q->f->objects[site->object];
      f->code = "M0110";
      f->suggestion = "Allocate the value on the heap, or keep it in the "
                      "caller and pass its address down";
      snprintf(f->message, sizeof(f->message),
               certain ? "This %s `%s`, a local of `%s` that died when `%s` "
                         "returned at line %zu"
                       : "This %s a pointer that a path to this line leaves "
                         "at `%s`, a local of `%s` that died when `%s` "
                         "returned at line %zu",
               verb, dead->name, dead->frame, dead->frame, origin);
      break;
    }
    if (callee) {
      f->code = "M0108";
      snprintf(f->message, sizeof(f->message),
               certain ? "This call to `%s` uses memory freed at line %zu"
                       : "This call to `%s` uses memory that a path to it "
                         "frees at line %zu",
               callee, origin);
      snprintf(f->note, sizeof(f->note), "`%s` uses it here",
               site->function ? site->function : callee);
    } else if (site->text && strcmp(site->text, "pass") == 0) {
      snprintf(f->message, sizeof(f->message),
               certain ? "This %s memory that the previous pass of the loop "
                         "freed at line %zu"
                       : "This %s memory that a previous pass of the loop can "
                         "free at line %zu",
               verb, origin);
    } else {
      snprintf(f->message, sizeof(f->message),
               certain ? "This %s memory freed at line %zu"
                       : "This %s memory that a path to this line frees at "
                         "line %zu",
               verb, origin);
    }
    break;
  case BOUNDS_CHECK_DOUBLE_FREE:
    f->suggestion = "Free each block once, and set the pointer to null after "
                    "freeing it";
    if (callee) {
      f->code = "M0109";
      snprintf(f->message, sizeof(f->message),
               certain ? "This call to `%s` frees memory already freed at line "
                         "%zu"
                       : "This call to `%s` frees memory that a path to it "
                         "already freed at line %zu",
               callee, origin);
      snprintf(f->note, sizeof(f->note), "`%s` frees it here",
               site->function ? site->function : callee);
    } else if (site->text && strcmp(site->text, "pass") == 0) {
      snprintf(f->message, sizeof(f->message),
               certain ? "This frees memory that the previous pass of the loop "
                         "already freed here at line %zu"
                       : "This frees memory that a previous pass of the loop "
                         "can already have freed at line %zu",
               origin);
    } else {
      snprintf(f->message, sizeof(f->message),
               certain ? "This frees memory already freed at line %zu"
                       : "This frees memory that a path to this line already "
                         "freed at line %zu",
               origin);
    }
    break;
  case BOUNDS_CHECK_BAD_FREE:
    write_bad_free(site, certain, f, callee, origin);
    break;
  case BOUNDS_CHECK_NULL:
    write_null(site, certain, f, verb, callee);
    break;
  case BOUNDS_CHECK_DANGLING: {
    const char *name = site->object_name ? site->object_name : "a local";
    const char *function = q->f->function->name;
    f->suggestion = "Allocate the value on the heap, or keep it in the caller "
                    "and pass its address down";
    if (site->what && strcmp(site->what, "returns") == 0) {
      f->code = "M0103";
      snprintf(f->message, sizeof(f->message),
               "This returns the address of `%s`, which dies when `%s` returns",
               name, function);
    } else {
      f->certain = 0;
      snprintf(f->message, sizeof(f->message),
               "This return leaves the address of `%s` where the caller can "
               "reach it, and `%s` dies when `%s` returns",
               name, name, function);
    }
    break;
  }
  case BOUNDS_CHECK_RACE: {
    char object[96];
    snprintf(object, sizeof(object), site->object_name ? "`%s`" : "%s",
             site->object_name ? site->object_name : "the block it points into");
    f->note_location = site->note_location;
    f->suggestion = "Give each pass its own bytes, or combine into a local "
                    "accumulator the loop folds after the threads join";
    snprintf(f->message, sizeof(f->message),
             certain ? "Every two passes of this @parallel loop touch the same "
                       "bytes of %s: one writes here while the other %s them"
                     : "Two passes of this @parallel loop can touch the same "
                       "bytes of %s: one writes here while the other %s them",
             object, site->what ? site->what : "writes");
    snprintf(f->note, sizeof(f->note), "the other pass %s them here",
             site->what ? site->what : "writes");
    break;
  }
  case BOUNDS_CHECK_UNWRITTEN:
    write_unwritten(site, f, origin);
    break;
  default:
    f->certain = 0;
    f->note_location = site->note_location;
    f->suggestion = "Free the block before the last pointer to it goes away, "
                    "or hand the pointer to the caller";
    if (site->what && strcmp(site->what, "pass") == 0) {
      snprintf(f->message, sizeof(f->message),
               "The block allocated here is never freed: each pass of the "
               "loop drops the last pointer to it");
    } else if (site->what && strcmp(site->what, "overwrite") == 0) {
      snprintf(f->message, sizeof(f->message),
               "The block allocated here is never freed: line %zu overwrites "
               "the last pointer to it",
               site->note_location.line);
    } else {
      snprintf(f->message, sizeof(f->message),
               "The block allocated here is never freed: the return at line "
               "%zu drops the last pointer to it",
               site->note_location.line);
    }
    snprintf(f->note, sizeof(f->note), "the last pointer to it goes away here");
    break;
  }
}

static void check_temporal(Query *q) {
  SmtCtx *ctx = q->ctx;
  const BoundsSite *site = q->site;
  SmtTerm fault = site->fault;
  if (!fault || fault == smt_false(ctx)) {
    return;
  }
  SmtTerm key = smt_and(ctx, site->reach, fault);
  if (!site->callee && holds(&q->asked, key)) {
    return;
  }
  push(&q->asked, key);
  SmtTerm premise = smt_and(ctx, site->reach, q->f->facts);
  SmtTerm close = relevant(q, premise, fault);
  SmtTerm bad = smt_and(ctx, close, fault);
  if (!sample_satisfies(q, bad) &&
      ask(q, smt_not(ctx, bad), NULL, 0) != SMT_SAT) {
    return;
  }
  int certain = !site->replayed &&
                (site->kind == BOUNDS_CHECK_RACE
                     ? implied(q, smt_and(ctx, premise, site->extent),
                               site->index)
                     : implied(q, premise, fault));
  if (!certain && (site->kind == BOUNDS_CHECK_LEAK ||
                   site->kind == BOUNDS_CHECK_UNWRITTEN)) {
    return;
  }
  SmtTerm whole = smt_and(ctx, premise, fault);
  if (whole != bad && ask(q, smt_not(ctx, whole), NULL, 0) == SMT_UNSAT) {
    return;
  }
  IRBoundsFinding finding;
  write_temporal(q, certain, &finding);
  defer_action(q, 0, &finding, finding.location, finding.code, 0);
}

static SmtTerm ordinary_parameters(const BoundsFunction *f) {
  SmtCtx *ctx = f->ctx;
  SmtTerm all = smt_true(ctx);
  SmtTerm low = smt_bv_i64(ctx, 64, -BOUNDS_ORDINARY);
  SmtTerm high = smt_bv_i64(ctx, 64, BOUNDS_ORDINARY);
  for (size_t i = 0; i < f->function->parameter_count; i++) {
    const char *type = f->function->parameter_types
                           ? f->function->parameter_types[i]
                           : NULL;
    SmtTerm p = f->parameters[i];
    if (type && strcmp(type, "int64") == 0) {
      all = smt_and(ctx, all,
                    smt_and(ctx, smt_mk2(ctx, SMT_K_BVSLE, low, p),
                            smt_mk2(ctx, SMT_K_BVSLE, p, high)));
    } else if (type && strcmp(type, "uint64") == 0) {
      all = smt_and(ctx, all, smt_mk2(ctx, SMT_K_BVULE, p, high));
    }
  }
  return all;
}

static SmtTerm carried_reach(const Query *q, SmtTerm reach) {
  SmtCtx *ctx = q->ctx;
  if (bounds_vars_within(ctx, reach, "p:", "k:")) {
    return reach;
  }
  Terms parts = {0};
  conjuncts(ctx, reach, &parts);
  SmtTerm kept = smt_true(ctx);
  for (size_t i = 0; i < parts.count && kept; i++) {
    SmtTerm part = parts.items[i];
    if (bounds_vars_within(ctx, part, "p:", "k:")) {
      kept = smt_and(ctx, kept, part);
    } else if (!implied(q, q->f->facts, part)) {
      kept = 0;
    }
  }
  drop(&parts);
  return kept;
}

static SmtTerm site_carries(const Query *q, const BoundsSite *site) {
  SmtCtx *ctx = q->ctx;
  if (site->kind != BOUNDS_CHECK_INDEX) {
    return 0;
  }
  int through_parameter =
      site->object != BOUNDS_NO_OBJECT &&
      q->f->objects[site->object].kind == BOUNDS_PARAMETER;
  if (!through_parameter &&
      (!site->extent || !bounds_vars_within(ctx, site->extent, "p:", NULL) ||
       (bounds_vars_within(ctx, site->index, "k:", NULL) &&
        (!site->length ||
         bounds_vars_within(ctx, site->length, "k:", NULL))))) {
    return 0;
  }
  if (!bounds_vars_within(ctx, site->index, "p:", "k:") ||
      (site->length && !bounds_vars_within(ctx, site->length, "p:", "k:"))) {
    return 0;
  }
  return carried_reach(q, site->reach);
}

static int carry_site(Query *q, BoundsSummary *s, const BoundsSite *site,
                      SmtTerm reach) {
  SmtCtx *to = q->summary_ctx;
  Terms passes = {0};
  for (size_t i = 0; i < site->pass_count; i++) {
    push(&passes, site->passes[i]);
  }
  for (size_t id = site->loop; id; id = q->f->loops[id - 1u].parent) {
    if (!loop_exact(q, id)) {
      drop(&passes);
      return 0;
    }
    push(&passes, q->f->loops[id - 1u].pass);
  }
  s->sites = bounds_room(s->sites, s->site_count, sizeof(*s->sites));
  BoundsSummarySite *out = &s->sites[s->site_count++];
  memset(out, 0, sizeof(*out));
  BoundsTermMap map = {0};
  for (size_t p = 0; p < s->parameter_count; p++) {
    bounds_map_put(&map, q->f->parameters[p], s->parameters[p]);
  }
  for (size_t i = 0; i < passes.count; i++) {
    passes.items[i] = bounds_copy_term(q->ctx, to, passes.items[i], &map);
  }
  out->object_parameter = -1;
  if (site->object != BOUNDS_NO_OBJECT &&
      q->f->objects[site->object].kind == BOUNDS_PARAMETER) {
    out->object_parameter = (int)q->f->objects[site->object].parameter;
  } else {
    out->extent = bounds_copy_term(q->ctx, to, site->extent, &map);
    out->object_name = site->object_name;
  }
  out->index = bounds_copy_term(q->ctx, to, site->index, &map);
  out->reach = bounds_copy_term(q->ctx, to, reach, &map);
  out->width = site->width;
  if (site->length) {
    out->length = bounds_copy_term(q->ctx, to, site->length, &map);
  }
  out->store = site->store;
  out->text = site->text;
  out->function = site->function;
  out->location = site->location;
  out->marker = site->callee ? 0 : site->marker;
  out->passes = passes.items;
  out->pass_count = passes.count;
  bounds_map_free(&map);
  return 1;
}

static void carry_result(Query *q, BoundsSummary *s) {
  const BoundsFunction *f = q->f;
  SmtCtx *ctx = q->ctx;
  SmtTerm out = 0;
  if (!f->return_count) {
    return;
  }
  size_t fallback = 0, unclear = 0;
  for (size_t i = 0; i < f->return_count; i++) {
    if (!bounds_vars_within(ctx, f->returns[i].reach, "p:", "o:")) {
      fallback = i;
      unclear++;
    }
  }
  int object = f->returns[fallback].value.object;
  for (size_t n = 0; n < f->return_count && unclear <= 1u; n++) {
    size_t i = n ? n - (n <= fallback) : fallback;
    const BoundsReturn *r = &f->returns[i];
    if (r->value.object != object || !r->value.term ||
        !bounds_vars_within(ctx, r->value.term, "p:", "o:")) {
      return;
    }
    out = n ? smt_ite(ctx, r->reach, r->value.term, out) : r->value.term;
  }
  if (unclear > 1u) {
    return;
  }
  int global = object != BOUNDS_NO_OBJECT &&
               f->objects[object].kind == BOUNDS_GLOBAL &&
               f->objects[object].name;
  if (!out || (object != BOUNDS_NO_OBJECT && !global &&
               f->objects[object].kind != BOUNDS_PARAMETER)) {
    return;
  }
  BoundsTermMap map = {0};
  for (size_t p = 0; p < s->parameter_count; p++) {
    bounds_map_put(&map, f->parameters[p], s->parameters[p]);
  }
  s->result = bounds_copy_term(ctx, q->summary_ctx, out, &map);
  s->result_parameter = object == BOUNDS_NO_OBJECT || global
                            ? -1
                            : (int)f->objects[object].parameter;
  s->result_global = global ? f->objects[object].name : NULL;
  s->returns_known = 1;
  bounds_map_free(&map);
}

static void carry_fields(Query *q, BoundsSummary *s) {
  const BoundsFunction *f = q->f;
  SmtCtx *ctx = q->ctx;
  if (!f->return_count) {
    return;
  }
  const BoundsReturn *first = &f->returns[0];
  BoundsTermMap map = {0};
  for (size_t p = 0; p < s->parameter_count; p++) {
    bounds_map_put(&map, f->parameters[p], s->parameters[p]);
  }
  for (int k = 0; k < first->field_count; k++) {
    const BoundsField *field = &first->fields[k];
    SmtTerm term = field->term;
    int same = 1;
    for (size_t i = 1; i < f->return_count && same; i++) {
      const BoundsReturn *r = &f->returns[i];
      int found = 0;
      for (int j = 0; j < r->field_count && !found; j++) {
        const BoundsField *other = &r->fields[j];
        if (other->offset != field->offset ||
            (other->dead == NULL) != (field->dead == NULL) ||
            (field->dead && strcmp(other->dead, field->dead) != 0) ||
            other->path.parameter != field->path.parameter ||
            other->path.global != field->path.global ||
            other->path.depth != field->path.depth ||
            memcmp(other->path.offset, field->path.offset,
                   sizeof(field->path.offset)) != 0) {
          continue;
        }
        found = 1;
        if (!term || !other->term ||
            !bounds_vars_within(ctx, r->reach, "p:", NULL)) {
          term = 0;
        } else if (other->term != term) {
          term = smt_ite(ctx, r->reach, other->term, term);
        }
      }
      same = found;
    }
    if (!same) {
      continue;
    }
    BoundsField *out = &s->fields[s->field_count++];
    *out = *field;
    out->term = term ? bounds_copy_term(ctx, q->summary_ctx, term, &map)
                     : 0;
  }
  bounds_map_free(&map);
}

static SmtTerm guard_definitions(const BoundsFunction *f, SmtTerm t) {
  SmtCtx *ctx = f->ctx;
  Terms work = {0}, seen = {0};
  SmtTerm out = smt_true(ctx);
  push(&work, t);
  while (work.count) {
    SmtTerm *vars;
    unsigned n = bounds_free_vars(ctx, work.items[--work.count], &vars);
    for (unsigned i = 0; i < n; i++) {
      size_t at = join_of(f, vars[i]);
      if (at == (size_t)-1 || holds(&seen, vars[i])) {
        continue;
      }
      push(&seen, vars[i]);
      out = smt_and(ctx, out, smt_iff(ctx, vars[i], f->join_reach[at]));
      push(&work, f->join_reach[at]);
    }
    free(vars);
  }
  drop(&work);
  drop(&seen);
  return out;
}

static int returns_constant(SmtCtx *ctx, const BoundsReturn *returned) {
  return returned->value.object == BOUNDS_NO_OBJECT && returned->value.term &&
         smt_term_is_const(ctx, returned->value.term);
}

static SmtTerm result_when(Query *q, SmtTerm reach) {
  const BoundsFunction *f = q->f;
  SmtCtx *ctx = q->ctx;
  size_t constant_end = f->return_count;
  while (constant_end > 0 && !returns_constant(ctx, &f->returns[constant_end - 1])) {
    constant_end--;
  }

  SmtTerm only = 0;
  for (size_t i = 0; i < f->return_count && (only || i < constant_end); i++) {
    const BoundsReturn *r = &f->returns[i];
    if (only && r->value.object == BOUNDS_NO_OBJECT && r->value.term == only) {
      continue;
    }

    SmtTerm part = smt_and(ctx, reach, r->reach);
    SmtTerm both = smt_and(ctx, part, f->facts);
    if (ask_part(q, smt_not(ctx, both), part, NULL, 0) != SMT_SAT) {
      continue;
    }

    if (!returns_constant(ctx, r) || (only && only != r->value.term)) {
      return 0;
    }
    only = r->value.term;
  }
  return only;
}

static SmtTerm carried_part(Query *q, SmtTerm reach) {
  SmtCtx *ctx = q->ctx;
  Terms parts = {0};
  conjuncts(ctx, reach, &parts);
  SmtTerm kept = smt_true(ctx);
  for (size_t i = 0; i < parts.count; i++) {
    if (bounds_vars_within(ctx, parts.items[i], "p:", "g:")) {
      kept = smt_and(ctx, kept, parts.items[i]);
    }
  }
  drop(&parts);
  return kept;
}

static void carry_events(Query *q, BoundsSummary *s, const BoundsPathEvent *in,
                         size_t n, BoundsPathEvent **out, size_t *count) {
  SmtCtx *to = q->summary_ctx;
  if (!n) {
    return;
  }
  BoundsTermMap map = {0};
  for (size_t p = 0; p < s->parameter_count; p++) {
    bounds_map_put(&map, q->f->parameters[p], s->parameters[p]);
  }
  *out = malloc(n * sizeof(BoundsPathEvent));
  for (size_t i = 0; i < n; i++) {
    BoundsPathEvent *ev = &(*out)[(*count)++];
    *ev = in[i];
    ev->defined = 0;
    ev->result_when = 0;
    ev->reach = smt_true(to);
    if (in[i].reach == smt_true(q->ctx) ||
        implied(q, q->f->facts, in[i].reach)) {
      continue;
    }
    SmtTerm defined = guard_definitions(q->f, in[i].reach);
    if (!bounds_vars_within(q->ctx, smt_and(q->ctx, defined, in[i].reach),
                            "p:", "g:")) {
      ev->maybe = 1;
      SmtTerm value = result_when(q, in[i].reach);
      ev->result_when = value ? bounds_copy_term(q->ctx, to, value, &map) : 0;
      ev->reach = bounds_copy_term(q->ctx, to, carried_part(q, in[i].reach),
                                   &map);
      continue;
    }
    ev->reach = bounds_copy_term(q->ctx, to, in[i].reach, &map);
    ev->defined = defined == smt_true(q->ctx)
                      ? 0
                      : bounds_copy_term(q->ctx, to, defined, &map);
  }
  bounds_map_free(&map);
}

static int returns_pointer(const IRFunction *f) {
  const char *type = f->return_type_name;
  size_t n = type ? strlen(type) : 0;
  return n && (type[n - 1u] == '*' || strcmp(type, "rawptr") == 0 ||
               strcmp(type, "cstring") == 0);
}

static int result_null(Query *q, BoundsSummary *s) {
  const BoundsFunction *f = q->f;
  SmtCtx *ctx = q->ctx;
  size_t nulls = 0, live = 0;
  SmtTerm when = smt_false(ctx);
  if (!returns_pointer(f->function)) {
    return 0;
  }
  for (size_t i = 0; i < f->return_count; i++) {
    const BoundsReturn *r = &f->returns[i];
    uint64_t words[4] = {0};
    if (r->reach == smt_false(ctx)) {
      continue;
    }
    live++;
    if (r->value.object == BOUNDS_NO_OBJECT && r->value.term &&
        smt_term_is_const(ctx, r->value.term) &&
        smt_term_const_words(ctx, r->value.term, words) && words[0] < 4096u) {
      nulls++;
      when = smt_or(ctx, when, r->reach);
    }
  }
  if (!nulls) {
    return 0;
  }
  if (nulls == live) {
    return 2;
  }
  BoundsPathEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.reach = when;
  BoundsPathEvent *kept = NULL;
  size_t count = 0;
  carry_events(q, s, &ev, 1, &kept, &count);
  if (kept[0].maybe) {
    free(kept);
    return 0;
  }
  s->null_when = kept;
  return 1;
}

static int returns_fresh(const Query *q) {
  const BoundsFunction *f = q->f;
  int fresh = 0;
  if (!returns_pointer(f->function)) {
    return 0;
  }
  for (size_t i = 0; i < f->return_count; i++) {
    const BoundsReturn *r = &f->returns[i];
    uint64_t words[4] = {0};
    if (r->reach == smt_false(q->ctx)) {
      continue;
    }
    int object = r->value.object;
    if (object != BOUNDS_NO_OBJECT && f->objects[object].kind == BOUNDS_HEAP &&
        r->fresh && r->value.term &&
        smt_term_const_words(q->ctx, r->value.term, words) && words[0] == 0) {
      fresh = 1;
    } else if (object != BOUNDS_NO_OBJECT || !r->value.term ||
               !smt_term_is_const(q->ctx, r->value.term) ||
               !smt_term_const_words(q->ctx, r->value.term, words) ||
               words[0] != 0) {
      return 0;
    }
  }
  return fresh;
}

static void carry_entries(Query *q, BoundsSummary *s) {
  const BoundsFunction *f = q->f;
  if (!f->entry_count) {
    return;
  }
  BoundsTermMap map = {0};
  s->entries = malloc(f->entry_count * sizeof(BoundsEntry));
  for (size_t i = 0; i < f->entry_count; i++) {
    s->entries[i] = f->entries[i];
    s->entries[i].var =
        bounds_copy_term(q->ctx, q->summary_ctx, f->entries[i].var, &map);
  }
  s->entry_count = f->entry_count;
  bounds_map_free(&map);
}

static const BoundsOut *out_at(const BoundsReturn *r, const BoundsOut *like) {
  for (int i = 0; i < r->out_count; i++) {
    const BoundsOut *o = &r->outs[i];
    if (o->parameter == like->parameter && o->offset == like->offset &&
        o->size == like->size) {
      return o;
    }
  }
  return NULL;
}

static void carry_outs(Query *q, BoundsSummary *s) {
  const BoundsFunction *f = q->f;
  const BoundsReturn *first = NULL;
  for (size_t i = 0; i < f->return_count; i++) {
    const BoundsReturn *r = &f->returns[i];
    if (r->reach == smt_false(q->ctx)) {
      continue;
    }
    if (!first || (!first->out_count && r->out_count)) {
      first = r;
    }
  }
  if (!first) {
    return;
  }
  BoundsTermMap map = {0};
  for (size_t p = 0; p < s->parameter_count; p++) {
    bounds_map_put(&map, q->f->parameters[p], s->parameters[p]);
  }
  for (int k = 0; k < first->out_count && s->out_count < BOUNDS_OUTS; k++) {
    const BoundsOut *like = &first->outs[k];
    int same = 1;
    for (size_t i = 0; i < f->return_count && same; i++) {
      const BoundsReturn *r = &f->returns[i];
      uint64_t words[4] = {0};
      if (r->reach == smt_false(q->ctx)) {
        continue;
      }
      if (like->parameter < 0 && r->value.object == BOUNDS_NO_OBJECT &&
          r->value.term && smt_term_is_const(q->ctx, r->value.term) &&
          smt_term_const_words(q->ctx, r->value.term, words) && words[0] == 0) {
        continue;
      }
      const BoundsOut *o = out_at(r, like);
      same = o && o->term == like->term;
    }
    if (!same) {
      continue;
    }
    BoundsOut *out = &s->outs[s->out_count++];
    *out = *like;
    out->term = bounds_copy_term(q->ctx, q->summary_ctx, like->term, &map);
  }
  bounds_map_free(&map);
}

static int result_nullable(const Query *q) {
  const BoundsFunction *f = q->f;
  for (size_t i = 0; i < f->return_count; i++) {
    const BoundsReturn *r = &f->returns[i];
    uint64_t words[4] = {0};
    if (r->reach == smt_false(q->ctx)) {
      continue;
    }
    if (r->unchecked ||
        (r->value.object == BOUNDS_NO_OBJECT && r->value.term &&
         smt_term_is_const(q->ctx, r->value.term) &&
         smt_term_const_words(q->ctx, r->value.term, words) && words[0] == 0)) {
      return 1;
    }
  }
  return 0;
}

static void carry_size(Query *q, BoundsSummary *s) {
  const BoundsFunction *f = q->f;
  SmtTerm size = 0;
  for (size_t i = 0; i < f->return_count; i++) {
    const BoundsReturn *r = &f->returns[i];
    int object = r->value.object;
    if (r->reach == smt_false(q->ctx) || object == BOUNDS_NO_OBJECT) {
      continue;
    }
    const BoundsObject *o = &f->objects[object];
    if (o->kind != BOUNDS_HEAP || !o->size || (size && size != o->size)) {
      return;
    }
    size = o->size;
  }
  if (!size || !bounds_vars_within(q->ctx, size, "p:", NULL)) {
    return;
  }
  BoundsTermMap map = {0};
  for (size_t p = 0; p < s->parameter_count; p++) {
    bounds_map_put(&map, q->f->parameters[p], s->parameters[p]);
  }
  s->result_size = bounds_copy_term(q->ctx, q->summary_ctx, size, &map);
  bounds_map_free(&map);
}

static void write_summary(Query *q, BoundsSummary *s) {
  SmtCtx *to = q->summary_ctx;
  s->parameter_count = q->f->function->parameter_count;
  s->parameters = malloc((s->parameter_count + 1u) * sizeof(SmtTerm));
  for (size_t p = 0; p < s->parameter_count; p++) {
    char name[48];
    snprintf(name, sizeof(name), "p:%zu", p);
    s->parameters[p] = smt_var(to, name, smt_bv_sort(to, 64));
  }
  s->writes_shared = q->f->writes_shared;
  if (q->f->written_global_count) {
    s->written_globals =
        malloc(q->f->written_global_count * sizeof(const char *));
    memcpy(s->written_globals, q->f->written_globals,
           q->f->written_global_count * sizeof(const char *));
    s->written_global_count = q->f->written_global_count;
  }
  s->writes_argument = malloc(s->parameter_count + 1u);
  memcpy(s->writes_argument, q->f->writes_argument, s->parameter_count);
  s->exact_writes = calloc(s->parameter_count + 1u, 1);
  for (size_t p = 0; p < s->parameter_count; p++) {
    s->exact_writes[p] = q->f->writes_argument[p] && !q->f->inexact_writes[p];
  }
  for (size_t i = 0; i < q->f->site_count; i++) {
    const BoundsSite *site = &q->f->sites[i];
    SmtTerm reach = site_carries(q, site);
    if (!(reach && carry_site(q, s, site, reach)) &&
        site->kind == BOUNDS_CHECK_INDEX && site->store &&
               site->object != BOUNDS_NO_OBJECT &&
               q->f->objects[site->object].kind == BOUNDS_PARAMETER) {
      s->exact_writes[q->f->objects[site->object].parameter] = 0;
    }
  }
  carry_entries(q, s);
  carry_result(q, s);
  carry_fields(q, s);
  carry_outs(q, s);
  s->result_null = result_null(q, s);
  s->returns_pointer = returns_pointer(q->f->function);
  s->returns_fresh = returns_fresh(q);
  if (s->returns_fresh) {
    carry_size(q, s);
    s->result_nullable = s->result_null == 0 && result_nullable(q);
  }
  carry_events(q, s, q->f->frees, q->f->free_count, &s->frees, &s->free_count);
  carry_events(q, s, q->f->uses, q->f->use_count, &s->uses, &s->use_count);
  carry_events(q, s, q->f->keeps, q->f->keep_count, &s->keeps, &s->keep_count);
  s->ready = 1;
}

static void check_function(Bounds *b, BoundsWork *w) {
  BoundsFunction f;
  memset(&f, 0, sizeof(f));
  f.program = b->program;
  f.function = b->program->functions[w->function];
  f.summaries = &b->summaries;
  f.order = w->order;
  f.ctx = smt_ctx_new();
  const BoundsSummary *prior = &b->summaries.items[w->function];
  memset(&w->summary, 0, sizeof(w->summary));
  w->summary.may_exit = prior->may_exit;
  w->summary.never_returns = prior->never_returns;
  if (b->proofs && w->function < b->proofs->function_count && f.function) {
    free(b->proofs->proven[w->function]);
    b->proofs->proven[w->function] =
        calloc(f.function->instruction_count + 1u, 1);
  }
  if (bounds_encode(&f)) {
    Query q;
    FactIndex index;
    memset(&q, 0, sizeof(q));
    memset(&index, 0, sizeof(index));
    w->stage = smt_ctx_new();
    q.bounds = b;
    q.work = w;
    q.summary_ctx = w->stage;
    q.fact_index = &index;
    q.f = &f;
    q.ctx = f.ctx;
    q.ordinary = ordinary_parameters(&f);
    for (size_t i = 0; i < f.site_count; i++) {
      q.site = &f.sites[i];
      if (q.site->kind == BOUNDS_CHECK_INDEX) {
        check_site(&q);
      } else {
        check_temporal(&q);
      }
    }
    write_summary(&q, &w->summary);
    w->encoded = 1;
    drop(&q.passes);
    drop(&q.loops);
    drop(&q.asked);
    drop(&q.safe);
    bounds_map_free(&q.verdicts);
    index_free(&index);
  }
  bounds_function_free(&f);
}

static size_t visit_callees_first(Bounds *b, unsigned char *state, size_t root,
                                  size_t *order, size_t count) {
  size_t n = b->program->function_count, depth = 0;
  size_t *stack = malloc((n + 1u) * sizeof(size_t));
  size_t *next = calloc(n + 1u, sizeof(size_t));
  stack[depth++] = root;
  state[root] = 1;
  while (depth) {
    size_t at = stack[depth - 1u];
    const IRFunction *f = b->program->functions[at];
    size_t callee = n;
    while (f && next[at] < f->instruction_count && callee == n) {
      const IRInstruction *insn = &f->instructions[next[at]++];
      BoundsSummary *s =
          insn->op == IR_OP_CALL && insn->text
              ? bounds_summary_of(&b->summaries, insn->text)
              : NULL;
      if (s && !state[s - b->summaries.items]) {
        callee = (size_t)(s - b->summaries.items);
      }
    }
    if (callee != n) {
      state[callee] = 1;
      stack[depth++] = callee;
      continue;
    }
    depth--;
    if (can_encode(f)) {
      order[count++] = at;
    }
  }
  free(stack);
  free(next);
  return count;
}

static size_t named_function(Bounds *b, const IROperand *op) {
  if (!op || (op->kind != IR_OPERAND_SYMBOL && op->kind != IR_OPERAND_TEMP) ||
      !op->name) {
    return (size_t)-1;
  }
  BoundsSummary *s = bounds_summary_of(&b->summaries, op->name);
  return s ? (size_t)(s - b->summaries.items) : (size_t)-1;
}

static void add_dependency(const size_t *position, size_t at, size_t other,
                           size_t *deps, size_t *count, size_t *seen,
                           size_t stamp) {
  if (other == (size_t)-1 || position[other] == (size_t)-1 ||
      position[other] >= position[at] || seen[other] == stamp) {
    return;
  }
  seen[other] = stamp;
  deps[(*count)++] = position[other];
}

static size_t dependencies_of(Bounds *b, const size_t *position, size_t at,
                              size_t *deps, size_t *seen) {
  const IRFunction *f = b->program->functions[at];
  size_t count = 0, stamp = at + 1u;
  for (size_t i = 0; f && i < f->instruction_count; i++) {
    const IRInstruction *insn = &f->instructions[i];
    BoundsSummary *s =
        insn->text ? bounds_summary_of(&b->summaries, insn->text) : NULL;
    if (s) {
      add_dependency(position, at, (size_t)(s - b->summaries.items), deps,
                     &count, seen, stamp);
    }
    const IROperand *ops[3] = {&insn->lhs, &insn->rhs, &insn->dest};
    for (int k = 0; k < 3; k++) {
      add_dependency(position, at, named_function(b, ops[k]), deps, &count,
                     seen, stamp);
    }
    for (size_t k = 0; k < insn->argument_count; k++) {
      add_dependency(position, at, named_function(b, &insn->arguments[k]),
                     deps, &count, seen, stamp);
    }
  }
  return count;
}

static void event_vars(SmtCtx *ctx, BoundsPathEvent *events, size_t count) {
  for (size_t i = 0; i < count; i++) {
    BoundsPathEvent *ev = &events[i];
    SmtTerm parts[2] = {ev->reach, ev->defined};
    for (int k = 0; k < 2; k++) {
      SmtTerm *vars = NULL;
      unsigned n = parts[k] ? bounds_free_vars(ctx, parts[k], &vars) : 0;
      SmtTerm *grown =
          realloc(ev->vars, (ev->var_count + n + 1u) * sizeof(SmtTerm));
      if (grown) {
        ev->vars = grown;
        memcpy(ev->vars + ev->var_count, vars, n * sizeof(SmtTerm));
        ev->var_count += n;
      }
      free(vars);
    }
  }
}

static void free_events(BoundsPathEvent *events, size_t count) {
  for (size_t i = 0; i < count; i++) {
    free(events[i].vars);
  }
  free(events);
}

static void summary_release(BoundsSummary *s) {
  for (size_t k = 0; k < s->site_count; k++) {
    free(s->sites[k].passes);
  }
  free(s->sites);
  free(s->parameters);
  free(s->writes_argument);
  free(s->exact_writes);
  free(s->entries);
  free_events(s->frees, s->free_count);
  free_events(s->uses, s->use_count);
  free_events(s->keeps, s->keep_count);
  free_events(s->null_when, s->null_when ? 1u : 0u);
  free(s->written_globals);
  if (s->ctx) {
    smt_ctx_free(s->ctx);
  }
}

static void publish(Bounds *b, BoundsWork *w) {
  BoundsSummary *s = &w->summary;
  event_vars(w->stage, s->null_when, s->null_when ? 1u : 0u);
  event_vars(w->stage, s->frees, s->free_count);
  event_vars(w->stage, s->uses, s->use_count);
  event_vars(w->stage, s->keeps, s->keep_count);
  int empty = !s->site_count && !s->result && !s->field_count &&
              !s->null_when && !s->free_count && !s->use_count &&
              !s->keep_count && !s->result_size && !s->out_count;
  if (empty) {
    smt_ctx_free(w->stage);
    s->ctx = NULL;
  } else {
    smt_ctx_shrink(w->stage);
    s->ctx = w->stage;
  }
  s->order = w->order;
  w->stage = NULL;
  BoundsSummary *out = &b->summaries.items[w->function];
  summary_release(out);
  size_t copied_from = offsetof(BoundsSummary, order);
  memcpy((char *)out + copied_from, (const char *)s + copied_from, sizeof(*s) - copied_from);
  __atomic_store_n(&out->ready, 1, __ATOMIC_RELEASE);
}

static void replay_actions(Bounds *b, BoundsWork *w) {
  for (size_t i = 0; i < w->action_count; i++) {
    BoundsAction *a = &w->actions[i];
    if (a->hold) {
      hold_call(b, a->at, &a->finding);
    } else if (!already_reported(b, &a->at, a->text, a->bounds)) {
      b->report(b->context, &a->finding);
    }
  }
  free(w->actions);
  w->actions = NULL;
}

#if defined(_WIN32) || defined(_WIN64)
typedef struct {
  unsigned long oem;
  unsigned long page_size;
  void *lowest;
  void *highest;
  unsigned long long mask;
  unsigned long processors;
  unsigned long processor_type;
  unsigned long granularity;
  unsigned short level;
  unsigned short revision;
} BoundsSystemInfo;

__declspec(dllimport) void __stdcall GetSystemInfo(BoundsSystemInfo *info);
__declspec(dllimport) void *__stdcall CreateThread(
    void *attributes, size_t stack_size,
    unsigned long(__stdcall *start)(void *), void *argument,
    unsigned long flags, unsigned long *thread_id);
__declspec(dllimport) unsigned long __stdcall WaitForSingleObject(
    void *handle, unsigned long milliseconds);
__declspec(dllimport) int __stdcall CloseHandle(void *handle);
__declspec(dllimport) void __stdcall Sleep(unsigned long milliseconds);
#else
long long mtlc_host_thread_create(void *attributes, unsigned long long stack,
                                  unsigned (*start)(void *), void *argument,
                                  unsigned flags, unsigned *thread_id);
unsigned mtlc_host_thread_wait(long long handle, unsigned milliseconds);
int mtlc_host_thread_close(long long handle);
void mettle_thread_sleep_ms(unsigned milliseconds);
unsigned mtlc_host_thread_hardware_count(void);
#endif

#define BOUNDS_STACK (64u << 20)
#define BOUNDS_UNROLL 4u

typedef struct {
  Bounds *b;
  BoundsWork *items;
  size_t count;
  size_t *waiting;
  size_t **dependents;
  size_t *dependent_count;
  size_t *ready;
  size_t ready_count;
  uint64_t *priority;
  char queue_lock;
  size_t finished;
} BoundsPool;

static void bounds_pause(unsigned spins) {
  if (spins < 64u) {
    return;
  }
#if defined(_WIN32) || defined(_WIN64)
  Sleep(spins < 4096u ? 0u : 1u);
#else
  mettle_thread_sleep_ms(spins < 4096u ? 0u : 1u);
#endif
}

static void queue_lock(BoundsPool *p) {
  unsigned spins = 0;
  while (__atomic_test_and_set(&p->queue_lock, __ATOMIC_ACQUIRE)) {
    bounds_pause(spins++);
  }
}

static void queue_unlock(BoundsPool *p) {
  __atomic_clear(&p->queue_lock, __ATOMIC_RELEASE);
}

static int ready_before(const BoundsPool *pool, size_t first, size_t second) {
  return pool->priority[first] != pool->priority[second]
             ? pool->priority[first] > pool->priority[second]
             : first < second;
}

static void heap_push(BoundsPool *pool, size_t item) {
  size_t position = pool->ready_count++;
  while (position && ready_before(pool, item, pool->ready[(position - 1u) / 2u])) {
    pool->ready[position] = pool->ready[(position - 1u) / 2u];
    position = (position - 1u) / 2u;
  }

  pool->ready[position] = item;
}

static size_t heap_pop(BoundsPool *pool) {
  size_t top = pool->ready[0];
  size_t last = pool->ready[--pool->ready_count];
  size_t position = 0;

  for (;;) {
    size_t child = 2u * position + 1u;
    if (child >= pool->ready_count) {
      break;
    }

    if (child + 1u < pool->ready_count &&
        ready_before(pool, pool->ready[child + 1u], pool->ready[child])) {
      child++;
    }

    if (!ready_before(pool, pool->ready[child], last)) {
      break;
    }

    pool->ready[position] = pool->ready[child];
    position = child;
  }

  if (pool->ready_count) {
    pool->ready[position] = last;
  }

  return top;
}

static int take_ready(BoundsPool *p, size_t *out) {
  queue_lock(p);
  int found = p->ready_count > 0;
  if (found) {
    *out = heap_pop(p);
  }
  queue_unlock(p);
  return found;
}

static void push_ready(BoundsPool *p, size_t item) {
  queue_lock(p);
  heap_push(p, item);
  queue_unlock(p);
}

static int calls_itself(const IRFunction *f) {
  for (size_t i = 0; f && f->name && i < f->instruction_count; i++) {
    const IRInstruction *insn = &f->instructions[i];
    if (insn->op == IR_OP_CALL && insn->text && strcmp(insn->text, f->name) == 0) {
      return 1;
    }
  }
  return 0;
}

static void clear_summary(BoundsSummary *s) {
  int may_exit = s->may_exit, never_returns = s->never_returns;
  summary_release(s);
  memset(s, 0, sizeof(*s));
  s->may_exit = may_exit;
  s->never_returns = never_returns;
}

static void blank_summary(Bounds *b, BoundsWork *w) {
  BoundsSummary *s = &b->summaries.items[w->function];
  clear_summary(s);
  s->parameter_count = b->program->functions[w->function]->parameter_count;
  s->parameters = calloc(s->parameter_count + 1u, sizeof(SmtTerm));
  s->writes_argument = calloc(s->parameter_count + 1u, 1);
  s->exact_writes = calloc(s->parameter_count + 1u, 1);
  s->order = w->order ? w->order - 1u : 0;
  __atomic_store_n(&s->ready, 1, __ATOMIC_RELEASE);
}

static void drop_actions(BoundsWork *w) {
  free(w->actions);
  w->actions = NULL;
  w->action_count = 0;
}

static int same_effects(const BoundsSummary *a, const BoundsSummary *b) {
  if (a->writes_shared != b->writes_shared || a->may_exit != b->may_exit ||
      a->never_returns != b->never_returns ||
      a->written_global_count != b->written_global_count ||
      a->free_count != b->free_count || a->use_count != b->use_count ||
      a->keep_count != b->keep_count || !a->null_when != !b->null_when ||
      a->out_count != b->out_count || a->field_count != b->field_count ||
      a->returns_pointer != b->returns_pointer ||
      a->returns_fresh != b->returns_fresh ||
      a->result_nullable != b->result_nullable ||
      a->result_null != b->result_null ||
      a->parameter_count != b->parameter_count) {
    return 0;
  }
  for (size_t i = 0; i < a->written_global_count; i++) {
    if (strcmp(a->written_globals[i], b->written_globals[i]) != 0) {
      return 0;
    }
  }
  for (size_t i = 0; i < a->parameter_count; i++) {
    if (a->writes_argument[i] != b->writes_argument[i] ||
        a->exact_writes[i] != b->exact_writes[i]) {
      return 0;
    }
  }
  return 1;
}

static void finish_item(BoundsPool *p, size_t item) {
  BoundsWork *w = &p->items[item];
  if (w->encoded) {
    publish(p->b, w);
  }
  for (size_t k = 0; k < p->dependent_count[item]; k++) {
    size_t d = p->dependents[item][k];
    if (__atomic_sub_fetch(&p->waiting[d], 1u, __ATOMIC_ACQ_REL) == 0) {
      push_ready(p, d);
    }
  }
  __atomic_fetch_add(&p->finished, 1u, __ATOMIC_ACQ_REL);
}

static unsigned bounds_worker(void *argument) {
  BoundsPool *p = argument;
  unsigned spins = 0;
  while (__atomic_load_n(&p->finished, __ATOMIC_ACQUIRE) < p->count) {
    size_t item;
    if (take_ready(p, &item)) {
      BoundsWork *w = &p->items[item];
      BoundsSummary *own = &p->b->summaries.items[w->function];
      int recursive = calls_itself(p->b->program->functions[w->function]);
      int settled = 0;
      if (recursive) {
        blank_summary(p->b, w);
        settled = 1;
        for (unsigned pass = 1; pass < BOUNDS_UNROLL && settled; pass++) {
          check_function(p->b, w);
          drop_actions(w);
          settled = w->encoded;
          if (settled) {
            publish(p->b, w);
            own->order = w->order ? w->order - 1u : 0;
            w->encoded = 0;
          }
        }
        if (!settled) {
          clear_summary(own);
        }
      }
      check_function(p->b, w);
      if (settled && (!w->encoded || !same_effects(&w->summary, own))) {
        drop_actions(w);
        if (w->encoded) {
          summary_release(&w->summary);
          w->encoded = 0;
        }
        if (w->stage) {
          smt_ctx_free(w->stage);
          w->stage = NULL;
        }
        clear_summary(own);
        check_function(p->b, w);
      }
      finish_item(p, item);
      spins = 0;
    } else {
      bounds_pause(spins++);
    }
  }
  return 0;
}

#if defined(_WIN32) || defined(_WIN64)
static unsigned long __stdcall bounds_thread_entry(void *argument) {
  return bounds_worker(argument);
}
#else
static unsigned bounds_thread_entry(void *argument) {
  unsigned result = bounds_worker(argument);
  ir_thread_caches_release();
  return result;
}
#endif

static unsigned bounds_threads(void) {
  const char *jobs = getenv("METTLE_JOBS");
  if (jobs && *jobs) {
    long n = strtol(jobs, NULL, 10);
    return n > 0 ? (unsigned)n : 1u;
  }
#if defined(_WIN32) || defined(_WIN64)
  BoundsSystemInfo info;
  memset(&info, 0, sizeof(info));
  GetSystemInfo(&info);
  return info.processors ? (unsigned)info.processors : 1u;
#else
  unsigned count = mtlc_host_thread_hardware_count();
  return count ? count : 1u;
#endif
}

typedef struct {
  long long handles[256];
  void *native[256];
  unsigned count;
} BoundsThreads;

static void start_threads(BoundsPool *p, BoundsThreads *t, unsigned want) {
  memset(t, 0, sizeof(*t));
  for (unsigned i = 0; i + 1u < want && i < 256u; i++) {
#if defined(_WIN32) || defined(_WIN64)
    void *handle = CreateThread(NULL, BOUNDS_STACK, bounds_thread_entry, p, 0x10000u, NULL);
    if (!handle) {
      break;
    }
    t->native[t->count++] = handle;
#else
    unsigned id = 0;
    long long handle = mtlc_host_thread_create(NULL, BOUNDS_STACK, bounds_thread_entry, p, 0, &id);
    if (!handle) {
      break;
    }
    t->handles[t->count++] = handle;
#endif
  }
}

static void join_threads(BoundsThreads *t) {
  for (unsigned i = 0; i < t->count; i++) {
#if defined(_WIN32) || defined(_WIN64)
    WaitForSingleObject(t->native[i], 0xffffffffu);
    CloseHandle(t->native[i]);
#else
    mtlc_host_thread_wait(t->handles[i], 0xffffffffu);
    mtlc_host_thread_close(t->handles[i]);
#endif
  }
}

static void check_program(Bounds *b) {
  size_t n = b->program->function_count, count = 0;
  unsigned char *state = calloc(n + 1u, 1);
  size_t *order = malloc((n + 1u) * sizeof(size_t));
  size_t *position = malloc((n + 1u) * sizeof(size_t));
  size_t *seen = calloc(n + 1u, sizeof(size_t));
  size_t *deps = malloc((n + 1u) * sizeof(size_t));
  for (size_t i = 0; i < n; i++) {
    if (b->program->functions[i] && !state[i]) {
      count = visit_callees_first(b, state, i, order, count);
    }
  }
  for (size_t i = 0; i < n; i++) {
    position[i] = (size_t)-1;
  }
  for (size_t k = 0; k < count; k++) {
    position[order[k]] = k;
  }
  BoundsPool pool;
  memset(&pool, 0, sizeof(pool));
  pool.b = b;
  pool.count = count;
  pool.items = calloc(count + 1u, sizeof(BoundsWork));
  pool.waiting = calloc(count + 1u, sizeof(size_t));
  pool.dependents = calloc(count + 1u, sizeof(size_t *));
  pool.dependent_count = calloc(count + 1u, sizeof(size_t));
  pool.ready = malloc((count + 1u) * sizeof(size_t));
  size_t *capacity = calloc(count + 1u, sizeof(size_t));
  for (size_t k = 0; k < count; k++) {
    pool.items[k].function = order[k];
    pool.items[k].order = k;
    size_t m = dependencies_of(b, position, order[k], deps, seen);
    pool.waiting[k] = m;
    for (size_t j = 0; j < m; j++) {
      size_t d = deps[j];
      if (pool.dependent_count[d] == capacity[d]) {
        capacity[d] = capacity[d] ? capacity[d] * 2u : 4u;
        pool.dependents[d] =
            realloc(pool.dependents[d], capacity[d] * sizeof(size_t));
      }
      pool.dependents[d][pool.dependent_count[d]++] = k;
    }
  }

  pool.priority = calloc(count + 1u, sizeof(uint64_t));
  for (size_t item = count; item-- > 0;) {
    uint64_t longest = 0;
    for (size_t index = 0; index < pool.dependent_count[item]; index++) {
      uint64_t after = pool.priority[pool.dependents[item][index]];
      longest = after > longest ? after : longest;
    }

    pool.priority[item] = longest + b->program->functions[order[item]]->instruction_count + 1u;
  }

  for (size_t k = 0; k < count; k++) {
    if (!pool.waiting[k]) {
      heap_push(&pool, k);
    }
  }
  ir_program_lookup_type(b->program, "");
  ir_program_lookup_symbol(b->program, "");
  unsigned threads = bounds_threads();
  BoundsThreads helpers;
  start_threads(&pool, &helpers, threads < count ? threads : (unsigned)count);
  bounds_worker(&pool);
  join_threads(&helpers);
  for (size_t k = 0; k < count; k++) {
    replay_actions(b, &pool.items[k]);
    free(pool.dependents[k]);
  }
  free(pool.items);
  free(pool.waiting);
  free(pool.dependents);
  free(pool.dependent_count);
  free(pool.ready);
  free(pool.priority);
  free(capacity);
  free(deps);
  free(seen);
  free(position);
  free(order);
  free(state);
}

static void open_summaries(Bounds *b) {
  BoundsSummaries *s = &b->summaries;
  size_t n = b->program->function_count, cap = 16;
  while (cap < n * 2u) {
    cap *= 2u;
  }
  s->program = b->program;
  s->items = calloc(n + 1u, sizeof(BoundsSummary));
  s->buckets = calloc(cap, sizeof(size_t));
  s->bucket_count = cap;
  for (size_t i = 0; i < n; i++) {
    const IRFunction *f = b->program->functions[i];
    if (!f || !f->name || bounds_summary_of(s, f->name)) {
      continue;
    }
    size_t at = mettle_fnv1a_hash(f->name) & (cap - 1u);
    while (s->buckets[at]) {
      at = (at + 1u) & (cap - 1u);
    }
    s->buckets[at] = i + 1u;
  }
}

static void close_summaries(Bounds *b) {
  BoundsSummaries *s = &b->summaries;
  for (size_t i = 0; i < b->program->function_count; i++) {
    summary_release(&s->items[i]);
  }
  free(s->items);
  free(s->buckets);
}

static void report_calls(Bounds *b) {
  for (size_t i = 0; i < b->held_count; i++) {
    const BoundsHeld *h = &b->held[i];
    int direct = 0;
    for (size_t k = 0; k < b->reported_count; k++) {
      const BoundsReported *r = &b->reported[k];
      direct |= r->bounds && r->line == h->line && r->file && h->file &&
                strcmp(r->file, h->file) == 0;
    }
    if (!direct && !already_reported(b, &h->finding.location, NULL, 1)) {
      b->report(b->context, &h->finding);
    }
  }
}

static void count_reference(Bounds *b, const char *name, int call) {
  BoundsSummary *s = name ? bounds_summary_of(&b->summaries, name) : NULL;
  if (!s) {
    return;
  }
  size_t at = (size_t)(s - b->summaries.items);
  if (call) {
    b->proofs->direct_calls[at]++;
  } else {
    b->proofs->taken[at] = 1;
  }
}

static void count_operand(Bounds *b, const IROperand *op) {
  if ((op->kind == IR_OPERAND_SYMBOL || op->kind == IR_OPERAND_TEMP) &&
      op->name) {
    count_reference(b, op->name, 0);
  }
}

static void count_asm(Bounds *b, const char *text) {
  for (size_t i = 0; text && i < b->program->function_count; i++) {
    const IRFunction *f = b->program->functions[i];
    if (f && f->name && ir_inline_asm_names_symbol(text, f->name)) {
      b->proofs->taken[i] = 1;
    }
  }
}

static void count_calls(Bounds *b) {
  const IRProgram *p = b->program;
  for (size_t i = 0; i < p->function_count; i++) {
    const IRFunction *f = p->functions[i];
    if (f && (f->is_exported || !f->name || strcmp(f->name, "main") == 0)) {
      b->proofs->taken[i] = 1;
    }
    for (size_t k = 0; f && k < f->instruction_count; k++) {
      const IRInstruction *insn = &f->instructions[k];
      if (insn->op == IR_OP_INLINE_ASM) {
        count_asm(b, insn->text);
      }
      count_reference(b, insn->text, insn->op == IR_OP_CALL);
      count_operand(b, &insn->lhs);
      count_operand(b, &insn->rhs);
      count_operand(b, &insn->dest);
      for (size_t a = 0; a < insn->argument_count; a++) {
        count_operand(b, &insn->arguments[a]);
      }
    }
  }
  for (size_t m = 0; m < p->module_symbol_count; m++) {
    const IRModuleSymbol *g = &p->module_symbols[m];
    count_reference(b, g->init_symbol_ref, 0);
    for (size_t r = 0; r < g->init_reloc_count; r++) {
      count_reference(b, g->init_relocs[r].symbol, 0);
    }
    if (g->is_exported) {
      count_reference(b, g->name, 0);
    }
  }
}

static void open_proofs(Bounds *b, IRBoundsProofs *proofs) {
  size_t n = b->program->function_count;
  memset(proofs, 0, sizeof(*proofs));
  proofs->function_count = n;
  proofs->proven = calloc(n + 1u, sizeof(unsigned char *));
  proofs->calls = calloc(n + 1u, sizeof(uint32_t *));
  proofs->direct_calls = calloc(n + 1u, sizeof(size_t));
  proofs->taken = calloc(n + 1u, 1);
  for (size_t i = 0; i < n; i++) {
    const IRFunction *f = b->program->functions[i];
    proofs->calls[i] =
        calloc((f ? f->instruction_count : 0) + 1u, sizeof(uint32_t));
  }
  b->proofs = proofs;
}

void ir_bounds_check(const IRProgram *program, IRBoundsReport report,
                     void *context, IRBoundsProofs *proofs) {
  if (!program || !report) {
    return;
  }
  Bounds b;
  memset(&b, 0, sizeof(b));
  b.program = program;
  b.report = report;
  b.context = context;
  open_summaries(&b);
  if (proofs) {
    open_proofs(&b, proofs);
    count_calls(&b);
  }
  summarize_exits(&b);
  check_program(&b);
  report_calls(&b);
  close_summaries(&b);
  free(b.held);
  free(b.reported);
}

static int starts(const IRInstruction *insn, const char *prefix) {
  return insn->text && strncmp(insn->text, prefix, strlen(prefix)) == 0;
}

static int marker_at(const IRInstruction *insn) {
  return insn->op == IR_OP_NOP && starts(insn, BOUNDS_MARKER_PREFIX);
}

static int tests_index(const IRFunction *f, size_t at, const IROperand *index) {
  const IRInstruction *branch = &f->instructions[at];
  if (branch->op != IR_OP_BRANCH_ZERO || at == 0 ||
      (!starts(branch, "ir_trap_bounds") &&
       !starts(branch, "ir_trap_slice_bounds"))) {
    return 0;
  }
  const IRInstruction *compare = &f->instructions[at - 1u];
  return compare->op == IR_OP_BINARY &&
         ir_operand_same(&compare->dest, &branch->lhs) &&
         ir_operand_same(&compare->lhs, index);
}

static int drop_check(const IRFunction *f, size_t marker, unsigned char *gone) {
  const IRInstruction *mark = &f->instructions[marker];
  if (mark->argument_count < 1) {
    return 0;
  }
  const IROperand *index = &mark->arguments[0];
  size_t end = 0, tests = 0;
  for (size_t k = marker + 1u; k < f->instruction_count && !end; k++) {
    const IRInstruction *insn = &f->instructions[k];
    if (marker_at(insn)) {
      return 0;
    }
    if (insn->op == IR_OP_LABEL &&
        (starts(insn, "ir_in_bounds") || starts(insn, "ir_in_slice_bounds"))) {
      end = k;
    } else if (tests_index(f, k, index)) {
      tests++;
    }
  }
  if (!end || tests != 2u) {
    return 0;
  }
  const char *trap = NULL;
  for (size_t k = marker + 1u; k < end; k++) {
    if (tests_index(f, k, index)) {
      gone[k] = 1;
      gone[k - 1u] = 1;
      trap = f->instructions[k].text;
    }
  }
  int inside = 0;
  for (size_t k = marker + 1u; k < end; k++) {
    const IRInstruction *insn = &f->instructions[k];
    if (insn->op == IR_OP_LABEL && trap && strcmp(insn->text, trap) == 0) {
      inside = 1;
    }
    if (inside || (insn->op == IR_OP_JUMP && insn->text &&
                   strcmp(insn->text, f->instructions[end].text) == 0)) {
      gone[k] = 1;
    }
  }
  return 1;
}

static int callers_prove(const IRBoundsProofs *proofs, size_t function,
                         size_t at) {
  uint32_t slot = proofs->calls[function][at];
  size_t calls = proofs->direct_calls[function];
  return !proofs->taken[function] && calls && !(slot & 0x80000000u) &&
         slot == calls;
}

static void drop_proven_checks(IRFunction *f, size_t function,
                               IRBoundsProofs *proofs, unsigned char *gone) {
  const unsigned char *proven = proofs->proven[function];
  for (size_t k = 0; k < f->instruction_count; k++) {
    if (!marker_at(&f->instructions[k])) {
      continue;
    }
    proofs->checks++;
    proofs->why[proven[k] < 8u ? proven[k] : 7u]++;
    if (proven[k] == BOUNDS_PROVED && drop_check(f, k, gone)) {
      proofs->removed++;
    } else if (proven[k] != BOUNDS_PROVED &&
               callers_prove(proofs, function, k) &&
               drop_check(f, k, gone)) {
      proofs->removed_by_callers++;
    }
  }
}

void ir_bounds_proofs_free(IRBoundsProofs *proofs) {
  for (size_t i = 0; proofs && proofs->proven && i < proofs->function_count;
       i++) {
    free(proofs->proven[i]);
    free(proofs->calls[i]);
  }
  if (proofs) {
    free(proofs->proven);
    free(proofs->calls);
    free(proofs->direct_calls);
    free(proofs->taken);
    proofs->proven = NULL;
    proofs->calls = NULL;
    proofs->direct_calls = NULL;
    proofs->taken = NULL;
  }
}

void ir_bounds_strip(IRProgram *program, IRBoundsProofs *proofs) {
  for (size_t i = 0; program && i < program->function_count; i++) {
    IRFunction *f = program->functions[i];
    size_t kept = 0;
    unsigned char *gone = NULL;
    if (f && proofs && proofs->proven && i < proofs->function_count &&
        proofs->proven[i]) {
      gone = calloc(f->instruction_count + 1u, 1);
      drop_proven_checks(f, i, proofs, gone);
    }
    for (size_t k = 0; f && k < f->instruction_count; k++) {
      IRInstruction *insn = &f->instructions[k];
      if (marker_at(insn) || (gone && gone[k])) {
        ir_instruction_destroy(insn);
        continue;
      }
      if (kept != k) {
        f->instructions[kept] = *insn;
      }
      kept++;
    }
    free(gone);
    size_t before = f ? f->instruction_count : 0;
    if (f) {
      f->instruction_count = kept;
    }
    if (f && proofs) {
      proofs->versioned += ir_bounds_version_loops(f);
    }
    if (f && (kept != before || f->instruction_count != kept)) {
      ir_function_rebuild_cfg(f);
    }
  }
}
