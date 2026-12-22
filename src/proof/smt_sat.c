#include "smt_sat.h"
#include "smt_stamp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

SMT_SOURCE_STAMP(sat);

#define CREF_NONE 0xffffffffu
#define WATCH_BINARY 0x80000000u
#define ARENA_LIMIT 0x80000000u
#define HEADER_WORDS 2u
#define LEARNT_WORDS 4u
#define FLAG_LEARNT 1u
#define FLAG_DELETED 2u
#define Q_NONE 0xffffffffu
#define ELIMINATE_AFTER 1000u

typedef struct {
  uint32_t cref;
  SatLit blocker;
} Watcher;

typedef struct {
  Watcher *items;
  uint32_t count;
  uint32_t cap;
} WatchList;

typedef struct {
  uint32_t *items;
  size_t count;
  size_t cap;
} U32Vec;

struct SatSolver {
  uint32_t vars;
  uint32_t var_cap;
  int8_t *lit_val;
  uint32_t *level;
  uint32_t *reason;
  uint8_t *polarity;
  uint8_t *seen;
  uint32_t *q_prev;
  uint32_t *q_next;
  uint64_t *q_stamp;
  uint32_t q_last;
  uint32_t q_search;
  uint64_t q_clock;
  WatchList *watches;
  uint32_t *arena;
  size_t arena_size;
  size_t arena_cap;
  size_t arena_wasted;
  U32Vec clauses;
  U32Vec learnts;
  SatLit *trail;
  uint32_t trail_size;
  uint32_t qhead;
  uint32_t *trail_lim;
  uint32_t decision_level;
  float cla_inc;
  int unsat;
  U32Vec learnt_buf;
  U32Vec stack;
  U32Vec to_clear;
  uint32_t *level_stamp;
  uint32_t level_stamp_cap;
  uint32_t stamp;
  double ema_fast;
  double ema_slow;
  uint64_t conflicts_since_restart;
  uint8_t *eliminated;
  uint8_t *frozen;
  uint32_t *scope;
  uint32_t scope_stamp;
  uint64_t scope_until;
  int scoped;
  U32Vec elim_stack;
  int preprocess;
  int lazy_collect;
  int preprocessed;
  int watched;
  const SatLit *assume;
  uint32_t assume_count;
  uint64_t simplify_due;
  uint64_t propagation_limit;
  int propagations_spent;
  uint64_t next_reduce;
  uint64_t reduce_increment;
  uint32_t simplify_trail;
  int proof_enabled;
  U32Vec proof;
  U32Vec hints;
  U32Vec resolved;
  U32Vec removed;
  U32Vec bumped;
  uint64_t *sort_buf;
  size_t sort_cap;
  uint32_t *trail_pos;
  SatChecker *checker;
  uint32_t next_id;
  uint32_t alloc_id;
  SatStats stats;
};

enum { SEEN_NONE = 0, SEEN_SOURCE = 1, SEEN_REMOVABLE = 2, SEEN_FAILED = 3 };

static void *sat_grow(void *ptr, size_t bytes) {
  void *out = realloc(ptr, bytes);
  if (!out) {
    fprintf(stderr, "smt: out of memory in the SAT solver\n");
    abort();
  }
  return out;
}

static void vec_push(U32Vec *v, uint32_t x) {
  if (v->count == v->cap) {
    v->cap = v->cap ? v->cap + v->cap / 2u : 64u;
    v->items = sat_grow(v->items, v->cap * sizeof(uint32_t));
  }
  v->items[v->count++] = x;
}

static void watch_push(WatchList *w, uint32_t cref, SatLit blocker) {
  if (w->count == w->cap) {
    w->cap = w->cap ? w->cap * 2u : 4u;
    w->items = sat_grow(w->items, w->cap * sizeof(Watcher));
  }
  w->items[w->count].cref = cref;
  w->items[w->count].blocker = blocker;
  w->count++;
}

static inline uint32_t clause_size(const SatSolver *s, uint32_t c) {
  return s->arena[c] >> 3;
}
static inline uint32_t clause_flags(const SatSolver *s, uint32_t c) {
  return s->arena[c] & 7u;
}
static inline uint32_t clause_header(const SatSolver *s, uint32_t c) {
  return s->arena[c] & FLAG_LEARNT ? LEARNT_WORDS : HEADER_WORDS;
}
static inline uint32_t clause_words(const SatSolver *s, uint32_t c) {
  return clause_header(s, c) + clause_size(s, c);
}
static inline SatLit *clause_lits(SatSolver *s, uint32_t c) {
  return &s->arena[c + clause_header(s, c)];
}
static inline float *clause_activity(SatSolver *s, uint32_t c) {
  return (float *)&s->arena[c + 3];
}

static inline int lit_value(const SatSolver *s, SatLit l) {
  return s->lit_val[l];
}

SatSolver *sat_new(void) {
  SatSolver *s = sat_grow(NULL, sizeof(SatSolver));
  memset(s, 0, sizeof(SatSolver));
  s->q_last = s->q_search = Q_NONE;
  s->cla_inc = 1.0f;
  s->next_reduce = 2000;
  s->reduce_increment = 300;
  s->preprocess = 1;
  return s;
}

void sat_free(SatSolver *s) {
  if (!s) {
    return;
  }
  for (uint32_t i = 0; i < s->vars * 2u; i++) {
    free(s->watches[i].items);
  }
  free(s->watches);
  free(s->lit_val);
  free(s->level);
  free(s->reason);
  free(s->polarity);
  free(s->eliminated);
  free(s->frozen);
  free(s->scope);
  free(s->elim_stack.items);
  free(s->seen);
  free(s->q_prev);
  free(s->q_next);
  free(s->q_stamp);
  free(s->arena);
  free(s->clauses.items);
  free(s->learnts.items);
  free(s->trail);
  free(s->trail_lim);
  free(s->learnt_buf.items);
  free(s->stack.items);
  free(s->to_clear.items);
  free(s->level_stamp);
  free(s->hints.items);
  free(s->resolved.items);
  free(s->removed.items);
  free(s->bumped.items);
  free(s->sort_buf);
  free(s->trail_pos);
  free(s->proof.items);
  sat_checker_free(s->checker);
  free(s);
}

void sat_enable_proof(SatSolver *s) { s->proof_enabled = 1; }

uint32_t sat_var_count(const SatSolver *s) { return s->vars; }

static void q_unlink(SatSolver *s, uint32_t v) {
  uint32_t p = s->q_prev[v], n = s->q_next[v];
  if (p != Q_NONE) {
    s->q_next[p] = n;
  }
  if (n != Q_NONE) {
    s->q_prev[n] = p;
  } else {
    s->q_last = p;
  }
  if (s->q_search == v) {
    s->q_search = p != Q_NONE ? p : n;
  }
  s->q_prev[v] = s->q_next[v] = Q_NONE;
}

static void q_append(SatSolver *s, uint32_t v) {
  s->q_stamp[v] = ++s->q_clock;
  s->q_prev[v] = s->q_last;
  s->q_next[v] = Q_NONE;
  if (s->q_last != Q_NONE) {
    s->q_next[s->q_last] = v;
  }
  s->q_last = v;
}

static void q_note_unassigned(SatSolver *s, uint32_t v) {
  if (s->q_search == Q_NONE || s->q_stamp[v] > s->q_stamp[s->q_search]) {
    s->q_search = v;
  }
}

static void q_bump(SatSolver *s, uint32_t v) {
  if (s->q_last != v) {
    q_unlink(s, v);
    q_append(s, v);
  }
  if (s->lit_val[2u * v] == 0) {
    s->q_search = v;
  }
}

