#include "../common.h"
#include "ir_bounds_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BOUNDS_CONFLICTS 2000u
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
} Bounds;

typedef struct {
  SmtTerm *items;
  size_t count;
  size_t cap;
} Terms;

typedef struct {
  Bounds *bounds;
  BoundsFunction *f;
  SmtCtx *ctx;
  SmtTerm ordinary;
  const BoundsSite *site;
  SmtTerm fault;
  Terms passes;
  Terms loops;
  Terms asked;
  int chain_exact;
  SmtTerm entry;
  SmtSolver *model;
  uint64_t index;
  uint64_t extent;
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

void bounds_map_put(BoundsTermMap *map, SmtTerm from, SmtTerm to) {
  if ((map->count + 1u) * 2u > map->cap) {
    size_t cap = map->cap ? map->cap * 2u : 32u;
    SmtTerm *keys = calloc(cap, sizeof(SmtTerm));
    SmtTerm *values = calloc(cap, sizeof(SmtTerm));
    for (size_t i = 0; i < map->cap; i++) {
      if (map->from[i]) {
        size_t at = map->from[i] & (cap - 1u);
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
  size_t at = from & (map->cap - 1u);
  while (map->from[at] && map->from[at] != from) {
    at = (at + 1u) & (map->cap - 1u);
  }
  map->count += map->from[at] == 0;
  map->from[at] = from;
  map->to[at] = to;
}

static SmtTerm map_get(const BoundsTermMap *map, SmtTerm from) {
  size_t at = map->cap ? from & (map->cap - 1u) : 0;
  while (map->cap && map->from[at]) {
    if (map->from[at] == from) {
      return map->to[at];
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

int bounds_vars_within(SmtCtx *ctx, SmtTerm t, const char *a, const char *b) {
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

static SmtResult ask(const Query *q, SmtTerm claim, SmtSolver **keep,
                     int certify) {
  return smt_prove(q->ctx, claim, certify, BOUNDS_CONFLICTS, keep);
}

static SmtTerm out_of_bounds(SmtCtx *ctx, const BoundsSite *site) {
  if (!site->width) {
    return smt_not(ctx, smt_mk2(ctx, SMT_K_BVULT, site->index, site->extent));
  }
  SmtTerm width = smt_bv_u64(ctx, 64, site->width);
  SmtTerm room = smt_mk2(ctx, SMT_K_BVSUB, site->extent, width);
  return smt_not(
      ctx, smt_and(ctx, smt_mk2(ctx, SMT_K_BVULE, width, site->extent),
                   smt_mk2(ctx, SMT_K_BVULE, site->index, room)));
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

static void count_use(BoundsTermMap *uses, SmtTerm var, int delta) {
  bounds_map_put(uses, var, (SmtTerm)((int)map_get(uses, var) + delta));
}

static SmtTerm relevant(SmtCtx *ctx, SmtTerm premise, SmtTerm goal) {
  Terms all = {0};
  BoundsTermMap uses = {0}, owner = {0}, vars = {0};
  SmtTerm out = smt_true(ctx);
  conjuncts(ctx, premise, &all);
  BoundsTermMap body = {0};
  for (size_t i = 0; i < all.count; i++) {
    SmtTerm guard = defines(ctx, all.items[i]);
    if (guard) {
      SmtTerm a = smt_term_arg(ctx, all.items[i], 0);
      bounds_map_put(&body, guard,
                     a == guard ? smt_term_arg(ctx, all.items[i], 1) : a);
    }
  }
  for (size_t i = 0; i < all.count; i++) {
    SmtTerm unfolded = map_get(&body, all.items[i]);
    if (unfolded) {
      all.items[i] = smt_true(ctx);
      conjuncts(ctx, unfolded, &all);
    }
  }
  bounds_map_free(&body);
  size_t n = all.count;
  SmtTerm **free_of = calloc(n + 1u, sizeof(SmtTerm *));
  unsigned *free_count = calloc(n + 1u, sizeof(unsigned));
  size_t *work = malloc((n + 1u) * sizeof(size_t));
  size_t pending = 0;
  SmtTerm *first;
  unsigned goal_count = bounds_free_vars(ctx, goal, &first);
  for (unsigned k = 0; k < goal_count; k++) {
    count_use(&uses, first[k], 1);
    bounds_map_put(&vars, first[k], 1);
  }
  free(first);
  for (size_t i = 0; i < n; i++) {
    free_count[i] = bounds_free_vars(ctx, all.items[i], &free_of[i]);
    for (unsigned k = 0; k < free_count[i]; k++) {
      count_use(&uses, free_of[i][k], 1);
    }
    SmtTerm guard = defines(ctx, all.items[i]);
    if (guard) {
      bounds_map_put(&owner, guard, (SmtTerm)(i + 1u));
    }
  }
  for (size_t i = 0; i < n; i++) {
    SmtTerm guard = defines(ctx, all.items[i]);
    if (guard && map_get(&owner, guard) == i + 1u &&
        map_get(&uses, guard) == 1u) {
      work[pending++] = i;
    }
  }
  while (pending) {
    size_t i = work[--pending];
    all.items[i] = 0;
    for (unsigned k = 0; k < free_count[i]; k++) {
      SmtTerm var = free_of[i][k];
      count_use(&uses, var, -1);
      SmtTerm at = map_get(&owner, var);
      if (map_get(&uses, var) == 1u && at && all.items[at - 1u]) {
        work[pending++] = at - 1u;
      }
    }
  }
  int grew = 1;
  while (grew) {
    grew = 0;
    for (size_t i = 0; i < n; i++) {
      if (!all.items[i]) {
        continue;
      }
      int shares = 0;
      for (unsigned k = 0; k < free_count[i] && !shares; k++) {
        shares = map_get(&vars, free_of[i][k]) != 0;
      }
      if (!shares) {
        continue;
      }
      for (unsigned k = 0; k < free_count[i]; k++) {
        bounds_map_put(&vars, free_of[i][k], 1);
      }
      out = smt_and(ctx, out, all.items[i]);
      all.items[i] = 0;
      grew = 1;
    }
  }
  for (size_t i = 0; i < n; i++) {
    free(free_of[i]);
  }
  free(free_of);
  free(free_count);
  free(work);
  bounds_map_free(&uses);
  bounds_map_free(&owner);
  bounds_map_free(&vars);
  drop(&all);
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

static int implied(const Query *q, SmtTerm premise, SmtTerm goal) {
  SmtTerm useful = relevant(q->ctx, premise, goal);
  if (sample_satisfies(q, smt_and(q->ctx, useful, smt_not(q->ctx, goal)))) {
    return 0;
  }
  return ask(q, smt_implies(q->ctx, useful, goal), NULL, 1) == SMT_UNSAT;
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

static int happens(Query *q, SmtTerm where) {
  SmtCtx *ctx = q->ctx;
  SmtTerm tidy = smt_and(
      ctx,
      smt_mk2(ctx, SMT_K_BVULE, q->site->extent, smt_bv_u64(ctx, 64, 16)),
      smt_not(ctx, smt_eq(ctx, q->site->extent, smt_bv_u64(ctx, 64, 0))));
  SmtTerm full = smt_and(ctx, where, assumed(q));
  for (int attempt = 0; attempt < 2; attempt++) {
    SmtSolver *model = NULL;
    SmtTerm claim = attempt ? full : smt_and(ctx, full, tidy);
    int found = ask(q, smt_not(ctx, claim), &model, 0) == SMT_SAT;
    uint64_t index[4] = {0}, extent[4] = {0};
    if (found && smt_solver_value(model, q->site->index, index) &&
        smt_solver_value(model, q->site->extent, extent)) {
      q->index = index[0];
      q->extent = extent[0];
    }
    smt_solver_free(model);
    if (found) {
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
           smt_term_is_const(ctx, site->extent);
  }
  SmtTerm *index, *extent;
  Sample reach;
  unsigned ni = bounds_free_vars(ctx, site->index, &index);
  unsigned ne = bounds_free_vars(ctx, site->extent, &extent);
  int worth = 1;
  memset(&reach, 0, sizeof(reach));
  sample_gather(q, site->reach, &reach);
  for (unsigned i = 0; i < ni && worth; i++) {
    worth = bounds_var_is(ctx, index[i], "k:") ||
            bounds_var_is(ctx, index[i], "p:") ||
            in_vars(index[i], extent, ne) || holds(&reach.vars, index[i]);
  }
  free(index);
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
  if (site->loop || site->pass_count) {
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
                            const char *text) {
  for (size_t i = 0; i < b->reported_count; i++) {
    const BoundsReported *r = &b->reported[i];
    if (r->line == at->line && r->file && at->filename &&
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
  snprintf(out, capacity,
           "%llu byte%s at offset %lld of %s, which holds %lld byte%s",
           (unsigned long long)site->width, site->width == 1 ? "" : "s", index,
           object, extent, plural);
}

static void write_finding(const Query *q, int certain, IRBoundsFinding *f) {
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

static void hold_call(Bounds *b, const BoundsSite *site,
                      const IRBoundsFinding *f) {
  b->held = realloc(b->held, (b->held_count + 1u) * sizeof(BoundsHeld));
  BoundsHeld *h = &b->held[b->held_count++];
  h->finding = *f;
  h->file = site->location.filename;
  h->line = site->location.line;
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

static void check_site(Query *q) {
  SmtCtx *ctx = q->ctx;
  const BoundsSite *site = q->site;
  if (!site->extent) {
    return;
  }
  q->fault = out_of_bounds(ctx, site);
  if (q->fault == smt_false(ctx)) {
    return;
  }
  SmtTerm key = smt_and(ctx, site->reach, q->fault);
  if (!site->callee && holds(&q->asked, key)) {
    return;
  }
  push(&q->asked, key);
  if (!worth_asking(q) || samples_rule_out(q)) {
    return;
  }
  SmtTerm close =
      relevant(ctx, smt_and(ctx, site->reach, q->f->facts), q->fault);
  SmtSolver *model = NULL;
  SmtTerm bad = smt_and(ctx, close, q->fault);
  SmtResult first = ask(q, smt_not(ctx, bad), &model, 0);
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
    SmtTerm whole =
        smt_and(ctx, smt_and(ctx, site->reach, q->f->facts), q->fault);
    if ((certain || lets_one_past(q)) &&
        (whole == bad || ask(q, smt_not(ctx, whole), NULL, 0) != SMT_UNSAT)) {
      write_finding(q, certain, &finding);
      if (site->callee) {
        hold_call(q->bounds, site, &finding);
      } else if (!already_reported(q->bounds, &site->location, site->text)) {
        q->bounds->report(q->bounds->context, &finding);
      }
    }
  }
  q->model = NULL;
  smt_solver_free(model);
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

static int site_carries(const Query *q, const BoundsSite *site) {
  SmtCtx *ctx = q->ctx;
  int through_parameter =
      site->object != BOUNDS_NO_OBJECT &&
      q->f->objects[site->object].kind == BOUNDS_PARAMETER;
  if (!through_parameter &&
      (!site->extent || !smt_term_is_const(ctx, site->extent) ||
       bounds_vars_within(ctx, site->index, "k:", NULL))) {
    return 0;
  }
  return bounds_vars_within(ctx, site->index, "p:", "k:") &&
         bounds_vars_within(ctx, site->reach, "p:", "k:");
}

static void carry_site(Query *q, BoundsSummary *s, const BoundsSite *site) {
  SmtCtx *to = q->bounds->summaries.ctx;
  Terms passes = {0};
  for (size_t i = 0; i < site->pass_count; i++) {
    push(&passes, site->passes[i]);
  }
  for (size_t id = site->loop; id; id = q->f->loops[id - 1u].parent) {
    if (!loop_exact(q, id)) {
      drop(&passes);
      return;
    }
    push(&passes, q->f->loops[id - 1u].pass);
  }
  s->sites = realloc(s->sites, (s->site_count + 1u) * sizeof(*s->sites));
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
  }
  out->index = bounds_copy_term(q->ctx, to, site->index, &map);
  out->reach = bounds_copy_term(q->ctx, to, site->reach, &map);
  out->width = site->width;
  out->text = site->text;
  out->function = site->function;
  out->location = site->location;
  out->passes = passes.items;
  out->pass_count = passes.count;
  bounds_map_free(&map);
}

static void carry_result(Query *q, BoundsSummary *s) {
  const BoundsFunction *f = q->f;
  SmtCtx *ctx = q->ctx;
  SmtTerm out = 0;
  int object = BOUNDS_NO_OBJECT;
  for (size_t i = 0; i < f->return_count; i++) {
    const BoundsReturn *r = &f->returns[i];
    if ((i && r->value.object != object) || !r->value.term ||
        !bounds_vars_within(ctx, r->value.term, "p:", NULL) ||
        (i && !bounds_vars_within(ctx, r->reach, "p:", NULL))) {
      return;
    }
    object = r->value.object;
    out = i ? smt_ite(ctx, r->reach, r->value.term, out) : r->value.term;
  }
  if (!out || (object != BOUNDS_NO_OBJECT &&
               f->objects[object].kind != BOUNDS_PARAMETER)) {
    return;
  }
  BoundsTermMap map = {0};
  for (size_t p = 0; p < s->parameter_count; p++) {
    bounds_map_put(&map, f->parameters[p], s->parameters[p]);
  }
  s->result = bounds_copy_term(ctx, q->bounds->summaries.ctx, out, &map);
  s->result_parameter =
      object == BOUNDS_NO_OBJECT ? -1 : (int)f->objects[object].parameter;
  s->returns_known = 1;
  bounds_map_free(&map);
}

static void write_summary(Query *q, BoundsSummary *s) {
  SmtCtx *to = q->bounds->summaries.ctx;
  s->parameter_count = q->f->function->parameter_count;
  s->parameters = malloc((s->parameter_count + 1u) * sizeof(SmtTerm));
  for (size_t p = 0; p < s->parameter_count; p++) {
    char name[48];
    snprintf(name, sizeof(name), "p:%zu", p);
    s->parameters[p] = smt_var(to, name, smt_bv_sort(to, 64));
  }
  s->writes_shared = q->f->writes_shared;
  s->writes_argument = malloc(s->parameter_count + 1u);
  memcpy(s->writes_argument, q->f->writes_argument, s->parameter_count);
  for (size_t i = 0; i < q->f->site_count; i++) {
    if (site_carries(q, &q->f->sites[i])) {
      carry_site(q, s, &q->f->sites[i]);
    }
  }
  carry_result(q, s);
  s->ready = 1;
}

static void check_function(Bounds *b, size_t at) {
  BoundsFunction f;
  memset(&f, 0, sizeof(f));
  f.program = b->program;
  f.function = b->program->functions[at];
  f.summaries = &b->summaries;
  f.ctx = smt_ctx_new();
  if (bounds_encode(&f)) {
    Query q;
    memset(&q, 0, sizeof(q));
    q.bounds = b;
    q.f = &f;
    q.ctx = f.ctx;
    q.ordinary = ordinary_parameters(&f);
    for (size_t i = 0; i < f.site_count; i++) {
      q.site = &f.sites[i];
      check_site(&q);
    }
    write_summary(&q, &b->summaries.items[at]);
    drop(&q.passes);
    drop(&q.loops);
    drop(&q.asked);
  }
  bounds_function_free(&f);
}

static void visit_callees_first(Bounds *b, unsigned char *state, size_t root) {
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
      check_function(b, at);
    }
  }
  free(stack);
  free(next);
}

static void open_summaries(Bounds *b) {
  BoundsSummaries *s = &b->summaries;
  size_t n = b->program->function_count, cap = 16;
  while (cap < n * 2u) {
    cap *= 2u;
  }
  s->program = b->program;
  s->ctx = smt_ctx_new();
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
    for (size_t k = 0; k < s->items[i].site_count; k++) {
      free(s->items[i].sites[k].passes);
    }
    free(s->items[i].sites);
    free(s->items[i].parameters);
    free(s->items[i].writes_argument);
  }
  free(s->items);
  free(s->buckets);
  smt_ctx_free(s->ctx);
}

static void report_calls(Bounds *b) {
  for (size_t i = 0; i < b->held_count; i++) {
    const BoundsHeld *h = &b->held[i];
    int direct = 0;
    for (size_t k = 0; k < b->reported_count; k++) {
      const BoundsReported *r = &b->reported[k];
      direct |= r->line == h->line && r->file && h->file &&
                strcmp(r->file, h->file) == 0;
    }
    if (!direct && !already_reported(b, &h->finding.location, NULL)) {
      b->report(b->context, &h->finding);
    }
  }
}

void ir_bounds_check(const IRProgram *program, IRBoundsReport report,
                     void *context) {
  if (!program || !report) {
    return;
  }
  Bounds b;
  memset(&b, 0, sizeof(b));
  b.program = program;
  b.report = report;
  b.context = context;
  open_summaries(&b);
  summarize_exits(&b);
  unsigned char *state = calloc(program->function_count + 1u, 1);
  for (size_t i = 0; i < program->function_count; i++) {
    if (program->functions[i] && !state[i]) {
      visit_callees_first(&b, state, i);
    }
  }
  free(state);
  report_calls(&b);
  close_summaries(&b);
  free(b.held);
  free(b.reported);
}

void ir_bounds_strip(IRProgram *program) {
  for (size_t i = 0; program && i < program->function_count; i++) {
    IRFunction *f = program->functions[i];
    size_t kept = 0;
    for (size_t k = 0; f && k < f->instruction_count; k++) {
      IRInstruction *insn = &f->instructions[k];
      if (insn->op == IR_OP_NOP && insn->text &&
          strncmp(insn->text, BOUNDS_MARKER_PREFIX,
                  strlen(BOUNDS_MARKER_PREFIX)) == 0) {
        ir_instruction_destroy(insn);
        continue;
      }
      if (kept != k) {
        f->instructions[kept] = *insn;
      }
      kept++;
    }
    if (f && kept != f->instruction_count) {
      f->instruction_count = kept;
      ir_function_rebuild_cfg(f);
    }
  }
}