static uint32_t q_next_unassigned(SatSolver *s) {
  uint32_t v = s->q_search;
  while (v != Q_NONE &&
         (s->lit_val[2u * v] != 0 || s->eliminated[v] ||
          (s->scoped && s->scope[v] != s->scope_stamp))) {
    v = s->q_prev[v];
  }
  s->q_search = v;
  return v;
}

uint32_t sat_new_var(SatSolver *s) {
  uint32_t v = s->vars;
  if (v == s->var_cap) {
    uint32_t cap = s->var_cap ? s->var_cap + s->var_cap / 2u : 256u;
    s->lit_val = sat_grow(s->lit_val, (size_t)cap * 2u);
    s->level = sat_grow(s->level, cap * sizeof(uint32_t));
    s->reason = sat_grow(s->reason, cap * sizeof(uint32_t));
    s->polarity = sat_grow(s->polarity, cap);
    s->trail_pos = sat_grow(s->trail_pos, cap * sizeof(uint32_t));
    s->eliminated = sat_grow(s->eliminated, cap);
    s->frozen = sat_grow(s->frozen, cap);
    s->seen = sat_grow(s->seen, cap);
    s->q_prev = sat_grow(s->q_prev, cap * sizeof(uint32_t));
    s->q_next = sat_grow(s->q_next, cap * sizeof(uint32_t));
    s->q_stamp = sat_grow(s->q_stamp, cap * sizeof(uint64_t));
    s->watches = sat_grow(s->watches, (size_t)cap * 2u * sizeof(WatchList));
    s->trail = sat_grow(s->trail, cap * sizeof(SatLit));
    s->trail_lim = sat_grow(s->trail_lim, (cap + 1u) * sizeof(uint32_t));
    if (s->scope) {
      s->scope = sat_grow(s->scope, cap * sizeof(uint32_t));
    }
    s->var_cap = cap;
  }
  if (s->scope) {
    s->scope[v] = 0;
  }
  s->vars++;
  s->lit_val[2u * v] = 0;
  s->lit_val[2u * v + 1u] = 0;
  s->level[v] = 0;
  s->reason[v] = CREF_NONE;
  s->polarity[v] = 1;
  s->trail_pos[v] = 0;
  s->eliminated[v] = 0;
  s->frozen[v] = 0;
  s->seen[v] = 0;
  memset(&s->watches[2u * v], 0, 2u * sizeof(WatchList));
  q_append(s, v);
  q_note_unassigned(s, v);
  return v;
}

static uint32_t clause_alloc(SatSolver *s, const SatLit *lits, uint32_t n,
                             int learnt) {
  uint32_t header = learnt ? LEARNT_WORDS : HEADER_WORDS;
  size_t need = s->arena_size + header + n;
  if (need > s->arena_cap) {
    size_t cap = s->arena_cap ? s->arena_cap : 4096u;
    while (cap < need) {
      cap += cap / 2u;
    }
    if (need > ARENA_LIMIT) {
      fprintf(stderr, "smt: the SAT clause store passed 8 GB\n");
      abort();
    }
    if (cap > ARENA_LIMIT) {
      cap = ARENA_LIMIT;
    }
    s->arena = sat_grow(s->arena, cap * sizeof(uint32_t));
    s->arena_cap = cap;
  }
  uint32_t c = (uint32_t)s->arena_size;
  s->arena[c] = (n << 3) | (learnt ? FLAG_LEARNT : 0u);
  s->arena[c + 1] = s->alloc_id;
  if (learnt) {
    s->arena[c + 2] = 0;
    s->arena[c + 3] = 0;
  }
  memcpy(&s->arena[c + header], lits, n * sizeof(SatLit));
  s->arena_size = need;
  return c;
}

static inline uint32_t clause_id(const SatSolver *s, uint32_t c) {
  return s->arena[c + 1];
}

static void attach(SatSolver *s, uint32_t c) {
  SatLit *lits = clause_lits(s, c);
  uint32_t tag = clause_size(s, c) == 2 ? WATCH_BINARY : 0u;
  watch_push(&s->watches[lits[0]], c | tag, lits[1]);
  watch_push(&s->watches[lits[1]], c | tag, lits[0]);
}

static void attach_all(SatSolver *s) {
  uint32_t lits = s->vars * 2u;
  uint32_t *need = sat_grow(NULL, ((size_t)lits + 1u) * sizeof(uint32_t));
  memset(need, 0, ((size_t)lits + 1u) * sizeof(uint32_t));
  U32Vec *lists[2] = {&s->clauses, &s->learnts};
  for (int l = 0; l < 2; l++) {
    for (size_t i = 0; i < lists[l]->count; i++) {
      SatLit *cl = clause_lits(s, lists[l]->items[i]);
      need[cl[0]]++;
      need[cl[1]]++;
    }
  }
  for (uint32_t i = 0; i < lits; i++) {
    WatchList *w = &s->watches[i];
    w->count = 0;
    if (need[i] > w->cap) {
      w->cap = need[i] + need[i] / 4u + 2u;
      free(w->items);
      w->items = sat_grow(NULL, w->cap * sizeof(Watcher));
    }
  }
  free(need);
  for (int l = 0; l < 2; l++) {
    for (size_t i = 0; i < lists[l]->count; i++) {
      uint32_t clause = lists[l]->items[i];
      SatLit *literals = clause_lits(s, clause);
      uint32_t tagged = clause | (clause_size(s, clause) == 2 ? WATCH_BINARY : 0u);
      WatchList *first = &s->watches[literals[0]];
      WatchList *second = &s->watches[literals[1]];
      first->items[first->count].cref = tagged;
      first->items[first->count++].blocker = literals[1];
      second->items[second->count].cref = tagged;
      second->items[second->count++].blocker = literals[0];
    }
  }
  s->watched = 1;
}

#define PROOF_CHUNK_WORDS ((size_t)1 << 16)

static void proof_flush(SatSolver *s) {
  if (!s->checker) {
    s->checker = sat_checker_new();
  }
  sat_checker_feed(s->checker, s->proof.items, s->proof.count);
  s->proof.count = 0;
}

static uint32_t proof_entry(SatSolver *s, uint32_t kind, const SatLit *lits,
                            uint32_t n, const uint32_t *hints, uint32_t nh) {
  uint32_t id = ++s->next_id;
  if (!s->proof_enabled) {
    return id;
  }
  vec_push(&s->proof, kind);
  vec_push(&s->proof, n);
  for (uint32_t i = 0; i < n; i++) {
    vec_push(&s->proof, lits[i]);
  }
  vec_push(&s->proof, nh);
  for (uint32_t i = 0; i < nh; i++) {
    vec_push(&s->proof, hints[i]);
  }
  if (s->proof.count >= PROOF_CHUNK_WORDS) {
    proof_flush(s);
  }
  return id;
}

static uint32_t proof_lemma(SatSolver *s, const SatLit *lits, uint32_t n,
                            const uint32_t *hints, uint32_t nh) {
  return proof_entry(s, SAT_PROOF_LEMMA, lits, n, hints, nh);
}

static void proof_delete(SatSolver *s, uint32_t id) {
  if (s->proof_enabled) {
    vec_push(&s->proof, SAT_PROOF_DELETE);
    vec_push(&s->proof, id);
  }
}

static inline void enqueue(SatSolver *s, SatLit l, uint32_t reason) {
  uint32_t v = SAT_VAR(l);
  s->lit_val[l] = 1;
  s->lit_val[l ^ 1u] = -1;
  s->level[v] = s->decision_level;
  s->reason[v] = reason;
  s->trail_pos[v] = s->trail_size;
  s->trail[s->trail_size++] = l;
  if (s->decision_level == 0 && reason != CREF_NONE) {
    uint32_t hint = clause_id(s, reason);
    proof_lemma(s, &l, 1, &hint, 1);
  }
}

static void proof_refute(SatSolver *s, uint32_t conflict) {
  uint32_t hint = clause_id(s, conflict);
  proof_lemma(s, NULL, 0, &hint, 1);
}

static int lit_compare(const void *a, const void *b) {
  SatLit x = *(const SatLit *)a, y = *(const SatLit *)b;
  return x < y ? -1 : x > y;
}

void sat_add_clause(SatSolver *s, const SatLit *in, unsigned n) {
  SatLit stack_buf[64];
  SatLit *lits = n <= 64u ? stack_buf : sat_grow(NULL, n * sizeof(SatLit));
  memcpy(lits, in, n * sizeof(SatLit));
  if (n > 16u) {
    qsort(lits, n, sizeof(SatLit), lit_compare);
  } else {
    for (unsigned i = 1; i < n; i++) {
      SatLit x = lits[i];
      unsigned k = i;
      while (k > 0 && lits[k - 1u] > x) {
        lits[k] = lits[k - 1u];
        k--;
      }
      lits[k] = x;
    }
  }
  unsigned m = 0;
  for (unsigned i = 0; i < n; i++) {
    if (m && lits[m - 1u] == lits[i]) {
      continue;
    }
    if (m && lits[m - 1u] == (lits[i] ^ 1u)) {
      if (lits != stack_buf) {
        free(lits);
      }
      return;
    }
    lits[m++] = lits[i];
  }
  s->stats.original_clauses++;
  uint32_t id = proof_entry(s, SAT_PROOF_ORIGINAL, lits, m, NULL, 0);
  s->alloc_id = id;
  if (s->unsat) {
    goto done;
  }
  unsigned free_count = 0;
  for (unsigned i = 0; i < m; i++) {
    int val = lit_value(s, lits[i]);
    if (val == 1) {
      goto done;
    }
    if (val == 0) {
      SatLit t = lits[free_count];
      lits[free_count] = lits[i];
      lits[i] = t;
      free_count++;
    }
  }
  if (free_count == 0) {
    s->unsat = 1;
    proof_lemma(s, NULL, 0, &id, 1);
    goto done;
  }
  if (m == 1) {
    enqueue(s, lits[0], CREF_NONE);
    goto done;
  }
  {
    s->alloc_id = id;
    uint32_t c = clause_alloc(s, lits, m, 0);
    vec_push(&s->clauses, c);
    if (s->watched) {
      attach(s, c);
    }
    if (free_count == 1) {
      enqueue(s, lits[0], c);
    }
  }
done:
  if (lits != stack_buf) {
    free(lits);
  }
}

static uint32_t propagate(SatSolver *s) {
  uint32_t conflict = CREF_NONE;
  while (s->qhead < s->trail_size) {
    SatLit p = s->trail[s->qhead++];
    SatLit false_lit = p ^ 1u;
    WatchList *wl = &s->watches[false_lit];
    Watcher *ws = wl->items;
    uint32_t n = wl->count, i = 0, j = 0;
    s->stats.propagations++;
    while (i < n) {
      Watcher w = ws[i];
      int bv = lit_value(s, w.blocker);
      if (bv == 1) {
        ws[j++] = ws[i++];
        continue;
      }
      if (w.cref & WATCH_BINARY) {
        uint32_t c = w.cref & ~WATCH_BINARY;
        ws[j++] = ws[i++];
        if (bv == -1) {
          conflict = c;
          while (i < n) {
            ws[j++] = ws[i++];
          }
          break;
        }
        enqueue(s, w.blocker, c);
        continue;
      }
      uint32_t c = w.cref;
      if (clause_flags(s, c) & FLAG_DELETED) {
        i++;
        continue;
      }
      SatLit *lits = clause_lits(s, c);
      if (lits[0] == false_lit) {
        lits[0] = lits[1];
        lits[1] = false_lit;
      }
      i++;
      SatLit first = lits[0];
      if (first != w.blocker && lit_value(s, first) == 1) {
        ws[j].cref = c;
        ws[j].blocker = first;
        j++;
        continue;
      }
      uint32_t size = clause_size(s, c);
      int moved = 0;
      for (uint32_t k = 2; k < size; k++) {
        if (lit_value(s, lits[k]) != -1) {
          lits[1] = lits[k];
          lits[k] = false_lit;
          watch_push(&s->watches[lits[1]], c, first);
          moved = 1;
          break;
        }
      }
      if (moved) {
        ws = wl->items;
        continue;
      }
      ws[j].cref = c;
      ws[j].blocker = first;
      j++;
      if (lit_value(s, first) == -1) {
        conflict = c;
        while (i < n) {
          ws[j++] = ws[i++];
        }
        break;
      }
      enqueue(s, first, c);
    }
    wl->count = j;
    if (conflict != CREF_NONE) {
      s->qhead = s->trail_size;
      return conflict;
    }
  }
  return conflict;
}

static void var_bump(SatSolver *s, uint32_t v) {
  vec_push(&s->bumped, v);
}

static void clause_bump(SatSolver *s, uint32_t c) {
  float *a = clause_activity(s, c);
  *a += s->cla_inc;
  if (*a > 1e20f) {
    for (size_t i = 0; i < s->learnts.count; i++) {
      *clause_activity(s, s->learnts.items[i]) *= 1e-20f;
    }
    s->cla_inc *= 1e-20f;
  }
}

static uint32_t abstract_level(const SatSolver *s, uint32_t v) {
  return 1u << (s->level[v] & 31u);
}

static void note_removed(SatSolver *s, SatLit p, uint32_t reason) {
  if (s->proof_enabled) {
    vec_push(&s->removed, s->trail_pos[SAT_VAR(p)]);
    vec_push(&s->removed, clause_id(s, reason));
  }
}

static int lit_redundant(SatSolver *s, SatLit p, uint32_t abstract_levels) {
  U32Vec *st = &s->stack;
  st->count = 0;
  uint32_t c = s->reason[SAT_VAR(p)];
  uint32_t i = 0;
  for (;;) {
    if (i < clause_size(s, c)) {
      SatLit l = clause_lits(s, c)[i++];
      uint32_t v = SAT_VAR(l);
      uint8_t mark = s->seen[v];
      if (v == SAT_VAR(p) || s->level[v] == 0 || mark == SEEN_SOURCE ||
          mark == SEEN_REMOVABLE) {
        continue;
      }
      if (s->reason[v] == CREF_NONE || mark == SEEN_FAILED ||
          !(abstract_level(s, v) & abstract_levels)) {
        vec_push(st, 0);
        vec_push(st, p);
        for (size_t k = 1; k < st->count; k += 2u) {
          SatLit q = st->items[k];
          if (s->seen[SAT_VAR(q)] == SEEN_NONE) {
            s->seen[SAT_VAR(q)] = SEEN_FAILED;
            vec_push(&s->to_clear, q);
          }
        }
        return 0;
      }
      vec_push(st, i);
      vec_push(st, p);
      p = l;
      c = s->reason[v];
      i = 0;
      continue;
    }
    if (s->seen[SAT_VAR(p)] == SEEN_NONE) {
      s->seen[SAT_VAR(p)] = SEEN_REMOVABLE;
      vec_push(&s->to_clear, p);
      note_removed(s, p, c);
    }
    if (st->count == 0) {
      break;
    }
    p = st->items[--st->count];
    i = st->items[--st->count];
    c = s->reason[SAT_VAR(p)];
  }
  note_removed(s, p, c);
  return 1;
}

static void sort_removed(SatSolver *s, uint32_t *at, size_t pairs) {
  if (s->sort_cap < 2u * pairs) {
    s->sort_cap = 4u * pairs;
    s->sort_buf = sat_grow(s->sort_buf, s->sort_cap * sizeof(uint64_t));
  }
  uint64_t *a = s->sort_buf, *b = s->sort_buf + pairs;
  uint32_t high = 0;
  for (size_t i = 0; i < pairs; i++) {
    a[i] = ((uint64_t)at[2u * i] << 32) | at[2u * i + 1u];
    high |= at[2u * i];
  }
  for (unsigned shift = 32; shift < 64u && (high >> (shift - 32u)); shift += 8u) {
    size_t count[256];
    memset(count, 0, sizeof(count));
    for (size_t i = 0; i < pairs; i++) {
      count[(a[i] >> shift) & 255u]++;
    }
    size_t sum = 0;
    for (unsigned d = 0; d < 256u; d++) {
      size_t c = count[d];
      count[d] = sum;
      sum += c;
    }
    for (size_t i = 0; i < pairs; i++) {
      b[count[(a[i] >> shift) & 255u]++] = a[i];
    }
    uint64_t *t = a;
    a = b;
    b = t;
  }
  for (size_t i = 0; i < pairs; i++) {
    at[2u * i] = (uint32_t)(a[i] >> 32);
    at[2u * i + 1u] = (uint32_t)a[i];
  }
}

static void order_hints(SatSolver *s) {
  s->hints.count = 0;
  if (!s->proof_enabled) {
    return;
  }
  size_t pairs = s->removed.count / 2u;
  uint32_t *at = s->removed.items;
  if (pairs > 48u) {
    sort_removed(s, at, pairs);
  } else {
    for (size_t i = 1; i < pairs; i++) {
      uint32_t position = at[2u * i], id = at[2u * i + 1u];
      size_t k = i;
      while (k > 0 && at[2u * k - 2u] > position) {
        at[2u * k] = at[2u * k - 2u];
        at[2u * k + 1u] = at[2u * k - 1u];
        k--;
      }
      at[2u * k] = position;
      at[2u * k + 1u] = id;
    }
  }
  for (size_t k = 1; k < s->removed.count; k += 2u) {
    vec_push(&s->hints, s->removed.items[k]);
  }
  for (size_t k = s->resolved.count; k-- > 0;) {
    vec_push(&s->hints, s->resolved.items[k]);
  }
}

static uint32_t compute_lbd(SatSolver *s, const SatLit *lits, uint32_t n) {
  if (s->level_stamp_cap <= s->decision_level) {
    uint32_t cap = s->decision_level + 64u;
    s->level_stamp = sat_grow(s->level_stamp, cap * sizeof(uint32_t));
    memset(s->level_stamp + s->level_stamp_cap, 0,
           (cap - s->level_stamp_cap) * sizeof(uint32_t));
    s->level_stamp_cap = cap;
  }
  s->stamp++;
  uint32_t lbd = 0;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t l = s->level[SAT_VAR(lits[i])];
    if (s->level_stamp[l] != s->stamp) {
      s->level_stamp[l] = s->stamp;
      lbd++;
    }
  }
  return lbd;
}

static void analyze(SatSolver *s, uint32_t conflict, uint32_t *out_level,
                    uint32_t *out_lbd) {
  U32Vec *learnt = &s->learnt_buf;
  learnt->count = 0;
  vec_push(learnt, 0);
  int path = 0;
  SatLit p = 0;
  int have_p = 0;
  int64_t index = (int64_t)s->trail_size - 1;
  s->to_clear.count = 0;
  s->resolved.count = 0;
  s->removed.count = 0;
  for (;;) {
    uint32_t c = conflict;
    if (s->proof_enabled) {
      vec_push(&s->resolved, clause_id(s, c));
    }
    if (clause_flags(s, c) & FLAG_LEARNT) {
      clause_bump(s, c);
    }
    SatLit *lits = clause_lits(s, c);
    uint32_t size = clause_size(s, c);
    for (uint32_t i = 0; i < size; i++) {
      SatLit q = lits[i];
      if (have_p && q == p) {
        continue;
      }
      uint32_t v = SAT_VAR(q);
      if (!s->seen[v] && s->level[v] > 0) {
        var_bump(s, v);
        s->seen[v] = SEEN_SOURCE;
        vec_push(&s->to_clear, q);
        if (s->level[v] >= s->decision_level) {
          path++;
        } else {
          vec_push(learnt, q);
        }
      }
    }
    while (!s->seen[SAT_VAR(s->trail[index])]) {
      index--;
    }
    p = s->trail[index];
    index--;
    have_p = 1;
    conflict = s->reason[SAT_VAR(p)];
    s->seen[SAT_VAR(p)] = 0;
    path--;
    if (path <= 0) {
      break;
    }
  }
  learnt->items[0] = p ^ 1u;
  uint32_t abstract_levels = 0;
  for (size_t i = 1; i < learnt->count; i++) {
    abstract_levels |= abstract_level(s, SAT_VAR(learnt->items[i]));
  }
  size_t before = learnt->count;
  size_t j = 1;
  for (size_t i = 1; i < learnt->count; i++) {
    SatLit q = learnt->items[i];
    if (s->reason[SAT_VAR(q)] == CREF_NONE ||
        !lit_redundant(s, q, abstract_levels)) {
      learnt->items[j++] = q;
    }
  }
  learnt->count = j;
  order_hints(s);
  s->stats.minimized_literals += before - j;
  s->stats.learnt_literals += j;
  uint32_t level = 0;
  if (learnt->count > 1) {
    size_t max_i = 1;
    for (size_t i = 2; i < learnt->count; i++) {
      if (s->level[SAT_VAR(learnt->items[i])] >
          s->level[SAT_VAR(learnt->items[max_i])]) {
        max_i = i;
      }
    }
    SatLit t = learnt->items[max_i];
    learnt->items[max_i] = learnt->items[1];
    learnt->items[1] = t;
    level = s->level[SAT_VAR(t)];
  }
  for (size_t i = 0; i < s->to_clear.count; i++) {
    s->seen[SAT_VAR(s->to_clear.items[i])] = 0;
  }
  s->to_clear.count = 0;
  *out_level = level;
  *out_lbd = compute_lbd(s, learnt->items, (uint32_t)learnt->count);
}

static void backtrack(SatSolver *s, uint32_t level) {
  if (s->decision_level <= level) {
    return;
  }
  uint32_t lim = s->trail_lim[level];
  for (uint32_t i = s->trail_size; i-- > lim;) {
    SatLit l = s->trail[i];
    uint32_t v = SAT_VAR(l);
    s->lit_val[l] = 0;
    s->lit_val[l ^ 1u] = 0;
    s->reason[v] = CREF_NONE;
    s->polarity[v] = (uint8_t)SAT_SIGN(l);
    q_note_unassigned(s, v);
  }
  s->trail_size = lim;
  s->qhead = lim;
  s->decision_level = level;
}

static int clause_locked(SatSolver *s, uint32_t c) {
  SatLit *lits = clause_lits(s, c);
  uint32_t candidates = clause_size(s, c) == 2u ? 2u : 1u;
  for (uint32_t i = 0; i < candidates; i++) {
    if (s->reason[SAT_VAR(lits[i])] == c && lit_value(s, lits[i]) == 1) {
      return 1;
    }
  }
  return 0;
}

static void clause_delete(SatSolver *s, uint32_t c) {
  s->arena[c] |= FLAG_DELETED;
  s->arena_wasted += clause_words(s, c);
  proof_delete(s, clause_id(s, c));
}

typedef int (*SatBefore)(SatSolver *s, uint32_t a, uint32_t b);

static void merge_sort(SatSolver *s, uint32_t *v, size_t n, SatBefore before) {
  uint32_t *tmp = n > 1u ? malloc(n * sizeof(uint32_t)) : NULL;
  if (!tmp) {
    return;
  }
  uint32_t *from = v, *to = tmp;
  for (size_t width = 1; width < n; width *= 2u) {
    for (size_t lo = 0; lo < n; lo += 2u * width) {
      size_t mid = lo + width < n ? lo + width : n;
      size_t hi = lo + 2u * width < n ? lo + 2u * width : n;
      size_t a = lo, b = mid, k = lo;
      while (a < mid && b < hi) {
        to[k++] = before(s, from[b], from[a]) ? from[b++] : from[a++];
      }
      while (a < mid) {
        to[k++] = from[a++];
      }
      while (b < hi) {
        to[k++] = from[b++];
      }
    }
    uint32_t *t = from;
    from = to;
    to = t;
  }
  if (from != v) {
    memcpy(v, from, n * sizeof(uint32_t));
  }
  free(tmp);
}

static int stamp_before(SatSolver *s, uint32_t a, uint32_t b) {
  return s->q_stamp[a] < s->q_stamp[b];
}

static int sort_bumped(SatSolver *s, uint32_t *v, size_t n) {
  uint64_t low = UINT64_MAX, high = 0;
  for (size_t i = 0; i < n; i++) {
    uint64_t stamp = s->q_stamp[v[i]];
    low = stamp < low ? stamp : low;
    high = stamp > high ? stamp : high;
  }
  if (high - low > UINT32_MAX) {
    return 0;
  }
  if (s->sort_cap < 2u * n) {
    s->sort_cap = 4u * n;
    s->sort_buf = sat_grow(s->sort_buf, s->sort_cap * sizeof(uint64_t));
  }
  uint64_t *a = s->sort_buf, *b = s->sort_buf + n;
  uint64_t span = high - low;
  for (size_t i = 0; i < n; i++) {
    a[i] = ((s->q_stamp[v[i]] - low) << 32) | v[i];
  }
  for (unsigned shift = 32; shift < 64u && (span >> (shift - 32u)); shift += 8u) {
    size_t count[256];
    memset(count, 0, sizeof(count));
    for (size_t i = 0; i < n; i++) {
      count[(a[i] >> shift) & 255u]++;
    }
    size_t sum = 0;
    for (unsigned d = 0; d < 256u; d++) {
      size_t c = count[d];
      count[d] = sum;
      sum += c;
    }
    for (size_t i = 0; i < n; i++) {
      b[count[(a[i] >> shift) & 255u]++] = a[i];
    }
    uint64_t *t = a;
    a = b;
    b = t;
  }
  for (size_t i = 0; i < n; i++) {
    v[i] = (uint32_t)a[i];
  }
  return 1;
}

static void q_flush_bumps(SatSolver *s) {
  uint32_t *v = s->bumped.items;
  size_t n = s->bumped.count;
  if (n > 16u) {
    if (!sort_bumped(s, v, n)) {
      merge_sort(s, v, n, stamp_before);
    }
  } else {
    for (size_t i = 1; i < n; i++) {
      uint32_t x = v[i];
      size_t k = i;
      while (k > 0 && s->q_stamp[v[k - 1u]] > s->q_stamp[x]) {
        v[k] = v[k - 1u];
        k--;
      }
      v[k] = x;
    }
  }
  for (size_t i = 0; i < n; i++) {
    q_bump(s, v[i]);
  }
  s->bumped.count = 0;
}

static int learnt_before(SatSolver *s, uint32_t x, uint32_t y) {
  uint32_t lx = s->arena[x + 2], ly = s->arena[y + 2];
  if (lx != ly) {
    return lx > ly;
  }
  return *clause_activity(s, x) < *clause_activity(s, y);
}

static uint32_t moved_to(const SatSolver *s, uint32_t c) {
  return s->arena[c] & FLAG_DELETED ? CREF_NONE : s->arena[c + 1];
}

static void garbage_collect(SatSolver *s) {
  if (s->arena_wasted == 0) {
    attach_all(s);
    return;
  }
  size_t live = 0;
  for (size_t c = 0; c < s->arena_size; c += clause_words(s, (uint32_t)c)) {
    live += !(clause_flags(s, (uint32_t)c) & FLAG_DELETED);
  }
  uint32_t *saved = sat_grow(NULL, (live + 1u) * sizeof(uint32_t));
  size_t size = 0, n = 0;
  for (size_t c = 0; c < s->arena_size;) {
    uint32_t words = clause_words(s, (uint32_t)c);
    if (!(clause_flags(s, (uint32_t)c) & FLAG_DELETED)) {
      saved[n++] = s->arena[c + 1];
      s->arena[c + 1] = (uint32_t)size;
      size += words;
    }
    c += words;
  }
  U32Vec *lists[2] = {&s->clauses, &s->learnts};
  for (int l = 0; l < 2; l++) {
    U32Vec *v = lists[l];
    size_t j = 0;
    for (size_t i = 0; i < v->count; i++) {
      uint32_t at = moved_to(s, v->items[i]);
      if (at != CREF_NONE) {
        v->items[j++] = at;
      }
    }
    v->count = j;
  }
  for (uint32_t i = 0; i < s->trail_size; i++) {
    uint32_t v = SAT_VAR(s->trail[i]);
    if (s->reason[v] != CREF_NONE) {
      s->reason[v] = moved_to(s, s->reason[v]);
    }
  }
  n = 0;
  for (size_t c = 0; c < s->arena_size;) {
    uint32_t words = clause_words(s, (uint32_t)c);
    if (!(clause_flags(s, (uint32_t)c) & FLAG_DELETED)) {
      uint32_t to = s->arena[c + 1];
      s->arena[c + 1] = saved[n++];
      memmove(&s->arena[to], &s->arena[c], words * sizeof(uint32_t));
    }
    c += words;
  }
  free(saved);
  s->arena_size = size;
  s->arena_cap = size + 1024u;
  s->arena = sat_grow(s->arena, s->arena_cap * sizeof(uint32_t));
  s->arena_wasted = 0;
  attach_all(s);
}

static void reduce_db(SatSolver *s) {
  s->stats.reductions++;
  merge_sort(s, s->learnts.items, s->learnts.count, learnt_before);
  size_t limit = s->learnts.count / 2u;
  size_t j = 0;
  for (size_t i = 0; i < s->learnts.count; i++) {
    uint32_t c = s->learnts.items[i];
    if (i < limit && s->arena[c + 2] > 2u && clause_size(s, c) > 2u &&
        !clause_locked(s, c)) {
      clause_delete(s, c);
    } else {
      s->learnts.items[j++] = c;
    }
  }
  s->learnts.count = j;
  if (s->arena_wasted * 2u > s->arena_size) {
    garbage_collect(s);
  }
}

static void simplify_db(SatSolver *s) {
  if (s->decision_level != 0 || s->trail_size == s->simplify_trail ||
      s->stats.propagations < s->simplify_due) {
    return;
  }
  s->simplify_trail = s->trail_size;
  s->simplify_due = s->stats.propagations + s->arena_size;
  U32Vec *lists[2] = {&s->clauses, &s->learnts};
  size_t removed = 0;
  for (int l = 0; l < 2; l++) {
    U32Vec *v = lists[l];
    size_t j = 0;
    for (size_t i = 0; i < v->count; i++) {
      uint32_t c = v->items[i];
      SatLit *lits = clause_lits(s, c);
      uint32_t size = clause_size(s, c);
      int satisfied = 0;
      for (uint32_t k = 0; k < size && !satisfied; k++) {
        satisfied = lit_value(s, lits[k]) == 1;
      }
      if (satisfied && !clause_locked(s, c)) {
        clause_delete(s, c);
        removed++;
      } else {
        v->items[j++] = c;
      }
    }
    v->count = j;
  }

  if (removed && (!s->lazy_collect || s->arena_wasted * 2u > s->arena_size)) {
    garbage_collect(s);
  }
}

static SatLit pick_branch(SatSolver *s) {
  uint32_t v = q_next_unassigned(s);
  return v == Q_NONE ? 0xffffffffu : SAT_LIT(v, s->polarity[v]);
}

static int should_restart(SatSolver *s) {
  return s->conflicts_since_restart >= 50 &&
         s->ema_fast > 1.25 * s->ema_slow;
}

static uint32_t restart_level(SatSolver *s) {
  uint32_t next = q_next_unassigned(s);
  if (next == Q_NONE) {
    return 0;
  }
  uint32_t level = 0;
  while (level < s->decision_level && s->trail_lim[level] < s->trail_size &&
         s->q_stamp[SAT_VAR(s->trail[s->trail_lim[level]])] >
             s->q_stamp[next]) {
    level++;
  }
  return level;
}

typedef struct {
  uint32_t at;
  uint32_t count;
  uint32_t cap;
} OccList;

typedef struct {
  OccList *occ;
  uint32_t *pool;
  size_t pool_size;
  size_t pool_cap;
  uint32_t lits;
  uint64_t budget;
  U32Vec kept;
  U32Vec base;
  uint8_t *touched;
  uint64_t units;
} Occ;

static int clause_live(SatSolver *s, uint32_t c) {
  return !(clause_flags(s, c) & FLAG_DELETED);
}

static inline uint32_t *occ_items(const Occ *o, SatLit l) {
  return o->pool + o->occ[l].at;
}

static void occ_add(Occ *o, SatSolver *s, uint32_t c) {
  SatLit *lits = clause_lits(s, c);
  for (uint32_t i = 0; i < clause_size(s, c); i++) {
    OccList *v = &o->occ[lits[i]];
    if (v->count == v->cap) {
      uint32_t *items = o->pool + v->at, kept = 0;
      for (uint32_t k = 0; k < v->count; k++) {
        if (clause_live(s, items[k])) {
          items[kept++] = items[k];
        }
      }
      v->count = kept;
    }
    if (v->count == v->cap) {
      uint32_t cap = v->cap + v->cap / 2u + 4u;
      int last = v->at + v->cap == o->pool_size;
      size_t end = last ? v->at : o->pool_size;
      if (end + cap > o->pool_cap) {
        while (end + cap > o->pool_cap) {
          o->pool_cap += o->pool_cap / 2u + 64u;
        }
        o->pool = sat_grow(o->pool, o->pool_cap * sizeof(uint32_t));
      }
      if (!last) {
        memcpy(o->pool + end, o->pool + v->at, v->count * sizeof(uint32_t));
        v->at = (uint32_t)end;
      }
      v->cap = cap;
      o->pool_size = end + cap;
    }
    o->pool[v->at + v->count++] = c;
  }
}

static void occ_size(Occ *o, SatSolver *s) {
  for (size_t i = 0; i < s->clauses.count; i++) {
    uint32_t c = s->clauses.items[i];
    if (clause_live(s, c)) {
      SatLit *lits = clause_lits(s, c);
      for (uint32_t k = 0; k < clause_size(s, c); k++) {
        o->occ[lits[k]].cap++;
      }
    }
  }
  size_t at = 0;
  for (uint32_t i = 0; i < o->lits; i++) {
    o->occ[i].at = (uint32_t)at;
    at += o->occ[i].cap;
  }
  o->pool_cap = at + at / 8u + 64u;
  o->pool_size = at;
  o->pool = sat_grow(NULL, o->pool_cap * sizeof(uint32_t));
}

static int clause_satisfied_l0(SatSolver *s, uint32_t c) {
  SatLit *lits = clause_lits(s, c);
  for (uint32_t i = 0; i < clause_size(s, c); i++) {
    if (lit_value(s, lits[i]) == 1) {
      return 1;
    }
  }
  return 0;
}

static int resolve(SatSolver *s, uint32_t pc, uint32_t nc, uint32_t v,
                   U32Vec *out) {
  out->count = 0;
  SatLit *a = clause_lits(s, pc), *b = clause_lits(s, nc);
  for (uint32_t i = 0; i < clause_size(s, pc); i++) {
    if (SAT_VAR(a[i]) == v || lit_value(s, a[i]) == -1) {
      continue;
    }
    if (lit_value(s, a[i]) == 1) {
      return 0;
    }
    s->seen[SAT_VAR(a[i])] = (uint8_t)(1 + SAT_SIGN(a[i]));
    vec_push(out, a[i]);
  }
  int tautology = 0;
  for (uint32_t i = 0; i < clause_size(s, nc) && !tautology; i++) {
    SatLit l = b[i];
    if (SAT_VAR(l) == v || lit_value(s, l) == -1) {
      continue;
    }
    if (lit_value(s, l) == 1) {
      tautology = 1;
      break;
    }
    uint8_t mark = s->seen[SAT_VAR(l)];
    if (mark == 0) {
      vec_push(out, l);
    } else if (mark != 1 + SAT_SIGN(l)) {
      tautology = 1;
    }
  }
  for (uint32_t i = 0; i < clause_size(s, pc); i++) {
    s->seen[SAT_VAR(a[i])] = 0;
  }
  return !tautology;
}

static void occ_touch_clause(Occ *o, SatSolver *s, uint32_t c) {
  SatLit *lits = clause_lits(s, c);
  for (uint32_t i = 0; i < clause_size(s, c); i++) {
    o->touched[SAT_VAR(lits[i])] = 1;
  }
}

static void kept_push(U32Vec *kept, const U32Vec *tmp, uint32_t pc,
                      uint32_t nc) {
  size_t need = kept->count + tmp->count + 3u;
  if (need > kept->cap) {
    while (kept->cap < need) {
      kept->cap = kept->cap ? kept->cap * 2u : 256u;
    }
    kept->items = sat_grow(kept->items, kept->cap * sizeof(uint32_t));
  }
  kept->items[kept->count++] = pc;
  kept->items[kept->count++] = nc;
  kept->items[kept->count++] = (uint32_t)tmp->count;
  memcpy(kept->items + kept->count, tmp->items, tmp->count * sizeof(uint32_t));
  kept->count += tmp->count;
}

static int add_resolvent(SatSolver *s, Occ *o, const SatLit *lits,
                         uint32_t n, uint32_t pc, uint32_t nc) {
  uint32_t parents[2] = {clause_id(s, pc), clause_id(s, nc)};
  uint32_t id = proof_lemma(s, lits, n, parents, 2);
  if (n == 0) {
    s->unsat = 1;
    return 0;
  }
  if (n == 1) {
    if (lit_value(s, lits[0]) == 0) {
      enqueue(s, lits[0], CREF_NONE);
      o->units++;
    }
    return 1;
  }
  s->alloc_id = id;
  uint32_t c = clause_alloc(s, lits, n, 0);
  vec_push(&s->clauses, c);
  occ_add(o, s, c);
  occ_touch_clause(o, s, c);
  return 1;
}

static uint32_t live_unsatisfied(SatSolver *s, const Occ *o, SatLit l,
                                 uint32_t *out) {
  uint32_t n = 0;
  const uint32_t *items = occ_items(o, l);
  for (uint32_t i = 0; i < o->occ[l].count; i++) {
    uint32_t c = items[i];
    if (clause_live(s, c) && !clause_satisfied_l0(s, c)) {
      if (n == 12u) {
        return 13u;
      }
      out[n++] = c;
    }
  }
  return n;
}

static void vec_reserve(U32Vec *v, size_t need) {
  if (need > v->cap) {
    while (v->cap < need) {
      v->cap = v->cap ? v->cap * 2u : 64u;
    }
    v->items = sat_grow(v->items, v->cap * sizeof(uint32_t));
  }
}

static void unmark(SatSolver *s, const U32Vec *base) {
  for (size_t k = 0; k < base->count; k++) {
    s->seen[SAT_VAR(base->items[k])] = 0;
  }
}

static void retire_variable(SatSolver *s, Occ *o, uint32_t v) {
  SatLit pos = SAT_LIT(v, 0), neg = SAT_LIT(v, 1);
  SatLit both[2] = {pos, neg};
  size_t live[2] = {0, 0};
  for (int k = 0; k < 2; k++) {
    const uint32_t *items = occ_items(o, both[k]);
    for (uint32_t i = 0; i < o->occ[both[k]].count; i++) {
      live[k] += clause_live(s, items[i]) != 0;
    }
  }
  int saved = live[1] < live[0];
  for (int k = 0; k < 2; k++) {
    const uint32_t *items = occ_items(o, both[k]);
    for (uint32_t i = 0; i < o->occ[both[k]].count; i++) {
      uint32_t c = items[i];
      if (!clause_live(s, c)) {
        continue;
      }
      if (k == saved) {
        SatLit *lits = clause_lits(s, c);
        uint32_t size = clause_size(s, c);
        vec_push(&s->elim_stack, k ? neg : pos);
        vec_push(&s->elim_stack, size);
        for (uint32_t q = 0; q < size; q++) {
          vec_push(&s->elim_stack, lits[q]);
        }
      }
      occ_touch_clause(o, s, c);
      clause_delete(s, c);
    }
  }
  vec_push(&s->elim_stack, saved ? pos : neg);
  vec_push(&s->elim_stack, 1);
  vec_push(&s->elim_stack, saved ? pos : neg);
  s->eliminated[v] = 1;
  q_unlink(s, v);
}

static int try_eliminate(SatSolver *s, Occ *o, uint32_t v, U32Vec *tmp) {
  SatLit pos = SAT_LIT(v, 0), neg = SAT_LIT(v, 1);
  uint32_t pl[12], nl[12];
  uint32_t np = live_unsatisfied(s, o, pos, pl);
  if (np > 12u) {
    return 0;
  }
  uint32_t nn = live_unsatisfied(s, o, neg, nl);
  if (nn > 12u) {
    return 0;
  }
  uint32_t limit = np + nn, produced = 0;
  U32Vec *kept = &o->kept;
  U32Vec *base = &o->base;
  kept->count = 0;
  for (uint32_t i = 0; i < np; i++) {
    uint32_t pc = pl[i];
    const SatLit *a = clause_lits(s, pc);
    uint32_t na = clause_size(s, pc);
    base->count = 0;
    vec_reserve(base, na);
    for (uint32_t k = 0; k < na; k++) {
      if (SAT_VAR(a[k]) == v || lit_value(s, a[k]) == -1) {
        continue;
      }
      s->seen[SAT_VAR(a[k])] = (uint8_t)(1 + SAT_SIGN(a[k]));
      base->items[base->count++] = a[k];
    }
    for (uint32_t j = 0; j < nn; j++) {
      uint32_t nc = nl[j];
      if (o->budget == 0) {
        unmark(s, base);
        return 0;
      }
      o->budget--;
      const SatLit *b = clause_lits(s, nc);
      uint32_t nb = clause_size(s, nc);
      int tautology = 0;
      size_t extra = 0;
      for (uint32_t k = 0; k < nb && !tautology; k++) {
        SatLit l = b[k];
        if (SAT_VAR(l) == v || lit_value(s, l) == -1) {
          continue;
        }
        uint8_t mark = s->seen[SAT_VAR(l)];
        if (lit_value(s, l) == 1 || (mark && mark != 1 + SAT_SIGN(l))) {
          tautology = 1;
        } else if (!mark) {
          extra++;
        }
      }
      if (tautology) {
        continue;
      }
      if (++produced > limit || base->count + extra > 24) {
        unmark(s, base);
        return 0;
      }
      vec_reserve(tmp, base->count + extra);
      memcpy(tmp->items, base->items, base->count * sizeof(uint32_t));
      tmp->count = base->count;
      for (uint32_t k = 0; k < nb; k++) {
        SatLit l = b[k];
        if (SAT_VAR(l) != v && lit_value(s, l) != -1 && !s->seen[SAT_VAR(l)]) {
          tmp->items[tmp->count++] = l;
        }
      }
      kept_push(kept, tmp, pc, nc);
    }
    unmark(s, base);
  }
  uint64_t units = o->units;
  size_t at = 0;
  while (at < kept->count) {
    uint32_t pc = kept->items[at], nc = kept->items[at + 1u];
    uint32_t n = kept->items[at + 2u];
    const SatLit *lits = kept->items + at + 3u;
    at += 3u + n;
    if (o->units != units) {
      if (!clause_live(s, pc) || clause_satisfied_l0(s, pc) ||
          !clause_live(s, nc) || clause_satisfied_l0(s, nc) ||
          !resolve(s, pc, nc, v, tmp)) {
        continue;
      }
      lits = tmp->items;
      n = (uint32_t)tmp->count;
    }
    if (!add_resolvent(s, o, lits, n, pc, nc)) {
      return 1;
    }
  }
  retire_variable(s, o, v);
  return 1;
}

static void eliminate_variables(SatSolver *s) {
  if (s->vars == 0 || s->vars > 2000000u) {
    return;
  }
  for (uint32_t i = 0; i < s->vars * 2u; i++) {
    free(s->watches[i].items);
    s->watches[i].items = NULL;
    s->watches[i].count = 0;
    s->watches[i].cap = 0;
  }
  s->watched = 0;
  size_t room = s->arena_size + s->arena_size / 2u + 1024u;
  if (room > ARENA_LIMIT) {
    room = ARENA_LIMIT;
  }
  if (room > s->arena_cap) {
    s->arena = sat_grow(s->arena, room * sizeof(uint32_t));
    s->arena_cap = room;
  }
  Occ o;
  memset(&o, 0, sizeof(o));
  o.lits = s->vars * 2u;
  o.occ = sat_grow(NULL, o.lits * sizeof(OccList));
  memset(o.occ, 0, o.lits * sizeof(OccList));
  o.touched = sat_grow(NULL, s->vars);
  memset(o.touched, 1, s->vars);
  uint8_t *kept = sat_grow(NULL, s->vars);
  memset(kept, 0, s->vars);
  for (size_t i = 0; i < s->learnts.count; i++) {
    uint32_t c = s->learnts.items[i];
    SatLit *lits = clause_lits(s, c);
    for (uint32_t k = 0; k < clause_size(s, c); k++) {
      kept[SAT_VAR(lits[k])] = 1;
    }
  }
  o.budget = 4000000;
  occ_size(&o, s);
  for (size_t i = 0; i < s->clauses.count; i++) {
    if (clause_live(s, s->clauses.items[i])) {
      occ_add(&o, s, s->clauses.items[i]);
    }
  }
  U32Vec tmp = {NULL, 0, 0};
  for (int round = 0; round < 2 && !s->unsat; round++) {
    uint64_t units = o.units;
    for (uint32_t v = 0; v < s->vars && !s->unsat; v++) {
      if (!o.touched[v] || s->eliminated[v] || s->lit_val[2u * v] != 0 ||
          s->frozen[v] || kept[v]) {
        continue;
      }
      o.touched[v] = 0;
      if (try_eliminate(s, &o, v, &tmp)) {
        s->stats.eliminated++;
      }
    }
    if (o.units != units) {
      memset(o.touched, 1, s->vars);
    }
  }
  free(tmp.items);
  free(o.kept.items);
  free(o.base.items);
  free(o.touched);
  free(kept);
  free(o.pool);
  free(o.occ);
  size_t j = 0;
  for (size_t i = 0; i < s->clauses.count; i++) {
    if (clause_live(s, s->clauses.items[i])) {
      s->clauses.items[j++] = s->clauses.items[i];
    }
  }
  s->clauses.count = j;
  garbage_collect(s);
}

static void extend_model(SatSolver *s) {
  for (uint32_t v = 0; v < s->vars; v++) {
    if (s->eliminated[v]) {
      s->lit_val[2u * v] = -1;
      s->lit_val[2u * v + 1u] = 1;
    }
  }
  size_t i = s->elim_stack.count;
  size_t *starts = NULL;
  size_t nstarts = 0, cap = 0;
  size_t at = 0;
  while (at < i) {
    if (nstarts == cap) {
      cap = cap ? cap * 2 : 64;
      starts = sat_grow(starts, cap * sizeof(size_t));
    }
    starts[nstarts++] = at;
    at += 2 + s->elim_stack.items[at + 1];
  }
  for (size_t k = nstarts; k-- > 0;) {
    size_t base = starts[k];
    SatLit pivot = s->elim_stack.items[base];
    uint32_t size = s->elim_stack.items[base + 1];
    int satisfied = 0;
    for (uint32_t q = 0; q < size && !satisfied; q++) {
      satisfied = lit_value(s, s->elim_stack.items[base + 2 + q]) == 1;
    }
    if (!satisfied) {
      s->lit_val[pivot] = 1;
      s->lit_val[pivot ^ 1u] = -1;
    }
  }
  free(starts);
}

void sat_freeze(SatSolver *s, uint32_t var) {
  if (var < s->vars) {
    s->frozen[var] = 1;
  }
}

void sat_set_preprocess(SatSolver *s, int enabled) { s->preprocess = enabled; }

void sat_set_lazy_collect(SatSolver *solver, int enabled) {
  solver->lazy_collect = enabled;
}

void sat_set_propagation_limit(SatSolver *s, uint64_t limit) {
  s->propagation_limit = limit;
}

int sat_propagation_limit_reached(const SatSolver *s) {
  return s->propagations_spent;
}

void sat_backtrack_root(SatSolver *s) { backtrack(s, 0); }

void sat_set_scope_until(SatSolver *s, uint64_t conflicts) {
  s->scope_until = conflicts;
}

void sat_set_scope(SatSolver *s, const uint32_t *vars, uint32_t count) {
  s->q_search = s->q_last;
  s->scoped = vars != NULL;
  if (!vars) {
    return;
  }
  if (!s->scope) {
    s->scope = calloc(s->var_cap ? s->var_cap : 1u, sizeof(uint32_t));
    if (!s->scope) {
      s->scoped = 0;
      return;
    }
  }
  if (++s->scope_stamp == 0) {
    memset(s->scope, 0, s->var_cap * sizeof(uint32_t));
    s->scope_stamp = 1;
  }
  for (uint32_t i = 0; i < count; i++) {
    if (vars[i] < s->vars) {
      s->scope[vars[i]] = s->scope_stamp;
    }
  }
}

int sat_is_unsat(const SatSolver *s) { return s->unsat; }

int sat_solve_assuming(SatSolver *s, const SatLit *assume, uint32_t count,
                       uint64_t conflict_limit) {
  s->assume = assume;
  s->assume_count = count;
  int r = sat_solve(s, conflict_limit);
  s->assume = NULL;
  s->assume_count = 0;
  return r;
}

int sat_solve(SatSolver *s, uint64_t conflict_limit) {
  if (s->unsat) {
    return SAT_RESULT_UNSAT;
  }
  uint64_t start_conflicts = s->stats.conflicts;
  uint64_t start_propagations = s->stats.propagations;
  s->propagations_spent = 0;
  if (!s->watched) {
    attach_all(s);
  }
  uint32_t first = propagate(s);
  if (first != CREF_NONE) {
    s->unsat = 1;
    proof_refute(s, first);
    return SAT_RESULT_UNSAT;
  }
  for (;;) {
    uint32_t conflict = propagate(s);
    if (conflict != CREF_NONE) {
      s->stats.conflicts++;
      s->conflicts_since_restart++;
      if (s->decision_level == 0) {
        s->unsat = 1;
        proof_refute(s, conflict);
        return SAT_RESULT_UNSAT;
      }
      uint32_t level, lbd;
      analyze(s, conflict, &level, &lbd);
      q_flush_bumps(s);
      backtrack(s, level);
      SatLit *lits = s->learnt_buf.items;
      uint32_t n = (uint32_t)s->learnt_buf.count;
      uint32_t id = proof_lemma(s, lits, n, s->hints.items,
                                (uint32_t)s->hints.count);
      if (n == 1) {
        enqueue(s, lits[0], CREF_NONE);
      } else {
        s->alloc_id = id;
        uint32_t c = clause_alloc(s, lits, n, 1);
        s->arena[c + 2] = lbd;
        vec_push(&s->learnts, c);
        attach(s, c);
        clause_bump(s, c);
        enqueue(s, lits[0], c);
      }
      s->cla_inc /= 0.999f;
      double l = (double)lbd;
      if (s->stats.conflicts == 1) {
        s->ema_fast = l;
        s->ema_slow = l;
      } else {
        s->ema_fast += (l - s->ema_fast) / 32.0;
        s->ema_slow += (l - s->ema_slow) / 4096.0;
      }
      continue;
    }
    int conflicts_spent =
        conflict_limit && s->stats.conflicts - start_conflicts >= conflict_limit;
    int propagations_spent =
        s->propagation_limit &&
        s->stats.propagations - start_propagations >= s->propagation_limit;
    if (conflicts_spent || propagations_spent) {
      s->propagations_spent = !conflicts_spent;
      backtrack(s, 0);
      return SAT_RESULT_UNKNOWN;
    }
    if (s->scoped && s->scope_until &&
        s->stats.conflicts - start_conflicts >= s->scope_until) {
      s->scoped = 0;
      s->q_search = s->q_last;
    }
    if (s->preprocess && !s->preprocessed &&
        s->stats.conflicts >= ELIMINATE_AFTER) {
      s->preprocessed = 1;
      backtrack(s, 0);
      s->scoped = 0;
      s->q_search = s->q_last;
      eliminate_variables(s);
      if (s->unsat) {
        return SAT_RESULT_UNSAT;
      }
      continue;
    }
    if (should_restart(s)) {
      s->conflicts_since_restart = 0;
      s->stats.restarts++;
      backtrack(s, restart_level(s));
      continue;
    }
    if (s->decision_level == 0) {
      simplify_db(s);
    }
    if (s->stats.conflicts >= s->next_reduce) {
      s->next_reduce = s->stats.conflicts + 2000 +
                       s->reduce_increment * s->stats.reductions;
      reduce_db(s);
    }
    if (s->decision_level < s->assume_count) {
      SatLit a = s->assume[s->decision_level];
      int value = lit_value(s, a);
      if (value == -1) {
        backtrack(s, 0);
        return SAT_RESULT_UNSAT;
      }
      s->trail_lim[s->decision_level++] = s->trail_size;
      if (value == 0) {
        enqueue(s, a, CREF_NONE);
      }
      continue;
    }
    SatLit next = pick_branch(s);
    if (next == 0xffffffffu) {
      extend_model(s);
      return SAT_RESULT_SAT;
    }
    s->stats.decisions++;
    s->trail_lim[s->decision_level++] = s->trail_size;
    enqueue(s, next, CREF_NONE);
  }
}

int sat_value(const SatSolver *s, uint32_t var) {
  return s->lit_val[2u * var] == 1;
}

void sat_get_stats(const SatSolver *s, SatStats *stats) { *stats = s->stats; }

int sat_refutation_checked(SatSolver *s, uint64_t *lemmas_checked) {
  if (!s->proof_enabled) {
    return 0;
  }
  proof_flush(s);
  if (lemmas_checked) {
    *lemmas_checked = sat_checker_lemmas(s->checker);
  }
  return sat_checker_refuted(s->checker);
}
